#pragma once

// Test-only seam onto private parts of ShadowMapRenderFeature. Friended by ShadowMapRenderFeature.

#include "Engine/Rendering/CameraUtils.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Engine/Rendering/ShadowReceiverMeasurement.h"

#include <optional>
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
        constexpr bool kOutlineCulls = true;
        return ShadowMapRenderFeature::BuildCascadeCacheInputs(rs, viewId, fd, cascadeIndex, kPhysicalId, kResolution,
                                                               false, fitFreeze, kOutlineCulls, cache, cascadeIndex);
    }
    // The fit of the depth that cascade c of the view holds, which the view samples it through; nullopt before the
    // cascade drew.
    static std::optional<ShadowMapRenderFeature::CascadeContentFit> ContentFit(const ShadowMapRenderFeature& feature,
                                                                              Rendering::ViewId viewId, uint32_t c)
    {
        const auto it = feature.m_CascadeContentFit.find(viewId);
        if (it == feature.m_CascadeContentFit.end() || !it->second[c].Valid)
            return std::nullopt;
        return it->second[c];
    }
    // How far a lookup reads around its receiver in a cascade of half extent `halfExtent`, in world units.
    static float ReceiverReachWorld(const ShadowMapRenderFeature& feature, float halfExtent)
    {
        return feature.ReceiverReachWorld(halfExtent);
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
    // Temporal noise phase uploaded in shadowDebug[2] for the view and frame index.
    static float ResolveTemporalNoisePhase(const RenderServices& services, Rendering::ViewId viewId,
                                           uint32_t frameIndex)
    {
        return ShadowMapRenderFeature::ResolveTemporalNoisePhase(services, viewId, frameIndex);
    }
    // Conservative pre-Declare gate for skipping cascade GPU culling and draw-stream scatter.
    static bool ShouldSkipCachedCascadeCull(const CascadeShadowCache& cache, Rendering::ViewId viewId,
                                            uint32_t cascadeIndex, const CascadeRenderInputs& depthInputs,
                                            DepthUnderDrawKind pendingUnderDraw, bool cacheEnabled,
                                            bool verifyStaticLayers, bool hasRecentPhysical,
                                            bool hasTransmissiveCasters)
    {
        return ShadowMapRenderFeature::ShouldSkipCachedCascadeCull(
            cache, viewId, cascadeIndex, depthInputs, pendingUnderDraw, cacheEnabled,
            verifyStaticLayers, hasRecentPhysical, hasTransmissiveCasters);
    }
    // Marks a cascade slot as adopted and settled across two Evaluate + OnRendered cycles.
    static void SeedSettledCascade(ShadowMapRenderFeature& feature, RenderServices& services,
                                   Rendering::ViewId viewId, uint32_t cascadeIndex,
                                   const CascadeFrameData& frameData, Rendering::TextureHandle physical,
                                   Rendering::RenderGraph::RGFrame* adoptedFrame,
                                   uint64_t adoptedFrameIndex)
    {
        feature.m_Initialized = true;
        auto& adopted = feature.m_ShadowMapByView[viewId];
        adopted.Physical = physical;
        adopted.AdoptedFor.Frame = adoptedFrame;
        adopted.AdoptedFor.FrameIndex = adoptedFrameIndex;
        adopted.Resolution = feature.GetConfig().Resolution;
        const uint32_t slot = CascadeShadowCache::kDepthSlotBase + cascadeIndex;
        const CascadeRenderInputs inputs = ShadowMapRenderFeature::BuildCascadeCacheInputs(
            services, viewId, frameData, cascadeIndex, static_cast<uint64_t>(physical),
            feature.GetConfig().Resolution, /*hasContributorCommands=*/false,
            feature.m_FitFreezeEnabled, feature.CasterOutlineCulls(), feature.m_CascadeShadowCache, slot);
        feature.m_CascadeShadowCache.Evaluate(viewId, slot, 1u, inputs, true, feature.m_FitFreezeEnabled);
        feature.m_CascadeShadowCache.OnRendered(viewId, slot, inputs);
        feature.m_CascadeShadowCache.Evaluate(viewId, slot, 2u, inputs, true, feature.m_FitFreezeEnabled);
        feature.m_CascadeShadowCache.OnRendered(viewId, slot, inputs);
    }
    // Replaces the adopted RGFrame stamp for a view's pooled shadow map.
    static void SetAdoptedStamp(ShadowMapRenderFeature& feature, Rendering::ViewId viewId,
                                Rendering::RenderGraph::RGFrame* frame, uint64_t frameIndex)
    {
        auto& adopted = feature.m_ShadowMapByView[viewId];
        adopted.AdoptedFor.Frame = frame;
        adopted.AdoptedFor.FrameIndex = frameIndex;
    }
    // The square that SetEyeReaderSquares declared for the view, or null.
    static const CascadeEyeReaderSquare* EyeReaderSquare(const ShadowMapRenderFeature& feature, Rendering::ViewId viewId)
    {
        return feature.FindEyeReaderSquare(viewId);
    }
};
} // namespace GameEngine::Engine::Renderer
