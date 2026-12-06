// Device coverage for the world position of a vertex on the sector path of adapter_vertex.glsl, through
// sector_vertex_world_position_probe.comp. A world Y far from the render origin's Y loses its low bits when
// the adapter recomposes it from the sector and the relative position; the modifier's own world position keeps them.

#include "Engine/Rendering/RenderOrigin.h"

#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#include "StagedTestPaths.h"
#include "TestDeviceHelper.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using Mathematics::Vector3;
using Mathematics::Vector4;
using Mathematics::WorldPosition;

namespace
{

// The GPU part of the camera block (camera_ubo_fields.glsl).
constexpr size_t kCameraBlockBytes = Rendering::kCameraDataGpuBytes;

// Mirrors SectorVertexCase in sector_vertex_world_position_probe.comp.
struct SectorVertexCase
{
    Vector4 Position{};
    int32_t Sector[4] = {};
    Vector4 WorldPosition{};
};
static_assert(sizeof(SectorVertexCase) == 48);

// Mirrors SectorVertexResult in sector_vertex_world_position_probe.comp.
struct SectorVertexResult
{
    Vector4 World{};
    Vector4 RelativeWorld{};
};
static_assert(sizeof(SectorVertexResult) == 32);

// The device outputs for one sector vertex case.
struct SectorVertexProbeOutput
{
    Vector3 World{};
    Vector3 RelativeWorld{};
};

// A sea at 37.3 m (not exact in 32 bits) under the P1b eye's X and Z.
constexpr Vector3 kSeaVertex{12.37f, 37.3f, -19.83f};

CameraData CameraAt(const WorldPosition& eye)
{
    const Vector3 eyePosition = eye - WorldPosition{};
    CameraData camera{};
    camera.view = Mathematics::MakeLookAtLH(eyePosition, eyePosition + Vector3{0.0f, -0.5f, 1.0f}, Vector3{0.0f, 1.0f, 0.0f});
    camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0472f, 1.0f, 0.1f, 10000.0f);
    camera.viewProj = camera.proj * camera.view;
    Engine::Renderer::SetCameraEye(camera, eye);
    return camera;
}

// A vertex in sector (0, 0, 0) whose position is its world position, as the ocean hands it.
SectorVertexCase SeaVertexCase(bool useWorldPosition)
{
    SectorVertexCase vertexCase{};
    vertexCase.Position = Vector4{kSeaVertex, useWorldPosition ? 1.0f : 0.0f};
    vertexCase.WorldPosition = Vector4{kSeaVertex, 0.0f};
    return vertexCase;
}

// The render-origin-relative coordinate of GE_RelFromSectorLocal in 32-bit arithmetic for a vertex in sector 0.
float RelativeFromSectorZero(float position, int32_t originSector)
{
    constexpr float kSectorSize = static_cast<float>(Mathematics::kWorldSectorSize);
    return static_cast<float>(-originSector) * kSectorSize + position;
}

// The recomposition of GE_ClipFromSectorLocal in 32-bit arithmetic for one axis of a vertex in sector 0.
float RecomposedFromSectorZero(float position, int32_t originSector)
{
    constexpr float kSectorSize = static_cast<float>(Mathematics::kWorldSectorSize);
    return RelativeFromSectorZero(position, originSector) + static_cast<float>(originSector) * kSectorSize;
}

uint32_t Bits(float value)
{
    return std::bit_cast<uint32_t>(value);
}

class SectorVertexWorldPositionComputeTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";

        ShaderPackage package{};
        std::string error;
        if (!LoadShaderPkg("Shaders/sector_vertex_world_position_probe.shaderpkg", ShaderSourceKind::SpirV, package, &error))
            FAIL() << "sector_vertex_world_position_probe.shaderpkg not available: " << error;
        const auto computeStage = package.stageBytes.find("cs");
        ASSERT_NE(computeStage, package.stageBytes.end());

        m_Layout.debugName = "SectorVertexWorldPositionProbe_SetLayout";
        for (uint32_t i = 0; i < 3u; ++i)
            m_Layout.bindings.push_back({i, DescriptorType::StorageBuffer, 1u, kShaderStageCompute});
        ComputePipelineDesc pipelineDesc{};
        pipelineDesc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(computeStage->second);
        pipelineDesc.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(m_Layout));
        pipelineDesc.DebugName = "SectorVertexWorldPositionProbe";
        m_Pipeline = m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(pipelineDesc));
        ASSERT_TRUE(m_Pipeline.IsValid());
    }

    void TearDown() override
    {
        for (BufferHandle& buffer : m_Buffers)
            if (buffer.IsValid())
                m_Device->DestroyBuffer(buffer);
        if (m_Device)
            m_Device->Shutdown();
    }

    BufferHandle MakeHostBuffer(size_t bytes, const void* data, const char* name)
    {
        BufferDesc bufferDesc{};
        bufferDesc.size = bytes;
        bufferDesc.usage = static_cast<uint32_t>(BufferUsage::Storage) | static_cast<uint32_t>(BufferUsage::TransferDst);
        bufferDesc.memoryUsage = BufferMemoryUsage::Upload;
        bufferDesc.debugName = name;
        BufferHandle buffer = m_Device->CreateBuffer(bufferDesc);
        m_Buffers.push_back(buffer);
        void* mapped = buffer.IsValid() ? m_Device->MapBuffer(buffer) : nullptr;
        if (mapped)
        {
            std::memcpy(mapped, data, bytes);
            m_Device->UnmapBuffer(buffer);
        }
        return buffer;
    }

    // The fragment world position and render-origin-relative position that the device computes for the vertex.
    std::optional<SectorVertexProbeOutput> DeviceProbeOutput(const CameraData& camera,
                                                             const SectorVertexCase& vertexCase)
    {
        const BufferHandle cameraBuffer =
            MakeHostBuffer(kCameraBlockBytes, &camera, "SectorVertexWorldPositionProbe.Camera");
        const BufferHandle caseBuffer =
            MakeHostBuffer(sizeof(vertexCase), &vertexCase, "SectorVertexWorldPositionProbe.Case");
        const SectorVertexResult cleared{};
        const BufferHandle outputBuffer =
            MakeHostBuffer(sizeof(cleared), &cleared, "SectorVertexWorldPositionProbe.Result");

        DescriptorSetDesc setDesc{};
        setDesc.layout = m_Layout;
        setDesc.transient = true;
        setDesc.debugName = "SectorVertexWorldPositionProbe.DS";
        const DescriptorSetHandle descriptorSet = m_Device->CreateDescriptorSet(setDesc);
        m_Device->UpdateStorageBufferBinding(descriptorSet, 0, cameraBuffer, 0, kCameraBlockBytes);
        m_Device->UpdateStorageBufferBinding(descriptorSet, 1, caseBuffer, 0, sizeof(vertexCase));
        m_Device->UpdateStorageBufferBinding(descriptorSet, 2, outputBuffer, 0, sizeof(cleared));

        auto commandList = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        commandList->Begin();
        commandList->SetPipeline(m_Pipeline);
        commandList->BindDescriptorSet(0, descriptorSet, m_Pipeline);
        commandList->Dispatch(1, 1, 1);
        commandList->End();
        m_Device->ExecuteCommandLists({commandList.get()});
        m_Device->WaitForIdle();

        SectorVertexResult rawOutput{};
        const void* mapped = m_Device->MapBuffer(outputBuffer);
        if (!mapped)
            return std::nullopt;
        std::memcpy(&rawOutput, mapped, sizeof(rawOutput));
        m_Device->UnmapBuffer(outputBuffer);
        if (rawOutput.World.w != 1.0f)
            return std::nullopt;
        return SectorVertexProbeOutput{
            Vector3{rawOutput.World.x, rawOutput.World.y, rawOutput.World.z},
            Vector3{rawOutput.RelativeWorld.x, rawOutput.RelativeWorld.y, rawOutput.RelativeWorld.z},
        };
    }

    std::unique_ptr<IDevice> m_Device;
    DescriptorSetLayoutDesc m_Layout{};
    PipelineHandle m_Pipeline{};
    std::vector<BufferHandle> m_Buffers;
};

} // namespace

