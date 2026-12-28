// World-pass G-buffer slice declaration tests for ReflectionsProvider and
// WorldRenderNode across MSAA DDGI, single-sample DDGI without SSR, and
// single-sample DDGI with SSR. Part of RenderPipelineDeclareTests.

#include "Assets/ModelAsset.h"
#include "Engine/Rendering/DDGIProbeFeature.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/Pipeline/Nodes/EngineNodeTypes.h"
#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "Engine/Rendering/WorldDrawTypes.h"
#include "EngineLogCapture.h"
#include "Mathematics/Matrix4x4.h"
#include "RGPassQuery.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/HzbCullingStrategy.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "TestCameraEye.h"
#include "TestDeviceHelper.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Engine::Renderer::Pipeline;
namespace RGQuery = GameEngine::Testing::RGQuery;

namespace
{
constexpr uint32_t kTestTargetExtent = 64u;
constexpr CameraRanges kTestCameraRanges{0.1f, 1000.0f};
// Exceeds DDGISceneService's 200 ms structural idle gate so the software DDGI
// lane builds its BVH scene buffers on frame 0.
constexpr float kSoftwareDdgiSettleDeltaSeconds = 0.25f;

struct SliceTestFramePools
{
    RenderGraph::RGResourcePool Persistent;
    RenderGraph::RGTransientPool Transient;
    RenderGraph::RGUploadRing Ring;

    explicit SliceTestFramePools(IDevice* device) : Persistent(device), Transient(device), Ring(device, 2, 262144) {}
};

TextureDesc MakeColorTargetDesc(uint32_t sampleCount)
{
    TextureDesc desc{};
    desc.width = kTestTargetExtent;
    desc.height = kTestTargetExtent;
    desc.depth = 1;
    desc.mipLevels = 1;
    desc.arrayLayers = 1;
    desc.sampleCount = sampleCount;
    desc.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    desc.usage = static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource);
    return desc;
}

TextureDesc MakeDepthTargetDesc(uint32_t sampleCount)
{
    TextureDesc desc{};
    desc.width = kTestTargetExtent;
    desc.height = kTestTargetExtent;
    desc.depth = 1;
    desc.mipLevels = 1;
    desc.arrayLayers = 1;
    desc.sampleCount = sampleCount;
    desc.format = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
    desc.usage = static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource);
    return desc;
}

// Prefers a ray-query device (Vulkan or Metal) and falls back to the initial
// Vulkan software-DDGI device without constructing a second Vulkan device.
std::unique_ptr<IDevice> CreateDdgiSliceTestDevice()
{
    std::unique_ptr<IDevice> vulkanDevice = CreateVulkanDeviceFast();
    if (vulkanDevice && vulkanDevice->GetCapabilities().supportsRayQuery)
        return vulkanDevice;

    DeviceDesc metalDesc{};
    metalDesc.preferredAPI = GraphicsAPI::Metal;
    std::unique_ptr<IDevice> metalDevice = DeviceFactory::CreateDevice(metalDesc);
    if (metalDevice && metalDevice->Initialize(metalDesc))
    {
        if (metalDevice->GetAPI() == GraphicsAPI::Metal && metalDevice->GetCapabilities().supportsRayQuery)
        {
            if (vulkanDevice)
                vulkanDevice->Shutdown();
            return metalDevice;
        }
        metalDevice->Shutdown();
    }
    return vulkanDevice;
}

MeshGPUHandle RegisterSliceTestTriangle(RenderServices& renderServices)
{
    Mesh mesh{};
    mesh.Name = "DdgiSliceTriangle";
    Vertex vertex0{}, vertex1{}, vertex2{};
    vertex0.Position[1] = 1.0f;
    vertex1.Position[0] = -1.0f;
    vertex1.Position[1] = -1.0f;
    vertex2.Position[0] = 1.0f;
    vertex2.Position[1] = -1.0f;
    vertex0.Normal[2] = vertex1.Normal[2] = vertex2.Normal[2] = 1.0f;
    mesh.Vertices = {vertex0, vertex1, vertex2};
    mesh.Indices = {0u, 1u, 2u};
    // Retain CPU geometry so software DDGI (DDGISceneService) can build its
    // BVH without a resident ModelAsset.
    return renderServices.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, mesh, /*retainCpuMesh=*/true);
}

