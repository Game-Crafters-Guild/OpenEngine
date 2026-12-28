#include "PathfindingECS/Systems/NavigationSurfaceSystem.h"

#include "NavigationBackgroundJob.h"
#include "NavigationBakedData.h"
#include "NavigationGridBake.h"
#include "NavigationMeshBake.h"
#include "NavigationSourceCollector.h"

#include "Components/Navigation/NavigationAgent.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PathfindingECS/Components/NavigationObstacle.h"
#include "Components/Navigation/NavigationSurface.h"
#include "PathfindingECS/Navigation.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/NavigationSurfaceRuntime.h"

#include "Assets/AssetManager.h"
#include "Assets/NavGridAsset.h"
#include "Assets/NavSurfaceAsset.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "Core/CpuProfiler.h"
#include "Core/Engine.h"
#include "ECS/Query.h"
#include "Engine/Rendering/SceneResolveService.h"
#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Rect.h"
#include "Mathematics/WorldBounds.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "Pathfinding/DetourNavMap.h"
#include "Pathfinding/GridMap.h"
#include "Pathfinding/NavSurfaceFile.h"
#include "Pathfinding/NavigationWorld.h"
#include "Pathfinding/ObstacleAvoidance.h"
#include "Pathfinding/PathBuffer.h"
#include "SplineRecipes/SplineRecipesScriptApi.h"
#include "ECS/ChangeFilter.h"
#include "TerrainECS/PlanarHeightfieldEditCursor.h"
#include "Types/FlatMap.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <exception>
#include <optional>
#include <string>
#include <tuple>

namespace GameEngine::PathfindingECS
{

namespace
{

using Components::NavigationBakeFailure;
using Components::NavigationBakePhase;
using Components::NavigationBakeWait;
using Components::NavigationSurface;
using Components::NavigationSurfaceMode;

// ~2 seconds at 60 fps: long enough that a healthy drain never trips it, short enough that a
// wedged or starved gate surfaces while reproducible.
constexpr uint32 kGateStarvationWarnFrames = 120;
// The most cells a grid surface holds (2048 x 2048): about 90 MB of grid data.
constexpr uint64 kMaxGridCells = 2048ull * 2048ull;

// The authored fields a bake depends on, hashed, so a change after the bake shows in the status.
uint64 HashBakeSettings(const NavigationSurface& surface, const Components::WorldTransform* transform)
{
    using Hashing::Fnv1a64Value;
    uint64 hash = Hashing::kFnv1a64OffsetBasis;
    hash = Fnv1a64Value(hash, surface.Mode);
    hash = Fnv1a64Value(hash, surface.GridType);
    hash = Fnv1a64Value(hash, surface.AgentRadius);
    hash = Fnv1a64Value(hash, surface.AgentHeight);
    hash = Fnv1a64Value(hash, surface.MaxSlope);
    hash = Fnv1a64Value(hash, surface.StepHeight);
    hash = Fnv1a64Value(hash, surface.CellSize);
    hash = Fnv1a64Value(hash, surface.FitBounds);
    // Fitted bounds follow the sources; only authored bounds and their placement are settings.
    if (!surface.FitBounds)
    {
        for (const float32 value : {surface.Center.x, surface.Center.y, surface.Center.z, surface.Extent.x,
                                    surface.Extent.y, surface.Extent.z})
            hash = Fnv1a64Value(hash, value);
        if (transform)
            for (const float64 value : {transform->Position.X, transform->Position.Y, transform->Position.Z})
                hash = Fnv1a64Value(hash, value);
    }
    return Fnv1a64Value(hash, surface.AuthoredCells.ToGuid());
}

// The bake state NavigationSurfaceSystem publishes: everything in the component it writes, nothing
// an author edits.
void CopyBakeStatus(const NavigationSurface& from, NavigationSurface& to)
{
    to.BakePhase = from.BakePhase;
    to.BakeFailure = from.BakeFailure;
    to.BakeWait = from.BakeWait;
    to.MapHoldsBake = from.MapHoldsBake;
    to.BakedMode = from.BakedMode;
    to.BakeDone = from.BakeDone;
    to.BakeTotal = from.BakeTotal;
    to.BakedWalkable = from.BakedWalkable;
    to.BakedBytes = from.BakedBytes;
    to.BakeVersion = from.BakeVersion;
    to.StaleTiles = from.StaleTiles;
    to.TilesBuilt = from.TilesBuilt;
    to.TilesDirty = from.TilesDirty;
    to.TilesBaking = from.TilesBaking;
    to.BlockingTileX = from.BlockingTileX;
    to.BlockingTileZ = from.BlockingTileZ;
    to.BlockingPoint = from.BlockingPoint;
    to.BlockingModel = from.BlockingModel;
}

Pathfinding::NavMeshSettings MeshSettingsOf(const NavigationSurface& surface)
{
    Pathfinding::NavMeshSettings settings;
    settings.CellSize = surface.CellSize;
    settings.AgentRadius = surface.AgentRadius;
    settings.AgentHeight = surface.AgentHeight;
    settings.MaxSlope = surface.MaxSlope;
    settings.StepHeight = surface.StepHeight;
    return settings;
}

bool SameMesh(const Pathfinding::NavMeshSettings& a, const Pathfinding::NavMeshSettings& b)
{
    return a.CellSize == b.CellSize && a.AgentRadius == b.AgentRadius && a.AgentHeight == b.AgentHeight &&
           a.MaxSlope == b.MaxSlope && a.StepHeight == b.StepHeight;
}

// The chart a surface bakes into: one per surface, its origin at the bounds' minimum corner, so
// the surface's tiles run from (0, 0) and a wider surface than one chart's span is refused.
Pathfinding::NavMeshChart ChartOf(const NavigationBounds& bounds, const Pathfinding::NavMeshSettings& settings)
{
    Pathfinding::NavMeshChart chart;
    chart.Origin = bounds.Box.Min;
    chart.Span = static_cast<float32>(Pathfinding::kNavChartTilesPerSide) *
                 Pathfinding::DetourNavMap::GetTileSize(settings);
    return chart;
}

// True when the surface's map is the kind its Mode bakes into.
bool HoldsMapOfItsMode(const ECS::World& world, const NavigationSurface& surface)
{
    return surface.Mode == NavigationSurfaceMode::Grid ? ResolveNavigationSurfaceGrid(world, surface) != nullptr
                                                       : ResolveNavigationSurfaceMesh(world, surface) != nullptr;
}

// Gives the surface a map of its Mode. The map keeps its handle across bakes; a mode change needs the other
// kind of map. False, with an error in the log, when no map can be made.
bool EnsureMapOfItsMode(const ECS::World& world, ECS::EntityHandle entity, NavigationSurface& surface)
{
    if (HoldsMapOfItsMode(world, surface))
        return true;
    ResetNavigationSurfaceMap(world, surface);
    if (CreateNavigationSurfaceMap(world, surface).IsValid())
        return true;
    Logger::Log::Error("[PathfindingECS] Could not create a navigation map for entity {}", entity.ToString());
    return false;
}

// Marks the surface's map as holding `mesh`'s tiles: from here on agents walk them.
void PublishMesh(NavigationSurface& surface, const Pathfinding::DetourNavMap& mesh)
{
    surface.MapHoldsBake = true;
    surface.BakedMode = NavigationSurfaceMode::Mesh;
    surface.BakedWalkable = mesh.GetPolygonCount();
    surface.BakedBytes = mesh.GetTileDataBytes();
}

// SurfaceRecord::ServedTiles of saved tiles that do not go into the map.
constexpr size_t kNoServedTiles = std::numeric_limits<size_t>::max();

// Why the saved tiles of `data` may not serve before the bake: what they were made for that differs from the surface.
// Null when they may.
const char* SavedTilesRefusal(const Pathfinding::NavSurfaceData& data, const NavigationSurface& surface,
                              const Components::WorldTransform* transform, const NavigationTerrainSource& terrain)
{
    if (!NavigationBakedDataMatchesSettings(data, surface))
        return "another cell size or agent";
    // Without a terrain, fitted bounds are known once the models are in: the bake lays the mesh out again when they
    // differ from the saved ones.
    if (surface.FitBounds && !terrain.Query.IsValid())
        return nullptr;
    const NavigationBounds bounds = NavigationSurfaceBounds(surface, transform, terrain, NavigationStaticGeometry{});
    if (bounds.Empty)
        return "other bounds";
    const Pathfinding::NavMeshChart& saved = data.Profiles[0].Charts[0].Chart;
    Pathfinding::NavMeshChart now = ChartOf(bounds, MeshSettingsOf(surface));
    // The lowest height of a terrain is not final while its tiles and height modifiers load. It is not a part of the
    // choice: the bake lays the mesh out again when it differs in the end.
    if (surface.FitBounds)
        now.Origin.Y = saved.Origin.Y;
    return now == saved ? nullptr : "other bounds";
}

// What a bounds fit gives back: the sources it read, for the bake it lays out, and the box of their triangles.
struct FittedSources
{
    NavigationGeometrySources Sources;
    NavigationBounds Bounds;
};

// The job body of a bounds fit: fits the box to the sources' triangles, in the fitting frame. A bake builds the
// triangles again in its own frame and its own job.
FittedSources FitBoundsToSources(NavigationGeometrySources sources, JobSystem::WorkStealingThreadPool* pool,
                                 const std::atomic<bool>& cancelled)
{
    FittedSources fitted;
    if (cancelled.load(std::memory_order_relaxed))
        return fitted;
    CallBakeHookForTests(BakeHookPoint::GeometryBuild);
    fitted.Bounds = FitNavigationBoundsToSources(sources, pool, &cancelled);
    fitted.Sources = std::move(sources);
    return fitted;
}

using BoundsFitJob = NavigationBackgroundJob<NavigationGeometrySources, FittedSources>;

// Calls `take`, which takes a static triangle build's result and may rethrow what the build threw. True when it
// threw: the surface is Failed with GeometryBuild and the error is logged.
template <typename Take>
bool FailedToBuildGeometry(NavigationSurface& surface, ECS::EntityHandle entity, Take&& take)
{
    std::optional<std::string> buildError;
    try
    {
        take();
    }
    catch (const std::exception& error)
    {
        buildError = error.what();
    }
    catch (...)
    {
        buildError = "unknown error";
    }
    if (!buildError)
        return false;
    surface.BakePhase = NavigationBakePhase::Failed;
    surface.BakeFailure = NavigationBakeFailure::GeometryBuild;
    Logger::Log::Error("[PathfindingECS] Navigation surface on entity {}: the static geometry did not build: {}",
                       entity.ToString(), *buildError);
    return true;
}

void FailWithNoGeometry(NavigationSurface& surface, ECS::EntityHandle entity)
{
    surface.BakePhase = NavigationBakePhase::Failed;
    surface.BakeFailure = NavigationBakeFailure::NoGeometry;
    Logger::Log::Warning("[PathfindingECS] Navigation surface on entity {}: {}", entity.ToString(),
                         Navigation::FormatBakeStatus(surface));
}

uint32 CountWalkableCells(const Pathfinding::GridMap& grid)
{
    const uint8* blocked = grid.GetBlockedData();
    return static_cast<uint32>(std::count(blocked, blocked + grid.GetCellCount(), uint8{0}));
}

// A rectangle in world metres: X along world X, Y along world Z.
using WorldRect = Mathematics::Rect;

// Grid data bytes: cost, height, blocked and dynamic-blocked per cell.
uint64 GridDataBytes(const Pathfinding::GridMap& grid)
{
    return static_cast<uint64>(grid.GetCellCount()) * (sizeof(float32) * 2 + 2);
}

// A carving obstacle as gathered from the world: a vertical cylinder of Radius about Position that
// reaches HalfHeight above and below it.
struct ObstacleCarve
{
    Mathematics::WorldPosition Position;
    float32 Radius = 0.0f;
    float32 HalfHeight = 0.0f;

