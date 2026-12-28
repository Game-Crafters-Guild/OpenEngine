// The share of a transmissive surface's background that the scene color gives (Includes/glass_screen_tap.glsl), evaluated
// on the device by glass_screen_tap_probe.comp.
//
// Skips ONLY without a Vulkan device. A missing staged probe FAILS: the same target builds it.

#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "StagedTestPaths.h"
#include "TestDeviceHelper.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{

// One record of glass_screen_tap_probe.comp.
struct Probe
{
    float U = 0.0f;
    float V = 0.0f;
    float ExitU = 0.5f;
    float ExitV = 0.5f;
    float FirstColor = 1.0f;
    float Share = -1.0f;
    float FirstWeight = -1.0f;
    float ExitWeight = -1.0f;
    float EnvironmentWeight = -1.0f;
    float Unused = 0.0f; // std430: the record's stride is a multiple of 8
};
static_assert(sizeof(Probe) == 40);

class GlassScreenTapShaderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        const std::vector<uint8_t> spv =
            Utils::ReadFile((TestPaths::StagedRoot() / "Shaders" / "glass_screen_tap_probe.comp.spv").string());
        ASSERT_FALSE(spv.empty()) << "the shader target stages the probe; missing SPIR-V is a build error";
        DescriptorBinding data{};
        data.binding = 0;
        data.type = DescriptorType::StorageBuffer;
        data.count = 1;
        data.shaderStages = kShaderStageCompute;
        m_Layout.debugName = "GlassScreenTapProbe.Set0";
        m_Layout.bindings = {data};
        ComputePipelineDesc cd{};
        cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(spv);
        cd.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(m_Layout));
        cd.DebugName = "GlassScreenTapProbe";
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
        bd.debugName = "GlassScreenTapProbe.Data";
        m_Buffer = m_Device->CreateBuffer(bd);
        ASSERT_TRUE(m_Buffer.IsValid());
        m_Device->UpdateBuffer(m_Buffer, 0, bytes, probes.data());
        DescriptorSetDesc dsDesc{};
        dsDesc.layout = m_Layout;
        dsDesc.transient = true;
        dsDesc.debugName = "GlassScreenTapProbe.DS";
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

    std::unique_ptr<IDevice> m_Device;
    DescriptorSetLayoutDesc m_Layout{};
    PipelineHandle m_Pipeline{};
    BufferHandle m_Buffer{};
};

} // namespace

// A pane in front of the camera: a lookup that does not leave the screen sees the scene, at the border as in the middle.
TEST_F(GlassScreenTapShaderTest, TheWholeScreenShowsTheScene)
{
    std::vector<Probe> probes;
    for (const float along : {0.0f, 0.001f, 0.01f, 0.03f, 0.5f, 0.97f, 0.999f, 1.0f})
        for (const float across : {0.0f, 0.02f, 0.5f, 1.0f})
        {
            probes.push_back({.U = along, .V = across});
            probes.push_back({.U = across, .V = along});
        }
    Evaluate(probes);
    for (const Probe& probe : probes)
        EXPECT_EQ(probe.Share, 1.0f) << "at (" << probe.U << ", " << probe.V << ")";
}

// Beyond the border the clamped lookup repeats its last texel, so the environment takes over within a short way.
TEST_F(GlassScreenTapShaderTest, BeyondTheScreenTheEnvironmentTakesOver)
{
    std::vector<Probe> probes;
    for (const float out : {0.0f, 0.01f, 0.02f, 0.03f, 0.05f, 0.3f})
        for (const auto& [u, v] : {std::pair{-out, 0.5f}, {1.0f + out, 0.5f}, {0.5f, -out}, {0.5f, 1.0f + out}})
            probes.push_back({.U = u, .V = v});
    Evaluate(probes);
    for (size_t side = 0; side < 4; ++side)
    {
        for (size_t i = side + 4; i < 16; i += 4)
            EXPECT_LT(probes[i].Share, probes[i - 4].Share) << "at (" << probes[i].U << ", " << probes[i].V << ")";
        for (size_t i = side + 16; i < probes.size(); i += 4)
            EXPECT_EQ(probes[i].Share, 0.0f) << "at (" << probes[i].U << ", " << probes[i].V << ")";
    }
}

