#include "Ocean/OceanRenderFeature.h"
#include "Ocean/OceanCollisionProvider.h"
#include "Ocean/OceanFootprintFrustum.h"
#include "Ocean/OceanForwardContributor.h"
#include "OceanQuerySector.h"
#include "OceanRingMesh.h"
#include "OceanPatternFrame.h"
#include "OceanSeabed/OceanSeabedVisibilityInternal.h"
#include "OceanWaveSample.h"

#include "Engine/Rendering/RenderServices.h"
#include "Logger/Logger.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/VectorOps.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Utils/BufferHelpers.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstring>
#include <span>
#include <utility>
#include <vector>

namespace GameEngine::Ocean
{

using ::GameEngine::Rendering::BufferCreateFlags;
using ::GameEngine::Rendering::BufferDesc;
using ::GameEngine::Rendering::BufferMemoryUsage;
using ::GameEngine::Rendering::BufferUsage;
using ::GameEngine::Rendering::TextureCreateFlags;
using ::GameEngine::Rendering::TextureDesc;
using ::GameEngine::Rendering::TextureFormat;
using ::GameEngine::Rendering::TextureUsage;

namespace
{

float32 AuthoredInputWeight(const OceanInputDrawPacket& input, float32 worldX, float32 worldZ)
{
    const float32 dx = std::abs(worldX - input.CenterX);
    const float32 dz = std::abs(worldZ - input.CenterZ);
    if (input.ExtentX <= 0.0f || input.ExtentZ <= 0.0f ||
        dx > input.ExtentX || dz > input.ExtentZ)
    {
        return 0.0f;
    }
    if (input.Feather <= 1e-4f)
        return 1.0f;
    const float32 inside = std::min(input.ExtentX - dx, input.ExtentZ - dz);
    return Math::SmoothStep(0.0f, input.Feather, inside);
}

// A surface query point: split into its sector, which places the surface point and the wave pattern, and
// in the anchor frame for the reads of the extraction's records and the camera-snapped data.
struct SurfaceQueryPoint
{
    OceanQuerySectorPoint Sector;
    OceanAnchor Anchor;
    float32 AnchorX = 0.0f;
    float32 AnchorZ = 0.0f;
};

// At anchor (0,0) the anchor-frame X and Z are the 32-bit world X and Z, bit for bit.
SurfaceQueryPoint MakeSurfaceQueryPoint(const Mathematics::WorldPosition& point, const OceanAnchor& anchor)
{
    const Mathematics::Vector3 anchorPoint = point - OceanAnchorOrigin(anchor);
    return SurfaceQueryPoint{SplitOceanQueryPoint(point), anchor, anchorPoint.x, anchorPoint.z};
}

// The sample helpers below hold PositionWS relative to the query point's sector: X and Z are 32-bit values.
float32 RelativeSurfaceX(const OceanSurfaceSample& sample)
{
    return static_cast<float32>(sample.PositionWS.X);
}

float32 RelativeSurfaceZ(const OceanSurfaceSample& sample)
{
    return static_cast<float32>(sample.PositionWS.Z);
}

// Blends one axis of the displacement; the part of the waves that the blend removes leaves the
// wave displacement factor.
void BlendDisplacement(OceanSurfaceSample& sample, Mathematics::Vector3& waveFactor, uint32 axis,
                       float32 value, float32 weight, OceanInputBlendMode blend)
{
    float32& displacement = sample.DisplacementWS[axis];
    waveFactor[axis] *= OceanInputDrawRegistry::ApplyBlendRate(displacement, value, weight, blend);
    displacement = OceanInputDrawRegistry::ApplyBlend(displacement, value, weight, blend);
}

// A clamped axis holds still, so its wave displacement factor is 0.
void ClampDisplacement(OceanSurfaceSample& sample, Mathematics::Vector3& waveFactor, uint32 axis,
                       float32 limit)
{
    float32& displacement = sample.DisplacementWS[axis];
    if (std::abs(displacement) > limit)
        waveFactor[axis] = 0.0f;
    displacement = std::clamp(displacement, -limit, limit);
}

void ApplyTypedShapeInputs(const std::vector<OceanInputDrawPacket>& inputs,
                           OceanSurfaceSample& sample, Mathematics::Vector3& waveFactor,
                           const OceanParamsGPU& params, const SurfaceQueryPoint& point)
{
    float32 slopeX = 0.0f;
    float32 slopeZ = 0.0f;
    for (const OceanInputDrawPacket& input : inputs)
    {
        if (input.Family != OceanInputFamily::AnimatedWaves &&
            input.Family != OceanInputFamily::Height)
        {
            continue;
        }
        const float32 weight = AuthoredInputWeight(input, point.AnchorX, point.AnchorZ);
        if (weight <= 0.0f)
            continue;

        if (input.Family == OceanInputFamily::Height)
        {
            const bool absolute = input.Value[1] > 0.5f;
            const float32 target = absolute ? input.Value[0] - params.SeaLevel : input.Value[0];
            const OceanInputBlendMode mode = absolute
                                                 ? OceanInputBlendMode::Replace
                                                 : input.Blend;
            BlendDisplacement(sample, waveFactor, 1u, target, weight, mode);
            continue;
        }

        const float32 amplitude = input.Value[0];
        const float32 wavelength = std::max(input.Value[1], 0.1f);
        float32 dirX = input.Value[2];
        float32 dirZ = input.Value[3];
        const float32 dirLength = std::sqrt(dirX * dirX + dirZ * dirZ);
        if (dirLength <= 1e-5f)
            continue;
        dirX /= dirLength;
        dirZ /= dirLength;
        const float32 k = 2.0f * Mathematics::Pi / wavelength;
        // Relative to the point's own sector, with that sector's phase added last.
        const float32 phase = (k * (dirX * point.Sector.LocalX + dirZ * point.Sector.LocalZ) +
                               std::sqrt(9.81f * k) * params.Time) +
                              OceanWavePhaseAtOrigin(dirX, dirZ, k, point.Sector.SectorOriginX,
                                                     point.Sector.SectorOriginZ);
        const float32 sine = std::sin(phase);
        const float32 cosine = std::cos(phase);
        const float32 vertical = amplitude * sine;
        const float32 horizontal = amplitude * 0.65f * cosine;
        BlendDisplacement(sample, waveFactor, 0u, dirX * horizontal, weight, input.Blend);
        BlendDisplacement(sample, waveFactor, 1u, vertical, weight, input.Blend);
        BlendDisplacement(sample, waveFactor, 2u, dirZ * horizontal, weight, input.Blend);
        slopeX += amplitude * k * cosine * dirX * weight;
        slopeZ += amplitude * k * cosine * dirZ * weight;
    }

    ClampDisplacement(sample, waveFactor, 0u, params.MaxHorizontalDisplacement);
    ClampDisplacement(sample, waveFactor, 2u, params.MaxHorizontalDisplacement);
    ClampDisplacement(sample, waveFactor, 1u, params.MaxVerticalDisplacement);
    sample.PositionWS.X = point.Sector.LocalX + sample.DisplacementWS[0];
    sample.Height = params.SeaLevel + sample.DisplacementWS[1];
    sample.PositionWS.Y = sample.Height;
    sample.PositionWS.Z = point.Sector.LocalZ + sample.DisplacementWS[2];
    if (std::abs(slopeX) > 1e-6f || std::abs(slopeZ) > 1e-6f)
    {
        float32 nx = sample.NormalWS[0] - slopeX;
        float32 ny = sample.NormalWS[1];
        float32 nz = sample.NormalWS[2] - slopeZ;
        const float32 length = std::sqrt(nx * nx + ny * ny + nz * nz);
        if (length > 1e-6f)
        {
            sample.NormalWS[0] = nx / length;
            sample.NormalWS[1] = ny / length;
            sample.NormalWS[2] = nz / length;
        }
    }
}

void ApplyBakedHeightFieldSample(const OceanHeightField& heightField, OceanSurfaceSample& sample,
                                 const SurfaceQueryPoint& point)
{
    const OceanAnchor& frame = point.Anchor;
    const float32 x = point.AnchorX;
    const float32 z = point.AnchorZ;
    float dx = 0.0f;
    float dy = 0.0f;
    float dz = 0.0f;
    float fieldHeight = 0.0f;
    if (!heightField.SampleDisplacement(frame, x, z, dx, dy, dz, fieldHeight))
        return;

    sample.Source = OceanQuerySource::BakedHeightField;
    sample.Height = fieldHeight;
    sample.PositionWS.X = point.Sector.LocalX;
    sample.PositionWS.Y = fieldHeight;
    sample.PositionWS.Z = point.Sector.LocalZ;
    sample.DisplacementWS[0] = dx;
    sample.DisplacementWS[1] = dy;
    sample.DisplacementWS[2] = dz;

    constexpr float32 e = 0.5f;
    float hL = 0.0f;
    float hR = 0.0f;
    float hD = 0.0f;
    float hU = 0.0f;
    if (heightField.Sample(frame, x - e, z, hL) &&
        heightField.Sample(frame, x + e, z, hR) &&
        heightField.Sample(frame, x, z - e, hD) &&
        heightField.Sample(frame, x, z + e, hU))
    {
        float32 nx = hL - hR;
        float32 ny = 2.0f * e;
        float32 nz = hD - hU;
        const float32 len = std::sqrt(nx * nx + ny * ny + nz * nz);
        if (len > 1e-5f)
        {
            sample.NormalWS[0] = nx / len;
            sample.NormalWS[1] = ny / len;
            sample.NormalWS[2] = nz / len;
        }
    }
}

void BlendBakedHeightFieldSample(const OceanHeightField& heightField, OceanSurfaceSample& sample,
                                 const SurfaceQueryPoint& point, float32 blend)
{
    const OceanAnchor& frame = point.Anchor;
    const float32 x = point.AnchorX;
    const float32 z = point.AnchorZ;
    blend = Math::Clamp01(blend);
    if (blend <= 1e-5f)
        return;

    float dx = 0.0f;
    float dy = 0.0f;
    float dz = 0.0f;
    float h = 0.0f;
    if (!heightField.SampleDisplacement(frame, x, z, dx, dy, dz, h))
        return;

    sample.Source = OceanQuerySource::BakedHeightField;
    sample.Height = Math::Lerp(sample.Height, h, blend);
    sample.PositionWS.X = point.Sector.LocalX;
    sample.PositionWS.Y = sample.Height;
    sample.PositionWS.Z = point.Sector.LocalZ;
    sample.DisplacementWS[0] = Math::Lerp(sample.DisplacementWS[0], dx, blend);
    sample.DisplacementWS[1] = Math::Lerp(sample.DisplacementWS[1], dy, blend);
    sample.DisplacementWS[2] = Math::Lerp(sample.DisplacementWS[2], dz, blend);

    constexpr float32 e = 0.5f;
    float hL = 0.0f;
    float hR = 0.0f;
    float hD = 0.0f;
    float hU = 0.0f;
    if (!(heightField.Sample(frame, x - e, z, hL) &&
          heightField.Sample(frame, x + e, z, hR) &&
          heightField.Sample(frame, x, z - e, hD) &&
          heightField.Sample(frame, x, z + e, hU)))
    {
        return;
    }

    float32 slopeX = 0.0f;
    float32 slopeZ = 0.0f;
    if (std::abs(sample.NormalWS[1]) > 1e-5f)
    {
        slopeX = -sample.NormalWS[0] / sample.NormalWS[1];
        slopeZ = -sample.NormalWS[2] / sample.NormalWS[1];
    }
    const float32 localSlopeX = (hR - hL) / (2.0f * e);
    const float32 localSlopeZ = (hU - hD) / (2.0f * e);
    slopeX = Math::Lerp(slopeX, localSlopeX, blend);
    slopeZ = Math::Lerp(slopeZ, localSlopeZ, blend);

    const float32 nx = -slopeX;
    const float32 ny = 1.0f;
    const float32 nz = -slopeZ;
    const float32 len = std::sqrt(nx * nx + ny * ny + nz * nz);
    if (len > 1e-5f)
    {
        sample.NormalWS[0] = nx / len;
        sample.NormalWS[1] = ny / len;
        sample.NormalWS[2] = nz / len;
    }
}

OceanSurfaceSample MakeInvalidSurfaceSample(const OceanParamsGPU& params, const Mathematics::WorldPosition& point)
{
    OceanSurfaceSample sample = MakeOceanSurfaceSample(params, SplitOceanQueryPoint(point), params.SeaLevel, 0.0f,
                                                       1.0f, 0.0f, OceanQuerySource::None);
    sample.Valid = false;
    return sample;
}

void ApplyWaterDepthValue(OceanSurfaceSample& sample, const OceanParamsGPU& params, float32 depth)
{
    sample.HasWaterDepth = true;
    sample.WaterDepth = depth;

    const float32 shallowBase =
        1.0f - Math::Clamp01(depth / std::max(params.SubSurfaceDepthMax, 1e-3f));
    sample.ShallowWaterFactor =
        std::pow(shallowBase, std::max(params.SubSurfaceDepthPower, 0.0f));

    const float32 shoreMaxDepth = std::max(params.ShorelineFoamMaxDepth, 0.0f);
    const float32 contact =
        (shoreMaxDepth > 1e-5f) ? Math::SmoothStep(shoreMaxDepth, 0.0f, depth) : 0.0f;
    sample.ShorelineContactFactor = contact;
    sample.ShorelineFoamFactor =
        contact * std::max(params.ShorelineFoamStrength, 0.0f) * std::max(params.FoamAmount, 0.0f);
}

void ApplyWaterDepthSample(const OceanSeabedDepth& seabedDepth, OceanSurfaceSample& sample,
                           const OceanParamsGPU& params, float32 worldX, float32 worldZ)
{
    float32 depth = 0.0f;
    if (seabedDepth.SampleDepth(worldX, worldZ, depth))
        ApplyWaterDepthValue(sample, params, depth);
}

void ApplyRasterDepthReadbackSample(const OceanRasterDepthCapture& rasterDepth,
                                    OceanSurfaceSample& sample,
                                    const OceanParamsGPU& params,
                                    const SurfaceQueryPoint& point)
{
    float32 depth = 0.0f;
    if (!rasterDepth.SampleDepth(point.Anchor, point.AnchorX, point.AnchorZ, depth))
        return;
    if (sample.HasWaterDepth)
        depth = std::min(depth, sample.WaterDepth);
    ApplyWaterDepthValue(sample, params, depth);
}

void ApplyWaveWeight(OceanSurfaceSample& sample, Mathematics::Vector3& waveFactor,
                     const OceanParamsGPU& params, float32 weight, float32 chop)
{
    weight = std::max(weight, 0.0f);
    chop = std::max(chop, 0.0f);
    if (std::abs(weight - 1.0f) < 1e-4f && std::abs(chop - 1.0f) < 1e-4f)
        return;
    const float32 baseX = RelativeSurfaceX(sample) - sample.DisplacementWS[0];
    const float32 baseZ = RelativeSurfaceZ(sample) - sample.DisplacementWS[2];
    const float32 relativeHeight = sample.Height - params.SeaLevel;
    sample.Height = params.SeaLevel + relativeHeight * weight;
    sample.DisplacementWS[0] *= weight * chop;
    sample.PositionWS.Y = sample.Height;
    sample.DisplacementWS[1] *= weight;
    sample.DisplacementWS[2] *= weight * chop;
    waveFactor = Mathematics::Vector3(weight * chop, weight, weight * chop);
    sample.PositionWS.X = baseX + sample.DisplacementWS[0];
    sample.PositionWS.Z = baseZ + sample.DisplacementWS[2];

    if (std::abs(sample.NormalWS[1]) > 1e-5f)
    {
        const float32 slopeX = (-sample.NormalWS[0] / sample.NormalWS[1]) * weight;
        const float32 slopeZ = (-sample.NormalWS[2] / sample.NormalWS[1]) * weight;
        const float32 nx = -slopeX;
        const float32 ny = 1.0f;
        const float32 nz = -slopeZ;
        const float32 len = std::sqrt(nx * nx + ny * ny + nz * nz);
        if (len > 1e-5f)
        {
            sample.NormalWS[0] = nx / len;
            sample.NormalWS[1] = ny / len;
            sample.NormalWS[2] = nz / len;
        }
    }
}

// The point is relative to the origin of its own sector; that sector's phase is added last.
float32 EvaluateLocalWaterBodyWave(const OceanQuerySectorPoint& point, float32 time,
                                   float32 amplitude, float32 wavelength,
                                   float32 dirX, float32 dirZ,
                                   float32& outSlopeX, float32& outSlopeZ)
{
    outSlopeX = 0.0f;
    outSlopeZ = 0.0f;
    amplitude = std::max(amplitude, 0.0f);
    wavelength = std::max(wavelength, 1e-3f);
    const float32 dirLen = std::sqrt(dirX * dirX + dirZ * dirZ);
    if (amplitude <= 1e-5f || dirLen <= 1e-4f)
        return 0.0f;
    dirX /= dirLen;
    dirZ /= dirLen;
    constexpr float32 kTwoPi = 2.0f * Mathematics::Pi;
    constexpr float32 kGravity = 9.81f;
    const float32 k = kTwoPi / wavelength;
    const float32 c = std::sqrt(kGravity / k);
    const float32 phase = (k * (dirX * point.LocalX + dirZ * point.LocalZ) + time * k * c) +
                          OceanWavePhaseAtOrigin(dirX, dirZ, k, point.SectorOriginX, point.SectorOriginZ);
    const float32 slope = amplitude * std::cos(phase) * k;
    outSlopeX = slope * dirX;
    outSlopeZ = slope * dirZ;
    return amplitude * std::sin(phase);
}

float32 EvaluateLocalWaterBodyWavePacket(
    const OceanQuerySectorPoint& point, float32 time, uint32 waveCount, float32 amplitude,
    float32 wavelength, float32 dirX, float32 dirZ,
    const Mathematics::Vector4 extraWaves[kMaxOceanWaveMaskLocalWaves - 1u],
    float32& outSlopeX, float32& outSlopeZ)
{
    outSlopeX = 0.0f;
    outSlopeZ = 0.0f;
    waveCount = std::min(waveCount, kMaxOceanWaveMaskLocalWaves);
    if (waveCount == 0u)
        return 0.0f;

    float32 slopeX = 0.0f;
    float32 slopeZ = 0.0f;
    float32 height = EvaluateLocalWaterBodyWave(
        point, time, amplitude, wavelength, dirX, dirZ, slopeX, slopeZ);
    outSlopeX += slopeX;
    outSlopeZ += slopeZ;
    for (uint32 i = 1u; i < waveCount; ++i)
    {
        const Mathematics::Vector4& w = extraWaves[i - 1u];
        height += EvaluateLocalWaterBodyWave(
            point, time, w[0], w[1], w[2], w[3], slopeX, slopeZ);
        outSlopeX += slopeX;
        outSlopeZ += slopeZ;
    }
    return height;
}

void ApplyLocalWaveSample(OceanSurfaceSample& sample, float32 localHeight,
                          float32 localSlopeX, float32 localSlopeZ)
{
    if (std::abs(localHeight) >= 1e-5f)
    {
        sample.Height += localHeight;
        sample.PositionWS.Y = sample.Height;
        sample.DisplacementWS[1] += localHeight;
    }

    if (std::abs(localSlopeX) < 1e-5f && std::abs(localSlopeZ) < 1e-5f)
        return;

    float32 slopeX = localSlopeX;
    float32 slopeZ = localSlopeZ;
    if (std::abs(sample.NormalWS[1]) > 1e-5f)
    {
        slopeX += -sample.NormalWS[0] / sample.NormalWS[1];
        slopeZ += -sample.NormalWS[2] / sample.NormalWS[1];
    }

    const float32 nx = -slopeX;
    const float32 ny = 1.0f;
    const float32 nz = -slopeZ;
    const float32 len = std::sqrt(nx * nx + ny * ny + nz * nz);
    if (len > 1e-5f)
    {
        sample.NormalWS[0] = nx / len;
        sample.NormalWS[1] = ny / len;
        sample.NormalWS[2] = nz / len;
    }
}

void ApplyDynamicWaveReadbackSample(const OceanDynWavesReadback& readback,
                                    OceanSurfaceSample& sample, const SurfaceQueryPoint& point,
                                    float32 scale, float32 horizontalDisplacement,
                                    float32 displacementClamp)
{
    if (std::abs(scale) < 1e-5f)
        return;

    const OceanAnchor& frame = point.Anchor;
    const float32 x = point.AnchorX;
    const float32 z = point.AnchorZ;
    float32 h = 0.0f;
    if (!readback.Sample(frame, x, z, h))
        return;

    const float32 dynamicHeight = std::clamp(h * scale, -std::max(displacementClamp, 0.01f),
                                             std::max(displacementClamp, 0.01f));
    if (std::abs(dynamicHeight) < 1e-5f)
        return;

    sample.Height += dynamicHeight;
    sample.PositionWS.Y = sample.Height;
    sample.DisplacementWS[1] += dynamicHeight;

    constexpr float32 e = 0.5f;
    float32 hL = 0.0f;
    float32 hR = 0.0f;
    float32 hD = 0.0f;
    float32 hU = 0.0f;
    if (!(readback.Sample(frame, x - e, z, hL) &&
          readback.Sample(frame, x + e, z, hR) &&
          readback.Sample(frame, x, z - e, hD) &&
          readback.Sample(frame, x, z + e, hU)))
    {
        return;
    }

    float32 slopeX = 0.0f;
    float32 slopeZ = 0.0f;
    if (std::abs(sample.NormalWS[1]) > 1e-5f)
    {
        slopeX = -sample.NormalWS[0] / sample.NormalWS[1];
        slopeZ = -sample.NormalWS[2] / sample.NormalWS[1];
    }
    slopeX += ((hR - hL) / (2.0f * e)) * scale;
    slopeZ += ((hU - hD) / (2.0f * e)) * scale;
    const float32 dynamicSlopeX = ((hR - hL) / (2.0f * e)) * scale;
    const float32 dynamicSlopeZ = ((hU - hD) / (2.0f * e)) * scale;
    const float32 horizontalX = -dynamicSlopeX * std::max(horizontalDisplacement, 0.0f);
    const float32 horizontalZ = -dynamicSlopeZ * std::max(horizontalDisplacement, 0.0f);
    sample.PositionWS.X = RelativeSurfaceX(sample) + horizontalX;
    sample.PositionWS.Z = RelativeSurfaceZ(sample) + horizontalZ;
    sample.DisplacementWS[0] += horizontalX;
    sample.DisplacementWS[2] += horizontalZ;

    float32 nx = -slopeX;
    float32 ny = 1.0f;
    float32 nz = -slopeZ;
    const float32 len = std::sqrt(nx * nx + ny * ny + nz * nz);
    if (len > 1e-5f)
    {
        sample.NormalWS[0] = nx / len;
        sample.NormalWS[1] = ny / len;
        sample.NormalWS[2] = nz / len;
    }
}

using PolygonPointsXZ = std::array<Mathematics::Vector2, kMaxOceanClipPolygonPoints>;

// Gathers an ocean polygon's parallel X/Z arrays into XZ points (x in .x, z in .y) for the
// Mathematics polygon tests; at most kMaxOceanClipPolygonPoints are read.
std::span<const Mathematics::Vector2> GatherPolygonPointsXZ(uint32 pointCount, const float* xs, const float* zs,
                                                            PolygonPointsXZ& storage)
{
    const uint32 count = std::min(pointCount, kMaxOceanClipPolygonPoints);
    for (uint32 i = 0; i < count; ++i)
        storage[i] = Mathematics::Vector2(xs[i], zs[i]);
    return std::span<const Mathematics::Vector2>(storage.data(), count);
}

// The points a body or volume polygon uses: its first PointCount, at most kMaxOceanClipPolygonPoints.
template <typename Polygon>
std::span<const Mathematics::Vector2> UsedPointsXZ(const Polygon& polygon)
{
    return std::span<const Mathematics::Vector2>(polygon.PointsXZ.data(),
                                                 std::min(polygon.PointCount, kMaxOceanClipPolygonPoints));
}

float32 SegmentDistanceXZ(float32 x, float32 z, float32 ax, float32 az, float32 bx, float32 bz)
{
    const float32 abx = bx - ax;
    const float32 abz = bz - az;
    const float32 denom = std::max(abx * abx + abz * abz, 1e-12f);
    const float32 t = Math::Clamp01(((x - ax) * abx + (z - az) * abz) / denom);
    const float32 px = ax + abx * t;
    const float32 pz = az + abz * t;
    const float32 dx = x - px;
    const float32 dz = z - pz;
    return std::sqrt(dx * dx + dz * dz);
}

float32 PolygonInteriorWeightXZ(float32 x, float32 z, uint32 pointCount, const float* xs,
                                const float* zs, float32 feather)
{
    PolygonPointsXZ storage;
    const std::span<const Mathematics::Vector2> points = GatherPolygonPointsXZ(pointCount, xs, zs, storage);
    if (!Mathematics::PointInPolygon(Mathematics::Vector2(x, z), points))
        return 0.0f;

    feather = std::max(feather, 0.0f);
    if (feather <= 1e-3f)
        return 1.0f;
    float32 minEdgeDist = 1e20f;
    for (std::size_t i = 0, j = points.size() - 1; i < points.size(); j = i++)
        minEdgeDist = std::min(minEdgeDist, SegmentDistanceXZ(x, z, points[i].x, points[i].y, points[j].x, points[j].y));
    return Math::SmoothStep(0.0f, feather, minEdgeDist);
}

float32 RectInteriorWeight(float32 x, float32 z,
                           const OceanRenderFeature::WaterBodyWaveBox& box)
{
    const float32 halfX = std::max(box.HalfX, 0.0f);
    const float32 halfZ = std::max(box.HalfZ, 0.0f);
    const float32 dx = std::abs(x - box.CenterX);
    const float32 dz = std::abs(z - box.CenterZ);
    if (dx > halfX || dz > halfZ)
        return 0.0f;

    const float32 feather = std::max(box.Feather, 0.0f);
    if (feather > 1e-3f)
    {
        const float32 insideDist = std::min(halfX - dx, halfZ - dz);
        return Math::SmoothStep(0.0f, feather, insideDist);
    }

    const float32 edgeX = 1.0f - Math::SmoothStep(0.7f, 1.0f, dx / std::max(halfX, 1e-3f));
    const float32 edgeZ = 1.0f - Math::SmoothStep(0.7f, 1.0f, dz / std::max(halfZ, 1e-3f));
    return std::min(edgeX, edgeZ);
}

float32 RectInteriorWeight(float32 x, float32 z,
                           const OceanRenderFeature::WaterBodyWaveTextureBox& box)
{
    const float32 halfX = std::max(box.HalfX, 0.0f);
    const float32 halfZ = std::max(box.HalfZ, 0.0f);
    const float32 dx = std::abs(x - box.CenterX);
    const float32 dz = std::abs(z - box.CenterZ);
    if (dx > halfX || dz > halfZ)
        return 0.0f;

    const float32 feather = std::max(box.Feather, 0.0f);
    if (feather <= 1e-3f)
        return 1.0f;
    return Math::SmoothStep(0.0f, feather, std::min(halfX - dx, halfZ - dz));
}

// True when the ocean time moves the surface: a non-zero FFT displacement bound, dynamic waves, or
// the Gerstner fallback. The FFT path clamps every displacement term to the Max*Displacement bounds
// (OceanShapeDisplacementFilteredAniso). The Gerstner fallback has no bound.
bool SurfaceDisplacesOverTime(const OceanParamsGPU& params, bool dynamicWaves)
{
    if (dynamicWaves || params.FFTCascadeCount == 0u)
        return true;
    return params.MaxVerticalDisplacement > 0.0f || params.MaxHorizontalDisplacement > 0.0f;
}

// The X and Z of a footprint point taken from the frame `from` into the frame `to` (OceanPointInAnchor).
void MoveFootprintPoint(float32& x, float32& z, const OceanAnchor& from, const OceanAnchor& to)
{
    const Mathematics::Vector3 moved = OceanPointInAnchor(Mathematics::Vector3(x, 0.0f, z), from, to);
    x = moved.x;
    z = moved.z;
}

// A water material with its footprint taken from the frame `from` into the frame `to`; in one frame the
// material, bit for bit.
OceanWaterMaterialGPU WaterMaterialInFrame(OceanWaterMaterialGPU material, const OceanAnchor& from,
                                           const OceanAnchor& to)
{
    if (from == to)
        return material;
    MoveFootprintPoint(material.Bounds[0], material.Bounds[1], from, to);
    MoveFootprintPoint(material.Bounds[2], material.Bounds[3], from, to);
    for (Mathematics::Vector4& point : material.Points)
        MoveFootprintPoint(point[0], point[1], from, to);
    return material;
}

// The underwater ribbon tree taken from the frame `from` into the frame `to`: the X and Z of each branch's bounds
// (A and B hold x, y, z) and of each triangle's corners (A, B and C hold x, z, cross, y).
void MoveRibbonTree(std::vector<OceanRibbonTriangleGPU>& tree, const OceanAnchor& from, const OceanAnchor& to)
{
    constexpr uint32 kRibbonBranchFlag = 0x80000000u;
    if (from == to)
        return;
    for (OceanRibbonTriangleGPU& record : tree)
    {
        if ((record.Meta[0] & kRibbonBranchFlag) != 0u)
        {
            MoveFootprintPoint(record.A[0], record.A[2], from, to);
            MoveFootprintPoint(record.B[0], record.B[2], from, to);
            continue;
        }
        for (Mathematics::Vector4* corner : {&record.A, &record.B, &record.C})
            MoveFootprintPoint((*corner)[0], (*corner)[1], from, to);
    }
}

// The surface's frame for a view at the camera's exact eye in `viewFrame`: the ring eye and snap phase, the FFT
// pattern offset, each Gerstner wave's phase and the pattern frame. In the frame of sector (0,0) the eye's X and
// Z are cameraPos.x and cameraPos.z, and every phase and offset is +0.
void WriteViewFrame(OceanParamsGPU& params, const Rendering::CameraData& camera, const OceanAnchor& viewFrame)
{
    const OceanSnapEye eye = OceanEyeInAnchor(camera, viewFrame);
    params.RingEyeX = eye.X;
    params.RingEyeY = camera.cameraPos.y;
    params.RingEyeZ = eye.Z;

    const Mathematics::WorldPosition origin = OceanAnchorOrigin(viewFrame);
    const float32 snapPeriod =
        OceanRingSnapPeriod(params.PatchExtent, params.RingCellsPerTile, camera.cameraPos.y - params.SeaLevel);
    params.RingSnapPhaseX = static_cast<float32>(OceanAnchorGridPhase(origin.X, snapPeriod));
    params.RingSnapPhaseZ = static_cast<float32>(OceanAnchorGridPhase(origin.Z, snapPeriod));
    params.PatternOffsetX = OceanFFTPatternOffset(origin.X);
    params.PatternOffsetZ = OceanFFTPatternOffset(origin.Z);

    const OceanGerstnerSectorPhases phases = ComputeOceanGerstnerSectorPhases(params, origin.X, origin.Z);
    for (uint32 i = 0; i < kMaxGerstnerWaves; ++i)
        params.Waves[i].SectorPhase = phases.Phase[i];
    WriteOceanPatternFrame(params, viewFrame);
}

} // anonymous namespace

OceanRenderFeature::OceanRenderFeature()
    : m_SeabedFloorHold(kOceanSeabedFloorHold), m_SeabedEyeCrestHold(kOceanSeabedFloorHold)
{
}

OceanRenderFeature::~OceanRenderFeature()
{
    m_Caustics.Destroy(m_Device);
}

bool OceanRenderFeature::Initialize(::GameEngine::Rendering::IDevice* device)
{
    if (m_Initialized)
        return true;
    if (!device)
        return false;
    // Sticky: the caller retries a false Initialize every frame; remember a
    // decline so the retry costs a branch, not a rebuild.
    if (m_InitDeclined)
        return false;
    m_Device = device;
    CreateGridMesh(device, kDefaultOceanRingCellsPerTile);

    // FFT wave simulation. A failure leaves rendering and collision on the
    // deterministic Gerstner representation built by extraction.
    m_FFTReady = m_FFT.Initialize(device);
    if (!m_FFTReady)
        Logger::Log::Warning("OceanRenderFeature: FFT init failed; using Gerstner fallback");

    // Foam simulation depends on the FFT displacement (the Jacobian source). If
    // either is unavailable the surface degrades to its per-pixel Jacobian foam.
    if (m_FFTReady)
    {
        m_FoamReady = m_FoamSim.Initialize(device);
        if (!m_FoamReady)
            Logger::Log::Warning("OceanRenderFeature: foam sim init failed; using per-pixel foam");

        // CPU-readable height field for buoyancy (reads the FFT surface). Depends
        // on the FFT displacement; queries use Gerstner until readback is ready.
        m_HeightFieldReady = m_HeightField.Initialize(device);
        if (!m_HeightFieldReady)
            Logger::Log::Warning("OceanRenderFeature: height field init failed; CPU queries use Gerstner");

        m_GPUQueryReady = m_GPUQuery.Initialize(device);
        if (!m_GPUQueryReady)
            Logger::Log::Warning(
                "OceanRenderFeature: arbitrary GPU collision queries unavailable; using fallback providers");

        // Displacement combine cascade. Storage follows the camera, while the
        // compute evaluates absolute world coordinates so wave phase stays stable.
        m_CombineReady = m_CombineSim.Initialize(device);
        if (!m_CombineReady)
            Logger::Log::Warning("OceanRenderFeature: combine init failed; using direct 16-cascade sum");
    }

    // Sea-floor depth cascade — independent of the FFT (it only needs the device).
    // Drives the shallow-water colour + shoreline foam; degrades to deep water on
    // failure (the surface's SeabedDepthAvailable flag stays 0).
    m_SeabedDepthReady = m_SeabedDepth.Initialize(device);
    if (!m_SeabedDepthReady)
        Logger::Log::Warning("OceanRenderFeature: seabed depth init failed; shallows/shoreline off");

    // Flow cascade — independent of the FFT. Advects the foam + scrolls the
    // detail-normal UVs; degrades to "no flow" on failure (FlowAvailable stays 0).
    m_FlowReady = m_Flow.Initialize(device);
    if (!m_FlowReady)
        Logger::Log::Warning("OceanRenderFeature: flow init failed; foam advection off");

    // Dynamic (interactive) wave sim — independent of the FFT. Spreading ripples
    // from impulses; degrades to "spectrum waves only" on failure (the surface's
    // DynamicWavesAvailable flag stays 0).
    m_DynWavesReady = m_DynWaves.Initialize(device);
    if (!m_DynWavesReady)
        Logger::Log::Warning("OceanRenderFeature: dynamic waves init failed; interactive ripples off");
    if (m_DynWavesReady)
    {
        m_DynWavesReadbackReady = m_DynWavesReadback.Initialize(device);
        if (!m_DynWavesReadbackReady)
            Logger::Log::Warning(
                "OceanRenderFeature: dynamic-wave readback init failed; queries omit ripples");
    }

    // Local wave override mask — independent of FFT. Multiplies the spectrum and
    // dynamic waves by water-body-authored wave/chop factors.
    m_WaveMaskReady = m_WaveMask.Initialize(device);
    if (!m_WaveMaskReady)
        Logger::Log::Warning("OceanRenderFeature: wave mask init failed; per-body waves off");

    // Procedural underwater caustics — a one-time CPU-generated tileable texture,
    // independent of every sim. Degrades to "no caustics" on failure (the
    // surface's CausticsAvailable flag stays 0).
    m_CausticsReady = m_Caustics.Initialize(device);
    if (!m_CausticsReady)
        Logger::Log::Warning("OceanRenderFeature: caustics init failed; underwater caustics off");

    // Clip cascade — independent of the FFT. Cuts holes in the surface (harbors,
    // hulls); degrades to "no clip" on failure (the surface's ClipAvailable flag
    // stays 0, so the surface stays solid).
    m_ClipReady = m_Clip.Initialize(device);
    if (!m_ClipReady)
        Logger::Log::Warning("OceanRenderFeature: clip init failed; surface clipping off");

    // Albedo cascade — independent of the FFT. Paints decals onto the surface
    // albedo; degrades to "no paint" on failure (the surface's AlbedoAvailable flag
    // stays 0).
    m_AlbedoReady = m_Albedo.Initialize(device);
    if (!m_AlbedoReady)
        Logger::Log::Warning("OceanRenderFeature: albedo init failed; surface albedo off");

    // Shared Linear/Repeat sampler for the user foam + caustics texture overrides
    // (both tile). Created once; the override textures are resolved per frame by the
    // extraction system and bound through this sampler by the contributor.
    m_UserTextureSampler = device->CreateSampler(
        Rendering::SamplerDesc::MaterialLinearRepeat("Ocean_UserTexture_Sampler"));

    m_Initialized = true;
    return true;
}

void OceanRenderFeature::SetLocalFFTParams(const OceanFFTParamsGPU& params, bool spectrumDirty,
                                           bool enabled)
{
    SetLocalFFTParams(0u, params, spectrumDirty, enabled);
}

void OceanRenderFeature::SetLocalFFTParams(uint32 streamIndex, const OceanFFTParamsGPU& params,
                                           bool spectrumDirty, bool enabled)
{
    if (streamIndex >= kMaxOceanLocalFFTStreams)
        return;

    m_LatestDepthInputs.LocalFFT[streamIndex] = params;
    m_LatestDepthInputs.LocalFFTEnabled[streamIndex] = enabled ? 1u : 0u;
    m_LocalFFTEnabled[streamIndex].store(false, std::memory_order_release);
    if (!enabled || !m_Device || !m_FFTReady)
        return;

    if (!m_LocalFFTReady[streamIndex])
    {
        // The init's inputs, the device and the staged FFT shaders, do not change while the feature lives, and a new
        // device makes a new feature: a failed init is not tried again.
        if (m_LocalFFTInitAttempted[streamIndex])
            return;
        m_LocalFFTInitAttempted[streamIndex] = true;
        m_LocalFFTReady[streamIndex] = m_LocalFFT[streamIndex].Initialize(m_Device);
        if (!m_LocalFFTReady[streamIndex])
        {
            Logger::Log::Warning("OceanRenderFeature: local FFT init failed; local bodies use wave packets");
            return;
        }
    }

    if (!m_LocalHeightFieldReady[streamIndex] &&
        !m_LocalHeightFieldInitAttempted[streamIndex])
    {
        m_LocalHeightFieldInitAttempted[streamIndex] = true;
        m_LocalHeightFieldReady[streamIndex] = m_LocalHeightField[streamIndex].Initialize(m_Device);
        if (!m_LocalHeightFieldReady[streamIndex])
            Logger::Log::Warning(
                "OceanRenderFeature: local height-field init failed; local FFT queries use global readback");
    }

    m_LocalFFT[streamIndex].SetParams(params, spectrumDirty);
    m_LocalFFTEnabled[streamIndex].store(true, std::memory_order_release);
}

OceanCascadeLayoutGPU OceanRenderFeature::ClampCascadeLayout(
    const OceanCascadeLayoutGPU& layout) const
{
    // Clamp the LOD count DOWN to the authored limit (the renderer's LodCount /
    // the quality tier), so the surface samples fewer snapped cascade layers. Only
    // shrinks — never expands past what the sim allocated (which would read
    // uninitialized layers). 0 = no limit.
    OceanCascadeLayoutGPU clamped = layout;
    const uint32 limit = m_LodCountLimit.load(std::memory_order_acquire);
    if (limit != 0 && clamped.LodCount > limit)
        clamped.LodCount = limit;
    return clamped;
}

OceanSampledCascadeLayoutsGPU OceanRenderFeature::SampledCascadeLayouts(
    const SampledCascadeAvailability& available, const OceanAnchor& viewFrame) const
{
    // Each array keeps the anchor of its own last snap, so each moves by its own sector step.
    OceanCascadeLayoutGPU sources[static_cast<uint32>(OceanSampledCascade::Count)] = {};
    sources[static_cast<uint32>(OceanSampledCascade::Foam)] = m_FoamSim.FoamLayoutInAnchor(viewFrame);
    sources[static_cast<uint32>(OceanSampledCascade::SeabedDepth)] = m_SeabedDepth.LayoutInAnchor(viewFrame);
    sources[static_cast<uint32>(OceanSampledCascade::Flow)] = m_Flow.LayoutInAnchor(viewFrame);
    sources[static_cast<uint32>(OceanSampledCascade::DynWaves)] = m_DynWaves.LayoutInAnchor(viewFrame);
    sources[static_cast<uint32>(OceanSampledCascade::WaveMask)] = m_WaveMask.LayoutInAnchor(viewFrame);
    sources[static_cast<uint32>(OceanSampledCascade::Clip)] = m_Clip.LayoutInAnchor(viewFrame);
    sources[static_cast<uint32>(OceanSampledCascade::Albedo)] = m_Albedo.LayoutInAnchor(viewFrame);
    // The clip keeps every layer: its coarsest one is anchored over all authored
    // water, so trimming it would cut the water on a camera-relative line again.
    constexpr uint32 kClip = static_cast<uint32>(OceanSampledCascade::Clip);
    OceanSampledCascadeLayoutsGPU layouts{};
    for (uint32 index = 0; index < static_cast<uint32>(OceanSampledCascade::Count); ++index)
    {
        if (available.Available[index])
            layouts.Layouts[index] = index == kClip ? sources[index] : ClampCascadeLayout(sources[index]);
    }
    return layouts;
}

void OceanRenderFeature::CreateGridMesh(::GameEngine::Rendering::IDevice* device, uint32 cellsPerTile)
{
    m_RingCellsPerTile = cellsPerTile;

    const OceanRingMesh mesh = BuildOceanRingMesh(cellsPerTile);
    m_GridVertexCount = static_cast<uint32>(mesh.Vertices.size());
    m_GridIndexCounts = mesh.IndexCounts;

    m_GridVB = ::GameEngine::Rendering::CreateVertexBuffer(
        device, mesh.Vertices.data(), mesh.Vertices.size() * sizeof(Mathematics::Vector4), "Ocean_Grid_VBO");
    m_GridIB = ::GameEngine::Rendering::CreateIndexBuffer(
        device, mesh.Indices.data(), mesh.Indices.size() * sizeof(uint32), "Ocean_Grid_IBO");
}

void OceanRenderFeature::RebuildGridMesh(::GameEngine::Rendering::IDevice* device, uint32 cellsPerTile)
{
    if (!device)
        return;
    if (m_GridVB.IsValid())
        device->DestroyBuffer(m_GridVB);
    if (m_GridIB.IsValid())
        device->DestroyBuffer(m_GridIB);
    m_GridVB = {};
    m_GridIB = {};
    CreateGridMesh(device, cellsPerTile);
}

void OceanRenderFeature::ApplyCascadeConfig(::GameEngine::Rendering::IDevice* device)
{
    if (!device)
        return;

    const float baseScale = m_CascadeBaseScale.load(std::memory_order_acquire);
    const uint32 resolution = m_CascadeResolution.load(std::memory_order_acquire);

    // Base scale takes effect on each sim's next snap (cheap, applied every frame);
    // a resolution change resizes the cascade textures. ConfigureCascades early-
    // returns when the resolution already matches, so steady frames are no-ops.
    if (baseScale > 0.0f || resolution > 0u)
    {
        if (m_FoamReady)
            m_FoamSim.ConfigureCascades(device, baseScale, resolution);
        if (m_SeabedDepthReady)
            m_SeabedDepth.ConfigureCascades(device, baseScale, resolution);
        if (m_FlowReady)
            m_Flow.ConfigureCascades(device, baseScale, resolution);
        if (m_DynWavesReady)
            m_DynWaves.ConfigureCascades(device, baseScale, resolution);
        if (m_WaveMaskReady)
            m_WaveMask.ConfigureCascades(device, baseScale, resolution);
        if (m_ClipReady)
            m_Clip.ConfigureCascades(device, baseScale, resolution);
        if (m_AlbedoReady)
            m_Albedo.ConfigureCascades(device, baseScale, resolution);
        if (m_CombineReady)
            m_CombineSim.ConfigureCascades(device, baseScale, resolution);
    }

    // Grid geometry density: rebuild only when the effective cell count changes.
    // 0 means the authored default, which also lets scenes without an
    // OceanRenderer revert after one is removed.
    const uint32 requestedCellsPerTile = m_RequestedRingCellsPerTile.load(std::memory_order_acquire);
    const uint32 cellsPerTile = requestedCellsPerTile == 0u
        ? kDefaultOceanRingCellsPerTile
        : requestedCellsPerTile;
    if (cellsPerTile != m_RingCellsPerTile)
    {
        RebuildGridMesh(device, cellsPerTile);
    }
}

void OceanRenderFeature::SetRingCellsPerTile(uint32 value)
{
    assert((value == 0u || (value % 2u == 0u && value >= kMinOceanRingCellsPerTile &&
                            value <= kMaxOceanRingCellsPerTile)) &&
           "ring cells per tile must be 0 or even in [8, 64]: pass ResolveOceanRingCellsPerTile");
    m_RequestedRingCellsPerTile.store(value, std::memory_order_release);
}

void OceanRenderFeature::SetParams(const OceanParamsGPU& params)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    const bool waterPlaneChanged = m_Params.SeaLevel != params.SeaLevel ||
                                   m_Params.DeepColor.r != params.DeepColor.r ||
                                   m_Params.DeepColor.g != params.DeepColor.g ||
                                   m_Params.DeepColor.b != params.DeepColor.b ||
                                   m_Params.SubSurfaceShallowCol.r != params.SubSurfaceShallowCol.r ||
                                   m_Params.SubSurfaceShallowCol.g != params.SubSurfaceShallowCol.g ||
                                   m_Params.SubSurfaceShallowCol.b != params.SubSurfaceShallowCol.b;
    m_Params = params;
    // Stash the authored underwater toggle; the per-frame submersion test ANDs
    // onto it in SetUnderwaterActive. The stored params' Underwater flag starts
    // at 0 (not submerged until the render node proves it).
    m_UnderwaterEnabled.store(params.Underwater != 0u, std::memory_order_release);
    m_Params.Underwater = 0u;
    m_UnderwaterByView.Clear();
    if (waterPlaneChanged)
        m_WaterPlaneChangeSerial.fetch_add(1u, std::memory_order_release);
}