    bool operator==(const ObstacleCarve&) const = default;
};

using Carves = std::vector<std::pair<ECS::EntityHandle, ObstacleCarve>>;

// The carving obstacles in `world`, by entity: the cylinder each cuts.
void GatherCarves(ECS::World& world, Carves& carves)
{
    carves.clear();
    world.Query<ECS::Read<Components::NavigationObstacle>, ECS::Read<Components::WorldTransform>>().Each(
        [&](ECS::EntityHandle entity, const Components::NavigationObstacle& obstacle,
            const Components::WorldTransform& transform) {
            if (!obstacle.Carve || !(obstacle.Radius > 0.0f))
                return;
            carves.push_back({entity, {transform.GetPosition(), obstacle.Radius, obstacle.Height}});
        });
    std::sort(carves.begin(), carves.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
}

// The cylinders of `carves` in `chart`'s frame, as a bake of the chart reads them.
std::shared_ptr<const std::vector<NavigationCarve>> CarveCylinders(const Carves& carves,
                                                                   const Pathfinding::NavMeshChart& chart)
{
    auto cylinders = std::make_shared<std::vector<NavigationCarve>>();
    cylinders->reserve(carves.size());
    for (const auto& [entity, carve] : carves)
    {
        const Mathematics::Vector3 center = chart.ToChart(carve.Position);
        cylinders->push_back(
            {center.x, center.z, carve.Radius, center.y - carve.HalfHeight, center.y + carve.HalfHeight});
    }
    return cylinders;
}

// The XZ box a carve covers, with exact corners.
Mathematics::WorldBounds BoundsOf(const ObstacleCarve& carve)
{
    const Mathematics::Vector3 reach(carve.Radius, 0.0f, carve.Radius);
    const Mathematics::Vector3 back(-carve.Radius, 0.0f, -carve.Radius);
    return {carve.Position + back, carve.Position + reach};
}

// The boxes of the carves added, removed or changed between `before` and `after`: a changed carve
// dirties where it was and where it is.
void AppendChangedCarves(const Carves& before, const Carves& after, std::vector<Mathematics::WorldBounds>& out)
{
    size_t i = 0, j = 0;
    while (i < before.size() || j < after.size())
    {
        if (j == after.size() || (i < before.size() && before[i].first < after[j].first))
            out.push_back(BoundsOf(before[i++].second));
        else if (i == before.size() || after[j].first < before[i].first)
            out.push_back(BoundsOf(after[j++].second));
        else
        {
            if (!(before[i].second == after[j].second))
            {
                out.push_back(BoundsOf(before[i].second));
                out.push_back(BoundsOf(after[j].second));
            }
            ++i;
            ++j;
        }
    }
}

// True when a segment's XZ box touches the rectangle; all in one frame, X along X and the rectangle's Y
// along Z.
bool SegmentTouches(const Mathematics::Vector3& a, const Mathematics::Vector3& b, const Mathematics::Rect& rect)
{
    return std::max(a.x, b.x) >= rect.X && std::min(a.x, b.x) <= rect.Right() && std::max(a.z, b.z) >= rect.Y &&
           std::min(a.z, b.z) <= rect.Bottom();
}

// Asks every agent on `map` whose path crosses one of the `swapped` tiles to solve its path again;
// it keeps walking the old one until the new one lands (ReplanRequested). Crowd agents check their
// own corridor every step.
void ReplanAgentsCrossing(ECS::World& world, Pathfinding::NavMapHandle map, const Pathfinding::NavMeshSettings& settings,
                          const Pathfinding::NavMeshChart& chart, const std::vector<Pathfinding::NavTileKey>& swapped)
{
    // The tiles' rectangles and the path points are compared in the chart's frame.
    std::vector<Mathematics::Rect> rects;
    for (const Pathfinding::NavTileKey& key : swapped)
    {
        float32 minX = 0.0f, minZ = 0.0f, maxX = 0.0f, maxZ = 0.0f;
        Pathfinding::DetourNavMap::GetTileBounds(settings, key.X, key.Z, minX, minZ, maxX, maxZ);
        rects.push_back(Mathematics::Rect::FromEdges(minX, minZ, maxX, maxZ));
    }
    const Pathfinding::PathBuffer& paths = NavigationService::Get().GetPathBuffer();
    world.Query<ECS::Write<Components::NavigationAgentState>>().Each(
        [&](Components::NavigationAgentState& state) {
            if (!state.HasDestination || state.ReplanRequested ||
                Pathfinding::NavMapHandle{state.NavMapIndex, state.NavMapGeneration} != map)
                return;
            const Pathfinding::PathHandle path{state.PathIndex, state.PathGeneration};
            const uint32 count = path.IsValid() ? paths.GetPointCount(path) : 0u;
            for (uint32 i = 1; i < count && !state.ReplanRequested; ++i)
            {
                const Mathematics::Vector3 a = chart.ToChart(paths.GetPoint(path, i - 1));
                const Mathematics::Vector3 b = chart.ToChart(paths.GetPoint(path, i));
                state.ReplanRequested = std::any_of(rects.begin(), rects.end(), [&](const Mathematics::Rect& rect) {
                    return SegmentTouches(a, b, rect);
                });
            }
        });
}

// Asks every agent on `map` that walks a path to solve it again, after a bake replaced the map's
// content; it keeps walking the old path until the new one lands (ReplanRequested).
void ReplanAgentsOn(ECS::World& world, Pathfinding::NavMapHandle map)
{
    world.Query<ECS::Write<Components::NavigationAgentState>>().Each(
        [&](Components::NavigationAgentState& state) {
            if (state.HasDestination && !state.PathDirty &&
                Pathfinding::NavMapHandle{state.NavMapIndex, state.NavMapGeneration} == map &&
                (state.Status == Pathfinding::PathStatus::Complete || state.Status == Pathfinding::PathStatus::Partial))
                state.ReplanRequested = true;
        });
}

// Asks for the finest pages within half a page of `point` when the terrain pages its height
// (RequestFinestSurfaceHeights): a bake waiting there asks on every update it waits. False, asking
// nothing, when the terrain's pages have no source yet (a height store still cooking).
bool KeepTerrainHeightWindow(ECS::World& world, const NavigationTerrainSource& terrain,
                             const Mathematics::WorldPosition& point)
{
    uint32 pageX = 0;
    uint32 pageZ = 0;
    if (!terrain.Query.FinestPageAt(point, pageX, pageZ))
        return false;
    // The request adds one sample on each side.
    constexpr float32 kHalfPageSamples = 0.5f * static_cast<float32>(PageStreaming::kPageOwnedSamples) - 1.0f;
    const float32 halfX = kHalfPageSamples * terrain.Query.LatticeSpacingX();
    const float32 halfZ = kHalfPageSamples * terrain.Query.LatticeSpacingZ();
    const Mathematics::Rect around = Mathematics::Rect::FromEdges(-halfX, -halfZ, halfX, halfZ);
    // The next update samples the heights again, so the bake does not need the answer.
    std::ignore = TerrainECS::RequestFinestSurfaceHeights(world, point, {&around, 1});
    return true;
}

// Holds `surface`'s bake on the terrain height at `point`, which is not on the CPU yet: on the
// level-0 page there, or on the terrain's height data while its pages have no source.
void WaitForTerrainHeight(ECS::World& world, NavigationSurface& surface, const NavigationTerrainSource& terrain,
                          const Mathematics::WorldPosition& point)
{
    surface.BakePhase = NavigationBakePhase::Waiting;
    if (!KeepTerrainHeightWindow(world, terrain, point))
    {
        surface.BakeWait = NavigationBakeWait::TerrainData;
        return;
    }
    surface.BakeWait = NavigationBakeWait::TerrainPage;
    surface.BlockingPoint = point;
}

// The index of the tile of `tiles` along one axis that chart-local `local` lies in, held to one tile
// past either end so that an int32 holds it. False for NaN.
bool TryTileAt(float32 local, float32 tileSize, uint32 tiles, int32& outTile)
{
    const float32 quotient = std::floor(local / tileSize);
    if (std::isnan(quotient))
        return false;
    const float32 tile = std::clamp(quotient, -1.0f, static_cast<float32>(tiles));
    return Math::TryFloorToInteger(tile, outTile);
}

} // namespace

struct NavigationSurfaceSystem::SurfaceRecord
{
    uint64 WorldId = 0;
    uint64 LastUpdate = 0;
    // The map this system last bound the surface to. Undo and redo restore the component's bytes,
    // binding included; a map the restored bytes no longer name was made for this surface alone.
    Pathfinding::NavMapHandle BoundMap;
    // The bake state this system last published, put back over bytes an undo restored.
    bool HasStatus = false;
    NavigationSurface Status;
    // A bake should start as soon as its sources are ready.
    bool Pending = false;
    // SettingsHash holds the settings of the bake in the map (or in progress).
    bool KnowsSettings = false;
    uint64 SettingsHash = 0;
    std::unique_ptr<NavigationMeshBake> MeshBake;
    std::unique_ptr<NavigationGridBake> GridBake;
    // The fit of a fitted surface's box to the static triangles when no planar terrain gives it, and the baked
    // data for the bake it lays out once it ends.
    std::unique_ptr<BoundsFitJob> BoundsFit;
    std::shared_ptr<const Pathfinding::NavSurfaceData> BoundsFitBakedData;
    // What a mesh bake lays out in the mesh once its geometry job gives geometry (ApplyMeshLayout).
    struct MeshLayout
    {
        Pathfinding::NavMeshSettings Settings;
        Pathfinding::NavMeshChart Chart;
        uint32 TilesX = 0;
        uint32 TilesZ = 0;
        // The bake loads the tiles of BakedData: one that the mesh holds already stays in place.
        bool LoadsBakedData = false;
    };
    std::optional<MeshLayout> PendingLayout;
    // The tiles the mesh's last bake laid out from (0, 0): a bake over the same chart and extent
    // replaces them in place.
    uint32 MeshTilesX = 0;
    uint32 MeshTilesZ = 0;
    // An asset load the waiting bake requested.
    struct AssetLoad
    {
        AssetFuture Load;
        bool Reported = false;
    };
    // The models the waiting bake reads that it requested, until the bake starts.
    FlatMap<GUID, AssetLoad> ModelLoads;
    // The models that were not resident at the last scan of the scene, and the first of them that can still load.
    std::vector<UnloadedNavigationModel> ListedModels;
    size_t NextListed = 0;
    // The pending bake was asked for (RequestBake): it builds every tile and loads none from
    // BakedData.
    bool ExplicitBake = false;
    // The load of BakedData the waiting bake requested, and the asset it is for.
    GUID BakedDataGuid;
    std::optional<AssetLoad> BakedDataLoad;
    // The data whose tiles go into the map before the bake starts (ServeBakedData), and how many of them are in it:
    // kNoServedTiles when none goes in.
    std::shared_ptr<const Pathfinding::NavSurfaceData> ServedData;
    size_t ServedTiles = 0;

