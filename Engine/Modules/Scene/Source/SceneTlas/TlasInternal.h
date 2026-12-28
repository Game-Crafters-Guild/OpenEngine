#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <tuple>
#include <vector>

#include "AssetCore/GUID.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"

#include "ECS/ChangeFilter.h"
#include "ECS/Entity.h"
#include "ECSModules/Rendering/Systems/RenderExtractionSystem.h"
#include "JobSystem/TaskHandle.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Ray.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/WorldBounds.h"
#include "Mathematics/WorldPosition.h"
#include "Mathematics/WorldRay.h"
#include "Scene/SceneTlas.h"
#include "TlasChangeLog.h"
#include "Types/Fnv1a.h"
#include "Types/InlineVector.h"
#include "Types/Types.h"

namespace GameEngine::ECS { class World; }

namespace GameEngine::Scene::Internal
{

using Mathematics::AABB;
using Mathematics::Vector3;
using Mathematics::Vector3Int;

constexpr uint32 kLeafCapacity   = 4u;       // max leaves per BVH leaf node
constexpr uint32 kSahBins        = 16u;
constexpr uint32 kMaxStackDepth  = 128u;     // tree depth ceiling for traversal stack
// The deepest leaf node that an in-place insert may make. A deeper insert marks its sector for a
// rebuild, so the traversal stack (kMaxStackDepth) keeps a margin of half its size.
constexpr uint32 kMaxPatchedDepth = kMaxStackDepth / 2u;

// Meters along each axis of one sector: the engine's world sector, the GPU instance's sector.
constexpr float32 kSectorMeters = static_cast<float32>(Mathematics::kWorldSectorSize);
// Meters from a sector's anchor to each face of its cell, in double.
constexpr double kHalfSectorMeters = 0.5 * Mathematics::kWorldSectorSize;

// The most sectors one entity replicates into: 8 x 8 sectors for a flat box, 4 x 4 x 4 for a cube.
// A box over the cap has no leaf in a sector: it goes into the list of oversize instances.
constexpr uint32 kMaxReplicaSectors = 64u;

// Replica-set hysteresis: while an entity's box moved less than this fraction of a sector (102.4 m) on
// every axis since its replica set was taken, the set keeps its sectors and gains each new one while
// that union holds at most kMaxReplicaSectors; else the set is the sectors that the box overlaps now.
constexpr float32 kReplicaHysteresisFraction = 0.10f;

// A box in the frame of one sector: Local is relative to the sector's anchor,
// WorldPosition::FromSector(Sector, {}), the center of the sector's cell.
struct SectorBox
{
    Vector3Int Sector{};
    AABB       Local{};
};

// The hash of a sector key for the maps and sets keyed by sector: Hashing::HashCombine of the three
// axes, each as its 32 bits.
struct SectorKeyHash
{
    uint64 operator()(const Vector3Int& key) const noexcept
    {
        const uint64 hash = Hashing::HashCombine(static_cast<uint32>(key.x), static_cast<uint32>(key.y));
        return Hashing::HashCombine(hash, static_cast<uint32>(key.z));
    }
};

// Hot fields packed at front (Bounds + child indices) for cache-friendly
// non-leaf descent. Cold fields (FirstLeaf, LeafCount, SplitAxis) at back.
// Bounds is in the frame of the sector that owns the tree.
struct TlasNode
{
    AABB   Bounds;            // 24 B — hot
    uint32 Left      = 0u;    // child node index (0 if leaf)
    uint32 Right     = 0u;
    uint32 Parent    = 0u;    // for refit propagation; ~0u at root
    uint32 FirstLeaf = 0u;    // index into SectorState::Leaves; valid only when LeafCount > 0
    uint32 LeafCount = 0u;    // 0 == internal
    uint8  SplitAxis = 0u;
    uint8  _pad[3]   = {};
};

struct TlasLeaf
{
    GameEngine::ECS::EntityHandle Entity{};
    AABB                          Bounds{};               // in the frame of OwningSector
    Rendering::RenderLayerMask    LayerMask        = Rendering::RenderLayerMask::All();
    uint8                         InstanceMask     = 0xFFu;
    uint8                         _pad             = 0u;
    uint32                        CachedXfVersion  = 0u;  // last-seen WorldTransform.Version
    uint32                        Model            = 0u;  // ModelKeyOf the last-seen MeshRenderer
    uint32                        ParentNode       = 0u;  // owning leaf-node index in SectorState::Nodes
    Vector3Int                    OwningSector{};         // the sector that hosts this replica
};

// The instance mask of a leaf: the low eight bits of its render layers.
inline uint8 InstanceMaskOf(Rendering::RenderLayerMask layers)
{
    return static_cast<uint8>(layers.Bits & 0xFFu);
}

// The model of `renderer` in 32 bits, and in the lowest one whether it is bound. A mesh that takes another model, or
// that arrives where a recorded box stood for it, changes what a ray hits, also when the box stays the same.
inline uint32 ModelKeyOf(const Components::MeshRenderer& renderer)
{
    const GUID model = renderer.modelAssetGuid.ToGuid();
    uint64 halves[2];
    static_assert(sizeof(halves) == GUID::kSize);
    std::memcpy(halves, model.GetData().data(), sizeof(halves));
    const uint64 hash = Hashing::HashCombine(halves[0], halves[1]);
    const uint32 key = static_cast<uint32>(hash ^ (hash >> 32));
    return (key & ~1u) | (renderer.meshGpuHandleId != 0u ? 1u : 0u);
}

// Per-sector BVH state: the primary sector (0,0,0) is inline in SceneTlasImpl, the others are in its
// Sectors map. An in-place remove (TlasPatch.cpp) leaves dead slots that no node references until the
// next rebuild. Leaves is empty only when the sector holds no entity.
struct SectorState
{
    std::vector<TlasNode>                                    Nodes;
    std::vector<TlasLeaf>                                    Leaves;
    FastHashMap<GameEngine::ECS::EntityHandle, uint32, GameEngine::ECS::EntityHandleHash> EntityToLeaf;
    // Dead slots of Nodes since the last build.
    uint32                                                   DeadNodes = 0u;
    // In-place inserts and removes since the last build (BuildFromLeaves), for the edit bound
    // (TlasPatch.cpp).
    uint32                                                   PatchEditsSinceBuild = 0u;
    // The sum of the inner nodes' surface areas, kept where a node's box is written, and that sum at
    // the last build. Their ratio measures the drift that refits and patches give the tree.
    float64                                                  InnerArea = 0.0;
    float64                                                  InnerAreaAtBuild = 0.0;
    // SceneTlasImpl::EmptiedSectorStamp when a removal last emptied this sector: a larger stamp is a
    // later emptying. A routing pass keeps the empty sectors with the largest stamps.
    uint64                                                   EmptiedStamp = 0u;

