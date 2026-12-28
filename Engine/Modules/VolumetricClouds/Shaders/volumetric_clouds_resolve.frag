#version 450

#include "Includes/compat_profile.glsl"

// Completes the quarter-rate cloud march to the whole view and blends it with this pass's previous output, found at
// the nearer of the pixel's surface and its mean cloud distance (volumetric_clouds_resolve.glsl). Packed layout in
// and out: R = light energy, G = transmittance, B = mean cloud distance, A = light energy of the sky.

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 oResolved;

layout(set = 0, binding = 0) uniform sampler2D uMarch;
layout(set = 0, binding = 1) uniform sampler2D uHistory;

layout(set = 0, binding = 2, std140) uniform ViewParamsBlock
{
#define GE_VP_MAT4(name) mat4 name;
#define GE_VP_VEC4(name) vec4 name;
#include "../../Rendering/Shaders/Includes/view_params_fields.glsl"
#undef GE_VP_VEC4
#undef GE_VP_MAT4
} ViewParams;

layout(set = 0, binding = 3, std140) uniform CloudResolveParamsBlock
{
    float radius;
    float altitude;
    float thickness;
    int numStepsLight;
    float stepSize;
    float rayOffsetStrength;
    float cloudScale;
    float densityMultiplier;
    float densityOffset;
    float shapeOffsetX;
    float shapeOffsetY;
    float shapeOffsetZ;
    float shapeWeightR;
    float shapeWeightG;
    float shapeWeightB;
    float shapeWeightA;
    float detailNoiseScale;
    float detailNoiseWeight;
    float detailWeightR;
    float detailWeightG;
    float detailWeightB;
    float detailOffsetX;
    float detailOffsetY;
    float detailOffsetZ;
    float lightAbsorptionThroughCloud;
    float lightAbsorptionTowardSun;
    float darknessThreshold;
    float phaseForward;
    float phaseBack;
    float phaseBase;
    float phaseFactor;
    float timeScale;
    float baseSpeed;
    float detailSpeed;
    float sunDirX;
    float sunDirY;
    float sunDirZ;
    float sunColorR;
    float sunColorG;
    float sunColorB;
    float sunIntensity;
    float historyWeight;
    float shapeOriginX;
    float shapeOriginY;
    float shapeOriginZ;
    float detailOriginX;
    float detailOriginY;
    float detailOriginZ;
    float multipleScattering;
    float skyLighting;
    float marchPhase;
} CloudParams;
layout(set = 0, binding = 4) uniform sampler2D uDepth;

#include "../../Rendering/Shaders/Includes/reverse_z.glsl"
#include "../../Rendering/Shaders/Includes/view_origin.glsl"
#include "volumetric_clouds_volume.glsl"

#define GE_CLOUD_DEPTH(pixel) texelFetch(uDepth, (pixel), 0).r
#define GE_CLOUD_MARCH(texel) texelFetch(uMarch, (texel), 0)
#include "volumetric_clouds_resolve.glsl"

layout(push_constant) uniform CloudsResolvePC
{
    float cloudsHistoryValid;
} pc;

// 5-tap optimized Catmull-Rom (taa_resolve_upscale.comp) — bilinear history
// resampling blurs a little every frame, which reads as smear under camera
// rotation. extent.xy = size, extent.zw = 1/size.
//
// The compatibility cook samples these mip-less render targets at explicit
// level 0: WGSL rejects implicit derivatives behind the early exits and in the
// neighbourhood loop. GE_TAP_LOD0 retains native sampling for other cooks.
vec4 SampleCatmullRom(sampler2D tex, vec2 uv, vec4 extent)
{
    vec2 texelSize = extent.zw;
    vec2 samplePos = uv * extent.xy;
    vec2 texPos1 = floor(samplePos - 0.5) + 0.5;
    vec2 f = samplePos - texPos1;
    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    vec2 w3 = f * f * (-0.5 + 0.5 * f);
    vec2 w12 = w1 + w2;
    vec2 offset12 = w2 / max(w12, vec2(1e-5));
    vec2 texPos0 = (texPos1 - 1.0) * texelSize;
    vec2 texPos3 = (texPos1 + 2.0) * texelSize;
    vec2 texPos12 = (texPos1 + offset12) * texelSize;
    vec4 result = GE_TAP_LOD0(tex, vec2(texPos12.x, texPos0.y)) * (w12.x * w0.y) +
                  GE_TAP_LOD0(tex, vec2(texPos0.x, texPos12.y)) * (w0.x * w12.y) +
                  GE_TAP_LOD0(tex, vec2(texPos12.x, texPos12.y)) * (w12.x * w12.y) +
                  GE_TAP_LOD0(tex, vec2(texPos3.x, texPos12.y)) * (w3.x * w12.y) +
                  GE_TAP_LOD0(tex, vec2(texPos12.x, texPos3.y)) * (w12.x * w3.y);
    float weightSum = (w12.x * w0.y) + (w0.x * w12.y) + (w12.x * w12.y) +
                      (w3.x * w12.y) + (w12.x * w3.y);
    return max(result / max(weightSum, 1e-5), vec4(0.0));
}

