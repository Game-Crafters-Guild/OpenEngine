// Integration tests for GI trace-scene declaration: consumer-pull gating (zero default-path cost with no consumer),
// terrain clipmap declaration/elision/scroll/rebuild, zero steady-frame heap allocations, lock-free ocean water-plane
// serial caching, multi-consumer anchor isolation, anchor-shift rebuilds, and Ocean -> CBTWaterPlane fallback guards.

#include <gtest/gtest.h>

#include "CBTTerrain/CBTLayout.h"
#include "CBTTerrain/CBTPlanetShading.h"
#include "CBTTerrain/GITerrainClipmap.h"
#include "CBTTerrain/GIWaterPlaneList.h"
#include "CBTTerrainECS/CBTRenderFeature.h"
#include "CBTTerrainECS/GITraceSceneFeature.h"
#include "CBTTerrainECS/Systems/RegisterCBTSystems.h"
#include "Components/Terrain/Terrain.h"
#include "Engine/Rendering/Pipeline/Nodes/EngineNodeTypes.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "EngineLogCapture.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/WorldPosition.h"
#include "Memory/AllocationCountScope.h"
#include "Ocean/OceanRenderFeature.h"
#include "PageStreaming/GeneratedHeightPageProvider.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "ScopedEnvVar.h"
#include "Terrain/TerrainMaterialRecord.h"
#include "Terrain/TerrainTypes.h"
#include "TerrainECS/TerrainPageFeature.h"
#include "TerrainECS/TerrainRenderFeature.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/Systems/RegisterTerrainSystems.h"
#include "TerrainPagedField.h"

#include <cmath>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::CBTTerrainECS
{
struct GITraceSceneFeatureTestAccess
{
    static bool IsRequestedForFrame(const GITraceSceneFeature& f, const Rendering::RenderGraph::RGFrame& frame)
    {
        return f.IsRequestedForFrame(frame);
    }
    static bool HasTerrainClipmap(const GITraceSceneFeature& f, const Rendering::RenderGraph::RGFrame& frame)
    {
        return f.HasTerrainClipmap(frame);
    }
    static Rendering::RenderGraph::RGTexture GetClipmapBaseRG(const GITraceSceneFeature& f,
                                                              const Rendering::RenderGraph::RGFrame& frame)
    {
        return f.HasTerrainClipmap(frame) ? f.m_ClipmapFrame.Base : Rendering::RenderGraph::RGTexture{};
    }
    static Rendering::RenderGraph::RGTexture GetClipmapMinMaxRG(const GITraceSceneFeature& f,
                                                                const Rendering::RenderGraph::RGFrame& frame)
    {
        return f.HasTerrainClipmap(frame) ? f.m_ClipmapFrame.MinMax : Rendering::RenderGraph::RGTexture{};
    }
    static uint64_t AllocatedClipmapBytes(const GITraceSceneFeature& f)
    {
        return f.m_BaseAllocatedBytes + f.m_MinMaxAllocatedBytes;
    }
    static uint32_t GetLastClipmapBakeRectCount(const GITraceSceneFeature& f)
    {
        return f.m_ClipmapFrame.BakeRectCount;
    }
    static uint32_t GetLastClipmapDirtyLevelMask(const GITraceSceneFeature& f)
    {
        return f.m_ClipmapFrame.DirtyLevelMask;
    }
    static bool HasWaterPlanes(const GITraceSceneFeature& f, const Rendering::RenderGraph::RGFrame& frame)
    {
        return f.HasWaterPlanes(frame);
    }
    static Rendering::RenderGraph::RGBuffer GetWaterPlaneBufferRG(const GITraceSceneFeature& f,
                                                                  const Rendering::RenderGraph::RGFrame& frame)
    {
        return f.IsWaterDeclaredForFrame(frame) ? f.m_WaterFrame.Buffer : Rendering::RenderGraph::RGBuffer{};
    }
    static uint32_t GetWaterPlaneCount(const GITraceSceneFeature& f) { return f.m_LastWaterPlaneCount; }
    static const CBTTerrain::GIWaterPlaneBufferGPU& GetLastWaterPlaneSnapshot(const GITraceSceneFeature& f)
    {
        return f.m_WaterBuildScratch;
    }
    static uint64_t GetOceanSnapshotCopyCount(const GITraceSceneFeature& f) { return f.m_OceanSnapshotCopyCount; }
    static double TraceAnchorWorldX(const GITraceSceneFeature& f) { return f.m_TraceAnchorWorldX; }
    static double TraceAnchorWorldY(const GITraceSceneFeature& f) { return f.m_TraceAnchorWorldY; }
    static double TraceAnchorWorldZ(const GITraceSceneFeature& f) { return f.m_TraceAnchorWorldZ; }
    static bool ClipmapIsSpherical(const GITraceSceneFeature& f) { return f.m_ClipmapIsSpherical; }
};
} // namespace GameEngine::CBTTerrainECS

namespace
{
using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Rendering::RenderGraph;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Engine::Renderer::Pipeline;
using Rendering::Tests::ScopedEnvVar;
using TestAccess = GameEngine::CBTTerrainECS::GITraceSceneFeatureTestAccess;

struct TraceSceneTestEnv
{
    ScopedEnvVar HeadlessEnv{"GE_HEADLESS_TEST", "1"};
    ScopedEnvVar ValidationAssertEnv{"GE_VK_VALIDATION_ASSERT", "0"};
    std::unique_ptr<IDevice> Device;
    std::unique_ptr<RenderServices> Services;
    bool TerrainServiceInitialized = false;
    std::vector<TextureHandle> Textures;
    std::vector<BufferHandle> Buffers;

    bool InitDevice()
    {
        DeviceDesc dd{};
        dd.preferredAPI = GraphicsAPI::Auto;
        dd.enableDynamicRendering = true;
        dd.enableDebugLayer = true;
        Device = DeviceFactory::CreateDevice(dd);
        if (!Device || !Device->Initialize(dd))
        {
            Device.reset();
            return false;
        }
        return true;
    }

    bool InitRenderServices()
    {
        Services = std::make_unique<RenderServices>();
        if (!Services->Initialize(Device.get()))
        {
            Services.reset();
            return false;
        }
        return true;
    }

    void InitTerrainService()
    {
        if (!TerrainServiceInitialized)
        {
            TerrainECS::TerrainService::Initialize();
            TerrainServiceInitialized = true;
        }
    }

    TextureHandle TrackTexture(TextureHandle tex)
    {
        if (tex.IsValid())
            Textures.push_back(tex);
        return tex;
    }

    BufferHandle TrackBuffer(BufferHandle buf)
    {
        if (buf.IsValid())
            Buffers.push_back(buf);
        return buf;
    }

    ~TraceSceneTestEnv()
    {
        if (Device)
        {
            Device->WaitForIdle();
            for (BufferHandle b : Buffers)
            {
                if (b.IsValid())
                    Device->DestroyBuffer(b);
            }
            for (TextureHandle t : Textures)
            {
                if (t.IsValid())
                    Device->DestroyTexture(t);
            }
        }
        if (Services)
        {
            Services->Shutdown();
            Services.reset();
        }
        if (TerrainServiceInitialized)
        {
            TerrainECS::TerrainService::Shutdown();
            TerrainServiceInitialized = false;
        }
        if (Device)
        {
            if (Device->GetAPI() == GraphicsAPI::Vulkan && Device->GetValidationStats().Enabled)
                EXPECT_EQ(Device->GetValidationStats().ErrorCount, 0u);
            Device->Shutdown();
            Device.reset();
        }
    }

    TraceSceneTestEnv() = default;
    TraceSceneTestEnv(const TraceSceneTestEnv&) = delete;
    TraceSceneTestEnv& operator=(const TraceSceneTestEnv&) = delete;
};

struct Pools
{
    RGResourcePool Persistent;
    RGTransientPool Transient;
    RGUploadRing Upload;

    explicit Pools(IDevice* dev) : Persistent(dev), Transient(dev), Upload(dev, 2u, 2u * 1024u * 1024u) {}
};

struct WaterReadbackPassData
{
    RGBuffer SrcRG{};
    BufferHandle DstBuf{};
};

void DeclareWaterReadback(RGPassBuilder& p, RGBuffer srcRG)
{
    p.PreventCulling();
    p.Read(srcRG, RGBufferRead::CopySrc);
}

void RecordWaterReadback(RGContext& ctx, const WaterReadbackPassData& data)
{
    if (!ctx.Cmd || !data.DstBuf.IsValid())
        return;
    const BufferHandle src = ctx.GetBuffer(data.SrcRG);
    if (src.IsValid())
        ctx.Cmd->CopyBuffer(src, data.DstBuf, sizeof(CBTTerrain::GIWaterPlaneBufferGPU), 0u, 0u);
}

bool ReadbackWaterBuffer(IDevice& device, BufferHandle readbackBuf, CBTTerrain::GIWaterPlaneBufferGPU& out)
{
    const void* mapped = device.MapBuffer(readbackBuf);
    if (!mapped)
        return false;
    std::memcpy(&out, mapped, sizeof(out));
    device.UnmapBuffer(readbackBuf);
    return true;
}

BufferHandle CreateWaterReadbackBuffer(IDevice& device, const char* debugName)
{
    BufferDesc rbDesc{};
    rbDesc.size = sizeof(CBTTerrain::GIWaterPlaneBufferGPU);
    rbDesc.usage = static_cast<uint32_t>(BufferUsage::TransferDst);
    rbDesc.memoryUsage = BufferMemoryUsage::Readback;
    rbDesc.debugName = debugName;
    return device.CreateBuffer(rbDesc);
}

TextureDesc MakeColorTargetDesc()
{
    TextureDesc d{};
    d.width = 64u;
    d.height = 64u;
    d.depth = 1u;
    d.mipLevels = 1u;
    d.arrayLayers = 1u;
    d.sampleCount = 1u;
    d.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
    d.usage = static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource |
                                    TextureUsage::TransferSrc | TextureUsage::TransferDst);
    d.debugName = "GITraceTest.Color";
    return d;
}

TextureDesc MakeDepthTargetDesc()
{
    TextureDesc d{};
    d.width = 64u;
    d.height = 64u;
    d.depth = 1u;
    d.mipLevels = 1u;
    d.arrayLayers = 1u;
    d.sampleCount = 1u;
    d.format = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
    d.usage = static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource);
    d.debugName = "GITraceTest.Depth";
    return d;
}

CameraData MakeCameraAt(const Mathematics::Vector3& eye)
{
    CameraData cd{};
    const Mathematics::Matrix4x4 view =
        Mathematics::MakeLookAtLH(eye, eye + Mathematics::Vector3(0.0f, -0.25f, 1.0f), Mathematics::Vector3(0, 1, 0));
    const Mathematics::Matrix4x4 proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0f, 1.0f, 0.5f, 2000.0f);
    cd.view = view;
    cd.proj = proj;
    cd.viewProj = proj * view;
    cd.viewRel = cd.view;
    cd.viewProjRel = cd.viewProj;
    cd.cameraPos = Mathematics::Vector4(eye.x, eye.y, eye.z, 0.0f);
    SetCameraEye(cd, Mathematics::WorldPosition(eye.x, eye.y, eye.z));
    return cd;
}

TextureHandle UploadFlatRidgeHeightTexture(IDevice& device, uint32_t side)
{
    std::vector<float> heights(static_cast<size_t>(side) * side, 0.0f);
    for (uint32_t z = 0u; z < side; ++z)
    {
        for (uint32_t x = 0u; x < side; ++x)
        {
            const float dx = static_cast<float>(x) - static_cast<float>(side) * 0.5f;
            heights[static_cast<size_t>(z) * side + x] = 0.4f * std::exp(-0.5f * dx * dx / 64.0f);
        }
    }
    TextureDesc td{};
    td.width = side;
    td.height = side;
    td.depth = 1u;
    td.mipLevels = 1u;
    td.arrayLayers = 1u;
    td.sampleCount = 1u;
    td.format = static_cast<uint32_t>(TextureFormat::R32_FLOAT);
    td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
    td.debugName = "GITraceTest.Height";
    const TextureHandle tex = device.CreateTexture(td);
    if (!tex.IsValid())
        return {};

    BufferDesc bd{};
    bd.size = heights.size() * sizeof(float);
    bd.usage = static_cast<uint32_t>(BufferUsage::TransferSrc);
    bd.memoryUsage = BufferMemoryUsage::Upload;
    const BufferHandle staging = device.CreateBuffer(bd);
    device.UpdateBuffer(staging, 0u, bd.size, heights.data());

    auto cl = device.CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    const size_t rowPitch = static_cast<size_t>(side) * sizeof(float);
    cl->CopyBufferToTextureSubresource(staging, tex, 0u, 0u, side, side, 0u, rowPitch, 1u, 0u, 0u, 0u,
                                       ResourceState::Undefined);
    cl->Barrier(ResourceBarrier::CreateTextureBarrier(tex, ResourceState::CopyDest, ResourceState::ShaderResource));
    cl->End();
    std::vector<CommandList*> lists{cl.get()};
    device.ExecuteCommandLists(lists);
    device.WaitForIdle();
    device.DestroyBuffer(staging);
    return tex;
}

bool HasPassNamed(const RGFrame& frame, std::string_view name)
{
    const RGGraph& g = frame.Graph();
    for (RGPassId i = 0u; i < g.PassCount(); ++i)
    {
        if (g.PassName(i) == name)
            return true;
    }
    return false;
}

uint32_t CountPassesWithPrefix(const RGFrame& frame, std::string_view prefix)
{
    const RGGraph& g = frame.Graph();
    uint32_t count = 0u;
    for (RGPassId i = 0u; i < g.PassCount(); ++i)
    {
        const std::string& passName = g.PassName(i);
        if (passName.size() >= prefix.size() && passName.compare(0u, prefix.size(), prefix) == 0)
            ++count;
    }
    return count;
}

