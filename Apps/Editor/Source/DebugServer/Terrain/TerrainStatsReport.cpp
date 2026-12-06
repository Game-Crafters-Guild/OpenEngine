#include "DebugServer/Terrain/TerrainStatsReport.h"

#include "CBTTerrain/CBTLayout.h"
#include "CBTTerrain/CBTScreenTarget.h"
#include "CBTTerrain/CBTTreeAudit.h"
#include "CBTTerrainECS/CBTRenderFeature.h"
#include "CBTTerrainECS/CBTWaterPlane.h"
#include "Components/Terrain/Terrain.h"
#include "Mathematics/WorldPosition.h"
#include "PageStreaming/PageArrivalTimes.h"
#include "PageStreaming/PagePoolCounts.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainGpuBake.h"
#include "TerrainECS/TerrainPages.h"
#include "TerrainECS/TerrainService.h"
#include "Types/FormatNumber.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{

namespace
{
// Significant digits of the targets in the summary line.
constexpr int kSummaryDigits = 6;
} // namespace

nlohmann::json DescribeTerrainSplitThreshold(float targetPixelError, float appliedThresholdPx, uint32 renderHeightPx)
{
    nlohmann::json out;
    out["targetPixelError"] = targetPixelError;
    out["targetReferenceHeightPx"] = CBTTerrain::kTargetReferenceHeightPx;
    const std::string target = "(target " + FormatFloat(targetPixelError, kSummaryDigits) + " px at " +
                               FormatFloat(CBTTerrain::kTargetReferenceHeightPx, kSummaryDigits) + " rows).";
    if (renderHeightPx == 0u)
    {
        out["splitThresholdPx"] = nullptr;
        out["renderHeightPx"] = nullptr;
        out["summary"] = "Split threshold: no frame built yet " + target;
        return out;
    }
    out["splitThresholdPx"] = appliedThresholdPx;
    out["renderHeightPx"] = renderHeightPx;
    out["summary"] = "Split threshold: " + FormatFixed(appliedThresholdPx, 2) + " px at " +
                     std::to_string(renderHeightPx) + " render rows " + target;
    return out;
}

namespace
{
// A value that only a spherical domain has: null on a planar one, so a planar row carries no planet.
nlohmann::json SphereOnly(bool spherical, nlohmann::json value)
{
    return spherical ? std::move(value) : nlohmann::json(nullptr);
}

const char* WaterPlaneSourceName(CBTTerrainECS::CBTWaterPlaneSource source)
{
    switch (source)
    {
    case CBTTerrainECS::CBTWaterPlaneSource::SwitchedOff:
        return "off";
    case CBTTerrainECS::CBTWaterPlaneSource::NoWater:
        return "none";
    case CBTTerrainECS::CBTWaterPlaneSource::Ocean:
        return "ocean";
    case CBTTerrainECS::CBTWaterPlaneSource::TerrainSeaLevel:
        return "terrainSeaLevel";
    case CBTTerrainECS::CBTWaterPlaneSource::NotResolved:
        break;
    }
    return "notResolved";
}

// A figure of the water plane: null without a plane, like the report's other values that are not known.
nlohmann::json WaterPlaneFigure(const CBTTerrainECS::CBTWaterPlane& plane, float value)
{
    return plane.HasPlane() ? nlohmann::json(value) : nlohmann::json(nullptr);
}
} // namespace

nlohmann::json DescribeCBTDomain(const CBTTerrainECS::CBTRenderFeature& cbt)
{
    const CBTTerrainECS::CBTRenderFeature::DomainConfig& domain = cbt.GetDomainConfig();
    const bool spherical = domain.DomainMode == CBTTerrain::kDomainSpherical;
    return {{"domain", spherical ? "spherical" : "planar"},
            {"planetRadius", SphereOnly(spherical, domain.PlanetRadius)},
            {"reliefAmplitude", SphereOnly(spherical, domain.ReliefAmplitude)},
            {"reliefOctaves", SphereOnly(spherical, domain.ReliefOctaves)},
            {"poolPressure", cbt.ArmsPoolPressure()}};
}

nlohmann::json DescribeCBTWaterPlane(const CBTTerrainECS::CBTWaterPlane& plane, uint32 domainMode)
{
    const bool planar = domainMode != CBTTerrain::kDomainSpherical;
    nlohmann::json out{{"source", WaterPlaneSourceName(plane.Source)},
                       {"applies", planar && plane.HasPlane()},
                       {"surfaceY", WaterPlaneFigure(plane, plane.SurfaceY)},
                       {"marginM", WaterPlaneFigure(plane, plane.MarginM)},
                       {"submergedCoarsen", WaterPlaneFigure(plane, plane.SubmergedCoarsen)}};
    if (!planar)
        out["note"] = "the kernels apply the water plane on a planar terrain only";
    return out;
}

