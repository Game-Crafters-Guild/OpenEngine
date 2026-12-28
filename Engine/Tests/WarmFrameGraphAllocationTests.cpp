// A warm view builds its frame graph with no heap request: FrameOrchestrator::BuildFrameGraph over the shipped
// ForwardPlus pipeline, counted on every thread, in each state that adds its own passes to the view's frame. A warm
// frame declares the graph of an earlier frame, so it reuses that frame's compiled plan. Passes that record on job
// workers draw the picture of inline recording and request no memory either.

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Assets/RenderPipelineAsset.h"
#include "CBTTerrain/CBTInstance.h"
#include "CBTTerrainECS/CBTRenderFeature.h"
#include "CBTTerrainECS/Systems/RegisterCBTSystems.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/ReflectionProbe.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/ReflectionProbeSystem.h"
#include "ECSModules/Rendering/Systems/RenderExtractionSystem.h"
#include "ECSModules/Rendering/Systems/SkyEnvironmentSystem.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "Engine/Rendering/AntiAliasing.h"
#include "Engine/Rendering/FrameOrchestrator.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/RenderGraphRecordWorkers.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "FramePools.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Ocean/Systems/RegisterOceanSystems.h"
#include "RGFrameTestAccess.h"
#include "RGPassQuery.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "SharedHeadlessDevice.h"
#include "StagedTestPaths.h"
#include "Terrain/TerrainMaterialRecord.h"
#include "Terrain/TerrainTypes.h"
#include "TerrainECS/Systems/RegisterTerrainSystems.h"
#include "TerrainECS/TerrainRenderFeature.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainGrass/RegisterTerrainGrass.h"
#include "TestCameraEye.h"
#include "TestTempDir.h"
#include "Types/FunctionRef.h"
#include "Types/StringUtils.h"
#include "Types/Types.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <latch>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Engine::Renderer::Pipeline;
using namespace GameEngine::Rendering;
namespace RGQuery = GameEngine::Testing::RGQuery;