    // What the mesh holds, for turning a world rectangle into its tiles: set by a bake, or read
    // back from a mesh this record did not bake.
    bool MeshKnown = false;
    Pathfinding::NavMeshSettings MeshSettings;
    Pathfinding::NavMeshChart MeshChart;
    uint32 TerrainStride = 1;
    // The dirty queue: tiles to rebake, oldest first, each once. A tile marked again while its
    // rebake runs is queued again: its snapshot is older than the change.
    std::deque<Pathfinding::NavTileKey> DirtyQueue;
    // Hashed: the drain erases tiles in queue order; a sorted set moves the keys after each erased key.
    std::unordered_set<Pathfinding::NavTileKey, Pathfinding::NavTileKeyHash> Dirty;
    // Tiles loaded from BakedData whose content changed since; each is in the queue too. Hashed: its
    // first tile is the blocking tile that the surface shows, so its order is observable.
    std::unordered_set<Pathfinding::NavTileKey, Pathfinding::NavTileKeyHash> Stale;
    // The rebake in flight: at most kTileRebakesPerUpdate tiles.
    std::unique_ptr<NavigationMeshBake> Rebake;
    // The terrain edits seen so far.
    TerrainECS::PlanarHeightfieldEditCursor TerrainEdits;
    // The carving obstacles the mesh was last built with, as of the CarveWatch version.
    Carves BuiltCarves;
    uint64 CarvesVersion = 0;
    // The static geometry the dirty tiles rebake with: the bake's, gathered again when a MarkDirty
    // box arrives, the one signal that geometry the surface does not watch changed.
    std::shared_ptr<const NavigationStaticGeometry> Geometry;
    // MarkDirty boxes kept until the surface is baked and takes them.
    std::vector<NavigationDirtyBox> PendingBoxes;

    // Queues every tile of the mesh whose rectangle, widened by the border its build reads, touches
    // the XZ rectangle of `box`.
    void MarkDirty(const Mathematics::WorldBounds& box)
    {
        const float32 tileSize = Pathfinding::DetourNavMap::GetTileSize(MeshSettings);
        const float32 border = Pathfinding::DetourNavMap::GetTileBorder(MeshSettings);
        const Mathematics::Vector3 low = MeshChart.ToChart(box.Min);
        const Mathematics::Vector3 high = MeshChart.ToChart(box.Max);
        int32 x0 = 0, z0 = 0, x1 = 0, z1 = 0;
        if (!TryTileAt(low.x - border, tileSize, MeshTilesX, x0) ||
            !TryTileAt(low.z - border, tileSize, MeshTilesZ, z0) ||
            !TryTileAt(high.x + border, tileSize, MeshTilesX, x1) ||
            !TryTileAt(high.z + border, tileSize, MeshTilesZ, z1))
            return;
        x0 = std::max(0, x0);
        z0 = std::max(0, z0);
        x1 = std::min(static_cast<int32>(MeshTilesX) - 1, x1);
        z1 = std::min(static_cast<int32>(MeshTilesZ) - 1, z1);
        for (int32 z = z0; z <= z1; ++z)
            for (int32 x = x0; x <= x1; ++x)
                Queue({MeshChart.Id, x, z});
    }

    void Queue(const Pathfinding::NavTileKey& key)
    {
        if (Dirty.insert(key).second)
            DirtyQueue.push_back(key);
    }
};

struct NavigationSurfaceSystem::CarveWatch
{
    uint64 WorldId = 0;
    bool Primed = false;
    std::size_t Structure = 0;
    ECS::ChangeGate ObstacleGate;
    ECS::ChangeGate TransformGate;
    // Counts the changes of Carves.
    uint64 Version = 0;
    Carves Current;
    Carves Scratch;

    // Gathers the carves again when an obstacle was added, removed, changed or moved since the last
    // update, and counts a change when they differ.
    void Update(ECS::World& world)
    {
        // Entry-sampled before the queries, as ECS/ChangeFilter.h requires.
        const uint64 entryVersion = world.GetGlobalSystemVersion();
        const std::size_t structure = world.GetStructuralChangeVersion();
        if (WorldId != world.GetWorldId())
        {
            // Version keeps counting across worlds, so no surface's count from another world matches.
            const uint64 version = Version + 1;
            *this = {};
            Version = version;
            WorldId = world.GetWorldId();
        }
        bool changed = !Primed || structure != Structure;
        if (!changed)
        {
            auto obstacles = world.Query<ECS::Read<Components::NavigationObstacle>>();
            changed = obstacles.ColumnChangedSince<Components::NavigationObstacle>(ObstacleGate);
            auto moved = world.Query<ECS::Read<Components::WorldTransform>>();
            moved.With<Components::NavigationObstacle>();
            if (moved.ColumnChangedSince<Components::WorldTransform>(TransformGate))
                changed = true;
        }
        ObstacleGate.LastRunVersion = entryVersion;
        TransformGate.LastRunVersion = entryVersion;
        Structure = structure;
        Primed = true;
        if (!changed)
            return;
        GatherCarves(world, Scratch);
        if (Scratch != Current)
        {
            std::swap(Scratch, Current);
            ++Version;
        }
    }
};

NavigationSurfaceSystem::NavigationSurfaceSystem()
    : m_CarveWatch(std::make_unique<CarveWatch>()), m_AsyncState(std::make_shared<AsyncState>())
{
}

NavigationSurfaceSystem::~NavigationSurfaceSystem() = default;

void NavigationSurfaceSystem::UpdateAuthoredCellsWatch()
{
    AssetManager* assetManager = EngineCore::GetInstance().TryGetAssetManager();
    if (!assetManager)
        return;

    // Cheap per-frame gate. Mounting or rebinding an asset source is the only thing that can move
    // the project root, and both bump this counter, so an unchanged version means the watch is
    // still pointed at the right place.
    const uint64 sourceSetVersion = assetManager->GetSourceSetVersion();
    if (sourceSetVersion == m_WatchedSourceSetVersion)
        return;
    m_WatchedSourceSetVersion = sourceSetVersion;

    const std::filesystem::path assetRoot = assetManager->GetAssetRoot();
    if (assetRoot == m_WatchedAssetRoot)
        return;

    // Release the old root's subscription before taking one on the new root: the editor rebinds
    // the project source in-process when the user opens a different project.
    m_NavGridWatchSub.reset();
    m_WatchedAssetRoot.clear();
    if (assetRoot.empty())
        return;

    // Watching is armed during editor startup, before the first frame ticks. Where it is not armed
    // (player, tests, UI replay) there is nothing to subscribe to; the next mount or rebind retries.
    auto& watchService = FileWatchingService::GetInstance();
    if (!watchService.IsWatching())
        return;

    // The callback touches only the shared state. Destroying a subscription waits for a callback
    // already running, so none runs after the system.
    auto asyncState = m_AsyncState;
    FilePattern gridPattern(assetRoot, ".*", {".navgrid"}, true);
    m_NavGridWatchSub.emplace(watchService.Subscribe(gridPattern, [asyncState](const FileChangeEvent& event) {
        if (event.Type == FileChangeType::Modified)
        {
            std::lock_guard lock(asyncState->Mutex);
            asyncState->AuthoredCellsChanged = true;
        }
    }));
    m_WatchedAssetRoot = assetRoot;
}

void NavigationSurfaceSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    auto* navWorld = NavigationService::TryGet();
    if (!navWorld)
        return;