OceanParamsGPU OceanRenderFeature::GetParams() const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    return m_Params;
}

void OceanRenderFeature::SetParamsTime(float32 time)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_Params.Time = time;
}

void OceanRenderFeature::PublishDepthClaim()
{
    m_LatestDepthInputs.Params = GetParams();
    if (!SurfaceDisplacesOverTime(m_LatestDepthInputs.Params, IsDynWavesEnabled()))
        ClearOceanTimes(m_LatestDepthInputs);
    const bool inputsChanged =
        std::memcmp(&m_LatestDepthInputs, &m_ClaimedDepthInputs, sizeof(SurfaceDepthInputs)) != 0;
    m_ClaimedDepthInputs = m_LatestDepthInputs;
    const bool waterInView = m_WaterInViewSincePublish.exchange(false, std::memory_order_acq_rel);
    m_SurfaceDepthInputsChanged.store(inputsChanged, std::memory_order_release);
    m_SurfaceDepthChanging.store(waterInView && inputsChanged, std::memory_order_release);
}

void OceanRenderFeature::ClearOceanTimes(SurfaceDepthInputs& inputs)
{
    inputs.Params.Time = 0.0f;
    inputs.FFT.Time = 0.0f;
    for (OceanFFTParamsGPU& local : inputs.LocalFFT)
        local.Time = 0.0f;
}