namespace
{
constexpr uint32_t kTargetSize = 128u;
constexpr float kDeltaTime = 1.0f / 60.0f;
// Frames before the count: the materials compile, the extraction reaches its fast path, the shadow caches settle and
// the render graph's pools hold every resource of the state.
constexpr int kWarmFrames = 24;
constexpr int kCountedFrames = 8;
// Frames after which a camera that moves (m_MovesCamera) is back at its first place.
constexpr int kCameraLoopFrames = 17;
// Frames after which the cube that moves (m_MovesCaster) is back at its first place.
constexpr int kCasterLoopFrames = 17;
// The fewest passes of SpawnTheLitGlassScene that may record on a worker: the camera prepass, a cascade, the spot map,
// the six faces of the point light, the opaque pass and the glass.
constexpr uint64_t kLitGlassSceneWorkerPasses = 11;
// The warm-up covers every graph of the camera loop: the shadow caches settle in the first loop, the second repeats.
constexpr int kCameraLoopWarmFrames = 2 * kCameraLoopFrames;
constexpr float kDegreesToRadians = 3.14159265f / 180.0f;

TextureDesc TargetDesc(TextureFormat format, TextureUsage usage)
{
    TextureDesc desc{};
    desc.width = kTargetSize;
    desc.height = kTargetSize;
    desc.depth = 1u;
    desc.mipLevels = 1u;
    desc.arrayLayers = 1u;
    desc.sampleCount = 1u;
    desc.format = static_cast<uint32_t>(format);
    desc.usage = static_cast<uint32_t>(usage);
    return desc;
}

// The shipped ForwardPlus.rendergraph, compiled against the node types of the spine and of the engine's modules.
RenderPipelineBlueprint CompileShippedForwardPlus(RenderPipelineNodeRegistry& registry)
{
    TerrainECS::RegisterTerrainPipelineNodes(registry);
    CBTTerrainECS::RegisterCBTPipelineNodes(registry);
    TerrainGrass::RegisterTerrainGrassPipelineNodes(registry);
    Ocean::RegisterOceanPipelineNodes(registry);
    const std::filesystem::path path = TestPaths::StagedEngineAssetsDir() / "RenderPipelines/ForwardPlus.rendergraph";
    std::ifstream in(path, std::ios::binary);
    EXPECT_TRUE(in.is_open()) << path << " is not staged: build the StageTestAssets target";
    Vector<uint8> data{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    RenderPipelineAsset asset(GUID::Null(), path);
    asset.LoadFromData(data);
    return RenderPipelineCompiler{}.Compile(asset, registry);
}

// The counts of `counts`, comma-separated, for a test property and a failure message.
std::string JoinedCounts(const std::vector<uint64_t>& counts)
{
    return Join(counts | std::views::transform([](uint64_t count) { return std::to_string(count); }), ",");
}

// One view of a small scene, rendered through the shipped ForwardPlus pipeline as the runtime host renders it: the
// ECS systems, the light buffer, then the spine's frame graph, its execute and its submit.
class WarmFrameGraph : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = SharedHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(m_Services.Initialize(m_Device));

        // The runtime shader tree that StageTestAssets stages beside the test: the engine's adapters and surfaces
        // and the modules' surfaces (CBT, TerrainGrass), as the editor mount holds them.
        const std::filesystem::path shaderDir = TestPaths::ExecutableDirectory() / "Assets" / "Shaders";
        ASSERT_TRUE(std::filesystem::exists(shaderDir / "CBT"))
            << shaderDir << " is not staged: build the StageTestAssets target";
        MaterialBuildContext context{};
        context.AdapterShaderDir = shaderDir;
        context.CacheRoot = m_CacheDir.Path() / "Shaders";
        context.IncludeDirs = {shaderDir};
        m_Services.Materials().SetMaterialBuildContext(context);
        m_Services.Materials().Variants().PreloadSharedDepthShaders();

        m_World.emplace(&m_Pool);
        m_World->EnableComponentDirtyFeed(ECS::GetComponentTypeId<Components::WorldTransform>());
        m_Extraction = std::make_unique<RenderExtractionSystem>(&m_Services);
        m_Probes = std::make_unique<ReflectionProbeSystem>(&m_Services);
        m_Sky = std::make_unique<SkyEnvironmentSystem>(&m_Services);
        m_World->Create().Set(Components::SkyEnvironment{});

        m_Camera = m_Services.Views().AllocateCamera("WarmFrameGraphCam");
        PlaceCamera(0.0f);
        m_View = m_Services.Views().AllocateView("WarmFrameGraphView", m_Camera);
        m_Services.Views().SetViewRenderLayerMask(m_View, RenderLayerMask::Default());
        m_Services.Views().SetViewWorldId(m_View, m_World->GetWorldId());
        ViewClearConfig clear{};
        clear.clearColor = true;
        clear.clearDepth = true;
        m_Services.Views().SetViewTargets(m_View, 0u, 0u, 0u, clear);

        const RenderPipelineBlueprint blueprint =
            CompileShippedForwardPlus(*m_Services.Spine().GetPipelineNodeRegistry());
        ASSERT_FALSE(blueprint.HasErrors()) << "the shipped ForwardPlus pipeline does not compile";
        m_Services.Spine().SetActiveRenderPipelineBlueprint(blueprint);
        m_Pools.emplace(m_Device);
        m_Frame.emplace(m_Device, &m_Pools->Persistent, &m_Pools->Transient, &m_Pools->Ring);

        const Mesh ground = PrimitiveGenerator::GeneratePlane(20.0f);
        const Mesh cube = PrimitiveGenerator::GenerateCube(0.5f);
        m_GroundMesh = m_Services.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, ground);
        m_CubeMesh = m_Services.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, cube);
        ASSERT_TRUE(m_GroundMesh.IsValid() && m_CubeMesh.IsValid());
        m_Opaque = RegisterMaterial("WarmFrameGraphOpaque", false);
        (void)Spawn(m_GroundMesh, m_Opaque, {0.0, 0.0, 0.0}, Components::ShadowCasting::Off);
        m_Caster = Spawn(m_CubeMesh, m_Opaque, {0.0, 1.0, 0.0}, Components::ShadowCasting::On).GetHandle();
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        if (m_DeviceFrameBegun)
        {
            m_Frame->Execute();
            m_Device->Present();
        }
        m_Device->WaitForIdle();
        // The next user of the shared device writes frame-slotted buffers as the device's first frame does.
        EXPECT_TRUE(m_Device->BeginFrame());
        if (m_Frame)
            m_Services.Spine().RemovePipelineInstanceForFrame(&*m_Frame);
        m_Sky.reset();
        m_Probes.reset();
        m_Extraction.reset();
        m_Frame.reset();
        m_Pools.reset();
        m_World.reset();
        m_Services.Shutdown();
        if (m_TerrainServiceStarted)
            TerrainECS::TerrainService::Shutdown();
    }

    // Puts the camera 10 m behind and 6 m above the origin, moved `x` meters along +X, looking at the origin.
    void PlaceCamera(float x)
    {
        const Mathematics::Vector3 eye(x, 6.0f, -10.0f);
        CameraData data{};
        data.cameraPos = Mathematics::Vector4(eye.x, eye.y, eye.z, 0.0f);
        data.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(60.0f * kDegreesToRadians, 1.0f, 0.1f, 200.0f);
        data.view = Mathematics::MakeLookAtLH(eye, Mathematics::Vector3(0.0f, 0.0f, 0.0f),
                                             Mathematics::Vector3(0.0f, 1.0f, 0.0f));
        data.viewProj = data.proj * data.view;
        data.viewRel = data.view;
        data.viewProjRel = data.viewProj;
        m_Services.Views().SetCameraData(m_Camera, ::GameEngine::Tests::TestCameraWithEye(data), {0.1f, 200.0f});
    }

    // A material of the standard surface; `glass` compiles the transmission lobe in.
    GUID RegisterMaterial(const char* name, bool glass, MaterialAlphaMode alphaMode = MaterialAlphaMode::Opaque)
    {
        const GUID guid = GUID::Generate();
        MaterialDocument document{};
        document.materialName = name;
        document.lightingModel = "StandardPBR";
        document.surfaceShader = "Surfaces/standard_pbr.glsl";
        document.alphaMode = alphaMode;
        if (alphaMode == MaterialAlphaMode::Mask)
            document.properties["alphaCutoff"] = 0.5f;
        if (glass)
            document.properties["enableTransmission"] = true;
        EXPECT_NE(m_Services.Materials().RegisterMaterialFromDocument(guid, document), nullptr) << name;
        return guid;
    }

    ECS::Entity Spawn(MeshGPUHandle mesh, const GUID& material, const Mathematics::WorldPosition& position,
                      Components::ShadowCasting shadows)
    {
        ECS::Entity entity = m_World->Create();
        entity.Set(Components::Transform::FromTRS(position, Mathematics::Quaternion::Identity(),
                                                  Mathematics::Vector3{1.0f, 1.0f, 1.0f}));
        Components::MeshRenderer renderer{};
        renderer.meshGpuHandleId = static_cast<uint64_t>(mesh);
        renderer.RenderLayers = RenderLayerMask::Default();
        renderer.materialAssetGuid.Set(material);
        renderer.shadowCasting = shadows;
        renderer.receiveShadows = true;
        entity.Set(renderer);
        return entity;
    }

    // A light that casts shadows, `pitchDegrees` down from +Z about the X axis.
    ECS::Entity SpawnLight(Components::LightType type, const Mathematics::WorldPosition& position, float pitchDegrees)
    {
        ECS::Entity entity = m_World->Create();
        const Mathematics::Quaternion rotation =
            Mathematics::Quaternion::FromAxisAngle({1.0f, 0.0f, 0.0f}, pitchDegrees * kDegreesToRadians);
        entity.Set(Components::Transform::FromTRS(position, rotation, {1.0f, 1.0f, 1.0f}));
        Components::Light light{};
        light.Type = type;
        light.CastsShadows = true;
        light.Range = 20.0f;
        light.Intensity = 4.0f;
        entity.Set(light);
        return entity;
    }

    // Renders one frame; returns the heap requests of its BuildFrameGraph on every thread.
    uint64_t RenderFrame()
    {
        if (m_MovesCamera)
            PlaceCamera(0.05f * static_cast<float>(m_FrameIndex % kCameraLoopFrames));
        if (m_MovesCaster)
            ECS::Entity(&*m_World, m_Caster)
                .Set(Components::Transform::FromTRS(
                    Mathematics::WorldPosition{0.02 * static_cast<double>(m_FrameIndex % kCasterLoopFrames), 1.0, 0.0},
                    Mathematics::Quaternion::Identity(), Mathematics::Vector3{1.0f, 1.0f, 1.0f}));
        // RenderingLoop::Update's order: the frame's draw reset and write pool, the systems, then the batch keys.
        m_Services.BeginWorldDrawFrame();
        m_Services.GetPerFrameWritePool().BeginFrame(m_Device->GetFrameIndex());
        m_World->ProcessCommands();
        m_Hierarchy.Update(*m_World, kDeltaTime);
        m_Extraction->Update(*m_World, kDeltaTime);
        m_Probes->Update(*m_World, kDeltaTime);
        m_Sky->Update(*m_World, kDeltaTime);
        m_Services.BuildWorldBatchKeys();
        m_Services.Materials().FinalizeFrameBuffers();

        EXPECT_TRUE(m_Device->BeginFrame()) << "frame " << m_FrameIndex;
        m_DeviceFrameBegun = true;
        m_Frame->BeginFrame(m_FrameIndex++);
        const RenderGraph::RGTexture color = m_Frame->ImportPersistentTexture(
            "WarmFrameGraph.Color",
            TargetDesc(TextureFormat::R16G16B16A16_FLOAT, TextureUsage::RenderTarget | TextureUsage::ShaderResource));
        const RenderGraph::RGTexture depth = m_Frame->ImportPersistentTexture(
            "WarmFrameGraph.Depth",
            TargetDesc(TextureFormat::D32_FLOAT, TextureUsage::DepthStencil | TextureUsage::ShaderResource));
        m_Services.WriteViewLightBuffer(m_View);
        m_Targets.assign(1u, ViewTargetsRG{m_View, color, depth, {}});
        FrameOrchestrator::FrameGraphBuildParamsRG params{};
        params.ViewTargets = m_Targets;
        params.BuildWorldDrawListsIfReady = false;
        params.DeltaTime = kDeltaTime;
        uint64_t requests = 0;
        {
            const Memory::AllocationCountScope build(Memory::CountWindow::Process);
            m_Services.Spine().BuildFrameGraph(*m_Frame, params);
            requests = build.Count();
        }
        m_World->SwapComponentDirtyFeed();

        const RenderServices::PipelineOutputRG output = m_Services.GetPipelineOutputRG(*m_Frame, m_View);
        const RenderGraph::RGTexture picture = output.Out.IsValid() ? output.Out : color;
        m_Frame->MarkOutput(picture);
        const auto readback = m_ReadsPicture
                                  ? RequestTextureReadbackRG(m_Device, *m_Frame, picture, "WarmFrameGraph.Picture")
                                  : nullptr;
        m_Frame->Execute();
        m_Services.Spine().OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        OnFrameSubmittedReadbacksRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->Present();
        m_DeviceFrameBegun = false;
        m_Device->WaitForIdle();
        ViewReadbackResult read{};
        if (readback)
        {
            EXPECT_TRUE(readback->TryGet(read)) << "the picture of frame " << m_FrameIndex << " did not resolve";
        }
        m_Picture = std::move(read.pixels);
        return requests;
    }

    // Records every pass that may record on a worker through `fork`. The passes of the scene are small, so the rule by
    // draw count is off.
    void RecordOnWorkers(RenderGraph::RGFrame::RecordParallelFn fork)
    {
        RenderGraph::RGFrameTestAccess::RecordEveryAllowedPassOnWorkers(*m_Frame);
        m_Frame->SetRecordParallel(std::move(fork));
    }

    // A glass cube beside the opaque one, under a sun, a spot light and a point light. The opaque cube moves, so the
    // shadow maps draw in every frame.
    void SpawnTheLitGlassScene()
    {
        const GUID glass = RegisterMaterial("WarmFrameGraphGlass", true);
        (void)Spawn(m_CubeMesh, glass, {2.0, 1.0, 0.0}, Components::ShadowCasting::On);
        SpawnLight(Components::LightType::Directional, {0.0, 10.0, 0.0}, 60.0f);
        SpawnLight(Components::LightType::Spot, {2.0, 6.0, -2.0}, 70.0f);
        SpawnLight(Components::LightType::Point, {-2.0, 3.0, 0.0}, 0.0f);
        m_MovesCaster = true;
    }

    // Renders the warm frames, then counts the requests of each counted frame and records them under `state`.
    std::vector<uint64_t> MeasureWarmFrames(const char* state)
    {
        return MeasureWarmFrames(state, [this](bool) { return RenderFrame(); });
    }

    template <typename Render>
    std::vector<uint64_t> MeasureWarmFrames(const char* state, Render render, int warmFrames = kWarmFrames)
    {
        for (int frame = 0; frame < warmFrames; ++frame)
            (void)render(false);
        std::vector<uint64_t> requests;
        requests.reserve(kCountedFrames);
        uint32_t compiledPlans = 0;
        for (int frame = 0; frame < kCountedFrames; ++frame)
        {
            requests.push_back(render(true));
            compiledPlans += m_Frame->Stats().CompiledPlans;
        }
        RecordProperty(std::string(state) + "BuildFrames", JoinedCounts(requests));
        EXPECT_EQ(compiledPlans, 0u) << "a warm frame declared a graph that no earlier frame declared";
        return requests;
    }

    // The passes of the last frame whose names hold `family` as a segment (RGQuery::Family).
    uint32_t LastFramePasses(const char* family) const
    {
        return RGQuery::CountDeclared(m_Frame->Graph(), RGQuery::Family{family});
    }

    // Expects `known` heap requests in every counted frame: more is a new request, fewer is a removed known one.
    void ExpectRequests(const std::vector<uint64_t>& requests, uint64_t known)
    {
        if (!Memory::Testing::kEngineAllocationsCounted)
            GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
        for (const uint64_t frame : requests)
            EXPECT_EQ(frame, known) << "a warm frame's BuildFrameGraph requests memory other than its known requests "
                                    << "(per counted frame: " << JoinedCounts(requests)
                                    << "); break on Memory::Detail::OnAllocation in a counted frame to find them, "
                                    << "or lower the known count when a change removes one";
    }

    IDevice* m_Device = nullptr;
    TestUtils::ScopedTempDir m_CacheDir{TestUtils::MakeUniqueTempDirectory("ge_warm_frame_graph")};
    JobSystem::WorkStealingThreadPool m_Pool{2u};
    RenderServices m_Services;
    std::optional<ECS::World> m_World;
    TransformHierarchySystem m_Hierarchy;
    std::unique_ptr<RenderExtractionSystem> m_Extraction;
    std::unique_ptr<ReflectionProbeSystem> m_Probes;
    std::unique_ptr<SkyEnvironmentSystem> m_Sky;
    ViewId m_View{};
    std::optional<RenderGraph::Test::FramePools> m_Pools;
    std::optional<RenderGraph::RGFrame> m_Frame;
    std::vector<ViewTargetsRG> m_Targets;
    uint64_t m_FrameIndex = 0;
    bool m_DeviceFrameBegun = false;
    // When set, m_Picture gets the pixels of each frame's output.
    bool m_ReadsPicture = false;
    std::vector<uint8_t> m_Picture;
    CameraId m_Camera{};
    MeshGPUHandle m_GroundMesh{};
    MeshGPUHandle m_CubeMesh{};
    GUID m_Opaque{};
    // The cube that casts the shadows.
    ECS::EntityHandle m_Caster{};
    // When set, the cube moves in every frame, so the shadow maps it casts into draw again in every frame.
    bool m_MovesCaster = false;
    // When set, the camera moves sideways in every frame.
    bool m_MovesCamera = false;
    // Set when the test started the terrain service; TearDown shuts it down after the render services.
    bool m_TerrainServiceStarted = false;
};
} // namespace

