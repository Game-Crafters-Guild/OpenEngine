#include <gtest/gtest.h>

#include "CBTTerrain/CBTLayout.h"
#include "CBTTerrain/TerrainHorizonGrid.h"
#include "CBTTerrainECS/CBTRenderFeature.h"
#include "CBTTerrainECS/Systems/RegisterCBTSystems.h"
#include "CBTTerrainECS/Terrain/TerrainSkyVisibilityBake.h"
#include "Components/Terrain/Terrain.h"
#include "Engine/Rendering/Pipeline/Nodes/EngineNodeTypes.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Memory/AllocationCountScope.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Terrain/TerrainMaterialRecord.h"
#include "Terrain/TerrainTypes.h"
#include "TerrainECS/Systems/RegisterTerrainSystems.h"
#include "TerrainECS/TerrainRenderFeature.h"
#include "TerrainECS/TerrainService.h"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::CBTTerrainECS
{
struct TerrainSkyVisibilityBakeTestAccess
{
    static const TerrainSkyVisibilityBake& BakeOf(const CBTRenderFeature& feature)
    {
        return feature.m_TerrainSkyVisibilityBake;
    }

    static uint32_t LastDispatchedTaskCount(const TerrainSkyVisibilityBake& bake, uint64_t worldId)
    {
        const auto it = bake.m_Worlds.find(worldId);
        if (it == bake.m_Worlds.end() || !it->second->Frame.Present || !it->second->Pending)
            return 0u;
        return it->second->Pending->Plan.TaskCount;
    }

    static uint32_t LastDispatchedClearMask(const TerrainSkyVisibilityBake& bake, uint64_t worldId)
    {
        const auto it = bake.m_Worlds.find(worldId);
        if (it == bake.m_Worlds.end() || !it->second->Frame.Present || !it->second->Pending)
            return 0u;
        return it->second->Pending->Plan.ClearLevelMask;
    }

    static uint32_t LastDispatchedDirIndex(const TerrainSkyVisibilityBake& bake, uint64_t worldId, uint32_t level)
    {
        const auto it = bake.m_Worlds.find(worldId);
        if (it == bake.m_Worlds.end() || !it->second->Frame.Present || !it->second->Pending ||
            level >= CBTTerrain::kTerrainHorizonLevels)
            return ~0u;
        const CBTTerrain::TerrainHorizonUpdatePlan& plan = it->second->Pending->Plan;
        for (uint32_t i = 0u; i < plan.TaskCount; ++i)
            if (plan.Tasks[i].Level == level)
                return plan.Tasks[i].DirIndex;
        return ~0u;
    }

    static bool HasWorld(const TerrainSkyVisibilityBake& bake, uint64_t worldId)
    {
        return bake.m_Worlds.find(worldId) != bake.m_Worlds.end();
    }
};
} // namespace GameEngine::CBTTerrainECS

namespace
{
using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Rendering::RenderGraph;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Engine::Renderer::Pipeline;
using GameEngine::CBTTerrainECS::TerrainSkyVisibilityBakeTestAccess;

std::unique_ptr<IDevice> CreateNativeHeadlessDevice()
{
#if defined(_WIN32)
    _putenv_s("GE_HEADLESS_TEST", "1");
#else
    setenv("GE_HEADLESS_TEST", "1", 1);
#endif
    DeviceDesc dd{};
    dd.preferredAPI = GraphicsAPI::Auto;
    dd.enableDynamicRendering = true;
    auto dev = DeviceFactory::CreateDevice(dd);
    if (!dev || !dev->Initialize(dd))
        return nullptr;
    return dev;
}

struct Pools
{
    RGResourcePool Persistent;
    RGTransientPool Transient;
    RGUploadRing Upload;

    explicit Pools(IDevice* dev) : Persistent(dev), Transient(dev), Upload(dev, 2u, 2u * 1024u * 1024u) {}
};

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
    d.debugName = "SkyVisDeclareTest.Color";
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
    d.debugName = "SkyVisDeclareTest.Depth";
    return d;
}

CameraData MakeCameraAt(const Mathematics::WorldPosition& eye)
{
    CameraData cd{};
    const Mathematics::Vector3 eyeF(static_cast<float>(eye.X), static_cast<float>(eye.Y), static_cast<float>(eye.Z));
    const Mathematics::Matrix4x4 view =
        Mathematics::MakeLookAtLH(eyeF, eyeF + Mathematics::Vector3(0.0f, -0.25f, 1.0f), Mathematics::Vector3(0, 1, 0));
    const Mathematics::Matrix4x4 proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0f, 1.0f, 0.5f, 2000.0f);
    cd.view = view;
    cd.proj = proj;
    cd.viewProj = proj * view;
    SetCameraEye(cd, eye);
    return cd;
}

