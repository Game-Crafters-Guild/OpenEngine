// Screen-space GTAO activation under active DDGI volumes, paused views, letterbox, and authored
// AmbientOcclusionEffect overrides. Part of RenderPipelineDeclareTests.
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/PostProcessEffects/AmbientOcclusionEffect.h"
#include "Components/Rendering/PostProcessEffects/ColorGradeEffect.h"
#include "Components/Rendering/PostProcessVolume.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/CameraAspectRatio.h"
#include "Engine/Rendering/DDGIProbeFeature.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/Pipeline/Nodes/AONode.h"
#include "Engine/Rendering/Pipeline/Nodes/EngineNodeTypes.h"
#include "Engine/Rendering/Pipeline/Nodes/WorldRenderNode.h"
#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/PostProcessEffectRegistry.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Engine/Rendering/PostProcessVolumeExtract.h"
#include "Engine/Rendering/RenderServices.h"
#include "ECSModules/Rendering/Systems/RenderExtractionSystem.h"
#include "HeldPipelineBuilds.h"
#include "Mathematics/MatrixOps.h"
#include "RGPassQuery.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/ReverseZ.h"
#include "Rendering/Materials/MaterialKeywordDerivation.h"
#include "SharedHeadlessDevice.h"
#include "TestCameraEye.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Engine::Renderer::Pipeline;

namespace
{
namespace RGQuery = GameEngine::Testing::RGQuery;

constexpr uint64_t kAoGiWorldId = 101u;
constexpr uint64_t kAoOtherWorldId = 202u;
constexpr uint32_t kAoTestExtent = 32u;
constexpr float kAoNearPlane = 0.1f;
constexpr float kAoFarPlane = 100.0f;

TextureDesc MakeAoTargetDesc(uint32_t extent, TextureFormat format, uint32_t usage)
{
    TextureDesc descriptor{};
    descriptor.width = extent;
    descriptor.height = extent;
    descriptor.depth = 1;
    descriptor.mipLevels = 1;
    descriptor.arrayLayers = 1;
    descriptor.sampleCount = 1;
    descriptor.format = static_cast<uint32_t>(format);
    descriptor.usage = usage;
    return descriptor;
}

CameraData MakeOrthoReverseZCamera()
{
    CameraData camera{};
    camera.view = Mathematics::Matrix4x4::Identity();
    camera.proj =
        Mathematics::MakeOrthographicLH_ZO_ReverseZ(-2.0f, 2.0f, -2.0f, 2.0f, kAoNearPlane, kAoFarPlane);
    camera.viewProj = camera.proj * camera.view;
    return ::GameEngine::Tests::TestCameraWithEye(camera);
}

RenderPipelineBlueprint MakeAoWorldBlueprint(bool includeWorldPass, bool includeAoNode = true)
{
    RenderPipelineBlueprint blueprint;
    blueprint.pipelineName = "AoWithGi";

    RenderPipelineBlueprint::Pass viewParamsPass;
    viewParamsPass.id = "Params";
    viewParamsPass.type = "ViewParamsUpload";
    viewParamsPass.enabled = true;
    viewParamsPass.perView = true;
    viewParamsPass.passJson = R"({"buffer":"ViewParams"})";
    blueprint.passes.push_back(viewParamsPass);

    if (includeWorldPass)
    {
        RenderPipelineBlueprint::Pass depthResolvePass;
        depthResolvePass.id = "DepthResolve";
        depthResolvePass.type = "DepthResolve";
        depthResolvePass.enabled = true;
        depthResolvePass.perView = true;
        depthResolvePass.passJson = R"({"id":"DepthResolve","type":"DepthResolve"})";
        blueprint.passes.push_back(depthResolvePass);
    }

    if (includeAoNode)
    {
        RenderPipelineBlueprint::Pass aoPass;
        aoPass.id = "AO";
        aoPass.type = "AmbientOcclusion";
        aoPass.enabled = true;
        aoPass.perView = true;
        aoPass.passJson = R"({"quality":"medium","temporal":false})";
        blueprint.passes.push_back(aoPass);
    }

    if (includeWorldPass)
    {
        RenderPipelineBlueprint::Pass worldPass;
        worldPass.id = "World";
        worldPass.type = "WorldRender";
        worldPass.enabled = true;
        worldPass.perView = true;
        worldPass.passJson =
            R"({"id":"World","type":"WorldRender","keywords":["ForwardPlus","Instanced","Shadows","IBL"]})";
        blueprint.passes.push_back(worldPass);
    }

    if (includeAoNode)
        blueprint.outputs.push_back({"AO", Names::View::GTAO});
    else
        blueprint.outputs.push_back({"FinalColor", Names::View::EffectiveColor});
    return blueprint;
}

struct AoGiDeclareOptions
{
    uint64_t ViewWorldId = kAoGiWorldId;
    bool DdgiEnabled = true;
    uint64_t DdgiWorldId = kAoGiWorldId;
    std::optional<PostProcessSettings> PostProcessOverride;
    bool IncludeAoNode = true;
    bool WorldPaused = false;
    bool Letterboxed = false;
    AmbientOcclusionLimit Limit = AmbientOcclusionLimit::High;
    // The settings of the AO node; empty keeps MakeAoWorldBlueprint's.
    std::string AoPassJson;
};

struct AoGiDeclareObservation
{
    bool ReadStateAmbientOcclusionWithGtao = false;
    bool ReadStateAmbientOcclusionWithoutGtao = false;
    bool WorldHasGtaoKeyword = false;
    bool DeclaredKeywordsHasGtao = false;
    bool WorldSamplesGtao = false;
    bool PublishedGtao = false;
    bool ScheduledPrepare = false;
    bool ScheduledSweep = false;
    bool ScheduledBlur = false;
    bool ScheduledUpsample = false;
    bool RequestedGtaoSweepPipeline = false;
    bool RequestedGtaoUpsamplePipeline = false;
    bool OffThreadRequestsSupported = false;
};

// Declares one frame of ViewParamsUpload -> DepthResolve -> [AmbientOcclusion] -> WorldRender
// on a fresh headless device so RequestPipelinesAhead observes cold GTAO compute pipelines.
bool ObserveAoGiDeclare(const AoGiDeclareOptions& options, AoGiDeclareObservation& outObservation)
{
    std::unique_ptr<IDevice> device = MakeHeadlessDevice();
    if (!device)
        return false;
    {
        RenderServices renderServices;
        EXPECT_TRUE(renderServices.Initialize(device.get()));
        EXPECT_TRUE(renderServices.EnsureFeature<ImageBasedLightingFeature>().Initialize(device.get()));
        renderServices.SetAmbientOcclusionLimit(options.Limit);

        if (options.DdgiEnabled)
        {
            auto& ddgi = renderServices.EnsureFeature<DDGIProbeFeature>();
            DDGIVolumeDesc volume{};
            volume.Enabled = true;
            volume.WorldId = options.DdgiWorldId;
            ddgi.SetActiveVolume(volume);
        }

        const CameraId cameraId = renderServices.Views().AllocateCamera("AoGiCamera");
        renderServices.Views().SetCameraData(cameraId, MakeOrthoReverseZCamera(), {kAoNearPlane, kAoFarPlane});
        const ViewId viewId = renderServices.Views().AllocateView("AoGiView", cameraId);
        renderServices.Views().SetViewWorldId(viewId, options.ViewWorldId);
        renderServices.Views().SetViewRenderLayerMask(viewId, RenderLayerMask::Default());
        renderServices.Views().SetViewWorldPaused(viewId, options.WorldPaused);
        if (options.Letterboxed)
            renderServices.Views().SetViewLetterbox(viewId, ViewLetterbox{true, 4u, 4u, 24u, 24u});

        ViewClearConfig clearConfig{};
        clearConfig.clearColor = true;
        clearConfig.clearDepth = true;
        clearConfig.clearDepthValue = ReverseZ::kClearFar;
        renderServices.Views().SetViewTargets(viewId, 0, 0, 0, clearConfig);

        if (options.PostProcessOverride.has_value())
            renderServices.Views().SetViewPostProcessOverride(viewId, *options.PostProcessOverride);

        const ViewDesc* viewDescriptor = renderServices.Views().FindViewDesc(viewId);
        EXPECT_NE(viewDescriptor, nullptr);
        if (viewDescriptor)
        {
            const MaterialKeyword passKeywords = MaterialKeyword::ForwardPlus | MaterialKeyword::Instanced |
                                                 MaterialKeyword::Shadows | MaterialKeyword::IBL;
            outObservation.ReadStateAmbientOcclusionWithGtao =
                Nodes::ReadWorldPassViewState(renderServices, *viewDescriptor, passKeywords,
                                              {.HeightFogParams = false, .Gtao = true})
                    .AmbientOcclusion;
            outObservation.ReadStateAmbientOcclusionWithoutGtao =
                Nodes::ReadWorldPassViewState(renderServices, *viewDescriptor, passKeywords,
                                              {.HeightFogParams = false, .Gtao = false})
                    .AmbientOcclusion;
        }

        RenderPipelineNodeRegistry registry;
        Nodes::RegisterEngineNodeTypes(registry);
        RenderPipelineInstance pipelineInstance(renderServices, registry);
        RenderPipelineBlueprint blueprint = MakeAoWorldBlueprint(/*includeWorldPass=*/true, options.IncludeAoNode);
        for (RenderPipelineBlueprint::Pass& pass : blueprint.passes)
            if (pass.type == "AmbientOcclusion" && !options.AoPassJson.empty())
                pass.passJson = options.AoPassJson;
        pipelineInstance.SetBlueprint(blueprint);

        RenderGraph::RGResourcePool persistentPool(device.get());
        RenderGraph::RGTransientPool transientPool(device.get());
        RenderGraph::RGUploadRing uploadRing(device.get(), 2, 262144);
        RenderGraph::RGFrame frame(device.get(), &persistentPool, &transientPool, &uploadRing);

        GameEngine::Testing::HeldPipelineBuilds heldBuilds(
            *device, GameEngine::Testing::HeldPipelineBuilds::BlockingBuilds::RunAndCount);
        outObservation.OffThreadRequestsSupported = device->BuildsPipelineRequestsOffCallingThread();

        frame.BeginFrame(0);
        const RenderGraph::RGTexture colorTarget = frame.ImportPersistentTexture(
            "AoGi.Color", MakeAoTargetDesc(kAoTestExtent, TextureFormat::RGBA8_UNORM,
                                           static_cast<uint32_t>(TextureUsage::RenderTarget |
                                                                 TextureUsage::ShaderResource)));
        const RenderGraph::RGTexture depthTarget = frame.ImportPersistentTexture(
            "AoGi.Depth", MakeAoTargetDesc(kAoTestExtent, TextureFormat::D32_FLOAT,
                                           static_cast<uint32_t>(TextureUsage::DepthStencil |
                                                                 TextureUsage::ShaderResource)));
        renderServices.BeginWorldDrawFrame();
        renderServices.BuildWorldBatchKeys();

        const std::vector<ViewTargetsRG> viewTargets = {ViewTargetsRG{viewId, colorTarget, depthTarget, {}}};
        const std::vector<ViewDesc> views(renderServices.Views().GetViews().begin(),
                                          renderServices.Views().GetViews().end());
        const std::set<std::string> warmBefore =
            GameEngine::Testing::HeldPipelineBuilds::WarmComputePipelineNames(*device);
        pipelineInstance.Declare(frame, viewTargets, views);
        heldBuilds.RunAll();
        const std::set<std::string> warmAfter =
            GameEngine::Testing::HeldPipelineBuilds::WarmComputePipelineNames(*device);
        const auto requested = [&](const char* name) { return warmAfter.contains(name) && !warmBefore.contains(name); };
        outObservation.RequestedGtaoSweepPipeline = requested("Shaders/gtao.shaderpkg");
        outObservation.RequestedGtaoUpsamplePipeline = requested("Shaders/gtao_upsample.shaderpkg");

        RenderGraph::RGTexture publishedGtao{};
        if (const auto* frameResources = pipelineInstance.FrameResourcesFor(&frame))
        {
            if (const auto iterator = frameResources->Textures.find({viewId, Names::View::GTAO});
                iterator != frameResources->Textures.end())
                publishedGtao = iterator->second;
        }
        outObservation.PublishedGtao = publishedGtao.IsValid();

        const RenderGraph::RGGraph& graph = frame.Graph();
        const std::string aoPassPrefix =
            "Pipeline.AoWithGi.AO.View" + std::to_string(static_cast<uint32_t>(viewId)) + ".";
        outObservation.ScheduledPrepare =
            RGQuery::FindDeclared(graph, RGQuery::Exact{aoPassPrefix + "GTAOPrepare"}) != RenderGraph::kInvalidId;
        outObservation.ScheduledSweep =
            RGQuery::FindDeclared(graph, RGQuery::Exact{aoPassPrefix + "GTAO"}) != RenderGraph::kInvalidId;
        outObservation.ScheduledBlur =
            RGQuery::FindDeclared(graph, RGQuery::Exact{aoPassPrefix + "GTAOBlur"}) != RenderGraph::kInvalidId;
        outObservation.ScheduledUpsample =
            RGQuery::FindDeclared(graph, RGQuery::Exact{aoPassPrefix + "GTAOUpsample"}) != RenderGraph::kInvalidId;

        const std::optional<MaterialKeyword> worldKeywords = renderServices.GetWorldPassKeywords(viewId);
        outObservation.WorldHasGtaoKeyword =
            worldKeywords.has_value() && HasKeyword(*worldKeywords, MaterialKeyword::GTAO);

        const std::optional<MaterialKeyword> declaredKeywords =
            renderServices.Views().GetViewDeclaredWorldPassKeywords(viewId);
        outObservation.DeclaredKeywordsHasGtao =
            declaredKeywords.has_value() && HasKeyword(*declaredKeywords, MaterialKeyword::GTAO);

        const std::string worldPassName =
            "RenderEntities[AoGiView#" + std::to_string(static_cast<uint32_t>(viewId)) + "]";
        const RenderGraph::RGPassId worldPass = RGQuery::FindDeclared(graph, RGQuery::Exact{worldPassName});
        if (worldPass != RenderGraph::kInvalidId && publishedGtao.IsValid())
            outObservation.WorldSamplesGtao = RGQuery::ReadsSampled(graph, worldPass, publishedGtao.Id);

        renderServices.Shutdown();
    }
    device->Shutdown();
    return true;
}

// Owns RenderServices and the synthetic GPU buffers/textures for recessed-pit GTAO tests so early
// ASSERT_* exits never leak resources onto SharedHeadlessDevice().
struct ScopedAoGpuResources
{
    explicit ScopedAoGpuResources(IDevice* inDevice) : Device(inDevice) {}

