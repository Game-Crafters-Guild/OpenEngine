#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"

#include "ECSModules/Rendering/Systems/TransformHierarchyLateSystem.h"
#include "Engine/Rendering/Systems/StepPose/StepPoseTable.h"
#include "ECS/World.h"
#include "ECS/Query.h"
#include "ECS/ECSTemplates.h"
#include "Components/Transform.h"
#include "Components/TransformDirtyFeed.h"
#include "Components/Hierarchy.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/KinematicBody.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "Logger/Logger.h"
#include "Mathematics/MatrixOps.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace GameEngine { namespace Engine::Renderer {

using GameEngine::Components::Transform;
using GameEngine::Components::WorldTransform;
using GameEngine::Components::Parent;

namespace {

// True when physics writeback owns this entity's interpolated WorldTransform during the late pass.
bool IsPhysicsInterpolatedInLate(const ECS::World& world, ECS::EntityHandle entity) {
    if (const auto* body = world.GetComponent<Components::PhysicsBody>(entity);
        body && body->initialized && body->body.IsValid() &&
        !world.HasComponent<Components::KinematicBody>(entity)) {
        return true;
    }
    if (const auto* controller = world.GetComponent<Components::CharacterController>(entity);
        controller && controller->initialized && controller->character.IsValid()) {
        return true;
    }
    return false;
}

// Compute WorldTransform = Transform for one entity, bumping Version when the
// bytes change or the entity was never resolved (Version 0: a WorldTransform
// is placed with the entity, before any resolve, and an identity pose would
// otherwise never leave 0). This is the per-entity root computation shared by
// the cached hierarchy (for root nodes) and the flat parallel path; keeping it in one
// place is what guarantees bitwise-identical output across the two paths.
// Returns true when the bytes changed (Version bumped) — the caller owns the
// matching dirty-feed emission (per-entity on the hierarchy path, chunk-batched
// on the flat parallel path), so a bump can never outrun its feed entry.
static_assert(sizeof(Transform) == sizeof(std::array<uint64, 8>), "Node::localSnapshot holds one Transform");

inline bool WriteRootWorldTransform(const Transform& local, WorldTransform& out) {
    if (out.Version == 0u || std::memcmp(&out, &local, Components::kTransformPoseBytes) != 0) {
        out.Position = local.Position;
        out.Basis = local.Basis;
        ++out.Version;
        return true;
    }
    return false;
}

// GE_HIER_PROFILE=1 logs a per-phase decomposition of Update() every
// kProfileLogInterval active frames. The cached path reports entity scanning,
// direct-index construction, CSR rebuilding, and subtree propagation separately.
const bool kProfileEnabled = [] {
    const char* v = std::getenv("GE_HIER_PROFILE");
    return v && v[0] == '1';
}();
constexpr uint32 kProfileLogInterval = 120u;

// Dirty subtrees propagate on the job system from this many up; below it the
// fork costs more than the walk. Subtrees are handed out in chunks of at least
// kMinRootsPerChunk.
constexpr size_t kParallelMinRoots = 256;
constexpr size_t kMinRootsPerChunk = 64;

using ProfileClock = std::chrono::steady_clock;
inline ProfileClock::time_point Mark() { return ProfileClock::now(); }
inline double DeltaMs(ProfileClock::time_point a, ProfileClock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

struct HierarchyProfiler {
    double scanMs = 0.0, indexMs = 0.0, topologyMs = 0.0, propagateMs = 0.0;
    uint32 frames = 0;
    size_t lastNodeCount = 0, lastRootCount = 0, lastEdgeCount = 0;

    void Accumulate(double scan, double index, double topology, double propagate,
                    size_t nodes, size_t roots, size_t edges) {
        scanMs += scan; indexMs += index; topologyMs += topology; propagateMs += propagate;
        lastNodeCount = nodes; lastRootCount = roots; lastEdgeCount = edges;
        if (++frames >= kProfileLogInterval) Log();
    }
    void Log() {
        if (frames == 0) return;
        const double f = static_cast<double>(frames);
        Logger::Log::Info(
            "[HierProfile] cached nodes={} roots={} edges={} | scan={:.3f} "
            "index={:.3f} topology={:.3f} propagate={:.3f} total={:.3f} ms (avg/{} frames)",
            lastNodeCount, lastRootCount, lastEdgeCount,
            scanMs / f, indexMs / f, topologyMs / f, propagateMs / f,
            (scanMs + indexMs + topologyMs + propagateMs) / f, frames);
        scanMs = indexMs = topologyMs = propagateMs = 0.0;
        frames = 0;
    }
};

struct FlatProfiler {
    double detectMs = 0.0, computeMs = 0.0;
    uint32 frames = 0;
    size_t lastNodeCount = 0;

    void Accumulate(double detect, double compute, size_t nodes) {
        detectMs += detect; computeMs += compute;
        lastNodeCount = nodes;
        if (++frames >= kProfileLogInterval) Log();
    }
    void Log() {
        if (frames == 0) return;
        const double f = static_cast<double>(frames);
        Logger::Log::Info(
            "[HierProfile] flat nodes={} | detect={:.3f} compute={:.3f} "
            "total={:.3f} ms (avg/{} frames)",
            lastNodeCount, detectMs / f, computeMs / f,
            (detectMs + computeMs) / f, frames);
        detectMs = computeMs = 0.0;
        frames = 0;
    }
};

HierarchyProfiler g_hierarchyProfiler;
FlatProfiler g_flatProfiler;

// True if any entity carries a Parent whose handle is set. The flat path is
// only safe when this is false (every entity is a genuine root). A set-but-
// dangling parent handle conservatively returns true, routing to the cached
// hierarchy resolve which treats an unresolvable parent as a root.
bool HasAnyValidParent(ECS::World& world) {
    using namespace GameEngine::ECS;
    bool found = false;
    world.Query<Read<Parent>>().IncludeDisabled().Each([&](EntityHandle, const Parent& p) {
        if (p.Entity.IsValid()) found = true;
    });
    return found;
}

} // anonymous namespace

TransformHierarchySystem::TransformHierarchySystem() = default;

TransformHierarchySystem::TransformHierarchySystem(bool forceSerial)
    : m_ForceSerial(forceSerial) {}

TransformHierarchySystem::TransformHierarchySystem(std::shared_ptr<TransformHierarchySlot> slot)
    : m_Slot(std::move(slot)) {
    m_Slot->System = this;
}

TransformHierarchySystem::~TransformHierarchySystem() {
    // A replacement in the same slot may already hold it.
    if (m_Slot && m_Slot->System == this)
        m_Slot->System = nullptr;
}

void TransformHierarchySystem::Update(ECS::World& world, float32 /*deltaTime*/) {
    m_LastTestedNodeCount = 0;
    // Gates pair with the world whose counters produced them.
    if (m_GateWorldId != world.GetWorldId()) {
        m_GateWorldId = world.GetWorldId();
        m_FlatGateValid = false;
        m_ParentGateValid = false;
        m_TransformGateValid = false;
        m_TopologyValid = false;
        m_HasHierarchy = false;
        m_Nodes.clear();
    }
    FindRowsDrawnByTheBlend(world);

    // Every entity with a Transform holds a WorldTransform from creation
    // (RequiredComponents<Transform>, Transform.h): no pass adds it here.
    // A structural change rebuilds the topology only when it changed what the
    // cache describes: the parented entities, their parents, or a root above
    // them that died or moved in storage. Spawning
    // and destroying unparented entities leaves the cache and the flat gate
    // alone, so the flat pass resolves only the chunks those changes stamped.
    // The force-serial seam caches every entity and has no flat pass, so any
    // structural change rebuilds it.
    const std::size_t currentStructuralVersion = world.GetStructuralChangeVersion();
    const uint64 entryVersion = world.GetGlobalSystemVersion();
    const bool structuralChange = m_TopologyValid && m_TopologyStructuralVersion != currentStructuralVersion;
    const bool rebuilt = !m_TopologyValid || HasParentColumnChange(world, entryVersion) ||
                         (structuralChange && (m_ForceSerial || !AreParentedRowsCurrent(world)));
    m_TopologyStructuralVersion = currentStructuralVersion;
    if (rebuilt)
        RebuildTopologyAt(world, entryVersion);

    if (!m_HasHierarchy) {
        const auto tCompute = Mark();
        ResolveFlatParallel(world, FlatScope::AllEntities);
        if (rebuilt)
            m_LastPropagatedNodeCount = m_LastFlatCount;
        if (kProfileEnabled) {
            g_flatProfiler.Accumulate(0.0, DeltaMs(tCompute, Mark()), m_LastFlatCount);
        }
        return;
    }

    // Roots without a Parent component take the flat pass first: their
    // children read the world pose it writes.
    m_ChangedFlatRoots.clear();
    if (!m_ForceSerial)
        ResolveFlatParallel(world, FlatScope::Unparented);
    // Sampled after the flat pass's stamps, so they do not open the late pass. A WorldTransform writer in this
    // wave would race the hierarchy's own writes, so no root move falls between the entry and this sample.
    m_MovedRootGate.LastRunVersion = world.GetGlobalSystemVersion();

    if (rebuilt) {
        const auto tPropagateStart = Mark();
        PropagateRoots(world, m_Roots);
        if (kProfileEnabled) {
            g_hierarchyProfiler.Accumulate(0.0, 0.0, 0.0, DeltaMs(tPropagateStart, Mark()),
                                           m_Nodes.size(), m_Roots.size(), m_ChildIndices.size());
        }
    } else {
        ResolveChangedSubtrees(world);
    }
    PlaceMovedSubtreesAtTheirSteps(world);
}

void TransformHierarchySystem::PlaceMovedSubtreesAtTheirSteps(ECS::World& world) {
    if (!m_DrawnByBlend || world.GetSimulationClock().GetStepsThisFrame() == 0)
        return;
    m_DirtyNodes.clear();
    m_PlacedRootScratch.clear();
    m_DrawnByBlend->VisitMovedEntities([this](ECS::EntityHandle entity) { QueueMovedSubtree(entity); });
    if (m_DirtyNodes.empty())
        return;
    if (!m_PlacedRootScratch.empty()) {
        const auto worldTransformType = ECS::GetComponentTypeId<WorldTransform>();
        world.EmitComponentDirtyBatch(worldTransformType, m_PlacedRootScratch.data(), m_PlacedRootScratch.size());
        world.StampComponentWriteBatch(m_PlacedRootScratch.data(), m_PlacedRootScratch.size(), worldTransformType);
    }
    // With no table, the walk composes every node, a moved row too, from its Transform.
    const StepPoseTable* drawnByBlend = m_DrawnByBlend;
    m_DrawnByBlend = nullptr;
    KeepTopmostDirtyNodes();
    PropagateRoots(world, m_DirtyNodes);
    m_DrawnByBlend = drawnByBlend;
}

void TransformHierarchySystem::QueueMovedSubtree(ECS::EntityHandle entity) {
    const size_t index = FindNodeIndex(entity);
    if (index == SIZE_MAX)
        return;
    Node& node = m_Nodes[index];
    if (node.flatOwned) {
        // The flat pass owns this root's WorldTransform; the stamp after the queue grants this write.
        auto* worldTransform = const_cast<WorldTransform*>(node.worldRead);
        if (WriteRootWorldTransform(*node.local, *worldTransform))
            m_PlacedRootScratch.push_back(entity);
        node.composedWorldVersion = worldTransform->Version;
    }
    m_DirtyNodes.push_back(index);
}

void TransformHierarchySystem::FindRowsDrawnByTheBlend(ECS::World& world) {
    m_StepPoses = StepPoseTable::Find(world);
    m_DrawnByBlend = m_StepPoses && m_StepPoses->HasMovedRows() ? m_StepPoses : nullptr;
}

bool TransformHierarchySystem::IsDrawnByTheBlend(ECS::EntityHandle entity) const {
    return m_DrawnByBlend && m_DrawnByBlend->IsMoved(entity);
}

void TransformHierarchySystem::RebuildTopologyAt(ECS::World& world, uint64 entryVersion) {
    RebuildTopology(world);
    m_TopologyValid = true;
    // The rebuild snapshots all Parent and Transform values present at
    // entry. Any later stamp compares greater on the next update.
    m_ParentGate.LastRunVersion = entryVersion;
    m_ParentGateValid = true;
    m_TransformGate.LastRunVersion = entryVersion;
    m_TransformGateValid = true;
    auto parentedRows = world.Query<ECS::Read<Parent>>();
    parentedRows.IncludeDisabled();
    m_ParentedRowCount = parentedRows.Count();
    m_FlatOwnedRootReads.resize(m_FlatOwnedRoots.size());
}

void TransformHierarchySystem::ResolveMovedRoots(ECS::World& world) {
    m_LastTestedNodeCount = 0;
    m_LastLateReadCount = 0;
    FindRowsDrawnByTheBlend(world);
    // A step can create the first Parent of a world, so with a step pose table the cache is tested also when
    // the world has no hierarchy.
    if (!m_HasHierarchy && !m_StepPoses)
        return;

    struct LatePhysicsGuard {
        TransformHierarchySystem& System;
        LatePhysicsGuard(TransformHierarchySystem& system, const ECS::World& activeWorld)
            : System(system) {
            System.m_ResolvingMovedRoots = true;
            System.m_LatePhysicsActive = PhysicsECS::PhysicsWorldService::TryGet() != nullptr;
            System.m_LateWorld = &activeWorld;
        }
        ~LatePhysicsGuard() {
            System.m_LateWorld = nullptr;
            System.m_LatePhysicsActive = false;
            System.m_ResolvingMovedRoots = false;
        }
    } latePhysicsGuard(*this, world);

    if (!IsCacheCurrentSinceUpdate(world)) {
        if (m_StepPoses && m_GateWorldId == world.GetWorldId())
            RebuildAndPropagateEveryRoot(world);
        return;
    }
    if (!m_HasHierarchy)
        return;

    // A writer reaches a WorldTransform through a write visit or GetComponentForWrite, which stamps its
    // chunk, so only the rows of chunks stamped since the flat pass of Update are read. The roots are
    // disjoint subtrees: no topmost filter is owed.
    m_DirtyNodes.clear();
    auto movedQuery = world.Query<ECS::Read<WorldTransform>>();
    movedQuery.IncludeDisabled();
    movedQuery.Without<Parent>();
    movedQuery.Changed<WorldTransform>(m_MovedRootGate);
    movedQuery.Each([this](ECS::EntityHandle entity, const WorldTransform& worldTransform) {
        ++m_LastLateReadCount;
        RecordMovedRoot(entity, worldTransform);
    });
    // Each child whose pose the step pose table wrote or drew starts a subtree. A child can be recorded
    // twice, and two walks of one subtree would race, so the list is made unique first.
    const size_t movedRootCount = m_DirtyNodes.size();
    if (m_StepPoses) {
        for (const ECS::EntityHandle child : m_StepPoses->GetPlacedChildren()) {
            if (const size_t index = FindNodeIndex(child); index != SIZE_MAX)
                m_DirtyNodes.push_back(index);
        }
    }
    if (m_DirtyNodes.size() > movedRootCount) {
        std::sort(m_DirtyNodes.begin(), m_DirtyNodes.end());
        m_DirtyNodes.erase(std::unique(m_DirtyNodes.begin(), m_DirtyNodes.end()), m_DirtyNodes.end());
        KeepTopmostDirtyNodes();
    }
    if (!m_DirtyNodes.empty())
        PropagateRoots(world, m_DirtyNodes);
}

void TransformHierarchySystem::RebuildAndPropagateEveryRoot(ECS::World& world) {
    // The next Update finds this structural version and the gates at this entry, so it does not rebuild again.
    m_TopologyStructuralVersion = world.GetStructuralChangeVersion();
    RebuildTopologyAt(world, world.GetGlobalSystemVersion());
    if (m_HasHierarchy)
        PropagateRoots(world, m_Roots);
}

void TransformHierarchySystem::RecordMovedRoot(ECS::EntityHandle entity, const WorldTransform& worldTransform) {
    // Recording the Version keeps the next Update from walking this subtree again.
    const size_t index = FindNodeIndex(entity);
    if (index == SIZE_MAX || !m_Nodes[index].flatOwned || m_Nodes[index].composedWorldVersion == worldTransform.Version)
        return;
    m_Nodes[index].composedWorldVersion = worldTransform.Version;
    m_DirtyNodes.push_back(index);
}

bool TransformHierarchySystem::IsCacheCurrentSinceUpdate(ECS::World& world) {
    if (!m_TopologyValid || m_GateWorldId != world.GetWorldId())
        return false;
    const std::size_t structuralVersion = world.GetStructuralChangeVersion();
    const uint64 entryVersion = world.GetGlobalSystemVersion();
    // Update leaves the gate at its entry version, so only a Parent write after its start opens it.
    // The stamps are read before the count: a lost row and a new row leave the count equal.
    if (HasStampedParentEdit(world))
        return false;
    const bool structuralChange = structuralVersion != m_TopologyStructuralVersion;
    // The next Update must see this change again: it can hold a new entity that this test does not find.
    if (m_ForceSerial)
        return !structuralChange || AreNodesCurrent(world);
    if (structuralChange && !AreParentedRowsCurrent(world))
        return false;
    m_TopologyStructuralVersion = structuralVersion;
    m_ParentGate.LastRunVersion = entryVersion;
    return true;
}

void TransformHierarchySystem::ResolveFlatParallel(ECS::World& world, FlatScope scope) {
    using namespace GameEngine::ECS;

    // WorldTransform is bound as a read, so a visit stamps nothing: a chunk
    // gets a write grant only when a row in it changed (see the stamp below).
    auto q = world.Query<Read<Transform>, Read<WorldTransform>>();
    q.IncludeDisabled();
    if (scope == FlatScope::Unparented)
        q.Without<Parent>();

    // Changed<Transform> chunk skip. It is sound because each entity here is a root: its WorldTransform comes from
    // its own Transform only. The gate is the version from before the pass, so a later writer opens it again, and it
    // reads only the Transform column, so the WorldTransform stamps of this pass do not open it.
    if (!m_FlatGateValid) {
        m_FlatGate.LastRunVersion = 0; // see everything once (path transition / first run)
    }
    const uint64 entryVersion = world.GetGlobalSystemVersion();
    q.Changed<Transform>(m_FlatGate);

    // Per-chunk task; each entity writes only its own WorldTransform slot, so
    // chunks never share a write target and no synchronization is needed.
    // ParallelBatchEach fans out via jobSystem->Run + participating Wait, and
    // falls back to a serial BatchEach when the world has no pool.
    //
    // Dirty-feed emission (§5 P2): changed entities are staged in a
    // thread-local scratch and appended once per chunk — the feed lock is
    // taken only for chunks containing actual movers, never per entity. The
    // scratch has no cross-frame or cross-world state (filled and drained
    // within one callback), so world churn can't dangle it.
    //
    // A cached hierarchy root is recorded when its WorldTransform Version
    // differs from the one its children last composed against: this pass's
    // write bumps it, and so does a direct writer's BumpWorldTransform that
    // left the bytes already equal to the local pose. Its subtree then
    // propagates this frame. Each root lives in one chunk, so a task writes
    // only its own roots' composedWorldVersion.
    const bool feedOn = world.IsComponentDirtyFeedEnabledFor(
        ECS::GetComponentTypeId<WorldTransform>());
    const bool recordRoots = scope == FlatScope::Unparented;
    std::atomic<size_t> total{0};
    m_StampScratch.clear();
    q.ParallelBatchEach([this, &total, &world, feedOn, recordRoots](const ECS::EntityHandle* entities,
                                                                    const Transform* locals,
                                                                    const WorldTransform* readWorlds,
                                                                    std::size_t chunkCount) {
        ResolveFlatChunk(world, entities, locals, readWorlds, chunkCount, feedOn, recordRoots);
        total.fetch_add(chunkCount, std::memory_order_relaxed);
    });
    m_LastFlatCount = total.load(std::memory_order_relaxed);
    if (!m_StampScratch.empty()) {
        world.StampComponentWriteBatch(m_StampScratch.data(), m_StampScratch.size(),
                                       ECS::GetComponentTypeId<WorldTransform>());
        m_StampScratch.clear();
    }

    m_FlatGate.LastRunVersion = entryVersion;
    m_FlatGateValid = true;
}

void TransformHierarchySystem::ResolveFlatChunk(ECS::World& world, const ECS::EntityHandle* entities,
                                                const Transform* locals, const WorldTransform* readWorlds,
                                                std::size_t chunkCount, bool feedOn, bool recordRoots) {
    // Written only where WriteRootWorldTransform finds a change; the stamp
    // after the pass grants exactly those chunks, as GetComponentForWrite would.
    WorldTransform* worlds = const_cast<WorldTransform*>(readWorlds);
    thread_local std::vector<ECS::EntityHandle> tl_ChangedScratch;
    thread_local std::vector<size_t> tl_ChangedRoots;
    tl_ChangedScratch.clear();
    tl_ChangedRoots.clear();
    std::size_t firstChangedRow = chunkCount;
    for (std::size_t row = 0; row < chunkCount; ++row) {
        if (!IsDrawnByTheBlend(entities[row]) && WriteRootWorldTransform(locals[row], worlds[row])) {
            firstChangedRow = std::min(firstChangedRow, row);
            if (feedOn)
                tl_ChangedScratch.push_back(entities[row]);
        }
        if (!recordRoots)
            continue;
        const size_t node = FindNodeIndex(entities[row]);
        if (node == SIZE_MAX || m_Nodes[node].composedWorldVersion == worlds[row].Version)
            continue;
        m_Nodes[node].composedWorldVersion = worlds[row].Version;
        tl_ChangedRoots.push_back(node);
    }
    if (!tl_ChangedScratch.empty())
        world.EmitComponentDirtyBatch(ECS::GetComponentTypeId<WorldTransform>(),
                                      tl_ChangedScratch.data(), tl_ChangedScratch.size());
    if (firstChangedRow == chunkCount && tl_ChangedRoots.empty())
        return;
    std::lock_guard lock(m_FlatPassMutex);
    // One entity names its chunk for the stamp.
    if (firstChangedRow < chunkCount)
        m_StampScratch.push_back(entities[firstChangedRow]);
    m_ChangedFlatRoots.insert(m_ChangedFlatRoots.end(), tl_ChangedRoots.begin(), tl_ChangedRoots.end());
}

bool TransformHierarchySystem::AreParentedRowsCurrent(ECS::World& world) {
    auto parentedRows = world.Query<ECS::Read<Parent>>();
    parentedRows.IncludeDisabled();
    return parentedRows.Count() == m_ParentedRowCount && AreFlatOwnedRootsCurrent(world);
}

bool TransformHierarchySystem::AreFlatOwnedRootsCurrent(const ECS::World& world) {
    m_LastTestedNodeCount += m_FlatOwnedRoots.size();
    world.GetComponentsBatch<Transform, WorldTransform>(m_FlatOwnedRoots, std::span{m_FlatOwnedRootReads});
    const size_t firstRoot = m_Nodes.size() - m_FlatOwnedRoots.size();
    for (size_t root = 0; root < m_FlatOwnedRoots.size(); ++root) {
        const auto [local, worldTransform] = m_FlatOwnedRootReads[root];
        const Node& node = m_Nodes[firstRoot + root];
        if (local != node.local || worldTransform != node.worldRead)
            return false;
    }
    return true;
}

bool TransformHierarchySystem::AreNodesCurrent(const ECS::World& world) {
    for (const Node& node : m_Nodes) {
        ++m_LastTestedNodeCount;
        if (!world.IsValid(node.entity))
            return false;
        if (world.GetComponent<Transform>(node.entity) != node.local ||
            world.GetComponent<WorldTransform>(node.entity) != node.worldRead)
            return false;
    }
    return true;
}

bool TransformHierarchySystem::HasParentColumnChange(ECS::World& world,
                                                     uint64 entryVersion) {
    if (!m_ParentGateValid)
        m_ParentGate.LastRunVersion = 0;
    const bool changed = HasStampedParentEdit(world);
    m_ParentGate.LastRunVersion = entryVersion;
    m_ParentGateValid = true;
    return changed;
}

bool TransformHierarchySystem::HasStampedParentEdit(ECS::World& world) {
    auto parentedRows = world.Query<ECS::Read<Parent>>();
    parentedRows.IncludeDisabled();
    return parentedRows.ColumnChangedSince<Parent>(m_ParentGate) &&
           (m_ForceSerial || !RefreshStampedRows(world));
}

bool TransformHierarchySystem::RefreshStampedRows(ECS::World& world) {
    using namespace GameEngine::ECS;

    bool allRefreshed = true;
    auto stampedRows = world.Query<Read<Parent>, Optional<Transform>, Optional<WorldTransform>>();
    stampedRows.IncludeDisabled();
    stampedRows.Changed<Parent>(m_ParentGate);
    stampedRows.Each([this, &allRefreshed](EntityHandle entity, const Parent& parent, const Transform* local,
                                           const WorldTransform* worldTransform) {
        allRefreshed = RefreshNode(entity, parent.Entity, local, worldTransform) && allRefreshed;
    });
    return allRefreshed;
}

bool TransformHierarchySystem::RefreshNode(ECS::EntityHandle entity, ECS::EntityHandle parent,
                                           const Transform* local, const WorldTransform* worldTransform) {
    ++m_LastTestedNodeCount;
    const size_t index = FindNodeIndex(entity);
    // Version 0: the component is new, and no Transform edit leads a walk to it.
    if (index == SIZE_MAX || !local || !worldTransform || worldTransform->Version == 0u)
        return false;
    Node& node = m_Nodes[index];
    // A parent that did not resolve at the rebuild can resolve now.
    const bool parentUnresolved = parent.IsValid() && m_ResolvedParent[index] == SIZE_MAX;
    if (node.flatOwned || node.parentEntity != parent || parentUnresolved)
        return false;
    node.local = local;
    node.world = const_cast<WorldTransform*>(worldTransform);
    node.worldRead = worldTransform;
    return true;
}

size_t TransformHierarchySystem::FindNodeIndex(ECS::EntityHandle entity) const {
    if (entity.Index >= m_NodeIndexByEntityIndex.size())
        return SIZE_MAX;
    const uint32 nodeIndex = m_NodeIndexByEntityIndex[entity.Index];
    if (nodeIndex != std::numeric_limits<uint32>::max() &&
        nodeIndex < m_Nodes.size() && m_Nodes[nodeIndex].entity == entity) {
        return static_cast<size_t>(nodeIndex);
    }
    return SIZE_MAX;
}

void TransformHierarchySystem::AddNode(ECS::EntityHandle entity, const Transform& local,
                                       const WorldTransform& worldTransform, ECS::EntityHandle parent) {
    Node node{};
    node.entity = entity;
    node.local = &local;
    // Propagation writes through this pointer only where the pose changes,
    // and PropagateRoots stamps exactly those entities.
    node.world = const_cast<WorldTransform*>(&worldTransform);
    node.worldRead = &worldTransform;
    node.parentEntity = parent;
    std::memcpy(node.localSnapshot.data(), &local, sizeof(Transform));
    m_Nodes.push_back(node);
}

bool TransformHierarchySystem::HasDirtyAncestor(size_t index) {
    // Climb until a dirty node, a node already resolved this pass, or the
    // root; every clean node passed on the way gets the same answer.
    bool covered = false;
    m_CoverPath.clear();
    for (size_t up = m_ResolvedParent[index]; up != SIZE_MAX; up = m_ResolvedParent[up]) {
        if (m_DirtyPassByNode[up] == m_DirtyPass) {
            covered = true;
            break;
        }
        if (m_CoveredPassByNode[up] == m_DirtyPass) {
            covered = m_CoveredByNode[up] != 0u;
            break;
        }
        m_CoverPath.push_back(up);
    }
    for (size_t node : m_CoverPath) {
        m_CoveredPassByNode[node] = m_DirtyPass;
        m_CoveredByNode[node] = covered ? 1u : 0u;
    }
    return covered;
}

void TransformHierarchySystem::KeepTopmostDirtyNodes() {
    // A dirty node under a dirty ancestor is covered by the ancestor's walk. What is left are disjoint
    // subtrees, which is what lets them propagate concurrently.
    if (++m_DirtyPass == 0) {
        std::fill(m_DirtyPassByNode.begin(), m_DirtyPassByNode.end(), 0u);
        std::fill(m_CoveredPassByNode.begin(), m_CoveredPassByNode.end(), 0u);
        m_DirtyPass = 1;
    }
    for (size_t index : m_DirtyNodes)
        m_DirtyPassByNode[index] = m_DirtyPass;
    std::erase_if(m_DirtyNodes, [this](size_t index) { return HasDirtyAncestor(index); });
}

void TransformHierarchySystem::AddFlatOwnedRoots(ECS::World& world) {
    const size_t holders = m_Nodes.size();
    for (size_t index = 0; index < holders; ++index) {
        const ECS::EntityHandle parent = m_Nodes[index].parentEntity;
        if (!parent.IsValid() || FindNodeIndex(parent) != SIZE_MAX || !world.IsValid(parent))
            continue;
        // A parent with a Parent component of its own is a holder already, or
        // has no Transform; either way it is not a flat-owned root.
        if (world.GetComponent<Parent>(parent))
            continue;
        const Transform* local = world.GetComponent<Transform>(parent);
        const WorldTransform* worldTransform = world.GetComponent<WorldTransform>(parent);
        if (!local || !worldTransform)
            continue; // the child is re-rooted with a warning when the CSR resolves
        Node node{};
        node.entity = parent;
        node.local = local;
        node.worldRead = worldTransform;
        node.flatOwned = true;
        node.composedWorldVersion = worldTransform->Version;
        std::memcpy(node.localSnapshot.data(), local, sizeof(Transform));
        if (parent.Index >= m_NodeIndexByEntityIndex.size())
            m_NodeIndexByEntityIndex.resize(static_cast<size_t>(parent.Index) + 1,
                                            std::numeric_limits<uint32>::max());
        m_NodeIndexByEntityIndex[parent.Index] = static_cast<uint32>(m_Nodes.size());
        m_Nodes.push_back(node);
        m_FlatOwnedRoots.push_back(parent);
    }
}

size_t TransformHierarchySystem::PropagateSubtree(size_t rootIndex, std::vector<size_t>& stack,
                                                  std::vector<ECS::EntityHandle>& changed) {
    if (rootIndex >= m_Nodes.size())
        return 0;

    // Adjacent mesh parts often share a local pose. The parent is settled for this walk.
    size_t composedParent = SIZE_MAX;
    const Transform* composedLocal = nullptr;
    WorldTransform next;
    size_t visited = 0;
    stack.clear();
    stack.push_back(rootIndex);
    while (!stack.empty()) {
        const size_t index = stack.back();
        stack.pop_back();

        Node& node = m_Nodes[index];
        const size_t parentIndex = m_ResolvedParent[index];
        // Leave simulated physics and character children at their physics-written WorldTransforms in the late pass.
        const bool skipPhysicsChild = m_ResolvingMovedRoots && m_LatePhysicsActive && m_LateWorld != nullptr &&
                                      parentIndex != SIZE_MAX && node.world != nullptr && node.world->Version > 0u &&
                                      IsPhysicsInterpolatedInLate(*m_LateWorld, node.entity);
        // The step pose blend draws a moved row: a root's WorldTransform itself, a child's local pose, which
        // composes here under the parent's drawn pose.
        const Transform* drawnLocal = m_DrawnByBlend ? m_DrawnByBlend->FindDrawnLocal(node.entity) : nullptr;
        if (!skipPhysicsChild) {
            if (parentIndex != SIZE_MAX) {
                const Transform& local = drawnLocal ? *drawnLocal : *node.local;
                if (parentIndex != composedParent || !Mathematics::SameBits(local, *composedLocal)) {
                    Components::ComposeWorldPose(*m_Nodes[parentIndex].worldRead, local, next);
                    composedParent = parentIndex;
                    composedLocal = &local;
                }
                if (node.world->Version == 0u ||
                    std::memcmp(node.world, &next, Components::kTransformPoseBytes) != 0) {
                    node.world->Position = next.Position;
                    node.world->Basis = next.Basis;
                    ++node.world->Version;
                    changed.push_back(node.entity);
                }
            } else if (!drawnLocal && !node.flatOwned && WriteRootWorldTransform(*node.local, *node.world)) {
                changed.push_back(node.entity);
            }
        }
        ++visited;

        // Reverse insertion preserves the cached child order during the LIFO
        // walk while avoiding recursion depth limits on very deep scenes.
        for (size_t cursor = m_ChildOffsets[index + 1];
             cursor > m_ChildOffsets[index]; --cursor) {
            stack.push_back(m_ChildIndices[cursor - 1]);
        }
    }
    return visited;
}

void TransformHierarchySystem::PropagateRootChunk(std::span<const size_t> roots, size_t begin, size_t end,
                                                  size_t chunk) {
    m_ChunkChanged[chunk].clear();
    size_t visited = 0;
    for (size_t r = begin; r < end; ++r)
        visited += PropagateSubtree(roots[r], m_ChunkStacks[chunk], m_ChunkChanged[chunk]);
    m_ChunkVisited[chunk] = visited;
}

void TransformHierarchySystem::PropagateRoots(ECS::World& world, std::span<const size_t> roots) {
    const auto worldTransformType = ECS::GetComponentTypeId<WorldTransform>();
    JobSystem::WorkStealingThreadPool* js = m_ForceSerial ? nullptr : world.GetJobSystem();
    size_t visited = 0;
    m_StampScratch.clear();
    if (!js || roots.size() < kParallelMinRoots) {
        m_ChunkStacks.resize(std::max<size_t>(m_ChunkStacks.size(), 1));
        for (size_t root : roots)
            visited += PropagateSubtree(root, m_ChunkStacks[0], m_StampScratch);
    } else {
        // The roots' subtrees are disjoint, so each chunk writes only its own
        // nodes; the shared CSR and the parents' world matrices are read-only.
        const size_t workers = std::max<size_t>(1, js->GetWorkerCount());
        const size_t chunkSize =
            std::max(kMinRootsPerChunk, (roots.size() + workers * 4 - 1) / (workers * 4));
        const size_t chunkCount = (roots.size() + chunkSize - 1) / chunkSize;
        if (m_ChunkStacks.size() < chunkCount) {
            m_ChunkStacks.resize(chunkCount);
            m_ChunkChanged.resize(chunkCount);
            m_ChunkVisited.resize(chunkCount);
        }
        const auto propagateChunk = [this, roots, chunkSize](size_t c) {
            const size_t begin = c * chunkSize;
            PropagateRootChunk(roots, begin, std::min(roots.size(), begin + chunkSize), c);
        };
        JobSystem::ParallelFor(js, chunkCount, propagateChunk);
        for (size_t c = 0; c < chunkCount; ++c) {
            visited += m_ChunkVisited[c];
            m_StampScratch.insert(m_StampScratch.end(), m_ChunkChanged[c].begin(),
                                  m_ChunkChanged[c].end());
        }
    }
    m_LastPropagatedNodeCount = visited;

    if (m_StampScratch.empty())
        return;
    world.EmitComponentDirtyBatch(worldTransformType, m_StampScratch.data(), m_StampScratch.size());
    // Cached-node writes go through pointers captured at rebuild, outside any
    // query visit, so only this stamp grants the WorldTransform column that
    // Changed<WorldTransform> consumers filter on.
    world.StampComponentWriteBatch(m_StampScratch.data(), m_StampScratch.size(), worldTransformType);
    m_StampScratch.clear();
}

void TransformHierarchySystem::RebuildTopology(ECS::World& world) {
    using namespace GameEngine::ECS;

    ++m_TopologyBuildCount;
    m_LastPropagatedNodeCount = 0;
    m_HasHierarchy = m_ForceSerial || HasAnyValidParent(world);
    m_FlatGateValid = false;

    m_Nodes.clear();
    m_FlatOwnedRoots.clear();
    m_NodeIndexByEntityIndex.clear();
    if (!m_HasHierarchy) {
        m_ResolvedParent.clear();
        m_ChildOffsets.clear();
        m_ChildIndices.clear();
        m_Roots.clear();
        return;
    }

    // The cached nodes: every entity under the test seam, otherwise only the
    // Parent-holders plus the roots above them, which the flat pass owns. The
    // gather reads WorldTransform, so a rebuild stamps only what propagation changes.
    if (m_ForceSerial) {
        auto q = world.Query<Read<Transform>, Read<WorldTransform>, Optional<Parent>>();
        q.IncludeDisabled();
        q.Each([this](EntityHandle entity, const Transform& local, const WorldTransform& worldTransform,
                      const Parent* parent) {
            AddNode(entity, local, worldTransform, parent ? parent->Entity : EntityHandle{});
        });
    } else {
        auto q = world.Query<Read<Transform>, Read<WorldTransform>, Read<Parent>>();
        q.IncludeDisabled();
        q.Each([this](EntityHandle entity, const Transform& local, const WorldTransform& worldTransform,
                      const Parent& parent) { AddNode(entity, local, worldTransform, parent.Entity); });
    }

    size_t maxEntityIndex = 0;
    for (const Node& node : m_Nodes)
        maxEntityIndex = std::max(maxEntityIndex, static_cast<size_t>(node.entity.Index));
    m_NodeIndexByEntityIndex.assign(
        m_Nodes.empty() ? 0 : maxEntityIndex + 1,
        std::numeric_limits<uint32>::max());
    for (size_t index = 0; index < m_Nodes.size(); ++index) {
        m_NodeIndexByEntityIndex[m_Nodes[index].entity.Index] =
            static_cast<uint32>(index);
    }
    if (!m_ForceSerial)
        AddFlatOwnedRoots(world);
    const size_t nodeCount = m_Nodes.size();

    m_ResolvedParent.assign(nodeCount, SIZE_MAX);
    for (size_t index = 0; index < nodeCount; ++index) {
        const EntityHandle parent = m_Nodes[index].parentEntity;
        if (!parent.IsValid())
            continue;
        const size_t parentIndex = FindNodeIndex(parent);
        if (parentIndex != SIZE_MAX) {
            m_ResolvedParent[index] = parentIndex;
        } else {
            Logger::Log::Warning(
                "TransformHierarchySystem: parent entity {} for child {} missing Transform; treating child as root",
                parent.ToString(), m_Nodes[index].entity.ToString());
        }
    }

    // Break one edge in every cycle so the cached graph is a forest. This is
    // performed only during topology rebuild and makes all later dirty walks
    // iterative, bounded, and deterministic.
    m_TopologyState.assign(nodeCount, 0u);
    m_TraversalStack.clear();
    for (size_t start = 0; start < nodeCount; ++start) {
        if (m_TopologyState[start] != 0u)
            continue;
        size_t cursor = start;
        m_TraversalStack.clear();
        while (cursor != SIZE_MAX && m_TopologyState[cursor] == 0u) {
            m_TopologyState[cursor] = 1u;
            m_TraversalStack.push_back(cursor);
            cursor = m_ResolvedParent[cursor];
        }
        if (cursor != SIZE_MAX && m_TopologyState[cursor] == 1u) {
            Logger::Log::Error(
                "TransformHierarchySystem: cycle detected involving entity {}; treating it as a root",
                m_Nodes[cursor].entity.ToString());
            m_ResolvedParent[cursor] = SIZE_MAX;
        }
        for (size_t index : m_TraversalStack)
            m_TopologyState[index] = 2u;
    }

    m_ChildOffsets.assign(nodeCount + 1, 0);
    for (size_t index = 0; index < nodeCount; ++index) {
        const size_t parentIndex = m_ResolvedParent[index];
        if (parentIndex != SIZE_MAX)
            ++m_ChildOffsets[parentIndex + 1];
    }
    for (size_t index = 0; index < nodeCount; ++index)
        m_ChildOffsets[index + 1] += m_ChildOffsets[index];

    m_ChildIndices.resize(m_ChildOffsets[nodeCount]);
    m_TraversalStack.assign(m_ChildOffsets.begin(), m_ChildOffsets.end() - 1);
    for (size_t index = 0; index < nodeCount; ++index) {
        const size_t parentIndex = m_ResolvedParent[index];
        if (parentIndex != SIZE_MAX)
            m_ChildIndices[m_TraversalStack[parentIndex]++] = index;
    }

    m_Roots.clear();
    for (size_t index = 0; index < nodeCount; ++index) {
        if (m_ResolvedParent[index] == SIZE_MAX)
            m_Roots.push_back(index);
    }

    m_DirtyPassByNode.assign(nodeCount, 0u);
    m_CoveredPassByNode.assign(nodeCount, 0u);
    m_CoveredByNode.assign(nodeCount, 0u);
    m_DirtyPass = 0;
}

void TransformHierarchySystem::ResolveChangedSubtrees(ECS::World& world) {
    using namespace GameEngine::ECS;

    const auto tDetectStart = Mark();
    const uint64 entryVersion = world.GetGlobalSystemVersion();
    auto q = world.Query<Read<Transform>>();
    q.IncludeDisabled();
    if (!m_ForceSerial)
        q.With<Parent>(); // entities without one resolved on the flat pass
    if (!m_TransformGateValid)
        m_TransformGate.LastRunVersion = 0;
    q.Changed<Transform>(m_TransformGate);

    m_DirtyNodes.clear();
    q.Each([&](EntityHandle entity, const Transform& local) {
        const size_t index = FindNodeIndex(entity);
        if (index == SIZE_MAX)
            return;
        Node& node = m_Nodes[index];
        if (std::memcmp(node.localSnapshot.data(), &local, sizeof(Transform)) == 0)
            return;
        std::memcpy(node.localSnapshot.data(), &local, sizeof(Transform));
        m_DirtyNodes.push_back(index);
    });
    m_TransformGate.LastRunVersion = entryVersion;
    m_TransformGateValid = true;
    m_DirtyNodes.insert(m_DirtyNodes.end(), m_ChangedFlatRoots.begin(), m_ChangedFlatRoots.end());
    const auto tFilterStart = Mark();

    m_LastPropagatedNodeCount = 0;
    if (m_DirtyNodes.empty())
        return;

    KeepTopmostDirtyNodes();
    const size_t topmostCount = m_DirtyNodes.size();
    const auto tPropagateStart = Mark();

    PropagateRoots(world, m_DirtyNodes);

    if (kProfileEnabled) {
        const auto tEnd = Mark();
        g_hierarchyProfiler.Accumulate(
            DeltaMs(tDetectStart, tFilterStart),
            DeltaMs(tFilterStart, tPropagateStart),
            0.0,
            DeltaMs(tPropagateStart, tEnd),
            m_Nodes.size(), topmostCount,
            m_LastPropagatedNodeCount);
    }
}

} } // namespace GameEngine::Engine::Renderer