    // Refit scratch, kept across calls: the leaves queued for refit, and RefitDirty's visited
    // bitmap and recomputed leaf nodes for its ancestor walk.
    std::vector<uint32>                                      DirtyLeavesScratch;
    std::vector<uint32>                                      LeafSeenThisSyncScratch;
    std::vector<uint32>                                      DirtyLeafNodesScratch;
};

// A node of the tree over the occupied sectors: the inclusive box of its sector keys. A leaf holds one
// sector (FirstChild 0; Sector indexes TopLevel::Sectors); an inner node's children are at FirstChild
// and FirstChild + 1.
struct TopLevelNode
{
    Vector3Int Min{};
    Vector3Int Max{};
    uint32     FirstChild = 0u;
    uint32     Sector     = 0u;
};

struct OccupiedSector
{
    Vector3Int         Key{};
    const SectorState* State = nullptr;
};

// The tree over the sectors that hold a leaf, about two nodes per sector. Only the reconcile changes
// which sectors hold a leaf, so it rebuilds this tree (BuildTopLevel). No nodes: no sector holds a leaf.
struct TopLevel
{
    std::vector<TopLevelNode>   Nodes;
    std::vector<OccupiedSector> Sectors;
};

// Feed-snapshot dedup stamp (refit S1.a): one slot per entity INDEX, keyed
// on the full 32-bit id so a recycled index with a new version mismatches
// and is processed, never skipped (invariant I7). Generation bump replaces
// per-call clears; Generation 0 is reserved as "never stamped".
struct DedupStamp
{
    uint32 Generation = 0u;
    GameEngine::ECS::EntityHandle Entity;
};

// The version that a new tree starts from, above every version that an earlier tree reaches: a version that a reader
// kept from one tree is never taken for one of another.
uint64 FirstVersionOfATree();

// All state of one SceneTlas. PrimarySector holds sector (0,0,0), [-512, 512)^3 under
// WorldPosition::ToSector, and Sectors the rest; each replica's leaf lives in its sector, and
// EntityToSectors lists each entity's sectors so despawn and migration scan no other sector.
struct SceneTlasImpl
{
    mutable std::shared_mutex                                Mutex;