TextureHandle UploadHeightTexture(IDevice& device, uint32_t side, bool steepRidge, const char* debugName)
{
    std::vector<float> heights(static_cast<size_t>(side) * side, 0.0f);
    if (steepRidge)
    {
        for (uint32_t z = 0u; z < side; ++z)
        {
            for (uint32_t x = 0u; x < side; ++x)
            {
                const float dx = static_cast<float>(x) - static_cast<float>(side) * 0.5f;
                const float dz = static_cast<float>(z) - static_cast<float>(side) * 0.5f;
                const float r = std::sqrt(dx * dx + dz * dz);
                heights[static_cast<size_t>(z) * side + x] =
                    0.85f * std::exp(-0.5f * (r - 18.0f) * (r - 18.0f) / 36.0f);
            }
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
    td.debugName = debugName;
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
    cl->CopyBufferToTextureSubresource(staging, tex, 0u, 0u, side, side, 0u,
                                       static_cast<size_t>(side) * sizeof(float), 1u, 0u, 0u, 0u,
                                       ResourceState::Undefined);
    cl->Barrier(ResourceBarrier::CreateTextureBarrier(tex, ResourceState::CopyDest, ResourceState::ShaderResource));
    cl->End();
    std::vector<CommandList*> lists{cl.get()};
    device.ExecuteCommandLists(lists);
    device.WaitForIdle();
    device.DestroyBuffer(staging);
    return tex;
}

std::vector<uint32_t> ReadBackAllHorizonLayers(IDevice& device, TextureHandle horizonTex)
{
    constexpr uint32_t kRes = CBTTerrain::kTerrainHorizonResolution;
    constexpr uint32_t kLayers = CBTTerrain::kTerrainHorizonArrayLayers;
    constexpr size_t kLayerBytes = static_cast<size_t>(kRes) * kRes * sizeof(uint32_t);
    const size_t totalBytes = kLayerBytes * kLayers;

    BufferDesc rbDesc{};
    rbDesc.size = totalBytes;
    rbDesc.usage = static_cast<uint32_t>(BufferUsage::TransferDst);
    rbDesc.memoryUsage = BufferMemoryUsage::Readback;
    const BufferHandle rbBuf = device.CreateBuffer(rbDesc);
    if (!rbBuf.IsValid())
        return {};

    auto cl = device.CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    cl->Barrier(ResourceBarrier::CreateTextureBarrier(horizonTex, ResourceState::ShaderResource,
                                                      ResourceState::CopySource, 0u, 1u, 0u, kLayers));
    for (uint32_t layer = 0u; layer < kLayers; ++layer)
    {
        cl->CopyTextureSubresourceToBuffer(horizonTex, 0u, layer, rbBuf, kRes, kRes, 0u, 0u, layer * kLayerBytes,
                                           kRes * sizeof(uint32_t));
    }
    cl->Barrier(ResourceBarrier::CreateTextureBarrier(horizonTex, ResourceState::CopySource,
                                                      ResourceState::ShaderResource, 0u, 1u, 0u, kLayers));
    cl->End();
    std::vector<CommandList*> lists{cl.get()};
    device.ExecuteCommandLists(lists);
    device.WaitForIdle();

    std::vector<uint32_t> out(totalBytes / sizeof(uint32_t), 0u);
    if (const void* mapped = device.MapBuffer(rbBuf))
    {
        std::memcpy(out.data(), mapped, totalBytes);
        device.UnmapBuffer(rbBuf);
    }
    device.DestroyBuffer(rbBuf);
    return out;
}

bool HasPassNamed(const RGFrame& frame, std::string_view name)
{
    const RGGraph& g = frame.Graph();
    for (RGPassId i = 0u; i < g.PassCount(); ++i)
        if (g.PassName(i) == name)
            return true;
    return false;
}

uint32_t CountPassesWithPrefix(const RGFrame& frame, std::string_view prefix)
{
    uint32_t count = 0u;
    const RGGraph& g = frame.Graph();
    for (RGPassId i = 0u; i < g.PassCount(); ++i)
        if (std::string_view(g.PassName(i)).starts_with(prefix))
            ++count;
    return count;
}

uint32_t CountResourcesWithPrefix(const RGFrame& frame, std::string_view prefix)
{
    uint32_t count = 0u;
    const RGGraph& g = frame.Graph();
    for (RGResourceId r = 0u; r < g.ResourceCount(); ++r)
        if (std::string_view(g.ResourceName(r)).starts_with(prefix))
            ++count;
    return count;
}

uint32_t CountPoolEntriesWithPrefix(const RGResourcePool& pool, std::string_view prefix)
{
    uint32_t count = 0u;
    pool.ForEachEntry(
        [&count, prefix](const RGResourcePool::EntryInfo& entry)
        {
            if (entry.Name && std::string_view(entry.Name).starts_with(prefix))
                ++count;
        });
    return count;
}

void VerifyHorizonPhysicalTexture(IDevice& device, const RGFrame& frame, const RGResourcePool& pool, uint64_t worldId,
                                  const CBTTerrainECS::TerrainSkyVisibilityFrame& res)
{
    ASSERT_TRUE(res.IsValid());

    uint32_t width = 0u;
    uint32_t height = 0u;
    device.GetTextureSize(res.HorizonTexture, width, height);
    EXPECT_EQ(width, CBTTerrain::kTerrainHorizonResolution);
    EXPECT_EQ(height, CBTTerrain::kTerrainHorizonResolution);
    EXPECT_EQ(device.GetTextureArrayLayers(res.HorizonTexture), CBTTerrain::kTerrainHorizonArrayLayers);
    EXPECT_EQ(device.GetTextureFormat(res.HorizonTexture), TextureFormat::R32_UINT);
    EXPECT_EQ(device.GetTextureSampleCount(res.HorizonTexture), 1u);

    DebugResourceInfo debugInfo{};
    if (device.DebugDescribeTexture(res.HorizonTexture, debugInfo))
    {
        EXPECT_EQ(debugInfo.Width, CBTTerrain::kTerrainHorizonResolution);
        EXPECT_EQ(debugInfo.Height, CBTTerrain::kTerrainHorizonResolution);
        EXPECT_EQ(debugInfo.ArrayLayers, CBTTerrain::kTerrainHorizonArrayLayers);
        EXPECT_EQ(debugInfo.MipLevels, 1u);
        EXPECT_EQ(debugInfo.Format, TextureFormat::R32_UINT);
        EXPECT_GE(debugInfo.Bytes, CBTTerrain::kTerrainHorizonExactBytes);
    }

    const RGResourceDesc& rgDesc = frame.Graph().ResourceDesc(res.HorizonMap.Id);
    EXPECT_EQ(rgDesc.Width, CBTTerrain::kTerrainHorizonResolution);
    EXPECT_EQ(rgDesc.Height, CBTTerrain::kTerrainHorizonResolution);
    EXPECT_EQ(rgDesc.ArrayLayers, CBTTerrain::kTerrainHorizonArrayLayers);
    EXPECT_EQ(rgDesc.MipLevels, 1u);
    EXPECT_EQ(rgDesc.Format, static_cast<uint32_t>(TextureFormat::R32_UINT));

    const std::string expectedName = "TerrainSkyVisibility.HorizonMap." + std::to_string(worldId);
    bool foundPoolEntry = false;
    uint64_t poolBytes = 0u;
    pool.ForEachEntry(
        [&](const RGResourcePool::EntryInfo& entry)
        {
            if (entry.IsTexture && entry.Name && expectedName == entry.Name)
            {
                foundPoolEntry = true;
                poolBytes = entry.Bytes;
            }
        });
    EXPECT_TRUE(foundPoolEntry) << "persistent pool entry missing for " << expectedName;
    EXPECT_EQ(poolBytes, CBTTerrain::kTerrainHorizonExactBytes);
}

void BindPlanarTerrain(TerrainECS::TerrainRenderFeature& terrainFeature, TextureHandle heightTex, float heightScale)
{
    TerrainECS::TerrainInstanceInfo info{};
    info.Corner = TerrainECS::TerrainCorner(Mathematics::WorldPosition(0.0, 0.0, 0.0), 512.0f, 512.0f);
    info.WorldOriginY = 12.0f;
    info.SizeX = 512.0f;
    info.SizeZ = 512.0f;
    info.AuthoredSizeX = 512.0f;
    info.AuthoredSizeZ = 512.0f;
    info.HeightScale = heightScale;
    info.WorldMinY = 12.0f;
    info.WorldMaxY = 12.0f + heightScale;
    info.HeightmapTexture = heightTex;
    info.RenderLayers = RenderLayerMask::All();
    info.Handle = {1u, 1u};
    terrainFeature.SetActiveTerrains({info});

    Terrain::TerrainGPUParams gpuRow{};
    gpuRow.WorldOriginX = -256.0f;
    gpuRow.WorldOriginZ = -256.0f;
    gpuRow.WorldSizeX = 512.0f;
    gpuRow.WorldSizeZ = 512.0f;
    gpuRow.HeightScale = heightScale;
    gpuRow.MaterialTiling = 10.0f;
    terrainFeature.UploadTerrainParamsArray(
        std::span<const Terrain::TerrainGPUParams>(&gpuRow, 1u),
        std::span<const TerrainECS::TerrainInstanceInfo>(&info, 1u),
        std::span<const Terrain::TerrainMaterialRecord>(Terrain::kDefaultTerrainMaterials,
                                                        Terrain::kTerrainLayerRoleCount),
        0u);
}

struct DeclareFrameOutcome
{
    bool SawClearNew = false;
    bool SawClearInv = false;
    bool SawBake = false;
    CBTTerrainECS::TerrainSkyVisibilityFrame SkyVis{};
};

DeclareFrameOutcome RunConsumerPullFrame(RGFrame& frame, RenderServices& rs, RenderPipelineInstance& instance,
                                         CBTTerrainECS::CBTRenderFeature& cbtFeature, IDevice& device, ViewId viewId,
                                         uint64_t worldId, uint32_t frameIdx)
{
    frame.BeginFrame(frameIdx);
    const RGTexture color = frame.ImportPersistentTexture("TestColor", MakeColorTargetDesc());
    const RGTexture depth = frame.ImportPersistentTexture("TestDepth", MakeDepthTargetDesc());
    rs.BeginWorldDrawFrame();
    rs.BuildWorldBatchKeys();
    const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
    const std::vector<ViewDesc> views(rs.Views().GetViews().begin(), rs.Views().GetViews().end());
    instance.Declare(frame, targets, views);

    DeclareFrameOutcome out{};
    out.SkyVis = cbtFeature.DeclareTerrainSkyVisibilityForConsumer(rs, frame, viewId, worldId);
    if (out.SkyVis.IsValid())
    {
        // Simulated consumer declares its own sampled read of HorizonMap, transitioning it to ShaderReadOnly.
        const RGTexture hor = out.SkyVis.HorizonMap;
        frame.AddPass(
            "TestConsumer.ReadTerrainSkyVis", PassPhase::kWorldRender + 1,
            [hor, color](RGPassBuilder& p)
            {
                p.Read(hor, RGTextureRead::SampledCompute);
                p.Read(color, RGTextureRead::SampledCompute);
            },
            [](RGContext&) {});
        frame.MarkOutput(hor, RGImageLayout::ShaderReadOnly);
    }

    out.SawClearNew = HasPassNamed(frame, "TerrainSkyVisibility.ClearNewMap");
    out.SawClearInv = HasPassNamed(frame, "TerrainSkyVisibility.ClearInvalidatedLevels");
    out.SawBake = HasPassNamed(frame, "TerrainSkyVisibility.Bake");
    frame.MarkOutput(color);
    frame.Execute();
    device.WaitForIdle();
    return out;
}

CBTTerrainECS::TerrainSkyVisibilityBakeInputs MakeWorldBakeInputs(const RenderServices& rs, TextureHandle heightTex,
                                                                  uint64_t worldId, ViewId viewId)
{
    const CameraData cam = rs.Views().ResolveCameraData(viewId);
    CBTTerrainECS::TerrainSkyVisibilityBakeInputs in{};
    in.WorldId = worldId;
    in.Source.HeightTexture = heightTex;
    in.Bounds.TerrainX = -256.0;
    in.Bounds.TerrainZ = -256.0;
    in.Bounds.BaseY = 1200.0;
    in.Bounds.SizeX = 512.0f;
    in.Bounds.SizeZ = 512.0f;
    in.Bounds.CasterSizeX = 512.0f;
    in.Bounds.CasterSizeZ = 512.0f;
    in.Bounds.HeightScale = 100.0f;
    in.FallbackAnchorWS = CameraEye(cam);
    in.RenderOriginWS = Mathematics::WorldPosition{
        static_cast<double>(cam.renderOriginSector[0]) * Mathematics::kWorldSectorSize,
        static_cast<double>(cam.renderOriginSector[1]) * Mathematics::kWorldSectorSize,
        static_cast<double>(cam.renderOriginSector[2]) * Mathematics::kWorldSectorSize};
    return in;
}

RenderPipelineBlueprint MakeCBTBlueprint()
{
    RenderPipelineBlueprint bp;
    bp.pipelineName = "SkyVisDeclareTest";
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

template <class Fn>
struct ScopeGuard
{
    Fn OnExit;
    ~ScopeGuard() { OnExit(); }
};
template <class Fn>
ScopeGuard(Fn) -> ScopeGuard<Fn>;
} // namespace

TEST(TerrainSkyVisibilityDeclareTests, DefaultPlanarTerrainDeclaresNothingWithoutConsumer)
{
    auto device = CreateNativeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no native headless GPU device available";
    ScopeGuard deviceGuard{[dev = device.get()]() { dev->Shutdown(); }};

    TerrainECS::TerrainService::Initialize();
    ScopeGuard terrainServiceGuard{[]() { TerrainECS::TerrainService::Shutdown(); }};

    auto rs = std::make_unique<RenderServices>();
    ASSERT_TRUE(rs->Initialize(device.get()));
    ScopeGuard rsGuard{[rsPtr = rs.get()]() { rsPtr->Shutdown(); }};

    RenderPipelineNodeRegistry registry;
    Nodes::RegisterEngineNodeTypes(registry);
    TerrainECS::RegisterTerrainPipelineNodes(registry);
    CBTTerrainECS::RegisterCBTPipelineNodes(registry);

    auto& terrainFeature = rs->EnsureFeature<TerrainECS::TerrainRenderFeature>();
    ASSERT_TRUE(terrainFeature.Initialize(device.get()));
    auto& cbtFeature = rs->EnsureFeature<CBTTerrainECS::CBTRenderFeature>();
    if (!cbtFeature.EnsureInitialized(*device, *rs))
        GTEST_SKIP() << "CBT kernels unavailable in staged test directory";

    const TextureHandle ridgeHeights = UploadHeightTexture(*device, 65u, true, "SkyVisDefaultPath.Ridge");
    ScopeGuard heightsGuard{[dev = device.get(), ridgeHeights]()
                            {
                                if (ridgeHeights.IsValid())
                                    dev->DestroyTexture(ridgeHeights);
                            }};
    ASSERT_TRUE(ridgeHeights.IsValid());

    BindPlanarTerrain(terrainFeature, ridgeHeights, 140.0f);

    CBTTerrain::CBTClassifyDesc classify{};
    classify.TargetDepth = 10u;
    cbtFeature.SetActive(true, classify, 8.0f, Components::kNoTerrainSeaLevel,
                         CBTTerrainECS::CBTRenderFeature::DomainConfig{}, 0u);

    const CameraId camId = rs->Views().AllocateCamera("DefaultPathCam");
    rs->Views().SetCameraData(camId, MakeCameraAt(Mathematics::WorldPosition(0.0, 15.0, 0.0)),
                              CameraRanges{0.5f, 2000.0f});
    const ViewId viewId = rs->Views().AllocateView("DefaultPathView", camId, ViewPurpose::Game);
    rs->Views().SetViewTargets(viewId, 64u, 64u, 1u, ViewClearConfig{});
    const uint64_t worldId = rs->Views().FindViewDesc(viewId)->worldId;

    RenderPipelineInstance instance(*rs, registry);
    instance.SetBlueprint(MakeCBTBlueprint());

    {
        Pools pools(device.get());
        RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Upload);

        for (uint32_t f = 0u; f < 3u; ++f)
        {
            rs->Views().SetCameraData(camId, MakeCameraAt(Mathematics::WorldPosition(static_cast<double>(f) * 4.0, 15.0, 0.0)),
                                      CameraRanges{0.5f, 2000.0f});
            frame.BeginFrame(f);
            const RGTexture color = frame.ImportPersistentTexture("TestColor", MakeColorTargetDesc());
            const RGTexture depth = frame.ImportPersistentTexture("TestDepth", MakeDepthTargetDesc());
            rs->BeginWorldDrawFrame();
            rs->BuildWorldBatchKeys();
            const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
            const std::vector<ViewDesc> views(rs->Views().GetViews().begin(), rs->Views().GetViews().end());
            instance.Declare(frame, targets, views);

            EXPECT_EQ(CountPassesWithPrefix(frame, "TerrainSkyVisibility."), 0u);
            EXPECT_EQ(CountResourcesWithPrefix(frame, "TerrainSkyVisibility."), 0u);
            EXPECT_EQ(CountPoolEntriesWithPrefix(pools.Persistent, "TerrainSkyVisibility."), 0u);

            frame.MarkOutput(color);
            frame.Execute();
            device->WaitForIdle();
        }

        // Calling the consumer pull on a non-planar frame returns invalid and allocates nothing.
        CBTTerrainECS::CBTRenderFeature::DomainConfig sphereCfg{};
        sphereCfg.DomainMode = CBTTerrain::kDomainSpherical;
        cbtFeature.SetActive(true, classify, 8.0f, Components::kNoTerrainSeaLevel, sphereCfg, 0u);
        frame.BeginFrame(3u);
        const RGTexture color = frame.ImportPersistentTexture("TestColor", MakeColorTargetDesc());
        const RGTexture depth = frame.ImportPersistentTexture("TestDepth", MakeDepthTargetDesc());
        rs->BeginWorldDrawFrame();
        rs->BuildWorldBatchKeys();
        const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
        const std::vector<ViewDesc> views(rs->Views().GetViews().begin(), rs->Views().GetViews().end());
        instance.Declare(frame, targets, views);
        {
            const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
            const CBTTerrainECS::TerrainSkyVisibilityFrame sphereOut =
                cbtFeature.DeclareTerrainSkyVisibilityForConsumer(*rs, frame, viewId, worldId);
            EXPECT_EQ(scope.Count(), 0u);
            EXPECT_FALSE(sphereOut.IsValid());
        }
        EXPECT_EQ(CountPassesWithPrefix(frame, "TerrainSkyVisibility."), 0u);
        EXPECT_EQ(CountPoolEntriesWithPrefix(pools.Persistent, "TerrainSkyVisibility."), 0u);
        frame.MarkOutput(color);
        frame.Execute();
        device->WaitForIdle();
    }
}

TEST(TerrainSkyVisibilityDeclareTests, ConsumerPullLifecyclePhysicalDescAllLevelsGhostClearAndNonPlanarGate)
{
    auto device = CreateNativeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no native headless GPU device available";
    ScopeGuard deviceGuard{[dev = device.get()]() { dev->Shutdown(); }};

    TerrainECS::TerrainService::Initialize();
    ScopeGuard terrainServiceGuard{[]() { TerrainECS::TerrainService::Shutdown(); }};

    auto rs = std::make_unique<RenderServices>();
    ASSERT_TRUE(rs->Initialize(device.get()));
    ScopeGuard rsGuard{[rsPtr = rs.get()]() { rsPtr->Shutdown(); }};

    RenderPipelineNodeRegistry registry;
    Nodes::RegisterEngineNodeTypes(registry);
    TerrainECS::RegisterTerrainPipelineNodes(registry);
    CBTTerrainECS::RegisterCBTPipelineNodes(registry);

    auto& terrainFeature = rs->EnsureFeature<TerrainECS::TerrainRenderFeature>();
    ASSERT_TRUE(terrainFeature.Initialize(device.get()));
    auto& cbtFeature = rs->EnsureFeature<CBTTerrainECS::CBTRenderFeature>();
    if (!cbtFeature.EnsureInitialized(*device, *rs))
        GTEST_SKIP() << "CBT kernels unavailable in staged test directory";

    const TextureHandle ridgeHeights = UploadHeightTexture(*device, 65u, true, "SkyVisDeclareTest.Ridge");
    const TextureHandle flatHeights = UploadHeightTexture(*device, 65u, false, "SkyVisDeclareTest.Flat");
    ScopeGuard heightsGuard{[dev = device.get(), ridgeHeights, flatHeights]()
                            {
                                if (ridgeHeights.IsValid())
                                    dev->DestroyTexture(ridgeHeights);
                                if (flatHeights.IsValid())
                                    dev->DestroyTexture(flatHeights);
                            }};
    ASSERT_TRUE(ridgeHeights.IsValid());
    ASSERT_TRUE(flatHeights.IsValid());

    BindPlanarTerrain(terrainFeature, ridgeHeights, 140.0f);

    CBTTerrain::CBTClassifyDesc classify{};
    classify.TargetDepth = 10u;
    cbtFeature.SetActive(true, classify, 8.0f, Components::kNoTerrainSeaLevel,
                         CBTTerrainECS::CBTRenderFeature::DomainConfig{}, 0u);

    const CameraId camId = rs->Views().AllocateCamera("SkyVisCam");
    rs->Views().SetCameraData(camId, MakeCameraAt(Mathematics::WorldPosition(0.0, 15.0, 0.0)),
                              CameraRanges{0.5f, 2000.0f});
    const ViewId viewId = rs->Views().AllocateView("SkyVisView", camId, ViewPurpose::Game);
    rs->Views().SetViewTargets(viewId, 64u, 64u, 1u, ViewClearConfig{});
    const uint64_t worldId = rs->Views().FindViewDesc(viewId)->worldId;

    RenderPipelineInstance instance(*rs, registry);
    instance.SetBlueprint(MakeCBTBlueprint());

    {
        Pools pools(device.get());
        RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Upload);

        const auto& skyVis = TerrainSkyVisibilityBakeTestAccess::BakeOf(cbtFeature);
        TextureHandle lastHorizonTex{};

        // Frames 0..7: initial 8-direction sweep across all 3 levels.
        for (uint32_t f = 0u; f < CBTTerrain::kTerrainHorizonDefaultDirs; ++f)
        {
            const DeclareFrameOutcome out =
                RunConsumerPullFrame(frame, *rs, instance, cbtFeature, *device, viewId, worldId, f);
            EXPECT_EQ(out.SawClearNew, f == 0u);
            EXPECT_FALSE(out.SawClearInv);
            EXPECT_TRUE(out.SawBake);
            ASSERT_TRUE(out.SkyVis.IsValid());
            VerifyHorizonPhysicalTexture(*device, frame, pools.Persistent, worldId, out.SkyVis);
            EXPECT_EQ(TerrainSkyVisibilityBakeTestAccess::LastDispatchedTaskCount(skyVis, worldId),
                      CBTTerrain::kTerrainHorizonLevels);
            const uint32_t expectedMask = (1u << (f + 1u)) - 1u;
            for (uint32_t lv = 0u; lv < CBTTerrain::kTerrainHorizonLevels; ++lv)
                EXPECT_EQ(out.SkyVis.GPUParams.LevelStorageOrigin[lv].ValidDirectionMask, expectedMask);
            lastHorizonTex = out.SkyVis.HorizonTexture;
        }

        // Read back all 12 layers (L0, L1, L2) from the physical texture and verify every level contains
        // baked non-zero horizon sines in all 8 directions.
        {
            const std::vector<uint32_t> allLayers = ReadBackAllHorizonLayers(*device, lastHorizonTex);
            ASSERT_EQ(allLayers.size(), CBTTerrain::kTerrainHorizonExactBytes / sizeof(uint32_t));
            constexpr size_t kLayerTexels =
                static_cast<size_t>(CBTTerrain::kTerrainHorizonResolution) * CBTTerrain::kTerrainHorizonResolution;
            for (uint32_t lv = 0u; lv < CBTTerrain::kTerrainHorizonLevels; ++lv)
            {
                for (uint32_t p = 0u; p < CBTTerrain::kTerrainHorizonLayersPerLevel; ++p)
                {
                    const uint32_t layer = lv * CBTTerrain::kTerrainHorizonLayersPerLevel + p;
                    const uint32_t* slice = allLayers.data() + static_cast<size_t>(layer) * kLayerTexels;
                    size_t nonZeroEven = 0u;
                    size_t nonZeroOdd = 0u;
                    for (size_t i = 0u; i < kLayerTexels; ++i)
                    {
                        if ((slice[i] & 0x3FFu) > 5u)
                            ++nonZeroEven;
                        if (((slice[i] >> 16u) & 0x3FFu) > 5u)
                            ++nonZeroOdd;
                    }
                    EXPECT_GT(nonZeroEven, 0u) << "level " << lv << " dir " << (2u * p) << " empty";
                    EXPECT_GT(nonZeroOdd, 0u) << "level " << lv << " dir " << (2u * p + 1u) << " empty";
                }
            }
        }

        // Frames 8..10 at rest: 0 bake dispatches (idle elision).
        for (uint32_t f = 8u; f < 11u; ++f)
        {
            const DeclareFrameOutcome out =
                RunConsumerPullFrame(frame, *rs, instance, cbtFeature, *device, viewId, worldId, f);
            EXPECT_FALSE(out.SawClearNew);
            EXPECT_FALSE(out.SawClearInv);
            EXPECT_FALSE(out.SawBake);
            ASSERT_TRUE(out.SkyVis.IsValid());
            EXPECT_EQ(TerrainSkyVisibilityBakeTestAccess::LastDispatchedTaskCount(skyVis, worldId), 0u);
            for (uint32_t lv = 0u; lv < CBTTerrain::kTerrainHorizonLevels; ++lv)
                EXPECT_EQ(out.SkyVis.GPUParams.LevelStorageOrigin[lv].ValidDirectionMask, 0xFFu);
        }

        // Small +3 m scroll (< 10 texels): dirties only L0 and does not clear invalidated layers.
        rs->Views().SetCameraData(camId, MakeCameraAt(Mathematics::WorldPosition(3.0, 15.0, 0.0)),
                                  CameraRanges{0.5f, 2000.0f});
        for (uint32_t f = 11u; f < 19u; ++f)
        {
            const DeclareFrameOutcome out =
                RunConsumerPullFrame(frame, *rs, instance, cbtFeature, *device, viewId, worldId, f);
            EXPECT_FALSE(out.SawClearInv);
            EXPECT_TRUE(out.SawBake);
            EXPECT_EQ(TerrainSkyVisibilityBakeTestAccess::LastDispatchedTaskCount(skyVis, worldId), 1u);
        }

        // Teleport +30 m (>= 10 texels on L0): fires ClearInvalidatedLevels so wrapped stale horizons never linger.
        rs->Views().SetCameraData(camId, MakeCameraAt(Mathematics::WorldPosition(33.0, 15.0, 0.0)),
                                  CameraRanges{0.5f, 2000.0f});
        {
            const DeclareFrameOutcome out =
                RunConsumerPullFrame(frame, *rs, instance, cbtFeature, *device, viewId, worldId, 19u);
            EXPECT_FALSE(out.SawClearNew);
            EXPECT_TRUE(out.SawClearInv) << "teleport >= 10 texels must clear invalidated L0 layers";
            EXPECT_TRUE(out.SawBake);
            EXPECT_EQ(out.SkyVis.GPUParams.LevelStorageOrigin[0].ValidDirectionMask, 1u << 0u);
            EXPECT_EQ(out.SkyVis.GPUParams.LevelStorageOrigin[1].ValidDirectionMask, 0xFFu);
        }

        // Switch height source to flat terrain (forceFull && !fresh): after 1 frame (baking 1 dir),
        // all 12 layers across all 8 directions must read 0 so no stale ghost horizons linger.
        BindPlanarTerrain(terrainFeature, flatHeights, 140.0f);
        {
            const DeclareFrameOutcome out =
                RunConsumerPullFrame(frame, *rs, instance, cbtFeature, *device, viewId, worldId, 20u);
            EXPECT_FALSE(out.SawClearNew);
            EXPECT_TRUE(out.SawClearInv) << "forceFull && !fresh must clear stale layers before baking 1 dir";
            EXPECT_TRUE(out.SawBake);

            const std::vector<uint32_t> afterSwitch = ReadBackAllHorizonLayers(*device, out.SkyVis.HorizonTexture);
            size_t staleNonZero = 0u;
            for (uint32_t w : afterSwitch)
                if ((w & 0x3FFu) != 0u || ((w >> 16u) & 0x3FFu) != 0u)
                    ++staleNonZero;
            EXPECT_EQ(staleNonZero, 0u) << "no stale ghost horizons may survive across the other 7 directions";
        }

        // Non-planar domain returns an invalid consumer frame and declares no sky-visibility passes.
        CBTTerrainECS::CBTRenderFeature::DomainConfig sphereCfg{};
        sphereCfg.DomainMode = CBTTerrain::kDomainSpherical;
        cbtFeature.SetActive(true, classify, 8.0f, Components::kNoTerrainSeaLevel, sphereCfg, 0u);
        {
            const DeclareFrameOutcome out =
                RunConsumerPullFrame(frame, *rs, instance, cbtFeature, *device, viewId, worldId, 21u);
            EXPECT_FALSE(out.SawBake);
            EXPECT_FALSE(out.SkyVis.IsValid());
            EXPECT_EQ(CountPassesWithPrefix(frame, "TerrainSkyVisibility."), 0u);
        }
    }
}