// The sun's cascades and the glass tint of a transmissive caster. The cube moves, so the cascades draw in every frame.
TEST_F(WarmFrameGraph, CascadesWithGlassRequestNoMemory)
{
    const GUID glass = RegisterMaterial("WarmFrameGraphGlass", true);
    (void)Spawn(m_CubeMesh, glass, {2.0, 1.0, 0.0}, Components::ShadowCasting::On);
    SpawnLight(Components::LightType::Directional, {0.0, 10.0, 0.0}, 60.0f);
    m_MovesCaster = true;
    const std::vector<uint64_t> requests = MeasureWarmFrames("cascadesWithGlass");
    EXPECT_GT(LastFramePasses("Cascade"), 0u) << "the view declares no cascade";
    EXPECT_GT(LastFramePasses("GlassTint"), 0u) << "the view declares no glass tint";
    ExpectRequests(requests, 0u);
}

// The glass casts shadows but stays beyond both cascades. The moving sun keeps depth live and the tint clear.
TEST_F(WarmFrameGraph, RetainedGlassTintUnderAMovingSunRequestsNoMemory)
{
    if (m_Services.GetProfile().IsCompat())
        GTEST_SKIP() << "Retaining clear tint needs GPU shadow culling";
    const GUID glass = RegisterMaterial("WarmFrameGraphGlass", true);
    (void)Spawn(m_CubeMesh, glass, {900.0, 1.0, 0.0}, Components::ShadowCasting::On);
    const Mathematics::WorldPosition position{0.0, 10.0, 0.0};
    ECS::Entity sun = SpawnLight(Components::LightType::Directional, position, 60.0f);
    const auto render = [&](bool counted)
    {
        // Repeat the same sun angles during warm-up so the count covers only warm graph plans.
        const float pitch = 60.0f + 0.1f * static_cast<float>(m_FrameIndex % kCountedFrames);
        const auto rotation = Mathematics::Quaternion::FromAxisAngle({1.0f, 0.0f, 0.0f}, pitch * kDegreesToRadians);
        sun.Set(Components::Transform::FromTRS(position, rotation, {1.0f, 1.0f, 1.0f}));
        const uint64_t count = RenderFrame();
        if (counted)
        {
            EXPECT_GT(LastFramePasses("Cascade"), 0u) << "frame " << m_FrameIndex;
            EXPECT_EQ(LastFramePasses("GlassTint"), 0u) << "frame " << m_FrameIndex;
        }
        return count;
    };
    // The moving sun also schedules sky bakes. Warm each pairing of a bake with a scheduled cascade.
    const auto requests = MeasureWarmFrames("retainedGlassTint", render, 2 * kWarmFrames);
    ExpectRequests(requests, 0u);
}

