// Cross-backend GPU tests for IAccelerationStructureBackend BLAS compaction and
// SceneAccelerationStructureService's static BLAS compaction caller.
#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/DDGIProbeFeature.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "Logger/Logger.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "RayQueryTestHarness.h"
#include "Rendering/Core/AccelerationStructure.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "StaticBlasPoolTestHarness.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace
{
using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Rendering;
using namespace RayQueryTest;
using namespace StaticBlasPoolTest;
namespace RG = GameEngine::Rendering::RenderGraph;
using GameEngine::Mathematics::Vector3;

struct GridBuffers
{
    BufferHandle VertexBuffer{};
    BufferHandle IndexBuffer{};
    BlasTriangleGeometry Geometry{};
    std::vector<Vector3> Vertices;
};

// Creates a subdivided triangle grid at z = zPlane with gentle sinusoidal depth
// variation so BVH nodes are non-degenerate and compaction shrinks storage.
GridBuffers CreateGridGeometry(ScopedAsTestResources& res,
                               uint32_t cellsPerSide,
                               float halfExtent,
                               float zPlane,
                               const char* name)
{
    GridBuffers grid{};
    const uint32_t vertsPerSide = cellsPerSide + 1u;
    grid.Vertices.reserve(static_cast<size_t>(vertsPerSide) * vertsPerSide);
    for (uint32_t row = 0u; row < vertsPerSide; ++row)
    {
        const float v = static_cast<float>(row) / static_cast<float>(cellsPerSide);
        const float y = (v * 2.0f - 1.0f) * halfExtent;
        for (uint32_t col = 0u; col < vertsPerSide; ++col)
        {
            const float u = static_cast<float>(col) / static_cast<float>(cellsPerSide);
            const float x = (u * 2.0f - 1.0f) * halfExtent;
            const float z = zPlane + 0.15f * std::sin(x * 1.3f) * std::cos(y * 1.1f);
            grid.Vertices.emplace_back(x, y, z);
        }
    }

    std::vector<uint32_t> indices;
    indices.reserve(static_cast<size_t>(cellsPerSide) * cellsPerSide * 6u);
    for (uint32_t row = 0u; row < cellsPerSide; ++row)
    {
        for (uint32_t col = 0u; col < cellsPerSide; ++col)
        {
            const uint32_t i0 = row * vertsPerSide + col;
            const uint32_t i1 = i0 + 1u;
            const uint32_t i2 = i0 + vertsPerSide;
            const uint32_t i3 = i2 + 1u;
            indices.push_back(i0);
            indices.push_back(i1);
            indices.push_back(i2);
            indices.push_back(i1);
            indices.push_back(i3);
            indices.push_back(i2);
        }
    }

    BufferDesc vertexDesc{};
    vertexDesc.size = grid.Vertices.size() * sizeof(Vector3);
    vertexDesc.usage = static_cast<uint32_t>(BufferUsage::Vertex | BufferUsage::AccelerationStructureBuildInput
                                             | BufferUsage::ShaderDeviceAddress | BufferUsage::TransferDst);
    vertexDesc.memoryUsage = BufferMemoryUsage::Upload;
    vertexDesc.debugName   = name;
    grid.VertexBuffer      = res.Device->CreateBuffer(vertexDesc);
    EXPECT_TRUE(grid.VertexBuffer.IsValid());
    res.Buffers.push_back(grid.VertexBuffer);
    res.Device->UpdateBuffer(grid.VertexBuffer, 0u, vertexDesc.size, grid.Vertices.data());

    BufferDesc indexDesc{};
    indexDesc.size = indices.size() * sizeof(uint32_t);
    indexDesc.usage = static_cast<uint32_t>(BufferUsage::Index | BufferUsage::AccelerationStructureBuildInput
                                            | BufferUsage::ShaderDeviceAddress | BufferUsage::TransferDst);
    indexDesc.memoryUsage = BufferMemoryUsage::Upload;
    indexDesc.debugName   = name;
    grid.IndexBuffer      = res.Device->CreateBuffer(indexDesc);
    EXPECT_TRUE(grid.IndexBuffer.IsValid());
    res.Buffers.push_back(grid.IndexBuffer);
    res.Device->UpdateBuffer(grid.IndexBuffer, 0u, indexDesc.size, indices.data());

    grid.Geometry.VertexAddress     = res.Device->GetBufferDeviceAddress(grid.VertexBuffer);
    grid.Geometry.VertexStrideBytes = static_cast<uint32_t>(sizeof(Vector3));
    grid.Geometry.FirstVertex       = 0u;
    grid.Geometry.MaxVertex         = static_cast<uint32_t>(grid.Vertices.size() - 1u);
    grid.Geometry.IndexAddress      = res.Device->GetBufferDeviceAddress(grid.IndexBuffer);
    grid.Geometry.FirstIndex        = 0u;
    grid.Geometry.IndexCount        = static_cast<uint32_t>(indices.size());
    grid.Geometry.IndexKind         = IndexType::Uint32;
    return grid;
}

TlasInstanceData MakeIdentityInstance(uint32_t customIndex, uint64_t blasAddress)
{
    TlasInstanceData inst{};
    inst.Transform[0]       = 1.0f;
    inst.Transform[5]       = 1.0f;
    inst.Transform[10]      = 1.0f;
    inst.CustomIndexAndMask = (customIndex & 0x00FFFFFFu) | (0xFFu << 24);
    inst.SbtOffsetAndFlags  = kTlasInstanceFlagTriangleFacingCullDisable << 24;
    inst.BlasAddress        = blasAddress;
    return inst;
}

void RecordAndSubmitBlasBuild(IDevice& device,
                              IAccelerationStructureBackend& backend,
                              AccelerationStructureHandle blas,
                              const BlasTriangleGeometry& geometry,
                              BlasBuildMode mode)
{
    ASSERT_TRUE(backend.ReserveBlasScratch(blas, mode));
    auto commandList = device.CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_NE(commandList, nullptr);
    commandList->Begin();
    backend.RecordPreBuildBarrier(*commandList);
    backend.RecordBlasBuild(*commandList, blas, geometry);
    commandList->End();
    device.ExecuteCommandLists({commandList.get()});
    device.WaitForIdle();
}

void RecordAndSubmitTlasBuild(IDevice& device,
                              IAccelerationStructureBackend& backend,
                              TlasSlotHandle tlasSlot,
                              BufferHandle instanceBuffer,
                              uint32_t instanceCount)
{
    ASSERT_TRUE(backend.PrepareTlas(tlasSlot, instanceCount));
    auto commandList = device.CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_NE(commandList, nullptr);
    commandList->Begin();
    backend.RecordPreBuildBarrier(*commandList);
    backend.RecordTlasBuild(*commandList, tlasSlot, instanceBuffer, 0u, instanceCount);
    commandList->End();
    device.ExecuteCommandLists({commandList.get()});
    device.WaitForIdle();
}

void RecordAndSubmitCompactionWork(IDevice& device, IAccelerationStructureBackend& backend)
{
    auto commandList = device.CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_NE(commandList, nullptr);
    commandList->Begin();
    backend.RecordBlasCompactionWork(*commandList);
    commandList->End();
    device.ExecuteCommandLists({commandList.get()});
    device.WaitForIdle();
}

BlasCompactionResult DriveCompactionToCompletion(IDevice& device,
                                                 IAccelerationStructureBackend& backend,
                                                 AccelerationStructureHandle sourceBlas)
{
    for (uint32_t step = 0u; step < 8u; ++step)
    {
        const BlasCompactionResult result = backend.TryCompactBlas(sourceBlas);
        if (result.Status != BlasCompactionStatus::Pending)
        {
            return result;
        }
        if (backend.HasPendingCompactionWork())
        {
            RecordAndSubmitCompactionWork(device, backend);
        }
        else
        {
            device.WaitForIdle();
        }
    }
    return BlasCompactionResult{BlasCompactionStatus::Pending, {}};
}

bool GraphHasPassNamed(const RG::RGFrame& frame, std::string_view passName)
{
    const auto& graph = frame.Graph();
    for (uint32_t passIndex = 0u; passIndex < graph.PassCount(); ++passIndex)
    {
        const char* rawName = graph.PassName(passIndex);
        if (rawName != nullptr && std::string_view(rawName) == passName)
        {
            return true;
        }
    }
    return false;
}

}  // namespace