TEST(TerrainSkyVisibilityDeclareTests, DeterministicAnchorSelectionOrderIndependentAndMultiWorldIsolation)
{
    auto device = CreateNativeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no native headless GPU device available";
    ScopeGuard deviceGuard{[dev = device.get()]() { dev->Shutdown(); }};

    auto rs = std::make_unique<RenderServices>();
    ASSERT_TRUE(rs->Initialize(device.get()));
    ScopeGuard rsGuard{[rsPtr = rs.get()]() { rsPtr->Shutdown(); }};

    const TextureHandle heightTex = UploadHeightTexture(*device, 65u, true, "SkyVisAnchorOrder.Height");
    ScopeGuard heightGuard{[dev = device.get(), heightTex]()
                           {
                               if (heightTex.IsValid())
                                   dev->DestroyTexture(heightTex);
                           }};
    ASSERT_TRUE(heightTex.IsValid());

    // Allocate EditorScene first and two far-apart Game views after it in world 1, plus a view in world 2.
    const CameraId camEditor = rs->Views().AllocateCamera("World1EditorCam");
    const CameraId camGameA = rs->Views().AllocateCamera("World1GameCamA");
    const CameraId camGameB = rs->Views().AllocateCamera("World1GameCamB");
    const CameraId camWorld2 = rs->Views().AllocateCamera("World2GameCam");

    const Mathematics::WorldPosition eyeEditor(5200.0, 40.0, -4100.0);
    const Mathematics::WorldPosition eyeGameA(100.0, 20.0, 200.0);
    const Mathematics::WorldPosition eyeGameB(2100.0, 1040.0, -3050.0);
    const Mathematics::WorldPosition eyeWorld2(0.0, 20.0, 0.0);

    rs->Views().SetCameraData(camEditor, MakeCameraAt(eyeEditor), CameraRanges{0.5f, 2000.0f});
    rs->Views().SetCameraData(camGameA, MakeCameraAt(eyeGameA), CameraRanges{0.5f, 2000.0f});
    rs->Views().SetCameraData(camGameB, MakeCameraAt(eyeGameB), CameraRanges{0.5f, 2000.0f});
    rs->Views().SetCameraData(camWorld2, MakeCameraAt(eyeWorld2), CameraRanges{0.5f, 2000.0f});

    const ViewId viewEditor = rs->Views().AllocateView("World1EditorView", camEditor, ViewPurpose::EditorScene);
    const ViewId viewGameA = rs->Views().AllocateView("World1GameViewA", camGameA, ViewPurpose::Game);
    const ViewId viewGameB = rs->Views().AllocateView("World1GameViewB", camGameB, ViewPurpose::Game);
    const ViewId viewWorld2 = rs->Views().AllocateView("World2GameView", camWorld2, ViewPurpose::Game);
    rs->Views().SetViewWorldId(viewEditor, 1u);
    rs->Views().SetViewWorldId(viewGameA, 1u);
    rs->Views().SetViewWorldId(viewGameB, 1u);
    rs->Views().SetViewWorldId(viewWorld2, 2u);

    CBTTerrainECS::TerrainSkyVisibilityBake bake;
    ScopeGuard bakeGuard{[&bake, dev = device.get()]() { bake.Shutdown(dev); }};

    Pools pools(device.get());
    RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Upload);

    const CBTTerrainECS::TerrainSkyVisibilityBakeInputs inEditor = MakeWorldBakeInputs(*rs, heightTex, 1u, viewEditor);
    const CBTTerrainECS::TerrainSkyVisibilityBakeInputs inGameA = MakeWorldBakeInputs(*rs, heightTex, 1u, viewGameA);
    const CBTTerrainECS::TerrainSkyVisibilityBakeInputs inGameB = MakeWorldBakeInputs(*rs, heightTex, 1u, viewGameB);
    const CBTTerrainECS::TerrainSkyVisibilityBakeInputs inWorld2 = MakeWorldBakeInputs(*rs, heightTex, 2u, viewWorld2);

    // Frame 0: declare [Editor, GameB, GameA] in world 1 + [World2] in world 2.
    // Canonical rule (Game > EditorScene, first Game view) must anchor world 1 on GameA even though Editor declared first.
    frame.BeginFrame(0u);
    const CBTTerrainECS::TerrainSkyVisibilityFrame f0Editor = bake.DeclareForConsumer(*rs, frame, inEditor);
    const CBTTerrainECS::TerrainSkyVisibilityFrame f0GameB = bake.DeclareForConsumer(*rs, frame, inGameB);
    const CBTTerrainECS::TerrainSkyVisibilityFrame f0GameA = bake.DeclareForConsumer(*rs, frame, inGameA);
    const CBTTerrainECS::TerrainSkyVisibilityFrame f0World2 = bake.DeclareForConsumer(*rs, frame, inWorld2);
    VerifyHorizonPhysicalTexture(*device, frame, pools.Persistent, 1u, f0GameA);
    VerifyHorizonPhysicalTexture(*device, frame, pools.Persistent, 2u, f0World2);
    EXPECT_NE(f0GameA.HorizonTexture, f0World2.HorizonTexture);
    frame.Execute();
    device->WaitForIdle();

    // All views in world 1 share one clipmap centered on GameA, rebased to each view's RenderOriginWS.
    const double expectedL0WorldX =
        (std::floor(eyeGameA.X / 2.0) - static_cast<double>(CBTTerrain::kTerrainHorizonResolution / 2u)) * 2.0;
    const double expectedL0WorldZ =
        (std::floor(eyeGameA.Z / 2.0) - static_cast<double>(CBTTerrain::kTerrainHorizonResolution / 2u)) * 2.0;
    EXPECT_FLOAT_EQ(f0GameA.GPUParams.LevelOriginRelXZTexel[0].x,
                    static_cast<float>(expectedL0WorldX - inGameA.RenderOriginWS.X));
    EXPECT_FLOAT_EQ(f0GameA.GPUParams.LevelOriginRelXZTexel[0].y,
                    static_cast<float>(expectedL0WorldZ - inGameA.RenderOriginWS.Z));
    EXPECT_FLOAT_EQ(f0GameA.GPUParams.BaseYRel, static_cast<float>(1200.0 - inGameA.RenderOriginWS.Y));
    EXPECT_FLOAT_EQ(f0GameB.GPUParams.BaseYRel, static_cast<float>(1200.0 - inGameB.RenderOriginWS.Y));
    EXPECT_NEAR(f0GameA.GPUParams.LevelOriginRelXZTexel[0].x - f0GameB.GPUParams.LevelOriginRelXZTexel[0].x,
                static_cast<float>(inGameB.RenderOriginWS.X - inGameA.RenderOriginWS.X), 1.0e-3f);
    EXPECT_NEAR(f0GameA.GPUParams.LevelOriginRelXZTexel[0].y - f0GameB.GPUParams.LevelOriginRelXZTexel[0].y,
                static_cast<float>(inGameB.RenderOriginWS.Z - inGameA.RenderOriginWS.Z), 1.0e-3f);
    for (uint32_t lv = 0u; lv < CBTTerrain::kTerrainHorizonLevels; ++lv)
    {
        EXPECT_EQ(f0Editor.GPUParams.LevelStorageOrigin[lv].OriginX, f0GameA.GPUParams.LevelStorageOrigin[lv].OriginX);
        EXPECT_EQ(f0Editor.GPUParams.LevelStorageOrigin[lv].OriginZ, f0GameA.GPUParams.LevelStorageOrigin[lv].OriginZ);
        EXPECT_EQ(f0GameB.GPUParams.LevelStorageOrigin[lv].OriginX, f0GameA.GPUParams.LevelStorageOrigin[lv].OriginX);
        EXPECT_EQ(f0GameB.GPUParams.LevelStorageOrigin[lv].OriginZ, f0GameA.GPUParams.LevelStorageOrigin[lv].OriginZ);
    }

    // Frame 1: reverse declare order to [GameA, GameB, Editor]. Must keep identical anchor and StorageOrigins with 0 clears.
    frame.BeginFrame(1u);
    const CBTTerrainECS::TerrainSkyVisibilityFrame f1GameA = bake.DeclareForConsumer(*rs, frame, inGameA);
    const CBTTerrainECS::TerrainSkyVisibilityFrame f1GameB = bake.DeclareForConsumer(*rs, frame, inGameB);
    const CBTTerrainECS::TerrainSkyVisibilityFrame f1Editor = bake.DeclareForConsumer(*rs, frame, inEditor);
    EXPECT_FALSE(HasPassNamed(frame, "TerrainSkyVisibility.ClearInvalidatedLevels"));
    EXPECT_EQ(TerrainSkyVisibilityBakeTestAccess::LastDispatchedClearMask(bake, 1u), 0u);
    frame.Execute();
    device->WaitForIdle();

    for (uint32_t lv = 0u; lv < CBTTerrain::kTerrainHorizonLevels; ++lv)
    {
        EXPECT_EQ(f1GameA.GPUParams.LevelStorageOrigin[lv].OriginX, f0GameA.GPUParams.LevelStorageOrigin[lv].OriginX);
        EXPECT_EQ(f1GameA.GPUParams.LevelStorageOrigin[lv].OriginZ, f0GameA.GPUParams.LevelStorageOrigin[lv].OriginZ);
        EXPECT_EQ(f1GameB.GPUParams.LevelStorageOrigin[lv].OriginX, f0GameA.GPUParams.LevelStorageOrigin[lv].OriginX);
        EXPECT_EQ(f1Editor.GPUParams.LevelStorageOrigin[lv].OriginX, f0GameA.GPUParams.LevelStorageOrigin[lv].OriginX);
        EXPECT_FLOAT_EQ(f1GameA.GPUParams.LevelOriginRelXZTexel[lv].x, f0GameA.GPUParams.LevelOriginRelXZTexel[lv].x);
        EXPECT_FLOAT_EQ(f1GameA.GPUParams.LevelOriginRelXZTexel[lv].y, f0GameA.GPUParams.LevelOriginRelXZTexel[lv].y);
    }

    // Frame 2: declare [GameB, Editor, GameA]. Still zero clears and bit-identical origins.
    frame.BeginFrame(2u);
    const CBTTerrainECS::TerrainSkyVisibilityFrame f2GameB = bake.DeclareForConsumer(*rs, frame, inGameB);
    const CBTTerrainECS::TerrainSkyVisibilityFrame f2Editor = bake.DeclareForConsumer(*rs, frame, inEditor);
    const CBTTerrainECS::TerrainSkyVisibilityFrame f2GameA = bake.DeclareForConsumer(*rs, frame, inGameA);
    EXPECT_FALSE(HasPassNamed(frame, "TerrainSkyVisibility.ClearInvalidatedLevels"));
    EXPECT_EQ(TerrainSkyVisibilityBakeTestAccess::LastDispatchedClearMask(bake, 1u), 0u);
    EXPECT_EQ(f2GameB.GPUParams.LevelStorageOrigin[0].OriginX, f0GameA.GPUParams.LevelStorageOrigin[0].OriginX);
    EXPECT_EQ(f2Editor.GPUParams.LevelStorageOrigin[0].OriginX, f0GameA.GPUParams.LevelStorageOrigin[0].OriginX);
    EXPECT_EQ(f2GameA.GPUParams.LevelStorageOrigin[0].OriginX, f0GameA.GPUParams.LevelStorageOrigin[0].OriginX);
    frame.Execute();
    device->WaitForIdle();
}

