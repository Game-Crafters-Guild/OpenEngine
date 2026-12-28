#include "CBTTerrain/TerrainShadowGrid.h"

#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/VectorOps.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

namespace GameEngine::CBTTerrain
{

namespace
{
// The capped texel is grown by this factor so float rounding never makes the diagonal ask for one
// sample more than the cap holds.
constexpr float kCappedTexelMargin = 1.0001f;

float LatticeCell(const TerrainShadowExtent& extent)
{
    return std::min(extent.SizeX / static_cast<float>(extent.CellsX),
                    extent.SizeZ / static_cast<float>(extent.CellsZ));
}

bool IsEmpty(const TerrainShadowExtent& extent)
{
    return extent.SizeX <= 0.0f || extent.SizeZ <= 0.0f || extent.CellsX == 0u || extent.CellsZ == 0u;
}

float Diagonal(const TerrainShadowExtent& extent)
{
    return std::sqrt(extent.SizeX * extent.SizeX + extent.SizeZ * extent.SizeZ);
}

// The horizontal offset, in metres, of the tip of the shadow that a caster `extent.HeightRange` high casts along a
// ray of slope `tanSlope` toward the sun's azimuth; a shadow longer than the terrain's diagonal leaves the terrain.
Mathematics::Vector2 ShadowTip(const TerrainShadowGrid& grid, float tanSlope, const TerrainShadowExtent& extent)
{
    const float diagonal = Diagonal(extent);
    const float length = tanSlope * diagonal > extent.HeightRange ? extent.HeightRange / tanSlope : diagonal;
    return Mathematics::Vector2(grid.SunX, grid.SunZ) * length;
}

// Samples needed to span `length` metres at `texel`, both ends included.
uint32_t SamplesFor(float length, float texel)
{
    return static_cast<uint32_t>(std::ceil(length / texel)) + 1u;
}

// The life of a map of a sun that stands is capped here, in frames: past it the lead that a slow sun adds is below a
// millionth of a hold a frame.
constexpr double kStandingSunLifeFrames = 1.0e6;

// The texels by which the map baked for `from` is away from the sun `toward`; infinite when `toward` casts no map.
float TexelsAway(const TerrainShadowGrid& from, const Mathematics::Vector3& toward, const TerrainShadowExtent& extent,
                 float tanHalfAngle)
{
    const std::optional<TerrainShadowGrid> grid = ComputeTerrainShadowGrid(extent, toward, tanHalfAngle);
    return grid ? TerrainShadowTipMoveTexels(from, *grid, extent) : std::numeric_limits<float>::infinity();
}

// The sun's move per frame from `from` to `to`; zero when they share a frame.
Mathematics::Vector3 VelocityBetween(const TerrainShadowSunSample& from, const TerrainShadowSunSample& to)
{
    if (to.Frame <= from.Frame)
        return Mathematics::Vector3();
    return (to.TowardSun - from.TowardSun) / static_cast<float>(to.Frame - from.Frame);
}

// The history's motion: the faster half's velocity and tip rate (texels a frame) and the slower half's velocity.
// With fewer than three samples there is one span, and no slower half.
struct SunMotion
{
    Mathematics::Vector3 Fast{};
    Mathematics::Vector3 Slow{};
    float FastTexels = 0.0f;
};

SunMotion MotionOf(std::span<const TerrainShadowSunSample> history, const TerrainShadowGrid& newestGrid,
                   const TerrainShadowExtent& extent, float tanHalfAngle)
{
    SunMotion motion;
    const TerrainShadowSunSample& newest = history.back();
    if (history.size() < 3u)
    {
        motion.Fast = VelocityBetween(history.front(), newest);
        motion.FastTexels = TexelsAway(newestGrid, newest.TowardSun + motion.Fast, extent, tanHalfAngle);
        return motion;
    }
    const TerrainShadowSunSample& middle = history[(history.size() - 1u) / 2u];
    const Mathematics::Vector3 older = VelocityBetween(history.front(), middle);
    const Mathematics::Vector3 newer = VelocityBetween(middle, newest);
    const float olderTexels = TexelsAway(newestGrid, newest.TowardSun + older, extent, tanHalfAngle);
    const float newerTexels = TexelsAway(newestGrid, newest.TowardSun + newer, extent, tanHalfAngle);
    const bool olderFaster = olderTexels >= newerTexels;
    motion.Fast = olderFaster ? older : newer;
    motion.Slow = olderFaster ? newer : older;
    motion.FastTexels = std::max(olderTexels, newerTexels);
    return motion;
}
} // namespace

uint32_t TerrainShadowMapSide(const TerrainShadowExtent& extent)
{
    if (IsEmpty(extent))
        return 0u;
    return std::min(SamplesFor(Diagonal(extent), LatticeCell(extent)), kTerrainShadowMaxSide);
}

float TerrainShadowTexel(const TerrainShadowExtent& extent)
{
    if (IsEmpty(extent))
        return 0.0f;
    const float cell = LatticeCell(extent);
    if (SamplesFor(Diagonal(extent), cell) <= kTerrainShadowMaxSide)
        return cell;
    // The cap's samples span the diagonal.
    return Diagonal(extent) / static_cast<float>(kTerrainShadowMaxSide - 1u) * kCappedTexelMargin;
}

std::optional<TerrainShadowGrid> ComputeTerrainShadowGrid(const TerrainShadowExtent& extent,
                                                          const Mathematics::Vector3& towardSun, float tanHalfAngle)
{
    if (IsEmpty(extent))
        return std::nullopt;
    const float horizontal = std::sqrt(towardSun.x * towardSun.x + towardSun.z * towardSun.z);
    const float up = towardSun.y;
    if (up <= 0.0f)
        return std::nullopt;
    const float length = std::sqrt(horizontal * horizontal + up * up);
    if (horizontal <= length * std::sin(kTerrainShadowZenithDegrees * Mathematics::Pi / 180.0f))
        return std::nullopt;

    TerrainShadowGrid grid;
    grid.SunX = towardSun.x / horizontal;
    grid.SunZ = towardSun.z / horizontal;
    grid.TanElevation = up / horizontal;
    grid.TanLowerEdge = grid.TanElevation;
    if (tanHalfAngle > 0.0f)
        grid.TanLowerEdge = std::tan(std::max(std::atan(grid.TanElevation) - std::atan(tanHalfAngle), 0.0f));
    grid.Texel = TerrainShadowTexel(extent);
    // Half extents of the terrain's rectangle along u and v.
    const float halfU = 0.5f * (std::fabs(grid.SunX) * extent.SizeX + std::fabs(grid.SunZ) * extent.SizeZ);
    const float halfV = 0.5f * (std::fabs(grid.SunZ) * extent.SizeX + std::fabs(grid.SunX) * extent.SizeZ);
    const uint32_t side = TerrainShadowMapSide(extent);
    grid.UMin = -halfU;
    grid.VMin = -halfV;
    grid.SamplesU = std::min(SamplesFor(2.0f * halfU, grid.Texel), side);
    grid.SamplesV = std::min(SamplesFor(2.0f * halfV, grid.Texel), side);
    return grid;
}

float TerrainShadowTipMoveTexels(const TerrainShadowGrid& baked, const TerrainShadowGrid& now,
                                 const TerrainShadowExtent& extent)
{
    if (baked.Texel != now.Texel || !(baked.Texel > 0.0f))
        return std::numeric_limits<float>::infinity();
    const float centre =
        (ShadowTip(now, now.TanElevation, extent) - ShadowTip(baked, baked.TanElevation, extent)).Length();
    const float lowerEdge =
        (ShadowTip(now, now.TanLowerEdge, extent) - ShadowTip(baked, baked.TanLowerEdge, extent)).Length();
    return std::max(centre, lowerEdge) / baked.Texel;
}

TerrainShadowBakePlan PlanTerrainShadowBake(std::span<const TerrainShadowSunSample> history,
                                            const TerrainShadowGrid& published, const TerrainShadowExtent& extent,
                                            float tanHalfAngle)
{
    TerrainShadowBakePlan plan;
    if (history.empty())
        return plan;
    const Mathematics::Vector3& newest = history.back().TowardSun;
    const std::optional<TerrainShadowGrid> newestGrid = ComputeTerrainShadowGrid(extent, newest, tanHalfAngle);
    if (!newestGrid)
        return plan;
    const SunMotion motion = MotionOf(history, *newestGrid, extent, tanHalfAngle);

    // The frames that a map baked for their middle stays within the hold of a sun at the faster half's rate.
    double life = kStandingSunLifeFrames;
    if (!std::isfinite(motion.FastTexels))
        life = 1.0;
    else if (motion.FastTexels > 0.0f)
        life = std::min(1.0 + std::floor(2.0 * kTerrainShadowHoldTexels / motion.FastTexels), kStandingSunLifeFrames);
    const uint32_t lifeParts = static_cast<uint32_t>(std::min(life, double(kTerrainShadowSpreadMaxParts)));

    // The published map shows until the frame before the swap, `parts - 2` frames on.
    const auto publishedAwayAt = [&](const Mathematics::Vector3& velocity, uint32_t frames)
    { return TexelsAway(published, newest + velocity * static_cast<float>(frames), extent, tanHalfAngle); };
    uint32_t parts = lifeParts;
    while (parts >= 2u && publishedAwayAt(motion.Fast, parts - 2u) > kTerrainShadowHoldTexels)
        --parts;
    if (parts < 2u)
    {
        parts = lifeParts;
        while (parts >= 2u && publishedAwayAt(motion.Fast, parts - 2u) >= kTerrainShadowJumpTexels)
            --parts;
    }

    if (publishedAwayAt(motion.Slow, std::max(parts, 1u) - 1u) < kTerrainShadowHoldTexels)
        return plan;
    plan.Action = TerrainShadowBakeAction::AllLines;
    plan.TowardSun = newest;
    if (parts < 2u)
        return plan;
    const double leadFrames = double(parts - 1u) + 0.5 * (life - 1.0);
    const Mathematics::Vector3 towardSun = newest + motion.Slow * static_cast<float>(leadFrames);
    if (!ComputeTerrainShadowGrid(extent, towardSun, tanHalfAngle))
        return plan;
    plan.Action = TerrainShadowBakeAction::Spread;
    plan.Parts = parts;
    plan.TowardSun = towardSun;
    return plan;
}

TerrainShadowLines TerrainShadowSpreadPart(uint32_t samplesV, uint32_t parts, uint32_t nextLine)
{
    if (nextLine >= samplesV)
        return {};
    const uint32_t perPart = (samplesV + std::max(parts, 1u) - 1u) / std::max(parts, 1u);
    return {nextLine, std::min(perPart, samplesV - nextLine)};
}

TerrainShadowLines TerrainShadowDirtyLines(const TerrainShadowGrid& grid, const TerrainShadowExtent& extent,
                                           float minU, float minV, float maxU, float maxV)
{
    if (maxU <= minU || maxV <= minV || grid.SamplesV == 0u || IsEmpty(extent))
        return {};
    // The rectangle's corners relative to the terrain's centre, projected on v.
    const float xs[2] = {(minU - 0.5f) * extent.SizeX, (maxU - 0.5f) * extent.SizeX};
    const float zs[2] = {(minV - 0.5f) * extent.SizeZ, (maxV - 0.5f) * extent.SizeZ};
    float lowV = 0.0f;
    float highV = 0.0f;
    bool first = true;
    for (float x : xs)
    {
        for (float z : zs)
        {
            const float v = z * grid.SunX - x * grid.SunZ;
            lowV = first ? v : std::min(lowV, v);
            highV = first ? v : std::max(highV, v);
            first = false;
        }
    }
    const float reach = LatticeCell(extent);
    const float lowLine = std::floor((lowV - reach - grid.VMin) / grid.Texel);
    const float highLine = std::ceil((highV + reach - grid.VMin) / grid.Texel);
    const float lastLine = static_cast<float>(grid.SamplesV - 1u);
    if (highLine < 0.0f || lowLine > lastLine)
        return {};
    const uint32_t firstLine = static_cast<uint32_t>(std::max(lowLine, 0.0f));
    const uint32_t endLine = static_cast<uint32_t>(std::min(highLine, lastLine)) + 1u;
    return {firstLine, endLine - firstLine};
}

uint32_t TerrainShadowFieldSide(uint32_t mapSide)
{
    return mapSide / 2u;
}

uint32_t TerrainShadowFieldLevels(uint32_t mapSide)
{
    return static_cast<uint32_t>(std::bit_width(TerrainShadowFieldSide(mapSide)));
}

TerrainShadowFieldRange TerrainShadowFieldDirtyRange(uint32_t mapSide, TerrainShadowLines dirty, uint32_t level)
{
    const uint32_t side = TerrainShadowFieldSide(mapSide);
    const uint32_t levels = static_cast<uint32_t>(std::bit_width(side));
    if (side == 0u || level >= levels || dirty.Count == 0u || dirty.First >= mapSide)
        return {};
    uint32_t first = dirty.First;
    uint32_t end = first + std::min(dirty.Count, mapSide - first);
    for (uint32_t l = 0u; l <= level; ++l)
    {
        if (first >= end)
            return {};
        const uint32_t levelSide = std::max(side >> l, 1u);
        first = std::min(first / 2u, levelSide);
        end = std::min((end - 1u) / 2u + 1u, levelSide);
    }
    if (first >= end)
        return {};
    return {first, end};
}

} // namespace GameEngine::CBTTerrain
