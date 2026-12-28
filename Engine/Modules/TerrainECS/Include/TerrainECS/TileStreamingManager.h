#pragma once

#include "TerrainECS/StreamingConfig.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TileCompose.h"
#include "Terrain/Heightfield.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "JobSystem/CoalescedJobs.h"
#include "Mathematics/WorldPosition.h"
#include "JobSystem/TaskHandle.h"
#include "Types/FlatMap.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

namespace JobSystem { class WorkStealingThreadPool; }

namespace GameEngine::TerrainECS
{

// State machine for each tile in the streaming pipeline.
enum class TileState : uint8
{
    Idle,             // Not requested
    Requested,        // In priority queue, job not yet dispatched
    UpgradeRequested, // Resident at Coarse LOD, full job not yet dispatched
    LoadingCoarse,    // Job thread: generating coarse heightfield
    CoarseReady,      // Coarse data complete, awaiting main-thread integration
    LoadingFull,      // Job thread: generating full heightfield
    FullReady,        // Full data complete, awaiting main-thread integration
    Active,           // Resident and integrated, at Coarse or Full LOD
    Unloading         // Marked for removal
};

// Priority for ordering tile load requests.
struct TileStreamingPriority
{
    float32 DistanceSq = 0.0f;
    bool InFrustum = false;

    // Lower is higher priority: in-frustum + near beats out-of-frustum + far.
    bool operator<(const TileStreamingPriority& o) const
    {
        if (InFrustum != o.InFrustum) return InFrustum;
        return DistanceSq < o.DistanceSq;
    }
};

// LH MakeLookAtLH view matrix: row 2 is camera forward (same as
// SkyRenderNode::ExtractCameraVectors and LensFlareRenderNode). Tile priority
// uses XZ only. Identity view / look along +Z => (0, 0, 1).
inline Mathematics::Vector3 TilePriorityViewDirectionXZ(const Mathematics::Matrix4x4& view)
{
    return Mathematics::Vector3{view[0][2], 0.0f, view[2][2]};
}

// A tile is "in front" when the offset from the camera to the tile center dots the XZ look. A zero
// look (no camera yet) treats every tile as in front so streaming still proceeds.
inline bool TileIsInFrontOfCameraXZ(float32 toTileX, float32 toTileZ, const Mathematics::Vector3& viewDirection)
{
    if (viewDirection.x == 0.0f && viewDirection.z == 0.0f)
        return true;
    return (toTileX * viewDirection.x + toTileZ * viewDirection.z) > 0.0f;
}

// The terrain component's values that the Full and Coarse jobs read, besides the tile set's own.
struct TileComposeTerrainValues
{
    float32 HeightScale = kHeightScaleNotSet; ///< Any finite value, 0 included. ComposeTile refuses it not set.
    float32 WorldOriginY = 0.0f;              ///< The terrain's world Y.
};

// Self-contained buffer for tile data generated off-thread.
// Job threads write exclusively to this struct — never to TerrainService state.
struct TileGenerationResult
{
    TileCoord Coord;
    TileState CompletedStage = TileState::Idle;

    // With compose inputs, a Full job writes the whole tile here in place of the stage outputs below, and a Coarse job
    // composes its Splatmap. Each writes the keys it composed under, a Full job also the tile's HeightfieldVersion: the
    // integrate shows a compose only while they hold.
    bool Composed = false;
    ComposedTile ComposedMaps;
    ModifierBakeKeys ComposedKeys;
    uint64 ComposedOverHeightfieldVersion = 0;

    // Stage 1 output: coarse heightfield
    Terrain::HeightfieldData CoarseHeightfield;

    // Stage 1 output: the coarse heightfield at the tile's full resolution, and its normal
    std::shared_ptr<CoarseTileStandIn> CoarseStandIn;

    // Stage 2 output: full heightfield
    Terrain::HeightfieldData FullHeightfield;

    // Stage 3 output: splatmap + normalmap
    std::vector<uint8> Splatmap;
    uint32 SplatmapWidth = 0;
    uint32 SplatmapHeight = 0;
    std::vector<uint8> Normalmap;
    uint32 NormalmapWidth = 0;
    uint32 NormalmapHeight = 0;
    // The component's height scale that a base-only Full job made Normalmap with.
    float32 NormalmapHeightScale = kHeightScaleNotSet;