TEST(TerrainSkyVisibilityDeclareTests, WarmedMovingCameraDeclaresZeroHeapAllocations)
{
    auto device = CreateNativeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no native headless GPU device available";
    ScopeGuard deviceGuard{[dev = device.get()]() { dev->Shutdown(); }};

    auto rs = std::make_unique<RenderServices>();
    ASSERT_TRUE(rs->Initialize(device.get()));
    ScopeGuard rsGuard{[rsPtr = rs.get()]() { rsPtr->Shutdown(); }};

    const TextureHandle heightTex = UploadHeightTexture(*device, 65u, true, "SkyVisAllocTest.Height");
    ScopeGuard heightGuard{[dev = device.get(), heightTex]()
                           {
                               if (heightTex.IsValid())
                                   dev->DestroyTexture(heightTex);
                           }};
    ASSERT_TRUE(heightTex.IsValid());

    const CameraId camId = rs->Views().AllocateCamera("AllocCam");
    rs->Views().SetCameraData(camId, MakeCameraAt(Mathematics::WorldPosition(0.0, 20.0, 0.0)),
                              CameraRanges{0.5f, 2000.0f});
    const ViewId viewId = rs->Views().AllocateView("AllocView", camId, ViewPurpose::Game);
    rs->Views().SetViewWorldId(viewId, 1u);

    CBTTerrainECS::TerrainSkyVisibilityBake bake;
    ScopeGuard bakeGuard{[&bake, dev = device.get()]() { bake.Shutdown(dev); }};

    Pools pools(device.get());
    RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Upload);

    // Warm up world state, kernels, RGFrame vectors/arena, and persistent pool over 10 frames (including
    // both ClearNewMap and ClearInvalidatedLevels so RGFrame containers are at steady-state high water).
    for (uint32_t f = 0u; f < 10u; ++f)
    {
        const double x = (f == 9u) ? 40.0 : (static_cast<double>(f) * 3.0);
        rs->Views().SetCameraData(camId, MakeCameraAt(Mathematics::WorldPosition(x, 20.0, 0.0)),
                                  CameraRanges{0.5f, 2000.0f});
        frame.BeginFrame(f);
        const CBTTerrainECS::TerrainSkyVisibilityBakeInputs in = MakeWorldBakeInputs(*rs, heightTex, 1u, viewId);
        ASSERT_TRUE(bake.DeclareForConsumer(*rs, frame, in).IsValid());
        frame.Execute();
        device->WaitForIdle();
    }

    // Steady-state moving camera: every frame scrolls L0 and schedules a bake with zero heap allocations.
    for (uint32_t f = 10u; f < 18u; ++f)
    {
        const double x = 40.0 + static_cast<double>(f - 9u) * 3.0;
        rs->Views().SetCameraData(camId, MakeCameraAt(Mathematics::WorldPosition(x, 20.0, 0.0)),
                                  CameraRanges{0.5f, 2000.0f});
        const CBTTerrainECS::TerrainSkyVisibilityBakeInputs in = MakeWorldBakeInputs(*rs, heightTex, 1u, viewId);
        frame.BeginFrame(f);

        uint64_t declareAllocs = 0u;
        CBTTerrainECS::TerrainSkyVisibilityFrame out{};
        {
            const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
            out = bake.DeclareForConsumer(*rs, frame, in);
            declareAllocs = scope.Count();
        }
        EXPECT_TRUE(out.IsValid());
        EXPECT_TRUE(HasPassNamed(frame, "TerrainSkyVisibility.Bake"));
        EXPECT_EQ(declareAllocs, 0u) << "moving-camera DeclareForConsumer allocated on frame " << f;

        frame.Execute();
        device->WaitForIdle();
    }
}

