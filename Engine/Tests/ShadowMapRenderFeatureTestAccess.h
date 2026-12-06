#pragma once

// Test-only seam onto private parts of ShadowMapRenderFeature: the kept static caster layers, the view fit's
// scene reach and reuse test, and its narrowing to the measured receivers. Friended by ShadowMapRenderFeature.

#include "Engine/Rendering/CameraUtils.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Engine/Rendering/ShadowReceiverMeasurement.h"

#include <utility>

namespace GameEngine::Engine::Renderer
{
struct ShadowMapRenderFeatureTestAccess
{
    // Turns the kept static caster layers off or on. A change drops every kept layer.
    static void SetKeepStaticCasterLayers(ShadowMapRenderFeature& feature, bool enabled)
    {
        feature.SetKeepStaticCasterLayersForTests(enabled);
    }
    // Turns on the check that compares each Capture or Restore frame with a scratch layer that draws every caster.
    static void SetVerifyStaticCasterLayers(ShadowMapRenderFeature& feature, bool enabled)
    {
        feature.SetVerifyStaticCasterLayersForTests(enabled);
    }
    // The static layers that a keeping cascade's declare imported for the view in this frame.
    static ShadowMapRenderFeature::StaticCasterLayerRG StaticCasterLayer(const ShadowMapRenderFeature& feature,
                                                                         const Rendering::RenderGraph::RGFrame& frame,
                                                                         Rendering::ViewId viewId)
    {
        return feature.GetStaticCasterLayerRGForTests(frame, viewId);
    }
    // Compares the newest read-back verify slot of the view's cascade with its reference; nullopt when no slot is
    // ready.
    static std::optional<ShadowMapRenderFeature::StaticLayerVerifyResult> ResolveVerify(ShadowMapRenderFeature& feature,
                                                                                        Rendering::ViewId viewId,
                                                                                        uint32_t cascadeIndex)
    {
        return feature.ResolveStaticLayerVerify(viewId, cascadeIndex);
    }
    // The view depth of the far side of the scene's sphere that the scene distance fit reads.
    static float SceneReachAlongView(const Rendering::CameraData& camera,
                                     const ShadowMapRenderFeature::SceneBoundsRel& boundsRel)
    {
        return ShadowMapRenderFeature::SceneReachAlongView(camera, boundsRel);
    }
    // Whether a view fit may reuse its last fit when only its camera changed from `previous` to `current`.
    static bool SameFitInputsForCameras(const Rendering::CameraData& previous, const Rendering::CameraData& current)
    {
        ShadowMapRenderFeature::ViewCascadeFitInputs a{};
        a.Camera = previous;
        ShadowMapRenderFeature::ViewCascadeFitInputs b = a;
        b.Camera = current;
        return ShadowMapRenderFeature::SameFitInputs(a, b);
    }
    // Drops the cascade cache's records of the view, so each cascade of the view draws again in the next frame.
    static void DropCachedCascades(ShadowMapRenderFeature& feature, Rendering::ViewId viewId)
    {
        feature.m_CascadeShadowCache.InvalidateView(static_cast<uint32_t>(viewId));
    }
    // The cache key's content inputs of one cascade slot, as the declare builds them.
    static CascadeRenderInputs BuildCascadeCacheInputs(RenderServices& rs, Rendering::ViewId viewId,
                                                       const CascadeFrameData& fd, uint32_t cascadeIndex,
                                                       bool fitFreeze, CascadeShadowCache& cache)
    {
        constexpr uint64_t kPhysicalId = 0;
        constexpr uint32_t kResolution = 256;
        return ShadowMapRenderFeature::BuildCascadeCacheInputs(rs, viewId, fd, cascadeIndex, kPhysicalId, kResolution,
                                                               false, fitFreeze, cache, cascadeIndex);
    }
    // The cascade cache's stats of the view since the previous call.
    static CascadeShadowCache::StatsWindow ConsumeCascadeCacheStats(ShadowMapRenderFeature& feature,
                                                                    Rendering::ViewId viewId)
    {
        return feature.m_CascadeShadowCache.ConsumeStatsWindow(static_cast<uint32_t>(viewId));
    }
    // The cascades that the view's last fit narrows to its measured receivers, bit i for cascade i: the fit's own
    // decision (UsableReceivers, NarrowFitToReceivers) on the view's cached splits, seen through `camera`.
    static uint32_t NarrowedCascades(const ShadowMapRenderFeature& feature, Rendering::ViewId viewId,
                                     const Rendering::CameraData& camera)
    {
        const CascadeFrameData* frame = feature.GetCachedFrameData(viewId);
        ShadowReceiverMeasurement::Context current{};
        SetShadowReceiverCamera(camera, IsOrthographicProjectionLH_ZO(camera.proj), current);
        const ShadowReceiverMeasurement* measured =
            feature.UsableReceivers(&feature.GetShadowReceivers(viewId), current);
        if (frame == nullptr || measured == nullptr)
            return 0u;
        uint32_t narrowed = 0u;
        for (uint32_t cascade = 1u; cascade < frame->NumCascades; ++cascade)
        {
            // An unbounded box narrows to the receivers whenever the fit would narrow its slice.
            ShadowMapRenderFeature::CascadeFitBounds bounds{};
            bounds.Box = Mathematics::AABB::Empty();
            std::swap(bounds.Box.min, bounds.Box.max);
            if (feature.NarrowFitToReceivers(*measured, *frame, cascade, current, nullptr, bounds))
                narrowed |= 1u << cascade;
        }
        return narrowed;
    }
};
} // namespace GameEngine::Engine::Renderer
