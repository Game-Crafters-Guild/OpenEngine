#ifndef GE_VOLUMETRIC_CLOUDS_DENSITY_GLSL
#define GE_VOLUMETRIC_CLOUDS_DENSITY_GLSL

// The density of the volumetric clouds at a point, for the view's march and for the shadow that they cast.
// The includer declares first: the blocks ViewParams (with view_origin.glsl) and CloudParams, the volumes uShapeNoise
// and uDetailNoise, pc.shaderAnimationTime, and with GE_COMPAT_PROFILE the blocks ShapeNoiseMinMax and DetailNoiseMinMax.

#include "volumetric_clouds_detail_noise.glsl"
// CloudFloorRel: the floor of the layer.
#include "volumetric_clouds_volume.glsl"

#if defined(GE_COMPAT_PROFILE)
// Fixed-point scale the bake kernels use for their atomic min/max.
const int kMinMaxAccuracy = 1 << 22;

float RescaleNoise(float value, int packedMax, int packedMin)
{
    float maxVal = float(packedMax) / float(kMinMaxAccuracy);
    float minVal = 1.0 - float(packedMin) / float(kMinMaxAccuracy);
    float range = maxVal - minVal;
    return range > 1e-5 ? (value - minVal) / range : value;
}
#endif

// Seconds to the clouds' animation clock, which the speeds of the wind are tuned to.
const float kCloudClockScale = 1.0 / 20.0;
// Animation-clock units -> world units for the wind drift. With timeScale and
// baseSpeed at 1 this is 50 world units/second.
const float kWorldWind = 1000.0;

float Remap(float v, float minOld, float maxOld, float minNew, float maxNew)
{
    return minNew + (v - minOld) * (maxNew - minNew) / (maxOld - minOld);
}

// rayPos is relative to the render origin. Without the detail, the volume uDetailNoise is not read and the clouds erode
// by its mean.
float SampleDensity(vec3 rayPos, bool detailed)
{
    // Mirror of kVolumetricCloudsNoiseFrequency (VolumetricCloudsParamsUBO.h): noise tiles per meter at CloudScale 1.
    const float kBaseScale = 1.0 / 1000.0;
    const float kOffsetSpeed = 1.0 / 100.0;

    float thickness = max(CloudParams.thickness, 1.0);
    float radius = max(CloudParams.radius, 1.0);
    vec2 centerXZ = ViewParams.ge_cameraPosRel.xz;

    float time = pc.shaderAnimationTime * kCloudClockScale * CloudParams.timeScale;
    // Anchored to the world: the relative position plus the noise coordinates of the render origin. The disc
    // follows the viewer, the cloud shapes do not, so flying through the layer moves you past clouds instead of
    // dragging them along.
    vec3 shapeOffset = vec3(CloudParams.shapeOffsetX, CloudParams.shapeOffsetY, CloudParams.shapeOffsetZ);
    vec3 shapeOrigin = vec3(CloudParams.shapeOriginX, CloudParams.shapeOriginY, CloudParams.shapeOriginZ);
    // Wind is a WORLD-space drift (kWorldWind converts the animation clock to
    // world units) folded into the sample position at the same scale as the
    // position itself, so changing CloudScale resizes the clouds without also
    // changing how fast they travel.
    vec3 windShape = vec3(time, time * 0.1, time * 0.2) * CloudParams.baseSpeed * kWorldWind;
    vec3 shapeSamplePos = (rayPos + windShape) * kBaseScale * CloudParams.cloudScale +
                          shapeOffset * kOffsetSpeed + shapeOrigin;

    // Radial falloff toward the rim of the disc, over its outer fifth, which
    // keeps the volume's boundary from reading as a wall.
    float distXZ = length(rayPos.xz - centerXZ);
    float edgeWeight = clamp((radius - distXZ) / max(radius * 0.2, 1.0), 0.0, 1.0);

    float gMin = 0.2;
    float gMax = 0.7;
    float heightPercent = (rayPos.y - CloudFloorRel()) / thickness;
    float heightGradient = clamp(Remap(heightPercent, 0.0, gMin, 0.0, 1.0), 0.0, 1.0) *
                           clamp(Remap(heightPercent, 1.0, gMax, 0.0, 1.0), 0.0, 1.0);
    heightGradient *= edgeWeight;

    vec4 shapeNoise = textureLod(uShapeNoise, shapeSamplePos, 0.0);
#if defined(GE_COMPAT_PROFILE)
    for (int channel = 0; channel < 4; ++channel)
    {
        shapeNoise[channel] = RescaleNoise(shapeNoise[channel],
                                           ShapeNoiseMinMax.minMax[channel * 2 + 0],
                                           ShapeNoiseMinMax.minMax[channel * 2 + 1]);
    }
#endif
    vec4 shapeWeights = vec4(CloudParams.shapeWeightR, CloudParams.shapeWeightG, CloudParams.shapeWeightB, CloudParams.shapeWeightA);
    vec4 normalizedShapeWeights = shapeWeights / max(dot(shapeWeights, vec4(1.0)), 1e-4);
    float shapeFBM = dot(shapeNoise, normalizedShapeWeights) * heightGradient;
    float baseShapeDensity = shapeFBM + CloudParams.densityOffset * 0.1;

    // Detail erosion only where the base shape has substance.
    if (baseShapeDensity > 0.0)
    {
        vec3 detailNoise = vec3(kDetailNoiseMean);
        if (detailed)
        {
            vec3 detailOffset = vec3(CloudParams.detailOffsetX, CloudParams.detailOffsetY, CloudParams.detailOffsetZ);
            vec3 windDetail = vec3(time * 0.4, -time, time * 0.1) * CloudParams.detailSpeed * kWorldWind;
            vec3 detailOrigin = vec3(CloudParams.detailOriginX, CloudParams.detailOriginY, CloudParams.detailOriginZ);
            vec3 detailSamplePos = (rayPos + windDetail) * kBaseScale * CloudParams.cloudScale *
                                       CloudParams.detailNoiseScale +
                                   detailOffset * kOffsetSpeed + detailOrigin;
            detailNoise = textureLod(uDetailNoise, detailSamplePos, 0.0).rgb;
#if defined(GE_COMPAT_PROFILE)
            for (int channel = 0; channel < 3; ++channel)
            {
                detailNoise[channel] = RescaleNoise(detailNoise[channel],
                                                    DetailNoiseMinMax.minMax[channel * 2 + 0],
                                                    DetailNoiseMinMax.minMax[channel * 2 + 1]);
            }
#endif
        }
        vec3 detailWeights = vec3(CloudParams.detailWeightR, CloudParams.detailWeightG, CloudParams.detailWeightB);
        vec3 normalizedDetailWeights = detailWeights / max(dot(detailWeights, vec3(1.0)), 1e-4);
        float detailFBM = dot(detailNoise, normalizedDetailWeights);

        // Edges erode more than the interior.
        float oneMinusShape = 1.0 - shapeFBM;
        float detailErodeWeight = oneMinusShape * oneMinusShape * oneMinusShape;
        float cloudDensity = baseShapeDensity - (1.0 - detailFBM) * detailErodeWeight * CloudParams.detailNoiseWeight;

        return cloudDensity * CloudParams.densityMultiplier * 0.1;
    }
    return 0.0;
}

#endif // GE_VOLUMETRIC_CLOUDS_DENSITY_GLSL