TEST(TerrainSkyVisibilityDeclareTests, DroppedFrameDoesNotCommitOrClearAndReplansSameDirection)
{
    auto device = CreateNativeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no native headless GPU device available";
    ScopeGuard deviceGuard{[dev = device.get()]() { dev->Shutdown(); }};

    auto rs = std::make_unique<RenderServices>();
    ASSERT_TRUE(rs->Initialize(device.get()));
    ScopeGuard rsGuard{[rsPtr = rs.get()]() { rsPtr->Shutdown(); }};

    const TextureHandle heightTex = UploadHeightTexture(*device, 65u, true, "SkyVisDropFrame.Height");
    ScopeGuard heightGuard{[dev = device.get(), heightTex]()
                           {
                               if (heightTex.IsValid())
                                   dev->DestroyTexture(heightTex);
                           }};
    ASSERT_TRUE(heightTex.IsValid());

    const CameraId camId = rs->Views().AllocateCamera("DropCam");
    rs->Views().SetCameraData(camId, MakeCameraAt(Mathematics::WorldPosition(0.0, 20.0, 0.0)),
                              CameraRanges{0.5f, 2000.0f});
    const ViewId viewId = rs->Views().AllocateView("DropView", camId, ViewPurpose::Game);
    rs->Views().SetViewWorldId(viewId, 1u);

    CBTTerrainECS::TerrainSkyVisibilityBake bake;
    ScopeGuard bakeGuard{[&bake, dev = device.get()]() { bake.Shutdown(dev); }};

    Pools pools(device.get());
    RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Upload);

    // Frames 0..7: settle all 8 directions across all 3 levels.
    for (uint32_t f = 0u; f < CBTTerrain::kTerrainHorizonDefaultDirs; ++f)
    {
        frame.BeginFrame(f);
        const CBTTerrainECS::TerrainSkyVisibilityBakeInputs in = MakeWorldBakeInputs(*rs, heightTex, 1u, viewId);
        ASSERT_TRUE(bake.DeclareForConsumer(*rs, frame, in).IsValid());
        frame.Execute();
        device->WaitForIdle();
    }

    // Small +3 m scroll (< 10 texels): dirties only L0 without clearing.
    rs->Views().SetCameraData(camId, MakeCameraAt(Mathematics::WorldPosition(3.0, 20.0, 0.0)),
                              CameraRanges{0.5f, 2000.0f});
    const CBTTerrainECS::TerrainSkyVisibilityBakeInputs movedIn = MakeWorldBakeInputs(*rs, heightTex, 1u, viewId);

    // Frame 8: declare and drop without calling frame.Execute().
    frame.BeginFrame(8u);
    ASSERT_TRUE(bake.DeclareForConsumer(*rs, frame, movedIn).IsValid());
    ASSERT_TRUE(HasPassNamed(frame, "TerrainSkyVisibility.Bake"));
    ASSERT_FALSE(HasPassNamed(frame, "TerrainSkyVisibility.ClearInvalidatedLevels"));
    ASSERT_EQ(TerrainSkyVisibilityBakeTestAccess::LastDispatchedTaskCount(bake, 1u), 1u);
    const uint32_t droppedDir = TerrainSkyVisibilityBakeTestAccess::LastDispatchedDirIndex(bake, 1u, 0u);
    EXPECT_EQ(droppedDir, 0u);

    // Frame 9: must replan the exact same direction on L0 only, with no ClearInvalidatedLevels.
    frame.BeginFrame(9u);
    const CBTTerrainECS::TerrainSkyVisibilityFrame f9 = bake.DeclareForConsumer(*rs, frame, movedIn);
    ASSERT_TRUE(f9.IsValid());
    EXPECT_TRUE(HasPassNamed(frame, "TerrainSkyVisibility.Bake"));
    EXPECT_FALSE(HasPassNamed(frame, "TerrainSkyVisibility.ClearInvalidatedLevels"))
        << "dropped frame must not trigger a full-map clear/rebuild";
    EXPECT_EQ(TerrainSkyVisibilityBakeTestAccess::LastDispatchedClearMask(bake, 1u), 0u);
    EXPECT_EQ(TerrainSkyVisibilityBakeTestAccess::LastDispatchedTaskCount(bake, 1u), 1u);
    EXPECT_EQ(TerrainSkyVisibilityBakeTestAccess::LastDispatchedDirIndex(bake, 1u, 0u), droppedDir)
        << "dropped frame must not commit pending direction; next frame must dispatch the same direction";
    frame.Execute();
    device->WaitForIdle();

    // Frame 10: after frame 9 executed, cursor must advance to the next direction.
    frame.BeginFrame(10u);
    ASSERT_TRUE(bake.DeclareForConsumer(*rs, frame, movedIn).IsValid());
    EXPECT_EQ(TerrainSkyVisibilityBakeTestAccess::LastDispatchedTaskCount(bake, 1u), 1u);
    EXPECT_EQ(TerrainSkyVisibilityBakeTestAccess::LastDispatchedDirIndex(bake, 1u, 0u), (droppedDir + 1u) & 7u);
    frame.Execute();
    device->WaitForIdle();
}

