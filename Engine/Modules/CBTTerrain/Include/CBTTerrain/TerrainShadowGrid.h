#pragma once

#include "Mathematics/Vector3.h"

#include <cstdint>
#include <optional>
#include <span>

namespace GameEngine::CBTTerrain
{

// The geometry of a terrain's sun-space clearance map (terrain_shadow.glsl): a grid whose axis u
// runs along the sun's horizontal direction and v across it, centred on the terrain, covering the
// terrain's rectangle at any sun azimuth. Mirrors GE_TerrainShadowGrid without its positions, which
// the publisher supplies in each consumer's frame.

// The largest map side in texels. A terrain whose diagonal needs more samples gets a coarser texel
// rather than a larger map (R4: 4096 m at 1 m cells, 1.41 m texels, 64 MiB).
inline constexpr uint32_t kTerrainShadowMaxSide = 4096u;
// Samples per bake line the kernel covers (256 threads x 16 samples): the cap above.
inline constexpr uint32_t kTerrainShadowLineCapacity = 4096u;
// Within this angle of the zenith (degrees) the sun casts no terrain shadow worth a bake.
inline constexpr float kTerrainShadowZenithDegrees = 0.5f;
// The part of one map texel by which the published map's sun may differ from a steady sun: a standing sun bakes again
// at this move, and a moving sun's spread bakes for the middle of the frames in which its map stays within it.
inline constexpr float kTerrainShadowHoldTexels = 0.25f;
// The move, in texels of the shadow map, at which the map bakes again in one frame rather than over a spread: two
// holds. No frame shows a map this far from its sun, and a steady sun never reaches it.
inline constexpr float kTerrainShadowJumpTexels = 2.0f * kTerrainShadowHoldTexels;
// The most frames that one spread bake takes. A part of the largest map (4096 lines) is then 512 workgroups of the
// first step and 8192 of the second, which still fill the GPU.
inline constexpr uint32_t kTerrainShadowSpreadMaxParts = 8u;
// The frames of sun motion that a spread plan reads: an older and a newer half of 8 frames.
inline constexpr uint32_t kTerrainShadowSunHistory = 16u;

struct TerrainShadowExtent
{
    // The terrain's extent in metres and its lattice cells per axis (height texture size - 1).
    float SizeX = 0.0f;
    float SizeZ = 0.0f;
    uint32_t CellsX = 0;
    uint32_t CellsZ = 0;
    // Meters per normalized height: the most a caster can stand above a receiver.
    float HeightRange = 0.0f;

    bool operator==(const TerrainShadowExtent&) const = default;
};

struct TerrainShadowGrid
{
    // The sun's horizontal direction (unit length) and tan of its elevation.
    float SunX = 0.0f;
    float SunZ = 0.0f;
    float TanElevation = 0.0f;
    // tan of the elevation of the sun disc's lower edge, not below the horizon: the second ray the
    // bake follows, for the occluder of a lit receiver's penumbra. TanElevation for a point sun.
    float TanLowerEdge = 0.0f;
    // Metres between samples, the first sample's u and v relative to the terrain's centre, and the
    // samples per line and lines in use (both at most the map side).
    float Texel = 0.0f;
    float UMin = 0.0f;
    float VMin = 0.0f;
    uint32_t SamplesU = 0;
    uint32_t SamplesV = 0;

    // Exact: a grid differs whenever the sun moved at all. TerrainShadowTipMoveTexels decides when the move needs a
    // bake.
    bool operator==(const TerrainShadowGrid&) const = default;
};

// The lines of a bake dispatch.
struct TerrainShadowLines
{
    uint32_t First = 0;
    uint32_t Count = 0;
};

// A half-open texel range [First, End) along one axis of a lit-field mip level.
struct TerrainShadowFieldRange
{
    uint32_t First = 0;
    uint32_t End = 0;