void AppendBlueprintPass(RenderPipelineBlueprint& blueprint, const char* id, const char* type, const char* passJson,
                         bool perView)
{
    RenderPipelineBlueprint::Pass pass{};
    pass.id = id;
    pass.type = type;
    pass.enabled = true;
    pass.perView = perView;
    pass.passJson = passJson;
    blueprint.passes.push_back(std::move(pass));
}

RenderPipelineBlueprint MakeDdgiNormalSliceBlueprint(bool includeDepthResolve, bool includeOcclusionRecover)
{
    RenderPipelineBlueprint blueprint;
    blueprint.pipelineName = "DdgiNormalSlice";
    AppendBlueprintPass(blueprint, "DDGIGen", "DDGIGen", R"({"id":"DDGIGen","type":"DDGIGen"})", false);
    AppendBlueprintPass(blueprint, "ViewParams", "ViewParamsUpload",
                        R"({"id":"ViewParams","type":"ViewParamsUpload"})", true);
    if (includeOcclusionRecover)
    {
        AppendBlueprintPass(blueprint, "HZBBuild", "HZBBuild", R"({"id":"HZBBuild","type":"HZBBuild"})", true);
        AppendBlueprintPass(blueprint, "OcclusionCullP2", "OcclusionCullP2",
                            R"({"id":"OcclusionCullP2","type":"OcclusionCullP2"})", true);
        AppendBlueprintPass(blueprint, "ScatterB", "ScatterB", R"({"id":"ScatterB","type":"ScatterB"})", true);
    }
    if (includeDepthResolve)
        AppendBlueprintPass(blueprint, "DepthResolve", "DepthResolve",
                            R"({"id":"DepthResolve","type":"DepthResolve"})", true);
    AppendBlueprintPass(blueprint, "World", "WorldRender",
                        R"({"id":"World","type":"WorldRender","keywords":["ForwardPlus","Shadows","IBL"]})", true);
    blueprint.worldColorResolveTargetRef = "SceneColor";
    blueprint.resources.push_back(
        {"SceneColor",
         R"({"kind":"texture","scope":"perView","format":"rgba8_unorm","extent":{"scale":[1,1]},"usage":["renderTarget","shaderResource"]})"});
    blueprint.outputs.push_back({"FinalColor", "View.Resolve"});
    return blueprint;
}

bool GraphHasResourceContaining(const RenderGraph::RGGraph& graph, std::string_view needle)
{
    for (size_t index = 0; index < graph.ResourceCount(); ++index)
    {
        const char* name = graph.ResourceName(static_cast<RenderGraph::RGResourceId>(index));
        if (name && std::string_view(name).find(needle) != std::string_view::npos)
            return true;
    }
    return false;
}

RenderGraph::RGResourceId FindResourceContaining(const RenderGraph::RGGraph& graph, std::string_view needle)
{
    for (size_t index = 0; index < graph.ResourceCount(); ++index)
    {
        const auto resourceId = static_cast<RenderGraph::RGResourceId>(index);
        const char* name = graph.ResourceName(resourceId);
        if (name && std::string_view(name).find(needle) != std::string_view::npos)
            return resourceId;
    }
    return RenderGraph::kInvalidId;
}

// Owns a headless device, RenderServices, and RenderPipelineInstance with RAII
// teardown so early ASSERT exits always idle and shut down cleanly.
struct DdgiNormalSliceRig
{
    std::unique_ptr<IDevice> Device;
    RenderServices Services;
    bool ServicesInitialized = false;
    SceneAccelerationStructureService* SceneAcceleration = nullptr;
    RenderPipelineNodeRegistry Registry;
    std::unique_ptr<RenderPipelineInstance> Instance;
    std::unique_ptr<SliceTestFramePools> Pools;
    std::unique_ptr<RenderGraph::RGFrame> Frame;
    Material Occluder = Material::TestFactory::Create(GUID::Generate(), "DdgiSliceMat", 32u);
    MeshGPUHandle TriangleMesh{};
    CameraId Camera{};
    ViewId View = 0;
    std::string ViewName;
    std::string ShadingNormalName;
    uint32_t SampleCount = 1u;
    bool IncludeOcclusionRecover = false;

