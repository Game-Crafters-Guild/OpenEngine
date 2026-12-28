// Cross-backend GPU tests for IAccelerationStructureBackend BLAS refit (Metal on macOS,
// Vulkan with validation layers when installed on Windows/Linux).
#include <gtest/gtest.h>

#include "Mathematics/Vector3.h"
#include "RayQueryTestHarness.h"
#include "Rendering/Core/AccelerationStructure.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace
{
using namespace GameEngine::Rendering;
using namespace RayQueryTest;
using GameEngine::Mathematics::Vector3;

struct TriangleBuffers
{
    BufferHandle VertexBuffer{};
    BufferHandle IndexBuffer{};
    BlasTriangleGeometry Geometry{};
};

TriangleBuffers CreateTriangleGeometry(ScopedAsTestResources& res,
                                       const std::array<Vector3, 3>& vertices,
                                       const char* name)
{
    TriangleBuffers created{};
    const std::array<uint16_t, 3> indices{0u, 1u, 2u};

    BufferDesc vertexDesc{};
    vertexDesc.size = sizeof(vertices);
    vertexDesc.usage = static_cast<uint32_t>(BufferUsage::Vertex | BufferUsage::AccelerationStructureBuildInput |
                                             BufferUsage::ShaderDeviceAddress | BufferUsage::TransferDst);
    vertexDesc.memoryUsage = BufferMemoryUsage::Upload;
    vertexDesc.debugName = name;
    created.VertexBuffer = res.Device->CreateBuffer(vertexDesc);
    EXPECT_TRUE(created.VertexBuffer.IsValid());
    res.Buffers.push_back(created.VertexBuffer);
    res.Device->UpdateBuffer(created.VertexBuffer, 0u, sizeof(vertices), vertices.data());

    BufferDesc indexDesc{};
    indexDesc.size = sizeof(indices);
    indexDesc.usage = static_cast<uint32_t>(BufferUsage::Index | BufferUsage::AccelerationStructureBuildInput |
                                            BufferUsage::ShaderDeviceAddress | BufferUsage::TransferDst);
    indexDesc.memoryUsage = BufferMemoryUsage::Upload;
    indexDesc.debugName = name;
    created.IndexBuffer = res.Device->CreateBuffer(indexDesc);
    EXPECT_TRUE(created.IndexBuffer.IsValid());
    res.Buffers.push_back(created.IndexBuffer);
    res.Device->UpdateBuffer(created.IndexBuffer, 0u, sizeof(indices), indices.data());

    created.Geometry.VertexAddress = res.Device->GetBufferDeviceAddress(created.VertexBuffer);
    created.Geometry.VertexStrideBytes = static_cast<uint32_t>(sizeof(Vector3));
    created.Geometry.FirstVertex = 0u;
    created.Geometry.MaxVertex = 2u;
    created.Geometry.IndexAddress = res.Device->GetBufferDeviceAddress(created.IndexBuffer);
    created.Geometry.FirstIndex = 0u;
    created.Geometry.IndexCount = 3u;
    created.Geometry.IndexKind = IndexType::Uint16;
    return created;
}

void BuildBlasAndTlas(IDevice& device,
                      IAccelerationStructureBackend& backend,
                      AccelerationStructureHandle blas,
                      const BlasTriangleGeometry& geometry,
                      BlasBuildMode mode,
                      TlasSlotHandle tlasSlot,
                      BufferHandle instanceBuffer)
{
    ASSERT_TRUE(backend.ReserveBlasScratch(blas, mode));
    ASSERT_TRUE(backend.PrepareTlas(tlasSlot, 1u));
    auto commandList = device.CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_NE(commandList, nullptr);
    commandList->Begin();
    backend.RecordPreBuildBarrier(*commandList);
    backend.RecordBlasBuild(*commandList, blas, geometry);
    backend.RecordTlasBuild(*commandList, tlasSlot, instanceBuffer, 0u, 1u);
    commandList->End();
    device.ExecuteCommandLists({commandList.get()});
    device.WaitForIdle();
}

}  // namespace

