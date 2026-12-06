#pragma once

#include "Types/Types.h"

#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Mathematics
{
struct WorldPosition;
}

namespace GameEngine::TerrainECS
{
struct PageStreamCounts;
class SurfaceHeightQuery;
}

namespace GameEngine::PageStreaming
{
struct PagePoolCounts;
class PageArrivalTimes;
struct PageOpenWaits;
}

namespace GameEngine::CBTTerrain
{
struct CBTTreeSnapshot;
struct CBTTessellationStats;
}

namespace GameEngine::CBTTerrainECS
{
class CBTRenderFeature;
struct CBTWaterPlane;
}

namespace GameEngine::Editor
{

// The split-threshold part of the `get_terrain_stats` debug response.
//
// Terrain.TargetPixelError is authored in pixels at 1080 rows; the terrain kernels test projected
// split edges against that value scaled to the view's render height (CBTTerrain::SplitThresholdPixels).
// The authored number alone does not say what a view refines to, so the response carries the
// threshold BuildFrameParams applied on its last frame and the render height it applied it for, read
// back from the feature rather than recomputed, plus one sentence for the diagnosis text.
// `renderHeightPx` 0 means no frame has been built yet: the applied fields are null.
nlohmann::json DescribeTerrainSplitThreshold(float targetPixelError, float appliedThresholdPx, uint32 renderHeightPx);

// The domain part: `domain`; the sphere's `planetRadius`, `reliefAmplitude` and `reliefOctaves`, null on a planar
// terrain; and `poolPressure`, true when the kernels run the pool-pressure controller (planar only).
nlohmann::json DescribeCBTDomain(const CBTTerrainECS::CBTRenderFeature& cbt);

// The `waterPlane` part: the plane the last built frame gave the classify, its `source`, and `applies`, false where
// the kernels do not apply it (no plane, or a spherical `domainMode`). The plane's figures are null without a plane.
nlohmann::json DescribeCBTWaterPlane(const CBTTerrainECS::CBTWaterPlane& plane, uint32 domainMode);

// The merge part: `mergeWished`, the merge requests the classifier queued (one per asking triangle with an even heap
// id), and `mergeServed`, the merge groups that merged. A group merges in the same update when all its triangles ask,
// so a request that does not merge waits on a neighbor that the view still needs: at rest it is not a stall.
nlohmann::json DescribeCBTMerges(const CBTTerrain::CBTTessellationStats& stats);

// The planet page table part: `published` says whether the GPU draws the planet's pages; per face, the pages of
// each level that have a table entry, and the level a lambda-0 sample at each finest-pinned-level page's center
// resolves to (row-major, `pinnedPagesX` a row; the level count where no level has an entry).
nlohmann::json DescribePlanetPageTable(const TerrainECS::PageStreamCounts& stream);

// The page pool part: pool `name`'s slots; the pages its streams want, hold, place, release and go without by cause,
// for the last frame ("frame") and summed since the pool started ("total"); while `recording`, from the first recorded
// frame `recordingSince` on, how long wanted pages took to get a slot, and how many wait now and for how long.
nlohmann::json DescribePagePool(const char* name, const PageStreaming::PagePoolCounts& counts,
                                const PageStreaming::PageArrivalTimes& arrivals,
                                const PageStreaming::PageOpenWaits& openWaits, bool recording,
                                std::optional<uint64> recordingSince);

// The `recordArrivals` parameter: true or false switches the recording of page waits, and a call
// without it keeps the recording as it is. Any other value is refused with a reason, and so is a
// switch while no terrain service runs (`terrainServiceRuns` false): nothing records page waits then.
struct RecordArrivalsRequest
{
    std::optional<bool> Record; // empty: keep the recording as it is
    std::string Refusal;        // empty when the parameter was understood
};
RecordArrivalsRequest ReadRecordArrivals(const nlohmann::json& params, bool terrainServiceRuns);

// The `heights` part of the `get_cbt_tree_audit` debug response: the cached corner heights of a stride of the visible
// planar bisectors against the CPU's finest height. It finds a corner that froze while the height texture moved under
// it, which the topology audit cannot see. A tree that is not planar or has no corners, or no corner compared, gives
// CornerHeightsNotMeasured.
nlohmann::json CornerHeightAudit(const CBTTerrain::CBTTreeSnapshot& snapshot, const TerrainECS::SurfaceHeightQuery& query);

// A `heights` part that compared no corner: the error figures are null, so they cannot read as a clean result, and
// `notMeasured` holds `reason`.
nlohmann::json CornerHeightsNotMeasured(uint32 unsampled, std::string_view reason);

// The `surface` part of a planar ground-query reply (sample_ground_height, get_placement_ground_gap): the
// footprint that `query` samples and the height bake path of the terrain under `point`, from the bake
// report that get_terrain_stats reads. A reading carries the terrain it was taken against.
nlohmann::json DescribeGroundSurface(ECS::World& world, const Mathematics::WorldPosition& point,
                                     const TerrainECS::SurfaceHeightQuery& query);

} // namespace GameEngine::Editor
