// The two programs of the ocean surface (Ocean::OceanSurfaceProgram). A sea without holes draws the program with no
// fragment kill, so the depth test removes the sea under the land before its fragments run. The program that a hole
// needs is built ahead, and the surface draws the other one until it is.
// Part of RenderPipelineDeclareTests.
#include "AssetCore/GUID.h"
#include "Engine/Rendering/DrawCommand.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/Pipeline/Nodes/DepthResolveNode.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/RenderServices.h"
#include "FramePools.h"
#include "HeldPipelineBuilds.h"
#include "Mathematics/Matrix4x4.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Ocean/OceanClipSim.h"
#include "Ocean/OceanRenderFeature.h"
#include "Ocean/OceanRenderNode.h"
#include "Ocean/OceanSurfaceMaterial.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/QueryPool.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/ReverseZ.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "SharedHeadlessDevice.h"
#include "StagedTestPaths.h"
#include "TestCameraEye.h"
#include "TestDeviceHelper.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Engine::Renderer::Pipeline;
using GameEngine::Ocean::OceanSurfaceProgram;

namespace
{
constexpr uint32_t kTargetSize = 64;
constexpr uint32_t kRingSlots = 2;
constexpr uint64_t kRingSlotBytes = 262144;

// What stands in front of the sea: nothing, or a fence whose pickets fill every second pair of pixel columns.
// The two fences hide each other's gaps. A pair of columns is as wide as a shading quad, so no quad is half hidden.
enum class Fence
{
    None,
    EvenPairs,
    OddPairs,
};

TextureDesc TargetDesc(TextureFormat format, TextureUsage attachment, uint32_t samples)
{
    TextureDesc d{};
    d.width = kTargetSize;
    d.height = kTargetSize;
    d.depth = 1;
    d.mipLevels = 1;
    d.arrayLayers = 1;
    d.sampleCount = samples;
    d.format = static_cast<uint32_t>(format);
    d.usage = static_cast<uint32_t>(attachment | TextureUsage::ShaderResource);
    return d;
}

RenderPipelineBlueprint::Pass Step(const char* id, const char* type, const char* json)
{
    RenderPipelineBlueprint::Pass p;
    p.id = id;
    p.type = type;
    p.enabled = true;
    p.perView = true;
    p.passJson = json;
    return p;
}

// A full-screen draw that writes the depth of `fence` (reverse-Z: a picket at the near plane, a gap at the far
// clear) into every sample.
PipelineHandle CreateFencePipeline(IDevice& device, Fence fence, uint32_t samples, std::string& why)
{
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("ge_ocean_fence_probe_" + GUID::Generate().ToString());
    ShaderProgramCompileRequest request{};
    request.debugName = "OceanFenceProbe";
    request.baseDirectory = root;
    request.cacheRoot = root / ".Cache" / "Shaders";
    ShaderStageCompileSpec vertex{};
    vertex.stage = "vs";
    vertex.sourcePath = root / "ocean_fence_probe.vert";
    vertex.inlineSource = R"(#version 450
void main()
{
    const vec2 p[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
    gl_Position = vec4(p[gl_VertexIndex], 0.0, 1.0);
}
)";
    ShaderStageCompileSpec fragment{};
    fragment.stage = "fs";
    fragment.sourcePath = root / "ocean_fence_probe.frag";
    const std::string picket = fence == Fence::None        ? "false"
                               : fence == Fence::EvenPairs ? "(int(gl_FragCoord.x) / 2) % 2 == 0"
                                                           : "(int(gl_FragCoord.x) / 2) % 2 == 1";
    fragment.inlineSource = "#version 450\nvoid main()\n{\n    gl_FragDepth = " + picket + " ? 1.0 : 0.0;\n}\n";
    request.stages = {vertex, fragment};
    ShaderProgramCompileResult result{};
    std::string error;
    const bool compiled = ShaderCompileService::CompileProgramToCache(request, ShaderSourceKind::SpirV, result, &error);
    std::error_code ec;
    fs::remove_all(root, ec);
    if (!compiled || !result.stageBytes.count("vs") || !result.stageBytes.count("fs"))
    {
        why = "the fence shader did not compile: " + error;
        return {};
    }
    PipelineDesc desc{};
    desc.type = PipelineType::Graphics;
    desc.vertexShader = result.stageBytes.at("vs");
    desc.pixelShader = result.stageBytes.at("fs");
    desc.depthAttachmentFormat = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
    desc.rasterizationSamples = samples;
    desc.rasterizationState.cullMode = CullModeFlagBits::None;
    desc.depthStencilState.depthTestEnable = true;
    desc.depthStencilState.depthWriteEnable = true;
    desc.depthStencilState.depthCompareOp = CompareOp::Always;
    desc.debugName = "OceanFenceProbe";
    return device.CreatePipeline(desc);
}

// An open sea to the horizon, under a camera 50 m up that looks along +Z.
class OpenSea
{
  public:
    bool Up(IDevice& device)
    {
        m_Device = &device;
        m_Rs = std::make_unique<RenderServices>();
        if (!m_Rs->Initialize(&device))
            return false;
        // The surface materials compile from the staged shader mirror; without it the surface never draws.
        MaterialBuildContext context{};
        context.AdapterShaderDir = TestPaths::StagedRenderingShadersDir();
        context.CacheRoot = std::filesystem::temp_directory_path() / "ge_ocean_surface_program_cache";
        context.IncludeDirs = {context.AdapterShaderDir};
        context.PackageShaderDirs = {context.AdapterShaderDir};
        m_Rs->Materials().SetMaterialBuildContext(context);

        constexpr float kEyeHeight = 50.0f;
        CameraData camera{};
        camera.view = Mathematics::Matrix4x4::LookAt(Mathematics::Vector3(0.0f, kEyeHeight, 0.0f),
                                                     Mathematics::Vector3(0.0f, kEyeHeight, 1.0f),
                                                     Mathematics::Vector3(0.0f, 1.0f, 0.0f));
        camera.proj = Mathematics::Matrix4x4::PerspectiveReverseZ(1.0471976f, 1.0f, 0.5f, 600.0f);
        camera.viewProj = camera.proj * camera.view;
        camera.cameraPos.y = kEyeHeight;
        const CameraId cameraId = m_Rs->Views().AllocateCamera("OpenSeaCamera");
        m_Rs->Views().SetCameraData(cameraId, Tests::TestCameraWithEye(camera), {0.5f, 600.0f});
        m_View = m_Rs->Views().AllocateView("OpenSeaView", cameraId);
        m_Rs->Views().SetViewRenderLayerMask(m_View, RenderLayerMask::Default());

        if (!Feature().Initialize(&device))
            return false;
        Feature().SetHasOcean(true);
        Feature().SetClipEnabled(true);
        m_Pools = std::make_unique<RenderGraph::Test::FramePools>(&device, kRingSlots, kRingSlotBytes);
        m_Frame = std::make_unique<RenderGraph::RGFrame>(&device, &m_Pools->Persistent, &m_Pools->Transient,
                                                         &m_Pools->Ring);
        return Feature().IsClipReady();
    }

