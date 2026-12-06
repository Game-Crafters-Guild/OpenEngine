#pragma once

#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/WorldPosition.h"
#include "Ocean/OceanAnchor.h"
#include "Ocean/OceanTypes.h"
#include "Ocean/OceanWaterMaterial.h"
#include "OceanWaveSample.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>

namespace GameEngine::Ocean
{

// The surface's patterns that are not the FFT, as the shaders evaluate them. OceanSurfaceComposeTests pins
// the shader line of each constant. The surface reads a point relative to its view's sector, and each pattern
// adds the view's sector origin reduced by that pattern's own period, so it reads the pattern of the world point.

/// One analytic ripple of WaterDetailNormal (water_shading.glsl): its direction in X and Z and its wave number
/// (rad/m), as the shader holds them.
struct OceanRipple
{
    Mathematics::Vector2 Direction;
    float32 WaveNumber = 0.0f;
};
inline const std::array<OceanRipple, 3> kOceanRipples = {OceanRipple{Mathematics::Vector2(0.80f, 0.60f), 1.30f},
                                                         OceanRipple{Mathematics::Vector2(-0.50f, 0.86f), 2.10f},
                                                         OceanRipple{Mathematics::Vector2(0.20f, -0.98f), 3.70f}};

// OceanMaterialEdgeWarp (ocean_material_profiles.glsl): the shader's tau, the broad and fine wavelengths (m),
// and the factors of the broad Y term and the fine Y term.
inline constexpr float32 kOceanEdgeWarpTau = 6.2831853f;
inline constexpr float32 kOceanEdgeWarpBroadWavelength = 26.0f;
inline constexpr float32 kOceanEdgeWarpFineWavelength = 9.0f;
inline constexpr float32 kOceanEdgeWarpBroadYFactor = 0.71f;
inline constexpr float32 kOceanEdgeWarpFineYFactor = 0.83f;

// OceanCaustics (ocean_common.glsl): the scale of the second caustics layer.
inline constexpr float32 kOceanCausticsSecondLayerScale = 1.37f;

// WaterShade (water_shading.glsl): the factor of each foam read on its point; the contact reads scale the point
// over the foam scale, and the cell layers of WaterProceduralFoam scale the read's point again.
inline constexpr float32 kOceanFoamContactClumpsFactor = 0.85f;
inline constexpr float32 kOceanFoamContactBubblesFactor = 2.6f;
inline constexpr float32 kOceanFoamCoverageFactor = 1.25f;
inline constexpr float32 kOceanFoamBubblesFactor = 0.74f;
inline constexpr float32 kOceanFoamMacroCellFactor = 0.6f;
inline constexpr float32 kOceanFoamMicroCellFactor = 2.3f;

/// The tiles per meter of each foam read of WaterShade at the foam scale `foamScale`, computed in the order of the
/// shader's 32-bit operations: index kWaterFoam* of water_shading.glsl.
struct OceanFoamReadScales
{
    std::array<float64, kOceanFoamReads> TilesPerMeter{};
};

inline OceanFoamReadScales ComputeOceanFoamReadScales(float32 foamScale)
{
    const float32 scale = std::max(foamScale, 0.01f);
    const float64 perScale = 1.0 / static_cast<float64>(scale);
    OceanFoamReadScales scales;
    scales.TilesPerMeter[0] = perScale * kOceanFoamContactClumpsFactor;
    scales.TilesPerMeter[1] = perScale * kOceanFoamContactBubblesFactor;
    scales.TilesPerMeter[2] = static_cast<float64>(kOceanFoamCoverageFactor) * perScale;
    scales.TilesPerMeter[3] = static_cast<float64>(kOceanFoamBubblesFactor / scale);
    scales.TilesPerMeter[4] = 1.0 / static_cast<float64>(std::max(scale / kOceanFoamCoverageFactor, 0.01f));
    scales.TilesPerMeter[5] = 1.0 / static_cast<float64>(std::max(scale / kOceanFoamBubblesFactor, 0.01f));
    return scales;
}

/// The coordinate of the origin of `frame` in a pattern of `tilesPerMeter` tiles per meter, within one tile: X in
/// x, Z in y. +0 at sector 0.
inline Mathematics::Vector2 OceanFrameTileOffset(const OceanAnchor& frame, float64 tilesPerMeter)
{
    return Mathematics::Vector2(Mathematics::SectorOriginPatternCoordinate(frame.SectorX, tilesPerMeter),
                                Mathematics::SectorOriginPatternCoordinate(frame.SectorZ, tilesPerMeter));
}

/// The origin of `frame` in a cell lattice of `cellsPerMeter` cells per meter: the whole cells in x (X) and y (Z),
/// the fraction of a cell in z and w. A hashed lattice has no period, so the whole cells stay whole; a float holds
/// them exactly below 2^24 cells. +0 at sector 0.
inline Mathematics::Vector4 OceanFrameCellOffset(const OceanAnchor& frame, float64 cellsPerMeter)
{
    const Mathematics::WorldPosition origin = OceanAnchorOrigin(frame);
    const float64 cellsX = origin.X * cellsPerMeter;
    const float64 cellsZ = origin.Z * cellsPerMeter;
    const float64 wholeX = std::floor(cellsX) + 0.0;
    const float64 wholeZ = std::floor(cellsZ) + 0.0;
    return Mathematics::Vector4(static_cast<float32>(wholeX), static_cast<float32>(wholeZ),
                                static_cast<float32>(cellsX - wholeX), static_cast<float32>(cellsZ - wholeZ));
}

/// The phase of `ripple` at `origin` for the normals scale `normalsScale`, reduced to [0, 2 pi); +0 at origin 0.
inline float32 OceanRipplePhase(const OceanRipple& ripple, const Mathematics::WorldPosition& origin,
                                float64 normalsScale)
{
    const float64 along = static_cast<float64>(ripple.Direction.x) * origin.X +
                          static_cast<float64>(ripple.Direction.y) * origin.Z;
    return OceanReducePhase(static_cast<float64>(ripple.WaveNumber) * normalsScale * along);
}

/// The pattern frame of a view in `viewFrame` for the patterns that `normalsScale` and `foamScale` set: the phase of
/// each analytic ripple, the UV offset of each detail normal tile level and the offsets of each foam read. The ocean
/// and each water material with scales of its own take theirs from this one function. +0 at sector X and Z 0.
inline OceanScalePatternFrameGPU ComputeOceanScalePatternFrame(const OceanAnchor& viewFrame, float32 normalsScale,
                                                               float32 foamScale)
{
    const Mathematics::WorldPosition origin = OceanAnchorOrigin(viewFrame);
    const float64 scale = normalsScale;
    OceanScalePatternFrameGPU frame;
    frame.RipplePhase = Mathematics::Vector4(OceanRipplePhase(kOceanRipples[0], origin, scale),
                                             OceanRipplePhase(kOceanRipples[1], origin, scale),
                                             OceanRipplePhase(kOceanRipples[2], origin, scale), 0.0f);
    for (uint32 level = 0; level < kOceanDetailNormalLevels; ++level)
        frame.DetailNormalOffset[level] =
            OceanFrameTileOffset(viewFrame, scale / std::ldexp(8.0, static_cast<int32>(level)));

    const OceanFoamReadScales foam = ComputeOceanFoamReadScales(foamScale);
    for (uint32 read = 0; read < kOceanFoamReads; ++read)
        frame.FoamTextureOffset[read] = OceanFrameTileOffset(viewFrame, foam.TilesPerMeter[read]);
    for (uint32 read = 0; read < kOceanFoamCellReads; ++read)
    {
        frame.FoamCellOffset[2 * read] =
            OceanFrameCellOffset(viewFrame, foam.TilesPerMeter[read] * kOceanFoamMacroCellFactor);
        frame.FoamCellOffset[2 * read + 1] =
            OceanFrameCellOffset(viewFrame, foam.TilesPerMeter[read] * kOceanFoamMicroCellFactor);
    }
    return frame;
}

/// Writes the view's pattern frame into `params` for a view in `viewFrame`, from the ocean's own normals scale,
/// foam scale and caustics scales in `params`. Every value is +0 at sector X and Z 0.
inline void WriteOceanPatternFrame(OceanParamsGPU& params, const OceanAnchor& viewFrame)
{
    const Mathematics::WorldPosition origin = OceanAnchorOrigin(viewFrame);
    const OceanScalePatternFrameGPU scaled =
        ComputeOceanScalePatternFrame(viewFrame, params.NormalsScale, params.FoamScale);
    params.DetailRipplePhase =
        Mathematics::Vector3(scaled.RipplePhase.x, scaled.RipplePhase.y, scaled.RipplePhase.z);
    std::copy(std::begin(scaled.DetailNormalOffset), std::end(scaled.DetailNormalOffset),
              std::begin(params.DetailNormalOffset));
    std::copy(std::begin(scaled.FoamTextureOffset), std::end(scaled.FoamTextureOffset),
              std::begin(params.FoamTextureOffset));
    std::copy(std::begin(scaled.FoamCellOffset), std::end(scaled.FoamCellOffset), std::begin(params.FoamCellOffset));

    const float64 broadPerMeter =
        static_cast<float64>(kOceanEdgeWarpTau) / static_cast<float64>(kOceanEdgeWarpBroadWavelength);
    const float64 finePerMeter =
        static_cast<float64>(kOceanEdgeWarpTau) / static_cast<float64>(kOceanEdgeWarpFineWavelength);
    params.MaterialEdgePhase = Mathematics::Vector4(
        OceanReducePhase(broadPerMeter * origin.X),
        OceanReducePhase(broadPerMeter * origin.Z * static_cast<float64>(kOceanEdgeWarpBroadYFactor)),
        OceanReducePhase(finePerMeter * origin.Z * static_cast<float64>(kOceanEdgeWarpFineYFactor)),
        OceanReducePhase(finePerMeter * origin.X));

    const float32 causticsPerMeter = 1.0f / std::max(params.CausticsScale, 1e-3f);
    const Mathematics::Vector2 firstLayer = OceanFrameTileOffset(viewFrame, causticsPerMeter);
    const Mathematics::Vector2 secondLayer =
        OceanFrameTileOffset(viewFrame, static_cast<float64>(kOceanCausticsSecondLayerScale) * causticsPerMeter);
    params.CausticsOffset = Mathematics::Vector4(firstLayer.x, firstLayer.y, secondLayer.x, secondLayer.y);
    params.CausticsDistortionOffset =
        OceanFrameTileOffset(viewFrame, 1.0 / static_cast<float64>(std::max(params.CausticsDistortionScale, 1e-3f)));
}

} // namespace GameEngine::Ocean
