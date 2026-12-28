// Live GPU ray-query, compaction, self-hit, and toroidal scroll tests for GITerrainBlasRings.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "DDGIShippedKernel.h"
#include "Engine/Rendering/DDGISceneService.h"
#include "Engine/Rendering/GITerrainBlasRings.h"
#include "Engine/Rendering/GITraceSceneService.h"
#include "Engine/Rendering/GIWorldLightGrid.h"
#include "Engine/Rendering/GIWorldRadianceCache.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "EngineLogCapture.h"
#include "GITraceSceneTestAccess.h"
#include "Logger/Logger.h"
#include "Memory/AllocationCountScope.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "RayQueryTestDevice.h"
#include "RayQueryTestHarness.h"
#include "Rendering/Core/AccelerationStructure.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"

#ifdef __APPLE__
#include "MetalAccelerationStructures.h"
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace
{

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Rendering;
namespace RG = GameEngine::Rendering::RenderGraph;
using Mathematics::Matrix4x4;
using Mathematics::Vector3;
using Mathematics::Vector3Int;
using Mathematics::Vector4;
using Mathematics::WorldPosition;
using TerrainAccess = GITerrainBlasRingsTestAccess;
using TraceSceneAccess = GITraceSceneServiceTestAccess;

constexpr double kPi = 3.14159265358979323846;

void ExpectZeroVulkanValidationErrors(IDevice& device)
{
    if (device.GetAPI() == GraphicsAPI::Vulkan)
    {
        const ValidationStats stats = device.GetValidationStats();
        ASSERT_TRUE(stats.Enabled) << "Vulkan validation layer must be active";
        EXPECT_EQ(stats.ErrorCount, 0u) << "Vulkan validation reported errors";
    }
}

struct ScopedTerrainRayTestContext
{
    std::unique_ptr<IDevice> Device;
    std::unique_ptr<RenderServices> Services;
    std::unique_ptr<RG::RGResourcePool> Persistent;
    std::unique_ptr<RG::RGTransientPool> Transient;
    std::unique_ptr<RG::RGUploadRing> UploadRing;
    std::unique_ptr<RG::RGFrame> RgFrame;

    bool Init(std::string& skipReason)
    {
        Device = CreateRayQueryDevice(/*enableVulkanValidation=*/true);
        if (!Device)
        {
            skipReason = "No ray-query device available";
            return false;
        }
        if (Device->GetAPI() == GraphicsAPI::Vulkan && !Device->GetValidationStats().Enabled)
        {
            skipReason = "Vulkan validation layer unavailable";
            Device->Shutdown();
            Device.reset();
            return false;
        }
        Device->ResetValidationStats();
        Services = std::make_unique<RenderServices>();
        if (!Services->Initialize(Device.get()))
        {
            skipReason = "RenderServices initialization failed";
            return false;
        }
        Persistent = std::make_unique<RG::RGResourcePool>(Device.get());
        Transient = std::make_unique<RG::RGTransientPool>(Device.get());
        UploadRing = std::make_unique<RG::RGUploadRing>(Device.get(), 2u, 256u * 1024u);
        RgFrame = std::make_unique<RG::RGFrame>(Device.get(), Persistent.get(), Transient.get(), UploadRing.get());
        return true;
    }

    ~ScopedTerrainRayTestContext()
    {
        if (Device)
            Device->WaitForIdle();
        RgFrame.reset();
        UploadRing.reset();
        Transient.reset();
        Persistent.reset();
        if (Services)
        {
            Services->Shutdown();
            Services.reset();
        }
        if (Device)
        {
            Device->WaitForIdle();
            Device->Shutdown();
            Device.reset();
        }
    }
};

// Rolling ridge-and-valley heightfield for accuracy, compaction, and scroll tests.
double SampleRidgeValleyHeight(double worldX, double worldZ, void* /*userData*/)
{
    const double ridge = 18.0 * std::sin(worldX * 0.015) * std::cos(worldZ * 0.012);
    const double hills = 4.5 * std::cos(worldX * 0.045 + worldZ * 0.035);
    const double ripple = 0.75 * std::sin(worldX * 0.17) * std::sin(worldZ * 0.19);
    return 10.0 + ridge + hills + ripple;
}

// Lipschitz-bounded sinusoidal terrain (|dh/dx|, |dh/dz| <= 0.4, max slope ~29.5 deg, sag ~8 cm/cell)
// so upward rays steeper than 37 deg can hit terrain only via true facet self-intersection.
double SampleSelfHitAuditHeight(double worldX, double worldZ, void* /*userData*/)
{
    return 2.0 + 0.5 * (std::sin(0.8 * worldX) + std::cos(0.8 * worldZ));
}

double SampleFlatZeroHeight(double /*worldX*/, double /*worldZ*/, void* /*userData*/)
{
    return 0.0;
}

double SampleBoundedFlatHeight(double worldX, double worldZ, void* /*userData*/)
{
    if (worldX < 0.0 || worldX > 128.0 || worldZ < 0.0 || worldZ > 128.0)
        return std::numeric_limits<double>::quiet_NaN();
    return 5.0;
}

double SampleHighCurvatureSeamHeight(double worldX, double worldZ, void* /*userData*/)
{
    return 8.0 * std::sin(worldX * 0.5) * std::cos(worldZ * 0.5);
}

struct EditableTerrainState
{
    double BoostHeight = 0.0;
};

double SampleEditableTerrainHeight(double worldX, double worldZ, void* userData)
{
    const auto* state = static_cast<const EditableTerrainState*>(userData);
    double height = SampleRidgeValleyHeight(worldX, worldZ, nullptr);
    if (state && worldX >= 32.0 && worldX <= 96.0 && worldZ >= 32.0 && worldZ <= 96.0)
        height += state->BoostHeight;
    return height;
}

BufferHandle CreateFilledTestBuffer(IDevice& device, const void* data, uint64_t bytes, BufferUsage usage,
                                    BufferMemoryUsage memoryUsage, const char* debugName)
{
    BufferDesc desc{};
    desc.size = bytes;
    desc.usage = static_cast<uint32_t>(usage);
    desc.memoryUsage = memoryUsage;
    desc.debugName = debugName;
    const BufferHandle handle = device.CreateBuffer(desc);
    if (!handle.IsValid())
        return {};
    if (void* mapped = device.MapBuffer(handle))
    {
        if (data != nullptr)
            std::memcpy(mapped, data, static_cast<size_t>(bytes));
        else
            std::memset(mapped, 0, static_cast<size_t>(bytes));
        device.UnmapBuffer(handle);
    }
    return handle;
}

TextureHandle CreateZeroedSampledTexture(IDevice& device, TextureCreateFlags flags, uint32_t arrayLayers,
                                         const char* debugName)
{
    TextureDesc desc{};
    desc.width = 1u;
    desc.height = 1u;
    desc.depth = 1u;
    desc.mipLevels = 1u;
    desc.arrayLayers = arrayLayers;
    desc.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
    desc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource);
    desc.flags = flags;
    desc.initialState = ResourceState::ShaderResource;
    desc.debugName = debugName;
    return device.CreateTexture(desc);
}

Vector3 SampleSelfHitAuditNormal(double worldX, double worldZ)
{
    const double dhdx = 0.5 * 0.8 * std::cos(0.8 * worldX);
    const double dhdz = -0.5 * 0.8 * std::sin(0.8 * worldZ);
    const double invLen = 1.0 / std::sqrt(dhdx * dhdx + 1.0 + dhdz * dhdz);
    return Vector3(static_cast<float>(-dhdx * invLen), static_cast<float>(invLen), static_cast<float>(-dhdz * invLen));
}

Mesh MakeTestBoxQuadMesh(float halfExtent)
{
    Mesh mesh{};
    mesh.Name = "TerrainTestStaticQuad";
    mesh.PrimitiveTopology = MeshPrimitiveTopology::Triangles;

    Vertex v0{};
    v0.Position[0] = -halfExtent;
    v0.Position[1] = 0.0f;
    v0.Position[2] = -halfExtent;
    v0.Normal[1] = 1.0f;

    Vertex v1{};
    v1.Position[0] = halfExtent;
    v1.Position[1] = 0.0f;
    v1.Position[2] = -halfExtent;
    v1.Normal[1] = 1.0f;

    Vertex v2{};
    v2.Position[0] = halfExtent;
    v2.Position[1] = 0.0f;
    v2.Position[2] = halfExtent;
    v2.Normal[1] = 1.0f;

    Vertex v3{};
    v3.Position[0] = -halfExtent;
    v3.Position[1] = 0.0f;
    v3.Position[2] = halfExtent;
    v3.Normal[1] = 1.0f;

    mesh.Vertices = {v0, v1, v2, v3};
    mesh.Indices = {0u, 3u, 2u, 0u, 2u, 1u};
    return mesh;
}

GPUInstance MakeStaticMeshInstance(uint32_t meshIndex, const Vector3& localPos, float boundingRadius,
                                   const Vector3Int& sector)
{
    GPUInstance inst{};
    inst.transform = Matrix4x4::Identity();
    inst.transform[3][0] = localPos.x;
    inst.transform[3][1] = localPos.y;
    inst.transform[3][2] = localPos.z;
    inst.meshIndex = meshIndex;
    inst.materialIndex = 0u;
    inst.flags = kInstanceFlagCastsShadows;
    inst.boundingCenter = localPos;
    inst.boundingRadius = boundingRadius;
    PackSector(sector.x, sector.y, sector.z, inst.sectorPacked[0], inst.sectorPacked[1]);
    return inst;
}

void StepTerrainOnlyFrame(ScopedTerrainRayTestContext& ctx, SceneAccelerationStructureService& sceneAS,
                          GITerrainBlasRings& terrainRings, const GITerrainBlasRings::TickDesc& desc,
                          uint64_t& frameIndex, uint32_t* outPassCount = nullptr,
                          uint64_t* outTickAllocs = nullptr)
{
    sceneAS.BeginFrame();
    ctx.RgFrame->BeginFrame(frameIndex++);
    if (outTickAllocs != nullptr)
    {
        const Memory::AllocationCountScope allocScope(Memory::CountWindow::ThisThread);
        terrainRings.Tick(*ctx.RgFrame, desc);
        *outTickAllocs += allocScope.Count();
    }
    else
    {
        terrainRings.Tick(*ctx.RgFrame, desc);
    }
    sceneAS.ScheduleCompaction(*ctx.RgFrame);
    if (outPassCount != nullptr)
        *outPassCount = static_cast<uint32_t>(ctx.RgFrame->Graph().PassCount());
    ctx.RgFrame->Execute();
    terrainRings.OnFrameSubmittedRG(*ctx.RgFrame, ctx.Device->LastGraphicsSubmissionToken());
    ctx.Device->WaitForIdle();
}

void StepTerrainAndTraceSceneFrame(ScopedTerrainRayTestContext& ctx, SceneAccelerationStructureService& sceneAS,
                                   GITraceSceneService& traceScene, GITerrainBlasRings& terrainRings,
                                   const GPUScene& scene, const GITerrainBlasRings::TickDesc& terrainDesc,
                                   uint64_t& frameIndex)
{
    sceneAS.BeginFrame();
    traceScene.BeginFrame(1.0f);
    traceScene.SetTerrainBlasRings(&terrainRings);
    ctx.RgFrame->BeginFrame(frameIndex++);
    terrainRings.Tick(*ctx.RgFrame, terrainDesc);
    sceneAS.ScheduleCompaction(*ctx.RgFrame);

    GITraceSceneService::ViewpointTickDesc vp0{};
    vp0.ViewpointIndex = 0u;
    vp0.AnchorSector = terrainDesc.AnchorSector;
    vp0.AnyBlasBecameReady = sceneAS.BlasBecameReadyThisFrame();
    vp0.Instances = scene.GetInstances();
    traceScene.TickViewpoint(*ctx.RgFrame, vp0);

    ctx.RgFrame->Execute();
    terrainRings.OnFrameSubmittedRG(*ctx.RgFrame, ctx.Device->LastGraphicsSubmissionToken());
    ctx.Device->WaitForIdle();
}

struct TerrainWarmupStats
{
    bool Converged = false;
    uint64_t PeakLiveBytes = 0u;
    uint64_t PeakEffectiveBytes = 0u;
};

bool DriveTerrainUntilFullyCompacted(ScopedTerrainRayTestContext& ctx, SceneAccelerationStructureService& sceneAS,
                                     GITerrainBlasRings& terrainRings, const GITerrainBlasRings::TickDesc& desc,
                                     uint32_t expectedTiles, uint64_t& frameIndex, uint32_t maxFrames,
                                     TerrainWarmupStats* outStats = nullptr)
{
    TerrainWarmupStats localStats{};
    for (uint32_t step = 0u; step < maxFrames; ++step)
    {
        StepTerrainOnlyFrame(ctx, sceneAS, terrainRings, desc, frameIndex);
        localStats.PeakLiveBytes = std::max(localStats.PeakLiveBytes, terrainRings.GetTotalTerrainBlasBytes());
        localStats.PeakEffectiveBytes =
            std::max(localStats.PeakEffectiveBytes, TerrainAccess::ComputeEffectiveTerrainBlasBytes(terrainRings));
        if (terrainRings.GetLiveBlasCount() == expectedTiles &&
            TerrainAccess::GetReadyTileCount(terrainRings) == expectedTiles &&
            TerrainAccess::GetCompactedTileCount(terrainRings) == expectedTiles &&
            !TerrainAccess::HasQueuedBuilds(terrainRings) &&
            !TerrainAccess::IsRing0ShiftPending(terrainRings) &&
            TerrainAccess::GetInFlightCompactionCount(terrainRings) == 0u)
        {
            localStats.Converged = true;
            if (outStats != nullptr)
                *outStats = localStats;
            return true;
        }
    }
    if (outStats != nullptr)
        *outStats = localStats;
    return false;
}

double TileSpanMeters(const TerrainAccess::ActiveTileInfo& tile)
{
    return static_cast<double>(GITerrainBlasRings::kTileCellsPerSide) * tile.CellSizeMeters;
}

void VerifyTwoRingDisjointCoverage(const std::vector<TerrainAccess::ActiveTileInfo>& tiles, uint32_t expectedRing0,
                                   uint32_t expectedRing1)
{
    std::vector<TerrainAccess::ActiveTileInfo> ring0;
    std::vector<TerrainAccess::ActiveTileInfo> ring1;
    for (const TerrainAccess::ActiveTileInfo& tile : tiles)
    {
        if (tile.RingIndex == 0u)
            ring0.push_back(tile);
        else if (tile.RingIndex == 1u)
            ring1.push_back(tile);
        else
            ADD_FAILURE() << "Unexpected ring index " << tile.RingIndex;
    }

    EXPECT_EQ(ring0.size(), expectedRing0);
    EXPECT_EQ(ring1.size(), expectedRing1);

    // Every tile in Ring 0 and Ring 1 must be pairwise non-overlapping in world XZ.
    for (size_t i = 0u; i < tiles.size(); ++i)
    {
        const double spanA = TileSpanMeters(tiles[i]);
        const double minAx = static_cast<double>(tiles[i].TileX) * spanA;
        const double maxAx = minAx + spanA;
        const double minAz = static_cast<double>(tiles[i].TileZ) * spanA;
        const double maxAz = minAz + spanA;
        for (size_t j = i + 1u; j < tiles.size(); ++j)
        {
            const double spanB = TileSpanMeters(tiles[j]);
            const double minBx = static_cast<double>(tiles[j].TileX) * spanB;
            const double maxBx = minBx + spanB;
            const double minBz = static_cast<double>(tiles[j].TileZ) * spanB;
            const double maxBz = minBz + spanB;
            const bool overlapsX = (minAx < maxBx) && (minBx < maxAx);
            const bool overlapsZ = (minAz < maxBz) && (minBz < maxAz);
            EXPECT_FALSE(overlapsX && overlapsZ)
                << "Overlapping terrain tiles (" << tiles[i].RingIndex << ":" << tiles[i].TileX << ","
                << tiles[i].TileZ << ") and (" << tiles[j].RingIndex << ":" << tiles[j].TileX << "," << tiles[j].TileZ
                << ")";
        }
    }

    // Ring 0 covers 512x512 m^2; Ring 1 outer adds 12 * 256^2 = 786,432 m^2 (total 1,024^2 = 1,048,576 m^2).
    if (expectedRing0 == 16u && expectedRing1 == 12u)
    {
        double totalArea = 0.0;
        for (const TerrainAccess::ActiveTileInfo& tile : tiles)
        {
            const double span = TileSpanMeters(tile);
            totalArea += span * span;
        }
        const double expectedArea = 1024.0 * 1024.0 * ring0[0].CellSizeMeters * ring0[0].CellSizeMeters;
        EXPECT_NEAR(totalArea, expectedArea, 1.0);
    }
}

}  // namespace

