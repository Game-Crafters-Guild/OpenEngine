// Pipeline nodes that sample through a standard preset take the texture service's shared sampler, so the
// teardown of a pipeline's nodes leaves no sampler of theirs on the device.
// Part of RenderPipelineDeclareTests.
#include "Engine/Rendering/Pipeline/Nodes/AutoExposureNode.h"
#include "Engine/Rendering/Pipeline/Nodes/FidelityFXDofNode.h"
#include "Engine/Rendering/Pipeline/Nodes/RenderScaleUpscaleNode.h"
#include "Engine/Rendering/Pipeline/PipelineFrameResources.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/TextureService.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "SharedHeadlessDevice.h"
#include <gtest/gtest.h>
#include <memory>
#include <string_view>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Engine::Renderer::Pipeline;

TEST(RenderPipelineDeclareTests, ATeardownOfAPipelinesNodesLeavesNoSamplerOfTheirs)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    if (device->GetAPI() != GraphicsAPI::Vulkan)
        GTEST_SKIP() << "only the Vulkan device counts samplers (GetResourcePoolStats)";

    // The counter sees a sampler that is made. It lives to the end, so no deferred destroy moves the count.
    const size_t beforeControl = device->GetResourcePoolStats().liveSamplers;
    const SamplerHandle control = device->CreateSampler(SamplerDesc::PointClamp("SamplerTeardown.Control"));
    ASSERT_TRUE(control.IsValid());
    ASSERT_EQ(device->GetResourcePoolStats().liveSamplers, beforeControl + 1);

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device));
    rs.SetPackageAvailabilityQuery([](std::string_view) { return true; });
    {
        RenderGraph::RGResourcePool persistent(device);
        RenderGraph::RGTransientPool transient(device);
        RenderGraph::RGUploadRing ring(device, 2, 262144);
        RenderGraph::RGFrame frame(device, &persistent, &transient, &ring);
        RenderPipelineNodeRegistry registry;
        // The shared presets exist before the count, as they do after the first pipeline of a run.
        ASSERT_TRUE(rs.Textures().GetSampler(SamplerPreset::PointClamp).IsValid());
        ASSERT_TRUE(rs.Textures().GetSampler(SamplerPreset::LinearClamp).IsValid());
        // An earlier test on the shared device can leave a destroy queued. The wait below would retire it, so retire it first.
        device->WaitForIdle();
        const size_t baseline = device->GetResourcePoolStats().liveSamplers;

        // Each round is one pipeline: its nodes declare a frame, then the pipeline is torn down.
        constexpr int kPipelines = 3;
        for (int round = 0; round < kPipelines; ++round)
        {
            RenderPipelineInstance instance(rs, registry);
            const PipelineDeclareContext ctx{rs, frame, {}, 0.0f};
            Nodes::AutoExposureNode exposure;
            ASSERT_TRUE(exposure.Initialize(
                "AutoExposure", R"({"id":"AutoExposure","type":"AutoExposure","input":"SceneColor"})", nullptr));
            exposure.Declare(instance, ctx);
            Nodes::FidelityFXDofNode dof;
            ASSERT_TRUE(dof.Initialize("DoF", R"({"id":"DoF","type":"FidelityFXDepthOfField"})", nullptr));
            dof.Declare(instance, ctx);
        }
        device->WaitForIdle();
        EXPECT_EQ(device->GetResourcePoolStats().liveSamplers, baseline);
    }
    rs.Shutdown();
    device->DestroySampler(control);
}

