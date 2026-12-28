#pragma once

#include <memory>
#include <span>
#include <vector>

#include "ECS/Entity.h"
#include "ECSModules/Rendering/Systems/RenderExtractionSystem.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Vector3.h"
#include "Rendering/RenderLayerMask.h"
#include "Scene/TlasInstance.h"
#include "Types/FunctionRef.h"
#include "Types/Types.h"

namespace GameEngine::Components { struct LocalBounds; }
namespace GameEngine::ECS { class World; }
namespace GameEngine::Mathematics { struct Vector3Int; struct WorldPosition; struct WorldRay; }
namespace JobSystem { class WorkStealingThreadPool; }

namespace GameEngine::Scene::Internal { struct SceneTlasImpl; }

namespace GameEngine::Scene
{

/// CPU spatial index over the boxes of a world's renderables: one BVH per world sector, each in its
/// sector's frame, so a query keeps its precision at any distance from the world origin. It is current
/// only after a request (RequestCurrent). Destroy it (ReleaseSceneTlas) only on the main thread.

// Lifetime: option structs are read by-value at the call site; storage
// referenced by `IgnoreEntities` (a span) must outlive the Traverse* call.
//
// `IncludeDisabled` is currently a NO-OP at the traversal layer: the query
// engine excludes disabled rows by default, so the TLAS's record gather and
// RenderExtractionSystem never see them and they never enter the TLAS in the
// first place. Setting it true does not resurrect them. To honor it requires extracting all entities and tagging the
// disabled ones at the leaf — deferred until a consumer (e.g. an editor
// "reveal hidden" mode) demonstrably needs it.
struct TraverseRayOptions
{
    float32                                                MaxDistance     = std::numeric_limits<float32>::infinity();
    Rendering::RenderLayerMask                             LayerMask       = Rendering::RenderLayerMask::All();
    bool                                                   IncludeDisabled = false;  // see header note above
    std::span<const GameEngine::ECS::EntityHandle>         IgnoreEntities{};  // ≤8 typical; filtered at leaf-visit
};

struct TraverseFrustumOptions
{
    Rendering::RenderLayerMask LayerMask = Rendering::RenderLayerMask::All();
    bool   IncludeDisabled = false;  // see header note above TraverseRayOptions
};

class SceneTlas
{
public:
    SceneTlas();
    ~SceneTlas();
    SceneTlas(const SceneTlas&)            = delete;
    SceneTlas& operator=(const SceneTlas&) = delete;

    // ---- Read-side (any thread, may briefly block; a traversal only when the tree is ready) ---

    /// Visits each entity whose box the ray crosses at any distance, once, in order of `tEnter`, under the
    /// shared lock, until `visit` returns false; returns the visit count. `tEnter` and `tExit` are in units
    /// of the direction's length and, for a unit direction, off by up to about 2.5 mm 16 km along the ray.
    /// The ray's origin is inside `WorldPosition::IsInSectorRange`; the scene casts refuse an origin outside it.
    uint32 TraverseRay(const Mathematics::WorldRay& ray,
                       const TraverseRayOptions& options,
                       FunctionRef<bool(const TlasInstance&,
                                        float32 tEnter,
                                        float32 tExit)> visit) const;

    /// Visits each entity whose box no plane rejects, once, in no order. `planes` point inward relative
    /// to `planeOrigin`: a plane keeps p with dot(normal, p - planeOrigin) + d >= 0 and rejects a box
    /// wholly outside. Returns the visit count.
    uint32 TraverseFrustum(const Mathematics::WorldPosition& planeOrigin,
                           std::span<const Mathematics::Plane> planes,
                           const TraverseFrustumOptions& options,
                           FunctionRef<void(const TlasInstance&)> visit) const;