    // Hot path's most common sector. Stored inline so single-sector worlds
    // hit it without a hash probe; non-(0,0,0) sectors live in the map.
    SectorState                                              PrimarySector;

    // Sectors other than (0,0,0). Each state is on the heap: an insert or an erase moves the map's
    // entries but not the states, so a `SectorState*` taken under `Mutex` stays valid.
    FastHashMap<Vector3Int, std::unique_ptr<SectorState>, SectorKeyHash> Sectors;

    // The tree over the occupied sectors, which chooses the sectors of every query.
    TopLevel                                                 Top;

    // Per-entity replica set: one entry for every entity in the tree, and an empty set for an entity
    // in the oversize list. Four inline keys cover an entity that crosses at most two sector planes.
    using ReplicaSet = InlineVector<Vector3Int, 4>;
    FastHashMap<GameEngine::ECS::EntityHandle, ReplicaSet, GameEngine::ECS::EntityHandleHash> EntityToSectors;

    // The oversize instances: a box over kMaxReplicaSectors, with its box in its home sector's frame
    // (OwningSector). Every query tests each entry. OversizeIndex maps an entity to its entry.
    std::vector<TlasLeaf>                                    Oversize;
    FastHashMap<GameEngine::ECS::EntityHandle, uint32, GameEngine::ECS::EntityHandleHash> OversizeIndex;

    // Per-entity box taken when the current replica set was computed: the hysteresis reference
    // (kReplicaHysteresisFraction).
    FastHashMap<GameEngine::ECS::EntityHandle, SectorBox, GameEngine::ECS::EntityHandleHash> EntityStableAabb;

    // Refit-fast-path scratch (SyncEntities, S1.a): dedup stamps sized to
    // the world's live entity-index bound (grown on demand — never eagerly
    // to the 2^20 handle-space bound), the surviving candidate list in
    // first-occurrence order, and the per-wave generation.
    std::vector<DedupStamp>                                  DedupStamps;
    std::vector<GameEngine::ECS::EntityHandle>               DedupScratch;
    uint32                                                   DedupGeneration = 0u;

    // S1b batched-resolve scratch: one entry per deduped candidate, filled
    // by World::GetComponentsBatch under a single worldMutex shared-lock
    // hold. nullptr WorldTransform doubles as the dead/absent skip.
    using ResolvedComponents = std::tuple<const Components::WorldTransform*,
                                          const Components::LocalBounds*,
                                          const Components::MeshRenderer*>;
    std::vector<ResolvedComponents>                          ResolvedScratch;

    // What the refit and the reconcile body need of one renderable: its transform version, its box in
    // its home sector's frame, and its MeshRenderer's render layers and model (ModelKeyOf). The reader
    // of the components derives it, so neither reads the ECS.
    struct RefitInput
    {
        GameEngine::ECS::EntityHandle Entity{};
        uint32                        Version = 0u;
        SectorBox                     Bounds{};
        Rendering::RenderLayerMask    Layers = Rendering::RenderLayerMask::All();
        uint32                        Model = 0u;
    };
    // The refit core's input: SyncEntities fills it directly; RequestCurrent's
    // job swaps its snapshot in.
    std::vector<RefitInput>                                  RefitCandidates;