    ~ScopedAoGpuResources()
    {
        if (Device)
            Device->WaitForIdle();
        if (Device && UploadBuffer.IsValid())
            Device->DestroyBuffer(UploadBuffer);
        if (Device && ColorTexture.IsValid())
            Device->DestroyTexture(ColorTexture);
        if (Device && DepthTexture.IsValid())
            Device->DestroyTexture(DepthTexture);
        if (Device)
            Device->WaitForIdle();
        if (ServicesInitialized)
            Services.Shutdown();
    }

    ScopedAoGpuResources(const ScopedAoGpuResources&) = delete;
    ScopedAoGpuResources& operator=(const ScopedAoGpuResources&) = delete;

    IDevice* Device = nullptr;
    RenderServices Services;
    bool ServicesInitialized = false;
    TextureHandle DepthTexture{};
    TextureHandle ColorTexture{};
    BufferHandle UploadBuffer{};
};

float ReverseZOrthoDepth(float viewDepth)
{
    return (kAoFarPlane - viewDepth) / (kAoFarPlane - kAoNearPlane);
}

bool InitializeRecessedPitDepth(ScopedAoGpuResources& resources)
{
    IDevice* device = resources.Device;
    // Recessed 0.35 m-deep pit surrounded by a flat outer plane: the pit floor is occluded on
    // all four sides within the contact-scale GI default AORadius (0.60 m), while the outer plane
    // remains open.
    std::vector<float> depthPixels(kAoTestExtent * kAoTestExtent, ReverseZOrthoDepth(5.0f));
    for (uint32_t row = 0; row < kAoTestExtent; ++row)
    {
        for (uint32_t column = 0; column < kAoTestExtent; ++column)
        {
            const float worldX = (static_cast<float>(column) + 0.5f) / static_cast<float>(kAoTestExtent) * 4.0f - 2.0f;
            const float worldY = (static_cast<float>(row) + 0.5f) / static_cast<float>(kAoTestExtent) * 4.0f - 2.0f;
            if (std::abs(worldX) < 0.5f && std::abs(worldY) < 0.5f)
                depthPixels[row * kAoTestExtent + column] = ReverseZOrthoDepth(5.35f);
        }
    }

    resources.DepthTexture = device->CreateTexture(MakeAoTargetDesc(
        kAoTestExtent, TextureFormat::R32_FLOAT,
        static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst)));
    resources.ColorTexture = device->CreateTexture(MakeAoTargetDesc(
        kAoTestExtent, TextureFormat::R16G16B16A16_FLOAT,
        static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource)));
    resources.UploadBuffer = device->CreateUploadBuffer(depthPixels.size() * sizeof(float));
    if (!resources.DepthTexture.IsValid() || !resources.ColorTexture.IsValid() || !resources.UploadBuffer.IsValid())
        return false;

    device->UpdateBuffer(resources.UploadBuffer, 0, depthPixels.size() * sizeof(float), depthPixels.data());
    auto commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
    commandList->Begin();
    commandList->Barrier(ResourceBarrier::CreateTextureBarrier(
        resources.DepthTexture, ResourceState::Undefined, ResourceState::CopyDest));
    commandList->CopyBufferToTextureSubresource(
        resources.UploadBuffer, resources.DepthTexture, 0, 0, kAoTestExtent, kAoTestExtent);
    commandList->Barrier(ResourceBarrier::CreateTextureBarrier(
        resources.DepthTexture, ResourceState::CopyDest, ResourceState::ShaderResource));
    commandList->End();
    std::vector<CommandList*> commandLists{commandList.get()};
    device->ExecuteCommandLists(commandLists);
    device->WaitForIdle();
    return true;
}

bool RunAoFrameAndReadVisibility(IDevice* device, RenderServices& renderServices,
                                 RenderPipelineInstance& pipelineInstance, RenderGraph::RGFrame& frame,
                                 ViewId viewId, TextureHandle depthHandle, TextureHandle colorHandle,
                                 uint64_t frameIndex, float& outMinVisibility, float& outMaxVisibility)
{
    frame.BeginFrame(frameIndex);
    const RenderGraph::RGTexture depthTarget = frame.ImportExternalTexture(
        "AoGi.Depth", depthHandle, ResourceState::ShaderResource, TextureFormat::R32_FLOAT);
    const RenderGraph::RGTexture colorTarget = frame.ImportExternalTexture(
        "AoGi.Color", colorHandle, ResourceState::Undefined, TextureFormat::R16G16B16A16_FLOAT);
    renderServices.BeginWorldDrawFrame();
    const std::vector<ViewTargetsRG> viewTargets = {ViewTargetsRG{viewId, colorTarget, depthTarget, {}}};
    const std::vector<ViewDesc> views(renderServices.Views().GetViews().begin(),
                                      renderServices.Views().GetViews().end());
    pipelineInstance.Declare(frame, viewTargets, views);

    RenderGraph::RGTexture gtaoOutput{};
    if (const auto* frameResources = pipelineInstance.FrameResourcesFor(&frame))
    {
        if (const auto iterator = frameResources->Textures.find({viewId, Names::View::GTAO});
            iterator != frameResources->Textures.end())
            gtaoOutput = iterator->second;
    }
    if (!gtaoOutput.IsValid())
        return false;

    frame.MarkOutput(gtaoOutput, RenderGraph::RGImageLayout::ShaderReadOnly);
    const TextureHandle gtaoHandle = frame.PhysicalTexture(gtaoOutput);
    frame.Execute();
    device->WaitForIdle();
    if (!gtaoHandle.IsValid())
        return false;

    const size_t byteCount = static_cast<size_t>(kAoTestExtent) * kAoTestExtent * 4u;
    const BufferHandle readbackBuffer = device->CreateReadbackBuffer(byteCount);
    if (!readbackBuffer.IsValid())
        return false;

    auto commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
    commandList->Begin();
    commandList->Barrier(ResourceBarrier::CreateTextureBarrier(
        gtaoHandle, ResourceState::ShaderResource, ResourceState::CopySource));
    commandList->CopyTextureToBuffer(gtaoHandle, readbackBuffer, kAoTestExtent, kAoTestExtent);
    commandList->Barrier(ResourceBarrier::CreateTextureBarrier(
        gtaoHandle, ResourceState::CopySource, ResourceState::ShaderResource));
    commandList->End();
    std::vector<CommandList*> commandLists{commandList.get()};
    device->ExecuteCommandLists(commandLists);
    device->WaitForIdle();

    outMinVisibility = 1.0f;
    outMaxVisibility = 0.0f;
    if (const auto* rgbaPixels = static_cast<const uint8_t*>(device->MapBuffer(readbackBuffer)))
    {
        for (uint32_t texelIndex = 0; texelIndex < kAoTestExtent * kAoTestExtent; ++texelIndex)
        {
            const float visibility = static_cast<float>(rgbaPixels[texelIndex * 4u + 3u]) / 255.0f;
            outMinVisibility = std::min(outMinVisibility, visibility);
            outMaxVisibility = std::max(outMaxVisibility, visibility);
        }
        device->UnmapBuffer(readbackBuffer);
    }
    device->DestroyBuffer(readbackBuffer);
    return true;
}