// The camera prepass, the cascades, the spot and point shadow maps, the opaque pass and the glass record on workers
// from the first frame on, while every pipeline, descriptor set and draw plan is built for the first time. The cube
// moves in a loop, and each picture of the loop equals the one that inline recording draws.
TEST_F(WarmFrameGraph, PassesOnWorkersDrawThePicturesOfInlineRecording)
{
    if (!m_Device->GetCapabilities().supportsPassRecordingOnWorkers)
        GTEST_SKIP() << "the device records every pass inline";
    SpawnTheLitGlassScene();
    m_ReadsPicture = true;
    std::vector<uint64_t> workerPasses;
    const auto renderLoop = [this, &workerPasses]
    {
        std::vector<std::vector<uint8_t>> pictures;
        workerPasses.clear();
        for (int frame = 0; frame < kCasterLoopFrames; ++frame)
        {
            (void)RenderFrame();
            pictures.push_back(std::move(m_Picture));
            workerPasses.push_back(m_Frame->Stats().WorkerPasses);
        }
        return pictures;
    };
    RecordOnWorkers([this](uint32_t count, FunctionRef<void(uint32_t)> body)
                    { JobSystem::ParallelFor(&m_Pool, count, [body](size_t i) { body(static_cast<uint32_t>(i)); }); });
    (void)renderLoop();
    RecordProperty("workerPassesOfTheColdFrames", JoinedCounts(workerPasses));
    EXPECT_GE(std::ranges::min(workerPasses), kLitGlassSceneWorkerPasses) << JoinedCounts(workerPasses);
    (void)renderLoop();
    const std::vector<std::vector<uint8_t>> onWorkers = renderLoop();
    EXPECT_GE(std::ranges::min(workerPasses), kLitGlassSceneWorkerPasses) << JoinedCounts(workerPasses);
    m_Frame->SetRecordParallel({});
    const std::vector<std::vector<uint8_t>> inlinePictures = renderLoop();
    EXPECT_EQ(std::ranges::max(workerPasses), 0u);
    for (int frame = 0; frame < kCasterLoopFrames; ++frame)
    {
        ASSERT_FALSE(onWorkers[frame].empty()) << "frame " << frame;
        EXPECT_TRUE(onWorkers[frame] == inlinePictures[frame]) << "the pictures of frame " << frame << " differ";
    }
    EXPECT_FALSE(onWorkers[0] == onWorkers[kCasterLoopFrames / 2]) << "the cube does not move in the picture";
}

