#include "AreaFlatten/AreaReferenceSurface.h"

#include "Core/CpuProfiler.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Transcendental.h"
#include "Mathematics/Vector2.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <limits>
#include <numbers>
#include <span>

namespace GameEngine::TerrainECS
{
namespace
{

using Mathematics::Vector2;

// An area longer than this many steps widens its step instead: the fill is smooth, so a coarser raster of
// it loses nothing a flatten can show. The step grows by whole parts of the spacing, rounded down, so an
// axis holds at most an eighth more steps than this, and a small change of the area keeps its grid.
constexpr float64 kLongestAreaSteps = 509.0;
constexpr float64 kStepParts = 8.0;
// The samples a raster axis holds past the steps between its first and its last grid line: one margin
// sample on each side and the sample that closes the extent.
constexpr uint32 kRasterPadSamples = 3;
// The solve stops when no sample moves more than this in one sweep, meters.
constexpr float64 kSolveToleranceMeters = 1.0e-4;
// The solve's sweep cap, per step along the rim's larger axis: over-relaxation converges in a small
// multiple of that count.
constexpr uint32 kSweepsPerAxisSample = 20;
// The share of an area that the bends of a walkway take at most.
constexpr float64 kBendShare = 0.05;
// The steps past the falloff that still hold a height: one for the bilinear read, one for the sag of the rim's chords.
constexpr float64 kBesideRimSteps = 2.0;
// The smallest fraction of a step at which a sample sees the rim. A sample closer than this takes
// the rim's height through a very large weight, not a division by zero.
constexpr float64 kMinRimFraction = 1.0e-3;
// Below this cross product of the step and a rim edge, square meters, the two run parallel.
constexpr float64 kParallelDenominator = 1.0e-12;
// The slack on the step's and the edge's parameters, so a step through a rim station meets the
// edges on both sides of it despite rounding.
constexpr float64 kCrossingSlack = 1.0e-6;

// More than the rounding of a road's distance: the float spacing of a coordinate 80 km from the frame's origin.
constexpr float32 kReachSlackMeters = 0.01f;

// A road at an opening and the XZ box of its band and fade. Outside the box the road has no weight.
struct ReachedOpening
{
    const AreaOpening* Opening = nullptr;
    Mathematics::AABB Reach;

