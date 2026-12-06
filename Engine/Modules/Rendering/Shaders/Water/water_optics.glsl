// Terms of the water shading that read no resource and need no stage, so a compute pass can call
// them too: the sea's spray, and the GPU probes of the tests. Water/water_shading.glsl includes it.

#ifndef GE_WATER_OPTICS_GLSL
#define GE_WATER_OPTICS_GLSL

#include "Includes/contact_line.glsl"

// The ambient light of the water: `fallbackAmbient` where the environment is faded out, the
// environment irradiance as the intensity rises to 1. `scaledIrradiance` carries the IBL intensity
// already (GE_SkyLightIrradiance folds it in).
vec3 WaterBlendIblAmbient(vec3 fallbackAmbient, vec3 scaledIrradiance, float iblIntensity)
{
    return mix(fallbackAmbient, scaledIrradiance, clamp(iblIntensity, 0.0, 1.0));
}

// The factor of the depth-fog alpha: from `clarityFloor` to 1 over the first `clarityDistance` m of
// view-ray path, so a shallow bed stays readable at any density; 1 past it and seen from below.
float WaterShallowFogScale(float waterDist, float underBelow, float clarityDistance, float clarityFloor)
{
    float shallowClarity = smoothstep(0.0, clarityDistance, waterDist);
    return mix(mix(clarityFloor, 1.0, shallowClarity), 1.0, underBelow);
}

// The reflection the surface emits per unit of reflection weight (rgb) and its weight (a): the planar
// radiance once, and the procedural sky where the capture does not cover it. `environment` is the
// share of the weight the environment term evaluates.
vec4 WaterEmittedReflection(vec3 planarRadiance, float planarWeight, vec3 proceduralSky, float environmentShare,
                            out float environment)
{
    float skyShare = max(1.0 - planarWeight, 0.0);
    environment = skyShare * environmentShare;
    float skyWeight = skyShare * (1.0 - environmentShare);
    return vec4(skyWeight * proceduralSky + planarRadiance, skyWeight + planarWeight);
}

// The intersection foam's line (x) and wash (y), 0..1, averaged over the pixel (Includes/contact_line.glsl).
// `gap` is the eye depth (m) from the water to the scene, `gapDerivatives` its dFdx and dFdy, `foamDepth` in m.
vec2 WaterIntersectionFoamProfile(float gap, vec2 gapDerivatives, float foamDepth)
{
    float depth = max(foamDepth, 0.01);
    return vec2(GE_ContactLine(gap, depth / 6.0, gapDerivatives), GE_ContactLine(gap, depth / 2.0, gapDerivatives));
}

#endif // GE_WATER_OPTICS_GLSL