// A worker that has recorded each pass of the view once records them again with no heap request. One worker records
// every pass here, so the warm-up covers each pass on it; on more workers each thread warms up for itself.
TEST_F(WarmFrameGraph, AWarmWorkerRecordsThePassesOfTheViewWithoutMemory)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    if (!m_Device->GetCapabilities().supportsPassRecordingOnWorkers)
        GTEST_SKIP() << "the device records every pass inline";
    SpawnTheLitGlassScene();
    JobSystem::WorkStealingThreadPool worker(1u);
    uint64_t requests = 0;
    uint64_t passes = 0;
    RecordOnWorkers(
        [&](uint32_t count, FunctionRef<void(uint32_t)> body)
        {
            std::latch recorded(1);
            worker.EnqueueWork(
                [&, body, count]
                {
                    const Memory::AllocationCountScope record(Memory::CountWindow::ThisThread);
                    for (uint32_t i = 0; i < count; ++i)
                        body(i);
                    requests += record.Count();
                    passes += count;
                    recorded.count_down();
                });
            recorded.wait();
        });
    for (int frame = 0; frame < 2 * kCasterLoopFrames; ++frame)
        (void)RenderFrame();
    RecordProperty("warmUpRequests", std::to_string(requests));
    requests = 0;
    passes = 0;
    for (int frame = 0; frame < kCasterLoopFrames; ++frame)
        (void)RenderFrame();
    EXPECT_GE(passes, kLitGlassSceneWorkerPasses * kCasterLoopFrames);
    EXPECT_EQ(requests, 0u) << "over " << passes << " passes of " << kCasterLoopFrames << " warm frames";
}

