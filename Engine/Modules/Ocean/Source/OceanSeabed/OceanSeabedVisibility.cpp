#include "OceanSeabedVisibilityInternal.h"

#include "Mathematics/Interpolation.h"
#include "Ocean/OceanRenderFeature.h"
#include "Rendering/Camera/CameraTypes.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace GameEngine::Ocean
{

namespace
{
// WaterDepthFogAutoRange: the least density that its range divides by, and the range it gives per unit of density.
constexpr float32 kAutoRangeMinDensity = 1.0e-3f;
constexpr float32 kAutoRangePerDensityM = 8.0f;
// The longest water path the search tries (m): past it the fog counts as never getting there.
constexpr float32 kLongestPathM = 1.0e6f;
constexpr uint32 kPathBisections = 40u;

// The least depth fog density over the three channels: the clearest water.
float32 LeastDepthFogDensity(const OceanParamsGPU& params)
{
    return std::min({params.DepthFogDensity[0], params.DepthFogDensity[1], params.DepthFogDensity[2]});
}

// WaterDepthFogShapedDistance in Water/water_shading.glsl: the fog distance that `waterDist` m of path gives.
float32 ShapedDepthFogDistance(const OceanParamsGPU& params, float32 waterDist)
{
    const float32 startDist = std::max(params.DepthFogStartDistance, 0.0f);
    const float32 clearDist = std::max(waterDist - startDist, 0.0f);
    const float32 power = std::max(params.DepthFogFalloffPower, 0.01f);
    if (params.DepthFogFalloffMode < 0.5f)
        return std::pow(clearDist, power);
    const float32 maxDensity = std::max({params.DepthFogDensity[0], params.DepthFogDensity[1],
                                         params.DepthFogDensity[2], kAutoRangeMinDensity});
    const float32 endDist = params.DepthFogEndDistance > startDist ? params.DepthFogEndDistance
                                                                   : startDist + kAutoRangePerDensityM / maxDensity;
    const float32 range = std::max(endDist - startDist, 1.0e-3f);
    float32 t = Math::Clamp01(clearDist / range);
    if (params.DepthFogFalloffMode > 1.5f)
        t = Math::SmoothStep(0.0f, 1.0f, t);
    return std::pow(t, power) * range;
}

// The largest share of the seabed's color, over the three channels, that the surface lets through along
// `waterDist` m of path seen from above: 1 - WaterDepthFogAlpha x WaterShallowFogScale.
float32 SeabedShownFraction(const OceanParamsGPU& params, float32 waterDist)
{
    const float32 minDensity = std::max(LeastDepthFogDensity(params), 0.0f);
    const float32 alpha = 1.0f - std::exp(-minDensity * ShapedDepthFogDistance(params, waterDist));
    const float32 clarity =
        params.ShallowClarityDistance > 0.0f ? Math::SmoothStep(0.0f, params.ShallowClarityDistance, waterDist) : 1.0f;
    return 1.0f - alpha * Math::Lerp(params.ShallowClarityFloor, 1.0f, clarity);
}

// The ray turn of the surface's refraction read (WaterShade in Water/water_shading.glsl): the read moves up to
// RefractionStrength x kRefractionUvPerStrength in each screen UV axis.
constexpr float32 kRefractionUvPerStrength = 0.05f;

// The most that the refraction read of the perspective `camera` turns a fragment's ray, as drop (m) a meter of eye
// depth. A UV is two NDC units, and an NDC unit turns the ray by 1 / proj[0][0] of the right axis (1 / proj[1][1] of
// the up axis) a meter of eye depth; view[1][0] and view[1][1] are the world Y of those axes.
float32 RefractionReachOfCamera(float32 refractionStrength, const Rendering::CameraData& camera)
{
    const float32 uvReach = std::max(refractionStrength, 0.0f) * kRefractionUvPerStrength;
    return 2.0f * uvReach *
           (std::abs(camera.view[1][0] / camera.proj[0][0]) + std::abs(camera.view[1][1] / camera.proj[1][1]));
}
} // namespace

float32 OceanSeabedVisibleDepthM(const OceanParamsGPU& params)
{
    constexpr float32 kMinDepthFogDensity = 1e-3f; // guards the division; the max clamp bounds the result
    const float32 minDensity = std::max(LeastDepthFogDensity(params), kMinDepthFogDensity);
    const float32 byDensity = -std::log(kOceanSeabedFaintTransmittance) / minDensity;
    const float32 byRange = std::max(params.DepthFogEndDistance, 0.0f);
    const float32 byWindow = params.ShallowClarityFloor < 1.0f ? params.ShallowClarityDistance : 0.0f;
    return std::clamp(std::max({byDensity, byRange, byWindow}), 0.0f, kOceanSeabedVisibleDepthMaxM);
}

float32 OceanSeabedHiddenTransmittance(const OceanParamsGPU& params)
{
    // OceanCaustics in Ocean/ocean_common.glsl: 1 + (a x b - CausticsAverage) x CausticsStrength, a x b in [0, 1].
    const float32 brightestCaustics =
        std::max({1.0f, 1.0f + (1.0f - params.CausticsAverage) * params.CausticsStrength,
                  1.0f - params.CausticsAverage * params.CausticsStrength});
    return 1.0f / (kOceanSteepestDisplayCodesPerLuminance * kOceanSeabedExposedLuminanceBound * brightestCaustics);
}

float32 OceanSeabedHiddenPathM(const OceanParamsGPU& params, float32 transmittance)
{
    // The shown fraction only falls along the path: double a bound until it gets there, then bisect.
    float32 hidden = 1.0f;
    while (!(SeabedShownFraction(params, hidden) <= transmittance))
    {
        if (hidden >= kLongestPathM)
            return std::numeric_limits<float32>::infinity();
        hidden *= 2.0f;
    }
    float32 shown = 0.0f;
    for (uint32 i = 0; i < kPathBisections; ++i)
    {
        const float32 mid = 0.5f * (shown + hidden);
        if (SeabedShownFraction(params, mid) <= transmittance)
            hidden = mid;
        else
            shown = mid;
    }
    return hidden;
}

float32 OceanSeabedHeldWaveBound(OceanRecentMaximum& hold, float32 waveBoundM,
                                 OceanRecentMaximum::Clock::time_point now)
{
    hold.Add(std::ceil(std::max(waveBoundM, 0.0f)), now);
    float32 held = 0.0f;
    hold.Get(now, held);
    return held;
}

OceanSeabedCover OceanSeabedCoverOfCamera(const OceanParamsGPU& params, float32 waveBoundM, float32 eyeCrestM,
                                          float32 nearM, const Rendering::CameraData& camera)
{
    const float32 bound = std::ceil(std::max(waveBoundM, 0.0f));
    const Mathematics::Matrix4x4& proj = camera.proj;
    // A perspective projection divides by the eye depth: w = proj[2][3] z with proj[3][3] = 0. cameraPos.w == 1 is
    // the editor 2D-ortho marker (CameraTypes.h).
    const bool perspective =
        proj[3][3] == 0.0f && proj[2][3] != 0.0f && proj[0][0] != 0.0f && proj[1][1] != 0.0f;
    if (!perspective || camera.cameraPos.w == 1.0f)
        return {};
    // The near plane's lowest corner: the forward axis less the right and up axes at the plane's edges, in world Y a
    // meter of near distance (view[1][2], view[1][0] and view[1][1] are the world Y of those axes).
    const float32 nearCornerY = camera.view[1][2] - std::abs(camera.view[1][0] / proj[0][0]) -
                                std::abs(camera.view[1][1] / proj[1][1]);
    const float32 lowestRayStartY = camera.cameraPos.y + std::max(nearM, 0.0f) * std::min(nearCornerY, 0.0f);
    if (!(lowestRayStartY >= params.SeaLevel + std::max(eyeCrestM, 0.0f) + OceanRenderFeature::kSurfaceCullClearance))
        return {};
    OceanSeabedCover cover{params.SeaLevel - bound};
    if (const float32 faint = OceanSeabedHiddenPathM(params, kOceanSeabedFaintTransmittance); std::isfinite(faint))
        cover.FaintPathM = faint;
    if (const float32 hidden = OceanSeabedHiddenPathM(params, OceanSeabedHiddenTransmittance(params));
        std::isfinite(hidden))
        cover.HiddenPathM = hidden;
    cover.RefractionReach = RefractionReachOfCamera(params.RefractionStrength, camera);
    cover.SteepestRayDrop = std::max(-nearCornerY, 0.0f);
    return cover;
}

} // namespace GameEngine::Ocean