    DdgiNormalSliceRig() = default;
    DdgiNormalSliceRig(const DdgiNormalSliceRig&) = delete;
    DdgiNormalSliceRig& operator=(const DdgiNormalSliceRig&) = delete;

    ~DdgiNormalSliceRig()
    {
        Frame.reset();
        Instance.reset();
        Pools.reset();
        if (ServicesInitialized)
        {
            Services.Shutdown();
            ServicesInitialized = false;
        }
        if (Device)
        {
            Device->WaitForIdle();
            Device->Shutdown();
        }
    }

    bool Init(uint32_t sampleCount, bool ssrActive, bool includeDepthResolve, bool includeOcclusionRecover,
              const char* viewName)
    {
        SampleCount = sampleCount;
        IncludeOcclusionRecover = includeOcclusionRecover;
        ViewName = viewName;

        Device = CreateDdgiSliceTestDevice();
        if (!Device)
            return false;
        if (!Services.Initialize(Device.get()))
            return false;
        ServicesInitialized = true;
        if (!Services.EnsureFeature<ImageBasedLightingFeature>().Initialize(Device.get()))
            return false;

        SceneAcceleration = Services.EnsureSceneAccelerationStructureService();
        auto& ddgi = Services.EnsureFeature<DDGIProbeFeature>();
        if (!ddgi.Initialize(Device.get(), SceneAcceleration, Services.GetGPUScene(),
                             &Services.GetMeshGPURegistry(), &Services.Materials()))
            return false;

        DDGIVolumeDesc volume{};
        volume.Enabled = true;
        volume.EnableGlossy = true;
        ddgi.SetActiveVolume(volume);

        Camera = Services.Views().AllocateCamera("DdgiSliceCam");
        View = Services.Views().AllocateView(ViewName.c_str(), Camera);
        CameraData camera{};
        camera.view = Mathematics::Matrix4x4::Identity();
        camera.proj = Mathematics::Matrix4x4::Identity();
        camera.viewProj = Mathematics::Matrix4x4::Identity();
        Services.Views().SetCameraData(Camera, ::GameEngine::Tests::TestCameraWithEye(camera), kTestCameraRanges);
        Services.Views().SetViewRenderLayerMask(View, RenderLayerMask::Default());
        Services.Views().SetViewWorldId(View, volume.WorldId);
        if (IncludeOcclusionRecover)
            Services.Views().SetViewCullingStrategy(View, std::make_shared<HzbCullingStrategy>());

        ViewClearConfig clear{};
        clear.clearColor = true;
        clear.clearDepth = true;
        clear.clearDepthValue = ReverseZ::kClearFar;
        Services.Views().SetViewTargets(View, 0, 0, 0, clear);

        PostProcessSettings postProcess{};
        postProcess.SSSRIntensity = ssrActive ? 1.0f : 0.0f;
        Services.Views().SetViewPostProcessOverride(View, postProcess);

        // Register one CPU-retained triangle instance unconditionally so the
        // software DDGI lane (MoltenVK / GE_DDGI_FORCE_SOFTWARE) has traceable
        // geometry to build its scene buffers on frame 0.
        TriangleMesh = RegisterSliceTestTriangle(Services);
        const MeshGPUEntry* triangleEntry = Services.GetMeshGPURegistry().Find(TriangleMesh);
        if (!triangleEntry || triangleEntry->gpuMeshIndex == ~0u)
            return false;
        GPUInstance traceInstance{};
        traceInstance.meshIndex = triangleEntry->gpuMeshIndex;
        if (Services.GetGPUScene()->AddInstance(traceInstance) == GPUScene::kInvalidInstanceIndex)
            return false;

        if (IncludeOcclusionRecover)
        {
            Material::TestFactory::SetGraphicsPipelineId(Occluder, GraphicsPipelineId{1u});
            Material::TestFactory::SetGpuSceneMaterialIndex(Occluder, 1u);
        }

        Nodes::RegisterEngineNodeTypes(Registry);
        Instance = std::make_unique<RenderPipelineInstance>(Services, Registry);
        Instance->SetBlueprint(MakeDdgiNormalSliceBlueprint(includeDepthResolve, includeOcclusionRecover));

        Pools = std::make_unique<SliceTestFramePools>(Device.get());
        Frame = std::make_unique<RenderGraph::RGFrame>(Device.get(), &Pools->Persistent, &Pools->Transient,
                                                       &Pools->Ring);
        // Frame 0 (even) writes DDGI shading normal into DDGIGlossyResolve.NormalB.<viewId>.
        ShadingNormalName = "DDGIGlossyResolve.NormalB." + std::to_string(static_cast<uint32_t>(View));
        return true;
    }

