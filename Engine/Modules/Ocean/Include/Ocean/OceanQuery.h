#pragma once

#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Ocean/OceanTypes.h"

namespace GameEngine::Ocean
{

enum class OceanQuerySource : uint32
{
    None = 0,
    // The analytic Gerstner waves: the Gerstner wave mode, and the FFT mode before the first FFT readback.
    AnalyticGerstner = 1,
    BakedHeightField = 2,
    BakedFFTCPU = 3,
    GPUQuery = 4,
    CombinedCascade = 5,
};

using OceanSurfaceQueryHandle = uint64;

struct OceanSurfaceSample
{
    bool Valid = false;
    OceanQuerySource Source = OceanQuerySource::None;

    // The surface point: X and Z are the origin of the query point's sector plus the 32-bit surface point
    // relative to it, Y is the height in world meters.
    Mathematics::WorldPosition PositionWS{};
    Mathematics::Vector3 NormalWS{0.0f, 1.0f, 0.0f};
    Mathematics::Vector3 DisplacementWS{0.0f, 0.0f, 0.0f};
    // Velocity of the water surface at the fixed query point. Provider-backed queries:
    // meters per world second; a readback (GPU query, baked height field) has no horizontal
    // part. Direct samples: zero, or meters per ocean second from a baked FFT asset.
    Mathematics::Vector3 VelocityWS{0.0f, 0.0f, 0.0f};

    float32 Height = 0.0f;
    float32 SeaLevel = 0.0f;
    float32 WaveWeight = 1.0f;
    float32 WaveChop = 1.0f;
    bool TextureWaveMaskContributes = false;
    uint32 TextureWaveMaskCount = 0u;
    float32 LocalFFTBlend = 0.0f;
    uint32 LocalFFTStream = 0u;
    float32 LocalWaveHeight = 0.0f;
    float32 LocalWaveSlopeX = 0.0f;
    float32 LocalWaveSlopeZ = 0.0f;
    bool HasWaterDepth = false;
    float32 WaterDepth = 0.0f;
    float32 ShallowWaterFactor = 0.0f;
    float32 ShorelineContactFactor = 0.0f;
    float32 ShorelineFoamFactor = 0.0f;
};

struct OceanCurrentSample
{
    bool Valid = false;
    float32 FlowX = 0.0f;
    float32 FlowZ = 0.0f;
    uint32 RectSourceCount = 0;
    uint32 PolygonSourceCount = 0;

    // True when a sampled flow-map footprint overlaps the query point. FlowX/Z
    // include the decoded texture-vector sample when the CPU texture copy is loaded.
    bool TextureFlowMapContributes = false;
    uint32 TextureFlowMapCount = 0;
};

/// The analytic surface at the X and Z of `point`. The waves are evaluated at the point relative to its
/// sector, in 32 bits, with the sector's phases added last: exact at any distance from the origin, and
/// within 512 m of it the bits of a 32-bit world point.
OceanSurfaceSample SampleOceanSurfaceAnalytic(const OceanParamsGPU& params, const Mathematics::WorldPosition& point,
                                              float32 normalEpsilon = 0.5f);

/// SampleOceanSurfaceAnalytic for each of `count` points.
void SampleOceanSurfaceAnalyticBatch(const OceanParamsGPU& params, const Mathematics::WorldPosition* points,
                                     uint32 count, OceanSurfaceSample* outSamples, float32 normalEpsilon = 0.5f);

} // namespace GameEngine::Ocean
