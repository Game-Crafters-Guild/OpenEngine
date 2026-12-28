#version 450

// Volumetric cloud raymarch (SebLague/Clouds port). Marches the camera ray
// through an axis-aligned container box, sampling baked shape/detail Worley
// noise, with a per-step light march toward the sun (Beer's law + two-lobe
// Henyey-Greenstein). A frame marches one pixel of each 2x2 block of the view
// (volumetric_clouds_half_rate.glsl). Outputs the packed march result
// (R=light energy, G=transmittance, B=mean cloud distance, A=light energy of
// the sky) that volumetric_clouds_resolve.frag completes and filters over time
// and volumetric_clouds_composite.frag folds over scene color.

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 oClouds;

layout(set = 0, binding = 0) uniform sampler2D uDepth;
layout(set = 0, binding = 1) uniform sampler3D uShapeNoise;
layout(set = 0, binding = 2) uniform sampler3D uDetailNoise;

layout(set = 0, binding = 3, std140) uniform ViewParamsBlock
{
    // The whole ViewParams block: the march reads the relative frame (the eye
    // and the render origin). Relative include path into the Rendering module.
#define GE_VP_MAT4(name) mat4 name;
#define GE_VP_VEC4(name) vec4 name;
#include "../../Rendering/Shaders/Includes/view_params_fields.glsl"
#undef GE_VP_VEC4
#undef GE_VP_MAT4
} ViewParams;
#include "../../Rendering/Shaders/Includes/reverse_z.glsl"
#include "../../Rendering/Shaders/Includes/view_origin.glsl"

layout(set = 0, binding = 4, std140) uniform CloudParamsBlock
{
#include "volumetric_clouds_params_fields.glsl"
} CloudParams;
#include "volumetric_clouds_half_rate.glsl"
#include "volumetric_clouds_sun_samples.glsl"
#include "volumetric_clouds_inscatter.glsl"
#include "volumetric_clouds_volume.glsl"

#if defined(GE_COMPAT_PROFILE)
// The compat cook samples raw volumes because rgba16f storage cannot be read-write.
layout(set = 0, binding = 5, std430) readonly buffer ShapeNoiseMinMaxBlock
{
    int minMax[8];
} ShapeNoiseMinMax;

layout(set = 0, binding = 6, std430) readonly buffer DetailNoiseMinMaxBlock
{
    int minMax[8];
} DetailNoiseMinMax;
#endif

layout(push_constant) uniform CloudsPC
{
    float shaderAnimationTime;
} pc;

#include "volumetric_clouds_density.glsl"

const int kMaxMarchSteps = 256;
// Of the layer's thickness: how far up the sky's occlusion is sampled, and the most cloud that counts as overhead.
const float kSkySampleShare = 0.12;
const float kSkyDepthShare = 0.3;
// The depth of cloud around a point that tells a rim from a body, in meters.
const float kRimMeters = 60.0;

// Optical depth of the cloud between the given point (relative to the render origin) and the sun. The samples take the
// mean of the detail: it evens out over the long stretches and changes little over the short ones near the point.
float SunDepth(vec3 position, vec3 dirToLight)
{
    float floorRel = CloudFloorRel();
    float thickness = max(CloudParams.thickness, 1.0);
    float way = RayCloudVolumeDst(position, dirToLight,
                                  ViewParams.ge_cameraPosRel.xz,
                                  max(CloudParams.radius, 1.0),
                                  floorRel,
                                  floorRel + thickness).y;

    int steps = max(CloudParams.numStepsLight, 1);
    float totalDensity = 0.0;
    for (int i = 0; i < steps; ++i)
    {
        vec2 stretch = GE_CloudSunSample(i, steps, way, thickness);
        totalDensity += max(0.0, SampleDensity(position + dirToLight * stretch.x, false)) * stretch.y;
    }

    return totalDensity * CloudParams.lightAbsorptionTowardSun;
}

// Optical depth of the cloud over the given point, from one sample a little way up: the layer above it is taken to be
// as dense as the mean of the two, and to end at the layer's top.
float SkyDepth(vec3 position, float density)
{
    float thickness = max(CloudParams.thickness, 1.0);
    float above = max(CloudFloorRel() + thickness - position.y, 0.0);
    float reach = min(above, thickness * kSkySampleShare);
    float overhead = max(0.0, SampleDensity(position + vec3(0.0, reach, 0.0), true));
    return 0.5 * (density + overhead) * min(above, thickness * kSkyDepthShare) * CloudParams.lightAbsorptionTowardSun;
}

vec2 ViewportUvToNdc(vec2 uv)
{
    return vec2(uv.x * 2.0 - 1.0, (1.0 - uv.y) * 2.0 - 1.0);
}

