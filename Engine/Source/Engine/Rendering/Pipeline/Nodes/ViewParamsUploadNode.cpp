#include "Engine/Rendering/Pipeline/Nodes/ViewParamsUploadNode.h"

#include "Engine/Rendering/AntiAliasing.h"
#include "Engine/Rendering/CameraUtils.h"
#include "Engine/Rendering/Pipeline/Nodes/WorldRenderNode.h"
#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"

#include "Core/Time.h"
#include "Logger/Logger.h"
#include "Rendering/Common/Math.h"
#include "Rendering/Core/ViewParamsLayout.h"
#include "Rendering/Passes/TonemapPass.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <nlohmann/json.hpp>

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{
using namespace ::GameEngine::Rendering;

namespace
{
// ge_mipBiasParams[2]: the farthest a sample lies from the pixel's centre along x or y, pixels, in the
// standard sample positions; 0 for a single-sampled depth. Read by Includes/parallax_depth.glsl.
constexpr float SampleReach(uint32_t sampleCount)
{
    return sampleCount <= 1u ? 0.0f : sampleCount == 2u ? 0.25f : sampleCount == 4u ? 0.375f : 0.5f;
}
} // namespace

float ViewParamsUploadNode::ComputeTaauMipBias(uint32_t renderWidth, uint32_t outputWidth)
{
    if (renderWidth == 0 || outputWidth == 0 || renderWidth >= outputWidth)
        return 0.0f;
    const float bias =
        std::log2(static_cast<float>(renderWidth) / static_cast<float>(outputWidth));
    // Two mip levels is the floor, and the pre-pass reaches it: at kMinRenderScale (0.25) the internal
    // extent is an even-snapped floor of output * scale, so the ratio can fall below 0.25. Dynamic
    // resolution clamps its MinScale to 0.5 or more and does not reach the floor.
    return std::max(bias, -2.0f);
}

bool ViewParamsUploadNode::Initialize(std::string nodeId, std::string nodeJson, std::string* outError)
{
    m_Id = std::move(nodeId);
    m_Json = std::move(nodeJson);

    try
    {
        auto j = nlohmann::json::parse(m_Json);
        if (j.is_object())
        {
            if (j.contains("buffer") && j["buffer"].is_string())
            {
                m_BufferRef = j["buffer"].get<std::string>();
            }
        }
    }
    catch (const std::exception& e)
    {
        if (outError)
            *outError = std::string("JSON parse failed: ") + e.what();
        return false;
    }

    return true;
}

void ViewParamsUploadNode::DeclareForView(ViewDeclare& d)
{
    // Dissolved into the upload ring: payload computed and written at
    // declaration — no pass, no graph declaration (host-coherent). Sized
    // from the STRUCT (sizeof(ViewParamsUBO), asserted in ViewParamsLayout.h); the
    // blueprint's size entry is not consulted on this Upload path.
    const PostProcessSettings& post = d.Services.GetEffectivePostProcessSettings(d.View.id, d.View.worldId);
    ViewParamsUBO ubo{};
    if (!Build(d.Frame, d.Services, d.View.id, d.RenderWidth, d.RenderHeight, d.OutputWidth, post, ubo))
        return;
    ubo.ge_skyLight[0] = DecideViewSkyLightShare(d.Services, d.View.id);
    if (d.ViewDepth.IsValid())
        ubo.ge_mipBiasParams[2] = SampleReach(d.Frame.Graph().ResourceDesc(d.ViewDepth.Id).SampleCount);
    auto alloc = d.Frame.AllocUpload<ViewParamsUBO>();
    if (!alloc.Valid())
        return;
    *alloc.Ptr = ubo;
    const PipelineBufferBindingRG binding{alloc.Buffer, alloc.Offset, sizeof(ViewParamsUBO), /*Graph*/ {}};
    d.PublishBuffer(m_BufferRef, binding);
    // A shadow view takes phase 0: no temporal resolver integrates it, and a kept cascade must hold the texels that a
    // redraw writes. Only a phase other than 0 costs a second upload.
    if (ubo.ge_mipBiasParams[1] == 0.0f)
    {
        d.PublishBuffer(Names::Res::ShadowViewParams, binding);
        return;
    }
    auto shadowAlloc = d.Frame.AllocUpload<ViewParamsUBO>();
    if (!shadowAlloc.Valid())
    {
        // The device could not give upload memory for the shadow views' copy of ViewParams: the ring could not create
        // or map a new block. The shadow views read the camera's block, with its phase, in this frame.
        if (!m_WarnedShadowUploadFailed)
        {
            m_WarnedShadowUploadFailed = true;
            Logger::Log::Warning("ViewParamsUpload '{}': the device could not give upload memory for the shadow "
                                 "views' copy of ViewParams (it is out of host-visible memory), so the shadow views "
                                 "read the camera's jitter phase in this frame.",
                                 m_Id);
        }
        d.PublishBuffer(Names::Res::ShadowViewParams, binding);
        return;
    }
    *shadowAlloc.Ptr = ubo;
    shadowAlloc.Ptr->ge_mipBiasParams[1] = 0.0f;
    d.PublishBuffer(Names::Res::ShadowViewParams,
                    {shadowAlloc.Buffer, shadowAlloc.Offset, sizeof(ViewParamsUBO), /*Graph*/ {}});
}

bool ViewParamsUploadNode::Build(RenderGraph::RGFrame& frame, RenderServices& services, ViewId viewId,
                                 uint32_t renderWidth, uint32_t renderHeight, uint32_t outputWidth,
                                 const PostProcessSettings& post, ViewParamsUBO& out)
{
    const auto* viewDesc = services.Views().FindViewDesc(viewId);
    if (!viewDesc || viewDesc->cameraId == 0)
        return false;
    const auto* storedCamera = services.Views().FindCameraData(viewDesc->cameraId);
    if (!storedCamera)
        return false;

    // Raster domain: ViewParams describes the raster that produced the depth
    // its consumers (GTAO, fog apply, clouds, DoF) reconstruct against, so a
    // TAA view uploads the jittered proj/viewProj here (no-op when TAA is
    // off). The registry's stored CameraData stays unjittered (logic domain).
    const auto* tempAA = services.Views().FindViewAntiAliasing(viewId);
    Rendering::CameraData jittered = *storedCamera;
    if (tempAA != nullptr)
    {
        jittered = services.Views().ResolveJitteredCameraData(viewId, frame.FrameIndex(), renderWidth, renderHeight);
    }
    const Rendering::CameraData* camera = &jittered;

    GameEngine::Rendering::Matrix4x4 projM = camera->proj;
    GameEngine::Rendering::Matrix4x4 invProjM = GameEngine::Mathematics::Inverse(projM);

    ViewParamsUBO ubo{};
    std::memcpy(ubo.ge_invProj, invProjM.Data(), sizeof(ubo.ge_invProj));
    const ProjectionDepthTerms depthTerms = ProjectionDepthTerms::Of(camera->proj);
    ubo.ge_depthTerms[0] = depthTerms.M22;
    ubo.ge_depthTerms[1] = depthTerms.M32;
    ubo.ge_depthTerms[2] = depthTerms.M23;
    ubo.ge_depthTerms[3] = depthTerms.M33;
    // Near is the linearized depth at raw 1; the range is the carried culling range.
    const float nearDepth = LinearizeReverseZDepthLH_ZO(1.0f, depthTerms);
    const float range = services.Views().ResolveCameraRanges(viewId).CullingRange;
    const float logRatio = std::log(range / std::max(nearDepth, 1e-4f));
    ubo.ge_viewRanges[0] = nearDepth;
    ubo.ge_viewRanges[1] = range;
    ubo.ge_viewRanges[2] = (logRatio > 1e-6f) ? (1.0f / logRatio) : 0.0f;
    ubo.ge_viewRanges[3] = services.GetShaderAnimationTimeSeconds();

    // The view, its inverse and the eye relative to the render origin. In sector (0,0,0) viewRel is a
    // copy of view, so each field holds the bits of its full-world partner. The inverse lets a pass
    // rebuild a position from a view-space point without a per-pixel matrix inverse.
    const GameEngine::Rendering::Matrix4x4 invViewRelM = GameEngine::Mathematics::Inverse(camera->viewRel);
    std::memcpy(ubo.ge_viewRel, camera->viewRel.Data(), sizeof(ubo.ge_viewRel));
    std::memcpy(ubo.ge_invViewRel, invViewRelM.Data(), sizeof(ubo.ge_invViewRel));
    ubo.ge_cameraPosRel[0] = invViewRelM[3][0];
    ubo.ge_cameraPosRel[1] = invViewRelM[3][1];
    ubo.ge_cameraPosRel[2] = invViewRelM[3][2];
    ubo.ge_cameraPosRel[3] = 0.0f;
    for (int32 axis = 0; axis < 4; ++axis)
        ubo.ge_renderOrigin[axis] = static_cast<float>(camera->renderOriginSector[axis]);

    // THE view extent — the same numbers buffer-size expressions and
    // dispatch sizing use.
    const float screenWidth = std::max(static_cast<float>(renderWidth), 1.0f);
    const float screenHeight = std::max(static_cast<float>(renderHeight), 1.0f);
    ubo.ge_screenSize[0] = screenWidth;
    ubo.ge_screenSize[1] = screenHeight;
    ubo.ge_screenSize[2] = 1.0f / screenWidth;
    ubo.ge_screenSize[3] = 1.0f / screenHeight;
    std::memcpy(ubo.ge_proj, camera->proj.Data(), sizeof(ubo.ge_proj)); // ge_proj == the projection ge_invProj inverts

    // TAAU texture-sharpness compensation: material sampling adds this bias per
    // sample (adapter_forward's GE_MaterialTexture texture() overload) so texture
    // detail at the reduced internal raster matches display resolution. Derived
    // from the ACTUAL extent ratio (even-snap included), so it tracks the slider
    // live; exactly 0.0 when the view is not upscaling — the scale-1.0
    // byte-neutrality gate.
    ubo.ge_mipBiasParams[0] = ComputeTaauMipBias(renderWidth, outputWidth);

    // The previous frame's UNJITTERED view-projection, relative to this frame's render origin: the
    // matrix every history pass reprojects through. It is independent of the AA mode.
    bool previousValid = false;
    const ViewDeformationClock clock =
        services.TemporalHistory().ResolveDeformationClock(Time::GetCumulativeSeconds());
    const ViewTemporalSample currentSample{*storedCamera, clock.TimeSeconds,
                                           services.GetScrollAnimationTimeSeconds(), clock.Origin};
    // A declare path: the rotation takes the frame stream's submitted-frame
    // count so a declared-and-abandoned frame never becomes a later previous.
    const ViewTemporalSample* previous = services.TemporalHistory().Advance(
        viewId, frame.FrameIndex(), currentSample, frame.SubmittedFrameCount(), &previousValid);
    const Rendering::CameraData& prevCamera = (previousValid && previous) ? previous->Camera : *storedCamera;
    const TemporalReprojection reprojection = ResolveTemporalReprojection(*storedCamera, prevCamera);
    std::memcpy(ubo.ge_prevViewProjRel, reprojection.PreviousViewProj.Data(), sizeof(ubo.ge_prevViewProjRel));

    // Sub-pixel NDC jitter, current (xy) and previous (zw) frame. A consumer that reprojects through
    // the UNJITTERED ge_prevViewProjRel adds zw to land on the previous frame's raster grid.
    // Zero when no jittered AA drives this view.
    if (tempAA != nullptr && tempAA->Enabled)
    {
        ubo.ge_taaJitter[0] = tempAA->NdcJitterX;
        ubo.ge_taaJitter[1] = tempAA->NdcJitterY;
        ubo.ge_taaJitter[2] = tempAA->PrevNdcJitterX;
        ubo.ge_taaJitter[3] = tempAA->PrevNdcJitterY;
        // The phase of the coverage threshold: only a jittered temporal resolver integrates a threshold that moves.
        if (IsJitteredAntiAliasingMode(tempAA->Mode))
            ubo.ge_mipBiasParams[1] = static_cast<float>(tempAA->Phase);
    }

    // The exposure and the look the tonemap applies to this view, from the effective settings the
    // AutoExposure and Tonemap nodes read. While auto exposure meters the view, shaders read the metered
    // scale from ExposureHistory (GE_ViewExposureScale). The view's no-look output overrides the blended look.
    ubo.ge_exposureParams[0] = post.Exposure;
    ubo.ge_exposureParams[1] = post.IsAutoExposureActive() ? 1.0f : 0.0f;
    ubo.ge_exposureParams[2] = static_cast<float>(
        post.ViewOutput == PostProcessViewOutput::NoLook ? Passes::kTonemapNoLookArm : post.Look);

    out = ubo;
    return true;
}

} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