TEST(TerrainSkyVisibilityDeclareTests, DroppedTeleportFollowedByNonFiniteAnchorAndPoolAgeOutNeverPublishStaleState)
{
    auto device = CreateNativeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no native headless GPU device available";
    ScopeGuard deviceGuard{[dev = device.get()]() { dev->Shutdown(); }};

    auto rs = std::make_unique<RenderServices>();
    ASSERT_TRUE(rs->Initialize(device.get()));
    ScopeGuard rsGuard{[rsPtr = rs.get()]() { rsPtr->Shutdown(); }};

    const TextureHandle heightTex = UploadHeightTexture(*device, 65u, true, "SkyVisStaleGuard.Height");
    ScopeGuard heightGuard{[dev = device.get(), heightTex]()
                           {
                               if (heightTex.IsValid())
                                   dev->DestroyTexture(heightTex);
                           }};
    ASSERT_TRUE(heightTex.IsValid());

    auto makeInputsAt = [heightTex](const Mathematics::WorldPosition& anchor)
    {
        CBTTerrainECS::TerrainSkyVisibilityBakeInputs in{};
        in.WorldId = 1u;
        in.Source.HeightTexture = heightTex;
        in.Bounds = {-256.0, -256.0, 1200.0, 512.0f, 512.0f, 512.0f, 512.0f, 100.0f};
        in.FallbackAnchorWS = anchor;
        in.RenderOriginWS = Mathematics::WorldPosition{0.0, 0.0, 0.0};
        return in;
    };

    CBTTerrainECS::TerrainSkyVisibilityBake bake;
    ScopeGuard bakeGuard{[&bake, dev = device.get()]() { bake.Shutdown(dev); }};

    Pools pools(device.get());
    RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Upload);

    // Frames 0..7: settle all 8 directions at (0, 20, 0).
    CBTTerrainECS::TerrainSkyVisibilityFrame settled{};
    for (uint32_t f = 0u; f < CBTTerrain::kTerrainHorizonDefaultDirs; ++f)
    {
        frame.BeginFrame(f);
        settled = bake.DeclareForConsumer(*rs, frame, makeInputsAt(Mathematics::WorldPosition(0.0, 20.0, 0.0)));
        ASSERT_TRUE(settled.IsValid());
        frame.Execute();
        device->WaitForIdle();
    }
    ASSERT_EQ(settled.GPUParams.LevelStorageOrigin[0].ValidDirectionMask, 0xFFu);

    // Frame 8: teleport +30 m (>= 10 L0 texels) and drop without calling frame.Execute().
    frame.BeginFrame(8u);
    {
        const CBTTerrainECS::TerrainSkyVisibilityFrame f8 =
            bake.DeclareForConsumer(*rs, frame, makeInputsAt(Mathematics::WorldPosition(30.0, 20.0, 0.0)));
        ASSERT_TRUE(f8.IsValid());
        EXPECT_TRUE(HasPassNamed(frame, "TerrainSkyVisibility.ClearInvalidatedLevels"));
        EXPECT_TRUE(HasPassNamed(frame, "TerrainSkyVisibility.Bake"));
        EXPECT_NE(f8.GPUParams.LevelStorageOrigin[0].OriginX, settled.GPUParams.LevelStorageOrigin[0].OriginX);
    }

    // Frame 9: non-finite anchor after the dropped teleport must keep the committed pre-teleport origin and valid mask.
    const double nanVal = std::numeric_limits<double>::quiet_NaN();
    frame.BeginFrame(9u);
    {
        const CBTTerrainECS::TerrainSkyVisibilityFrame f9 =
            bake.DeclareForConsumer(*rs, frame, makeInputsAt(Mathematics::WorldPosition(nanVal, 20.0, 0.0)));
        ASSERT_TRUE(f9.IsValid());
        EXPECT_FALSE(HasPassNamed(frame, "TerrainSkyVisibility.Bake"));
        EXPECT_FALSE(HasPassNamed(frame, "TerrainSkyVisibility.ClearInvalidatedLevels"));
        EXPECT_EQ(f9.GPUParams.LevelStorageOrigin[0].OriginX, settled.GPUParams.LevelStorageOrigin[0].OriginX);
        EXPECT_EQ(f9.GPUParams.LevelStorageOrigin[0].OriginZ, settled.GPUParams.LevelStorageOrigin[0].OriginZ);
        EXPECT_FLOAT_EQ(f9.GPUParams.LevelOriginRelXZTexel[0].x, settled.GPUParams.LevelOriginRelXZTexel[0].x);
        EXPECT_FLOAT_EQ(f9.GPUParams.LevelOriginRelXZTexel[0].y, settled.GPUParams.LevelOriginRelXZTexel[0].y);
        EXPECT_EQ(f9.GPUParams.LevelStorageOrigin[0].ValidDirectionMask, 0xFFu);
    }
    frame.Execute();
    device->WaitForIdle();

    // Advance past persistent-pool idle age-out without importing HorizonMap so the pool evicts it.
    const uint64_t ageOutFrame = 9u + RGFrame::kPersistentMaxIdleFrames + 2u;
    frame.BeginFrame(ageOutFrame);
    const RGTexture dummyColor = frame.ImportPersistentTexture("AgeOutDummyColor", MakeColorTargetDesc());
    frame.AddPass(
        "AgeOutTick", PassPhase::kEarlySetup, [dummyColor](RGPassBuilder& p) { p.Write(dummyColor, RGTextureWrite::CopyDst); },
        [](RGContext&) {});
    frame.MarkOutput(dummyColor);
    frame.Execute();
    device->WaitForIdle();
    ASSERT_EQ(CountPoolEntriesWithPrefix(pools.Persistent, "TerrainSkyVisibility."), 0u);

    // Fresh re-import after pool age-out with a non-finite anchor must return invalid rather than publish stale 0xFFu.
    frame.BeginFrame(ageOutFrame + 1u);
    {
        const CBTTerrainECS::TerrainSkyVisibilityFrame freshNan =
            bake.DeclareForConsumer(*rs, frame, makeInputsAt(Mathematics::WorldPosition(nanVal, 20.0, 0.0)));
        EXPECT_FALSE(freshNan.IsValid());
    }
    frame.Execute();
    device->WaitForIdle();

    // Restoring a finite anchor rebuilds cleanly from zero valid directions to dir 0 only (0x01u, never stale 0xFFu).
    frame.BeginFrame(ageOutFrame + 2u);
    {
        const CBTTerrainECS::TerrainSkyVisibilityFrame rebuilt =
            bake.DeclareForConsumer(*rs, frame, makeInputsAt(Mathematics::WorldPosition(30.0, 20.0, 0.0)));
        ASSERT_TRUE(rebuilt.IsValid());
        EXPECT_TRUE(HasPassNamed(frame, "TerrainSkyVisibility.Bake"));
        EXPECT_EQ(TerrainSkyVisibilityBakeTestAccess::LastDispatchedTaskCount(bake, 1u),
                  CBTTerrain::kTerrainHorizonLevels);
        EXPECT_EQ(TerrainSkyVisibilityBakeTestAccess::LastDispatchedClearMask(bake, 1u), 0x7u);
        for (uint32_t lv = 0u; lv < CBTTerrain::kTerrainHorizonLevels; ++lv)
            EXPECT_EQ(rebuilt.GPUParams.LevelStorageOrigin[lv].ValidDirectionMask, 1u << 0u);
    }
    frame.Execute();
    device->WaitForIdle();
}