void main()
{

    // Reverse-Z: near -> 1.0, far/sky -> 0.0.
    ivec2 viewSize = textureSize(uDepth, 0);
    ivec2 pixel = GE_CloudMarchedPixel(ivec2(gl_FragCoord.xy), int(CloudParams.marchPhase), viewSize);
    float rawDepth = texelFetch(uDepth, pixel, 0).r;
    bool sky = IsBackgroundDepth(rawDepth);
    vec2 ndc = ViewportUvToNdc((vec2(pixel) + 0.5) / vec2(viewSize));
    vec4 pV = ViewParams.ge_invProj * vec4(ndc, sky ? 0.5 : rawDepth, 1.0);
    pV.xyz /= max(pV.w, 1e-6);
    float sceneDst = sky ? kCloudSkyDistance : length(pV.xyz);

    vec3 viewDirV = normalize(pV.xyz);
    vec3 rayDir = normalize(mat3(ViewParams.ge_invViewRel) * viewDirV);
    vec3 rayOrigin = ViewParams.ge_cameraPosRel.xyz;

    vec2 rayToVolume = CloudVolumeAlongViewRay(rayDir);
    float dstToVolume = rayToVolume.x;
    float dstInsideVolume = rayToVolume.y;
    vec3 entryPoint = rayOrigin + rayDir * dstToVolume;

    float randomOffset = CloudMarchStartOffset(pixel);

    vec3 dirToLight = normalize(vec3(CloudParams.sunDirX, CloudParams.sunDirY, CloudParams.sunDirZ));
    float cosAngle = dot(rayDir, dirToLight);
    CloudLightLook look = CloudLightLook(CloudParams.darknessThreshold, CloudParams.phaseForward, CloudParams.phaseBack,
                                         CloudParams.phaseBase, CloudParams.phaseFactor, CloudParams.multipleScattering);

    float dstTravelled = randomOffset;
    float dstLimit = min(sceneDst - dstToVolume, dstInsideVolume);
    // Widen the step rather than truncate when the container is deeper than
    // the iteration cap can cover at the authored step length.
    float stepSize = max(max(CloudParams.stepSize, 0.5), dstLimit / float(kMaxMarchSteps));

    float transmittance = 1.0;
    vec2 lightEnergy = vec2(0.0); // x = of the sun, y = of the sky
    // Transmittance-weighted mean cloud distance: the depth the temporal
    // reprojection uses. A fixed representative depth breaks down when the
    // camera orbits inside the volume — nearby wisps have far more parallax
    // than a box-fraction guess, which reads as streaking.
    float depthWeightSum = 0.0;
    float weightedDepth = 0.0;

    for (int i = 0; i < kMaxMarchSteps; ++i)
    {
        if (dstTravelled >= dstLimit)
            break;
        vec3 rayPos = entryPoint + rayDir * dstTravelled;
        float density = SampleDensity(rayPos, true);

        if (density > 0.0)
        {
            float skyDepth = CloudParams.skyLighting > 0.0 ? SkyDepth(rayPos, density) : 0.0;
            CloudLightPoint point =
                CloudLightPoint(SunDepth(rayPos, dirToLight), skyDepth, density * kRimMeters, cosAngle);
            float contribution = density * stepSize * transmittance;
            lightEnergy += contribution * GE_CloudInScatter(point, look);
            depthWeightSum += contribution;
            weightedDepth += contribution * (dstToVolume + dstTravelled);
            transmittance *= exp(-density * stepSize * CloudParams.lightAbsorptionThroughCloud);

            if (transmittance < 0.01)
                break;
        }
        dstTravelled += stepSize;
    }

    // Packed march output for the resolve pass (light energy is scalar until
    // the color multiply, which the composite applies):
    //   R = accumulated light energy of the sun, G = transmittance,
    //   B = transmittance-weighted mean cloud distance (the reprojection
    //       depth; GE_CloudDistanceWithoutClouds when the ray gathered no cloud),
    //   A = accumulated light energy of the sky, as a share of the sky's
    //       radiance: a thick cloud gathers 1 / lightAbsorptionThroughCloud,
    //       and it sends on no more light than the sky gives it.
    float meanCloudDist = depthWeightSum > 1e-5
                              ? weightedDepth / depthWeightSum
                              : GE_CloudDistanceWithoutClouds(rayToVolume, dstToVolume + randomOffset, sceneDst);
    oClouds = vec4(lightEnergy.x, transmittance, min(meanCloudDist, kCloudFarDistance),
                   lightEnergy.y * CloudParams.lightAbsorptionThroughCloud);
}
