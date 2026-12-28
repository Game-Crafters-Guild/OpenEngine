// ViewRegistry.cpp: the camera and view registries and the persistent per-view state.
#include "Engine/Rendering/ViewRegistry.h"

#include "Engine/Rendering/RenderOrigin.h"
#include "Logger/Logger.h"
#include "Mathematics/Matrix4x4.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/CullingStrategy.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/ReverseZ.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <typeinfo>

namespace GameEngine
{
namespace Engine::Renderer
{
using namespace ::GameEngine::Rendering;

// The view clear defaults in CameraTypes.h are the reverse-Z far plane.
static_assert(ViewTargets{}.clearDepthValue == ReverseZ::kClearFar,
              "ViewTargets must default its depth clear to the far plane (ReverseZ::kClearFar)");
static_assert(ViewClearConfig{}.clearDepthValue == ReverseZ::kClearFar,
              "ViewClearConfig must default its depth clear to the far plane (ReverseZ::kClearFar)");

CameraId ViewRegistry::AllocateCamera(const char* debugName)
{
    CameraInfo info{};
    info.id = m_NextCameraId++;
    // Zero matrices mark the camera as unset for its readers; the eye at the origin keeps its sector valid.
    SetCameraEye(info.data, Mathematics::WorldPosition{});
    info.debugName = debugName ? m_CameraNames.InsertOrAssign(info.id, std::make_unique<std::string>(debugName))->c_str() : nullptr;
    m_Cameras.push_back(info);
    return info.id;
}

bool ViewRegistry::ReleaseCamera(CameraId id)
{
    if (id == 0)
        return false;
    // Don't release if any view still references this camera.
    for (const auto& v : m_Views)
    {
        if (v.cameraId == id)
        {
            return false;
        }
    }

    const auto it = std::find_if(m_Cameras.begin(), m_Cameras.end(), [id](const CameraInfo& c)
                                 { return c.id == id; });
    if (it == m_Cameras.end())
        return false;
    m_Cameras.erase(it);
    m_CameraNames.Erase(id);
    // Drop the per-camera side tables of the released camera.
    m_CameraExposures.erase(id);
    m_CameraVolumeLayers.erase(id);
    return true;
}

void ViewRegistry::SetCameraData(CameraId id, const CameraData& data, const CameraRanges& ranges)
{
    for (auto& cam : m_Cameras)
    {
        if (cam.id == id)
        {
            // Without an eye the rebased matrices are zero and the view draws nothing.
            if (data.renderOriginSector[3] == 0 && !cam.missingEyeLogged)
            {
                LOG_ERROR("Camera {} ('{}'): the camera has no eye: call SetCameraEye after the matrices are set",
                          cam.id, cam.debugName ? cam.debugName : "");
                cam.missingEyeLogged = true;
            }
            assert(CameraEyeMatchesSector(data) &&
                   "the camera has no eye, or its sector is not the sector of its eye: call SetCameraEye after the "
                   "matrices are set");
            cam.data = data;
            cam.ranges = ranges;
            return;
        }
    }
}

CameraRanges ViewRegistry::FindCameraRanges(CameraId id) const
{
    for (const auto& cam : m_Cameras)
    {
        if (cam.id == id)
            return cam.ranges;
    }
    return {};
}

CameraRanges ViewRegistry::ResolveCameraRanges(ViewId viewId) const
{
    for (const auto& view : m_Views)
    {
        if (view.id == viewId)
            return FindCameraRanges(view.cameraId);
    }
    return {};
}

const CameraData* ViewRegistry::FindCameraData(CameraId id) const
{
    for (const auto& cam : m_Cameras)
    {
        if (cam.id == id)
        {
            return &cam.data;
        }
    }
    return nullptr;
}

const CameraData* ViewRegistry::FindMainCameraData(uint64 worldId) const
{
    const CameraData* sceneCamera = nullptr;
    for (const auto& view : m_Views)
    {
        if (worldId != 0 && view.worldId != 0 && view.worldId != worldId)
            continue;
        if (!view.RenderedByPipeline())
            continue;
        if (view.purpose != ViewPurpose::Game && view.purpose != ViewPurpose::EditorScene)
            continue;
        const CameraData* cam = FindCameraData(view.cameraId);
        if (!cam)
            continue;
        if (view.purpose == ViewPurpose::Game)
            return cam;
        if (!sceneCamera)
            sceneCamera = cam;
    }
    return sceneCamera;
}

void ViewRegistry::SetCameraVolumeLayers(CameraId id, RenderLayerMask volumeLayers)
{
    m_CameraVolumeLayers[id] = volumeLayers;
}

RenderLayerMask ViewRegistry::GetCameraVolumeLayers(CameraId id) const
{
    const auto it = m_CameraVolumeLayers.find(id);
    if (it == m_CameraVolumeLayers.end())
        return RenderLayerMask::All();
    return it->second;
}

bool ViewRegistry::HasCameraVolumeLayers(CameraId id) const
{
    return m_CameraVolumeLayers.find(id) != m_CameraVolumeLayers.end();
}

void ViewRegistry::SetCameraExposure(CameraId id, const CameraExposure& exposure)
{
    m_CameraExposures[id] = exposure;
}

const ViewRegistry::CameraExposure* ViewRegistry::FindCameraExposure(CameraId id) const
{
    const auto it = m_CameraExposures.find(id);
    return it == m_CameraExposures.end() ? nullptr : &it->second;
}

CameraData ViewRegistry::ResolveCameraData(ViewId viewId) const
{
    const Mathematics::Matrix4x4 identity = Mathematics::Matrix4x4::Identity();
    CameraData cam{};
    cam.view = identity;
    cam.proj = identity;
    cam.viewProj = identity;
    SetCameraEye(cam, Mathematics::WorldPosition{});

    CameraId cameraId = 0;
    for (const auto& v : m_Views)
    {
        if (v.id == viewId)
        {
            cameraId = v.cameraId;
            break;
        }
    }
    if (cameraId != 0)
    {
        for (const auto& c : m_Cameras)
        {
            if (c.id == cameraId)
            {
                cam = c.data;
                break;
            }
        }
    }

    return cam;
}

ScopedSubscription ViewRegistry::RegisterDerivedCullViews(DerivedCullViewProvider provider)
{
    assert(provider && "a derived-cull-view provider is a callable");
    const uint64 handle = m_DerivedCullViews->NextHandle++;
    m_DerivedCullViews->Entries.emplace_back(handle, std::move(provider));
    DerivedCullViewProviders* block = m_DerivedCullViews.get();
    return ScopedSubscription(m_DerivedCullViews, [block, handle]() {
        std::erase_if(block->Entries, [handle](const auto& entry) { return entry.first == handle; });
    });
}

void ViewRegistry::CollectDerivedCullViews(const ViewDesc& source, const CameraData& sourceCamera,
                                           std::vector<DerivedCullView>& out) const
{
    for (const auto& entry : m_DerivedCullViews->Entries)
        entry.second(source, sourceCamera, out);
}

void ViewRegistry::SetViewAntiAliasing(ViewId id, bool enabled, AntiAliasingMode mode,
                                       uint32 sequenceLength)
{
    if (id == 0)
        return;
    if (!enabled)
    {
        m_ViewAntiAliasing.erase(id);
        return;
    }
    ViewAntiAliasing& aa = m_ViewAntiAliasing[id];
    aa.Enabled = true;
    // FXAA and SMAA are spatial-only: the state exists so their nodes can
    // gate on the view's mode, but the raster stays unjittered (sequence of
    // 1, zero offset below).
    uint32 length = sequenceLength > 0u ? sequenceLength : 8u;
    if (mode == AntiAliasingMode::TemporalFXAA)
        length = kFxaaJitterSequenceLength;
    else if (!IsJitteredAntiAliasingMode(mode))
        length = 1u;
    if (aa.Mode != mode || aa.SequenceLength != length)
    {
        aa.Mode = mode;
        aa.SequenceLength = length;
        aa.Phase = 0u;
    }
}

const ViewRegistry::ViewAntiAliasing* ViewRegistry::FindViewAntiAliasing(ViewId id) const
{
    const auto it = m_ViewAntiAliasing.find(id);
    return it == m_ViewAntiAliasing.end() ? nullptr : &it->second;
}

const ViewRegistry::ViewAntiAliasing* ViewRegistry::AdvanceViewAntiAliasing(ViewId viewId,
                                                                        uint64 frameIndex)
{
    const auto it = m_ViewAntiAliasing.find(viewId);
    if (it == m_ViewAntiAliasing.end() || !it->second.Enabled)
        return nullptr;
    ViewAntiAliasing& taa = it->second;
    if (taa.FrameStamp != frameIndex)
    {
        // First raster-domain resolve of this frame rotates; SceneViewController
        // produces CameraData twice per frame (Update + Declare), so keying on
        // the frame index — never call count — is what keeps one jitter sample
        // per rendered frame.
        // Prev* snapshot the LAST RENDERED frame, however long ago: an OnDemand
        // view that lapses (hidden tab, collapsed pane) resumes with a frame
        // gap, and its surviving history was written by exactly that last
        // rendered camera — so the pair stays valid for reprojection. Whether
        // the history PHYSICAL survived is the render-graph pool's freshness
        // arm (TemporalAANode), not the camera pair's concern.
        taa.PrevValid = (taa.FrameStamp != ~0ull);
        taa.PrevCamera = taa.CurrCamera;
        taa.PrevJitterX = taa.JitterX;
        taa.PrevJitterY = taa.JitterY;
        taa.PrevNdcJitterX = taa.NdcJitterX;
        taa.PrevNdcJitterY = taa.NdcJitterY;
        taa.NdcFrozen = false;
        taa.CurrCamera = ResolveCameraData(viewId);
        taa.Phase = (taa.Phase + 1u) % taa.SequenceLength;
        if (taa.Mode == AntiAliasingMode::TemporalFXAA)
            TemporalFxaaJitterOffset(taa.Phase, taa.JitterX, taa.JitterY);
        else if (!IsJitteredAntiAliasingMode(taa.Mode))
        {
            taa.JitterX = 0.0f;
            taa.JitterY = 0.0f;
        }
        else
            TemporalJitterOffset(taa.Phase, taa.SequenceLength, taa.JitterX, taa.JitterY);
        taa.FrameStamp = frameIndex;
    }
    return &taa;
}

CameraData ViewRegistry::ResolveJitteredCameraData(ViewId viewId, uint64 frameIndex,
                                                   uint32 renderWidth, uint32 renderHeight)
{
    CameraData cam = ResolveCameraData(viewId);
    if (AdvanceViewAntiAliasing(viewId, frameIndex) == nullptr)
        return cam;
    ViewAntiAliasing& taa = m_ViewAntiAliasing.find(viewId)->second;
    if (!taa.NdcFrozen)
    {
        if (renderWidth == 0u || renderHeight == 0u)
            return cam; // no extent yet: stay unjittered, the next seam freezes
        taa.NdcJitterX = 2.0f * taa.JitterX / static_cast<float>(renderWidth);
        taa.NdcJitterY = 2.0f * taa.JitterY / static_cast<float>(renderHeight);
        taa.NdcFrozen = true;
    }
    ApplyNdcJitter(cam.proj, taa.NdcJitterX, taa.NdcJitterY);
    ApplyNdcJitter(cam.viewProj, taa.NdcJitterX, taa.NdcJitterY);
    ApplyNdcJitter(cam.viewProjRel, taa.NdcJitterX, taa.NdcJitterY);
    return cam;
}

ViewId ViewRegistry::AllocateView(const char* debugName, CameraId cameraId,
                                  Rendering::ViewPurpose purpose,
                                  Rendering::ViewParticipation participation)
{
    ViewDesc desc{};
    desc.id = m_NextViewId++;
    desc.cameraId = cameraId;
    desc.debugName = debugName ? m_ViewNames.InsertOrAssign(desc.id, std::make_unique<std::string>(debugName))->c_str() : nullptr;
    desc.purpose = purpose;
    desc.participation = participation;
    // targets remain zero until SetViewTargets is called
    m_Views.push_back(desc);
    return desc.id;
}

void ViewRegistry::RequestViewFrame(ViewId id)
{
    for (auto& view : m_Views)
    {
        if (view.id == id)
        {
            // 2 = the remainder of THIS frame's declaration plus the next full
            // frame (whose extraction runs before the requester's next declare
            // and is the one the request feeds). BeginFrame decrements.
            view.participationFrames = 2;
            return;
        }
    }
}

void ViewRegistry::MarkViewExtracted(ViewId id, uint64 frameIndex)
{
    if (id != 0)
        m_ViewExtractionFrames[id] = frameIndex;
}

void ViewRegistry::MarkWorldExtracted(uint64 worldId, uint64 frameIndex)
{
    m_WorldExtractionFrames[worldId] = frameIndex;
}

bool ViewRegistry::IsViewExtractionCurrent(ViewId id) const
{
    const ViewDesc* view = FindViewDesc(id);
    if (!view)
        return false;
    const auto worldIt = m_WorldExtractionFrames.find(view->worldId);
    if (worldIt == m_WorldExtractionFrames.end())
        return false; // no extraction has run for this world yet (first frames)
    const auto viewIt = m_ViewExtractionFrames.find(id);
    return viewIt != m_ViewExtractionFrames.end() && viewIt->second == worldIt->second;
}

const ViewDesc* ViewRegistry::FindViewDesc(ViewId id) const
{
    for (const auto& v : m_Views)
    {
        if (v.id == id)
        {
            return &v;
        }
    }
    return nullptr;
}

bool ViewRegistry::ReleaseView(ViewId id)
{
    if (id == 0)
        return false;

    // Destroy per-view registry state first (idempotent — a double-release finds
    // nothing to erase). The A1 erase set (forcedLOD/pp/fog/warned) joins the
    // PerViewResources + shadow-resource teardown at this single point: those
    // four maps were insert-only and leaked across probe/thumbnail/quad-view
    // churn. ViewIds are monotonic, so this is memory hygiene, not stale-data.
    if (auto itPv = m_PerView.find(id); itPv != m_PerView.end())
    {
        DestroyPerViewGpuResources(itPv->second);
        m_PerView.erase(itPv);
    }
    m_ViewShadowResources.Erase(id);
    m_SkyBackdropScheduledFrame.Erase(id);
    m_ViewForcedLOD.erase(id);
    m_ViewPostProcessOverrides.erase(id);
    m_ViewVolumetricFogVolumesOverrides.erase(id);
    m_ViewAntiAliasing.erase(id);
    m_WarnedWorldlessViews.erase(id);
    m_ViewExtractionFrames.erase(id);
    m_ViewNames.Erase(id);

    const auto it = std::find_if(m_Views.begin(), m_Views.end(), [id](const ViewDesc& v)
                                 { return v.id == id; });
    if (it == m_Views.end())
        return false; // double-release / unknown id: no-op, no handler runs

    m_Views.erase(it);

    // Registry state is torn down above, THEN each handler runs, once per successful release. A handler can
    // drop subscriptions while it runs: walk a copy of the handles, skip a handle that is gone, and call a copy
    // of the handler so that a handler which drops itself is not destroyed while it runs.
    const std::shared_ptr<ViewReleasedHandlers> handlers = m_ViewReleasedHandlers;
    std::vector<uint64> handles;
    handles.reserve(handlers->Entries.size());
    for (const auto& entry : handlers->Entries)
        handles.push_back(entry.first);
    for (const uint64 handle : handles)
    {
        const auto entry = std::find_if(handlers->Entries.begin(), handlers->Entries.end(),
                                        [handle](const auto& candidate) { return candidate.first == handle; });
        if (entry == handlers->Entries.end())
            continue;
        const ViewReleasedHandler handler = entry->second;
        handler(id);
    }
    return true;
}

ScopedSubscription ViewRegistry::RegisterViewReleased(ViewReleasedHandler handler)
{
    assert(handler && "a view-released handler is a callable");
    const uint64 handle = m_ViewReleasedHandlers->NextHandle++;
    m_ViewReleasedHandlers->Entries.emplace_back(handle, std::move(handler));
    ViewReleasedHandlers* block = m_ViewReleasedHandlers.get();
    return ScopedSubscription(m_ViewReleasedHandlers, [block, handle]() {
        std::erase_if(block->Entries, [handle](const auto& entry) { return entry.first == handle; });
    });
}

void ViewRegistry::SetViewCamera(ViewId id, CameraId cameraId)
{
    for (auto& view : m_Views)
    {
        if (view.id == id)
        {
            view.cameraId = cameraId;
            return;
        }
    }
}

void ViewRegistry::SetViewRenderLayerMask(ViewId id, RenderLayerMask layers)
{
    for (auto& view : m_Views)
    {
        if (view.id == id)
        {
            view.renderLayerMask = layers;
            return;
        }
    }
}

void ViewRegistry::SetViewActiveRenderPipeline(ViewId id, bool enabled)
{
    for (auto& view : m_Views)
    {
        if (view.id == id)
        {
            view.activeRenderPipeline = enabled;
            return;
        }
    }
}

void ViewRegistry::SetViewSchedulesOwnScatter(ViewId id)
{
    for (auto& view : m_Views)
    {
        if (view.id == id)
        {
            view.schedulesOwnScatter = true;
            return;
        }
    }
}

void ViewRegistry::SetViewWorldPaused(ViewId id, bool paused)
{
    for (auto& view : m_Views)
    {
        if (view.id == id)
        {
            view.worldPaused = paused;
            ApplyWorldHold(view);
            return;
        }
    }
}

void ViewRegistry::SetViewWorldPauseFollowsActiveCamera(ViewId id)
{
    for (auto& view : m_Views)
    {
        if (view.id == id)
        {
            view.worldPauseFollowsActiveCamera = true;
            ApplyWorldHold(view);
            return;
        }
    }
}

void ViewRegistry::SetActiveCameraViewsWorldPaused(uint64 worldId, bool paused)
{
    for (auto& view : m_Views)
    {
        if (view.worldPauseFollowsActiveCamera && view.worldId == worldId)
        {
            view.worldPaused = paused;
            ApplyWorldHold(view);
        }
    }
}

void ViewRegistry::HoldActiveCameraViewsWorld(uint64 worldId, WorldDrawingHold hold)
{
    std::erase_if(m_HeldWorlds, [worldId](const HeldWorld& held) { return held.WorldId == worldId; });
    if (hold != WorldDrawingHold::None)
        m_HeldWorlds.push_back({.WorldId = worldId, .Hold = hold});
    for (auto& view : m_Views)
        ApplyWorldHold(view);
}

void ViewRegistry::ApplyWorldHold(Rendering::ViewDesc& view) const
{
    const auto held = std::ranges::find(m_HeldWorlds, view.worldId, &HeldWorld::WorldId);
    const WorldDrawingHold hold =
        view.worldPauseFollowsActiveCamera && held != m_HeldWorlds.end() ? held->Hold : WorldDrawingHold::None;
    view.worldHidden = hold == WorldDrawingHold::Hidden;
    if (hold == WorldDrawingHold::Paused)
        view.worldPaused = true;
}

void ViewRegistry::SetViewWorldId(ViewId id, uint64 worldId)
{
    for (auto& view : m_Views)
    {
        if (view.id == id)
        {
            view.worldId = worldId;
            ApplyWorldHold(view);
            return;
        }
    }
}

void ViewRegistry::SetViewCullingStrategy(ViewId id,
                                          std::shared_ptr<Rendering::ICullingStrategy> strategy)
{
    for (auto& view : m_Views)
    {
        if (view.id == id)
        {
            // A view that sets a strategy of the kind it holds (each frame, say) selects nothing new.
            const Rendering::ICullingStrategy* held = view.cullingStrategy.get();
            const Rendering::ICullingStrategy* next = strategy.get();
            const bool sameKind = held && next && typeid(*held) == typeid(*next);
            view.cullingStrategy = std::move(strategy);
            if (!view.cullingStrategy || sameKind)
                return;
            // Copies: a handler may drop a subscription, and the view vector may change under it.
            const std::shared_ptr<const Rendering::ICullingStrategy> selected = view.cullingStrategy;
            const std::vector<std::pair<uint64, CullingStrategySelectedHandler>> handlers =
                m_CullingStrategySelectedHandlers->Entries;
            for (const auto& [handle, handler] : handlers)
                handler(*selected);
            return;
        }
    }
}

ScopedSubscription ViewRegistry::RegisterCullingStrategySelected(CullingStrategySelectedHandler handler)
{
    assert(handler && "a culling-strategy handler is a callable");
    const uint64 handle = m_CullingStrategySelectedHandlers->NextHandle++;
    m_CullingStrategySelectedHandlers->Entries.emplace_back(handle, std::move(handler));
    CullingStrategySelectedHandlers* block = m_CullingStrategySelectedHandlers.get();
    return ScopedSubscription(m_CullingStrategySelectedHandlers, [block, handle]() {
        std::erase_if(block->Entries, [handle](const auto& entry) { return entry.first == handle; });
    });
}

void ViewRegistry::SetViewLetterbox(ViewId id, ViewLetterbox letterbox)
{
    if (letterbox.active && (letterbox.width == 0 || letterbox.height == 0))
    {
        PerViewResources& pv = PerView(id);
        if (!pv.EmptyLetterboxLogged)
        {
            const ViewDesc* desc = FindViewDesc(id);
            LOG_ERROR("View {} ('{}'): SetViewLetterbox got an active letterbox of {} x {} px at ({}, {}); the "
                      "view keeps no letterbox. Give an active letterbox a width and a height of at least 1 px, or "
                      "make it inactive",
                      static_cast<uint32>(id), desc && desc->debugName ? desc->debugName : "", letterbox.width,
                      letterbox.height, letterbox.x, letterbox.y);
            pv.EmptyLetterboxLogged = true;
        }
        pv.Letterbox = {};
        return;
    }
    if (!letterbox.active)
    {
        if (auto* pv = FindPerView(id))
        {
            pv->Letterbox = {};
            pv->EmptyLetterboxLogged = false;
        }
        return;
    }
    PerViewResources& pv = PerView(id);
    pv.Letterbox = letterbox;
    pv.EmptyLetterboxLogged = false;
}

ViewLetterbox ViewRegistry::GetViewLetterbox(ViewId id) const
{
    const auto* pv = FindPerView(id);
    return pv ? pv->Letterbox : ViewLetterbox{};
}

void ViewRegistry::SetViewWorldPassFlipY(ViewId id, bool enabled)
{
    if (!enabled)
    {
        if (auto* pv = FindPerView(id))
            pv->WorldPassFlipY = false;
        return;
    }
    PerView(id).WorldPassFlipY = true;
}

bool ViewRegistry::GetViewWorldPassFlipY(ViewId id) const
{
    const auto* pv = FindPerView(id);
    return pv && pv->WorldPassFlipY;
}

void ViewRegistry::SetViewParallaxStepsView(ViewId id, bool shown)
{
    if (!shown)
    {
        if (auto* pv = FindPerView(id))
            pv->ParallaxStepsView = false;
        return;
    }
    PerView(id).ParallaxStepsView = true;
}

bool ViewRegistry::GetViewParallaxStepsView(ViewId id) const
{
    const auto* pv = FindPerView(id);
    return pv && pv->ParallaxStepsView;
}

uint32 ViewRegistry::GetViewWorldColorSampleCount(ViewId id) const
{
    const auto* pv = FindPerView(id);
    return pv ? pv->WorldColorSampleCount : 0u;
}

Rendering::PipelineFormatKey ViewRegistry::GetViewPrepassFormatKey(ViewId id) const
{
    const auto* pv = FindPerView(id);
    return pv ? pv->PrepassFormatKey : Rendering::PipelineFormatKey{};
}

Rendering::PipelineFormatKey ViewRegistry::GetViewWorldColorFormatKey(ViewId id) const
{
    const auto* pv = FindPerView(id);
    return pv ? pv->WorldColorFormatKey : Rendering::PipelineFormatKey{};
}

ReliefDepthSource ViewRegistry::GetViewWorldReliefDepthSource(ViewId id) const
{
    const auto* pv = FindPerView(id);
    return pv ? pv->WorldReliefDepthSource : ReliefDepthSource::NoPrepass;
}

std::optional<Rendering::MaterialKeyword> ViewRegistry::GetViewDeclaredWorldPassKeywords(ViewId id) const
{
    const auto* pv = FindPerView(id);
    return pv ? pv->DeclaredWorldPassKeywords : std::nullopt;
}

uint32 ViewRegistry::GetViewWorldViewportHeight(ViewId id) const
{
    const auto* pv = FindPerView(id);
    return pv ? pv->WorldViewportHeight : 0u;
}

uint32 ViewRegistry::GetViewDroppedClusteredLights(ViewId id) const
{
    const auto* perView = FindPerView(id);
    return perView ? perView->DroppedClusteredLights : 0u;
}

void ViewRegistry::SetViewPixelPerfect(ViewId id, const PixelPerfectViewState& state)
{
    if (!state.Active)
    {
        if (auto* pv = FindPerView(id))
            pv->PixelPerfect = {};
        return;
    }
    PerView(id).PixelPerfect = state;
}

PixelPerfectViewState ViewRegistry::GetViewPixelPerfect(ViewId id) const
{
    const auto* pv = FindPerView(id);
    return pv ? pv->PixelPerfect : PixelPerfectViewState{};
}

void ViewRegistry::SetViewRenderScale(ViewId id, std::optional<float> scale)
{
    if (!scale.has_value())
    {
        if (auto* pv = FindPerView(id))
            pv->RenderScale.reset();
        return;
    }
    // NaN / non-positive collapses to native rather than to the floor: a bad
    // value must not silently halve a viewport's resolution.
    const float requested = *scale;
    PerView(id).RenderScale =
        (requested > 0.0f) ? std::clamp(requested, kMinRenderScale, kMaxRenderScale) : 1.0f;
}

std::optional<float> ViewRegistry::GetViewRenderScale(ViewId id) const
{
    const auto* pv = FindPerView(id);
    return pv ? pv->RenderScale : std::nullopt;
}

void ViewRegistry::SetViewPostProcessOverride(ViewId viewId, const PostProcessSettings& settings)
{
    m_ViewPostProcessOverrides[viewId] = settings;
}

void ViewRegistry::ClearViewPostProcessOverride(ViewId viewId)
{
    m_ViewPostProcessOverrides.erase(viewId);
}

void ViewRegistry::SetViewVolumetricFogVolumesOverride(ViewId viewId,
                                                       std::span<const VolumetricFogLocalVolume> volumes)
{
    // A view that sets its list in each frame keeps the entry and its storage.
    m_ViewVolumetricFogVolumesOverrides[viewId].assign(volumes.begin(), volumes.end());
}

void ViewRegistry::ClearViewVolumetricFogVolumesOverride(ViewId viewId)
{
    m_ViewVolumetricFogVolumesOverrides.erase(viewId);
}

void ViewRegistry::SetViewTargets(ViewId id,
                                  ViewTextureHandle color,
                                  ViewTextureHandle depth,
                                  ViewTextureHandle resolve,
                                  ViewClearConfig clear)
{
    for (auto& view : m_Views)
    {
        if (view.id == id)
        {
            view.targets.color = color;
            view.targets.depth = depth;
            view.targets.resolve = resolve;
            view.targets.colorSampleCount = 0;

            // Clear configuration
            view.targets.clearColor = clear.clearColor;
            view.targets.clearDepth = clear.clearDepth;
            view.targets.clearStencil = clear.clearStencil;
            view.targets.clearColorValue = clear.clearColorValue;
            view.targets.clearDepthValue = clear.clearDepthValue;
            view.targets.clearStencilValue = clear.clearStencilValue;

#if defined(_DEBUG) || defined(DEBUG)
            // In debug builds, emit a diagnostic if a camera-backed view ends
            // up with no primary color/depth targets. This is usually a
            // configuration error (e.g. passing unresolved RG handles) and
            // will cause world/entity passes for this view to be skipped.
            if (view.cameraId != 0 && view.targets.color == 0 && view.targets.depth == 0)
            {
                Logger::Log::Error(
                    "ViewRegistry::SetViewTargets: view {} ('{}') with camera {} was given no color/depth targets; "
                    "world/entity passes for this view will be skipped. If this view is intended to be headless, clear its cameraId.",
                    static_cast<uint32_t>(id),
                    view.debugName ? view.debugName : "<no name>",
                    static_cast<uint32_t>(view.cameraId));
            }
#endif
            return;
        }
    }

    Logger::Log::Warning(
        "ViewRegistry::SetViewTargets: view {} not found; targets not updated.",
        static_cast<uint32_t>(id));
}

void ViewRegistry::SetViewClearConfig(ViewId id, ViewClearConfig clear)
{
    // RenderGraph-arm clear publish: the frame owns the attachments (ViewTargetsRG),
    // but the world/sky nodes still read the clear configuration from the
    // view registry. Updating only the clear fields keeps the debug
    // "camera-backed view with no targets" diagnostic meaningful for the
    // old arm, where null targets really do skip world passes.
    for (auto& view : m_Views)
    {
        if (view.id != id)
            continue;

        const bool changed =
            (view.targets.clearColor != clear.clearColor) ||
            (view.targets.clearDepth != clear.clearDepth) ||
            (view.targets.clearStencil != clear.clearStencil) ||
            (view.targets.clearDepthValue != clear.clearDepthValue) ||
            (view.targets.clearStencilValue != clear.clearStencilValue) ||
            (view.targets.clearColorValue != clear.clearColorValue);
        if (!changed)
            return;

        view.targets.clearColor = clear.clearColor;
        view.targets.clearDepth = clear.clearDepth;
        view.targets.clearStencil = clear.clearStencil;
        view.targets.clearColorValue = clear.clearColorValue;
        view.targets.clearDepthValue = clear.clearDepthValue;
        view.targets.clearStencilValue = clear.clearStencilValue;
        return;
    }

    Logger::Log::Warning(
        "ViewRegistry::SetViewClearConfig: view {} not found; clear not updated.",
        static_cast<uint32_t>(id));
}

void ViewRegistry::ClearViewTargets(ViewId id)
{
    // Old-arm → RenderGraph handoff: the old graph's retained world pass activates on
    // the REGISTRY targets (hasTargets in its predicate). A view the RenderGraph arm
    // takes over after an old-arm excursion (movie/pixel-perfect frames) must
    // drop its published targets or the old graph keeps rendering it every
    // frame. Clearing carries none of SetViewTargets' null-target diagnostic —
    // a target-less RenderGraph-owned view is the intended state.
    for (auto& view : m_Views)
    {
        if (view.id != id)
            continue;

        view.targets.color = 0;
        view.targets.depth = 0;
        view.targets.resolve = 0;
        view.targets.colorSampleCount = 0;
        return;
    }
}

void ViewRegistry::DestroyPerViewGpuResources(PerViewResources& pv)
{
    // A2: a valid GPU handle with a null device is a teardown-ordering
    // bug — the device is nulled only WITH RenderServices::m_Device, so
    // any release before that point still has a live device to free it.
    assert((m_Device || !pv.HasLiveLightBuffer()) &&
           "DestroyPerViewGpuResources: live light buffer but null device");
    for (auto& buf : pv.TakeLightBuffers())
    {
        if (buf.IsValid() && m_Device)
            m_Device->DestroyBuffer(buf);
    }
}

void ViewRegistry::DestroyAllPerViewGpuResources()
{
    for (auto& [viewId, pv] : m_PerView)
    {
        (void)viewId;
        DestroyPerViewGpuResources(pv);
    }
}

void ViewRegistry::ForgetPerViewGpuResourcesAfterDeviceRebuild()
{
    // Deliberately NOT DestroyPerViewGpuResources: by the time a rebuild reaches
    // re-provisioning the old device and its buffers are already gone, so calling
    // DestroyBuffer would hand handles from the dead device to the live one.
    for (auto& [viewId, pv] : m_PerView)
    {
        (void)viewId;
        pv.TakeLightBuffers();
        // The recorded draws name buffers and descriptor sets of the dead device; the producers
        // emit them again from live handles.
        pv.ForwardCommands.clear();
        pv.LateForwardCommands.clear();
        for (std::vector<DrawCommand>& depthCommands : pv.DepthCommands)
            depthCommands.clear();
        pv.NonOccludingPrepassHeads.clear();
        pv.ForwardDrawsWritingDepth = 0;
    }
}

void ViewRegistry::BeginFrame()
{
    // Called exactly once per app frame from BeginWorldDrawFrame (sec 0a-A3-i),
    // NEVER from the per-window BuildFrameGraph — moving it there would let
    // window 1 wipe window 0's per-frame view flags mid-frame.

    // Step 1: expire lapsed OnDemand view requests. Runs before extraction, so a
    // view requested during LAST frame's declaration (participationFrames = 2) is
    // fed by THIS frame's extraction/culling (now 1) and expires the frame after
    // (0) — the RequestViewFrame contract.
    for (auto& view : m_Views)
    {
        if (view.participation == Rendering::ViewParticipation::OnDemand &&
            view.participationFrames > 0)
        {
            --view.participationFrames;
        }
    }

    // Step 4: per-frame pipeline-view flags + per-view world-pass keywords. The new frame serial makes an earlier
    // frame's sky backdrop mark and shadow sampler read as unset, so the world pass clears after the sky turns off.
    ++m_FrameSerial;
    for (auto& [viewId, pv] : m_PerView)
    {
        (void)viewId;
        pv.WorldPassKeywords.reset();
    }

    // Step 8: the per-view shadow comparison sampler. ShadowMapNode sets it only in a frame that reaches its publish,
    // so a reader treats an absent entry as normal and falls back; the serial above makes last frame's entry absent.
    // The cascade array is pool-owned and frame-local, so it is not kept here (ViewRegistry.h, ViewShadowResources).
}

} // namespace Engine::Renderer
} // namespace GameEngine