TEST(TerrainSkyVisibilityDeclareTests, OnDeviceRebuiltDirectlyOnLiveStateWithFreshPool)
{
    // Bring up live state on device 1, destroy device 1, call OnDeviceRebuilt() without Shutdown(),
    // then bring up device 2 with a fresh RGResourcePool and verify clean recreation.
    CBTTerrainECS::TerrainSkyVisibilityBake bake;

    {
        auto dev1 = CreateNativeHeadlessDevice();
        if (!dev1)
            GTEST_SKIP() << "no native headless GPU device available";
        ScopeGuard dev1Guard{[d = dev1.get()]() { d->Shutdown(); }};

        auto rs1 = std::make_unique<RenderServices>();
        ASSERT_TRUE(rs1->Initialize(dev1.get()));
        ScopeGuard rs1Guard{[p = rs1.get()]() { p->Shutdown(); }};

        const TextureHandle h1 = UploadHeightTexture(*dev1, 65u, true, "Rebuild1.Height");
        ScopeGuard h1Guard{[d = dev1.get(), h1]() { d->DestroyTexture(h1); }};
        const CameraId cam1 = rs1->Views().AllocateCamera("Cam1");
        rs1->Views().SetCameraData(cam1, MakeCameraAt(Mathematics::WorldPosition(0.0, 10.0, 0.0)),
                                   CameraRanges{0.5f, 2000.0f});
        const ViewId view1 = rs1->Views().AllocateView("View1", cam1, ViewPurpose::Game);
        rs1->Views().SetViewWorldId(view1, 1u);

        Pools pools1(dev1.get());
        RGFrame frame1(dev1.get(), &pools1.Persistent, &pools1.Transient, &pools1.Upload);
        frame1.BeginFrame(0u);
        CBTTerrainECS::TerrainSkyVisibilityBakeInputs in1{};
        in1.WorldId = 1u;
        in1.Source.HeightTexture = h1;
        in1.Bounds = {-256.0, -256.0, 0.0, 512.0f, 512.0f, 512.0f, 512.0f, 100.0f};
        const CBTTerrainECS::TerrainSkyVisibilityFrame out1 = bake.DeclareForConsumer(*rs1, frame1, in1);
        VerifyHorizonPhysicalTexture(*dev1, frame1, pools1.Persistent, 1u, out1);
        frame1.Execute();
        dev1->WaitForIdle();
    }

    // Device 1 is now destroyed; invoke OnDeviceRebuilt() directly on live state.
    bake.OnDeviceRebuilt();
    EXPECT_FALSE(TerrainSkyVisibilityBakeTestAccess::HasWorld(bake, 1u));

    {
        auto dev2 = CreateNativeHeadlessDevice();
        ASSERT_NE(dev2, nullptr);
        ScopeGuard dev2Guard{[d = dev2.get()]() { d->Shutdown(); }};
        ScopeGuard bakeGuard{[&bake, d = dev2.get()]() { bake.Shutdown(d); }};

        auto rs2 = std::make_unique<RenderServices>();
        ASSERT_TRUE(rs2->Initialize(dev2.get()));
        ScopeGuard rs2Guard{[p = rs2.get()]() { p->Shutdown(); }};

        const TextureHandle h2 = UploadHeightTexture(*dev2, 65u, true, "Rebuild2.Height");
        ScopeGuard h2Guard{[d = dev2.get(), h2]() { d->DestroyTexture(h2); }};
        const CameraId cam2 = rs2->Views().AllocateCamera("Cam2");
        rs2->Views().SetCameraData(cam2, MakeCameraAt(Mathematics::WorldPosition(0.0, 10.0, 0.0)),
                                   CameraRanges{0.5f, 2000.0f});
        const ViewId view2 = rs2->Views().AllocateView("View2", cam2, ViewPurpose::Game);
        rs2->Views().SetViewWorldId(view2, 1u);

        Pools pools2(dev2.get());
        RGFrame frame2(dev2.get(), &pools2.Persistent, &pools2.Transient, &pools2.Upload);
        frame2.BeginFrame(0u);
        CBTTerrainECS::TerrainSkyVisibilityBakeInputs in2{};
        in2.WorldId = 1u;
        in2.Source.HeightTexture = h2;
        in2.Bounds = {-256.0, -256.0, 0.0, 512.0f, 512.0f, 512.0f, 512.0f, 100.0f};
        const CBTTerrainECS::TerrainSkyVisibilityFrame out2 = bake.DeclareForConsumer(*rs2, frame2, in2);
        EXPECT_TRUE(HasPassNamed(frame2, "TerrainSkyVisibility.ClearNewMap"));
        EXPECT_TRUE(HasPassNamed(frame2, "TerrainSkyVisibility.Bake"));
        VerifyHorizonPhysicalTexture(*dev2, frame2, pools2.Persistent, 1u, out2);
        frame2.Execute();
        dev2->WaitForIdle();

        EXPECT_EQ(TerrainSkyVisibilityBakeTestAccess::LastDispatchedTaskCount(bake, 1u),
                  CBTTerrain::kTerrainHorizonLevels);
    }
}