RenderPipelineBlueprint MakeTerrainPipelineBlueprint()
{
    RenderPipelineBlueprint bp;
    bp.pipelineName = "GIClipmapDeclareTest";
    {
        RenderPipelineBlueprint::Pass p;
        p.id = "Upload";
        p.type = "TerrainUpload";
        p.enabled = true;
        p.perView = true;
        p.passJson = R"({"id":"Upload","type":"TerrainUpload"})";
        bp.passes.push_back(p);
    }
    {
        RenderPipelineBlueprint::Pass p;
        p.id = "Terrain";
        p.type = "CBTRender";
        p.enabled = true;
        p.perView = true;
        p.passJson = R"({"id":"Terrain","type":"CBTRender"})";
        bp.passes.push_back(p);
    }
    {
        RenderPipelineBlueprint::Pass p;
        p.id = "World";
        p.type = "WorldRender";
        p.enabled = true;
        p.perView = true;
        p.passJson = R"({"id":"World","type":"WorldRender"})";
        bp.passes.push_back(p);
    }
    bp.outputs.push_back({"FinalColor", "View.Resolve"});
    return bp;
}

void RunWithoutConsumer(IDevice& device, RenderServices& rs, RenderPipelineInstance& instance, RGFrame& frame,
                        ViewId viewId, uint32_t frameIdx)
{
    frame.BeginFrame(frameIdx);
    const RGTexture color = frame.ImportPersistentTexture("TestColor", MakeColorTargetDesc());
    const RGTexture depth = frame.ImportPersistentTexture("TestDepth", MakeDepthTargetDesc());
    rs.BeginWorldDrawFrame();
    rs.BuildWorldBatchKeys();
    const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
    const std::vector<ViewDesc> views(rs.Views().GetViews().begin(), rs.Views().GetViews().end());
    instance.Declare(frame, targets, views);
    EXPECT_EQ(CountPassesWithPrefix(frame, "GI.TerrainClipmap."), 0u);
    EXPECT_FALSE(HasPassNamed(frame, "GI.WaterPlanes.Upload"));
    frame.MarkOutput(color);
    frame.Execute();
    device.WaitForIdle();
}

void RunRequestedFrame(IDevice& device, RenderServices& rs, RenderPipelineInstance& instance,
                       CBTTerrainECS::GITraceSceneFeature& gi, RGFrame& frame, ViewId viewId, uint32_t frameIdx,
                       const CBTTerrainECS::GITraceSceneRequest& req, bool& outSawBake, bool& outSawMinMax,
                       CBTTerrainECS::GITraceSceneFrame& outScene, uint64_t* outDeclareAllocs = nullptr)
{
    frame.BeginFrame(frameIdx);
    const RGTexture color = frame.ImportPersistentTexture("TestColor", MakeColorTargetDesc());
    const RGTexture depth = frame.ImportPersistentTexture("TestDepth", MakeDepthTargetDesc());
    rs.BeginWorldDrawFrame();
    rs.BuildWorldBatchKeys();
    const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
    const std::vector<ViewDesc> views(rs.Views().GetViews().begin(), rs.Views().GetViews().end());
    instance.Declare(frame, targets, views);
    if (outDeclareAllocs != nullptr)
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        outScene = gi.DeclareForConsumer(rs, frame, req);
        *outDeclareAllocs = scope.Count();
    }
    else
    {
        outScene = gi.DeclareForConsumer(rs, frame, req);
    }
    outSawBake = HasPassNamed(frame, "GI.TerrainClipmap.Bake");
    outSawMinMax = HasPassNamed(frame, "GI.TerrainClipmap.MinMax");
    frame.MarkOutput(color);
    frame.Execute();
    device.WaitForIdle();
}

void RunConsumerPull(IDevice& device, RenderServices& rs, CBTTerrainECS::GITraceSceneFeature& gi, RGFrame& frame,
                     const CBTTerrainECS::GITraceSceneRequest& req, uint32_t frameIdx, bool& outSawWaterUpload,
                     CBTTerrainECS::GITraceSceneFrame& outScene, BufferHandle waterReadbackBuf = {})
{
    frame.BeginFrame(frameIdx);
    const RGTexture color = frame.ImportPersistentTexture("WaterTestColor", MakeColorTargetDesc());
    outScene = gi.DeclareForConsumer(rs, frame, req);
    outSawWaterUpload = HasPassNamed(frame, "GI.WaterPlanes.Upload");
    if (waterReadbackBuf.IsValid() && outScene.WaterPlanes.IsValid())
    {
        const WaterReadbackPassData copyData{outScene.WaterPlanes, waterReadbackBuf};
        frame.AddPass(
            "GIWaterTest.CopyWater", PassPhase::kDefault,
            [src = outScene.WaterPlanes](RGPassBuilder& p) { DeclareWaterReadback(p, src); },
            [copyData](RGContext& ctx) { RecordWaterReadback(ctx, copyData); });
    }
    frame.MarkOutput(color);
    frame.Execute();
    device.WaitForIdle();
}
} // namespace

TEST(GITraceSceneDeclareTests, NoConsumerDeclaresZeroClipmapPassesAllocatesZeroBytesAndDoesZeroWaterCopies)
{
    TraceSceneTestEnv env;
    if (!env.InitDevice())
        GTEST_SKIP() << "no native headless GPU device available";
    if (env.Device->GetAPI() == GraphicsAPI::Vulkan && !env.Device->GetValidationStats().Enabled)
        GTEST_SKIP() << "Vulkan validation layer unavailable";

    env.InitTerrainService();
    ASSERT_TRUE(env.InitRenderServices());

    RenderPipelineNodeRegistry registry;
    Nodes::RegisterEngineNodeTypes(registry);
    TerrainECS::RegisterTerrainPipelineNodes(registry);
    CBTTerrainECS::RegisterCBTPipelineNodes(registry);

    auto& terrainFeature = env.Services->EnsureFeature<TerrainECS::TerrainRenderFeature>();
    ASSERT_TRUE(terrainFeature.Initialize(env.Device.get()));
    auto& cbtFeature = env.Services->EnsureFeature<CBTTerrainECS::CBTRenderFeature>();
    if (!cbtFeature.EnsureInitialized(*env.Device, *env.Services))
        GTEST_SKIP() << "CBT kernels unavailable in staged test directory";

    auto& ocean = env.Services->EnsureFeature<Ocean::OceanRenderFeature>();
    ocean.SetHasOcean(true);
    Ocean::OceanParamsGPU oceanParams{};
    oceanParams.SeaLevel = 5.0f;
    ocean.SetParams(oceanParams);

    const TextureHandle heights = env.TrackTexture(UploadFlatRidgeHeightTexture(*env.Device, 65u));
    ASSERT_TRUE(heights.IsValid());

    TerrainECS::TerrainInstanceInfo info{};
    info.Corner = TerrainECS::TerrainCorner(Mathematics::WorldPosition(0.0, 0.0, 0.0), 64.0f, 64.0f);
    info.SizeX = 64.0f;
    info.SizeZ = 64.0f;
    info.AuthoredSizeX = 64.0f;
    info.AuthoredSizeZ = 64.0f;
    info.HeightScale = 30.0f;
    info.WorldMaxY = 30.0f;
    info.HeightmapTexture = heights;
    info.RenderLayers = RenderLayerMask::All();
    info.Handle = {1u, 1u};
    // Populate non-empty AtlasRowBytes so steady-frame allocation checks catch any by-value TerrainInstanceInfo copy.
    info.AtlasRowBytes.assign(64u, 0x5Au);
    info.AtlasRowCount = 4u;
    terrainFeature.SetActiveTerrains({info});

    CBTTerrain::CBTClassifyDesc classify{};
    classify.TargetDepth = 10u;
    cbtFeature.SetActive(true, classify, 8.0f, Components::kNoTerrainSeaLevel,
                         CBTTerrainECS::CBTRenderFeature::DomainConfig{}, 0u);

    const CameraId camId = env.Services->Views().AllocateCamera("GIClass0Cam");
    env.Services->Views().SetCameraData(camId, MakeCameraAt({0.0f, 15.0f, -20.0f}), CameraRanges{0.5f, 2000.0f});
    const ViewId viewId = env.Services->Views().AllocateView("GIClass0View", camId, ViewPurpose::Game);
    env.Services->Views().SetViewTargets(viewId, 64u, 64u, 1u, ViewClearConfig{});

    RenderPipelineInstance instance(*env.Services, registry);
    instance.SetBlueprint(MakeTerrainPipelineBlueprint());

    {
        Pools pools(env.Device.get());
        RGFrame frame(env.Device.get(), &pools.Persistent, &pools.Transient, &pools.Upload);

        // Frame 0 with no consumer: CBTRenderNode never instantiates GITraceSceneFeature.
        RunWithoutConsumer(*env.Device, *env.Services, instance, frame, viewId, 0u);
        EXPECT_EQ(env.Services->GetFeature<CBTTerrainECS::GITraceSceneFeature>(), nullptr);

        // Frame 1 even with the feature present and no consumer request: 0 passes, 0 bytes, 0 water copies.
        auto& gi = env.Services->EnsureFeature<CBTTerrainECS::GITraceSceneFeature>();
        RunWithoutConsumer(*env.Device, *env.Services, instance, frame, viewId, 1u);
        EXPECT_EQ(TestAccess::AllocatedClipmapBytes(gi), 0u);
        EXPECT_EQ(TestAccess::GetOceanSnapshotCopyCount(gi), 0u);
        EXPECT_FALSE(TestAccess::HasTerrainClipmap(gi, frame));
        EXPECT_FALSE(TestAccess::HasWaterPlanes(gi, frame));

        // Frame 2: consumer pull runs the full terrain clipmap + water path cleanly.
        frame.BeginFrame(2u);
        const RGTexture color = frame.ImportPersistentTexture("TestColor", MakeColorTargetDesc());
        const RGTexture depth = frame.ImportPersistentTexture("TestDepth", MakeDepthTargetDesc());
        env.Services->BeginWorldDrawFrame();
        env.Services->BuildWorldBatchKeys();
        const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
        const std::vector<ViewDesc> views(env.Services->Views().GetViews().begin(),
                                          env.Services->Views().GetViews().end());
        instance.Declare(frame, targets, views);
        // Pull after CBTRenderNode (matching ForwardPlus.rendergraph's CBTRender -> DDGIGen order).
        const CBTTerrainECS::GITraceSceneRequest req{{0, 0, 0}, Mathematics::WorldPosition(0.0, 15.0, -20.0)};
        const CBTTerrainECS::GITraceSceneFrame scene = gi.DeclareForConsumer(*env.Services, frame, req);
        EXPECT_TRUE(scene.HasTerrainClipmap());
        EXPECT_TRUE(scene.HasWaterPlanes());
        EXPECT_GT(CountPassesWithPrefix(frame, "GI.TerrainClipmap."), 0u);
        EXPECT_TRUE(HasPassNamed(frame, "GI.WaterPlanes.Upload"));
        frame.MarkOutput(color);
        frame.Execute();
        env.Device->WaitForIdle();

        EXPECT_EQ(TestAccess::AllocatedClipmapBytes(gi), CBTTerrain::GITerrainClipmapTotalBytes());
        EXPECT_EQ(TestAccess::GetOceanSnapshotCopyCount(gi), 1u);
    }

    EXPECT_EQ(env.Device->GetValidationStats().ErrorCount, 0u);
}