    void Down()
    {
        m_Device->WaitForIdle();
        m_Frame.reset();
        m_Pools.reset();
        m_Rs->Shutdown();
    }

    // Cuts a hole into the sea in front of the camera, or closes it.
    void SetHole(bool hole)
    {
        Ocean::OceanClipSourceGPU source{};
        source.OriginExtent = Mathematics::Vector4(0.0f, 100.0f, 20.0f, 20.0f);
        Feature().GetClip().SetSources(hole ? &source : nullptr, hole ? 1u : 0u);
    }

    // The surface draw of the next frame in a pass with `passFormats`.
    DrawCommand BuildDraw(const PipelineFormatKey& passFormats)
    {
        m_Frame->BeginFrame(m_FrameIndex);
        DrawCommand draw{};
        bool drawn = false;
        {
            const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
            drawn = Feature().BuildSurfaceCommandForView(*m_Rs, *m_Frame, m_View, static_cast<uint32_t>(m_FrameIndex),
                                                         MaterialKeyword::None, passFormats, draw);
            m_DrawAllocations = allocations.Count();
        }
        EXPECT_TRUE(drawn) << "the sea is not drawn";
        ++m_FrameIndex;
        m_Frame->Execute();
        m_Device->WaitForIdle();
        return draw;
    }

