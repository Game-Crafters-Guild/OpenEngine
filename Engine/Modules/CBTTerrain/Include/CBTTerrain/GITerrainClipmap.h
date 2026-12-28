#pragma once

#include "CBTTerrain/PlanarTerrainBounds.h"
#include "Types/Color.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace GameEngine::CBTTerrain
{

/// Form 1 nested height and diffuse-albedo clipmap for the GI trace scene (GI after-release survey, trace scene):
/// 9 levels of 256 x 256 texels (spacing 2^L m, reaching 32 km) plus an 8-mip min/max pyramid (<= 6.00 MiB).
inline constexpr uint32_t kGITerrainClipmapLevels = 9u;
inline constexpr uint32_t kGITerrainClipmapRes = 256u;
inline constexpr uint32_t kGITerrainClipmapResMask = kGITerrainClipmapRes - 1u;
inline constexpr float kGITerrainClipmapBaseTexelSize = 1.0f;
inline constexpr uint32_t kGITerrainClipmapMinMaxRes = 128u;
inline constexpr uint32_t kGITerrainClipmapMinMaxMips = 8u;
inline constexpr uint32_t kGITerrainClipmapMaxMarchSteps = 160u;
inline constexpr uint64_t kGITerrainClipmapMaxBytes = 6ull * 1024ull * 1024ull;
/// Altitude above a spherical planet's base sphere where the ground clipmap hands off cleanly (LevelCount = 0).
inline constexpr float kGITerrainClipmapOrbitalHandoffAltitude = 32000.0f;
/// Maximum tangent-plane drift before re-centering the spherical frame: min(0.05 R, 2048 m).
inline constexpr double kGITerrainClipmapMaxSphereReanchorMeters = 2048.0;
inline constexpr double kGITerrainClipmapSphereReanchorRadiusRatio = 0.05;

/// Sentinel min/max values written when no valid terrain texel lies in a pyramid cell (minH > maxH).
inline constexpr float kGITerrainClipmapInvalidMinH = 1.0e20f;
inline constexpr float kGITerrainClipmapInvalidMaxH = -1.0e20f;

/// Exact byte size of the 9-layer 256x256 RG32_UINT base storage array (4.50 MiB).
constexpr uint64_t GITerrainClipmapBaseBytes()
{
    constexpr uint64_t kBytesPerTexel = 8ull;
    return static_cast<uint64_t>(kGITerrainClipmapLevels) * kGITerrainClipmapRes * kGITerrainClipmapRes *
           kBytesPerTexel;
}

/// Exact byte size of the 9-layer 128x128 (8 mips) RG32_FLOAT min/max pyramid array (~1.50 MiB).
constexpr uint64_t GITerrainClipmapMinMaxBytes()
{
    constexpr uint64_t kBytesPerTexel = 8ull;
    uint64_t texelsPerLayer = 0ull;
    uint32_t side = kGITerrainClipmapMinMaxRes;
    for (uint32_t mip = 0u; mip < kGITerrainClipmapMinMaxMips; ++mip)
    {
        texelsPerLayer += static_cast<uint64_t>(side) * side;
        side = side > 1u ? (side >> 1u) : 1u;
    }
    return static_cast<uint64_t>(kGITerrainClipmapLevels) * texelsPerLayer * kBytesPerTexel;
}

/// Exact total GPU texture byte budget of the Form 1 terrain clipmap (<= 6.00 MiB).
constexpr uint64_t GITerrainClipmapTotalBytes()
{
    return GITerrainClipmapBaseBytes() + GITerrainClipmapMinMaxBytes();
}

static_assert(GITerrainClipmapBaseBytes() == 4718592ull, "9 x 256^2 x 8 B = 4.50 MiB exact");
static_assert(GITerrainClipmapMinMaxBytes() == 1572840ull, "9 x 21,845 x 8 B = ~1.50 MiB exact");
static_assert(GITerrainClipmapTotalBytes() <= kGITerrainClipmapMaxBytes, "Form 1 clipmap exceeds 6.00 MiB cap");

/// One packed base clipmap texel (RG32_UINT): world height bits plus unorm4x8(baseColorLinear, valid).
struct GITerrainClipmapTexel
{
    uint32_t HeightBits = 0u;
    uint32_t ColorAndValid = 0u;
};

/// Persistent integer toroidal grid origin of one clipmap level (world corner = Origin * texelSize).
struct GITerrainClipmapLevelState
{
    int64_t OriginX = 0;
    int64_t OriginZ = 0;
    bool Initialized = false;

    bool operator==(const GITerrainClipmapLevelState&) const = default;
};

/// Terrain-UV dirty rectangle [MinU, MaxU] x [MinV, MaxV] from height edits or page changes.
struct GITerrainClipmapDirtyUV
{
    float MinU = 0.0f;
    float MinV = 0.0f;
    float MaxU = 0.0f;
    float MaxV = 0.0f;

    bool HasArea() const { return MaxU > MinU && MaxV > MinV; }
};

/// One rectangular sub-region of a clipmap level to re-bake into the toroidal base texture.
struct GITerrainClipmapBakeRect
{
    uint32_t Level = 0u;
    int64_t GridOriginX = 0;
    int64_t GridOriginZ = 0;
    uint32_t StorageOriginX = 0u;
    uint32_t StorageOriginZ = 0u;
    uint32_t Width = 0u;
    uint32_t Height = 0u;
    // Exact double-precision offset from the terrain corner to GridOrigin in meters, rounded once.
    float TerrainLocalOriginX = 0.0f;
    float TerrainLocalOriginZ = 0.0f;
    float TexelSize = kGITerrainClipmapBaseTexelSize;
};

/// Incremental update plan for one frame: bake rectangles and the bitmask of levels needing min/max rebuilds.
struct GITerrainClipmapUpdatePlan
{
    std::vector<GITerrainClipmapBakeRect> Rects;
    uint32_t DirtyLevelMask = 0u;

    bool HasWork() const { return !Rects.empty() && DirtyLevelMask != 0u; }
};

/// Toroidal storage origin lane (std140/std430 uvec4 mirror).
struct GITerrainClipmapStorageOriginGPU
{
    uint32_t OriginX = 0u;
    uint32_t OriginZ = 0u;
    uint32_t Pad0 = 0u;
    uint32_t Pad1 = 0u;
};
static_assert(sizeof(GITerrainClipmapStorageOriginGPU) == 16u);

/// Double-precision tangent-plane frame anchored on a spherical planet base sphere at TangentPointWS.
struct GITerrainClipmapTangentFrame
{
    Mathematics::WorldPosition PlanetCenterWS{};
    Mathematics::WorldPosition TangentPointWS{};
    Mathematics::Vector3F64 Right{1.0, 0.0, 0.0};
    Mathematics::Vector3F64 Up{0.0, 1.0, 0.0};
    Mathematics::Vector3F64 Forward{0.0, 0.0, 1.0};
    double PlanetRadius = 0.0;
    double Kappa = 0.0;

    bool IsValid() const
    {
        const float radiusF = static_cast<float>(PlanetRadius);
        const float kappaF = static_cast<float>(Kappa);
        return std::isfinite(PlanetRadius) && PlanetRadius > 0.0 && std::isfinite(Kappa) && Kappa > 0.0 &&
               std::isfinite(radiusF) && radiusF > 0.0f && std::isfinite(kappaF) && kappaF > 0.0f;
    }
};

/// GPU parameter block describing all 9 clipmap levels relative to the viewpoint anchor.
/// Mirrors GE_GITerrainClipmapDesc (gi_terrain_march.glsl), GITerrainClipmapProbeUBO
/// (gi_terrain_march_probe.comp), and GIReferenceParamsBlock (gi_reference_pathtrace.comp).
struct GITerrainClipmapGPUParams
{
    uint32_t LevelCount = 0u;
    uint32_t Resolution = kGITerrainClipmapRes;
    float BaseTexelSize = kGITerrainClipmapBaseTexelSize;
    uint32_t MaxMarchSteps = kGITerrainClipmapMaxMarchSteps;
    // Per level: x = originRelX, y = originRelZ, z = texelSize, w = 1 / texelSize.
    std::array<Mathematics::Vector4, kGITerrainClipmapLevels> LevelOriginRelXZTexel{};
    // Per level: x = uint(OriginX) & 255, y = uint(OriginZ) & 255.
    std::array<GITerrainClipmapStorageOriginGPU, kGITerrainClipmapLevels> LevelStorageOrigin{};
    // Curvature: x = tanOriginRelX, y = tanOriginRelZ, z = kappa (0 planar, 1/(2*R) spherical), w = planetRadius.
    Mathematics::Vector4 CurvatureParams{0.0f, 0.0f, 0.0f, 0.0f};
    // Orthonormal tangent basis in world space (identity for planar); TangentUp.w carries tanOriginRelY.
    Mathematics::Vector4 TangentRight{1.0f, 0.0f, 0.0f, 0.0f};
    Mathematics::Vector4 TangentUp{0.0f, 1.0f, 0.0f, 0.0f};
    Mathematics::Vector4 TangentForward{0.0f, 0.0f, 1.0f, 0.0f};
};
static_assert(sizeof(GITerrainClipmapGPUParams) == 16u + kGITerrainClipmapLevels * 32u + 64u);
static_assert(offsetof(GITerrainClipmapGPUParams, LevelOriginRelXZTexel) == 16u);
static_assert(offsetof(GITerrainClipmapGPUParams, LevelStorageOrigin) == 16u + kGITerrainClipmapLevels * 16u);
static_assert(offsetof(GITerrainClipmapGPUParams, CurvatureParams) == 16u + kGITerrainClipmapLevels * 32u);
static_assert(offsetof(GITerrainClipmapGPUParams, TangentRight) == 16u + kGITerrainClipmapLevels * 32u + 16u);
static_assert(offsetof(GITerrainClipmapGPUParams, TangentUp) == 16u + kGITerrainClipmapLevels * 32u + 32u);
static_assert(offsetof(GITerrainClipmapGPUParams, TangentForward) == 16u + kGITerrainClipmapLevels * 32u + 48u);

/// Texel spacing in meters for clipmap level `level` (baseTexelSize * 2^level).
float GITerrainClipmapLevelTexelSize(uint32_t level, float baseTexelSize = kGITerrainClipmapBaseTexelSize);

/// Packs world height and linear diffuse base color + validity flag identically to GLSL packUnorm4x8.
GITerrainClipmapTexel PackGITerrainClipmapTexel(float heightWS, const ColorLinear& baseColorLinear, bool valid);

/// Unpacks a base clipmap texel packed by PackGITerrainClipmapTexel or the GPU bake kernel.
void UnpackGITerrainClipmapTexel(GITerrainClipmapTexel texel, float& outHeightWS, ColorLinear& outBaseColorLinear,
                                 bool& outValid);

/// Computes whole-texel toroidal scroll stripes and dirty terrain edit rectangles for all 9 levels,
/// advancing `levels` to the snapped origins for `(anchorX, anchorZ)`.
GITerrainClipmapUpdatePlan PlanGITerrainClipmapUpdate(
    std::array<GITerrainClipmapLevelState, kGITerrainClipmapLevels>& levels, double anchorX, double anchorZ,
    const PlanarTerrainBounds& terrain, const GITerrainClipmapDirtyUV& dirtyUV, bool forceFullRebuild,
    float baseTexelSize = kGITerrainClipmapBaseTexelSize);

/// Builds the anchor-relative GPU parameter block matching `levels` for planar terrain.
GITerrainClipmapGPUParams BuildGITerrainClipmapGPUParams(
    const std::array<GITerrainClipmapLevelState, kGITerrainClipmapLevels>& levels, double anchorX, double anchorZ,
    float baseTexelSize = kGITerrainClipmapBaseTexelSize, uint32_t maxMarchSteps = kGITerrainClipmapMaxMarchSteps);

/// Returns double-precision altitude in meters above a spherical planet's base radius, or NaN on invalid input.
double ComputeGITerrainClipmapPlanetAltitude(const Mathematics::WorldPosition& planetCenterWS, double planetRadius,
                                             const Mathematics::WorldPosition& pointWS);

/// Builds an orthonormal double-precision tangent frame (Right x Up = Forward) on a planet sphere at `anchorWS`.
bool BuildGITerrainClipmapTangentFrame(const Mathematics::WorldPosition& planetCenterWS, double planetRadius,
                                       const Mathematics::WorldPosition& anchorWS,
                                       GITerrainClipmapTangentFrame& outFrame);

/// Computes whole-texel toroidal scroll stripes in spherical tangent-plane space around `centerWS`.
GITerrainClipmapUpdatePlan PlanGITerrainClipmapSphericalUpdate(
    std::array<GITerrainClipmapLevelState, kGITerrainClipmapLevels>& levels,
    const GITerrainClipmapTangentFrame& frame, const Mathematics::WorldPosition& centerWS, bool forceFullRebuild,
    float baseTexelSize = kGITerrainClipmapBaseTexelSize);

/// Builds the anchor-relative spherical GPU parameter block in double precision before narrowing once to float32.
GITerrainClipmapGPUParams BuildGITerrainClipmapSphericalGPUParams(
    const std::array<GITerrainClipmapLevelState, kGITerrainClipmapLevels>& levels,
    const GITerrainClipmapTangentFrame& frame, const Mathematics::WorldPosition& anchorOriginWS,
    float baseTexelSize = kGITerrainClipmapBaseTexelSize, uint32_t maxMarchSteps = kGITerrainClipmapMaxMarchSteps);

} // namespace GameEngine::CBTTerrain
