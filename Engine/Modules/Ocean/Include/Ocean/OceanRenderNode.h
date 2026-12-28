#pragma once

#include "Engine/Rendering/Pipeline/Nodes/DepthResolveNode.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Ocean/OceanUnderwater.h"

#include <string>

namespace GameEngine::Ocean
{

class OceanRenderFeature;

// Per-view pipeline node for the ocean. Ensures the OceanRenderFeature and its
// forward contributor exist; from the FFT phase onward it also schedules the
// wave-simulation compute passes. The actual surface draw is injected into the
// world forward pass by OceanForwardContributor.
//
// Configured via .rendergraph JSON: { "type": "OceanRender", "enabled": true }
class OceanRenderNode final : public Engine::Renderer::Pipeline::IRenderPipelineNode
{
public:
    ~OceanRenderNode() override;

    const char* GetTypeName() const override { return "OceanRender"; }

    bool Initialize(std::string nodeId, std::string nodeJson, std::string* outError) override;
    void Declare(Engine::Renderer::Pipeline::RenderPipelineInstance& instance,
                 const Engine::Renderer::Pipeline::PipelineDeclareContext& ctx) override;
    void DeclareForView(Engine::Renderer::Pipeline::ViewDeclare& d) override;
    void RequestPipelinesAhead(const Engine::Renderer::Pipeline::ViewPipelinesAhead& ahead) override;

private:
    std::string m_Id;
    std::string m_Json;
    // A second instance of this node placed AFTER the World node (id contains
    // "Underwater") only declares the submerged fullscreen overlay — it must run
    // post-world to read the fully-drawn scene colour. The pre-world instance does
    // all the setup/sims and records the submersion depth on the feature.
    bool m_UnderwaterMode = false;
    // Reused every frame by the post-world instance for the underwater pass.
    OceanUnderwaterPortalData m_PortalData;
    // The post-world instance, which draws the surface, resolves the view depth once right after
    // the surface pass and publishes it as View.DepthResolvedPostOcean: the view depth after the
    // world and the water, which the volumetric fog (the water's own distance) and the
    // auto-exposure meter (the sea is scene, not sky) read. Declared only on frames the surface
    // draws for the view; on other frames the fog, when it runs, takes the same resolve itself.
    Engine::Renderer::Pipeline::Nodes::DepthResolveNode m_PostOceanDepthResolve;
    // The surface writes the view depth and samples the scene depth. When no depth resolve node ran
    // before it, this copy of the view depth, taken just before the surface pass, is what it samples.
    Engine::Renderer::Pipeline::Nodes::DepthResolveNode m_PreSurfaceDepthCopy;
    std::string m_PreSurfaceDepthKey;

    // The scene depth the surface pass samples: the view's resolved depth, or the copy above when the
    // resolved depth is the depth attachment itself. The pass must not sample what it writes.
    ::GameEngine::Rendering::RenderGraph::RGTexture SurfaceSceneDepth(Engine::Renderer::Pipeline::ViewDeclare& d);
    // Asks for the copies before and after the surface pass. Both use one pipeline of the same content.
    void RequestDepthCopyPipelines(::GameEngine::Rendering::IDevice& device, uint32_t depthSampleCount);
    // Whether a view with `camera` draws the underwater look: a submerged one does, and a dry one with an
    // underwater portal on screen. Fills m_PortalData for the camera.
    bool DrawsUnderwaterLook(const OceanRenderFeature& feature, const ::GameEngine::Rendering::CameraData& camera,
                             bool submerged);
};

} // namespace GameEngine::Ocean