// 1. Verifies exact tile geometry constants, 2-ring zero-overlap topology, customIndex encoding, and Class 0 gate.
TEST(GITerrainBlasRingsTests, GeometryRingTopologyAndClass0Gate)
{
    EXPECT_EQ(GITerrainBlasRings::kTileCellsPerSide, 128u);
    EXPECT_EQ(GITerrainBlasRings::kTileVertsPerSide, 129u);
    EXPECT_EQ(GITerrainBlasRings::kTileVertexCount, 16641u);
    EXPECT_EQ(GITerrainBlasRings::kTileVertexBufferBytes, 199692u);
    EXPECT_EQ(GITerrainBlasRings::kTileTriangleCount, 32768u);
    EXPECT_EQ(GITerrainBlasRings::kTileIndexCount, 98304u);
    EXPECT_EQ(GITerrainBlasRings::kTileIndexBufferBytes, 196608u);
    EXPECT_LE(GITerrainBlasRings::kMaxStagingSlots, 4u);
    EXPECT_LE(GITerrainBlasRings::kMaxStagingSlots * GITerrainBlasRings::kTileVertexBufferBytes,
              static_cast<uint64_t>(0.78 * 1024.0 * 1024.0));
    EXPECT_EQ(GITerrainBlasRings::kMaxTiles, 28u);
    EXPECT_EQ(GITerrainBlasRings::kMemoryCapBytes, 48ull * 1024ull * 1024ull);

    // CustomIndex tagging round-trip: terrain indices always carry 0x00FF0000; mesh indices do not.
    EXPECT_FALSE(IsGITerrainCustomIndex(0u));
    EXPECT_FALSE(IsGITerrainCustomIndex(65535u));
    const uint32_t encoded = GITerrainBlasRings::EncodeTileCustomIndex(1u, 11u);
    EXPECT_TRUE(IsGITerrainCustomIndex(encoded));
    EXPECT_EQ((encoded >> 8) & 0xFFu, 1u);
    EXPECT_EQ(encoded & 0xFFu, 11u);

    ScopedTerrainRayTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    IAccelerationStructureBackend* backend = sceneAS->GetBackend();
    ASSERT_NE(backend, nullptr);

    GITerrainBlasRings terrainRings;
    ASSERT_TRUE(terrainRings.Initialize(ctx.Device.get(), sceneAS));
    EXPECT_FALSE(terrainRings.IsClaimed());

    // Unclaimed tick (Class 0): allocates 0 B, builds 0 BLASes, declares 0 RG passes.
    GITerrainBlasRings::TickDesc desc{};
    desc.AnchorPositionWS = WorldPosition{0.0, 10.0, 0.0};
    desc.AnchorSector = ComputeRenderOriginSector(desc.AnchorPositionWS);
    desc.BaseCellSizeMeters = 1.0f;
    desc.SampleHeight = SampleRidgeValleyHeight;

    uint64_t frameIndex = 1u;
    uint32_t passCount = 99u;
    StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex, &passCount);
    EXPECT_EQ(passCount, 0u);
    EXPECT_EQ(terrainRings.GetLiveBlasCount(), 0u);
    EXPECT_EQ(terrainRings.GetTotalTerrainBlasBytes(), 0u);
    EXPECT_EQ(terrainRings.GetStagingBufferBytes(), 0u);
    EXPECT_EQ(terrainRings.GetSharedIndexBufferBytes(), 0u);
    EXPECT_TRUE(terrainRings.GetTlasRows().empty());

    // Topology check on 2-ring configuration (0 builds needed to inspect desired windows) at origin and 1,000 km.
    terrainRings.SetClaimed(true);
    desc.MaxBuildsPerFrame = 0u;
    StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex, &passCount);
    EXPECT_EQ(passCount, 0u);
    EXPECT_EQ(TerrainAccess::GetAllocatedStagingSlotCount(terrainRings), 4u);
    EXPECT_EQ(terrainRings.GetSharedIndexBufferBytes(), 196608u);
    EXPECT_EQ(terrainRings.GetStagingBufferBytes(), 4u * 199692u);
    VerifyTwoRingDisjointCoverage(TerrainAccess::GetDesiredTiles(terrainRings), 16u, 12u);

    desc.AnchorPositionWS = WorldPosition{1000200.0, 25.0, -500100.0};
    desc.AnchorSector = ComputeRenderOriginSector(desc.AnchorPositionWS);
    StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex, &passCount);
    VerifyTwoRingDisjointCoverage(TerrainAccess::GetDesiredTiles(terrainRings), 16u, 12u);

    terrainRings.Shutdown();
    EXPECT_EQ(terrainRings.GetLiveBlasCount(), 0u);
    EXPECT_EQ(terrainRings.GetStagingBufferBytes(), 0u);
    EXPECT_EQ(terrainRings.GetSharedIndexBufferBytes(), 0u);
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// 2. Live GPU build + compaction of all 28 tiles strictly under the 48 MiB VRAM ceiling with exact MB/tile logging.
TEST(GITerrainBlasRingsTests, LiveCompactionAndMemoryBudget)
{
    ScopedTerrainRayTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    IAccelerationStructureBackend* backend = sceneAS->GetBackend();
    ASSERT_NE(backend, nullptr);

    // Hold a channel so SceneAS never purges during multi-frame warmup.
    const TlasSlotHandle keepAliveChannel = sceneAS->AcquireTlasChannel("TerrainCompaction.KeepAlive");
    ASSERT_TRUE(keepAliveChannel.IsValid());

    GITerrainBlasRings terrainRings;
    ASSERT_TRUE(terrainRings.Initialize(ctx.Device.get(), sceneAS));
    terrainRings.SetClaimed(true);

    GITerrainBlasRings::TickDesc desc{};
    desc.AnchorPositionWS = WorldPosition{32.0, 12.0, -48.0};
    desc.AnchorSector = ComputeRenderOriginSector(desc.AnchorPositionWS);
    desc.BaseCellSizeMeters = 1.0f;
    desc.MaxBuildsPerFrame = 4u;
    desc.SampleHeight = SampleRidgeValleyHeight;

    uint64_t frameIndex = 1u;
    TerrainWarmupStats stats{};
    ASSERT_TRUE(DriveTerrainUntilFullyCompacted(ctx, *sceneAS, terrainRings, desc, GITerrainBlasRings::kMaxTiles,
                                                frameIndex, 160u, &stats))
        << "28-tile 2-ring configuration failed to build and compact within frame budget";

    const uint64_t totalBytes = terrainRings.GetTotalTerrainBlasBytes();
    const uint64_t uncompactedPerTile = TerrainAccess::GetLastUncompactedTileBytes(terrainRings);
    const uint64_t compactedPerTile = TerrainAccess::GetLastCompactedTileBytes(terrainRings);
    const uint64_t uncompactedEstimate = static_cast<uint64_t>(GITerrainBlasRings::kMaxTiles) * uncompactedPerTile;
    ASSERT_GT(uncompactedPerTile, 0u);
    ASSERT_GT(compactedPerTile, 0u);
    EXPECT_LT(compactedPerTile, uncompactedPerTile) << "compaction must shrink each 128x128 terrain tile BLAS";
    EXPECT_EQ(terrainRings.GetLiveBlasCount(), GITerrainBlasRings::kMaxTiles);
    EXPECT_EQ(TerrainAccess::GetCompactedTileCount(terrainRings), GITerrainBlasRings::kMaxTiles);
    EXPECT_EQ(TerrainAccess::GetUncompactedBlasBytes(terrainRings), 0u);
    EXPECT_EQ(TerrainAccess::GetCompactedBlasBytes(terrainRings), totalBytes);
    EXPECT_LE(totalBytes, GITerrainBlasRings::kMemoryCapBytes) << "28 compacted tiles must stay <= 48 MiB";
    EXPECT_LE(stats.PeakLiveBytes, GITerrainBlasRings::kMemoryCapBytes)
        << "warmup peak live must stay <= 48 MiB";
    EXPECT_LE(stats.PeakEffectiveBytes, GITerrainBlasRings::kMemoryCapBytes)
        << "warmup peak effective VRAM must stay <= 48 MiB";
    EXPECT_LT(totalBytes, uncompactedEstimate) << "28 compacted tiles must shrink significantly vs uncompacted";
    EXPECT_LE(terrainRings.GetStagingBufferBytes(), static_cast<uint64_t>(0.78 * 1024.0 * 1024.0));
    EXPECT_EQ(terrainRings.GetSharedIndexBufferBytes(), 196608u);

    const double mib = 1024.0 * 1024.0;
    const double mbPerTile = static_cast<double>(totalBytes) / (28.0 * mib);
    const double reductionPct =
        100.0 * (1.0 - static_cast<double>(totalBytes) / static_cast<double>(uncompactedEstimate));
    Logger::Log::Info(
        "GITerrainBlasRings (28 tiles): settled={:.2f} MiB ({:.3f} MiB/tile, {:.1f}% saved), "
        "peakLive={:.2f} MiB, peakEffective={:.2f} MiB, uncompacted={:.3f} MiB/tile",
        static_cast<double>(totalBytes) / mib, mbPerTile, reductionPct,
        static_cast<double>(stats.PeakLiveBytes) / mib, static_cast<double>(stats.PeakEffectiveBytes) / mib,
        static_cast<double>(uncompactedPerTile) / mib);
    RecordProperty("TotalBlasBytes", static_cast<int64_t>(totalBytes));
    RecordProperty("WarmupPeakLiveBytes", static_cast<int64_t>(stats.PeakLiveBytes));
    RecordProperty("WarmupPeakEffectiveBytes", static_cast<int64_t>(stats.PeakEffectiveBytes));
    RecordProperty("UncompactedTileBytes", static_cast<int64_t>(uncompactedPerTile));
    RecordProperty("CompactedMiBPerTile", std::to_string(mbPerTile));
    RecordProperty("CompactionReductionPct", std::to_string(reductionPct));

    // Steady-state frame declares 0 RG passes once all 28 tiles are compacted.
    uint32_t quietPassCount = 99u;
    StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex, &quietPassCount);
    EXPECT_EQ(quietPassCount, 0u);

    terrainRings.Shutdown();
    sceneAS->ReleaseTlasChannel(keepAliveChannel);
    for (uint32_t tick = 0u; tick <= IDevice::kMaxSupportedFramesInFlight + 2u; ++tick)
        backend->CollectGarbage();
    EXPECT_EQ(backend->GetLiveBlasCount(), 0u);
    EXPECT_EQ(backend->GetTotalBlasMemoryBytes(), 0u);
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// 3. Verifies live ray-query height accuracy (<= 1 tile texel), kGITraceMaskTerrain filtering,
// customIndex tagging, GITraceSceneService integration, and 1,000 km far-sector precision.
TEST(GITerrainBlasRingsTests, RayQueryAccuracyMaskFilteringAndFarSectorPrecision)
{
    if (!ShaderCompileService::IsCompilerAvailable())
        GTEST_SKIP() << "Shader compiler unavailable";

    ScopedTerrainRayTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    GPUScene& scene = *ctx.Services->GetGPUScene();
    const MeshGPUHandle quadMesh =
        ctx.Services->GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, MakeTestBoxQuadMesh(4.0f), true);
    const MeshGPUEntry* quadEntry = ctx.Services->GetMeshGPURegistry().Find(quadMesh);
    ASSERT_NE(quadEntry, nullptr);

    // Place a static floating platform at y = 80 m above origin to verify non-terrain mask isolation.
    const Vector3Int originSector{0, 0, 0};
    scene.AddInstance(MakeStaticMeshInstance(quadEntry->gpuMeshIndex, Vector3{0.0f, 80.0f, 0.0f}, 6.0f, originSector));
    scene.BeginFrame();

    auto& traceScene = ctx.Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(ctx.Device.get(), sceneAS, &scene, &ctx.Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "GI.TerrainAccuracy"));

    GITerrainBlasRings terrainRings;
    ASSERT_TRUE(terrainRings.Initialize(ctx.Device.get(), sceneAS));
    terrainRings.SetClaimed(true);

    GITerrainBlasRings::TickDesc desc{};
    desc.AnchorPositionWS = WorldPosition{0.0, 20.0, 0.0};
    desc.AnchorSector = originSector;
    desc.BaseCellSizeMeters = 1.0f;
    desc.MaxBuildsPerFrame = 4u;
    desc.SampleHeight = SampleRidgeValleyHeight;

    uint64_t frameIndex = 1u;
    for (uint32_t step = 0u; step < 160u; ++step)
    {
        StepTerrainAndTraceSceneFrame(ctx, *sceneAS, traceScene, terrainRings, scene, desc, frameIndex);
        if (sceneAS->IsBlasReady(quadEntry->gpuMeshIndex) && terrainRings.GetLiveBlasCount() == 28u &&
            TerrainAccess::GetCompactedTileCount(terrainRings) == 28u &&
            TraceSceneAccess::GetBuiltInstanceCount(traceScene, 0u) == 29u)
        {
            break;
        }
    }
    ASSERT_EQ(TerrainAccess::GetCompactedTileCount(terrainRings), 28u);
    ASSERT_EQ(TraceSceneAccess::GetBuiltInstanceCount(traceScene, 0u), 29u);

    // Mismatched terrain anchor sector must be skipped by GITraceSceneService rather than corrupting TLAS rows.
    {
        sceneAS->BeginFrame();
        traceScene.BeginFrame(1.0f);
        traceScene.SetTerrainBlasRings(&terrainRings);
        ctx.RgFrame->BeginFrame(frameIndex++);
        GITraceSceneService::ViewpointTickDesc mismatchVp{};
        mismatchVp.ViewpointIndex = 0u;
        mismatchVp.AnchorSector = Vector3Int{originSector.x + 5, originSector.y, originSector.z};
        mismatchVp.Instances = scene.GetInstances();
        traceScene.TickViewpoint(*ctx.RgFrame, mismatchVp);
        ctx.RgFrame->Execute();
        ctx.Device->WaitForIdle();
        EXPECT_EQ(TraceSceneAccess::GetBuiltInstanceCount(traceScene, 0u), 1u)
            << "mismatched terrain anchor sector must skip all terrain TLAS rows";

        // Restore matching origin TLAS rows for the ray-query accuracy audit below.
        StepTerrainAndTraceSceneFrame(ctx, *sceneAS, traceScene, terrainRings, scene, desc, frameIndex);
        ASSERT_EQ(TraceSceneAccess::GetBuiltInstanceCount(traceScene, 0u), 29u);
    }

    // Trace downward rays at Ring 0 ridge/valley points (cell=1m) and Ring 1 outer points (cell=2m).
    struct ProbePoint
    {
        double X;
        double Z;
        double TileCellSize;
        uint32_t ExpectedRing;
    };
    const std::array<ProbePoint, 6> probePoints{{
        {0.5, 0.5, 1.0, 0u},
        {95.3, -110.7, 1.0, 0u},
        {-180.25, 140.75, 1.0, 0u},
        {210.0, -210.0, 1.0, 0u},
        {350.5, 120.5, 2.0, 1u},
        {-400.0, -350.0, 2.0, 1u},
    }};

    constexpr uint32_t kRayCount = 13u;
    RayQueryTest::RayQueryHarness harness = RayQueryTest::CreateMaskedRayQueryHarness(
        *ctx.Device, kRayCount, "GITerrainMaskRay", "gi-terrain-mask-ray.comp", "gi-terrain-mask-spv");

    std::vector<RayQueryTest::MaskedRayInputGPU> rays;
    rays.reserve(kRayCount);
    constexpr float kRayStartY = 120.0f;
    // Rays 0..5: terrain mask (0x20) aimed down at terrain points.
    for (const ProbePoint& pt : probePoints)
    {
        rays.push_back(RayQueryTest::MaskedRayInputGPU{Vector3{static_cast<float>(pt.X), kRayStartY,
                                                               static_cast<float>(pt.Z)},
                                                       0.01f, Vector3{0.0f, -1.0f, 0.0f}, 300.0f, kGITraceMaskTerrain,
                                                       0u, 0u, 0u});
    }
    // Rays 6..11: non-terrain mask (~0x20 & 0x3F = 0x1F) aimed below the floating quad at terrain -> must miss!
    for (const ProbePoint& pt : probePoints)
    {
        rays.push_back(RayQueryTest::MaskedRayInputGPU{Vector3{static_cast<float>(pt.X), 60.0f,
                                                               static_cast<float>(pt.Z)},
                                                       0.01f, Vector3{0.0f, -1.0f, 0.0f}, 200.0f,
                                                       static_cast<uint32_t>(~kGITraceMaskTerrain & 0x3Fu), 0u, 0u, 0u});
    }
    // Ray 12: non-terrain mask aimed at the static mesh at y = 80 m -> must hit static mesh (non-terrain customIndex).
    rays.push_back(RayQueryTest::MaskedRayInputGPU{Vector3{0.0f, 100.0f, 0.0f}, 0.01f, Vector3{0.0f, -1.0f, 0.0f},
                                                   200.0f, static_cast<uint32_t>(~kGITraceMaskTerrain & 0x3Fu), 0u, 0u,
                                                   0u});

    const std::vector<RayQueryTest::RayOutputGPU> hits =
        RayQueryTest::TraceMaskedRays(*ctx.Device, harness, traceScene.GetTlasSlot(0u), rays, "GITerrainMaskRay.Set");
    ASSERT_EQ(hits.size(), kRayCount);

    double maxHeightError = 0.0;
    for (size_t i = 0u; i < probePoints.size(); ++i)
    {
        EXPECT_EQ(hits[i].Hit, 1u) << "terrain-masked ray " << i << " must hit terrain";
        EXPECT_TRUE(IsGITerrainCustomIndex(hits[i].CustomIndex))
            << "terrain hit " << i << " must carry kGITerrainCustomIndexTag (0x00FF0000)";
        EXPECT_EQ((hits[i].CustomIndex >> 8) & 0xFFu, probePoints[i].ExpectedRing)
            << "terrain hit " << i << " ring index mismatch";
        EXPECT_LT(hits[i].CustomIndex & 0xFFu, GITerrainBlasRings::kRingSlotsPerRing);

        const double hitY = static_cast<double>(kRayStartY) - static_cast<double>(hits[i].HitT);
        const double expectedY = SampleRidgeValleyHeight(probePoints[i].X, probePoints[i].Z, nullptr);
        const double absErr = std::fabs(hitY - expectedY);
        maxHeightError = std::max(maxHeightError, absErr);
        EXPECT_LE(absErr, probePoints[i].TileCellSize)
            << "terrain ray " << i << " hitY=" << hitY << " vs analytic=" << expectedY
            << " exceeds 1 tile texel (" << probePoints[i].TileCellSize << " m)";

        EXPECT_EQ(hits[i + probePoints.size()].Hit, 0u)
            << "non-terrain mask (0x1F) ray " << i << " must miss terrain completely";
    }

    EXPECT_EQ(hits[12].Hit, 1u) << "non-terrain mask must still hit static mesh";
    EXPECT_FALSE(IsGITerrainCustomIndex(hits[12].CustomIndex));
    EXPECT_NEAR(100.0f - hits[12].HitT, 80.0f, 0.05f);
    RecordProperty("OriginMaxHeightErrorMeters", std::to_string(maxHeightError));

    // Anchor-relative precision at 1,000 km: verify hit heights stay within <= 1 tile texel!
    const WorldPosition farAnchor{1000100.0, 20.0, -500080.0};
    const Vector3Int farSector = ComputeRenderOriginSector(farAnchor);
    ASSERT_NE(farSector, originSector);

    desc.AnchorPositionWS = farAnchor;
    desc.AnchorSector = farSector;
    for (uint32_t step = 0u; step < 160u; ++step)
    {
        StepTerrainAndTraceSceneFrame(ctx, *sceneAS, traceScene, terrainRings, scene, desc, frameIndex);
        if (terrainRings.GetLiveBlasCount() == 28u && TerrainAccess::GetCompactedTileCount(terrainRings) == 28u &&
            TraceSceneAccess::GetBuiltInstanceCount(traceScene, 0u) == 28u)
        {
            break;
        }
    }
    ASSERT_EQ(TerrainAccess::GetCompactedTileCount(terrainRings), 28u);
    ASSERT_EQ(TraceSceneAccess::GetBuiltInstanceCount(traceScene, 0u), 28u);

    const WorldPosition farSectorOrigin = WorldPosition::FromSector(farSector, Vector3{0.0f, 0.0f, 0.0f});
    std::vector<RayQueryTest::MaskedRayInputGPU> farRays;
    const std::array<WorldPosition, 4> farTestPoints{{
        {farAnchor.X + 0.5, 0.0, farAnchor.Z + 0.5},
        {farAnchor.X + 64.25, 0.0, farAnchor.Z - 48.75},
        {farAnchor.X - 90.0, 0.0, farAnchor.Z + 72.0},
        {farAnchor.X + 115.5, 0.0, farAnchor.Z + 100.25},
    }};
    for (const WorldPosition& wp : farTestPoints)
    {
        const float relX = static_cast<float>(wp.X - farSectorOrigin.X);
        const float relZ = static_cast<float>(wp.Z - farSectorOrigin.Z);
        farRays.push_back(RayQueryTest::MaskedRayInputGPU{Vector3{relX, kRayStartY, relZ}, 0.01f,
                                                          Vector3{0.0f, -1.0f, 0.0f}, 300.0f, kGITraceMaskTerrain, 0u,
                                                          0u, 0u});
    }

    const std::vector<RayQueryTest::RayOutputGPU> farHits = RayQueryTest::TraceMaskedRays(
        *ctx.Device, harness, traceScene.GetTlasSlot(0u), farRays, "GITerrainFarRay.Set");
    ASSERT_EQ(farHits.size(), farTestPoints.size());
    double farMaxErr = 0.0;
    for (size_t i = 0u; i < farTestPoints.size(); ++i)
    {
        EXPECT_EQ(farHits[i].Hit, 1u) << "1,000 km terrain ray " << i << " must hit";
        EXPECT_TRUE(IsGITerrainCustomIndex(farHits[i].CustomIndex));
        const double hitY = static_cast<double>(kRayStartY) - static_cast<double>(farHits[i].HitT);
        const double expectedY = SampleRidgeValleyHeight(farTestPoints[i].X, farTestPoints[i].Z, nullptr);
        const double absErr = std::fabs(hitY - expectedY);
        farMaxErr = std::max(farMaxErr, absErr);
        EXPECT_LE(absErr, 1.0) << "1,000 km ray " << i << " error " << absErr << " exceeds 1 tile texel";
    }
    Logger::Log::Info("GITerrainBlasRings accuracy: origin maxErr={:.4f} m, 1000km maxErr={:.4f} m", maxHeightError,
                      farMaxErr);
    RecordProperty("Far1000KmMaxHeightErrorMeters", std::to_string(farMaxErr));

    // Bounded footprint + NaN-returning sampler must build only overlapping tiles and never fabricate ghost planes.
    GITerrainBlasRings boundedRings;
    ASSERT_TRUE(boundedRings.Initialize(ctx.Device.get(), sceneAS));
    boundedRings.SetClaimed(true);
    GITerrainBlasRings::TickDesc boundedDesc{};
    boundedDesc.AnchorPositionWS = WorldPosition{64.0, 10.0, 64.0};
    boundedDesc.AnchorSector = originSector;
    boundedDesc.FootprintBounds = GITerrainFootprintBounds{0.0, 0.0, 128.0, 128.0, true};
    boundedDesc.BaseCellSizeMeters = 1.0f;
    boundedDesc.MaxBuildsPerFrame = 4u;
    boundedDesc.SampleHeight = &SampleBoundedFlatHeight;

    for (uint32_t step = 0u; step < 8u; ++step)
        StepTerrainAndTraceSceneFrame(ctx, *sceneAS, traceScene, boundedRings, scene, boundedDesc, frameIndex);
    EXPECT_EQ(boundedRings.GetLiveBlasCount(), 1u) << "only the single tile overlapping [0, 128]^2 must build";

    const std::vector<RayQueryTest::MaskedRayInputGPU> boundRays{
        RayQueryTest::MaskedRayInputGPU{Vector3{64.0f, 50.0f, 64.0f}, 0.01f, Vector3{0.0f, -1.0f, 0.0f}, 200.0f,
                                        kGITraceMaskTerrain, 0u, 0u, 0u},
        RayQueryTest::MaskedRayInputGPU{Vector3{-32.0f, 50.0f, 64.0f}, 0.01f, Vector3{0.0f, -1.0f, 0.0f}, 200.0f,
                                        kGITraceMaskTerrain, 0u, 0u, 0u},
        RayQueryTest::MaskedRayInputGPU{Vector3{160.0f, 50.0f, 64.0f}, 0.01f, Vector3{0.0f, -1.0f, 0.0f}, 200.0f,
                                        kGITraceMaskTerrain, 0u, 0u, 0u},
    };
    const std::vector<RayQueryTest::RayOutputGPU> boundHits = RayQueryTest::TraceMaskedRays(
        *ctx.Device, harness, traceScene.GetTlasSlot(0u), boundRays, "GITerrainBoundedRay.Set");
    ASSERT_EQ(boundHits.size(), 3u);
    EXPECT_EQ(boundHits[0].Hit, 1u) << "ray inside finite terrain footprint must hit";
    EXPECT_NEAR(50.0f - boundHits[0].HitT, 5.0f, 0.1f);
    EXPECT_EQ(boundHits[1].Hit, 0u) << "ray outside -X footprint edge must miss without ghost geometry";
    EXPECT_EQ(boundHits[2].Hit, 0u) << "ray outside +X footprint edge must miss without ghost geometry";
    boundedRings.Shutdown();

    RayQueryTest::DestroyRayQueryHarness(*ctx.Device, harness);
    terrainRings.Shutdown();
    traceScene.Shutdown();
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// 4. Audits self-hit rate from analytic terrain surface points with 0 offset vs 1-tile-texel geometric-normal offset.
TEST(GITerrainBlasRingsTests, OneTexelNormalOffsetSelfHitAudit)
{
    if (!ShaderCompileService::IsCompilerAvailable())
        GTEST_SKIP() << "Shader compiler unavailable";

    ScopedTerrainRayTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    GPUScene& scene = *ctx.Services->GetGPUScene();
    auto& traceScene = ctx.Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(ctx.Device.get(), sceneAS, &scene, &ctx.Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "GI.TerrainSelfHitAudit"));

    GITerrainBlasRings terrainRings;
    ASSERT_TRUE(terrainRings.Initialize(ctx.Device.get(), sceneAS));
    terrainRings.SetClaimed(true);

    constexpr float kTileCellSize = 1.0f;
    GITerrainBlasRings::TickDesc desc{};
    desc.AnchorPositionWS = WorldPosition{0.0, 2.0, 0.0};
    desc.AnchorSector = Vector3Int{0, 0, 0};
    desc.BaseCellSizeMeters = kTileCellSize;
    desc.MaxBuildsPerFrame = 4u;
    desc.SampleHeight = SampleSelfHitAuditHeight;

    uint64_t frameIndex = 1u;
    for (uint32_t step = 0u; step < 160u; ++step)
    {
        StepTerrainAndTraceSceneFrame(ctx, *sceneAS, traceScene, terrainRings, scene, desc, frameIndex);
        if (terrainRings.GetLiveBlasCount() == 28u && TerrainAccess::GetCompactedTileCount(terrainRings) == 28u &&
            TraceSceneAccess::GetBuiltInstanceCount(traceScene, 0u) == 28u)
        {
            break;
        }
    }
    ASSERT_EQ(TerrainAccess::GetCompactedTileCount(terrainRings), 28u);
    ASSERT_EQ(TraceSceneAccess::GetBuiltInstanceCount(traceScene, 0u), 28u);

    // Sample 64 mid-cell points across concave troughs and convex crests, 8 upward rays steeper than max slope.
    constexpr uint32_t kPointGridSide = 8u;
    constexpr uint32_t kDirsPerPoint = 8u;
    constexpr uint32_t kTotalRays = kPointGridSide * kPointGridSide * kDirsPerPoint;

    std::array<Vector3, kDirsPerPoint> hemisphereDirs{};
    for (uint32_t d = 0u; d < kDirsPerPoint; ++d)
    {
        const double azimuth = (2.0 * kPi * static_cast<double>(d)) / static_cast<double>(kDirsPerPoint);
        // Elevation ~45 deg (dir.y = 0.707) > max analytic terrain slope (~29.5 deg): any hit is a pure facet self-hit.
        const double elevRad = 0.25 * kPi;
        const double cosE = std::cos(elevRad);
        hemisphereDirs[d] = Vector3(static_cast<float>(cosE * std::cos(azimuth)), static_cast<float>(std::sin(elevRad)),
                                    static_cast<float>(cosE * std::sin(azimuth)));
    }

    std::vector<RayQueryTest::MaskedRayInputGPU> zeroOffsetRays;
    std::vector<RayQueryTest::MaskedRayInputGPU> oneTexelOffsetRays;
    zeroOffsetRays.reserve(kTotalRays);
    oneTexelOffsetRays.reserve(kTotalRays);

    for (uint32_t iz = 0u; iz < kPointGridSide; ++iz)
    {
        for (uint32_t ix = 0u; ix < kPointGridSide; ++ix)
        {
            // Mid-cell coordinates (k + 0.5) maximize concave chord sag between piecewise-linear tile facets.
            const double wx = -16.5 + static_cast<double>(ix) * 4.0;
            const double wz = -16.5 + static_cast<double>(iz) * 4.0;
            const double wy = SampleSelfHitAuditHeight(wx, wz, nullptr);
            const Vector3 surfacePos(static_cast<float>(wx), static_cast<float>(wy), static_cast<float>(wz));
            const Vector3 normal = SampleSelfHitAuditNormal(wx, wz);
            const Vector3 offsetPos(surfacePos.x + kTileCellSize * normal.x, surfacePos.y + kTileCellSize * normal.y,
                                    surfacePos.z + kTileCellSize * normal.z);

            for (const Vector3& dir : hemisphereDirs)
            {
                zeroOffsetRays.push_back(
                    RayQueryTest::MaskedRayInputGPU{surfacePos, 1.0e-4f, dir, 200.0f, kGITraceMaskTerrain, 0u, 0u, 0u});
                oneTexelOffsetRays.push_back(
                    RayQueryTest::MaskedRayInputGPU{offsetPos, 1.0e-3f, dir, 200.0f, kGITraceMaskTerrain, 0u, 0u, 0u});
            }
        }
    }

    RayQueryTest::RayQueryHarness harness = RayQueryTest::CreateMaskedRayQueryHarness(
        *ctx.Device, kTotalRays, "GITerrainSelfHit", "gi-terrain-selfhit.comp", "gi-terrain-selfhit-spv");

    const std::vector<RayQueryTest::RayOutputGPU> zeroHits = RayQueryTest::TraceMaskedRays(
        *ctx.Device, harness, traceScene.GetTlasSlot(0u), zeroOffsetRays, "GITerrainSelfHit.Zero");
    const std::vector<RayQueryTest::RayOutputGPU> oneTexelHits = RayQueryTest::TraceMaskedRays(
        *ctx.Device, harness, traceScene.GetTlasSlot(0u), oneTexelOffsetRays, "GITerrainSelfHit.OneTexel");

    uint32_t zeroSelfHits = 0u;
    uint32_t oneTexelSelfHits = 0u;
    for (uint32_t i = 0u; i < kTotalRays; ++i)
    {
        if (zeroHits[i].Hit != 0u)
            ++zeroSelfHits;
        if (oneTexelHits[i].Hit != 0u)
            ++oneTexelSelfHits;
    }

    const double zeroRatePct = 100.0 * static_cast<double>(zeroSelfHits) / static_cast<double>(kTotalRays);
    const double oneTexelRatePct = 100.0 * static_cast<double>(oneTexelSelfHits) / static_cast<double>(kTotalRays);
    Logger::Log::Info("GITerrainBlasRings self-hit audit ({} rays): 0-offset={}/{} ({:.2f}%), 1-texel-normal={}/{} ({:.2f}%)",
                      kTotalRays, zeroSelfHits, kTotalRays, zeroRatePct, oneTexelSelfHits, kTotalRays, oneTexelRatePct);
    RecordProperty("SelfHitAuditTotalRays", static_cast<int64_t>(kTotalRays));
    RecordProperty("SelfHitsZeroOffset", static_cast<int64_t>(zeroSelfHits));
    RecordProperty("SelfHitRateZeroOffsetPct", std::to_string(zeroRatePct));
    RecordProperty("SelfHitsOneTexelOffset", static_cast<int64_t>(oneTexelSelfHits));
    RecordProperty("SelfHitRateOneTexelOffsetPct", std::to_string(oneTexelRatePct));

    EXPECT_GT(zeroSelfHits, 0u) << "unbiased analytic surface rays in concave valleys must exhibit facet self-hits";
    EXPECT_EQ(oneTexelSelfHits, 0u) << "1-tile-texel geometric-normal offset must eliminate all terrain self-hits";

    RayQueryTest::DestroyRayQueryHarness(*ctx.Device, harness);
    terrainRings.Shutdown();
    traceScene.Shutdown();
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// 5. Toroidal scroll endurance (>64 tile crossings, >100 BLAS create/destroy cycles), slot reuse,
// OnDeviceRebuilt reset, and clean Shutdown with zero leaked BLAS handles or validation errors.
TEST(GITerrainBlasRingsTests, ToroidalScrollEnduranceSlotReuseAndDeviceRebuild)
{
    ScopedTerrainRayTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    IAccelerationStructureBackend* backend = sceneAS->GetBackend();
    ASSERT_NE(backend, nullptr);

    const TlasSlotHandle keepAliveChannel = sceneAS->AcquireTlasChannel("TerrainScrollEndurance.KeepAlive");
    ASSERT_TRUE(keepAliveChannel.IsValid());

    GITerrainBlasRings terrainRings;
    ASSERT_TRUE(terrainRings.Initialize(ctx.Device.get(), sceneAS));
    terrainRings.SetClaimed(true);

    GITerrainBlasRings::TickDesc desc{};
    desc.AnchorPositionWS = WorldPosition{0.0, 15.0, 0.0};
    desc.AnchorSector = ComputeRenderOriginSector(desc.AnchorPositionWS);
    desc.BaseCellSizeMeters = 1.0f;
    desc.MaxBuildsPerFrame = 4u;
    desc.SampleHeight = SampleRidgeValleyHeight;

    uint64_t frameIndex = 1u;
    TerrainWarmupStats initialStats{};
    ASSERT_TRUE(DriveTerrainUntilFullyCompacted(ctx, *sceneAS, terrainRings, desc, 28u, frameIndex, 160u, &initialStats));

    // Steady-state tick after warmup must perform zero heap allocations on this thread.
    uint64_t steadyTickAllocs = 0u;
    StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex, nullptr, &steadyTickAllocs);
    RecordProperty("SteadyTickAllocs", static_cast<int64_t>(steadyTickAllocs));
    EXPECT_EQ(steadyTickAllocs, 0u) << "steady GITerrainBlasRings::Tick must allocate 0 heap blocks";

    // Scroll across 34 Ring-1 steps (= 68 Ring-0 tile crossings, >200 BLAS create/destroy cycles).
    uint32_t peakLiveBlasCount = terrainRings.GetLiveBlasCount();
    uint64_t peakTerrainBlasBytes = std::max(initialStats.PeakLiveBytes, terrainRings.GetTotalTerrainBlasBytes());
    uint64_t peakEffectiveBlasBytes =
        std::max(initialStats.PeakEffectiveBytes, TerrainAccess::ComputeEffectiveTerrainBlasBytes(terrainRings));
    uint64_t liveGpuScrollTickAllocs = 0u;
    for (uint32_t step = 1u; step <= 34u; ++step)
    {
        const double xMeters = static_cast<double>(step) * 256.0;
        const double zMeters = static_cast<double>(step / 4u) * 256.0;
        desc.AnchorPositionWS = WorldPosition{xMeters, 15.0, zMeters};
        desc.AnchorSector = ComputeRenderOriginSector(desc.AnchorPositionWS);

        // Build newly exposed tiles over 2 frames per scroll step while compaction progresses asynchronously.
        for (uint32_t sub = 0u; sub < 2u; ++sub)
        {
            StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex, nullptr, &liveGpuScrollTickAllocs);
            ASSERT_LE(terrainRings.GetLiveBlasCount(), GITerrainBlasRings::kMaxTiles)
                << "live BLAS count exceeded 28-tile cap at scroll step " << step;
            ASSERT_LE(terrainRings.GetStagingBufferBytes(), static_cast<uint64_t>(0.78 * 1024.0 * 1024.0));
            peakLiveBlasCount = std::max(peakLiveBlasCount, terrainRings.GetLiveBlasCount());
            peakTerrainBlasBytes = std::max(peakTerrainBlasBytes, terrainRings.GetTotalTerrainBlasBytes());
            peakEffectiveBlasBytes =
                std::max(peakEffectiveBlasBytes, TerrainAccess::ComputeEffectiveTerrainBlasBytes(terrainRings));
        }
    }
    RecordProperty("LiveGpuScrollTickAllocs", static_cast<int64_t>(liveGpuScrollTickAllocs));

    // Settle at final scrolled anchor and verify full 28-tile compaction within 48 MiB.
    TerrainWarmupStats finalStats{};
    ASSERT_TRUE(DriveTerrainUntilFullyCompacted(ctx, *sceneAS, terrainRings, desc, 28u, frameIndex, 160u, &finalStats));

    // Post-warmup live-GPU scroll reconcile (eviction + window update + TLAS row rebuild, without driver BLAS creation)
    // must allocate zero heap blocks on this thread.
    {
        GITerrainBlasRings::TickDesc reconcileDesc = desc;
        reconcileDesc.MaxBuildsPerFrame = 0u;
        reconcileDesc.AnchorPositionWS =
            WorldPosition{desc.AnchorPositionWS.X + 256.0, 15.0, desc.AnchorPositionWS.Z};
        reconcileDesc.AnchorSector = ComputeRenderOriginSector(reconcileDesc.AnchorPositionWS);
        uint64_t scrollReconcileAllocs = 0u;
        StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, reconcileDesc, frameIndex, nullptr, &scrollReconcileAllocs);
        RecordProperty("ScrollReconcileTickAllocs", static_cast<int64_t>(scrollReconcileAllocs));
        EXPECT_EQ(scrollReconcileAllocs, 0u)
            << "scroll window reconciliation and TLAS rebuild must allocate 0 heap blocks";

        // Restore final scrolled anchor and re-settle before endurance counters and Metal slot-pool checks.
        ASSERT_TRUE(
            DriveTerrainUntilFullyCompacted(ctx, *sceneAS, terrainRings, desc, 28u, frameIndex, 160u, &finalStats));
    }
    peakTerrainBlasBytes = std::max(peakTerrainBlasBytes, finalStats.PeakLiveBytes);
    peakEffectiveBlasBytes = std::max(peakEffectiveBlasBytes, finalStats.PeakEffectiveBytes);
    const uint64_t finalSettledBytes = terrainRings.GetTotalTerrainBlasBytes();
    const uint64_t totalCreates = TerrainAccess::GetTotalBlasCreateCount(terrainRings);
    const uint64_t totalDestroys = TerrainAccess::GetTotalBlasDestroyCount(terrainRings);

    EXPECT_LE(peakLiveBlasCount, GITerrainBlasRings::kMaxTiles);
    EXPECT_EQ(terrainRings.GetLiveBlasCount(), GITerrainBlasRings::kMaxTiles);
    EXPECT_LE(peakTerrainBlasBytes, GITerrainBlasRings::kMemoryCapBytes)
        << "peak live terrain BLAS VRAM during scroll must stay <= 48 MiB";
    EXPECT_LE(peakEffectiveBlasBytes, GITerrainBlasRings::kMemoryCapBytes)
        << "peak effective terrain BLAS VRAM during scroll must stay <= 48 MiB";
    EXPECT_LE(finalSettledBytes, GITerrainBlasRings::kMemoryCapBytes);
    EXPECT_GT(totalCreates, 100u);
    EXPECT_GT(totalDestroys, 100u);
    EXPECT_EQ(totalCreates - totalDestroys, static_cast<uint64_t>(terrainRings.GetLiveBlasCount()));

    // Drain backend deferred destruction and verify Metal generational slot pool stayed bounded.
    for (uint32_t tick = 0u; tick <= IDevice::kMaxSupportedFramesInFlight + 2u; ++tick)
        backend->CollectGarbage();
    EXPECT_EQ(backend->GetLiveBlasCount(), 28u);