// As a host connects it, with no switch to set: a view of many cutout materials, each a draw of its own, records its
// camera prepass, its cascades and its opaque pass on workers. As many opaque materials and meshes share a draw in each
// pass, so they record inline: the count is of draws, not of materials, meshes or objects.
TEST_F(WarmFrameGraph, AViewOfManyDrawsRecordsOnWorkersByDefault)
{
    if (!m_Device->GetCapabilities().supportsPassRecordingOnWorkers)
        GTEST_SKIP() << "the device records every pass inline";
    ConnectRecordWorkers(*m_Frame);
    SpawnLight(Components::LightType::Directional, {0.0, 10.0, 0.0}, 60.0f);
    m_MovesCaster = true;
    const Mesh cube = PrimitiveGenerator::GenerateCube(0.5f);
    const auto spawnCasters = [this, &cube](MaterialAlphaMode alphaMode, double z)
    {
        constexpr uint32_t kColumns = 16;
        for (uint32_t index = 0; index < RenderGraph::RGFrame::kMinWorkerPassDraws; ++index)
        {
            const GUID material = RegisterMaterial("WarmFrameGraphMany", false, alphaMode);
            const MeshGPUHandle mesh = m_Services.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, cube);
            (void)Spawn(mesh, material, {0.6 * (index % kColumns) - 4.5, 0.5, z + index / kColumns},
                        Components::ShadowCasting::On);
        }
    };
    spawnCasters(MaterialAlphaMode::Opaque, 0.0);
    for (int frame = 0; frame < kWarmFrames; ++frame)
        (void)RenderFrame();
    EXPECT_GT(LastFramePasses("Cascade"), 0u) << "the view declares no cascade";
    EXPECT_EQ(m_Frame->Stats().WorkerPasses, 0u) << "materials and meshes that share a draw";
    spawnCasters(MaterialAlphaMode::Mask, 4.0);
    for (int frame = 0; frame < kWarmFrames; ++frame)
        (void)RenderFrame();
    RecordProperty("workerPasses", std::to_string(m_Frame->Stats().WorkerPasses));
    EXPECT_GE(m_Frame->Stats().WorkerPasses, 3u) << "the camera prepass, a cascade and the opaque pass";
}