nlohmann::json DescribeCBTMerges(const CBTTerrain::CBTTessellationStats& stats)
{
    return {{"mergeWished", stats.MergeDemand}, {"mergeServed", stats.MergeServed}};
}

nlohmann::json DescribePlanetPageTable(const TerrainECS::PageStreamCounts& stream)
{
    nlohmann::json faces = nlohmann::json::array();
    for (const TerrainECS::HeightPageFaceTable& face : stream.Faces)
        faces.push_back({{"entriesPerLevel", face.EntriesPerLevel}, {"resolvedLevel", face.ResolvedLevel}});
    return {{"published", stream.Published},
            {"pinnedLevel", stream.PinnedLevel},
            {"pinnedPagesX", stream.PinnedPagesX},
            {"pinnedPagesZ", stream.PinnedPagesZ},
            {"faces", std::move(faces)}};
}

namespace
{
// A statistic of a pool's window: null when the window holds no arrival, like the report's other values that are
// not known yet (a zero would read as "pages arrived at once").
nlohmann::json WindowStatistic(const PageStreaming::PageArrivalSummary& window, nlohmann::json value)
{
    return window.Pages > 0 ? std::move(value) : nlohmann::json(nullptr);
}

// A pool's arrival part. Off, or before the first recorded Update, it holds no number (a zero would read as "no page
// waited") but a note that says how to get them.
nlohmann::json DescribeArrival(const PageStreaming::PageArrivalTimes& arrivals,
                               const PageStreaming::PageOpenWaits& openWaits, bool recording,
                               std::optional<uint64> recordingSince)
{
    if (!recording)
        return {{"recording", false},
                {"recordingSinceFrame", nullptr},
                {"note", "off: call get_terrain_stats with recordArrivals: true; it counts from the next frame"}};
    if (!recordingSince)
        return {{"recording", true},
                {"recordingSinceFrame", nullptr},
                {"note", "on: it counts from the next frame; call again"}};
    const PageStreaming::PageArrivalSummary arrival = arrivals.Summary();
    constexpr double kMicrosecondsPerMillisecond = 1000.0;
    return {{"recording", true},
            {"recordingSinceFrame", *recordingSince},
            {"total", arrivals.Total()},
            {"pages", arrival.Pages},
            {"medianFrames", WindowStatistic(arrival, arrival.Median.Frames)},
            {"p95Frames", WindowStatistic(arrival, arrival.Percentile95.Frames)},
            {"worstFrames", WindowStatistic(arrival, arrival.Worst.Frames)},
            {"medianMs", WindowStatistic(arrival, arrival.Median.Microseconds / kMicrosecondsPerMillisecond)},
            {"p95Ms", WindowStatistic(arrival, arrival.Percentile95.Microseconds / kMicrosecondsPerMillisecond)},
            {"worstMs", WindowStatistic(arrival, arrival.Worst.Microseconds / kMicrosecondsPerMillisecond)},
            {"waiting", openWaits.Pages},
            {"oldestWaitFrames", openWaits.Oldest.Frames},
            {"oldestWaitMs", openWaits.Oldest.Microseconds / kMicrosecondsPerMillisecond},
            {"droppedWhileWaiting", arrivals.Dropped()}};
}
} // namespace

nlohmann::json DescribePagePool(const char* name, const PageStreaming::PagePoolCounts& counts,
                                const PageStreaming::PageArrivalTimes& arrivals,
                                const PageStreaming::PageOpenWaits& openWaits, bool recording,
                                std::optional<uint64> recordingSince)
{
    nlohmann::json frameWithout = nlohmann::json::object();
    nlohmann::json totalWithout = nlohmann::json::object();
    for (std::size_t cause = 0; cause < PageStreaming::kPageWentWithoutCauses; ++cause)
    {
        const char* causeName = PageStreaming::PageWentWithoutName(static_cast<PageStreaming::PageWentWithout>(cause));
        frameWithout[causeName] = counts.WentWithout[cause];
        totalWithout[causeName] = counts.WentWithoutTotal[cause];
    }
    return {{"pool", name},
            {"slots", counts.Slots},
            {"frame",
             {{"wanted", counts.Wanted},
              {"held", counts.Held},
              {"releasing", counts.Releasing},
              {"placed", counts.Placed},
              {"released", counts.Released},
              {"wentWithout", std::move(frameWithout)}}},
            {"total",
             {{"frames", counts.Frames},
              {"wanted", counts.WantedTotal},
              {"held", counts.HeldTotal},
              {"releasing", counts.ReleasingTotal},
              {"placed", counts.PlacedTotal},
              {"released", counts.ReleasedTotal},
              {"wentWithout", std::move(totalWithout)}}},
            {"arrival", DescribeArrival(arrivals, openWaits, recording, recordingSince)}};
}