void OceanRenderFeature::SetInputStats(const OceanInputFrameStats& stats)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_InputStats = stats;
}

OceanInputFrameStats OceanRenderFeature::GetInputStats() const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    return m_InputStats;
}

void OceanRenderFeature::SetTypedInputPackets(std::vector<OceanInputDrawPacket> packets)
{
    OceanInputDrawRegistry::Sort(packets);
    std::lock_guard<std::mutex> lock(m_Mutex);
    // An ocean with no typed input publishes its empty list once, not in each frame.
    if (packets.empty() && m_TypedInputPackets->empty())
        return;
    m_TypedInputPackets = std::make_shared<const std::vector<OceanInputDrawPacket>>(std::move(packets));
}

std::shared_ptr<const std::vector<OceanInputDrawPacket>> OceanRenderFeature::GetTypedInputPackets() const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    return m_TypedInputPackets;
}

OceanSurfaceSample OceanRenderFeature::SampleSurface(const Mathematics::WorldPosition& point) const
{
    Mathematics::Vector3 waveFactor;
    return SampleSurfaceWithWaveFactor(point, waveFactor);
}

OceanSurfaceSample OceanRenderFeature::SampleSurfaceWithWaveFactor(const Mathematics::WorldPosition& point,
                                                                   Mathematics::Vector3& outWaveFactor) const
{
    outWaveFactor = Mathematics::Vector3(1.0f, 1.0f, 1.0f);
    if (!HasOcean())
        return MakeInvalidSurfaceSample(GetParams(), point);
    m_SimulationDemand.NoteSurfaceQuery();
    return SampleSurfaceAt(GetParams(), *GetTypedInputPackets(), point, outWaveFactor);
}