    float32 MinHeight = 0.0f;
    float32 MaxHeight = 0.0f;
};

// Manages async tile lifecycle for every tiled terrain. All CPU-intensive work
// (base fill, splatmap/normalmap computation) runs on job threads.
// The main thread performs only budget-limited integration of completed results: a few tiles of a terrain in one Update,
// those that finished before an earlier Update first (TerrainStream::ResultsWaiting). A tile whose finished result waits
// keeps the data it shows.
// GPU uploads are NOT this class's concern — it produces CPU tile data (heightfield/
// splat/normal) that the extraction system patches into the unified GPU textures on
// the graphics queue (C8: no per-tile textures, no transfer-queue uploads).
//
// Each tiled terrain streams through its own state (trackers, results queue, job budget),
// keyed by its handle's slot index, so terrains sharing tile
// coordinates never see each other's results. The job budget and the integration budget
// apply per terrain.
class TileStreamingManager
{
public:
    TileStreamingManager(JobSystem::WorkStealingThreadPool* jobSystem,
                         const StreamingConfig& config = {});
    ~TileStreamingManager();

    // Called once per frame for each tiled terrain from TerrainExtractionSystem::Update.
    // Evaluates priorities, dispatches jobs, integrates completed tiles
    // (budget-limited), applies teleport mode from CameraTeleportWindow, and unloads distant tiles.
    // cameraEyes are the views' exact eyes: the tile range and each camera-to-tile offset come from
    // them in double, and each offset is rounded once.
    // viewDirection is the primary camera's forward vector (XZ only, for
    // frustum-aware priority — tiles in front of the camera load first).
    // Returns the tiles this call integrated; the reference stays valid until the next
    // Update or Forget of any terrain, which can move every terrain's state.
    // Every job reads the component's height scale from `terrainValues`. A change of that scale makes the normal of
    // every Full tile and the stand-in of every Coarse tile again on the job system, a few tiles a frame, in streaming
    // priority order; each tile keeps its old normal until then. `deltaTime` is unscaled frame time.
    // With `composeTiles` and the set's gathered stack, a Full job composes its tile from that stack and the tile turns
    // Full with its modifiers applied, and a Coarse job composes its coarse splat. Without, the jobs fill the base only and
    // the modifier system composes the tile. `teleportActive` is the frame's camera-cut window state.
    const std::vector<TileCoord>& Update(TiledTerrainHandle tiledHandle,
                                         TiledTerrainData& tiled,
                                         TerrainService& service,
                                         std::span<const Mathematics::WorldPosition> cameraEyes,
                                         Mathematics::Vector3 viewDirection,
                                         float32 streamingRadius,
                                         float32 deltaTime,
                                         const TileComposeTerrainValues& terrainValues,
                                         bool composeTiles,
                                         bool teleportActive);

    // Cancel one terrain's pending jobs and drop its streaming state (re-provision or
    // teardown of the terrain in that slot). Jobs already running finish into a results
    // queue nothing reads any more.
    void Forget(uint32 tiledIndex);

    // Debug stats, summed over every terrain.
    struct Stats
    {
        uint32 TilesActive = 0;
        uint32 TilesLoading = 0;
        uint32 TilesPending = 0;
        float32 IntegrationTimeMs = 0.0f;
        bool TeleportModeActive = false;
    };
    Stats GetStats() const;

    const StreamingConfig& GetConfig() const { return m_Config; }

private:
    // Per-tile tracking state.
    struct TileTracker
    {
        TileState State = TileState::Idle;
        TileStreamingPriority Priority;
        JobSystem::TaskHandle ActiveJob;
        std::shared_ptr<TileGenerationResult> Result;
        uint64 LastAccessFrame = 0;
        // A composed result of this tile came under keys that moved: its next Full job fills the base only.
        bool FullJobFillsBaseOnly = false;
    };

    // Completed results queue. Written by job threads, read by main thread.
    // Shared via shared_ptr so that in-flight lambdas that outlive their terrain's state
    // (Cancel stops only a job that has not started) write to a valid object instead of
    // dangling memory.
    struct CompletedQueue
    {
        std::mutex Mutex;
        std::vector<std::shared_ptr<TileGenerationResult>> Results;
    };

