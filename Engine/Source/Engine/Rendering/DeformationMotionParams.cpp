#include "Engine/Rendering/DeformationMotionParams.h"

#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/ViewTemporalHistory.h"

#include <cstring>

namespace GameEngine::Engine::Renderer
{

bool BuildDeformationMotionParams(const DeformationMotionEndpoint& endpoint,
                                  const DeformationMotionRaster& raster,
                                  DeformationMotionParamsGPU& out)
{
    if (endpoint.Previous == nullptr || endpoint.Current == nullptr || !endpoint.PreviousValid)
        return false;
    // A re-anchored origin (the history's first frame, the precision ceiling)
    // leaves the two endpoints measured from different zeros. Their difference
    // is then not this frame's delta, so the pair is treated as absent history
    // for exactly the one frame the re-anchor costs.
    if (endpoint.Previous->DeformationOrigin != endpoint.Current->DeformationOrigin)
        return false;
    if (raster.Viewport.Width <= 0.0f || raster.Viewport.Height <= 0.0f)
        return false;

    // The current endpoint is rasterized in the relative frame, and the
    // full-world view-projection holds the fp32 rounding of a far eye: both
    // endpoints share the relative frame, or a static surface far out moves.
    const Rendering::CameraData& previousCamera = endpoint.Previous->Camera;
    const Mathematics::Matrix4x4 previousViewProj = PostmultiplyTranslationBySectorDelta(
        previousCamera.viewProjRel, CameraRenderOriginSector(previousCamera), raster.RenderOriginSector);
    std::memcpy(out.PrevViewProj, previousViewProj.Data(), sizeof(out.PrevViewProj));
    out.PrevTimeParams[0] = endpoint.Previous->DeformationTimeSeconds;
    out.PrevTimeParams[1] = endpoint.Previous->DeformationScrollSeconds;
    out.PrevTimeParams[2] = 0.0f;
    out.PrevTimeParams[3] = 0.0f;
    out.ViewportRect[0] = raster.Viewport.X;
    out.ViewportRect[1] = raster.Viewport.Y;
    out.ViewportRect[2] = raster.Viewport.Width;
    out.ViewportRect[3] = raster.Viewport.Height;
    // NDC-to-viewport-UV is a halving, and the y axis flips: ApplyNdcJitter
    // adds the offset in Y-up NDC while GE_YUpNdcToViewportUV flips y. The
    // fragment subtracts this from the UV it reads off gl_FragCoord, which
    // recovers the unjittered projection at the pixel centre.
    out.JitterUv[0] = 0.5f * raster.NdcJitterX;
    out.JitterUv[1] = -0.5f * raster.NdcJitterY;
    out.JitterUv[2] = 0.0f;
    out.JitterUv[3] = 0.0f;
    // The previous eye in the current render origin's frame: one subtraction in double, rounded once.
    const Mathematics::Vector3 previousEye =
        CameraEye(previousCamera) - Mathematics::WorldPosition::FromSector(raster.RenderOriginSector, {});
    out.PrevEyeRel[0] = previousEye.x;
    out.PrevEyeRel[1] = previousEye.y;
    out.PrevEyeRel[2] = previousEye.z;
    out.PrevEyeRel[3] = 0.0f;
    return true;
}

} // namespace GameEngine::Engine::Renderer