    // The refit's candidates whose sector set or render layers change, in candidate order: the refit
    // routes them after its leaf phase and edits the trees of the sectors they touch in place.
    std::vector<RefitInput>                                  RouteScratch;

    // Per-chunk scratch of the parallel leaf phase, kept across frames. After the join, the Dirty
    // (sector, leaf) pairs go into each sector's DirtyLeavesScratch and the Routed entries into
    // RouteScratch, in chunk order.
    struct RefitChunkScratch
    {
        std::vector<std::pair<SectorState*, uint32>> Dirty;
        std::vector<RefitInput>                       Routed;
        std::vector<SectorBox>                        Changed; // for the change log: at most one box more than it holds
        uint64                                        OversizeRefits = 0u;
        bool                                          MissesEntity = false; // a candidate of the chunk is not in the tree
    };
    std::vector<RefitChunkScratch>                           ChunkScratch;

    // Test seam: force the fork to exactly N chunks (bypasses the
    // auto-serial threshold; 1 = pinned serial, 0 = auto).
    uint32                                                   ForcedParallelChunks = 0u;
    // Diagnostic: SyncEntities calls that actually forked.
    uint64                                                   ParallelForkCount = 0u;
    // Diagnostics: leaves refit by any path, reconciles run, records that the reconcile body
    // (ReconcileRecord) routed into sectors, and records that RequestCurrent gathered for a reconcile.
    uint64                                                   RefitLeafCount = 0u;
    uint64                                                   ReconcileCount = 0u;
    uint64                                                   RoutedRecordCount = 0u;
    uint64                                                   GatheredRecordCount = 0u;
    // Diagnostic: sectors that RebuildCostliestSector rebuilt.
    uint64                                                   CostRebuildCount = 0u;
    // True when RebuildCostliestSector left another sector over the cost bound: a request that finds no
    // change then runs one cost rebuild. Written under the unique lock; RequestCurrent reads it with no lock.
    std::atomic<bool>                                        CostRebuildPending{false};
    // Removals that emptied a sector: the source of SectorState::EmptiedStamp.
    uint64                                                   EmptiedSectorStamp = 0u;
    // SceneTlas::Version. Written under the unique lock; read without a lock.
    std::atomic<uint64>                                      Version{FirstVersionOfATree()};
    // The boxes that the last versions changed, for SceneTlas::HasChangedIn.
    TlasChangeLog                                            Changes{Version.load(std::memory_order_relaxed)};
    // The version that the change in progress makes.
    uint64 NextVersion() const { return Version.load(std::memory_order_relaxed) + 1u; }

    // The boxes of SetRecordedBounds by entity, and the entities whose box changed since the last request. Only the
    // thread that makes requests writes them. RecordedWorldGeneration is the reset count of their world: a world that
    // was reset hands out the old handles again.
    FastHashMap<GameEngine::ECS::EntityHandle, Components::LocalBounds, GameEngine::ECS::EntityHandleHash>
        RecordedBounds;
    std::vector<GameEngine::ECS::EntityHandle>               RecordedBoundsChanges;
    uint64                                                   RecordedWorldGeneration = 0u;

    // `bounds`, the entity's LocalBounds, or its recorded box when it has none.
    const Components::LocalBounds* BoundsOrRecorded(GameEngine::ECS::EntityHandle entity,
                                                    const Components::LocalBounds* bounds) const
    {
        if (bounds || RecordedBounds.empty())
            return bounds;
        const auto recorded = RecordedBounds.find(entity);
        return recorded != RecordedBounds.end() ? &recorded->second : nullptr;
    }

    void DropRecordedBoundsOfAResetWorld(const GameEngine::ECS::World& world);
    void NoteRecordedBoundsChange(GameEngine::ECS::EntityHandle entity);