    void DeclareFrame0()
    {
        Frame->BeginFrame(0);
        if (SceneAcceleration)
            SceneAcceleration->BeginFrame();

        const RenderGraph::RGTexture color =
            Frame->ImportPersistentTexture("DdgiSlice.Color", MakeColorTargetDesc(SampleCount));
        const RenderGraph::RGTexture depth =
            Frame->ImportPersistentTexture("DdgiSlice.Depth", MakeDepthTargetDesc(SampleCount));

        Services.BeginWorldDrawFrame();
        if (IncludeOcclusionRecover)
        {
            WorldSubmissionRecord record{};
            record.viewId = View;
            record.meshHandle = TriangleMesh;
            record.material = &Occluder;
            record.renderLayerMask = RenderLayerMask::Default();
            Services.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(&record, 1u));
        }
        Services.BuildWorldBatchKeys();
        if (IncludeOcclusionRecover)
        {
            Services.ScheduleViewCullingDispatches(*Frame, 1.0f / 60.0f);
            Services.ScheduleWorldBucketerDispatches(*Frame);
        }

        const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{View, color, depth, {}}};
        const std::vector<ViewDesc> views(Services.Views().GetViews().begin(), Services.Views().GetViews().end());
        Instance->Declare(*Frame, targets, views, kSoftwareDdgiSettleDeltaSeconds);
    }

    // Executes frame 0 and checks on frame 1 that the persistent shading-normal
    // freshness arm was discharged by MarkPersistentTextureInitialized.
    bool ExecuteAndCheckShadingNormalInitialized()
    {
        const RenderGraph::RGTexture finalOutput = Instance->GetOutputRG(View, "FinalColor");
        if (finalOutput.IsValid())
            Frame->MarkOutput(finalOutput);
        Frame->Execute();
        Device->WaitForIdle();

        Frame->BeginFrame(1);
        TextureDesc normalDesc{};
        normalDesc.width = kTestTargetExtent;
        normalDesc.height = kTestTargetExtent;
        normalDesc.depth = 1;
        normalDesc.mipLevels = 1;
        normalDesc.arrayLayers = 1;
        normalDesc.sampleCount = 1;
        normalDesc.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
        normalDesc.usage = static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource);
        normalDesc.debugName = ShadingNormalName.c_str();
        bool stillFresh = true;
        (void)Frame->ImportPersistentTexture(ShadingNormalName.c_str(), normalDesc, &stillFresh);
        return !stillFresh;
    }

    RenderGraph::RGPassId FindWorldPass() const
    {
        const std::string worldPassName =
            "RenderEntities[" + ViewName + "#" + std::to_string(static_cast<uint32_t>(View)) + "]";
        return RGQuery::FindDeclared(Frame->Graph(), RGQuery::Exact{worldPassName});
    }

    RenderGraph::RGTexture PublishedTexture(const char* name) const
    {
        const auto* frameResources = Instance->FrameResourcesFor(Frame.get());
        if (!frameResources)
            return {};
        const auto entry = frameResources->Textures.find({View, name});
        return entry != frameResources->Textures.end() ? entry->second : RenderGraph::RGTexture{};
    }
};
} // namespace