    // The allocations of the last BuildDraw on this thread.
    uint64_t DrawAllocations() const { return m_DrawAllocations; }

    // The program that `draw` binds; empty for a draw of another material.
    std::optional<OceanSurfaceProgram> ProgramOf(const DrawCommand& draw) const
    {
        for (const OceanSurfaceProgram program : {OceanSurfaceProgram::Open, OceanSurfaceProgram::Clipped})
            if (draw.Material && draw.Material == m_Rs->Materials().Registry().Find(
                                                      Ocean::OceanSurfaceMaterialGuid(MaterialKeyword::None, program)))
                return program;
        return std::nullopt;
    }

    // The fragments that the surface pass shades behind `fence` at `samples` per pixel. Empty when the surface did
    // not draw.
    std::optional<uint64_t> CountSurfaceFragments(uint32_t samples, Fence fence)
    {
        std::string why;
        const PipelineHandle fencePipeline = CreateFencePipeline(*m_Device, fence, samples, why);
        EXPECT_TRUE(fencePipeline.IsValid()) << why;
        if (!fencePipeline.IsValid())
            return std::nullopt;
        RenderPipelineNodeRegistry registry;
        registry.Register("DepthResolve", [] { return std::make_unique<Nodes::DepthResolveNode>(); }, true);
        registry.Register("OceanRender", [] { return std::make_unique<Ocean::OceanRenderNode>(); }, true);
        RenderPipelineBlueprint blueprint;
        blueprint.pipelineName = "OpenSea";
        blueprint.worldColorResolveTargetRef = "SceneColor";
        blueprint.resources.push_back(
            {"SceneColor",
             R"({"kind":"texture","scope":"perView","format":"r16g16b16a16_float","extent":{"scale":[1,1]},"usage":["renderTarget","shaderResource"]})"});
        blueprint.passes.push_back(
            Step("DepthResolve", "DepthResolve", R"({"id":"DepthResolve","type":"DepthResolve"})"));
        blueprint.passes.push_back(Step("Ocean", "OceanRender", R"({"id":"Ocean","type":"OceanRender"})"));
        blueprint.passes.push_back(Step("OceanUnderwater", "OceanRender",
                                        R"({"id":"OceanUnderwater","type":"OceanRender","mode":"underwater"})"));
        blueprint.outputs.push_back({"FinalColor", "View.Resolve"});
        RenderPipelineInstance instance(*m_Rs, registry);
        instance.SetBlueprint(blueprint);

        RenderGraph::Test::FramePools pools(m_Device, kRingSlots, kRingSlotBytes);
        RenderGraph::RGFrame frame(m_Device, &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.SetProfilingEnabled(true);
        frame.SetPipelineStatisticsEnabled(true);
        const std::string colorName = "OpenSea.Color" + std::to_string(samples);
        const std::string depthName = "OpenSea.Depth" + std::to_string(samples);
        // The counters of a frame are read when its query slot returns.
        constexpr int kFrames = 4;
        for (int i = 0; i < kFrames; ++i)
        {
            frame.BeginFrame(m_FrameIndex++);
            const RenderGraph::RGTexture color = frame.ImportPersistentTexture(
                colorName.c_str(), TargetDesc(TextureFormat::R16G16B16A16_FLOAT, TextureUsage::RenderTarget, samples));
            const RenderGraph::RGTexture depth = frame.ImportPersistentTexture(
                depthName.c_str(), TargetDesc(TextureFormat::D32_FLOAT, TextureUsage::DepthStencil, samples));
            frame.AddPass(
                "Fence", PassPhase::kEarlySetup,
                [&](RenderGraph::RGPassBuilder& p)
                {
                    RenderGraph::RGAttachmentOps clear{};
                    clear.Load = RenderGraph::RGLoadOp::Clear;
                    clear.Clear.Depth = ReverseZ::kClearFar;
                    p.AttachDepth(depth, clear);
                },
                [fencePipeline](RenderGraph::RGContext& ctx)
                {
                    ctx.Cmd->SetViewport(0.0f, 0.0f, static_cast<float>(kTargetSize), static_cast<float>(kTargetSize));
                    ctx.Cmd->SetScissor(0, 0, kTargetSize, kTargetSize);
                    ctx.Cmd->SetPipeline(fencePipeline);
                    ctx.Cmd->Draw(3);
                });
            m_Rs->BeginWorldDrawFrame();
            m_Rs->BuildWorldBatchKeys();
            const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{m_View, color, depth, {}}};
            const std::vector<ViewDesc> views(m_Rs->Views().GetViews().begin(), m_Rs->Views().GetViews().end());
            instance.Declare(frame, targets, views);
            frame.MarkOutput(color);
            frame.MarkOutput(depth);
            frame.Execute();
            m_Device->WaitForIdle();
            m_Device->GetQueryPool()->BeginFrame(m_Device->GetFrameIndex());
        }
        m_Device->DestroyPipeline(fencePipeline);
        for (const RenderGraph::RGFrame::RGPassTiming& pass : frame.LastFrameProfiling().Passes)
            if (std::string_view(pass.Name).starts_with("OceanSurface") &&
                pass.StatisticsState == RenderGraph::RGFrame::RGPassStatisticsState::Measured)
                return pass.Statistics.FragmentShaderInvocations;
        return std::nullopt;
    }

