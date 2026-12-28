#include "CBTTerrain/TerrainHorizonGrid.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace GameEngine::CBTTerrain
{

namespace
{
constexpr uint32_t kAllDirsMask = (1u << kTerrainHorizonDefaultDirs) - 1u;
constexpr uint32_t kDirMask = kTerrainHorizonDefaultDirs - 1u;
constexpr uint32_t kDiagonalLineCount = 2u * kTerrainHorizonResolution - 1u;

int64_t SnapLevelOrigin(double anchorMeters, float texelSize)
{
    if (!std::isfinite(anchorMeters) || !std::isfinite(texelSize) || texelSize <= 0.0f)
        return 0;
    const double texels = std::floor(anchorMeters / static_cast<double>(texelSize));
    const int64_t halfRes = static_cast<int64_t>(kTerrainHorizonResolution / 2u);
    return static_cast<int64_t>(texels) - halfRes;
}

uint32_t WrapStorageCoord(int64_t gridCoord)
{
    return static_cast<uint32_t>(static_cast<uint64_t>(gridCoord) & static_cast<uint64_t>(kTerrainHorizonResMask));
}

uint64_t AbsDiffI64(int64_t a, int64_t b)
{
    return a >= b ? static_cast<uint64_t>(a) - static_cast<uint64_t>(b)
                  : static_cast<uint64_t>(b) - static_cast<uint64_t>(a);
}

uint32_t NextDirtyDirection(uint32_t dirtyMask, uint32_t cursor)
{
    for (uint32_t step = 0u; step < kTerrainHorizonDefaultDirs; ++step)
    {
        const uint32_t dir = (cursor + step) & kDirMask;
        if ((dirtyMask & (1u << dir)) != 0u)
            return dir;
    }
    return cursor & kDirMask;
}
} // namespace

float TerrainHorizonLevelTexelSize(uint32_t level, float baseTexelSize)
{
    const uint32_t clamped = std::min(level, kTerrainHorizonLevels - 1u);
    const float safeBase = std::max(baseTexelSize, 1.0e-3f);
    return safeBase * static_cast<float>(1u << (2u * clamped));
}

TerrainHorizonDirection TerrainHorizonDirectionInfo(uint32_t dirIndex)
{
    constexpr float kSqrt2 = std::numbers::sqrt2_v<float>;
    switch (dirIndex & kDirMask)
    {
    case 0u: return {1, 0, 1.0f, kTerrainHorizonResolution};
    case 1u: return {1, 1, kSqrt2, kDiagonalLineCount};
    case 2u: return {0, 1, 1.0f, kTerrainHorizonResolution};
    case 3u: return {-1, 1, kSqrt2, kDiagonalLineCount};
    case 4u: return {-1, 0, 1.0f, kTerrainHorizonResolution};
    case 5u: return {-1, -1, kSqrt2, kDiagonalLineCount};
    case 6u: return {0, -1, 1.0f, kTerrainHorizonResolution};
    default: return {1, -1, kSqrt2, kDiagonalLineCount};
    }
}

TerrainHorizonUpdatePlan PlanTerrainHorizonUpdate(
    std::array<TerrainHorizonLevelState, kTerrainHorizonLevels>& levels, double anchorX, double anchorZ,
    const PlanarTerrainBounds& terrain, const Mathematics::Rect& dirtyUV, bool forceFullRebuild,
    float baseTexelSize)
{
    TerrainHorizonUpdatePlan plan{};
    if (!terrain.IsValid() || !std::isfinite(anchorX) || !std::isfinite(anchorZ))
        return plan;

    const bool hasEdit = !dirtyUV.IsEmpty();

    for (uint32_t level = 0u; level < kTerrainHorizonLevels; ++level)
    {
        TerrainHorizonLevelState& state = levels[level];
        const float texelSize = TerrainHorizonLevelTexelSize(level, baseTexelSize);
        const int64_t targetOriginX = SnapLevelOrigin(anchorX, texelSize);
        const int64_t targetOriginZ = SnapLevelOrigin(anchorZ, texelSize);

        const bool wasInit = state.Initialized;
        bool exceedsMargin = false;
        if (wasInit && state.ValidDirectionMask != 0u)
        {
            for (uint32_t d = 0u; d < kTerrainHorizonDefaultDirs; ++d)
            {
                if ((state.ValidDirectionMask & (1u << d)) == 0u)
                    continue;
                if (AbsDiffI64(targetOriginX, state.DirOriginX[d]) >=
                        static_cast<uint64_t>(kTerrainHorizonTeleportTexels) ||
                    AbsDiffI64(targetOriginZ, state.DirOriginZ[d]) >=
                        static_cast<uint64_t>(kTerrainHorizonTeleportTexels))
                {
                    exceedsMargin = true;
                    break;
                }
            }
        }
        const bool scrolled = !wasInit || targetOriginX != state.OriginX || targetOriginZ != state.OriginZ;

        if (forceFullRebuild || exceedsMargin)
            plan.ClearLevelMask |= (1u << level);

        if (forceFullRebuild || exceedsMargin || scrolled || hasEdit)
        {
            state.OriginX = targetOriginX;
            state.OriginZ = targetOriginZ;
            state.Initialized = true;
            state.DirtyDirMask = kAllDirsMask;
        }

        plan.LevelOriginX[level] = state.OriginX;
        plan.LevelOriginZ[level] = state.OriginZ;

        if (state.DirtyDirMask == 0u)
            continue;

        const uint32_t dirIndex = NextDirtyDirection(state.DirtyDirMask, state.NextDirCursor);
        const TerrainHorizonDirection dirInfo = TerrainHorizonDirectionInfo(dirIndex);

        TerrainHorizonBakeTask task{};
        task.Level = level;
        task.DirIndex = dirIndex;
        task.StorageOriginX = WrapStorageCoord(state.OriginX);
        task.StorageOriginZ = WrapStorageCoord(state.OriginZ);
        task.TerrainLocalOriginX =
            static_cast<float>(static_cast<double>(state.OriginX) * static_cast<double>(texelSize) - terrain.TerrainX);
        task.TerrainLocalOriginZ =
            static_cast<float>(static_cast<double>(state.OriginZ) * static_cast<double>(texelSize) - terrain.TerrainZ);
        task.TexelSize = texelSize;
        task.LineCount = dirInfo.LineCount;
        plan.Tasks[plan.TaskCount++] = task;
    }

    return plan;
}

void CommitTerrainHorizonPlan(std::array<TerrainHorizonLevelState, kTerrainHorizonLevels>& levels,
                              const TerrainHorizonUpdatePlan& plan)
{
    for (uint32_t level = 0u; level < kTerrainHorizonLevels; ++level)
    {
        if ((plan.ClearLevelMask & (1u << level)) != 0u)
            levels[level].ValidDirectionMask = 0u;
    }

    const uint32_t count = std::min(plan.TaskCount, kTerrainHorizonLevels);
    for (uint32_t i = 0u; i < count; ++i)
    {
        const TerrainHorizonBakeTask& task = plan.Tasks[i];
        if (task.Level >= kTerrainHorizonLevels)
            continue;
        TerrainHorizonLevelState& state = levels[task.Level];
        const uint32_t dir = task.DirIndex & kDirMask;
        state.DirtyDirMask &= ~(1u << dir);
        state.ValidDirectionMask |= (1u << dir);
        state.DirOriginX[dir] = plan.LevelOriginX[task.Level];
        state.DirOriginZ[dir] = plan.LevelOriginZ[task.Level];
        state.NextDirCursor = (dir + 1u) & kDirMask;
    }
}

TerrainHorizonGPUParams BuildTerrainHorizonGPUParams(
    const std::array<TerrainHorizonLevelState, kTerrainHorizonLevels>& levels,
    const Mathematics::WorldPosition& renderOriginWS, double terrainBaseY, float baseTexelSize)
{
    TerrainHorizonGPUParams gpu{};
    gpu.LevelCount = kTerrainHorizonLevels;
    gpu.Resolution = kTerrainHorizonResolution;
    gpu.DirCount = kTerrainHorizonDefaultDirs;
    gpu.BaseYRel = static_cast<float>(terrainBaseY - renderOriginWS.Y);
    for (uint32_t level = 0u; level < kTerrainHorizonLevels; ++level)
    {
        const float texelSize = TerrainHorizonLevelTexelSize(level, baseTexelSize);
        const double worldOriginX = static_cast<double>(levels[level].OriginX) * static_cast<double>(texelSize);
        const double worldOriginZ = static_cast<double>(levels[level].OriginZ) * static_cast<double>(texelSize);
        gpu.LevelOriginRelXZTexel[level] = Mathematics::Vector4(
            static_cast<float>(worldOriginX - renderOriginWS.X), static_cast<float>(worldOriginZ - renderOriginWS.Z),
            texelSize, 1.0f / texelSize);
        gpu.LevelStorageOrigin[level] = {WrapStorageCoord(levels[level].OriginX),
                                         WrapStorageCoord(levels[level].OriginZ),
                                         levels[level].ValidDirectionMask & kAllDirsMask, 0u};
    }
    return gpu;
}

} // namespace GameEngine::CBTTerrain