PostProcessExtractedVolume ExtractAmbientOcclusionVolume(const Components::AmbientOcclusionEffect& effect)
{
    const auto* descriptor =
        PostProcessEffectRegistry::Find(ECS::GetComponentTypeId<Components::AmbientOcclusionEffect>());
    EXPECT_NE(descriptor, nullptr);
    PostProcessExtractedVolume volume{};
    if (!descriptor || !descriptor->Extract)
        return volume;
    ECS::World world;
    auto entity = world.Create();
    entity.Set(effect);
    world.ProcessCommands();
    descriptor->Extract(world, entity.GetHandle(), {}, volume);
    return volume;
}

void VerifyPausedAfterLiveDraw(IDevice* device, bool includeAoNode, bool letterboxed, bool expectGtao)
{
    SharedDeviceReleaseRetirement retirement;
    ScopedAoGpuResources resources(device);
    ASSERT_TRUE(resources.Services.Initialize(device));
    resources.ServicesInitialized = true;
    ASSERT_TRUE(resources.Services.EnsureFeature<ImageBasedLightingFeature>().Initialize(device));

    auto& ddgi = resources.Services.EnsureFeature<DDGIProbeFeature>();
    DDGIVolumeDesc volume{};
    volume.Enabled = true;
    volume.WorldId = kAoGiWorldId;
    ddgi.SetActiveVolume(volume);

    const CameraId cameraId = resources.Services.Views().AllocateCamera("AoPausedLiveCamera");
    resources.Services.Views().SetCameraData(cameraId, MakeOrthoReverseZCamera(), {kAoNearPlane, kAoFarPlane});
    const ViewId viewId = resources.Services.Views().AllocateView("AoPausedLiveView", cameraId);
    resources.Services.Views().SetViewWorldId(viewId, kAoGiWorldId);
    resources.Services.Views().SetViewRenderLayerMask(viewId, RenderLayerMask::Default());
    if (letterboxed)
        resources.Services.Views().SetViewLetterbox(viewId, ViewLetterbox{true, 4u, 4u, 24u, 24u});

    ViewClearConfig clearConfig{};
    clearConfig.clearColor = true;
    clearConfig.clearDepth = true;
    clearConfig.clearDepthValue = ReverseZ::kClearFar;
    resources.Services.Views().SetViewTargets(viewId, 0, 0, 0, clearConfig);

    RenderPipelineNodeRegistry registry;
    Nodes::RegisterEngineNodeTypes(registry);
    RenderPipelineInstance pipelineInstance(resources.Services, registry);
    pipelineInstance.SetBlueprint(MakeAoWorldBlueprint(/*includeWorldPass=*/true, includeAoNode));

    RenderGraph::RGResourcePool persistentPool(device);
    RenderGraph::RGTransientPool transientPool(device);
    RenderGraph::RGUploadRing uploadRing(device, 2, 262144);
    RenderGraph::RGFrame frame(device, &persistentPool, &transientPool, &uploadRing);

    // Frame 0: live draw records DeclaredWorldPassKeywords and WorldColorSampleCount.
    frame.BeginFrame(0);
    const RenderGraph::RGTexture liveColor = frame.ImportPersistentTexture(
        "AoPaused.Color", MakeAoTargetDesc(kAoTestExtent, TextureFormat::RGBA8_UNORM,
                                           static_cast<uint32_t>(TextureUsage::RenderTarget |
                                                                 TextureUsage::ShaderResource)));
    const RenderGraph::RGTexture liveDepth = frame.ImportPersistentTexture(
        "AoPaused.Depth", MakeAoTargetDesc(kAoTestExtent, TextureFormat::D32_FLOAT,
                                           static_cast<uint32_t>(TextureUsage::DepthStencil |
                                                                 TextureUsage::ShaderResource)));
    resources.Services.BeginWorldDrawFrame();
    resources.Services.BuildWorldBatchKeys();
    const std::vector<ViewTargetsRG> liveTargets = {ViewTargetsRG{viewId, liveColor, liveDepth, {}}};
    const std::vector<ViewDesc> liveViews(resources.Services.Views().GetViews().begin(),
                                          resources.Services.Views().GetViews().end());
    pipelineInstance.Declare(frame, liveTargets, liveViews);

    const std::optional<MaterialKeyword> liveKeywords = resources.Services.GetWorldPassKeywords(viewId);
    ASSERT_TRUE(liveKeywords.has_value());
    EXPECT_EQ(HasKeyword(*liveKeywords, MaterialKeyword::GTAO), expectGtao);
    ASSERT_NE(resources.Services.Views().GetViewWorldColorSampleCount(viewId), 0u);

    // Frame 1: pause the view and re-declare through RecordPausedViewWarmKeys (drawn branch).
    resources.Services.Views().SetViewWorldPaused(viewId, true);
    frame.BeginFrame(1);
    const RenderGraph::RGTexture pausedColor = frame.ImportPersistentTexture(
        "AoPaused.Color", MakeAoTargetDesc(kAoTestExtent, TextureFormat::RGBA8_UNORM,
                                           static_cast<uint32_t>(TextureUsage::RenderTarget |
                                                                 TextureUsage::ShaderResource)));
    const RenderGraph::RGTexture pausedDepth = frame.ImportPersistentTexture(
        "AoPaused.Depth", MakeAoTargetDesc(kAoTestExtent, TextureFormat::D32_FLOAT,
                                           static_cast<uint32_t>(TextureUsage::DepthStencil |
                                                                 TextureUsage::ShaderResource)));
    resources.Services.BeginWorldDrawFrame();
    const std::vector<ViewTargetsRG> pausedTargets = {ViewTargetsRG{viewId, pausedColor, pausedDepth, {}}};
    const std::vector<ViewDesc> pausedViews(resources.Services.Views().GetViews().begin(),
                                            resources.Services.Views().GetViews().end());
    pipelineInstance.Declare(frame, pausedTargets, pausedViews);

    const std::optional<MaterialKeyword> pausedKeywords =
        resources.Services.Views().GetViewDeclaredWorldPassKeywords(viewId);
    ASSERT_TRUE(pausedKeywords.has_value());
    EXPECT_EQ(HasKeyword(*pausedKeywords, MaterialKeyword::GTAO), expectGtao);
}

void ExtractAndVerifyAuthoredAoPreserved(ECS::World& world, RenderExtractionSystem& extraction,
                                         RenderServices& services, ViewId viewId, uint64_t worldId,
                                         const char* label)
{
    SCOPED_TRACE(label);
    world.ProcessCommands();
    extraction.Update(world, 1.0f / 60.0f);
    world.SwapComponentDirtyFeed();

    const PostProcessSettings& worldSettings = services.GetWorldPostProcessSettings(worldId);
    EXPECT_FLOAT_EQ(worldSettings.AOIntensity, 0.8f);
    EXPECT_FLOAT_EQ(worldSettings.AORadius, 2.25f);
    EXPECT_FLOAT_EQ(worldSettings.AOThickness, 1.4f);
    EXPECT_FLOAT_EQ(worldSettings.AOAuthoredWeight, 1.0f);
    EXPECT_FLOAT_EQ(worldSettings.ColorGradeSaturation, 1.35f);

    const PostProcessSettings& viewSettings = services.GetEffectivePostProcessSettings(viewId, worldId);
    EXPECT_FLOAT_EQ(viewSettings.AOIntensity, 0.8f);
    EXPECT_FLOAT_EQ(viewSettings.AORadius, 2.25f);
    EXPECT_FLOAT_EQ(viewSettings.AOThickness, 1.4f);
    EXPECT_FLOAT_EQ(viewSettings.AOAuthoredWeight, 1.0f);
    EXPECT_FLOAT_EQ(viewSettings.ColorGradeSaturation, 1.35f);
    EXPECT_TRUE(Nodes::AONode::IsActiveForView(services, viewId, worldId));
}