namespace
{
TextureDesc SamplerTeardownTargetDesc(TextureFormat format, TextureUsage usage)
{
    TextureDesc d{};
    d.width = 64;
    d.height = 64;
    d.depth = 1;
    d.mipLevels = 1;
    d.arrayLayers = 1;
    d.sampleCount = 1;
    d.format = static_cast<uint32_t>(format);
    d.usage = static_cast<uint32_t>(usage);
    return d;
}

RenderPipelineBlueprint RenderScaleSplitBlueprint()
{
    RenderPipelineBlueprint bp;
    bp.pipelineName = "SamplerTeardownRenderScale";
    RenderPipelineBlueprint::Pass cross;
    cross.id = "RenderScaleUpscale";
    cross.type = "RenderScaleUpscale";
    cross.enabled = true;
    cross.perView = true;
    cross.passJson =
        R"({"id":"RenderScaleUpscale","type":"RenderScaleUpscale","input":"SceneColor","output":"PostTex"})";
    bp.passes.push_back(cross);
    bp.worldColorResolveTargetRef = "SceneColor";
    bp.resources.push_back({"SceneColor", R"({"kind":"texture","scope":"perView","format":"r16g16b16a16_float","extent":{"scale":[1,1]},"usage":["renderTarget","shaderResource"]})"});
    bp.resources.push_back({"PostTex", R"({"kind":"texture","scope":"perView","format":"r16g16b16a16_float","extent":{"basis":"output"},"usage":["renderTarget","shaderResource"]})"});
    return bp;
}

bool DeclaresPassNamed(const RenderGraph::RGGraph& graph, std::string_view part)
{
    for (size_t i = 0; i < graph.PassCount(); ++i)
    {
        const char* name = graph.PassName(static_cast<RenderGraph::RGPassId>(i));
        if (name != nullptr && std::string_view(name).find(part) != std::string_view::npos)
            return true;
    }
    return false;
}
} // namespace

// The depth upsample pass that a render scale node owns takes the shared sampler too.
TEST(RenderPipelineDeclareTests, ATeardownOfARenderScaleNodeLeavesNoDepthUpsampleSampler)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    if (device->GetAPI() != GraphicsAPI::Vulkan)
        GTEST_SKIP() << "only the Vulkan device counts samplers (GetResourcePoolStats)";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device));
    {
        RenderPipelineNodeRegistry registry;
        ASSERT_TRUE(registry.Register(
            "RenderScaleUpscale", [] { return std::make_unique<Nodes::RenderScaleUpscaleNode>(); }, true));
        const RenderPipelineBlueprint bp = RenderScaleSplitBlueprint();
        // The view draws below its output size, so the node upsamples the depth.
        rs.Views().SetViewRenderScale(7u, 0.76f);
        RenderGraph::RGResourcePool persistent(device);
        RenderGraph::RGTransientPool transient(device);
        RenderGraph::RGUploadRing ring(device, 2, 262144);
        const TextureDesc colorDesc = SamplerTeardownTargetDesc(
            TextureFormat::RGBA8_UNORM, TextureUsage::RenderTarget | TextureUsage::ShaderResource);
        const TextureDesc depthDesc = SamplerTeardownTargetDesc(
            TextureFormat::D32_FLOAT, TextureUsage::DepthStencil | TextureUsage::ShaderResource);
        Rendering::ViewDesc view{};
        view.id = 7u;
        view.renderLayerMask = Rendering::RenderLayerMask{1u};
        const std::vector<Rendering::ViewDesc> views = {view};

        // Round 0 is not counted: it makes what the services make once per run.
        constexpr int kPipelines = 4;
        size_t baseline = 0;
        for (int round = 0; round < kPipelines; ++round)
        {
            SCOPED_TRACE(round);
            {
                RenderPipelineInstance instance(rs, registry);
                instance.SetBlueprint(bp);
                RenderGraph::RGFrame frame(device, &persistent, &transient, &ring);
                frame.BeginFrame(static_cast<uint64_t>(round));
                const RenderGraph::RGTexture color = frame.ImportPersistentTexture("SamplerTeardown.Color", colorDesc);
                const RenderGraph::RGTexture depth = frame.ImportPersistentTexture("SamplerTeardown.Depth", depthDesc);
                const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{7u, color, depth, {}}};
                instance.Declare(frame, targets, views);
                ASSERT_TRUE(DeclaresPassNamed(frame.Graph(), "RenderScaleDepthUpsample"))
                    << "positive control: the node must load and declare its depth upsample pass";
            }
            device->WaitForIdle();
            if (round == 0)
                baseline = device->GetResourcePoolStats().liveSamplers;
        }
        EXPECT_EQ(device->GetResourcePoolStats().liveSamplers, baseline);
    }
    rs.Shutdown();
}