TEST(AccelerationStructureRefitTests, BlasRefitUpdatesRayQueryHitFromOriginalToDeformedPosition)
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

    const std::array<Vector3, 3> initialVerts{
        Vector3(-2.0f, -1.0f, 0.0f),
        Vector3(2.0f, -1.0f, 0.0f),
        Vector3(0.0f, 2.0f, 0.0f),
    };
    const TriangleBuffers mesh = CreateTriangleGeometry(res, initialVerts, "CrossRefit.Tri");

    const AccelerationStructureHandle blas =
        res.Backend->CreateBlas(BlasDesc{mesh.Geometry, BlasBuildFlags::AllowUpdate, "CrossRefit.Blas"});
    ASSERT_TRUE(blas.IsValid());
    res.Blases.push_back(blas);
    const uint64_t blasAddress = res.Backend->GetBlasDeviceAddress(blas);
    ASSERT_NE(blasAddress, 0u);

    const TlasSlotHandle tlasSlot = res.Backend->AcquireTlasSlot("CrossRefit.Tlas");
    ASSERT_TRUE(tlasSlot.IsValid());
    res.TlasSlots.push_back(tlasSlot);

    BufferDesc instDesc{};
    instDesc.size = sizeof(TlasInstanceData);
    instDesc.usage = static_cast<uint32_t>(BufferUsage::AccelerationStructureBuildInput |
                                           BufferUsage::ShaderDeviceAddress | BufferUsage::TransferDst);
    instDesc.memoryUsage = BufferMemoryUsage::Upload;
    instDesc.debugName = "CrossRefit.Instances";
    const BufferHandle instBuffer = res.Device->CreateBuffer(instDesc);
    ASSERT_TRUE(instBuffer.IsValid());
    res.Buffers.push_back(instBuffer);

    TlasInstanceData instance{};
    instance.Transform[0] = 1.0f;
    instance.Transform[5] = 1.0f;
    instance.Transform[10] = 1.0f;
    instance.CustomIndexAndMask = (0xFFu << 24) | 7u;
    instance.SbtOffsetAndFlags = kTlasInstanceFlagTriangleFacingCullDisable << 24;
    instance.BlasAddress = blasAddress;
    res.Device->UpdateBuffer(instBuffer, 0u, sizeof(TlasInstanceData), &instance);

    const RayQueryHarness harness =
        CreateRayQueryHarness(res, 2u, "AsRefitRayQuery", "as-refit-rayquery.comp", "as-refit-spv");
    ASSERT_TRUE(harness.Pipeline.IsValid());

    const std::array<RayInputGPU, 2> rays{{
        {Vector3(0.0f, 0.0f, -5.0f), 0.01f, Vector3(0.0f, 0.0f, 1.0f), 100.0f},
        {Vector3(10.0f, 0.0f, -5.0f), 0.01f, Vector3(0.0f, 0.0f, 1.0f), 100.0f},
    }};

    // Frame 0: initial full Build.
    ASSERT_NO_FATAL_FAILURE(
        BuildBlasAndTlas(*res.Device, *res.Backend, blas, mesh.Geometry, BlasBuildMode::Build, tlasSlot, instBuffer));
    {
        const std::vector<RayOutputGPU> hits = TraceRays(*res.Device, harness, tlasSlot, rays, "AsRefitRayQuery.Set");
        ASSERT_EQ(hits.size(), 2u);
        EXPECT_EQ(hits[0].Hit, 1u) << "ray at x=0 must hit original triangle";
        EXPECT_EQ(hits[0].CustomIndex, 7u);
        EXPECT_NEAR(hits[0].HitT, 5.0f, 1e-3f);
        EXPECT_EQ(hits[1].Hit, 0u) << "ray at x=10 must miss original triangle";
    }

    // Frame 1: move triangle vertices to x=10 and Refit in place.
    const std::array<Vector3, 3> deformedVerts{
        Vector3(8.0f, -1.0f, 0.0f),
        Vector3(12.0f, -1.0f, 0.0f),
        Vector3(10.0f, 2.0f, 0.0f),
    };
    res.Device->UpdateBuffer(mesh.VertexBuffer, 0u, sizeof(deformedVerts), deformedVerts.data());
    res.Backend->CollectGarbage();
    ASSERT_NO_FATAL_FAILURE(
        BuildBlasAndTlas(*res.Device, *res.Backend, blas, mesh.Geometry, BlasBuildMode::Refit, tlasSlot, instBuffer));
    {
        const std::vector<RayOutputGPU> hits = TraceRays(*res.Device, harness, tlasSlot, rays, "AsRefitRayQuery.Set");
        ASSERT_EQ(hits.size(), 2u);
        EXPECT_EQ(hits[0].Hit, 0u) << "after refit, ray at original x=0 position must miss";
        EXPECT_EQ(hits[1].Hit, 1u) << "after refit, ray at deformed x=10 position must hit";
        EXPECT_EQ(hits[1].CustomIndex, 7u);
        EXPECT_NEAR(hits[1].HitT, 5.0f, 1e-3f);
    }

    if (res.Device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(res.Device->GetValidationStats().Enabled);
        EXPECT_EQ(res.Device->GetValidationStats().ErrorCount, 0u)
            << "BLAS refit must produce zero Vulkan validation errors";
    }
}

