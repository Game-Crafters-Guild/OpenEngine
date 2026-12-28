#ifndef GE_VOLUMETRIC_CLOUDS_VOLUME_GLSL
#define GE_VOLUMETRIC_CLOUDS_VOLUME_GLSL

// The cloud layer's volume, and where the march along a view ray starts in it. The includer declares first the blocks
// ViewParams (view_params_fields.glsl, with view_origin.glsl) and CloudParams.

#include "../../Rendering/Shaders/Includes/interleaved_gradient_noise.glsl"

// The distance in meters that the march and the resolve give to a ray that ends in the sky.
const float kCloudSkyDistance = 1e12;
// The first sample of a ray that misses the volume: past the sky.
const float kCloudNoSample = 1e30;
// The farthest mean cloud distance that the march stores: below the fp16 limit (65504) of the resolve's target.
const float kCloudFarDistance = 60000.0;

// Positions in these passes are relative to the view's render origin, the frame of ge_cameraPosRel. The floor of
// the layer in that frame; in sector (0,0,0) it is the authored altitude, bit for bit.
float CloudFloorRel()
{
    return CloudParams.altitude - GE_ViewOriginOf(ViewParams.ge_renderOrigin).y;
}

// The cloud volume is a vertical cylinder (a disc in XZ, a slab in Y) centered
// on the viewer, so the layer has no corners and no reachable edge. Returns
// (dstToVolume, dstInsideVolume); the second is zero when the ray misses.
vec2 RayCloudVolumeDst(vec3 rayOrigin, vec3 rayDir, vec2 centerXZ, float radius,
                       float yMin, float yMax)
{
    const float kFar = 1e9;

    // Horizontal slab in Y.
    float tSlabMin = 0.0;
    float tSlabMax = kFar;
    if (abs(rayDir.y) < 1e-6)
    {
        if (rayOrigin.y < yMin || rayOrigin.y > yMax)
            return vec2(0.0);
    }
    else
    {
        float t0 = (yMin - rayOrigin.y) / rayDir.y;
        float t1 = (yMax - rayOrigin.y) / rayDir.y;
        tSlabMin = min(t0, t1);
        tSlabMax = max(t0, t1);
    }

    // Infinite vertical cylinder of the given radius.
    float tCylMin = 0.0;
    float tCylMax = kFar;
    vec2 oc = rayOrigin.xz - centerXZ;
    float a = dot(rayDir.xz, rayDir.xz);
    float c = dot(oc, oc) - radius * radius;
    if (a < 1e-8)
    {
        if (c > 0.0)
            return vec2(0.0); // straight up/down outside the disc
    }
    else
    {
        float b = 2.0 * dot(oc, rayDir.xz);
        float disc = b * b - 4.0 * a * c;
        if (disc < 0.0)
            return vec2(0.0);
        float sq = sqrt(disc);
        tCylMin = (-b - sq) / (2.0 * a);
        tCylMax = (-b + sq) / (2.0 * a);
    }

    float tEnter = max(max(tSlabMin, tCylMin), 0.0);
    float tExit = min(tSlabMax, tCylMax);
    return vec2(tEnter, max(0.0, tExit - tEnter));
}

// The volume along a view ray from the eye: (dstToVolume, dstInsideVolume).
vec2 CloudVolumeAlongViewRay(vec3 rayDir)
{
    float floorRel = CloudFloorRel();
    return RayCloudVolumeDst(ViewParams.ge_cameraPosRel.xyz, rayDir, ViewParams.ge_cameraPosRel.xz,
                             max(CloudParams.radius, 1.0), floorRel, floorRel + max(CloudParams.thickness, 1.0));
}

// How far past the volume's entry the march takes its first sample on a pixel's ray. The offset is static per
// pixel: it breaks up step banding, and an offset that changed each frame would leave a stippled fringe at cloud
// edges that the history cannot remove.
float CloudMarchStartOffset(ivec2 pixel)
{
    return GE_InterleavedGradientNoise(vec2(pixel) + 0.5) * CloudParams.rayOffsetStrength;
}

/// The distance from the eye to the march's first sample on the ray of a pixel of the view, as the march of that
/// pixel would place it; kCloudNoSample when the ray misses the volume.
float GE_CloudFirstSampleDistance(vec3 rayDir, ivec2 pixel)
{
    vec2 volume = CloudVolumeAlongViewRay(rayDir);
    return volume.y > 0.0 ? volume.x + CloudMarchStartOffset(pixel) : kCloudNoSample;
}

/// The mean cloud distance that the march stores for a ray that gathers no cloud; `volume` is the ray's
/// (dstToVolume, dstInsideVolume). A surface at or before `firstSample` gets that sample's distance, so that the
/// resolve keeps no history for it (GE_CloudsInFrontOfSurface). A ray that misses the volume reprojects as far field.
float GE_CloudDistanceWithoutClouds(vec2 volume, float firstSample, float sceneDistance)
{
    if (volume.y <= 0.0)
        return kCloudFarDistance;
    if (sceneDistance <= firstSample)
        return firstSample;
    float dstLimit = min(sceneDistance - volume.x, volume.y);
    return volume.x + min(0.25 * volume.y, 0.5 * max(dstLimit, 0.0));
}

#endif // GE_VOLUMETRIC_CLOUDS_VOLUME_GLSL