    // A tile's shading that a remake job made from the tile's shared heights at the stream's NormalsHeightScale. A
    // Full tile's is its normal with no neighbor, the interior of the normal a Full job makes; the extraction makes the
    // border ring from the neighbors when it packs the tile. A Coarse tile's is its stand-in, with no Normalmap.
    struct RemadeTileNormal
    {
        uint64 HeightfieldVersion = 0; // The version of the heights the job read
        std::vector<uint8> Normalmap;
        uint32 NormalmapWidth = 0;
        uint32 NormalmapHeight = 0;
        std::shared_ptr<const CoarseTileStandIn> CoarseStandIn;
    };
    // At most one remake job a tile; a request while one runs waits, and the newest request wins.
    using NormalRemakeJobs = JobSystem::CoalescedJobs<TileCoord, RemadeTileNormal>;

    // The streaming state of one tiled terrain.
    struct TerrainStream
    {
        // The terrain this state streams; a different generation in the same slot is a new terrain.
        TiledTerrainHandle Handle;
        FlatMap<TileCoord, TileTracker> Trackers;
        std::shared_ptr<CompletedQueue> Completed = std::make_shared<CompletedQueue>();
        // The finished results that no Update has taken yet: those of an earlier frame first, and those of one frame in
        // streaming priority order. Each one holds a job slot and each Update takes at least one, so a result waits
        // MaxConcurrentJobs - 1 Updates at most.
        std::vector<std::shared_ptr<TileGenerationResult>> ResultsWaiting;
        // Set when the stream's jobs are cancelled. A running full job reads it between row bands of its compose and
        // stops, so that the pool's join at shutdown does not wait for a tile that nobody will read.
        std::shared_ptr<std::atomic<bool>> CancelRequested = std::make_shared<std::atomic<bool>>(false);

        // The inputs this terrain's Full and Coarse jobs compose with, shared by the jobs, and the keys of their stack.
        // Null when the modifier system composes the tiles. Made again when the stack, its keys or the values change.
        std::shared_ptr<const ModifierBakeInputs> ComposeInputs;
        ModifierBakeKeys ComposeKeys;

        // Tiles integrated by the latest Update.
        std::vector<TileCoord> IntegratedThisFrame;

        // This frame's teleport mode from CameraTeleportWindow, kept to log when it changes.
        bool TeleportModeActive = false;

        uint64 FrameCounter = 0;
        float32 LastIntegrationTimeMs = 0.0f;
        // The jobs that can still deliver a result: a job is counted from its submit until the integrate takes its
        // result, or until a Cancel that stops it before it runs.
        uint32 ActiveJobCount = 0;

        // The height scale of the newest Update and the unscaled time it has held, counted up to NormalRemakeQuietTime.
        float32 NormalsHeightScale = kHeightScaleNotSet;
        std::chrono::duration<float32> TimeAtNormalsHeightScale{0.0f};
        // The tiles whose normal (a Coarse tile: its stand-in) is of another scale, to their heights version when they
        // were marked. The scan drops a tile that its own load or an edit made current.
        FlatMap<TileCoord, uint64> NormalRemakesDue;
        // True when a due tile can be free to start since the last scan: a mark, a new due tile, a job that ended with
        // no result, a dropped result, a tile past the start cap, or a tile whose upload was due. Else no tile can start.
        bool NormalRemakeScanWanted = false;
        // Behind a pointer: the jobs object cannot move, and a new terrain in the slot assigns a new stream.
        std::unique_ptr<NormalRemakeJobs> NormalRemakes = std::make_unique<NormalRemakeJobs>();
        // Remade normals that the per-frame budget did not take yet.
        FlatMap<TileCoord, RemadeTileNormal> RemadeNormalsWaiting;
        // The remakes to start or take, in streaming priority order; kept to reuse its capacity.
        std::vector<std::pair<TileStreamingPriority, TileCoord>> RemakeOrder;

        // The job count and the Full tiles of the last GE_TERRAIN_TILE_DEBUG jobs line, sorted.
        uint32 LoggedJobCount = 0;
        std::vector<TileCoord> LoggedFullTiles;
    };

    // Cancels the tracker's job if it has not started. A running job stays counted and delivers its result, except a
    // full compose that CancelJobs stops through the stream's flag: that compose delivers no result.
    static void CancelJob(TerrainStream& stream, TileTracker& tracker);

    // Cancels every job of the stream that has not started, and stops its running full composes at their next row band.
    // A stopped compose publishes no result. A running coarse job or base-only full job runs to its end.
    static void CancelJobs(TerrainStream& stream);

    // Cancel every terrain's pending jobs and drop all streaming state (destruction).
    void CancelAll();

    // ---- Priority evaluation ----
    void EvaluateTilePriorities(TerrainStream& stream,
                                const TiledTerrainData& tiled,
                                std::span<const Mathematics::WorldPosition> cameraEyes,
                                Mathematics::Vector3 viewDirection,
                                float32 streamingRadius);