void ExtractAndDeclareAoDisableFrame(ECS::World& world, RenderExtractionSystem& extraction,
                                     RenderServices& services, RenderPipelineInstance& pipelineInstance,
                                     RenderGraph::RGFrame& frame, ViewId viewId, uint64_t frameIndex,
                                     bool& outPublishedGtao, bool& outWorldHasGtao)
{
    world.ProcessCommands();
    extraction.Update(world, 1.0f / 60.0f);
    world.SwapComponentDirtyFeed();

    frame.BeginFrame(frameIndex);
    const RenderGraph::RGTexture colorTarget = frame.ImportPersistentTexture(
        "AoDisable.Color", MakeAoTargetDesc(kAoTestExtent, TextureFormat::RGBA8_UNORM,
                                            static_cast<uint32_t>(TextureUsage::RenderTarget |
                                                                  TextureUsage::ShaderResource)));
    const RenderGraph::RGTexture depthTarget = frame.ImportPersistentTexture(
        "AoDisable.Depth", MakeAoTargetDesc(kAoTestExtent, TextureFormat::D32_FLOAT,
                                            static_cast<uint32_t>(TextureUsage::DepthStencil |
                                                                  TextureUsage::ShaderResource)));
    services.BeginWorldDrawFrame();
    services.BuildWorldBatchKeys();

    const std::vector<ViewTargetsRG> viewTargets = {ViewTargetsRG{viewId, colorTarget, depthTarget, {}}};
    const std::vector<ViewDesc> views(services.Views().GetViews().begin(),
                                      services.Views().GetViews().end());
    pipelineInstance.Declare(frame, viewTargets, views);

    outPublishedGtao = false;
    if (const auto* frameResources = pipelineInstance.FrameResourcesFor(&frame))
    {
        if (const auto iterator = frameResources->Textures.find({viewId, Names::View::GTAO});
            iterator != frameResources->Textures.end())
            outPublishedGtao = iterator->second.IsValid();
    }
    const std::optional<MaterialKeyword> worldKeywords = services.GetWorldPassKeywords(viewId);
    outWorldHasGtao = worldKeywords.has_value() && HasKeyword(*worldKeywords, MaterialKeyword::GTAO);
}
} // namespace

TEST(AONodeWithGI, ActiveDdgiVolumeRunsAoNodeRequestsPipelinesAndEnablesWorldGtaoWithoutAoVolume)
{
    AoGiDeclareOptions options{};
    AoGiDeclareObservation observation;
    if (!ObserveAoGiDeclare(options, observation))
        GTEST_SKIP() << "No Vulkan device available";

    EXPECT_TRUE(observation.ReadStateAmbientOcclusionWithGtao);
    EXPECT_FALSE(observation.ReadStateAmbientOcclusionWithoutGtao);
    EXPECT_TRUE(observation.ScheduledPrepare);
    EXPECT_TRUE(observation.ScheduledSweep);
    EXPECT_TRUE(observation.ScheduledBlur);
    EXPECT_TRUE(observation.ScheduledUpsample);
    EXPECT_TRUE(observation.PublishedGtao);
    EXPECT_TRUE(observation.WorldHasGtaoKeyword);
    EXPECT_TRUE(observation.WorldSamplesGtao);
    if (observation.OffThreadRequestsSupported)
        EXPECT_TRUE(observation.RequestedGtaoSweepPipeline);
}

// Off withholds the occlusion of a DDGI volume and that of an authored effect, and the world pass draws without it.
TEST(AONodeWithGI, AnAmbientOcclusionLimitOfOffWithholdsTheNodeAndTheWorldPassKeyword)
{
    PostProcessSettings authored{};
    authored.AOIntensity = 1.0f;
    authored.AOAuthoredWeight = 1.0f;
    for (const bool ddgi : {true, false})
        for (const AmbientOcclusionLimit limit : {AmbientOcclusionLimit::Low, AmbientOcclusionLimit::Off})
        {
            SCOPED_TRACE(::testing::Message() << (ddgi ? "DDGI volume" : "authored effect") << ", limit "
                                              << static_cast<int>(limit));
            AoGiDeclareOptions options{};
            options.DdgiEnabled = ddgi;
            if (!ddgi)
                options.PostProcessOverride = authored;
            options.Limit = limit;
            AoGiDeclareObservation observation;
            if (!ObserveAoGiDeclare(options, observation))
                GTEST_SKIP() << "No Vulkan device available";
            const bool drawn = limit != AmbientOcclusionLimit::Off;
            EXPECT_EQ(observation.ReadStateAmbientOcclusionWithGtao, drawn);
            EXPECT_EQ(observation.ScheduledPrepare, drawn);
            EXPECT_EQ(observation.ScheduledSweep, drawn);
            EXPECT_EQ(observation.PublishedGtao, drawn);
            EXPECT_EQ(observation.WorldHasGtaoKeyword, drawn);
            EXPECT_EQ(observation.WorldSamplesGtao, drawn);
        }
}

// A full-resolution graph needs no upsample until a limit lowers it, so the limit counts for the pipelines that are
// asked for ahead. The view is paused: it declares no pass, and the request ahead is the only one.
TEST(AONodeWithGI, AnAmbientOcclusionLimitAsksAheadForThePipelinesOfItsQuality)
{
    AoGiDeclareOptions options{};
    options.WorldPaused = true;
    options.AoPassJson = R"({"quality":"high","temporal":true})";
    for (const AmbientOcclusionLimit limit :
         {AmbientOcclusionLimit::High, AmbientOcclusionLimit::Low, AmbientOcclusionLimit::Off})
    {
        SCOPED_TRACE(::testing::Message() << "limit " << static_cast<int>(limit));
        options.Limit = limit;
        AoGiDeclareObservation observation;
        if (!ObserveAoGiDeclare(options, observation))
            GTEST_SKIP() << "No Vulkan device available";
        if (!observation.OffThreadRequestsSupported)
            GTEST_SKIP() << "The device builds a requested pipeline on the calling thread";
        EXPECT_FALSE(observation.ScheduledSweep) << "control: the paused view declares no occlusion";
        EXPECT_EQ(observation.RequestedGtaoSweepPipeline, limit != AmbientOcclusionLimit::Off);
        EXPECT_EQ(observation.RequestedGtaoUpsamplePipeline, limit == AmbientOcclusionLimit::Low);
    }
}

TEST(AONodeWithGI, GiDrivenAoNodeProducesRealOcclusionWithDefaultPostProcessSettings)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    SharedDeviceReleaseRetirement retirement;
    ScopedAoGpuResources resources(device);
    ASSERT_TRUE(resources.Services.Initialize(device));
    resources.ServicesInitialized = true;

    auto& ddgi = resources.Services.EnsureFeature<DDGIProbeFeature>();
    DDGIVolumeDesc volume{};
    volume.Enabled = true;
    volume.WorldId = kAoGiWorldId;
    ddgi.SetActiveVolume(volume);

    const CameraId cameraId = resources.Services.Views().AllocateCamera("AoGiGpuCamera");
    resources.Services.Views().SetCameraData(cameraId, MakeOrthoReverseZCamera(), {kAoNearPlane, kAoFarPlane});
    const ViewId viewId = resources.Services.Views().AllocateView("AoGiGpuView", cameraId);
    resources.Services.Views().SetViewWorldId(viewId, kAoGiWorldId);
    resources.Services.Views().SetViewRenderLayerMask(viewId, RenderLayerMask::Default());
    resources.Services.Views().SetViewTargets(viewId, 0, 0, 0, ViewClearConfig{});
    ASSERT_FALSE(resources.Services.GetEffectivePostProcessSettings(viewId, kAoGiWorldId).IsAOActive())
        << "test requires no active AO PostProcessVolume";

    ASSERT_TRUE(InitializeRecessedPitDepth(resources));

    RenderPipelineNodeRegistry registry;
    Nodes::RegisterEngineNodeTypes(registry);
    RenderPipelineInstance pipelineInstance(resources.Services, registry);
    pipelineInstance.SetBlueprint(MakeAoWorldBlueprint(/*includeWorldPass=*/false));

    RenderGraph::RGResourcePool persistentPool(device);
    RenderGraph::RGTransientPool transientPool(device);
    RenderGraph::RGUploadRing uploadRing(device, 2, 262144);
    RenderGraph::RGFrame frame(device, &persistentPool, &transientPool, &uploadRing);

    float minVisibilityDefault = 1.0f;
    float maxVisibilityDefault = 0.0f;
    ASSERT_TRUE(RunAoFrameAndReadVisibility(device, resources.Services, pipelineInstance, frame, viewId,
                                            resources.DepthTexture, resources.ColorTexture, 0,
                                            minVisibilityDefault, maxVisibilityDefault))
        << "AONode did not publish View.GTAO under an active DDGI volume";

    // Real physical occlusion inside the recessed pit: if AOIntensity stayed at 0,
    // pow(visibility, 0) would collapse every texel to 1.0. Threshold allows for
    // RGBA8_UNORM 1/255 quantization of the contact-scale 0.35 m pit floor (~0.849 -> 217/255).
    EXPECT_LT(minVisibilityDefault, 0.86f)
        << "GI-driven GTAO produced no occlusion (min visibility = " << minVisibilityDefault << ")";
    EXPECT_GT(maxVisibilityDefault, 0.95f)
        << "open plane should stay unoccluded (max visibility = " << maxVisibilityDefault << ")";

    // GI-driven AO without an AO volume matches the contact-scale GI default parameters.
    PostProcessSettings explicitDefault{};
    explicitDefault.AOIntensity = Nodes::AONode::kGiDefaultAOIntensity;
    explicitDefault.AORadius = Nodes::AONode::kGiDefaultAORadius;
    explicitDefault.AOThickness = Nodes::AONode::kGiDefaultAOThickness;
    resources.Services.Views().SetViewPostProcessOverride(viewId, explicitDefault);
    float minVisibilityExplicitDefault = 1.0f;
    float maxVisibilityExplicitDefault = 0.0f;
    ASSERT_TRUE(RunAoFrameAndReadVisibility(device, resources.Services, pipelineInstance, frame, viewId,
                                            resources.DepthTexture, resources.ColorTexture, 1,
                                            minVisibilityExplicitDefault, maxVisibilityExplicitDefault));
    EXPECT_NEAR(minVisibilityDefault, minVisibilityExplicitDefault, 1e-3f)
        << "GI-driven AO defaults must match contact-scale GI default constants";

    // An explicitly authored AO override alongside DDGI still governs the shader parameters.
    PostProcessSettings authoredOverride{};
    authoredOverride.AOIntensity = 3.0f;
    authoredOverride.AORadius = Nodes::AONode::kGiDefaultAORadius;
    authoredOverride.AOThickness = Nodes::AONode::kGiDefaultAOThickness;
    resources.Services.Views().SetViewPostProcessOverride(viewId, authoredOverride);
    float minVisibilityAuthored = 1.0f;
    float maxVisibilityAuthored = 0.0f;
    ASSERT_TRUE(RunAoFrameAndReadVisibility(device, resources.Services, pipelineInstance, frame, viewId,
                                            resources.DepthTexture, resources.ColorTexture, 2,
                                            minVisibilityAuthored, maxVisibilityAuthored));
    EXPECT_LT(minVisibilityAuthored, minVisibilityDefault - 0.05f)
        << "explicit AO intensity=3.0 must darken visibility past GI default ("
        << minVisibilityAuthored << " vs " << minVisibilityDefault << ")";
}