// A spot light's and a point light's shadow maps. Their names request nothing. The point light's slot assignment
// requests 4 blocks in each frame, which are not names: the context's copy of the slots and the candidate and input
// lists of RenderServices::EnsurePointShadowAssignment, and the ranking of PointShadowAtlasPlanner::Plan.
TEST_F(WarmFrameGraph, SpotAndPointShadowsRequestOnlyTheSlotAssignment)
{
    SpawnLight(Components::LightType::Spot, {2.0, 6.0, -2.0}, 70.0f);
    SpawnLight(Components::LightType::Point, {-2.0, 3.0, 0.0}, 0.0f);
    m_MovesCaster = true;
    const std::vector<uint64_t> requests = MeasureWarmFrames("spotAndPoint");
    EXPECT_GT(RGQuery::CountDeclared(m_Frame->Graph(), RGQuery::Subtree{"SpotShadow"}), 0u)
        << "the view declares no spot shadow";
    EXPECT_GT(RGQuery::CountDeclared(m_Frame->Graph(), RGQuery::Subtree{"PointShadow"}), 0u)
        << "the view declares no point shadow";
    constexpr uint64_t kSlotAssignmentRequests = 4;
    ExpectRequests(requests, kSlotAssignmentRequests);
}

// Temporal AA at half the render scale: the temporal resolve upscales.
TEST_F(WarmFrameGraph, TemporalUpscaleRequestsNoMemory)
{
    SpawnLight(Components::LightType::Directional, {0.0, 10.0, 0.0}, 60.0f);
    m_Services.Views().SetViewAntiAliasing(m_View, true, AntiAliasingMode::TAA, 8u);
    m_Services.Views().SetViewRenderScale(m_View, 0.5f);
    const std::vector<uint64_t> requests = MeasureWarmFrames("temporalUpscale");
    EXPECT_GT(LastFramePasses("TAAResolve"), 0u) << "the view declares no temporal resolve";
    ExpectRequests(requests, 0u);
}

// Bloom and scattering on the view: both compute bright passes dispatch over their targets in every frame.
TEST_F(WarmFrameGraph, BloomAndScatteringRequestNoMemory)
{
    SpawnLight(Components::LightType::Directional, {0.0, 10.0, 0.0}, 60.0f);
    PostProcessSettings settings{};
    settings.BloomIntensity = 1.0f;
    settings.BloomScatteringAmount = 0.5f;
    m_Services.Views().SetViewPostProcessOverride(m_View, settings);
    const std::vector<uint64_t> requests = MeasureWarmFrames("bloomAndScattering");
    EXPECT_GT(LastFramePasses("BloomThreshold"), 0u) << "the view declares no bloom bright pass";
    EXPECT_GT(LastFramePasses("ScatteringThreshold"), 0u) << "the view declares no scattering bright pass";
    ExpectRequests(requests, 0u);
}

