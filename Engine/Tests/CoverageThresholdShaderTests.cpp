// The per-pixel coverage threshold of Includes/interleaved_gradient_noise.glsl, evaluated on the device by
// coverage_threshold_probe.comp: phase 0 gives the noise bit for bit, the device noise is the CPU twin's, and each
// phase moves the threshold by the golden ratio's fraction.
//
// Skips ONLY without a Vulkan device. A missing staged probe FAILS: the same target builds it.

#include "Mathematics/Interpolation.h"
#include "Noise/InterleavedGradientNoise.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "StagedTestPaths.h"
#include "TestDeviceHelper.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{

// Mirrors kPhaseCount and kValuesPerPixel in coverage_threshold_probe.comp.
constexpr uint32_t kPhaseCount = 8u;
constexpr uint32_t kValuesPerPixel = kPhaseCount + 1u;
constexpr uint32_t kGridWidth = 64u;
constexpr uint32_t kGridHeight = 64u;
constexpr uint32_t kPixelCount = kGridWidth * kGridHeight;
// The shader's phase step: the golden ratio's fraction.
constexpr float kPhaseStep = 0.618034f;
// A device may fuse the noise's inner multiply-add; the outer multiply by 53 makes that one rounding step at most
// 3e-5. The bound is on the circle [0, 1), because a value near 1 and a value near 0 are near on it.
constexpr float kDeviceTolerance = 1.0e-4f;

struct ProbeGrid
{
    uint32_t Width = kGridWidth;
    uint32_t PixelCount = kPixelCount;
    uint32_t Unused0 = 0u;
    uint32_t Unused1 = 0u;
};

float CircularDistance(float a, float b)
{
    const float d = std::abs(a - b);
    return std::min(d, 1.0f - d);
}

class CoverageThresholdShaderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        const std::vector<uint8_t> spv = Utils::ReadFile(
            (TestPaths::StagedRoot() / "Shaders" / "coverage_threshold_probe.comp.spv").string());
        ASSERT_FALSE(spv.empty()) << "the shader target stages the probe; missing SPIR-V is a build error";
        DescriptorBinding data{};
        data.binding = 0;
        data.type = DescriptorType::StorageBuffer;
        data.count = 1;
        data.shaderStages = kShaderStageCompute;
        m_Layout.debugName = "CoverageThresholdProbe.Set0";
        m_Layout.bindings = {data};
        ComputePipelineDesc cd{};
        cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(spv);
        cd.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(m_Layout));
        cd.PushConstants.Size = sizeof(ProbeGrid);
        cd.PushConstants.StageMask = kShaderStageCompute;
        cd.DebugName = "CoverageThresholdProbe";
        m_Pipeline = m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(cd));
        ASSERT_TRUE(m_Pipeline.IsValid());
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        if (m_Buffer.IsValid())
            m_Device->DestroyBuffer(m_Buffer);
        m_Device->Shutdown();
    }

    // The probe's records of the grid: kValuesPerPixel floats for each pixel.
    std::vector<float> Evaluate()
    {
        std::vector<float> values(static_cast<size_t>(kPixelCount) * kValuesPerPixel, -1.0f);
        const size_t bytes = values.size() * sizeof(float);
        BufferDesc bd{};
        bd.size = bytes;
        bd.usage = static_cast<uint32_t>(BufferUsage::Storage) | static_cast<uint32_t>(BufferUsage::TransferSrc) |
                   static_cast<uint32_t>(BufferUsage::TransferDst);
        bd.memoryUsage = BufferMemoryUsage::Readback;
        bd.flags = BufferCreateFlags::PersistentlyMapped;
        bd.debugName = "CoverageThresholdProbe.Data";
        m_Buffer = m_Device->CreateBuffer(bd);
        m_Device->UpdateBuffer(m_Buffer, 0, bytes, values.data());
        DescriptorSetDesc dsDesc{};
        dsDesc.layout = m_Layout;
        dsDesc.transient = true;
        dsDesc.debugName = "CoverageThresholdProbe.DS";
        const DescriptorSetHandle ds = m_Device->CreateDescriptorSet(dsDesc);
        m_Device->UpdateStorageBufferBinding(ds, 0, m_Buffer, 0, bytes);
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Compute);
        cl->Begin();
        cl->SetPipeline(m_Pipeline);
        cl->BindDescriptorSet(0, ds, m_Pipeline);
        cl->SetPushConstants(ProbeGrid{});
        cl->Dispatch((kPixelCount + 63u) / 64u, 1u, 1u);
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
        const void* mapped = m_Device->MapBuffer(m_Buffer);
        EXPECT_NE(mapped, nullptr);
        if (mapped)
            std::memcpy(values.data(), mapped, bytes);
        m_Device->UnmapBuffer(m_Buffer);
        return values;
    }

    std::unique_ptr<IDevice> m_Device;
    DescriptorSetLayoutDesc m_Layout{};
    PipelineHandle m_Pipeline{};
    BufferHandle m_Buffer{};
};

Mathematics::Vector2 PixelCenter(uint32_t pixel)
{
    return {static_cast<float>(pixel % kGridWidth) + 0.5f, static_cast<float>(pixel / kGridWidth) + 0.5f};
}

} // namespace

// A view with no jittered temporal resolver takes phase 0: its threshold keeps the bytes of the noise it read before.
TEST_F(CoverageThresholdShaderTest, PhaseZeroIsTheNoiseBitForBit)
{
    const std::vector<float> values = Evaluate();
    for (uint32_t pixel = 0; pixel < kPixelCount; ++pixel)
    {
        const float noise = values[pixel * kValuesPerPixel];
        const float threshold = values[pixel * kValuesPerPixel + 1u];
        ASSERT_EQ(std::bit_cast<uint32_t>(threshold), std::bit_cast<uint32_t>(noise))
            << "pixel " << pixel << ": noise " << noise << ", threshold " << threshold;
    }
}

TEST_F(CoverageThresholdShaderTest, DeviceNoiseIsTheCpuTwin)
{
    const std::vector<float> values = Evaluate();
    for (uint32_t pixel = 0; pixel < kPixelCount; ++pixel)
    {
        const float device = values[pixel * kValuesPerPixel];
        const float twin = Noise::InterleavedGradientNoise(PixelCenter(pixel));
        ASSERT_LE(CircularDistance(device, twin), kDeviceTolerance)
            << "pixel " << pixel << ": device " << device << ", twin " << twin;
    }
}

TEST_F(CoverageThresholdShaderTest, EachPhaseMovesTheThresholdByTheGoldenRatiosFraction)
{
    const std::vector<float> values = Evaluate();
    for (uint32_t pixel = 0; pixel < kPixelCount; ++pixel)
    {
        const float twin = Noise::InterleavedGradientNoise(PixelCenter(pixel));
        for (uint32_t phase = 0; phase < kPhaseCount; ++phase)
        {
            const float device = values[pixel * kValuesPerPixel + 1u + phase];
            const float expected = Math::Fract(twin + static_cast<float>(phase) * kPhaseStep);
            ASSERT_GE(device, 0.0f);
            ASSERT_LT(device, 1.0f);
            ASSERT_LE(CircularDistance(device, expected), kDeviceTolerance)
                << "pixel " << pixel << ", phase " << phase << ": device " << device << ", expected " << expected;
        }
    }
}