TEST(AONodeWithGI, WorldPassWithoutAoNodeDropsGtaoKeywordUnderActiveDdgi)
{
    AoGiDeclareOptions options{};
    options.IncludeAoNode = false;
    AoGiDeclareObservation observation;
    if (!ObserveAoGiDeclare(options, observation))
        GTEST_SKIP() << "No Vulkan device available";

    EXPECT_TRUE(observation.ReadStateAmbientOcclusionWithGtao);
    EXPECT_FALSE(observation.ReadStateAmbientOcclusionWithoutGtao);
    EXPECT_FALSE(observation.PublishedGtao);
    EXPECT_FALSE(observation.WorldHasGtaoKeyword)
        << "WorldRenderNode must drop MaterialKeyword::GTAO when no AmbientOcclusion node published View.GTAO";
    EXPECT_FALSE(observation.WorldSamplesGtao);
}

TEST(AONodeWithGI, DifferentWorldAndDisabledDdgiSkipAoNodeAndWorldGtaoWithoutAoVolume)
{
    AoGiDeclareOptions otherWorldOptions{};
    otherWorldOptions.ViewWorldId = kAoOtherWorldId;
    AoGiDeclareObservation otherWorldObservation;
    if (!ObserveAoGiDeclare(otherWorldOptions, otherWorldObservation))
        GTEST_SKIP() << "No Vulkan device available";

    EXPECT_FALSE(otherWorldObservation.ReadStateAmbientOcclusionWithGtao);
    EXPECT_FALSE(otherWorldObservation.ScheduledPrepare);
    EXPECT_FALSE(otherWorldObservation.ScheduledSweep);
    EXPECT_FALSE(otherWorldObservation.ScheduledBlur);
    EXPECT_FALSE(otherWorldObservation.ScheduledUpsample);
    EXPECT_FALSE(otherWorldObservation.PublishedGtao);
    EXPECT_FALSE(otherWorldObservation.WorldHasGtaoKeyword);
    EXPECT_FALSE(otherWorldObservation.WorldSamplesGtao);
    EXPECT_FALSE(otherWorldObservation.RequestedGtaoSweepPipeline);

    AoGiDeclareOptions noGiOptions{};
    noGiOptions.DdgiEnabled = false;
    AoGiDeclareObservation noGiObservation;
    ASSERT_TRUE(ObserveAoGiDeclare(noGiOptions, noGiObservation));
    EXPECT_FALSE(noGiObservation.ReadStateAmbientOcclusionWithGtao);
    EXPECT_FALSE(noGiObservation.ScheduledPrepare);
    EXPECT_FALSE(noGiObservation.ScheduledSweep);
    EXPECT_FALSE(noGiObservation.ScheduledBlur);
    EXPECT_FALSE(noGiObservation.ScheduledUpsample);
    EXPECT_FALSE(noGiObservation.PublishedGtao);
    EXPECT_FALSE(noGiObservation.WorldHasGtaoKeyword);
    EXPECT_FALSE(noGiObservation.WorldSamplesGtao);
    EXPECT_FALSE(noGiObservation.RequestedGtaoSweepPipeline);
}

TEST(AONodeWithGI, ActiveAoPostProcessVolumeWithoutDdgiStillRunsAoNodeAndWorldGtao)
{
    AoGiDeclareOptions options{};
    options.DdgiEnabled = false;
    PostProcessSettings postProcess{};
    postProcess.AOIntensity = 1.0f;
    options.PostProcessOverride = postProcess;
    AoGiDeclareObservation observation;
    if (!ObserveAoGiDeclare(options, observation))
        GTEST_SKIP() << "No Vulkan device available";

    EXPECT_TRUE(observation.ReadStateAmbientOcclusionWithGtao);
    EXPECT_TRUE(observation.ScheduledPrepare);
    EXPECT_TRUE(observation.ScheduledSweep);
    EXPECT_TRUE(observation.ScheduledBlur);
    EXPECT_TRUE(observation.ScheduledUpsample);
    EXPECT_TRUE(observation.PublishedGtao);
    EXPECT_TRUE(observation.WorldHasGtaoKeyword);
    EXPECT_TRUE(observation.WorldSamplesGtao);
    if (observation.OffThreadRequestsSupported)
        EXPECT_TRUE(observation.RequestedGtaoSweepPipeline);
}

TEST(AONodeWithGI, PausedViewsUnderActiveDdgiMatchPipelineAoNodePresence)
{
    // Paused from boot: pipeline with AONode warms GTAO keywords and GTAO compute pipelines.
    AoGiDeclareOptions pausedWithAoOptions{};
    pausedWithAoOptions.IncludeAoNode = true;
    pausedWithAoOptions.WorldPaused = true;
    AoGiDeclareObservation pausedWithAo;
    if (!ObserveAoGiDeclare(pausedWithAoOptions, pausedWithAo))
        GTEST_SKIP() << "No Vulkan device available";

    EXPECT_TRUE(pausedWithAo.DeclaredKeywordsHasGtao);
    if (pausedWithAo.OffThreadRequestsSupported)
        EXPECT_TRUE(pausedWithAo.RequestedGtaoSweepPipeline);

    // Paused from boot: pipeline without AONode keeps GTAO off in warm keys.
    AoGiDeclareOptions pausedWithoutAoOptions{};
    pausedWithoutAoOptions.IncludeAoNode = false;
    pausedWithoutAoOptions.WorldPaused = true;
    AoGiDeclareObservation pausedWithoutAo;
    ASSERT_TRUE(ObserveAoGiDeclare(pausedWithoutAoOptions, pausedWithoutAo));
    EXPECT_FALSE(pausedWithoutAo.DeclaredKeywordsHasGtao);
    EXPECT_FALSE(pausedWithoutAo.RequestedGtaoSweepPipeline);

    // Paused after a live draw: both WITH and WITHOUT AONode keep parity with the pipeline.
    IDevice* device = SharedHeadlessDevice();
    ASSERT_NE(device, nullptr);
    VerifyPausedAfterLiveDraw(device, /*includeAoNode=*/true, /*letterboxed=*/false, /*expectGtao=*/true);
    VerifyPausedAfterLiveDraw(device, /*includeAoNode=*/false, /*letterboxed=*/false, /*expectGtao=*/false);
}

TEST(AONodeWithGI, LetterboxedViewUnderActiveDdgiSkipsAoNodePrewarmAndWorldGtao)
{
    AoGiDeclareOptions liveOptions{};
    liveOptions.Letterboxed = true;
    AoGiDeclareObservation liveObservation;
    if (!ObserveAoGiDeclare(liveOptions, liveObservation))
        GTEST_SKIP() << "No Vulkan device available";

    EXPECT_FALSE(liveObservation.ReadStateAmbientOcclusionWithGtao);
    EXPECT_FALSE(liveObservation.ScheduledPrepare);
    EXPECT_FALSE(liveObservation.ScheduledSweep);
    EXPECT_FALSE(liveObservation.ScheduledBlur);
    EXPECT_FALSE(liveObservation.ScheduledUpsample);
    EXPECT_FALSE(liveObservation.PublishedGtao);
    EXPECT_FALSE(liveObservation.WorldHasGtaoKeyword);
    EXPECT_FALSE(liveObservation.DeclaredKeywordsHasGtao);
    EXPECT_FALSE(liveObservation.WorldSamplesGtao);
    EXPECT_FALSE(liveObservation.RequestedGtaoSweepPipeline);

    AoGiDeclareOptions pausedOptions = liveOptions;
    pausedOptions.WorldPaused = true;
    AoGiDeclareObservation pausedObservation;
    ASSERT_TRUE(ObserveAoGiDeclare(pausedOptions, pausedObservation));
    EXPECT_FALSE(pausedObservation.DeclaredKeywordsHasGtao);
    EXPECT_FALSE(pausedObservation.RequestedGtaoSweepPipeline);

    IDevice* device = SharedHeadlessDevice();
    ASSERT_NE(device, nullptr);
    VerifyPausedAfterLiveDraw(device, /*includeAoNode=*/true, /*letterboxed=*/true, /*expectGtao=*/false);
}

TEST(AONodeWithGI, UnrelatedHigherPriorityVolumePreservesAuthoredAo)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    SharedDeviceReleaseRetirement retirement;
    ScopedAoGpuResources resources(device);
    ASSERT_TRUE(resources.Services.Initialize(device));
    resources.ServicesInitialized = true;

    ECS::World world(nullptr);
    RenderExtractionSystem extraction(&resources.Services);
    const uint64_t worldId = world.GetWorldId();

    const CameraId cameraId = resources.Services.Views().AllocateCamera("AoPreservationCamera");
    resources.Services.Views().SetCameraData(cameraId, MakeOrthoReverseZCamera(), {kAoNearPlane, kAoFarPlane});
    resources.Services.Views().SetCameraVolumeLayers(cameraId, RenderLayerMask::All());
    const ViewId viewId = resources.Services.Views().AllocateView("AoPreservationView", cameraId);
    resources.Services.Views().SetViewWorldId(viewId, worldId);
    resources.Services.Views().SetViewRenderLayerMask(viewId, RenderLayerMask::Default());

    Components::PostProcessVolume authoredAoVolume{};
    authoredAoVolume.Priority = 0;
    authoredAoVolume.Weight = 1.0f;
    authoredAoVolume.IsGlobal = true;
    Components::AmbientOcclusionEffect authoredAo{};
    authoredAo.Enabled = true;
    authoredAo.Intensity = 0.8f;
    authoredAo.Radius = 2.25f;
    authoredAo.Thickness = 1.4f;
    auto aoEntity = world.Create();
    aoEntity.Set(Components::WorldTransform{});
    aoEntity.Set(authoredAoVolume);
    aoEntity.Set(authoredAo);

    // Higher-priority overlapping volume carrying only ColorGradeEffect (no AmbientOcclusionEffect).
    Components::PostProcessVolume colorGradeVolume{};
    colorGradeVolume.Priority = 10;
    colorGradeVolume.Weight = 1.0f;
    colorGradeVolume.IsGlobal = true;
    Components::ColorGradeEffect colorGrade{};
    colorGrade.Enabled = true;
    colorGrade.Saturation = 1.35f;
    auto gradeEntity = world.Create();
    gradeEntity.Set(Components::WorldTransform{});
    gradeEntity.Set(colorGradeVolume);
    gradeEntity.Set(colorGrade);

    ExtractAndVerifyAuthoredAoPreserved(world, extraction, resources.Services, viewId, worldId,
                                        "global overlapping color-grade volume");

    // Local overlapping volume containing the camera at full spatial weight preserves authored AO too.
    colorGradeVolume.IsGlobal = false;
    colorGradeVolume.BlendDistance = 1.0f;
    gradeEntity.Set(colorGradeVolume);
    ExtractAndVerifyAuthoredAoPreserved(world, extraction, resources.Services, viewId, worldId,
                                        "local overlapping color-grade volume");
}