    bool Reaches(float32 worldX, float32 worldZ) const
    {
        return worldX >= Reach.min.x && worldX <= Reach.max.x && worldZ >= Reach.min.z && worldZ <= Reach.max.z;
    }
};

std::vector<ReachedOpening> ReachOf(std::span<const AreaOpening> openings)
{
    std::vector<ReachedOpening> reached;
    reached.reserve(openings.size());
    for (const AreaOpening& opening : openings)
    {
        const float32 fade = std::max(opening.Falloff, 0.0f) + kReachSlackMeters;
        Mathematics::AABB reach = Mathematics::AABB::Empty();
        for (const RoutePolyline& run : opening.Runs)
        {
            Mathematics::AABB runBox{};
            RoutePolylineBoundsXZ(run, fade, runBox.min.x, runBox.min.z, runBox.max.x, runBox.max.z);
            reach.Expand(runBox);
        }
        reached.push_back({&opening, reach});
    }
    return reached;
}

// The rim's height at a point blended toward the targets of the roads whose bands cover it, the
// same weighted average a flatten pool takes.
float32 BlendOpenings(std::span<const ReachedOpening> openings, float32 worldX, float32 worldZ, float32 rimY,
                      uint32& roadQueries)
{
    float32 weightSum = 0.0f;
    float32 targetSum = 0.0f;
    for (const ReachedOpening& reached : openings)
    {
        if (!reached.Reaches(worldX, worldZ))
            continue;
        ++roadQueries;
        const AreaOpening& opening = *reached.Opening;
        RouteSample nearest{};
        nearest.Distance = std::numeric_limits<float32>::infinity();
        for (const RoutePolyline& run : opening.Runs)
        {
            const RouteSample sample = ClosestStationXZ(run, worldX, worldZ);
            if (sample.Distance < nearest.Distance)
                nearest = sample;
        }
        const float32 weight =
            ShapeFalloffWeight(nearest.DistanceFromEdge(), opening.Falloff, opening.FalloffInward) * opening.Weight;
        if (!(weight > 0.0f))
            continue;
        const float32 target = opening.UseVolumeHeight ? nearest.Height + opening.TargetHeight : opening.TargetHeight;
        weightSum += weight;
        targetSum += weight * target;
    }
    if (!(weightSum > 0.0f))
        return rimY;
    return rimY + (targetSum / weightSum - rimY) * std::min(weightSum, 1.0f);
}

// Where the step from `inside` to `outside` first crosses the rim: the fraction of the step and the
// rim's own height there. The rim polygon closes from its last point to its first.
bool FindRimCrossing(std::span<const Vector2> rimXZ, std::span<const float32> rimY, const Vector2& inside,
                     const Vector2& outside, float64& outFraction, float32& outRimY)
{
    const Vector2 step = outside - inside;
    bool found = false;
    outFraction = std::numeric_limits<float64>::max();
    for (std::size_t end = 0, start = rimXZ.size() - 1; end < rimXZ.size(); start = end++)
    {
        const Vector2& edgeStart = rimXZ[start];
        const Vector2 edge = rimXZ[end] - edgeStart;
        const float64 denominator = static_cast<float64>(step.x) * edge.y - static_cast<float64>(step.y) * edge.x;
        if (std::fabs(denominator) < kParallelDenominator)
            continue; // The step runs along the edge: the neighbor edges hold its ends.
        const Vector2 toEdge = edgeStart - inside;
        const float64 alongStep =
            (static_cast<float64>(toEdge.x) * edge.y - static_cast<float64>(toEdge.y) * edge.x) / denominator;
        const float64 alongEdge =
            (static_cast<float64>(toEdge.x) * step.y - static_cast<float64>(toEdge.y) * step.x) / denominator;
        if (alongStep < -kCrossingSlack || alongStep > 1.0 + kCrossingSlack || alongEdge < -kCrossingSlack ||
            alongEdge > 1.0 + kCrossingSlack || alongStep >= outFraction)
            continue;
        outFraction = Math::Clamp01(static_cast<float32>(alongStep));
        outRimY = Math::Lerp(rimY[start], rimY[end], Math::Clamp01(static_cast<float32>(alongEdge)));
        found = true;
    }
    return found;
}

// Where the rim crosses a row or a column of samples: the position along the line and the rim's
// height there.
struct RimCrossing
{
    float32 Position = 0.0f;
    float32 RimY = 0.0f;
};

enum class LineAxis : uint8
{
    Row,    // a line of constant Z; positions along X
    Column, // a line of constant X; positions along Z
};

// The rim's crossings of one line, sorted by position. An edge counts when it straddles the line
// as in Mathematics::PointInPolygon, so the two agree on which samples are inside.
void CrossingsOfLine(std::span<const Vector2> rimXZ, std::span<const float32> rimY, LineAxis axis, float32 line,
                     std::vector<RimCrossing>& out)
{
    out.clear();
    for (std::size_t end = 0, start = rimXZ.size() - 1; end < rimXZ.size(); start = end++)
    {
        const Vector2& a = rimXZ[end];
        const Vector2& b = rimXZ[start];
        const float32 aAcross = axis == LineAxis::Row ? a.y : a.x;
        const float32 bAcross = axis == LineAxis::Row ? b.y : b.x;
        if ((aAcross > line) == (bAcross > line))
            continue;
        const float32 aAlong = axis == LineAxis::Row ? a.x : a.y;
        const float32 bAlong = axis == LineAxis::Row ? b.x : b.y;
        const float32 fraction = (line - aAcross) / (bAcross - aAcross);
        out.push_back({(bAlong - aAlong) * (line - aAcross) / (bAcross - aAcross) + aAlong,
                       rimY[end] + fraction * (rimY[start] - rimY[end])});
    }
    std::sort(out.begin(), out.end(),
              [](const RimCrossing& left, const RimCrossing& right) { return left.Position < right.Position; });
}

// The rim height interpolated between two crossings of one line, at `position` along it.
float64 InterpolateBetween(const RimCrossing& low, const RimCrossing& high, float32 position)
{
    const float32 span = high.Position - low.Position;
    const float32 fraction = span > 0.0f ? (position - low.Position) / span : 0.0f;
    return static_cast<float64>(low.RimY) + static_cast<float64>(fraction) * (high.RimY - low.RimY);
}

float32 LongestSideXZ(const Mathematics::AABB& box)
{
    return std::max(box.max.x - box.min.x, box.max.z - box.min.z);
}

// The cell of a raster axis that holds a position, and the position's place in the cell, 0 to 1. A position
// outside the raster takes its nearest end.
struct RasterCell
{
    uint32 First = 0;
    float32 Fraction = 0.0f;
};

RasterCell CellOf(float32 position, float64 spacing, float64 firstLine, uint32 samples)
{
    const float64 steps = static_cast<float64>(position) / spacing;
    const float64 line = std::floor(steps);
    const float64 cell = line - firstLine;
    if (!(cell >= 0.0))
        return {0, 0.0f};
    if (cell >= static_cast<float64>(samples - 1))
        return {samples - 2, 1.0f};
    return {static_cast<uint32>(cell), static_cast<float32>(steps - line)};
}

// For each sample inside the rim, how many samples lie inside side by side with it: `step` 1 counts along the row, the
// raster's width along the column. The samples on the raster's border are outside, so no run passes the end of a line.
std::vector<uint32> RunsInside(std::span<const uint8> inside, std::size_t step)
{
    std::vector<uint32> runs(inside.size(), 0u);
    for (std::size_t index = step; index < inside.size(); ++index)
        runs[index] = inside[index] ? runs[index - step] + 1u : 0u;
    for (std::size_t index = inside.size() - step; index-- > 0;)
        if (inside[index] && inside[index + step])
            runs[index] = runs[index + step];
    return runs;
}

// The over-relaxation factor for the shape inside the rim: the optimal one for the rectangle of a sample's two runs. A
// strip needs a much smaller factor than the square of its length, at any angle to the rows. The samples at a bend have
// two long runs and set no pace, so the factor leaves out the slowest kBendShare of the samples.
float64 RelaxationFor(std::span<const uint8> inside, uint32 width)
{
    const std::vector<uint32> rowRuns = RunsInside(inside, 1);
    const std::vector<uint32> columnRuns = RunsInside(inside, width);
    const auto halfAngleSineSquared = [](uint32 run) {
        const float32 sine = Math::Sin(0.5f * std::numbers::pi_v<float32> / static_cast<float32>(run + 1u));
        return sine * sine;
    };
    // 1 minus the spectral radius of the Jacobi sweep on each rectangle: (cos(pi / rows) + cos(pi / columns)) / 2.
    std::vector<float32> gaps;
    for (std::size_t index = 0; index < inside.size(); ++index)
        if (inside[index])
            gaps.push_back(halfAngleSineSquared(rowRuns[index]) + halfAngleSineSquared(columnRuns[index]));
    if (gaps.empty())
        return 1.0;
    const auto slowest = gaps.begin() + static_cast<std::ptrdiff_t>(static_cast<float64>(gaps.size()) * kBendShare);
    std::nth_element(gaps.begin(), slowest, gaps.end());
    const float64 gap = *slowest;
    return 2.0 / (1.0 + std::sqrt(gap * (2.0 - gap)));
}

// One interior sample's five-point stencil, with each side's arm cut short where the rim crosses it
// (the Shortley-Weller form): the sample's value is (Fixed + sum Coefficient[k] * neighbor[k]) /
// Diagonal, where a neighbor past the rim adds to Fixed instead.
struct InteriorStencil
{
    uint32 Index = 0;
    uint32 Neighbor[4] = {};
    float64 Coefficient[4] = {};
    float64 Fixed = 0.0;
    float64 Diagonal = 1.0;
};

} // namespace

float64 AreaRasterStep(float64 spacing, float64 longestExtent)
{
    const float64 part = spacing / kStepParts;
    return part * std::max(kStepParts, std::floor(longestExtent / (part * kLongestAreaSteps)));
}

uint64 AreaReferenceSurface::HashInputs(const AreaSurfaceInputs& inputs)
{
    uint64 hash = Hashing::kFnv1a64OffsetBasis;
    hash = Hashing::Fnv1a64Values(hash, inputs.Rim.Stations);
    hash = Hashing::Fnv1a64Value(hash, static_cast<uint64>(inputs.Openings.size()));
    for (const AreaOpening& opening : inputs.Openings)
    {
        hash = Hashing::Fnv1a64Value(hash, static_cast<uint64>(opening.Runs.size()));
        for (const RoutePolyline& run : opening.Runs)
            hash = Hashing::Fnv1a64Values(hash, run.Stations);
        hash = Hashing::Fnv1a64Value(hash, opening.TargetHeight);
        hash = Hashing::Fnv1a64Value(hash, static_cast<uint64>(opening.UseVolumeHeight ? 1u : 0u));
        hash = Hashing::Fnv1a64Value(hash, opening.Falloff);
        hash = Hashing::Fnv1a64Value(hash, opening.FalloffInward);
        hash = Hashing::Fnv1a64Value(hash, opening.Weight);
    }
    for (const float32 edge : {inputs.Cover.min.x, inputs.Cover.min.z, inputs.Cover.max.x, inputs.Cover.max.z})
        hash = Hashing::Fnv1a64Value(hash, edge);
    hash = Hashing::Fnv1a64Value(hash, inputs.Falloff);
    return Hashing::Fnv1a64Value(hash, inputs.Spacing);
}

void AreaReferenceSurface::Build(const AreaSurfaceInputs& inputs)
{
    assert(inputs.Rim.Stations.size() >= 4 && "a closed rim has at least three distinct stations");
    assert(!inputs.Cover.IsEmpty() && inputs.Spacing > 0.0f);
    GE_CPU_PROFILE_SCOPE("Terrain.AreaSurface");
    m_InputKey = HashInputs(inputs);
    m_BuildWork = {};

    // The raster: one sample of margin past the footprint on every side, so every sample inside the
    // rim has four neighbors.
    const Mathematics::AABB& cover = inputs.Cover;
    m_Spacing = AreaRasterStep(inputs.Spacing, LongestSideXZ(cover));
    const float64 lowColumn = std::floor(cover.min.x / m_Spacing);
    const float64 lowRow = std::floor(cover.min.z / m_Spacing);
    m_Width = static_cast<uint32>(std::ceil(cover.max.x / m_Spacing) - lowColumn) + kRasterPadSamples;
    m_Height = static_cast<uint32>(std::ceil(cover.max.z / m_Spacing) - lowRow) + kRasterPadSamples;
    m_FirstColumn = lowColumn - 1.0;
    m_FirstRow = lowRow - 1.0;
    const std::size_t sampleCount = static_cast<std::size_t>(m_Width) * m_Height;

    // The rim as a polygon, its closing station dropped.
    std::vector<Vector2> rimXZ;
    std::vector<float32> rimY;
    const std::size_t rimCount = inputs.Rim.Stations.size() - 1;
    Mathematics::AABB rim = Mathematics::AABB::Empty();
    rimXZ.reserve(rimCount);
    rimY.reserve(rimCount);
    for (std::size_t stationIndex = 0; stationIndex < rimCount; ++stationIndex)
    {
        const RouteStation& station = inputs.Rim.Stations[stationIndex];
        rim.Expand(Mathematics::Vector3(station.X, station.Y, station.Z));
        rimXZ.emplace_back(station.X, station.Z);
        rimY.push_back(station.Y);
    }

    // A first guess inside the rim: the mean of the rim heights interpolated along the sample's row
    // and along its column, near the harmonic fill for little cost. The row walk also decides which
    // samples lie inside the rim, with the even-odd rule of Mathematics::PointInPolygon.
    std::vector<float64> heights(sampleCount, 0.0);
    std::vector<uint8> inside(sampleCount, 0);
    std::vector<RimCrossing> crossings;
    for (uint32 row = 1; row + 1 < m_Height; ++row)
    {
        CrossingsOfLine(rimXZ, rimY, LineAxis::Row, RowZ(row), crossings);
        std::size_t passed = 0;
        for (uint32 column = 1; column + 1 < m_Width; ++column)
        {
            const float32 worldX = ColumnX(column);
            while (passed < crossings.size() && !(worldX < crossings[passed].Position))
                ++passed;
            if (passed == 0 || (crossings.size() - passed) % 2 == 0)
                continue;
            const std::size_t index = static_cast<std::size_t>(row) * m_Width + column;
            inside[index] = 1;
            heights[index] = InterpolateBetween(crossings[passed - 1], crossings[passed], worldX);
        }
    }
    for (uint32 column = 1; column + 1 < m_Width; ++column)
    {
        CrossingsOfLine(rimXZ, rimY, LineAxis::Column, ColumnX(column), crossings);
        std::size_t passed = 0;
        for (uint32 row = 1; row + 1 < m_Height; ++row)
        {
            const float32 worldZ = RowZ(row);
            while (passed < crossings.size() && !(worldZ < crossings[passed].Position))
                ++passed;
            const std::size_t index = static_cast<std::size_t>(row) * m_Width + column;
            if (!inside[index] || passed == 0 || (crossings.size() - passed) % 2 == 0)
                continue;
            heights[index] = 0.5 * (heights[index] + InterpolateBetween(crossings[passed - 1], crossings[passed], worldZ));
        }
    }

    // Outside the rim the surface is the nearest rim height, blended toward the roads. A sample past the falloff has no
    // weight in any bake and takes the first rim height.
    const std::vector<ReachedOpening> openings = ReachOf(inputs.Openings);
    const std::vector<uint8> besideRim = SamplesBesideRim(inputs.Rim, inputs.Falloff);
    for (uint32 row = 0; row < m_Height; ++row)
    {
        const float32 worldZ = RowZ(row);
        for (uint32 column = 0; column < m_Width; ++column)
        {
            const std::size_t index = static_cast<std::size_t>(row) * m_Width + column;
            if (inside[index])
                continue;
            if (!besideRim[index])
            {
                heights[index] = rimY.front();
                continue;
            }
            ++m_BuildWork.RimQueries;
            const float32 worldX = ColumnX(column);
            const float32 rimHeight = ClosestStationXZ(inputs.Rim, worldX, worldZ).Height;
            heights[index] = BlendOpenings(openings, worldX, worldZ, rimHeight, m_BuildWork.RoadQueries);
        }
    }

    // The stencils. Order: +X, -X, +Z, -Z.
    constexpr int32 kStepX[4] = {1, -1, 0, 0};
    constexpr int32 kStepZ[4] = {0, 0, 1, -1};
    std::vector<InteriorStencil> stencils;
    for (uint32 row = 1; row + 1 < m_Height; ++row)
    {
        for (uint32 column = 1; column + 1 < m_Width; ++column)
        {
            const std::size_t index = static_cast<std::size_t>(row) * m_Width + column;
            if (!inside[index])
                continue;
            const Vector2 here(ColumnX(column), RowZ(row));
            InteriorStencil stencil{};
            stencil.Index = static_cast<uint32>(index);
            float64 arm[4] = {1.0, 1.0, 1.0, 1.0};
            float64 rimValue[4] = {};
            bool cut[4] = {};
            for (uint32 side = 0; side < 4; ++side)
            {
                const uint32 neighborColumn = static_cast<uint32>(static_cast<int32>(column) + kStepX[side]);
                const uint32 neighborRow = static_cast<uint32>(static_cast<int32>(row) + kStepZ[side]);
                const std::size_t neighbor = static_cast<std::size_t>(neighborRow) * m_Width + neighborColumn;
                stencil.Neighbor[side] = static_cast<uint32>(neighbor);
                if (inside[neighbor])
                    continue;
                const Vector2 there(ColumnX(neighborColumn), RowZ(neighborRow));
                float64 fraction = 1.0;
                float32 crossingRimY = 0.0f;
                cut[side] = true;
                if (FindRimCrossing(rimXZ, rimY, here, there, fraction, crossingRimY))
                {
                    arm[side] = std::max(fraction, kMinRimFraction);
                    const Vector2 crossing = Mathematics::Lerp(here, there, static_cast<float32>(fraction));
                    rimValue[side] =
                        BlendOpenings(openings, crossing.x, crossing.y, crossingRimY, m_BuildWork.RoadQueries);
                }
                else
                {
                    rimValue[side] = heights[neighbor];
                }
            }
            const float64 scaleX = 2.0 / (arm[0] + arm[1]);
            const float64 scaleZ = 2.0 / (arm[2] + arm[3]);
            stencil.Diagonal = 0.0;
            for (uint32 side = 0; side < 4; ++side)
            {
                const float64 coefficient = (side < 2 ? scaleX : scaleZ) / arm[side];
                stencil.Diagonal += coefficient;
                if (cut[side])
                    stencil.Fixed += coefficient * rimValue[side];
                else
                    stencil.Coefficient[side] = coefficient;
            }
            stencils.push_back(stencil);
        }
    }

    // Successive over-relaxation in a fixed order. Nothing here comes from the raster: its size must not reach a height.
    const uint32 longest = static_cast<uint32>(std::ceil(LongestSideXZ(rim) / m_Spacing)) + 2u;
    const float64 relaxation = RelaxationFor(inside, m_Width);
    const uint32 sweepCap = kSweepsPerAxisSample * longest;
    for (uint32 sweep = 0; sweep < sweepCap; ++sweep)
    {
        ++m_BuildWork.Sweeps;
        float64 largestMove = 0.0;
        for (const InteriorStencil& stencil : stencils)
        {
            float64 sum = stencil.Fixed;
            for (uint32 side = 0; side < 4; ++side)
                sum += stencil.Coefficient[side] * heights[stencil.Neighbor[side]];
            float64& value = heights[stencil.Index];
            const float64 move = relaxation * (sum / stencil.Diagonal - value);
            value += move;
            largestMove = std::max(largestMove, std::fabs(move));
        }
        if (largestMove < kSolveToleranceMeters)
            break;
    }

    m_Heights.resize(sampleCount);
    for (std::size_t i = 0; i < sampleCount; ++i)
        m_Heights[i] = static_cast<float32>(heights[i]);
}

std::vector<uint8> AreaReferenceSurface::SamplesBesideRim(const RoutePolyline& rim, float32 falloff) const
{
    std::vector<uint8> beside(static_cast<std::size_t>(m_Width) * m_Height, 0);
    const float32 stepMargin = static_cast<float32>(kBesideRimSteps * m_Spacing);
    for (std::size_t segment = 0; segment + 1 < rim.Stations.size(); ++segment)
    {
        const RouteStation& from = rim.Stations[segment];
        const RouteStation& to = rim.Stations[segment + 1];
        const float32 reach = std::max(from.HalfWidth, to.HalfWidth) + falloff + stepMargin;
        const uint32 firstColumn = CellOf(std::min(from.X, to.X) - reach, m_Spacing, m_FirstColumn, m_Width).First;
        const uint32 lastColumn = CellOf(std::max(from.X, to.X) + reach, m_Spacing, m_FirstColumn, m_Width).First + 1u;
        const uint32 firstRow = CellOf(std::min(from.Z, to.Z) - reach, m_Spacing, m_FirstRow, m_Height).First;
        const uint32 lastRow = CellOf(std::max(from.Z, to.Z) + reach, m_Spacing, m_FirstRow, m_Height).First + 1u;
        for (uint32 row = firstRow; row <= lastRow; ++row)
        {
            const auto line = beside.begin() + static_cast<std::ptrdiff_t>(static_cast<std::size_t>(row) * m_Width);
            std::fill(line + firstColumn, line + lastColumn + 1, uint8{1});
        }
    }
    return beside;
}

float32 AreaReferenceSurface::Sample(float32 worldX, float32 worldZ) const
{
    assert(!m_Heights.empty() && "the surface is sampled after it is built");
    const RasterCell column = CellOf(worldX, m_Spacing, m_FirstColumn, m_Width);
    const RasterCell row = CellOf(worldZ, m_Spacing, m_FirstRow, m_Height);
    const float32* low = &m_Heights[static_cast<std::size_t>(row.First) * m_Width + column.First];
    const float32* high = low + m_Width;
    return Math::Lerp(Math::Lerp(low[0], low[1], column.Fraction), Math::Lerp(high[0], high[1], column.Fraction),
                      row.Fraction);
}

} // namespace GameEngine::TerrainECS