    // Path solves read maps unlocked (NavigationWorld's thread-safety contract), so every map
    // mutation this system makes — creating, re-baking, applying tiles and dynamic obstacles — must
    // wait until no solve runs. Every trigger (BakeRequested, a pending bake, a mesh bake's
    // finished tiles) persists across frames, so a deferred frame retries on the next one.
    //
    // Solves run only inside NavigationPathfindingSystem's exclusive Update
    // (NavigationWorld::SolveGridPaths), which finishes them before it returns, so
    // HasActivePathJobs() is false whenever this system runs and the gate never fires in the
    // engine's own schedule. It stays the guard for a caller that could overlap a solve.
    if (navWorld->HasActivePathJobs())
    {
        ++m_GateDeferredFrames;
        if (m_GateDeferredFrames == kGateStarvationWarnFrames)
        {
            Logger::Log::Warning("[PathfindingECS] NavigationSurfaceSystem: map updates deferred for {} consecutive "
                                 "frames by running path solves; surfaces are not baking or applying obstacles",
                                 kGateStarvationWarnFrames);
        }
        return;
    }
    m_GateDeferredFrames = 0;
    ++m_UpdateIndex;

    UpdateAuthoredCellsWatch();
    m_CarveWatch->Update(world);
    m_DirtyBoxes.clear();
    NavigationService::TakeDirtyBoxes(world.GetWorldId(), m_DirtyBoxes);
    bool authoredCellsChanged = false;
    {
        std::lock_guard lock(m_AsyncState->Mutex);
        std::swap(authoredCellsChanged, m_AsyncState->AuthoredCellsChanged);
    }

    JobSystem::WorkStealingThreadPool* pool = EngineCore::GetInstance().FindJobSystem();

    world.Query<ECS::Write<NavigationSurface>, ECS::Optional<Components::Transform>,
                ECS::Optional<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle entity, NavigationSurface& surface, const Components::Transform* local,
                  const Components::WorldTransform* transform) {
            if (authoredCellsChanged && surface.Mode == NavigationSurfaceMode::Grid && !surface.AuthoredCells.IsNull())
                surface.BakeRequested = true;
            // A surface whose WorldTransform holds no pose yet has no position to bake around;
            // one with no Transform at all sits at the origin.
            const bool placed = !local || (transform && transform->HoldsPose(local != nullptr));
            UpdateSurface(world, entity, surface, placed ? transform : nullptr, placed, pool);
        });

    // A record not visited this update belongs to a surface that is gone: dropping it cancels its
    // bake's jobs, which own everything they touch.
    m_Surfaces.EraseIf([this](const ECS::EntityHandle&, const std::unique_ptr<SurfaceRecord>& record) {
        return record->LastUpdate != m_UpdateIndex;
    });
    ReleaseUnboundMaps(world);

    // Last step so freshly baked grids also carry this frame's obstacle marks. NavigationPathfindingSystem
    // solves in the next wave, so paths computed this frame see this frame's obstacles.
    ApplyDynamicObstacles(world);
}

void NavigationSurfaceSystem::UpdateSurface(ECS::World& world, ECS::EntityHandle entity, NavigationSurface& surface,
                                            const Components::WorldTransform* transform, bool placed,
                                            JobSystem::WorkStealingThreadPool* pool)
{
    std::unique_ptr<SurfaceRecord>& slot = m_Surfaces.GetOrInsert(entity);
    if (!slot || slot->WorldId != world.GetWorldId())
    {
        slot = std::make_unique<SurfaceRecord>();
        slot->WorldId = world.GetWorldId();
    }
    SurfaceRecord& record = *slot;
    record.LastUpdate = m_UpdateIndex;

    if (record.HasStatus)
        CopyBakeStatus(record.Status, surface);
    for (const NavigationDirtyBox& box : m_DirtyBoxes)
        if (box.Surface == entity)
            record.PendingBoxes.push_back(box);
    const Pathfinding::NavMapHandle bound = ResolveNavigationSurfaceMap(world, surface);
    if (record.BoundMap.IsValid() && record.BoundMap != bound)
    {
        m_Unbound.push_back(record.BoundMap);
        record.BoundMap = {};
    }

    // A surface with no live map bakes as soon as it is seen: a new surface, a loaded scene, a world
    // restored from bytes whose maps were released.
    // A bake or a bounds fit in flight has no map to bake into, so it is cancelled.
    if (!bound.IsValid())
    {
        ForgetNavigationSurfaceMap(surface);
        record.Pending = true;
        record.GridBake.reset();
        record.BoundsFit.reset();
        record.MeshBake.reset();
        record.PendingLayout.reset();
        // Saved tiles that served went with the map, so they go in again. Refused ones stay refused.
        if (record.ServedTiles != kNoServedTiles)
            record.ServedData.reset();
    }
    if (surface.BakeRequested)
    {
        surface.BakeRequested = false;
        record.Pending = true;
        record.ExplicitBake = true;
    }
    // A phase this system is not running came with the component's bytes (an undo restoring a
    // snapshot taken mid-bake, a bake another system instance started): bake again.
    const bool inProgress = surface.BakePhase == NavigationBakePhase::Baking || surface.BakePhase == NavigationBakePhase::Waiting;
    if (inProgress && !record.MeshBake && !record.GridBake && !record.BoundsFit)
        record.Pending = true;
    // A surface runs one grid bake at a time. A finished one read newer sources than the map holds,
    // so it is published even when another bake is pending; a bake requested while one runs waits
    // for it and starts from a fresh snapshot in the update that publishes it. Publishing comes
    // before StartBake, so a grid bake started on the pool is published in a later update.
    if (record.GridBake)
        PublishGridBake(world, entity, surface, record);
    // A finished bounds fit lays out its bake. A fit that a request outdated lays out nothing, and StartBake
    // below starts a new fit in the same update.
    if (record.BoundsFit && placed)
        FinishBoundsFit(world, entity, surface, transform, pool, record);
    if (record.Pending && placed && !record.GridBake && !record.BoundsFit)
        StartBake(world, entity, surface, transform, pool, record);
    if (record.MeshBake)
        StepMeshBake(world, entity, surface, pool, record);
    if (surface.Mode == NavigationSurfaceMode::Mesh && surface.BakedMode == NavigationSurfaceMode::Mesh &&
        surface.BakePhase == NavigationBakePhase::Baked && !record.MeshBake && !record.Pending)
        UpdateDirtyTiles(world, entity, surface, transform, pool, record);

    surface.SettingsChanged = record.KnowsSettings && surface.BakePhase == NavigationBakePhase::Baked &&
                              record.SettingsHash != HashBakeSettings(surface, transform);

    record.BoundMap = ResolveNavigationSurfaceMap(world, surface);
    CopyBakeStatus(surface, record.Status);
    record.HasStatus = true;
}

void NavigationSurfaceSystem::ReleaseUnboundMaps(ECS::World& world)
{
    if (m_Unbound.empty())
        return;
    // A map some surface still names stays: an entity copied inside the world binds its
    // original's map until the copy is repaired.
    world.Query<ECS::Read<NavigationSurface>>().Each([&](const NavigationSurface& surface) {
        const auto named = ResolveNavigationSurfaceMap(world, surface);
        std::erase(m_Unbound, named);
    });
    for (const auto handle : m_Unbound)
        ReleaseNavigationMap(handle);
    m_Unbound.clear();
}

void NavigationSurfaceSystem::StartBake(ECS::World& world, ECS::EntityHandle entity, NavigationSurface& surface,
                                        const Components::WorldTransform* transform,
                                        JobSystem::WorkStealingThreadPool* pool, SurfaceRecord& record)
{
    GE_CPU_PROFILE_SCOPE("Navigation.StartBake");
    const NavigationTerrainSource terrain = ResolveNavigationTerrainSource(world, transform);
    // The saved tiles need no terrain, recipe or model: they go in before the bake waits for those.
    std::shared_ptr<const Pathfinding::NavSurfaceData> bakedData;
    if (surface.Mode == NavigationSurfaceMode::Mesh && !record.ExplicitBake && !surface.BakedData.IsNull())
    {
        bool loading = false;
        bakedData = ResolveBakedData(entity, surface, record, loading);
        if (loading || (bakedData && !ServeBakedData(world, entity, surface, transform, terrain, bakedData, record)))
        {
            surface.BakePhase = NavigationBakePhase::Waiting;
            surface.BakeWait = NavigationBakeWait::BakedData;
            return;
        }
    }
    if (terrain.Loading)
    {
        surface.BakePhase = NavigationBakePhase::Waiting;
        surface.BakeWait = NavigationBakeWait::TerrainData;
        return;
    }
    // The recipes write roads, walls and the ground under them: a bake before they settle reads
    // part of the scene. This update runs on a job, so it calls the recipe check that a job can call.
    if (!SplineRecipes::IsSceneSettledAtLastUpdate(world))
    {
        surface.BakePhase = NavigationBakePhase::Waiting;
        surface.BakeWait = NavigationBakeWait::SplineRecipes;
        return;
    }
    if (const GUID model = FirstLoadingModel(world, entity, record); !model.IsNull())
    {
        surface.BakePhase = NavigationBakePhase::Waiting;
        surface.BakeWait = NavigationBakeWait::Model;
        surface.BlockingModel.Set(model);
        return;
    }
    record.ModelLoads.Clear();
    record.ListedModels.clear();
    record.NextListed = 0;
    record.BakedDataLoad.reset();
    record.ServedData.reset();
    record.ExplicitBake = false;
    record.Pending = false;
    record.MeshBake.reset();
    record.PendingLayout.reset();
    record.KnowsSettings = true;
    record.SettingsHash = HashBakeSettings(surface, transform);

    if (!EnsureMapOfItsMode(world, entity, surface))
    {
        record.Pending = true;
        return;
    }

    // Bounds fitted with no planar terrain are the box of the static triangles: a job builds them to fit the
    // box, and the update after it ends lays the bake out (FinishBoundsFit). This update takes the snapshot only.
    if (surface.FitBounds && !terrain.Query.IsValid())
    {
        record.BoundsFit = std::make_unique<BoundsFitJob>(SnapshotNavigationGeometrySources(world, FindEngineMeshRegistry()),
                                                          pool, FitBoundsToSources);
        record.BoundsFitBakedData = std::move(bakedData);
        surface.BakePhase = NavigationBakePhase::Baking;
        surface.BakeFailure = NavigationBakeFailure::None;
        surface.BakeDone = 0;
        surface.BakeTotal = 0;
        // With no pool the fit ran in the constructor: the bake is laid out in this update.
        if (!pool)
            FinishBoundsFit(world, entity, surface, transform, pool, record);
        return;
    }
    const NavigationBounds bounds = NavigationSurfaceBounds(surface, transform, terrain, NavigationStaticGeometry{});
    LayOutBake(world, entity, surface, terrain, bounds, std::nullopt, std::move(bakedData), pool, record);
}

