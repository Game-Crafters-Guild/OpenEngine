#pragma once

#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"

#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"

#include <memory>
#include <string>

// Explicit imports from the Rendering module (CodingStyle: no namespace-scope using-directives in headers).
namespace GameEngine::Engine::Renderer
{
using ::GameEngine::Rendering::ComputePipelineId;
using ::GameEngine::Rendering::DescriptorSetLayoutDesc;
using ::GameEngine::Rendering::SamplerHandle;
using ::GameEngine::Rendering::ShaderMeta;
} // namespace GameEngine::Engine::Renderer

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{
// Produces View.DepthResolved — always a single-sample R32F texture — so
// every depth-sampling consumer can use plain sampler2D with a sampled read.
//
// When sampleCount > 1 runs depth_resolve.comp (sampler2DMS → image2D R32F).
// When sampleCount == 1 runs depth_copy.comp (sampler2D D32 → image2D R32F).
//
// Must appear after DepthPrepass, after ScatterB in a pipeline that culls by occlusion (its depth recover
// completes the depth this node copies), and before any depth-sampling node.
//
// The instance that publishes View.DepthResolved also publishes View.OccluderDepthResolved, the
// depth GTAO and the world pass's contact shadows read. When the view has non-occluding prepass
// heads (grass), it copies the depth twice around the non-occluding prepass
// (RenderServices::AddWorldNonOccludingDepthPrepassForView):
//   - View.OccluderDepthResolved: taken before the heads draw, so the blades neither occlude nor
//     darken GTAO and the contact shadows;
//   - View.DepthResolved: taken after them, so every other reader (the ocean surface and its
//     underwater composite, the fogs, SSR, the transparents) sees the depth the colour shows. A
//     reader that decides visibility from this depth would otherwise draw over the blades.
// The occlusion pyramid reads neither copy: phase B of the cull needs it before the view depth is complete, so
// HZBBuildNode draws the heads on a copy of its own.
// Without heads it copies once and publishes that copy under both names. When a world draw writes its
// own depth in the colour pass instead (opaque grass, which has no prepass head by default), the
// pipeline has it copy the depth once more after that pass (RetakeAfterColourPass).
//
// JSON shape (schemaVersion 2):
// {
//   "id": "DepthResolve",
//   "type": "DepthResolve",
//   "enabled": true,
//   "output": "View.DepthResolved",   // optional blackboard key to publish
//   "poolName": "Pipeline.DepthResolved.View" // optional persistent-pool prefix
// }
//
// A second instance placed AFTER the ocean surface (with a distinct output/pool)
// gives a depth that includes transparent water, which the volumetric fog needs
// so it fogs the ocean by the water's own distance rather than the sky behind it.
// A second instance takes no copy when no pass declared since the last copy wrote the view depth:
// it publishes that copy under its own output.
class DepthResolveNode final : public IRenderPipelineNode
{
  public:
    ~DepthResolveNode() override;
    const char* GetTypeName() const override { return "DepthResolve"; }

    bool Initialize(std::string nodeId, std::string nodeJson, std::string* outError) override;
    void Declare(RenderPipelineInstance& instance, const PipelineDeclareContext& ctx) override;
    void DeclareForView(ViewDeclare& d) override;
    // Asks for the copy or the MSAA resolve that DeclareForView binds for the view's depth.
    void RequestPipelinesAhead(const ViewPipelinesAhead& ahead) override;

    // Asks the device for the pipeline that DeclareForView binds for a view depth with
    // `depthSampleCount` samples. The build runs off the calling thread.
    void RequestPipeline(IDevice& device, uint32_t depthSampleCount);

    // True for the instance that publishes View.DepthResolved.
    bool PublishesSceneDepth() const { return m_OutputKey == Names::View::DepthResolved; }

    // Copies the view depth again after the opaque colour pass and publishes it as View.DepthResolved, when a
    // world draw of the view wrote its own depth in that pass (opaque grass without a prepass head). The
    // pipeline calls it after its last WorldRender node, so every later reader sees what the colour pass drew.
    void RetakeAfterColourPass(ViewDeclare& d);

  private:
    void LoadShaders(IDevice* device);
    // The persistent single-sample R32F target one copy writes (pool name `poolName`), sized w x h.
    Rendering::RenderGraph::RGTexture ImportResolveTarget(ViewDeclare& d, const std::string& poolName,
                                                          uint32_t width, uint32_t height) const;
    // Declares one copy of `depth` into `target` (resolve when `depth` is multisampled).
    Rendering::RenderGraph::RGPass DeclareResolvePass(ViewDeclare& d, const char* passName,
                                                      Rendering::RenderGraph::RGTexture depth,
                                                      Rendering::RenderGraph::RGTexture target, uint32_t width,
                                                      uint32_t height);
    void RecordResolve(Rendering::RenderGraph::RGContext& ctx, Rendering::RenderGraph::RGTexture depth,
                       Rendering::RenderGraph::RGTexture target, uint32_t width, uint32_t height) const;

    std::string m_Id;
    std::string m_OutputKey = Names::View::DepthResolved;
    std::string m_PoolPrefix = "Pipeline.DepthResolved.View";

    // The device that made m_Sampler; the destructor gives the sampler back to it.
    IDevice* m_Device = nullptr;
    bool m_LoadAttempted = false;

    // depth_resolve.comp — sampler2DMS input (MSAA path)
    ComputePipelineId m_ResolvePipelineId{};
    std::unique_ptr<ShaderMeta> m_ResolveMeta;
    DescriptorSetLayoutDesc m_ResolveSet0Layout{};

    // depth_copy.comp — sampler2D input (1-sample path)
    ComputePipelineId m_CopyPipelineId{};
    std::unique_ptr<ShaderMeta> m_CopyMeta;
    DescriptorSetLayoutDesc m_CopySet0Layout{};

    SamplerHandle m_Sampler{};
};

// Sets `resolve` up as the copy published as View.DepthResolvedPostOcean: the view depth after
// every world depth writer (forward draws that write their own depth, the water).
// The ocean surface step declares it after the water; the reflections and the fog declare it
// through DeclarePostWorldDepth, so a view copies that depth at most once per frame.
void InitializePostWorldDepthResolve(DepthResolveNode& resolve, std::string nodeId);

// View.DepthResolvedPostOcean for this view: the copy an earlier node published this frame, else
// the copy `resolve` (set up by InitializePostWorldDepthResolve) declares here. Invalid only when
// the view has no depth to copy.
Rendering::RenderGraph::RGTexture DeclarePostWorldDepth(ViewDeclare& d, DepthResolveNode& resolve);

// The scene's depth for a step that reads it after the world: View.DepthResolvedPostOcean where a
// node published it this frame, else View.DepthResolved. Declares no pass.
Rendering::RenderGraph::RGTexture ResolveSceneDepth(ViewDeclare& d);
} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