TEST(AccelerationStructureCompactionTests, GridCompactionShrinksMemoryAndPreservesRayQueryParity)
{
    if (!ShaderCompileService::IsCompilerAvailable())
    {
        GTEST_SKIP() << "Shader compiler unavailable";
    }
    ScopedAsTestResources res{};
    res.Device = CreateRayQueryDevice(/*enableVulkanValidation=*/true);
    if (!res.Device)
    {
        GTEST_SKIP() << "No device with ray query and an acceleration-structure backend";
    }
    if (res.Device->GetAPI() == GraphicsAPI::Vulkan && !res.Device->GetValidationStats().Enabled)
    {
        GTEST_SKIP() << "Vulkan validation layer unavailable";
    }
    res.Backend = res.Device->GetAccelerationStructureBackend();
    ASSERT_NE(res.Backend, nullptr);
    res.Device->ResetValidationStats();

    constexpr uint32_t kGridCells = 32u;
    const GridBuffers grid        = CreateGridGeometry(res, kGridCells, 4.0f, 0.0f, "CompactGrid.Mesh");
    const AccelerationStructureHandle sourceBlas =
        res.Backend->CreateBlas(BlasDesc{grid.Geometry, BlasBuildFlags::AllowCompaction, "CompactGrid.Blas"});
    ASSERT_TRUE(sourceBlas.IsValid());
    res.Blases.push_back(sourceBlas);

    const uint64_t originalBytes = res.Backend->GetTotalBlasMemoryBytes();
    ASSERT_GT(originalBytes, 0u);
    ASSERT_EQ(res.Backend->GetLiveBlasCount(), 1u);

    RecordAndSubmitBlasBuild(*res.Device, *res.Backend, sourceBlas, grid.Geometry, BlasBuildMode::Build);
    res.Backend->CollectGarbage();

    const TlasSlotHandle tlasSlot = res.Backend->AcquireTlasSlot("CompactGrid.Tlas");
    ASSERT_TRUE(tlasSlot.IsValid());
    res.TlasSlots.push_back(tlasSlot);

    BufferDesc instDesc{};
    instDesc.size        = sizeof(TlasInstanceData);
    instDesc.usage       = static_cast<uint32_t>(BufferUsage::AccelerationStructureBuildInput
                                           | BufferUsage::ShaderDeviceAddress | BufferUsage::TransferDst);
    instDesc.memoryUsage = BufferMemoryUsage::Upload;
    instDesc.debugName   = "CompactGrid.Instance";
    const BufferHandle instBuffer = res.Device->CreateBuffer(instDesc);
    ASSERT_TRUE(instBuffer.IsValid());
    res.Buffers.push_back(instBuffer);

    const TlasInstanceData srcInstance =
        MakeIdentityInstance(77u, res.Backend->GetBlasDeviceAddress(sourceBlas));
    res.Device->UpdateBuffer(instBuffer, 0u, sizeof(srcInstance), &srcInstance);
    RecordAndSubmitTlasBuild(*res.Device, *res.Backend, tlasSlot, instBuffer, 1u);

    constexpr uint32_t kRayCount = 16u;
    const RayQueryHarness harness =
        CreateRayQueryHarness(res, kRayCount, "AsCompactRayQuery", "as-compact-rayquery.comp", "as-compact-spv");
    std::vector<RayInputGPU> rays;
    rays.reserve(kRayCount);
    for (uint32_t idx = 0u; idx < 12u; ++idx)
    {
        const float x = -3.0f + 2.0f * static_cast<float>(idx % 4u);
        const float y = -2.5f + 2.5f * static_cast<float>(idx / 4u);
        rays.push_back(RayInputGPU{Vector3(x, y, -5.0f), 0.01f, Vector3(0.0f, 0.0f, 1.0f), 100.0f});
    }
    for (uint32_t idx = 0u; idx < 4u; ++idx)
    {
        const float x = 10.0f + static_cast<float>(idx);
        rays.push_back(RayInputGPU{Vector3(x, 0.0f, -5.0f), 0.01f, Vector3(0.0f, 0.0f, 1.0f), 100.0f});
    }

    const std::vector<RayOutputGPU> baselineHits =
        TraceRays(*res.Device, harness, tlasSlot, rays, "AsCompactRayQuery.Set");
    ASSERT_EQ(baselineHits.size(), kRayCount);
    for (uint32_t idx = 0u; idx < 12u; ++idx)
    {
        EXPECT_EQ(baselineHits[idx].Hit, 1u) << "baseline inside-grid ray " << idx << " must hit";
        EXPECT_EQ(baselineHits[idx].CustomIndex, 77u);
    }
    for (uint32_t idx = 12u; idx < kRayCount; ++idx)
    {
        EXPECT_EQ(baselineHits[idx].Hit, 0u) << "baseline outside-grid ray " << idx << " must miss";
    }

    // Step 1: First TryCompactBlas enqueues size query; CollectGarbage alone must never resolve it.
    const BlasCompactionResult firstPoll = res.Backend->TryCompactBlas(sourceBlas);
    ASSERT_EQ(firstPoll.Status, BlasCompactionStatus::Pending);
    EXPECT_TRUE(res.Backend->HasPendingCompactionWork());
    for (uint32_t tick = 0u; tick <= IDevice::kMaxSupportedFramesInFlight + 2u; ++tick)
    {
        res.Backend->CollectGarbage();
    }
    const BlasCompactionResult pollBeforeRecord = res.Backend->TryCompactBlas(sourceBlas);
    EXPECT_EQ(pollBeforeRecord.Status, BlasCompactionStatus::Pending)
        << "compaction readiness must come from GPU work, never CollectGarbage ticks";

    // Step 2: Record size query -> submit -> poll allocates and queues compacted copy.
    RecordAndSubmitCompactionWork(*res.Device, *res.Backend);
    const BlasCompactionResult copyQueued = res.Backend->TryCompactBlas(sourceBlas);
    ASSERT_EQ(copyQueued.Status, BlasCompactionStatus::Pending);
    EXPECT_TRUE(res.Backend->HasPendingCompactionWork());

    // Step 3: Record compacted copy -> submit -> poll yields Ready with compacted handle.
    RecordAndSubmitCompactionWork(*res.Device, *res.Backend);
    const BlasCompactionResult ready = res.Backend->TryCompactBlas(sourceBlas);
    ASSERT_EQ(ready.Status, BlasCompactionStatus::Ready);
    ASSERT_TRUE(ready.Handle.IsValid());
    ASSERT_NE(ready.Handle, sourceBlas);
    res.Blases.push_back(ready.Handle);
    EXPECT_FALSE(res.Backend->HasPendingCompactionWork());

    // Source and compacted handles must both report Unavailable once compaction completed.
    EXPECT_EQ(res.Backend->TryCompactBlas(sourceBlas).Status, BlasCompactionStatus::Unavailable);
    EXPECT_EQ(res.Backend->TryCompactBlas(ready.Handle).Status, BlasCompactionStatus::Unavailable);

    const uint64_t bytesWithBoth  = res.Backend->GetTotalBlasMemoryBytes();
    ASSERT_GT(bytesWithBoth, originalBytes);
    const uint64_t compactedBytes = bytesWithBoth - originalBytes;
    EXPECT_LT(compactedBytes, originalBytes) << "32x32 triangle grid BLAS must shrink after compaction";

    const double reductionPct =
        100.0 * (1.0 - static_cast<double>(compactedBytes) / static_cast<double>(originalBytes));
    Logger::Log::Info("AccelerationStructureCompactionTests: 32x32 grid BLAS {} B -> {} B ({:.1f}% reduction)",
                      originalBytes, compactedBytes, reductionPct);
    RecordProperty("OriginalBlasBytes", static_cast<int64_t>(originalBytes));
    RecordProperty("CompactedBlasBytes", static_cast<int64_t>(compactedBytes));

    // Swap TLAS to compacted BLAS, destroy uncompacted source, and verify memory drop + hit parity.
    const TlasInstanceData compactedInstance =
        MakeIdentityInstance(77u, res.Backend->GetBlasDeviceAddress(ready.Handle));
    res.Device->UpdateBuffer(instBuffer, 0u, sizeof(compactedInstance), &compactedInstance);
    RecordAndSubmitTlasBuild(*res.Device, *res.Backend, tlasSlot, instBuffer, 1u);

    res.Backend->DestroyBlas(sourceBlas);
    res.Blases[0] = {};
    for (uint32_t tick = 0u; tick <= IDevice::kMaxSupportedFramesInFlight + 2u; ++tick)
    {
        res.Backend->CollectGarbage();
    }
    EXPECT_EQ(res.Backend->GetLiveBlasCount(), 1u);
    EXPECT_EQ(res.Backend->GetTotalBlasMemoryBytes(), compactedBytes);

    const std::vector<RayOutputGPU> compactedHits =
        TraceRays(*res.Device, harness, tlasSlot, rays, "AsCompactRayQuery.Set");
    ASSERT_EQ(compactedHits.size(), baselineHits.size());
    for (uint32_t idx = 0u; idx < kRayCount; ++idx)
    {
        EXPECT_EQ(compactedHits[idx].Hit, baselineHits[idx].Hit) << "ray " << idx;
        EXPECT_EQ(compactedHits[idx].CustomIndex, baselineHits[idx].CustomIndex) << "ray " << idx;
        EXPECT_NEAR(compactedHits[idx].HitT, baselineHits[idx].HitT, 1e-4f) << "ray " << idx;
    }

    if (res.Device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(res.Device->GetValidationStats().Enabled);
        EXPECT_EQ(res.Device->GetValidationStats().ErrorCount, 0u);
    }
}