TEST(GITraceSceneDeclareTests, DeclareForConsumerBuildsTerrainClipmapElidesAtRestWithZeroAllocsAndScrollsIncrementally)
{
    TraceSceneTestEnv env;
    if (!env.InitDevice())
        GTEST_SKIP() << "no native headless GPU device available";
    if (env.Device->GetAPI() == GraphicsAPI::Vulkan && !env.Device->GetValidationStats().Enabled)
        GTEST_SKIP() << "Vulkan validation layer unavailable";

    env.InitTerrainService();
    ASSERT_TRUE(env.InitRenderServices());

    RenderPipelineNodeRegistry registry;
    Nodes::RegisterEngineNodeTypes(registry);
    TerrainECS::RegisterTerrainPipelineNodes(registry);
    CBTTerrainECS::RegisterCBTPipelineNodes(registry);

    auto& terrainFeature = env.Services->EnsureFeature<TerrainECS::TerrainRenderFeature>();
    ASSERT_TRUE(terrainFeature.Initialize(env.Device.get()));
    auto& cbtFeature = env.Services->EnsureFeature<CBTTerrainECS::CBTRenderFeature>();
    if (!cbtFeature.EnsureInitialized(*env.Device, *env.Services))
        GTEST_SKIP() << "CBT kernels unavailable in staged test directory";

    auto& ocean = env.Services->EnsureFeature<Ocean::OceanRenderFeature>();
    ocean.SetHasOcean(true);
    Ocean::OceanParamsGPU oceanParams{};
    oceanParams.SeaLevel = 4.0f;
    ocean.SetParams(oceanParams);

    const TextureHandle heights = env.TrackTexture(UploadFlatRidgeHeightTexture(*env.Device, 65u));
    ASSERT_TRUE(heights.IsValid());

    TerrainECS::TerrainInstanceInfo info{};
    info.Corner = TerrainECS::TerrainCorner(Mathematics::WorldPosition(0.0, 0.0, 0.0), 64.0f, 64.0f);
    info.WorldOriginY = 0.0f;
    info.SizeX = 64.0f;
    info.SizeZ = 64.0f;
    info.AuthoredSizeX = 64.0f;
    info.AuthoredSizeZ = 64.0f;
    info.HeightScale = 30.0f;
    info.WorldMinY = 0.0f;
    info.WorldMaxY = 30.0f;
    info.HeightmapTexture = heights;
    info.RenderLayers = RenderLayerMask::All();
    info.Handle = {1u, 1u};
    // Populate non-empty AtlasRowBytes so steady-frame allocation checks catch any by-value TerrainInstanceInfo copy.
    info.AtlasRowBytes.assign(64u, 0x5Au);
    info.AtlasRowCount = 4u;
    terrainFeature.SetActiveTerrains({info});

    Terrain::TerrainGPUParams gpuRow{};
    gpuRow.WorldOriginX = -32.0f;
    gpuRow.WorldOriginZ = -32.0f;
    gpuRow.WorldSizeX = 64.0f;
    gpuRow.WorldSizeZ = 64.0f;
    gpuRow.HeightScale = 30.0f;
    gpuRow.MaterialTiling = 10.0f;
    terrainFeature.UploadTerrainParamsArray(std::span<const Terrain::TerrainGPUParams>(&gpuRow, 1u),
                                            std::span<const TerrainECS::TerrainInstanceInfo>(&info, 1u),
                                            std::span<const Terrain::TerrainMaterialRecord>(
                                                Terrain::kDefaultTerrainMaterials, Terrain::kTerrainLayerRoleCount),
                                            0u);

    CBTTerrain::CBTClassifyDesc classify{};
    classify.TargetDepth = 10u;
    cbtFeature.SetActive(true, classify, 8.0f, Components::kNoTerrainSeaLevel,
                         CBTTerrainECS::CBTRenderFeature::DomainConfig{}, 0u);

    const CameraId camId = env.Services->Views().AllocateCamera("GIClipmapCam");
    env.Services->Views().SetCameraData(camId, MakeCameraAt({0.0f, 15.0f, -20.0f}), CameraRanges{0.5f, 2000.0f});
    const ViewId viewId = env.Services->Views().AllocateView("GIClipmapView", camId, ViewPurpose::Game);
    env.Services->Views().SetViewTargets(viewId, 64u, 64u, 1u, ViewClearConfig{});

    RenderPipelineInstance instance(*env.Services, registry);
    instance.SetBlueprint(MakeTerrainPipelineBlueprint());
    auto& gi = env.Services->EnsureFeature<CBTTerrainECS::GITraceSceneFeature>();

    {
        Pools pools(env.Device.get());
        RGFrame frame(env.Device.get(), &pools.Persistent, &pools.Transient, &pools.Upload);

        // Frame 0: initial full bake across all 9 levels (exact 6.00 MiB allocation) with explicit viewpoint anchor.
        const CBTTerrainECS::GITraceSceneRequest req0{{2, 0, -1}, Mathematics::WorldPosition(0.0, 15.0, -20.0)};
        bool sawBake = false;
        bool sawMinMax = false;
        CBTTerrainECS::GITraceSceneFrame scene{};
        RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, 0u, req0, sawBake, sawMinMax, scene);
        EXPECT_TRUE(sawBake);
        EXPECT_TRUE(sawMinMax);
        EXPECT_TRUE(scene.HasTerrainClipmap());
        EXPECT_TRUE(scene.HasWaterPlanes());
        EXPECT_TRUE(scene.ClipmapPointSampler.IsValid());
        EXPECT_EQ(scene.ClipmapGPUParams.LevelCount, CBTTerrain::kGITerrainClipmapLevels);
        const uint64_t initialBakeSerial = scene.TerrainBakeSerial;
        EXPECT_GT(initialBakeSerial, 0u);
        EXPECT_NE(scene.WaterContentKey, 0u);
        EXPECT_DOUBLE_EQ(TestAccess::TraceAnchorWorldX(gi), 2.0 * Mathematics::kWorldSectorSize);
        EXPECT_DOUBLE_EQ(TestAccess::TraceAnchorWorldZ(gi), -1.0 * Mathematics::kWorldSectorSize);
        EXPECT_TRUE(TestAccess::HasTerrainClipmap(gi, frame));
        EXPECT_TRUE(TestAccess::GetClipmapBaseRG(gi, frame).IsValid());
        EXPECT_TRUE(TestAccess::GetClipmapMinMaxRG(gi, frame).IsValid());
        EXPECT_EQ(TestAccess::AllocatedClipmapBytes(gi), CBTTerrain::GITerrainClipmapTotalBytes());
        EXPECT_LE(TestAccess::AllocatedClipmapBytes(gi), CBTTerrain::kGITerrainClipmapMaxBytes);
        EXPECT_EQ(TestAccess::GetLastClipmapBakeRectCount(gi), CBTTerrain::kGITerrainClipmapLevels);
        EXPECT_EQ(TestAccess::GetLastClipmapDirtyLevelMask(gi), (1u << CBTTerrain::kGITerrainClipmapLevels) - 1u);

        // Frame 1: stationary viewpoint & no terrain edits -> warm steady frame (fully elided).
        RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, 1u, req0, sawBake, sawMinMax, scene);
        EXPECT_FALSE(sawBake);
        EXPECT_FALSE(sawMinMax);
        EXPECT_TRUE(scene.HasTerrainClipmap());
        EXPECT_EQ(scene.TerrainBakeSerial, initialBakeSerial);
        EXPECT_EQ(TestAccess::GetLastClipmapBakeRectCount(gi), 0u);
        EXPECT_EQ(TestAccess::GetLastClipmapDirtyLevelMask(gi), 0u);

        // Frame 2: steady repeat after warm-up performs 0 heap allocations inside DeclareForConsumer.
        uint64_t steadyDeclareAllocs = ~0ull;
        RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, 2u, req0, sawBake, sawMinMax, scene,
                          &steadyDeclareAllocs);
        EXPECT_FALSE(sawBake);
        EXPECT_FALSE(sawMinMax);
        EXPECT_TRUE(scene.HasTerrainClipmap());
        EXPECT_TRUE(scene.HasWaterPlanes());
        EXPECT_EQ(scene.TerrainBakeSerial, initialBakeSerial);
        EXPECT_EQ(steadyDeclareAllocs, 0u) << "steady requested frame DeclareForConsumer must allocate 0 bytes on heap";
        ::testing::Test::RecordProperty("SteadyRequestedFrameAllocs", std::to_string(steadyDeclareAllocs));

        // Frame 3: viewpoint moves (+4 m, -2 m) -> incremental toroidal scroll on fine levels only (L8 untouched).
        const CBTTerrainECS::GITraceSceneRequest reqScroll{{2, 0, -1}, Mathematics::WorldPosition(4.0, 15.0, -22.0)};
        RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, 3u, reqScroll, sawBake, sawMinMax,
                          scene);
        EXPECT_TRUE(sawBake);
        EXPECT_TRUE(sawMinMax);
        EXPECT_GT(scene.TerrainBakeSerial, initialBakeSerial);
        EXPECT_NE(TestAccess::GetLastClipmapDirtyLevelMask(gi) & 1u, 0u);
        EXPECT_EQ(TestAccess::GetLastClipmapDirtyLevelMask(gi) & (1u << 8u), 0u);

        // Frame 4: device rebuild resets feature handles and next requested frame re-bakes all 9 levels cleanly.
        gi.OnDeviceRebuilt(env.Device.get());
        EXPECT_FALSE(TestAccess::HasTerrainClipmap(gi, frame));
        EXPECT_FALSE(TestAccess::GetClipmapBaseRG(gi, frame).IsValid());
        EXPECT_EQ(TestAccess::AllocatedClipmapBytes(gi), 0u);
        RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, 4u, reqScroll, sawBake, sawMinMax,
                          scene);
        EXPECT_TRUE(sawBake);
        EXPECT_TRUE(sawMinMax);
        EXPECT_TRUE(scene.HasTerrainClipmap());
        EXPECT_EQ(TestAccess::AllocatedClipmapBytes(gi), CBTTerrain::GITerrainClipmapTotalBytes());

        // Frame 5: advancing frame without requesting exposes no stale RG handles from frame 4.
        frame.BeginFrame(5u);
        EXPECT_FALSE(TestAccess::IsRequestedForFrame(gi, frame));
        EXPECT_FALSE(TestAccess::HasTerrainClipmap(gi, frame));
        EXPECT_FALSE(TestAccess::GetClipmapBaseRG(gi, frame).IsValid());
        EXPECT_FALSE(TestAccess::GetClipmapMinMaxRG(gi, frame).IsValid());
    }

    EXPECT_EQ(env.Device->GetValidationStats().ErrorCount, 0u);
}