TEST(AONodeWithGI, DisabledAoGlobalVolumeSuppressesGiAoWithoutClobberingCameraExposureOrLeavingStaleGtao)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    SharedDeviceReleaseRetirement retirement;
    ScopedAoGpuResources resources(device);
    ASSERT_TRUE(resources.Services.Initialize(device));
    resources.ServicesInitialized = true;
    ASSERT_TRUE(resources.Services.EnsureFeature<ImageBasedLightingFeature>().Initialize(device));

    ECS::World world(nullptr);
    RenderExtractionSystem extraction(&resources.Services);
    const uint64_t worldId = world.GetWorldId();

    auto& ddgi = resources.Services.EnsureFeature<DDGIProbeFeature>();
    DDGIVolumeDesc ddgiVolume{};
    ddgiVolume.Enabled = true;
    ddgiVolume.WorldId = worldId;
    ddgi.SetActiveVolume(ddgiVolume);

    const CameraId cameraId = resources.Services.Views().AllocateCamera("AoDisableCamera");
    resources.Services.Views().SetCameraData(cameraId, MakeOrthoReverseZCamera(), {kAoNearPlane, kAoFarPlane});
    resources.Services.Views().SetCameraVolumeLayers(cameraId, RenderLayerMask::All());
    ViewRegistry::CameraExposure cameraExposure{};
    cameraExposure.Mode = static_cast<int32>(Components::ExposureMode::Auto);
    cameraExposure.AutoExposureMinEv = -4.0f;
    cameraExposure.AutoExposureMaxEv = 14.0f;
    cameraExposure.ExposureCompensation = 0.5f;
    resources.Services.Views().SetCameraExposure(cameraId, cameraExposure);

    const ViewId viewId = resources.Services.Views().AllocateView("AoDisableView", cameraId);
    resources.Services.Views().SetViewWorldId(viewId, worldId);
    resources.Services.Views().SetViewRenderLayerMask(viewId, RenderLayerMask::Default());
    ViewClearConfig clearConfig{};
    clearConfig.clearColor = true;
    clearConfig.clearDepth = true;
    clearConfig.clearDepthValue = ReverseZ::kClearFar;
    resources.Services.Views().SetViewTargets(viewId, 0, 0, 0, clearConfig);

    Components::PostProcessVolume baseVolume{};
    baseVolume.Priority = 0;
    baseVolume.Weight = 1.0f;
    baseVolume.IsGlobal = true;
    Components::ColorGradeEffect baseGrade{};
    baseGrade.Enabled = true;
    baseGrade.Contrast = 1.2f;
    auto baseEntity = world.Create();
    baseEntity.Set(Components::WorldTransform{});
    baseEntity.Set(baseVolume);
    baseEntity.Set(baseGrade);

    RenderPipelineNodeRegistry registry;
    Nodes::RegisterEngineNodeTypes(registry);
    RenderPipelineInstance pipelineInstance(resources.Services, registry);
    pipelineInstance.SetBlueprint(MakeAoWorldBlueprint(/*includeWorldPass=*/true, /*includeAoNode=*/true));

    RenderGraph::RGResourcePool persistentPool(device);
    RenderGraph::RGTransientPool transientPool(device);
    RenderGraph::RGUploadRing uploadRing(device, 2, 262144);
    RenderGraph::RGFrame frame(device, &persistentPool, &transientPool, &uploadRing);

    // Frame 0: DDGI runs GTAO alongside the base global volume and camera Auto exposure.
    bool publishedBefore = false;
    bool worldGtaoBefore = false;
    ExtractAndDeclareAoDisableFrame(world, extraction, resources.Services, pipelineInstance, frame, viewId, 0,
                                    publishedBefore, worldGtaoBefore);
    const PostProcessSettings settingsBefore = resources.Services.GetEffectivePostProcessSettings(viewId, worldId);
    EXPECT_TRUE(publishedBefore);
    EXPECT_TRUE(worldGtaoBefore);
    EXPECT_TRUE(settingsBefore.AutoExposureActive);
    EXPECT_FLOAT_EQ(settingsBefore.AutoExposureMinEv, -4.0f);
    EXPECT_FLOAT_EQ(settingsBefore.AutoExposureMaxEv, 14.0f);
    EXPECT_FLOAT_EQ(settingsBefore.AutoExposureBiasEv, 0.5f);
    EXPECT_FLOAT_EQ(settingsBefore.ColorGradeContrast, 1.2f);
    EXPECT_FLOAT_EQ(settingsBefore.AOAuthoredWeight, 0.0f);

    // Frame 1: a higher-priority global volume with AmbientOcclusionEffect{Enabled = false} disables
    // GI-driven GTAO, clears View.GTAO publication and MaterialKeyword::GTAO, and preserves camera
    // Auto exposure and base ColorGrade settings.
    Components::PostProcessVolume disableAoVolume{};
    disableAoVolume.Priority = 10;
    disableAoVolume.Weight = 1.0f;
    disableAoVolume.IsGlobal = true;
    Components::AmbientOcclusionEffect disabledAo{};
    disabledAo.Enabled = false;
    auto disableEntity = world.Create();
    disableEntity.Set(Components::WorldTransform{});
    disableEntity.Set(disableAoVolume);
    disableEntity.Set(disabledAo);

    bool publishedAfter = true;
    bool worldGtaoAfter = true;
    ExtractAndDeclareAoDisableFrame(world, extraction, resources.Services, pipelineInstance, frame, viewId, 1,
                                    publishedAfter, worldGtaoAfter);
    const PostProcessSettings settingsAfter = resources.Services.GetEffectivePostProcessSettings(viewId, worldId);
    EXPECT_FALSE(publishedAfter);
    EXPECT_FALSE(worldGtaoAfter);
    EXPECT_FALSE(Nodes::AONode::IsActiveForView(resources.Services, viewId, worldId));
    EXPECT_FLOAT_EQ(settingsAfter.AOAuthoredWeight, 1.0f);
    EXPECT_FLOAT_EQ(settingsAfter.AOIntensity, 0.0f);
    EXPECT_TRUE(settingsAfter.AutoExposureActive);
    EXPECT_FLOAT_EQ(settingsAfter.AutoExposureMinEv, -4.0f);
    EXPECT_FLOAT_EQ(settingsAfter.AutoExposureMaxEv, 14.0f);
    EXPECT_FLOAT_EQ(settingsAfter.AutoExposureBiasEv, 0.5f);
    EXPECT_FLOAT_EQ(settingsAfter.Exposure, settingsBefore.Exposure);
    EXPECT_FLOAT_EQ(settingsAfter.ColorGradeContrast, 1.2f);
}