// A reflection probe that captures its six faces in every frame.
TEST_F(WarmFrameGraph, RealtimeReflectionProbeRequestsNoMemory)
{
    SpawnLight(Components::LightType::Directional, {0.0, 10.0, 0.0}, 60.0f);
    ECS::Entity probe = m_World->Create();
    probe.Set(Components::Transform::FromTRS(Mathematics::WorldPosition{0.0, 2.0, 0.0},
                                             Mathematics::Quaternion::Identity(), {40.0f, 40.0f, 40.0f}));
    Components::ReflectionProbe settings{};
    settings.UpdateMode = Components::ReflectionProbeUpdateMode::Realtime;
    settings.RealtimeUpdateInterval = 0.0f;
    settings.CaptureResolution = 64u;
    probe.Set(settings);
    const std::vector<uint64_t> requests = MeasureWarmFrames("realtimeProbe");
    EXPECT_GT(RGQuery::CountDeclared(m_Frame->Graph(), RGQuery::Subtree{"IBLGen"}), 0u) << "the probe captures nothing";
    ExpectRequests(requests, 0u);
}

// A planar terrain drawn by the CBT terrain node, under the sun.
TEST_F(WarmFrameGraph, TerrainRequestsNoMemory)
{
    TerrainECS::TerrainService::Initialize();
    m_TerrainServiceStarted = true;
    auto& terrain = m_Services.EnsureFeature<TerrainECS::TerrainRenderFeature>();
    ASSERT_TRUE(terrain.Initialize(m_Device));
    auto& cbt = m_Services.EnsureFeature<CBTTerrainECS::CBTRenderFeature>();
    ASSERT_TRUE(cbt.EnsureInitialized(*m_Device, m_Services)) << "the CBT kernels are not staged beside the test";

    // A flat terrain: the default black texture is its height map. The extraction tick hands the feature the same
    // rows.
    TerrainECS::TerrainInstanceInfo info{};
    info.Corner = TerrainECS::TerrainCorner(Mathematics::WorldPosition(0.0, 0.0, 0.0), 256.0f, 256.0f);
    info.SizeX = info.SizeZ = info.AuthoredSizeX = info.AuthoredSizeZ = 256.0f;
    info.HeightScale = 16.0f;
    info.WorldMaxY = info.HeightScale;
    info.HeightmapTexture = m_Services.Textures().GetDefaultBlackTexture();
    info.RenderLayers = RenderLayerMask::All();
    info.Handle = {1u, 1u};
    (void)terrain.SetActiveTerrains({info});
    Terrain::TerrainGPUParams row{};
    row.WorldOriginX = row.WorldOriginZ = -128.0f;
    row.WorldSizeX = row.WorldSizeZ = 256.0f;
    row.HeightScale = info.HeightScale;
    row.MaterialTiling = 10.0f;
    terrain.UploadTerrainParamsArray(std::span<const Terrain::TerrainGPUParams>(&row, 1u),
                                     std::span<const TerrainECS::TerrainInstanceInfo>(&info, 1u),
                                     std::span<const Terrain::TerrainMaterialRecord>(
                                         Terrain::kDefaultTerrainMaterials, Terrain::kTerrainLayerRoleCount),
                                     0u);
    CBTTerrain::CBTClassifyDesc classify{};
    classify.TargetDepth = 10u;
    cbt.SetActive(true, classify, 8.0f, Components::kNoTerrainSeaLevel,
                  CBTTerrainECS::CBTRenderFeature::DomainConfig{}, 0u);
    SpawnLight(Components::LightType::Directional, {0.0, 10.0, 0.0}, 60.0f);

    // The camera moves, so the terrain's update runs in every frame.
    m_MovesCamera = true;
    const uint64_t updatesBefore = cbt.GetUpdateRecordCount();
    const std::vector<uint64_t> requests =
        MeasureWarmFrames("terrain", [this](bool) { return RenderFrame(); }, kCameraLoopWarmFrames);
    EXPECT_TRUE(cbt.UpdateDeclaredInGraph(&*m_Frame, m_Frame->FrameIndex()))
        << "the last frame declares no terrain update";
    EXPECT_GE(cbt.GetUpdateRecordCount() - updatesBefore, static_cast<uint64_t>(kCountedFrames))
        << "the terrain's update did not run in every counted frame";
    ExpectRequests(requests, 0u);
}