#ifdef __APPLE__
    if (ctx.Device->GetAPI() == GraphicsAPI::Metal)
    {
        const auto* metalBackend = static_cast<const MetalAccelerationStructures*>(backend);
        const uint32_t slotPoolSize = metalBackend->GetBlasSlotPoolSize();
        Logger::Log::Info("GITerrainBlasRings Metal endurance: creates={}, destroys={}, live={}, slotPoolSize={}",
                          totalCreates, totalDestroys, terrainRings.GetLiveBlasCount(), slotPoolSize);
        RecordProperty("MetalBlasSlotPoolSize", static_cast<int64_t>(slotPoolSize));
        EXPECT_LT(slotPoolSize, static_cast<uint32_t>(totalCreates / 2u))
            << "Metal generational BLAS slot pool must reuse slots across scroll evictions";
    }
#endif

    Logger::Log::Info(
        "GITerrainBlasRings endurance: creates={}, destroys={}, peakLive={}, peakLiveMiB={:.2f}, "
        "peakEffectiveMiB={:.2f}, settledMiB={:.2f}",
        totalCreates, totalDestroys, peakLiveBlasCount,
        static_cast<double>(peakTerrainBlasBytes) / (1024.0 * 1024.0),
        static_cast<double>(peakEffectiveBlasBytes) / (1024.0 * 1024.0),
        static_cast<double>(finalSettledBytes) / (1024.0 * 1024.0));
    RecordProperty("EnduranceTotalBlasCreates", static_cast<int64_t>(totalCreates));
    RecordProperty("EnduranceTotalBlasDestroys", static_cast<int64_t>(totalDestroys));
    RecordProperty("EndurancePeakLiveBlasBytes", static_cast<int64_t>(peakTerrainBlasBytes));
    RecordProperty("EndurancePeakEffectiveBlasBytes", static_cast<int64_t>(peakEffectiveBlasBytes));
    RecordProperty("EnduranceSettledBlasBytes", static_cast<int64_t>(finalSettledBytes));

    // Simulate in-place device rebuild: wipe backend AS pool, then invoke OnDeviceRebuilt while live tiles exist.
    ASSERT_GT(terrainRings.GetLiveBlasCount(), 0u);
    ASSERT_GT(terrainRings.GetTotalTerrainBlasBytes(), 0u);
    ASSERT_GT(terrainRings.GetStagingBufferBytes(), 0u);
    ASSERT_GT(terrainRings.GetSharedIndexBufferBytes(), 0u);

    sceneAS->ReleaseTlasChannel(keepAliveChannel);
    EXPECT_GT(backend->ReleaseAllStructures(), 0u);
    terrainRings.OnDeviceRebuilt(ctx.Device.get());
    EXPECT_EQ(terrainRings.GetLiveBlasCount(), 0u);
    EXPECT_EQ(terrainRings.GetTotalTerrainBlasBytes(), 0u);
    EXPECT_EQ(terrainRings.GetStagingBufferBytes(), 0u);
    EXPECT_EQ(terrainRings.GetSharedIndexBufferBytes(), 0u);
    EXPECT_EQ(TerrainAccess::GetTotalBlasCreateCount(terrainRings), 0u);
    EXPECT_EQ(TerrainAccess::GetTotalBlasDestroyCount(terrainRings), 0u);
    EXPECT_EQ(TerrainAccess::GetTotalTileBuildCount(terrainRings), 0u);
    EXPECT_TRUE(terrainRings.IsClaimed());

    // Rebuilding after OnDeviceRebuilt must recreate shared IB, staging ring, and tile BLASes cleanly.
    const TlasSlotHandle postRebuildChannel = sceneAS->AcquireTlasChannel("TerrainScrollEndurance.PostRebuild");
    ASSERT_TRUE(postRebuildChannel.IsValid());
    StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
    StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
    EXPECT_GT(terrainRings.GetLiveBlasCount(), 0u);
    EXPECT_EQ(terrainRings.GetSharedIndexBufferBytes(), 196608u);
    EXPECT_EQ(terrainRings.GetStagingBufferBytes(), 4u * 199692u);
    EXPECT_FALSE(terrainRings.GetTlasRows().empty());

    // Clean Shutdown tears down all BLASes and staging/IB buffers with 0 leaks.
    terrainRings.Shutdown();
    EXPECT_EQ(terrainRings.GetLiveBlasCount(), 0u);
    EXPECT_EQ(terrainRings.GetTotalTerrainBlasBytes(), 0u);
    EXPECT_EQ(terrainRings.GetStagingBufferBytes(), 0u);
    EXPECT_EQ(terrainRings.GetSharedIndexBufferBytes(), 0u);
    EXPECT_EQ(TerrainAccess::GetRetiredBufferCount(terrainRings), 0u);

    sceneAS->ReleaseTlasChannel(postRebuildChannel);
    for (uint32_t tick = 0u; tick <= IDevice::kMaxSupportedFramesInFlight + 2u; ++tick)
        backend->CollectGarbage();
    EXPECT_EQ(backend->GetLiveBlasCount(), 0u);
    EXPECT_EQ(backend->GetTotalBlasMemoryBytes(), 0u);
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// 6. Real ddgi_trace_hw.shaderpkg dispatch against terrain-only TLAS: sunlit front-face hits produce positive NEE
// radiance without touching ge_ddgiInstances, while buried back-face hits return zero radiance.
TEST(GITerrainBlasRingsTests, DdgiTraceHwShadesFrontFaceTerrainAndBlacksBackFace)
{
    ScopedTerrainRayTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    DDGIShippedKernel traceKernel{};
    std::string kernelError;
    if (!LoadDDGIShippedKernel(*ctx.Device, "ddgi_trace_hw", traceKernel, kernelError))
        GTEST_SKIP() << "ddgi_trace_hw shader package unavailable: " << kernelError;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    GPUScene& scene = *ctx.Services->GetGPUScene();
    scene.BeginFrame();

    auto& traceScene = ctx.Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(ctx.Device.get(), sceneAS, &scene, &ctx.Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "GI.TerrainTraceHwShade"));

    GITerrainBlasRings terrainRings;
    ASSERT_TRUE(terrainRings.Initialize(ctx.Device.get(), sceneAS));
    terrainRings.SetClaimed(true);

    GITerrainBlasRings::TickDesc desc{};
    desc.AnchorPositionWS = WorldPosition{64.0, 2.0, 64.0};
    desc.AnchorSector = Vector3Int{0, 0, 0};
    desc.FootprintBounds = GITerrainFootprintBounds{0.0, 0.0, 128.0, 128.0, true};
    desc.BaseCellSizeMeters = 1.0f;
    desc.MaxBuildsPerFrame = 4u;
    desc.SampleHeight = &SampleFlatZeroHeight;

    uint64_t frameIndex = 1u;
    for (uint32_t step = 0u; step < 8u; ++step)
    {
        StepTerrainAndTraceSceneFrame(ctx, *sceneAS, traceScene, terrainRings, scene, desc, frameIndex);
        if (terrainRings.GetLiveBlasCount() == 1u && TraceSceneAccess::GetBuiltInstanceCount(traceScene, 0u) == 1u)
            break;
    }
    ASSERT_EQ(terrainRings.GetLiveBlasCount(), 1u);
    ASSERT_EQ(TraceSceneAccess::GetBuiltInstanceCount(traceScene, 0u), 1u);

    // Match ddgi_trace_hw.comp's DDGIVolumeParams (112 B) and GE_DDGILightPacked (144 B).
    struct TraceParamsUBO
    {
        Vector4 GridMinWS;
        Vector4 GridSizeWS;
        int32_t ProbeCount[4];
        Vector4 Params0;
        uint32_t Dispatch0[4];
        Vector4 Params1;
        int32_t GridMinCell[4];
    };
    static_assert(sizeof(TraceParamsUBO) == 112u, "TraceParamsUBO must match ddgi_trace_hw.comp");

    struct LightPackedGPU
    {
        uint32_t Meta[4];
        Vector4 PosRange;
        Vector4 DirIntensity;
        Vector4 ColorAreaWidth;
        Vector4 AreaParams;
        Vector4 SpotParams;
        Vector4 AreaRight;
        Vector4 AreaUp;
        int32_t ShadowSlots[4];
    };
    static_assert(sizeof(LightPackedGPU) == 144u, "LightPackedGPU must match light_packed_fields.glsl");

    constexpr uint32_t kProbeCount = 2u;
    constexpr uint32_t kRaysPerProbe = 64u;
    TraceParamsUBO params{};
    params.GridMinWS = Vector4{63.5f, -2.0f, 63.5f, 6.0f};
    params.GridSizeWS = Vector4{1.0f, 4.0f, 1.0f, 0.0f};
    params.ProbeCount[0] = 1;
    params.ProbeCount[1] = 2;
    params.ProbeCount[2] = 1;
    params.ProbeCount[3] = 2;
    params.Params0 = Vector4{1.0f, 0.0f, 0.0f, 1.0f};
    params.Dispatch0[0] = 0u;
    params.Dispatch0[1] = kRaysPerProbe;
    params.Dispatch0[2] = 0u;
    params.Dispatch0[3] = 1u;
    params.Params1 = Vector4{10.0f, 0.0f, 0.0f, 0.0f};

    struct LightBufferGPU
    {
        uint32_t Header[4];
        LightPackedGPU Light;
    };
    static_assert(sizeof(LightBufferGPU) == 160u, "LightBufferGPU must match DDGILightBuffer header + 1 light");

    LightBufferGPU lightData{};
    lightData.Header[0] = 1u;
    lightData.Light.Meta[0] = 0u;
    lightData.Light.Meta[1] = 1u;
    lightData.Light.Meta[3] = 1u;
    lightData.Light.DirIntensity = Vector4{0.0f, -1.0f, 0.0f, 10.0f};
    lightData.Light.ColorAreaWidth = Vector4{1.0f, 1.0f, 1.0f, 0.0f};
    lightData.Light.ShadowSlots[0] = -1;

    const std::array<Vector4, kProbeCount> probeState{{Vector4{0.0f, 0.0f, 0.0f, 1.0f},
                                                       Vector4{0.0f, 0.0f, 0.0f, 1.0f}}};
    const uint32_t dummyU32 = 0xFFFFFFFFu;
    const std::array<uint8_t, 512> dummyZeros{};

    const BufferHandle paramsBuf = CreateFilledTestBuffer(*ctx.Device, &params, sizeof(params), BufferUsage::Uniform,
                                                          BufferMemoryUsage::Upload, "GITerrainTraceHw.Params");
    const BufferHandle lightBuf = CreateFilledTestBuffer(*ctx.Device, &lightData, sizeof(lightData), BufferUsage::Storage,
                                                         BufferMemoryUsage::Upload, "GITerrainTraceHw.Lights");
    const BufferHandle probeStateBuf =
        CreateFilledTestBuffer(*ctx.Device, probeState.data(), sizeof(probeState), BufferUsage::Storage,
                               BufferMemoryUsage::Upload, "GITerrainTraceHw.ProbeState");
    const BufferHandle rayBuf =
        CreateFilledTestBuffer(*ctx.Device, nullptr, static_cast<uint64_t>(kProbeCount * kRaysPerProbe) * sizeof(Vector4),
                               BufferUsage::Storage, BufferMemoryUsage::Readback, "GITerrainTraceHw.Rays");
    const BufferHandle dummyInstBuf =
        CreateFilledTestBuffer(*ctx.Device, dummyZeros.data(), sizeof(dummyZeros), BufferUsage::Storage,
                               BufferMemoryUsage::Upload, "GITerrainTraceHw.DummyInst");
    const BufferHandle dummyMatBuf =
        CreateFilledTestBuffer(*ctx.Device, dummyZeros.data(), sizeof(dummyZeros), BufferUsage::Storage,
                               BufferMemoryUsage::Upload, "GITerrainTraceHw.DummyMat");
    const BufferHandle dummyGeomBuf =
        CreateFilledTestBuffer(*ctx.Device, dummyZeros.data(), 64u, BufferUsage::Storage, BufferMemoryUsage::Upload,
                               "GITerrainTraceHw.DummyGeom");
    const BufferHandle dummySkinMapBuf = CreateFilledTestBuffer(
        *ctx.Device, &dummyU32, sizeof(dummyU32), BufferUsage::Storage, BufferMemoryUsage::Upload, "GITerrainTraceHw.SkinMap");
    const BufferHandle dummyMapTableBuf =
        CreateFilledTestBuffer(*ctx.Device, dummyZeros.data(), 64u, BufferUsage::Storage, BufferMemoryUsage::Upload,
                               "GITerrainTraceHw.MapTable");
    const GIWorldRadianceCache::ParamsGPU disabledCacheParams{};
    const BufferHandle cacheParamsBuf = CreateFilledTestBuffer(
        *ctx.Device, &disabledCacheParams, sizeof(disabledCacheParams), BufferUsage::Uniform,
        BufferMemoryUsage::Upload, "GITerrainTraceHw.CacheParams");
    const BufferHandle cacheDummyBuf = CreateFilledTestBuffer(
        *ctx.Device, dummyZeros.data(), 256u, BufferUsage::Storage,
        BufferMemoryUsage::Upload, "GITerrainTraceHw.CacheDummy");
    const GIWorldLightGrid::GridParamsGPU disabledLightGridParams{};
    const GIWorldLightGrid::LightTemporalGPU dummyLightGridElem{};
    const BufferHandle lightGridParamsBuf = CreateFilledTestBuffer(
        *ctx.Device, &disabledLightGridParams, sizeof(disabledLightGridParams), BufferUsage::Uniform,
        BufferMemoryUsage::Upload, "GITerrainTraceHw.LightGridParams");
    const BufferHandle lightGridDummyBuf = CreateFilledTestBuffer(
        *ctx.Device, &dummyLightGridElem, sizeof(dummyLightGridElem), BufferUsage::Storage,
        BufferMemoryUsage::Upload, "GITerrainTraceHw.LightGridDummy");

    const TextureHandle dummyIrrTex =
        CreateZeroedSampledTexture(*ctx.Device, TextureCreateFlags::None, 1u, "GITerrainTraceHw.DummyIrr");
    const TextureHandle dummyDepthTex =
        CreateZeroedSampledTexture(*ctx.Device, TextureCreateFlags::None, 1u, "GITerrainTraceHw.DummyDepth");
    const TextureHandle dummySkyTex =
        CreateZeroedSampledTexture(*ctx.Device, TextureCreateFlags::CubeCompatible, 6u, "GITerrainTraceHw.DummySky");
    const TextureHandle dummyMapAtlasTex =
        CreateZeroedSampledTexture(*ctx.Device, TextureCreateFlags::ForceArrayView, 1u, "GITerrainTraceHw.DummyMapAtlas");
    SamplerDesc samplerDesc{};
    const SamplerHandle dummySampler = ctx.Device->CreateSampler(samplerDesc);

    ASSERT_TRUE(paramsBuf.IsValid() && lightBuf.IsValid() && probeStateBuf.IsValid() && rayBuf.IsValid() &&
                dummyInstBuf.IsValid() && dummyMatBuf.IsValid() && dummyGeomBuf.IsValid() &&
                dummySkinMapBuf.IsValid() && dummyMapTableBuf.IsValid() && cacheParamsBuf.IsValid() &&
                cacheDummyBuf.IsValid() && lightGridParamsBuf.IsValid() &&
                lightGridDummyBuf.IsValid() && dummyIrrTex.IsValid() && dummyDepthTex.IsValid() &&
                dummySkyTex.IsValid() && dummyMapAtlasTex.IsValid() && dummySampler.IsValid());

    DescriptorSetDesc dsDesc{};
    dsDesc.layout = traceKernel.Layout;
    dsDesc.transient = true;
    dsDesc.debugName = "GITerrainTraceHw.Set0";
    const DescriptorSetHandle ds = ctx.Device->CreateDescriptorSet(dsDesc);
    ASSERT_TRUE(ds.IsValid());

    NamedDescriptorWriter wd(ctx.Device.get(), ds, traceKernel.Meta, 0u);
    wd.AddStorageBuffer("DDGIInstanceBuffer", dummyInstBuf, 0u, sizeof(dummyZeros));
    wd.AddStorageBuffer("DDGIMaterialBuffer", dummyMatBuf, 0u, sizeof(dummyZeros));
    wd.AddStorageBuffer("DDGILightBuffer", lightBuf, 0u, sizeof(lightData));
    wd.AddCombinedImageSampler("ge_ddgiSkyIrradiance", dummySkyTex, dummySampler);
    wd.AddStorageBuffer("DDGIMeshGeometryBuffer", dummyGeomBuf, 0u, 64u);
    wd.AddStorageBuffer("DDGISkinnedRowMap", dummySkinMapBuf, 0u, sizeof(dummyU32));
    wd.AddStorageBuffer("DDGISkinnedGeomRows", dummyGeomBuf, 0u, 64u);
    wd.AddUniformBuffer("DDGIParams", paramsBuf, 0u, sizeof(params));
    wd.AddCombinedImageSampler("uPrevIrradianceAtlas", dummyIrrTex, dummySampler);
    wd.AddCombinedImageSampler("uPrevDepthAtlas", dummyDepthTex, dummySampler);
    wd.AddStorageBuffer("DDGIRayBuffer", rayBuf, 0u,
                        static_cast<uint64_t>(kProbeCount * kRaysPerProbe) * sizeof(Vector4));
    wd.AddStorageBuffer("DDGIProbeStateRO", probeStateBuf, 0u, sizeof(probeState));
    wd.AddUniformBuffer("GICacheParams", cacheParamsBuf, 0u, sizeof(disabledCacheParams));
    wd.AddStorageBuffer("GICacheCheck", cacheDummyBuf, 0u, 256u);
    wd.AddStorageBuffer("GICachePayload", cacheDummyBuf, 0u, 256u);
    wd.AddStorageBuffer("GICacheWorklists", cacheDummyBuf, 0u, 256u);
    wd.AddStorageBuffer("GICacheNonStaticMask", cacheDummyBuf, 0u, 256u);
    wd.AddUniformBuffer("GILightGridParams", lightGridParamsBuf, 0u, sizeof(disabledLightGridParams));
    wd.AddStorageBuffer("GILightGridCellMeta", lightGridDummyBuf, 0u, sizeof(dummyLightGridElem));
    wd.AddStorageBuffer("GILightGridCellIndices", lightGridDummyBuf, 0u, sizeof(dummyLightGridElem));
    wd.AddStorageBuffer("GILightTemporalBuffer", lightGridDummyBuf, 0u, sizeof(dummyLightGridElem));
    wd.AddCombinedImageSampler("ge_ddgiMapAtlas", dummyMapAtlasTex, dummySampler);
    wd.AddStorageBuffer("DDGIMapTable", dummyMapTableBuf, 0u, 64u);
    ASSERT_TRUE(wd.TryAddAccelerationStructure("uTlas", traceScene.GetTlasSlot(0u)));
    wd.Flush();

    auto cmd = ctx.Device->CreateCommandList(IDevice::QueueType::Graphics);
    cmd->Begin();
    cmd->SetPipeline(traceKernel.Pipeline);
    cmd->BindDescriptorSet(0u, ds, traceKernel.Pipeline);
    cmd->Dispatch(kProbeCount, 1u, 1u);
    cmd->End();
    ctx.Device->ExecuteCommandLists({cmd.get()});
    ctx.Device->WaitForIdle();

    std::vector<Vector4> raysOut(kProbeCount * kRaysPerProbe);
    const void* mapped = ctx.Device->MapBuffer(rayBuf);
    ASSERT_NE(mapped, nullptr);
    std::memcpy(raysOut.data(), mapped, raysOut.size() * sizeof(Vector4));
    ctx.Device->UnmapBuffer(rayBuf);

    uint32_t buriedHits = 0u;
    uint32_t buriedLitHits = 0u;
    uint32_t sunlitHits = 0u;
    uint32_t sunlitLitHits = 0u;
    float maxSunlitLuminance = 0.0f;
    for (uint32_t r = 0u; r < kRaysPerProbe; ++r)
    {
        const Vector4& buried = raysOut[r];
        EXPECT_TRUE(std::isfinite(buried.x) && std::isfinite(buried.y) && std::isfinite(buried.z) &&
                    std::isfinite(buried.w));
        EXPECT_LE(buried.w, 0.0f) << "buried probe under flat terrain must not record a positive front-face hit";
        if (buried.w <= -2.0f)
        {
            ++buriedHits;
            if (buried.x > 0.0f || buried.y > 0.0f || buried.z > 0.0f)
                ++buriedLitHits;
        }

        const Vector4& sunlit = raysOut[kRaysPerProbe + r];
        EXPECT_TRUE(std::isfinite(sunlit.x) && std::isfinite(sunlit.y) && std::isfinite(sunlit.z) &&
                    std::isfinite(sunlit.w));
        if (sunlit.w > 0.0f)
        {
            ++sunlitHits;
            if (sunlit.x > 0.5f && sunlit.y > 0.5f && sunlit.z > 0.5f)
                ++sunlitLitHits;
            maxSunlitLuminance = std::max(maxSunlitLuminance, sunlit.x);
        }
    }

    Logger::Log::Info("GITerrainBlasRings ddgi_trace_hw: sunlitHits={} (lit={}, maxR={:.3f}), buriedHits={} (lit={})",
                      sunlitHits, sunlitLitHits, maxSunlitLuminance, buriedHits, buriedLitHits);
    RecordProperty("DdgiTraceHwSunlitTerrainHits", static_cast<int64_t>(sunlitHits));
    RecordProperty("DdgiTraceHwSunlitLitHits", static_cast<int64_t>(sunlitLitHits));
    RecordProperty("DdgiTraceHwBuriedTerrainHits", static_cast<int64_t>(buriedHits));
    RecordProperty("DdgiTraceHwBuriedLitHits", static_cast<int64_t>(buriedLitHits));

    EXPECT_GT(sunlitHits, 16u) << "probe above terrain must hit sunlit front-face terrain triangles";
    EXPECT_EQ(sunlitLitHits, sunlitHits)
        << "every sunlit front-face terrain hit must evaluate positive direct NEE radiance (~1.114)";
    EXPECT_GT(buriedHits, 16u) << "buried probe under terrain must hit back-face terrain triangles";
    EXPECT_EQ(buriedLitHits, 0u) << "back-face terrain hits from buried probes must return zero radiance";

    ctx.Device->DestroySampler(dummySampler);
    ctx.Device->DestroyTexture(dummyIrrTex);
    ctx.Device->DestroyTexture(dummyDepthTex);
    ctx.Device->DestroyTexture(dummySkyTex);
    ctx.Device->DestroyTexture(dummyMapAtlasTex);
    ctx.Device->DestroyBuffer(paramsBuf);
    ctx.Device->DestroyBuffer(lightBuf);
    ctx.Device->DestroyBuffer(probeStateBuf);
    ctx.Device->DestroyBuffer(rayBuf);
    ctx.Device->DestroyBuffer(dummyInstBuf);
    ctx.Device->DestroyBuffer(dummyMatBuf);
    ctx.Device->DestroyBuffer(dummyGeomBuf);
    ctx.Device->DestroyBuffer(dummySkinMapBuf);
    ctx.Device->DestroyBuffer(dummyMapTableBuf);
    ctx.Device->DestroyBuffer(cacheParamsBuf);
    ctx.Device->DestroyBuffer(cacheDummyBuf);
    ctx.Device->DestroyBuffer(lightGridParamsBuf);
    ctx.Device->DestroyBuffer(lightGridDummyBuf);
    terrainRings.Shutdown();
    traceScene.Shutdown();
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// 7. Pre-execute unclaim safety (retired buffers keep live through RGFrame::Execute + OnFrameSubmittedRG)
// and multi-frame overlap without WaitForIdle between consecutive submits.
TEST(GITerrainBlasRingsTests, PreExecuteUnclaimAndMultiFrameOverlapStaySafe)
{
    ScopedTerrainRayTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    const TlasSlotHandle keepAliveChannel = sceneAS->AcquireTlasChannel("TerrainLifecycle.KeepAlive");
    ASSERT_TRUE(keepAliveChannel.IsValid());

    GITerrainBlasRings terrainRings;
    ASSERT_TRUE(terrainRings.Initialize(ctx.Device.get(), sceneAS));
    terrainRings.SetClaimed(true);

    GITerrainBlasRings::TickDesc desc{};
    desc.AnchorPositionWS = WorldPosition{0.0, 10.0, 0.0};
    desc.AnchorSector = Vector3Int{0, 0, 0};
    desc.BaseCellSizeMeters = 1.0f;
    desc.MaxBuildsPerFrame = 4u;
    desc.SampleHeight = &SampleRidgeValleyHeight;

    // Part 1: schedule builds on frame 1, unclaim BEFORE Execute(), then Execute + OnFrameSubmittedRG + drain.
    uint64_t frameIndex = 1u;
    sceneAS->BeginFrame();
    ctx.RgFrame->BeginFrame(frameIndex++);
    terrainRings.Tick(*ctx.RgFrame, desc);
    ASSERT_GT(terrainRings.GetLiveBlasCount(), 0u);

    terrainRings.SetClaimed(false);
    EXPECT_FALSE(terrainRings.IsClaimed());
    EXPECT_TRUE(terrainRings.HasPendingRetiredBuffers())
        << "unclaiming before Execute must defer staging and shared IB destruction";
    EXPECT_GT(terrainRings.GetStagingBufferBytes(), 0u)
        << "GetStagingBufferBytes must include retired staging buffers still awaiting GPU completion";
    EXPECT_GT(terrainRings.GetSharedIndexBufferBytes(), 0u);

    ctx.RgFrame->Execute();
    terrainRings.OnFrameSubmittedRG(*ctx.RgFrame, ctx.Device->LastGraphicsSubmissionToken());
    ctx.Device->WaitForIdle();

    // Draining via TickPublished releases all retired buffers once GPU sync token completes.
    for (uint32_t step = 0u; step < 8u && terrainRings.HasPendingRetiredBuffers(); ++step)
    {
        sceneAS->BeginFrame();
        ctx.RgFrame->BeginFrame(frameIndex++);
        terrainRings.TickPublished(*ctx.RgFrame);
        ctx.RgFrame->Execute();
        terrainRings.OnFrameSubmittedRG(*ctx.RgFrame, ctx.Device->LastGraphicsSubmissionToken());
        ctx.Device->WaitForIdle();
    }
    EXPECT_FALSE(terrainRings.HasPendingRetiredBuffers());
    EXPECT_EQ(terrainRings.GetLiveBlasCount(), 0u);
    EXPECT_EQ(terrainRings.GetStagingBufferBytes(), 0u);
    EXPECT_EQ(terrainRings.GetSharedIndexBufferBytes(), 0u);

    // Part 2: overlap 6 consecutive GPU frames WITHOUT WaitForIdle() between frames.
    terrainRings.SetClaimed(true);
    std::array<std::unique_ptr<RG::RGFrame>, 3> overlapFrames;
    for (size_t i = 0u; i < overlapFrames.size(); ++i)
        overlapFrames[i] =
            std::make_unique<RG::RGFrame>(ctx.Device.get(), ctx.Persistent.get(), ctx.Transient.get(), ctx.UploadRing.get());

    for (uint32_t step = 0u; step < 6u; ++step)
    {
        RG::RGFrame& rg = *overlapFrames[step % overlapFrames.size()];
        sceneAS->BeginFrame();
        rg.BeginFrame(frameIndex++);
        terrainRings.Tick(rg, desc);
        sceneAS->ScheduleCompaction(rg);
        rg.Execute();
        terrainRings.OnFrameSubmittedRG(rg, ctx.Device->LastGraphicsSubmissionToken());
    }
    ctx.Device->WaitForIdle();
    for (auto& rg : overlapFrames)
        rg.reset();

    StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
    EXPECT_GT(terrainRings.GetLiveBlasCount(), 0u);
    EXPECT_GT(TerrainAccess::GetReadyTileCount(terrainRings), 0u);

    terrainRings.Shutdown();
    sceneAS->ReleaseTlasChannel(keepAliveChannel);
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// 8. Scroll deadband hysteresis (0 evictions on boundary jitter), zero-hole Ring 1 retention until covering
// Ring 0 tiles confirm Ready, Ring 0/1 perimeter seam stitching, and 21-bit sector bounds guard.
TEST(GITerrainBlasRingsTests, ScrollHysteresisZeroHoleEvictionAndSeamStitching)
{
    if (!ShaderCompileService::IsCompilerAvailable())
        GTEST_SKIP() << "Shader compiler unavailable";

    ScopedTerrainRayTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    GPUScene& scene = *ctx.Services->GetGPUScene();
    scene.BeginFrame();

    auto& traceScene = ctx.Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(ctx.Device.get(), sceneAS, &scene, &ctx.Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "GI.TerrainHysteresisSeam"));

    GITerrainBlasRings terrainRings;
    ASSERT_TRUE(terrainRings.Initialize(ctx.Device.get(), sceneAS));
    terrainRings.SetClaimed(true);

    GITerrainBlasRings::TickDesc desc{};
    desc.AnchorPositionWS = WorldPosition{0.0, 20.0, 0.0};
    desc.AnchorSector = Vector3Int{0, 0, 0};
    desc.BaseCellSizeMeters = 1.0f;
    desc.MaxBuildsPerFrame = 4u;
    desc.SampleHeight = &SampleHighCurvatureSeamHeight;

    uint64_t frameIndex = 1u;
    std::vector<std::string> warmupLogs;
    {
        const TestLog::ScopedEngineLogCapture capture(&warmupLogs, Logger::LogLevel::Info);
        for (uint32_t step = 0u; step < 160u; ++step)
        {
            StepTerrainAndTraceSceneFrame(ctx, *sceneAS, traceScene, terrainRings, scene, desc, frameIndex);
            if (terrainRings.GetLiveBlasCount() == 28u && TerrainAccess::GetCompactedTileCount(terrainRings) == 28u &&
                TraceSceneAccess::GetBuiltInstanceCount(traceScene, 0u) == 28u)
            {
                break;
            }
        }
        Logger::Log::Flush();
    }
    ASSERT_EQ(TerrainAccess::GetCompactedTileCount(terrainRings), 28u);
    EXPECT_EQ(TestLog::CountLinesContaining(warmupLogs, "trace scene rebuilt"), 1u)
        << "streaming terrain tiles during warmup must not emit per-batch trace scene rebuild log lines";
    EXPECT_EQ(TestLog::CountLinesContaining(warmupLogs, "0 of 0 instances and "), 1u)
        << "trace scene rebuild log must separate scene instances from terrain tiles";
    EXPECT_EQ(TestLog::CountLinesContaining(warmupLogs, "terrain tiles at sector (0, 0, 0)"), 1u);

    // 21-bit world/sector bounds guard: out-of-range anchor must not corrupt existing live tiles.
    GITerrainBlasRings::TickDesc oobDesc = desc;
    oobDesc.AnchorPositionWS = WorldPosition{1.0e12, 0.0, 0.0};
    StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, oobDesc, frameIndex);
    EXPECT_EQ(terrainRings.GetLiveBlasCount(), 28u);

    // Part 1: Seam stitching audit on high-curvature terrain at Ring 0 / Ring 1 borders (x = +/-256 m, z = +/-256 m).
    EXPECT_NE(TerrainAccess::GetTileStitchEdgeMask(terrainRings, 0u, -2, 0), 0u);
    EXPECT_NE(TerrainAccess::GetTileStitchEdgeMask(terrainRings, 0u, 1, 0), 0u);
    EXPECT_NE(TerrainAccess::GetTileStitchEdgeMask(terrainRings, 0u, 0, -2), 0u);
    EXPECT_NE(TerrainAccess::GetTileStitchEdgeMask(terrainRings, 0u, 0, 1), 0u);

    std::vector<RayQueryTest::MaskedRayInputGPU> seamRays;
    seamRays.reserve(64u);
    for (uint32_t i = 0u; i < 16u; ++i)
    {
        const float oddCoord = -245.0f + static_cast<float>(i) * 32.0f;
        const Vector3 diagEast = Vector3{0.6f, -0.8f, 0.0f}.Normalize();
        const Vector3 diagWest = Vector3{-0.6f, -0.8f, 0.0f}.Normalize();
        const Vector3 diagNorth = Vector3{0.0f, -0.8f, 0.6f}.Normalize();
        const Vector3 diagSouth = Vector3{0.0f, -0.8f, -0.6f}.Normalize();
        // Aim angled rays directly through odd vertices on all four Ring 0 / Ring 1 seams.
        const float yEast = static_cast<float>(SampleHighCurvatureSeamHeight(256.0, oddCoord, nullptr));
        const float yWest = static_cast<float>(SampleHighCurvatureSeamHeight(-256.0, oddCoord, nullptr));
        const float yNorth = static_cast<float>(SampleHighCurvatureSeamHeight(oddCoord, 256.0, nullptr));
        const float ySouth = static_cast<float>(SampleHighCurvatureSeamHeight(oddCoord, -256.0, nullptr));
        seamRays.push_back(RayQueryTest::MaskedRayInputGPU{Vector3{256.0f - 12.0f, yEast + 16.0f, oddCoord}, 0.01f,
                                                           diagEast, 100.0f, kGITraceMaskTerrain, 0u, 0u, 0u});
        seamRays.push_back(RayQueryTest::MaskedRayInputGPU{Vector3{-256.0f + 12.0f, yWest + 16.0f, oddCoord}, 0.01f,
                                                           diagWest, 100.0f, kGITraceMaskTerrain, 0u, 0u, 0u});
        seamRays.push_back(RayQueryTest::MaskedRayInputGPU{Vector3{oddCoord, yNorth + 16.0f, 256.0f - 12.0f}, 0.01f,
                                                           diagNorth, 100.0f, kGITraceMaskTerrain, 0u, 0u, 0u});
        seamRays.push_back(RayQueryTest::MaskedRayInputGPU{Vector3{oddCoord, ySouth + 16.0f, -256.0f + 12.0f}, 0.01f,
                                                           diagSouth, 100.0f, kGITraceMaskTerrain, 0u, 0u, 0u});
    }

    RayQueryTest::RayQueryHarness harness = RayQueryTest::CreateMaskedRayQueryHarness(
        *ctx.Device, static_cast<uint32_t>(seamRays.size()), "GITerrainSeamRay", "gi-terrain-seam-ray.comp",
        "gi-terrain-seam-spv");
    const std::vector<RayQueryTest::RayOutputGPU> seamHits = RayQueryTest::TraceMaskedRays(
        *ctx.Device, harness, traceScene.GetTlasSlot(0u), seamRays, "GITerrainSeamRay.Set");
    uint32_t seamHitCount = 0u;
    for (const RayQueryTest::RayOutputGPU& h : seamHits)
    {
        if (h.Hit != 0u)
            ++seamHitCount;
    }
    EXPECT_EQ(seamHitCount, seamRays.size()) << "Ring 0/1 stitched perimeter must leak zero rays";
    RecordProperty("SeamRaysTotal", static_cast<int64_t>(seamRays.size()));
    RecordProperty("SeamRaysHit", static_cast<int64_t>(seamHitCount));

    // Part 2: Boundary jitter hysteresis: crossing +/-1 cm around the 128 m snap line causes 0 evictions.
    const uint64_t createsBeforeJitter = TerrainAccess::GetTotalBlasCreateCount(terrainRings);
    const uint64_t destroysBeforeJitter = TerrainAccess::GetTotalBlasDestroyCount(terrainRings);
    int64_t baseX0 = 0;
    int64_t baseZ0 = 0;
    TerrainAccess::GetRingBaseCoords(terrainRings, 0u, baseX0, baseZ0);
    for (uint32_t j = 0u; j < 8u; ++j)
    {
        const double jitterX = (j % 2u == 0u) ? 127.99 : 128.01;
        desc.AnchorPositionWS = WorldPosition{jitterX, 20.0, 0.0};
        desc.AnchorSector = ComputeRenderOriginSector(desc.AnchorPositionWS);
        StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
    }
    int64_t baseXAfter = 0;
    int64_t baseZAfter = 0;
    TerrainAccess::GetRingBaseCoords(terrainRings, 0u, baseXAfter, baseZAfter);
    EXPECT_EQ(baseXAfter, baseX0) << "deadband hysteresis must prevent Ring 0/1 shift on 1 cm jitter at 128 m";
    EXPECT_EQ(TerrainAccess::GetTotalBlasCreateCount(terrainRings), createsBeforeJitter);
    EXPECT_EQ(TerrainAccess::GetTotalBlasDestroyCount(terrainRings), destroysBeforeJitter);

    // Part 3: Zero-hole retention across a +256 m scroll both ahead ([256, 512]) and in the trailing strip ([-256, 0]).
    // Same-sector terrain scroll must emit zero trace-scene rebuild Info log lines as tile counts fluctuate.
    std::vector<std::string> scrollLogs;
    {
        const TestLog::ScopedEngineLogCapture scrollCapture(&scrollLogs, Logger::LogLevel::Info);
        desc.AnchorPositionWS = WorldPosition{256.0, 20.0, 0.0};
        desc.AnchorSector = ComputeRenderOriginSector(desc.AnchorPositionWS);
        StepTerrainAndTraceSceneFrame(ctx, *sceneAS, traceScene, terrainRings, scene, desc, frameIndex);
        EXPECT_GT(TerrainAccess::CountPendingHoleTiles(terrainRings), 0u)
            << "Ring 1 tiles entering central hole must stay retained until covering Ring 0 tiles confirm Ready";

        const std::vector<RayQueryTest::MaskedRayInputGPU> transitionRays{
            // Leading strip ahead of camera ([256, 512] x [-256, 256]).
            RayQueryTest::MaskedRayInputGPU{Vector3{448.0f, 80.0f, -192.0f}, 0.01f, Vector3{0.0f, -1.0f, 0.0f}, 200.0f,
                                            kGITraceMaskTerrain, 0u, 0u, 0u},
            RayQueryTest::MaskedRayInputGPU{Vector3{448.0f, 80.0f, 192.0f}, 0.01f, Vector3{0.0f, -1.0f, 0.0f}, 200.0f,
                                            kGITraceMaskTerrain, 0u, 0u, 0u},
            RayQueryTest::MaskedRayInputGPU{Vector3{320.0f, 80.0f, -192.0f}, 0.01f, Vector3{0.0f, -1.0f, 0.0f}, 200.0f,
                                            kGITraceMaskTerrain, 0u, 0u, 0u},
            RayQueryTest::MaskedRayInputGPU{Vector3{320.0f, 80.0f, 192.0f}, 0.01f, Vector3{0.0f, -1.0f, 0.0f}, 200.0f,
                                            kGITraceMaskTerrain, 0u, 0u, 0u},
            // Trailing strip behind camera ([-256, 0] x [-256, 256], sampled along x = -128).
            RayQueryTest::MaskedRayInputGPU{Vector3{-128.0f, 80.0f, -192.0f}, 0.01f, Vector3{0.0f, -1.0f, 0.0f}, 200.0f,
                                            kGITraceMaskTerrain, 0u, 0u, 0u},
            RayQueryTest::MaskedRayInputGPU{Vector3{-128.0f, 80.0f, -64.0f}, 0.01f, Vector3{0.0f, -1.0f, 0.0f}, 200.0f,
                                            kGITraceMaskTerrain, 0u, 0u, 0u},
            RayQueryTest::MaskedRayInputGPU{Vector3{-128.0f, 80.0f, 64.0f}, 0.01f, Vector3{0.0f, -1.0f, 0.0f}, 200.0f,
                                            kGITraceMaskTerrain, 0u, 0u, 0u},
            RayQueryTest::MaskedRayInputGPU{Vector3{-128.0f, 80.0f, 192.0f}, 0.01f, Vector3{0.0f, -1.0f, 0.0f}, 200.0f,
                                            kGITraceMaskTerrain, 0u, 0u, 0u},
        };
        const std::vector<RayQueryTest::RayOutputGPU> transitionHits = RayQueryTest::TraceMaskedRays(
            *ctx.Device, harness, traceScene.GetTlasSlot(0u), transitionRays, "GITerrainZeroHole.Before");
        ASSERT_EQ(transitionHits.size(), transitionRays.size());
        for (size_t i = 0u; i < transitionHits.size(); ++i)
        {
            EXPECT_EQ(transitionHits[i].Hit, 1u)
                << "scroll-transition ray " << i << " must hit terrain with zero hole immediately after scroll";
        }

        // Settle after scroll, tracing both ahead and behind on every intermediate frame until all 28 tiles settle.
        for (uint32_t step = 0u; step < 96u; ++step)
        {
            StepTerrainAndTraceSceneFrame(ctx, *sceneAS, traceScene, terrainRings, scene, desc, frameIndex);
            const std::vector<RayQueryTest::RayOutputGPU> stepHits = RayQueryTest::TraceMaskedRays(
                *ctx.Device, harness, traceScene.GetTlasSlot(0u), transitionRays, "GITerrainZeroHole.Mid");
            ASSERT_EQ(stepHits.size(), transitionRays.size());
            for (size_t i = 0u; i < stepHits.size(); ++i)
            {
                EXPECT_EQ(stepHits[i].Hit, 1u)
                    << "scroll-transition ray " << i << " missed terrain on intermediate settle frame " << step;
            }
            if (TerrainAccess::CountPendingHoleTiles(terrainRings) == 0u &&
                TerrainAccess::GetCompactedTileCount(terrainRings) == 28u)
            {
                break;
            }
        }
        Logger::Log::Flush();
        EXPECT_EQ(TestLog::CountLinesContaining(scrollLogs, "trace scene rebuilt"), 0u)
            << "terrain tile churn across a same-sector scroll step must not spam trace scene rebuild logs";
        EXPECT_EQ(TerrainAccess::CountPendingHoleTiles(terrainRings), 0u)
            << "retained Ring 1 hole tiles must evict once covering Ring 0 tiles confirm Ready";
        const std::vector<RayQueryTest::RayOutputGPU> settledHits = RayQueryTest::TraceMaskedRays(
            *ctx.Device, harness, traceScene.GetTlasSlot(0u), transitionRays, "GITerrainZeroHole.After");
        for (size_t i = 0u; i < 4u; ++i)
        {
            EXPECT_EQ(settledHits[i].Hit, 1u);
            EXPECT_EQ((settledHits[i].CustomIndex >> 8) & 0xFFu, 0u)
                << "settled leading scroll-transition ray " << i << " must be served by Ring 0";
        }
        for (size_t i = 4u; i < settledHits.size(); ++i)
        {
            EXPECT_EQ(settledHits[i].Hit, 1u);
            EXPECT_EQ((settledHits[i].CustomIndex >> 8) & 0xFFu, 1u)
                << "settled trailing scroll-transition ray " << i << " must be served by Ring 1";
        }
    }

    RayQueryTest::DestroyRayQueryHarness(*ctx.Device, harness);
    terrainRings.Shutdown();
    traceScene.Shutdown();
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// 9. Stationary height-edit invalidation via InvalidateWorldRect keeps prior Ready BLAS live during replacement
// and reflects the edited height after confirmation.
TEST(GITerrainBlasRingsTests, StationaryHeightEditInvalidationKeepsCoverageAndUpdatesBlas)
{
    if (!ShaderCompileService::IsCompilerAvailable())
        GTEST_SKIP() << "Shader compiler unavailable";

    ScopedTerrainRayTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    GPUScene& scene = *ctx.Services->GetGPUScene();
    scene.BeginFrame();

    auto& traceScene = ctx.Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(ctx.Device.get(), sceneAS, &scene, &ctx.Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "GI.TerrainEditInvalidate"));

    EditableTerrainState editState{};
    GITerrainBlasRings terrainRings;
    ASSERT_TRUE(terrainRings.Initialize(ctx.Device.get(), sceneAS));
    terrainRings.SetClaimed(true);

    GITerrainBlasRings::TickDesc desc{};
    desc.AnchorPositionWS = WorldPosition{0.0, 20.0, 0.0};
    desc.AnchorSector = Vector3Int{0, 0, 0};
    desc.BaseCellSizeMeters = 1.0f;
    desc.MaxBuildsPerFrame = 4u;
    desc.SampleHeight = &SampleEditableTerrainHeight;
    desc.SampleUserData = &editState;

    // Warm up until the ring is settled, deferred destroys included: the budget counts the uncompacted BLAS
    // that the last compaction replaced for kBufferRetireMargin frames. Where that BLAS and one replacement
    // build do not fit under the cap together (Metal), an edit made inside that window waits for it to retire.
    uint64_t frameIndex = 1u;
    for (uint32_t step = 0u; step < 160u; ++step)
    {
        StepTerrainAndTraceSceneFrame(ctx, *sceneAS, traceScene, terrainRings, scene, desc, frameIndex);
        if (terrainRings.GetLiveBlasCount() == 28u && TerrainAccess::GetCompactedTileCount(terrainRings) == 28u &&
            TraceSceneAccess::GetBuiltInstanceCount(traceScene, 0u) == 28u &&
            !TerrainAccess::HasQueuedBuilds(terrainRings) &&
            TerrainAccess::GetInFlightCompactionCount(terrainRings) == 0u &&
            TerrainAccess::GetPendingDestroyedBlasBytes(terrainRings) == 0u)
        {
            break;
        }
    }
    ASSERT_EQ(TerrainAccess::GetCompactedTileCount(terrainRings), 28u);
    ASSERT_EQ(TerrainAccess::GetPendingDestroyedBlasBytes(terrainRings), 0u)
        << "warm-up must end after the last deferred destroy retires";
    const uint64_t transientBuildBytes = TerrainAccess::GetLastUncompactedTileBytes(terrainRings) +
                                         TerrainAccess::GetLastCompactedTileBytes(terrainRings);
    ASSERT_LE(TerrainAccess::ComputeEffectiveTerrainBlasBytes(terrainRings) + transientBuildBytes,
              GITerrainBlasRings::kMemoryCapBytes)
        << "a settled ring must leave room under the cap for the edit's replacement build and its compacted copy";

    RayQueryTest::RayQueryHarness harness = RayQueryTest::CreateMaskedRayQueryHarness(
        *ctx.Device, 2u, "GITerrainEditRay", "gi-terrain-edit-ray.comp", "gi-terrain-edit-spv");
    const std::vector<RayQueryTest::MaskedRayInputGPU> probeRays{
        RayQueryTest::MaskedRayInputGPU{Vector3{64.5f, 120.0f, 64.5f}, 0.01f, Vector3{0.0f, -1.0f, 0.0f}, 300.0f,
                                        kGITraceMaskTerrain, 0u, 0u, 0u},
        RayQueryTest::MaskedRayInputGPU{Vector3{-64.5f, 120.0f, -64.5f}, 0.01f, Vector3{0.0f, -1.0f, 0.0f}, 300.0f,
                                        kGITraceMaskTerrain, 0u, 0u, 0u},
    };
    const std::vector<RayQueryTest::RayOutputGPU> beforeHits = RayQueryTest::TraceMaskedRays(
        *ctx.Device, harness, traceScene.GetTlasSlot(0u), probeRays, "GITerrainEdit.Before");
    ASSERT_EQ(beforeHits.size(), 2u);
    EXPECT_EQ(beforeHits[0].Hit, 1u);
    const double baseHeightEdited = SampleEditableTerrainHeight(64.5, 64.5, &editState);
    EXPECT_LE(std::fabs((120.0 - beforeHits[0].HitT) - baseHeightEdited), 1.0);

    // Raise height by +12 m strictly inside Ring 0 tile (0, 0) ([0, 128]^2) with 32 m clearance from every
    // tile seam, and invalidate only [32, 96]^2 while the camera stays stationary.
    editState.BoostHeight = 12.0;
    const uint64_t tileBuildsBeforeEdit = TerrainAccess::GetTotalTileBuildCount(terrainRings);
    TerrainAccess::InvalidateWorldRect(terrainRings, 32.0, 32.0, 96.0, 96.0);

    // On the replacement-build frame, coverage stays at all 28 tiles (zero gap during live replacement)
    // and no neighboring tile is queued or deferred.
    StepTerrainAndTraceSceneFrame(ctx, *sceneAS, traceScene, terrainRings, scene, desc, frameIndex);
    EXPECT_EQ(terrainRings.GetTlasRows().size(), 28u)
        << "invalidated tile must keep its previous Ready BLAS live until replacement confirms";
    EXPECT_FALSE(TerrainAccess::HasQueuedBuilds(terrainRings))
        << "interior edit [32, 96]^2 must dirty only Ring 0 tile (0, 0) with no extra tiles queued";

    // Next two frames confirm replacement swap and refresh GITraceSceneService TLAS.
    StepTerrainAndTraceSceneFrame(ctx, *sceneAS, traceScene, terrainRings, scene, desc, frameIndex);
    StepTerrainAndTraceSceneFrame(ctx, *sceneAS, traceScene, terrainRings, scene, desc, frameIndex);
    EXPECT_EQ(terrainRings.GetLiveBlasCount(), 28u);
    EXPECT_EQ(TerrainAccess::GetTotalTileBuildCount(terrainRings), tileBuildsBeforeEdit + 1u)
        << "only the single Ring 0 tile (0, 0) containing [32, 96]^2 should rebuild";

    const std::vector<RayQueryTest::RayOutputGPU> afterHits = RayQueryTest::TraceMaskedRays(
        *ctx.Device, harness, traceScene.GetTlasSlot(0u), probeRays, "GITerrainEdit.After");
    ASSERT_EQ(afterHits.size(), 2u);
    EXPECT_EQ(afterHits[0].Hit, 1u);
    EXPECT_EQ(afterHits[1].Hit, 1u);
    const double editedHitY = 120.0 - static_cast<double>(afterHits[0].HitT);
    EXPECT_LE(std::fabs(editedHitY - (baseHeightEdited + 12.0)), 1.0)
        << "edited tile must reflect +12 m height raise after replacement";
    EXPECT_NEAR(afterHits[1].HitT, beforeHits[1].HitT, 0.05f) << "untouched tile must remain unchanged";

    RayQueryTest::DestroyRayQueryHarness(*ctx.Device, harness);
    terrainRings.Shutdown();
    traceScene.Shutdown();
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// 10. Stationary FootprintBounds expansion/shrink updates coverage without scrolling, and partial-edge Ring 1 hole
// tiles on finite footprints retire once all intersecting Ring 0 children confirm Ready.
TEST(GITerrainBlasRingsTests, FootprintResizeAtStationaryAnchorAndPartialEdgeHoleEviction)
{
    ScopedTerrainRayTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    const TlasSlotHandle keepAliveChannel = sceneAS->AcquireTlasChannel("TerrainFootprintResize.KeepAlive");
    ASSERT_TRUE(keepAliveChannel.IsValid());

    GITerrainBlasRings terrainRings;
    ASSERT_TRUE(terrainRings.Initialize(ctx.Device.get(), sceneAS));
    terrainRings.SetClaimed(true);

    // Part 1: Expanding and shrinking FootprintBounds at a stationary anchor must add/evict tiles without scrolling.
    GITerrainBlasRings::TickDesc desc{};
    desc.AnchorPositionWS = WorldPosition{64.0, 10.0, 64.0};
    desc.AnchorSector = Vector3Int{0, 0, 0};
    desc.FootprintBounds = GITerrainFootprintBounds{0.0, 0.0, 128.0, 128.0, true};
    desc.BaseCellSizeMeters = 1.0f;
    desc.MaxBuildsPerFrame = 4u;
    desc.SampleHeight = &SampleFlatZeroHeight;

    uint64_t frameIndex = 1u;
    for (uint32_t step = 0u; step < 6u; ++step)
        StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
    ASSERT_EQ(terrainRings.GetLiveBlasCount(), 1u);

    desc.FootprintBounds = GITerrainFootprintBounds{0.0, 0.0, 256.0, 256.0, true};
    for (uint32_t step = 0u; step < 8u; ++step)
        StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
    EXPECT_EQ(terrainRings.GetLiveBlasCount(), 4u)
        << "expanding FootprintBounds at a stationary anchor must build newly covered tiles";
    EXPECT_EQ(TerrainAccess::GetReadyTileCount(terrainRings), 4u);

    desc.FootprintBounds = GITerrainFootprintBounds{0.0, 0.0, 128.0, 128.0, true};
    StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
    EXPECT_EQ(terrainRings.GetLiveBlasCount(), 1u)
        << "shrinking FootprintBounds at a stationary anchor must immediately evict uncovered tiles";

    // Part 2: Finite footprint [0, 384] x [0, 256] leaves Ring 1 tile (1, 0) partially covered by only two Ring 0
    // children (2, 0) and (2, 1); scrolling it into the central hole must retire it once those two confirm Ready.
    terrainRings.Shutdown();
    terrainRings.SetClaimed(true);
    desc.AnchorPositionWS = WorldPosition{0.0, 10.0, 0.0};
    desc.AnchorSector = Vector3Int{0, 0, 0};
    desc.FootprintBounds = GITerrainFootprintBounds{0.0, 0.0, 384.0, 256.0, true};
    for (uint32_t step = 0u; step < 12u; ++step)
        StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
    ASSERT_EQ(terrainRings.GetLiveBlasCount(), 5u)
        << "expected 4 Ring 0 tiles in [0,256]^2 plus 1 partial-edge Ring 1 tile (1, 0) in [256,384]x[0,256]";
    ASSERT_EQ(TerrainAccess::GetReadyTileCount(terrainRings), 5u);

    // Scroll +256 m in X so Ring 1 tile (1, 0) enters Ring 1's central hole as a pending-hole stand-in.
    desc.AnchorPositionWS = WorldPosition{256.0, 10.0, 0.0};
    desc.AnchorSector = Vector3Int{0, 0, 0};
    StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
    EXPECT_EQ(TerrainAccess::CountPendingHoleTiles(terrainRings), 1u)
        << "partial-edge Ring 1 tile (1, 0) should remain retained while covering Ring 0 tiles build";

    for (uint32_t step = 0u; step < 8u; ++step)
        StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
    EXPECT_EQ(TerrainAccess::CountPendingHoleTiles(terrainRings), 0u)
        << "partial-edge Ring 1 hole tile must retire once all intersecting Ring 0 children confirm Ready";
    EXPECT_EQ(terrainRings.GetLiveBlasCount(), 6u)
        << "only the 6 intersecting Ring 0 tiles in [0,384]x[0,256] should remain live";

    // Part 3: children (2, 0) and (2, 1) overlap the footprint by less than an fp32 step at their far edge. They have
    // no cell, so the hole tile retires once (3, 0) and (3, 1) are ready.
    terrainRings.Shutdown();
    terrainRings.SetClaimed(true);
    desc.AnchorPositionWS = WorldPosition{0.0, 10.0, 0.0};
    desc.FootprintBounds = GITerrainFootprintBounds{384.0 - 1e-9, 0.0, 512.0, 256.0, true};
    for (uint32_t step = 0u; step < 12u; ++step)
        StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
    desc.AnchorPositionWS = WorldPosition{256.0, 10.0, 0.0};
    for (uint32_t step = 0u; step < 9u; ++step)
        StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
    EXPECT_EQ(TerrainAccess::CountPendingHoleTiles(terrainRings), 0u) << "a child without a cell must not hold the hole";

    terrainRings.Shutdown();
    sceneAS->ReleaseTlasChannel(keepAliveChannel);
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// 11. Tight memory budget stalling desired tiles with nothing in flight logs one warning with cap, measured tile
// size, and fix, does not spam across repeated frames, and resets once builds resume.
TEST(GITerrainBlasRingsTests, MemoryBudgetStallLogsOnceAndResetsOnRecovery)
{
    ScopedTerrainRayTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    const TlasSlotHandle keepAliveChannel = sceneAS->AcquireTlasChannel("TerrainBudgetStall.KeepAlive");
    ASSERT_TRUE(keepAliveChannel.IsValid());

    GITerrainBlasRings terrainRings;
    ASSERT_TRUE(terrainRings.Initialize(ctx.Device.get(), sceneAS));
    terrainRings.SetClaimed(true);

    GITerrainBlasRings::TickDesc desc{};
    desc.AnchorPositionWS = WorldPosition{0.0, 10.0, 0.0};
    desc.AnchorSector = Vector3Int{0, 0, 0};
    desc.BaseCellSizeMeters = 1.0f;
    desc.MaxBuildsPerFrame = 1u;
    desc.SampleHeight = &SampleRidgeValleyHeight;

    // Build and compact 1 tile first so uncompacted and compacted tile sizes are measured from the live backend.
    uint64_t frameIndex = 1u;
    StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
    ASSERT_EQ(terrainRings.GetLiveBlasCount(), 1u);
    const uint64_t uncompactedPerTile = TerrainAccess::GetLastUncompactedTileBytes(terrainRings);
    ASSERT_GT(uncompactedPerTile, 0u);

    // Lower cap below (1 compacted + 1 uncompacted + 1 compacted) so after tile 0 compacts no second tile can fit.
    const uint64_t tightCapBytes = uncompactedPerTile;
    TerrainAccess::SetMemoryCapBytes(terrainRings, tightCapBytes);

    std::vector<std::string> warnings;
    TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);

    auto countStallWarnings = [&]() -> uint32_t
    {
        Logger::Log::Flush();
        uint32_t count = 0u;
        for (const std::string& line : warnings)
        {
            if (line.find("GITerrainBlasRings: memory budget stalled") != std::string::npos)
                ++count;
        }
        return count;
    };

    // Drive frames until tile 0 compacts, deferred destroys drain, and the stall warning fires once.
    for (uint32_t step = 0u; step < 24u; ++step)
        StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);

    ASSERT_EQ(terrainRings.GetLiveBlasCount(), 1u);
    ASSERT_EQ(TerrainAccess::GetCompactedTileCount(terrainRings), 1u);
    ASSERT_EQ(TerrainAccess::GetPendingDestroyedBlasBytes(terrainRings), 0u);
    EXPECT_EQ(countStallWarnings(), 1u) << "memory budget stall with nothing in flight must log once";

    bool hasCapAndFix = false;
    for (const std::string& line : warnings)
    {
        if (line.find("GITerrainBlasRings: memory budget stalled") != std::string::npos &&
            line.find("MiB cap") != std::string::npos &&
            line.find("uncompacted") != std::string::npos &&
            line.find("kMemoryCapBytes") != std::string::npos)
        {
            hasCapAndFix = true;
        }
    }
    EXPECT_TRUE(hasCapAndFix) << "stall warning must report cap, measured tile size, and remediation";

    // Repeated stalled frames must not spam additional warnings.
    for (uint32_t step = 0u; step < 6u; ++step)
        StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
    EXPECT_EQ(countStallWarnings(), 1u) << "stalled budget warning must not repeat while still stalled";

    // Raising cap allows a build to succeed, resetting the log-once latch; re-stalling logs one new warning.
    TerrainAccess::SetMemoryCapBytes(terrainRings, GITerrainBlasRings::kMemoryCapBytes);
    StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
    ASSERT_GE(terrainRings.GetLiveBlasCount(), 2u);

    TerrainAccess::SetMemoryCapBytes(terrainRings, tightCapBytes);
    for (uint32_t step = 0u; step < 24u; ++step)
        StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
    EXPECT_EQ(countStallWarnings(), 2u)
        << "budget stall warning latch must reset after a successful build and fire once on a later stall";

    terrainRings.Shutdown();
    sceneAS->ReleaseTlasChannel(keepAliveChannel);
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// 12. Proves zero per-frame heap allocations inside GITerrainBlasRings::Tick across steady, scroll, 16,641-vertex
// tile sampling, staging upload, compaction, eviction, height-edit invalidation, and TLAS row rebuilds (isolating
// GITerrainBlasRings from Metal driver internal C++ allocations inside newAccelerationStructure).
TEST(GITerrainBlasRingsTests, ScrollAndBuildTickZeroHeapAllocations)
{
    ScopedTerrainRayTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    // Fixed-capacity zero-allocation backend matching live uncompacted/compacted tile sizes.
    constexpr uint64_t kStubUncompactedBytes = 2900000ull;
    constexpr uint64_t kStubCompactedBytes = 1400000ull;
    constexpr uint32_t kStubCapacity = 256u;

    class ZeroAllocStubAsBackend final : public IAccelerationStructureBackend
    {
      public:
        struct Entry
        {
            bool Live = false;
            bool Compacted = false;
            uint8_t CompactStep = 0u;
            uint64_t Bytes = 0u;
            uint64_t HandleVal = 0u;
        };

        AccelerationStructureHandle CreateBlas(const BlasDesc& /*desc*/) override
        {
            for (uint32_t i = 0u; i < kStubCapacity; ++i)
            {
                const uint32_t idx = (m_Cursor + i) % kStubCapacity;
                if (!m_Entries[idx].Live)
                {
                    m_Cursor = (idx + 1u) % kStubCapacity;
                    const uint64_t handleVal = (static_cast<uint64_t>(++m_Generation) << 32u) | (idx + 1u);
                    m_Entries[idx] = Entry{true, false, 0u, kStubUncompactedBytes, handleVal};
                    ++m_LiveCount;
                    m_TotalBytes += kStubUncompactedBytes;
                    return AccelerationStructureHandle(handleVal);
                }
            }
            return {};
        }

        bool ReserveBlasScratch(AccelerationStructureHandle /*blas*/, BlasBuildMode /*mode*/) override { return true; }
        void RecordPreBuildBarrier(CommandList& /*cmd*/) override {}
        void RecordBlasBuild(CommandList& /*cmd*/, AccelerationStructureHandle /*blas*/,
                             const BlasTriangleGeometry& /*geometry*/) override
        {
        }

        BlasCompactionResult TryCompactBlas(AccelerationStructureHandle blas) override
        {
            Entry* entry = FindEntry(blas);
            if (!entry || entry->Compacted)
                return {};
            if (entry->CompactStep == 0u)
            {
                entry->CompactStep = 1u;
                m_PendingCompactionWork = true;
                return BlasCompactionResult{BlasCompactionStatus::Pending, {}};
            }
            // Allocate compacted destination handle from the same fixed table.
            for (uint32_t i = 0u; i < kStubCapacity; ++i)
            {
                const uint32_t idx = (m_Cursor + i) % kStubCapacity;
                if (!m_Entries[idx].Live)
                {
                    m_Cursor = (idx + 1u) % kStubCapacity;
                    const uint64_t handleVal = (static_cast<uint64_t>(++m_Generation) << 32u) | (idx + 1u);
                    m_Entries[idx] = Entry{true, true, 2u, kStubCompactedBytes, handleVal};
                    ++m_LiveCount;
                    m_TotalBytes += kStubCompactedBytes;
                    entry->CompactStep = 2u;
                    return BlasCompactionResult{BlasCompactionStatus::Ready, AccelerationStructureHandle(handleVal)};
                }
            }
            return {};
        }

        bool HasPendingCompactionWork() const override { return m_PendingCompactionWork; }
        void RecordBlasCompactionWork(CommandList& /*cmd*/) override { m_PendingCompactionWork = false; }

        uint64_t GetBlasDeviceAddress(AccelerationStructureHandle blas) const override
        {
            return blas.IsValid() ? blas.id : 0u;
        }

        void DestroyBlas(AccelerationStructureHandle blas) override
        {
            Entry* entry = FindEntry(blas);
            if (!entry)
                return;
            if (m_LiveCount > 0u)
                --m_LiveCount;
            m_TotalBytes = (m_TotalBytes >= entry->Bytes) ? (m_TotalBytes - entry->Bytes) : 0u;
            *entry = Entry{};
        }

        uint64_t ReleaseAllStructures() override
        {
            const uint64_t released = m_TotalBytes;
            m_Entries = {};
            m_LiveCount = 0u;
            m_TotalBytes = 0u;
            m_PendingCompactionWork = false;
            return released;
        }

        TlasSlotHandle AcquireTlasSlot(const char* /*debugName*/) override { return {}; }
        void ReleaseTlasSlot(TlasSlotHandle /*slot*/) override {}
        bool PrepareTlas(TlasSlotHandle /*slot*/, uint32_t /*instanceCount*/) override { return false; }
        void RecordTlasBuild(CommandList& /*cmd*/, TlasSlotHandle /*slot*/, BufferHandle /*instanceBuffer*/,
                             uint64_t /*instanceBufferOffset*/, uint32_t /*instanceCount*/) override
        {
        }
        bool IsTlasBuilt(TlasSlotHandle /*slot*/) const override { return false; }
        uint64_t GetTlasDeviceAddress(TlasSlotHandle /*slot*/) const override { return 0u; }
        void CollectGarbage() override {}
        uint64_t GetTotalBlasMemoryBytes() const override { return m_TotalBytes; }
        uint32_t GetLiveBlasCount() const override { return m_LiveCount; }

      private:
        Entry* FindEntry(AccelerationStructureHandle blas)
        {
            if (!blas.IsValid())
                return nullptr;
            const uint32_t idx = static_cast<uint32_t>((blas.id & 0xFFFFFFFFull) - 1ull);
            if (idx >= kStubCapacity || !m_Entries[idx].Live || m_Entries[idx].HandleVal != blas.id)
                return nullptr;
            return &m_Entries[idx];
        }

        std::array<Entry, kStubCapacity> m_Entries{};
        uint32_t m_Cursor = 0u;
        uint32_t m_Generation = 0u;
        uint32_t m_LiveCount = 0u;
        uint64_t m_TotalBytes = 0u;
        bool m_PendingCompactionWork = false;
    };

    ZeroAllocStubAsBackend stubBackend;
    GITerrainBlasRings terrainRings;
    ASSERT_TRUE(terrainRings.Initialize(ctx.Device.get(), nullptr));
    TerrainAccess::SetBackendOverride(terrainRings, &stubBackend);
    terrainRings.SetClaimed(true);

    GITerrainBlasRings::TickDesc desc{};
    desc.AnchorPositionWS = WorldPosition{0.0, 15.0, 0.0};
    desc.AnchorSector = ComputeRenderOriginSector(desc.AnchorPositionWS);
    desc.BaseCellSizeMeters = 1.0f;
    desc.MaxBuildsPerFrame = 4u;
    desc.SampleHeight = SampleRidgeValleyHeight;

    uint64_t frameIndex = 1u;
    auto stepStubFrame = [&](uint64_t* outTickAllocs)
    {
        ctx.RgFrame->BeginFrame(frameIndex++);
        if (outTickAllocs != nullptr)
        {
            const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
            terrainRings.Tick(*ctx.RgFrame, desc);
            *outTickAllocs += scope.Count();
        }
        else
        {
            terrainRings.Tick(*ctx.RgFrame, desc);
        }
        ctx.RgFrame->Execute();
        terrainRings.OnFrameSubmittedRG(*ctx.RgFrame, ctx.Device->LastGraphicsSubmissionToken());
        ctx.Device->WaitForIdle();
    };

    // Warm up shared buffers, RGFrame pass arena, and all 28 compacted tiles.
    for (uint32_t step = 0u; step < 64u; ++step)
    {
        stepStubFrame(nullptr);
        if (terrainRings.GetLiveBlasCount() == GITerrainBlasRings::kMaxTiles &&
            TerrainAccess::GetCompactedTileCount(terrainRings) == GITerrainBlasRings::kMaxTiles &&
            !TerrainAccess::HasQueuedBuilds(terrainRings))
        {
            break;
        }
    }
    ASSERT_EQ(TerrainAccess::GetCompactedTileCount(terrainRings), GITerrainBlasRings::kMaxTiles);

    // Measure 20 toroidal scroll steps (40 ticks exercising two-phase scroll, 16,641-vertex tile sampling,
    // staging upload, BLAS builds, compactions, hole retirements, evictions, and TLAS row rebuilds) plus an edit.
    uint64_t scrollTickAllocs = 0u;
    const uint64_t createsBefore = TerrainAccess::GetTotalBlasCreateCount(terrainRings);
    for (uint32_t step = 1u; step <= 20u; ++step)
    {
        desc.AnchorPositionWS = WorldPosition{static_cast<double>(step) * 256.0, 15.0,
                                              static_cast<double>(step / 3u) * 256.0};
        desc.AnchorSector = ComputeRenderOriginSector(desc.AnchorPositionWS);
        for (uint32_t sub = 0u; sub < 2u; ++sub)
            stepStubFrame(&scrollTickAllocs);
        if (step == 10u)
        {
            TerrainAccess::InvalidateWorldRect(terrainRings, desc.AnchorPositionWS.X - 32.0,
                                               desc.AnchorPositionWS.Z - 32.0, desc.AnchorPositionWS.X + 32.0,
                                               desc.AnchorPositionWS.Z + 32.0);
        }
    }
    const uint64_t createsAfter = TerrainAccess::GetTotalBlasCreateCount(terrainRings);
    EXPECT_GT(createsAfter - createsBefore, 40u) << "scroll ticks must have actively built and compacted tiles";
    RecordProperty("ScrollTickAllocs", static_cast<int64_t>(scrollTickAllocs));
    EXPECT_EQ(scrollTickAllocs, 0u)
        << "GITerrainBlasRings::Tick must allocate 0 heap blocks across steady, scroll, build, compact, and edit ticks";

    terrainRings.Shutdown();
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// 13. Under a tight memory cap that saturates below 28 tiles, a single-step scroll that enters Phase 1 hold must
// break the hold once pending destroys and in-flight work drain, shift Ring 0 forward, and settle without deadlocking.
TEST(GITerrainBlasRingsTests, TightBudgetScrollBreaksHoldAndAdvancesRing0)
{
    ScopedTerrainRayTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    const TlasSlotHandle keepAliveChannel = sceneAS->AcquireTlasChannel("TerrainTightBudgetScroll.KeepAlive");
    ASSERT_TRUE(keepAliveChannel.IsValid());

    GITerrainBlasRings terrainRings;
    ASSERT_TRUE(terrainRings.Initialize(ctx.Device.get(), sceneAS));
    terrainRings.SetClaimed(true);

    GITerrainBlasRings::TickDesc desc{};
    desc.AnchorPositionWS = WorldPosition{0.0, 10.0, 0.0};
    desc.AnchorSector = Vector3Int{0, 0, 0};
    desc.BaseCellSizeMeters = 1.0f;
    desc.MaxBuildsPerFrame = 1u;
    desc.SampleHeight = &SampleRidgeValleyHeight;

    // Measure live uncompacted and compacted tile sizes from one compacted tile.
    uint64_t frameIndex = 1u;
    for (uint32_t step = 0u; step < 24u; ++step)
    {
        StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
        if (TerrainAccess::GetCompactedTileCount(terrainRings) >= 1u &&
            TerrainAccess::GetPendingDestroyedBlasBytes(terrainRings) == 0u)
        {
            break;
        }
    }
    const uint64_t uncompactedPerTile = TerrainAccess::GetLastUncompactedTileBytes(terrainRings);
    const uint64_t compactedPerTile = TerrainAccess::GetLastCompactedTileBytes(terrainRings);
    ASSERT_GT(uncompactedPerTile, 0u);
    ASSERT_GT(compactedPerTile, 0u);

    // Part 1: Reset to empty and apply a cap saturating at 6 compacted Ring 0 tiles (well below 28) so departing
    // Ring 0 tiles (-1,-1) and (-1,0) are Ready and the budget is already stalled before scrolling +256 m.
    terrainRings.Shutdown();
    terrainRings.SetClaimed(true);
    const uint64_t tightCap6 = 6ull * compactedPerTile + uncompactedPerTile;
    TerrainAccess::SetMemoryCapBytes(terrainRings, tightCap6);
    desc.MaxBuildsPerFrame = 4u;

    for (uint32_t step = 0u; step < 64u; ++step)
    {
        StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
        if (terrainRings.GetLiveBlasCount() >= 6u &&
            TerrainAccess::GetCompactedTileCount(terrainRings) == terrainRings.GetLiveBlasCount() &&
            TerrainAccess::GetPendingDestroyedBlasBytes(terrainRings) == 0u)
        {
            break;
        }
    }
    ASSERT_LT(terrainRings.GetLiveBlasCount(), GITerrainBlasRings::kMaxTiles);
    ASSERT_GE(terrainRings.GetLiveBlasCount(), 4u);
    ASSERT_LE(TerrainAccess::ComputeEffectiveTerrainBlasBytes(terrainRings), tightCap6);
    ASSERT_TRUE(TerrainAccess::HasQueuedBuilds(terrainRings))
        << "tight cap must saturate below 28 tiles before scroll";

    // Run extra frames so the budget stall latch is already active prior to scrolling.
    for (uint32_t step = 0u; step < 4u; ++step)
        StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);

    int64_t base0XBefore = 0;
    int64_t base0ZBefore = 0;
    TerrainAccess::GetRingBaseCoords(terrainRings, 0u, base0XBefore, base0ZBefore);
    ASSERT_EQ(base0XBefore, -2);

    // Scroll +256 m in X: frame 1 enters Phase 1 hold, then breaks hold and advances Ring 0 from -2 to 0.
    desc.AnchorPositionWS = WorldPosition{256.0, 10.0, 0.0};
    desc.AnchorSector = ComputeRenderOriginSector(desc.AnchorPositionWS);
    StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
    EXPECT_TRUE(TerrainAccess::IsRing0ShiftPending(terrainRings))
        << "initial scroll frame should enter Phase 1 hold while departing Ready Ring 0 tiles exist";

    auto hasReadyRing0TileAtOrPast = [&](int64_t minTileX) -> bool
    {
        for (const auto& info : TerrainAccess::GetDesiredTiles(terrainRings))
        {
            if (info.RingIndex == 0u && info.Ready && info.TileX >= minTileX)
                return true;
        }
        return false;
    };

    for (uint32_t step = 0u; step < 48u; ++step)
    {
        StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
        if (!TerrainAccess::IsRing0ShiftPending(terrainRings) &&
            TerrainAccess::GetPendingDestroyedBlasBytes(terrainRings) == 0u &&
            hasReadyRing0TileAtOrPast(2))
        {
            break;
        }
    }
    int64_t base0XAfter1 = 0;
    int64_t base0ZAfter1 = 0;
    TerrainAccess::GetRingBaseCoords(terrainRings, 0u, base0XAfter1, base0ZAfter1);
    EXPECT_FALSE(TerrainAccess::IsRing0ShiftPending(terrainRings))
        << "tight-budget scroll must break Phase 1 hold instead of deadlocking forever";
    EXPECT_EQ(base0XAfter1, 0) << "Ring 0 base must advance forward by +2 tiles after breaking tight-budget hold";
    EXPECT_TRUE(hasReadyRing0TileAtOrPast(2)) << "Ring 0 must build Ready tiles around the new +256 m anchor";

    // Second +256 m scroll proves the hold-stall latch reset cleanly after the first scroll.
    desc.AnchorPositionWS = WorldPosition{512.0, 10.0, 0.0};
    desc.AnchorSector = ComputeRenderOriginSector(desc.AnchorPositionWS);
    for (uint32_t step = 0u; step < 48u; ++step)
    {
        StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
        if (!TerrainAccess::IsRing0ShiftPending(terrainRings) &&
            TerrainAccess::GetPendingDestroyedBlasBytes(terrainRings) == 0u &&
            hasReadyRing0TileAtOrPast(4))
        {
            break;
        }
    }
    int64_t base0XAfter2 = 0;
    int64_t base0ZAfter2 = 0;
    TerrainAccess::GetRingBaseCoords(terrainRings, 0u, base0XAfter2, base0ZAfter2);
    EXPECT_FALSE(TerrainAccess::IsRing0ShiftPending(terrainRings));
    EXPECT_EQ(base0XAfter2, 2);
    EXPECT_TRUE(hasReadyRing0TileAtOrPast(4)) << "Ring 0 must build Ready tiles around the +512 m anchor";

    // Part 2: Cap fitting 16 Ring 0 + 2 Ring 1 tiles (still < 28) so scrolling evicts a Ring 1 tile into
    // PendingDestroyedBlas; Ring 0 must wait for pending destroys to drain before breaking the hold.
    terrainRings.Shutdown();
    terrainRings.SetClaimed(true);
    const uint64_t tightCap18 = 18ull * compactedPerTile + uncompactedPerTile;
    TerrainAccess::SetMemoryCapBytes(terrainRings, tightCap18);
    desc.AnchorPositionWS = WorldPosition{0.0, 10.0, 0.0};
    desc.AnchorSector = Vector3Int{0, 0, 0};

    for (uint32_t step = 0u; step < 96u; ++step)
    {
        StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
        if (terrainRings.GetLiveBlasCount() >= 17u &&
            TerrainAccess::GetCompactedTileCount(terrainRings) == terrainRings.GetLiveBlasCount() &&
            TerrainAccess::GetPendingDestroyedBlasBytes(terrainRings) == 0u)
        {
            break;
        }
    }
    ASSERT_LT(terrainRings.GetLiveBlasCount(), GITerrainBlasRings::kMaxTiles);
    ASSERT_GE(terrainRings.GetLiveBlasCount(), 17u);
    ASSERT_LE(TerrainAccess::ComputeEffectiveTerrainBlasBytes(terrainRings), tightCap18);

    desc.AnchorPositionWS = WorldPosition{256.0, 10.0, 0.0};
    desc.AnchorSector = ComputeRenderOriginSector(desc.AnchorPositionWS);
    for (uint32_t step = 0u; step < 64u; ++step)
    {
        StepTerrainOnlyFrame(ctx, *sceneAS, terrainRings, desc, frameIndex);
        if (!TerrainAccess::IsRing0ShiftPending(terrainRings) &&
            TerrainAccess::GetPendingDestroyedBlasBytes(terrainRings) == 0u &&
            hasReadyRing0TileAtOrPast(2))
        {
            break;
        }
    }
    int64_t base0XPart2 = 0;
    int64_t base0ZPart2 = 0;
    TerrainAccess::GetRingBaseCoords(terrainRings, 0u, base0XPart2, base0ZPart2);
    EXPECT_FALSE(TerrainAccess::IsRing0ShiftPending(terrainRings));
    EXPECT_EQ(base0XPart2, 0);
    EXPECT_TRUE(hasReadyRing0TileAtOrPast(2));

    terrainRings.Shutdown();
    sceneAS->ReleaseTlasChannel(keepAliveChannel);
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// 14. A simultaneous single-step scroll entering Phase 1 hold and FootprintBounds expansion must mark surviving
// partial-edge held Ring 0 tiles Dirty before m_ActiveFootprint updates so their clamped vertices rebuild.
TEST(GITerrainBlasRingsTests, SimultaneousScrollAndFootprintResizeMarksHeldRing0Dirty)
{
    if (!ShaderCompileService::IsCompilerAvailable())
        GTEST_SKIP() << "Shader compiler unavailable";

    ScopedTerrainRayTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    GPUScene& scene = *ctx.Services->GetGPUScene();
    scene.BeginFrame();

    auto& traceScene = ctx.Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(ctx.Device.get(), sceneAS, &scene, &ctx.Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "GI.TerrainScrollFootprintResize"));

    GITerrainBlasRings terrainRings;
    ASSERT_TRUE(terrainRings.Initialize(ctx.Device.get(), sceneAS));
    terrainRings.SetClaimed(true);

    // Start at (0, 0) with MaxX = 192 so Ring 0 tiles (1, -2..1) are partial-edge clamped to [128, 192].
    GITerrainBlasRings::TickDesc desc{};
    desc.AnchorPositionWS = WorldPosition{0.0, 10.0, 0.0};
    desc.AnchorSector = Vector3Int{0, 0, 0};
    desc.FootprintBounds = GITerrainFootprintBounds{-256.0, -256.0, 192.0, 256.0, true};
    desc.BaseCellSizeMeters = 1.0f;
    desc.MaxBuildsPerFrame = 4u;
    desc.SampleHeight = &SampleFlatZeroHeight;

    uint64_t frameIndex = 1u;
    for (uint32_t step = 0u; step < 48u; ++step)
    {
        StepTerrainAndTraceSceneFrame(ctx, *sceneAS, traceScene, terrainRings, scene, desc, frameIndex);
        if (TerrainAccess::GetCompactedTileCount(terrainRings) == 16u &&
            TraceSceneAccess::GetBuiltInstanceCount(traceScene, 0u) == 16u)
        {
            break;
        }
    }
    ASSERT_EQ(TerrainAccess::GetCompactedTileCount(terrainRings), 16u);

    RayQueryTest::RayQueryHarness harness = RayQueryTest::CreateMaskedRayQueryHarness(
        *ctx.Device, 1u, "GITerrainScrollFootprintRay", "gi-terrain-scroll-fp.comp", "gi-terrain-scroll-fp-spv");
    const std::vector<RayQueryTest::MaskedRayInputGPU> expandedEdgeRay{
        RayQueryTest::MaskedRayInputGPU{Vector3{224.0f, 80.0f, 64.0f}, 0.01f, Vector3{0.0f, -1.0f, 0.0f}, 200.0f,
                                        kGITraceMaskTerrain, 0u, 0u, 0u},
    };
    const std::vector<RayQueryTest::RayOutputGPU> beforeHits = RayQueryTest::TraceMaskedRays(
        *ctx.Device, harness, traceScene.GetTlasSlot(0u), expandedEdgeRay, "GITerrainScrollFootprint.Before");
    ASSERT_EQ(beforeHits.size(), 1u);
    EXPECT_EQ(beforeHits[0].Hit, 0u) << "x = 224 lies outside initial MaxX = 192 footprint and must miss";

    // On a single tick, scroll +256 m (entering Phase 1 hold) AND expand MaxX from 192 to 256.
    desc.AnchorPositionWS = WorldPosition{256.0, 10.0, 0.0};
    desc.AnchorSector = ComputeRenderOriginSector(desc.AnchorPositionWS);
    desc.FootprintBounds = GITerrainFootprintBounds{-256.0, -256.0, 256.0, 256.0, true};
    StepTerrainAndTraceSceneFrame(ctx, *sceneAS, traceScene, terrainRings, scene, desc, frameIndex);
    EXPECT_TRUE(TerrainAccess::IsRing0ShiftPending(terrainRings))
        << "simultaneous +256 m scroll must enter Phase 1 hold while trailing Ring 1 tiles build";

    for (uint32_t step = 0u; step < 32u; ++step)
    {
        StepTerrainAndTraceSceneFrame(ctx, *sceneAS, traceScene, terrainRings, scene, desc, frameIndex);
        if (!TerrainAccess::IsRing0ShiftPending(terrainRings) && !TerrainAccess::HasQueuedBuilds(terrainRings))
            break;
    }
    EXPECT_FALSE(TerrainAccess::IsRing0ShiftPending(terrainRings));

    // After settling, surviving Ring 0 tile (1, 0) must have rebuilt to [128, 256] so x = 224 hits terrain.
    const std::vector<RayQueryTest::RayOutputGPU> afterHits = RayQueryTest::TraceMaskedRays(
        *ctx.Device, harness, traceScene.GetTlasSlot(0u), expandedEdgeRay, "GITerrainScrollFootprint.After");
    ASSERT_EQ(afterHits.size(), 1u);
    EXPECT_EQ(afterHits[0].Hit, 1u)
        << "partial-edge held Ring 0 tile (1, 0) must rebuild with expanded MaxX = 256 clamping";

    RayQueryTest::DestroyRayQueryHarness(*ctx.Device, harness);
    terrainRings.Shutdown();
    traceScene.Shutdown();
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// A footprint that clamps a tile keeps exactly the cells whose fp32 corners stay apart, a cut cell included.
TEST(GITerrainBlasRingsTests, TileCellRectKeepsOnlyCellsWithArea)
{
    const auto footprint = [](double minX, double minZ, double maxX, double maxZ) {
        return GITerrainFootprintBounds{minX, minZ, maxX, maxZ, true};
    };
    const auto rect = [](uint32_t minX, uint32_t minZ, uint32_t maxX, uint32_t maxZ) {
        return GITerrainTileCellRect{minX, minZ, maxX, maxZ};
    };
    constexpr uint32_t kCells = GITerrainBlasRings::kTileCellsPerSide;

    EXPECT_EQ(TerrainAccess::ComputeTileCellRect(0.0, 0.0, 1.0, GITerrainFootprintBounds{}),
              rect(0u, 0u, kCells, kCells));
    EXPECT_EQ(TerrainAccess::ComputeTileCellRect(0.0, 0.0, 1.0, footprint(-10.0, -10.0, 300.0, 300.0)),
              rect(0u, 0u, kCells, kCells));
    // Edges between cell lines: the cut cells keep their area.
    EXPECT_EQ(TerrainAccess::ComputeTileCellRect(0.0, 0.0, 1.0, footprint(20.3, 30.4, 44.7, 52.6)),
              rect(20u, 30u, 45u, 53u));
    // Edges on cell lines: the cells beyond them collapse.
    EXPECT_EQ(TerrainAccess::ComputeTileCellRect(0.0, 0.0, 1.0, footprint(20.0, 30.0, 45.0, 53.0)),
              rect(20u, 30u, 45u, 53u));
    // Both edges inside one cell.
    EXPECT_EQ(TerrainAccess::ComputeTileCellRect(0.0, 0.0, 1.0, footprint(20.25, 30.25, 20.75, 30.75)),
              rect(20u, 30u, 21u, 31u));
    // A cut thinner than the fp32 spacing of the tile-local vertices collapses.
    EXPECT_EQ(TerrainAccess::ComputeTileCellRect(0.0, 0.0, 1.0, footprint(20.0, 30.0, 45.0 + 1e-9, 53.0)),
              rect(20u, 30u, 45u, 53u));
    EXPECT_TRUE(TerrainAccess::ComputeTileCellRect(0.0, 0.0, 1.0, footprint(128.0 - 1e-9, 0.0, 200.0, 50.0)).IsEmpty());
    // Off the tile, touching it, or a footprint without width.
    EXPECT_TRUE(TerrainAccess::ComputeTileCellRect(0.0, 0.0, 1.0, footprint(200.0, 0.0, 300.0, 50.0)).IsEmpty());
    EXPECT_TRUE(TerrainAccess::ComputeTileCellRect(0.0, 0.0, 1.0, footprint(128.0, 0.0, 300.0, 50.0)).IsEmpty());
    EXPECT_TRUE(TerrainAccess::ComputeTileCellRect(0.0, 0.0, 1.0, footprint(50.0, 0.0, 50.0, 60.0)).IsEmpty());
    // A Ring 1 tile (2 m cells) and a far tile.
    EXPECT_EQ(TerrainAccess::ComputeTileCellRect(-256.0, -256.0, 2.0, footprint(-100.5, -100.5, 100.5, 100.5)),
              rect(77u, 77u, kCells, kCells));
    EXPECT_EQ(TerrainAccess::ComputeTileCellRect(1000064.0, -500096.0, 1.0,
                                                 footprint(1000100.25, -500100.0, 1000500.0, -500000.5)),
              rect(36u, 0u, kCells, 96u));
}

double SamplePlanarSlopeHeight(double worldX, double worldZ, void* /*userData*/)
{
    return 10.0 + 0.05 * worldX + 0.03 * worldZ;
}

// Grid lines at +0.37 m in x and +0.61 m in z stay off cell lines and cell diagonals; each case's footprint edges
// sit at .3 and .7 (or whole meters), so the grid also puts rays inside the cut cells on both sides.
std::vector<double> EdgeTileRayLines(double footprintMin, double footprintMax, double fraction)
{
    std::vector<double> lines;
    const double first = std::floor(footprintMin) - 2.0;
    const double last = std::ceil(footprintMax) + 2.0;
    const double step = std::max(3.0, std::floor((last - first) / 12.0));
    for (double line = first; line <= last; line += step)
        lines.push_back(line + fraction);
    for (const double edgeCell : {std::floor(footprintMin), std::floor(footprintMax)})
    {
        lines.push_back(edgeCell - 1.0 + fraction);
        lines.push_back(edgeCell + fraction);
        lines.push_back(edgeCell + 1.0 + fraction);
    }
    return lines;
}

// Terrains smaller than a tile or crossing tile edges: rays inside hit at the terrain's height, rays outside miss.
TEST(GITerrainBlasRingsTests, EdgeTileRaysHitInsideAndMissOutsideTheTerrain)
{
    if (!ShaderCompileService::IsCompilerAvailable())
        GTEST_SKIP() << "Shader compiler unavailable";

    ScopedTerrainRayTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    GPUScene& scene = *ctx.Services->GetGPUScene();
    scene.BeginFrame();
    auto& traceScene = ctx.Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(ctx.Device.get(), sceneAS, &scene, &ctx.Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "GI.TerrainEdgeTiles"));

    GITerrainBlasRings terrainRings;
    ASSERT_TRUE(terrainRings.Initialize(ctx.Device.get(), sceneAS));
    terrainRings.SetClaimed(true);

    const Vector3Int originSector{0, 0, 0};
    GITerrainBlasRings::TickDesc desc{};
    desc.AnchorPositionWS = WorldPosition{0.0, 20.0, 0.0};
    desc.AnchorSector = originSector;
    desc.BaseCellSizeMeters = 1.0f;
    desc.MaxBuildsPerFrame = 4u;
    desc.SampleHeight = SamplePlanarSlopeHeight;

    struct EdgeCase
    {
        const char* Name;
        GITerrainFootprintBounds Footprint;
        uint32_t ExpectedTiles;
    };
    const std::array<EdgeCase, 7> cases{{
        {"inside one tile", {20.3, 30.3, 44.7, 52.7, true}, 1u},
        {"starts less than an fp32 step before a tile edge", {128.0 - 1e-9, 20.3, 151.7, 44.7, true}, 1u},
        {"crosses a tile edge in x", {116.3, 20.3, 139.7, 44.7, true}, 2u},
        {"crosses a tile edge in z", {20.3, 116.3, 44.7, 139.7, true}, 2u},
        {"crosses tile edges in x and z", {116.3, 116.3, 139.7, 139.7, true}, 4u},
        {"whole rows of Ring 0 and a Ring 1 tile", {-50.0, 100.3, 300.0, 139.7, true}, 7u},
        {"only the far half of a Ring 1 tile", {400.3, 100.3, 420.7, 139.7, true}, 1u},
    }};

    constexpr uint32_t kMaxRays = 512u;
    RayQueryTest::RayQueryHarness harness = RayQueryTest::CreateMaskedRayQueryHarness(
        *ctx.Device, kMaxRays, "GITerrainEdgeRay", "gi-terrain-mask-ray.comp", "gi-terrain-mask-spv");
    constexpr float kRayStartY = 120.0f;
    constexpr double kEdgeMargin = 0.05;

    uint64_t frameIndex = 1u;
    for (const EdgeCase& edgeCase : cases)
    {
        SCOPED_TRACE(edgeCase.Name);
        desc.FootprintBounds = edgeCase.Footprint;
        bool converged = false;
        for (uint32_t step = 0u; step < 200u && !converged; ++step)
        {
            StepTerrainAndTraceSceneFrame(ctx, *sceneAS, traceScene, terrainRings, scene, desc, frameIndex);
            converged = terrainRings.GetLiveBlasCount() == edgeCase.ExpectedTiles &&
                        TerrainAccess::GetReadyTileCount(terrainRings) == edgeCase.ExpectedTiles &&
                        TerrainAccess::GetCompactedTileCount(terrainRings) == edgeCase.ExpectedTiles &&
                        !TerrainAccess::HasQueuedBuilds(terrainRings) &&
                        TerrainAccess::GetInFlightCompactionCount(terrainRings) == 0u &&
                        TraceSceneAccess::GetBuiltInstanceCount(traceScene, 0u) == edgeCase.ExpectedTiles;
        }
        ASSERT_TRUE(converged) << "live " << terrainRings.GetLiveBlasCount() << ", ready "
                               << TerrainAccess::GetReadyTileCount(terrainRings);

        const GITerrainFootprintBounds& fp = edgeCase.Footprint;
        std::vector<RayQueryTest::MaskedRayInputGPU> rays;
        std::vector<bool> inside;
        for (const double z : EdgeTileRayLines(fp.MinZ, fp.MaxZ, 0.61))
        {
            for (const double x : EdgeTileRayLines(fp.MinX, fp.MaxX, 0.37))
            {
                ASSERT_GT(std::min({std::fabs(x - fp.MinX), std::fabs(x - fp.MaxX), std::fabs(z - fp.MinZ),
                                    std::fabs(z - fp.MaxZ)}),
                          kEdgeMargin);
                rays.push_back(RayQueryTest::MaskedRayInputGPU{
                    Vector3{static_cast<float>(x), kRayStartY, static_cast<float>(z)}, 0.01f,
                    Vector3{0.0f, -1.0f, 0.0f}, 300.0f, kGITraceMaskTerrain, 0u, 0u, 0u});
                inside.push_back(x > fp.MinX && x < fp.MaxX && z > fp.MinZ && z < fp.MaxZ);
            }
        }
        ASSERT_LE(rays.size(), kMaxRays);
        const std::vector<RayQueryTest::RayOutputGPU> hits =
            RayQueryTest::TraceMaskedRays(*ctx.Device, harness, traceScene.GetTlasSlot(0u), rays, "GITerrainEdgeRay.Set");
        ASSERT_EQ(hits.size(), rays.size());

        uint32_t insideRays = 0u;
        for (size_t i = 0u; i < rays.size(); ++i)
        {
            const double x = rays[i].Origin.x;
            const double z = rays[i].Origin.z;
            if (!inside[i])
            {
                EXPECT_EQ(hits[i].Hit, 0u) << "ray outside the terrain at (" << x << ", " << z << ") must miss";
                continue;
            }
            ++insideRays;
            EXPECT_EQ(hits[i].Hit, 1u) << "ray inside the terrain at (" << x << ", " << z << ") must hit";
            if (hits[i].Hit == 1u)
            {
                const double hitY = static_cast<double>(kRayStartY) - static_cast<double>(hits[i].HitT);
                EXPECT_NEAR(hitY, SamplePlanarSlopeHeight(x, z, nullptr), 0.01) << "at (" << x << ", " << z << ")";
            }
        }
        EXPECT_GT(insideRays, 0u);
    }
    // Each staging slot makes its index buffer once, at its first cropped tile.
    constexpr uint64_t kSlots = GITerrainBlasRings::kMaxStagingSlots;
    EXPECT_GT(terrainRings.GetStagingBufferBytes(), kSlots * GITerrainBlasRings::kTileVertexBufferBytes);
    EXPECT_LE(terrainRings.GetStagingBufferBytes(),
              kSlots * (GITerrainBlasRings::kTileVertexBufferBytes + GITerrainBlasRings::kTileIndexBufferBytes));

    RayQueryTest::DestroyRayQueryHarness(*ctx.Device, harness);
    terrainRings.Shutdown();
    traceScene.Shutdown();
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}