TEST(GITraceSceneDeclareTests, ConsumerPullUploadsOceanWaterPlanesUsesChangeSerialAndFallsBackToTerrainSeaLevel)
{
    TraceSceneTestEnv env;
    if (!env.InitDevice())
        GTEST_SKIP() << "no native headless GPU device available";
    if (env.Device->GetAPI() == GraphicsAPI::Vulkan && !env.Device->GetValidationStats().Enabled)
        GTEST_SKIP() << "Vulkan validation layer unavailable";

    ASSERT_TRUE(env.InitRenderServices());

    auto& gi = env.Services->EnsureFeature<CBTTerrainECS::GITraceSceneFeature>();
    auto& ocean = env.Services->EnsureFeature<Ocean::OceanRenderFeature>();
    ocean.SetHasOcean(true);
    Ocean::OceanParamsGPU oceanParams{};
    oceanParams.SeaLevel = 6.5f;
    oceanParams.DeepColor = ColorLinear(0.05f, 0.12f, 0.30f, 1.0f);
    oceanParams.SubSurfaceShallowCol = ColorLinear(0.25f, 0.60f, 0.55f, 1.0f);
    ocean.SetParams(oceanParams);

    const CameraId camId = env.Services->Views().AllocateCamera("GIWaterCam");
    env.Services->Views().SetCameraData(camId, MakeCameraAt({0.0f, 20.0f, 0.0f}), CameraRanges{0.5f, 2000.0f});
    const ViewId viewId = env.Services->Views().AllocateView("GIWaterView", camId, ViewPurpose::Game);
    env.Services->Views().SetViewTargets(viewId, 64u, 64u, 1u, ViewClearConfig{});

    const BufferHandle waterRb = env.TrackBuffer(CreateWaterReadbackBuffer(*env.Device, "GIWaterTest.Readback"));
    ASSERT_TRUE(waterRb.IsValid());

    {
        Pools pools(env.Device.get());
        RGFrame frame(env.Device.get(), &pools.Persistent, &pools.Transient, &pools.Upload);
        const CBTTerrainECS::GITraceSceneRequest req{{0, 0, 0}, Mathematics::WorldPosition(0.0, 20.0, 0.0)};

        // Frame 0: consumer pull copies once and uploads unbounded ocean plane.
        bool sawUpload = false;
        CBTTerrainECS::GITraceSceneFrame scene{};
        RunConsumerPull(*env.Device, *env.Services, gi, frame, req, 0u, sawUpload, scene);
        EXPECT_TRUE(sawUpload);
        EXPECT_TRUE(scene.HasWaterPlanes());
        EXPECT_EQ(scene.WaterPlaneCount, 1u);
        EXPECT_EQ(scene.WaterAnchorSector, req.AnchorSector);
        EXPECT_NE(scene.WaterContentKey, 0u);
        EXPECT_TRUE(TestAccess::HasWaterPlanes(gi, frame));
        EXPECT_TRUE(TestAccess::GetWaterPlaneBufferRG(gi, frame).IsValid());
        EXPECT_EQ(TestAccess::GetOceanSnapshotCopyCount(gi), 1u);
        EXPECT_FLOAT_EQ(TestAccess::GetLastWaterPlaneSnapshot(gi).Planes[0].PlaneMeta.x, 6.5f);

        // Frame 1: steady frame (even with advancing Ocean time) performs 0 copies and elides upload.
        oceanParams.Time = 12.5f;
        ocean.SetParams(oceanParams);
        RunConsumerPull(*env.Device, *env.Services, gi, frame, req, 1u, sawUpload, scene);
        EXPECT_FALSE(sawUpload);
        EXPECT_TRUE(scene.HasWaterPlanes());
        EXPECT_EQ(TestAccess::GetOceanSnapshotCopyCount(gi), 1u);

        // Frame 2: mutating water bodies bumps serial -> exactly 1 copy and re-upload with 2 records.
        Ocean::OceanRenderFeature::WaterBodyBox box{};
        box.CenterXZ = Mathematics::Vector2(10.0f, 10.0f);
        box.HalfExtentXZ = Mathematics::Vector2(8.0f, 8.0f);
        box.Drawn = true;
        ocean.SetWaterBodies({box}, true);

        Ocean::OceanRenderFeature::WaterBodyPolygon poly{};
        poly.PointCount = 4u;
        poly.PointsXZ[0] = Mathematics::Vector2(-20.0f, -20.0f);
        poly.PointsXZ[1] = Mathematics::Vector2(-10.0f, -20.0f);
        poly.PointsXZ[2] = Mathematics::Vector2(-10.0f, -10.0f);
        poly.PointsXZ[3] = Mathematics::Vector2(-20.0f, -10.0f);
        poly.Drawn = true;
        ocean.SetWaterBodyPolygons({poly});

        RunConsumerPull(*env.Device, *env.Services, gi, frame, req, 2u, sawUpload, scene, waterRb);
        EXPECT_TRUE(sawUpload);
        EXPECT_EQ(scene.WaterPlaneCount, 2u);
        EXPECT_EQ(TestAccess::GetOceanSnapshotCopyCount(gi), 2u);
        CBTTerrain::GIWaterPlaneBufferGPU gpuBeforeShift{};
        ASSERT_TRUE(ReadbackWaterBuffer(*env.Device, waterRb, gpuBeforeShift));
        EXPECT_EQ(gpuBeforeShift.Header.PlaneCount, 2u);
        EXPECT_NEAR(gpuBeforeShift.Planes[0].BoundsXZ.x, 10.0f, 1.0e-3f);
        EXPECT_NEAR(gpuBeforeShift.Planes[1].BoundsXZ.x, -20.0f, 1.0e-3f);

        // Frame 3: single consumer changes AnchorSector (+1 on X) while ocean is unchanged -> must rebuild & re-upload
        // with bounds shifted by -kWorldSectorSize and zero redundant ocean snapshot copies.
        const CBTTerrainECS::GITraceSceneRequest reqShifted{
            {1, 0, 0}, Mathematics::WorldPosition(Mathematics::kWorldSectorSize, 20.0, 0.0)};
        RunConsumerPull(*env.Device, *env.Services, gi, frame, reqShifted, 3u, sawUpload, scene, waterRb);
        EXPECT_TRUE(sawUpload);
        EXPECT_TRUE(scene.HasWaterPlanes());
        EXPECT_EQ(scene.WaterPlaneCount, 2u);
        EXPECT_EQ(scene.WaterAnchorSector, reqShifted.AnchorSector);
        EXPECT_EQ(TestAccess::GetOceanSnapshotCopyCount(gi), 2u);
        const float expectedBoxX = 10.0f - static_cast<float>(Mathematics::kWorldSectorSize);
        const float expectedPolyMinX = -20.0f - static_cast<float>(Mathematics::kWorldSectorSize);
        EXPECT_NEAR(TestAccess::GetLastWaterPlaneSnapshot(gi).Planes[0].BoundsXZ.x, expectedBoxX, 1.0e-3f);
        CBTTerrain::GIWaterPlaneBufferGPU gpuAfterShift{};
        ASSERT_TRUE(ReadbackWaterBuffer(*env.Device, waterRb, gpuAfterShift));
        EXPECT_EQ(gpuAfterShift.Header.PlaneCount, 2u);
        EXPECT_NEAR(gpuAfterShift.Planes[0].BoundsXZ.x, expectedBoxX, 1.0e-3f);
        EXPECT_NEAR(gpuAfterShift.Planes[0].BoundsXZ.y, 10.0f, 1.0e-3f);
        EXPECT_NEAR(gpuAfterShift.Planes[1].BoundsXZ.x, expectedPolyMinX, 1.0e-3f);

        // Frame 4: disabling Ocean bumps serial -> 1 copy and count drops to 0.
        ocean.SetHasOcean(false);
        RunConsumerPull(*env.Device, *env.Services, gi, frame, reqShifted, 4u, sawUpload, scene);
        EXPECT_TRUE(sawUpload);
        EXPECT_FALSE(scene.HasWaterPlanes());
        EXPECT_EQ(TestAccess::GetWaterPlaneCount(gi), 0u);
        EXPECT_EQ(TestAccess::GetOceanSnapshotCopyCount(gi), 3u);

        // Frame 5: with Ocean off and a planar CBT terrain SeaLevel active, consumer pull falls back to CBTWaterPlane.
        env.InitTerrainService();
        auto& terrainFeature = env.Services->EnsureFeature<TerrainECS::TerrainRenderFeature>();
        ASSERT_TRUE(terrainFeature.Initialize(env.Device.get()));
        const TextureHandle heights = env.TrackTexture(UploadFlatRidgeHeightTexture(*env.Device, 17u));
        ASSERT_TRUE(heights.IsValid());
        TerrainECS::TerrainInstanceInfo tInfo{};
        tInfo.Corner = TerrainECS::TerrainCorner(Mathematics::WorldPosition(0.0, 0.0, 0.0), 64.0f, 64.0f);
        tInfo.SizeX = 64.0f;
        tInfo.SizeZ = 64.0f;
        tInfo.AuthoredSizeX = 64.0f;
        tInfo.AuthoredSizeZ = 64.0f;
        tInfo.HeightScale = 10.0f;
        tInfo.HeightmapTexture = heights;
        tInfo.RenderLayers = RenderLayerMask::All();
        tInfo.Handle = {1u, 1u};
        terrainFeature.SetActiveTerrains({tInfo});
        auto& cbt = env.Services->EnsureFeature<CBTTerrainECS::CBTRenderFeature>();
        if (cbt.EnsureInitialized(*env.Device, *env.Services))
        {
            CBTTerrain::CBTClassifyDesc cls{};
            cls.TargetDepth = 8u;
            cbt.SetActive(true, cls, 8.0f, 3.25f, CBTTerrainECS::CBTRenderFeature::DomainConfig{}, 0u);
            CBTTerrain::CBTFrameParams fp{};
            ASSERT_TRUE(cbt.BuildFrameParams(*env.Services, viewId, 64u, 64u, 0u, fp));
            EXPECT_EQ(cbt.GetWaterPlane().Source, CBTTerrainECS::CBTWaterPlaneSource::TerrainSeaLevel);

            RunConsumerPull(*env.Device, *env.Services, gi, frame, req, 5u, sawUpload, scene);
            EXPECT_TRUE(sawUpload);
            EXPECT_TRUE(scene.HasWaterPlanes());
            EXPECT_EQ(scene.WaterPlaneCount, 1u);
            EXPECT_EQ(TestAccess::GetOceanSnapshotCopyCount(gi), 3u);
            EXPECT_FLOAT_EQ(TestAccess::GetLastWaterPlaneSnapshot(gi).Planes[0].PlaneMeta.x, 3.25f);

            // Frame 6: deactivating CBT without re-running BuildFrameParams must not leak a stale fallback plane.
            cbt.SetActive(false, cls, 8.0f, 3.25f, CBTTerrainECS::CBTRenderFeature::DomainConfig{}, 0u);
            RunConsumerPull(*env.Device, *env.Services, gi, frame, req, 6u, sawUpload, scene);
            EXPECT_TRUE(sawUpload);
            EXPECT_FALSE(scene.HasWaterPlanes());
            EXPECT_EQ(scene.WaterPlaneCount, 0u);

            // Frame 7: spherical domain must never emit a planar fallback water plane.
            CBTTerrainECS::CBTRenderFeature::DomainConfig sphereDomain{};
            sphereDomain.DomainMode = CBTTerrain::kDomainSpherical;
            cbt.SetActive(true, cls, 8.0f, 3.25f, sphereDomain, 0u);
            RunConsumerPull(*env.Device, *env.Services, gi, frame, req, 7u, sawUpload, scene);
            EXPECT_FALSE(scene.HasWaterPlanes());
            EXPECT_EQ(scene.WaterPlaneCount, 0u);

            // Frame 8: CBT water plane cached from Ocean must not emit a fallback after Ocean turns off. Before that,
            // the frame params carry the plane that the feature resolves from the ocean's seabed cover of the view.
            ASSERT_TRUE(ocean.Initialize(env.Device.get()));
            ocean.SetWaterBodies({}, false); // a surface that water bodies constrain gives no seabed cover
            cbt.SetActive(true, cls, 8.0f, Components::kNoTerrainSeaLevel,
                          CBTTerrainECS::CBTRenderFeature::DomainConfig{}, 0u);
            ocean.SetHasOcean(true);
            ASSERT_TRUE(cbt.BuildFrameParams(*env.Services, viewId, 64u, 64u, 1u, fp));
            const CBTTerrainECS::CBTWaterPlane& plane = cbt.GetWaterPlane();
            EXPECT_EQ(plane.Source, CBTTerrainECS::CBTWaterPlaneSource::Ocean);
            // A reach and a drop that differ make a swap of the two fields visible.
            ASSERT_GT(plane.RefractionReach, 0.0f);
            ASSERT_GT(plane.SteepestRayDrop, 0.0f);
            ASSERT_NE(plane.RefractionReach, plane.SteepestRayDrop);
            EXPECT_EQ(fp.WaterPlane[0], plane.SurfaceY);
            EXPECT_EQ(fp.WaterPlane[1], plane.MarginM);
            EXPECT_EQ(fp.WaterPlane[2], plane.SubmergedCoarsen);
            EXPECT_EQ(fp.WaterShore.x, plane.ShoreDepthM);
            EXPECT_EQ(fp.WaterShore.y, plane.RefractionReach);
            EXPECT_EQ(fp.WaterShore.z, plane.SteepestRayDrop);
            EXPECT_EQ(fp.WaterShore.w, plane.OpaqueDepthM);
            cbt.BuildCullViewTable(*env.Services, viewId, {}, fp);
            EXPECT_EQ(fp.SeabedRayDrop.x, plane.SteepestRayDrop) << "cull view 0 takes the ray drop of its own cover";
            ocean.SetHasOcean(false);
            RunConsumerPull(*env.Device, *env.Services, gi, frame, req, 8u, sawUpload, scene);
            EXPECT_FALSE(scene.HasWaterPlanes());
            EXPECT_EQ(scene.WaterPlaneCount, 0u);
        }
    }

    EXPECT_EQ(env.Device->GetValidationStats().ErrorCount, 0u);
}

