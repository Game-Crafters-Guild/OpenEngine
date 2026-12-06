#pragma once

#include "ECS/Systems.h"
#include "ECS/ECS.h"
#include "ECS/ChangeFilter.h"
#include "Types/Types.h"

#include <array>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

namespace GameEngine { namespace Components { struct Transform; struct WorldTransform; struct Parent; } }

namespace GameEngine { namespace Engine::Renderer {

struct TransformHierarchySlot;

// Computes world-space transforms (WorldTransform) from local Transform + Parent
// hierarchy. See docs/scripting/transform-hierarchy.mdx for the component contract.
//
// Every pass opts back into disabled rows. A disabled entity keeps a world
// transform — the editor draws its gizmo and the inspector shows its position,
// and re-enabling it must not cost a frame of catch-up — and a disabled parent
// still has to appear in the CSR or its descendants would be re-rooted.
//
// Every entity without a Parent component resolves on the flat parallel pass:
// WorldTransform = Transform, only for changed Transform chunks, fanned across
// the job system. That holds whether or not hierarchies exist elsewhere in the
// world, so one parented entity never moves the rest of the world off it.
//
// Hierarchy members — entities with a Parent component, and the roots above
// them — also live in a cached parent->child CSR, rebuilt only after a Parent
// edit or a structural change. Each frame the dirty members are the
// Parent-holders whose local pose changed (narrowed to exact entities by
// cached local poses) and the hierarchy roots whose WorldTransform Version
// moved since their children last composed against it (the flat pass's own
// write, or a direct writer's BumpWorldTransform).
// Only the topmost of them are walked (a dirty node under a dirty ancestor is
// covered by the ancestor's walk), and those disjoint subtrees propagate in
// parallel when there are enough of them. A root without a Parent component
// is written by the flat pass and only read here, as its children's parent.
//
// A direct writer that runs after Update moves a root after its children were
// composed. ResolveMovedRoots, run by TransformHierarchyLateSystem after those
// writers, walks the subtrees of the roots whose Version moved in the same frame.
class TransformHierarchySystem : public ECS::ISystem {
public:
    TransformHierarchySystem();
    // Test seam: force the serial resolve even for flat worlds so a single
    // process can compare serial-vs-parallel output for determinism. Every
    // entity is a cached node, nothing takes the flat pass and subtrees
    // propagate one after another.
    explicit TransformHierarchySystem(bool forceSerial);
    // Puts this system in `slot`, where its TransformHierarchyLateSystem finds it.
    explicit TransformHierarchySystem(std::shared_ptr<TransformHierarchySlot> slot);
    ~TransformHierarchySystem() override;

