#include "Engine/Rendering/Pipeline/Nodes/VolumetricFogNode.h"

#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/VolumetricFogRenderer.h"
#include "Logger/Logger.h"

#include <nlohmann/json.hpp>

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{
using namespace ::GameEngine::Rendering;

bool VolumetricFogNode::Initialize(std::string nodeId, std::string nodeJson, std::string* outError)
{
    m_Id = std::move(nodeId);
    m_Json = std::move(nodeJson);

    try
    {
        auto j = nlohmann::json::parse(m_Json);
        if (j.is_object() && j.contains("output") && j["output"].is_string())
            m_OutputRef = j["output"].get<std::string>();
    }
    catch (const std::exception& e)
    {
        if (outError)
            *outError = std::string("VolumetricFogNode JSON parse error: ") + e.what();
        return false;
    }

    InitializePostWorldDepthResolve(m_PostWorldDepthResolve, "VolumetricFog.PostWorldDepthResolve");
    return true;
}

void VolumetricFogNode::Declare(RenderPipelineInstance& instance,
                                const PipelineDeclareContext& ctx)
{
    RenderServices& services = instance.GetRenderServices();
    auto& feature = services.EnsureFeature<VolumetricFogRenderer>(services.Views());
    auto* device = services.GetDevice();
    if (!feature.IsInitialized() && !feature.InitializeFailed() && device)
    {
        if (!feature.Initialize(device))
            LOG_WARNING("VolumetricFogNode: failed to initialize VolumetricFogRenderer; "
                        "volumetric fog stays inactive this session");
    }
    m_PostWorldDepthResolve.Declare(instance, ctx);
}

void VolumetricFogNode::DeclareForView(ViewDeclare& d)
{
    // Gates verbatim at declaration: depth valid, output resolves, feature
    // initialized, settings derived ONCE. A disabled view resets history and
    // declares nothing (the pool ages out).
    if (!d.ViewDepth.IsValid())
        return;

    RenderGraph::RGTexture sceneColor = d.ResolveTexture(m_OutputRef);
    if (!sceneColor.IsValid())
        sceneColor = d.ViewResolve.IsValid() ? d.ViewResolve : d.ViewColor;
    if (!sceneColor.IsValid())
        return;

    auto* feature = d.Services.GetFeature<VolumetricFogRenderer>();
    if (!feature || !feature->IsInitialized())
        return;

    const auto& pp = d.Services.GetEffectivePostProcessSettings(d.View.id, d.View.worldId);
    // The local volume list moves out and back, so it keeps its storage across views and frames.
    std::vector<VolumetricFogLocalVolume> localVolumes = std::move(m_Settings.localVolumes);
    m_Settings = ToVolumetricFogSettings(pp);
    const auto effectiveVolumes = d.Services.GetEffectiveVolumetricFogVolumes(d.View.id, d.View.worldId);
    localVolumes.assign(effectiveVolumes.begin(), effectiveVolumes.end());
    m_Settings.localVolumes = std::move(localVolumes);
    VolumetricFogSettings& settings = m_Settings;
    if (!settings.localVolumes.empty() && !settings.isGlobal)
    {
        settings.density = 0.0f;
        settings.isGlobal = true;
    }
    settings.enabled = DrawsVolumetricFog(pp, !settings.localVolumes.empty());
    feature->SetSettings(d.View.id, settings);
    if (!settings.enabled)
    {
        feature->ResetHistory(d.View.id);
        return;
    }

    // EFFECTIVE depth: the view depth after the world and the water. The ocean surface step
    // publishes it when the water draws (the fog then uses the water's own distance, not the sky
    // behind the transparent ocean), and the reflections when they trace; otherwise resolve it
    // here, after every world depth writer, so fragments written after the prepass copy are not
    // fogged as the far plane. Fall back to the early resolved depth, then the raw view depth.
    RenderGraph::RGTexture depthForFog = DeclarePostWorldDepth(d, m_PostWorldDepthResolve);
    if (!depthForFog.IsValid())
        depthForFog = d.ViewDepthResolved.IsValid() ? d.ViewDepthResolved : d.ViewDepth;
    feature->DeclareForView(d, sceneColor, depthForFog);
}

} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
