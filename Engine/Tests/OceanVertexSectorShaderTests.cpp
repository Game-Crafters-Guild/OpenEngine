// The sea-level probe of the ocean vertex's sector path (ocean_vertex_sector.glsl), run on the device through
// ocean_vertex_sector_probe.comp: under a camera at 600 m and 3 km (sectors (0,1,0) and (0,3,0)) and at P1b, with
// the sea at 0 and at 37.3 m, the adapter projects the relative Y fl(y - 1024k), the fragment reads the world Y bit
// for bit, and the wave height is fl(y - s).

#include <gtest/gtest.h>

#include "Engine/Rendering/RenderOrigin.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "StagedTestPaths.h"
#include "TestDeviceHelper.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using Mathematics::Vector3;
using Mathematics::WorldPosition;

namespace
{

// The GPU part of the camera block (camera_ubo_fields.glsl).
constexpr size_t kCameraBlockBytes = Rendering::kCameraDataGpuBytes;

// Mirrors OceanVertexSectorCase and one result of ocean_vertex_sector_probe.comp.
struct VertexSectorCase
{
    float Position[4] = {};
};
struct VertexSectorResult
{
    float RelativeY = 0.0f;
    float FragmentWorldY = 0.0f;
    float WaveHeight = 0.0f;
    float Written = 0.0f;
};

uint32_t Bits(float value)
{
    return std::bit_cast<uint32_t>(value);
}

CameraData CameraAt(const WorldPosition& eye)
{
    const Vector3 eyeF = eye - WorldPosition{};
    CameraData camera{};
    camera.view = Mathematics::MakeLookAtLH(eyeF, eyeF + Vector3{0.0f, -0.5f, 1.0f}, Vector3{0.0f, 1.0f, 0.0f});
    camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0472f, 1.0f, 0.1f, 10000.0f);
    camera.viewProj = camera.proj * camera.view;
    Engine::Renderer::SetCameraEye(camera, eye);
    return camera;
}

class OceanVertexSectorShaderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        const auto bytes =
            Utils::ReadFile((TestPaths::StagedRoot() / "Shaders" / "ocean_vertex_sector_probe.comp.spv").string());
        ASSERT_FALSE(bytes.empty()) << "the shader target stages the probe; missing SPIR-V is a build error";

        m_Layout.debugName = "OceanVertexSectorProbe_SetLayout";
        for (uint32_t i = 0; i < 3u; ++i)
            m_Layout.bindings.push_back({i, DescriptorType::StorageBuffer, 1u, kShaderStageCompute});
        ComputePipelineDesc desc{};
        desc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(bytes);
        desc.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(m_Layout));
        desc.DebugName = "OceanVertexSectorProbe";
        m_Pipeline = m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(desc));
        ASSERT_TRUE(m_Pipeline.IsValid());
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        for (const BufferHandle buffer : m_Buffers)
            if (buffer.IsValid())
                m_Device->DestroyBuffer(buffer);
        m_Device->Shutdown();
    }

    BufferHandle MakeBuffer(size_t bytes, const void* data, const char* name)
    {
        BufferDesc desc{};
        desc.size = bytes;
        desc.usage = static_cast<uint32_t>(BufferUsage::Storage);
        desc.memoryUsage = BufferMemoryUsage::Upload;
        desc.debugName = name;
        const BufferHandle buffer = m_Device->CreateBuffer(desc);
        m_Buffers.push_back(buffer);
        void* mapped = buffer.IsValid() ? m_Device->MapBuffer(buffer) : nullptr;
        EXPECT_NE(mapped, nullptr);
        if (mapped)
        {
            std::memcpy(mapped, data, bytes);
            m_Device->UnmapBuffer(buffer);
        }
        return buffer;
    }

    // Runs the sector path for one vertex under `camera`.
    std::optional<VertexSectorResult> Run(const CameraData& camera, const VertexSectorCase& vertexCase)
    {
        const BufferHandle cameraBuffer = MakeBuffer(kCameraBlockBytes, &camera, "OceanVertexSectorProbe.Camera");
        const BufferHandle caseBuffer = MakeBuffer(sizeof(vertexCase), &vertexCase, "OceanVertexSectorProbe.Case");
        const VertexSectorResult cleared{};
        const BufferHandle resultBuffer = MakeBuffer(sizeof(cleared), &cleared, "OceanVertexSectorProbe.Result");

        DescriptorSetDesc setDesc{};
        setDesc.layout = m_Layout;
        setDesc.transient = true;
        setDesc.debugName = "OceanVertexSectorProbe.DS";
        const DescriptorSetHandle set = m_Device->CreateDescriptorSet(setDesc);
        m_Device->UpdateStorageBufferBinding(set, 0, cameraBuffer, 0, kCameraBlockBytes);
        m_Device->UpdateStorageBufferBinding(set, 1, caseBuffer, 0, sizeof(vertexCase));
        m_Device->UpdateStorageBufferBinding(set, 2, resultBuffer, 0, sizeof(cleared));

        auto commands = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        commands->Begin();
        commands->SetPipeline(m_Pipeline);
        commands->BindDescriptorSet(0, set, m_Pipeline);
        commands->Dispatch(1, 1, 1);
        commands->End();
        m_Device->ExecuteCommandLists({commands.get()});
        m_Device->WaitForIdle();

        VertexSectorResult result{};
        const void* mapped = m_Device->MapBuffer(resultBuffer);
        if (!mapped)
            return std::nullopt;
        std::memcpy(&result, mapped, sizeof(result));
        m_Device->UnmapBuffer(resultBuffer);
        if (result.Written != 1.0f)
            return std::nullopt;
        return result;
    }

    std::unique_ptr<IDevice> m_Device;
    DescriptorSetLayoutDesc m_Layout{};
    PipelineHandle m_Pipeline{};
    std::vector<BufferHandle> m_Buffers;
};

} // namespace

