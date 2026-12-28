#include "Engine/Rendering/HeightFogParamsUBO.h"

#include "Components/Rendering/PostProcessEffects/HeightFogEffect.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Engine/Rendering/SkyBackdrop.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Sky/SkySettings.h"

#include <algorithm>
#include <cmath>

namespace GameEngine::Engine::Renderer {

namespace
{
// The scale of the height fog's density noise from one octave to the next (GE_HeightFogFbm,
// height_fog_term.glsl: the fp32 literal 2.03).
constexpr float kHeightFogNoiseLacunarity = 2.03f;

// GE_HeightFogMaxOpticalDepth (height_fog_term.glsl): the optical depth of the fog at maxDistance.
float HeightFogMaxOpticalDepth(float density)
{
    const float d = Math::Clamp01(density);
    return d * d * 4.0f;
}

// GE_HeightFogSurface (height_fog_term.glsl) gives no fog at or below this extinction.
constexpr float kHeightFogNoFogExtinction = 1e-7f;

// The distance term of GE_HeightFogSurface (height_fog_term.glsl) for a surface at or past maxDistance, with its
// no-fog exit. The shader owns the rule; TheSkyHorizonDepthIsTheSurfaceFogsFarLimit compares the two on the GPU.
float HeightFogFarDistanceOpticalDepth(const HeightFogParamsUBO& params)
{
    const float extinction = HeightFogMaxOpticalDepth(params.density) / std::max(params.maxDistance, 1.0f);
    if (extinction <= kHeightFogNoFogExtinction)
        return 0.0f;
    const float segmentLength = std::max(params.maxDistance, 0.01f);
    const float smoothLength = std::max(params.smoothLength, 0.0001f);
    const float x = std::max(0.0f, segmentLength - std::max(params.minDistance, 0.0f));
    float depth = 0.0f;
    if (x < smoothLength)
    {
        const float invS = 1.0f / smoothLength;
        depth = invS * invS * x * x * x - 0.5f * invS * invS * invS * x * x * x * x;
    }
    else
    {
        depth = (x - smoothLength) + 0.5f * smoothLength;
    }
    return depth * extinction;
}
} // namespace

void FillHeightFogParamsUBO(const PostProcessSettings& settings, HeightFogParamsUBO& out)
{
    out.intensity = settings.HeightFogIntensity;
    out.density = settings.HeightFogDensity;
    out.maxOpacity = settings.HeightFogMaxOpacity;
    out.minDistance = settings.HeightFogMinDistance;
    out.smoothLength = settings.HeightFogSmoothLength;
    out.baseHeight = settings.HeightFogBaseHeight;
    out.transitionLength = settings.HeightFogTransitionLength;
    out.maxDistance = settings.HeightFogMaxDistance;
    out.gradientStrength = settings.HeightFogGradientStrength;
    out.emissiveR = settings.HeightFogEmissiveR;
    out.emissiveG = settings.HeightFogEmissiveG;
    out.emissiveB = settings.HeightFogEmissiveB;
    out.sunIntensity = settings.HeightFogSunIntensity;
    out.sunDirX = settings.HeightFogSunDirX;
    out.sunDirY = settings.HeightFogSunDirY;
    out.sunDirZ = settings.HeightFogSunDirZ;
    out.phase = settings.HeightFogPhase;
    out.sunColorR = settings.HeightFogSunColorR;
    out.sunColorG = settings.HeightFogSunColorG;
    out.sunColorB = settings.HeightFogSunColorB;
    out.phaseWeight0 = settings.HeightFogPhaseWeight0;
    out.phaseWeight1 = settings.HeightFogPhaseWeight1;
    out.skyPower = settings.HeightFogSkyPower;
    out.skyFillStart = settings.HeightFogSkyFillStart;
    out.skyFillEnd = settings.HeightFogSkyFillEnd;
    out.axisX = settings.HeightFogAxisX;
    out.axisY = settings.HeightFogAxisY;
    out.axisZ = settings.HeightFogAxisZ;
    out.noiseScale = settings.HeightFogNoiseScale;
    out.gradientLowR = settings.HeightFogGradientLowR;
    out.gradientLowG = settings.HeightFogGradientLowG;
    out.gradientLowB = settings.HeightFogGradientLowB;
    out.noiseStrength = settings.HeightFogNoiseStrength;
    out.gradientHighR = settings.HeightFogGradientHighR;
    out.gradientHighG = settings.HeightFogGradientHighG;
    out.gradientHighB = settings.HeightFogGradientHighB;
    out.noiseContrast = settings.HeightFogNoiseContrast;
    out.noiseVelX = settings.HeightFogNoiseVelX;
    out.noiseVelY = settings.HeightFogNoiseVelY;
    out.noiseVelZ = settings.HeightFogNoiseVelZ;

    out.flags = 0;
    if (settings.HeightFogDistanceFogEnabled)
        out.flags |= HeightFogFlagDistanceEnabled;
    if (settings.HeightFogHeightFogEnabled)
        out.flags |= HeightFogFlagHeightEnabled;
    if (settings.HeightFogNoiseEnabled)
        out.flags |= HeightFogFlagNoiseEnabled;
    if (settings.HeightFogSkyEnabled)
        out.flags |= HeightFogFlagSkyEnabled;

    out.axisMode = settings.HeightFogAxisMode;
    out.gradientMode = settings.HeightFogGradientMode;
    out.layerMode = settings.HeightFogLayerMode;
    out.horizonHeightOffset = settings.HeightFogHorizonHeightOffset;
    out.horizonHeightBlendStart = settings.HeightFogHorizonHeightBlendStart;
    out.horizonHeightBlendEnd = settings.HeightFogHorizonHeightBlendEnd;
    out.noiseMin = settings.HeightFogNoiseMin;
    out.noiseMax = settings.HeightFogNoiseMax;
    out.noiseFadeStart = settings.HeightFogNoiseFadeStart;
    out.noiseFadeEnd = settings.HeightFogNoiseFadeEnd;
    out.skyHorizonOffset = settings.HeightFogSkyHorizonOffset;
    out.skyBottomStrength = settings.HeightFogSkyBottomStrength;
    out.skyHorizonOpticalDepth = HeightFogSkyHorizonOpticalDepth(out);
}

float HeightFogSkyHorizonOpticalDepth(const HeightFogParamsUBO& params)
{
    // The height term along the horizon depends on the eye's height, so it gives no single far limit.
    const bool distanceOnly = (params.flags & HeightFogFlagDistanceEnabled) != 0 &&
                              (params.flags & HeightFogFlagHeightEnabled) == 0;
    return distanceOnly ? HeightFogFarDistanceOpticalDepth(params) : HeightFogMaxOpticalDepth(params.density);
}

void SetHeightFogRenderOrigin(const Mathematics::Vector3Int& sector, HeightFogParamsUBO& out)
{
    if (sector.x == 0 && sector.y == 0 && sector.z == 0)
        return;
    const Mathematics::WorldPosition originPosition =
        Mathematics::WorldPosition::FromSector(sector, Mathematics::Vector3{});
    const Mathematics::Vector3F64 origin(originPosition.X, originPosition.Y, originPosition.Z);

    // The fog axis as the shader reads it (GE_HeightFogAxis): normalized, +Y when unset.
    const Mathematics::Vector3F64 authoredAxis(out.axisX, out.axisY, out.axisZ);
    const Mathematics::Vector3F64 axis =
        authoredAxis.Length() <= 1e-5 ? Mathematics::Vector3F64(0.0, 1.0, 0.0) : authoredAxis.Normalize();
    out.baseHeight =
        static_cast<float>(static_cast<double>(out.baseHeight) - Mathematics::Vector3F64::Dot(origin, axis));

    // The origin's noise coordinate (GE_HeightFogFbm): origin / scale in octave 0, and in each later octave the
    // whole cell of the octave before times the lacunarity; the shader carries every fraction forward itself.
    // A cell stays exact in fp32 while it is below 2^24.
    Mathematics::Vector3F64 coordinate = origin / static_cast<double>(std::max(out.noiseScale, 0.01f));
    for (int32 octave = 0; octave < kHeightFogNoiseOctaves; ++octave)
    {
        const Mathematics::Vector3F64 cell(std::floor(coordinate.X), std::floor(coordinate.Y), std::floor(coordinate.Z));
        const Mathematics::Vector3F64 fraction = coordinate - cell;
        out.noiseOriginCell[octave][0] = static_cast<float>(cell.X);
        out.noiseOriginCell[octave][1] = static_cast<float>(cell.Y);
        out.noiseOriginCell[octave][2] = static_cast<float>(cell.Z);
        out.noiseOriginFraction[octave][0] = static_cast<float>(fraction.X);
        out.noiseOriginFraction[octave][1] = static_cast<float>(fraction.Y);
        out.noiseOriginFraction[octave][2] = static_cast<float>(fraction.Z);
        coordinate = cell * static_cast<double>(kHeightFogNoiseLacunarity);
    }
}

void SetHeightFogStartPlane(float64 height, const Mathematics::Vector3Int& sector, HeightFogParamsUBO& out)
{
    const Mathematics::WorldPosition origin = Mathematics::WorldPosition::FromSector(sector, Mathematics::Vector3{});
    out.startPlane.normal = Mathematics::Vector3{0.0f, 1.0f, 0.0f};
    out.startPlane.d = static_cast<float>(origin.Y - height);
}

void FillHeightFogSkyColor(const PostProcessSettings& settings, const Rendering::SkySettings* activeSky,
                           HeightFogParamsUBO& out)
{
    out.colorSource = static_cast<int32>(HeightFogColorSource::Fixed);
    if (settings.HeightFogColorMode != static_cast<int32>(::GameEngine::Components::HeightFogColorMode::SkyHorizon) ||
        !activeSky)
        return;

    const Rendering::SkySettings& sky = *activeSky;
    // sky_render.frag's single exposure multiply, applied to every backdrop kind.
    const float exposure = std::exp2(sky.exposureEV);
    out.skyHorizonScale = exposure;
    out.skyNightAmount = 0.0f;
    out.skyAzimuthOffset = 0.0f;

    switch (ClassifySkyBackdrop(sky))
    {
    case SkyBackdropKind::Hdri:
        out.colorSource = static_cast<int32>(HeightFogColorSource::SkyHdri);
        out.skyHorizonScale = exposure * sky.hdriIntensity;
        out.skyAzimuthOffset = sky.skyboxRotationRadians;
        return;
    case SkyBackdropKind::Gradient:
        // The gradient at view y == 0 is its horizon colour alone.
        out.colorSource = static_cast<int32>(HeightFogColorSource::SkyConstant);
        out.skyHorizonColorR = sky.gradientSkyHorizonColor.r;
        out.skyHorizonColorG = sky.gradientSkyHorizonColor.g;
        out.skyHorizonColorB = sky.gradientSkyHorizonColor.b;
        return;
    case SkyBackdropKind::Atmosphere:
        break;
    }

    const float nightAmount = Math::Clamp01(sky.nightSkyBlend);
    if (sky.belowHorizonMode == static_cast<uint32_t>(Rendering::SkyBelowHorizonMode::StylizedGround))
    {
        // sky_render.frag paints the stylized rim over the horizon, fully at viewZenithCos == 0.
        out.colorSource = static_cast<int32>(HeightFogColorSource::SkyConstant);
        out.skyHorizonColorR = std::lerp(sky.groundHorizonColor.r, sky.groundHorizonNightColor.r, nightAmount);
        out.skyHorizonColorG = std::lerp(sky.groundHorizonColor.g, sky.groundHorizonNightColor.g, nightAmount);
        out.skyHorizonColorB = std::lerp(sky.groundHorizonColor.b, sky.groundHorizonNightColor.b, nightAmount);
        return;
    }

    out.colorSource = static_cast<int32>(HeightFogColorSource::SkyViewLut);
    out.skyNightAmount = nightAmount;
    out.skyHorizonColorR = sky.nightSkyHorizonColor.r;
    out.skyHorizonColorG = sky.nightSkyHorizonColor.g;
    out.skyHorizonColorB = sky.nightSkyHorizonColor.b;
}

} // namespace GameEngine::Engine::Renderer