OceanSurfaceSample OceanRenderFeature::SampleSurfaceForRendering(const Mathematics::WorldPosition& point) const
{
    Mathematics::Vector3 waveFactor;
    return SampleSurfaceAt(GetParams(), *GetTypedInputPackets(), point, waveFactor);
}

OceanSurfaceSample OceanRenderFeature::SampleSurfaceAt(const OceanParamsGPU& params,
                                                       const std::vector<OceanInputDrawPacket>& typedInputs,
                                                       const Mathematics::WorldPosition& worldPoint,
                                                       Mathematics::Vector3& outWaveFactor) const
{
    outWaveFactor = Mathematics::Vector3(1.0f, 1.0f, 1.0f);
    const SurfaceQueryPoint point = MakeSurfaceQueryPoint(worldPoint, GetAnchor());
    if (!IsSurfaceQueryAllowed(point.AnchorX, point.AnchorZ))
        return MakeInvalidSurfaceSample(params, worldPoint);

    // The steps below work on the surface point relative to the query point's sector; the sector's
    // origin is added back at the end, in double.
    OceanSurfaceSample sample = SampleOceanSurfaceAnalytic(params, worldPoint);
    sample.PositionWS.X -= point.Sector.SectorOriginX;
    sample.PositionWS.Z -= point.Sector.SectorOriginZ;
    const bool deterministicCpuOnly = m_DeterministicCpuOnly.load(std::memory_order_acquire);

    // Prefer the baked FFT height field: it carries the full spectrum, so gameplay
    // can query the same waves the camera renders. If neighbour reads miss near the
    // tile edge, keep the current normal and only replace the height.
    // Skipped in deterministic CPU-only mode so fixed-step CPU queries stay step-count independent within the same build.
    if (!deterministicCpuOnly && m_HeightFieldReady)
        ApplyBakedHeightFieldSample(m_HeightField, sample, point);
    const WaterBodyWaveOverrideSample waveOverride = SampleWaterBodyWaveOverride(worldPoint, params.Time);
    if (!deterministicCpuOnly && IsLocalHeightFieldReady(waveOverride.LocalFFTStream))
        BlendBakedHeightFieldSample(m_LocalHeightField[waveOverride.LocalFFTStream], sample, point,
                                    waveOverride.LocalFFTBlend);
    sample.WaveWeight = waveOverride.Weight;
    sample.WaveChop = waveOverride.Chop;
    sample.TextureWaveMaskContributes = waveOverride.TextureWaveMaskContributes;
    sample.TextureWaveMaskCount = waveOverride.TextureWaveMaskCount;
    sample.LocalFFTBlend = waveOverride.LocalFFTBlend;
    sample.LocalFFTStream = waveOverride.LocalFFTStream;
    sample.LocalWaveHeight = waveOverride.LocalHeight;
    sample.LocalWaveSlopeX = waveOverride.LocalSlopeX;
    sample.LocalWaveSlopeZ = waveOverride.LocalSlopeZ;
    ApplyWaveWeight(sample, outWaveFactor, params, waveOverride.Weight, waveOverride.Chop);
    ApplyLocalWaveSample(sample, waveOverride.LocalHeight,
                         waveOverride.LocalSlopeX, waveOverride.LocalSlopeZ);
    ApplyTypedShapeInputs(typedInputs, sample, outWaveFactor, params, point);
    if (!deterministicCpuOnly && m_DynWavesReadbackReady && IsDynWavesEnabled() && !m_DynWaves.IsQuiescent())
        ApplyDynamicWaveReadbackSample(m_DynWavesReadback, sample, point,
                                       params.DynWavesAmplitude *
                                           std::max(waveOverride.Weight, 0.0f),
                                       params.DynWavesHorizontalDisplacement,
                                       params.DynWavesDisplacementClamp);
    ApplyWaterDepthSample(m_SeabedDepth, sample, params, point.AnchorX, point.AnchorZ);
    float ribbonDepth = 0;
    if (m_SplineRaster.SampleDepth(point.AnchorX, point.AnchorZ, ribbonDepth))
        ApplyWaterDepthValue(sample, params,
                             sample.HasWaterDepth ? std::min(sample.WaterDepth, ribbonDepth) : ribbonDepth);
    if (!deterministicCpuOnly)
        ApplyRasterDepthReadbackSample(m_RasterDepthCapture, sample, params, point);

    sample.PositionWS.X += point.Sector.SectorOriginX;
    sample.PositionWS.Z += point.Sector.SectorOriginZ;
    return sample;
}

