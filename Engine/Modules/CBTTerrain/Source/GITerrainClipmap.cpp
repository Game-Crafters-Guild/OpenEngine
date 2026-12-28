#include "CBTTerrain/GITerrainClipmap.h"

#include "Mathematics/Interpolation.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

namespace GameEngine::CBTTerrain
{

namespace
{
uint32_t EncodeUnorm8(float value)
{
    const float clamped = Math::Clamp01(std::isfinite(value) ? value : 0.0f);
    return static_cast<uint32_t>(std::lround(clamped * 255.0f)) & 0xFFu;
}

GITerrainClipmapBakeRect MakeBakeRect(uint32_t level, int64_t gridOriginX, int64_t gridOriginZ, uint32_t width,
                                      uint32_t height, double texelSize, double originOffsetX, double originOffsetZ)
{
    GITerrainClipmapBakeRect rect{};
    rect.Level = level;
    rect.GridOriginX = gridOriginX;
    rect.GridOriginZ = gridOriginZ;
    rect.StorageOriginX = static_cast<uint32_t>(gridOriginX) & kGITerrainClipmapResMask;
    rect.StorageOriginZ = static_cast<uint32_t>(gridOriginZ) & kGITerrainClipmapResMask;
    rect.Width = width;
    rect.Height = height;
    rect.TerrainLocalOriginX = static_cast<float>(static_cast<double>(gridOriginX) * texelSize - originOffsetX);
    rect.TerrainLocalOriginZ = static_cast<float>(static_cast<double>(gridOriginZ) * texelSize - originOffsetZ);
    rect.TexelSize = static_cast<float>(texelSize);
    return rect;
}

bool IsFiniteWorldPos(const Mathematics::WorldPosition& p)
{
    return std::isfinite(p.X) && std::isfinite(p.Y) && std::isfinite(p.Z);
}

void PlanLevelScrollRects(uint32_t level, GITerrainClipmapLevelState& state, int64_t newOriginX, int64_t newOriginZ,
                          double texelSize, double originOffsetX, double originOffsetZ, bool forceFullRebuild,
                          bool hasDirtyWorldRect, double dirtyMinWorldX, double dirtyMaxWorldX, double dirtyMinWorldZ,
                          double dirtyMaxWorldZ, GITerrainClipmapUpdatePlan& plan)
{
    constexpr int64_t kRes = static_cast<int64_t>(kGITerrainClipmapRes);
    const int64_t dx = newOriginX - state.OriginX;
    const int64_t dz = newOriginZ - state.OriginZ;
    const bool full = forceFullRebuild || !state.Initialized || std::abs(dx) >= kRes || std::abs(dz) >= kRes;

    if (full)
    {
        plan.Rects.push_back(MakeBakeRect(level, newOriginX, newOriginZ, kGITerrainClipmapRes, kGITerrainClipmapRes,
                                          texelSize, originOffsetX, originOffsetZ));
        plan.DirtyLevelMask |= (1u << level);
    }
    else
    {
        const int64_t overlapMinX = std::max(state.OriginX, newOriginX);
        const int64_t overlapEndX = std::min(state.OriginX + kRes, newOriginX + kRes);
        const int64_t overlapMinZ = std::max(state.OriginZ, newOriginZ);
        const int64_t overlapEndZ = std::min(state.OriginZ + kRes, newOriginZ + kRes);
        if (dx != 0)
        {
            const int64_t stripeX = dx > 0 ? (state.OriginX + kRes) : newOriginX;
            const uint32_t stripeW = static_cast<uint32_t>(std::abs(dx));
            plan.Rects.push_back(MakeBakeRect(level, stripeX, newOriginZ, stripeW, kGITerrainClipmapRes, texelSize,
                                              originOffsetX, originOffsetZ));
            plan.DirtyLevelMask |= (1u << level);
        }
        if (dz != 0 && overlapEndX > overlapMinX)
        {
            // Exclude the X stripe already scheduled above so the corner is baked once.
            const int64_t stripeZ = dz > 0 ? (state.OriginZ + kRes) : newOriginZ;
            const uint32_t stripeH = static_cast<uint32_t>(std::abs(dz));
            const uint32_t overlapW = static_cast<uint32_t>(overlapEndX - overlapMinX);
            plan.Rects.push_back(
                MakeBakeRect(level, overlapMinX, stripeZ, overlapW, stripeH, texelSize, originOffsetX, originOffsetZ));
            plan.DirtyLevelMask |= (1u << level);
        }
        if (hasDirtyWorldRect && overlapEndX > overlapMinX && overlapEndZ > overlapMinZ)
        {
            // Clip to the non-stripe interior so scroll stripes and dirty edits write disjoint texels.
            const int64_t minGx =
                std::max(overlapMinX, static_cast<int64_t>(std::floor(dirtyMinWorldX / texelSize)) - 1);
            const int64_t maxGx =
                std::min(overlapEndX - 1, static_cast<int64_t>(std::ceil(dirtyMaxWorldX / texelSize)) + 1);
            const int64_t minGz =
                std::max(overlapMinZ, static_cast<int64_t>(std::floor(dirtyMinWorldZ / texelSize)) - 1);
            const int64_t maxGz =
                std::min(overlapEndZ - 1, static_cast<int64_t>(std::ceil(dirtyMaxWorldZ / texelSize)) + 1);
            if (maxGx >= minGx && maxGz >= minGz)
            {
                plan.Rects.push_back(MakeBakeRect(level, minGx, minGz, static_cast<uint32_t>(maxGx - minGx + 1),
                                                  static_cast<uint32_t>(maxGz - minGz + 1), texelSize, originOffsetX,
                                                  originOffsetZ));
                plan.DirtyLevelMask |= (1u << level);
            }
        }
    }

    state.OriginX = newOriginX;
    state.OriginZ = newOriginZ;
    state.Initialized = true;
}
} // namespace

float GITerrainClipmapLevelTexelSize(uint32_t level, float baseTexelSize)
{
    return baseTexelSize * static_cast<float>(1u << level);
}

GITerrainClipmapTexel PackGITerrainClipmapTexel(float heightWS, const ColorLinear& baseColorLinear, bool valid)
{
    GITerrainClipmapTexel out{};
    out.HeightBits = std::bit_cast<uint32_t>(std::isfinite(heightWS) ? heightWS : 0.0f);
    const uint32_t r = EncodeUnorm8(baseColorLinear.r);
    const uint32_t g = EncodeUnorm8(baseColorLinear.g);
    const uint32_t b = EncodeUnorm8(baseColorLinear.b);
    const uint32_t a = valid ? 255u : 0u;
    out.ColorAndValid = r | (g << 8u) | (b << 16u) | (a << 24u);
    return out;
}

void UnpackGITerrainClipmapTexel(GITerrainClipmapTexel texel, float& outHeightWS, ColorLinear& outBaseColorLinear,
                                 bool& outValid)
{
    outHeightWS = std::bit_cast<float>(texel.HeightBits);
    constexpr float kInv255 = 1.0f / 255.0f;
    outBaseColorLinear.r = static_cast<float>(texel.ColorAndValid & 0xFFu) * kInv255;
    outBaseColorLinear.g = static_cast<float>((texel.ColorAndValid >> 8u) & 0xFFu) * kInv255;
    outBaseColorLinear.b = static_cast<float>((texel.ColorAndValid >> 16u) & 0xFFu) * kInv255;
    const uint32_t validByte = (texel.ColorAndValid >> 24u) & 0xFFu;
    outBaseColorLinear.a = static_cast<float>(validByte) * kInv255;
    outValid = validByte >= 128u;
}

GITerrainClipmapUpdatePlan PlanGITerrainClipmapUpdate(
    std::array<GITerrainClipmapLevelState, kGITerrainClipmapLevels>& levels, double anchorX, double anchorZ,
    const PlanarTerrainBounds& terrain, const GITerrainClipmapDirtyUV& dirtyUV, bool forceFullRebuild,
    float baseTexelSize)
{
    GITerrainClipmapUpdatePlan plan{};
    if (!terrain.IsValid() || !std::isfinite(anchorX) || !std::isfinite(anchorZ) || !std::isfinite(baseTexelSize) ||
        baseTexelSize <= 0.0f)
        return plan;

    constexpr int64_t kRes = static_cast<int64_t>(kGITerrainClipmapRes);
    constexpr int64_t kHalfRes = kRes / 2;

    const bool hasDirtyRect = dirtyUV.HasArea();
    const double dirtyMinWorldX = terrain.TerrainX + static_cast<double>(dirtyUV.MinU) * terrain.SizeX;
    const double dirtyMaxWorldX = terrain.TerrainX + static_cast<double>(dirtyUV.MaxU) * terrain.SizeX;
    const double dirtyMinWorldZ = terrain.TerrainZ + static_cast<double>(dirtyUV.MinV) * terrain.SizeZ;
    const double dirtyMaxWorldZ = terrain.TerrainZ + static_cast<double>(dirtyUV.MaxV) * terrain.SizeZ;

    for (uint32_t level = 0u; level < kGITerrainClipmapLevels; ++level)
    {
        const double texelSize = static_cast<double>(GITerrainClipmapLevelTexelSize(level, baseTexelSize));
        const int64_t newOriginX = static_cast<int64_t>(std::floor(anchorX / texelSize)) - kHalfRes;
        const int64_t newOriginZ = static_cast<int64_t>(std::floor(anchorZ / texelSize)) - kHalfRes;
        PlanLevelScrollRects(level, levels[level], newOriginX, newOriginZ, texelSize, terrain.TerrainX,
                             terrain.TerrainZ, forceFullRebuild, hasDirtyRect, dirtyMinWorldX, dirtyMaxWorldX,
                             dirtyMinWorldZ, dirtyMaxWorldZ, plan);
    }

    return plan;
}

GITerrainClipmapGPUParams BuildGITerrainClipmapGPUParams(
    const std::array<GITerrainClipmapLevelState, kGITerrainClipmapLevels>& levels, double anchorX, double anchorZ,
    float baseTexelSize, uint32_t maxMarchSteps)
{
    GITerrainClipmapGPUParams out{};
    if (!std::isfinite(anchorX) || !std::isfinite(anchorZ) || !std::isfinite(baseTexelSize) || baseTexelSize <= 0.0f)
        return out;
    out.LevelCount = kGITerrainClipmapLevels;
    out.Resolution = kGITerrainClipmapRes;
    out.BaseTexelSize = baseTexelSize;
    out.MaxMarchSteps = maxMarchSteps;
    for (uint32_t level = 0u; level < kGITerrainClipmapLevels; ++level)
    {
        const double texelSize = static_cast<double>(GITerrainClipmapLevelTexelSize(level, baseTexelSize));
        const double originWorldX = static_cast<double>(levels[level].OriginX) * texelSize;
        const double originWorldZ = static_cast<double>(levels[level].OriginZ) * texelSize;
        const float relX = static_cast<float>(originWorldX - anchorX);
        const float relZ = static_cast<float>(originWorldZ - anchorZ);
        const float texelF = static_cast<float>(texelSize);
        out.LevelOriginRelXZTexel[level] = Mathematics::Vector4(relX, relZ, texelF, 1.0f / texelF);
        out.LevelStorageOrigin[level].OriginX = static_cast<uint32_t>(levels[level].OriginX) & kGITerrainClipmapResMask;
        out.LevelStorageOrigin[level].OriginZ = static_cast<uint32_t>(levels[level].OriginZ) & kGITerrainClipmapResMask;
    }
    return out;
}

double ComputeGITerrainClipmapPlanetAltitude(const Mathematics::WorldPosition& planetCenterWS, double planetRadius,
                                             const Mathematics::WorldPosition& pointWS)
{
    if (!std::isfinite(planetRadius) || planetRadius <= 0.0 || !IsFiniteWorldPos(planetCenterWS) ||
        !IsFiniteWorldPos(pointWS))
        return std::numeric_limits<double>::quiet_NaN();
    return pointWS.ExactOffsetFrom(planetCenterWS).Length() - planetRadius;
}

bool BuildGITerrainClipmapTangentFrame(const Mathematics::WorldPosition& planetCenterWS, double planetRadius,
                                       const Mathematics::WorldPosition& anchorWS,
                                       GITerrainClipmapTangentFrame& outFrame)
{
    outFrame = {};
    if (!std::isfinite(planetRadius) || planetRadius <= 0.0 || !IsFiniteWorldPos(planetCenterWS) ||
        !IsFiniteWorldPos(anchorWS))
        return false;

    const Mathematics::Vector3F64 offset = anchorWS.ExactOffsetFrom(planetCenterWS);
    const double len = offset.Length();
    if (!std::isfinite(len) || len <= 1.0e-6)
        return false;

    const Mathematics::Vector3F64 up = offset / len;
    const Mathematics::Vector3F64 ref =
        std::fabs(up.Z) < 0.9 ? Mathematics::Vector3F64(0.0, 0.0, 1.0) : Mathematics::Vector3F64(1.0, 0.0, 0.0);
    const Mathematics::Vector3F64 right = Mathematics::Vector3F64::Cross(up, ref).Normalize();
    const Mathematics::Vector3F64 forward = Mathematics::Vector3F64::Cross(right, up).Normalize();

    outFrame.PlanetCenterWS = planetCenterWS;
    outFrame.TangentPointWS = Mathematics::WorldPosition{
        planetCenterWS.X + up.X * planetRadius,
        planetCenterWS.Y + up.Y * planetRadius,
        planetCenterWS.Z + up.Z * planetRadius,
    };
    outFrame.Right = right;
    outFrame.Up = up;
    outFrame.Forward = forward;
    outFrame.PlanetRadius = planetRadius;
    outFrame.Kappa = 0.5 / planetRadius;
    if (!IsFiniteWorldPos(outFrame.TangentPointWS) || !outFrame.IsValid())
    {
        outFrame = {};
        return false;
    }
    return true;
}

GITerrainClipmapUpdatePlan PlanGITerrainClipmapSphericalUpdate(
    std::array<GITerrainClipmapLevelState, kGITerrainClipmapLevels>& levels,
    const GITerrainClipmapTangentFrame& frame, const Mathematics::WorldPosition& centerWS, bool forceFullRebuild,
    float baseTexelSize)
{
    GITerrainClipmapUpdatePlan plan{};
    if (!frame.IsValid() || !IsFiniteWorldPos(frame.TangentPointWS) || !IsFiniteWorldPos(centerWS) ||
        !std::isfinite(baseTexelSize) || baseTexelSize <= 0.0f)
        return plan;

    constexpr int64_t kHalfRes = static_cast<int64_t>(kGITerrainClipmapRes) / 2;
    const Mathematics::Vector3F64 delta = centerWS.ExactOffsetFrom(frame.TangentPointWS);
    const double tanCenterX = Mathematics::Vector3F64::Dot(delta, frame.Right);
    const double tanCenterZ = Mathematics::Vector3F64::Dot(delta, frame.Forward);
    if (!std::isfinite(tanCenterX) || !std::isfinite(tanCenterZ))
        return plan;

    for (uint32_t level = 0u; level < kGITerrainClipmapLevels; ++level)
    {
        const double texelSize = static_cast<double>(GITerrainClipmapLevelTexelSize(level, baseTexelSize));
        const int64_t newOriginX = static_cast<int64_t>(std::floor(tanCenterX / texelSize)) - kHalfRes;
        const int64_t newOriginZ = static_cast<int64_t>(std::floor(tanCenterZ / texelSize)) - kHalfRes;
        PlanLevelScrollRects(level, levels[level], newOriginX, newOriginZ, texelSize, 0.0, 0.0, forceFullRebuild, false,
                             0.0, 0.0, 0.0, 0.0, plan);
    }
    return plan;
}

GITerrainClipmapGPUParams BuildGITerrainClipmapSphericalGPUParams(
    const std::array<GITerrainClipmapLevelState, kGITerrainClipmapLevels>& levels,
    const GITerrainClipmapTangentFrame& frame, const Mathematics::WorldPosition& anchorOriginWS, float baseTexelSize,
    uint32_t maxMarchSteps)
{
    GITerrainClipmapGPUParams out{};
    if (!frame.IsValid() || !IsFiniteWorldPos(frame.TangentPointWS) || !IsFiniteWorldPos(anchorOriginWS) ||
        !std::isfinite(baseTexelSize) || baseTexelSize <= 0.0f)
        return out;

    const Mathematics::Vector3F64 deltaToTan = frame.TangentPointWS.ExactOffsetFrom(anchorOriginWS);
    const double tanOriginRelX = Mathematics::Vector3F64::Dot(deltaToTan, frame.Right);
    const double tanOriginRelY = Mathematics::Vector3F64::Dot(deltaToTan, frame.Up);
    const double tanOriginRelZ = Mathematics::Vector3F64::Dot(deltaToTan, frame.Forward);
    if (!std::isfinite(tanOriginRelX) || !std::isfinite(tanOriginRelY) || !std::isfinite(tanOriginRelZ))
        return out;

    out.LevelCount = kGITerrainClipmapLevels;
    out.Resolution = kGITerrainClipmapRes;
    out.BaseTexelSize = baseTexelSize;
    out.MaxMarchSteps = maxMarchSteps;
    for (uint32_t level = 0u; level < kGITerrainClipmapLevels; ++level)
    {
        const double texelSize = static_cast<double>(GITerrainClipmapLevelTexelSize(level, baseTexelSize));
        const double originRelX = tanOriginRelX + static_cast<double>(levels[level].OriginX) * texelSize;
        const double originRelZ = tanOriginRelZ + static_cast<double>(levels[level].OriginZ) * texelSize;
        const float texelF = static_cast<float>(texelSize);
        out.LevelOriginRelXZTexel[level] = Mathematics::Vector4(static_cast<float>(originRelX),
                                                                static_cast<float>(originRelZ), texelF, 1.0f / texelF);
        out.LevelStorageOrigin[level].OriginX = static_cast<uint32_t>(levels[level].OriginX) & kGITerrainClipmapResMask;
        out.LevelStorageOrigin[level].OriginZ = static_cast<uint32_t>(levels[level].OriginZ) & kGITerrainClipmapResMask;
    }

    out.CurvatureParams = Mathematics::Vector4(static_cast<float>(tanOriginRelX), static_cast<float>(tanOriginRelZ),
                                               static_cast<float>(frame.Kappa), static_cast<float>(frame.PlanetRadius));
    out.TangentRight = Mathematics::Vector4(static_cast<float>(frame.Right.X), static_cast<float>(frame.Right.Y),
                                            static_cast<float>(frame.Right.Z), 0.0f);
    out.TangentUp = Mathematics::Vector4(static_cast<float>(frame.Up.X), static_cast<float>(frame.Up.Y),
                                         static_cast<float>(frame.Up.Z), static_cast<float>(tanOriginRelY));
    out.TangentForward = Mathematics::Vector4(static_cast<float>(frame.Forward.X), static_cast<float>(frame.Forward.Y),
                                              static_cast<float>(frame.Forward.Z), 0.0f);
    return out;
}

} // namespace GameEngine::CBTTerrain
