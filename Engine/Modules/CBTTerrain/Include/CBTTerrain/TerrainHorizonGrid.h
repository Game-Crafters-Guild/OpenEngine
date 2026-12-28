#pragma once

#include "CBTTerrain/PlanarTerrainBounds.h"
#include "Mathematics/Rect.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace GameEngine::CBTTerrain
{

/// Nested terrain horizon clipmap constants for hemispherical sky visibility (12.0 MiB exact at K = 8).
inline constexpr uint32_t kTerrainHorizonLevels = 3u;
inline constexpr uint32_t kTerrainHorizonResolution = 512u;
inline constexpr uint32_t kTerrainHorizonResMask = kTerrainHorizonResolution - 1u;
inline constexpr uint32_t kTerrainHorizonDefaultDirs = 8u;
inline constexpr uint32_t kTerrainHorizonLayersPerLevel = kTerrainHorizonDefaultDirs / 2u;
inline constexpr uint32_t kTerrainHorizonArrayLayers = kTerrainHorizonLevels * kTerrainHorizonLayersPerLevel;
inline constexpr float kTerrainHorizonBaseTexelSize = 2.0f;
inline constexpr float kTerrainHorizonMinDist = 0.5f;
inline constexpr uint64_t kTerrainHorizonBytesPerTexel = 4ull;
inline constexpr uint64_t kTerrainHorizonExactBytes = 12ull * 1024ull * 1024ull;
// Scroll jumps at or above the 2% border margin (10 texels) expose wrapped data inside the readable interior.
inline constexpr int64_t kTerrainHorizonTeleportTexels = 10;

/// Exact byte size of the default K = 8 horizon clipmap (12 layers x 512 x 512 x 4 B = 12.0 MiB).
constexpr uint64_t TerrainHorizonTextureBytes()
{
    return static_cast<uint64_t>(kTerrainHorizonArrayLayers) * kTerrainHorizonResolution * kTerrainHorizonResolution *
           kTerrainHorizonBytesPerTexel;
}

static_assert(TerrainHorizonTextureBytes() == kTerrainHorizonExactBytes, "12 x 512 x 512 x 4 B = 12.0 MiB exact");

/// One compass sweep direction on the integer clipmap lattice.
struct TerrainHorizonDirection
{
    int32_t StepX = 1;
    int32_t StepZ = 0;
    float StepScale = 1.0f;
    uint32_t LineCount = kTerrainHorizonResolution;
};

/// Persistent integer toroidal origin, per-direction baked origins, dirty and valid direction
/// bitmasks, and round-robin cursor of one clipmap level.
struct TerrainHorizonLevelState
{
    int64_t OriginX = 0;
    int64_t OriginZ = 0;
    std::array<int64_t, kTerrainHorizonDefaultDirs> DirOriginX{};
    std::array<int64_t, kTerrainHorizonDefaultDirs> DirOriginZ{};
    uint32_t DirtyDirMask = 0u;
    uint32_t ValidDirectionMask = 0u;
    uint32_t NextDirCursor = 0u;
    bool Initialized = false;

    bool operator==(const TerrainHorizonLevelState&) const = default;
};

/// One level-and-direction horizon scan dispatch scheduled for the current frame.
struct TerrainHorizonBakeTask
{
    uint32_t Level = 0u;
    uint32_t DirIndex = 0u;
    uint32_t StorageOriginX = 0u;
    uint32_t StorageOriginZ = 0u;
    float TerrainLocalOriginX = 0.0f;
    float TerrainLocalOriginZ = 0.0f;
    float TexelSize = kTerrainHorizonBaseTexelSize;
    uint32_t LineCount = kTerrainHorizonResolution;
};

/// Per-frame horizon bake plan: at most one compass direction per level and a mask of levels to clear first.
struct TerrainHorizonUpdatePlan
{
    std::array<TerrainHorizonBakeTask, kTerrainHorizonLevels> Tasks{};
    std::array<int64_t, kTerrainHorizonLevels> LevelOriginX{};
    std::array<int64_t, kTerrainHorizonLevels> LevelOriginZ{};
    uint32_t TaskCount = 0u;
    uint32_t ClearLevelMask = 0u;
};

/// Toroidal storage origin and valid-direction bitmask lane (std140/std430 uvec4 mirror).
struct TerrainHorizonStorageOriginGPU
{
    uint32_t OriginX = 0u;
    uint32_t OriginZ = 0u;
    uint32_t ValidDirectionMask = 0u;
    uint32_t Pad0 = 0u;
};
static_assert(sizeof(TerrainHorizonStorageOriginGPU) == 16u, "one uvec4 lane (std140)");
static_assert(offsetof(TerrainHorizonStorageOriginGPU, OriginX) == 0u, "OriginX at offset 0");
static_assert(offsetof(TerrainHorizonStorageOriginGPU, OriginZ) == 4u, "OriginZ at offset 4");
static_assert(offsetof(TerrainHorizonStorageOriginGPU, ValidDirectionMask) == 8u, "ValidDirectionMask at offset 8");

/// Render-origin-relative GPU parameters describing all 3 horizon levels (std140/std430 mirror).
struct TerrainHorizonGPUParams
{
    uint32_t LevelCount = 0u;
    uint32_t Resolution = kTerrainHorizonResolution;
    uint32_t DirCount = kTerrainHorizonDefaultDirs;
    float BaseYRel = 0.0f;
    // Per level: x = originRelX, y = originRelZ, z = texelSize, w = 1 / texelSize (relative to render origin).
    std::array<Mathematics::Vector4, kTerrainHorizonLevels> LevelOriginRelXZTexel{};
    // Per level: x = uint(OriginX) & 511, y = uint(OriginZ) & 511, z = ValidDirectionMask (low 8 bits).
    std::array<TerrainHorizonStorageOriginGPU, kTerrainHorizonLevels> LevelStorageOrigin{};
};
static_assert(sizeof(TerrainHorizonGPUParams) == 16u + kTerrainHorizonLevels * 32u, "std140 layout");
static_assert(offsetof(TerrainHorizonGPUParams, LevelOriginRelXZTexel) == 16u, "origins at offset 16");
static_assert(offsetof(TerrainHorizonGPUParams, LevelStorageOrigin) == 16u + kTerrainHorizonLevels * 16u,
              "storage origins follow level origins");

/// Texel spacing in meters for horizon clipmap `level` (baseTexelSize * 4^level).
float TerrainHorizonLevelTexelSize(uint32_t level, float baseTexelSize = kTerrainHorizonBaseTexelSize);

/// Lattice step, step scale, and scanline count for compass direction `dirIndex` in [0..7].
TerrainHorizonDirection TerrainHorizonDirectionInfo(uint32_t dirIndex);

/// Updates snapped toroidal level origins, marks invalidated levels for clearing, and schedules one dirty
/// compass direction per level via round-robin cursor. Dirty bits stay set until CommitTerrainHorizonPlan.
TerrainHorizonUpdatePlan PlanTerrainHorizonUpdate(
    std::array<TerrainHorizonLevelState, kTerrainHorizonLevels>& levels, double anchorX, double anchorZ,
    const PlanarTerrainBounds& terrain, const Mathematics::Rect& dirtyUV, bool forceFullRebuild,
    float baseTexelSize = kTerrainHorizonBaseTexelSize);

/// Clears the dirty direction bits and advances round-robin cursors for a recorded `plan`.
void CommitTerrainHorizonPlan(std::array<TerrainHorizonLevelState, kTerrainHorizonLevels>& levels,
                              const TerrainHorizonUpdatePlan& plan);

/// Builds the render-origin-relative GPU parameter block matching `levels` for sky-visibility consumers.
TerrainHorizonGPUParams BuildTerrainHorizonGPUParams(
    const std::array<TerrainHorizonLevelState, kTerrainHorizonLevels>& levels,
    const Mathematics::WorldPosition& renderOriginWS, double terrainBaseY,
    float baseTexelSize = kTerrainHorizonBaseTexelSize);

} // namespace GameEngine::CBTTerrain