TEST(AONodeWithGI, AuthoredAoEffectOverrideAndBlendBandControlGiDrivenAoSmoothly)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    // Explicit AmbientOcclusionEffect{Enabled = false} and {Enabled = true, Intensity = 0} extract
    // AOAuthoredWeight = 1.0, AOIntensity = 0.0, HasAmbientOcclusion = true.
    Components::AmbientOcclusionEffect disabledEffect{};
    disabledEffect.Enabled = false;
    const PostProcessExtractedVolume disabledVolume = ExtractAmbientOcclusionVolume(disabledEffect);
    ASSERT_TRUE(disabledVolume.HasAmbientOcclusion);
    EXPECT_FLOAT_EQ(disabledVolume.Settings.AOAuthoredWeight, 1.0f);
    EXPECT_FLOAT_EQ(disabledVolume.Settings.AOIntensity, 0.0f);

    Components::AmbientOcclusionEffect zeroIntensityEffect{};
    zeroIntensityEffect.Enabled = true;
    zeroIntensityEffect.Intensity = 0.0f;
    const PostProcessExtractedVolume zeroVolume = ExtractAmbientOcclusionVolume(zeroIntensityEffect);
    ASSERT_TRUE(zeroVolume.HasAmbientOcclusion);
    EXPECT_FLOAT_EQ(zeroVolume.Settings.AOAuthoredWeight, 1.0f);
    EXPECT_FLOAT_EQ(zeroVolume.Settings.AOIntensity, 0.0f);

    SettingsBlendGroupMask aoGroup = SettingsBlendGroupMask::None();
    aoGroup.Set(Rendering::SettingsBlendGroup::AmbientOcclusion, true);
    const PostProcessSettings baseSettings{};
    const PostProcessSettings blendedHalf =
        BlendPostProcessSettings(baseSettings, disabledVolume.Settings, 0.5f, aoGroup);
    const PostProcessSettings blendedFull =
        BlendPostProcessSettings(baseSettings, disabledVolume.Settings, 1.0f, aoGroup);
    // An unrelated volume (AmbientOcclusion group off) must not dilute AOAuthoredWeight.
    const PostProcessSettings afterUnrelated =
        BlendPostProcessSettings(blendedFull, PostProcessSettings{}, 1.0f, SettingsBlendGroupMask::None());
    EXPECT_FLOAT_EQ(blendedHalf.AOAuthoredWeight, 0.5f);
    EXPECT_FLOAT_EQ(blendedFull.AOAuthoredWeight, 1.0f);
    EXPECT_FLOAT_EQ(afterUnrelated.AOAuthoredWeight, 1.0f);
    EXPECT_FLOAT_EQ(afterUnrelated.AOIntensity, 0.0f);

    // Explicitly disabled AO volume suppresses GI-driven AO even after an unrelated volume blends.
    AoGiDeclareOptions disabledOverrideOptions{};
    disabledOverrideOptions.PostProcessOverride = afterUnrelated;
    AoGiDeclareObservation disabledObservation;
    ASSERT_TRUE(ObserveAoGiDeclare(disabledOverrideOptions, disabledObservation));
    EXPECT_FALSE(disabledObservation.ReadStateAmbientOcclusionWithGtao);
    EXPECT_FALSE(disabledObservation.ScheduledSweep);
    EXPECT_FALSE(disabledObservation.PublishedGtao);
    EXPECT_FALSE(disabledObservation.WorldHasGtaoKeyword);

    // Explicitly zero-intensity AO volume also suppresses GI-driven AO.
    AoGiDeclareOptions zeroOverrideOptions{};
    zeroOverrideOptions.PostProcessOverride = zeroVolume.Settings;
    AoGiDeclareObservation zeroObservation;
    ASSERT_TRUE(ObserveAoGiDeclare(zeroOverrideOptions, zeroObservation));
    EXPECT_FALSE(zeroObservation.ReadStateAmbientOcclusionWithGtao);
    EXPECT_FALSE(zeroObservation.PublishedGtao);
    EXPECT_FALSE(zeroObservation.WorldHasGtaoKeyword);

    // Local blend band w = 0.0 -> 0.5 -> 1.0 fades GI-driven AO smoothly with zero snap.
    SharedDeviceReleaseRetirement retirement;
    ScopedAoGpuResources resources(device);
    ASSERT_TRUE(resources.Services.Initialize(device));
    resources.ServicesInitialized = true;

    auto& ddgi = resources.Services.EnsureFeature<DDGIProbeFeature>();
    DDGIVolumeDesc ddgiVolume{};
    ddgiVolume.Enabled = true;
    ddgiVolume.WorldId = kAoGiWorldId;
    ddgi.SetActiveVolume(ddgiVolume);

    const CameraId cameraId = resources.Services.Views().AllocateCamera("AoGiBlendCamera");
    resources.Services.Views().SetCameraData(cameraId, MakeOrthoReverseZCamera(), {kAoNearPlane, kAoFarPlane});
    const ViewId viewId = resources.Services.Views().AllocateView("AoGiBlendView", cameraId);
    resources.Services.Views().SetViewWorldId(viewId, kAoGiWorldId);
    resources.Services.Views().SetViewRenderLayerMask(viewId, RenderLayerMask::Default());
    resources.Services.Views().SetViewTargets(viewId, 0, 0, 0, ViewClearConfig{});
    ASSERT_TRUE(InitializeRecessedPitDepth(resources));

    RenderPipelineNodeRegistry registry;
    Nodes::RegisterEngineNodeTypes(registry);
    RenderPipelineInstance pipelineInstance(resources.Services, registry);
    pipelineInstance.SetBlueprint(MakeAoWorldBlueprint(/*includeWorldPass=*/false));

    RenderGraph::RGResourcePool persistentPool(device);
    RenderGraph::RGTransientPool transientPool(device);
    RenderGraph::RGUploadRing uploadRing(device, 2, 262144);
    RenderGraph::RGFrame frame(device, &persistentPool, &transientPool, &uploadRing);

    // Weight 0.0: full GI default intensity (1.0).
    resources.Services.Views().SetViewPostProcessOverride(viewId, baseSettings);
    ASSERT_TRUE(Nodes::AONode::IsActiveForView(resources.Services, viewId, kAoGiWorldId));
    float minVisibilityWeightZero = 1.0f;
    float maxVisibilityWeightZero = 0.0f;
    ASSERT_TRUE(RunAoFrameAndReadVisibility(device, resources.Services, pipelineInstance, frame, viewId,
                                            resources.DepthTexture, resources.ColorTexture, 0,
                                            minVisibilityWeightZero, maxVisibilityWeightZero));
    EXPECT_LT(minVisibilityWeightZero, 0.86f);

    // Weight 0.5: effective intensity 0.5 produces smooth intermediate visibility (no snap to 1.0).
    resources.Services.Views().SetViewPostProcessOverride(viewId, blendedHalf);
    ASSERT_TRUE(Nodes::AONode::IsActiveForView(resources.Services, viewId, kAoGiWorldId));
    float minVisibilityWeightHalf = 1.0f;
    float maxVisibilityWeightHalf = 0.0f;
    ASSERT_TRUE(RunAoFrameAndReadVisibility(device, resources.Services, pipelineInstance, frame, viewId,
                                            resources.DepthTexture, resources.ColorTexture, 1,
                                            minVisibilityWeightHalf, maxVisibilityWeightHalf));
    EXPECT_GT(minVisibilityWeightHalf, minVisibilityWeightZero + 0.02f)
        << "half-blended disabled AO volume should lighten visibility ("
        << minVisibilityWeightHalf << " vs " << minVisibilityWeightZero << ")";
    EXPECT_LT(minVisibilityWeightHalf, 0.98f)
        << "half-blended disabled AO volume must not snap straight to unoccluded ("
        << minVisibilityWeightHalf << ")";

    // Weight 1.0: effective intensity 0.0 cleanly deactivates AONode.
    resources.Services.Views().SetViewPostProcessOverride(viewId, blendedFull);
    EXPECT_FALSE(Nodes::AONode::IsActiveForView(resources.Services, viewId, kAoGiWorldId));
    float minVisibilityWeightOne = 1.0f;
    float maxVisibilityWeightOne = 0.0f;
    EXPECT_FALSE(RunAoFrameAndReadVisibility(device, resources.Services, pipelineInstance, frame, viewId,
                                             resources.DepthTexture, resources.ColorTexture, 2,
                                             minVisibilityWeightOne, maxVisibilityWeightOne));
}