void OceanRenderFeature::SampleSurfaces(const Mathematics::WorldPosition* points, uint32 count,
                                        OceanSurfaceSample* outSamples) const
{
    if (!points || !outSamples || count == 0)
        return;
    if (!HasOcean())
    {
        const OceanParamsGPU noWater = GetParams();
        for (uint32 i = 0; i < count; ++i)
            outSamples[i] = MakeInvalidSurfaceSample(noWater, points[i]);
        return;
    }

    m_SimulationDemand.NoteSurfaceQuery();
    const OceanParamsGPU params = GetParams();
    const std::shared_ptr<const std::vector<OceanInputDrawPacket>> typedInputs = GetTypedInputPackets();
    Mathematics::Vector3 waveFactor;
    for (uint32 i = 0; i < count; ++i)
        outSamples[i] = SampleSurfaceAt(params, *typedInputs, points[i], waveFactor);
}

OceanCurrentSample OceanRenderFeature::SampleFlow(const Mathematics::WorldPosition& point) const
{
    // The flow sources are held in the anchor frame.
    const Mathematics::Vector3 anchorPoint = point - OceanAnchorOrigin(GetAnchor());
    OceanCurrentSample sample{};
    if (!HasOcean() || !IsSurfaceQueryAllowed(anchorPoint.x, anchorPoint.z))
        return sample;

    sample.Valid = true;
    if ((m_FlowReady || IsDeterministicCpuOnly()) && IsFlowEnabled())
        sample = m_Flow.SampleFlow(anchorPoint.x, anchorPoint.z);
    m_SplineRaster.ApplyFlow(anchorPoint.x, anchorPoint.z, sample);
    return sample;
}

void OceanRenderFeature::BeginSimulationFrame()
{
    const OceanSimulationDemand::Clock::time_point now = OceanSimulationDemand::Clock::now();
    m_SimulationDemand.Update(now);
    if (!m_SimulationDemand.IsWaveDataStale(now))
        return;
    if (m_HeightFieldReady)
        m_HeightField.DiscardCpuData();
    for (uint32 stream = 0u; stream < kMaxOceanLocalFFTStreams; ++stream)
        if (IsLocalHeightFieldReady(stream))
            m_LocalHeightField[stream].DiscardCpuData();
}

void OceanRenderFeature::ForgetSimulationClaimsBefore(uint32 frameIndex)
{
    constexpr uint32 kNoClaim = 0xFFFFFFFFu;
    for (uint32* claim : {&m_LastFFTDispatchFrame, &m_LastSeabedDispatchFrame, &m_LastFlowDispatchFrame,
                          &m_LastWaveMaskDispatchFrame, &m_LastFoamDispatchFrame, &m_LastClipDispatchFrame,
                          &m_LastAlbedoDispatchFrame,
                          &m_LastCombineDispatchFrame})
    {
        if (*claim != frameIndex)
            *claim = kNoClaim;
    }
    for (uint32& claim : m_LastLocalFFTDispatchFrame)
    {
        if (claim != frameIndex)
            claim = kNoClaim;
    }
}

OceanSurfaceQueryHandle OceanRenderFeature::EnqueueSurfaceQueries(
    const Mathematics::WorldPosition* points, uint32 count)
{
    if (!points || count == 0)
        return 0;

    PendingSurfaceQueryBatch batch{};
    batch.Handle = m_NextSurfaceQueryHandle.fetch_add(1, std::memory_order_relaxed);
    if (batch.Handle == 0)
        batch.Handle = m_NextSurfaceQueryHandle.fetch_add(1, std::memory_order_relaxed);
    batch.Points.assign(points, points + count);
    const OceanSurfaceQueryHandle handle = batch.Handle;
    {
        std::lock_guard<std::mutex> lock(m_SurfaceQueryMutex);
        m_SurfaceQueryBatches.push_back(std::move(batch));
    }
    // With no ocean the extraction system does not serve the queue, so serve it now. Test after the
    // push: a batch that races the frame the water leaves is served by that frame or by this call.
    if (!HasOcean())
        ProcessQueuedSurfaceQueries();
    return handle;
}

void OceanRenderFeature::ProcessQueuedSurfaceQueries(uint32 maxBatches)
{
    struct WorkBatch
    {
        OceanSurfaceQueryHandle Handle = 0;
        std::vector<Mathematics::WorldPosition> Points;
    };

    std::vector<WorkBatch> work;
    OceanFeatureCollisionProvider* collisionProvider = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_SurfaceQueryMutex);
        collisionProvider = m_CollisionProvider.get();
        for (PendingSurfaceQueryBatch& batch : m_SurfaceQueryBatches)
        {
            if (batch.Ready || batch.InProgress)
                continue;
            batch.InProgress = true;
            WorkBatch w{};
            w.Handle = batch.Handle;
            w.Points = batch.Points;
            work.push_back(std::move(w));
            if (maxBatches != 0u && static_cast<uint32>(work.size()) >= maxBatches)
                break;
        }
    }

    for (WorkBatch& w : work)
    {
        std::vector<OceanSurfaceSample> samples(w.Points.size());
        SampleSurfaces(w.Points.data(), static_cast<uint32>(w.Points.size()), samples.data());

        std::lock_guard<std::mutex> lock(m_SurfaceQueryMutex);
        auto it = std::find_if(m_SurfaceQueryBatches.begin(), m_SurfaceQueryBatches.end(),
                               [&](const PendingSurfaceQueryBatch& batch) {
                                   return batch.Handle == w.Handle;
                               });
        if (it == m_SurfaceQueryBatches.end())
            continue;
        it->Samples = std::move(samples);
        it->Ready = true;
        it->InProgress = false;
    }

    // Advance the collision provider with the surface batches, so both queues have one cadence:
    // the extraction frame with water, or the call that queues the request with no water.
    if (collisionProvider)
        collisionProvider->Update(maxBatches);
}

IOceanCollisionProvider& OceanRenderFeature::GetCollisionProvider()
{
    std::lock_guard<std::mutex> lock(m_SurfaceQueryMutex);
    if (!m_CollisionProvider)
        m_CollisionProvider = std::make_unique<OceanFeatureCollisionProvider>(*this);
    return *m_CollisionProvider;
}

const IOceanCollisionProvider& OceanRenderFeature::GetCollisionProvider() const
{
    std::lock_guard<std::mutex> lock(m_SurfaceQueryMutex);
    if (!m_CollisionProvider)
        m_CollisionProvider = std::make_unique<OceanFeatureCollisionProvider>(
            const_cast<OceanRenderFeature&>(*this));
    return *m_CollisionProvider;
}

bool OceanRenderFeature::IsSurfaceQueryReady(OceanSurfaceQueryHandle handle) const
{
    if (handle == 0)
        return false;
    std::lock_guard<std::mutex> lock(m_SurfaceQueryMutex);
    auto it = std::find_if(m_SurfaceQueryBatches.begin(), m_SurfaceQueryBatches.end(),
                           [&](const PendingSurfaceQueryBatch& batch) {
                               return batch.Handle == handle;
                           });
    return it != m_SurfaceQueryBatches.end() && it->Ready;
}

bool OceanRenderFeature::CopySurfaceQueryResults(OceanSurfaceQueryHandle handle,
                                                 OceanSurfaceSample* outSamples,
                                                 uint32 maxCount, uint32* outCount,
                                                 bool consume)
{
    if (outCount)
        *outCount = 0;
    if (handle == 0)
        return false;

    std::lock_guard<std::mutex> lock(m_SurfaceQueryMutex);
    auto it = std::find_if(m_SurfaceQueryBatches.begin(), m_SurfaceQueryBatches.end(),
                           [&](const PendingSurfaceQueryBatch& batch) {
                               return batch.Handle == handle;
                           });
    if (it == m_SurfaceQueryBatches.end() || !it->Ready)
        return false;

    const uint32 sampleCount = static_cast<uint32>(it->Samples.size());
    if (outCount)
        *outCount = sampleCount;
    if (outSamples)
    {
        if (maxCount < sampleCount)
            return false;
        std::copy(it->Samples.begin(), it->Samples.end(), outSamples);
    }

    if (consume && outSamples)
        m_SurfaceQueryBatches.erase(it);
    return true;
}

OceanParamsGPU OceanRenderFeature::GetParamsForView(::GameEngine::Rendering::ViewId viewId) const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    OceanParamsGPU params = m_Params;
    if (const UnderwaterViewState* state = m_UnderwaterByView.Find(viewId))
        params.Underwater = state->Underwater;
    return params;
}

OceanParamsGPU OceanRenderFeature::GetUnderwaterPassParamsForView(::GameEngine::Rendering::ViewId viewId) const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    OceanParamsGPU params = m_Params;
    if (const UnderwaterViewState* state = m_UnderwaterByView.Find(viewId))
        params.Underwater = state->Underwater;
    ApplyUnderwaterColors(params);
    return params;
}

void OceanRenderFeature::ApplyUnderwaterColors(OceanParamsGPU& params) const
{
    if (!m_UnderwaterSettings.OwnColors)
        return;
    params.DeepColor = m_UnderwaterSettings.DeepColor;
    params.SubSurfaceShallowCol = m_UnderwaterSettings.ShallowColor;
    params.DepthFogDensity = m_UnderwaterSettings.FogDensity;
    params.DepthFogStartDistance = m_UnderwaterSettings.FogStartDistance;
}

float OceanRenderFeature::GetSubmergedDepthForView(::GameEngine::Rendering::ViewId viewId) const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (const UnderwaterViewState* state = m_UnderwaterByView.Find(viewId))
        return state->SubmergedDepth;
    return 0.0f;
}

bool OceanRenderFeature::IsSurfaceUndersideVisible(::GameEngine::Rendering::ViewId viewId) const
{
    if (!m_UnderwaterEnabled.load(std::memory_order_acquire))
        return false;
    std::lock_guard<std::mutex> lock(m_Mutex);
    const UnderwaterViewState* state = m_UnderwaterByView.Find(viewId);
    if (!state)
        return true;
    return state->Underwater != 0u || state->SubmergedDepth > -kSurfaceCullClearance;
}