    // Starts a pass that takes each entity once. `indexBound` is the world's live entity-index bound.
    void BeginDedup(std::size_t indexBound)
    {
        if (++DedupGeneration == 0u)
        {
            // uint32 wrap (once per ~4.3e9 passes): a stale stamp could match a reused generation.
            std::fill(DedupStamps.begin(), DedupStamps.end(), DedupStamp{});
            DedupGeneration = 1u;
        }
        if (DedupStamps.size() < indexBound)
            DedupStamps.resize(indexBound);
    }

    // True the first time that the pass meets `entity`. An index past the bound is a dead handle: always true.
    bool IsFirstInDedup(GameEngine::ECS::EntityHandle entity)
    {
        if (entity.Index >= DedupStamps.size())
            return true;
        DedupStamp& stamp = DedupStamps[entity.Index];
        if (stamp.Generation == DedupGeneration && stamp.Entity == entity)
            return false;
        stamp.Generation = DedupGeneration;
        stamp.Entity = entity;
        return true;
    }

    // ---- RequestCurrent (SceneTlasRequest.cpp) -------------------------
    // The changed renderables as of the kick: entity, version, box, render layers.
    std::vector<RefitInput>                                  RefitSnapshot;
    // One changed chunk's share of the kick: where its columns are and where
    // its rows go in RefitSnapshot. LocalBounds is optional per chunk (null
    // when the chunk's archetype lacks it).
    struct MovedChunk
    {
        const GameEngine::ECS::EntityHandle* Entities = nullptr;
        const Components::WorldTransform*    Transforms = nullptr;
        const Components::LocalBounds*       Bounds = nullptr;
        const Components::MeshRenderer*      Renderers = nullptr;
        std::size_t                          Count = 0;
        std::size_t                          Offset = 0;
    };
    // The kick's chunk list, kept so a request does not allocate it.
    std::vector<MovedChunk>                                  MovedChunks;
    std::vector<Engine::Renderer::RenderExtractionSystem::WorldRenderableRecord> RecordSnapshot;
    // The task a request published and which body it runs, the pool it runs
    // and forks on, and whether a refit needs a reconcile after it (SyncResult).
    // Later requests poll the task; the frame does not join it.
    enum class RequestedWork : uint8
    {
        Refit,       // the refit of the moved renderables' snapshot
        Reconcile,   // the reconcile of the gathered records
        CostRebuild, // one cost rebuild, for a request that found no change
    };
    JobSystem::TaskHandle                                    InFlight;
    RequestedWork                                            InFlightWork = RequestedWork::Refit;
    JobSystem::WorkStealingThreadPool*                       InFlightPool = nullptr;
    std::atomic<bool>                                        InFlightNeedsReconcile{false};
    // What the last request saw: whether a reconcile has ever run, the
    // world's structural version, and the change gate of the renderables'
    // WorldTransform and LocalBounds columns (entry-sampled).
    bool                                                     Reconciled = false;
    std::size_t                                              StructuralVersion = 0u;
    GameEngine::ECS::ChangeGate                              TransformGate{};
    uint64                                                   SnapshotVersion = 0u;
    // SceneTlasReader: the trees that its readers asked for, and how many of them found the work of the last one
    // running and did not read it since.
    uint64                                                   ReadRound = 1u;
    uint32                                                   ReadersWaiting = 0u;
    // Debug validator cadence and window cursor (requests that found
    // nothing changed, where every leaf must be current).
    uint32                                                   ValidateCounter = 0u;
    uint64                                                   ValidateCursor = 0u;
    // RequestCount includes RequestCurrent and WaitCurrent retries. RefitScanCount counts changed-chunk scans.
    uint64                                                   RequestCount = 0u;
    uint64                                                   RefitScanCount = 0u;

