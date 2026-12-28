#pragma once
#include "ECS/Systems.h"
#include "Assets/FileWatchingService.h"
#include "AssetCore/GUID.h"
#include "Pathfinding/PathfindingTypes.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace GameEngine
{
class AssetManager;
} // namespace GameEngine

namespace GameEngine::Components
{
struct NavigationSurface;
struct WorldTransform;
} // namespace GameEngine::Components

namespace GameEngine::Pathfinding
{
class GridMap;
struct NavSurfaceData;
} // namespace GameEngine::Pathfinding

namespace JobSystem
{
class WorkStealingThreadPool;
} // namespace JobSystem

namespace GameEngine::PathfindingECS
{

struct NavigationBounds;
struct NavigationDirtyBox;
struct NavigationGeometrySources;
struct NavigationTerrainSource;
class NavigationGridBake;
class NavigationMeshBake;

// Bakes every NavigationSurface: when it first appears (or after its map was released) and on
// RequestBake. A mesh surface that appears with BakedData puts the tiles it holds into its map before the
// bake waits for a terrain, a recipe or a model, so agents walk them meanwhile. The bake then builds none of
// them again, and counts the ones whose content changed since as stale. A baked mesh surface
// keeps a queue of dirty tiles, fed by terrain edits (each terrain's dirty-region log), carving
// NavigationObstacles, Navigation::MarkDirty (kept while the surface bakes or loads) and its stale
// tiles; it takes at most kTileRebakesPerUpdate of them per update, rebuilds those whose content
// hash changed, and asks the agents whose path crosses a replaced tile to replan. A mesh bakes as
// Detour tiles built on the job system, at most kTileSnapshotsPerUpdate tiles started per update;
// a grid bakes as one Background job (NavigationGridBake) and its map serves the previous grid
// until the update that publishes the new one. Both read the
// terrain's heightfield, the collider shapes of static bodies and mesh renderers, never a physics
// world, so a surface bakes in edit mode, in Play and in a game alike. The update that starts a bake
// only snapshots the static sources: each bake's job builds their triangles, and a fitted surface with
// no planar terrain first fits its box to them in a job of its own. Also stamps
// NavigationObstacle footprints into grid surfaces every update, and publishes each surface's bake
// state into the component for the inspector.
class NavigationSurfaceSystem : public ECS::ISystem
{
public:
    // Mesh tiles a bake snapshots on the main thread per update. A count, not a time, so the tiles a
    // frame starts do not depend on the machine.
    static constexpr uint32 kTileSnapshotsPerUpdate = 64;
    // Dirty mesh tiles a surface starts rebaking per update, the same count rule.
    static constexpr uint32 kTileRebakesPerUpdate = 8;

    NavigationSurfaceSystem();
    ~NavigationSurfaceSystem() override;

