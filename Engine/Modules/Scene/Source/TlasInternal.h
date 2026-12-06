#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <tuple>
#include <vector>

#include "AssetCore/GUID.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Transform.h"

#include "ECS/ChangeFilter.h"
#include "ECS/Entity.h"
#include "ECSModules/Rendering/Systems/RenderExtractionSystem.h"
#include "JobSystem/TaskHandle.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Ray.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/WorldPosition.h"
#include "Mathematics/WorldRay.h"
#include "Scene/SceneTlas.h"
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
    uint32                        ParentNode       = 0u;  // owning leaf-node index in SectorState::Nodes
    Vector3Int                    OwningSector{};         // the sector that hosts this replica
};

// Per-sector BVH state: the primary sector (0,0,0) inline in SceneTlasImpl, the others in its
// Sectors map. The nodes and leaves are dense for contiguous traversal; EntityToLeaf maps an entity
// to its leaf index.
struct SectorState
{
    std::vector<TlasNode>                                    Nodes;
    std::vector<TlasLeaf>                                    Leaves;
    FastHashMap<GameEngine::ECS::EntityHandle, uint32, GameEngine::ECS::EntityHandleHash> EntityToLeaf;

    // Reconciliation scratch (kept across calls to avoid re-alloc).
    // DirtyLeavesScratch: leaf indices queued for refit.
    // LeafSeenThisSyncScratch: visited-bitmap for ancestor walk in RefitDirty.
    std::vector<uint32>                                      DirtyLeavesScratch;
    std::vector<uint32>                                      LeafSeenThisSyncScratch;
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
                                          const Components::LocalBounds*>;
    std::vector<ResolvedComponents>                          ResolvedScratch;

    // What the refit needs of one candidate: its transform version and the box that version gives
    // it, in its home sector's frame. Derived where the components are read (SyncEntities' resolve
    // or RequestCurrent's kick), so the refit never reads the ECS.
    struct RefitInput
    {
        GameEngine::ECS::EntityHandle Entity{};
        uint32                        Version = 0u;
        SectorBox                     Bounds{};
    };
    // The refit core's input: SyncEntities fills it directly; RequestCurrent's
    // job swaps its snapshot in.
    std::vector<RefitInput>                                  RefitCandidates;

    // S2 parallel leaf phase: persistent per-chunk scratch (the
    // RenderExtractionParallelState precedent — bounded by chunk count,
    // capacity retained across frames). Dirty entries are (sector, leaf)
    // pairs merged into per-sector DirtyLeavesScratch in chunk-index order
    // after the join.
    struct RefitChunkScratch
    {
        std::vector<std::pair<SectorState*, uint32>> Dirty;
        uint64                                        OversizeRefits = 0u;
        bool                                          NeedsReconcile = false;
    };
    std::vector<RefitChunkScratch>                           ChunkScratch;

    // Test seam: force the fork to exactly N chunks (bypasses the
    // auto-serial threshold; 1 = pinned serial, 0 = auto).
    uint32                                                   ForcedParallelChunks = 0u;
    // Diagnostic: SyncEntities calls that actually forked.
    uint64                                                   ParallelForkCount = 0u;
    // Diagnostics: leaves refit by any path, and reconciles run.
    uint64                                                   RefitLeafCount = 0u;
    uint64                                                   ReconcileCount = 0u;
    // SceneTlas::Version. Written under the unique lock; read without a lock.
    std::atomic<uint64>                                      Version{0u};

    // ---- RequestCurrent (SceneTlasRequest.cpp) -------------------------
    // The moved renderables as of the kick: entity, version, box.
    std::vector<RefitInput>                                  RefitSnapshot;
    // One changed chunk's share of the kick: where its columns are and where
    // its rows go in RefitSnapshot. LocalBounds is optional per chunk (null
    // when the chunk's archetype lacks it).
    struct MovedChunk
    {
        const GameEngine::ECS::EntityHandle* Entities = nullptr;
        const Components::WorldTransform*    Transforms = nullptr;
        const Components::LocalBounds*       Bounds = nullptr;
        std::size_t                          Count = 0;
        std::size_t                          Offset = 0;
    };
    // The kick's chunk list, kept so a request does not allocate it.
    std::vector<MovedChunk>                                  MovedChunks;
    std::vector<Engine::Renderer::RenderExtractionSystem::WorldRenderableRecord> RecordSnapshot;
    // The task a request published and which body it runs (reconcile or
    // refit), the pool it runs and forks on, and what it found. Later
    // requests poll the task; the frame does not join it.
    JobSystem::TaskHandle                                    InFlight;
    bool                                                     InFlightReconciles = false;
    JobSystem::WorkStealingThreadPool*                       InFlightPool = nullptr;
    std::atomic<bool>                                        InFlightNeedsReconcile{false};
    // What the last request saw: whether a reconcile has ever run, the
    // world's structural version, and the change gates (entry-sampled).
    bool                                                     Reconciled = false;
    std::size_t                                              StructuralVersion = 0u;
    GameEngine::ECS::ChangeGate                              TransformGate{};
    GameEngine::ECS::ChangeGate                              BoundsGate{};
    // Debug validator cadence and window cursor (requests that found
    // nothing changed, where every leaf must be current).
    uint32                                                   ValidateCounter = 0u;
    uint64                                                   ValidateCursor = 0u;
    // Diagnostic: RequestCurrent calls, its own retries and WaitCurrent's included.
    uint64                                                   RequestCount = 0u;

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

// Rebuilds impl.Top over the sectors that hold a leaf.
void   BuildTopLevel(SceneTlasImpl& impl);

// The box a renderable's transform and local bounds (default box when
// absent) give it, in the frame of the sector that holds its position.
SectorBox DeriveCandidateBounds(const Components::WorldTransform& transform,
                                const Components::LocalBounds* bounds);

void   ReconcileFromRecords(
    SceneTlasImpl& impl,
    std::span<const Engine::Renderer::RenderExtractionSystem::WorldRenderableRecord> records);

// True when `eid`'s refitted box would get another replica set than `currentReplicas` under the
// reconcile's rules (BuildReplicaSet, the hysteresis), or would go into the oversize list: the refit
// cannot migrate, so a reconcile must follow. The caller handles an entity with no replicas.
bool   ReplicaSetWouldChange(
    SceneTlasImpl& impl,
    std::span<const Vector3Int> currentReplicas,
    GameEngine::ECS::EntityHandle eid,
    const SectorBox& newBounds);

// Per-sector traversal kernels over one SectorState's BVH, with the ray or the planes in that
// sector's frame. The cross-sector entry points below add the choice of sectors and the dedup.
uint32 TraverseRay(const SectorState& sector,
                   const Mathematics::Ray3D& ray,
                   const TraverseRayOptions& options,
                   FunctionRef<bool(const TlasInstance&,
                                    float32 tEnter,
                                    float32 tExit)> visit);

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

// Test seam: how many sectors the calling thread's last TraverseRayAcrossSectors tested.
uint32 SectorsVisitedByLastRayOnThisThread();

uint32 TraverseFrustumAcrossSectors(const SceneTlasImpl& impl,
                                    const Mathematics::WorldPosition& planeOrigin,
                                    std::span<const Mathematics::Plane> planes,
                                    const TraverseFrustumOptions& options,
                                    FunctionRef<void(const TlasInstance&)> visit);

}  // namespace GameEngine::Scene::Internal