    // Diagnostics
    bool   Contains(GameEngine::ECS::EntityHandle entity) const;
    uint32 InstanceCount() const;
    uint32 NodeCount() const;
    bool   IsEmpty() const;
    /// Goes up on every reconcile, on every refit that moves a leaf, changes its model or meets the bind of it, and on
    /// Clear. Two equal reads mean that every query and every ray through the tree answers the same between them. A
    /// cost rebuild leaves it. No two trees of a process have the same version. Lock-free.
    uint64 Version() const;

    /// Whether a mesh that meets `box`, in meters from `anchor`, arrived, left, moved, bound, or changed its model or
    /// its render layers after `version`, a Version read before. Walks no tree: a reader of one place asks it first. True
    /// also when the tree no longer holds every change since `version`, and for a version of another tree.
    bool HasChangedIn(const Mathematics::WorldPosition& anchor, const Mathematics::AABB& box, uint64 version) const;

    // ---- Bringing the tree current (main thread, between frames) --------

    enum class Readiness : uint8
    {
        Ready,    // traversable now
        Updating, // work is in flight on the job system
    };

    /// Starts the work that brings the tree current with `world`, never waits, and reports Ready when
    /// the tree answers for `world` now, else Updating. A written transform, box or render layer changes
    /// only its own leaves. A change in the number of renderables, or a renderable that the tree does not
    /// hold, makes the work reconcile every renderable; other structural changes cost what a write costs.
    /// A request that finds no change rebuilds one sector whose tree cost stayed over its bound, if one
    /// did, and reports Updating while that work runs on the job system.
    Readiness RequestCurrent(GameEngine::ECS::World& world);

    /// Finishes the last request, or makes the first one, and looks for no new changes: Updating while its work (or
    /// the reconcile after a failed refit) runs, Ready once the tree answers for its snapshot. For a deferred query:
    /// RequestCurrent would start new work while anything moves, and the query would never resolve.
    Readiness CheckRequest(GameEngine::ECS::World& world);

    /// World::GetGlobalSystemVersion as the last request read the world. When the tree is ready it answers for every
    /// write up to this version.
    uint64 SnapshotVersion() const;

    /// RequestCurrent, then joins its work until the tree is ready: runs it on
    /// the calling thread when no worker has started it, else waits for it.
    /// For callers that need an answer inside the same call (placement and
    /// drape tools); blocks when something changed since the last request, or
    /// for one cost rebuild that a request with no change runs.
    void WaitCurrent(GameEngine::ECS::World& world);

    /// Gives the tree the box of an entity that has no LocalBounds because its model still loads: the size of its mesh,
    /// recorded when the model was last in memory. Only this tree and its rays know the box: to every reader of
    /// LocalBounds the entity has none until its model binds. The next request puts the box in the tree.
    void SetRecordedBounds(const GameEngine::ECS::World& world, GameEngine::ECS::EntityHandle entity,
                           const Mathematics::BoundingBox& box);
    void DropRecordedBounds(GameEngine::ECS::EntityHandle entity);

    /// What a ray tests `entity` by: its LocalBounds, else its recorded box, else null for the default 1 m box.
    /// Valid until the next SetRecordedBounds or structural change.
    const Components::LocalBounds* RayBounds(const GameEngine::ECS::World& world,
                                             GameEngine::ECS::EntityHandle entity) const;

    // ---- Building blocks (also the test seams) --------------------------

    // NeedsReconcile: a candidate is not in the tree, or a parallel refit chunk failed, so the tree can
    // be partly refit; a reconcile makes it whole. A refit moves an entity between sectors, or into or
    // out of the oversize list, itself.
    struct SyncResult
    {
        bool NeedsReconcile = false;
    };