vec2 ViewportUvToNdc(vec2 uv)
{
    return vec2(uv.x * 2.0 - 1.0, (1.0 - uv.y) * 2.0 - 1.0);
}

// The distance from the eye to the pixel's surface, as the march measures it; kCloudSkyDistance for the sky.
float SurfaceDistance(vec2 ndc, float depth)
{
    if (IsBackgroundDepth(depth))
        return kCloudSkyDistance;
    vec4 pV = ViewParams.ge_invProj * vec4(ndc, depth, 1.0);
    return length(pV.xyz / max(pV.w, 1e-6));
}

void main()
{
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    GE_CloudsAround around = GE_GatherClouds(pixel, textureSize(uDepth, 0), textureSize(uMarch, 0),
                                             int(CloudParams.marchPhase));
    vec4 current = around.clouds;

    // This pixel's world-space ray.
    vec2 ndc = ViewportUvToNdc(vUV);
    vec4 pV = ViewParams.ge_invProj * vec4(ndc, 0.5, 1.0);
    pV.xyz /= max(pV.w, 1e-6);
    vec3 rayDir = normalize(mat3(ViewParams.ge_invViewRel) * normalize(pV.xyz));

    // A surface nearer than every march sample on its ray takes no history.
    float surfaceDistance = SurfaceDistance(ndc, around.depth);
    float firstSample = GE_CloudFirstSampleDistance(rayDir, pixel);
    if (!GE_CloudsInFrontOfSurface(around, surfaceDistance, firstSample))
    {
        oResolved = GE_CloudsBeforeTheMarch(around, surfaceDistance, firstSample);
        return;
    }

    if (pc.cloudsHistoryValid < 0.5)
    {
        oResolved = current;
        return;
    }

    // Reproject the point at the history distance through the previous frame's view-proj. The point is relative
    // to the render origin, so the reprojection is precise at any distance.
    vec3 repPoint = ViewParams.ge_cameraPosRel.xyz + rayDir * GE_CloudHistoryDistance(around, surfaceDistance);

    vec4 prevClip = ViewParams.ge_prevViewProjRel * vec4(repPoint, 1.0);
    if (prevClip.w <= 1e-4)
    {
        oResolved = current;
        return;
    }
    vec2 prevNdc = prevClip.xy / prevClip.w + ViewParams.ge_taaJitter.zw;
    vec2 prevUV = vec2(prevNdc.x * 0.5 + 0.5, 1.0 - (prevNdc.y * 0.5 + 0.5));

    // Guard band: the Catmull-Rom kernel reaches 2 texels out, and
    // edge-clamped taps smear border texels into streaks during rotation.
    vec2 guard = 2.0 * ViewParams.ge_screenSize.zw;
    if (any(lessThan(prevUV, guard)) || any(greaterThan(prevUV, vec2(1.0) - guard)))
    {
        oResolved = current;
        return;
    }

    vec4 history = SampleCatmullRom(uHistory, prevUV,
                                    vec4(ViewParams.ge_screenSize.xy,
                                         ViewParams.ge_screenSize.zw));
    if (!GE_CloudHistoryHoldsClouds(history.b, firstSample))
    {
        oResolved = current;
        return;
    }

    vec3 resolved = GE_ResolveClouds(around, history.rga, CloudParams.historyWeight);

    // Depth is not blended — the current march's mean distance is the truth
    // the NEXT frame should reproject with.
    oResolved = vec4(resolved.x, resolved.y, current.b, resolved.z);
}