TEST(GITraceSceneDeclareTests, MultiConsumerDifferentAnchorSectorsPreserveBothAnchors)
{
    TraceSceneTestEnv env;
    if (!env.InitDevice())
        GTEST_SKIP() << "no native headless GPU device available";
    if (env.Device->GetAPI() == GraphicsAPI::Vulkan && !env.Device->GetValidationStats().Enabled)
        GTEST_SKIP() << "Vulkan validation layer unavailable";

    env.InitTerrainService();
    ASSERT_TRUE(env.InitRenderServices());

    RenderPipelineNodeRegistry registry;
    Nodes::RegisterEngineNodeTypes(registry);
    TerrainECS::RegisterTerrainPipelineNodes(registry);
    CBTTerrainECS::RegisterCBTPipelineNodes(registry);

    auto& terrainFeature = env.Services->EnsureFeature<TerrainECS::TerrainRenderFeature>();
    ASSERT_TRUE(terrainFeature.Initialize(env.Device.get()));
    auto& cbtFeature = env.Services->EnsureFeature<CBTTerrainECS::CBTRenderFeature>();
    if (!cbtFeature.EnsureInitialized(*env.Device, *env.Services))
        GTEST_SKIP() << "CBT kernels unavailable in staged test directory";

    const TextureHandle heights = env.TrackTexture(UploadFlatRidgeHeightTexture(*env.Device, 65u));
    ASSERT_TRUE(heights.IsValid());

    TerrainECS::TerrainInstanceInfo info{};
    info.Corner = TerrainECS::TerrainCorner(Mathematics::WorldPosition(1024.0, 0.0, 0.0), 64.0f, 64.0f);
    info.SizeX = 64.0f;
    info.SizeZ = 64.0f;
    info.AuthoredSizeX = 64.0f;
    info.AuthoredSizeZ = 64.0f;
    info.HeightScale = 20.0f;
    info.WorldMaxY = 20.0f;
    info.HeightmapTexture = heights;
    info.RenderLayers = RenderLayerMask::All();
    info.Handle = {1u, 1u};
    // Populate non-empty AtlasRowBytes so steady-frame allocation checks catch any by-value TerrainInstanceInfo copy.
    info.AtlasRowBytes.assign(64u, 0x5Au);
    info.AtlasRowCount = 4u;
    terrainFeature.SetActiveTerrains({info});

    CBTTerrain::CBTClassifyDesc classify{};
    classify.TargetDepth = 10u;
    cbtFeature.SetActive(true, classify, 8.0f, Components::kNoTerrainSeaLevel,
                         CBTTerrainECS::CBTRenderFeature::DomainConfig{}, 0u);

    auto& ocean = env.Services->EnsureFeature<Ocean::OceanRenderFeature>();
    ocean.SetHasOcean(true);
    Ocean::OceanParamsGPU oceanParams{};
    oceanParams.SeaLevel = 5.0f;
    ocean.SetParams(oceanParams);
    Ocean::OceanAnchor oceanAnchor{};
    oceanAnchor.SectorX = 1;
    oceanAnchor.SectorZ = 0;
    ocean.SetAnchor(oceanAnchor);
    Ocean::OceanRenderFeature::WaterBodyBox box{};
    box.CenterXZ = Mathematics::Vector2(20.0f, 10.0f);
    box.HalfExtentXZ = Mathematics::Vector2(8.0f, 8.0f);
    box.Drawn = true;
    ocean.SetWaterBodies({box}, /*constrainSurface=*/true);

    const CameraId camId = env.Services->Views().AllocateCamera("GIMultiAnchorCam");
    env.Services->Views().SetCameraData(camId, MakeCameraAt({1024.0f, 15.0f, -20.0f}), CameraRanges{0.5f, 2000.0f});
    const ViewId viewId = env.Services->Views().AllocateView("GIMultiAnchorView", camId, ViewPurpose::Game);
    env.Services->Views().SetViewTargets(viewId, 64u, 64u, 1u, ViewClearConfig{});

    RenderPipelineInstance instance(*env.Services, registry);
    instance.SetBlueprint(MakeTerrainPipelineBlueprint());

    const BufferHandle rbA = env.TrackBuffer(CreateWaterReadbackBuffer(*env.Device, "GIMultiAnchor.WaterRBA"));
    const BufferHandle rbB = env.TrackBuffer(CreateWaterReadbackBuffer(*env.Device, "GIMultiAnchor.WaterRBB"));
    ASSERT_TRUE(rbA.IsValid() && rbB.IsValid());

    auto& gi = env.Services->EnsureFeature<CBTTerrainECS::GITraceSceneFeature>();
    const CBTTerrainECS::GITraceSceneRequest reqA{{1, 0, 0}, Mathematics::WorldPosition(1024.0, 0.0, 0.0)};
    const CBTTerrainECS::GITraceSceneRequest reqB{{0, 0, 0}, Mathematics::WorldPosition(0.0, 0.0, 0.0)};

    {
        Pools pools(env.Device.get());
        RGFrame frame(env.Device.get(), &pools.Persistent, &pools.Transient, &pools.Upload);

        // Frame 0: initial bake + persistent water upload for Consumer A, re-anchored transient water for Consumer B.
        uint64_t frame0BakeSerial = 0u;
        uint64_t frame0WaterKeyA = 0u;
        uint64_t frame0WaterKeyB = 0u;
        {
            frame.BeginFrame(0u);
            const RGTexture color = frame.ImportPersistentTexture("MultiAnchorColor", MakeColorTargetDesc());
            const RGTexture depth = frame.ImportPersistentTexture("MultiAnchorDepth", MakeDepthTargetDesc());
            env.Services->BeginWorldDrawFrame();
            env.Services->BuildWorldBatchKeys();
            const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
            const std::vector<ViewDesc> views(env.Services->Views().GetViews().begin(),
                                              env.Services->Views().GetViews().end());
            instance.Declare(frame, targets, views);

            const CBTTerrainECS::GITraceSceneRequest reqAHighY{{1, 3, 0}, Mathematics::WorldPosition(1024.0, 3072.0, 0.0)};
            const CBTTerrainECS::GITraceSceneFrame sceneA = gi.DeclareForConsumer(*env.Services, frame, reqA);
            const CBTTerrainECS::GITraceSceneFrame sceneAHighY = gi.DeclareForConsumer(*env.Services, frame, reqAHighY);
            const CBTTerrainECS::GITraceSceneFrame sceneB = gi.DeclareForConsumer(*env.Services, frame, reqB);
            const CBTTerrainECS::GITraceSceneFrame sceneA2 = gi.DeclareForConsumer(*env.Services, frame, reqA);

            ASSERT_TRUE(sceneA.HasTerrainClipmap());
            ASSERT_TRUE(sceneAHighY.HasTerrainClipmap());
            ASSERT_TRUE(sceneB.HasTerrainClipmap());
            ASSERT_TRUE(sceneA.HasWaterPlanes());
            ASSERT_TRUE(sceneAHighY.HasWaterPlanes());
            ASSERT_TRUE(sceneB.HasWaterPlanes());
            EXPECT_TRUE(HasPassNamed(frame, "GI.WaterPlanes.Upload"));
            EXPECT_TRUE(HasPassNamed(frame, "GI.WaterPlanes.ReanchoredUpload"));

            // Consumer B must not overwrite Consumer A's active frame anchor.
            EXPECT_DOUBLE_EQ(TestAccess::TraceAnchorWorldX(gi), Mathematics::kWorldSectorSize);
            // Consumer B's clipmap origin relative to sector 0 must be shifted by +1024 m vs sector 1.
            EXPECT_NEAR(sceneB.ClipmapGPUParams.LevelOriginRelXZTexel[0].x -
                            sceneA.ClipmapGPUParams.LevelOriginRelXZTexel[0].x,
                        static_cast<float>(Mathematics::kWorldSectorSize), 1.0e-3f);
            EXPECT_FLOAT_EQ(sceneA2.ClipmapGPUParams.LevelOriginRelXZTexel[0].x,
                            sceneA.ClipmapGPUParams.LevelOriginRelXZTexel[0].x);
            EXPECT_EQ(sceneA2.WaterPlanes.Id, sceneA.WaterPlanes.Id);
            // Matching XZ anchor with a different Y sector must reuse Consumer A's persistent water buffer.
            EXPECT_EQ(sceneAHighY.WaterPlanes.Id, sceneA.WaterPlanes.Id);
            EXPECT_NE(sceneB.WaterPlanes.Id, sceneA.WaterPlanes.Id);
            EXPECT_EQ(sceneA.WaterAnchorSector, reqA.AnchorSector);
            EXPECT_EQ(sceneB.WaterAnchorSector, reqB.AnchorSector);
            EXPECT_EQ(sceneA2.WaterAnchorSector, reqA.AnchorSector);
            EXPECT_NE(sceneA.WaterContentKey, 0u);
            EXPECT_NE(sceneB.WaterContentKey, 0u);
            EXPECT_NE(sceneA.WaterContentKey, sceneB.WaterContentKey);
            frame0BakeSerial = sceneA.TerrainBakeSerial;
            frame0WaterKeyA = sceneA.WaterContentKey;
            frame0WaterKeyB = sceneB.WaterContentKey;

            const WaterReadbackPassData copyA{sceneA.WaterPlanes, rbA};
            const WaterReadbackPassData copyB{sceneB.WaterPlanes, rbB};
            frame.AddPass(
                "GIMultiAnchor.CopyWaterA", PassPhase::kDefault,
                [src = sceneA.WaterPlanes](RGPassBuilder& p) { DeclareWaterReadback(p, src); },
                [copyA](RGContext& ctx) { RecordWaterReadback(ctx, copyA); });
            frame.AddPass(
                "GIMultiAnchor.CopyWaterB", PassPhase::kDefault,
                [src = sceneB.WaterPlanes](RGPassBuilder& p) { DeclareWaterReadback(p, src); },
                [copyB](RGContext& ctx) { RecordWaterReadback(ctx, copyB); });

            frame.MarkOutput(color);
            frame.Execute();
            env.Device->WaitForIdle();

            CBTTerrain::GIWaterPlaneBufferGPU gpuA{};
            CBTTerrain::GIWaterPlaneBufferGPU gpuB{};
            ASSERT_TRUE(ReadbackWaterBuffer(*env.Device, rbA, gpuA));
            ASSERT_TRUE(ReadbackWaterBuffer(*env.Device, rbB, gpuB));
            EXPECT_EQ(gpuA.Header.PlaneCount, 1u);
            EXPECT_EQ(gpuB.Header.PlaneCount, 1u);
            EXPECT_NEAR(gpuA.Planes[0].BoundsXZ.x, 20.0f, 1.0e-3f);
            EXPECT_NEAR(gpuB.Planes[0].BoundsXZ.x, static_cast<float>(Mathematics::kWorldSectorSize) + 20.0f, 1.0e-3f);
        }

        // Frame 1: repeating both requests must NOT rebuild or thrash the persistent water buffer or clipmap.
        {
            frame.BeginFrame(1u);
            const RGTexture color = frame.ImportPersistentTexture("MultiAnchorColor", MakeColorTargetDesc());
            const RGTexture depth = frame.ImportPersistentTexture("MultiAnchorDepth", MakeDepthTargetDesc());
            env.Services->BeginWorldDrawFrame();
            env.Services->BuildWorldBatchKeys();
            const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
            const std::vector<ViewDesc> views(env.Services->Views().GetViews().begin(),
                                              env.Services->Views().GetViews().end());
            instance.Declare(frame, targets, views);

            const CBTTerrainECS::GITraceSceneFrame sceneA = gi.DeclareForConsumer(*env.Services, frame, reqA);
            const CBTTerrainECS::GITraceSceneFrame sceneB = gi.DeclareForConsumer(*env.Services, frame, reqB);

            ASSERT_TRUE(sceneA.HasTerrainClipmap());
            ASSERT_TRUE(sceneB.HasTerrainClipmap());
            ASSERT_TRUE(sceneA.HasWaterPlanes());
            ASSERT_TRUE(sceneB.HasWaterPlanes());
            EXPECT_FALSE(HasPassNamed(frame, "GI.TerrainClipmap.Bake"));
            EXPECT_FALSE(HasPassNamed(frame, "GI.WaterPlanes.Upload"))
                << "persistent water buffer must not rebuild/thrash when a second consumer requests another anchor";
            EXPECT_FALSE(HasPassNamed(frame, "GI.WaterPlanes.ReanchoredUpload"))
                << "cached secondary re-anchored water buffer must elide uploads on steady frames";
            EXPECT_DOUBLE_EQ(TestAccess::TraceAnchorWorldX(gi), Mathematics::kWorldSectorSize);
            EXPECT_EQ(sceneA.TerrainBakeSerial, frame0BakeSerial);
            EXPECT_EQ(sceneA.WaterContentKey, frame0WaterKeyA);
            EXPECT_EQ(sceneB.WaterContentKey, frame0WaterKeyB);
            EXPECT_NEAR(sceneB.ClipmapGPUParams.LevelOriginRelXZTexel[0].x -
                            sceneA.ClipmapGPUParams.LevelOriginRelXZTexel[0].x,
                        static_cast<float>(Mathematics::kWorldSectorSize), 1.0e-3f);

            const WaterReadbackPassData copyA{sceneA.WaterPlanes, rbA};
            const WaterReadbackPassData copyB{sceneB.WaterPlanes, rbB};
            frame.AddPass(
                "GIMultiAnchor.CopyWaterA1", PassPhase::kDefault,
                [src = sceneA.WaterPlanes](RGPassBuilder& p) { DeclareWaterReadback(p, src); },
                [copyA](RGContext& ctx) { RecordWaterReadback(ctx, copyA); });
            frame.AddPass(
                "GIMultiAnchor.CopyWaterB1", PassPhase::kDefault,
                [src = sceneB.WaterPlanes](RGPassBuilder& p) { DeclareWaterReadback(p, src); },
                [copyB](RGContext& ctx) { RecordWaterReadback(ctx, copyB); });

            frame.MarkOutput(color);
            frame.Execute();
            env.Device->WaitForIdle();

            CBTTerrain::GIWaterPlaneBufferGPU gpuA{};
            CBTTerrain::GIWaterPlaneBufferGPU gpuB{};
            ASSERT_TRUE(ReadbackWaterBuffer(*env.Device, rbA, gpuA));
            ASSERT_TRUE(ReadbackWaterBuffer(*env.Device, rbB, gpuB));
            EXPECT_EQ(gpuA.Header.PlaneCount, 1u);
            EXPECT_EQ(gpuB.Header.PlaneCount, 1u);
            EXPECT_NEAR(gpuA.Planes[0].BoundsXZ.x, 20.0f, 1.0e-3f);
            EXPECT_NEAR(gpuB.Planes[0].BoundsXZ.x, static_cast<float>(Mathematics::kWorldSectorSize) + 20.0f, 1.0e-3f);
        }

        // Frame 2-3: 65 water boxes emit the >64-record overflow warning once on content change and do not
        // repeat it on the secondary re-anchor consumer or on subsequent steady frames.
        {
            std::vector<Ocean::OceanRenderFeature::WaterBodyBox> overflowBoxes(65u);
            for (uint32_t i = 0u; i < 65u; ++i)
            {
                overflowBoxes[i].CenterXZ = Mathematics::Vector2(static_cast<float>(i) * 4.0f, 0.0f);
                overflowBoxes[i].HalfExtentXZ = Mathematics::Vector2(1.0f, 1.0f);
                overflowBoxes[i].Drawn = true;
            }
            ocean.SetWaterBodies(overflowBoxes, true);

            std::vector<std::string> warnings;
            {
                TestLog::ScopedEngineLogCapture logCapture(&warnings, Logger::LogLevel::Warning);
                for (uint64_t fIdx = 2u; fIdx <= 3u; ++fIdx)
                {
                    frame.BeginFrame(fIdx);
                    const RGTexture color = frame.ImportPersistentTexture("MultiAnchorColor", MakeColorTargetDesc());
                    const RGTexture depth = frame.ImportPersistentTexture("MultiAnchorDepth", MakeDepthTargetDesc());
                    env.Services->BeginWorldDrawFrame();
                    env.Services->BuildWorldBatchKeys();
                    const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
                    const std::vector<ViewDesc> views(env.Services->Views().GetViews().begin(),
                                                      env.Services->Views().GetViews().end());
                    instance.Declare(frame, targets, views);
                    const CBTTerrainECS::GITraceSceneFrame sceneA = gi.DeclareForConsumer(*env.Services, frame, reqA);
                    const CBTTerrainECS::GITraceSceneFrame sceneB = gi.DeclareForConsumer(*env.Services, frame, reqB);
                    EXPECT_EQ(sceneA.WaterPlaneCount, CBTTerrain::kGIMaxWaterPlanes);
                    EXPECT_EQ(sceneB.WaterPlaneCount, CBTTerrain::kGIMaxWaterPlanes);
                    if (fIdx == 3u)
                        EXPECT_FALSE(HasPassNamed(frame, "GI.WaterPlanes.ReanchoredUpload"));
                    frame.MarkOutput(color);
                    frame.Execute();
                    env.Device->WaitForIdle();
                }
                Logger::Log::Flush();
            }
            EXPECT_EQ(TestLog::CountLinesContaining(warnings, "exceeds the 64 plane limit"), 1u)
                << "65th-record warning must log once on primary content change, not on secondary re-anchor or steady frames";
        }
    }

    EXPECT_EQ(env.Device->GetValidationStats().ErrorCount, 0u);
}

