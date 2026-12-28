#include "DebugServer/Terrain/TerrainDebugHandlers.h"

#include "AssetCore/GUID.h"
#include "CBTTerrain/CBTLayout.h"
#include "CBTTerrain/CBTPoolCensus.h"
#include "CBTTerrain/CBTPoolHealth.h"
#include "CBTTerrain/CBTTreeAudit.h"
#include "CBTTerrain/CBTUpdateRestGate.h"
#include "CBTTerrainECS/CBTRenderFeature.h"
#include "CBTTerrainECS/TerrainProvisioning.h"
#include "DebugServer/DebugServerReply.h"
#include "DebugServer/EditorDebugServer.h"
#include "DebugServer/Terrain/TerrainStatsReport.h"
#include "DebugServer/Terrain/TerrainStrokeTarget.h"
#include "Core/Engine.h"
#include "Components/Name.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainGrass.h"
#include "Components/Transform.h"
#include "Terrain/TerrainMaterialRecord.h" // kTerrainLayerRoleNames (channelOrder binding)
#include "ECS/ECSTemplates.h"
#include "ECS/Systems.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "EditorApplication/EditorApplication.h"
#include "Engine/Rendering/RenderServices.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "PageStreaming/Height/HeightPageLayer.h"
#include "Terrain/TerrainBrush/TerrainBrushTool.h"
#include "Terrain/TerrainBrush/TerrainBrushToolStripEntry.h"
#include "SceneView/SceneViewController.h"
#include "TerrainECS/FlattenWall/FlattenWall.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainPageFeature.h"
#include "TerrainECS/TerrainPages.h"
#include "TerrainECS/TerrainRenderFeature.h"
#include "TerrainECS/TerrainRenderPublication.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/Systems/TerrainExtractionSystem.h"
#include "TerrainGrass/TerrainGrassPlacementStats.h"
#include "TerrainGrass/TerrainGrassRenderFeature.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace GameEngine
{

using json = nlohmann::json;

namespace
{

std::string EntityNameFromWorld(ECS::World* world, ECS::EntityHandle entity)
{
    if (!world || !entity.IsValid())
        return {};

    auto* name = world->GetComponent<Components::Name>(entity);
    if (name)
        return std::string(name->View());
    return {};
}

json RefusalJson(ECS::World& world, const TerrainECS::GpuHeightBakeRefusal& refusal)
{
    if (refusal.Reason == TerrainECS::GpuHeightBakeRefusalReason::None)
        return nullptr;
    json out = {{"reason", TerrainECS::GpuHeightBakeRefusalName(refusal.Reason)}};
    if (refusal.Entity.IsValid())
    {
        out["entity"] = Editor::EntityJson(refusal.Entity);
        out["entityName"] = EntityNameFromWorld(&world, refusal.Entity);
    }
    return out;
}

// The fields of one tiled terrain's report row, read from its tiled data.
using TiledTerrainFields = json (*)(ECS::World& world, const TerrainECS::TiledTerrainData& tiled);

// One row for each tiled terrain of the primary world: its entity id and name, then the fields that `fields` reads.
// An empty array without a primary world or a terrain service.
json TiledTerrainReports(TiledTerrainFields fields)
{
    json reports = json::array();
    auto* world = EngineCore::GetInstance().GetPrimaryWorld();
    auto* terrainService = TerrainECS::TerrainService::TryGet();
    if (!world || !terrainService)
        return reports;
    world->Query<ECS::Read<Components::Terrain>>().Each(
        [&reports, world, terrainService, fields](ECS::EntityHandle entity, const Components::Terrain& terrain)
        {
            const auto* tiled = terrainService->GetTiledTerrainData(
                TerrainECS::TiledTerrainHandle{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration});
            if (!tiled)
                return;
            json report = fields(*world, *tiled);
            report["terrain"] = Editor::EntityJson(entity);
            report["terrainName"] = EntityNameFromWorld(world, entity);
            reports.push_back(std::move(report));
        });
    return reports;
}

// The last height bake: the path, the first refusal (a reason on the terrain itself, else the first modifier the GPU
// bake cannot compute) and the modifier refusal on its own.
json HeightBakeFields(ECS::World& world, const TerrainECS::TiledTerrainData& tiled)
{
    const TerrainECS::TerrainHeightBakeReport& report = tiled.HeightBakeReport;
    return {{"path", TerrainECS::TerrainHeightBakePathName(report.Path)},
            {"firstRefusal", RefusalJson(world, report.FirstRefusal())},
            {"modifierRefusal", RefusalJson(world, report.ModifierRefusal)},
            {"otherModifierRefusals", report.OtherModifierRefusals},
            {"pageOverlayComposedSamples", report.PageOverlayComposedSamples}};
}

// The newest atlas frame: its slot packs by kind, the coarse splats they took from the stand-in, its upload staging
// and its coarse field rebuilds. All zero on a parked camera and on a terrain that does not use the atlas.
json AtlasPatchFields(ECS::World& /*world*/, const TerrainECS::TiledTerrainData& tiled)
{
    const TerrainECS::TerrainAtlasPatchCounts& counts = tiled.AtlasPatchCounts;
    return {{"coarsePacks", counts.CoarsePacks},
            {"fullPacks", counts.FullPacks},
            {"splatOnlyPacks", counts.SplatOnlyPacks},
            {"coarseSplatsFromStandIn", counts.CoarseSplatsFromStandIn},
            {"uploadBuffersCreated", counts.UploadBuffersCreated},
            {"bytesStaged", counts.BytesStaged},
            {"coarseFieldRebuilds", counts.CoarseFieldRebuilds}};
}

// The normal remakes after a Height Scale edit in the newest streaming update: the jobs started, the remade normals
// applied, the tiles that wait and the waiting tiles its start scan read. All zero on a terrain at rest.
json NormalRemakeFields(ECS::World& /*world*/, const TerrainECS::TiledTerrainData& tiled)
{
    const TerrainECS::TerrainNormalRemakeCounts& counts = tiled.NormalRemakeCounts;
    return {{"jobsStarted", counts.JobsStarted},
            {"normalsApplied", counts.NormalsApplied},
            {"tilesWaiting", counts.TilesWaiting},
            {"tilesScanned", counts.TilesScanned}};
}

// The flatten walls too steep for the terrain, worst first (the widest Falloff first): the limit, then for each the
// volume, the numbers and the text that the Inspector shows.
json FlattenWallFields(ECS::World& world, const TerrainECS::TiledTerrainData& tiled)
{
    json walls = json::array();
    for (const TerrainECS::FlattenWall& wall : tiled.FlattenWalls)
        walls.push_back({{"volume", Editor::EntityJson(wall.Volume)},
                         {"volumeName", EntityNameFromWorld(&world, wall.Volume)},
                         {"cut", wall.Cut},
                         {"dropMeters", wall.DropMeters},
                         {"dropMakesWall", wall.DropMakesWall},
                         {"rampMeters", wall.RampMeters},
                         {"slopeDegrees", wall.SlopeDegrees},
                         {"groundMeters", wall.GroundMeters},
                         {"falloffNeededMeters", wall.FalloffNeededMeters},
                         {"falloffClears", wall.FalloffClears},
                         {"text", TerrainECS::DescribeFlattenWall(wall)}});
    return {{"slopeLimitDegrees", TerrainECS::kFlattenWallSlopeLimitDegrees}, {"walls", std::move(walls)}};
}

json HeightStats(const Terrain::HeightfieldData& hf)
{
    if (hf.IsEmpty())
        return json{{"empty", true}};

    float32 minH = std::numeric_limits<float32>::max();
    float32 maxH = std::numeric_limits<float32>::lowest();
    double sum = 0.0;
    const auto* samples = hf.GetRawSamples();
    const size_t count = hf.GetSampleCount();
    for (size_t i = 0; i < count; ++i)
    {
        const float32 h = samples[i];
        minH = std::min(minH, h);
        maxH = std::max(maxH, h);
        sum += static_cast<double>(h);
    }

    return json{
        {"empty", false},
        {"width", hf.GetWidth()},
        {"height", hf.GetHeight()},
        {"sampleCount", count},
        {"min", minH},
        {"max", maxH},
        {"range", maxH - minH},
        {"mean", count > 0 ? sum / static_cast<double>(count) : 0.0}
    };
}

// Running per-channel summary of RGBA8 splat texels. An accumulator rather than a
// one-shot function because a TILED terrain's splat lives in per-tile buffers, and a
// caller asking what the surface looks like wants ONE answer for the terrain, not a
// number per tile (or, as before, nothing at all).
struct SplatmapAccumulator
{
    size_t PixelCount = 0;
    uint32 Sources = 0;
    std::array<uint8, 4> MinC = {255, 255, 255, 255};
    std::array<uint8, 4> MaxC = {0, 0, 0, 0};
    std::array<double, 4> SumC = {0.0, 0.0, 0.0, 0.0};
    std::array<size_t, 4> DominantCount = {0, 0, 0, 0};

    void Add(const std::vector<uint8>& splatmap, uint32 width, uint32 height)
    {
        if (splatmap.empty() || width == 0 || height == 0)
            return;
        const size_t pixels = std::min(static_cast<size_t>(width) * height, splatmap.size() / 4);
        for (size_t i = 0; i < pixels; ++i)
        {
            const uint8* p = &splatmap[i * 4];
            uint32 dominant = 0;
            for (uint32 c = 0; c < 4; ++c)
            {
                MinC[c] = std::min(MinC[c], p[c]);
                MaxC[c] = std::max(MaxC[c], p[c]);
                SumC[c] += static_cast<double>(p[c]) / 255.0;
                if (p[c] > p[dominant])
                    dominant = c;
            }
            ++DominantCount[dominant];
        }
        PixelCount += pixels;
        ++Sources;
    }

    json ToJson() const
    {
        if (PixelCount == 0)
            return json{{"empty", true}};

        json mean = json::array();
        json minValues = json::array();
        json maxValues = json::array();
        json dominant = json::array();
        for (uint32 c = 0; c < 4; ++c)
        {
            minValues.push_back(static_cast<double>(MinC[c]) / 255.0);
            maxValues.push_back(static_cast<double>(MaxC[c]) / 255.0);
            mean.push_back(SumC[c] / static_cast<double>(PixelCount));
            dominant.push_back(DominantCount[c]);
        }

        // Derived from the shipped channel->role binding, never a literal: a caller reading these
        // stats has to know which channel each number belongs to, and a second copy of the order
        // here would silently disagree the moment the binding changes.
        json channelOrder = json::array();
        for (uint32_t role = 0; role < Terrain::kTerrainLayerRoleCount; ++role)
            channelOrder.push_back(Terrain::kTerrainLayerRoleNames[role]);

        return json{
            {"empty", false},
            {"pixelCount", PixelCount},
            {"channelOrder", std::move(channelOrder)},
            {"min", std::move(minValues)},
            {"max", std::move(maxValues)},
            {"mean", std::move(mean)},
            {"dominantPixelCount", std::move(dominant)}
        };
    }
};

json SplatmapStats(const std::vector<uint8>& splatmap, uint32 width, uint32 height)
{
    SplatmapAccumulator acc;
    acc.Add(splatmap, width, height);
    json out = acc.ToJson();
    out["width"] = width;
    out["height"] = height;
    return out;
}

// The color map's CPU state: whether a writer reaches the terrain, its lattice, and how many texels
// carry a weight with the largest and the mean weight among them (0 to 1), so a caller can prove the
// soil was written without a screenshot.
json ColorMapStats(const TerrainECS::TerrainColorMap& map)
{
    uint64 weighted = 0;
    uint32 maxWeight = 0;
    double weightSum = 0.0;
    for (size_t i = TerrainECS::kTerrainColorMapChannels - 1; i < map.Pixels.size();
         i += TerrainECS::kTerrainColorMapChannels)
    {
        const uint32 weight = map.Pixels[i];
        if (weight == 0)
            continue;
        ++weighted;
        maxWeight = std::max(maxWeight, weight);
        weightSum += weight;
    }
    return json{{"active", map.IsActive()},
                {"width", map.Width},
                {"height", map.Height},
                {"version", map.Version},
                {"weightedTexels", weighted},
                {"maxWeight", maxWeight / 255.0},
                {"meanWeight", weighted ? weightSum / (255.0 * static_cast<double>(weighted)) : 0.0}};
}

// The sum of `magnitude` over every texel of `table`.
template <class Magnitude>
double SumTexels(const TerrainECS::ZoneChunkTable& table, Magnitude magnitude)
{
    const uint32 width = table.Width();
    const uint32 height = table.Height();
    double sum = 0.0;
    for (uint32 z = 0; z < height; ++z)
        for (uint32 x = 0; x < width; ++x)
            sum += magnitude(table.TexelAt(x, z));
    return sum;
}

// Summed magnitude of a zone's written texels — |offset| for a sculpt payload, weight for
// a paint mask, the weight channel for a color payload. An effect-side scalar that is 0 for an untouched zone and moves with every
// dab, so a caller can prove texels were written rather than trusting a success code.
double ZoneWrittenMagnitude(const TerrainECS::TerrainZonePayload& payload)
{
    const TerrainECS::ZoneTexelView texels = payload.TexelView();
    if (!texels.IsLoaded())
        return 0.0;
    const TerrainECS::ZoneChunkTable& table = *texels.Table();
    switch (payload.Format())
    {
    case TerrainECS::ZonePayloadFormat::PaintMaskR8:
        return SumTexels(table, [](const uint8* texel) { return static_cast<double>(*texel); });
    case TerrainECS::ZonePayloadFormat::SculptOffsetR32F:
        return SumTexels(table, [](const uint8* texel)
                         { return std::abs(static_cast<double>(*reinterpret_cast<const float32*>(texel))); });
    case TerrainECS::ZonePayloadFormat::ColorRGBA32F:
        return SumTexels(table,
                         [](const uint8* texel) {
                             return static_cast<double>(
                                 reinterpret_cast<const float32*>(texel)[TerrainECS::kZonePayloadColorChannels - 1]);
                         });
    }
    return 0.0;
}

const char* ZonePayloadFormatName(TerrainECS::ZonePayloadFormat format)
{
    switch (format)
    {
    case TerrainECS::ZonePayloadFormat::SculptOffsetR32F: return "sculptOffsetR32F";
    case TerrainECS::ZonePayloadFormat::PaintMaskR8: return "paintMaskR8";
    case TerrainECS::ZonePayloadFormat::ColorRGBA32F: return "colorRGBA32F";
    }
    return "unknown";
}

// Effect-side proof for a planar stroke: which zone the brush wrote and how its payload
// moved. The before-values only describe the zone the stroke actually landed in — a stroke
// that auto-created one reports a zero baseline (which is what a fresh payload has) rather
// than the previous zone's numbers, so before/after is always a like-for-like comparison.
// Null json when the stroke wrote no zone (nothing was under the target).
json PlanarZoneReport(const Editor::SceneTools::TerrainBrushTool& brush, TerrainECS::TerrainService& svc,
                      const GUID& payloadBefore, uint64 versionBefore, double magnitudeBefore)
{
    const GUID payloadGuid = brush.GetActivePayload();
    if (payloadGuid.IsNull())
        return json{};
    const TerrainECS::TerrainZonePayload* payload = svc.GetZonePayload(payloadGuid);
    if (!payload)
        return json{};
    const bool sameZone = payloadGuid == payloadBefore;
    return json{
        {"entityId", Editor::EntityJson(brush.GetActiveZone())},
        {"payload", payloadGuid.ToString()},
        {"createdThisStroke", !sameZone},
        {"format", ZonePayloadFormatName(payload->Format())},
        {"width", payload->Width()},
        {"height", payload->Height()},
        {"dataVersion", {{"before", sameZone ? versionBefore : 0ull},
                         {"after", payload->DataVersion}}},
        {"writtenMagnitude", {{"before", sameZone ? magnitudeBefore : 0.0},
                             {"after", ZoneWrittenMagnitude(*payload)}}},
        {"needsSave", payload->NeedsSave}
    };
}

// The first visible corner in world space, or the origin when there is none: the audit reads the
// terrain under it.
Mathematics::WorldPosition FirstWorldCorner(const CBTTerrain::CBTTreeSnapshot& snapshot)
{
    for (uint32_t i = 0; i < snapshot.VisibleCount; ++i)
    {
        const uint32_t slot = snapshot.IndicesVisible[i];
        if (slot >= snapshot.PoolSize || snapshot.HeapIds[slot] == CBTTerrain::kFreeSlotHeapID)
            continue;
        return CBTTerrain::CornerWorldPosition(snapshot.Vertices[slot], 0u);
    }
    return Mathematics::WorldPosition{};
}

// The audit's `heights` part, or why it compared no corner.
json CornerHeights(const CBTTerrain::CBTTreeSnapshot& snapshot)
{
    auto* world = EngineCore::GetInstance().GetPrimaryWorld();
    if (!world)
        return Editor::CornerHeightsNotMeasured(0u, "no primary world");
    return Editor::CornerHeightAudit(snapshot, TerrainECS::ResolveSurfaceHeightQuery(*world, FirstWorldCorner(snapshot)));
}

// How far a stop's planar keep step search has come, in the words get_terrain_stats documents.
const char* KeepSettlePhase(const CBTTerrain::CBTTessellationStats& stats)
{
    if (stats.OffFrustumKeepFloor == CBTTerrain::kKeepFloorArriving)
        return "moving";
    if (stats.OffFrustumKeepFloor == CBTTerrain::kKeepFloorProbing)
        return "probing";
    return CBTTerrain::CBTKeepSearchOpen(stats.OffFrustumKeepStep, stats.OffFrustumKeepFloor) ? "searching"
                                                                                              : "settled";
}

// A 64-bit hash as its 16 hex digits, most significant first: a JSON number loses the low bits past 2^53.
std::string HashText(uint64 hash)
{
    return std::format("{:016x}", hash);
}

// Per paged terrain of the last completed table report: the hash of a whole pack of its page table, and the
// ring slot that the report's frame bound when it holds the terrain. A slot whose version equals the table's
// version holds pageTableHash. Each call asks for the next report: a reply holds a report a frame or more old.
json PagedTableReports(TerrainECS::TerrainPageFeature* feature)
{
    json reports = json::array();
    if (feature == nullptr)
        return reports;
    feature->RequestTableReport();
    TerrainECS::TerrainPageFeature::TableReport report;
    if (!feature->LastTableReport(report))
        return reports;
    const TerrainECS::TerrainPageTableRing::SlotReport& slot = report.Slot;
    for (const TerrainECS::TerrainPageFeature::PublishedTable& table : report.Tables)
    {
        json ring = json::array();
        if (slot.Owner.Terrain == table.Terrain)
            ring.push_back({{"slot", slot.Slot},
                            {"generation", slot.Owner.Generation},
                            {"version", slot.HeightVersion},
                            {"words", slot.HeightWords},
                            {"hash", HashText(slot.HeightHash)}});
        reports.push_back({{"terrain", table.Terrain},
                           {"frame", report.Frame},
                           {"version", table.Version},
                           {"words", table.Words},
                           {"pageTableHash", HashText(table.Hash)},
                           {"pageTableRing", std::move(ring)}});
    }
    return reports;
}

// The visible leaves by projected area in Scene View pixels, against the camera and viewport the Scene
// View last submitted; null before its first frame.
json VisibleLeavesByArea(const SceneViewController* scene, const CBTTerrain::CBTTreeSnapshot& snapshot)
{
    Rendering::CameraData camera;
    uint32_t widthPx = 0;
    uint32_t heightPx = 0;
    if (!scene || !scene->GetLastFrameCamera(camera, widthPx, heightPx))
        return json(nullptr);
    const CBTTerrain::CBTVisibleAreaBands bands =
        CBTTerrain::CountVisibleLeavesByArea(snapshot, camera.viewProjRel,
                                             Mathematics::Vector3Int(camera.renderOriginSector[0], camera.renderOriginSector[1],
                                                                     camera.renderOriginSector[2]),
                                             widthPx, heightPx);
    return json{{"belowOnePx2", bands.BelowOnePx},
                {"oneToSixteenPx2", bands.OneToSixteenPx},
                {"aboveSixteenPx2", bands.AboveSixteenPx},
                {"viewportPx", {widthPx, heightPx}}};
}

// Each view of the terrain's cull-view table, cull view 0 first: its stream's leaf count and the live leaves
// in its camera's frustum that its stream misses.
json CullViewStreams(Engine::Renderer::RenderServices& rs, const CBTTerrainECS::CBTRenderFeature& cbt,
                     const CBTTerrain::CBTTreeSnapshot& snapshot)
{
    json views = json::array();
    const std::span<const Rendering::ViewId> table = cbt.GetCullViews();
    for (uint32_t cullView = 0; cullView < table.size(); ++cullView)
    {
        const bool claiming = cullView == 0u;
        const std::span<const uint32_t> stream =
            claiming ? std::span<const uint32_t>(snapshot.IndicesVisible) : snapshot.IndicesCullViews[cullView - 1u];
        const Rendering::CameraData camera = rs.Views().ResolveCameraData(table[cullView]);
        const uint32_t missing = CBTTerrain::CountFrustumLeavesMissingFromStream(
            snapshot, stream, camera.viewProjRel,
            Mathematics::Vector3Int(camera.renderOriginSector[0], camera.renderOriginSector[1], camera.renderOriginSector[2]));
        views.push_back({{"view", table[cullView]},
                         {"streamCount", claiming ? snapshot.VisibleCount : snapshot.CullViewCounts[cullView - 1u]},
                         {"frustumLeavesMissing", missing}});
    }
    return views;
}

// The `census` part of get_terrain_stats: the census of the newest update that counted it, then a request for the
// next update to count it again. `current` is false when an update ran after the counted one.
json PoolCensusReport(CBTTerrainECS::CBTRenderFeature& cbt)
{
    const uint64_t record = cbt.GetPoolCensusRecord();
    const CBTTerrain::CBTPoolCensus census = cbt.GetInstance().ReadPoolCensus();
    cbt.RequestPoolCensus();
    if (record == 0u)
        return json{{"updateRecord", nullptr}, {"current", false}};
    uint32_t inView = 0;
    uint32_t offView = 0;
    json levels = json::array();
    for (uint32_t level = 0; level < CBTTerrain::kCensusLevels; ++level)
    {
        inView += census.InViewByLevel[level];
        offView += census.OffViewByLevel[level];
        if (census.InViewByLevel[level] != 0u || census.OffViewByLevel[level] != 0u)
            levels.push_back(
                {{"level", level}, {"inView", census.InViewByLevel[level]}, {"offView", census.OffViewByLevel[level]}});
    }
    auto byClass = [&census](CBTTerrain::CBTCensusClass censusClass) {
        return census.OffViewByClass[static_cast<uint32_t>(censusClass)];
    };
    return json{{"updateRecord", record},
                {"current", record == cbt.GetUpdateRecordCount()},
                {"inView", inView},
                {"offView", offView},
                {"offViewByClass",
                 {{"mergeWanted", byClass(CBTTerrain::CBTCensusClass::MergeWanted)},
                  {"behindEye", byClass(CBTTerrain::CBTCensusClass::BehindEye)},
                  {"besideFrustum", byClass(CBTTerrain::CBTCensusClass::BesideFrustum)},
                  {"acrossEyePlane", byClass(CBTTerrain::CBTCensusClass::AcrossEyePlane)},
                  {"inMarginFrustum", byClass(CBTTerrain::CBTCensusClass::InMarginFrustum)},
                  {"behindHorizon", byClass(CBTTerrain::CBTCensusClass::BehindHorizon)}}},
                {"levels", std::move(levels)}};
}

} // namespace

void RegisterTerrainDebugHandlers(EditorDebugServer& server, EditorApplication& app)
{
    RegisterPlanetPageOverlayHandler(server);

    server.RegisterHandler("get_terrain_debug", [](const EditorDebugServer::RequestContext& /*ctx*/) -> json
    {
        auto* world = EngineCore::GetInstance().GetPrimaryWorld();
        if (!world)
            return Editor::RefuseRequest("No world available");

        auto* terrainService = TerrainECS::TerrainService::TryGet();
        // The atlas controllers live on the extraction system, which is reachable only through the
        // rendering loop's system manager. Null in a headless or pre-init editor; the residency
        // field then reports null rather than a fabricated zero.
        auto* loop = EngineCore::GetInstance().GetRenderingLoop();
        auto* systems = loop ? loop->GetSystemManager() : nullptr;
        auto* extraction = systems ? systems->GetSystem<TerrainECS::TerrainExtractionSystem>()
                                   : nullptr;
        auto* rs = EngineCore::GetInstance().GetRenderServices();
        auto* feature = rs ? rs->GetFeature<TerrainECS::TerrainRenderFeature>() : nullptr;
        auto* grassFeature = rs ? rs->GetFeature<TerrainGrass::TerrainGrassRenderFeature>() : nullptr;

        const auto activeTerrains = feature ? feature->GetActiveTerrains()
                                            : std::vector<TerrainECS::TerrainInstanceInfo>{};

        json terrains = json::array();
        for (auto entity : world->GetAliveEntitiesSnapshot())
        {
            auto* terrain = world->GetComponent<Components::Terrain>(entity);
            if (!terrain)
                continue;
            const auto* grass = world->GetComponent<Components::TerrainGrass>(entity);

            json item;
            item["entityId"] = Editor::EntityJson(entity);
            item["name"] = EntityNameFromWorld(world, entity);
            item["component"] = {
                {"enabled", ECS::Entity(world, entity).IsEnabled<Components::Terrain>()},
                {"sizeX", terrain->SizeX},
                {"sizeZ", terrain->SizeZ},
                {"heightScale", terrain->HeightScale},
                {"samplesPerMeter", terrain->SamplesPerMeter},
                {"domain", static_cast<uint32_t>(terrain->Domain)},
                {"planetRadius", terrain->PlanetRadius},
                {"terrainDataHandle", terrain->TerrainDataHandle},
                {"terrainDataGeneration", terrain->TerrainDataGeneration},
                {"tiledTerrainHandle", terrain->TiledTerrainHandle},
                {"tiledTerrainGeneration", terrain->TiledTerrainGeneration}
            };
            if (grass)
            {
                item["grass"] = {
                    {"enabled", ECS::Entity(world, entity).IsEnabled<Components::TerrainGrass>()},
                    {"renderMode",
                     grass->RenderMode == Components::TerrainGrassRenderMode::Blend ? "Blend"
                                                                                    : "Dither"},
                    {"bladesPerSquareMeter", grass->BladesPerSquareMeter},
                    {"range", grass->Range},
                    {"densityFalloff", grass->DensityFalloff},
                    {"placementSeed", grass->PlacementSeed},
                    {"clumpSize", grass->ClumpSize},
                    {"clumpHeightVariance", grass->ClumpHeightVariance},
                    {"clumpAlignment", grass->ClumpAlignment},
                    {"clumpTaper", grass->ClumpTaper},
                    {"bladeHeight", grass->BladeHeight},
                    {"bladeWidth", grass->BladeWidth},
                    {"bladeTilt", grass->BladeTilt},
                    {"bladeBend", grass->BladeBend},
                    {"bladeTwist", grass->BladeTwist},
                    {"bladeTaperStart", grass->BladeTaperStart},
                    {"tuftFan", grass->TuftFan},
                    {"bladeSegments", grass->BladeSegments},
                    {"randomScale", grass->RandomScale},
                    {"layerIndex", grass->LayerIndex},
                    {"maskThreshold", grass->MaskThreshold},
                    {"windStrength", grass->WindStrength},
                    {"windRestingLean", grass->WindRestingLean},
                    {"windFlutterAmount", grass->WindFlutterAmount},
                    {"windFlutterSpeed", grass->WindFlutterSpeed},
                    {"brightness", grass->Brightness},
                    {"randomBrightness", grass->RandomBrightness},
                    {"hueVariation", grass->HueVariation},
                    {"rootFadeStart", grass->RootFadeStart},
                    {"rootFadeEnd", grass->RootFadeEnd},
                    {"groundingStrength", grass->GroundingStrength},
                    {"canopyShade", grass->CanopyShade},
                    {"translucency", grass->Translucency},
                    {"rootColor", grass->RootColor},
                    {"tipColor", grass->TipColor},
                    {"backlightColor", grass->BacklightColor},
                    {"albedoTexture", grass->AlbedoTextureAssetGuid.ToGuid().ToString()},
                    {"alphaTexture", grass->AlphaTextureAssetGuid.ToGuid().ToString()},
                    {"normalTexture", grass->NormalTextureAssetGuid.ToGuid().ToString()},
                    {"atlasColumns", grass->AtlasColumns},
                    {"atlasRows", grass->AtlasRows},
                    {"atlasTileCount", grass->AtlasTileCount},
                    {"alphaCutoff", grass->AlphaCutoff},
                    {"normalStrength", grass->NormalStrength},
                    {"textureGrass", grass->TextureGrass},
                    {"textureCardsPerSquareMeter", grass->TextureCardsPerSquareMeter},
                    {"textureSize", grass->TextureSize},
                    {"useSplatRootColor", grass->UseSplatRootColor}
                };

                // No per-terrain candidate arithmetic here any more: density is authored in
                // blades/m2 at the camera and placement is camera-relative, so a terrain's own
                // size no longer bounds or scales what it grows. What the terrain contributes is
                // its authored request, reported above; what actually got placed is per VIEW and
                // lives in grassPlacement.
            }

            if (terrainService)
            {
                TerrainECS::TerrainHandle handle{terrain->TerrainDataHandle, terrain->TerrainDataGeneration};
                if (const auto* data = terrainService->GetTerrainData(handle))
                {
                    item["terrainData"] = {
                        {"heightfieldVersion", data->HeightfieldVersion},
                        {"heightfieldDirtyLogEntries", data->HeightfieldDirtyLog.EntryCount()},
                        {"splatmapDirty", data->SplatmapDirty},
                        {"splatmapWidth", data->SplatmapWidth},
                        {"splatmapHeight", data->SplatmapHeight},
                        {"splatmap", SplatmapStats(data->Splatmap, data->SplatmapWidth, data->SplatmapHeight)},
                        {"heightRange", {data->HeightRangeMinH, data->HeightRangeMaxH}},
                        {"colorMap", ColorMapStats(data->ColorMap)},
                        {"quadtreeBuilt", data->Quadtree.IsBuilt()},
                        {"heightfield", HeightStats(data->Heightfield)}
                    };
                }
                else
                {
                    item["terrainData"] = nullptr;
                }

                TerrainECS::TiledTerrainHandle tiledHandle{terrain->TiledTerrainHandle,
                                                           terrain->TiledTerrainGeneration};
                if (const auto* tiled = terrainService->GetTiledTerrainData(tiledHandle))
                {
                    // Splat summary aggregated over the resident tiles. A tiled terrain keeps its
                    // splat per tile, so without this the one terrain shape the GPU splat bake
                    // actually runs on reported no splat state at all — and "did the surface rules
                    // land?" had no answer short of a screenshot.
                    SplatmapAccumulator splat;
                    uint32 summarizedTiles = 0;
                    for (const auto& [coord, tilePtr] : tiled->Tiles)
                    {
                        if (!tilePtr || tilePtr->LodState != TerrainECS::TileLodState::Full)
                            continue;
                        splat.Add(tilePtr->Splatmap, tilePtr->SplatmapWidth, tilePtr->SplatmapHeight);
                        ++summarizedTiles;
                    }

                    // Atlas residency, from the extraction system's controller for this terrain.
                    // Before this the only evidence of what the resident-slot window was doing was
                    // the Terrain.AtlasMap/AtlasUpload/AtlasEvict log signals, which have to be
                    // grepped out of a running editor's log and are edge-triggered, so a question
                    // as basic as "how many slots are resident right now" had no direct answer.
                    // null means this terrain has no controller — the unified height path — which
                    // is a different answer from an atlas with nothing resident.
                    json atlasResidency = json(nullptr);
                    if (extraction)
                    {
                        TerrainECS::AtlasResidencySnapshot snap;
                        if (extraction->TryGetAtlasResidency(terrain->TiledTerrainHandle, snap))
                        {
                            atlasResidency = {
                                {"slotCount", snap.SlotCount},
                                {"residentCount", snap.ResidentCount},
                                {"tileRes", snap.TileRes},
                                {"tableVersion", snap.TableVersion},
                                // Edge-triggered, reset every atlas update: all zero on a settled
                                // window is the quiescent steady state, not a stalled atlas.
                                {"assignsThisFrame", snap.AssignsThisFrame},
                                {"evictionsThisFrame", snap.EvictionsThisFrame},
                                {"uploadsThisFrame", snap.UploadsThisFrame},
                                {"fallbacksThisFrame", snap.FallbacksThisFrame},
                                {"activeFadesThisFrame", snap.ActiveFadesThisFrame}
                            };
                        }
                    }

                    item["tiledTerrain"] = {
                        {"atlasResidency", std::move(atlasResidency)},
                        {"revision", tiled->Revision},
                        {"tileCount", tiled->Tiles.size()},
                        {"tilesPerAxisX", tiled->Config.TilesPerAxisX},
                        {"tilesPerAxisZ", tiled->Config.TilesPerAxisZ},
                        {"tileWorldSize", tiled->Config.TileWorldSize},
                        // Tiles WALKED, which is not tiles that contributed: a Full tile with an
                        // unallocated splat buffer adds nothing, and splat.empty says so.
                        {"splatTilesWalked", summarizedTiles},
                        {"splatTilesContributing", splat.Sources},
                        {"splat", splat.ToJson()}
                    };
                }
                else
                {
                    item["tiledTerrain"] = nullptr;
                }
            }

            json active = json::array();
            TerrainECS::TerrainHandle terrainHandle{terrain->TerrainDataHandle, terrain->TerrainDataGeneration};
            TerrainECS::TerrainHandle tiledGlobalHandle{0, 0};
            if (terrainService)
            {
                TerrainECS::TiledTerrainHandle tiledHandle{terrain->TiledTerrainHandle,
                                                           terrain->TiledTerrainGeneration};
                if (const auto* tiled = terrainService->GetTiledTerrainData(tiledHandle))
                    tiledGlobalHandle = {tiled->GlobalGpuHandleIndex, tiled->GlobalGpuHandleGeneration};
            }

            for (const auto& info : activeTerrains)
            {
                if (info.Handle != terrainHandle && info.Handle != tiledGlobalHandle)
                    continue;

                active.push_back({
                    {"handle", {{"index", info.Handle.Index}, {"generation", info.Handle.Generation}}},
                    {"worldOriginX", info.Corner.ExactX()},
                    {"worldOriginY", info.WorldOriginY},
                    {"worldOriginZ", info.Corner.ExactZ()},
                    {"sizeX", info.SizeX},
                    {"sizeZ", info.SizeZ},
                    {"heightScale", info.HeightScale},
                    {"isTiled", info.IsTiled},
                    {"heightmapTextureValid", info.HeightmapTexture.IsValid()},
                    {"heightmapBindlessIndex", info.HeightmapBindlessIndex},
                    {"splatmapTextureValid", info.SplatmapTexture.IsValid()},
                    {"splatmapBindlessIndex", info.SplatmapBindlessIndex},
                    {"normalmapBindlessIndex", info.NormalmapBindlessIndex},
                    // Regional grass controls: whether a control field is live for this terrain,
                    // the bindless slot placement reads it through (0 on an atlas terrain, which
                    // uses the two atlas indices), and whether the admission gate refused to place
                    // grass this tick because that field was not yet uploaded and published.
                    {"grassControlsActive", info.GrassRegionsActive},
                    {"grassControlBindlessIndex", info.GrassControlBindlessIndex},
                    {"atlasGrassBindlessIndex", info.AtlasGrassBindlessIndex},
                    {"atlasGrassCoarseBindlessIndex", info.AtlasGrassCoarseBindlessIndex},
                    {"grassControlsSuppressedPlacement", info.GrassControlsSuppressedPlacement},
                    // The color map the ground and the blade roots read: the unified map's bindless
                    // slot, or the atlas map and its coarse map's. 0 = no map bound (identity).
                    {"colorMapBindlessIndex", info.ColorMapBindlessIndex},
                    {"atlasColorBindlessIndex", info.AtlasColorBindlessIndex},
                    {"atlasColorCoarseBindlessIndex", info.AtlasColorCoarseBindlessIndex},
                    {"lodLevels", info.LODLevels},
                    {"morphRangesComputed", info.MorphRangesComputed}
                });
            }
            item["activeRenderInfos"] = std::move(active);

            terrains.push_back(std::move(item));
        }

        // What placement actually PRODUCED, per view. Grass is placed on the GPU
        // from a stochastic candidate grid, so this is the only answer to "are
        // there blades, and how many" that is not a screenshot. Counts are per
        // VIEW: one dispatch covers every terrain into one indirect draw, so they
        // cannot be split per terrain entity.
        json grassPlacement = json::array();
        uint32 grassFrameIndex = 0;
        if (grassFeature)
        {
            auto& stats = grassFeature->PlacementStats();
            stats.Poll(rs->GetDevice());
            grassFrameIndex = stats.FrameIndex();
            for (const auto& row : stats.LatchedPlacements())
            {
                const auto& placement = row.Placed;
                const auto& d = placement.Dispatched;
                grassPlacement.push_back({
                    {"viewId", static_cast<uint32>(row.View)},
                    // READ THIS BEFORE THE COUNTS. A view that stops being declared keeps its last
                    // sample — nothing refreshes it and nothing zeroes it — so placedInstances is
                    // only a statement about now while isCurrent holds.
                    {"isCurrent", row.IsCurrent},
                    {"framesSinceDeclared", row.FramesSinceDeclared},
                    {"lastDeclaredFrameIndex", row.LastDeclaredFrameIndex},
                    // False ⇒ the counts below are defaults, not a measurement: this row exists
                    // only because dropouts were recorded for a view that never resolved a sample.
                    {"hasPlacementSample", row.HasSample},
                    // The node declared no grass at all (grass off, no terrain, or a broken frame),
                    // so a zero here is a measured zero rather than a dropped frame.
                    {"idle", row.Idle},
                    {"placedInstances", placement.PlacedInstances},
                    {"placedLod0", placement.PlacedPerLod[0]},
                    {"placedLod1", placement.PlacedPerLod[1]},
                    // One pool for both LODs: placedLod0 + placedLod1 <= capacity by construction.
                    {"capacity", d.Capacity},
                    // Of the reserved slots, how many produced a blade. The gap is what the splat
                    // mask and the growth floor rejected, standing in the pool as zero-size
                    // instances — the ratio is the pool efficiency on this content.
                    {"acceptedBlades", placement.AcceptedBlades},
                    // Nothing is ever refused: the per-view budget is spent by shortening the
                    // field, so a full pool shows up as a scale below 1 instead of as dropped
                    // blades. 1.0 means the budget cost this view no range at all.
                    {"rangeReducedByBudget", placement.RangeReducedByBudget},
                    {"fittedRangeScale", placement.FittedRangeScale},
                    // GPU truth: slots reserved by the cells that survived the frustum test, after
                    // the GPU re-fit — so it is bounded by capacity by construction and measures
                    // how much of the pool this view spends, not how much it wanted.
                    {"candidatesConsidered", placement.CandidatesConsidered},
                    // Cells the range fit counts on the height band, and of those the cells that get slots.
                    {"cellsCounted", placement.CellsCounted},
                    {"cellsPlaced", placement.CellsPlaced},
                    // Frames whose placement dispatch bailed out, monotonic per class. staleArgs
                    // is the one no count-shaped detector can find: the indirect args survive from
                    // a full ring ago, so the draw runs at a healthy count against a placement made
                    // for a camera several frames stale. zeroGrass frames simply have no blades.
                    {"zeroGrassFrames", row.ZeroGrassFrames},
                    {"staleArgFrames", row.StaleArgFrames},
                    {"lastDropoutFrameIndex", row.LastDropoutFrameIndex},
                    // What the dispatch was asked for: one workgroup per cell of the camera-relative
                    // window, and the density/range the budget fit settled on.
                    {"cellCount", d.CellCount},
                    {"plannedCandidates", d.PlannedCandidates},
                    {"nearDensity", d.NearDensity},
                    {"range", d.Range},
                    {"terrainParamsCount", d.TerrainParamsCount},
                    {"activeGrassTerrains", d.ActiveGrassTerrains}
                });
            }
        }

        return json{
            {"terrainCount", terrains.size()},
            {"terrainServiceAvailable", terrainService != nullptr},
            {"terrainRenderFeatureAvailable", feature != nullptr},
            {"activeRenderTerrainCount", activeTerrains.size()},
            {"terrains", std::move(terrains)},
            // Absent feature vs present-but-nothing-placed are different answers:
            // false means grass never declared in this process, an empty array
            // means it did and no sample has resolved yet.
            {"grassRenderFeatureAvailable", grassFeature != nullptr},
            // "Now" in the units every per-row frame index is stamped in, so
            // grassFrameIndex - lastDropoutFrameIndex is frames since the last dropout. One step
            // per submitted render-graph frame stream, so a multi-window editor steps it once per
            // window per app frame — it is not an app frame count.
            {"grassFrameIndex", grassFrameIndex},
            // Extraction ticks on which placement was refused because a terrain's grass control
            // field was not sampleable: its first compose had not landed yet, or its control
            // texture was not uploaded and published yet. Monotonic: sample it, change the region,
            // sample again, and the delta is exactly how many ticks the edit blanked grass for.
            {"grassControlSuppressedTicks", extraction ? extraction->GrassControlSuppressedTicks() : 0},
            {"grassPlacement", std::move(grassPlacement)}
        };
    });

    // Streaming-corruption discriminator (E6): force ONE full-pool CBT VertexEval on the
    // next recorded update. On a corrupted parked scene, a heal proves the corruption is
    // stale cached bisector corners (the streaming re-eval bug) rather than texture
    // corruption. No params; no-op-safe when no CBT terrain is live.
    server.RegisterHandler("cbt_force_vertex_eval",
                           [](const EditorDebugServer::RequestContext& /*ctx*/) -> json
    {
        auto* rs = EngineCore::GetInstance().GetRenderServices();
        auto* cbt = rs ? rs->GetFeature<CBTTerrainECS::CBTRenderFeature>() : nullptr;
        if (!cbt)
            return Editor::RefuseRequest("no CBTRenderFeature (no active CBT terrain?)");
        cbt->RequestForceVertexEval();
        return json{{"ok", true},
                    {"forced", "gateVertexEval=0 on the next recorded CBT.Update"}};
    });

    // CBT watertightness audit: the whole tree read back (HeapIDs, the CURRENT neighbour
    // records, flags, occupancy, the corner cache, the index streams) and audited on the CPU
    // (CBTTreeAudit) — every live leaf decoded from its HeapID, the domain tiled exactly, every
    // interior edge shared by exactly two leaves, links reciprocal, corner UVs fresh, the draw
    // streams exactly the live and VISIBLE sets. The mechanical answer to "is there a hole",
    // independent of what the GPU cached. A one-shot WaitForIdle readback (~160 MiB at the 1M
    // pool) plus a count of three edges per leaf in flat hash maps: a diagnostic to query at a pose, never per frame.
    server.RegisterHandler("get_cbt_tree_audit",
                           [&app](const EditorDebugServer::RequestContext& /*ctx*/) -> json
    {
        auto* rs = EngineCore::GetInstance().GetRenderServices();
        auto* cbt = rs ? rs->GetFeature<CBTTerrainECS::CBTRenderFeature>() : nullptr;
        if (!cbt)
            return Editor::RefuseRequest("no CBTRenderFeature (no active CBT terrain?)");
        if (!cbt->IsInitialized())
            return Editor::RefuseRequest("CBT feature not yet initialized (no live update)");
        if (cbt->UsesNarrowHeap())
            return Editor::RefuseRequest("the audit reads the wide-heap layout; this device took the narrow arm");

        const CBTTerrain::CBTTreeSnapshot snapshot =
            CBTTerrain::ReadTreeSnapshot(cbt->GetInstance(), true);
        const CBTTerrain::CBTTreeAuditResult audit = CBTTerrain::AuditTree(snapshot);
        json sample = json::array();
        for (uint64_t heapId : audit.SampleBadHeapIds)
            sample.push_back(heapId);

        json heights = CornerHeights(snapshot);
        const SceneViewController* scene = app.m_Windows.empty() ? nullptr : app.m_Windows[0]->scene.get();
        return json{
            {"visibleByArea", VisibleLeavesByArea(scene, snapshot)},
            {"cullViews", CullViewStreams(*rs, *cbt, snapshot)},
            {"heights", std::move(heights)},
            {"domain", snapshot.DomainMode == CBTTerrain::kDomainSpherical ? "spherical" : "planar"},
            {"poolSize", snapshot.PoolSize},
            {"liveCount", audit.LiveCount},
            {"visibleCount", snapshot.VisibleCount},
            {"modifiedCount", snapshot.ModifiedCount},
            {"maxDepth", audit.MaxDepth},
            {"nonConformingEdges", audit.NonConformingEdges},
            {"overlappingLeaves", audit.OverlappingLeaves},
            {"incompleteRoots", audit.IncompleteRoots},
            {"malformedLeaves", audit.MalformedLeaves},
            {"nonReciprocalLinks", audit.NonReciprocalLinks},
            {"staleCornerUVs", audit.StaleCornerUVs},
            {"zombies", audit.Zombies},
            {"streamAllErrors", audit.StreamAllErrors},
            {"streamVisibleErrors", audit.StreamVisibleErrors},
            {"vertexEvalCounter", cbt->GetInstance().ReadVertexEvalCount()},
            {"watertight", audit.Watertight()},
            {"topologyAndCachesClean", audit.Clean()},
            // The logical tree's signature (sorted live HeapIDs): two captures of one pose agree
            // iff the tessellation is the same, whatever slots it landed in.
            {"treeSignature", CBTTerrain::TreeSignature(snapshot)},
            {"sampleBadHeapIds", std::move(sample)}};
    });

    // CBT tessellation-health report (round-8e confirmation tooling). Answers "is the triangulation
    // converged and correct, or is it saturated/deadlocked?" at any moment. The saturation-deadlock
    // fingerprint is liveCount == poolSize with splits refused and mergeServed 0: the topology is frozen, so
    // a static-camera edit / TargetPixelError change cannot re-tessellate until the camera moves. Does
    // a self-contained GPU readback (WaitForIdle) — a one-frame hitch when queried, never per-frame.
    server.RegisterHandler("get_terrain_stats",
                           [](const EditorDebugServer::RequestContext& ctx) -> json
    {
        // recordArrivals applies before the CBT check: a recording switched on before a terrain draws sees its
        // first arrivals.
        auto* heightService = TerrainECS::TerrainService::TryGet();
        const Editor::RecordArrivalsRequest recordArrivals =
            Editor::ReadRecordArrivals(ctx.params, heightService != nullptr);
        if (!recordArrivals.Refusal.empty())
            return Editor::RefuseRequest(recordArrivals.Refusal);
        if (recordArrivals.Record)
            heightService->GetTerrainPages().RecordPageWaits(*recordArrivals.Record);

        auto* rs = EngineCore::GetInstance().GetRenderServices();
        auto* cbt = rs ? rs->GetFeature<CBTTerrainECS::CBTRenderFeature>() : nullptr;
        if (!cbt)
            return json{{"active", false},
                        {"note", "no CBTRenderFeature — no active CBT terrain in this scene"},
                        {"heightBake", TiledTerrainReports(HeightBakeFields)},
                        {"atlasPatch", TiledTerrainReports(AtlasPatchFields)},
                        {"normalRemakes", TiledTerrainReports(NormalRemakeFields)},
                        {"flattenWalls", TiledTerrainReports(FlattenWallFields)}};

        const auto& domain = cbt->GetDomainConfig();
        const bool spherical = domain.DomainMode == CBTTerrain::kDomainSpherical;
        json out;
        // `active` reads the ECS component's handles, which are written BEFORE extraction decides
        // whether the terrain can render — so it is true for a terrain that draws nothing. Report
        // it alongside what the renderer was actually handed, and lead with the reconciliation, so
        // no reader mistakes "a terrain exists" for "a terrain is on screen".
        uint32_t liveTerrainCount = 0;
        if (auto* world = EngineCore::GetInstance().GetPrimaryWorld())
            liveTerrainCount = TerrainECS::CountLiveTerrains(*world);
        auto* terrainFeature = rs ? rs->GetFeature<TerrainECS::TerrainRenderFeature>() : nullptr;
        const uint32_t publishedCount =
            terrainFeature ? static_cast<uint32_t>(terrainFeature->GetActiveTerrains().size()) : 0u;
        const TerrainECS::TerrainPublicationState publication =
            TerrainECS::DiagnoseTerrainPublication(liveTerrainCount, publishedCount);
        out["render"] = {
            {"liveTerrainCount", liveTerrainCount},
            {"publishedTerrainCount", publishedCount},
            {"rendering", publication == TerrainECS::TerrainPublicationState::Published},
            {"diagnosis", TerrainECS::TerrainPublicationDescription(publication)}
        };
        out["heightBake"] = TiledTerrainReports(HeightBakeFields);
        out["atlasPatch"] = TiledTerrainReports(AtlasPatchFields);
        out["normalRemakes"] = TiledTerrainReports(NormalRemakeFields);
        out["flattenWalls"] = TiledTerrainReports(FlattenWallFields);
        if (terrainFeature)
        {
            const TerrainECS::TerrainRenderFeature::GpuSplatBakeCounts splat = terrainFeature->GetGpuSplatBakeCounts();
            out["gpuSplatBake"] = {{"tilesRecorded", splat.TilesRecorded}, {"tilesPending", splat.TilesPending}};
        }
        out["active"] = cbt->IsActive();
        out["initialized"] = cbt->IsInitialized();
        out.update(Editor::DescribeCBTDomain(*cbt));
        out["waterPlane"] = Editor::DescribeCBTWaterPlane(cbt->GetWaterPlane(), domain.DomainMode);
        // The authored target and the threshold the kernels applied at the view's render height.
        const json splitThreshold = Editor::DescribeTerrainSplitThreshold(
            cbt->GetTargetPixelError(), cbt->GetAppliedSplitThresholdPx(), cbt->GetAppliedRenderHeightPx());
        out["targetPixelError"] = splitThreshold["targetPixelError"];
        out["splitThresholdPx"] = splitThreshold["splitThresholdPx"];
        out["renderHeightPx"] = splitThreshold["renderHeightPx"];
        out["targetReferenceHeightPx"] = splitThreshold["targetReferenceHeightPx"];
        out["maxDepth"] = cbt->GetClassify().TargetDepth;
        // Which CBT kernel arm this device took, and the subdivision ceiling that arm's
        // representation can carry (maxDepth is derived under it). A device without 64-bit
        // shader integers lands on "narrow" by fallback, which is the attribution for a
        // terrain that refines less than its size would suggest.
        out["heapArm"] = cbt->UsesNarrowHeap() ? "narrow" : "wide";
        out["subdivCeiling"] = CBTTerrainECS::SubdivCapFor(
            spherical ? Components::TerrainDomain::Spherical : Components::TerrainDomain::Planar,
            cbt->UsesNarrowHeap());
        out["updateRecordCount"] = static_cast<uint64_t>(cbt->GetUpdateRecordCount());
        // Page samples no resident page answered: the newest read update, and the updates with any.
        out["unresolvedPageSamples"] = cbt->GetUnresolvedPageSamples();
        out["unresolvedPageUpdates"] = cbt->GetUnresolvedPageUpdates();

        // Each page stream's wanted pages per level and how many of them are resident: the height streams,
        // the planets, then the surface streams.
        if (heightService)
        {
            std::vector<TerrainECS::PageStreamCounts> streams;
            heightService->GetTerrainPages().StreamCounts(streams);
            json pageStreams = json::array();
            for (const TerrainECS::PageStreamCounts& stream : streams)
            {
                json levels = json::array();
                uint32 wanted = 0;
                uint32 resident = 0;
                for (std::size_t level = 0; level < stream.Levels.size(); ++level)
                {
                    wanted += stream.Levels[level].Wanted;
                    resident += stream.Levels[level].Resident;
                    levels.push_back({{"level", level},
                                      {"wanted", stream.Levels[level].Wanted},
                                      {"resident", stream.Levels[level].Resident}});
                }
                json entry = {{"label", stream.Label},
                              {"planet", stream.Planet},
                              {"surface", stream.Surface},
                              {"wanted", wanted},
                              {"resident", resident},
                              {"fitPasses", stream.FitPasses},
                              {"fullDetailPages", stream.FullDetailPages},
                              {"pagesProduced", stream.PagesProduced},
                              {"pagesWalked", stream.PagesWalked},
                              {"levels", std::move(levels)}};
                if (stream.Planet)
                    entry["table"] = Editor::DescribePlanetPageTable(stream);
                pageStreams.push_back(std::move(entry));
            }
            out["pageStreams"] = std::move(pageStreams);
            const PageStreaming::PageResidencyManager& residency = heightService->GetTerrainPages().Residency();
            json pagePools = json::array();
            for (const TerrainECS::TerrainPagePool& pool : TerrainECS::kTerrainPagePools)
                if (const PageStreaming::PageCache* cache = residency.FindFieldCache(pool.Field))
                    pagePools.push_back(Editor::DescribePagePool(
                        pool.Name, cache->Counts(), cache->Arrivals(), residency.OpenWaits(pool.Field),
                        residency.RecordsWaits(), residency.WaitsRecordedSince()));
            out["pagePools"] = std::move(pagePools);
            out["pageVisits"] = residency.PageVisitsThisFrame();
            out["pagedTables"] = PagedTableReports(rs ? rs->GetFeature<TerrainECS::TerrainPageFeature>() : nullptr);
        }

        if (!cbt->IsInitialized())
        {
            out["note"] = "CBT feature not yet initialized (no live update) — GPU stats unavailable";
            return out;
        }

        const CBTTerrain::CBTTessellationStats st = cbt->GetInstance().ReadTessellationStats();
        out["poolSize"] = st.PoolSize;
        out["liveCount"] = st.LiveCount;
        out["occupancy"] = st.PoolSize ? static_cast<double>(st.LiveCount) / st.PoolSize : 0.0;
        out["freeCount"] = st.FreeCount;
        out["splitDemand"] = st.SplitDemand;
        out["splitServed"] = st.SplitServed;
        // The slots that the refused splits needed. Above 0 in an update that served no split, the pool cannot
        // hold the view.
        out["refusedSplitNeed"] = st.RefusedSplitNeed;
        out.update(Editor::DescribeCBTMerges(st));
        out["overflowTotal"] = st.OverflowTotal;
        // Since-init count of GPU-written dispatch widths clamped to the pool bound. Non-zero
        // means a corrupted count (sum-tree root / work-queue counter) was produced and caught
        // before it could become an unbounded indirect dispatch — the first-load device-loss
        // discriminator: query this after any CBT-adjacent device loss.
        out["dispatchClampTotal"] = st.DispatchClampTotal;
        // Planar pool-pressure scale: the threshold multiplier the pool can afford (1.0 = at rest).
        out["pressureStep"] = st.PressureStep;
        out["pressureScale"] = std::exp2(static_cast<double>(st.PressureStep) /
                                         CBTTerrain::kPressureStepsPerOctave);
        // Planar off-frustum keep step: 0 keeps the whole off-frustum field at depth; higher steps
        // narrow the band of off-frustum geometry kept while the pool is under pressure.
        out["offFrustumKeepStep"] = st.OffFrustumKeepStep;
        // The stop's keep search: its phase, the lowest step it can still take, and the merge candidates
        // that prove early that a step does not fit.
        const bool keepStepRuns = cbt->RunsOffFrustumKeepStep();
        out["settlePhase"] = keepStepRuns ? json(KeepSettlePhase(st)) : json(nullptr);
        out["keepFloor"] = keepStepRuns && st.OffFrustumKeepFloor >= 0 ? json(st.OffFrustumKeepFloor) : json(nullptr);
        out["mergeCandidates"] = st.MergeCandidates;

        // Interpret the numbers so the answer is legible without knowing the internals.
        // CBTPoolHealth.h owns the classification and the reasoning behind it.
        const CBTTerrain::CBTPoolHealth health = CBTTerrain::DiagnoseCBTPool(st, publishedCount > 0);
        out["rootCount"] = st.RootCount;
        out["saturated"] = health.Saturated;
        out["nearCapacity"] = health.NearCapacity;
        out["mergeStalled"] = health.MergeStalled;
        out["splitsStarved"] = health.SplitsStarved;
        out["inert"] = health.Inert;
        out["diagnosis"] = std::string(CBTTerrain::CBTPoolStateDescription(health.State)) + " " +
                           splitThreshold["summary"].get<std::string>();
        if (ctx.params.value("census", false))
            out["census"] = PoolCensusReport(*cbt);
        return out;
    });

    // Sculpt stroke driver for BOTH terrain domains, through the EXACT interactive brush
    // path: TerrainBrushTool::ProbeSurfaceAt runs the same picks the viewport ray runs, and
    // TerrainBrushTool::ApplyStrokePhase is the same body OnPointerEvent executes once it
    // has a surface point. A planet routes to the sphere sculpt layer, a planar terrain to
    // the zone brush (auto-creating and growing a TerrainSculptZone exactly as a viewport
    // stroke does) — so an IPC stroke matches a viewport stroke in falloff, dirty-region
    // signal, retess trigger and undo granularity (one stroke = one undo entry) by
    // construction rather than by a parallel implementation.
    //
    // Params:
    //   pos  [x,y,z]      world position of the dab. Planar: the XZ column is probed down
    //                     onto the terrain (the Y you pass is ignored — the stroke lands on
    //                     the surface). Planet: the direction from the planet's center.
    //   dir  [x,y,z]      planet surface direction from its center — spherical terrains only.
    //   end_pos / end_dir optional stroke end; `count` dabs interpolate start -> end
    //                     (planar: lerp of positions, planet: slerp of directions)
    //   count             dabs to apply (default 1, max 256)
    //   radius            brush radius, world meters (optional; persists on the tool)
    //   mode              "raise" | "lower" | "paint" (paint on a planar terrain only; persists on the tool)
    //   strength          the strength of the mode: meters a second for raise and lower, an
    //                     opacity from 0 to 1 for paint (optional; persists on the tool)
    //   seconds           how long the stroke holds the brush down, spread evenly over its
    //                     dabs (default 1): a raise of strength S adds S * seconds at one spot
    //   hold              true = leave the stroke open (mouse still down: the planet's
    //                     transient preview stays live; no undo entry yet). Default false.
    //   release_only      true = no dabs, just release a held stroke (commit + one undo entry)
    //   probe_only        true = resolve `pos`/`dir` onto the surface and report the point
    //                     WITHOUT sculpting. The surface-height query automation otherwise
    //                     has no way to ask: it answers "where is the terrain here", which
    //                     is what a physics contact has to be compared against to tell a
    //                     live heightfield collider from a stale one.
    server.RegisterHandler("terrain_sculpt_dab",
                           [&app](const EditorDebugServer::RequestContext& ctx) -> json
    {
        constexpr int kMaxStrokeDabs = 256;
        using Phase = Editor::SceneTools::TerrainStrokePhase;

        if (app.m_Windows.empty() || !app.m_Windows[0]->scene)
            return Editor::RefuseRequest("No scene view controller");
        auto* brush = dynamic_cast<Editor::SceneTools::TerrainBrushTool*>(
            app.m_Windows[0]->scene->GetRegisteredTool(Editor::kTerrainBrushToolId));
        if (!brush)
            return Editor::RefuseRequest("No terrain brush tool");
        auto* svc = TerrainECS::TerrainService::TryGet();
        if (!svc)
            return Editor::RefuseRequest("No terrain service");

        Components::Terrain active{};
        auto* world = EngineCore::GetInstance().GetPrimaryWorld();
        const bool haveActive = world && CBTTerrainECS::FindActiveTerrain(*world, active);
        if (!haveActive)
            return Editor::RefuseRequest("No active terrain in the scene — create one first "
                                         "(execute_command create_terrain / create_planet_5km)");
        const bool spherical = active.Domain == Components::TerrainDomain::Spherical;
        // A planet's stroke targets are taken from its center, the planet entity's exact world position.
        std::optional<Mathematics::WorldPosition> planetCenter;
        if (spherical)
        {
            const auto* planetTransform =
                world->GetComponent<Components::WorldTransform>(CBTTerrainECS::FindActiveTerrainEntity(*world));
            planetCenter = planetTransform ? planetTransform->GetPosition() : Mathematics::WorldPosition{};
        }

        // Optional brush parameter overrides (same persistence semantics as set_terrain_brush). The
        // mode comes before the strength: the strength is the strength of the mode.
        Editor::SceneTools::TerrainBrushSettings& settings = brush->GetSettings();
        if (ctx.params.contains("radius"))
            settings.SetRadius(ctx.params["radius"].get<float>());
        if (ctx.params.contains("mode"))
        {
            using Mode = Editor::SceneTools::TerrainBrushMode;
            const std::string modeName = ctx.params["mode"].get<std::string>();
            if (modeName == "raise")      settings.SetMode(Mode::Raise);
            else if (modeName == "lower") settings.SetMode(Mode::Lower);
            else if (modeName == "paint" && !spherical) settings.SetMode(Mode::Paint);
            else if (modeName == "paint") return Editor::RefuseRequest("paint is not supported on a planet "
                                                                "(planet sculpt v1 is raise|lower)");
            else return Editor::RefuseRequest("mode must be raise|lower, or paint on a planar terrain");
        }
        if (ctx.params.contains("strength"))
            settings.SetStrength(ctx.params["strength"].get<float>());
        if (spherical && settings.GetMode() == Editor::SceneTools::TerrainBrushMode::Paint)
            return Editor::RefuseRequest("brush mode is 'paint' — planet sculpt supports raise|lower only; "
                                         "pass mode:\"raise\" or mode:\"lower\"");

        const bool releaseOnly = ctx.params.value("release_only", false);
        const bool probeOnly = ctx.params.value("probe_only", false);

        std::string err;
        Mathematics::WorldPosition startTarget{};
        if (probeOnly)
        {
            if (!Editor::ResolveStrokeTarget(ctx.params, "pos", "dir", planetCenter, startTarget, err))
                return Editor::RefuseRequest(err.empty() ? "probe_only needs 'pos' (or 'dir' on a planet)"
                                                         : err);
            Mathematics::WorldPosition hit{};
            Mathematics::Vector3 normal{};
            if (!brush->ProbeSurfaceAt(startTarget, hit, normal))
                return Editor::RefuseRequest("No terrain surface at the requested target",
                                             json{{"target", {startTarget.X, startTarget.Y, startTarget.Z}}});
            return json{{"ok", true},
                        {"domain", spherical ? "spherical" : "planar"},
                        {"probeOnly", true},
                        {"point", {hit.X, hit.Y, hit.Z}},
                        {"normal", {normal.x, normal.y, normal.z}}};
        }
        if (!releaseOnly &&
            !Editor::ResolveStrokeTarget(ctx.params, "pos", "dir", planetCenter, startTarget, err))
            return Editor::RefuseRequest(err.empty()
                                             ? (spherical ? "Provide 'pos' or 'dir' as a [x,y,z] array"
                                                          : "Provide 'pos' as a [x,y,z] world position")
                                             : err);

        Mathematics::WorldPosition endTarget = startTarget;
        const bool hasEnd =
            Editor::ResolveStrokeTarget(ctx.params, "end_pos", "end_dir", planetCenter, endTarget, err);
        if (!hasEnd && !err.empty())
            return Editor::RefuseRequest(err);

        const int count = ctx.params.value("count", 1);
        if (count < 1 || count > kMaxStrokeDabs)
            return Editor::RefuseRequest("count must be 1..256");
        constexpr float kDefaultStrokeSeconds = 1.0f;
        const float strokeSeconds = ctx.params.value("seconds", kDefaultStrokeSeconds);
        if (!(strokeSeconds >= 0.0f))
            return Editor::RefuseRequest("seconds must be 0 or more");
        const float dabSeconds = strokeSeconds / static_cast<float>(count);

        const ECS::EntityHandle planet = CBTTerrainECS::FindActiveTerrainEntity(*world);
        // A refused sculpt takes no dab, and the reply states the refusal.
        const std::string refusal =
            spherical && !releaseOnly ? Editor::DescribePlanetDabRefusal(*svc, planet, active) : std::string{};
        if (!refusal.empty())
        {
            if (brush->IsStroking())
                brush->ApplyStrokePhase(Phase::End, Mathematics::WorldPosition{}, 0.0f);
            return Editor::RefuseRequest(refusal, json{{"dabsApplied", 0}});
        }
        const auto planetLayerVersion = [svc, planet]() -> uint64 {
            const TerrainECS::TerrainService::PlanetPageOverlay* overlay = svc->FindPlanetPageOverlay(planet);
            return overlay ? overlay->Version : 0u;
        };
        const auto planetApronWork = [svc, planet]() -> PageStreaming::HeightPageLayerApronWork {
            const TerrainECS::TerrainService::PlanetPageOverlay* overlay = svc->FindPlanetPageOverlay(planet);
            return overlay && overlay->Layer ? overlay->Layer->ApronWork() : PageStreaming::HeightPageLayerApronWork{};
        };
        const uint64 sculptVersionBefore = planetLayerVersion();
        const PageStreaming::HeightPageLayerApronWork apronWorkBefore = planetApronWork();
        const GUID zonePayloadBefore = brush->GetActivePayload();
        uint64 zoneVersionBefore = 0;
        double zoneMagnitudeBefore = 0.0;
        if (const auto* p = svc->GetZonePayload(zonePayloadBefore))
        {
            zoneVersionBefore = p->DataVersion;
            zoneMagnitudeBefore = ZoneWrittenMagnitude(*p);
        }

        // One IPC call = one stroke = one undo entry (the same boundary a viewport
        // mouse-down -> mouse-up drives). `hold: true` leaves the stroke OPEN after the dabs
        // (mouse still down); the next call continues the SAME stroke, and a default
        // (non-hold) call or `release_only: true` releases it — everything since the first
        // held call commits + records as ONE undo entry, the viewport-faithful boundary.
        const bool hold = ctx.params.value("hold", false);
        int applied = 0;
        json dabs = json::array();
        if (!releaseOnly)
        {
            for (int i = 0; i < count; ++i)
            {
                const double t = count > 1 ? static_cast<double>(i) / static_cast<double>(count - 1) : 0.0;
                const Mathematics::WorldPosition target =
                    Editor::StrokeDabTarget(startTarget, endTarget, hasEnd, planetCenter, t);

                Mathematics::WorldPosition hit{};
                Mathematics::Vector3 normal{};
                if (!brush->ProbeSurfaceAt(target, hit, normal))
                {
                    // Close whatever this call opened so an aborted stroke cannot leak an
                    // armed capture into the next one.
                    brush->ApplyStrokePhase(Phase::End, hit, 0.0f);
                    return Editor::RefuseRequest(spherical
                                           ? "No planet surface at the requested position: the planet has no "
                                             "positive radius, or it is locked in the Hierarchy (unlock it to "
                                             "paint it)"
                                           : "No terrain surface under the requested position: no terrain covers "
                                             "this XZ column, or the terrain there is locked in the Hierarchy "
                                             "(unlock it to paint it)",
                                                 json{{"target", {target.X, target.Y, target.Z}},
                                                      {"dabIndex", i},
                                                      {"dabsApplied", applied}});
                }

                const Phase phase = brush->IsStroking() ? Phase::Continue : Phase::Begin;
                if (!brush->ApplyStrokePhase(phase, hit, dabSeconds))
                {
                    brush->ApplyStrokePhase(Phase::End, hit, 0.0f);
                    return Editor::RefuseRequest("Brush stroke did not start — the terrain service could "
                                                 "not provide a zone payload for this position, the data "
                                                 "file of the modifier there does not read (the log names "
                                                 "it), or a new modifier was picked on the terrain of a "
                                                 "subscene, which a save of the open scene does not keep",
                                                 json{{"target", {hit.X, hit.Y, hit.Z}},
                                                      {"dabIndex", i},
                                                      {"dabsApplied", applied}});
                }
                dabs.push_back({hit.X, hit.Y, hit.Z});
                ++applied;
            }
        }
        const bool undoRecorded = hold ? false : brush->ApplyStrokePhase(Phase::End, Mathematics::WorldPosition{}, 0.0f);

        json out;
        out["ok"] = true;
        out["domain"] = spherical ? "spherical" : "planar";
        out["dabsApplied"] = applied;
        out["dabPoints"] = std::move(dabs);
        out["brush"] = {
            {"mode", settings.GetMode() == Editor::SceneTools::TerrainBrushMode::Lower  ? "lower"
                     : settings.GetMode() == Editor::SceneTools::TerrainBrushMode::Paint ? "paint"
                                                                                       : "raise"},
            {"radius", settings.GetRadius()},
            {"strength", settings.GetStrength()}
        };
        if (spherical)
        {
            // The effect-side proof: the planet layer's version moves when a dab writes it.
            const float angularRadius =
                active.PlanetRadius > 0.0f ? settings.GetRadius() / active.PlanetRadius : 0.0f;
            out["planet"] = {{"radius", active.PlanetRadius}, {"angularRadius", angularRadius}};
            out["sculptVersion"] = {{"before", sculptVersionBefore}, {"after", planetLayerVersion()}};
            // The apron refreshes this call's dabs made in the sculpt layer, and the page searches they made.
            const PageStreaming::HeightPageLayerApronWork apronWork = planetApronWork();
            out["apronWork"] = {{"pages", apronWork.Pages - apronWorkBefore.Pages},
                                {"lookups", apronWork.Lookups - apronWorkBefore.Lookups}};
        }
        else
        {
            out["zone"] = PlanarZoneReport(*brush, *svc, zonePayloadBefore, zoneVersionBefore,
                                           zoneMagnitudeBefore);
        }
        out["strokeOpen"] = brush->IsStroking();
        out["undo"] = {
            {"recorded", undoRecorded},
            {"entry", undoRecorded ? (spherical ? "Planet Sculpt Stroke" : "Terrain Brush Stroke") : ""},
            {"granularity", hold ? "stroke held open (hold:true) — a later non-hold or "
                                   "release_only call records the whole held stroke as one entry"
                                 : "one entry per stroke (held calls fold into the releasing call)"}
        };
        return out;
    });
}

} // namespace GameEngine