void OceanRenderFeature::SetUnderwaterActive(::GameEngine::Rendering::ViewId viewId, bool active,
                                             float submergedDepth)
{
    const bool enabled = m_UnderwaterEnabled.load(std::memory_order_acquire);
    std::lock_guard<std::mutex> lock(m_Mutex);
    UnderwaterViewState& state = m_UnderwaterByView.GetOrInsert(viewId);
    state.Underwater = (enabled && active) ? 1u : 0u;
    state.SubmergedDepth = submergedDepth;
}

void OceanRenderFeature::SetUnderwaterVolumes(const std::vector<UnderwaterVolumeBox>& boxes)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_UnderwaterVolumes = boxes;
}

void OceanRenderFeature::SetUnderwaterVolumePolygons(
    const std::vector<UnderwaterVolumePolygon>& polygons)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_UnderwaterVolumePolygons = polygons;
}

void OceanRenderFeature::SetUnderwaterExclusionVolumes(const std::vector<UnderwaterVolumeBox>& boxes)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_UnderwaterExclusionVolumes = boxes;
}

void OceanRenderFeature::SetUnderwaterPortalOccluders(const std::vector<UnderwaterVolumeBox>& boxes)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_UnderwaterPortalOccluders = boxes;
}

bool OceanRenderFeature::HasUnderwaterVolumes() const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    return m_SplineRaster.HasUnderwater() || !m_UnderwaterVolumes.empty() ||
           !m_UnderwaterVolumePolygons.empty();
}

bool OceanRenderFeature::IsUnderwaterExcluded(float x, float y, float z) const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    for (const UnderwaterVolumeBox& b : m_UnderwaterExclusionVolumes)
    {
        if (x < b.Center.x - b.HalfExtent.x || x > b.Center.x + b.HalfExtent.x || y < b.Center.y - b.HalfExtent.y ||
            y > b.Center.y + b.HalfExtent.y || z < b.Center.z - b.HalfExtent.z || z > b.Center.z + b.HalfExtent.z)
            continue;
        return true;
    }
    return false;
}

OceanViewSubmersion OceanRenderFeature::SampleViewSubmersion(const Rendering::CameraData& camera) const
{
    const OceanAnchor anchor = GetAnchor();
    const OceanSnapEye eye = OceanEyeInAnchor(camera, anchor);
    const float x = eye.X;
    const float y = camera.cameraPos.y;
    const float z = eye.Z;
    OceanViewSubmersion submersion{};
    if (IsUnderwaterExcluded(x, y, z))
        return submersion;
    if (HasUnderwaterVolumes())
    {
        // Volume / fly-through mode: submerged only when the camera sits inside
        // an authored water volume; the overlay fog depth is measured down from
        // that box's top. Confines the underwater look to a bounded body.
        submersion.Submerged = TestUnderwaterVolume(x, y, z, submersion.Depth);
        return submersion;
    }
    // Every body that confines the surface is hidden: there is no water to be under.
    if (IsEveryConfiningWaterBodyHidden())
        return submersion;
    // Infinite SeaLevel plane. Enable the overlay + two-sided surface across
    // the whole near-surface zone using the FLAT sea level plus a wave-crest
    // headroom, NOT the per-XZ wave height: comparing the camera to the wavy
    // surface at its exact XZ flickers in troughs (the surface dips a metre+
    // below the camera), which briefly disables the overlay and exposes the
    // un-fogged, back-face-culled surface underside as a grey void at the
    // waterline. The fullscreen frag masks above/below per pixel, so activating
    // a couple of metres above the surface is a no-op above the line.
    // The depth keeps the true (wavy) depth so the overlay fog strength
    // still tracks how deep the camera actually is.
    constexpr float kOverlayActivationHeadroom = 2.0f; // metres above flat sea level
    const Mathematics::WorldPosition eyeInWorld = OceanAnchorPointToWorld(anchor, Mathematics::Vector3(x, y, z));
    submersion.Depth = SampleSurfaceForRendering(eyeInWorld).Height - y;
    submersion.Submerged = y < GetParams().SeaLevel + kOverlayActivationHeadroom;
    return submersion;
}

float32 OceanRenderFeature::SeabedEyeCrest(const OceanParamsGPU& params, float32 waveBoundM,
                                           const Rendering::CameraData& camera, float32 nearM) const
{
    // The surface under the eye and the near plane's corners, within kSurfaceCullClearance of the drawn one, from the
    // FFT height field or the exact analytic waves. Moving dynamic waves, or any other sample (outside the read tile,
    // no readback yet), take the wave bound.
    if (m_DynWavesReady && IsDynWavesEnabled() && !m_DynWaves.IsQuiescent())
        return waveBoundM;
    const bool fft = params.WaveMode >= 1u && params.FFTCascadeCount >= 1u;
    const OceanQuerySource measuredSource = fft ? OceanQuerySource::BakedHeightField : OceanQuerySource::AnalyticGerstner;
    const Mathematics::Matrix4x4& view = camera.view;
    const Mathematics::Vector3 forward(view[0][2], view[1][2], view[2][2]);
    const Mathematics::Vector3 right = Mathematics::Vector3(view[0][0], view[1][0], view[2][0]) / camera.proj[0][0];
    const Mathematics::Vector3 up = Mathematics::Vector3(view[0][1], view[1][1], view[2][1]) / camera.proj[1][1];
    float32 crest = -std::numeric_limits<float32>::infinity();
    for (uint32 point = 0; point < 5u; ++point)
    {
        Mathematics::Vector3 offset(0.0f, 0.0f, 0.0f);
        if (point > 0u)
            offset = (forward + right * ((point & 1u) ? 1.0f : -1.0f) + up * ((point & 2u) ? 1.0f : -1.0f)) *
                     std::max(nearM, 0.0f);
        const OceanSurfaceSample sample = SampleSurfaceForRendering(
            Mathematics::WorldPosition{camera.Eye.X + offset.x, camera.Eye.Y, camera.Eye.Z + offset.z});
        if (!sample.Valid || sample.Source != measuredSource)
            return waveBoundM;
        crest = std::max(crest, sample.Height - params.SeaLevel);
    }
    return crest;
}

OceanSeabedCover OceanRenderFeature::GetSeabedCover(const Rendering::CameraData& camera, float nearM) const
{
    if (!m_Initialized || !HasOcean() || (m_ClipReady && IsClipEnabled() && m_Clip.HasSources()))
        return {};
    OceanParamsGPU params = GetParams();
    float32 waveBound = ResolveSurfaceDisplacementBound(params, GetLocalFFTReadyMask());
    // The stored params hold no DynamicWavesAvailable (FillViewParams stamps it per view): ask the sim itself. The
    // surface draws no dynamic waves once they are quiescent (OceanForwardContributor).
    if (IsDynWavesReady() && IsDynWavesEnabled() && !m_DynWaves.IsQuiescent())
        waveBound += std::max(params.DynWavesDisplacementClamp, 0.0f);
    const float32 eyeCrest = SeabedEyeCrest(params, waveBound, camera, nearM);
    float32 eyeHeldCrest = eyeCrest;
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (m_WaterBodiesConstrainSurface || m_SplineRaster.HasUnderwater() || !m_UnderwaterVolumes.empty() ||
            !m_UnderwaterVolumePolygons.empty() || !m_UnderwaterExclusionVolumes.empty())
            return {};
        for (const OceanInputDrawPacket& input : *m_TypedInputPackets)
            if (input.Family == OceanInputFamily::Height || input.Family == OceanInputFamily::AnimatedWaves)
                return {};
        // A water material blends its fog density over the ocean's, so the least density of each channel bounds
        // the blend. The auto end distance of a linear or smooth falloff follows the blended density, which no
        // least density bounds.
        const bool autoEnd = params.DepthFogFalloffMode >= 0.5f &&
                             !(params.DepthFogEndDistance > std::max(params.DepthFogStartDistance, 0.0f));
        if (autoEnd && !m_WaterMaterials.empty())
            return {};
        // It blends its refraction strength the same way, so the largest strength bounds the refraction reach.
        for (const OceanWaterMaterialGPU& material : m_WaterMaterials)
        {
            for (uint32 channel = 0; channel < 3u; ++channel)
                params.DepthFogDensity[channel] = std::min(params.DepthFogDensity[channel], material.Fog[channel]);
            params.RefractionStrength = std::max(params.RefractionStrength, material.Fog.w);
        }
        const OceanRecentMaximum::Clock::time_point now = OceanRecentMaximum::Clock::now();
        waveBound = OceanSeabedHeldWaveBound(m_SeabedFloorHold, waveBound, now);
        eyeHeldCrest = OceanSeabedHeldWaveBound(m_SeabedEyeCrestHold, eyeCrest, now);
    }
    return OceanSeabedCoverOfCamera(params, waveBound, eyeHeldCrest, nearM, camera);
}

float OceanRenderFeature::ResolveSurfaceDisplacementBound(const OceanParamsGPU& params,
                                                          uint32 localFFTReadyMask) const
{
    float measured = 0.0f;
    const bool hasMeasurement = localFFTReadyMask == 0u && m_HeightFieldReady &&
                                m_HeightField.GetRecentMaxVerticalDisplacement(measured);
    return ReflectedCausticsSurfaceDisplacementBound(params, hasMeasurement ? &measured : nullptr);
}

bool OceanRenderFeature::TestUnderwaterVolume(float x, float y, float z, float& outDepth) const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    for (const UnderwaterVolumeBox& b : m_UnderwaterExclusionVolumes)
    {
        if (x < b.Center.x - b.HalfExtent.x || x > b.Center.x + b.HalfExtent.x || y < b.Center.y - b.HalfExtent.y ||
            y > b.Center.y + b.HalfExtent.y || z < b.Center.z - b.HalfExtent.z || z > b.Center.z + b.HalfExtent.z)
            continue;
        return false;
    }
    if (m_SplineRaster.UnderwaterDepth(x, y, z, outDepth))
        return true;
    for (const UnderwaterVolumeBox& b : m_UnderwaterVolumes)
    {
        if (!b.Drawn)
            continue;
        if (x < b.Center.x - b.HalfExtent.x || x > b.Center.x + b.HalfExtent.x || y < b.Center.y - b.HalfExtent.y ||
            y > b.Center.y + b.HalfExtent.y || z < b.Center.z - b.HalfExtent.z || z > b.Center.z + b.HalfExtent.z)
            continue;
        outDepth = (b.Center.y + b.HalfExtent.y) - y; // depth below the box top (>= 0 inside)
        return true;
    }
    for (const UnderwaterVolumePolygon& p : m_UnderwaterVolumePolygons)
    {
        const float depth = std::max(p.Depth, 0.0f);
        if (!p.Drawn || depth <= 0.0f || y > p.SurfaceY || y < p.SurfaceY - depth)
            continue;
        if (!Mathematics::PointInPolygon(Mathematics::Vector2(x, z), UsedPointsXZ(p)))
            continue;
        outDepth = p.SurfaceY - y;
        return true;
    }
    return false;
}

Rendering::RenderGraph::RGUploadRing::Alloc OceanRenderFeature::UploadWaterMaterials(
    Rendering::RenderGraph::RGFrame& frame, const OceanAnchor& viewFrame, uint64& outBytes) const
{
    constexpr uint64 kCountLaneBytes = 16u;
    std::lock_guard<std::mutex> lock(m_Mutex);
    outBytes = kCountLaneBytes + m_WaterMaterials.size() * sizeof(OceanWaterMaterialGPU);
    const auto upload = frame.AllocUpload(outBytes);
    if (!upload.Valid())
        return upload;
    std::memset(upload.Ptr, 0, kCountLaneBytes);
    static_cast<uint32*>(upload.Ptr)[0] = static_cast<uint32>(m_WaterMaterials.size());
    auto* materials = reinterpret_cast<OceanWaterMaterialGPU*>(static_cast<uint8*>(upload.Ptr) + kCountLaneBytes);
    for (size_t i = 0; i < m_WaterMaterials.size(); ++i)
    {
        materials[i] = WaterMaterialInFrame(m_WaterMaterials[i], m_Anchor, viewFrame);
        materials[i].PatternFrame =
            ComputeOceanScalePatternFrame(viewFrame, materials[i].Surface[1], materials[i].FoamDetail[1]);
    }
    return upload;
}

bool OceanRenderFeature::IsUnderwaterPortalOnScreen(const OceanUnderwaterPortalData& data,
                                                    const Rendering::CameraData& camera) const
{
    const OceanAnchor viewFrame = OceanCameraSector(camera);
    return IsUnderwaterPortalInView(data, OceanAnchorViewProjection(camera, viewFrame));
}

