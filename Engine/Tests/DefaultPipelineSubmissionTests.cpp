// The submissions of the shipped default pipeline in a steady frame, on a device with a separate compute queue.
// A compute pass that splits the graphics work again changes the count, and the failure lists each submission
// with its passes. Part of RenderPipelineDeclareTests.
#include "Assets/RenderPipelineAsset.h"
#include "CBTTerrainECS/Systems/RegisterCBTSystems.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Mathematics/Matrix4x4.h"
#include "Ocean/Systems/RegisterOceanSystems.h"
#include "RGPassQuery.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "ScopedPipelineFrame.h"
#include "SharedHeadlessDevice.h"
#include "TerrainECS/Systems/RegisterTerrainSystems.h"
#include "TerrainGrass/RegisterTerrainGrass.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Engine::Renderer::Pipeline;
namespace RGQuery = GameEngine::Testing::RGQuery;

namespace
{
// Frames before the measured one: the first frames bake look-up tables and fill histories.
constexpr uint64_t kWarmupFrames = 8;
// The submissions of a steady frame of the shipped default pipeline with one draw and a shadow-casting sun, with
// bloom off or on. No compute run of that frame both asks for the compute queue and has graphics work beside it.
constexpr size_t kSteadyFrameSubmissions = 1;

struct FramePools
{
    RenderGraph::RGResourcePool Persistent;
    RenderGraph::RGTransientPool Transient;
    RenderGraph::RGUploadRing Ring;
    explicit FramePools(IDevice* device) : Persistent(device), Transient(device), Ring(device, 2, 1u << 20) {}
};

TextureDesc ViewTargetDesc(TextureFormat format, TextureUsage usage)
{
    TextureDesc d{};
    d.width = 256;
    d.height = 144;
    d.depth = 1;
    d.mipLevels = 1;
    d.arrayLayers = 1;
    d.sampleCount = 1;
    d.format = static_cast<uint32_t>(format);
    d.usage = static_cast<uint32_t>(usage | TextureUsage::ShaderResource);
    return d;
}

RenderPipelineBlueprint CompileShippedDefaultPipeline(RenderPipelineNodeRegistry& registry)
{
    TerrainECS::RegisterTerrainPipelineNodes(registry);
    CBTTerrainECS::RegisterCBTPipelineNodes(registry);
    TerrainGrass::RegisterTerrainGrassPipelineNodes(registry);
    Ocean::RegisterOceanPipelineNodes(registry);
    const std::filesystem::path path =
        std::filesystem::path(GE_RENDERER_REPO_ROOT) / "Engine/Assets/RenderPipelines/ForwardPlus.rendergraph";
    std::ifstream in(path, std::ios::binary);
    EXPECT_TRUE(in.is_open()) << path;
    const Vector<uint8> bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    RenderPipelineAsset asset(GUID::Null(), path);
    EXPECT_TRUE(asset.LoadFromData(bytes));
    RenderPipelineCompiler compiler;
    return compiler.Compile(asset, registry);
}

std::string PassNameOf(const RenderGraph::RGGraph& graph, RenderGraph::RGPassId pass)
{
    const char* name = graph.PassName(pass);
    return name ? name : "(unnamed)";
}

// One line per submission: its queue, the pass that asked for the compute queue, and its passes.
std::string DescribeSubmissions(const RenderGraph::RGGraph& graph)
{
    std::string text;
    for (size_t s = 0; s < graph.Submissions().size(); ++s)
    {
        const RenderGraph::RGSubmission& submission = graph.Submissions()[s];
        text += "\n  " + std::to_string(s) + " " + RenderGraph::RGQueueName(submission.Queue);
        if (submission.AsyncComputeRequester != RenderGraph::kInvalidId)
            text += " asked by " + PassNameOf(graph, submission.AsyncComputeRequester);
        text += ":";
        for (uint32_t i = 0; i < submission.ScheduledCount; ++i)
            text += " " + PassNameOf(graph, graph.ScheduledOrder()[submission.ScheduledFirst + i]);
    }
    return text;
}

// One forward draw with its depth prepass head, a shadow-casting sun and contact shadows: the frame then declares
// the world, shadow and contact-shadow passes beside the pipeline's compute passes.
void SubmitFrameContent(RenderServices& services, ViewId viewId)
{
    const DrawCommand head{};
    services.EmitForwardCommand(viewId, DrawCommand{}, ForwardDrawDepth::Prepass, &head);
    ExtractedLight sun{};
    sun.type = Components::LightType::Directional;
    sun.castsShadows = 1;
    sun.castsLight = 1;
    sun.directionWS[0] = 0.48f;
    sun.directionWS[1] = -0.6f;
    sun.directionWS[2] = 0.64f;
    services.SubmitLight(0u, sun);
    ResolvedShadowSettings contactShadows{};
    contactShadows.HasOverride = true;
    contactShadows.ScreenSpaceShadows = true;
    services.SetWorldShadowSettings(0u, contactShadows);
}

void EmitShadowCaster(DepthEmitContext& context, DepthPassType passType)
{
    if (passType == DepthPassType::ShadowCascade)
        context.Services->EmitDepthCommand(context.ViewId, passType, DrawCommand{});
}

// What the last frame of RunSteadyFrame scheduled and submitted.
struct SteadyFrame
{
    size_t Submissions = 0;
    uint32_t SubmissionsMade = 0;
    uint32_t ComputePasses = 0;
    // Compute submissions that name no pass that asked for the compute queue.
    uint32_t ComputeSubmissionsWithoutRequester = 0;
    std::vector<std::string> ScheduledPasses;
    std::string Description;
};

// Runs warm frames of the shipped default pipeline with the view's post-process settings `settings` and returns
// what the last frame scheduled and submitted.
SteadyFrame RunSteadyFrame(IDevice* device, const PostProcessSettings& settings)
{
    SteadyFrame result;
    RenderServices services;
    EXPECT_TRUE(services.Initialize(device));
    {
        RenderPipelineNodeRegistry* registry = services.Spine().GetPipelineNodeRegistry();
        EXPECT_NE(registry, nullptr);
        if (!registry)
            return result;
        RenderPipelineBlueprint blueprint = CompileShippedDefaultPipeline(*registry);
        EXPECT_FALSE(blueprint.HasErrors());
        services.Spine().SetActiveRenderPipelineBlueprint(std::move(blueprint));

        const CameraId cameraId = services.Views().AllocateCamera("SubmissionCam");
        CameraData camera{};
        camera.view = Mathematics::Matrix4x4::Identity();
        camera.proj = Mathematics::Matrix4x4::Identity();
        camera.viewProj = Mathematics::Matrix4x4::Identity();
        SetCameraEye(camera, Mathematics::WorldPosition{0.0, 2.0, -5.0});
        services.Views().SetCameraData(cameraId, camera, Rendering::CameraRanges{0.1f, 500.0f});
        const ViewId viewId = services.Views().AllocateView("SubmissionView", cameraId, Rendering::ViewPurpose::Game);
        services.Views().SetViewRenderLayerMask(viewId, Rendering::RenderLayerMask::Default());
        Rendering::ViewClearConfig clear{};
        clear.clearColor = true;
        clear.clearDepth = true;
        services.Views().SetViewTargets(viewId, 0, 0, 0, clear);
        services.Views().SetViewPostProcessOverride(viewId, settings);
        const ScopedSubscription casters = services.RegisterDepthEmit(EmitShadowCaster);

        FramePools pools(device);
        RenderGraph::RGFrame frame(device, &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.SetPhysicalQueueMap(RenderGraph::RGFrame::kIdentityQueueMap);
        GameEngine::Testing::ScopedPipelineFrame registration(services.Spine(), frame);
        for (uint64_t frameIndex = 1; frameIndex <= kWarmupFrames + 1; ++frameIndex)
        {
            services.BeginWorldDrawFrame();
            SubmitFrameContent(services, viewId);
            frame.BeginFrame(frameIndex);
            const RenderGraph::RGTexture color = frame.ImportPersistentTexture(
                "Submissions.Color", ViewTargetDesc(TextureFormat::RGBA8_UNORM, TextureUsage::RenderTarget));
            const RenderGraph::RGTexture depth = frame.ImportPersistentTexture(
                "Submissions.Depth", ViewTargetDesc(TextureFormat::D32_FLOAT, TextureUsage::DepthStencil));
            const ViewTargetsRG viewTargets{viewId, color, depth, {}};
            RenderServices::FrameGraphBuildParamsRG buildParams{};
            buildParams.ViewTargets = std::span<const ViewTargetsRG>(&viewTargets, 1u);
            services.Spine().BuildFrameGraph(frame, buildParams);
            frame.MarkOutput(color);
            frame.Execute();
            device->WaitForIdle();
        }

        const RenderGraph::RGGraph& graph = frame.Graph();
        for (const RenderGraph::RGPassId pass : graph.ScheduledOrder())
        {
            result.ComputePasses += graph.PassQueue(pass) == RenderGraph::RGQueue::Compute ? 1u : 0u;
            result.ScheduledPasses.push_back(PassNameOf(graph, pass));
        }
        for (const RenderGraph::RGSubmission& submission : graph.Submissions())
            if (submission.Queue == RenderGraph::RGQueue::Compute &&
                submission.AsyncComputeRequester == RenderGraph::kInvalidId)
                ++result.ComputeSubmissionsWithoutRequester;
        result.Submissions = graph.Submissions().size();
        result.SubmissionsMade = frame.Stats().SubmissionsMade;
        result.Description = DescribeSubmissions(graph);
    }
    device->WaitForIdle();
    services.Shutdown();
    return result;
}

// True when the frame scheduled a pass of the node `node` (a name segment, RGQuery::Family).
bool Schedules(const SteadyFrame& frame, std::string_view node)
{
    return std::any_of(frame.ScheduledPasses.begin(), frame.ScheduledPasses.end(),
                       [node](const std::string& pass) { return RGQuery::Matches(pass, RGQuery::Family{node}); });
}
} // namespace

// A steady frame of the shipped default pipeline makes the pinned number of submissions, and each submission
// on the compute queue names the pass that asked for it.
TEST(DefaultPipelineSubmissions, SteadyFrameMakesThePinnedNumberOfSubmissions)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    if (device->GetComputeQueueFamilyIndex() == device->GetGraphicsQueueFamilyIndex())
        GTEST_SKIP() << "No separate compute queue family: every pass runs in one submission";

