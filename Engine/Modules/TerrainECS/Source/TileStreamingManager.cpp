#include "TerrainECS/TileStreamingManager.h"
#include "TerrainECS/TerrainService.h"
#include "CoarseTileStandInSplat.h"
#include "TileStreamDebug.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <limits>
#include <span>

namespace GameEngine::TerrainECS
{

namespace
{
// Ends the quiet wait at or over its length less this: float32 delta sums leave nanosecond residue.
constexpr std::chrono::duration<float32> kWaitEndTolerance = std::chrono::microseconds(1);

// Unscaled time one Update counts: its delta, or none when the delta is not above 0 (NaN, negative or zero).
std::chrono::duration<float32> CountedUpdateTime(float32 deltaTime)
{
    return std::chrono::duration<float32>(deltaTime > 0.0f ? deltaTime : 0.0f);
}

TerrainTileData* FindTile(TiledTerrainData& tiled, TileCoord coord)
{
    const auto it = tiled.Tiles.find(coord);
    return it != tiled.Tiles.end() ? it->second.get() : nullptr;
}

// True while `tile` waits for the remake it was marked for at heights version `markedVersion`. A Full tile is current
// once a pack or a take sets its normal version; a Coarse tile with new heights took its stand-in from its own load.
bool NormalRemakeIsDue(const TerrainTileData* tile, uint64 markedVersion)
{
    if (!tile)
        return false;
    if (tile->LodState == TileLodState::Full)
        return tile->NormalmapVersion == 0;
    return tile->LodState == TileLodState::Coarse && tile->HeightfieldVersion == markedVersion;
}

// True when a remake made from heights version `heightfieldVersion` fits `tile`: the same heights, no edit's
// upload due, and the tile at the level of detail the remake was made for and not current.
bool RemadeNormalFitsTile(const TerrainTileData* tile, uint64 heightfieldVersion, bool coarse)
{
    if (!tile || tile->HeightfieldDirty || tile->HeightfieldVersion != heightfieldVersion)
        return false;
    if (coarse)
        return tile->LodState == TileLodState::Coarse;
    return tile->LodState == TileLodState::Full && tile->NormalmapVersion != tile->HeightfieldVersion;
}

bool InStreamingPriorityOrder(const std::pair<TileStreamingPriority, TileCoord>& a,
                              const std::pair<TileStreamingPriority, TileCoord>& b)
{
    return a.first < b.first;
}

// Dispatch order: priority order, but a first load goes before an upgrade in the same frustum class.
bool DispatchesBefore(TileState stateA, const TileStreamingPriority& a,
                      TileState stateB, const TileStreamingPriority& b)
{
    const bool upgradeA = stateA == TileState::UpgradeRequested;
    const bool upgradeB = stateB == TileState::UpgradeRequested;
    if (upgradeA != upgradeB && a.InFrustum == b.InFrustum)
        return upgradeB;
    return a < b;
}

// Composes the whole tile at the given world corner into the result, on the calling thread: one worker a job. Once
// `cancel` is set the compose stops at its next row band and the result is incomplete.
void ComposeFullTile(TileGenerationResult& result, const ModifierBakeInputs& inputs, float32 tileOriginX,
                     float32 tileOriginZ, const std::atomic<bool>& cancel)
{
    const TileComposeRequest request{
        .TileWorldOriginX = tileOriginX, .TileWorldOriginZ = tileOriginZ, .Normals = true, .CancelRequested = &cancel};
    ComposeTile(inputs, request, result.ComposedMaps, nullptr);
    result.Composed = true;
    result.MinHeight = result.ComposedMaps.CachedMinH;
    result.MaxHeight = result.ComposedMaps.CachedMaxH;
}

// Moves a composed result into its tile, which must exist. The tile turns Full with its modifiers applied.
void IntegrateComposedTile(TerrainService& service, TiledTerrainHandle set, TiledTerrainData& tiled,
                           TileGenerationResult& result)
{
    ComposedTile& maps = result.ComposedMaps;
    service.SetTileHeightfield(set, result.Coord, std::move(maps.Heightfield), maps.CachedMinH, maps.CachedMaxH);
    service.SetTileMaps(set, result.Coord, std::move(maps.Splatmap), maps.SplatmapWidth, maps.SplatmapHeight,
                        std::move(maps.Normalmap), maps.NormalmapWidth, maps.NormalmapHeight);
    TerrainTileData& tile = *tiled.Tiles.at(result.Coord);
    tile.HeightBlockMinH = std::move(maps.HeightBlockMinH);
    tile.HeightBlockMaxH = std::move(maps.HeightBlockMaxH);
    tile.HeightBlockDim = maps.HeightBlockDim;
    tile.MarkModifiersApplied();
}

// Composes the coarse result's splat over its coarse heights, as the frame's coarse rules pass does: one worker a job.
void ComposeCoarseSplat(TileGenerationResult& result, const ModifierBakeInputs& inputs, float32 tileOriginX,
                        float32 tileOriginZ)
{
    ComposedTile coarse;
    coarse.Heightfield = std::move(result.CoarseHeightfield);
    coarse.Splatmap = std::move(result.Splatmap);
    coarse.SplatmapWidth = result.SplatmapWidth;
    coarse.SplatmapHeight = result.SplatmapHeight;
    const TileComposeRequest request{
        .TileWorldOriginX = tileOriginX, .TileWorldOriginZ = tileOriginZ, .Heights = false, .Coarse = true};
    ComposeTile(inputs, request, coarse, nullptr);
    result.CoarseHeightfield = std::move(coarse.Heightfield);
    result.Splatmap = std::move(coarse.Splatmap);
    result.SplatmapWidth = coarse.SplatmapWidth;
    result.SplatmapHeight = coarse.SplatmapHeight;
    result.Composed = true;
}

// True when the stack that a result was composed under is still the current one.
bool ComposedUnderCurrentStack(const TileGenerationResult& result, const TiledTerrainData& tiled)
{
    return result.ComposedKeys == tiled.GatheredModifierKeys;
}

// True when the stack and the tile's heights that a composed result was made from are still the current ones.
bool ComposedResultIsCurrent(const TileGenerationResult& result, const TiledTerrainData& tiled)
{
    const auto tileIt = tiled.Tiles.find(result.Coord);
    return ComposedUnderCurrentStack(result, tiled) && tileIt != tiled.Tiles.end() && tileIt->second &&
           tileIt->second->HeightfieldVersion == result.ComposedOverHeightfieldVersion;
}
} // namespace

TileStreamingManager::TileStreamingManager(JobSystem::WorkStealingThreadPool* jobSystem,
                                           const StreamingConfig& config)
    : m_Config(config)
    , m_JobSystem(jobSystem)
{
}

TileStreamingManager::~TileStreamingManager()
{
    CancelAll();
}

void TileStreamingManager::CancelJob(TerrainStream& stream, TileTracker& tracker)
{
    if (tracker.ActiveJob.IsValid() && !tracker.ActiveJob.IsDone() && tracker.ActiveJob.Cancel())
        --stream.ActiveJobCount;
}

void TileStreamingManager::CancelJobs(TerrainStream& stream)
{
    stream.CancelRequested->store(true, std::memory_order_relaxed);
    for (auto& [coord, tracker] : stream.Trackers)
        CancelJob(stream, tracker);
}

void TileStreamingManager::Forget(uint32 tiledIndex)
{
    TerrainStream* stream = m_Streams.Find(tiledIndex);
    if (stream == nullptr)
        return;
    CancelJobs(*stream);
    m_Streams.Erase(tiledIndex);
}

void TileStreamingManager::CancelAll()
{
    // Jobs produce only CPU data; dropping each terrain's results queue is enough (no GPU
    // resources are owned here — the unified textures live on the render feature).
    for (auto& [index, stream] : m_Streams)
        CancelJobs(stream);
    m_Streams.Clear();
}

TileStreamingManager::Stats TileStreamingManager::GetStats() const
{
    Stats stats{};
    for (const auto& [index, stream] : m_Streams)
    {
        for (const auto& [coord, tracker] : stream.Trackers)
        {
            switch (tracker.State)
            {
            case TileState::Active:
                ++stats.TilesActive;
                break;
            case TileState::LoadingCoarse:
            case TileState::LoadingFull:
                ++stats.TilesLoading;
                break;
            case TileState::Requested:
            case TileState::UpgradeRequested:
                ++stats.TilesPending;
                break;
            default:
                break;
            }
        }
        stats.IntegrationTimeMs += stream.LastIntegrationTimeMs;
        stats.TeleportModeActive = stats.TeleportModeActive || stream.TeleportModeActive;
    }
    return stats;
}

// ---- Main update (called once per frame per tiled terrain from extraction system) ----

const std::vector<TileCoord>& TileStreamingManager::Update(TiledTerrainHandle tiledHandle,
                                                           TiledTerrainData& tiled,
                                                           TerrainService& service,
                                                           std::span<const Mathematics::WorldPosition> cameraEyes,
                                                           Mathematics::Vector3 viewDirection,
                                                           float32 streamingRadius,
                                                           float32 deltaTime,
                                                           const TileComposeTerrainValues& terrainValues,
                                                           bool composeTiles,
                                                           bool teleportActive)
{
    TerrainStream& stream = m_Streams.GetOrInsert(tiledHandle.Index);

    // A new terrain in this slot (entity deleted/recreated, re-provisioned): start over. The
    // fresh results queue strands whatever the old terrain's running jobs still deliver.
    if (stream.Handle != tiledHandle)
    {
        CancelJobs(stream);
        stream = TerrainStream{};
        stream.Handle = tiledHandle;
    }

    ++stream.FrameCounter;
    stream.IntegratedThisFrame.clear();

    const bool wasTeleportActive = stream.TeleportModeActive;
    stream.TeleportModeActive = teleportActive;
    if (!wasTeleportActive && stream.TeleportModeActive)
        LOG_INFO("TileStreaming: entering teleport mode");
    else if (wasTeleportActive && !stream.TeleportModeActive)
        LOG_INFO("TileStreaming: teleport mode ended, resuming full-detail streaming");

    if (stream.TeleportModeActive)
        HandleTeleportMode(stream, tiled, cameraEyes, streamingRadius);

    EvaluateTilePriorities(stream, tiled, cameraEyes, viewDirection, streamingRadius);
    RefreshComposeInputs(stream, tiled, terrainValues, composeTiles);
    DispatchPendingJobs(stream, tiled, terrainValues.HeightScale);
    IntegrateCompletedTiles(stream, tiled, service, terrainValues.HeightScale);
    RemakeNormalsAtHeightScale(stream, tiled, terrainValues.HeightScale, deltaTime);
    UnloadDistantTiles(stream, tiled, service, cameraEyes, streamingRadius);

    static const bool kTileStreamDebug = IsTileStreamDebugEnabled();
    if (kTileStreamDebug)
        LogJobsInFlight(stream, tiled);
    return stream.IntegratedThisFrame;
}

// ---- Priority evaluation ----

void TileStreamingManager::EvaluateTilePriorities(
    TerrainStream& stream,
    const TiledTerrainData& tiled,
    std::span<const Mathematics::WorldPosition> cameraEyes,
    Mathematics::Vector3 viewDirection,
    float32 streamingRadius)
{
    if (cameraEyes.empty())
        return;

    const float32 streamRSq = streamingRadius * streamingRadius;
    const float32 tileSize = tiled.Config.TileWorldSize;
    const float32 cornerX = tiled.Corner().Float32X();
    const float32 cornerZ = tiled.Corner().Float32Z();

    // Determine tile range from all cameras.
    int32 minTileX = static_cast<int32>(tiled.Config.TilesPerAxisX);
    int32 minTileZ = static_cast<int32>(tiled.Config.TilesPerAxisZ);
    int32 maxTileX = -1;
    int32 maxTileZ = -1;

    for (const Mathematics::WorldPosition& eye : cameraEyes)
    {
        int32 lo = std::max(0, static_cast<int32>(std::floor((eye.X - streamingRadius - cornerX) / tileSize)));
        int32 hi = std::min(static_cast<int32>(tiled.Config.TilesPerAxisX) - 1,
                            static_cast<int32>(std::floor((eye.X + streamingRadius - cornerX) / tileSize)));
        minTileX = std::min(minTileX, lo);
        maxTileX = std::max(maxTileX, hi);

        lo = std::max(0, static_cast<int32>(std::floor((eye.Z - streamingRadius - cornerZ) / tileSize)));
        hi = std::min(static_cast<int32>(tiled.Config.TilesPerAxisZ) - 1,
                      static_cast<int32>(std::floor((eye.Z + streamingRadius - cornerZ) / tileSize)));
        minTileZ = std::min(minTileZ, lo);
        maxTileZ = std::max(maxTileZ, hi);
    }

    for (int32 tz = minTileZ; tz <= maxTileZ; ++tz)
    {
        for (int32 tx = minTileX; tx <= maxTileX; ++tx)
        {
            TileCoord coord{tx, tz};
            const float32 tileCenterX = cornerX + (tx + 0.5f) * tileSize;
            const float32 tileCenterZ = cornerZ + (tz + 0.5f) * tileSize;

            // Check distance to nearest camera.
            float32 bestDistSq = std::numeric_limits<float32>::max();
            for (const Mathematics::WorldPosition& eye : cameraEyes)
            {
                const float32 dx = static_cast<float32>(tileCenterX - eye.X);
                const float32 dz = static_cast<float32>(tileCenterZ - eye.Z);
                bestDistSq = std::min(bestDistSq, dx * dx + dz * dz);
            }

            if (bestDistSq > streamRSq)
                continue;

            TileTracker& tracker = stream.Trackers.GetOrInsert(coord);
            tracker.LastAccessFrame = stream.FrameCounter;

            // Approximate frustum test: tile is "in front" if the vector from
            // camera to tile center has a positive dot product with view direction.
            // Tiles behind the camera still load (they're in streaming radius)
            // but at lower priority. The offset goes from the first eye to the tile center.
            const Mathematics::WorldPosition& eye = cameraEyes[0];
            const bool inFront = TileIsInFrontOfCameraXZ(static_cast<float32>(tileCenterX - eye.X),
                                                         static_cast<float32>(tileCenterZ - eye.Z), viewDirection);

            TileStreamingPriority priority{};
            priority.DistanceSq = bestDistSq;
            priority.InFrustum = inFront;
            tracker.Priority = priority;

            // Request tile if not yet in the pipeline.
            if (tracker.State == TileState::Idle)
            {
                tracker.State = TileState::Requested;
                tracker.Result = std::make_shared<TileGenerationResult>();
                tracker.Result->Coord = coord;
            }
            // If tile is Active but only at Coarse LOD, request upgrade.
            else if (tracker.State == TileState::Active)
            {
                auto it = tiled.Tiles.find(coord);
                if (it != tiled.Tiles.end() && it->second &&
                    it->second->LodState == TileLodState::Coarse &&
                    !stream.TeleportModeActive)
                {
                    tracker.State = TileState::UpgradeRequested;
                    if (!tracker.Result)
                    {
                        tracker.Result = std::make_shared<TileGenerationResult>();
                        tracker.Result->Coord = coord;
                    }
                }
            }
        }
    }
}

// ---- Job dispatch ----

void TileStreamingManager::RefreshComposeInputs(TerrainStream& stream, const TiledTerrainData& tiled,
                                                const TileComposeTerrainValues& terrainValues, bool composeTiles)
{
    // Without `composeTiles` or a gathered stack the jobs compose nothing: the tile streams its base, and the frame
    // composes it. Values whose height scale no caller filled are a caller's error.
    assert(!std::isnan(terrainValues.HeightScale) &&
           "TileStreamingManager::Update needs compose values with the terrain component's height scale");
    if (!composeTiles || std::isnan(terrainValues.HeightScale) || tiled.GatheredModifierStack == nullptr)
    {
        stream.ComposeInputs.reset();
        return;
    }
    const ModifierBakeInputs* current = stream.ComposeInputs.get();
    if (current != nullptr && current->Stack == tiled.GatheredModifierStack &&
        stream.ComposeKeys == tiled.GatheredModifierKeys && current->WorldOriginX == tiled.BakeFrame().CornerX() &&
        current->WorldOriginZ == tiled.BakeFrame().CornerZ() && current->NoiseAnchorX == tiled.BakeFrame().AnchorX() &&
        current->NoiseAnchorZ == tiled.BakeFrame().AnchorZ() && current->WorldOriginY == terrainValues.WorldOriginY &&
        current->HeightScale == terrainValues.HeightScale)
        return;
    // Jobs in flight keep the block they took; the next jobs take this one.
    auto inputs = std::make_shared<ModifierBakeInputs>();
    FillModifierBakeInputs(tiled.GetPlacement(), terrainValues.HeightScale, terrainValues.WorldOriginY,
                           tiled.GatheredModifierStack, *inputs);
    stream.ComposeInputs = std::move(inputs);
    stream.ComposeKeys = tiled.GatheredModifierKeys;
}

void TileStreamingManager::DispatchPendingJobs(TerrainStream& stream, const TiledTerrainData& tiled,
                                               float32 heightScale)
{
    // Collect requested tiles, sorted by priority.
    std::vector<TileCoord> requested;
    for (auto& [coord, tracker] : stream.Trackers)
    {
        if (tracker.State == TileState::Requested || tracker.State == TileState::UpgradeRequested)
            requested.push_back(coord);
    }

    // Every requested coord has a tracker, and nothing inserts or erases one until the dispatch loop ends.
    std::sort(requested.begin(), requested.end(),
        [&stream](const TileCoord& a, const TileCoord& b) {
            const TileTracker& trackerA = *stream.Trackers.Find(a);
            const TileTracker& trackerB = *stream.Trackers.Find(b);
            return DispatchesBefore(trackerA.State, trackerA.Priority, trackerB.State, trackerB.Priority);
        });

    for (const auto& coord : requested)
    {
        if (stream.ActiveJobCount >= m_Config.MaxConcurrentJobs)
            break;

        TileTracker& tracker = *stream.Trackers.Find(coord);

        if (tracker.State == TileState::UpgradeRequested)
        {
            // Upgrade: skip coarse, go directly to full.
            DispatchFullJob(stream, tiled, tracker, coord, heightScale);
        }
        else if (stream.TeleportModeActive)
        {
            // Teleport mode: coarse only for fast coverage.
            DispatchCoarseJob(stream, tiled, tracker, coord, heightScale);
        }
        else
        {
            // Normal mode: coarse first for progressive refinement.
            DispatchCoarseJob(stream, tiled, tracker, coord, heightScale);
        }
    }
}

void TileStreamingManager::DispatchCoarseJob(TerrainStream& stream,
                                             const TiledTerrainData& tiled,
                                             TileTracker& tracker,
                                             TileCoord coord,
                                             float32 heightScale)
{
    if (!m_JobSystem)
        return;

    auto result = tracker.Result;
    // The tile fill composes in the terrain's bake frame, as the modifier bake does.
    const float32 terrainOriginX = tiled.BakeFrame().CornerX();
    const float32 terrainOriginZ = tiled.BakeFrame().CornerZ();
    const float32 noiseAnchorX = tiled.BakeFrame().AnchorX();
    const float32 noiseAnchorZ = tiled.BakeFrame().AnchorZ();
    const float32 worldOriginX = TileWorldOrigin(terrainOriginX, coord.X, tiled.Config.TileWorldSize);
    const float32 worldOriginZ = TileWorldOrigin(terrainOriginZ, coord.Z, tiled.Config.TileWorldSize);
    const float32 tileWorld = tiled.Config.TileWorldSize;
    const uint32 coarseRes = m_Config.CoarseResolution;
    const uint32 tileRes = tiled.Config.TileConfig.HeightmapWidth;
    // By value: the copy shares the base heightmap, so the job reads it safely even
    // if the terrain is re-provisioned or the decode cache evicts it meanwhile.
    const TiledTerrainConfig config = tiled.Config;

    // Capture shared_ptr to completed queue so lambdas are safe even if
    // the streaming manager is destroyed while jobs are still in flight.
    auto completedQueue = stream.Completed;
    std::shared_ptr<const ModifierBakeInputs> composeInputs = stream.ComposeInputs;
    const ModifierBakeKeys composeKeys = stream.ComposeKeys;

    tracker.ActiveJob = m_JobSystem->Submit([result, worldOriginX, worldOriginZ,
                                             terrainOriginX, terrainOriginZ, noiseAnchorX, noiseAnchorZ, config,
                                             tileWorld, coarseRes, tileRes, heightScale, coord,
                                             completedQueue, composeInputs, composeKeys]()
    {
        result->Composed = false;
        result->Coord = coord;
        result->CoarseHeightfield.Resize(coarseRes, coarseRes, 0.0f);
        FillTiledBaseRegion(result->CoarseHeightfield, config, terrainOriginX, terrainOriginZ, noiseAnchorX, noiseAnchorZ,
                            worldOriginX, worldOriginZ, tileWorld, tileWorld, 0, 0,
                            static_cast<int32>(coarseRes) - 1, static_cast<int32>(coarseRes) - 1, 0.0f);

        // Compute min/max.
        float32 minH = std::numeric_limits<float32>::max();
        float32 maxH = std::numeric_limits<float32>::lowest();
        const auto* samples = result->CoarseHeightfield.GetRawSamples();
        const uint32 count = coarseRes * coarseRes;
        for (uint32 i = 0; i < count; ++i)
        {
            minH = std::min(minH, samples[i]);
            maxH = std::max(maxH, samples[i]);
        }
        result->MinHeight = minH;
        result->MaxHeight = maxH;

        // Size the coarse splatmap so the streaming tile has one to upload. Without compose
        // inputs it stays unbaked (reads as channel 0) until the modifier system's coarse pass.
        ResetSplatmap(
            result->CoarseHeightfield,
            result->Splatmap, result->SplatmapWidth, result->SplatmapHeight);
        if (composeInputs)
        {
            ComposeCoarseSplat(*result, *composeInputs, worldOriginX, worldOriginZ);
            result->ComposedKeys = composeKeys;
        }

        // The full-resolution heights, normal and splat the tile renders while Coarse, built
        // here so the frame that integrates the tile only copies them.
        auto standIn = std::make_shared<CoarseTileStandIn>();
        BuildCoarseTileStandIn(result->CoarseHeightfield, tileRes, tileWorld, heightScale, *standIn);
        UpsampleCoarseSplatIntoStandIn(result->Splatmap, result->SplatmapWidth, tileRes, *standIn);
        result->CoarseStandIn = std::move(standIn);

        result->CompletedStage = TileState::CoarseReady;

        std::lock_guard<std::mutex> lock(completedQueue->Mutex);
        completedQueue->Results.push_back(result);
    });

    tracker.State = TileState::LoadingCoarse;
    ++stream.ActiveJobCount;
}

void TileStreamingManager::DispatchFullJob(TerrainStream& stream,
                                           const TiledTerrainData& tiled,
                                           TileTracker& tracker,
                                           TileCoord coord,
                                           float32 heightScale)
{
    if (!m_JobSystem)
        return;

    auto result = tracker.Result;
    // The tile fill composes in the terrain's bake frame, as the modifier bake does.
    const float32 terrainOriginX = tiled.BakeFrame().CornerX();
    const float32 terrainOriginZ = tiled.BakeFrame().CornerZ();
    const float32 noiseAnchorX = tiled.BakeFrame().AnchorX();
    const float32 noiseAnchorZ = tiled.BakeFrame().AnchorZ();
    const float32 worldOriginX = TileWorldOrigin(terrainOriginX, coord.X, tiled.Config.TileWorldSize);
    const float32 worldOriginZ = TileWorldOrigin(terrainOriginZ, coord.Z, tiled.Config.TileWorldSize);
    const float32 tileWorld = tiled.Config.TileWorldSize;
    const uint32 fullW = tiled.Config.TileConfig.HeightmapWidth;
    const uint32 fullH = tiled.Config.TileConfig.HeightmapHeight;
    // By value, for the same reason as the coarse job's copy.
    const TiledTerrainConfig config = tiled.Config;

    auto completedQueue = stream.Completed;

    std::shared_ptr<const ModifierBakeInputs> composeInputs =
        tracker.FullJobFillsBaseOnly ? nullptr : stream.ComposeInputs;
    const ModifierBakeKeys composeKeys = stream.ComposeKeys;
    const auto tileIt = tiled.Tiles.find(coord);
    const uint64 heightfieldVersion =
        tileIt != tiled.Tiles.end() && tileIt->second ? tileIt->second->HeightfieldVersion : 0;
    // Every caller of CancelJobs drops the stream, so nothing reads or waits for the result of a stopped compose.
    std::shared_ptr<const std::atomic<bool>> cancelRequested = stream.CancelRequested;

    tracker.ActiveJob = m_JobSystem->Submit([result, worldOriginX, worldOriginZ,
                                             terrainOriginX, terrainOriginZ, noiseAnchorX, noiseAnchorZ, config,
                                             tileWorld, fullW, fullH, coord,
                                             heightScale, completedQueue, composeInputs,
                                             composeKeys, heightfieldVersion, cancelRequested]()
    {
        result->Coord = coord;
        result->Composed = false;
        if (composeInputs)
        {
            ComposeFullTile(*result, *composeInputs, worldOriginX, worldOriginZ, *cancelRequested);
            if (cancelRequested->load(std::memory_order_relaxed))
                return;
            result->ComposedKeys = composeKeys;
            result->ComposedOverHeightfieldVersion = heightfieldVersion;
            result->CompletedStage = TileState::FullReady;
            std::lock_guard<std::mutex> lock(completedQueue->Mutex);
            completedQueue->Results.push_back(result);
            return;
        }
        result->FullHeightfield.Resize(fullW, fullH, 0.0f);
        FillTiledBaseRegion(result->FullHeightfield, config, terrainOriginX, terrainOriginZ, noiseAnchorX, noiseAnchorZ,
                            worldOriginX, worldOriginZ, tileWorld, tileWorld, 0, 0,
                            static_cast<int32>(fullW) - 1, static_cast<int32>(fullH) - 1, 0.0f);

        // Compute accurate min/max.
        float32 minH = std::numeric_limits<float32>::max();
        float32 maxH = std::numeric_limits<float32>::lowest();
        const auto* samples = result->FullHeightfield.GetRawSamples();
        const uint32 count = fullW * fullH;
        for (uint32 i = 0; i < count; ++i)
        {
            minH = std::min(minH, samples[i]);
            maxH = std::max(maxH, samples[i]);
        }
        result->MinHeight = minH;
        result->MaxHeight = maxH;

        // Size the splatmap and build the normalmap in the same job to avoid a race
        // where the heightfield is moved to the tile before the map job can read it.
        // The splat stays unbaked until the modifier bake runs on arrival.
        ResetSplatmap(
            result->FullHeightfield,
            result->Splatmap, result->SplatmapWidth, result->SplatmapHeight);

        GenerateNormalmapFromHeightfield(
            result->FullHeightfield, tileWorld, tileWorld, heightScale,
            result->Normalmap, result->NormalmapWidth, result->NormalmapHeight);
        result->NormalmapHeightScale = heightScale;

        result->CompletedStage = TileState::FullReady;

        std::lock_guard<std::mutex> lock(completedQueue->Mutex);
        completedQueue->Results.push_back(result);
    });

    tracker.State = TileState::LoadingFull;
    ++stream.ActiveJobCount;
}

// ---- Main-thread integration (budget-limited) ----

void TileStreamingManager::CollectCompletedResults(TerrainStream& stream)
{
    std::vector<std::shared_ptr<TileGenerationResult>>& waiting = stream.ResultsWaiting;
    const auto carried = static_cast<std::ptrdiff_t>(waiting.size());
    {
        // Update's reset gives a new set in the slot a new queue, so a result of an older set never comes here.
        std::lock_guard<std::mutex> lock(stream.Completed->Mutex);
        std::vector<std::shared_ptr<TileGenerationResult>>& finished = stream.Completed->Results;
        waiting.insert(waiting.end(), std::make_move_iterator(finished.begin()), std::make_move_iterator(finished.end()));
        finished.clear();
    }
    std::sort(waiting.begin() + carried, waiting.end(),
        [&stream](const auto& a, const auto& b) {
            const TileTracker* trackerA = stream.Trackers.Find(a->Coord);
            const TileTracker* trackerB = stream.Trackers.Find(b->Coord);
            if (trackerA == nullptr) return false;
            if (trackerB == nullptr) return true;
            return trackerA->Priority < trackerB->Priority;
        });
}

void TileStreamingManager::IntegrateCompletedTiles(TerrainStream& stream,
                                                   TiledTerrainData& tiled,
                                                   TerrainService& service,
                                                   float32 heightScale)
{
    const TiledTerrainHandle tiledHandle = stream.Handle;

    CollectCompletedResults(stream);
    std::vector<std::shared_ptr<TileGenerationResult>>& results = stream.ResultsWaiting;
    if (results.empty())
    {
        stream.LastIntegrationTimeMs = 0.0f;
        return;
    }

    const auto startTime = std::chrono::high_resolution_clock::now();
    const float32 budgetMs = stream.TeleportModeActive
        ? m_Config.IntegrationBudgetMsTeleport
        : m_Config.IntegrationBudgetMs;
    const std::size_t tileBudget = std::max(1u, stream.TeleportModeActive ? m_Config.TilesIntegratedPerFrameTeleport
                                                                          : m_Config.TilesIntegratedPerFrame);
    uint32 integrated = 0;

    for (auto& result : results)
    {
        // Check the budgets (but always integrate at least one). The rest waits for the next Update.
        if (integrated > 0)
        {
            const auto elapsed = std::chrono::high_resolution_clock::now() - startTime;
            const float32 elapsedMs = std::chrono::duration<float32, std::milli>(elapsed).count();
            if (elapsedMs >= budgetMs || stream.IntegratedThisFrame.size() >= tileBudget)
                break;
        }

        // Each result ends one counted job, also a result that no tracker waits for.
        assert(stream.ActiveJobCount > 0 && "a tile result arrived for a job that the stream does not count");
        --stream.ActiveJobCount;

        TileTracker* trackerOfResult = stream.Trackers.Find(result->Coord);
        if (trackerOfResult == nullptr)
        {
            // Tile was cancelled/removed while job was running.
            ++integrated;
            continue;
        }

        // Only the result the tracker's latest job writes integrates. A job whose tile was
        // unloaded, or cancelled in teleport mode, after it started still delivers once the
        // tile has been requested again; integrating it would put a stale stage in the tile
        // and dispatch the full job onto the Result the tracker's own job is still writing.
        if (trackerOfResult->Result != result)
        {
            ++integrated;
            continue;
        }

        // Validate coord is still in bounds for the current tiled terrain.
        // After recreation (size change), old results may reference invalid coords.
        if (result->Coord.X < 0 || result->Coord.Z < 0 ||
            result->Coord.X >= static_cast<int32>(tiled.Config.TilesPerAxisX) ||
            result->Coord.Z >= static_cast<int32>(tiled.Config.TilesPerAxisZ))
        {
            stream.Trackers.Erase(result->Coord);
            ++integrated;
            continue;
        }

        TileTracker& tracker = *trackerOfResult;

        switch (result->CompletedStage)
        {
        case TileState::CoarseReady:
        {
            // Ensure tile slot exists.
            if (tiled.Tiles.find(result->Coord) == tiled.Tiles.end())
                service.CreateEmptyTile(tiledHandle, result->Coord);

            // Move coarse heightfield into the tile.
            service.SetTileHeightfield(tiledHandle, result->Coord,
                                       std::move(result->CoarseHeightfield),
                                       result->MinHeight, result->MaxHeight);

            // Move the coarse splatmap with an empty normal: a coarse tile shows its
            // stand-in's normal and, while it holds this splat upsampled, its splat
            // (CoarseStandIn below).
            if (!result->Splatmap.empty())
            {
                service.SetTileMaps(tiledHandle, result->Coord,
                                    std::move(result->Splatmap),
                                    result->SplatmapWidth, result->SplatmapHeight,
                                    std::vector<uint8>{}, 0, 0);
            }

            // Store the job's coarse stand-in on the tile for the extraction system.
            {
                auto tileIt = tiled.Tiles.find(result->Coord);
                if (tileIt != tiled.Tiles.end() && tileIt->second)
                {
                    auto& t = *tileIt->second;
                    if (result->CoarseStandIn)
                    {
                        // The stand-in belongs to the heightfield just set, whose version
                        // SetTileHeightfield bumped.
                        result->CoarseStandIn->HeightfieldVersion = t.HeightfieldVersion;
                        t.CoarseStandIn = std::move(result->CoarseStandIn);
                    }
                    // A splat composed under a stack that moved is composed again by the modifier system's coarse pass.
                    t.CoarseSplatBaked = result->Composed && stream.ComposeInputs &&
                                         ComposedUnderCurrentStack(*result, tiled);
                }
            }

            stream.IntegratedThisFrame.push_back(result->Coord);

            // Widen the global height range by the arriving tile's range.
            tiled.CachedGlobalMinH = std::min(tiled.CachedGlobalMinH, result->MinHeight);
            tiled.CachedGlobalMaxH = std::max(tiled.CachedGlobalMaxH, result->MaxHeight);

            // Dispatch full upgrade immediately if job slots are available,
            // but reserve 2 slots for new coarse tile loading to prevent
            // upgrade starvation during camera movement.
            if (!stream.TeleportModeActive &&
                stream.ActiveJobCount + 2 < m_Config.MaxConcurrentJobs)
            {
                DispatchFullJob(stream, tiled, tracker, result->Coord, heightScale);
            }
            else
            {
                // EvaluateTilePriorities requests the upgrade on the next frame.
                tracker.State = TileState::Active;
            }
            break;
        }

        case TileState::FullReady:
        {
            // Not shown while the set takes no compose inputs, or when its keys or the tile's heights moved: a resident
            // tile stays Coarse, and its next Full job fills the base only, for the modifier system to compose.
            if (result->Composed && !(stream.ComposeInputs && ComposedResultIsCurrent(*result, tiled)))
            {
                const bool tileResident = tiled.Tiles.contains(result->Coord);
                tracker.State = tileResident ? TileState::Active : TileState::Idle;
                tracker.Result.reset();
                tracker.FullJobFillsBaseOnly = tileResident;
                break;
            }
            tracker.FullJobFillsBaseOnly = false;

            // Ensure tile slot exists.
            if (tiled.Tiles.find(result->Coord) == tiled.Tiles.end())
                service.CreateEmptyTile(tiledHandle, result->Coord);

            if (result->Composed)
            {
                IntegrateComposedTile(service, tiledHandle, tiled, *result);
                stream.IntegratedThisFrame.push_back(result->Coord);
                static const bool kComposedTileDebug = IsTileStreamDebugEnabled();
                if (kComposedTileDebug)
                    Logger::Log::Info("Terrain.TileStream in frame={} tile=({},{}) bake=job", TileDebugFrameIndex(),
                                      result->Coord.X, result->Coord.Z);
            }
            else
            {
                // Move full heightfield into tile (replaces coarse if present).
                service.SetTileHeightfield(tiledHandle, result->Coord,
                                           std::move(result->FullHeightfield),
                                           result->MinHeight, result->MaxHeight);

                // Move splatmap + normalmap (generated in the same job).
                if (!result->Splatmap.empty())
                {
                    service.SetTileMaps(tiledHandle, result->Coord,
                                        std::move(result->Splatmap),
                                        result->SplatmapWidth, result->SplatmapHeight,
                                        std::move(result->Normalmap),
                                        result->NormalmapWidth, result->NormalmapHeight);
                    // A normal made at another height scale than the component's is not current (version 0 is a
                    // normal never made): the extraction makes it again when it packs the tile, else a remake does.
                    if (result->NormalmapHeightScale != heightScale)
                    {
                        TerrainTileData& tile = *tiled.Tiles.at(result->Coord);
                        tile.NormalmapVersion = 0;
                        stream.NormalRemakesDue.InsertOrAssign(result->Coord, tile.HeightfieldVersion);
                        stream.NormalRemakeScanWanted = true;
                    }
                }
                stream.IntegratedThisFrame.push_back(result->Coord);
            }

            // Update global height range.
            tiled.CachedGlobalMinH = std::min(tiled.CachedGlobalMinH, result->MinHeight);
            tiled.CachedGlobalMaxH = std::max(tiled.CachedGlobalMaxH, result->MaxHeight);

            tracker.State = TileState::Active;
            tracker.Result.reset();
            break;
        }

        default:
            break;
        }

        ++integrated;
    }
    results.erase(results.begin(), results.begin() + integrated);

    const auto endTime = std::chrono::high_resolution_clock::now();
    stream.LastIntegrationTimeMs = std::chrono::duration<float32, std::milli>(endTime - startTime).count();
}

// ---- Normal remakes after a height scale edit ----

void TileStreamingManager::RemakeNormalsAtHeightScale(TerrainStream& stream, TiledTerrainData& tiled,
                                                      float32 heightScale, float32 deltaTime)
{
    tiled.NormalRemakeCounts = {};
    std::size_t delivered = 0;
    const std::size_t ended =
        stream.NormalRemakes->TakeFinished([&stream, &delivered](const TileCoord& coord, RemadeTileNormal&& normal) {
            stream.RemadeNormalsWaiting.InsertOrAssign(coord, std::move(normal));
            ++delivered;
        });
    // A job that ended with no result freed its tile, so the scan asks for the tile again.
    if (ended > delivered)
        stream.NormalRemakeScanWanted = true;

    // The tiles of a new stream have normals at the scale the set was made with.
    if (std::isnan(stream.NormalsHeightScale))
        stream.NormalsHeightScale = tiled.Config.HeightScale;
    if (stream.NormalsHeightScale != heightScale)
        MarkNormalsNotCurrent(stream, tiled, heightScale);
    else if (stream.TimeAtNormalsHeightScale < m_Config.NormalRemakeQuietTime)
        stream.TimeAtNormalsHeightScale += CountedUpdateTime(deltaTime);

    TakeRemadeNormals(stream, tiled, m_Config.NormalRemakesTakenPerFrame);
    if (m_JobSystem && stream.NormalRemakeScanWanted && !stream.NormalRemakesDue.Empty() &&
        stream.TimeAtNormalsHeightScale >= m_Config.NormalRemakeQuietTime - kWaitEndTolerance)
        StartNormalRemakes(stream, tiled, heightScale);
    stream.NormalRemakes->StartWaitingRequests();
    tiled.NormalRemakeCounts.TilesWaiting = static_cast<uint32>(stream.NormalRemakesDue.Size());
}

void TileStreamingManager::MarkNormalsNotCurrent(TerrainStream& stream, TiledTerrainData& tiled, float32 heightScale)
{
    stream.NormalRemakesDue.Clear();
    for (auto& [coord, tile] : tiled.Tiles)
    {
        if (!tile || tile->LodState == TileLodState::Empty)
            continue;
        tile->NormalmapVersion = 0;
        stream.NormalRemakesDue.InsertOrAssign(coord, tile->HeightfieldVersion);
    }
    stream.NormalsHeightScale = heightScale;
    stream.TimeAtNormalsHeightScale = {};
    stream.NormalRemakeScanWanted = true;
    // A running job holds its tile until it ends; its result is never delivered.
    stream.NormalRemakes->AbortAll();
    stream.RemadeNormalsWaiting.Clear();
}

void TileStreamingManager::TakeRemadeNormals(TerrainStream& stream, TiledTerrainData& tiled, uint32 maxTaken)
{
    // Heights that moved, an edit whose upload is due, or a tile that the extraction made current drop the result; a
    // tile that waits stays due, and the scan asks for it again.
    const std::size_t dropped =
        stream.RemadeNormalsWaiting.EraseIf([&tiled](const TileCoord& coord, const RemadeTileNormal& normal) {
            return !RemadeNormalFitsTile(FindTile(tiled, coord), normal.HeightfieldVersion,
                                         normal.CoarseStandIn != nullptr);
        });
    if (dropped > 0)
        stream.NormalRemakeScanWanted = true;
    if (stream.RemadeNormalsWaiting.Empty())
        return;

    // The finished tiles in streaming priority order (in front of the camera first, then the nearest), so the new
    // shading spreads out from the view.
    stream.RemakeOrder.clear();
    for (const auto& [coord, normal] : stream.RemadeNormalsWaiting)
        stream.RemakeOrder.emplace_back(RemakePriority(stream, coord), coord);
    const std::size_t taken = std::min<std::size_t>(stream.RemakeOrder.size(), maxTaken);
    std::partial_sort(stream.RemakeOrder.begin(), stream.RemakeOrder.begin() + static_cast<std::ptrdiff_t>(taken),
                      stream.RemakeOrder.end(), InStreamingPriorityOrder);
    for (const auto& [priority, coord] : std::span(stream.RemakeOrder).first(taken))
    {
        RemadeTileNormal& normal = *stream.RemadeNormalsWaiting.Find(coord);
        TerrainTileData& tile = *FindTile(tiled, coord);
        // A swap: the entry takes the tile's former shading, which the pool frees.
        if (normal.CoarseStandIn)
        {
            tile.CoarseStandIn.swap(normal.CoarseStandIn);
        }
        else
        {
            tile.Normalmap.swap(normal.Normalmap);
            tile.NormalmapWidth = normal.NormalmapWidth;
            tile.NormalmapHeight = normal.NormalmapHeight;
            tile.NormalmapVersion = tile.HeightfieldVersion;
        }
        tile.MarkAppliedNormalForUpload();
        ReleaseOnPool(std::move(normal));
        stream.RemadeNormalsWaiting.Erase(coord);
        stream.NormalRemakesDue.Erase(coord);
        ++tiled.NormalRemakeCounts.NormalsApplied;
    }
}

void TileStreamingManager::StartNormalRemakes(TerrainStream& stream, TiledTerrainData& tiled, float32 heightScale)
{
    stream.NormalRemakeScanWanted = false;
    stream.NormalRemakesDue.EraseIf([&tiled](const TileCoord& coord, uint64 markedVersion) {
        return !NormalRemakeIsDue(FindTile(tiled, coord), markedVersion);
    });
    tiled.NormalRemakeCounts.TilesScanned = static_cast<uint32>(stream.NormalRemakesDue.Size());
    // A tile with a job held or a result waiting gets no job in this update; the job's end or the result's drop asks
    // for the scan again. A tile whose edit upload is due gets no job either, and the next update scans again.
    stream.RemakeOrder.clear();
    for (const auto& [coord, markedVersion] : stream.NormalRemakesDue)
    {
        if (FindTile(tiled, coord)->HeightfieldDirty)
        {
            stream.NormalRemakeScanWanted = true;
            continue;
        }
        if (stream.NormalRemakes->IsBusy(coord) || stream.RemadeNormalsWaiting.Contains(coord))
            continue;
        stream.RemakeOrder.emplace_back(RemakePriority(stream, coord), coord);
    }
    const std::size_t started = std::min<std::size_t>(stream.RemakeOrder.size(), m_Config.NormalRemakesStartedPerFrame);
    if (stream.RemakeOrder.size() > started)
        stream.NormalRemakeScanWanted = true;
    std::partial_sort(stream.RemakeOrder.begin(), stream.RemakeOrder.begin() + static_cast<std::ptrdiff_t>(started),
                      stream.RemakeOrder.end(), InStreamingPriorityOrder);

    const float32 tileWorld = tiled.Config.TileWorldSize;
    const uint32 tileRes = tiled.Config.TileConfig.HeightmapWidth;
    for (const auto& [priority, coord] : std::span(stream.RemakeOrder).first(started))
    {
        const TerrainTileData& tile = *FindTile(tiled, coord);
        const uint64 version = tile.HeightfieldVersion;
        // The job shares the tile's heights: an edit while it runs writes a copy, and streaming may replace or drop the
        // tile. A Coarse tile's splat is a copy of CoarseResolution squared texels.
        NormalRemakeJobs::Job job;
        if (tile.LodState == TileLodState::Full)
            job = [heights = tile.ShareHeightfield(), tileWorld, heightScale, version](const std::atomic<bool>&) {
                return RemakeTileNormal(*heights, tileWorld, heightScale, version);
            };
        else
            job = [heights = tile.ShareHeightfield(), splat = tile.Splatmap, splatDim = tile.SplatmapWidth, tileRes,
                   tileWorld, heightScale, version](const std::atomic<bool>&) {
                return RemakeCoarseStandIn(*heights, splat, splatDim, tileRes, tileWorld, heightScale, version);
            };
        stream.NormalRemakes->Request(*m_JobSystem, coord, [job = std::move(job)]() mutable { return std::move(job); });
        ++tiled.NormalRemakeCounts.JobsStarted;
    }
}

void TileStreamingManager::ReleaseOnPool(RemadeTileNormal&& spent)
{
    if (m_JobSystem)
        m_JobSystem->EnqueueWork([spent = std::move(spent)]() mutable { spent = {}; }, JobSystem::JobPriority::Background);
}

TileStreamingPriority TileStreamingManager::RemakePriority(const TerrainStream& stream, TileCoord coord)
{
    const TileTracker* tracker = stream.Trackers.Find(coord);
    return tracker ? tracker->Priority : TileStreamingPriority{.DistanceSq = std::numeric_limits<float32>::max()};
}

TileStreamingManager::RemadeTileNormal TileStreamingManager::RemakeTileNormal(const Terrain::HeightfieldData& heights,
                                                                              float32 tileWorldSize,
                                                                              float32 heightScale,
                                                                              uint64 heightfieldVersion)
{
    RemadeTileNormal normal{.HeightfieldVersion = heightfieldVersion};
    GenerateNormalmapFromHeightfield(heights, tileWorldSize, tileWorldSize, heightScale, normal.Normalmap,
                                     normal.NormalmapWidth, normal.NormalmapHeight);
    return normal;
}

TileStreamingManager::RemadeTileNormal TileStreamingManager::RemakeCoarseStandIn(
    const Terrain::HeightfieldData& coarseHeights, const std::vector<uint8>& coarseSplat, uint32 coarseSplatDim,
    uint32 tileRes, float32 tileWorldSize, float32 heightScale, uint64 heightfieldVersion)
{
    auto standIn = std::make_shared<CoarseTileStandIn>();
    BuildCoarseTileStandIn(coarseHeights, tileRes, tileWorldSize, heightScale, *standIn);
    UpsampleCoarseSplatIntoStandIn(coarseSplat, coarseSplatDim, tileRes, *standIn);
    // The extraction shows the stand-in only while the tile's heights are still the ones that the job read.
    standIn->HeightfieldVersion = heightfieldVersion;
    return RemadeTileNormal{.HeightfieldVersion = heightfieldVersion, .CoarseStandIn = std::move(standIn)};
}

// ---- Teleport mode handling ----

void TileStreamingManager::HandleTeleportMode(
    TerrainStream& stream,
    const TiledTerrainData& tiled,
    std::span<const Mathematics::WorldPosition> cameraEyes,
    float32 streamingRadius)
{
    const float32 streamRSq = streamingRadius * streamingRadius;
    const float32 tileSize = tiled.Config.TileWorldSize;

    // Cancel jobs for tiles that are now distant.
    std::vector<TileCoord> toCancel;
    for (auto& [coord, tracker] : stream.Trackers)
    {
        // Teleport mode loads coarse only: a waiting upgrade goes back to Active and keeps its Coarse data.
        if (tracker.State == TileState::UpgradeRequested)
        {
            tracker.State = TileState::Active;
            continue;
        }
        if (tracker.State == TileState::Active || tracker.State == TileState::Idle)
            continue;

        const float32 tileCenterX = tiled.Corner().Float32X() + (coord.X + 0.5f) * tileSize;
        const float32 tileCenterZ = tiled.Corner().Float32Z() + (coord.Z + 0.5f) * tileSize;

        bool inRange = false;
        for (const Mathematics::WorldPosition& eye : cameraEyes)
        {
            const float32 dx = static_cast<float32>(tileCenterX - eye.X);
            const float32 dz = static_cast<float32>(tileCenterZ - eye.Z);
            if (dx * dx + dz * dz <= streamRSq)
            {
                inRange = true;
                break;
            }
        }

        if (!inRange)
            toCancel.push_back(coord);
    }

    for (const auto& coord : toCancel)
    {
        TileTracker& tracker = stream.Trackers.GetOrInsert(coord);
        CancelJob(stream, tracker);
        tracker.State = TileState::Idle;
        tracker.Result.reset();
    }
}

// ---- Tile unloading ----

void TileStreamingManager::UnloadDistantTiles(
    TerrainStream& stream,
    TiledTerrainData& tiled,
    TerrainService& service,
    std::span<const Mathematics::WorldPosition> cameraEyes,
    float32 streamingRadius)
{
    const float32 unloadR = streamingRadius * m_Config.UnloadHysteresis;
    const float32 unloadRSq = unloadR * unloadR;
    const float32 tileSize = tiled.Config.TileWorldSize;

    std::vector<TileCoord> tilesToUnload;

    for (auto& [coord, tracker] : stream.Trackers)
    {
        if (tracker.State == TileState::Idle)
            continue;

        const float32 tileCenterX = tiled.Corner().Float32X() + (coord.X + 0.5f) * tileSize;
        const float32 tileCenterZ = tiled.Corner().Float32Z() + (coord.Z + 0.5f) * tileSize;

        bool outsideAll = true;
        for (const Mathematics::WorldPosition& eye : cameraEyes)
        {
            const float32 dx = static_cast<float32>(tileCenterX - eye.X);
            const float32 dz = static_cast<float32>(tileCenterZ - eye.Z);
            if (dx * dx + dz * dz <= unloadRSq)
            {
                outsideAll = false;
                break;
            }
        }

        if (outsideAll)
            tilesToUnload.push_back(coord);
    }

    for (const auto& coord : tilesToUnload)
    {
        TileTracker& tracker = stream.Trackers.GetOrInsert(coord);
        CancelJob(stream, tracker);

        // The unified GPU textures span the whole terrain and are owned by the
        // render feature, so unloading a tile frees only its CPU data — the tile's
        // unified sub-rect simply stops being refreshed until it streams back in.
        service.UnloadTile(stream.Handle, coord);

        static const bool kTileStreamDebug = IsTileStreamDebugEnabled();
        if (kTileStreamDebug)
            Logger::Log::Info("Terrain.TileStream out frame={} tile=({},{})", TileDebugFrameIndex(), coord.X,
                              coord.Z);

        tracker.State = TileState::Idle;
        tracker.Result.reset();
    }

    // Clean up idle trackers to prevent unbounded growth.
    for (const auto& coord : tilesToUnload)
        stream.Trackers.Erase(coord);
}

// ---- GE_TERRAIN_TILE_DEBUG ----

void TileStreamingManager::LogJobsInFlight(TerrainStream& stream, const TiledTerrainData& tiled)
{
    std::vector<TileCoord> fullTiles;
    for (const auto& [coord, tile] : tiled.Tiles)
    {
        if (tile && tile->LodState == TileLodState::Full)
            fullTiles.push_back(coord);
    }
    std::sort(fullTiles.begin(), fullTiles.end());
    if (stream.ActiveJobCount == stream.LoggedJobCount && fullTiles == stream.LoggedFullTiles)
        return;

    Logger::Log::Info("Terrain.TileStream jobs frame={} inflight={} full={}", TileDebugFrameIndex(),
                      stream.ActiveJobCount, fullTiles.size());
    stream.LoggedJobCount = stream.ActiveJobCount;
    stream.LoggedFullTiles = std::move(fullTiles);
}

} // namespace GameEngine::TerrainECS