TEST(AccelerationStructureCompactionTests, CompactedAllowUpdateBlasSupportsInPlaceRefit)
{
    if (!ShaderCompileService::IsCompilerAvailable())
    {
        GTEST_SKIP() << "Shader compiler unavailable";
    }
    ScopedAsTestResources res{};
    res.Device = CreateRayQueryDevice(/*enableVulkanValidation=*/true);
    if (!res.Device)
    {
        GTEST_SKIP() << "No device with ray query and an acceleration-structure backend";
    }
    if (res.Device->GetAPI() == GraphicsAPI::Vulkan && !res.Device->GetValidationStats().Enabled)
    {
        GTEST_SKIP() << "Vulkan validation layer unavailable";
    }
    res.Backend = res.Device->GetAccelerationStructureBackend();
    ASSERT_NE(res.Backend, nullptr);
    res.Device->ResetValidationStats();

    GridBuffers grid = CreateGridGeometry(res, 32u, 4.0f, 0.0f, "CompactRefit.Mesh");
    const AccelerationStructureHandle sourceBlas = res.Backend->CreateBlas(
        BlasDesc{grid.Geometry, BlasBuildFlags::AllowUpdate | BlasBuildFlags::AllowCompaction, "CompactRefit.Blas"});
    ASSERT_TRUE(sourceBlas.IsValid());
    res.Blases.push_back(sourceBlas);

    const uint64_t originalBytes = res.Backend->GetTotalBlasMemoryBytes();
    RecordAndSubmitBlasBuild(*res.Device, *res.Backend, sourceBlas, grid.Geometry, BlasBuildMode::Build);
    res.Backend->CollectGarbage();

    const BlasCompactionResult compacted = DriveCompactionToCompletion(*res.Device, *res.Backend, sourceBlas);
    ASSERT_EQ(compacted.Status, BlasCompactionStatus::Ready);
    ASSERT_TRUE(compacted.Handle.IsValid());
    res.Blases.push_back(compacted.Handle);
    const uint64_t compactedBytes = res.Backend->GetTotalBlasMemoryBytes() - originalBytes;
    EXPECT_LT(compactedBytes, originalBytes);

    res.Backend->DestroyBlas(sourceBlas);
    res.Blases[0] = {};
    res.Backend->CollectGarbage();

    const TlasSlotHandle tlasSlot = res.Backend->AcquireTlasSlot("CompactRefit.Tlas");
    ASSERT_TRUE(tlasSlot.IsValid());
    res.TlasSlots.push_back(tlasSlot);

    BufferDesc instDesc{};
    instDesc.size        = sizeof(TlasInstanceData);
    instDesc.usage       = static_cast<uint32_t>(BufferUsage::AccelerationStructureBuildInput
                                           | BufferUsage::ShaderDeviceAddress | BufferUsage::TransferDst);
    instDesc.memoryUsage = BufferMemoryUsage::Upload;
    instDesc.debugName   = "CompactRefit.Instance";
    const BufferHandle instBuffer = res.Device->CreateBuffer(instDesc);
    ASSERT_TRUE(instBuffer.IsValid());
    res.Buffers.push_back(instBuffer);

    const TlasInstanceData instance = MakeIdentityInstance(19u, res.Backend->GetBlasDeviceAddress(compacted.Handle));
    res.Device->UpdateBuffer(instBuffer, 0u, sizeof(instance), &instance);
    RecordAndSubmitTlasBuild(*res.Device, *res.Backend, tlasSlot, instBuffer, 1u);

    const RayQueryHarness harness =
        CreateRayQueryHarness(res, 1u, "AsCompactRayQuery", "as-compact-rayquery.comp", "as-compact-spv");
    const std::array<RayInputGPU, 1> probeRay{
        RayInputGPU{Vector3(0.0f, 0.0f, -5.0f), 0.01f, Vector3(0.0f, 0.0f, 1.0f), 100.0f},
    };
    const std::vector<RayOutputGPU> beforeRefit =
        TraceRays(*res.Device, harness, tlasSlot, probeRay, "AsCompactRayQuery.Set");
    ASSERT_EQ(beforeRefit.size(), 1u);
    ASSERT_EQ(beforeRefit[0].Hit, 1u);
    EXPECT_NEAR(beforeRefit[0].HitT, 5.0f, 0.25f);

    // Shift the entire grid +4 units in +Z and refit the compacted AllowUpdate BLAS in place.
    for (Vector3& vertex : grid.Vertices)
    {
        vertex.z += 4.0f;
    }
    res.Device->UpdateBuffer(grid.VertexBuffer, 0u, grid.Vertices.size() * sizeof(Vector3), grid.Vertices.data());
    res.Backend->CollectGarbage();
    RecordAndSubmitBlasBuild(*res.Device, *res.Backend, compacted.Handle, grid.Geometry, BlasBuildMode::Refit);
    RecordAndSubmitTlasBuild(*res.Device, *res.Backend, tlasSlot, instBuffer, 1u);

    const std::vector<RayOutputGPU> afterRefit =
        TraceRays(*res.Device, harness, tlasSlot, probeRay, "AsCompactRayQuery.Set");
    ASSERT_EQ(afterRefit.size(), 1u);
    ASSERT_EQ(afterRefit[0].Hit, 1u);
    EXPECT_NEAR(afterRefit[0].HitT, beforeRefit[0].HitT + 4.0f, 1e-3f)
        << "refit of compacted AllowUpdate BLAS must shift ray hits by +4.0";

    if (res.Device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(res.Device->GetValidationStats().Enabled);
        EXPECT_EQ(res.Device->GetValidationStats().ErrorCount, 0u);
    }
}

TEST(AccelerationStructureCompactionDeathTest, FullBuildIntoCompactedBlasTriggersDebugAssertion)
{
#ifndef NDEBUG
    struct ScopedDeathTestStyle
    {
        std::string Previous = GTEST_FLAG_GET(death_test_style);
        ScopedDeathTestStyle() { GTEST_FLAG_SET(death_test_style, "threadsafe"); }
        ~ScopedDeathTestStyle() { GTEST_FLAG_SET(death_test_style, Previous); }
    } deathStyleScope;
#endif

    ScopedAsTestResources res{};
    res.Device = CreateRayQueryDevice(/*enableVulkanValidation=*/false);
    if (!res.Device)
    {
        GTEST_SKIP() << "No device with ray query and an acceleration-structure backend";
    }
    res.Backend = res.Device->GetAccelerationStructureBackend();
    ASSERT_NE(res.Backend, nullptr);

    const GridBuffers grid = CreateGridGeometry(res, 32u, 4.0f, 0.0f, "CompactDeath.Mesh");
    const AccelerationStructureHandle sourceBlas = res.Backend->CreateBlas(
        BlasDesc{grid.Geometry, BlasBuildFlags::AllowUpdate | BlasBuildFlags::AllowCompaction, "CompactDeath.Blas"});
    ASSERT_TRUE(sourceBlas.IsValid());
    res.Blases.push_back(sourceBlas);

    RecordAndSubmitBlasBuild(*res.Device, *res.Backend, sourceBlas, grid.Geometry, BlasBuildMode::Build);
    res.Backend->CollectGarbage();

    const BlasCompactionResult compacted = DriveCompactionToCompletion(*res.Device, *res.Backend, sourceBlas);
    ASSERT_EQ(compacted.Status, BlasCompactionStatus::Ready);
    ASSERT_TRUE(compacted.Handle.IsValid());
    res.Blases.push_back(compacted.Handle);
    res.Backend->CollectGarbage();

#ifdef NDEBUG
    EXPECT_FALSE(res.Backend->ReserveBlasScratch(compacted.Handle, BlasBuildMode::Build))
        << "Release builds must defensively refuse full Build into a compacted BLAS";
#else
    EXPECT_DEATH((void)res.Backend->ReserveBlasScratch(compacted.Handle, BlasBuildMode::Build), "compacted BLAS");
#endif
}