    const SteadyFrame frame = RunSteadyFrame(device, PostProcessSettings{});
    ASSERT_GT(frame.ComputePasses, 0u) << "the frame schedules no compute pass; the check is void" << frame.Description;
    EXPECT_EQ(frame.Submissions, kSteadyFrameSubmissions) << frame.Description;
    EXPECT_EQ(frame.SubmissionsMade, frame.Submissions);
    EXPECT_EQ(frame.ComputeSubmissionsWithoutRequester, 0u) << frame.Description;
}

// The bloom and scattering bright passes run on the graphics queue: a steady frame with bloom on, and with bloom
// and scattering on, makes as many submissions as the frame with bloom off.
TEST(DefaultPipelineSubmissions, SteadyFrameWithBloomAndScatteringMakesTheSameSubmissions)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    if (device->GetComputeQueueFamilyIndex() == device->GetGraphicsQueueFamilyIndex())
        GTEST_SKIP() << "No separate compute queue family: every pass runs in one submission";

    PostProcessSettings bloom{};
    bloom.BloomIntensity = 1.0f;
    const SteadyFrame bloomFrame = RunSteadyFrame(device, bloom);
    ASSERT_TRUE(Schedules(bloomFrame, "BloomThreshold")) << "bloom is off; the check is void" << bloomFrame.Description;
    EXPECT_EQ(bloomFrame.Submissions, kSteadyFrameSubmissions) << bloomFrame.Description;

    PostProcessSettings bloomAndScattering = bloom;
    bloomAndScattering.BloomScatteringAmount = 0.5f;
    const SteadyFrame scatteringFrame = RunSteadyFrame(device, bloomAndScattering);
    ASSERT_TRUE(Schedules(scatteringFrame, "ScatteringThreshold"))
        << "scattering is off; the check is void" << scatteringFrame.Description;
    EXPECT_EQ(scatteringFrame.Submissions, kSteadyFrameSubmissions) << scatteringFrame.Description;
}