TEST(GITraceSceneDeclareTests, SphericalPlanetDeclaresClipmapZeroSteadyAllocsScrollsAndHandsOffAboveOrbitalAltitude)
{
    TraceSceneTestEnv env;
    if (!env.InitDevice())
        GTEST_SKIP() << "no native headless GPU device available";
    if (env.Device->GetAPI() == GraphicsAPI::Vulkan && !env.Device->GetValidationStats().Enabled)
        GTEST_SKIP() << "Vulkan validation layer unavailable";

    env.InitTerrainService();
    ASSERT_TRUE(env.InitRenderServices());

    RenderPipelineNodeRegistry registry;
    Nodes::RegisterEngineNodeTypes(registry);
    TerrainECS::RegisterTerrainPipelineNodes(registry);
    CBTTerrainECS::RegisterCBTPipelineNodes(registry);

    auto& terrainFeature = env.Services->EnsureFeature<TerrainECS::TerrainRenderFeature>();
    ASSERT_TRUE(terrainFeature.Initialize(env.Device.get()));
    auto& cbtFeature = env.Services->EnsureFeature<CBTTerrainECS::CBTRenderFeature>();
    if (!cbtFeature.EnsureInitialized(*env.Device, *env.Services))
        GTEST_SKIP() << "CBT kernels unavailable in staged test directory";

    // Spherical planet without a planar heightmap texture exercises the valid fallback descriptor binding path.
    TerrainECS::TerrainInstanceInfo info{};
    info.Corner = TerrainECS::TerrainCorner(Mathematics::WorldPosition(0.0, 0.0, 0.0), 64.0f, 64.0f);
    info.SizeX = 64.0f;
    info.SizeZ = 64.0f;
    info.AuthoredSizeX = 64.0f;
    info.AuthoredSizeZ = 64.0f;
    info.HeightScale = 1.0f;
    info.RenderLayers = RenderLayerMask::All();
    info.Handle = {1u, 1u};
    terrainFeature.SetActiveTerrains({info});

    constexpr double kPlanetRadius = 50000.0;
    const Mathematics::WorldPosition planetCenter{0.0, 0.0, 0.0};
    CBTTerrainECS::CBTRenderFeature::DomainConfig sphereDomain{};
    sphereDomain.DomainMode = CBTTerrain::kDomainSpherical;
    sphereDomain.PlanetRadius = static_cast<float>(kPlanetRadius);
    sphereDomain.ReliefAmplitude = 80.0f;
    sphereDomain.ReliefFrequency = 10.0f;
    sphereDomain.ReliefOctaves = 4u;
    sphereDomain.PlanetCenter = planetCenter;

    CBTTerrain::CBTClassifyDesc classify{};
    classify.TargetDepth = 8u;
    cbtFeature.SetActive(true, classify, 8.0f, Components::kNoTerrainSeaLevel, sphereDomain, 0u);

    const CameraId camId = env.Services->Views().AllocateCamera("GISphereCam");
    env.Services->Views().SetCameraData(camId, MakeCameraAt({0.0f, static_cast<float>(kPlanetRadius + 500.0), 0.0f}),
                                        CameraRanges{0.5f, 100000.0f});
    const ViewId viewId = env.Services->Views().AllocateView("GISphereView", camId, ViewPurpose::Game);
    env.Services->Views().SetViewTargets(viewId, 64u, 64u, 1u, ViewClearConfig{});

    RenderPipelineInstance instance(*env.Services, registry);
    instance.SetBlueprint(MakeTerrainPipelineBlueprint());

    {
        Pools pools(env.Device.get());
        RGFrame frame(env.Device.get(), &pools.Persistent, &pools.Transient, &pools.Upload);

        // Frame 0: Class-0 no consumer -> zero clipmap passes and zero VRAM allocated even with active spherical CBT.
        RunWithoutConsumer(*env.Device, *env.Services, instance, frame, viewId, 0u);
        EXPECT_EQ(env.Services->GetFeature<CBTTerrainECS::GITraceSceneFeature>(), nullptr);

        auto& gi = env.Services->EnsureFeature<CBTTerrainECS::GITraceSceneFeature>();
        RunWithoutConsumer(*env.Device, *env.Services, instance, frame, viewId, 1u);
        EXPECT_EQ(TestAccess::AllocatedClipmapBytes(gi), 0u);
        EXPECT_FALSE(TestAccess::HasTerrainClipmap(gi, frame));

        // Frame 2: consumer pull at altitude 500 m (<= 32 km) declares spherical clipmap across all 9 levels.
        const Mathematics::WorldPosition surfaceViewWS{0.0, kPlanetRadius + 500.0, 0.0};
        Mathematics::Vector3Int surfaceSector{};
        Mathematics::Vector3 surfaceLocal{};
        surfaceViewWS.ToSector(surfaceSector, surfaceLocal);
        const CBTTerrainECS::GITraceSceneRequest reqSurface{surfaceSector, surfaceViewWS};

        bool sawBake = false;
        bool sawMinMax = false;
        CBTTerrainECS::GITraceSceneFrame scene{};
        RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, 2u, reqSurface, sawBake, sawMinMax,
                          scene);
        EXPECT_TRUE(sawBake);
        EXPECT_TRUE(sawMinMax);
        EXPECT_TRUE(scene.HasTerrainClipmap());
        EXPECT_FALSE(scene.HasWaterPlanes());
        EXPECT_TRUE(TestAccess::ClipmapIsSpherical(gi));
        EXPECT_DOUBLE_EQ(TestAccess::TraceAnchorWorldY(gi),
                         static_cast<double>(surfaceSector.y) * Mathematics::kWorldSectorSize);
        EXPECT_EQ(scene.ClipmapGPUParams.LevelCount, CBTTerrain::kGITerrainClipmapLevels);
        EXPECT_NEAR(scene.ClipmapGPUParams.CurvatureParams.z, static_cast<float>(0.5 / kPlanetRadius), 1e-11f);
        EXPECT_NEAR(scene.ClipmapGPUParams.CurvatureParams.w, static_cast<float>(kPlanetRadius), 1e-2f);
        EXPECT_EQ(TestAccess::AllocatedClipmapBytes(gi), CBTTerrain::GITerrainClipmapTotalBytes());
        EXPECT_EQ(TestAccess::GetLastClipmapBakeRectCount(gi), CBTTerrain::kGITerrainClipmapLevels);
        const uint64_t initialBakeSerial = scene.TerrainBakeSerial;
        EXPECT_GT(initialBakeSerial, 0u);

        // Frame 3: warm steady spherical frame elides bake and min/max passes.
        RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, 3u, reqSurface, sawBake, sawMinMax,
                          scene);
        EXPECT_FALSE(sawBake);
        EXPECT_FALSE(sawMinMax);
        EXPECT_TRUE(scene.HasTerrainClipmap());
        EXPECT_EQ(scene.TerrainBakeSerial, initialBakeSerial);

        // Frame 4: steady spherical repeat allocates zero bytes on heap inside DeclareForConsumer.
        uint64_t steadySphericalAllocs = ~0ull;
        RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, 4u, reqSurface, sawBake, sawMinMax,
                          scene, &steadySphericalAllocs);
        EXPECT_FALSE(sawBake);
        EXPECT_FALSE(sawMinMax);
        EXPECT_TRUE(scene.HasTerrainClipmap());
        EXPECT_EQ(steadySphericalAllocs, 0u) << "steady spherical DeclareForConsumer must allocate 0 bytes on heap";
        ::testing::Test::RecordProperty("SteadySphericalDeclareAllocs", std::to_string(steadySphericalAllocs));

        // Frame 5: small tangential movement (+4 m, +2 m, without crossing 0) scrolls fine levels while L8 stays untouched.
        const CBTTerrainECS::GITraceSceneRequest reqScroll{
            surfaceSector, Mathematics::WorldPosition{4.0, kPlanetRadius + 500.0, 2.0}};
        RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, 5u, reqScroll, sawBake, sawMinMax,
                          scene);
        EXPECT_TRUE(sawBake);
        EXPECT_TRUE(sawMinMax);
        EXPECT_GT(scene.TerrainBakeSerial, initialBakeSerial);
        EXPECT_NE(TestAccess::GetLastClipmapDirtyLevelMask(gi) & 1u, 0u);
        EXPECT_EQ(TestAccess::GetLastClipmapDirtyLevelMask(gi) & (1u << 8u), 0u);

        // Frame 6: multi-consumer with a different vertical AnchorSector gets rebased TangentUp.w without re-baking.
        {
            frame.BeginFrame(6u);
            const RGTexture color = frame.ImportPersistentTexture("TestColor", MakeColorTargetDesc());
            const RGTexture depth = frame.ImportPersistentTexture("TestDepth", MakeDepthTargetDesc());
            env.Services->BeginWorldDrawFrame();
            env.Services->BuildWorldBatchKeys();
            const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
            const std::vector<ViewDesc> views(env.Services->Views().GetViews().begin(),
                                              env.Services->Views().GetViews().end());
            instance.Declare(frame, targets, views);

            const CBTTerrainECS::GITraceSceneFrame scenePrimary = gi.DeclareForConsumer(*env.Services, frame, reqScroll);
            const Mathematics::Vector3Int shiftedSector{surfaceSector.x, surfaceSector.y + 1, surfaceSector.z};
            const CBTTerrainECS::GITraceSceneRequest reqShiftedY{shiftedSector, reqScroll.ClipmapCenterWS};
            const CBTTerrainECS::GITraceSceneFrame sceneSecondary =
                gi.DeclareForConsumer(*env.Services, frame, reqShiftedY);

            EXPECT_TRUE(scenePrimary.HasTerrainClipmap());
            EXPECT_TRUE(sceneSecondary.HasTerrainClipmap());
            EXPECT_FALSE(HasPassNamed(frame, "GI.TerrainClipmap.Bake"));
            EXPECT_NEAR(sceneSecondary.ClipmapGPUParams.TangentUp.w - scenePrimary.ClipmapGPUParams.TangentUp.w,
                        -static_cast<float>(Mathematics::kWorldSectorSize), 1e-2f);

            frame.MarkOutput(color);
            frame.Execute();
            env.Device->WaitForIdle();
        }

        // Frame 7: orbital handoff (altitude = 35,000 m > 32,000 m) sets LevelCount == 0 with 0 bake/minmax passes.
        const Mathematics::WorldPosition orbitViewWS{0.0, kPlanetRadius + 35000.0, 0.0};
        Mathematics::Vector3Int orbitSector{};
        Mathematics::Vector3 orbitLocal{};
        orbitViewWS.ToSector(orbitSector, orbitLocal);
        const CBTTerrainECS::GITraceSceneRequest reqOrbit{orbitSector, orbitViewWS};
        RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, 7u, reqOrbit, sawBake, sawMinMax,
                          scene);
        EXPECT_FALSE(sawBake);
        EXPECT_FALSE(sawMinMax);
        EXPECT_FALSE(scene.HasTerrainClipmap());
        EXPECT_EQ(scene.ClipmapGPUParams.LevelCount, 0u);
        EXPECT_EQ(CountPassesWithPrefix(frame, "GI.TerrainClipmap."), 0u);

        // Frame 8: descending back to the exact 32,000 m handoff boundary re-declares and full-bakes cleanly.
        const Mathematics::WorldPosition boundaryViewWS{0.0, kPlanetRadius + 32000.0, 0.0};
        Mathematics::Vector3Int boundarySector{};
        Mathematics::Vector3 boundaryLocal{};
        boundaryViewWS.ToSector(boundarySector, boundaryLocal);
        const CBTTerrainECS::GITraceSceneRequest reqBoundary{boundarySector, boundaryViewWS};
        RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, 8u, reqBoundary, sawBake, sawMinMax,
                          scene);
        EXPECT_TRUE(sawBake);
        EXPECT_TRUE(sawMinMax);
        EXPECT_TRUE(scene.HasTerrainClipmap());
        EXPECT_EQ(scene.ClipmapGPUParams.LevelCount, CBTTerrain::kGITerrainClipmapLevels);

        // Frame 9 -> 10: immediate orbital handoff right after Frame 8's full bake must discard pending bake key,
        // so returning to the exact same boundary pose on Frame 10 runs a fresh full 9-level bake.
        RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, 9u, reqOrbit, sawBake, sawMinMax,
                          scene);
        EXPECT_FALSE(sawBake);
        EXPECT_FALSE(scene.HasTerrainClipmap());
        EXPECT_EQ(scene.ClipmapGPUParams.LevelCount, 0u);

        RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, 10u, reqBoundary, sawBake, sawMinMax,
                          scene);
        EXPECT_TRUE(sawBake);
        EXPECT_TRUE(sawMinMax);
        EXPECT_TRUE(scene.HasTerrainClipmap());
        EXPECT_EQ(TestAccess::GetLastClipmapBakeRectCount(gi), CBTTerrain::kGITerrainClipmapLevels);
        EXPECT_EQ(TestAccess::GetLastClipmapDirtyLevelMask(gi), (1u << CBTTerrain::kGITerrainClipmapLevels) - 1u);

        // Frame 11: tangent drift > 2048 m re-anchors the tangent frame (tilted Up) and runs a full 9-level re-bake.
        const Mathematics::WorldPosition driftedViewWS{3000.0, kPlanetRadius + 500.0, 0.0};
        Mathematics::Vector3Int driftedSector{};
        Mathematics::Vector3 driftedLocal{};
        driftedViewWS.ToSector(driftedSector, driftedLocal);
        const CBTTerrainECS::GITraceSceneRequest reqDrifted{driftedSector, driftedViewWS};
        RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, 11u, reqDrifted, sawBake, sawMinMax,
                          scene);
        EXPECT_TRUE(sawBake);
        EXPECT_TRUE(sawMinMax);
        EXPECT_TRUE(scene.HasTerrainClipmap());
        EXPECT_GT(scene.ClipmapGPUParams.TangentUp.x, 0.05f);
        EXPECT_EQ(TestAccess::GetLastClipmapBakeRectCount(gi), CBTTerrain::kGITerrainClipmapLevels);
        EXPECT_EQ(TestAccess::GetLastClipmapDirtyLevelMask(gi), (1u << CBTTerrain::kGITerrainClipmapLevels) - 1u);

        // Frame 12 -> 13: live domain switch spherical -> planar -> spherical transitions cleanly without errors.
        const TextureHandle planarHeights = env.TrackTexture(UploadFlatRidgeHeightTexture(*env.Device, 33u));
        ASSERT_TRUE(planarHeights.IsValid());
        info.HeightmapTexture = planarHeights;
        terrainFeature.SetActiveTerrains({info});
        cbtFeature.SetActive(true, classify, 8.0f, Components::kNoTerrainSeaLevel,
                             CBTTerrainECS::CBTRenderFeature::DomainConfig{}, 0u);
        const CBTTerrainECS::GITraceSceneRequest reqPlanar{{0, 0, 0}, Mathematics::WorldPosition{0.0, 15.0, 0.0}};
        RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, 12u, reqPlanar, sawBake, sawMinMax,
                          scene);
        EXPECT_TRUE(sawBake);
        EXPECT_TRUE(scene.HasTerrainClipmap());
        EXPECT_FALSE(TestAccess::ClipmapIsSpherical(gi));
        EXPECT_FLOAT_EQ(scene.ClipmapGPUParams.CurvatureParams.z, 0.0f);

        cbtFeature.SetActive(true, classify, 8.0f, Components::kNoTerrainSeaLevel, sphereDomain, 0u);
        RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, 13u, reqSurface, sawBake, sawMinMax,
                          scene);
        EXPECT_TRUE(sawBake);
        EXPECT_TRUE(scene.HasTerrainClipmap());
        EXPECT_TRUE(TestAccess::ClipmapIsSpherical(gi));
        EXPECT_NEAR(scene.ClipmapGPUParams.CurvatureParams.z, static_cast<float>(0.5 / kPlanetRadius), 1e-11f);
        EXPECT_EQ(TestAccess::GetLastClipmapBakeRectCount(gi), CBTTerrain::kGITerrainClipmapLevels);

        // Retiring the frame stream clears frame-scoped stamps cleanly.
        gi.OnFrameStreamRetiredRG(frame);
        EXPECT_FALSE(TestAccess::IsRequestedForFrame(gi, frame));
        EXPECT_FALSE(TestAccess::HasTerrainClipmap(gi, frame));
    }

    EXPECT_EQ(env.Device->GetValidationStats().ErrorCount, 0u);
}