TEST(AccelerationStructureCompactionTests, LifecycleAndInvalidationCleanUpWithoutErrors)
{
    ScopedAsTestResources res{};
    res.Device = CreateRayQueryDevice(/*enableVulkanValidation=*/true);
    if (!res.Device)
    {
        GTEST_SKIP() << "No device with ray query and an acceleration-structure backend";
    }
    if (res.Device->GetAPI() == GraphicsAPI::Vulkan && !res.Device->GetValidationStats().Enabled)
    {
        GTEST_SKIP() << "Vulkan validation layer unavailable";
    }
    res.Backend = res.Device->GetAccelerationStructureBackend();
    ASSERT_NE(res.Backend, nullptr);
    res.Device->ResetValidationStats();

    const GridBuffers grid = CreateGridGeometry(res, 32u, 4.0f, 0.0f, "CompactLifecycle.Mesh");

    // 1. Invalid, unbuilt, and non-AllowCompaction BLASes all report Unavailable.
    EXPECT_EQ(res.Backend->TryCompactBlas({}).Status, BlasCompactionStatus::Unavailable);

    const AccelerationStructureHandle unbuiltCompactable = res.Backend->CreateBlas(
        BlasDesc{grid.Geometry, BlasBuildFlags::AllowCompaction, "CompactLifecycle.Unbuilt"});
    ASSERT_TRUE(unbuiltCompactable.IsValid());
    EXPECT_EQ(res.Backend->TryCompactBlas(unbuiltCompactable).Status, BlasCompactionStatus::Unavailable);
    EXPECT_FALSE(res.Backend->HasPendingCompactionWork());
    res.Backend->DestroyBlas(unbuiltCompactable);

    const AccelerationStructureHandle nonCompactable =
        res.Backend->CreateBlas(BlasDesc{grid.Geometry, BlasBuildFlags::None, "CompactLifecycle.NoFlag"});
    ASSERT_TRUE(nonCompactable.IsValid());
    RecordAndSubmitBlasBuild(*res.Device, *res.Backend, nonCompactable, grid.Geometry, BlasBuildMode::Build);
    res.Backend->CollectGarbage();
    EXPECT_EQ(res.Backend->TryCompactBlas(nonCompactable).Status, BlasCompactionStatus::Unavailable);
    EXPECT_FALSE(res.Backend->HasPendingCompactionWork());
    res.Backend->DestroyBlas(nonCompactable);

    // 2. DestroyBlas mid-QueryPending before RecordBlasCompactionWork cancels cleanly.
    const AccelerationStructureHandle cancelBeforeRecord = res.Backend->CreateBlas(
        BlasDesc{grid.Geometry, BlasBuildFlags::AllowCompaction, "CompactLifecycle.CancelPreRecord"});
    ASSERT_TRUE(cancelBeforeRecord.IsValid());
    RecordAndSubmitBlasBuild(*res.Device, *res.Backend, cancelBeforeRecord, grid.Geometry, BlasBuildMode::Build);
    res.Backend->CollectGarbage();
    ASSERT_EQ(res.Backend->TryCompactBlas(cancelBeforeRecord).Status, BlasCompactionStatus::Pending);
    EXPECT_TRUE(res.Backend->HasPendingCompactionWork());
    res.Backend->DestroyBlas(cancelBeforeRecord);
    EXPECT_FALSE(res.Backend->HasPendingCompactionWork());
    EXPECT_EQ(res.Backend->TryCompactBlas(cancelBeforeRecord).Status, BlasCompactionStatus::Unavailable);

    // 3. DestroyBlas mid-CopyPending retires the unhanded compacted destination cleanly.
    const AccelerationStructureHandle cancelMidCopy = res.Backend->CreateBlas(
        BlasDesc{grid.Geometry, BlasBuildFlags::AllowCompaction, "CompactLifecycle.CancelMidCopy"});
    ASSERT_TRUE(cancelMidCopy.IsValid());
    RecordAndSubmitBlasBuild(*res.Device, *res.Backend, cancelMidCopy, grid.Geometry, BlasBuildMode::Build);
    res.Backend->CollectGarbage();
    ASSERT_EQ(res.Backend->TryCompactBlas(cancelMidCopy).Status, BlasCompactionStatus::Pending);
    RecordAndSubmitCompactionWork(*res.Device, *res.Backend);
    ASSERT_EQ(res.Backend->TryCompactBlas(cancelMidCopy).Status, BlasCompactionStatus::Pending);
    EXPECT_TRUE(res.Backend->HasPendingCompactionWork());
    res.Backend->DestroyBlas(cancelMidCopy);
    EXPECT_FALSE(res.Backend->HasPendingCompactionWork());
    EXPECT_EQ(res.Backend->TryCompactBlas(cancelMidCopy).Status, BlasCompactionStatus::Unavailable);
    EXPECT_EQ(res.Backend->GetLiveBlasCount(), 0u);
    EXPECT_EQ(res.Backend->GetTotalBlasMemoryBytes(), 0u);

    // 4. ReleaseAllStructures mid-QueryPending and mid-CopyPending clears all compaction state.
    const AccelerationStructureHandle releaseQuery = res.Backend->CreateBlas(
        BlasDesc{grid.Geometry, BlasBuildFlags::AllowCompaction, "CompactLifecycle.ReleaseQuery"});
    const AccelerationStructureHandle releaseCopy = res.Backend->CreateBlas(
        BlasDesc{grid.Geometry, BlasBuildFlags::AllowCompaction, "CompactLifecycle.ReleaseCopy"});
    ASSERT_TRUE(releaseQuery.IsValid());
    ASSERT_TRUE(releaseCopy.IsValid());
    RecordAndSubmitBlasBuild(*res.Device, *res.Backend, releaseQuery, grid.Geometry, BlasBuildMode::Build);
    res.Backend->CollectGarbage();
    RecordAndSubmitBlasBuild(*res.Device, *res.Backend, releaseCopy, grid.Geometry, BlasBuildMode::Build);
    res.Backend->CollectGarbage();
    ASSERT_EQ(res.Backend->TryCompactBlas(releaseCopy).Status, BlasCompactionStatus::Pending);
    RecordAndSubmitCompactionWork(*res.Device, *res.Backend);
    ASSERT_EQ(res.Backend->TryCompactBlas(releaseCopy).Status, BlasCompactionStatus::Pending);
    ASSERT_EQ(res.Backend->TryCompactBlas(releaseQuery).Status, BlasCompactionStatus::Pending);
    EXPECT_TRUE(res.Backend->HasPendingCompactionWork());

    EXPECT_GT(res.Backend->ReleaseAllStructures(), 0u);
    EXPECT_EQ(res.Backend->GetLiveBlasCount(), 0u);
    EXPECT_EQ(res.Backend->GetTotalBlasMemoryBytes(), 0u);
    EXPECT_FALSE(res.Backend->HasPendingCompactionWork());
    EXPECT_EQ(res.Backend->TryCompactBlas(releaseQuery).Status, BlasCompactionStatus::Unavailable);
    EXPECT_EQ(res.Backend->TryCompactBlas(releaseCopy).Status, BlasCompactionStatus::Unavailable);

    for (uint32_t tick = 0u; tick <= IDevice::kMaxSupportedFramesInFlight + 2u; ++tick)
    {
        res.Backend->CollectGarbage();
    }
    res.Device->WaitForIdle();

    if (res.Device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(res.Device->GetValidationStats().Enabled);
        EXPECT_EQ(res.Device->GetValidationStats().ErrorCount, 0u);
    }
}

// Reusing query slot 0 after compacting a small BLAS must gate on GPU completion
// of the second query submission so the larger BLAS never reads the small BLAS's stale size.
TEST(AccelerationStructureCompactionTests, ReusedQuerySlotAfterSmallBlasCompactsLargerBlasWithoutStaleSize)
{
    if (!ShaderCompileService::IsCompilerAvailable())
    {
        GTEST_SKIP() << "Shader compiler unavailable";
    }
    ScopedAsTestResources res{};
    res.Device = CreateRayQueryDevice(/*enableVulkanValidation=*/true);
    if (!res.Device)
    {
        GTEST_SKIP() << "No device with ray query and an acceleration-structure backend";
    }
    if (res.Device->GetAPI() == GraphicsAPI::Vulkan && !res.Device->GetValidationStats().Enabled)
    {
        GTEST_SKIP() << "Vulkan validation layer unavailable";
    }
    res.Backend = res.Device->GetAccelerationStructureBackend();
    ASSERT_NE(res.Backend, nullptr);
    res.Device->ResetValidationStats();

    // Compact a small 8x8 grid first so query slot 0 is allocated, written, and returned to the free list.
    const GridBuffers smallGrid = CreateGridGeometry(res, 8u, 2.0f, 0.0f, "CompactReuse.Small");
    const AccelerationStructureHandle smallSource =
        res.Backend->CreateBlas(BlasDesc{smallGrid.Geometry, BlasBuildFlags::AllowCompaction, "CompactReuse.SmallBlas"});
    ASSERT_TRUE(smallSource.IsValid());
    res.Blases.push_back(smallSource);
    const uint64_t smallOrigBytes = res.Backend->GetTotalBlasMemoryBytes();
    RecordAndSubmitBlasBuild(*res.Device, *res.Backend, smallSource, smallGrid.Geometry, BlasBuildMode::Build);
    res.Backend->CollectGarbage();

    const BlasCompactionResult smallCompacted = DriveCompactionToCompletion(*res.Device, *res.Backend, smallSource);
    ASSERT_EQ(smallCompacted.Status, BlasCompactionStatus::Ready);
    ASSERT_TRUE(smallCompacted.Handle.IsValid());
    res.Blases.push_back(smallCompacted.Handle);
    const uint64_t smallCompactedBytes = res.Backend->GetTotalBlasMemoryBytes() - smallOrigBytes;
    EXPECT_LT(smallCompactedBytes, smallOrigBytes);

    res.Backend->DestroyBlas(smallSource);
    res.Backend->DestroyBlas(smallCompacted.Handle);
    res.Blases.clear();
    for (uint32_t tick = 0u; tick <= IDevice::kMaxSupportedFramesInFlight + 2u; ++tick)
    {
        res.Backend->CollectGarbage();
    }
    ASSERT_EQ(res.Backend->GetTotalBlasMemoryBytes(), 0u);

    // Compact a much larger 48x48 grid reusing query slot 0 WITHOUT calling WaitForIdle() before polling.
    const GridBuffers largeGrid = CreateGridGeometry(res, 48u, 4.0f, 0.0f, "CompactReuse.Large");
    const AccelerationStructureHandle largeSource =
        res.Backend->CreateBlas(BlasDesc{largeGrid.Geometry, BlasBuildFlags::AllowCompaction, "CompactReuse.LargeBlas"});
    ASSERT_TRUE(largeSource.IsValid());
    res.Blases.push_back(largeSource);
    const uint64_t largeOrigBytes = res.Backend->GetTotalBlasMemoryBytes();
    RecordAndSubmitBlasBuild(*res.Device, *res.Backend, largeSource, largeGrid.Geometry, BlasBuildMode::Build);
    res.Backend->CollectGarbage();

    ASSERT_EQ(res.Backend->TryCompactBlas(largeSource).Status, BlasCompactionStatus::Pending);
    ASSERT_TRUE(res.Backend->HasPendingCompactionWork());
    {
        auto queryCmd = res.Device->CreateCommandList(IDevice::QueueType::Graphics);
        ASSERT_NE(queryCmd, nullptr);
        queryCmd->Begin();
        res.Backend->RecordBlasCompactionWork(*queryCmd);
        queryCmd->End();
        res.Device->ExecuteCommandLists({queryCmd.get()});
    }
    // Poll non-blocking immediately after submit (no WaitForIdle) until the copy is queued.
    bool copyQueued = false;
    for (uint32_t spin = 0u; spin < 100000u && !copyQueued; ++spin)
    {
        const BlasCompactionResult poll = res.Backend->TryCompactBlas(largeSource);
        ASSERT_EQ(poll.Status, BlasCompactionStatus::Pending);
        if (res.Backend->HasPendingCompactionWork())
        {
            copyQueued = true;
        }
    }
    ASSERT_TRUE(copyQueued) << "reused query slot must eventually complete and enqueue copy";

    {
        auto copyCmd = res.Device->CreateCommandList(IDevice::QueueType::Graphics);
        ASSERT_NE(copyCmd, nullptr);
        copyCmd->Begin();
        res.Backend->RecordBlasCompactionWork(*copyCmd);
        copyCmd->End();
        res.Device->ExecuteCommandLists({copyCmd.get()});
    }
    BlasCompactionResult largeCompacted{BlasCompactionStatus::Pending, {}};
    for (uint32_t spin = 0u; spin < 100000u && largeCompacted.Status == BlasCompactionStatus::Pending; ++spin)
    {
        largeCompacted = res.Backend->TryCompactBlas(largeSource);
    }
    ASSERT_EQ(largeCompacted.Status, BlasCompactionStatus::Ready);
    ASSERT_TRUE(largeCompacted.Handle.IsValid());
    res.Blases.push_back(largeCompacted.Handle);

    const uint64_t largeCompactedBytes = res.Backend->GetTotalBlasMemoryBytes() - largeOrigBytes;
    EXPECT_GT(largeCompactedBytes, smallCompactedBytes)
        << "48x48 compacted BLAS must reflect its own geometry, never the 8x8 BLAS's stale query slot";
    EXPECT_LT(largeCompactedBytes, largeOrigBytes);

    // Verify ray-query hit on the compacted 48x48 BLAS confirms the copy succeeded without truncation.
    const TlasSlotHandle tlasSlot = res.Backend->AcquireTlasSlot("CompactReuse.Tlas");
    ASSERT_TRUE(tlasSlot.IsValid());
    res.TlasSlots.push_back(tlasSlot);
    BufferDesc instDesc{};
    instDesc.size        = sizeof(TlasInstanceData);
    instDesc.usage       = static_cast<uint32_t>(BufferUsage::AccelerationStructureBuildInput
                                           | BufferUsage::ShaderDeviceAddress | BufferUsage::TransferDst);
    instDesc.memoryUsage = BufferMemoryUsage::Upload;
    instDesc.debugName   = "CompactReuse.Instance";
    const BufferHandle instBuffer = res.Device->CreateBuffer(instDesc);
    ASSERT_TRUE(instBuffer.IsValid());
    res.Buffers.push_back(instBuffer);
    const TlasInstanceData inst = MakeIdentityInstance(33u, res.Backend->GetBlasDeviceAddress(largeCompacted.Handle));
    res.Device->UpdateBuffer(instBuffer, 0u, sizeof(inst), &inst);
    RecordAndSubmitTlasBuild(*res.Device, *res.Backend, tlasSlot, instBuffer, 1u);

    const RayQueryHarness harness =
        CreateRayQueryHarness(res, 1u, "AsCompactRayQuery", "as-compact-rayquery.comp", "as-compact-spv");
    const std::array<RayInputGPU, 1> probeRay{
        RayInputGPU{Vector3(0.0f, 0.0f, -5.0f), 0.01f, Vector3(0.0f, 0.0f, 1.0f), 100.0f},
    };
    const std::vector<RayOutputGPU> hits =
        TraceRays(*res.Device, harness, tlasSlot, probeRay, "AsCompactRayQuery.Set");
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0].Hit, 1u);
    EXPECT_EQ(hits[0].CustomIndex, 33u);

    if (res.Device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(res.Device->GetValidationStats().Enabled);
        EXPECT_EQ(res.Device->GetValidationStats().ErrorCount, 0u);
    }
}