    // Refits the given candidates, reading their components from world now, with the body that
    // RequestCurrent's job runs. The compare of version, box and render layers decides; duplicates and
    // dead entities are skipped. A renderable that is not in the tree is left out and sets NeedsReconcile;
    // an empty tree reads no candidate and sets nothing.
    //
    // S2: the leaf phase forks over a
    // JobSystem pool — the world's own if wired (World::GetJobSystem() is
    // authoritative; null = deliberately serial), else `fallbackPool`, a
    // direct-API/bench seam for injecting a pool into an unwired world
    // (SceneTlas itself stays Engine-free). Output is byte-identical to
    // the serial loop: chunks are
    // contiguous ranges of the deduped candidate array and chunk-local
    // dirty lists merge in chunk-index order, so per-sector dirty order
    // reproduces the serial visit order exactly; the internal-node pass
    // (RefitDirty) is always serial. Degrades to the serial loop
    // below the auto-serial threshold or without a pool.
    SyncResult SyncEntities(GameEngine::ECS::World& world,
                            std::span<const GameEngine::ECS::EntityHandle> entities,
                            JobSystem::WorkStealingThreadPool* fallbackPool = nullptr);

    // Validation-only scan (debug shadow validator, §5.1): counts leaves
    // whose live WorldTransform.Version differs from CachedXfVersion. After
    // a complete refit this must be zero. A nonzero count means a writer bumped
    // Version without a write grant, so the Changed<WorldTransform> filter that
    // selects the refit candidates did not see the write.
    uint32 CountStaleLeavesForValidation(GameEngine::ECS::World& world) const;

    // Bounded variant of the shadow-validator scan (refit-arc rider S0):
    // visits at most `budget` leaves per call, resuming from the rotating
    // `cursor` so successive firings cover the whole scene round-robin.
    // RequestCurrent fires it in debug builds on every 64th request that
    // finds no moved renderable. The cursor is a sampling
    // heuristic, not an exact bookmark — sector-map iteration order can
    // shift across reconciles, which only reshuffles WHICH window a leaf
    // lands in, never whether it is eventually visited.
    uint32 CountStaleLeavesForValidationWindow(GameEngine::ECS::World& world,
                                               uint64& cursor,
                                               uint32 budget) const;

    // Full reconciliation from a per-entity record vector (typically the
    // one published by RenderExtractionSystem). Inserts new entities,
    // despawns entities no longer in the record set, refits movers based
    // on WorldTransform.Version diffs, triggers full rebuild on
    // structural change. RequestCurrent's reconcile job runs it on its
    // gathered records.
    void SyncFromRecords(
        std::span<const Engine::Renderer::RenderExtractionSystem::WorldRenderableRecord> records);

    void Clear();

    // Test seam (S2 parity/determinism tests): force the parallel leaf
    // phase to exactly `chunks` chunks, bypassing the auto-serial threshold
    // so small in-process workloads exercise a genuine fork. 1 pins the
    // serial loop; 0 restores the auto shape. Production leaves this at 0
    // (the GE_TLAS_PARALLEL_CHUNKS env knob is the bench-lane override).
    void SetParallelRefitChunkCountForTesting(uint32 chunks);

    // Test/diagnostic: leaves refit by any path since construction, and
    // reconciles run (SyncFromRecords calls, RequestCurrent's included).
    uint64 GetRefitLeafCountForTesting() const;
    uint64 GetReconcileCountForTesting() const;
    // Test/diagnostic: sectors rebuilt since construction because their tree cost grew past its bound.
    uint64 GetCostRebuildCountForTesting() const;
    // Test seam: the state of one sector. KeptInnerArea is the sum that the cost bound reads, and
    // WalkedInnerArea a fresh sum over the inner nodes that the sector's root reaches.
    struct SectorForTesting
    {
        bool    Present = false;  // the sector is in the map, a kept empty sector included
        uint64  Rows = 0u;
        uint64  LeafCapacity = 0u;
        float64 KeptInnerArea = 0.0;
        float64 WalkedInnerArea = 0.0;
    };
    SectorForTesting GetSectorForTesting(const Mathematics::Vector3Int& sector) const;
    // Test/diagnostic: records that the reconcile body routed into sectors since construction.
    uint64 GetRoutedRecordCountForTesting() const;
    // Test seam: records that RequestCurrent gathered from the world for a reconcile since
    // construction. Main thread only.
    uint64 GetGatheredRecordCountForTesting() const;
    // Test/diagnostic: leaves in every sector (an entity has one per sector
    // replica, so this can exceed InstanceCount).
    uint64 GetLeafCountForTesting() const;
    // Test seam: the recorded boxes that the tree holds, and the changes of them that the next request reads.
    // Main thread only.
    struct RecordedBoundsForTesting
    {
        std::size_t Boxes = 0;
        std::size_t WaitingChanges = 0;
    };
    RecordedBoundsForTesting GetRecordedBoundsForTesting() const;
    // Test seam: whether RequestCurrent's work is still running.
    bool IsWorkInFlightForTesting() const;
    // Test seam: RequestCurrent calls since construction, its own retries and WaitCurrent's
    // included. Main thread only.
    uint64 GetRequestCountForTesting() const;
    // Test seams: how many sectors, and how many sector tree nodes, the calling thread's last ray
    // traversal tested.
    uint32 GetSectorsVisitedByLastRayForTesting() const;
    uint32 GetNodesVisitedByLastRayForTesting() const;