TEST(GITraceSceneDeclareTests, HasTraceableTerrainOrWaterMatchesTerrainAndWaterSources)
{
    RenderServices rs;
    EXPECT_FALSE(CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(rs));

    // Active planar and spherical CBT terrains are traceable; inactive CBT is not.
    auto& cbt = rs.EnsureFeature<CBTTerrainECS::CBTRenderFeature>();
    CBTTerrain::CBTClassifyDesc cls{};
    cls.TargetDepth = 8u;
    CBTTerrainECS::CBTRenderFeature::DomainConfig planarDomain{};
    planarDomain.DomainMode = CBTTerrain::kDomainPlanar;
    cbt.SetActive(true, cls, 8.0f, Components::kNoTerrainSeaLevel, planarDomain, 0u);
    EXPECT_TRUE(CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(rs));

    CBTTerrainECS::CBTRenderFeature::DomainConfig sphericalDomain{};
    sphericalDomain.DomainMode = CBTTerrain::kDomainSpherical;
    cbt.SetActive(true, cls, 8.0f, Components::kNoTerrainSeaLevel, sphericalDomain, 0u);
    EXPECT_TRUE(CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(rs));

    cbt.SetActive(false, cls, 8.0f, Components::kNoTerrainSeaLevel, planarDomain, 0u);
    EXPECT_FALSE(CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(rs));

    // Ocean unbounded, drawn water-body box, drawn water-body polygon, and hidden/disabled cases.
    auto& ocean = rs.EnsureFeature<Ocean::OceanRenderFeature>();
    EXPECT_FALSE(CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(rs));

    ocean.SetHasOcean(true);
    EXPECT_TRUE(CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(rs));

    // Constrained surface with no drawn water bodies emits zero water planes.
    Ocean::OceanRenderFeature::WaterBodyBox hiddenBox{};
    hiddenBox.CenterXZ = Mathematics::Vector2(0.0f, 0.0f);
    hiddenBox.HalfExtentXZ = Mathematics::Vector2(10.0f, 10.0f);
    hiddenBox.Drawn = false;
    ocean.SetWaterBodies({hiddenBox}, /*constrainSurface=*/true);
    ocean.SetWaterBodyPolygons({});
    EXPECT_FALSE(CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(rs));

    // Drawn water-body box makes constrained ocean traceable.
    Ocean::OceanRenderFeature::WaterBodyBox drawnBox = hiddenBox;
    drawnBox.Drawn = true;
    ocean.SetWaterBodies({drawnBox}, /*constrainSurface=*/true);
    EXPECT_TRUE(CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(rs));

    // Drawn water-body polygon alone (no drawn boxes) makes constrained ocean traceable.
    ocean.SetWaterBodies({}, /*constrainSurface=*/true);
    EXPECT_FALSE(CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(rs));

    Ocean::OceanRenderFeature::WaterBodyPolygon drawnPoly{};
    drawnPoly.PointCount = 3u;
    drawnPoly.PointsXZ[0] = Mathematics::Vector2(0.0f, 0.0f);
    drawnPoly.PointsXZ[1] = Mathematics::Vector2(10.0f, 0.0f);
    drawnPoly.PointsXZ[2] = Mathematics::Vector2(0.0f, 10.0f);
    drawnPoly.Drawn = true;
    ocean.SetWaterBodyPolygons({drawnPoly});
    EXPECT_TRUE(CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(rs));

    // Hidden polygon or disabled ocean emits zero water planes (matches CopyWaterPlaneSnapshot).
    drawnPoly.Drawn = false;
    ocean.SetWaterBodyPolygons({drawnPoly});
    EXPECT_FALSE(CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(rs));

    drawnPoly.Drawn = true;
    ocean.SetWaterBodyPolygons({drawnPoly});
    ocean.SetHasOcean(false);
    EXPECT_FALSE(CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(rs));
}

TEST(GITraceSceneDeclareTests, SphericalPlanetBakesWhenUneditedPagesCommittedAndRefusesWhenPagesCarryEdits)
{
    TraceSceneTestEnv env;
    if (!env.InitDevice())
        GTEST_SKIP() << "no native headless GPU device available";
    if (env.Device->GetAPI() == GraphicsAPI::Vulkan && !env.Device->GetValidationStats().Enabled)
        GTEST_SKIP() << "Vulkan validation layer unavailable";

    env.InitTerrainService();
    ASSERT_TRUE(env.InitRenderServices());

    RenderPipelineNodeRegistry registry;
    Nodes::RegisterEngineNodeTypes(registry);
    TerrainECS::RegisterTerrainPipelineNodes(registry);
    CBTTerrainECS::RegisterCBTPipelineNodes(registry);

    auto& terrainFeature = env.Services->EnsureFeature<TerrainECS::TerrainRenderFeature>();
    ASSERT_TRUE(terrainFeature.Initialize(env.Device.get()));
    auto& cbtFeature = env.Services->EnsureFeature<CBTTerrainECS::CBTRenderFeature>();
    if (!cbtFeature.EnsureInitialized(*env.Device, *env.Services))
        GTEST_SKIP() << "CBT kernels unavailable in staged test directory";

    TerrainECS::PlanetPagedRequest planetReq = TerrainECS::Test::FlatPlanetRequest(/*gpuPages=*/true);
    TerrainECS::TerrainInstanceInfo info{};
    info.Corner = TerrainECS::TerrainCorner(Mathematics::WorldPosition(0.0, 0.0, 0.0), 64.0f, 64.0f);
    info.SizeX = 64.0f;
    info.SizeZ = 64.0f;
    info.AuthoredSizeX = 64.0f;
    info.AuthoredSizeZ = 64.0f;
    info.HeightScale = 1.0f;
    info.RenderLayers = RenderLayerMask::All();
    info.Handle = {planetReq.RenderTerrain, 1u};
    terrainFeature.SetActiveTerrains({info});

    CBTTerrainECS::CBTRenderFeature::DomainConfig sphereDomain{};
    sphereDomain.DomainMode = CBTTerrain::kDomainSpherical;
    sphereDomain.PlanetRadius = static_cast<float>(planetReq.Shape.ReferenceRadius);
    sphereDomain.ReliefAmplitude = 0.0f;
    sphereDomain.ReliefFrequency = 1.0f;
    sphereDomain.ReliefOctaves = 1u;
    sphereDomain.PlanetCenter = Mathematics::WorldPosition(0.0, 0.0, 0.0);
    sphereDomain.PlanetEntity = planetReq.Planet;

    CBTTerrain::CBTClassifyDesc classify{};
    classify.TargetDepth = 8u;
    cbtFeature.SetActive(true, classify, 8.0f, Components::kNoTerrainSeaLevel, sphereDomain, 0u);

    const Mathematics::WorldPosition viewWS{0.0, planetReq.Shape.ReferenceRadius + 100.0, 0.0};
    const CameraId camId = env.Services->Views().AllocateCamera("GIPagedPlanetCam");
    env.Services->Views().SetCameraData(
        camId, MakeCameraAt({0.0f, static_cast<float>(planetReq.Shape.ReferenceRadius + 100.0), 0.0f}),
        CameraRanges{0.5f, 20000.0f});
    const ViewId viewId = env.Services->Views().AllocateView("GIPagedPlanetView", camId, ViewPurpose::Game);
    env.Services->Views().SetViewTargets(viewId, 64u, 64u, 1u, ViewClearConfig{});

    RenderPipelineInstance instance(*env.Services, registry);
    instance.SetBlueprint(MakeTerrainPipelineBlueprint());
    auto& gi = env.Services->EnsureFeature<CBTTerrainECS::GITraceSceneFeature>();

    // Populate a committed unedited desktop planet height page table in TerrainPageFeature.
    TerrainECS::TerrainPages pages(
        nullptr, TerrainECS::HeightPageProfile{64u, TerrainECS::kDesktopHeightPages.DenseTableWords},
        TerrainECS::DesktopSurfacePageProfile());
    const Mathematics::Vector3 planetCamera{0.0f, static_cast<float>(planetReq.Shape.ReferenceRadius + 100.0), 0.0f};
    const TerrainECS::PageLevelView pageView =
        TerrainECS::MakePageLevelView(TerrainECS::kPageLevelReferenceRows, 1.0f, 11.0f);
    pages.Update(1u, 1.0f / 60.0f, false, 2u);
    uint64_t pageStep = 2u;
    for (; pageStep < 30u && (pages.Uploads().empty() || pages.PackedTable(planetReq.RenderTerrain) == nullptr);
         ++pageStep)
    {
        pages.RequestPlanet(planetReq, std::span<const Mathematics::Vector3>(&planetCamera, 1u), pageView);
        pages.Update(pageStep, 1.0f / 60.0f, false, 2u);
    }
    ASSERT_FALSE(pages.Uploads().empty());
    ASSERT_NE(pages.PackedTable(planetReq.RenderTerrain), nullptr);

    auto& pageFeature = env.Services->EnsureFeature<TerrainECS::TerrainPageFeature>();
    pageFeature.Publish(pages);

    Mathematics::Vector3Int sector{};
    Mathematics::Vector3 local{};
    viewWS.ToSector(sector, local);
    const CBTTerrainECS::GITraceSceneRequest req{sector, viewWS};

    const uint32_t faceSamples = planetReq.Shape.FaceSamples;
    const std::vector<PageStreaming::PageStoreLevel> levels =
        PageStreaming::BuildPageStoreLevels(faceSamples, faceSamples);

    {
        Pools pools(env.Device.get());
        RGFrame frame(env.Device.get(), &pools.Persistent, &pools.Transient, &pools.Upload);

        // Frames 0-1: unedited desktop spherical planet with committed GPU pages MUST NOT be refused.
        // Frame 0 uploads and clears the page cache; Frame 1 draws directly from the committed GPU pages.
        std::vector<std::string> uneditedWarnings;
        {
            TestLog::ScopedEngineLogCapture logCapture(&uneditedWarnings, Logger::LogLevel::Warning);
            bool sawBake0 = false;
            bool sawMinMax0 = false;
            CBTTerrainECS::GITraceSceneFrame scene0{};
            RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, 0u, req, sawBake0, sawMinMax0,
                              scene0);
            EXPECT_TRUE(CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(*env.Services));
            EXPECT_TRUE(sawBake0) << "unedited desktop paged spherical planet must bake GI.TerrainClipmap.*";
            EXPECT_TRUE(sawMinMax0);
            EXPECT_TRUE(scene0.HasTerrainClipmap());
            EXPECT_EQ(scene0.ClipmapGPUParams.LevelCount, CBTTerrain::kGITerrainClipmapLevels);

            bool sawBake1 = false;
            bool sawMinMax1 = false;
            CBTTerrainECS::GITraceSceneFrame scene1{};
            RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, 1u, req, sawBake1, sawMinMax1,
                              scene1);
            EXPECT_TRUE(cbtFeature.GetDrawPageCache().IsValid())
                << "desktop spherical planet must be actively reading committed GPU height pages on Frame 1";
            EXPECT_FALSE(cbtFeature.DrawnSphericalPlanetReadsEditedPages(*env.Services))
                << "unedited desktop spherical planet must not report edited height pages";
            EXPECT_TRUE(CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(*env.Services));
            EXPECT_FALSE(sawBake1);
            EXPECT_TRUE(scene1.HasTerrainClipmap())
                << "unedited desktop spherical planet reading GPU height pages must keep its GI clipmap";
            EXPECT_EQ(scene1.ClipmapGPUParams.LevelCount, CBTTerrain::kGITerrainClipmapLevels);
            Logger::Log::Flush();
        }
        EXPECT_EQ(TestLog::CountLinesContaining(uneditedWarnings, "reference rays see no ground on this planet"), 0u)
            << "unedited desktop spherical planet must emit 0 refusal warnings";

        // Add a sculpted height overlay to the planet's height pages -> refused with a single warning and 0 warm allocs.
        const PageStreaming::PageSampleRect bump{64u, 64u, 64u, 64u};
        const float32 bumpHeight = 5.0f;
        auto overlayLayer = std::make_shared<PageStreaming::HeightPageLayer>(PageStreaming::kPageStoreMaxFaces, levels);
        overlayLayer->WriteLevel0(/*face=*/2u, bump, std::span<const float32>(&bumpHeight, 1u));
        planetReq.Overlay = overlayLayer;
        planetReq.OverlayVersion = 1u;
        planetReq.OverlayChanged[2u] = bump;
        planetReq.OverlayChangedSince = 0u;
        pages.RequestPlanet(planetReq, std::span<const Mathematics::Vector3>(&planetCamera, 1u), pageView);
        pages.Update(pageStep++, 1.0f / 60.0f, false, 2u);
        pageFeature.Publish(pages);

        std::vector<std::string> overlayWarnings;
        {
            TestLog::ScopedEngineLogCapture logCapture(&overlayWarnings, Logger::LogLevel::Warning);
            for (uint32_t f = 2u; f <= 4u; ++f)
            {
                if (f >= 3u)
                {
                    // Before BuildFrameParams runs on Frame 3+, CBTRenderFeature must already report edited pages.
                    EXPECT_TRUE(cbtFeature.DrawnSphericalPlanetReadsEditedPages(*env.Services))
                        << "DrawnSphericalPlanetReadsEditedPages must hold even before BuildFrameParams on Frame "
                        << f;
                }
                bool sawBake = false;
                bool sawMinMax = false;
                CBTTerrainECS::GITraceSceneFrame scene{};
                uint64_t declareAllocs = ~0ull;
                RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, f, req, sawBake, sawMinMax,
                                  scene, f == 4u ? &declareAllocs : nullptr);
                EXPECT_TRUE(cbtFeature.GetDrawPageCache().IsValid());
                EXPECT_TRUE(cbtFeature.DrawnSphericalPlanetReadsEditedPages(*env.Services));
                EXPECT_TRUE(CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(*env.Services))
                    << "edited spherical planet must still pass HasTraceableTerrainOrWater so TryDeclare warns";
                EXPECT_FALSE(sawBake);
                EXPECT_FALSE(sawMinMax);
                EXPECT_FALSE(scene.HasTerrainClipmap());
                EXPECT_EQ(scene.ClipmapGPUParams.LevelCount, 0u);
                EXPECT_EQ(CountPassesWithPrefix(frame, "GI.TerrainClipmap."), 0u);
                if (f == 4u)
                {
                    EXPECT_EQ(declareAllocs, 0u) << "warm refused spherical frame must allocate 0 bytes on heap";
                    ::testing::Test::RecordProperty("WarmRefusedSphericalDeclareAllocs",
                                                    std::to_string(declareAllocs));
                }
            }
            Logger::Log::Flush();
        }
        EXPECT_EQ(TestLog::CountLinesContaining(
                      overlayWarnings, "reference rays see no ground on this planet; water still traces"),
                  1u)
            << "edited-overlay spherical planet refusal must log once across multiple frames";

        // Clearing the sculpt overlay resumes spherical clipmap baking cleanly.
        planetReq.Overlay.reset();
        planetReq.OverlayVersion = 2u;
        planetReq.OverlayChanged[2u] = bump;
        planetReq.OverlayChangedSince = 1u;
        pages.RequestPlanet(planetReq, std::span<const Mathematics::Vector3>(&planetCamera, 1u), pageView);
        pages.Update(pageStep++, 1.0f / 60.0f, false, 2u);
        pageFeature.Publish(pages);
        {
            bool sawBake = false;
            bool sawMinMax = false;
            CBTTerrainECS::GITraceSceneFrame sceneResumed{};
            RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, 5u, req, sawBake, sawMinMax,
                              sceneResumed);
            EXPECT_TRUE(sawBake);
            EXPECT_TRUE(sceneResumed.HasTerrainClipmap());
            EXPECT_EQ(sceneResumed.ClipmapGPUParams.LevelCount, CBTTerrain::kGITerrainClipmapLevels);
        }

        // Applying a modifier layer (without a sculpt overlay) ALSO refuses with a single warning.
        auto modifierLayer =
            std::make_shared<PageStreaming::HeightPageLayer>(PageStreaming::kPageStoreMaxFaces, levels);
        modifierLayer->WriteLevel0(/*face=*/2u, bump, std::span<const float32>(&bumpHeight, 1u));
        planetReq.Modifiers = modifierLayer;
        planetReq.OverlayVersion = 3u;
        planetReq.OverlayChanged[2u] = bump;
        planetReq.OverlayChangedSince = 2u;
        pages.RequestPlanet(planetReq, std::span<const Mathematics::Vector3>(&planetCamera, 1u), pageView);
        pages.Update(pageStep++, 1.0f / 60.0f, false, 2u);
        pageFeature.Publish(pages);

        std::vector<std::string> modifierWarnings;
        {
            TestLog::ScopedEngineLogCapture logCapture(&modifierWarnings, Logger::LogLevel::Warning);
            for (uint32_t f = 6u; f <= 7u; ++f)
            {
                bool sawBake = false;
                bool sawMinMax = false;
                CBTTerrainECS::GITraceSceneFrame scene{};
                RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, f, req, sawBake, sawMinMax,
                                  scene);
                EXPECT_FALSE(sawBake);
                EXPECT_FALSE(scene.HasTerrainClipmap());
                EXPECT_EQ(CountPassesWithPrefix(frame, "GI.TerrainClipmap."), 0u);
            }
            Logger::Log::Flush();
        }
        EXPECT_EQ(TestLog::CountLinesContaining(
                      modifierWarnings, "reference rays see no ground on this planet; water still traces"),
                  1u)
            << "modifier-edited spherical planet refusal must log once across multiple frames";

        // With Ocean water active alongside the edited planet, water remains traceable while the clipmap stays skipped.
        auto& ocean = env.Services->EnsureFeature<Ocean::OceanRenderFeature>();
        ocean.SetHasOcean(true);
        EXPECT_TRUE(CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(*env.Services));
        bool sawBake = false;
        bool sawMinMax = false;
        CBTTerrainECS::GITraceSceneFrame sceneWithWater{};
        RunRequestedFrame(*env.Device, *env.Services, instance, gi, frame, viewId, 8u, req, sawBake, sawMinMax,
                          sceneWithWater);
        EXPECT_FALSE(sawBake);
        EXPECT_FALSE(sceneWithWater.HasTerrainClipmap());
        EXPECT_TRUE(sceneWithWater.HasWaterPlanes());
    }

    EXPECT_EQ(env.Device->GetValidationStats().ErrorCount, 0u);
}