// Recording RecordBlasCompactionWork into an unsubmitted command list must never
// latch completion when an unrelated graphics command list submits and drains.
TEST(AccelerationStructureCompactionTests, UnsubmittedCompactionCommandListDoesNotAdvanceOnUnrelatedGraphicsSubmit)
{
    ScopedAsTestResources res{};
    res.Device = CreateRayQueryDevice(/*enableVulkanValidation=*/true);
    if (!res.Device)
    {
        GTEST_SKIP() << "No device with ray query and an acceleration-structure backend";
    }
    if (res.Device->GetAPI() == GraphicsAPI::Vulkan && !res.Device->GetValidationStats().Enabled)
    {
        GTEST_SKIP() << "Vulkan validation layer unavailable";
    }
    res.Backend = res.Device->GetAccelerationStructureBackend();
    ASSERT_NE(res.Backend, nullptr);
    res.Device->ResetValidationStats();

    const GridBuffers grid = CreateGridGeometry(res, 32u, 4.0f, 0.0f, "CompactUnsubmitted.Mesh");
    const AccelerationStructureHandle sourceBlas =
        res.Backend->CreateBlas(BlasDesc{grid.Geometry, BlasBuildFlags::AllowCompaction, "CompactUnsubmitted.Blas"});
    ASSERT_TRUE(sourceBlas.IsValid());
    res.Blases.push_back(sourceBlas);

    RecordAndSubmitBlasBuild(*res.Device, *res.Backend, sourceBlas, grid.Geometry, BlasBuildMode::Build);
    res.Backend->CollectGarbage();

    // Advance normally through the size query so the compacted copy is queued.
    ASSERT_EQ(res.Backend->TryCompactBlas(sourceBlas).Status, BlasCompactionStatus::Pending);
    RecordAndSubmitCompactionWork(*res.Device, *res.Backend);
    ASSERT_EQ(res.Backend->TryCompactBlas(sourceBlas).Status, BlasCompactionStatus::Pending);
    ASSERT_TRUE(res.Backend->HasPendingCompactionWork());

    // Record the compacted copy into a command list, but do NOT submit it yet.
    auto heldCopyCmd = res.Device->CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_NE(heldCopyCmd, nullptr);
    heldCopyCmd->Begin();
    res.Backend->RecordBlasCompactionWork(*heldCopyCmd);
    heldCopyCmd->End();
    EXPECT_FALSE(res.Backend->HasPendingCompactionWork());

    // Submit and drain an unrelated empty graphics command list.
    {
        auto unrelatedCmd = res.Device->CreateCommandList(IDevice::QueueType::Graphics);
        ASSERT_NE(unrelatedCmd, nullptr);
        unrelatedCmd->Begin();
        unrelatedCmd->End();
        res.Device->ExecuteCommandLists({unrelatedCmd.get()});
        res.Device->WaitForIdle();
    }

    // TryCompactBlas must stay Pending and never hand out the uncopied BLAS as Ready.
    const BlasCompactionResult whileHeld = res.Backend->TryCompactBlas(sourceBlas);
    EXPECT_EQ(whileHeld.Status, BlasCompactionStatus::Pending)
        << "unrelated graphics submission must never mark an unsubmitted compaction copy Ready";

    // Now submit the actual command list that recorded the copy and verify completion.
    res.Device->ExecuteCommandLists({heldCopyCmd.get()});
    res.Device->WaitForIdle();
    const BlasCompactionResult afterRealSubmit = res.Backend->TryCompactBlas(sourceBlas);
    ASSERT_EQ(afterRealSubmit.Status, BlasCompactionStatus::Ready);
    ASSERT_TRUE(afterRealSubmit.Handle.IsValid());
    res.Blases.push_back(afterRealSubmit.Handle);

    if (res.Device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(res.Device->GetValidationStats().Enabled);
        EXPECT_EQ(res.Device->GetValidationStats().ErrorCount, 0u);
    }
}

namespace
{
// RAII owner for DDGI + RenderServices compaction tests so shutdown runs in
// reverse dependency order even after an early ASSERT_* failure.
struct ScopedDdgiCompactionHarness
{
    std::unique_ptr<IDevice> Device;
    std::unique_ptr<RenderServices> Services;
    std::unique_ptr<RG::RGResourcePool> Persistent;
    std::unique_ptr<RG::RGTransientPool> Transient;
    std::unique_ptr<RG::RGUploadRing> UploadRing;
    std::unique_ptr<RG::RGFrame> RgFrame;
    std::unique_ptr<DDGIProbeFeature> Feature;
    bool ServicesInitialized = false;

    ~ScopedDdgiCompactionHarness()
    {
        if (!Device)
        {
            return;
        }
        Device->WaitForIdle();
        Feature.reset();
        RgFrame.reset();
        UploadRing.reset();
        Transient.reset();
        Persistent.reset();
        if (ServicesInitialized && Services)
        {
            Services->Shutdown();
        }
        Services.reset();
        Device->WaitForIdle();
        Device->Shutdown();
    }
};

}  // namespace