RecordArrivalsRequest ReadRecordArrivals(const nlohmann::json& params, bool terrainServiceRuns)
{
    RecordArrivalsRequest request;
    if (!params.is_object() || !params.contains("recordArrivals"))
        return request;
    // Name the parameter: an uncaught type_error says only "type must be boolean".
    if (!params.at("recordArrivals").is_boolean())
    {
        request.Refusal = "'recordArrivals' must be true or false; leave it out to keep the recording as it is";
        return request;
    }
    if (!terrainServiceRuns)
    {
        request.Refusal = "'recordArrivals' needs the terrain service, and none runs, so no page waits can be "
                          "recorded; leave it out";
        return request;
    }
    request.Record = params.at("recordArrivals").get<bool>();
    return request;
}

namespace
{

// One sampled corner of the corner-height audit.
struct CornerHeightError
{
    uint64_t HeapId = 0;
    float X = 0.0f;
    float Z = 0.0f;
    float CachedY = 0.0f;
    float CpuY = 0.0f;
    float Error = 0.0f;
};

bool LargerError(const CornerHeightError& a, const CornerHeightError& b)
{
    return a.Error > b.Error;
}

// Keeps the `capacity` largest errors seen so far, in no order.
void KeepIfAmongWorst(std::vector<CornerHeightError>& worst, size_t capacity, const CornerHeightError& e)
{
    if (worst.size() < capacity)
    {
        worst.push_back(e);
        return;
    }
    const auto smallest = std::min_element(worst.begin(), worst.end(),
                                           [](const CornerHeightError& a, const CornerHeightError& b) {
                                               return a.Error < b.Error;
                                           });
    if (e.Error > smallest->Error)
        *smallest = e;
}

} // namespace

nlohmann::json CornerHeightAudit(const CBTTerrain::CBTTreeSnapshot& snapshot,
                                 const TerrainECS::SurfaceHeightQuery& query)
{
    constexpr uint32_t kMaxSamples = 8192u;
    constexpr size_t kWorstRows = 8u;
    constexpr float kStaleOver1M = 1.0f;
    constexpr float kStaleOver2M = 2.0f;
    if (snapshot.DomainMode != CBTTerrain::kDomainPlanar)
        return CornerHeightsNotMeasured(0u, "the terrain is not planar");
    if (snapshot.Vertices.empty())
        return CornerHeightsNotMeasured(0u, "the tree read back no corners");
    std::vector<float> errors;
    errors.reserve(kMaxSamples);
    std::vector<CornerHeightError> worst;
    worst.reserve(kWorstRows);
    float worstErr = 0.0f;
    uint32_t overOneMetre = 0, overTwoMetres = 0, unsampled = 0;
    const uint32_t stride = std::max(1u, (snapshot.VisibleCount * 3u + kMaxSamples - 1u) / kMaxSamples);
    uint32_t cursor = 0;
    for (uint32_t i = 0; i < snapshot.VisibleCount && errors.size() < kMaxSamples; ++i)
    {
        const uint32_t slot = snapshot.IndicesVisible[i];
        if (slot >= snapshot.PoolSize || snapshot.HeapIds[slot] == CBTTerrain::kFreeSlotHeapID)
            continue;
        for (uint32_t k = 0; k < 3u; ++k, ++cursor)
        {
            if (cursor % stride != 0u)
                continue;
            const Mathematics::WorldPosition corner = CBTTerrain::CornerWorldPosition(snapshot.Vertices[slot], k);
            // The audit compares the GPU's corners with the CPU's finest height (RequireFinest): a
            // coarse answer would report its own level's error, so a corner without the finest
            // height on the CPU is counted unsampled.
            TerrainECS::SurfaceHeightSample sample;
            if (!query.SampleHeight(Mathematics::WorldPosition{corner.X, 0.0, corner.Z},
                                    TerrainECS::SurfaceHeightPolicy::RequireFinest, sample))
            {
                ++unsampled;
                continue;
            }
            const float cpuY = sample.Height;
            const float cachedY = static_cast<float>(corner.Y);
            const float err = std::fabs(cachedY - cpuY);
            errors.push_back(err);
            if (err > kStaleOver1M)
                ++overOneMetre;
            if (err > kStaleOver2M)
                ++overTwoMetres;
            worstErr = std::max(worstErr, err);
            KeepIfAmongWorst(worst, kWorstRows,
                             {snapshot.HeapIds[slot], static_cast<float>(corner.X), static_cast<float>(corner.Z),
                              cachedY, cpuY, err});
        }
    }
    if (errors.empty() && unsampled == 0u)
        return CornerHeightsNotMeasured(0u, "no visible corner at this pose");
    if (errors.empty())
        return CornerHeightsNotMeasured(unsampled, "no visible corner has the finest height on the CPU at this pose");
    std::sort(worst.begin(), worst.end(), LargerError);
    nlohmann::json worstRows = nlohmann::json::array();
    for (const CornerHeightError& e : worst)
        worstRows.push_back({{"heapId", e.HeapId}, {"x", e.X}, {"z", e.Z}, {"cachedY", e.CachedY},
                             {"cpuY", e.CpuY}, {"err", e.Error}});
    std::sort(errors.begin(), errors.end());
    const float p99 = errors[static_cast<size_t>(static_cast<double>(errors.size()) * 0.99)];
    return nlohmann::json{{"sampled", errors.size()}, {"unsampled", unsampled}, {"maxAbsErrM", worstErr},
                          {"p99AbsErrM", p99},         {"over1m", overOneMetre},  {"over2m", overTwoMetres},
                          {"worst", std::move(worstRows)}};
}

