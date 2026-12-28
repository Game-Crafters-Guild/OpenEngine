// The occlusion of glass by the opaque scene where the pass has no depth attachment (Includes/glass_occlusion.glsl),
// evaluated on the device by glass_occlusion_probe.comp.
//
// Skips ONLY without a Vulkan device. A missing staged probe FAILS: the same target builds it.

#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "StagedTestPaths.h"
#include "TestDeviceHelper.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{

constexpr float kNearPlane = 0.1f;
// Glass distances, in meters.
constexpr std::array kDistances = {0.5f, 2.0f, 10.0f, 25.0f, 60.0f, 150.0f, 400.0f};

// One record of glass_occlusion_probe.comp.
struct Probe
{
    float SceneRaw = 0.0f;
    float GlassRaw = 0.0f;
    float Hidden = -1.0f;
    float Unused = 0.0f;
};

// The reverse-Z raw depth at a distance, under an infinite far plane.
float RawDepth(float distance)
{
    return kNearPlane / distance;
}

class GlassOcclusionShaderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        const std::vector<uint8_t> spv =
            Utils::ReadFile((TestPaths::StagedRoot() / "Shaders" / "glass_occlusion_probe.comp.spv").string());
        ASSERT_FALSE(spv.empty()) << "the shader target stages the probe; missing SPIR-V is a build error";
        DescriptorBinding data{};
        data.binding = 0;
        data.type = DescriptorType::StorageBuffer;
        data.count = 1;
        data.shaderStages = kShaderStageCompute;
        m_Layout.debugName = "GlassOcclusionProbe.Set0";
        m_Layout.bindings = {data};
        ComputePipelineDesc cd{};
        cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(spv);
        cd.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(m_Layout));
        cd.DebugName = "GlassOcclusionProbe";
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

    void Evaluate(std::span<Probe> probes)
    {
        const size_t bytes = probes.size_bytes();
        BufferDesc bd{};
        bd.size = bytes;
        bd.usage = static_cast<uint32_t>(BufferUsage::Storage) | static_cast<uint32_t>(BufferUsage::TransferSrc) |
                   static_cast<uint32_t>(BufferUsage::TransferDst);
        bd.memoryUsage = BufferMemoryUsage::Readback;
        bd.flags = BufferCreateFlags::PersistentlyMapped;
        bd.debugName = "GlassOcclusionProbe.Data";
        m_Buffer = m_Device->CreateBuffer(bd);
        ASSERT_TRUE(m_Buffer.IsValid());
        m_Device->UpdateBuffer(m_Buffer, 0, bytes, probes.data());
        DescriptorSetDesc dsDesc{};
        dsDesc.layout = m_Layout;
        dsDesc.transient = true;
        dsDesc.debugName = "GlassOcclusionProbe.DS";
        const DescriptorSetHandle ds = m_Device->CreateDescriptorSet(dsDesc);
        m_Device->UpdateStorageBufferBinding(ds, 0, m_Buffer, 0, bytes);
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Compute);
        cl->Begin();
        cl->SetPipeline(m_Pipeline);
        cl->BindDescriptorSet(0, ds, m_Pipeline);
        cl->Dispatch(static_cast<uint32_t>(probes.size()), 1u, 1u);
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
        const void* mapped = m_Device->MapBuffer(m_Buffer);
        ASSERT_NE(mapped, nullptr);
        std::memcpy(probes.data(), mapped, bytes);
        m_Device->UnmapBuffer(m_Buffer);
    }

    // Evaluates glass at each of kDistances with the opaque surface at that distance times `sceneShare`.
    std::array<Probe, kDistances.size()> EvaluateAt(float sceneShare)
    {
        std::array<Probe, kDistances.size()> probes{};
        for (size_t i = 0; i < kDistances.size(); ++i)
            probes[i] = {.SceneRaw = RawDepth(kDistances[i] * sceneShare), .GlassRaw = RawDepth(kDistances[i])};
        Evaluate(probes);
        return probes;
    }

    std::unique_ptr<IDevice> m_Device;
    DescriptorSetLayoutDesc m_Layout{};
    PipelineHandle m_Pipeline{};
    BufferHandle m_Buffer{};
};

} // namespace

// A wall one hundredth of the distance in front of the glass: 0.6 m at 60 m.
TEST_F(GlassOcclusionShaderTest, AWallInFrontHidesTheGlassAtEveryDistance)
{
    const auto probes = EvaluateAt(0.99f);
    for (size_t i = 0; i < probes.size(); ++i)
        EXPECT_EQ(probes[i].Hidden, 1.0f) << "glass at " << kDistances[i] << " m";
}

TEST_F(GlassOcclusionShaderTest, AnOpaqueSurfaceAtOrBehindTheGlassHidesNothing)
{
    for (const float share : {1.0f, 1.01f, 2.0f})
    {
        const auto probes = EvaluateAt(share);
        for (size_t i = 0; i < probes.size(); ++i)
            EXPECT_EQ(probes[i].Hidden, 0.0f) << "glass at " << kDistances[i] << " m, opaque at " << share << " of it";
        m_Device->DestroyBuffer(m_Buffer);
        m_Buffer = {};
    }
}

// Where nothing opaque is drawn the raw depth is 0, the far plane.
TEST_F(GlassOcclusionShaderTest, TheSkyHidesNothing)
{
    std::array<Probe, 2> probes{{{.SceneRaw = 0.0f, .GlassRaw = RawDepth(400.0f)}, {.SceneRaw = 0.0f, .GlassRaw = 0.0f}}};
    Evaluate(probes);
    for (const Probe& probe : probes)
        EXPECT_EQ(probe.Hidden, 0.0f);
}
