// Terms of the water shading that read no resource and need no stage, so a compute pass can call
// them too: the sea's spray, and the GPU probes of the tests. Water/water_shading.glsl includes it.

#ifndef GE_WATER_OPTICS_GLSL
#define GE_WATER_OPTICS_GLSL

#include "Includes/contact_line.glsl"

const vec3 kWaterLuminanceWeights = vec3(0.2126, 0.7152, 0.0722); // Rec. 709
const float kWaterInvPi = 0.31830988618;

// The ambient light of the water: `fallbackAmbient` where no environment source has content
// (`environmentShare` 0), the environment irradiance where one has (1). `scaledIrradiance` carries the
// IBL intensity (GE_SkyLightIrradiance folds it in), so the share must not carry it again.
vec3 WaterBlendIblAmbient(vec3 fallbackAmbient, vec3 scaledIrradiance, float environmentShare)
{
    return mix(fallbackAmbient, scaledIrradiance, environmentShare);
}

// The factor of the depth-fog alpha: from `clarityFloor` to 1 over the first `clarityDistance` m of
// view-ray path, so a shallow bed stays readable at any density; 1 past it and seen from below.
float WaterShallowFogScale(float waterDist, float underBelow, float clarityDistance, float clarityFloor)
{
    float shallowClarity = smoothstep(0.0, clarityDistance, waterDist);
    return mix(mix(clarityFloor, 1.0, shallowClarity), 1.0, underBelow);
}

// The glow of the underside seen from below, as radiance: the sky's light `skyAmbient` through the shallow tint, from
// 0.35 of it to all of it toward the refracted sun (`window`, 0..1), and the sun's hue there at half the sky's light.
vec3 WaterUndersideGlow(vec3 shallowTint, vec3 sunTint, float window, vec3 skyAmbient)
{
    float skyLight = dot(skyAmbient, kWaterLuminanceWeights);
    return shallowTint * (0.35 + 0.65 * window) * skyAmbient + sunTint * (window * 0.5 * skyLight);
}

// The light that the crests let through, as radiance, in the subsurface color and half in the sun's hue: `base` of
// the luminance of the sky's light `skyAmbient`, and toward the sun (`sunLobe`, 0..1) `sunGain` of the sun's direct
// light `sunLight` that the shadows let through (`shadow`, 0..1), as the radiance of a white diffuse surface.
vec3 WaterCrestSubsurface(vec3 subsurfaceColor, vec3 sunTint, float base, float sunGain, float sunLobe, vec3 skyAmbient,
                          vec3 sunLight, float shadow)
{
    float skyLight = dot(skyAmbient, kWaterLuminanceWeights);
    float directLight = dot(sunLight, kWaterLuminanceWeights) * kWaterInvPi * shadow;
    return (base * skyLight + sunGain * sunLobe * directLight) * subsurfaceColor * mix(vec3(1.0), sunTint, 0.5);
}

// The reflection the surface emits per unit of reflection weight (rgb) and its weight (a): the planar radiance, and
// where the capture does not cover, the sky at `skyVisibility` (WaterSecondBounceFresnel) and `seaRadiance` for the
// rest. `environment` is the share of the weight that the environment term evaluates.
vec4 WaterEmittedReflection(vec3 planarRadiance, float planarWeight, vec3 proceduralSky, float environmentShare,
                            float skyVisibility, vec3 seaRadiance, out float environment)
{
    float skyShare = max(1.0 - planarWeight, 0.0);
    environment = skyShare * environmentShare * skyVisibility;
    float skyWeight = skyShare * (1.0 - environmentShare) * skyVisibility;
    float seaWeight = skyShare * (1.0 - skyVisibility);
    return vec4(skyWeight * proceduralSky + seaWeight * seaRadiance + planarRadiance,
                skyWeight + seaWeight + planarWeight);
}

// The share of light the air/water boundary reflects at an incidence cosine `cosTheta`: Schlick with the water's
// authored Fresnel power in place of 5.
float WaterFresnel(float cosTheta, float f0, float fresnelPower)
{
    return f0 + (1.0 - f0) * pow(1.0 - clamp(cosTheta, 0.0, 1.0), fresnelPower);
}

// A reflected ray that goes under the rest level (reflectedUp < 0) meets the sea again: the sea reflects the
// share this returns of it up into the sky (WaterFresnel at the rest level), and the rest enters the water. 1 at and
// above the level.
float WaterSecondBounceFresnel(float reflectedUp, float f0, float fresnelPower)
{
    if (reflectedUp >= 0.0)
        return 1.0;
    return WaterFresnel(-reflectedUp, f0, fresnelPower);
}

// The intersection foam's line (x) and wash (y), 0..1, averaged over the pixel (Includes/contact_line.glsl).
// `gap` is the eye depth (m) from the water to the scene, `gapDerivatives` its dFdx and dFdy, `foamDepth` in m.
vec2 WaterIntersectionFoamProfile(float gap, vec2 gapDerivatives, float foamDepth)
{
    float depth = max(foamDepth, 0.01);
    return vec2(GE_ContactLine(gap, depth / 6.0, gapDerivatives), GE_ContactLine(gap, depth / 2.0, gapDerivatives));
}

#endif // GE_WATER_OPTICS_GLSL