nlohmann::json CornerHeightsNotMeasured(uint32 unsampled, std::string_view reason)
{
    return nlohmann::json{{"sampled", 0u},       {"unsampled", unsampled}, {"maxAbsErrM", nullptr},
                          {"p99AbsErrM", nullptr}, {"over1m", nullptr},      {"over2m", nullptr},
                          {"worst", nlohmann::json::array()}, {"notMeasured", std::string(reason)}};
}

namespace
{

// What the query reads: a whole-map heightfield, a paged terrain's CPU pages, or a paged terrain
// whose pages have no source yet (a height store still cooking), which samples nothing.
const char* SurfaceKind(const TerrainECS::SurfaceHeightQuery& query)
{
    if (query.WholeMap())
        return "single";
    return query.Edits().Source != 0 ? "paged" : "pagedNoSourceYet";
}

// The path of the last height bake of the terrain under `point` ("gpu", "cpu" or "not baked"), from its
// tiled terrain's bake report. Null on a whole-map terrain, which keeps no bake report.
nlohmann::json HeightBakePathAt(ECS::World& world, const Mathematics::WorldPosition& point)
{
    const TerrainECS::TerrainService* service = TerrainECS::TerrainService::TryGet();
    const TerrainECS::SurfaceHeightTerrain terrain = TerrainECS::FindSurfaceHeightTerrain(world, point);
    if (!service || !terrain.Terrain)
        return nullptr;
    const TerrainECS::TiledTerrainData* tiled = service->GetTiledTerrainData(
        TerrainECS::TiledTerrainHandle{terrain.Terrain->TiledTerrainHandle, terrain.Terrain->TiledTerrainGeneration});
    if (!tiled)
        return nullptr;
    return TerrainECS::TerrainHeightBakePathName(tiled->HeightBakeReport.Path);
}

} // namespace

nlohmann::json DescribeGroundSurface(ECS::World& world, const Mathematics::WorldPosition& point,
                                     const TerrainECS::SurfaceHeightQuery& query)
{
    // Every footprint number comes from the query's own accessors, which report
    // the extent it SAMPLES over. The lattice origin is the footprint origin, so
    // it is reported once.
    return nlohmann::json{
        {"kind", SurfaceKind(query)},
        {"originX", query.FootprintOriginX()},
        {"originZ", query.FootprintOriginZ()},
        {"originY", query.OriginY()},
        {"sizeX", query.FootprintSizeX()},
        {"sizeZ", query.FootprintSizeZ()},
        {"heightScale", query.HeightScale()},
        {"latticeSpacingX", query.LatticeSpacingX()},
        {"latticeSpacingZ", query.LatticeSpacingZ()},
        // After a GPU bake the CPU heightfield is stale until the settle readback, so a sample can
        // differ from what is drawn. get_terrain_stats gives the reason for a CPU bake.
        {"heightBakePath", HeightBakePathAt(world, point)}};
}

} // namespace GameEngine::Editor