OceanCascadeLayoutGPU OceanRenderFeature::GetWaveMaskLayoutForView(const Rendering::CameraData& camera) const
{
    return m_WaveMask.LayoutInAnchor(OceanCameraSector(camera));
}

void OceanRenderFeature::FillUnderwaterPortalData(OceanUnderwaterPortalData& data,
                                                  const Rendering::CameraData& camera, uint32 maxVolumeBoxes,
                                                  uint32 maxExclusionBoxes, uint32 maxPolygons,
                                                  uint32 maxOccluderBoxes) const
{
    // The underwater pass compares the portal data with positions in the view's ocean frame: the records move
    // there from the anchor frame in double and round once.
    const OceanAnchor viewFrame = OceanCameraSector(camera);
    std::lock_guard<std::mutex> lock(m_Mutex);
    data.Enabled = false;
    data.Materials.clear();
    for (const OceanWaterMaterialGPU& material : m_WaterMaterials)
        data.Materials.push_back(WaterMaterialInFrame(material, m_Anchor, viewFrame));
    data.Ribbons.clear();
    data.Volumes.clear();
    data.Polygons.clear();
    data.Exclusions.clear();
    data.Occluders.clear();
    if (!m_UnderwaterEnabled.load(std::memory_order_acquire))
        return;

    auto appendBox = [this, &viewFrame](std::vector<OceanUnderwaterPortalBox>& dst,
                                         const UnderwaterVolumeBox& src, uint32 maxCount)
    {
        if (dst.size() >= static_cast<size_t>(maxCount) ||
            src.HalfExtent.x <= 0.0f || src.HalfExtent.y <= 0.0f || src.HalfExtent.z <= 0.0f)
        {
            return;
        }
        OceanUnderwaterPortalBox b{};
        b.CenterX = src.Center.x;
        b.CenterY = src.Center.y;
        b.CenterZ = src.Center.z;
        b.HalfX = src.HalfExtent.x;
        b.HalfY = src.HalfExtent.y;
        b.HalfZ = src.HalfExtent.z;
        MoveFootprintPoint(b.CenterX, b.CenterZ, m_Anchor, viewFrame);
        dst.push_back(b);
    };

    data.Volumes.reserve(std::min<uint32>(maxVolumeBoxes,
                                          static_cast<uint32>(m_UnderwaterVolumes.size())));
    data.Polygons.reserve(std::min<uint32>(maxPolygons,
                                           static_cast<uint32>(m_UnderwaterVolumePolygons.size())));
    data.Exclusions.reserve(std::min<uint32>(maxExclusionBoxes,
                                             static_cast<uint32>(m_UnderwaterExclusionVolumes.size())));
    data.Occluders.reserve(std::min<uint32>(maxOccluderBoxes,
                                            static_cast<uint32>(m_UnderwaterPortalOccluders.size())));

    for (const UnderwaterVolumeBox& b : m_UnderwaterVolumes)
        if (b.Drawn)
            appendBox(data.Volumes, b, maxVolumeBoxes);

    for (const UnderwaterVolumePolygon& p : m_UnderwaterVolumePolygons)
    {
        if (!p.Drawn || data.Polygons.size() >= static_cast<size_t>(maxPolygons) ||
            p.PointCount < 3u || p.Depth <= 0.0f)
        {
            continue;
        }

        OceanUnderwaterPortalPolygon polygon{};
        polygon.SurfaceY = p.SurfaceY;
        polygon.Depth = p.Depth;
        polygon.PointCount = std::min<uint32>(
            p.PointCount, kMaxOceanUnderwaterPortalPolygonPoints);
        for (uint32 i = 0; i < polygon.PointCount; ++i)
        {
            polygon.X[i] = p.PointsXZ[i].x;
            polygon.Z[i] = p.PointsXZ[i].y;
            MoveFootprintPoint(polygon.X[i], polygon.Z[i], m_Anchor, viewFrame);
        }
        data.Polygons.push_back(polygon);
    }

    for (const UnderwaterVolumeBox& b : m_UnderwaterExclusionVolumes)
        appendBox(data.Exclusions, b, maxExclusionBoxes);

    for (const UnderwaterVolumeBox& b : m_UnderwaterPortalOccluders)
        appendBox(data.Occluders, b, maxOccluderBoxes);

    m_SplineRaster.CopyUnderwaterTree(data.Ribbons);
    MoveRibbonTree(data.Ribbons, m_Anchor, viewFrame);
    data.Enabled = !data.Ribbons.empty() || !data.Volumes.empty() || !data.Polygons.empty();
}

namespace
{
bool WaterBodyBoxesEqual(const std::vector<OceanRenderFeature::WaterBodyBox>& a,
                         const std::vector<OceanRenderFeature::WaterBodyBox>& b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
    {
        if (a[i].CenterXZ.x != b[i].CenterXZ.x || a[i].CenterXZ.y != b[i].CenterXZ.y ||
            a[i].HalfExtentXZ.x != b[i].HalfExtentXZ.x || a[i].HalfExtentXZ.y != b[i].HalfExtentXZ.y ||
            a[i].Drawn != b[i].Drawn)
            return false;
    }
    return true;
}

bool WaterBodyPolygonsEqual(const std::vector<OceanRenderFeature::WaterBodyPolygon>& a,
                            const std::vector<OceanRenderFeature::WaterBodyPolygon>& b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
    {
        if (a[i].PointCount != b[i].PointCount || a[i].Drawn != b[i].Drawn)
            return false;
        const uint32 count = std::min(a[i].PointCount, kMaxOceanClipPolygonPoints);
        for (uint32 p = 0; p < count; ++p)
        {
            if (a[i].PointsXZ[p].x != b[i].PointsXZ[p].x || a[i].PointsXZ[p].y != b[i].PointsXZ[p].y)
                return false;
        }
    }
    return true;
}

bool WaterMaterialsEqualForPlanes(const std::vector<OceanWaterMaterialGPU>& a,
                                  const std::vector<OceanWaterMaterialGPU>& b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
    {
        if (a[i].Bounds.x != b[i].Bounds.x || a[i].Bounds.y != b[i].Bounds.y ||
            a[i].Bounds.z != b[i].Bounds.z || a[i].Bounds.w != b[i].Bounds.w ||
            a[i].PointCount != b[i].PointCount || a[i].Priority != b[i].Priority ||
            a[i].Deep.r != b[i].Deep.r || a[i].Deep.g != b[i].Deep.g || a[i].Deep.b != b[i].Deep.b ||
            a[i].Shallow.r != b[i].Shallow.r || a[i].Shallow.g != b[i].Shallow.g || a[i].Shallow.b != b[i].Shallow.b)
            return false;
        const float clampedPoints =
            std::clamp(a[i].PointCount, 0.0f, static_cast<float>(kMaxOceanClipPolygonPoints));
        const uint32 count = static_cast<uint32>(clampedPoints + 0.5f);
        for (uint32 p = 0; p < count; ++p)
        {
            if (a[i].Points[p].x != b[i].Points[p].x || a[i].Points[p].y != b[i].Points[p].y)
                return false;
        }
    }
    return true;
}
} // namespace

void OceanRenderFeature::SetWaterMaterials(std::vector<OceanWaterMaterialGPU> materials)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    const bool changed = !WaterMaterialsEqualForPlanes(m_WaterMaterials, materials);
    m_WaterMaterials = std::move(materials);
    if (changed)
        m_WaterPlaneChangeSerial.fetch_add(1u, std::memory_order_release);
}

void OceanRenderFeature::SetWaterBodies(const std::vector<WaterBodyBox>& boxes, bool constrainSurface)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    const bool changed =
        m_WaterBodiesConstrainSurface != constrainSurface || !WaterBodyBoxesEqual(m_WaterBodies, boxes);
    m_WaterBodies = boxes;
    m_WaterBodiesConstrainSurface = constrainSurface;
    m_HiddenWaterBodyBoxes = static_cast<uint32>(std::ranges::count(boxes, false, &WaterBodyBox::Drawn));
    m_HiddenWaterBodyCount.store(m_HiddenWaterBodyBoxes + m_HiddenWaterBodyPolygons, std::memory_order_relaxed);
    if (changed)
        m_WaterPlaneChangeSerial.fetch_add(1u, std::memory_order_release);
}

void OceanRenderFeature::SetWaterBodyStamps(const std::vector<WaterBodyStamp>& stamps)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_WaterBodyStamps = stamps;
}

void OceanRenderFeature::SetWaterBodyPolygons(const std::vector<WaterBodyPolygon>& polygons)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    const bool changed = !WaterBodyPolygonsEqual(m_WaterBodyPolygons, polygons);
    m_WaterBodyPolygons = polygons;
    m_HiddenWaterBodyPolygons = static_cast<uint32>(std::ranges::count(polygons, false, &WaterBodyPolygon::Drawn));
    m_HiddenWaterBodyCount.store(m_HiddenWaterBodyBoxes + m_HiddenWaterBodyPolygons, std::memory_order_relaxed);
    if (changed)
        m_WaterPlaneChangeSerial.fetch_add(1u, std::memory_order_release);
}

void OceanRenderFeature::SetWaterBodyWaveOverrides(
    const std::vector<WaterBodyWaveBox>& boxes, const std::vector<WaterBodyWavePolygon>& polygons,
    const std::vector<WaterBodyWaveTextureBox>& textures)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_WaterBodyWaveBoxes = boxes;
    m_WaterBodyWavePolygons = polygons;
    m_WaterBodyWaveTextureBoxes = textures;
}

void OceanRenderFeature::CopyWaterPlaneSnapshot(WaterPlaneSnapshot& out) const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    out.HasOcean = m_HasOcean.load(std::memory_order_acquire);
    out.ConstrainSurface = m_WaterBodiesConstrainSurface;
    out.SeaLevel = m_Params.SeaLevel;
    out.DeepColor = m_Params.DeepColor;
    out.ShallowColor = m_Params.SubSurfaceShallowCol;
    out.Anchor = m_Anchor;
    if (!out.HasOcean)
    {
        out.WaterBodies.clear();
        out.WaterBodyPolygons.clear();
        out.WaterMaterials.clear();
        return;
    }
    out.WaterBodies = m_WaterBodies;
    out.WaterBodyPolygons = m_WaterBodyPolygons;
    out.WaterMaterials = m_WaterMaterials;
}

bool OceanRenderFeature::HasTraceableWaterPlanes() const
{
    if (!m_HasOcean.load(std::memory_order_acquire))
        return false;
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (!m_WaterBodiesConstrainSurface)
        return true;
    for (const WaterBodyBox& box : m_WaterBodies)
    {
        if (box.Drawn && box.HalfExtentXZ.x > 0.0f && box.HalfExtentXZ.y > 0.0f)
            return true;
    }
    for (const WaterBodyPolygon& poly : m_WaterBodyPolygons)
    {
        if (poly.Drawn && poly.PointCount >= 3u)
            return true;
    }
    return false;
}

bool OceanRenderFeature::IsSurfaceQueryAllowed(float x, float z) const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (!m_WaterBodiesConstrainSurface)
        return true;
    if (m_SplineRaster.Contains(x, z))
        return true;
    for (const WaterBodyBox& b : m_WaterBodies)
    {
        if (std::abs(x - b.CenterXZ.x) <= b.HalfExtentXZ.x && std::abs(z - b.CenterXZ.y) <= b.HalfExtentXZ.y)
            return true;
    }
    for (const WaterBodyStamp& s : m_WaterBodyStamps)
    {
        const float halfWidth = std::max(s.HalfWidth, 0.0f);
        if (std::abs(x - s.CenterX) <= halfWidth && std::abs(z - s.CenterZ) <= halfWidth)
            return true;
    }
    for (const WaterBodyPolygon& p : m_WaterBodyPolygons)
    {
        if (Mathematics::PointInPolygon(Mathematics::Vector2(x, z), UsedPointsXZ(p)))
            return true;
    }
    return false;
}