TEST(AccelerationStructureCompactionTests, SceneAccelerationStructureServiceCompactsStaticBlasAndBumpsEpoch)
{
    ScopedStaticPoolHarness h{};
    if (!h.Initialize("Test.StaticCompaction"))
    {
        if (!h.Device)
        {
            GTEST_SKIP() << "No device with ray query and an acceleration-structure backend";
        }
        if (h.Device->GetAPI() == GraphicsAPI::Vulkan && !h.Device->GetValidationStats().Enabled)
        {
            GTEST_SKIP() << "Vulkan validation layer unavailable";
        }
        FAIL() << "ScopedStaticPoolHarness initialization failed";
    }
    IAccelerationStructureBackend* backend = h.SceneAS->GetBackend();
    ASSERT_NE(backend, nullptr);
    ASSERT_TRUE(h.Channel.IsValid());

    const MeshGPUHandle meshHandle =
        h.MeshRegistry.RegisterSubmesh({GUID::Generate(), 0}, MakeStaticGridMesh(32u, 4.0f), /*retainCpuMesh=*/true);
    const MeshGPUEntry* meshEntry = h.MeshRegistry.Find(meshHandle);
    ASSERT_NE(meshEntry, nullptr);
    const uint32_t meshIndex = meshEntry->gpuMeshIndex;
    ASSERT_NE(meshIndex, ~0u);

    // Frame 0: sweep creates the static BLAS with AllowCompaction and offers the initial build.
    uint64_t frameIndex = 0u;
    h.SceneAS->BeginFrame();
    ASSERT_EQ(h.SceneAS->GetBlasCount(), 1u);
    const uint64_t initialBytes = h.SceneAS->GetLiveBlasMemoryBytes();
    const uint64_t initialEpoch = h.SceneAS->GetBlasAddressEpoch();
    ASSERT_GT(initialBytes, 0u);
    ExecutePendingStaticBuilds(*h.Device, *h.RgFrame, *h.SceneAS, frameIndex);

    // Frame 1: build confirms Ready and AdvanceCompactions queues the compacted size query.
    h.SceneAS->BeginFrame();
    ASSERT_TRUE(h.SceneAS->IsBlasReady(meshIndex));
    const uint64_t uncompactedAddress = h.SceneAS->GetBlasAddress(meshIndex);
    ASSERT_NE(uncompactedAddress, 0u);
    EXPECT_TRUE(backend->HasPendingCompactionWork());

    bool sawCompactionPass = false;
    bool sawSwapFrame      = false;
    for (uint32_t iter = 0u; iter < 8u && !sawSwapFrame; ++iter)
    {
        h.RgFrame->BeginFrame(frameIndex++);
        h.SceneAS->ScheduleCompaction(*h.RgFrame);
        if (GraphHasPassNamed(*h.RgFrame, "SceneAS.BlasCompact"))
        {
            sawCompactionPass = true;
        }
        h.RgFrame->Execute();
        h.Device->WaitForIdle();

        h.SceneAS->BeginFrame();
        if (h.SceneAS->GetBlasAddressEpoch() > initialEpoch)
        {
            sawSwapFrame = true;
            EXPECT_TRUE(h.SceneAS->BlasBecameReadyThisFrame())
                << "swap frame must signal BlasBecameReadyThisFrame for TLAS refresh";
        }
    }

    EXPECT_TRUE(sawCompactionPass) << "ScheduleCompaction must declare SceneAS.BlasCompact pass";
    ASSERT_TRUE(sawSwapFrame) << "SceneAS static BLAS must complete compaction and bump address epoch";
    EXPECT_NE(h.SceneAS->GetBlasAddress(meshIndex), 0u);
    EXPECT_NE(h.SceneAS->GetBlasAddress(meshIndex), uncompactedAddress);
    EXPECT_EQ(backend->GetLiveBlasCount(), 1u);
    EXPECT_LT(h.SceneAS->GetLiveBlasMemoryBytes(), initialBytes)
        << "compacted static BLAS must reduce GetTotalBlasMemoryBytes";
    EXPECT_FALSE(backend->HasPendingCompactionWork());

    // Steady state: no compaction pass is scheduled once all static BLASes are compacted.
    h.RgFrame->BeginFrame(frameIndex++);
    h.SceneAS->ScheduleCompaction(*h.RgFrame);
    EXPECT_FALSE(GraphHasPassNamed(*h.RgFrame, "SceneAS.BlasCompact"));

    if (h.Device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(h.Device->GetValidationStats().Enabled);
        EXPECT_EQ(h.Device->GetValidationStats().ErrorCount, 0u);
    }
}

// More than kMaxCompactionsInFlight (32) static meshes plus a mid-compaction mesh
// replacement must drain every in-flight wave and compact all live meshes without starvation.
TEST(AccelerationStructureCompactionTests,
     SceneAccelerationStructureServiceCompactsMoreThanBudgetMeshesAndHandlesMidCompactionReload)
{
    constexpr uint32_t kMeshCount = 40u;
    ScopedStaticPoolHarness h{};
    if (!h.Initialize("Test.OverBudgetCompaction", 128u))
    {
        if (!h.Device)
        {
            GTEST_SKIP() << "No device with ray query and an acceleration-structure backend";
        }
        if (h.Device->GetAPI() == GraphicsAPI::Vulkan && !h.Device->GetValidationStats().Enabled)
        {
            GTEST_SKIP() << "Vulkan validation layer unavailable";
        }
        FAIL() << "ScopedStaticPoolHarness initialization failed";
    }
    IAccelerationStructureBackend* backend = h.SceneAS->GetBackend();
    ASSERT_NE(backend, nullptr);
    ASSERT_TRUE(h.Channel.IsValid());

    std::vector<MeshGPUKey> keys;
    std::vector<uint32_t> meshIndices;
    keys.reserve(kMeshCount);
    meshIndices.reserve(kMeshCount);
    for (uint32_t idx = 0u; idx < kMeshCount; ++idx)
    {
        const MeshGPUKey key{GUID::Generate(), 0u};
        const float halfExtent   = 2.0f + 0.05f * static_cast<float>(idx);
        const MeshGPUHandle mh   = h.MeshRegistry.RegisterSubmesh(key, MakeStaticGridMesh(16u, halfExtent), true);
        const MeshGPUEntry* entr = h.MeshRegistry.Find(mh);
        ASSERT_NE(entr, nullptr);
        ASSERT_NE(entr->gpuMeshIndex, ~0u);
        keys.push_back(key);
        meshIndices.push_back(entr->gpuMeshIndex);
    }

    uint64_t frameIndex = 0u;
    h.SceneAS->BeginFrame();
    ASSERT_EQ(h.SceneAS->GetBlasCount(), kMeshCount);
    const uint64_t initialTotalBytes = h.SceneAS->GetLiveBlasMemoryBytes();
    ASSERT_GT(initialTotalBytes, 0u);
    ExecutePendingStaticBuilds(*h.Device, *h.RgFrame, *h.SceneAS, frameIndex);

    // Frame 1 confirms all 40 Ready; Wave 1 (32 entries) enters InFlight while 8 stay NotStarted.
    h.SceneAS->BeginFrame();
    std::vector<uint64_t> uncompactedAddresses;
    uncompactedAddresses.reserve(kMeshCount);
    for (uint32_t meshIndex : meshIndices)
    {
        ASSERT_TRUE(h.SceneAS->IsBlasReady(meshIndex));
        uncompactedAddresses.push_back(h.SceneAS->GetBlasAddress(meshIndex));
    }
    ASSERT_TRUE(backend->HasPendingCompactionWork());

    // Advance one compaction step so Wave 1 queries run, then replace two meshes mid-compaction.
    h.RgFrame->BeginFrame(frameIndex++);
    h.SceneAS->ScheduleCompaction(*h.RgFrame);
    h.RgFrame->Execute();
    h.Device->WaitForIdle();

    ASSERT_TRUE(h.MeshRegistry.UnregisterSubmesh(keys[0]));
    ASSERT_TRUE(h.MeshRegistry.UnregisterSubmesh(keys[kMeshCount - 1u]));
    const MeshGPUHandle replacementFirst =
        h.MeshRegistry.RegisterSubmesh(keys[0], MakeStaticGridMesh(18u, 3.0f), /*retainCpuMesh=*/true);
    const MeshGPUHandle replacementLast =
        h.MeshRegistry.RegisterSubmesh(keys[kMeshCount - 1u], MakeStaticGridMesh(18u, 3.5f), /*retainCpuMesh=*/true);
    ASSERT_TRUE(replacementFirst.IsValid());
    ASSERT_TRUE(replacementLast.IsValid());
    meshIndices[0]               = h.MeshRegistry.Find(replacementFirst)->gpuMeshIndex;
    meshIndices[kMeshCount - 1u] = h.MeshRegistry.Find(replacementLast)->gpuMeshIndex;

    // The two rows hold new content: the first sweep drops their BLASes, and the next one builds them because
    // the content held. Then drive frames until every single mesh finishes compaction.
    h.SceneAS->BeginFrame();
    ASSERT_EQ(h.SceneAS->GetBlasCount(), kMeshCount - 2u);
    h.SceneAS->BeginFrame();
    ASSERT_EQ(h.SceneAS->GetBlasCount(), kMeshCount);
    const uint64_t rebuiltTotalBytes = h.SceneAS->GetLiveBlasMemoryBytes();
    ExecutePendingStaticBuilds(*h.Device, *h.RgFrame, *h.SceneAS, frameIndex);

    const uint64_t epochBeforeWaves = h.SceneAS->GetBlasAddressEpoch();
    uint64_t swapsObserved          = 0u;
    for (uint32_t iter = 0u; iter < 16u; ++iter)
    {
        h.SceneAS->BeginFrame();
        if (h.SceneAS->GetBlasAddressEpoch() > epochBeforeWaves + swapsObserved)
        {
            swapsObserved = h.SceneAS->GetBlasAddressEpoch() - epochBeforeWaves;
        }
        if (!backend->HasPendingCompactionWork() && swapsObserved >= kMeshCount)
        {
            break;
        }
        h.RgFrame->BeginFrame(frameIndex++);
        h.SceneAS->ScheduleCompaction(*h.RgFrame);
        h.RgFrame->Execute();
        h.Device->WaitForIdle();
    }

    EXPECT_EQ(swapsObserved, kMeshCount) << "every one of the 40 static BLASes must complete compaction across waves";
    EXPECT_EQ(backend->GetLiveBlasCount(), kMeshCount);
    EXPECT_LT(h.SceneAS->GetLiveBlasMemoryBytes(), rebuiltTotalBytes);
    EXPECT_FALSE(backend->HasPendingCompactionWork());

    // Steady state: O(1) idle AdvanceCompactions schedules no compaction pass.
    h.SceneAS->BeginFrame();
    h.RgFrame->BeginFrame(frameIndex++);
    h.SceneAS->ScheduleCompaction(*h.RgFrame);
    EXPECT_FALSE(GraphHasPassNamed(*h.RgFrame, "SceneAS.BlasCompact"));

    if (h.Device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(h.Device->GetValidationStats().Enabled);
        EXPECT_EQ(h.Device->GetValidationStats().ErrorCount, 0u);
    }
}