    // True while the published task has not finished. No handle: nothing is
    // in flight.
    bool IsWorkInFlight() const { return InFlight.IsValid() && !InFlight.IsDone(); }
    // True when the published task failed or was cancelled before it ran.
    // An empty handle reads false: nothing was published.
    bool InFlightFailedOrCancelled() const { return InFlight.HasFailed() || InFlight.IsCancelled(); }
};

// The anchor of a sector, the center of its cell: the origin of the sector's frame.
inline Mathematics::WorldPosition SectorAnchor(const Vector3Int& key)
{
    return Mathematics::WorldPosition::FromSector(key, Vector3{});
}

// Writes into the change log that a leaf left or took `box` in the change in progress.
inline void LogChange(SceneTlasImpl& impl, const SectorBox& box)
{
    const Mathematics::WorldPosition anchor = SectorAnchor(box.Sector);
    impl.Changes.Add({anchor + box.Local.min, anchor + box.Local.max}, impl.NextVersion());
}

// A local value of the frame of sector `from`, given in the frame of sector `to` on its axis: a
// shift by whole sectors, added in double and rounded once.
inline float32 ShiftAxisToSector(float32 local, int32 from, int32 to)
{
    const double shift = (static_cast<double>(from) - static_cast<double>(to)) * Mathematics::kWorldSectorSize;
    return static_cast<float32>(static_cast<double>(local) + shift);
}

// `box` in the frame of sector `target`. Bit-equal to `box.Local` when `target` is the box's sector.
inline AABB ShiftToSector(const SectorBox& box, const Vector3Int& target)
{
    if (box.Sector == target)
        return box.Local;
    const Vector3Int& from = box.Sector;
    return AABB{{ShiftAxisToSector(box.Local.min.x, from.x, target.x),
                 ShiftAxisToSector(box.Local.min.y, from.y, target.y),
                 ShiftAxisToSector(box.Local.min.z, from.z, target.z)},
                {ShiftAxisToSector(box.Local.max.x, from.x, target.x),
                 ShiftAxisToSector(box.Local.max.y, from.y, target.y),
                 ShiftAxisToSector(box.Local.max.z, from.z, target.z)}};
}

// `ray` in the frame of sector `key`: its origin minus the sector's anchor, subtracted in double and
// rounded once. A distance along it is a distance from the ray's exact origin.
inline Mathematics::Ray3D RayInSector(const Mathematics::WorldRay& ray, const Vector3Int& key)
{
    return Mathematics::Ray3D{ray.Origin - SectorAnchor(key), ray.Direction};
}

// The inclusive sector range a box overlaps: the engine's split of its composed min corner to that
// of its composed max corner on each axis.
struct SectorRange
{
    Vector3Int Min;
    Vector3Int Max;

