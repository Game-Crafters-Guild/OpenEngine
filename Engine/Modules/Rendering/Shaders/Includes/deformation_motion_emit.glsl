// The vertex stage's emit of the previous deformation endpoint (GE_MOTION_VECTORS).
// The includer declares the CameraUBO instance `Cam` and the outputs
// vMotionPrevClipXY, vMotionPrevClipZ and vMotionPrevClipW first.

#ifndef GE_DEFORMATION_MOTION_EMIT_GLSL
#define GE_DEFORMATION_MOTION_EMIT_GLSL

#include "camera_relative.glsl"
#include "deformation_motion.glsl"

// Projects the previous endpoint: a sector-local position with the previous instance
// transform applied, in the instance's sector. It goes relative to this frame's render
// origin, the frame of uMotionPrevViewProj. gl_Position is set by the caller.
void ge_EmitPreviousDeformationEndpoint(vec3 prevSectorLocalWorldPos, ivec3 sector,
                                       uint instanceIndex)
{
    // An instance whose history broke this frame exports w = 0, the payload's
    // "no previous" sentinel, so its pixels reproject from depth. A zero delta
    // would claim that the surface did not move.
    if (!ge_DeformationHistoryContinuous(instanceIndex))
    {
        vMotionPrevClipXY = vec2(0.0);
        vMotionPrevClipZ = 0.0;
        vMotionPrevClipW = 0.0;
        return;
    }
    vec4 prevClip = MotionParams.uMotionPrevViewProj *
                    vec4(ge_SectorRelativePoint(prevSectorLocalWorldPos, sector, Cam.uRenderOriginSector.xyz), 1.0);
    vMotionPrevClipXY = prevClip.xy;
    vMotionPrevClipZ = prevClip.z;
    vMotionPrevClipW = prevClip.w;
}

#endif // GE_DEFORMATION_MOTION_EMIT_GLSL