    uint32_t Count() const { return End > First ? End - First : 0u; }
    bool Empty() const { return First >= End; }
    bool operator==(const TerrainShadowFieldRange&) const = default;
};

// The lit field's level-0 side (half the map's side) and mip-level count for a `mapSide` square map.
// Both are zero when `mapSide < 2`.
uint32_t TerrainShadowFieldSide(uint32_t mapSide);
uint32_t TerrainShadowFieldLevels(uint32_t mapSide);

// The half-open texel range [First, End) along one axis of lit-field `level` whose 2 x 2 reduction
// reads at least one clearance-map index in `[dirty.First, dirty.First + dirty.Count)`. Empty when
// `mapSide < 2`, `level` is out of range, `dirty` is empty, or every modified map index lies past
// the samples that `level` reads (the trailing odd row/column of a non-power-of-two level).
TerrainShadowFieldRange TerrainShadowFieldDirtyRange(uint32_t mapSide, TerrainShadowLines dirty, uint32_t level);

// The map's side in texels and its texel in metres for `extent`: one lattice cell, enlarged so the
// terrain's diagonal (its widest extent at any azimuth) fits within kTerrainShadowMaxSide. The map
// is allocated at this side once, so a turning sun never reallocates it. Zero for an empty extent.
uint32_t TerrainShadowMapSide(const TerrainShadowExtent& extent);
float TerrainShadowTexel(const TerrainShadowExtent& extent);

// The grid for the sun along `towardSun` (unit or not) whose disc has the angular radius
// atan(tanHalfAngle) (0: a point sun), or none when the sun casts no terrain shadow: at or below the
// horizon, or within kTerrainShadowZenithDegrees of the zenith.
std::optional<TerrainShadowGrid> ComputeTerrainShadowGrid(const TerrainShadowExtent& extent,
                                                          const Mathematics::Vector3& towardSun, float tanHalfAngle);

// How far, in texels of `baked`, the sun's move from `baked` to `now` moves the tip of the terrain's longest shadow
// (a caster HeightRange high, at most the terrain's diagonal long; the larger move of the disc's centre and lower
// edge). Infinite when the texels differ.
float TerrainShadowTipMoveTexels(const TerrainShadowGrid& baked, const TerrainShadowGrid& now,
                                 const TerrainShadowExtent& extent);

// The sun of one frame: the direction toward it (unit or not) and the frame index.
struct TerrainShadowSunSample
{
    Mathematics::Vector3 TowardSun{};
    uint64_t Frame = 0;
};

enum class TerrainShadowBakeAction : uint8_t
{
    // The published map stays.
    Hold,
    // Every line in this frame, for the newest sun.
    AllLines,
    // A spread of Parts frames into the second set, for the sun TowardSun.
    Spread,
};

struct TerrainShadowBakePlan
{
    TerrainShadowBakeAction Action = TerrainShadowBakeAction::Hold;
    uint32_t Parts = 0;
    Mathematics::Vector3 TowardSun{};
};

// What a frame with no spread bakes, from the last suns (`history`, oldest first) and the `published` grid, which is
// under kTerrainShadowJumpTexels from the newest sun. A spread starts when the published map would leave the hold by
// its swap, and bakes the slower half's sun at the middle of the map's life, which the faster half's rate sets.
TerrainShadowBakePlan PlanTerrainShadowBake(std::span<const TerrainShadowSunSample> history,
                                            const TerrainShadowGrid& published, const TerrainShadowExtent& extent,
                                            float tanHalfAngle);

// The lines of one frame's part of a spread bake of `samplesV` lines in `parts` parts that has baked the lines
// before `nextLine`: at most ceil(samplesV / parts) lines from `nextLine`. Empty when no line is left.
TerrainShadowLines TerrainShadowSpreadPart(uint32_t samplesV, uint32_t parts, uint32_t nextLine);

// The lines whose samples read heights inside the terrain-UV rectangle [minU, maxU] x [minV, maxV]
// (an edit's dirty rect): a sample's bilinear height reaches one lattice cell around it. Whole lines
// are re-baked, since a caster shadows everything downwind of it on its line. Empty for an empty
// rectangle.
TerrainShadowLines TerrainShadowDirtyLines(const TerrainShadowGrid& grid, const TerrainShadowExtent& extent,
                                           float minU, float minV, float maxU, float maxV);

} // namespace GameEngine::CBTTerrain