    uint32 Count() const noexcept
    {
        const int64 dx = static_cast<int64>(Max.x) - Min.x + 1;
        const int64 dy = static_cast<int64>(Max.y) - Min.y + 1;
        const int64 dz = static_cast<int64>(Max.z) - Min.z + 1;
        if (dx <= 0 || dy <= 0 || dz <= 0) return 0u;
        return static_cast<uint32>(dx * dy * dz);
    }
};

inline SectorRange SectorRangeForBox(const SectorBox& box)
{
    const Mathematics::WorldPosition anchor = SectorAnchor(box.Sector);
    SectorRange range;
    Vector3 local;
    (anchor + box.Local.min).ToSector(range.Min, local);
    (anchor + box.Local.max).ToSector(range.Max, local);
    return range;
}

// Lookup helpers — return nullptr when the sector doesn't exist in the
// Sectors map. PrimarySector ((0,0,0)) is special-cased.
inline SectorState* TryGetSector(SceneTlasImpl& impl, const Vector3Int& key)
{
    if (key == Vector3Int{}) return &impl.PrimarySector;
    auto it = impl.Sectors.find(key);
    return it != impl.Sectors.end() ? it->second.get() : nullptr;
}

inline const SectorState* TryGetSector(const SceneTlasImpl& impl, const Vector3Int& key)
{
    if (key == Vector3Int{}) return &impl.PrimarySector;
    auto it = impl.Sectors.find(key);
    return it != impl.Sectors.end() ? it->second.get() : nullptr;
}

// The state of sector `key`; `created` is true when this call made it.
SectorState& GetOrCreateSector(SceneTlasImpl& impl, const Vector3Int& key, bool& created);

// Implementation entry points used by the public API. All operate on a
// SectorState; SceneTlas.cpp passes impl.PrimarySector at E.5.0.
void   BuildFromLeaves(SectorState& sector);
void   RefitDirty(SectorState& sector);

// The union of the boxes of a leaf node's leaves.
AABB   LeafNodeBounds(const SectorState& sector, const TlasNode& node);

// In-place edits of one sector's tree (TlasPatch.cpp). Insert and remove return true when the sector
// must be rebuilt: a new leaf node deeper than kMaxPatchedDepth, or more edits since the last build
// than the edit bound. PatchRefitLeaf recomputes the boxes above a leaf whose box changed.
bool   PatchInsertLeaf(SectorState& sector, const TlasLeaf& leaf);
bool   PatchRemoveLeaf(SectorState& sector, GameEngine::ECS::EntityHandle entity);
void   PatchRefitLeaf(SectorState& sector, uint32 leafIndex);

// Rebuilds the sector whose inner-node area passed kCostRebuildFactor times its area at its last build
// by the largest ratio, if one did. One sector per call: the others wait for the next calls, and
// impl.CostRebuildPending tells whether one waits.
void   RebuildCostliestSector(SceneTlasImpl& impl);

// Rebuilds impl.Top over the sectors that hold a leaf.
void   BuildTopLevel(SceneTlasImpl& impl);

// The box a renderable's transform and local bounds (default box when
// absent) give it, in the frame of the sector that holds its position.
SectorBox DeriveCandidateBounds(const Components::WorldTransform& transform,
                                const Components::LocalBounds* bounds);

void   ReconcileFromRecords(
    SceneTlasImpl& impl,
    std::span<const Engine::Renderer::RenderExtractionSystem::WorldRenderableRecord> records);

// Routes `records`, entities that are in the tree already, with the reconcile's rules, and edits the
// trees of the sectors that they touch in place. No other record is read, and no entity is despawned.
void   RouteMovedRecords(SceneTlasImpl& impl, std::span<const SceneTlasImpl::RefitInput> records);

// True when `eid`'s refitted box would get another replica set than `currentReplicas` under the
// reconcile's rules, or would go into the oversize list: the refit then routes it (RouteMovedRecords).
// The caller handles an entity with no replicas.
bool   ReplicaSetWouldChange(
    SceneTlasImpl& impl,
    std::span<const Vector3Int> currentReplicas,
    GameEngine::ECS::EntityHandle eid,
    const SectorBox& newBounds);

// Per-sector traversal with the planes in this sector's frame.
uint32 TraverseFrustum(const SectorState& sector,
                       std::span<const Mathematics::Plane> planes,
                       const TraverseFrustumOptions& options,
                       FunctionRef<void(const TlasInstance&)> visit);

// Cross-sector entry points: the oversize list and the sectors that impl.Top finds for the query,
// each in its own frame, with one visit per entity.
uint32 TraverseRayAcrossSectors(const SceneTlasImpl& impl,
                                const Mathematics::WorldRay& ray,
                                const TraverseRayOptions& options,
                                FunctionRef<bool(const TlasInstance&,
                                                 float32 tEnter,
                                                 float32 tExit)> visit);

// Test seams: how many sectors, and how many sector tree nodes, the calling thread's last
// TraverseRayAcrossSectors tested.
uint32 SectorsVisitedByLastRayOnThisThread();
uint32 NodesVisitedByLastRayOnThisThread();

uint32 TraverseFrustumAcrossSectors(const SceneTlasImpl& impl,
                                    const Mathematics::WorldPosition& planeOrigin,
                                    std::span<const Mathematics::Plane> planes,
                                    const TraverseFrustumOptions& options,
                                    FunctionRef<void(const TlasInstance&)> visit);

}  // namespace GameEngine::Scene::Internal