bool OceanRenderFeature::IsWaterFootprintInView(const Mathematics::Matrix4x4& viewProj, float minY, float maxY,
                                                 float horizontalMargin) const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    const OceanFootprintFrustum frustum(viewProj);
    if (!m_WaterBodiesConstrainSurface)
        return frustum.IntersectsHorizontalBand(minY, maxY);
    const auto footprintInView = [&](float minX, float minZ, float maxX, float maxZ)
    {
        return frustum.Intersects(minX - horizontalMargin, minY, minZ - horizontalMargin,
                                  maxX + horizontalMargin, maxY, maxZ + horizontalMargin);
    };
    float ribbonMinX = 0.0f, ribbonMinZ = 0.0f, ribbonMaxX = 0.0f, ribbonMaxZ = 0.0f;
    if (m_SplineRaster.SurfaceBoundsXZ(ribbonMinX, ribbonMinZ, ribbonMaxX, ribbonMaxZ) &&
        footprintInView(ribbonMinX, ribbonMinZ, ribbonMaxX, ribbonMaxZ))
        return true;
    for (const WaterBodyBox& b : m_WaterBodies)
    {
        if (!b.Drawn)
            continue;
        if (footprintInView(b.CenterXZ.x - b.HalfExtentXZ.x, b.CenterXZ.y - b.HalfExtentXZ.y, b.CenterXZ.x + b.HalfExtentXZ.x,
                            b.CenterXZ.y + b.HalfExtentXZ.y))
            return true;
    }
    for (const WaterBodyStamp& s : m_WaterBodyStamps)
    {
        const float halfWidth = std::max(s.HalfWidth, 0.0f);
        if (footprintInView(s.CenterX - halfWidth, s.CenterZ - halfWidth, s.CenterX + halfWidth,
                            s.CenterZ + halfWidth))
            return true;
    }
    for (const WaterBodyPolygon& p : m_WaterBodyPolygons)
    {
        if (!p.Drawn)
            continue;
        if (frustum.IntersectsPolygon(UsedPointsXZ(p), minY, maxY, horizontalMargin))
            return true;
    }
    return false;
}

bool OceanRenderFeature::IsEveryConfiningWaterBodyHidden() const
{
    // No body is hidden (the default): one integer read, no lock.
    if (m_HiddenWaterBodyCount.load(std::memory_order_relaxed) == 0)
        return false;
    std::lock_guard<std::mutex> lock(m_Mutex);
    // Ribbon surfaces confine the surface but cannot be hidden.
    float minX = 0.0f, minZ = 0.0f, maxX = 0.0f, maxZ = 0.0f;
    if (!m_WaterBodiesConstrainSurface || m_HiddenWaterBodyBoxes + m_HiddenWaterBodyPolygons == 0 ||
        !m_WaterBodyStamps.empty() || m_SplineRaster.SurfaceBoundsXZ(minX, minZ, maxX, maxZ))
        return false;
    for (const WaterBodyBox& b : m_WaterBodies)
        if (b.Drawn)
            return false;
    for (const WaterBodyPolygon& p : m_WaterBodyPolygons)
        if (p.Drawn)
            return false;
    return true;
}

float OceanRenderFeature::SampleWaterBodyWaveWeight(float x, float z) const
{
    return SampleWaterBodyWaveOverride(Mathematics::WorldPosition{x, 0.0, z}, GetParams().Time).Weight;
}

OceanRenderFeature::WaterBodyWaveOverrideSample OceanRenderFeature::SampleWaterBodyWaveOverride(
    const Mathematics::WorldPosition& point, float time) const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    // The footprints are in the anchor frame; the local waves take the phase of the point's own sector.
    const Mathematics::Vector3 anchorPoint = point - OceanAnchorOrigin(m_Anchor);
    const float32 x = anchorPoint.x;
    const float32 z = anchorPoint.z;
    const OceanQuerySectorPoint wavePoint = SplitOceanQueryPoint(point);
    WaterBodyWaveOverrideSample sample{};
    for (const WaterBodyWaveBox& b : m_WaterBodyWaveBoxes)
    {
        const float32 blend = RectInteriorWeight(x, z, b);
        if (blend <= 0.0f)
            continue;
        float32 localSlopeX = 0.0f;
        float32 localSlopeZ = 0.0f;
        const float32 localHeight = EvaluateLocalWaterBodyWavePacket(
            wavePoint, time, b.LocalWaveCount, b.LocalAmplitude, b.LocalWavelength,
            b.LocalDirX, b.LocalDirZ, b.LocalWaveExtra, localSlopeX, localSlopeZ);
        sample.Weight = Math::Lerp(sample.Weight, std::max(b.Weight, 0.0f), blend);
        sample.Chop = Math::Lerp(sample.Chop, std::max(b.Chop, 0.0f), blend);
        const float32 sourceLocalFFTBlend = Math::Clamp01(b.LocalFFTBlend);
        sample.LocalFFTBlend = Math::Lerp(sample.LocalFFTBlend, sourceLocalFFTBlend, blend);
        if (sourceLocalFFTBlend > 1e-5f && blend > 1e-5f)
            sample.LocalFFTStream = std::min<uint32>(b.LocalFFTStream, kMaxOceanLocalFFTStreams - 1u);
        sample.LocalHeight = Math::Lerp(sample.LocalHeight, localHeight, blend);
        sample.LocalSlopeX = Math::Lerp(sample.LocalSlopeX, localSlopeX, blend);
        sample.LocalSlopeZ = Math::Lerp(sample.LocalSlopeZ, localSlopeZ, blend);
    }
    for (const WaterBodyWavePolygon& p : m_WaterBodyWavePolygons)
    {
        const float32 blend = PolygonInteriorWeightXZ(x, z, p.PointCount, p.X, p.Z, p.Feather);
        if (blend <= 0.0f)
            continue;
        float32 localSlopeX = 0.0f;
        float32 localSlopeZ = 0.0f;
        const float32 localHeight = EvaluateLocalWaterBodyWavePacket(
            wavePoint, time, p.LocalWaveCount, p.LocalAmplitude, p.LocalWavelength,
            p.LocalDirX, p.LocalDirZ, p.LocalWaveExtra, localSlopeX, localSlopeZ);
        sample.Weight = Math::Lerp(sample.Weight, std::max(p.Weight, 0.0f), blend);
        sample.Chop = Math::Lerp(sample.Chop, std::max(p.Chop, 0.0f), blend);
        const float32 sourceLocalFFTBlend = Math::Clamp01(p.LocalFFTBlend);
        sample.LocalFFTBlend = Math::Lerp(sample.LocalFFTBlend, sourceLocalFFTBlend, blend);
        if (sourceLocalFFTBlend > 1e-5f && blend > 1e-5f)
            sample.LocalFFTStream = std::min<uint32>(p.LocalFFTStream, kMaxOceanLocalFFTStreams - 1u);
        sample.LocalHeight = Math::Lerp(sample.LocalHeight, localHeight, blend);
        sample.LocalSlopeX = Math::Lerp(sample.LocalSlopeX, localSlopeX, blend);
        sample.LocalSlopeZ = Math::Lerp(sample.LocalSlopeZ, localSlopeZ, blend);
    }
    for (const WaterBodyWaveTextureBox& t : m_WaterBodyWaveTextureBoxes)
    {
        float32 blend = RectInteriorWeight(x, z, t);
        if (blend <= 0.0f)
            continue;
        blend *= Math::Clamp01(t.Coverage);
        if (blend <= 0.0f)
            continue;

        const float32 halfX = std::max(t.HalfX, 1e-3f);
        const float32 halfZ = std::max(t.HalfZ, 1e-3f);
        const float32 u = (x - (t.CenterX - halfX)) / (2.0f * halfX);
        const float32 v = (z - (t.CenterZ - halfZ)) / (2.0f * halfZ);
        float32 rgX = 1.0f;
        float32 rgY = 1.0f;
        if (t.Texture)
            t.Texture->SampleLinear(u, v, rgX, rgY);
        const float32 targetWeight = std::max(rgX * t.WeightScale + t.WeightBias, 0.0f);
        const float32 targetChop = std::max(rgY * t.ChopScale + t.ChopBias, 0.0f);
        sample.Weight = Math::Lerp(sample.Weight, targetWeight, blend);
        sample.Chop = Math::Lerp(sample.Chop, targetChop, blend);
        sample.TextureWaveMaskContributes = true;
        ++sample.TextureWaveMaskCount;
    }
    return sample;
}

void OceanRenderFeature::FillViewParams(
    OceanParamsGPU& out, const ::GameEngine::Rendering::CameraData& camera, const OceanAnchor& viewFrame,
    ::GameEngine::Rendering::ViewId viewId, uint32 frameIndex,
    bool refractionAvailable, bool seabedDepthAvailable, bool causticsAvailable, bool flowAvailable,
    bool dynWavesAvailable, bool waveMaskAvailable, bool clipAvailable, bool albedoAvailable,
    bool foamTextureAvailable, bool causticsTextureAvailable, bool planarReflectionAvailable)
{
    OceanParamsGPU params = GetParamsForView(viewId);
    params.RefractionAvailable = refractionAvailable ? 1u : 0u;
    params.SeabedDepthAvailable = seabedDepthAvailable ? 1u : 0u;
    params.CausticsAvailable = causticsAvailable ? 1u : 0u;
    params.FlowAvailable = flowAvailable ? 1u : 0u;
    params.DynamicWavesAvailable = dynWavesAvailable ? 1u : 0u;
    params.ClipAvailable = clipAvailable ? 1u : 0u;
    params.AlbedoAvailable = albedoAvailable ? 1u : 0u;
    params.FoamTextureAvailable = foamTextureAvailable ? 1u : 0u;
    params.CausticsTextureAvailable = causticsTextureAvailable ? 1u : 0u;
    params.PlanarReflectionAvailable = planarReflectionAvailable ? 1u : 0u;
    params.CombineWavesAvailable = IsCombineReadyForFrame(frameIndex) ? 1u : 0u;
    params.WaveMaskAvailable = waveMaskAvailable ? 1u : 0u;
    params.LocalFFTAvailable = GetLocalFFTReadyMaskForFrame(frameIndex);
    params.FFTLayersToSum = m_FFT.GetLayersToSum();
    WriteViewFrame(params, camera, viewFrame);
    out = params;
}

void OceanRenderFeature::EnsureForwardContributor(Engine::Renderer::RenderServices& rs)
{
    if (m_ForwardContributor)
        return;
    m_ForwardContributor = std::make_unique<OceanForwardContributor>(*this, rs);
}

void OceanRenderFeature::RequestViewSimulationPipelines()
{
    // The gates of the per-view simulation passes in OceanRenderNode::DeclareForView that hold
    // without a frame.
    if (!m_Device)
        return;
    if (m_SeabedDepthReady && m_SeabedDepth.HasSeabeds())
        m_Device->RequestComputePipeline(m_SeabedDepth.GetPipelineId());
    if (m_FlowReady && m_Flow.HasSources())
        m_Device->RequestComputePipeline(m_Flow.GetPipelineId());
    if (m_WaveMaskReady && m_WaveMask.HasSources())
        m_Device->RequestComputePipeline(m_WaveMask.GetPipelineId());
    if (m_ClipReady && m_Clip.HasSources())
        m_Device->RequestComputePipeline(m_Clip.GetPipelineId());
    if (m_AlbedoReady && m_Albedo.HasSources())
        m_Device->RequestComputePipeline(m_Albedo.GetPipelineId());
    if (m_FoamReady && m_FoamSim.GetPendingSubstepCount() > 0u)
        m_Device->RequestComputePipeline(m_FoamSim.GetPipelineId());
}

void OceanRenderFeature::RequestWaveSimulationPipelines()
{
    if (!m_Device || !m_FFTReady)
        return;
    m_FFT.RequestPipelines(*m_Device);
    if (m_HeightFieldReady)
        m_Device->RequestComputePipeline(m_HeightField.GetPipelineId());
    if (m_CombineReady && IsCombineEnabled())
        m_Device->RequestComputePipeline(m_CombineSim.GetPipelineId());
}

bool OceanRenderFeature::RequestSurfacePipeline(Engine::Renderer::RenderServices& rs,
                                                ::GameEngine::Rendering::ViewId viewId,
                                                Rendering::MaterialKeyword passKeywords,
                                                const ::GameEngine::Rendering::PipelineFormatKey& formats)
{
    EnsureForwardContributor(rs);
    return m_ForwardContributor->RequestSurfacePipeline(viewId, passKeywords, formats);
}

bool OceanRenderFeature::RequestBoundSurfacePipeline(::GameEngine::Rendering::ViewId viewId,
                                                     const ::GameEngine::Rendering::PipelineFormatKey& formats)
{
    return m_ForwardContributor && m_ForwardContributor->RequestBoundSurfacePipeline(viewId, formats);
}

bool OceanRenderFeature::BuildSurfaceCommandForView(
    Engine::Renderer::RenderServices& rs,
    Rendering::RenderGraph::RGFrame& frame,
    ::GameEngine::Rendering::ViewId viewId,
    uint32 frameIndex,
    Rendering::MaterialKeyword passKeywords,
    const std::optional<Rendering::PipelineFormatKey>& passFormats,
    Engine::Renderer::DrawCommand& outCommand,
    std::span<const Rendering::RenderGraph::RGTexture>* outSampledCascades)
{
    EnsureForwardContributor(rs);
    if (!m_ForwardContributor)
        return false;

    Engine::Renderer::ForwardEmitContext ctx{};
    ctx.Device = m_Device;
    ctx.Services = &rs;
    ctx.Frame = &frame;
    ctx.FrameIndex = frameIndex;
    ctx.ViewId = viewId;
    return m_ForwardContributor->BuildForwardCommand(ctx, passKeywords, passFormats, outCommand, outSampledCascades);
}

} // namespace GameEngine::Ocean
