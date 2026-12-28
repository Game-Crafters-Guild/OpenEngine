#include "ExtrudeBuild.h"

#include "../RoadVerge.h"
#include "../TerrainColumns.h"
#include "Mathematics/Vector3.h"
#include "Spline/SplineUtility.h"
#include "SplineGeometry/SplineEndTaper.h"
#include "SplineGeometry/SplineStripBuilder.h"
#include "SplineLayout/CenterlineSampling.h"
#include "SplineLayout/PieceEntity.h"
#include "SplineRecipes/GeneratedSplineMesh.h"
#include "SplineRecipes/SplineChunkSlots.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <span>
#include <string>
#include <string_view>

namespace GameEngine::SplineRecipes
{
namespace
{

using Mathematics::Vector3;
namespace SG = GameEngine::SplineGeometry;

// Chunk length in world meters. It sets the culling granularity of a long run. Two chunks of a run share their boundary
// station, so their meshes meet on identical rings with no crack between them.
constexpr float32 kChunkLengthMetres = 50.0f;

// Ceiling on chunks per run, so a hostile spline cannot mint meshes without
// bound. At the chunk length above this is a 10 km run.
constexpr uint32 kMaxChunks = 200;

constexpr float32 kNoGround = std::numeric_limits<float32>::quiet_NaN();

const Vector3 kUp(0.0f, 1.0f, 0.0f);

std::atomic<void (*)()> s_StepHookForTests{nullptr};

void CallStepHookForTests()
{
    if (void (*hook)() = s_StepHookForTests.load(std::memory_order_relaxed))
        hook();
}

// The samples of `build` on their ground, with the recipe's offset and the road's lift.
std::vector<SplineLayout::CenterSample> DrapedCenterline(const ExtrudeBuild& build)
{
    std::vector<SplineLayout::CenterSample> center = build.Center;
    for (size_t i = 0; i < build.GroundHeights.size(); ++i)
    {
        center[i].SurfaceValid = !std::isnan(build.GroundHeights[i]);
        if (center[i].SurfaceValid)
            center[i].Pos.y = build.GroundHeights[i];
    }
    SplineLayout::HoldSurfaceAcrossGaps(center);
    const float32 lift = build.Recipe.VerticalOffset + (build.LiftsOffTheGround ? kGroundSurfaceLiftMeters : 0.0f);
    for (SplineLayout::CenterSample& sample : center)
        sample.Pos.y += lift;
    return center;
}

// The stations of `center` (DrapedCenterline). `frameStations` asks for those in the build frame
// (SweepStationStream::Frame).
SweepStationStream ExtrudeStations(const ExtrudeBuild& build, std::span<const SplineLayout::CenterSample> center,
                                   bool frameStations)
{
    return BuildSweepStations(build.Spline, build.Samples, center, SplineLayout::InvertPlacerWorld(build.FrameMatrix),
                              BuildExtrudeProfile(build.Recipe).NominalHalfWidth,
                              MapWidthScale(build.Recipe.WidthScale), frameStations, SweepShapeForExtrude());
}

// How the strip of `build` maps its profile's U and V.
SG::SplineStripParams StripParams(const ExtrudeBuild& build, std::span<const float32> worldDistance)
{
    const Components::SplineExtrude& recipe = build.Recipe;
    SG::SplineStripParams params;
    params.WidthScale = MapWidthScale(recipe.WidthScale);
    params.TilesPerMetreU = recipe.TilesPerMetreU;
    // V is measured on the local cross-section. The placer's largest axis scale keeps it in world meters, as U is;
    // under a non-uniform scale it tiles too often on the edges that run along the smaller axes.
    params.TilesPerMetreV = recipe.TilesPerMetreV * SplineLayout::LargestAxisScale(build.FrameMatrix);
    // One U origin for the whole run gives the ring that two chunks share the same U from both sides.
    params.UOriginMetres = worldDistance.front();
    // The whole-tile snap of a closed loop is one for the full run: the builder's own snap (SnapUForClosedLoop) rounds
    // against the span of one chunk, which leaves a partial tile at the loop's seam.
    if (build.Spline.IsEffectivelyClosed() && std::isfinite(params.TilesPerMetreU) && params.TilesPerMetreU > 0.0f)
    {
        const float32 runLength = worldDistance.back() - worldDistance.front();
        if (runLength > 0.0f)
            params.TilesPerMetreU = std::max(1.0f, std::round(runLength * params.TilesPerMetreU)) / runLength;
    }
    return params;
}

// `stations` less the arc length that the trims of `build` skip, with their samples of `center` in ExtrudeBuild::Swept.
// With no trim the whole run is one, and it has no RunEdges.
TrimmedSweepStations KeepStations(ExtrudeBuild& build, std::vector<SplineLayout::CenterSample> center,
                                  std::vector<SG::SplineStripStation> stations,
                                  const Mathematics::Matrix4x4& invPlacerFrame)
{
    if (build.Trims.empty())
    {
        TrimmedSweepStations whole;
        whole.Runs.emplace_back(0u, static_cast<uint32>(stations.size()) - 1u);
        whole.Stations = std::move(stations);
        build.Swept = std::move(center);
        return whole;
    }
    const float32 arcScale = Spline::ArcLengthScale(build.FrameMatrix);
    std::vector<float32> roadDistance;
    roadDistance.reserve(stations.size());
    for (const float32 local : build.Samples.LocalDistance)
        roadDistance.push_back(local * arcScale);
    const float32 loopMeters = build.Spline.IsEffectivelyClosed() ? build.Spline.TotalArcLength * arcScale : 0.0f;
    TrimmedSweepStations kept =
        TrimSweepStations(stations, roadDistance, loopMeters, build.Trims, build.Anchor, invPlacerFrame);
    build.Swept.clear();
    build.Swept.reserve(kept.Source.size());
    for (const uint32 source : kept.Source)
        build.Swept.push_back(center[source]);
    return kept;
}

// One end of the verge of a chunk. `runEnd`: the chunk ends where its run ends, on `edge` (null: no paved region). The
// end of a run gets a cap, but not on an Open edge that the paving's curb reaches, nor at the seam of a closed road.
RoadVergeEnd VergeEnd(bool runEnd, bool closedRoad, const TrimmedRunEdge* edge)
{
    if (!runEnd)
        return {};
    return {edge && edge->Open ? !edge->Curbed : !closedRoad, edge};
}

template <typename GeneratedMesh>
Mesh ChunkMesh(const GeneratedMesh& generated, const ExtrudeBuild& build, std::string_view part, size_t chunk)
{
    if (!generated.IsValid())
        return {};
    return ToEngineMesh(generated, std::format("SplineExtrude_{}{}_{}", build.Entity.ToString(), part, chunk));
}

} // namespace

void SetExtrudeStepHookForTests(void (*hook)())
{
    s_StepHookForTests.store(hook, std::memory_order_relaxed);
}

SG::SplineProfile BuildExtrudeProfile(const Components::SplineExtrude& recipe)
{
    SG::SplineProfileParams params;
    switch (recipe.Profile)
    {
    case Components::SplineExtrudeProfile::Crown:
        params.Shape = SG::SplineProfileShape::Crown;
        break;
    case Components::SplineExtrudeProfile::Bevel:
        params.Shape = SG::SplineProfileShape::Bevel;
        break;
    }
    params.Width = recipe.Width;
    params.EdgeDrop = recipe.EdgeDrop;
    params.EdgeInset = recipe.EdgeInset;
    params.CrownRise = recipe.CrownRise;
    params.ShoulderWidth = recipe.ShoulderWidth;
    params.ShoulderDrop = recipe.ShoulderDrop;
    return SG::BuildProfile(params);
}

SG::SplineProfileScale MapWidthScale(Components::SplineExtrudeWidthScale mode)
{
    switch (mode)
    {
    case Components::SplineExtrudeWidthScale::Uniform:
        return SG::SplineProfileScale::Uniform;
    case Components::SplineExtrudeWidthScale::None:
        return SG::SplineProfileScale::None;
    case Components::SplineExtrudeWidthScale::LateralOnly:
        break;
    }
    return SG::SplineProfileScale::LateralOnly;
}

void SampleExtrudeCenterline(ExtrudeBuild& build)
{
    CallStepHookForTests();
    if (!build.Spline.IsValid() || build.Spline.TotalArcLength <= 0.0f || !BuildExtrudeProfile(build.Recipe).IsValid())
        return;
    const Mathematics::Matrix4x4& frame = build.FrameMatrix;
    const float32 worldArcLength = SplineLayout::WorldCenterlineLength(build.Spline.TotalArcLength, frame);
    // SweepShapeForExtrude inserts no sample: the ground is read under each one.
    build.Samples = SampleSweepCenterline(build.Spline, SplineLayout::CenterlineSampleCount(worldArcLength), frame,
                                          SweepShapeForExtrude());
    const Vector3 frameOrigin = frame.TransformPoint(Vector3(0.0f, 0.0f, 0.0f));
    build.Center.reserve(build.Samples.Frames.size());
    for (const Spline::SplineFrame& sampled : build.Samples.Frames)
    {
        SplineLayout::CenterSample& sample = build.Center.emplace_back();
        sample.Pos = frame.TransformPoint(sampled.Position);
        sample.Normal = kUp;
        if (build.Recipe.LateralOffset == 0.0f)
            continue;
        const Vector3 tangent = SplineLayout::NormalizedOrFallback(frame.TransformPoint(sampled.Forward) - frameOrigin,
                                                                   Vector3(0.0f, 0.0f, 1.0f));
        const Vector3 travel = SplineLayout::NormalizedOrFallback(Vector3(tangent.x, 0.0f, tangent.z),
                                                                  Vector3(0.0f, 0.0f, 1.0f));
        // Cross(up, travel) is the right of travel, as in the placement recipes.
        const Vector3 right = SplineLayout::NormalizedOrFallback(Vector3::Cross(kUp, travel), Vector3(1.0f, 0.0f, 0.0f));
        sample.Pos = sample.Pos + right * build.Recipe.LateralOffset;
    }
}

void ReadExtrudeGround(ECS::World& world, ExtrudeBuild& build)
{
    build.Misses = {};
    build.GroundHeights.clear();
    if (build.Recipe.ConformMode == Components::SplinePlacementConform::None)
        return;
    build.GroundHeights.reserve(build.Center.size());
    const Components::SplineConformTarget target = build.Recipe.ConformTarget;
    TerrainColumns terrains;
    if (target == Components::SplineConformTarget::TerrainOnly && terrains.Collect(world))
    {
        for (const SplineLayout::CenterSample& sample : build.Center)
            build.GroundHeights.push_back(
                terrains.HeightUnder(build.Anchor, sample.Pos, build.Misses).value_or(kNoGround));
        return;
    }
    for (const SplineLayout::CenterSample& sample : build.Center)
    {
        Vector3 hit;
        const bool found = ConformRayDown(world, build.Anchor, sample.Pos, hit, nullptr, &build.Misses, target);
        build.GroundHeights.push_back(found ? hit.y : kNoGround);
    }
}

void SweepExtrudeMeshes(ExtrudeBuild& build)
{
    CallStepHookForTests();
    build.ChunkRanges.clear();
    build.Strips.clear();
    build.Verges.clear();
    if (build.Center.size() < 2u)
        return;
    const Components::SplineExtrude& recipe = build.Recipe;
    const bool closedRoad = build.Spline.IsEffectivelyClosed();
    std::vector<SplineLayout::CenterSample> center = DrapedCenterline(build);
    SweepStationStream stream = ExtrudeStations(build, center, /*frameStations*/ false);

    // The taper runs after the width mode has set the half-widths. TaperMetres is measured on the stations' world
    // distances; the drop moves a local position, so it is the profile's own EdgeDrop.
    SG::SplineEndTaperParams taper;
    taper.TaperMetres = std::max(0.0f, recipe.EndTaperMetres);
    taper.HeightDrop = std::max(0.0f, recipe.EdgeDrop);
    taper.ClosedLoop = closedRoad;
    SG::ApplyEndTaper(stream.Local, taper);

    const SG::SplineProfile profile = BuildExtrudeProfile(recipe);
    const SG::SplineStripParams params = StripParams(build, stream.WorldDistance);
    const TrimmedSweepStations kept = KeepStations(build, std::move(center), std::move(stream.Local),
                                                   SplineLayout::InvertPlacerWorld(build.FrameMatrix));
    const std::span<const SG::SplineStripStation> stations = kept.Stations;
    const bool buildsVerge = Components::BuildsVerge(recipe);
    // A chunk never crosses a paved region. A chunk end inside a run is welded to the next chunk.
    std::vector<float32> runDistance;
    for (size_t run = 0; run < kept.Runs.size(); ++run)
    {
        const auto [runFirst, runLast] = kept.Runs[run];
        const auto* edges = kept.RunEdges.empty() ? nullptr : &kept.RunEdges[run];
        runDistance.clear();
        for (uint32 i = runFirst; i <= runLast; ++i)
            runDistance.push_back(stations[i].Distance);
        for (const auto& [low, high] : CarveChunkRanges(runDistance, kChunkLengthMetres, kMaxChunks))
        {
            if (build.Abandoned.load(std::memory_order_relaxed))
                return;
            const uint32 first = runFirst + low;
            const uint32 last = runFirst + high;
            const std::span<const SG::SplineStripStation> chunk = stations.subspan(first, last - first + 1u);
            build.ChunkRanges.emplace_back(first, last);
            build.Strips.push_back(ChunkMesh(SG::BuildSplineStrip(profile, chunk, params), build, "", build.Strips.size()));
            if (!buildsVerge)
                continue;
            const RoadVergeEnd start = VergeEnd(first == runFirst, closedRoad, edges ? &edges->first : nullptr);
            const RoadVergeEnd end = VergeEnd(last == runLast, closedRoad, edges ? &edges->second : nullptr);
            build.Verges.push_back(ChunkMesh(BuildRoadVerge(recipe, chunk, start, end, params.UOriginMetres), build,
                                             "_Verge", build.Verges.size()));
        }
    }
}

void FillExtrudeBanks(ECS::World& world, const TerrainECS::TerrainModifierSystem* modifierSystem, ExtrudeBuild& build)
{
    build.Strips.clear();
    if (build.Center.size() < 2u)
        return;
    const SweepStationStream stream = ExtrudeStations(build, DrapedCenterline(build), /*frameStations*/ true);
    build.Fill = BuildWaterFillRun(world, build.Anchor, stream.Frame, build.Recipe, build.FrameMatrix, modifierSystem);
    for (const SG::SplineFillMesh& chunk : build.Fill->Chunks)
        build.Strips.push_back(ChunkMesh(chunk, build, "", build.Strips.size()));
}

} // namespace GameEngine::SplineRecipes