  private:
    Ocean::OceanRenderFeature& Feature() { return m_Rs->EnsureFeature<Ocean::OceanRenderFeature>(); }

    IDevice* m_Device = nullptr;
    std::unique_ptr<RenderServices> m_Rs;
    ViewId m_View{};
    // The frame of BuildDraw, kept between draws as a running view keeps it.
    std::unique_ptr<RenderGraph::Test::FramePools> m_Pools;
    std::unique_ptr<RenderGraph::RGFrame> m_Frame;
    uint64_t m_FrameIndex = 0;
    uint64_t m_DrawAllocations = 0;
};

PipelineFormatKey ColorAndDepthFormats()
{
    PipelineFormatKey formats{};
    formats.ColorFormats[0] = TextureFormat::R16G16B16A16_FLOAT;
    formats.ColorCount = 1;
    formats.DepthFormat = TextureFormat::D32_FLOAT;
    return formats;
}

OceanSurfaceProgram NeededProgram(bool hole)
{
    return hole ? OceanSurfaceProgram::Clipped : OceanSurfaceProgram::Open;
}
} // namespace

// The sea behind a fence. With no fragment kill in its program the depth test runs first, so a hidden fragment is not
// shaded: the fragments in the gaps of the two fences add up to those of the open view, at one sample and at four. A
// program with a kill shades every fragment behind each fence.
TEST(RenderPipelineDeclareTests, TheSeaBehindAFenceShadesTheGapsOnly)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    if (!device->GetQueryPool() || !device->GetQueryPool()->SupportsPipelineStatistics())
        GTEST_SKIP() << "the device counts no fragments";
    OpenSea sea;
    ASSERT_TRUE(sea.Up(*device)) << "the ocean did not initialize: build StageTestAssets";
    for (const uint32_t samples : {1u, 4u})
    {
        SCOPED_TRACE("samples " + std::to_string(samples));
        const std::optional<uint64_t> openView = sea.CountSurfaceFragments(samples, Fence::None);
        const std::optional<uint64_t> evenPairs = sea.CountSurfaceFragments(samples, Fence::EvenPairs);
        const std::optional<uint64_t> oddPairs = sea.CountSurfaceFragments(samples, Fence::OddPairs);
        ASSERT_TRUE(openView && evenPairs && oddPairs) << "the surface pass has no counters";
        EXPECT_GT(*openView, 0u) << "control: the open view shades the sea";
        EXPECT_EQ(*evenPairs + *oddPairs, *openView) << "behind the even pairs " << *evenPairs << ", the odd " << *oddPairs;
        RecordProperty("FragmentsInTheOpenView" + std::to_string(samples), std::to_string(*openView));
        RecordProperty("FragmentsBehindBothFences" + std::to_string(samples), std::to_string(*evenPairs + *oddPairs));
    }
    sea.Down();
}