// On a 4x MSAA view with DDGI (SSR off or on), the world pass attaches only
// loc 0 and a resolving loc 1 normal slice, and allocates zero specular targets.
TEST(RenderPipelineDeclareTests, MsaaDdgiWorldPassAttachesOnlyNormalRoughnessSliceWithoutSpecularTargets)
{
    for (const bool ssrActive : {false, true})
    {
        SCOPED_TRACE(ssrActive ? "4x MSAA + DDGI + SSR on" : "4x MSAA + DDGI + SSR off");
        DdgiNormalSliceRig rig;
        if (!rig.Init(/*sampleCount=*/4u, ssrActive, /*includeDepthResolve=*/true,
                      /*includeOcclusionRecover=*/true, "MsaaDdgiView"))
        {
            if (!rig.Device)
                GTEST_SKIP() << "No Vulkan/Metal device available";
            FAIL() << "failed to initialize DDGI normal-slice test rig";
        }
        std::vector<std::string> log;
        {
            const TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);
            rig.DeclareFrame0();
        }
        // The world pass and its keyword both ask for the reflections of the view, and the log has one line.
        EXPECT_EQ(std::ranges::count(log, "Screen Space Reflections is on, but a view draws with 4x MSAA, and the "
                                          "reflections need one sample for each pixel. Set the anti-aliasing of the "
                                          "camera to TAA, or switch the effect off."),
                  ssrActive ? 1 : 0);

        const RenderGraph::RGGraph& graph = rig.Frame->Graph();
        const RenderGraph::RGResourceId shadingNormalId = FindResourceContaining(graph, rig.ShadingNormalName);
        ASSERT_NE(shadingNormalId, RenderGraph::kInvalidId) << "DDGI glossy resolve did not create shadingNormal";

        EXPECT_FALSE(GraphHasResourceContaining(graph, "SSSR.SpecularWeight.MS"));
        EXPECT_FALSE(GraphHasResourceContaining(graph, "SSSR.SpecularRadiance.MS"));
        EXPECT_FALSE(GraphHasResourceContaining(graph, "SSSR.SpecularWeight"));
        EXPECT_FALSE(GraphHasResourceContaining(graph, "SSSR.SpecularRadiance"));

        const RenderGraph::RGPassId worldPass = rig.FindWorldPass();
        ASSERT_NE(worldPass, RenderGraph::kInvalidId);

        uint32_t worldColorSlots = 0;
        const RenderGraph::RGAttachmentRec* worldNormalAttachment = nullptr;
        for (const RenderGraph::RGAttachmentRec& attachment : rig.Frame->Attachments())
        {
            if (attachment.IsDepth)
                continue;
            if (attachment.Pass == worldPass)
            {
                ++worldColorSlots;
                if (attachment.Slot == 1u)
                    worldNormalAttachment = &attachment;
                EXPECT_LE(attachment.Slot, 1u) << "unexpected MRT slot " << attachment.Slot;
            }
        }
        EXPECT_EQ(worldColorSlots, 2u);
        ASSERT_NE(worldNormalAttachment, nullptr);
        EXPECT_EQ(graph.ResourceDesc(worldNormalAttachment->Tex).SampleCount, 4u);
        EXPECT_NE(std::string_view(graph.ResourceName(worldNormalAttachment->Tex)).find("SSSR.NormalRoughness.MS"),
                  std::string_view::npos);
        EXPECT_EQ(worldNormalAttachment->Ops.Load, RenderGraph::RGLoadOp::Clear);
        EXPECT_EQ(worldNormalAttachment->Ops.Store, RenderGraph::RGStoreOp::DontCare);
        EXPECT_EQ(worldNormalAttachment->Resolve, shadingNormalId);

        const auto worldKeywords = rig.Services.GetWorldPassKeywords(rig.View);
        ASSERT_TRUE(worldKeywords.has_value());
        EXPECT_TRUE(HasKeyword(*worldKeywords, MaterialKeyword::NormalRoughness));
        EXPECT_FALSE(HasKeyword(*worldKeywords, MaterialKeyword::SSSRNormalRoughness));

        EXPECT_FALSE(rig.PublishedTexture(Names::View::NormalRoughnessWritten).IsValid());
        EXPECT_FALSE(rig.PublishedTexture(Names::View::SSRSpecularWeightWritten).IsValid());
        EXPECT_FALSE(rig.PublishedTexture(Names::View::SSRSpecularRadianceWritten).IsValid());
        EXPECT_TRUE(rig.ExecuteAndCheckShadingNormalInitialized());
    }
}