void NavigationSurfaceSystem::FinishBoundsFit(ECS::World& world, ECS::EntityHandle entity, NavigationSurface& surface,
                                              const Components::WorldTransform* transform,
                                              JobSystem::WorkStealingThreadPool* pool, SurfaceRecord& record)
{
    if (!record.BoundsFit->IsFinished())
        return;
    const std::unique_ptr<BoundsFitJob> fit = std::move(record.BoundsFit);
    std::shared_ptr<const Pathfinding::NavSurfaceData> bakedData = std::move(record.BoundsFitBakedData);
    // A request during the fit outdated it: StartBake fits again from a new snapshot in this update.
    if (record.Pending)
        return;
    FittedSources fitted;
    if (FailedToBuildGeometry(surface, entity, [&fitted, &fit] { fitted = fit->Take(); }))
        return;
    // The terrain and the map are main-thread state, and an edit or an undo during the fit can change the
    // surface: a fit that no longer gives its bounds is dropped, and the bake starts over.
    const NavigationTerrainSource terrain = ResolveNavigationTerrainSource(world, transform);
    if (terrain.Loading || terrain.Query.IsValid() || !surface.FitBounds || !HoldsMapOfItsMode(world, surface))
    {
        record.Pending = true;
        return;
    }
    record.SettingsHash = HashBakeSettings(surface, transform);
    LayOutBake(world, entity, surface, terrain, fitted.Bounds, std::move(fitted.Sources), std::move(bakedData), pool,
               record);
}

void NavigationSurfaceSystem::LayOutBake(ECS::World& world, ECS::EntityHandle entity, NavigationSurface& surface,
                                         const NavigationTerrainSource& terrain, const NavigationBounds& bounds,
                                         std::optional<NavigationGeometrySources> sources,
                                         std::shared_ptr<const Pathfinding::NavSurfaceData> bakedData,
                                         JobSystem::WorkStealingThreadPool* pool, SurfaceRecord& record)
{
    if (terrain.ReachesPlanetRelief(bounds))
    {
        surface.BakePhase = NavigationBakePhase::Failed;
        surface.BakeFailure = NavigationBakeFailure::SphericalTerrain;
        Logger::Log::Warning("[PathfindingECS] Navigation surface on entity {}: {}", entity.ToString(),
                             Navigation::FormatBakeStatus(surface));
        return;
    }
    surface.BakeFailure = NavigationBakeFailure::None;
    if (bounds.Empty)
    {
        FailWithNoGeometry(surface, entity);
        return;
    }
    // With no terrain inside the bounds, only a static triangle gives ground there. The bake's job builds the
    // triangles in the bake's frame, so it checks that one lies inside.
    std::optional<NavigationBounds> requiredInside;
    if (!terrain.OverlapsXZ(bounds.Box.Min, bounds.Box.Max))
        requiredInside = bounds;

    if (surface.Mode == NavigationSurfaceMode::Grid)
        StartGridBake(world, entity, surface, terrain, bounds, std::move(sources), std::move(requiredInside), pool,
                      record);
    else
        StartMeshBake(world, entity, surface, terrain, bounds, std::move(sources), std::move(requiredInside),
                      std::move(bakedData), pool, record);
}