// An in-place content swap under the same mesh row (no unregister, so the pool stays) keeps the
// compaction counts right for an InFlight and a Ready NotStarted BLAS; every live BLAS ends compacted.
TEST(AccelerationStructureCompactionTests,
     SceneAccelerationStructureServiceHandlesInPlaceContentSwapDuringCompaction)
{
    constexpr uint32_t kInFlightBudget = 32u;
    constexpr uint32_t kTotalMeshes    = kInFlightBudget + 1u;
    ScopedStaticPoolHarness h{};
    if (!h.Initialize("Test.InPlaceSwapCompaction", 128u))
    {
        if (!h.Device)
        {
            GTEST_SKIP() << "No device with ray query and an acceleration-structure backend";
        }
        if (h.Device->GetAPI() == GraphicsAPI::Vulkan && !h.Device->GetValidationStats().Enabled)
        {
            GTEST_SKIP() << "Vulkan validation layer unavailable";
        }
        FAIL() << "ScopedStaticPoolHarness initialization failed";
    }
    IAccelerationStructureBackend* backend = h.SceneAS->GetBackend();
    ASSERT_NE(backend, nullptr);
    ASSERT_TRUE(h.Channel.IsValid());

    // Step 1: Register and build exactly kInFlightBudget (32) meshes so every one of them
    // enters CompactionState::InFlight deterministically regardless of hash-map iteration order.
    std::vector<MeshGPUKey> keys;
    std::vector<MeshGPUHandle> handles;
    std::vector<uint32_t> meshIndices;
    keys.reserve(kTotalMeshes);
    handles.reserve(kTotalMeshes);
    meshIndices.reserve(kTotalMeshes);
    for (uint32_t idx = 0u; idx < kInFlightBudget; ++idx)
    {
        const MeshGPUKey key{GUID::Generate(), 0u};
        const float halfExtent    = 2.0f + 0.05f * static_cast<float>(idx);
        const MeshGPUHandle mh    = h.MeshRegistry.RegisterSubmesh(key, MakeStaticGridMesh(16u, halfExtent), true);
        const MeshGPUEntry* entry = h.MeshRegistry.Find(mh);
        ASSERT_NE(entry, nullptr);
        ASSERT_NE(entry->gpuMeshIndex, ~0u);
        keys.push_back(key);
        handles.push_back(mh);
        meshIndices.push_back(entry->gpuMeshIndex);
    }

    uint64_t frameIndex = 0u;
    h.SceneAS->BeginFrame();
    ASSERT_EQ(h.SceneAS->GetBlasCount(), kInFlightBudget);
    ExecutePendingStaticBuilds(*h.Device, *h.RgFrame, *h.SceneAS, frameIndex);

    // Confirm all 32 Ready; AdvanceCompactions fills the entire 32-entry in-flight budget.
    h.SceneAS->BeginFrame();
    ASSERT_EQ(h.SceneAS->GetInFlightCompactionCount(), kInFlightBudget);
    ASSERT_EQ(h.SceneAS->GetUnstartedCompactionCount(), 0u);
    ASSERT_TRUE(backend->HasPendingCompactionWork());

    // Record and run the size-query step so the 32 in-flight meshes advance to live CopyPending work.
    h.RgFrame->BeginFrame(frameIndex++);
    h.SceneAS->ScheduleCompaction(*h.RgFrame);
    h.RgFrame->Execute();
    h.Device->WaitForIdle();

    // Step 2: Register one additional mesh (index 32). Once built and confirmed Ready while all
    // 32 budget slots stay InFlight, this mesh is guaranteed to be Ready and NotStarted.
    const MeshGPUKey extraKey{GUID::Generate(), 0u};
    const MeshGPUHandle extraHandle =
        h.MeshRegistry.RegisterSubmesh(extraKey, MakeStaticGridMesh(16u, 3.65f), /*retainCpuMesh=*/true);
    const MeshGPUEntry* extraEntry = h.MeshRegistry.Find(extraHandle);
    ASSERT_NE(extraEntry, nullptr);
    ASSERT_NE(extraEntry->gpuMeshIndex, ~0u);
    keys.push_back(extraKey);
    handles.push_back(extraHandle);
    meshIndices.push_back(extraEntry->gpuMeshIndex);

    h.SceneAS->BeginFrame();
    ASSERT_EQ(h.SceneAS->GetBlasCount(), kTotalMeshes);
    ASSERT_EQ(h.SceneAS->GetInFlightCompactionCount(), kInFlightBudget);
    ASSERT_EQ(h.SceneAS->GetUnstartedCompactionCount(), 0u);
    ASSERT_FALSE(h.SceneAS->IsBlasReady(meshIndices[kInFlightBudget]));
    ExecutePendingStaticBuilds(*h.Device, *h.RgFrame, *h.SceneAS, frameIndex);

    h.SceneAS->BeginFrame();
    ASSERT_TRUE(h.SceneAS->IsBlasReady(meshIndices[0]));
    ASSERT_TRUE(h.SceneAS->IsBlasReady(meshIndices[kInFlightBudget]));
    ASSERT_EQ(h.SceneAS->GetInFlightCompactionCount(), kInFlightBudget);
    ASSERT_EQ(h.SceneAS->GetUnstartedCompactionCount(), 1u);

    // Step 3: Swap content IN PLACE under the same keys and same GPUScene rows (no UnregisterSubmesh):
    //   - keys[0]: Ready and InFlight (mid-compaction)
    //   - keys[32]: Ready and NotStarted (waiting for budget)
    const MeshGPUHandle swappedInFlightHandle =
        h.MeshRegistry.RegisterSubmesh(keys[0], MakeStaticGridMesh(20u, 3.25f), /*retainCpuMesh=*/true);
    const MeshGPUHandle swappedNotStartedHandle =
        h.MeshRegistry.RegisterSubmesh(keys[kInFlightBudget], MakeStaticGridMesh(20u, 3.75f), /*retainCpuMesh=*/true);
    ASSERT_EQ(swappedInFlightHandle, handles[0]);
    ASSERT_EQ(swappedNotStartedHandle, handles[kInFlightBudget]);
    ASSERT_EQ(h.MeshRegistry.Find(swappedInFlightHandle)->gpuMeshIndex, meshIndices[0]);
    ASSERT_EQ(h.MeshRegistry.Find(swappedNotStartedHandle)->gpuMeshIndex, meshIndices[kInFlightBudget]);

    // Step 4: Next BeginFrame sweeps without dropping the pool: untouched siblings remain Ready,
    // while both stale rows drop their old BLAS and decrement/erase compaction tracking.
    h.SceneAS->BeginFrame();
    EXPECT_FALSE(h.SceneAS->IsBlasReady(meshIndices[0]))
        << "in-place swap of an InFlight BLAS must close Ready until its replacement builds";
    EXPECT_FALSE(h.SceneAS->IsBlasReady(meshIndices[kInFlightBudget]))
        << "in-place swap of a Ready/NotStarted BLAS must close Ready until its replacement builds";
    EXPECT_TRUE(h.SceneAS->IsBlasReady(meshIndices[1]))
        << "in-place swap must not drop untouched siblings in the static BLAS pool";
    EXPECT_EQ(h.SceneAS->GetBlasCount(), kTotalMeshes - 2u);
    EXPECT_EQ(h.SceneAS->GetInFlightCompactionCount(), kInFlightBudget - 1u);
    EXPECT_EQ(h.SceneAS->GetUnstartedCompactionCount(), 0u)
        << "replacing a Ready/NotStarted BLAS in place must decrement m_UnstartedCompactionCount";

    // The swapped content held for one sweep: the two rows get new BLASes.
    h.SceneAS->BeginFrame();
    EXPECT_EQ(h.SceneAS->GetBlasCount(), kTotalMeshes);

    // Build only the two replaced BLASes, then drain all compaction waves to steady state.
    ExecutePendingStaticBuilds(*h.Device, *h.RgFrame, *h.SceneAS, frameIndex);
    const uint64_t epochBeforeDrain = h.SceneAS->GetBlasAddressEpoch();
    uint64_t swapsObserved          = 0u;
    for (uint32_t iter = 0u; iter < 16u; ++iter)
    {
        h.SceneAS->BeginFrame();
        if (h.SceneAS->GetBlasAddressEpoch() > epochBeforeDrain + swapsObserved)
        {
            swapsObserved = h.SceneAS->GetBlasAddressEpoch() - epochBeforeDrain;
        }
        if (!backend->HasPendingCompactionWork() && h.SceneAS->GetInFlightCompactionCount() == 0u
            && swapsObserved >= kTotalMeshes)
        {
            break;
        }
        h.RgFrame->BeginFrame(frameIndex++);
        h.SceneAS->ScheduleCompaction(*h.RgFrame);
        h.RgFrame->Execute();
        h.Device->WaitForIdle();
    }

    EXPECT_EQ(swapsObserved, kTotalMeshes) << "every live BLAS must finish compaction after in-place swaps";
    EXPECT_EQ(backend->GetLiveBlasCount(), kTotalMeshes);
    EXPECT_EQ(h.SceneAS->GetBlasCount(), kTotalMeshes);
    EXPECT_EQ(h.SceneAS->GetInFlightCompactionCount(), 0u);
    EXPECT_EQ(h.SceneAS->GetUnstartedCompactionCount(), 0u);
    EXPECT_FALSE(backend->HasPendingCompactionWork());
    for (uint32_t meshIndex : meshIndices)
    {
        EXPECT_TRUE(h.SceneAS->IsBlasReady(meshIndex));
        EXPECT_NE(h.SceneAS->GetBlasAddress(meshIndex), 0u);
    }

    // Subsequent frame starts no compaction work and schedules no compaction pass.
    h.SceneAS->BeginFrame();
    EXPECT_EQ(h.SceneAS->GetInFlightCompactionCount(), 0u);
    EXPECT_EQ(h.SceneAS->GetUnstartedCompactionCount(), 0u);
    EXPECT_FALSE(backend->HasPendingCompactionWork());
    h.RgFrame->BeginFrame(frameIndex++);
    h.SceneAS->ScheduleCompaction(*h.RgFrame);
    EXPECT_FALSE(GraphHasPassNamed(*h.RgFrame, "SceneAS.BlasCompact"));

    if (h.Device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(h.Device->GetValidationStats().Enabled);
        EXPECT_EQ(h.Device->GetValidationStats().ErrorCount, 0u);
    }
}