// On a 1x view with DDGI and SSR inactive, the world pass attaches only
// shadingNormal at loc 1 (Store = Store), allocates zero specular targets, and
// publishes no *.Written signals.
TEST(RenderPipelineDeclareTests, SingleSampleDdgiWithoutSsrAttachesOnlyNormalRoughnessSlice)
{
    DdgiNormalSliceRig rig;
    if (!rig.Init(/*sampleCount=*/1u, /*ssrActive=*/false, /*includeDepthResolve=*/false,
                  /*includeOcclusionRecover=*/true, "SingleDdgiView"))
    {
        if (!rig.Device)
            GTEST_SKIP() << "No Vulkan/Metal device available";
        FAIL() << "failed to initialize DDGI normal-slice test rig";
    }
    rig.DeclareFrame0();

    const RenderGraph::RGGraph& graph = rig.Frame->Graph();
    const RenderGraph::RGResourceId shadingNormalId = FindResourceContaining(graph, rig.ShadingNormalName);
    ASSERT_NE(shadingNormalId, RenderGraph::kInvalidId);

    EXPECT_FALSE(GraphHasResourceContaining(graph, "SSSR.SpecularWeight"));
    EXPECT_FALSE(GraphHasResourceContaining(graph, "SSSR.SpecularRadiance"));
    EXPECT_FALSE(GraphHasResourceContaining(graph, "SSSR.NormalRoughness.MS"));

    const RenderGraph::RGPassId worldPass = rig.FindWorldPass();
    ASSERT_NE(worldPass, RenderGraph::kInvalidId);

    uint32_t worldColorSlots = 0;
    const RenderGraph::RGAttachmentRec* worldNormalAttachment = nullptr;
    for (const RenderGraph::RGAttachmentRec& attachment : rig.Frame->Attachments())
    {
        if (attachment.IsDepth)
            continue;
        if (attachment.Pass == worldPass)
        {
            ++worldColorSlots;
            if (attachment.Slot == 1u)
                worldNormalAttachment = &attachment;
            EXPECT_LE(attachment.Slot, 1u) << "unexpected MRT slot " << attachment.Slot;
        }
    }
    EXPECT_EQ(worldColorSlots, 2u);
    ASSERT_NE(worldNormalAttachment, nullptr);
    EXPECT_EQ(worldNormalAttachment->Tex, shadingNormalId);
    EXPECT_EQ(graph.ResourceDesc(worldNormalAttachment->Tex).SampleCount, 1u);
    EXPECT_EQ(worldNormalAttachment->Ops.Load, RenderGraph::RGLoadOp::Clear);
    EXPECT_EQ(worldNormalAttachment->Ops.Store, RenderGraph::RGStoreOp::Store);
    EXPECT_EQ(worldNormalAttachment->Resolve, RenderGraph::kInvalidId);

    const auto worldKeywords = rig.Services.GetWorldPassKeywords(rig.View);
    ASSERT_TRUE(worldKeywords.has_value());
    EXPECT_TRUE(HasKeyword(*worldKeywords, MaterialKeyword::NormalRoughness));
    EXPECT_FALSE(HasKeyword(*worldKeywords, MaterialKeyword::SSSRNormalRoughness));

    EXPECT_FALSE(rig.PublishedTexture(Names::View::NormalRoughnessWritten).IsValid());
    EXPECT_FALSE(rig.PublishedTexture(Names::View::SSRSpecularWeightWritten).IsValid());
    EXPECT_FALSE(rig.PublishedTexture(Names::View::SSRSpecularRadianceWritten).IsValid());
    EXPECT_TRUE(rig.ExecuteAndCheckShadingNormalInitialized());
}