// Both programs are asked for from the first frame that draws the sea. A hole that appears or closes later finds its
// program built: the draw changes in that frame and its record builds nothing.
TEST(RenderPipelineDeclareTests, AHoleInTheSeaChangesTheProgramInTheFrameItAppearsIn)
{
    for (const bool startsWithHole : {false, true})
    {
        SCOPED_TRACE(startsWithHole ? "the hole closes" : "the hole appears");
        // A device of the test's own: no earlier test has built the ocean's pipelines on it.
        const std::unique_ptr<IDevice> device = CreateVulkanDeviceFast();
        if (!device)
            GTEST_SKIP() << "No Vulkan device available";
        const PipelineFormatKey formats = ColorAndDepthFormats();
        OpenSea sea;
        ASSERT_TRUE(sea.Up(*device)) << "the ocean did not initialize: build StageTestAssets";
        {
            Testing::HeldPipelineBuilds builds(*device);
            sea.SetHole(startsWithHole);
            const DrawCommand first = sea.BuildDraw(formats);
            EXPECT_EQ(sea.ProgramOf(first), NeededProgram(startsWithHole)) << "with nothing built the needed program draws";
            builds.RunAll();

            sea.SetHole(!startsWithHole);
            const DrawCommand changed = sea.BuildDraw(formats);
            EXPECT_EQ(sea.ProgramOf(changed), NeededProgram(!startsWithHole));
            EXPECT_TRUE(device->TryGetWarmGraphicsPipeline(changed.InternedPipeline, formats).IsValid())
                << "the record of the changed draw builds its pipeline";

            // Both upload slots of the frame have grown to a draw's need after two more draws.
            sea.BuildDraw(formats);
            sea.BuildDraw(formats);
            sea.BuildDraw(formats);
            if (Memory::Testing::kEngineAllocationsCounted)
                EXPECT_EQ(sea.DrawAllocations(), 0u) << "a steady sea allocates to ask for its programs";
        }
        sea.Down();
        device->Shutdown();
    }
}

// While the program that the sea needs is still building, the surface draws the program it has. No frame waits for the
// build and no frame lacks the sea.
TEST(RenderPipelineDeclareTests, TheSeaKeepsItsProgramUntilTheNeededOneIsBuilt)
{
    for (const bool startsWithHole : {false, true})
    {
        SCOPED_TRACE(startsWithHole ? "the hole closes" : "the hole appears");
        // A device of the test's own: no earlier test has built the ocean's pipelines on it.
        const std::unique_ptr<IDevice> device = CreateVulkanDeviceFast();
        if (!device)
            GTEST_SKIP() << "No Vulkan device available";
        const PipelineFormatKey formats = ColorAndDepthFormats();
        OpenSea sea;
        ASSERT_TRUE(sea.Up(*device)) << "the ocean did not initialize: build StageTestAssets";
        {
            Testing::HeldPipelineBuilds builds(*device);
            sea.SetHole(startsWithHole);
            const DrawCommand first = sea.BuildDraw(formats);
            // The needed program is asked for first. The build of the other one stays held.
            ASSERT_EQ(builds.Jobs.size(), 2u) << "the draw asks for both programs";
            const std::function<void()> neededBuild = std::move(builds.Jobs.front());
            builds.Jobs.erase(builds.Jobs.begin());
            neededBuild();
            ASSERT_TRUE(device->TryGetWarmGraphicsPipeline(first.InternedPipeline, formats).IsValid());

            // A frame that draws the program it needs is complete: the build ahead of the other one is no wait.
            sea.BuildDraw(formats);
            const uint64_t lookups = device->GetBuildingPipelineLookupCount();
            sea.BuildDraw(formats);
            EXPECT_EQ(device->GetBuildingPipelineLookupCount(), lookups) << "the frame counts as one that waits for a build";

            sea.SetHole(!startsWithHole);
            const DrawCommand waiting = sea.BuildDraw(formats);
            EXPECT_EQ(sea.ProgramOf(waiting), NeededProgram(startsWithHole)) << "the needed program is not built";
            EXPECT_TRUE(device->TryGetWarmGraphicsPipeline(waiting.InternedPipeline, formats).IsValid());

            builds.RunAll();
            const DrawCommand built = sea.BuildDraw(formats);
            EXPECT_EQ(sea.ProgramOf(built), NeededProgram(!startsWithHole)) << "the needed program is built";
        }
        sea.Down();
        device->Shutdown();
    }
}