std::shared_ptr<const Pathfinding::NavSurfaceData> NavigationSurfaceSystem::ResolveBakedData(
    ECS::EntityHandle entity, const NavigationSurface& surface, SurfaceRecord& record, bool& outLoading)
{
    outLoading = false;
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (!assets)
        return nullptr;
    const GUID guid = surface.BakedData.ToGuid();
    if (record.BakedDataGuid != guid)
    {
        record.BakedDataGuid = guid;
        record.BakedDataLoad.reset();
    }
    if (const auto asset = assets->GetAsset(guid); asset && asset->IsLoaded() &&
                                                    asset->GetType() == AssetType::NavigationSurfaceData)
        return static_cast<const NavSurfaceAsset&>(*asset).GetData();
    // Agents wait for this file. A scene's load requests it before the models (RequestSavedTiles): the file queue takes
    // the files of one priority in the order of their requests.
    if (!record.BakedDataLoad)
        record.BakedDataLoad = SurfaceRecord::AssetLoad{assets->LoadAssetAsync(guid, AssetLoadPriority::Awaited)};
    SurfaceRecord::AssetLoad& load = *record.BakedDataLoad;
    if (load.Load.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
    {
        outLoading = true;
        return nullptr;
    }
    if (const auto asset = assets->GetAsset(guid); load.Load.get() && asset && asset->IsLoaded() &&
                                                    asset->GetType() == AssetType::NavigationSurfaceData)
        return static_cast<const NavSurfaceAsset&>(*asset).GetData();
    if (!load.Reported)
    {
        load.Reported = true;
        Logger::Log::Warning("[PathfindingECS] Navigation surface on entity {}: its baked data {} could not be "
                             "loaded; the surface bakes instead",
                             entity.ToString(), guid.ToString());
    }
    return nullptr;
}

bool NavigationSurfaceSystem::ServeBakedData(ECS::World& world, ECS::EntityHandle entity, NavigationSurface& surface,
                                             const Components::WorldTransform* transform,
                                             const NavigationTerrainSource& terrain,
                                             const std::shared_ptr<const Pathfinding::NavSurfaceData>& data,
                                             SurfaceRecord& record)
{
    if (surface.MapHoldsBake)
        return true;
    if (record.ServedData != data)
    {
        // Decided once for each data, so a surface that waits does not read the terrain's height range again.
        record.ServedData = data;
        record.ServedTiles = kNoServedTiles;
        const char* refusal = SavedTilesRefusal(*data, surface, transform, terrain);
        if (refusal)
        {
            Logger::Log::Info("[PathfindingECS] Navigation surface on entity {}: its saved tiles are not used, because "
                              "they were made for {}; agents wait for the bake",
                              entity.ToString(), refusal);
            return true;
        }
        const Pathfinding::NavSurfaceChart& saved = data->Profiles[0].Charts[0];
        uint32 tilesX = 0, tilesZ = 0;
        for (const Pathfinding::NavSurfaceTile& tile : saved.Tiles)
        {
            tilesX = std::max(tilesX, static_cast<uint32>(tile.X) + 1u);
            tilesZ = std::max(tilesZ, static_cast<uint32>(tile.Z) + 1u);
        }
        if (!EnsureMapOfItsMode(world, entity, surface) ||
            !StartEmptyMesh(world, surface, MeshSettingsOf(surface), saved.Chart, tilesX, tilesZ, record))
            return true;
        record.ServedTiles = 0;
    }
    if (record.ServedTiles == kNoServedTiles)
        return true;

    const Pathfinding::NavSurfaceChart& saved = data->Profiles[0].Charts[0];
    auto* mesh = ResolveNavigationSurfaceMesh(world, surface);
    const size_t end = std::min<size_t>(record.ServedTiles + kTileSnapshotsPerUpdate, saved.Tiles.size());
    for (; record.ServedTiles < end; ++record.ServedTiles)
    {
        const Pathfinding::NavSurfaceTile& tile = saved.Tiles[record.ServedTiles];
        // A tile that the mesh refuses stays out: the bake counts it as stale and builds it.
        if (mesh->AddTile({{saved.Chart.Id, tile.X, tile.Z}, tile.Data, tile.PolygonCount, tile.ContentHash}))
            ++surface.BakeVersion;
    }
    if (record.ServedTiles < saved.Tiles.size())
        return false;
    if (mesh->GetTileCount() > 0)
    {
        PublishMesh(surface, *mesh);
        Logger::Log::Info("[PathfindingECS] Navigation surface on entity {}: its {} saved tiles are in use; the bake "
                          "checks them once its sources are loaded",
                          entity.ToString(), saved.Tiles.size());
    }
    return true;
}

GUID NavigationSurfaceSystem::FirstLoadingModel(ECS::World& world, ECS::EntityHandle entity, SurfaceRecord& record)
{
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (!assets)
        return GUID::Null();
    if (const GUID loading = NextListedModel(world, entity, *assets, record); !loading.IsNull())
        return loading;
    // Nothing of the last list is left to wait for. A model that came into the scene since then is in a new one.
    FindUnloadedNavigationModels(world, record.ListedModels);
    record.NextListed = 0;
    for (const auto& [model, shownBy] : record.ListedModels)
        if (!Engine::Renderer::IsHeldBySceneResolve(world, shownBy) && !record.ModelLoads.Contains(model))
            record.ModelLoads.InsertOrAssign(model, SurfaceRecord::AssetLoad{assets->LoadAssetAsync(model)});
    return NextListedModel(world, entity, *assets, record);
}

GUID NavigationSurfaceSystem::NextListedModel(ECS::World& world, ECS::EntityHandle entity, AssetManager& assets,
                                              SurfaceRecord& record)
{
    for (; record.NextListed < record.ListedModels.size(); ++record.NextListed)
    {
        const auto& [model, shownBy] = record.ListedModels[record.NextListed];
        // The entity can be gone or show another model. When a second entity shows this one, the next scan lists it.
        const auto* renderer = world.GetComponent<Components::MeshRenderer>(shownBy);
        if (!renderer || renderer->modelAssetGuid.ToGuid() != model || assets.IsAssetLoaded(model))
            continue;
        if (Engine::Renderer::IsHeldBySceneResolve(world, shownBy))
            return model;
        // The resolve can let go of an entity without its model: then the bake requests it.
        SurfaceRecord::AssetLoad* found = record.ModelLoads.Find(model);
        SurfaceRecord::AssetLoad& load =
            found ? *found
                  : record.ModelLoads.InsertOrAssign(model, SurfaceRecord::AssetLoad{assets.LoadAssetAsync(model)});
        if (load.Load.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
            return model;
        // A load that landed after the list was made is read by the gather that follows; only a
        // load that ended without the asset is reported.
        if (!load.Reported && !load.Load.get())
        {
            load.Reported = true;
            Logger::Log::Warning("[PathfindingECS] Navigation surface on entity {}: model {} could not be loaded; "
                                 "the bake goes ahead without it",
                                 entity.ToString(), model.ToString());
        }
    }
    return GUID::Null();
}

void NavigationSurfaceSystem::StartMeshBake(ECS::World& world, ECS::EntityHandle entity, NavigationSurface& surface,
                                            const NavigationTerrainSource& terrain, const NavigationBounds& bounds,
                                            std::optional<NavigationGeometrySources> sources,
                                            std::optional<NavigationBounds> requiredInside,
                                            std::shared_ptr<const Pathfinding::NavSurfaceData> bakedData,
                                            JobSystem::WorkStealingThreadPool* pool, SurfaceRecord& record)
{
    const Pathfinding::NavMeshSettings settings = MeshSettingsOf(surface);
    if (!(settings.CellSize > 0.0f && std::isfinite(settings.CellSize)))
    {
        surface.BakePhase = NavigationBakePhase::Failed;
        surface.BakeFailure = NavigationBakeFailure::RefusedSettings;
        Logger::Log::Warning("[PathfindingECS] Navigation surface on entity {}: {}: Cell Size is not a positive "
                             "finite number",
                             entity.ToString(), Navigation::FormatBakeStatus(surface));
        return;
    }
    const NavigationBakeExtent extent = NavigationBakeExtentOf(surface, bounds);
    const uint64 tiles = extent.Count();
    if (extent.X > Pathfinding::kNavChartTilesPerSide || extent.Z > Pathfinding::kNavChartTilesPerSide)
    {
        surface.BakePhase = NavigationBakePhase::Failed;
        surface.BakeFailure = NavigationBakeFailure::TooLarge;
        surface.BakeTotal = static_cast<uint32>(std::min<uint64>(tiles, UINT32_MAX));
        Logger::Log::Warning("[PathfindingECS] Navigation surface on entity {}: {}", entity.ToString(),
                             Navigation::FormatBakeStatus(surface));
        return;
    }
    if (const char* refusal = Pathfinding::DetourNavMap::RefuseSettings(settings))
    {
        surface.BakePhase = NavigationBakePhase::Failed;
        surface.BakeFailure = NavigationBakeFailure::RefusedSettings;
        Logger::Log::Warning("[PathfindingECS] Navigation surface on entity {}: {}: {}", entity.ToString(),
                             Navigation::FormatBakeStatus(surface), refusal);
        return;
    }

    const Pathfinding::NavMeshChart chart = ChartOf(bounds, settings);
    // A bake builds every tile from the current state: it supersedes the dirty queue, and the
    // terrain edits and the carves before it are in it.
    record.DirtyQueue.clear();
    record.Dirty.clear();
    record.Stale.clear();
    record.Rebake.reset();
    record.TerrainEdits.Reset(terrain.Query);
    record.BuiltCarves = m_CarveWatch->Current;
    record.CarvesVersion = m_CarveWatch->Version;
    record.Geometry.reset();
    surface.TilesDirty = 0;
    surface.TilesBaking = 0;
    // The mesh takes the layout once the geometry job gives geometry: until then, and after a bake that
    // fails on its geometry, the old tiles serve.
    const bool useSavedData = bakedData && NavigationBakedDataMatches(*bakedData, surface, chart);
    record.PendingLayout = SurfaceRecord::MeshLayout{settings, chart, extent.X, extent.Z, useSavedData};
    record.TerrainStride = TerrainLatticeStride(terrain, settings.CellSize);
    std::vector<Pathfinding::NavTileKey> keys;
    keys.reserve(tiles);
    for (uint32 z = 0; z < extent.Z; ++z)
        for (uint32 x = 0; x < extent.X; ++x)
            keys.push_back({chart.Id, static_cast<int32>(x), static_cast<int32>(z)});
    if (bakedData && !useSavedData)
        Logger::Log::Info("[PathfindingECS] Navigation surface on entity {}: its baked data was made for other "
                          "settings or bounds; the surface bakes",
                          entity.ToString());
    surface.BakePhase = NavigationBakePhase::Baking;
    surface.BakeDone = 0;
    surface.BakeTotal = static_cast<uint32>(tiles);
    if (useSavedData)
        Logger::Log::Info("[PathfindingECS] Navigation surface on entity {}: {}, from saved data", entity.ToString(),
                          Navigation::FormatBakeStatus(surface));
    else
        Logger::Log::Info("[PathfindingECS] Navigation surface on entity {}: {}", entity.ToString(),
                          Navigation::FormatBakeStatus(surface));
    if (!sources)
        sources = SnapshotNavigationGeometrySources(world, FindEngineMeshRegistry());
    record.MeshBake = std::make_unique<NavigationMeshBake>(settings, chart, std::move(keys), std::move(*sources),
                                                           std::move(requiredInside), pool,
                                                           CarveCylinders(record.BuiltCarves, chart), record.TerrainStride);
    if (useSavedData)
        record.MeshBake->UseBakedTiles(std::move(bakedData));
}

bool NavigationSurfaceSystem::StartEmptyMesh(ECS::World& world, NavigationSurface& surface,
                                             const Pathfinding::NavMeshSettings& settings,
                                             const Pathfinding::NavMeshChart& chart, uint32 tilesX, uint32 tilesZ,
                                             SurfaceRecord& record)
{
    if (auto* crowd = NavigationService::Get().GetCrowd(ResolveNavigationSurfaceMap(world, surface)))
        crowd->Shutdown();
    record.MeshTilesX = tilesX;
    record.MeshTilesZ = tilesZ;
    surface.MapHoldsBake = false;
    return ResolveNavigationSurfaceMesh(world, surface)->Initialize(settings, chart);
}

bool NavigationSurfaceSystem::ApplyMeshLayout(ECS::World& world, NavigationSurface& surface, SurfaceRecord& record)
{
    const SurfaceRecord::MeshLayout layout = *record.PendingLayout;
    record.PendingLayout.reset();
    auto* mesh = ResolveNavigationSurfaceMesh(world, surface);
    // A bake with the same tiles replaces them one at a time, so the old tiles serve until each new
    // one lands. Different tiles need a fresh mesh, and the crowd steering on the old one stops.
    if (!mesh->IsBuilt() || !SameMesh(mesh->GetSettings(), layout.Settings) || !(mesh->GetChart() == layout.Chart) ||
        record.MeshTilesX != layout.TilesX || record.MeshTilesZ != layout.TilesZ)
    {
        if (!StartEmptyMesh(world, surface, layout.Settings, layout.Chart, layout.TilesX, layout.TilesZ, record))
            return false;
    }
    if (layout.LoadsBakedData)
        record.MeshBake->SkipUnchangedTiles(*mesh);
    record.MeshKnown = true;
    record.MeshSettings = layout.Settings;
    record.MeshChart = layout.Chart;
    return true;
}

void NavigationSurfaceSystem::StepMeshBake(ECS::World& world, ECS::EntityHandle entity, NavigationSurface& surface,
                                           JobSystem::WorkStealingThreadPool* pool, SurfaceRecord& record)
{
    NavigationMeshBake& bake = *record.MeshBake;
    auto* mesh = ResolveNavigationSurfaceMesh(world, surface);
    if (!mesh)
    {
        record.MeshBake.reset();
        record.Pending = true;
        return;
    }
    // The tiles read the static geometry: no tile is submitted while its job runs.
    bool taken = false;
    if (FailedToBuildGeometry(surface, entity, [&taken, &bake] { taken = bake.TakeGeometry(); }))
    {
        record.MeshBake.reset();
        record.PendingLayout.reset();
        return;
    }
    if (!taken)
        return;
    if (!bake.GetGeometry())
    {
        FailWithNoGeometry(surface, entity);
        record.MeshBake.reset();
        record.PendingLayout.reset();
        return;
    }
    if (record.PendingLayout && !ApplyMeshLayout(world, surface, record))
    {
        surface.BakePhase = NavigationBakePhase::Failed;
        surface.BakeFailure = NavigationBakeFailure::TooLarge;
        record.MeshBake.reset();
        return;
    }
    record.Geometry = bake.GetGeometry();

    // The terrain's heightfield pointers are main-thread data and can change between frames, so it
    // is resolved again for every update's snapshots.
    const NavigationTerrainSource terrain =
        ResolveNavigationTerrainSource(world, world.GetComponent<Components::WorldTransform>(entity));
    Mathematics::WorldPosition waitPoint;
    const bool submitted = bake.SubmitTiles(terrain, pool, kTileSnapshotsPerUpdate, waitPoint);

    std::vector<Pathfinding::NavTileKey> applied;
    Pathfinding::NavTileKey failed;
    std::string error;
    const bool built = bake.ApplyFinishedTiles(*mesh, applied, failed, error);
    surface.BakeVersion += applied.size();
    if (!built)
    {
        surface.BakePhase = NavigationBakePhase::Failed;
        surface.BakeFailure = NavigationBakeFailure::TileBuild;
        surface.BlockingTileX = failed.X;
        surface.BlockingTileZ = failed.Z;
        Logger::Log::Warning("[PathfindingECS] Navigation surface on entity {}: tile ({}, {}) did not build: {}",
                             entity.ToString(), failed.X, failed.Z, error);
        record.MeshBake.reset();
        return;
    }

    surface.BakeDone = bake.GetFinishedTileCount();
    surface.BakeTotal = bake.GetTileCount();
    if (!submitted)
    {
        WaitForTerrainHeight(world, surface, terrain, waitPoint);
        return;
    }
    surface.BakePhase = NavigationBakePhase::Baking;
    if (!bake.IsComplete())
        return;

    surface.TilesBuilt += bake.GetBuiltTileCount();
    // A stale tile serves as it is until its rebake, which the dirty queue runs.
    for (const Pathfinding::NavTileKey& key : bake.GetStaleTiles())
    {
        record.Stale.insert(key);
        record.Queue(key);
    }
    surface.StaleTiles = static_cast<uint32>(record.Stale.size());
    surface.TilesDirty = static_cast<uint32>(record.DirtyQueue.size());
    if (!bake.GetStaleTiles().empty())
    {
        surface.BlockingTileX = bake.GetStaleTiles().front().X;
        surface.BlockingTileZ = bake.GetStaleTiles().front().Z;
    }
    record.MeshBake.reset();
    surface.BakePhase = NavigationBakePhase::Baked;
    PublishMesh(surface, *mesh);
    ReplanAgentsOn(world, ResolveNavigationSurfaceMap(world, surface));
    Logger::Log::Info("[PathfindingECS] Navigation surface on entity {}: {}", entity.ToString(),
                      Navigation::FormatBakeStatus(surface));
}

void NavigationSurfaceSystem::UpdateDirtyTiles(ECS::World& world, ECS::EntityHandle entity, NavigationSurface& surface,
                                               const Components::WorldTransform* transform,
                                               JobSystem::WorkStealingThreadPool* pool, SurfaceRecord& record)
{
    auto* mesh = ResolveNavigationSurfaceMesh(world, surface);
    if (!mesh || !mesh->IsBuilt())
        return;
    const NavigationTerrainSource terrain = ResolveNavigationTerrainSource(world, transform);
    if (!record.MeshKnown)
    {
        // A mesh another system instance baked: its chart and agent are the mesh's own, its extent
        // the surface's bounds now, and what it was built from is taken as the current state.
        record.Geometry = std::make_shared<const NavigationStaticGeometry>(
            GatherNavigationStaticGeometry(world, FindEngineMeshRegistry(), mesh->GetChart().Origin));
        const NavigationBakeExtent extent =
            NavigationBakeExtentOf(surface, NavigationSurfaceBounds(surface, transform, terrain, *record.Geometry));
        record.MeshKnown = true;
        record.MeshSettings = mesh->GetSettings();
        record.MeshChart = mesh->GetChart();
        record.MeshTilesX = extent.X;
        record.MeshTilesZ = extent.Z;
        record.TerrainStride = TerrainLatticeStride(terrain, record.MeshSettings.CellSize);
        record.TerrainEdits.Reset(terrain.Query);
        record.BuiltCarves = m_CarveWatch->Current;
        record.CarvesVersion = m_CarveWatch->Version;
    }

    std::vector<WorldRect> touched;
    record.TerrainEdits.CollectEdits(terrain.Query, touched);
    // The terrain's edits are 32-bit world rectangles; a MarkDirty box has exact corners.
    for (const WorldRect& rect : touched)
        record.MarkDirty({Mathematics::WorldPosition{rect.X, 0.0, rect.Y},
                          Mathematics::WorldPosition{rect.Right(), 0.0, rect.Bottom()}});
    if (record.CarvesVersion != m_CarveWatch->Version)
    {
        std::vector<Mathematics::WorldBounds> carved;
        AppendChangedCarves(record.BuiltCarves, m_CarveWatch->Current, carved);
        for (const Mathematics::WorldBounds& box : carved)
            record.MarkDirty(box);
        record.BuiltCarves = m_CarveWatch->Current;
        record.CarvesVersion = m_CarveWatch->Version;
    }
    if (!record.PendingBoxes.empty())
    {
        record.Geometry = std::make_shared<const NavigationStaticGeometry>(
            GatherNavigationStaticGeometry(world, FindEngineMeshRegistry(), record.MeshChart.Origin));
        for (const NavigationDirtyBox& box : record.PendingBoxes)
            record.MarkDirty(box.Box);
        record.PendingBoxes.clear();
    }

    if (!record.Rebake && !record.DirtyQueue.empty())
    {
        std::vector<Pathfinding::NavTileKey> keys;
        while (!record.DirtyQueue.empty() && keys.size() < kTileRebakesPerUpdate)
        {
            keys.push_back(record.DirtyQueue.front());
            record.Dirty.erase(record.DirtyQueue.front());
            record.DirtyQueue.pop_front();
        }
        record.Rebake = std::make_unique<NavigationMeshBake>(record.MeshSettings, record.MeshChart, std::move(keys),
                                                             record.Geometry,
                                                             CarveCylinders(record.BuiltCarves, record.MeshChart),
                                                             record.TerrainStride);
        // A tile is dirty when something under it may have changed; its hash says whether it did.
        record.Rebake->SkipUnchangedTiles(*mesh);
    }

    std::vector<Pathfinding::NavTileKey> swapped;
    const size_t staleBefore = record.Stale.size();
    if (record.Rebake)
    {
        // A tile on terrain height not on the CPU yet waits in the rebake and is submitted again next
        // update, with a CPU window kept there.
        Mathematics::WorldPosition waitPoint;
        if (!record.Rebake->SubmitTiles(terrain, pool, kTileRebakesPerUpdate, waitPoint))
            KeepTerrainHeightWindow(world, terrain, waitPoint);
        Pathfinding::NavTileKey failed;
        std::string error;
        const uint32 builtBefore = record.Rebake->GetBuiltTileCount();
        // A tile that does not rebuild keeps its old tile serving; the rest of its batch goes in.
        if (!record.Rebake->ApplyFinishedTiles(*mesh, swapped, failed, error))
            Logger::Log::Warning("[PathfindingECS] Navigation surface on entity {}: tile ({}, {}) did not rebake: {}",
                                 entity.ToString(), failed.X, failed.Z, error);
        surface.TilesBuilt += record.Rebake->GetBuiltTileCount() - builtBefore;
        if (record.Rebake->IsComplete())
        {
            // A stale tile whose ground is again what the tile was built from is current.
            for (const Pathfinding::NavTileKey& key : record.Rebake->GetUnchangedTiles())
                record.Stale.erase(key);
            record.Rebake.reset();
        }
    }

    if (!swapped.empty())
    {
        surface.BakeVersion += swapped.size();
        for (const Pathfinding::NavTileKey& key : swapped)
            record.Stale.erase(key);
        surface.BakedWalkable = mesh->GetPolygonCount();
        surface.BakedBytes = mesh->GetTileDataBytes();
        ReplanAgentsCrossing(world, ResolveNavigationSurfaceMap(world, surface), record.MeshSettings, record.MeshChart,
                             swapped);
    }
    surface.StaleTiles = static_cast<uint32>(record.Stale.size());
    if (!record.Stale.empty() && record.Stale.size() != staleBefore)
    {
        surface.BlockingTileX = record.Stale.begin()->X;
        surface.BlockingTileZ = record.Stale.begin()->Z;
    }
    surface.TilesDirty = static_cast<uint32>(record.DirtyQueue.size());
    surface.TilesBaking = record.Rebake ? record.Rebake->GetTileCount() - record.Rebake->GetFinishedTileCount() : 0u;
}

void NavigationSurfaceSystem::StartGridBake(ECS::World& world, ECS::EntityHandle entity, NavigationSurface& surface,
                                            const NavigationTerrainSource& terrain, const NavigationBounds& bounds,
                                            std::optional<NavigationGeometrySources> sources,
                                            std::optional<NavigationBounds> requiredInside,
                                            JobSystem::WorkStealingThreadPool* pool, SurfaceRecord& record)
{
    NavigationGridBakeInput input;
    Pathfinding::GridSettings& settings = input.Settings;
    settings.Type = surface.GridType;
    settings.CellSize = surface.CellSize;
    settings.Origin = bounds.Box.Min;
    settings.MaxSlope = surface.MaxSlope;
    // A path steps between neighbouring cells, the farthest being diagonal: the step test allows
    // a Max Slope slope's rise over that distance (WalkableClimb).
    settings.MaxStepHeight = Pathfinding::WalkableClimb(surface.StepHeight, surface.MaxSlope,
                                                        std::sqrt(2.0f) * surface.CellSize);
    if (!(surface.CellSize > 0.0f && std::isfinite(surface.CellSize)))
    {
        surface.BakePhase = NavigationBakePhase::Failed;
        surface.BakeFailure = NavigationBakeFailure::RefusedSettings;
        Logger::Log::Warning("[PathfindingECS] Navigation surface on entity {}: {}: Cell Size is not a positive "
                             "finite number",
                             entity.ToString(), Navigation::FormatBakeStatus(surface));
        return;
    }
    const NavigationBakeExtent extent = NavigationBakeExtentOf(surface, bounds);
    const uint64 cells = extent.Count();
    if (cells > kMaxGridCells)
    {
        surface.BakePhase = NavigationBakePhase::Failed;
        surface.BakeFailure = NavigationBakeFailure::TooLarge;
        surface.BakeTotal = static_cast<uint32>(std::min<uint64>(cells, UINT32_MAX));
        Logger::Log::Warning("[PathfindingECS] Navigation surface on entity {}: {}", entity.ToString(),
                             Navigation::FormatBakeStatus(surface));
        return;
    }
    settings.Width = extent.X;
    settings.Depth = extent.Z;

    Mathematics::WorldPosition waitPoint;
    if (!SampleNavigationGridTerrain(settings, terrain, input.TerrainHeights, waitPoint))
    {
        WaitForTerrainHeight(world, surface, terrain, waitPoint);
        record.Pending = true;
        return;
    }
    input.Sources = sources ? std::move(*sources) : SnapshotNavigationGeometrySources(world, FindEngineMeshRegistry());
    input.RequiredInside = std::move(requiredInside);
    input.StepHeight = surface.StepHeight;
    input.AgentHeight = surface.AgentHeight;
    surface.BakePhase = NavigationBakePhase::Baking;
    surface.BakeDone = 0;
    surface.BakeTotal = static_cast<uint32>(cells);
    Logger::Log::Info("[PathfindingECS] Navigation surface on entity {}: {}", entity.ToString(),
                      Navigation::FormatBakeStatus(surface));
    record.GridBake = std::make_unique<NavigationGridBake>(std::move(input), pool);
    // With no pool the bake ran in the constructor: it is published in this update, as it was made.
    if (!pool)
        PublishGridBake(world, entity, surface, record);
}

void NavigationSurfaceSystem::PublishGridBake(ECS::World& world, ECS::EntityHandle entity, NavigationSurface& surface,
                                              SurfaceRecord& record)
{
    if (!record.GridBake->IsComplete())
        return;
    const std::unique_ptr<NavigationGridBake> bake = std::move(record.GridBake);
    // An undo can bind the surface to another kind of map: bake again for what it names.
    if (!ResolveNavigationSurfaceGrid(world, surface))
    {
        record.Pending = true;
        return;
    }
    std::unique_ptr<Pathfinding::GridMap> grid;
    try
    {
        grid = bake->TakeGrid();
    }
    catch (const std::exception& error)
    {
        surface.BakePhase = NavigationBakePhase::Failed;
        surface.BakeFailure = NavigationBakeFailure::GridBuild;
        Logger::Log::Error("[PathfindingECS] Navigation surface on entity {}: the grid bake failed: {}", entity.ToString(),
                           error.what());
        return;
    }
    catch (...)
    {
        surface.BakePhase = NavigationBakePhase::Failed;
        surface.BakeFailure = NavigationBakeFailure::GridBuild;
        Logger::Log::Error("[PathfindingECS] Navigation surface on entity {}: the grid bake failed: unknown error",
                           entity.ToString());
        return;
    }
    if (!grid)
    {
        FailWithNoGeometry(surface, entity);
        return;
    }
    ApplyAuthoredCells(surface, entity, *grid);

    const uint32 walkable = CountWalkableCells(*grid);
    const uint64 bytes = GridDataBytes(*grid);
    const uint32 total = grid->GetCellCount();
    NavigationService::Get().ReplaceGridMap(ResolveNavigationSurfaceMap(world, surface), std::move(grid));
    surface.BakePhase = NavigationBakePhase::Baked;
    surface.MapHoldsBake = true;
    surface.BakedMode = NavigationSurfaceMode::Grid;
    surface.BakeDone = total;
    surface.BakeTotal = total;
    surface.BakedWalkable = walkable;
    surface.BakedBytes = bytes;
    ++surface.BakeVersion;
    ReplanAgentsOn(world, ResolveNavigationSurfaceMap(world, surface));
    Logger::Log::Info("[PathfindingECS] Navigation surface on entity {}: {}", entity.ToString(),
                      Navigation::FormatBakeStatus(surface));
}

void NavigationSurfaceSystem::ApplyAuthoredCells(const NavigationSurface& surface, ECS::EntityHandle entity,
                                                 Pathfinding::GridMap& grid)
{
    if (surface.AuthoredCells.IsNull())
        return;
    AssetManager* assetManager = EngineCore::GetInstance().TryGetAssetManager();
    if (!assetManager)
        return;
    const GUID guid = surface.AuthoredCells.ToGuid();
    const auto asset = assetManager->GetAsset(guid);
    if (!asset || !asset->IsLoaded() || asset->GetType() != AssetType::NavigationGrid)
    {
        // Bake without the painted cells now and again once they have loaded. Reserve the in-flight
        // slot under the lock but call LoadAsset outside it: LoadAsset may run the callback inline,
        // and the callback takes the same (non-recursive) lock.
        bool startLoad = false;
        {
            std::lock_guard lock(m_AsyncState->Mutex);
            startLoad = m_AsyncState->Loading.Insert(guid);
        }
        if (startLoad)
        {
            assetManager->LoadAsset(guid, [asyncState = m_AsyncState, guid](Result<SharedPtr<Asset>, AssetError> result) {
                std::lock_guard lock(asyncState->Mutex);
                asyncState->Loading.Erase(guid);
                if (result.IsOk() && result.Value() && result.Value()->IsLoaded())
                    asyncState->AuthoredCellsChanged = true;
                else
                    Logger::Log::Error("[PathfindingECS] Could not load the authored cells (.navgrid) of a navigation "
                                       "surface: {}",
                                       result.IsOk() ? "asset not loaded" : ToString(result.Error()));
            });
        }
        return;
    }

    const auto& authored = static_cast<const NavGridAsset&>(*asset);
    const auto& gridSettings = grid.GetSettings();
    const auto& authoredSettings = authored.GetGridSettings();
    if (authoredSettings.Width != gridSettings.Width || authoredSettings.Depth != gridSettings.Depth)
    {
        Logger::Log::Warning("[PathfindingECS] Navigation surface on entity {}: its authored cells are {} x {} and the "
                             "grid is {} x {}, so they are not applied; paint them again for the current bounds",
                             entity.ToString(), authoredSettings.Width, authoredSettings.Depth, gridSettings.Width,
                             gridSettings.Depth);
        return;
    }
    const auto& costs = authored.GetCosts();
    const auto& blocked = authored.GetBlocked();
    for (uint32 i = 0; i < grid.GetCellCount(); ++i)
    {
        uint32 cx = 0, cz = 0;
        grid.CellFromIndex(i, cx, cz);
        if (i < costs.size())
            grid.SetCellCost(cx, cz, costs[i]);
        if (i < blocked.size() && blocked[i])
            grid.SetCellBlocked(cx, cz, true);
    }
}

void NavigationSurfaceSystem::ApplyDynamicObstacles(ECS::World& world)
{
    world.Query<ECS::Read<NavigationSurface>>().Each([&](ECS::EntityHandle /*e*/, const NavigationSurface& surface) {
        if (auto* grid = ResolveNavigationSurfaceGrid(world, surface))
            grid->ClearAllDynamicBlocked();
    });

    // Rasterize each obstacle's footprint into every grid it overlaps.
    world.Query<ECS::Read<Components::NavigationObstacle>, ECS::Read<Components::WorldTransform>>().Each(
        [&](ECS::EntityHandle /*e*/, const Components::NavigationObstacle& obstacle, const Components::WorldTransform& wt) {
            const float32 radius = obstacle.Radius;

            world.Query<ECS::Read<NavigationSurface>>().Each([&](ECS::EntityHandle /*e*/, const NavigationSurface& surface) {
                auto* gridMap = ResolveNavigationSurfaceGrid(world, surface);
                if (!gridMap)
                    return;

                // The obstacle's offset from the grid's origin, in double, rounded once.
                const Mathematics::Vector3 position = gridMap->GetSettings().ToLocal(wt.GetPosition());
                uint32 centerX = 0, centerZ = 0;
                if (!gridMap->LocalToCell(position, centerX, centerZ))
                    return;

                const auto& gridSettings = gridMap->GetSettings();
                const float32 cellSize = gridSettings.CellSize;

                // Radius is authored and unvalidated, and this stamp is O(cellRadius^2) per obstacle per
                // grid, every frame: Radius=1000 at CellSize=0.1 is 4e8 iterations. Clamping the cell
                // radius bounds that loop.
                //
                // Clamp to Width + Depth, not to max(Width, Depth). The farthest in-grid cell from an
                // in-grid centre is up to (Width-1)^2 + (Depth-1)^2 away, which exceeds max(Width, Depth)^2
                // for any square grid of 4 cells or more — clamping to the longer side would drop the far
                // corners of an obstacle that really does span the grid. (Width + Depth)^2 exceeds that
                // distance for every grid, so the loop is bounded and the footprint is unchanged.
                //
                // A non-positive radius blocks nothing, including the obstacle's own cell. This also
                // covers NaN, whose only other route is static_cast<uint32>(NaN) — undefined.
                if (!(radius > 0.0f))
                    return;
                // Clamped before the cast: radius/cellSize is inf for CellSize=0, and casting that to an
                // integer is undefined.
                const float32 maxCellRadius =
                    static_cast<float32>(gridSettings.Width) + static_cast<float32>(gridSettings.Depth);
                const int32 r = static_cast<int32>(std::min(std::ceil(radius / cellSize), maxCellRadius));
                // 64-bit: dx^2 + dz^2 reaches 2r^2, which leaves int32 range for a grid past ~32k cells on
                // a side.
                const int64 rSq = static_cast<int64>(r) * r;

                for (int32 dz = -r; dz <= r; ++dz)
                {
                    for (int32 dx = -r; dx <= r; ++dx)
                    {
                        if (static_cast<int64>(dx) * dx + static_cast<int64>(dz) * dz > rSq)
                            continue;

                        const int32 cx = static_cast<int32>(centerX) + dx;
                        const int32 cz = static_cast<int32>(centerZ) + dz;
                        if (cx < 0 || cz < 0)
                            continue;

                        gridMap->SetCellDynamicBlocked(static_cast<uint32>(cx), static_cast<uint32>(cz), true);
                    }
                }
            });
        });
}

} // namespace GameEngine::PathfindingECS