    const char* GetName() const override { return "TransformHierarchySystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;

    /// Recomposes the cached subtrees of the roots whose WorldTransform Version moved since their children
    /// composed against it. Does nothing when the world, a cached node or a Parent edge changed since the
    /// last Update.
    void ResolveMovedRoots(ECS::World& world);

    // Lightweight diagnostics used by correctness/performance regression
    // tests and GE_HIER_PROFILE validation.
    size_t GetTopologyBuildCount() const { return m_TopologyBuildCount; }
    size_t GetLastPropagatedNodeCount() const { return m_LastPropagatedNodeCount; }
    // Entities the last flat pass visited (the chunks its Changed<Transform>
    // gate let through).
    size_t GetLastFlatResolvedCount() const { return m_LastFlatCount; }
    // Root rows the last ResolveMovedRoots read: the chunks its Changed<WorldTransform> gate let through, or
    // every root with the change filter off.
    size_t GetLastLateReadCount() const { return m_LastLateReadCount; }

private:
    struct Node {
        ECS::EntityHandle entity{};
        const Components::Transform* local = nullptr;
        // Where propagation writes this node's world pose; null when the
        // flat pass owns it.
        Components::WorldTransform* world = nullptr;
        // Where its children read it from (the same component either way).
        const Components::WorldTransform* worldRead = nullptr;
        ECS::EntityHandle parentEntity{};
        // The bytes of the local Transform at its last resolve.
        std::array<uint64, 8> localSnapshot{};
        // A root without a Parent component: the flat pass writes its
        // WorldTransform, so propagation only reads it (world is null).
        bool flatOwned = false;
        // For a flat-owned root: the WorldTransform Version its children last
        // composed against. The flat pass records the root as dirty when the
        // component's Version differs.
        uint32 composedWorldVersion = 0u;
    };

    // Which entities the flat pass resolves: every entity (no hierarchy
    // exists), or only those without a Parent component.
    enum class FlatScope { AllEntities, Unparented };

    // Rebuild the cached entity index + CSR graph. Called only after a
    // structural change or Parent edit; Update then resolves every node.
    void RebuildTopology(ECS::World& world);
    // Detect exact Transform edits of Parent-holders inside Changed<Transform>
    // chunks, add the hierarchy roots the flat pass moved, and propagate the
    // topmost of them.
    void ResolveChangedSubtrees(ECS::World& world);
    // Flat pass: WorldTransform = Transform for the scope's changed chunks,
    // fanned out over the job system (serial when the world has no pool).
    // Records the cached hierarchy roots whose WorldTransform Version moved.
    void ResolveFlatParallel(ECS::World& world, FlatScope scope);
    // One chunk of the flat pass: writes the rows whose pose changed and queues the chunk
    // for the stamp after the pass. Runs on a worker; one call per chunk.
    void ResolveFlatChunk(ECS::World& world, const ECS::EntityHandle* entities,
                          const Components::Transform* locals,
                          const Components::WorldTransform* readWorlds, std::size_t chunkCount,
                          bool feedOn, bool recordRoots);
    bool HasParentColumnChange(ECS::World& world, uint64 entryVersion);
    // True when a cached node's Parent handle differs from its Parent component. O(Parent-holders).
    bool HasCachedParentEdit(ECS::World& world) const;
    // True when the cache that the last Update left still describes the world: the same world, every
    // node at its captured addresses, and no Parent edit since that Update.
    bool IsCacheCurrentSinceUpdate(ECS::World& world) const;
    // Queues the subtree of `entity` when it is a root without a Parent component whose Version moved.
    void RecordMovedRoot(ECS::EntityHandle entity, const Components::WorldTransform& worldTransform);
    // After a structural change that edited no Parent column: true when the
    // cached topology still describes the world, so no rebuild is owed. Every
    // node is alive, with its Transform and WorldTransform at the addresses it
    // captured: an archetype move (a component added or removed, a Parent
    // removed included) or a swap-remove in the node's chunk moves them. It
    // rests on chunk storage staying put otherwise: a chunk that holds a live
    // entity is never freed or reallocated (growth adds chunks). A new
    // Parent-holder is not a node; the Parent column gate reports it. O(nodes).
    bool IsTopologyCacheCurrent(ECS::World& world) const;
    size_t FindNodeIndex(ECS::EntityHandle entity) const;
    void AddNode(ECS::EntityHandle entity, const Components::Transform& local,
                 const Components::WorldTransform& worldTransform, ECS::EntityHandle parent);
    // Appends a node for every Parent-holder's parent that has no Parent
    // component itself (a hierarchy root the flat pass owns).
    void AddFlatOwnedRoots(ECS::World& world);
    // True when an ancestor of `index` was marked dirty in this pass. Each
    // node's answer is memoized for the pass as the walk climbs, so the filter
    // costs O(nodes) in total however many dirty nodes share a long clean spine.
    bool HasDirtyAncestor(size_t index);

    // Propagates each root's subtree (the subtrees must be disjoint), on the job system when there are
    // enough of them, then emits the rewritten entities to the dirty feed and stamps their write grants
    // in one batch.
    void PropagateRoots(ECS::World& world, std::span<const size_t> roots);
    // Walks one subtree depth-first, rewriting world matrices whose bytes
    // change (Version bumped) and appending those entities to `changed`.
    // Touches only the subtree's nodes, so disjoint subtrees run concurrently.
    // Returns the number of nodes visited.
    size_t PropagateSubtree(size_t rootIndex, std::vector<size_t>& stack,
                            std::vector<ECS::EntityHandle>& changed);
    // One fork-join chunk of PropagateRoots: roots[begin, end) on chunk c's scratch.
    void PropagateRootChunk(std::span<const size_t> roots, size_t begin, size_t end, size_t chunk);

    bool m_ForceSerial = false; // test seam only; path selection is data-driven
    // Where TransformHierarchyLateSystem finds this system; null when nothing schedules a late pass.
    std::shared_ptr<TransformHierarchySlot> m_Slot;
    size_t m_LastFlatCount = 0; // entities processed by the last flat pass (profiling)
    size_t m_LastLateReadCount = 0;
    size_t m_LastPropagatedNodeCount = 0;
    size_t m_TopologyBuildCount = 0;

    // Change-filter consumer state (ECS/ChangeFilter.h; the S0-proven gate,
    // now on the real per-(chunk x column) mechanism). Active only when
    // GE_ECS_CHANGE_FILTER is not 0. All gates are entry-sampled (design
    // M14) and paired with the world that produced them — thumbnail worlds
    // construct their own instances, but the pairing is load-bearing if one
    // instance ever serves two worlds.
    uint64 m_GateWorldId = 0;

    // Flat-path gate: Changed<Transform> chunk skip. Sound only while every
    // matched entity is a root (design C10/M1), so the gate resets whenever
    // the previous Update did not run the gated flat path — in particular on
    // the serial->flat transition, where an in-place Parent clear leaves the
    // Transform column unstamped but WorldTransform stale.
    ECS::ChangeGate m_FlatGate;
    bool m_FlatGateValid = false;

    // Hierarchy gates are separate: Parent changes invalidate topology while
    // Transform changes only produce dirty subtree candidates.
    ECS::ChangeGate m_ParentGate;
    bool m_ParentGateValid = false;
    ECS::ChangeGate m_TransformGate;
    // The version after the flat pass of the last Update: ResolveMovedRoots reads only the root chunks stamped since.
    ECS::ChangeGate m_MovedRootGate;
    bool m_TransformGateValid = false;
    std::size_t m_TopologyStructuralVersion = 0;
    bool m_TopologyValid = false;
    bool m_HasHierarchy = false;

    // Scratch buffers retained between frames to avoid per-frame heap allocations.
    // .clear() preserves capacity; after the first frame these never allocate.
    std::vector<Node> m_Nodes;
    // Direct entity-index -> node lookup. Entity indices are bounded to 20
    // bits, so even a million-entity scene needs only ~4 MiB at uint32/node.
    // The stored handle is still verified to reject a recycled generation.
    std::vector<uint32> m_NodeIndexByEntityIndex;
    std::vector<size_t> m_ResolvedParent; // resolved parent node index per node (SIZE_MAX = root)
    // CSR adjacency: children of node i are m_ChildIndices[m_ChildOffsets[i]..m_ChildOffsets[i+1]).
    std::vector<size_t> m_ChildOffsets;
    std::vector<size_t> m_ChildIndices;
    std::vector<size_t> m_Roots;
    std::vector<size_t> m_DirtyNodes;
    std::vector<size_t> m_TraversalStack;
    // Entities whose WorldTransform a pass actually rewrote (on the flat pass,
    // one entity per such chunk), staged for one batched write-grant stamp.
    // Filled and drained inside a single pass.
    std::vector<ECS::EntityHandle> m_StampScratch;
    std::vector<uint8_t> m_TopologyState;
    // Hierarchy roots whose WorldTransform Version moved this frame (node indices), appended
    // under the mutex once per chunk that recorded any.
    std::vector<size_t> m_ChangedFlatRoots;
    // Guards m_ChangedFlatRoots and m_StampScratch while the flat pass runs on the job system.
    std::mutex m_FlatPassMutex;
    // Topmost-dirty filter: the pass that last marked each node dirty, and
    // the pass that last resolved whether the node or an ancestor is dirty
    // (the answer in m_CoveredByNode), with the climb's scratch path.
    std::vector<uint32> m_DirtyPassByNode;
    std::vector<uint32> m_CoveredPassByNode;
    std::vector<uint8_t> m_CoveredByNode;
    std::vector<size_t> m_CoverPath;
    uint32 m_DirtyPass = 0;
    // Parallel propagation: one stack and one changed list per fork-join chunk.
    std::vector<std::vector<size_t>> m_ChunkStacks;
    std::vector<std::vector<ECS::EntityHandle>> m_ChunkChanged;
    std::vector<size_t> m_ChunkVisited;
};

} } // namespace GameEngine::Engine::Renderer
