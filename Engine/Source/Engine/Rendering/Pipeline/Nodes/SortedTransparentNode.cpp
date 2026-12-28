#include "Engine/Rendering/Pipeline/Nodes/SortedTransparentNode.h"

#include "Engine/Rendering/Pipeline/ForwardFogKeywords.h"
#include "Engine/Rendering/Pipeline/Nodes/WorldRenderNode.h" // ParseWorldPassKeywords
#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/RenderServices.h"

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{
using namespace ::GameEngine::Rendering;

bool SortedTransparentNode::Initialize(std::string nodeId, std::string nodeJson, std::string* /*outError*/)
{
    m_Id = std::move(nodeId);
    m_Json = std::move(nodeJson);
    // Same keyword source as WorldRenderNode so the drained variant matches the
    // world pass. Instanced STAYS (S2): the run draws fetch per-record data
    // through the GE_INSTANCED buffer-reference path.
    m_PassKeywords = ParseWorldPassKeywords(m_Json);
    return true;
}

Rendering::MaterialKeyword SortedTransparentNode::DrainKeywords(RenderServices& services,
                                                                const Rendering::ViewDesc& view,
                                                                Rendering::MaterialKeyword heightFog) const
{
    return m_PassKeywords | heightFog | DecideViewSkyLightKeyword(services, view, m_PassKeywords);
}

void SortedTransparentNode::RequestPipelinesAhead(const ViewPipelinesAhead& ahead)
{
    // The gate of BuildSortedTransparentForView: without device addresses the world pass draws the blends.
    if (!ahead.View.worldPaused || !ahead.Services.GetDevice()->GetCapabilities().supportsBufferDeviceAddress)
        return;
    // The drain writes the world pass's own targets.
    const std::optional<PipelineFormatKey> formats = ahead.WorldColorTargetsKey();
    if (!formats)
        return;
    const PostProcessSettings& settings =
        ahead.Services.GetEffectivePostProcessSettings(ahead.View.id, ahead.View.worldId);
    ahead.Services.Views().PerView(ahead.View.id).SortedPassKey = {
        *formats, DrainKeywords(ahead.Services, ahead.View,
                                HeightFogKeyword(settings, ahead.PublishesBuffer(Names::Res::HeightFogParams)))};
}

void SortedTransparentNode::DeclareForView(ViewDeclare& d)
{
    if (!d.ViewColor.IsValid() && !d.ViewDepth.IsValid())
        return;

    // WorldRenderNode built the sorted set earlier in the frame (before its
    // opaque peel). If the sort did not engage for this view (no
    // order-dependent Blend in sight), Active is false and the Blend draws
    // rode the batched path — nothing to drain here. The drain itself
    // re-checks under the same frame guard.
    if (!d.Services.IsSortedTransparentActive(d.View.id))
        return;

    // The drain writes the world pass's own MSAA color and depth, and resolves into SceneColor again. The world
    // pass drew both occlusion phases, so the transparents blend over the whole opaque scene.
    Engine::Renderer::RenderServices::WorldPassTargetsRG t{};
    t.Color = d.ViewColor;
    t.Depth = d.ViewDepth;
    t.Resolve = d.ViewResolve;
    t.BloomSampleDelta = d.ViewBloomSampleDelta;
    t.DepthResolved = d.ViewDepthResolved;
    t.GTAO = d.ResolveTexture(Names::View::GTAO);
    t.SkyBackdrop = d.ResolveTexture(Names::Res::SkyBackdrop);
    t.ResolveFromPipeline = d.ResolveFromPipeline;

    // These transparents draw before the volumetric fog composite, which fogs them by the opaque
    // depth behind them; the height fog they take in their own shaders.
    d.Services.AddSortedTransparentDrainForView(d.Frame, d.View.id, t,
                                                DrainKeywords(d.Services, d.View, HeightFogPassKeyword(d)));
}

} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
