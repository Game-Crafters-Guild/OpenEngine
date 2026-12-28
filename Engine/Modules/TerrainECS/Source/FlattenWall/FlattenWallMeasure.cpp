// TerrainModifierSystem's flatten walls (FlattenWall.h): for each flatten volume, the worst wall that it makes on
// the ground that the volumes ahead of it leave, and the lookup of a volume's worst wall. Read at edit time from the
// composed ground at stations along the volume's edge; nothing of a frame or of a bake reads or waits for it.

#include "TerrainECS/TerrainModifierSystem.h"

#include "Components/Name.h"
#include "Components/Terrain/Terrain.h"
#include "Core/CpuProfiler.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/YawRotation.h"
#include "ModifierStack/TerrainModifierFootprint.h"
#include "Spline/SplineEvaluator.h"
#include "Terrain/Heightfield.h"
#include "Types/FunctionRef.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cmath>
#include <format>
#include <initializer_list>
#include <limits>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::TerrainECS
{
namespace
{

using Mathematics::Vector2;

// The count of flatten-wall measures stored in this process (FlattenWallRevision). One count for every terrain, so a
// set made again cannot bring it back to a value that a reader read.
std::atomic<uint64> g_FlattenWallRevision{0};

// True when `wall` needs a wider Falloff than `other`, or the same Falloff and a steeper slope. On uneven ground the
// steepest place is not always the one that needs the widest Falloff, and the fix must cover every place.
bool IsWorseFlattenWall(const FlattenWall& wall, const FlattenWall& other)
{
    if (wall.FalloffNeededMeters != other.FalloffNeededMeters)
        return wall.FalloffNeededMeters > other.FalloffNeededMeters;
    return wall.SlopeDegrees > other.SlopeDegrees;
}

// A spline's edge takes a station at most this far apart on each side, at every length: a wall under 16 m of a
// corridor is found. The count grows with the length (1 + length / 16 a side).
constexpr float32 kSplineStationSpacingMeters = 16.0f;
// Stations around a circle, and along each side of a rectangle.
constexpr uint32 kCircleStations = 16;
constexpr uint32 kRectangleStationsPerSide = 4;
// The steepest point of the edge ramp (a cubic smoothstep) has 1.5 times the ramp's mean slope.
constexpr float32 kRampPeakSlopeFactor = 1.5f;
// A volume with a wall reads its edge again at most this many times to find and narrow the Falloff that removes the
// wall, and at most 4 more times to climb above the authored Falloff (kClimbMeters): a measure of a volume with a wall
// costs at most 17 readings of its edge, and one with no wall costs 1.
constexpr uint32 kMaxFalloffTrials = 12;
// The widest step of the climb above the authored Falloff (SolveFalloff): 1, 2, 4 and 8 m.
constexpr float32 kClimbMeters = 8.0f;

// The Falloff that the notice names, and whether it removes the wall (FlattenWall::FalloffClears).
struct FalloffSolve
{
    float32 Falloff = 0.0f;
    bool Clears = false;
};

// One point on a volume's edge in the bake frame: the direction out of the volume there, and how far back inside the
// shape still is (to the spline's center line, the circle's center, the rectangle's middle).
struct EdgeStation
{
    Vector2 Edge;
    Vector2 Out;
    float32 Depth = 0.0f;
};

void AddSplineStations(const Spline::SplineData& spline, std::vector<EdgeStation>& stations)
{
    if (!spline.IsValid() || !std::isfinite(spline.TotalArcLength))
        return;
    const float64 intervals = std::ceil(static_cast<float64>(spline.TotalArcLength) / kSplineStationSpacingMeters);
    const uint32 count = static_cast<uint32>(
        std::clamp(intervals + 1.0, 2.0, static_cast<float64>(std::numeric_limits<uint32>::max())));
    std::vector<Spline::SplineFrame> frames;
    Spline::SampleUniform(spline, count, frames);
    for (const Spline::SplineFrame& frame : frames)
    {
        const Vector2 forward(frame.Forward.x, frame.Forward.z);
        if (!(forward.Length() > 0.0f))
            continue;
        // The footprint is the XZ band around the curve, `Radius` wide on each side (SignedDistanceToSplineBandXZ).
        const Vector2 side = Vector2(forward.y, -forward.x).Normalize();
        const Vector2 center(frame.Position.x, frame.Position.z);
        for (const float32 sign : {1.0f, -1.0f})
            stations.push_back({center + side * (sign * frame.Radius), side * sign, frame.Radius});
    }
}

void AddCircleStations(const ResolvedModifier& mod, std::vector<EdgeStation>& stations)
{
    const Vector2 center(mod.Position.x, mod.Position.z);
    for (uint32 station = 0; station < kCircleStations; ++station)
    {
        const float32 angle = 2.0f * std::numbers::pi_v<float32> * static_cast<float32>(station) / kCircleStations;
        const Vector2 out(std::cos(angle), std::sin(angle));
        stations.push_back({center + out * mod.Radius, out, mod.Radius});
    }
}

// One side of a rectangle in the entity's frame: its outward axis, its half extent along that axis and the other.
struct RectangleSide
{
    Vector2 Out;
    float32 Half = 0.0f;
    float32 Across = 0.0f;
};

void AddRectangleStations(const ResolvedModifier& mod, std::vector<EdgeStation>& stations)
{
    const Mathematics::YawRotation turn = Mathematics::YawRotation::FromRadians(mod.YawRadians);
    const Vector2 center(mod.Position.x, mod.Position.z);
    const RectangleSide sides[] = {{{1.0f, 0.0f}, mod.RectHalfX, mod.RectHalfZ},
                                   {{-1.0f, 0.0f}, mod.RectHalfX, mod.RectHalfZ},
                                   {{0.0f, 1.0f}, mod.RectHalfZ, mod.RectHalfX},
                                   {{0.0f, -1.0f}, mod.RectHalfZ, mod.RectHalfX}};
    for (const RectangleSide& rectSide : sides)
    {
        const Vector2 along(-rectSide.Out.y, rectSide.Out.x);
        for (uint32 part = 0; part < kRectangleStationsPerSide; ++part)
        {
            // The middles of equal parts of the side, in -1..1 across it, so no station sits on a corner.
            const float32 across = (static_cast<float32>(part) + 0.5f) / kRectangleStationsPerSide * 2.0f - 1.0f;
            const Vector2 local = rectSide.Out * rectSide.Half + along * (across * rectSide.Across);
            stations.push_back({center + turn.ToWorld(local.x, local.y),
                                turn.ToWorld(rectSide.Out.x, rectSide.Out.y), rectSide.Half});
        }
    }
}

// The stations of a volume with an edge; none for a global volume or a spline that did not resolve.
std::vector<EdgeStation> EdgeStationsOf(const ResolvedModifier& mod)
{
    std::vector<EdgeStation> stations;
    if (mod.GlobalScope)
        return stations;
    switch (mod.Shape)
    {
    case Components::TerrainModifierShape::Spline:
        if (mod.ResolvedSpline)
            AddSplineStations(*mod.ResolvedSpline, stations);
        break;
    case Components::TerrainModifierShape::Circle: AddCircleStations(mod, stations); break;
    case Components::TerrainModifierShape::Rectangle: AddRectangleStations(mod, stations); break;
    }
    return stations;
}

const ResolvedEffect* FindFlatten(const ResolvedModifier& mod)
{
    if (mod.ModType != ResolvedModifier::Type::Volume)
        return nullptr;
    for (const ResolvedEffect& fx : mod.Effects)
        if (fx.EffectKind == ResolvedEffect::Kind::Flatten)
            return &fx;
    return nullptr;
}

// The places of one station that the wall reads: just inside the full-strength part of the shape, then across the
// middle of the edge ramp, one sample apart.
constexpr std::size_t kInsidePoint = 0;
constexpr std::size_t kRampLowPoint = 1;
constexpr std::size_t kRampHighPoint = 2;
constexpr std::size_t kProbePointCount = 3;

// The places of one station, and the world Y of the ground there before and after the volume.
struct StationProbe
{
    std::array<Vector2, kProbePointCount> Points;
    std::array<float32, kProbePointCount> Before{};
    std::array<float32, kProbePointCount> After{};
};

StationProbe PlaceProbe(const EdgeStation& station, const ResolvedModifier& mod, float32 spacing)
{
    // The ramp runs from FalloffInward inside the edge (full strength) to Falloff outside it (none).
    const Vector2 middle = station.Edge + station.Out * (0.5f * (mod.Falloff - mod.FalloffInward));
    StationProbe probe;
    probe.Points[kInsidePoint] = station.Edge - station.Out * std::min(mod.FalloffInward + spacing, station.Depth);
    probe.Points[kRampLowPoint] = middle - station.Out * (0.5f * spacing);
    probe.Points[kRampHighPoint] = middle + station.Out * (0.5f * spacing);
    return probe;
}

bool OnTerrain(const TiledTerrainPlacement& placement, std::span<const Vector2> points)
{
    const TiledTerrainConfig& config = placement.Config;
    const float32 maxX = placement.WorldOriginX + static_cast<float32>(config.TilesPerAxisX) * config.TileWorldSize;
    const float32 maxZ = placement.WorldOriginZ + static_cast<float32>(config.TilesPerAxisZ) * config.TileWorldSize;
    return std::all_of(points.begin(), points.end(), [&placement, maxX, maxZ](const Vector2& point) {
        return point.x >= placement.WorldOriginX && point.x <= maxX && point.y >= placement.WorldOriginZ &&
               point.y <= maxZ;
    });
}

// The wall that one probe shows, or none when it is not too steep or the volume did not make it: the ramp's slope
// after the volume and the slope of the change that the volume makes there must both pass the limit. A Set flatten
// on a steep hillside makes a steep change and a flat result; a base cliff gets a steep result and no change.
std::optional<FlattenWall> WallAtProbe(const StationProbe& probe, const ResolvedModifier& mod,
                                       const ResolvedEffect& flatten, float32 spacing)
{
    const float32 limitSlope = std::tan(kFlattenWallSlopeLimitDegrees * std::numbers::pi_v<float32> / 180.0f);
    const float32 afterSlope = std::abs(probe.After[kRampHighPoint] - probe.After[kRampLowPoint]) / spacing;
    const float32 changeSlope = std::abs((probe.After[kRampHighPoint] - probe.Before[kRampHighPoint]) -
                                         (probe.After[kRampLowPoint] - probe.Before[kRampLowPoint])) /
                                spacing;
    const float32 change = probe.After[kInsidePoint] - probe.Before[kInsidePoint];
    if (!(afterSlope > limitSlope) || !(changeSlope > limitSlope) || change == 0.0f)
        return std::nullopt;

    FlattenWall wall;
    wall.Volume = mod.Entity;
    wall.Cut = change < 0.0f;
    wall.SplineShape = mod.Shape == Components::TerrainModifierShape::Spline;
    wall.RelativeToVolume = flatten.Flatten.UseVolumeHeight;
    wall.DropMeters = std::abs(change);
    wall.RampMeters = mod.Falloff + mod.FalloffInward;
    wall.SlopeDegrees = std::atan(afterSlope) * 180.0f / std::numbers::pi_v<float32>;
    wall.GroundMeters = probe.Before[kInsidePoint];
    // The ramp that brings the steepest point to the limit: from the drop (the smoothstep's peak), or by scaling the
    // ramp by the measured slope, whichever is wider; a ramp narrower than one sample measures as one sample.
    const float32 rampForDrop = kRampPeakSlopeFactor * wall.DropMeters / limitSlope;
    const float32 rampForSlope = wall.RampMeters * changeSlope / limitSlope;
    // When the drop at the edge needs no wider ramp than the one it has, the ground where the ramp meets it makes the
    // wall, and Cut is the sign of the change there.
    wall.DropMakesWall = rampForDrop > std::max(wall.RampMeters, spacing);
    if (!wall.DropMakesWall)
        wall.Cut = (probe.After[kRampLowPoint] - probe.Before[kRampLowPoint]) +
                       (probe.After[kRampHighPoint] - probe.Before[kRampHighPoint]) <
                   0.0f;
    wall.FalloffNeededMeters = std::ceil(std::max(rampForDrop, rampForSlope) - mod.FalloffInward);
    return wall;
}

// The key of a tiled set in m_FlattenWallJobs and m_FlattenWallsLogged.
uint64 SetKeyOf(TiledTerrainHandle handle)
{
    return (static_cast<uint64>(handle.Index) << 32) | handle.Generation;
}

// The name of `entity` in quotes with its handle, or the handle alone when it has no name.
std::string LogNameOf(ECS::World& world, ECS::EntityHandle entity)
{
    const auto* name = world.GetComponent<Components::Name>(entity);
    if (!name || name->View().empty())
        return "entity " + entity.ToString();
    return std::format("'{}' (entity {})", name->View(), entity.ToString());
}

// One line for a terrain: how many of its flatten volumes make a wall, and the worst of them with its fix.
void LogFlattenWalls(ECS::World& world, ECS::EntityHandle terrain, std::span<const FlattenWall> walls)
{
    const FlattenWall& worst = walls.front();
    const std::string count = walls.size() == 1 ? std::string("1 flatten volume makes a wall")
                                                : std::format("{} flatten volumes make walls", walls.size());
    Logger::Log::Warning("TerrainModifierSystem: on terrain {}, {} that the terrain cannot draw cleanly. The worst is {}: "
                         "{} The Terrain panel marks each.",
                         LogNameOf(world, terrain), count, LogNameOf(world, worst.Volume), DescribeFlattenWall(worst));
}

// The world Y of the ground that a run of the stack composes at points: ComposeGroundAt with one terrain's values.
using ComposeGround = FunctionRef<void(std::span<const ResolvedModifier> modifiers, std::span<const Vector2> points,
                                       std::span<float32> outHeights)>;

// The worst wall (the one that needs the widest Falloff) that the volume, the last entry of `withVolume`, makes at the
// stations whose probe is on the terrain, or none. The entries before it give the ground that it meets. Once `abort`
// is set, it reads no further station and returns none.
std::optional<FlattenWall> WorstWallAtEdge(std::span<const EdgeStation> stations,
                                           std::span<const ResolvedModifier> withVolume, const ResolvedEffect& flatten,
                                           const TiledTerrainPlacement& placement, float32 spacing,
                                           ComposeGround compose, const std::atomic<bool>& abort)
{
    const ResolvedModifier& volume = withVolume.back();
    const std::span<const ResolvedModifier> ahead = withVolume.first(withVolume.size() - 1);
    std::optional<FlattenWall> worst;
    for (const EdgeStation& station : stations)
    {
        if (abort.load(std::memory_order_relaxed))
            return std::nullopt;
        StationProbe probe = PlaceProbe(station, volume, spacing);
        if (!OnTerrain(placement, probe.Points))
            continue;
        // The ground that the volume meets, and the ground that it leaves.
        compose(ahead, probe.Points, probe.Before);
        compose(withVolume, probe.Points, probe.After);
        const std::optional<FlattenWall> wall = WallAtProbe(probe, volume, flatten, spacing);
        if (wall && (!worst || IsWorseFlattenWall(*wall, *worst)))
            worst = wall;
    }
    return worst;
}

// The edge of one volume read again at other Falloffs, by the rule of the measure itself (WorstWallAtEdge): a copy of
// the volume after the entries ahead of it.
class FalloffTrial
{
public:
    FalloffTrial(std::span<const ResolvedModifier> modifiers, std::size_t index, std::span<const EdgeStation> stations,
                 const ResolvedEffect& flatten, const TiledTerrainPlacement& placement, float32 spacing,
                 const std::atomic<bool>& abort)
        : m_WithVolume(modifiers.begin(), modifiers.begin() + static_cast<std::ptrdiff_t>(index) + 1)
        , m_Stations(stations)
        , m_Flatten(flatten)
        , m_Placement(placement)
        , m_Spacing(spacing)
        , m_Abort(abort)
    {
        // A copy evaluates at its frame values (SampleFrameOf). A pooled flatten keeps the route of its own Falloff.
        m_WithVolume.back().OwnFrame = nullptr;
    }

    // The widest Falloff that a station with a wall asks for at `falloff`; none when no station has a wall.
    std::optional<float32> WidestNeedAt(float32 falloff, ComposeGround compose)
    {
        ResolvedModifier& volume = m_WithVolume.back();
        volume.Falloff = falloff;
        ComputeModifierBounds(volume);
        const std::optional<FlattenWall> worst =
            WorstWallAtEdge(m_Stations, m_WithVolume, m_Flatten, m_Placement, m_Spacing, compose, m_Abort);
        if (!worst)
            return std::nullopt;
        return worst->FalloffNeededMeters;
    }

    // True once the measure is aborted: a reading then reads nothing, and the solve reads no more.
    bool IsAborted() const { return m_Abort.load(std::memory_order_relaxed); }

private:
    std::vector<ResolvedModifier> m_WithVolume;
    std::span<const EdgeStation> m_Stations;
    const ResolvedEffect& m_Flatten;
    const TiledTerrainPlacement& m_Placement;
    float32 m_Spacing = 0.0f;
    const std::atomic<bool>& m_Abort;
};

// A Falloff that leaves a wall, and the widest Falloff that its stations ask for.
struct TrialPoint
{
    float32 Falloff = 0.0f;
    float32 Need = 0.0f;
};

// The next Falloff to try after `failing`: where the need meets the Falloff on the line through `failing` and the
// reading `before` it, while the need grows slower than the Falloff; else the need. Whole meters, at least 1 m wider.
float32 NextTrialFalloff(const std::optional<TrialPoint>& before, const TrialPoint& failing)
{
    float32 guess = failing.Need;
    if (before && failing.Falloff > before->Falloff)
    {
        const float32 growth = (failing.Need - before->Need) / (failing.Falloff - before->Falloff);
        if (growth < 1.0f)
            guess = std::max(guess, failing.Falloff + (failing.Need - failing.Falloff) / (1.0f - growth));
    }
    return std::ceil(std::max(guess, failing.Falloff + 1.0f));
}

// A whole Falloff that the measure reads with no wall (FlattenWall::FalloffClears), searched up from the authored one,
// because a wider ramp can reach higher ground and ask for more. It is the lowest Falloff of the run of clearing Falloffs
// that the search finds. After kMaxFalloffTrials readings with a wall, it is the widest tried, and it does not clear.
FalloffSolve SolveFalloff(FalloffTrial& trial, const TrialPoint& authored, ComposeGround compose)
{
    TrialPoint failing = authored;
    std::optional<TrialPoint> before;
    std::optional<float32> clearing;
    uint32 trials = 0;
    while (!clearing && trials < kMaxFalloffTrials && !trial.IsAborted())
    {
        const float32 falloff = NextTrialFalloff(before, failing);
        ++trials;
        const std::optional<float32> need = trial.WidestNeedAt(falloff, compose);
        if (!need)
        {
            clearing = falloff;
            break;
        }
        before = failing;
        failing = {falloff, *need};
    }
    if (!clearing)
        return {failing.Falloff, false};
    // An author a few meters short of a clearing Falloff is named that one, though wider Falloffs can make walls again:
    // the search first climbs 1, 2, 4 and 8 m above the authored Falloff.
    float32 below = authored.Falloff;
    for (float32 step = 1.0f; step <= kClimbMeters && authored.Falloff + step < *clearing && !trial.IsAborted();
         step *= 2.0f)
    {
        const float32 falloff = authored.Falloff + step;
        if (trial.WidestNeedAt(falloff, compose))
        {
            below = falloff;
            failing.Falloff = std::max(failing.Falloff, falloff);
            continue;
        }
        clearing = falloff;
        failing.Falloff = below;
        break;
    }
    // The guesses come from below, so the meter under the clearing Falloff is tried first, then the halves.
    bool firstNarrowing = true;
    while (*clearing - failing.Falloff > 1.0f && trials < kMaxFalloffTrials && !trial.IsAborted())
    {
        const float32 falloff = firstNarrowing ? *clearing - 1.0f : std::floor(0.5f * (failing.Falloff + *clearing));
        firstNarrowing = false;
        ++trials;
        if (trial.WidestNeedAt(falloff, compose))
            failing.Falloff = falloff;
        else
            clearing = falloff;
    }
    return {*clearing, true};
}

} // namespace

void TerrainModifierSystem::ComposeGroundAt(const TiledTerrainPlacement& placement, float32 spacing,
                                            float32 heightScale, float32 terrainOriginY,
                                            std::span<const ResolvedModifier> modifiers,
                                            std::span<const Mathematics::Vector2> points, std::span<float32> outHeights,
                                            Terrain::HeightfieldData& scratch)
{
    assert(points.size() == outHeights.size());
    for (std::size_t index = 0; index < points.size(); ++index)
    {
        const Mathematics::Vector2& point = points[index];
        FillTiledBaseRegion(scratch, placement.Config, placement.WorldOriginX, placement.WorldOriginZ,
                            placement.NoiseAnchorX, placement.NoiseAnchorZ, point.x, point.y, spacing, spacing, 0, 0, 0,
                            0, 0.0f);
        const Mathematics::WorldPosition exact{
            placement.ExactCorner.X + static_cast<float64>(point.x - placement.WorldOriginX), 0.0,
            placement.ExactCorner.Z + static_cast<float64>(point.y - placement.WorldOriginZ)};
        ApplyHeightModifiers(scratch, spacing, spacing, heightScale, point.x, terrainOriginY, point.y, exact, modifiers,
                             0, 0, 0, 0);
        outHeights[index] = scratch.GetSample(0, 0) * heightScale + terrainOriginY;
    }
}

std::optional<FlattenWall> TerrainModifierSystem::MeasureFlattenWall(const TiledTerrainPlacement& placement,
                                                                     float32 spacing, float32 heightScale,
                                                                     float32 terrainOriginY,
                                                                     std::span<const ResolvedModifier> modifiers,
                                                                     std::size_t index,
                                                                     Terrain::HeightfieldData& scratch,
                                                                     const std::atomic<bool>& abort)
{
    const ResolvedModifier& mod = modifiers[index];
    const ResolvedEffect* flatten = FindFlatten(mod);
    if (!flatten)
        return std::nullopt;
    const auto compose = [&](std::span<const ResolvedModifier> run, std::span<const Mathematics::Vector2> points,
                             std::span<float32> outHeights) {
        ComposeGroundAt(placement, spacing, heightScale, terrainOriginY, run, points, outHeights, scratch);
    };

    const std::vector<EdgeStation> stations = EdgeStationsOf(mod);
    std::optional<FlattenWall> worst =
        WorstWallAtEdge(stations, modifiers.first(index + 1), *flatten, placement, spacing, compose, abort);
    if (!worst)
        return std::nullopt;
    FalloffTrial trial(modifiers, index, stations, *flatten, placement, spacing, abort);
    const FalloffSolve solve = SolveFalloff(trial, {mod.Falloff, worst->FalloffNeededMeters}, compose);
    worst->FalloffNeededMeters = solve.Falloff;
    worst->FalloffClears = solve.Clears;
    return worst;
}

std::vector<FlattenWall> TerrainModifierSystem::FindFlattenWalls(const TiledTerrainPlacement& placement,
                                                                 float32 heightScale, float32 terrainOriginY,
                                                                 const std::vector<ResolvedModifier>& modifiers,
                                                                 const std::atomic<bool>& abort)
{
    GE_CPU_PROFILE_SCOPE("Terrain.FlattenWalls");
    const TiledTerrainConfig& config = placement.Config;
    // At a height scale that the bake cannot divide by, no height effect applies (ApplyHeightModifiers).
    if (config.TileConfig.HeightmapWidth < 2u || !(config.TileWorldSize > 0.0f) || !std::isnormal(heightScale))
        return {};
    const float32 spacing = config.TileWorldSize / static_cast<float32>(config.TileConfig.HeightmapWidth - 1u);

    // One volume after another on the job's own worker, so an edit's measure leaves the other workers to the bake.
    Terrain::HeightfieldData scratch(2, 2);
    std::vector<FlattenWall> walls;
    for (std::size_t index = 0; index < modifiers.size() && !abort.load(std::memory_order_relaxed); ++index)
        if (std::optional<FlattenWall> wall =
                MeasureFlattenWall(placement, spacing, heightScale, terrainOriginY, modifiers, index, scratch, abort))
            walls.push_back(*wall);
    // An aborted measure stopped between two stations or readings: its walls are not whole, and nobody takes them.
    if (abort.load(std::memory_order_relaxed))
        return {};
    std::stable_sort(walls.begin(), walls.end(),
                     [](const FlattenWall& a, const FlattenWall& b) { return IsWorseFlattenWall(a, b); });
    return walls;
}

void TerrainModifierSystem::SetFlattenWallsMeasured(bool measured)
{
    m_FlattenWallsMeasured.store(measured, std::memory_order_relaxed);
}

void TerrainModifierSystem::WaitForFlattenWallsForTests()
{
    m_FlattenWallJobs.WaitForRunningJobsForTests();
}

void TerrainModifierSystem::RequestFlattenWalls(ECS::World& world, ECS::EntityHandle terrain, TiledTerrainData& tiled,
                                                TiledTerrainHandle handle, float32 heightScale, float32 terrainOriginY,
                                                uint64 key)
{
    if (!m_FlattenWallsMeasured.load(std::memory_order_relaxed))
        return;
    tiled.FlattenWallsRequestedKey = key;
    const TiledTerrainPlacement placement = tiled.GetPlacement();
    const std::shared_ptr<const ModifierStack> stack = StackInFrameOf(tiled);
    if (!m_JobPool)
    {
        const std::atomic<bool> never{false};
        TakeFlattenWalls(world,
                         {handle, terrain,
                          FindFlattenWalls(placement, heightScale, terrainOriginY, stack->AppliedModifiers, never)},
                         tiled);
        return;
    }
    // The running measure of the set reads ground that this edit changed: it stops at its next station, and the new
    // measure starts when it ends.
    m_FlattenWallJobs.Abort(SetKeyOf(handle));
    m_FlattenWallJobs.Request(*m_JobPool, SetKeyOf(handle), [placement, stack, heightScale, terrainOriginY, handle,
                                                             terrain] {
        return FlattenWallJobs::Job(
            [placement, stack, heightScale, terrainOriginY, handle, terrain](const std::atomic<bool>& abort) {
                return FlattenWallResult{handle, terrain,
                                         FindFlattenWalls(placement, heightScale, terrainOriginY,
                                                          stack->AppliedModifiers, abort)};
            });
    });
}

void TerrainModifierSystem::StoreFlattenWalls(TiledTerrainData& tiled, std::vector<FlattenWall> walls)
{
    tiled.FlattenWalls = std::move(walls);
    g_FlattenWallRevision.fetch_add(1, std::memory_order_relaxed);
}

uint64 FlattenWallRevision()
{
    return g_FlattenWallRevision.load(std::memory_order_relaxed);
}

void TerrainModifierSystem::TakeFlattenWalls(ECS::World& world, FlattenWallResult&& result, TiledTerrainData& tiled)
{
    std::vector<ECS::EntityHandle>& logged = m_FlattenWallsLogged.GetOrInsert(SetKeyOf(result.Handle));
    const bool newWall = std::ranges::any_of(result.Walls, [&logged](const FlattenWall& wall) {
        return std::ranges::find(logged, wall.Volume) == logged.end();
    });
    logged.clear();
    for (const FlattenWall& wall : result.Walls)
        logged.push_back(wall.Volume);
    if (newWall)
        LogFlattenWalls(world, result.Terrain, result.Walls);
    StoreFlattenWalls(tiled, std::move(result.Walls));
}

std::optional<FlattenWall> FindFlattenWall(ECS::World& world, ECS::EntityHandle volume)
{
    const TerrainService* service = TerrainService::TryGet();
    if (!service)
        return std::nullopt;
    std::optional<FlattenWall> worst;
    world.Query<ECS::Read<Components::Terrain>>().Each([service, volume, &worst](const Components::Terrain& terrain) {
        const TiledTerrainData* tiled =
            service->GetTiledTerrainData(TiledTerrainHandle{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration});
        if (!tiled)
            return;
        for (const FlattenWall& wall : tiled->FlattenWalls)
            if (wall.Volume == volume && (!worst || IsWorseFlattenWall(wall, *worst)))
                worst = wall;
    });
    return worst;
}

} // namespace GameEngine::TerrainECS