    // Keeps stream.ComposeInputs for this update: null without `composeTiles` or without the set's gathered stack.
    static void RefreshComposeInputs(TerrainStream& stream, const TiledTerrainData& tiled,
                                     const TileComposeTerrainValues& terrainValues, bool composeTiles);

    // ---- Job dispatch ----
    // `heightScale` is the component's height scale of this update.
    void DispatchPendingJobs(TerrainStream& stream, const TiledTerrainData& tiled, float32 heightScale);

    void DispatchCoarseJob(TerrainStream& stream,
                           const TiledTerrainData& tiled,
                           TileTracker& tracker,
                           TileCoord coord,
                           float32 heightScale);

    void DispatchFullJob(TerrainStream& stream,
                         const TiledTerrainData& tiled,
                         TileTracker& tracker,
                         TileCoord coord,
                         float32 heightScale);

    // ---- Main-thread integration (budget-limited) ----
    // Moves the results that finished since the last Update to the end of ResultsWaiting, in streaming priority order.
    static void CollectCompletedResults(TerrainStream& stream);
    // Takes results from the front of ResultsWaiting until the frame's tile budget or its time budget is spent. A result
    // that brings no tile (its tile was unloaded or asked for again) uses no tile budget.
    void IntegrateCompletedTiles(TerrainStream& stream,
                                 TiledTerrainData& tiled,
                                 TerrainService& service,
                                 float32 heightScale);

    // ---- Normal remakes after a height scale edit ----
    // Marks every tile's normal not current when `heightScale` changes, takes remade normals into their tiles (at most
    // NormalRemakesTakenPerFrame, in streaming priority order, each marked for one whole upload), and starts remake
    // jobs once the scale held NormalRemakeQuietTime and a due tile can be free to start. A tile that waits keeps the
    // normal it shows.
    void RemakeNormalsAtHeightScale(TerrainStream& stream, TiledTerrainData& tiled, float32 heightScale,
                                    float32 deltaTime);
    static void MarkNormalsNotCurrent(TerrainStream& stream, TiledTerrainData& tiled, float32 heightScale);
    void TakeRemadeNormals(TerrainStream& stream, TiledTerrainData& tiled, uint32 maxTaken);
    void StartNormalRemakes(TerrainStream& stream, TiledTerrainData& tiled, float32 heightScale);
    // Frees a taken tile's former normal or stand-in on a pool worker, not on the calling thread.
    void ReleaseOnPool(RemadeTileNormal&& spent);
    // The streaming priority of `coord`; a tile with no tracker comes last.
    static TileStreamingPriority RemakePriority(const TerrainStream& stream, TileCoord coord);
    // The bodies of the remake jobs: each runs on a pool worker and reads only its arguments.
    static RemadeTileNormal RemakeTileNormal(const Terrain::HeightfieldData& heights, float32 tileWorldSize,
                                             float32 heightScale, uint64 heightfieldVersion);
    static RemadeTileNormal RemakeCoarseStandIn(const Terrain::HeightfieldData& coarseHeights,
                                                const std::vector<uint8>& coarseSplat, uint32 coarseSplatDim,
                                                uint32 tileRes, float32 tileWorldSize, float32 heightScale,
                                                uint64 heightfieldVersion);

    // ---- Teleport mode handling ----
    static void HandleTeleportMode(TerrainStream& stream,
                                   const TiledTerrainData& tiled,
                                   std::span<const Mathematics::WorldPosition> cameraEyes,
                                   float32 streamingRadius);

    // ---- Tile unloading ----
    void UnloadDistantTiles(TerrainStream& stream,
                            TiledTerrainData& tiled,
                            TerrainService& service,
                            std::span<const Mathematics::WorldPosition> cameraEyes,
                            float32 streamingRadius);

    // ---- GE_TERRAIN_TILE_DEBUG ----
    // Prints the jobs line when the job count or the set of Full tiles differs from the last line.
    static void LogJobsInFlight(TerrainStream& stream, const TiledTerrainData& tiled);

    // ---- State ----
    // Keyed by TiledTerrainHandle::Index; TerrainStream::Handle tells a recycled slot apart.
    FlatMap<uint32, TerrainStream> m_Streams;

    // Dependencies.
    StreamingConfig m_Config;
    JobSystem::WorkStealingThreadPool* m_JobSystem = nullptr;
};

} // namespace GameEngine::TerrainECS