// The design's sea-level probe: the vertex holds the wave height on the world sea level, fl(s + d), and the sector
// path keeps it a world Y. The adapter projects fl(y - 1024k), the fragment reads y and the wave height fl(y - s).
// A Y relative to the view's sector in either stage misses by 1,024 m per sector.
TEST_F(OceanVertexSectorShaderTest, UnderAnAerialCameraTheSeaKeepsItsWorldHeight)
{
    const WorldPosition eyes[] = {{12.37, 6.21, -19.83}, {12.0, 600.0, -20.0}, {12.0, 3000.0, -20.0}};
    const int32_t sectorY[] = {0, 1, 3};
    for (const float seaLevel : {0.0f, 37.3f})
    {
        for (uint32_t e = 0; e < 3u; ++e)
        {
            const WorldPosition eye{eyes[e].X, eyes[e].Y + (e == 0u ? seaLevel : 0.0f), eyes[e].Z};
            const CameraData camera = CameraAt(eye);
            ASSERT_EQ(camera.renderOriginSector[0], 0);
            ASSERT_EQ(camera.renderOriginSector[1], sectorY[e]);
            ASSERT_EQ(camera.renderOriginSector[2], 0);
            for (const float displacement : {0.0f, 0.37f, -1.25f})
            {
                SCOPED_TRACE(::testing::Message() << "sea " << seaLevel << ", eye y " << eye.Y << ", d "
                                                  << displacement);
                const float y = seaLevel + displacement;
                const VertexSectorCase vertexCase{{12.37f, y, -19.83f, seaLevel}};
                const std::optional<VertexSectorResult> result = Run(camera, vertexCase);
                ASSERT_TRUE(result.has_value()) << "the probe did not write";
                const float sectorSize = static_cast<float>(Mathematics::kWorldSectorSize);
                const float expectedRelative = static_cast<float>(-sectorY[e]) * sectorSize + y;
                EXPECT_EQ(Bits(result->RelativeY), Bits(expectedRelative)) << result->RelativeY;
                EXPECT_EQ(Bits(result->FragmentWorldY), Bits(y));
                EXPECT_EQ(Bits(result->WaveHeight), Bits(y - seaLevel));
            }
        }
    }
}