// The farther of the two ways out decides at a corner.
TEST_F(GlassScreenTapShaderTest, ACornerFadesByItsFartherWayOut)
{
    std::vector<Probe> probes{{.U = 1.02f, .V = 1.01f}, {.U = 1.02f, .V = 0.5f}, {.U = 1.02f, .V = 1.3f}};
    Evaluate(probes);
    EXPECT_EQ(probes[0].Share, probes[1].Share);
    EXPECT_EQ(probes[2].Share, 0.0f);
}

// The exit tap of a thick lens lies on the screen: it is the whole background, wherever the first lookup fell.
TEST_F(GlassScreenTapShaderTest, AnExitTapOnTheScreenIsTheWholeBackground)
{
    std::vector<Probe> probes;
    for (const float first : {0.5f, 1.0f, 1.01f, 1.03f, 1.05f, 1.3f})
        for (const float exit : {0.0f, 0.02f, 0.5f, 1.0f})
            probes.push_back({.U = first, .V = 0.5f, .ExitU = exit, .ExitV = 0.5f});
    Evaluate(probes);
    for (const Probe& probe : probes)
    {
        SCOPED_TRACE(::testing::Message() << "first at " << probe.U << ", exit at " << probe.ExitU);
        EXPECT_EQ(probe.FirstWeight, 0.0f);
        EXPECT_EQ(probe.ExitWeight, 1.0f);
        EXPECT_EQ(probe.EnvironmentWeight, 0.0f);
    }
}

// A covered lookup that read an infinite color leaves nothing of it: zero times infinity is not a number.
TEST_F(GlassScreenTapShaderTest, AnExitTapOnTheScreenHidesAnInfiniteFirstColor)
{
    std::vector<Probe> probes;
    for (const float first : {0.5f, 1.01f, 1.3f})
        for (const float exit : {0.0f, 0.5f, 1.0f})
            probes.push_back({.U = first, .V = 0.5f, .ExitU = exit, .ExitV = 0.5f,
                              .FirstColor = std::numeric_limits<float>::infinity()});
    Evaluate(probes);
    for (const Probe& probe : probes)
    {
        SCOPED_TRACE(::testing::Message() << "first at " << probe.U << ", exit at " << probe.ExitU);
        EXPECT_EQ(probe.FirstWeight, 0.0f);
        EXPECT_EQ(probe.ExitWeight, 1.0f);
    }
}

// The first lookup fell beyond the reach and counts for nothing, so its color stays out of an exit tap that fades too.
TEST_F(GlassScreenTapShaderTest, AFadingExitTapHidesAnInfiniteFirstColorThatHasNoShare)
{
    std::vector<Probe> probes;
    for (const float exit : {-0.03f, -0.01f, 1.01f, 1.03f})
        probes.push_back({.U = 1.3f, .V = 0.5f, .ExitU = exit, .ExitV = 0.5f,
                          .FirstColor = std::numeric_limits<float>::infinity()});
    Evaluate(probes);
    for (const Probe& probe : probes)
    {
        SCOPED_TRACE(::testing::Message() << "exit at " << probe.ExitU);
        const float exitShare = 1.0f - std::max(-probe.ExitU, probe.ExitU - 1.0f) / 0.04f;
        EXPECT_EQ(probe.FirstWeight, 0.0f);
        EXPECT_NEAR(probe.ExitWeight, exitShare, 1e-4f);
        EXPECT_NEAR(probe.EnvironmentWeight, 1.0f - exitShare, 1e-4f);
    }
}

// An exit tap that leaves the screen hands over to what it covers, with no step at the border.
TEST_F(GlassScreenTapShaderTest, AnExitTapBeyondTheScreenHandsOverToWhatItCovers)
{
    std::vector<Probe> probes;
    for (const float first : {0.5f, 1.01f, 1.3f})
        for (const float out : {0.0001f, 0.01f, 0.02f, 0.03f, 0.05f})
            probes.push_back({.U = first, .V = 0.5f, .ExitU = 0.5f, .ExitV = 1.0f + out});
    Evaluate(probes);
    for (const Probe& probe : probes)
    {
        SCOPED_TRACE(::testing::Message() << "first at " << probe.U << ", exit at " << probe.ExitV);
        const float exitShare = std::max(1.0f - (probe.ExitV - 1.0f) / 0.04f, 0.0f);
        EXPECT_NEAR(probe.ExitWeight, exitShare, 1e-4f);
        EXPECT_NEAR(probe.FirstWeight, (1.0f - exitShare) * probe.Share, 1e-4f);
        EXPECT_NEAR(probe.EnvironmentWeight, (1.0f - exitShare) * (1.0f - probe.Share), 1e-4f);
    }
}
