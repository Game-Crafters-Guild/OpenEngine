#pragma once

#include "Types/Types.h"

namespace GameEngine::Mathematics {
struct Vector3Int;
}

namespace GameEngine::Engine::Renderer {

// std140 layout shared by VolumetricCloudsParamsUploadNode and the blocks of
// volumetric_clouds_params_fields.glsl (the march and the shadow), volumetric_clouds_resolve.frag and
// volumetric_clouds_composite.frag. Scalars, then one vec4 on a 16-byte
// boundary, so field order here IS the GPU ABI — keep in lockstep with the
// three shader blocks.
struct VolumetricCloudsParamsUBO
{
    float radius = 0.0f;
    float altitude = 900.0f;
    float thickness = 0.0f;
    int32 numStepsLight = 8;
    float stepSize = 11.0f;
    float rayOffsetStrength = 10.0f;
    float cloudScale = 1.0f;
    float densityMultiplier = 0.0f;
    float densityOffset = 0.0f;
    float shapeOffsetX = 0.0f;
    float shapeOffsetY = 0.0f;
    float shapeOffsetZ = 0.0f;
    float shapeWeightR = 1.0f;
    float shapeWeightG = 0.48f;
    float shapeWeightB = 0.15f;
    float shapeWeightA = 0.0f;
    float detailNoiseScale = 10.0f;
    float detailNoiseWeight = 0.1f;
    float detailWeightR = 1.0f;
    float detailWeightG = 0.5f;
    float detailWeightB = 0.25f;
    float detailOffsetX = 0.0f;
    float detailOffsetY = 0.0f;
    float detailOffsetZ = 0.0f;
    float lightAbsorptionThroughCloud = 1.0f;
    float lightAbsorptionTowardSun = 1.0f;
    float darknessThreshold = 0.2f;
    float phaseForward = 0.83f;
    float phaseBack = 0.3f;
    float phaseBase = 0.4f;
    float phaseFactor = 0.15f;
    float timeScale = 1.0f;
    float baseSpeed = 1.0f;
    float detailSpeed = 2.0f;
    float sunDirX = 0.35f;
    float sunDirY = 0.65f;
    float sunDirZ = 0.68f;
    float sunColorR = 1.0f;
    float sunColorG = 0.9f;
    float sunColorB = 0.8f;
    float sunIntensity = 1.0f;
    float historyWeight = 0.85f;
    // The noise coordinates of the view's render origin (FillVolumetricCloudsNoiseOrigin), per noise volume.
    float shapeOriginX = 0.0f;
    float shapeOriginY = 0.0f;
    float shapeOriginZ = 0.0f;
    float detailOriginX = 0.0f;
    float detailOriginY = 0.0f;
    float detailOriginZ = 0.0f;
    float multipleScattering = 1.0f;
    float skyLighting = 1.0f; // times the view's image-based light intensity; 0 = the view has none
    float marchPhase = 0.0f; // 0 to 3: the pixel of each 2x2 block that this frame marches
    float padding1 = 0.0f;
    // xyz = the up along which the irradiance cube holds its sky, w unused.
    float iblUp[4] = {0.0f, 1.0f, 0.0f, 0.0f};
};

static_assert(sizeof(VolumetricCloudsParamsUBO) == 224,
              "VolumetricCloudsParamsUBO must be 224 bytes");

/// Noise tiles per meter of the cloud shape volume at CloudScale 1. Mirror of kBaseScale in
/// volumetric_clouds_density.glsl.
inline constexpr float64 kVolumetricCloudsNoiseFrequency = 1.0 / 1000.0;

void FillVolumetricCloudsParamsUBO(const struct PostProcessSettings& settings,
                                   VolumetricCloudsParamsUBO& out);

/// Writes the noise coordinates of a render origin sector for the shape and the detail volume: the origin in
/// meters times each volume's frequency, reduced to one tile in double. The march adds them to the coordinates
/// of a position relative to that origin, so the clouds stay fixed in the world at any distance from the world
/// origin. Reads cloudScale and detailNoiseScale from `out`; all six are zero for sector (0,0,0).
void FillVolumetricCloudsNoiseOrigin(const Mathematics::Vector3Int& renderOriginSector,
                                     VolumetricCloudsParamsUBO& out);

} // namespace GameEngine::Engine::Renderer