// Control for Path 3: on a 1x view with DDGI and SSR active, the world pass
// attaches shadingNormal at loc 1 plus both specular slices at loc 2..3,
// publishes all three *.Written signals, and selects SSSRNormalRoughness.
TEST(RenderPipelineDeclareTests, SingleSampleDdgiWithSsrAttachesAllThreeSlicesAndPublishesWrittenSignals)
{
    DdgiNormalSliceRig rig;
    if (!rig.Init(/*sampleCount=*/1u, /*ssrActive=*/true, /*includeDepthResolve=*/false,
                  /*includeOcclusionRecover=*/false, "SingleDdgiSsrView"))
    {
        if (!rig.Device)
            GTEST_SKIP() << "No Vulkan/Metal device available";
        FAIL() << "failed to initialize DDGI normal-slice test rig";
    }
    rig.DeclareFrame0();

    const RenderGraph::RGGraph& graph = rig.Frame->Graph();
    const RenderGraph::RGResourceId shadingNormalId = FindResourceContaining(graph, rig.ShadingNormalName);
    ASSERT_NE(shadingNormalId, RenderGraph::kInvalidId);

    const RenderGraph::RGPassId worldPass = rig.FindWorldPass();
    ASSERT_NE(worldPass, RenderGraph::kInvalidId);

    uint32_t worldColorSlots = 0;
    const RenderGraph::RGAttachmentRec* worldNormalAttachment = nullptr;
    const RenderGraph::RGAttachmentRec* worldWeightAttachment = nullptr;
    const RenderGraph::RGAttachmentRec* worldRadianceAttachment = nullptr;
    for (const RenderGraph::RGAttachmentRec& attachment : rig.Frame->Attachments())
    {
        if (attachment.IsDepth || attachment.Pass != worldPass)
            continue;
        ++worldColorSlots;
        if (attachment.Slot == 1u)
            worldNormalAttachment = &attachment;
        else if (attachment.Slot == 2u)
            worldWeightAttachment = &attachment;
        else if (attachment.Slot == 3u)
            worldRadianceAttachment = &attachment;
    }
    EXPECT_EQ(worldColorSlots, 4u);
    ASSERT_NE(worldNormalAttachment, nullptr);
    ASSERT_NE(worldWeightAttachment, nullptr);
    ASSERT_NE(worldRadianceAttachment, nullptr);

    EXPECT_EQ(worldNormalAttachment->Tex, shadingNormalId);
    EXPECT_EQ(worldNormalAttachment->Ops.Store, RenderGraph::RGStoreOp::Store);
    EXPECT_EQ(worldNormalAttachment->Resolve, RenderGraph::kInvalidId);
    EXPECT_EQ(worldWeightAttachment->Ops.Store, RenderGraph::RGStoreOp::Store);
    EXPECT_EQ(worldRadianceAttachment->Ops.Store, RenderGraph::RGStoreOp::Store);

    const auto worldKeywords = rig.Services.GetWorldPassKeywords(rig.View);
    ASSERT_TRUE(worldKeywords.has_value());
    EXPECT_TRUE(HasKeyword(*worldKeywords, MaterialKeyword::SSSRNormalRoughness));
    EXPECT_FALSE(HasKeyword(*worldKeywords, MaterialKeyword::NormalRoughness));

    const RenderGraph::RGTexture normalWritten = rig.PublishedTexture(Names::View::NormalRoughnessWritten);
    const RenderGraph::RGTexture weightWritten = rig.PublishedTexture(Names::View::SSRSpecularWeightWritten);
    const RenderGraph::RGTexture radianceWritten = rig.PublishedTexture(Names::View::SSRSpecularRadianceWritten);
    ASSERT_TRUE(normalWritten.IsValid());
    ASSERT_TRUE(weightWritten.IsValid());
    ASSERT_TRUE(radianceWritten.IsValid());
    EXPECT_EQ(normalWritten.Id, shadingNormalId);
    EXPECT_EQ(weightWritten.Id, worldWeightAttachment->Tex);
    EXPECT_EQ(radianceWritten.Id, worldRadianceAttachment->Tex);
    EXPECT_TRUE(rig.ExecuteAndCheckShadingNormalInitialized());
}