    const char* GetName() const override { return "NavigationSurfaceSystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;

private:
    // What this system knows about one surface: the bake in progress, and what the map holds.
    struct SurfaceRecord;
    // The world's carving obstacles, gathered again only when one changed.
    struct CarveWatch;

    // `placed` is false while the surface's position is not known yet; its bake waits for it.
    void UpdateSurface(ECS::World& world, ECS::EntityHandle entity, Components::NavigationSurface& surface,
                       const Components::WorldTransform* transform, bool placed,
                       JobSystem::WorkStealingThreadPool* pool);
    void StartBake(ECS::World& world, ECS::EntityHandle entity, Components::NavigationSurface& surface,
                   const Components::WorldTransform* transform, JobSystem::WorkStealingThreadPool* pool,
                   SurfaceRecord& record);
    // Puts the tiles of `data`, the surface's BakedData, into a map that holds no bake, at most
    // kTileSnapshotsPerUpdate per update. False while tiles are left. True, with nothing put in, when the data
    // was made for other settings or for bounds that are known to differ.
    bool ServeBakedData(ECS::World& world, ECS::EntityHandle entity, Components::NavigationSurface& surface,
                        const Components::WorldTransform* transform, const NavigationTerrainSource& terrain,
                        const std::shared_ptr<const Pathfinding::NavSurfaceData>& data, SurfaceRecord& record);
    // The first model the bake reads that is still loading, or a null GUID. Scans the scene when nothing of its last
    // list is left to wait for, and requests each listed model that the scene's resolve does not hold (the resolve
    // loads those in its own order). A model whose load ended without it is left out of the bake, with one warning.
    GUID FirstLoadingModel(ECS::World& world, ECS::EntityHandle entity, SurfaceRecord& record);
    // The first model of the record's list that is still loading, or a null GUID at the end of the list.
    static GUID NextListedModel(ECS::World& world, ECS::EntityHandle entity, AssetManager& assets,
                                SurfaceRecord& record);
    // The surface's BakedData once it has loaded; null while it loads (`outLoading`) or when it
    // cannot load (one warning). Requests the load.
    std::shared_ptr<const Pathfinding::NavSurfaceData> ResolveBakedData(ECS::EntityHandle entity,
                                                                        const Components::NavigationSurface& surface,
                                                                        SurfaceRecord& record, bool& outLoading);
    // Lays out the bake of a fitted surface once its bounds fit ends; nothing while the fit runs. A fit that
    // a request or an edit outdated is dropped, and one that threw leaves the surface Failed, logged once.
    void FinishBoundsFit(ECS::World& world, ECS::EntityHandle entity, Components::NavigationSurface& surface,
                         const Components::WorldTransform* transform, JobSystem::WorkStealingThreadPool* pool,
                         SurfaceRecord& record);
    // Starts the mesh or grid bake over `bounds` from `sources`, or from a snapshot taken here when there
    // are none. With no terrain inside the bounds, the bake's job checks that a static item lies inside.
    void LayOutBake(ECS::World& world, ECS::EntityHandle entity, Components::NavigationSurface& surface,
                    const NavigationTerrainSource& terrain, const NavigationBounds& bounds,
                    std::optional<NavigationGeometrySources> sources,
                    std::shared_ptr<const Pathfinding::NavSurfaceData> bakedData,
                    JobSystem::WorkStealingThreadPool* pool, SurfaceRecord& record);
    // Starts the mesh bake over `bounds`; with `bakedData` that matches the surface's settings and
    // chart, the tiles it holds are loaded instead of built. The bake builds the geometry from `sources`
    // (a snapshot taken here when there are none) in its own job on `pool`.
    void StartMeshBake(ECS::World& world, ECS::EntityHandle entity, Components::NavigationSurface& surface,
                       const NavigationTerrainSource& terrain, const NavigationBounds& bounds,
                       std::optional<NavigationGeometrySources> sources,
                       std::optional<NavigationBounds> requiredInside,
                       std::shared_ptr<const Pathfinding::NavSurfaceData> bakedData,
                       JobSystem::WorkStealingThreadPool* pool, SurfaceRecord& record);
    // Samples the terrain under the cells and starts the grid bake's job, which builds the triangles from
    // `sources`; with none, the sources are snapshot here once the terrain is resident.
    void StartGridBake(ECS::World& world, ECS::EntityHandle entity, Components::NavigationSurface& surface,
                       const NavigationTerrainSource& terrain, const NavigationBounds& bounds,
                       std::optional<NavigationGeometrySources> sources,
                       std::optional<NavigationBounds> requiredInside, JobSystem::WorkStealingThreadPool* pool,
                       SurfaceRecord& record);
    // Puts the finished grid into the surface's map; nothing while the job runs. A bake that threw
    // leaves the surface Failed, logged once.
    void PublishGridBake(ECS::World& world, ECS::EntityHandle entity, Components::NavigationSurface& surface,
                         SurfaceRecord& record);
    // Makes the surface's map an empty mesh of `tilesX` by `tilesZ` tiles and stops the crowd on the old one.
    // False when the mesh refuses the settings or the chart.
    bool StartEmptyMesh(ECS::World& world, Components::NavigationSurface& surface,
                        const Pathfinding::NavMeshSettings& settings, const Pathfinding::NavMeshChart& chart,
                        uint32 tilesX, uint32 tilesZ, SurfaceRecord& record);
    // Puts the pending layout of the mesh bake into the surface's mesh: a new mesh when the tiles differ.
    // False when the mesh refuses it.
    bool ApplyMeshLayout(ECS::World& world, Components::NavigationSurface& surface, SurfaceRecord& record);
    void StepMeshBake(ECS::World& world, ECS::EntityHandle entity, Components::NavigationSurface& surface,
                      JobSystem::WorkStealingThreadPool* pool, SurfaceRecord& record);
    // A baked mesh surface's update: queues the tiles the terrain, the carving obstacles and
    // MarkDirty touched since the last one, rebakes the oldest dirty tiles under the cap, puts the
    // finished ones into the mesh and asks the agents whose path crosses them to replan.
    void UpdateDirtyTiles(ECS::World& world, ECS::EntityHandle entity, Components::NavigationSurface& surface,
                          const Components::WorldTransform* transform, JobSystem::WorkStealingThreadPool* pool,
                          SurfaceRecord& record);
    // Releases the maps m_Unbound collected that no surface in `world` names.
    void ReleaseUnboundMaps(ECS::World& world);
    void ApplyAuthoredCells(const Components::NavigationSurface& surface, ECS::EntityHandle entity,
                            Pathfinding::GridMap& grid);

    // Rasterizes NavigationObstacle footprints into every grid surface's dynamic-blocked cells
    // (clear + reapply). Lives here, with the other map writes behind this system's
    // HasActivePathJobs gate: dynamic-blocked is an unsynchronized field that path solves read.
    void ApplyDynamicObstacles(ECS::World& world);

    // Keeps the .navgrid watch pointed at the current project asset root, re-subscribing when the
    // root moves. Called every update; gated on the asset manager's source-set version so the common
    // frame costs one atomic load. Does nothing while watching is unarmed or no project is mounted,
    // and retries on the next mount or rebind.
    void UpdateAuthoredCellsWatch();

    // Consecutive frames the HasActivePathJobs gate has deferred map mutation. Triggers persist, so
    // deferral delays work rather than losing it — but a long streak means surfaces are not updating
    // and is logged once per streak.
    uint32 m_GateDeferredFrames = 0;
    uint64 m_UpdateIndex = 0;

    FlatMap<ECS::EntityHandle, std::unique_ptr<SurfaceRecord>> m_Surfaces;
    std::unique_ptr<CarveWatch> m_CarveWatch;
    // The boxes MarkDirty queued for this update's world.
    std::vector<NavigationDirtyBox> m_DirtyBoxes;
    // Maps a surface was bound to and no longer is (undo or redo restored bytes naming another
    // map). Released at the end of the update unless some surface in the world still names one.
    std::vector<Pathfinding::NavMapHandle> m_Unbound;

    // Shared by the main thread, asset load callbacks and file-watcher callbacks. Held by shared_ptr
    // and captured by value into every callback, so it outlives the system: an async load can
    // complete after ~NavigationSurfaceSystem.
    struct AsyncState
    {
        std::mutex Mutex;
        // Grid surfaces' authored cells changed on disk or finished loading: those grids re-bake.
        bool AuthoredCellsChanged = false;
        // .navgrid assets with a load in flight.
        FlatSet<GUID> Loading;
    };
    std::shared_ptr<AsyncState> m_AsyncState;

    // File watcher subscription for .navgrid edits, and the asset root it covers (empty while
    // unsubscribed). Source-set version it was built for: mounting or rebinding a source is the only
    // thing that can move the project root, and bumps it. Version 0 means no source is mounted yet,
    // so starting there costs no initial re-evaluation.
    uint64 m_WatchedSourceSetVersion = 0;
    std::filesystem::path m_WatchedAssetRoot;
    std::optional<FileWatchSubscription> m_NavGridWatchSub;
};

} // namespace GameEngine::PathfindingECS