TEST(GITraceSceneDeclareTests, UneditedGeneratedPlanetHeightPageMatchesClosedFormReliefAtFinestClipmapTexel)
{
    // Generates a real unedited level-0 spherical planet height page via PageStreaming::GeneratedHeightPageProvider
    // (wired identically to RequestPlanetHeightPages in TerrainHeightPageDriver.cpp) and verifies its elevation
    // matches the closed-form planet relief formula baked by gi_terrain_clipmap_bake.comp at finest L0 clipmap texels.
    constexpr double kRadius = 2000.0;
    constexpr float kReliefAmp = 40.0f;
    constexpr float kReliefFreq = 6.0f;
    constexpr uint32_t kReliefOctaves = 4u;
    constexpr float kFinestTexel = CBTTerrain::kGITerrainClipmapBaseTexelSize; // 1.0 m

    const uint32_t faceSamples = TerrainECS::PlanetFaceSamples(kRadius, kFinestTexel);
    ASSERT_GT(faceSamples, PageStreaming::kPageOwnedSamples);

    PageStreaming::GeneratedPlanetLattice lattice{};
    lattice.ReferenceRadius = kRadius;
    lattice.FaceSamples = faceSamples;
    lattice.HeightRow = [](std::span<const Mathematics::Vector3> directions, float32 minResolvedArc,
                           std::span<float32> outHeights)
    {
        CBTTerrain::PlanetReliefRow(directions, kReliefAmp, kReliefFreq, kReliefOctaves, minResolvedArc, outHeights);
    };
    lattice.HeightRange = [](const Mathematics::Vector3& direction, float32 chord, float32 minResolvedArc)
    {
        const CBTTerrain::PlanetReliefRange range = CBTTerrain::PlanetReliefRangeNear(
            direction.x, direction.y, direction.z, chord, kReliefAmp, kReliefFreq, kReliefOctaves, minResolvedArc);
        return PageStreaming::PageHeightRange{range.Min, range.Max};
    };

    const PageStreaming::GeneratedHeightPageProvider provider(std::move(lattice));
    ASSERT_FALSE(provider.Levels().empty());
    ASSERT_EQ(provider.FaceCount(), PageStreaming::kPageStoreMaxFaces);

    // Choose the center level-0 page on the +Y cube face (face 2), right under the north pole tangent frame.
    const PageStreaming::PageStoreLevel& level0 = provider.Levels().front();
    const uint32_t pageX = level0.PagesX / 2u;
    const uint32_t pageZ = level0.PagesZ / 2u;
    const PageStreaming::PageAddress pageAddr{2u, 0u, pageX, pageZ};

    std::vector<float32> pageSamples(PageStreaming::kPageSampleCount, 0.0f);
    std::vector<Mathematics::Vector3> pageDirections(PageStreaming::kPageSampleCount);
    ASSERT_TRUE(
        provider.FillPlanetWindow(pageAddr, PageStreaming::kPageApronSamples, pageSamples, pageDirections));

    std::vector<float32> fillPageSamples(PageStreaming::kPageSampleCount, 0.0f);
    ASSERT_TRUE(provider.FillPage(pageAddr, fillPageSamples));
    EXPECT_EQ(pageSamples, fillPageSamples) << "FillPage must match FillPlanetWindow with kPageApronSamples";

    // 1. Every owned row sample of the generated unedited level-0 planet page matches closed-form PlanetRelief exactly.
    constexpr uint32_t kStride = PageStreaming::kPageStrideSamples;
    constexpr uint32_t kApron = PageStreaming::kPageApronSamples;
    const uint32_t midRow = kApron + PageStreaming::kPageOwnedSamples / 2u;
    for (uint32_t col = kApron; col < kApron + PageStreaming::kPageOwnedSamples; ++col)
    {
        const size_t idx = static_cast<size_t>(midRow) * kStride + col;
        const Mathematics::Vector3& dir = pageDirections[idx];
        const float expectedRelief =
            CBTTerrain::PlanetRelief(dir.x, dir.y, dir.z, kReliefAmp, kReliefFreq, kReliefOctaves);
        EXPECT_FLOAT_EQ(pageSamples[idx], expectedRelief)
            << "unedited planet page row sample diverged from closed-form PlanetRelief at col=" << col;
    }

    // 2. Compare bilinear samples from this real unedited level-0 planet page against the closed-form
    //    gi_terrain_clipmap_bake.comp vertical-column elevation across finest L0 clipmap texels (1 m spacing).
    const size_t centerSampleIdx =
        static_cast<size_t>(kApron + PageStreaming::kPageOwnedSamples / 2u) * kStride +
        (kApron + PageStreaming::kPageOwnedSamples / 2u);
    const Mathematics::Vector3& centerDir = pageDirections[centerSampleIdx];
    const Mathematics::WorldPosition planetCenter{0.0, 0.0, 0.0};
    const Mathematics::WorldPosition viewWS{
        static_cast<double>(centerDir.x) * (kRadius + 100.0),
        static_cast<double>(centerDir.y) * (kRadius + 100.0),
        static_cast<double>(centerDir.z) * (kRadius + 100.0),
    };
    CBTTerrain::GITerrainClipmapTangentFrame tanFrame{};
    ASSERT_TRUE(CBTTerrain::BuildGITerrainClipmapTangentFrame(planetCenter, kRadius, viewWS, tanFrame));

    const float radiusF = static_cast<float>(kRadius);
    const float invR = 1.0f / radiusF;
    const double kappa = 0.5 / kRadius;
    const Mathematics::Vector3 tanRight(static_cast<float>(tanFrame.Right.X), static_cast<float>(tanFrame.Right.Y),
                                        static_cast<float>(tanFrame.Right.Z));
    const Mathematics::Vector3 tanUp(static_cast<float>(tanFrame.Up.X), static_cast<float>(tanFrame.Up.Y),
                                     static_cast<float>(tanFrame.Up.Z));
    const Mathematics::Vector3 tanForward(static_cast<float>(tanFrame.Forward.X),
                                          static_cast<float>(tanFrame.Forward.Y),
                                          static_cast<float>(tanFrame.Forward.Z));

    const double pageOriginX = static_cast<double>(pageX * PageStreaming::kPageOwnedSamples);
    const double pageOriginZ = static_cast<double>(pageZ * PageStreaming::kPageOwnedSamples);
    double maxDiffMeters = 0.0;
    uint32_t texelsChecked = 0u;
    for (int32_t tz = -16; tz <= 16; tz += 4)
    {
        for (int32_t tx = -16; tx <= 16; tx += 4)
        {
            const float localX = static_cast<float>(tx) * kFinestTexel;
            const float localZ = static_cast<float>(tz) * kFinestTexel;
            const float r2 = localX * localX + localZ * localZ;
            const float rr = r2 * invR * invR;
            const float upComp = std::sqrt(std::max(1.0f - rr, 0.0f));
            const Mathematics::Vector3 horizNorm = tanRight * (localX * invR) + tanForward * (localZ * invR);
            Mathematics::Vector3 dir = (horizNorm + tanUp * upComp).Normalize();
            float reliefH = CBTTerrain::PlanetRelief(dir.x, dir.y, dir.z, kReliefAmp, kReliefFreq, kReliefOctaves);
            float hOverR = reliefH * invR;
            float uHSq = upComp * upComp + hOverR * (2.0f + hOverR);
            if (uHSq > 0.0f)
            {
                dir = (horizNorm + tanUp * std::sqrt(uHSq)).Normalize();
                reliefH = CBTTerrain::PlanetRelief(dir.x, dir.y, dir.z, kReliefAmp, kReliefFreq, kReliefOctaves);
                hOverR = reliefH * invR;
                uHSq = upComp * upComp + hOverR * (2.0f + hOverR);
            }
            ASSERT_GE(uHSq, 0.0f);
            const float uH = std::sqrt(uHSq);
            const float denomRelief = uH + upComp;
            const float reliefDelta = denomRelief > 0.0f ? (reliefH * (2.0f + hOverR) / denomRelief) : 0.0f;
            const float onePlusU = 1.0f + upComp;
            const float sphereResidual = (0.5f * radiusF * rr * rr) / (onePlusU * onePlusU);
            const float bakedHeight = reliefDelta - sphereResidual;
            const double yTan = static_cast<double>(bakedHeight) - kappa * static_cast<double>(r2);
            const double bakedElevation =
                std::sqrt(static_cast<double>(r2) + (kRadius + yTan) * (kRadius + yTan)) - kRadius;

            const PageStreaming::PageFacePoint fp = PageStreaming::EqualAngleFacePointOf(
                Mathematics::Vector3F64(dir.x, dir.y, dir.z), faceSamples);
            ASSERT_EQ(fp.Face, pageAddr.Face);
            const double sx = fp.X - pageOriginX + static_cast<double>(kApron);
            const double sz = fp.Z - pageOriginZ + static_cast<double>(kApron);
            ASSERT_GE(sx, 0.0);
            ASSERT_LT(sx, static_cast<double>(kStride - 1u));
            ASSERT_GE(sz, 0.0);
            ASSERT_LT(sz, static_cast<double>(kStride - 1u));
            const uint32_t x0 = static_cast<uint32_t>(sx);
            const uint32_t z0 = static_cast<uint32_t>(sz);
            const double fx = sx - static_cast<double>(x0);
            const double fz = sz - static_cast<double>(z0);
            const double h00 = static_cast<double>(pageSamples[static_cast<size_t>(z0) * kStride + x0]);
            const double h10 = static_cast<double>(pageSamples[static_cast<size_t>(z0) * kStride + (x0 + 1u)]);
            const double h01 = static_cast<double>(pageSamples[static_cast<size_t>(z0 + 1u) * kStride + x0]);
            const double h11 = static_cast<double>(pageSamples[static_cast<size_t>(z0 + 1u) * kStride + (x0 + 1u)]);
            const double pageElevation =
                (h00 + (h10 - h00) * fx) * (1.0 - fz) + (h01 + (h11 - h01) * fx) * fz;

            const double diff = std::abs(pageElevation - bakedElevation);
            maxDiffMeters = std::max(maxDiffMeters, diff);
            EXPECT_NEAR(pageElevation, bakedElevation, 0.02)
                << "unedited planet page elevation diverged from closed-form clipmap bake at L0 texel (" << tx << ", "
                << tz << ")";
            ++texelsChecked;
        }
    }
    EXPECT_EQ(texelsChecked, 81u);
    ::testing::Test::RecordProperty("UneditedPlanetPageVsClosedFormMaxDiffMeters", std::to_string(maxDiffMeters));
}