TEST(AccelerationStructureRefitTests, BlasFlagsCombinationsAndInvalidHandlesBehaveCleanly)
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

    const std::array<Vector3, 3> verts{
        Vector3(-1.0f, -1.0f, 0.0f),
        Vector3(1.0f, -1.0f, 0.0f),
        Vector3(0.0f, 1.0f, 0.0f),
    };
    const TriangleBuffers mesh = CreateTriangleGeometry(res, verts, "FlagCombo.Tri");

    const std::array<BlasDesc, 5> descs{{
        {mesh.Geometry, BlasBuildFlags::None, nullptr},
        {mesh.Geometry, BlasBuildFlags::AllowCompaction, ""},
        {mesh.Geometry, BlasBuildFlags::PreferFastBuild, "FlagCombo.Fast"},
        {mesh.Geometry, BlasBuildFlags::AllowUpdate | BlasBuildFlags::AllowCompaction, "FlagCombo.UpdComp"},
        {mesh.Geometry, BlasBuildFlags::AllowUpdate | BlasBuildFlags::PreferFastBuild, "FlagCombo.UpdFast"},
    }};

    std::vector<AccelerationStructureHandle> handles;
    handles.reserve(descs.size());
    for (const BlasDesc& desc : descs)
    {
        const AccelerationStructureHandle handle = res.Backend->CreateBlas(desc);
        ASSERT_TRUE(handle.IsValid());
        res.Blases.push_back(handle);
        ASSERT_TRUE(res.Backend->ReserveBlasScratch(handle, BlasBuildMode::Build));
        handles.push_back(handle);
    }
    {
        auto commandList = res.Device->CreateCommandList(IDevice::QueueType::Graphics);
        ASSERT_NE(commandList, nullptr);
        commandList->Begin();
        res.Backend->RecordPreBuildBarrier(*commandList);
        for (const AccelerationStructureHandle handle : handles)
        {
            res.Backend->RecordBlasBuild(*commandList, handle, mesh.Geometry);
        }
        commandList->End();
        res.Device->ExecuteCommandLists({commandList.get()});
        res.Device->WaitForIdle();
    }

    // Refit both AllowUpdate variants (including AllowUpdate | AllowCompaction).
    res.Backend->CollectGarbage();
    ASSERT_TRUE(res.Backend->ReserveBlasScratch(handles[3], BlasBuildMode::Refit));
    ASSERT_TRUE(res.Backend->ReserveBlasScratch(handles[4], BlasBuildMode::Refit));
    {
        auto commandList = res.Device->CreateCommandList(IDevice::QueueType::Graphics);
        ASSERT_NE(commandList, nullptr);
        commandList->Begin();
        res.Backend->RecordPreBuildBarrier(*commandList);
        res.Backend->RecordBlasBuild(*commandList, handles[3], mesh.Geometry);
        res.Backend->RecordBlasBuild(*commandList, handles[4], mesh.Geometry);
        commandList->End();
        res.Device->ExecuteCommandLists({commandList.get()});
        res.Device->WaitForIdle();
    }

    // Invalid and destroyed handles return false / no-op without asserting.
    EXPECT_FALSE(res.Backend->ReserveBlasScratch(AccelerationStructureHandle{}, BlasBuildMode::Build));
    EXPECT_FALSE(res.Backend->ReserveBlasScratch(AccelerationStructureHandle{}, BlasBuildMode::Refit));
    const AccelerationStructureHandle destroyedHandle = handles[0];
    res.Backend->DestroyBlas(destroyedHandle);
    res.Blases[0] = {};
    EXPECT_FALSE(res.Backend->ReserveBlasScratch(destroyedHandle, BlasBuildMode::Build));
    EXPECT_FALSE(res.Backend->ReserveBlasScratch(destroyedHandle, BlasBuildMode::Refit));
    {
        auto commandList = res.Device->CreateCommandList(IDevice::QueueType::Graphics);
        ASSERT_NE(commandList, nullptr);
        commandList->Begin();
        res.Backend->RecordBlasBuild(*commandList, AccelerationStructureHandle{}, mesh.Geometry);
        res.Backend->RecordBlasBuild(*commandList, destroyedHandle, mesh.Geometry);
        commandList->End();
    }

    if (res.Device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(res.Device->GetValidationStats().Enabled);
        EXPECT_EQ(res.Device->GetValidationStats().ErrorCount, 0u);
    }
}