namespace
{
uint64_t TextureMipChainBytes(uint32_t width, uint32_t height, uint32_t mipLevels, uint32_t bytesPerTexel)
{
    uint64_t total = 0;
    for (uint32_t mip = 0; mip < mipLevels; ++mip)
    {
        const uint32_t mipWidth = std::max(1u, width >> mip);
        const uint32_t mipHeight = std::max(1u, height >> mip);
        total += static_cast<uint64_t>(mipWidth) * mipHeight * bytesPerTexel;
    }
    return total;
}

uint32_t FormatBytesPerTexel(uint32_t formatValue)
{
    switch (static_cast<TextureFormat>(formatValue))
    {
    case TextureFormat::R32_FLOAT:
    case TextureFormat::RGBA8_UNORM:
        return 4u;
    case TextureFormat::R32G32_FLOAT:
    case TextureFormat::R16G16B16A16_FLOAT:
        return 8u;
    default:
        return 0u;
    }
}

TextureDesc MakeAoRectTargetDesc(uint32_t width, uint32_t height, TextureFormat format, uint32_t usage)
{
    TextureDesc descriptor{};
    descriptor.width = width;
    descriptor.height = height;
    descriptor.depth = 1;
    descriptor.mipLevels = 1;
    descriptor.arrayLayers = 1;
    descriptor.sampleCount = 1;
    descriptor.format = static_cast<uint32_t>(format);
    descriptor.usage = usage;
    return descriptor;
}

void VerifyAoNodeAllocation(IDevice* device, uint32_t width, uint32_t height, const char* qualityName,
                            uint32_t expectedDivisor, AmbientOcclusionLimit limit = AmbientOcclusionLimit::High)
{
    SCOPED_TRACE(::testing::Message() << "quality " << qualityName << ", limit " << static_cast<int>(limit));
    SharedDeviceReleaseRetirement retirement;
    ScopedAoGpuResources resources(device);
    ASSERT_TRUE(resources.Services.Initialize(device));
    resources.ServicesInitialized = true;
    resources.Services.SetAmbientOcclusionLimit(limit);

    const CameraId cameraId = resources.Services.Views().AllocateCamera("AoMemCamera");
    resources.Services.Views().SetCameraData(cameraId, MakeOrthoReverseZCamera(), {kAoNearPlane, kAoFarPlane});
    const ViewId viewId = resources.Services.Views().AllocateView("AoMemView", cameraId);
    resources.Services.Views().SetViewWorldId(viewId, kAoGiWorldId);
    resources.Services.Views().SetViewRenderLayerMask(viewId, RenderLayerMask::Default());
    resources.Services.Views().SetViewTargets(viewId, 0, 0, 0, ViewClearConfig{});
    PostProcessSettings settings{};
    settings.AOIntensity = 1.0f;
    resources.Services.Views().SetViewPostProcessOverride(viewId, settings);

    RenderPipelineBlueprint blueprint = MakeAoWorldBlueprint(/*includeWorldPass=*/false, /*includeAoNode=*/true);
    blueprint.passes[1].passJson =
        std::string(R"({"quality":")") + qualityName + R"(","temporal":true})";

    RenderPipelineNodeRegistry registry;
    Nodes::RegisterEngineNodeTypes(registry);
    RenderPipelineInstance pipelineInstance(resources.Services, registry);
    pipelineInstance.SetBlueprint(blueprint);

    RenderGraph::RGResourcePool persistentPool(device);
    RenderGraph::RGTransientPool transientPool(device);
    RenderGraph::RGUploadRing uploadRing(device, 2, 262144);
    RenderGraph::RGFrame frame(device, &persistentPool, &transientPool, &uploadRing);

    frame.BeginFrame(0);
    const RenderGraph::RGTexture colorTarget = frame.ImportPersistentTexture(
        "AoMem.Color", MakeAoRectTargetDesc(width, height, TextureFormat::RGBA8_UNORM,
                                            static_cast<uint32_t>(TextureUsage::RenderTarget |
                                                                  TextureUsage::ShaderResource)));
    const RenderGraph::RGTexture depthTarget = frame.ImportPersistentTexture(
        "AoMem.Depth", MakeAoRectTargetDesc(width, height, TextureFormat::R32_FLOAT,
                                            static_cast<uint32_t>(TextureUsage::ShaderResource |
                                                                  TextureUsage::UnorderedAccess)));
    const std::vector<ViewTargetsRG> viewTargets = {ViewTargetsRG{viewId, colorTarget, depthTarget, {}}};
    const std::vector<ViewDesc> views(resources.Services.Views().GetViews().begin(),
                                      resources.Services.Views().GetViews().end());
    pipelineInstance.Declare(frame, viewTargets, views);

    const uint32_t expectedAoW = (width + expectedDivisor - 1u) / expectedDivisor;
    const uint32_t expectedAoH = (height + expectedDivisor - 1u) / expectedDivisor;
    const uint32_t expectedMipW = std::max(1u, width >> 1);
    const uint32_t expectedMipH = std::max(1u, height >> 1);
    uint32_t expectedLevels = 1u;
    for (uint32_t extent = std::max(expectedMipW, expectedMipH); extent > 1u && expectedLevels < 5u; extent >>= 1)
        ++expectedLevels;

    const std::string poolBase = "Pipeline.GTAO.View" + std::to_string(static_cast<uint32_t>(viewId));
    const RenderGraph::RGGraph& graph = frame.Graph();
    bool sawDepthMips = false;
    bool sawGuide = false;
    bool sawRaw = false;
    bool sawDenoised = false;
    bool sawHistory0 = false;
    bool sawHistory1 = false;
    bool sawOutput = false;
    uint64_t totalAoBytes = 0;
    for (size_t index = 0; index < graph.ResourceCount(); ++index)
    {
        const auto id = static_cast<RenderGraph::RGResourceId>(index);
        const RenderGraph::RGResourceDesc& desc = graph.ResourceDesc(id);
        if (desc.Kind != RenderGraph::RGResourceKind::Texture || !desc.Name)
            continue;
        const std::string_view name(desc.Name);
        if (!name.starts_with("GTAO.") && !name.starts_with(poolBase))
            continue;
        totalAoBytes += TextureMipChainBytes(desc.Width, desc.Height, desc.MipLevels, FormatBytesPerTexel(desc.Format));
        if (name == poolBase + ".DepthMips")
        {
            sawDepthMips = true;
            EXPECT_EQ(desc.Width, expectedMipW);
            EXPECT_EQ(desc.Height, expectedMipH);
            EXPECT_EQ(desc.MipLevels, expectedLevels);
            EXPECT_EQ(desc.Format, static_cast<uint32_t>(TextureFormat::R32_FLOAT));
        }
        else if (name == "GTAO.Guide")
        {
            sawGuide = true;
            EXPECT_EQ(desc.Width, expectedAoW);
            EXPECT_EQ(desc.Height, expectedAoH);
            EXPECT_EQ(desc.Format, static_cast<uint32_t>(TextureFormat::R32G32_FLOAT));
        }
        else if (name == "GTAO.Raw")
        {
            sawRaw = true;
            EXPECT_EQ(desc.Width, expectedAoW);
            EXPECT_EQ(desc.Height, expectedAoH);
            EXPECT_EQ(desc.Format, static_cast<uint32_t>(TextureFormat::RGBA8_UNORM));
        }
        else if (name == "GTAO.Denoised")
        {
            sawDenoised = true;
            EXPECT_EQ(desc.Width, expectedAoW);
            EXPECT_EQ(desc.Height, expectedAoH);
            EXPECT_EQ(desc.Format, static_cast<uint32_t>(TextureFormat::RGBA8_UNORM));
        }
        else if (name == poolBase + ".History0")
        {
            sawHistory0 = true;
            EXPECT_EQ(desc.Width, expectedAoW);
            EXPECT_EQ(desc.Height, expectedAoH);
            EXPECT_EQ(desc.Format, static_cast<uint32_t>(TextureFormat::RGBA8_UNORM));
        }
        else if (name == poolBase + ".History1")
        {
            sawHistory1 = true;
            EXPECT_EQ(desc.Width, expectedAoW);
            EXPECT_EQ(desc.Height, expectedAoH);
            EXPECT_EQ(desc.Format, static_cast<uint32_t>(TextureFormat::RGBA8_UNORM));
        }
        else if (name == poolBase)
        {
            sawOutput = true;
            EXPECT_EQ(desc.Width, width);
            EXPECT_EQ(desc.Height, height);
            EXPECT_EQ(desc.Format, static_cast<uint32_t>(TextureFormat::RGBA8_UNORM));
        }
    }

    EXPECT_TRUE(sawDepthMips);
    EXPECT_TRUE(sawGuide);
    EXPECT_TRUE(sawRaw);
    EXPECT_TRUE(sawDenoised);
    EXPECT_TRUE(sawHistory0);
    EXPECT_TRUE(sawHistory1);
    EXPECT_EQ(sawOutput, expectedDivisor > 1u);

    const uint64_t expectedDepthBytes = TextureMipChainBytes(expectedMipW, expectedMipH, expectedLevels, 4u);
    const uint64_t expectedOutputBytes = expectedDivisor > 1u ? static_cast<uint64_t>(width) * height * 4u : 0u;
    const uint64_t expectedAoTexels = static_cast<uint64_t>(expectedAoW) * expectedAoH;
    // Guide (8) + Raw (4) + Denoised (4) + 2*History (8) + 2*Surface (16) = 40 bytes per AO texel.
    const uint64_t expectedTotalBytes = expectedDepthBytes + expectedOutputBytes + expectedAoTexels * 40u;
    EXPECT_EQ(totalAoBytes, expectedTotalBytes);
}
} // namespace

// The limit changes between two frames of a view that keeps its nodes and its history: down, off and up again. Every
// step draws occlusion into the pit, at the resolution of its own quality, and Off publishes nothing.
TEST(AONodeWithGI, TheAmbientOcclusionLimitChangesARunningView)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    SharedDeviceReleaseRetirement retirement;
    ScopedAoGpuResources resources(device);
    ASSERT_TRUE(resources.Services.Initialize(device));
    resources.ServicesInitialized = true;

    const CameraId cameraId = resources.Services.Views().AllocateCamera("AoLimitCamera");
    resources.Services.Views().SetCameraData(cameraId, MakeOrthoReverseZCamera(), {kAoNearPlane, kAoFarPlane});
    const ViewId viewId = resources.Services.Views().AllocateView("AoLimitView", cameraId);
    resources.Services.Views().SetViewWorldId(viewId, kAoGiWorldId);
    resources.Services.Views().SetViewRenderLayerMask(viewId, RenderLayerMask::Default());
    resources.Services.Views().SetViewTargets(viewId, 0, 0, 0, ViewClearConfig{});
    PostProcessSettings settings{};
    settings.AOIntensity = 1.0f;
    resources.Services.Views().SetViewPostProcessOverride(viewId, settings);
    ASSERT_TRUE(InitializeRecessedPitDepth(resources));

    RenderPipelineBlueprint blueprint = MakeAoWorldBlueprint(/*includeWorldPass=*/false);
    blueprint.passes[1].passJson = R"({"quality":"high","temporal":true})";
    RenderPipelineNodeRegistry registry;
    Nodes::RegisterEngineNodeTypes(registry);
    RenderPipelineInstance pipelineInstance(resources.Services, registry);
    pipelineInstance.SetBlueprint(blueprint);

    RenderGraph::RGResourcePool persistentPool(device);
    RenderGraph::RGTransientPool transientPool(device);
    RenderGraph::RGUploadRing uploadRing(device, 2, 262144);
    RenderGraph::RGFrame frame(device, &persistentPool, &transientPool, &uploadRing);
    const auto sweepWidth = [&frame]() -> uint32_t
    {
        const RenderGraph::RGGraph& graph = frame.Graph();
        for (size_t index = 0; index < graph.ResourceCount(); ++index)
            if (const auto& desc = graph.ResourceDesc(static_cast<RenderGraph::RGResourceId>(index));
                desc.Name && std::string_view(desc.Name) == "GTAO.Raw")
                return desc.Width;
        return 0u;
    };

    struct Step
    {
        AmbientOcclusionLimit Limit;
        uint32_t SweepWidth;
    };
    constexpr Step kSteps[] = {{AmbientOcclusionLimit::High, kAoTestExtent},
                               {AmbientOcclusionLimit::Low, kAoTestExtent / 4u},
                               {AmbientOcclusionLimit::Off, 0u},
                               {AmbientOcclusionLimit::Medium, kAoTestExtent / 2u},
                               {AmbientOcclusionLimit::High, kAoTestExtent}};
    uint64_t frameIndex = 0;
    for (const Step& step : kSteps)
        for (int repeat = 0; repeat < 2; ++repeat)
        {
            SCOPED_TRACE(::testing::Message() << "frame " << frameIndex << ", limit " << static_cast<int>(step.Limit));
            resources.Services.SetAmbientOcclusionLimit(step.Limit);
            float minVisibility = 1.0f;
            float maxVisibility = 0.0f;
            const bool drawn = RunAoFrameAndReadVisibility(device, resources.Services, pipelineInstance, frame, viewId,
                                                           resources.DepthTexture, resources.ColorTexture,
                                                           frameIndex++, minVisibility, maxVisibility);
            EXPECT_EQ(drawn, step.Limit != AmbientOcclusionLimit::Off);
            EXPECT_EQ(sweepWidth(), step.SweepWidth);
            if (!drawn)
                continue;
            EXPECT_LT(minVisibility, 0.95f) << "the pit is occluded";
            EXPECT_GT(maxVisibility, 0.95f) << "the open plane is not";
        }
}

TEST(AONodeWithGI, AoNodeAllocatesHalfResDepthMipsRgba8TargetsAndLowPreset)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    Nodes::AONode lowNode;
    std::string error;
    EXPECT_TRUE(lowNode.Initialize("AO", R"({"quality":"low","temporal":true})", &error)) << error;

    VerifyAoNodeAllocation(device, 128u, 72u, "medium", 2u);
    VerifyAoNodeAllocation(device, 129u, 77u, "low", 4u);
    VerifyAoNodeAllocation(device, 128u, 72u, "high", 1u);
}

// A limit below the graph's quality gives the targets of the lower quality, and a limit above it changes nothing.
TEST(AONodeWithGI, TheAmbientOcclusionLimitGivesTheTargetsOfTheLowerQuality)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    using Limit = AmbientOcclusionLimit;
    VerifyAoNodeAllocation(device, 128u, 72u, "ultra", 1u, Limit::High);
    VerifyAoNodeAllocation(device, 128u, 72u, "high", 2u, Limit::Medium);
    VerifyAoNodeAllocation(device, 129u, 77u, "high", 4u, Limit::Low);
    VerifyAoNodeAllocation(device, 128u, 72u, "medium", 2u, Limit::High);
    VerifyAoNodeAllocation(device, 128u, 72u, "low", 4u, Limit::Medium);
}
