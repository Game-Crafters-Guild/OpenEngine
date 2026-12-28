#include "Engine/Rendering/Pipeline/Nodes/WorldRenderNode.h"

#include "Core/Time.h"
#include "Engine/Rendering/DDGIProbeFeature.h"
#include "Engine/Rendering/IEnvironmentSource.h" // complete type for the feature's inline source members
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/Pipeline/ForwardFogKeywords.h"
#include "Engine/Rendering/Pipeline/Nodes/AONode.h"
#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/Pipeline/ReflectionsProvider.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Engine/Rendering/RenderServices.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Materials/MaterialKeywordDerivation.h"

#include <nlohmann/json.hpp>

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{
using namespace ::GameEngine::Rendering;

namespace
{
// The frame a view's sky light is decided for: the GPU scene's, so the per-view block and every colour pass of a
// frame share one decision; 0 (a decision at each call) without a GPU scene.
uint64_t SkyLightDecisionFrame(Engine::Renderer::RenderServices& services)
{
    const Rendering::GPUScene* scene = services.GetGPUScene();
    return scene ? static_cast<uint64_t>(scene->GetFrameIndex()) : 0u;
}
} // namespace

Rendering::MaterialKeyword ParseWorldPassKeywords(const std::string& passJson)
{
    Rendering::MaterialKeyword keywords = Rendering::MaterialKeyword::None;
    try
    {
        auto j = nlohmann::json::parse(passJson);
        if (j.is_object() && j.contains("keywords") && j["keywords"].is_array())
        {
            for (const auto& kw : j["keywords"])
            {
                if (!kw.is_string())
                    continue;
                const std::string& s = kw.get_ref<const std::string&>();
                if (s == "ForwardPlus")
                    keywords |= Rendering::MaterialKeyword::ForwardPlus;
                else if (s == "Instanced")
                    keywords |= Rendering::MaterialKeyword::Instanced;
                else if (s == "Shadows")
                    keywords |= Rendering::MaterialKeyword::Shadows;
                else if (s == "IBL")
                    keywords |= Rendering::MaterialKeyword::IBL;
            }
        }
    }
    catch (...)
    {
    }
    return keywords;
}

Rendering::MaterialKeyword DecideViewSkyLightKeyword(Engine::Renderer::RenderServices& services,
                                                     const Rendering::ViewDesc& view,
                                                     Rendering::MaterialKeyword passKeywords)
{
    auto* ibl = services.GetFeature<Engine::Renderer::ImageBasedLightingFeature>();
    if (!ibl)
        return Rendering::MaterialKeyword::None;
    return ibl->DecideSkyLightPassKeyword(passKeywords, services.Views(), view.id, SkyLightDecisionFrame(services),
                                          Time::GetCumulativeRealSeconds());
}

float DecideViewSkyLightShare(Engine::Renderer::RenderServices& services, Rendering::ViewId viewId)
{
    auto* ibl = services.GetFeature<Engine::Renderer::ImageBasedLightingFeature>();
    return ibl ? ibl->DecideSkyLightViewShare(services.Views(), viewId, SkyLightDecisionFrame(services),
                                              Time::GetCumulativeRealSeconds())
               : 0.0f;
}

Rendering::WorldPassViewState ReadWorldPassViewState(Engine::Renderer::RenderServices& services,
                                                     const Rendering::ViewDesc& view,
                                                     Rendering::MaterialKeyword passKeywords,
                                                     WorldPassPublishedInputs published)
{
    Rendering::WorldPassViewState state;
    const PostProcessSettings& pp = services.GetEffectivePostProcessSettings(view.id, view.worldId);
    // GTAO is consumed when View.GTAO was published ahead of this pass and AONode is active for
    // this view (an authored AO volume or an enabled DDGI volume for this world); share AONode's
    // gate so producer, prewarm, paused warm keys, and world-pass consumer never drift.
    state.AmbientOcclusion = published.Gtao && AONode::IsActiveForView(services, view.id, view.worldId);
    // The height fog is evaluated in every surface's own shader (forward_fog.glsl).
    state.HeightFog = HeightFogKeyword(pp, published.HeightFogParams) != Rendering::MaterialKeyword::None;
    // DDGI replaces the IBL diffuse term (ibl.glsl), so only an IBL pass takes it, and only while a
    // converged volume lights this view's world.
    if (HasKeyword(passKeywords, Rendering::MaterialKeyword::IBL))
    {
        auto* ddgi = services.GetFeature<Engine::Renderer::DDGIProbeFeature>();
        state.DDGI = ddgi && ddgi->HasConvergedVolume() && ddgi->GetActiveVolume().WorldId == view.worldId;
        state.SkyLight = DecideViewSkyLightKeyword(services, view, passKeywords);
    }
    // The Parallax steps debug view, per view. The variant cache keeps it off every material that
    // does not march (NarrowColorPassKeywords).
    state.ParallaxStepsView = services.Views().GetViewParallaxStepsView(view.id);
    return state;
}

bool WorldRenderNode::Initialize(std::string nodeId, std::string nodeJson, std::string* /*outError*/)
{
    m_Id = std::move(nodeId);
    m_Json = std::move(nodeJson);

    // colorResolveTarget is not parsed here: it is captured at blueprint-compile
    // time (RenderPipelineBlueprint::worldColorResolveTargetRef) and applied
    // per-view by RenderPipelineInstance::EnsureNodes.
    m_PassKeywords = ParseWorldPassKeywords(m_Json);

    return true;
}

void WorldRenderNode::DeclareForView(ViewDeclare& d)
{
    if (!d.ViewColor.IsValid() && !d.ViewDepth.IsValid())
        return;

    // Build the sorted transparent (Blend) draw set first so the opaque pass's
    // peel sees the active flag and drops those batches (T2). Empty-set early-out
    // costs nothing for views with no transparents.
    //
    // ONLY when this pipeline has the SortedTransparent node to drain it. The
    // drain relocated out of this node (S1), so a pipeline without that node
    // (debug-overlay / post-stack / preview / builtin-fallback / project-local
    // ForwardPlus copies) would peel Blend here and never draw it → vanish.
    // Skipping the build keeps the set inactive so the peel drops nothing and
    // Blend rides the batched path — same guard as PipelineHasTransmissivePass.
    if (d.PipelineHasSortedTransparentPass)
        d.Services.BuildSortedTransparentForView(d.View.id);

    // The pre-pass already applied the MSAA-off collapse onto ViewColor and
    // resolved the pipeline resolve target into ViewResolve; the arm does the
    // resolve three-way internally from these values.
    Engine::Renderer::RenderServices::WorldPassTargetsRG t{};
    t.Color = d.ViewColor;
    t.Depth = d.ViewDepth;
    t.Resolve = d.ViewResolve;
    t.BloomSampleDelta = d.ViewBloomSampleDelta;
    t.DepthResolved = d.ViewDepthResolved;
    // The contact shadows march the occluders' depth, which has no grass heads (DepthResolveNode).
    t.OccluderDepthResolved = d.ViewOccluderDepthResolved;
    // Screen-space GTAO, published by the AmbientOcclusion node earlier in the
    // graph; invalid when absent (the binder falls back to the no-occlusion default).
    t.GTAO = d.ResolveTexture(Names::View::GTAO);
    t.SkyBackdrop = d.ResolveTexture(Names::Res::SkyBackdrop);
    t.ResolveFromPipeline = d.ResolveFromPipeline;
    // Peel transmissive glass into the dedicated post-grab transmissive pass when this view has any
    // AND this pipeline actually has that pass; otherwise glass renders inline here via the env-cube
    // fallback (thumbnails, single-material previews, or any pipeline without the transmissive node)
    // instead of vanishing.
    const auto scope = (d.Services.HasTransmissionInView(d.View.id) && d.PipelineHasTransmissivePass)
                           ? Engine::Renderer::RenderServices::WorldPassDrawScope::OpaqueOnly
                           : Engine::Renderer::RenderServices::WorldPassDrawScope::All;
    Rendering::WorldPassViewState viewState = ReadWorldPassViewState(
        d.Services, d.View, m_PassKeywords,
        {.HeightFogParams = d.ResolveBuffer(Names::Res::HeightFogParams).IsValid(),
         .Gtao = t.GTAO.IsValid()});
    // The DDGI resolve's shading-normal history for this frame's world pass to
    // write (valid only on frames the resolve pass was declared).
    Rendering::RenderGraph::RGTexture shadingNormal{};
    if (viewState.DDGI)
    {
        if (auto* ddgi = d.Services.GetFeature<Engine::Renderer::DDGIProbeFeature>())
        {
            // Probe resolve: one compute pass per view, after the depth
            // prepass (it samples the 1-sample view depth), before this world
            // pass (which Reads its outputs). It carries the diffuse
            // irradiance and, with EnableGlossy, the two reflection lobes;
            // the forward consume has no gather of its own. Declares nothing
            // when the view cannot feed it (MSAA depth with no resolve).
            // Published for the graph's nodes.
            const auto viewParams = d.ResolveBuffer(Names::Res::ViewParams);
            Rendering::RenderGraph::RGTexture resolveRough{};
            Rendering::RenderGraph::RGTexture resolveGlossy{};
            Rendering::RenderGraph::RGTexture resolveIrradiance{};
            // For the DDGIVolume debug overlay ONLY. The overlay writes
            // display-referred [0,1] colours into the scene-linear irradiance
            // target, and the kernel divides them by this scale so they read
            // at about one display white under the view's exposure. Lighting
            // never sees it: with DebugView == None the kernel ignores the
            // value, and the resolved irradiance is not exposed here.
            const float viewExposureScale =
                d.Services.GetEffectivePostProcessSettings(d.View.id, d.View.worldId).Exposure;
            if (ddgi->DeclareGlossyResolveForView(
                    d.Frame, d.Services, viewParams.Buffer, viewParams.Offset, viewParams.Size,
                    d.ViewDepthResolved, d.RenderWidth, d.RenderHeight,
                    static_cast<uint32_t>(d.View.id), viewExposureScale,
                    d.PassName("DDGIGlossyResolve").c_str(), resolveRough, resolveGlossy,
                    resolveIrradiance, shadingNormal))
            {
                t.DDGIResolveRough = resolveRough;
                t.DDGIResolveGlossy = resolveGlossy;
                t.DDGIResolveIrradiance = resolveIrradiance;
                d.PublishTexture(Names::View::DDGIResolveRough, resolveRough);
                d.PublishTexture(Names::View::DDGIResolveGlossy, resolveGlossy);
                d.PublishTexture(Names::View::DDGIResolveIrradiance, resolveIrradiance);
            }
        }
        // The volume block tells every DDGI pass of the frame that the resolve is on, so a pass without
        // the resolve would read black probe light. Without it the pass keeps the environment sample.
        viewState.DDGI = t.HasDDGIResolve();
    }
    // Feature-owned MRT slices ride the world pass through the generic
    // extra-attachment list; each provider owns its targets and its keyword.
    // The DDGI resolve's shading-normal history is the normal slice when it
    // exists: the provider attaches location 1 alone when SSSR is inactive or
    // the view is multisampled, and all three slices when SSSR is active at 1x.
    const Rendering::MaterialKeyword slicesKeyword =
        ReflectionsProvider::ContributeWorldPassTargets(d, t, shadingNormal);
    viewState.Reflections = slicesKeyword == Rendering::MaterialKeyword::SSSRNormalRoughness;
    viewState.NormalRoughness = slicesKeyword == Rendering::MaterialKeyword::NormalRoughness;
    const Rendering::MaterialKeyword effectiveKeywords =
        Rendering::ComposeWorldPassViewKeywords(m_PassKeywords, viewState);
    if (shadingNormal.IsValid() && slicesKeyword != Rendering::MaterialKeyword::None)
    {
        if (auto* ddgi = d.Services.GetFeature<Engine::Renderer::DDGIProbeFeature>())
            ddgi->MarkGlossyResolveNormalWritten(static_cast<uint32_t>(d.View.id),
                                                 d.Frame.FrameIndex());
        d.Frame.MarkPersistentTextureInitialized(shadingNormal);
    }
    // A forward shader that reads the view's exposure (view_exposure.glsl) needs the metered scale:
    // the metering node declares after this pass, so materialize the view's exposure history now.
    // The pass then binds it by name and declares the read that orders it against the metering
    // write; without it the pass binds the zero fallback, the static scale.
    d.ResolveBuffer(Names::Res::ExposureHistory);
    const auto r = d.Services.AddWorldPassForView(d.Frame, d.View.id, t, effectiveKeywords, scope);
    // The thumbnail/readback contract: what the pass ACTUALLY wrote.
    if (r.EffectiveColor.IsValid())
        d.PublishTexture(Names::View::EffectiveColor, r.EffectiveColor);

    // The sorted transparent (Blend) drain moved to SortedTransparentNode
    // (transparency-scale S1): it must render after HZBBuild so the GPU cull can
    // test transparents against the current-frame opaque HZB. The set is still
    // BUILT above (BuildSortedTransparentForView) so the opaque peel drops those
    // batches; the relocated node reads it back and issues the draw.
}

void WorldRenderNode::RequestPipelinesAhead(const ViewPipelinesAhead& ahead)
{
    // The declare sets the view's keywords first: RecordPausedViewWarmKeys for a paused view, the
    // world pass declare for a live view. The screen-space shadow keyword
    // tells that the world pass of the live frame takes the mask, and the mask passes use their pipelines.
    const std::optional<MaterialKeyword> keywords =
        ahead.Services.Views().GetViewDeclaredWorldPassKeywords(ahead.View.id);
    if (keywords && HasKeyword(*keywords, MaterialKeyword::ScreenSpaceShadows))
        ahead.Services.RequestScreenSpaceShadowPipelines();
    // The world pass resolves a multisampled View.Color after its pass. A live view's world pass adds no
    // pass when it has nothing to draw or clear, and then the node publishes no View.EffectiveColor.
    // A paused view asks for its first live frame.
    if (ahead.View.worldPaused || ahead.PublishesTexture(Names::View::EffectiveColor))
        ahead.RequestMsaaColorResolvePipeline();
}

} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