// Cross-backend death test covering all four BLAS refit and reservation assertions
// on both Vulkan (Windows/Linux) and Metal (macOS) debug builds.
TEST(AccelerationStructureRefitDeathTest, BlasRefitMisuseTriggersDebugAssertions)
{
#ifdef NDEBUG
    GTEST_SKIP() << "Contract misuse assertions are active only in debug builds";
#else
    struct ScopedDeathTestStyle
    {
        std::string Previous = GTEST_FLAG_GET(death_test_style);
        ScopedDeathTestStyle() { GTEST_FLAG_SET(death_test_style, "threadsafe"); }
        ~ScopedDeathTestStyle() { GTEST_FLAG_SET(death_test_style, Previous); }
    } deathStyleScope;

    ScopedAsTestResources res{};
    res.Device = CreateRayQueryDevice(/*enableVulkanValidation=*/false);
    if (!res.Device)
    {
        GTEST_SKIP() << "No device with ray query and an acceleration-structure backend";
    }
    res.Backend = res.Device->GetAccelerationStructureBackend();
    ASSERT_NE(res.Backend, nullptr);

    const std::array<Vector3, 3> verts{
        Vector3(-1.0f, -1.0f, 0.0f),
        Vector3(1.0f, -1.0f, 0.0f),
        Vector3(0.0f, 1.0f, 0.0f),
    };
    const TriangleBuffers mesh = CreateTriangleGeometry(res, verts, "CrossRefitMisuse.Tri");

    const AccelerationStructureHandle staticBlas =
        res.Backend->CreateBlas(BlasDesc{mesh.Geometry, BlasBuildFlags::None, "CrossRefitMisuse.Static"});
    const AccelerationStructureHandle unbuiltUpdateBlas =
        res.Backend->CreateBlas(BlasDesc{mesh.Geometry, BlasBuildFlags::AllowUpdate, "CrossRefitMisuse.Unbuilt"});
    const AccelerationStructureHandle unreservedBlas =
        res.Backend->CreateBlas(BlasDesc{mesh.Geometry, BlasBuildFlags::AllowUpdate, "CrossRefitMisuse.Unreserved"});
    ASSERT_TRUE(staticBlas.IsValid());
    ASSERT_TRUE(unbuiltUpdateBlas.IsValid());
    ASSERT_TRUE(unreservedBlas.IsValid());
    res.Blases.push_back(staticBlas);
    res.Blases.push_back(unbuiltUpdateBlas);
    res.Blases.push_back(unreservedBlas);

    // Record initial Build for staticBlas so only the missing AllowUpdate flag triggers Refit failure.
    ASSERT_TRUE(res.Backend->ReserveBlasScratch(staticBlas, BlasBuildMode::Build));
    {
        auto commandList = res.Device->CreateCommandList(IDevice::QueueType::Graphics);
        ASSERT_NE(commandList, nullptr);
        commandList->Begin();
        res.Backend->RecordPreBuildBarrier(*commandList);
        res.Backend->RecordBlasBuild(*commandList, staticBlas, mesh.Geometry);
        commandList->End();
        res.Device->ExecuteCommandLists({commandList.get()});
        res.Device->WaitForIdle();
    }
    res.Backend->CollectGarbage();

    // 1. Refit without AllowUpdate.
    EXPECT_DEATH((void)res.Backend->ReserveBlasScratch(staticBlas, BlasBuildMode::Refit), "AllowUpdate");

    // 2. Refit before initial Build was recorded.
    EXPECT_DEATH((void)res.Backend->ReserveBlasScratch(unbuiltUpdateBlas, BlasBuildMode::Refit),
                 "BlasBuildMode::Build before Refit");

    // 3. Double ReserveBlasScratch on the same live BLAS in the same frame.
    ASSERT_TRUE(res.Backend->ReserveBlasScratch(unbuiltUpdateBlas, BlasBuildMode::Build));
    EXPECT_DEATH((void)res.Backend->ReserveBlasScratch(unbuiltUpdateBlas, BlasBuildMode::Build), "already reserved");

    // 4. RecordBlasBuild on a live BLAS not reserved in the current frame.
    {
        auto commandList = res.Device->CreateCommandList(IDevice::QueueType::Graphics);
        ASSERT_NE(commandList, nullptr);
        commandList->Begin();
        EXPECT_DEATH(res.Backend->RecordBlasBuild(*commandList, unreservedBlas, mesh.Geometry), "not reserved");
        commandList->End();
    }
#endif
}