    // Test/diagnostic: number of SyncEntities calls that actually forked.
    // Lets tests assert the poll lane, overflow frames, and below-threshold
    // candidate counts never fork.
    uint64 GetParallelRefitForkCountForTesting() const;

    // Test-only: serialize every sector's BVH (canonical sector order,
    // field-by-field — no struct padding bytes) so parity tests can memcmp
    // serial-vs-parallel refit results and repeated runs.
    void SnapshotTreeForTesting(std::vector<uint8>& out) const;

private:
    friend struct SceneTlasTestAccess;
    friend class SceneTlasReader;

    // The refit core shared by SyncEntities and RequestCurrent's job: the
    // caller holds the unique lock and has filled the impl's candidate and
    // resolved-component scratch in matching order. A non-null pool forks
    // the leaf phase.
    SyncResult RefitResolvedCandidates(JobSystem::WorkStealingThreadPool* pool);
    // Only the initial request can start an idle cost rebuild. A retry checks the work just
    // joined or the refit just run inline.
    Readiness Request(GameEngine::ECS::World& world, bool initialRequest);
    // RequestCurrent's refit job: the refit core over the kick's snapshot.
    void RefitFromSnapshot();
    // The work RequestCurrent chose: the reconcile from the gathered records,
    // the refit from the moved renderables' snapshot, or the cost rebuild of a
    // request that found no change.
    void RunRequestedWork();
    // Publishes RunRequestedWork as a pool task that later requests poll.
    // False without a pool, or when the pool is shutting down and refuses
    // it: the caller runs the work itself.
    bool PublishRequestedWork(JobSystem::WorkStealingThreadPool* pool);
    // Joins the published work as a participating wait does: runs it on the
    // calling thread when no worker has started it, else waits for it.
    void JoinRequestedWork();

    // Defined in Source/SceneTlas/TlasInternal.h. Public free functions (Detail::*)
    // operate on it. The unique_ptr is destroyed in SceneTlas.cpp where
    // SceneTlasImpl is complete.
    std::unique_ptr<Internal::SceneTlasImpl> m_Impl;
};

// Per-World accessor. Lazy-creates on first call. The TLAS is owned by an
// internal registry keyed by World::GetWorldId(); lifetime is bounded by explicit
// ReleaseSceneTlas calls from World-swap paths.
SceneTlas&       GetSceneTlas(GameEngine::ECS::World& world);
const SceneTlas& GetSceneTlas(const GameEngine::ECS::World& world);

// Release the TLAS associated with a World. Editor lifecycle code (play-
// mode start/stop, scene close, project unload) must call this when the
// World is about to be destroyed. Idempotent: safe to call when no TLAS
// exists for the World.
void ReleaseSceneTlas(GameEngine::ECS::World& world);

// Test-side helper: drop all per-World TLAS state. Used in test teardown
// to prevent cross-test pollution.
void ClearAllSceneTlasForTesting();

}