// The P1-3000 eye is in sector (0, 3, 0): the recomposed Y is fl(fl(y - 3072) + 3072), not y.
TEST_F(SectorVertexWorldPositionComputeTest, TheModifiersOwnWorldPositionKeepsTheBitsOfAWorldYBelowTheSector)
{
    const CameraData camera = CameraAt(WorldPosition{12.0, 3000.0, -20.0});
    ASSERT_EQ(camera.renderOriginSector[1], 3);
    ASSERT_NE(Bits(RecomposedFromSectorZero(kSeaVertex.y, 3)), Bits(kSeaVertex.y))
        << "the case must lose bits on the recomposed path";

    const std::optional<SectorVertexProbeOutput> output = DeviceProbeOutput(camera, SeaVertexCase(true));
    ASSERT_TRUE(output.has_value()) << "the probe did not write";
    EXPECT_EQ(Bits(output->World.x), Bits(kSeaVertex.x));
    EXPECT_EQ(Bits(output->World.y), Bits(kSeaVertex.y));
    EXPECT_EQ(Bits(output->World.z), Bits(kSeaVertex.z));
    EXPECT_EQ(Bits(output->RelativeWorld.x), Bits(kSeaVertex.x));
    EXPECT_EQ(Bits(output->RelativeWorld.y), Bits(RelativeFromSectorZero(kSeaVertex.y, 3)));
    EXPECT_EQ(Bits(output->RelativeWorld.z), Bits(kSeaVertex.z));
}

// A modifier that does not set its own world position (CBT terrain, particles) keeps the recomposed position.
TEST_F(SectorVertexWorldPositionComputeTest, WithoutItTheRecomposedPositionStays)
{
    const CameraData camera = CameraAt(WorldPosition{12.0, 3000.0, -20.0});
    const std::optional<SectorVertexProbeOutput> output = DeviceProbeOutput(camera, SeaVertexCase(false));
    ASSERT_TRUE(output.has_value()) << "the probe did not write";
    EXPECT_EQ(Bits(output->World.x), Bits(kSeaVertex.x));
    EXPECT_EQ(Bits(output->World.y), Bits(RecomposedFromSectorZero(kSeaVertex.y, 3)));
    EXPECT_EQ(Bits(output->World.z), Bits(kSeaVertex.z));
    EXPECT_EQ(Bits(output->RelativeWorld.x), Bits(kSeaVertex.x));
    EXPECT_EQ(Bits(output->RelativeWorld.y), Bits(RelativeFromSectorZero(kSeaVertex.y, 3)));
    EXPECT_EQ(Bits(output->RelativeWorld.z), Bits(kSeaVertex.z));
}

// The probe mirrors the adapter sector path: GE_ClipFromSectorLocal writes vPosRel and
// GE_SectorVertexWorldPosition sets vPosWS.
TEST(SectorVertexWorldPositionAdapter, TheSectorPathTakesTheFragmentWorldPositionFromTheSharedFunction)
{
    std::ifstream file(TestPaths::StagedRenderingShadersDir() / "Adapters" / "adapter_vertex.glsl");
    ASSERT_TRUE(file.is_open()) << "the staged adapter_vertex.glsl is missing; build StageTestAssets";
    std::stringstream text;
    text << file.rdbuf();
    const std::string source = text.str();
    EXPECT_NE(source.find("geClipPos = GE_ClipFromSectorLocal(vo.position, vo.sector, fullWorldPos, vPosRel);"),
              std::string::npos);
    EXPECT_NE(source.find("vPosWS = GE_SectorVertexWorldPosition(vo, fullWorldPos);"), std::string::npos);
}

// In sector (0, 0, 0) both paths give the vertex's position bit for bit.
TEST_F(SectorVertexWorldPositionComputeTest, InSectorZeroBothPathsGiveThePosition)
{
    const CameraData camera = CameraAt(WorldPosition{12.37, 43.51, -19.83});
    ASSERT_EQ(camera.renderOriginSector[1], 0);
    for (const bool useWorldPosition : {false, true})
    {
        SCOPED_TRACE(::testing::Message() << "useWorldPosition=" << useWorldPosition);
        const std::optional<SectorVertexProbeOutput> output =
            DeviceProbeOutput(camera, SeaVertexCase(useWorldPosition));
        ASSERT_TRUE(output.has_value()) << "the probe did not write";
        EXPECT_EQ(Bits(output->World.x), Bits(kSeaVertex.x));
        EXPECT_EQ(Bits(output->World.y), Bits(kSeaVertex.y));
        EXPECT_EQ(Bits(output->World.z), Bits(kSeaVertex.z));
        EXPECT_EQ(Bits(output->RelativeWorld.x), Bits(kSeaVertex.x));
        EXPECT_EQ(Bits(output->RelativeWorld.y), Bits(kSeaVertex.y));
        EXPECT_EQ(Bits(output->RelativeWorld.z), Bits(kSeaVertex.z));
    }
}