TEST(AccelerationStructureCompactionTests, DdgiRefreshesTlasWhenCompactionBumpsBlasAddressEpochWhileIdle)
{
    ScopedDdgiCompactionHarness h{};
    h.Device = CreateRayQueryDevice(/*enableVulkanValidation=*/true);
    if (!h.Device)
    {
        GTEST_SKIP() << "No device with ray query and an acceleration-structure backend";
    }
    if (h.Device->GetAPI() == GraphicsAPI::Vulkan && !h.Device->GetValidationStats().Enabled)
    {
        GTEST_SKIP() << "Vulkan validation layer unavailable";
    }
    h.Device->ResetValidationStats();

    h.Services = std::make_unique<RenderServices>();
    ASSERT_TRUE(h.Services->Initialize(h.Device.get()));
    h.ServicesInitialized = true;
    ASSERT_TRUE(h.Services->EnsureFeature<ImageBasedLightingFeature>().Initialize(h.Device.get()));
    SceneAccelerationStructureService* sceneAS = h.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    const MeshGPUHandle meshHandle = h.Services->GetMeshGPURegistry().RegisterSubmesh(
        {GUID::Generate(), 0}, MakeStaticGridMesh(32u, 4.0f), /*retainCpuMesh=*/true);
    const MeshGPUEntry* meshEntry = h.Services->GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(meshEntry, nullptr);
    ASSERT_NE(meshEntry->gpuMeshIndex, ~0u);

    GPUInstance inst{};
    inst.transform      = Mathematics::Matrix4x4::Identity();
    inst.boundingRadius = 4.0f;
    inst.meshIndex      = meshEntry->gpuMeshIndex;
    inst.runtimeId      = 1u;
    h.Services->GetGPUScene()->AddInstance(inst);

    h.Persistent = std::make_unique<RG::RGResourcePool>(h.Device.get());
    h.Transient  = std::make_unique<RG::RGTransientPool>(h.Device.get());
    h.UploadRing = std::make_unique<RG::RGUploadRing>(h.Device.get(), 2u, 256u * 1024u);
    h.RgFrame    = std::make_unique<RG::RGFrame>(h.Device.get(), h.Persistent.get(), h.Transient.get(), h.UploadRing.get());

    h.Feature = std::make_unique<DDGIProbeFeature>();
    ASSERT_TRUE(h.Feature->Initialize(h.Device.get(), sceneAS, h.Services->GetGPUScene(),
                                      &h.Services->GetMeshGPURegistry(), &h.Services->Materials()));
    DDGIVolumeDesc volume{};
    volume.Enabled = true;
    h.Feature->SetActiveVolume(volume);

    uint64_t frameIndex = 0u;
    // Frame 0: DDGI claims the hardware lane (TLAS channel), so next BeginFrame sweeps the static mesh.
    sceneAS->BeginFrame();
    h.RgFrame->BeginFrame(frameIndex++);
    h.Feature->DeclareProbePasses(*h.RgFrame, *h.Services, 1.0f / 60.0f, sceneAS->BlasBecameReadyThisFrame());
    h.RgFrame->Execute();
    h.Device->WaitForIdle();

    // Frame 1: sweep creates the static BLAS; DDGI claims and records its initial build.
    sceneAS->BeginFrame();
    ASSERT_EQ(sceneAS->GetBlasCount(), 1u);
    h.RgFrame->BeginFrame(frameIndex++);
    h.Feature->DeclareProbePasses(*h.RgFrame, *h.Services, 1.0f / 60.0f, sceneAS->BlasBecameReadyThisFrame());
    ASSERT_TRUE(GraphHasPassNamed(*h.RgFrame, "DDGI.ASBuild"));
    h.RgFrame->Execute();
    h.Device->WaitForIdle();

    // Frame 2: static BLAS confirms Ready; DDGI builds its TLAS against the uncompacted BLAS.
    sceneAS->BeginFrame();
    ASSERT_TRUE(sceneAS->IsBlasReady(meshEntry->gpuMeshIndex));
    h.RgFrame->BeginFrame(frameIndex++);
    h.Feature->DeclareProbePasses(*h.RgFrame, *h.Services, 1.0f / 60.0f, sceneAS->BlasBecameReadyThisFrame());
    ASSERT_TRUE(GraphHasPassNamed(*h.RgFrame, "DDGI.ASBuild"));
    h.RgFrame->Execute();
    h.Device->WaitForIdle();

    // Frame 3: DDGI confirms its TLAS valid and skips DDGI.ASBuild when nothing changed.
    sceneAS->BeginFrame();
    h.RgFrame->BeginFrame(frameIndex++);
    h.Feature->DeclareProbePasses(*h.RgFrame, *h.Services, 1.0f / 60.0f, /*anyBlasBecameReady=*/false);
    EXPECT_FALSE(GraphHasPassNamed(*h.RgFrame, "DDGI.ASBuild"))
        << "steady-state DDGI must not rebuild TLAS before compaction swaps the BLAS";
    h.RgFrame->Execute();
    h.Device->WaitForIdle();

    // Drive compaction to completion WITHOUT calling DDGI on the swap frame, then advance one
    // extra BeginFrame so BlasBecameReadyThisFrame() returns to false before DDGI runs again.
    const uint64_t epochBeforeCompaction = sceneAS->GetBlasAddressEpoch();
    bool compacted                       = false;
    for (uint32_t iter = 0u; iter < 8u && !compacted; ++iter)
    {
        h.RgFrame->BeginFrame(frameIndex++);
        sceneAS->ScheduleCompaction(*h.RgFrame);
        h.RgFrame->Execute();
        h.Device->WaitForIdle();
        sceneAS->BeginFrame();
        compacted = sceneAS->GetBlasAddressEpoch() > epochBeforeCompaction;
    }
    ASSERT_TRUE(compacted) << "static BLAS must finish compaction";
    sceneAS->BeginFrame();
    ASSERT_FALSE(sceneAS->BlasBecameReadyThisFrame());

    // DDGI wakes up with anyBlasBecameReady=false and unchanged GPUScene content epoch:
    // GetBlasAddressEpoch() mismatch must still force DDGI.ASBuild to refresh its TLAS.
    h.RgFrame->BeginFrame(frameIndex++);
    h.Feature->DeclareProbePasses(*h.RgFrame, *h.Services, 1.0f / 60.0f, /*anyBlasBecameReady=*/false);
    EXPECT_TRUE(GraphHasPassNamed(*h.RgFrame, "DDGI.ASBuild"))
        << "DDGI must refresh its TLAS via GetBlasAddressEpoch when compaction swapped while idle";
    h.RgFrame->Execute();
    h.Device->WaitForIdle();

    if (h.Device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(h.Device->GetValidationStats().Enabled);
        EXPECT_EQ(h.Device->GetValidationStats().ErrorCount, 0u);
    }
}
