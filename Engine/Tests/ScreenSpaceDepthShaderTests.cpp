// The reverse-Z unprojection of Includes/screen_space.glsl, evaluated on the device by
// screen_space_depth_probe.comp: the eye depth and the relative position of a raw depth at any range a
// view can draw, a planet seen from orbit included.
//
// Skips ONLY without a Vulkan device. A missing staged probe FAILS: the same target builds it.

#include "Mathematics/MatrixOps.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "StagedTestPaths.h"
#include "TestDeviceHelper.h"

#include <cmath>
#include <cstring>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{

constexpr uint32_t kMatrixSlots = 8u;
// The Scene View's near plane, and a far plane fit to an Earth-size planet seen from one radius up.
constexpr float kNearPlane = 0.1f;
constexpr float kPlanetFarPlane = 2.0e7f;
constexpr float kFieldOfViewY = 1.0471976f; // 60 degrees
constexpr float kAspect = 1.8225f;
// fp32 raw depth and the fp32 inverse projection keep 1e-4 of the distance at every range.
constexpr double kRelativeTolerance = 1.0e-4;

class ScreenSpaceDepthShaderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        const std::vector<uint8_t> spv = Utils::ReadFile(
            (TestPaths::StagedRoot() / "Shaders" / "screen_space_depth_probe.comp.spv").string());
        ASSERT_FALSE(spv.empty()) << "the shader target stages the probe; missing SPIR-V is a build error";
        DescriptorBinding data{};
        data.binding = 0;
        data.type = DescriptorType::StorageBuffer;
        data.count = 1;
        data.shaderStages = kShaderStageCompute;
        m_Layout.debugName = "ScreenSpaceDepthProbe.Set0";
        m_Layout.bindings = {data};
        ComputePipelineDesc cd{};
        cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(spv);
        cd.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(m_Layout));
        cd.PushConstants.Size = sizeof(float) * 4u;
        cd.PushConstants.StageMask = kShaderStageCompute;
        cd.DebugName = "ScreenSpaceDepthProbe";
        m_Pipeline = m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(cd));
        ASSERT_TRUE(m_Pipeline.IsValid());
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        for (BufferHandle b : m_Buffers)
            m_Device->DestroyBuffer(b);
        m_Device->Shutdown();
    }

    // Unprojects each raw depth at the screen center with the inverse of `proj` and an identity view;
    // returns (eye depth, position relative to the render origin) per raw depth.
    std::vector<Mathematics::Vector4> Unproject(const Mathematics::Matrix4x4& proj, const std::vector<float>& raws)
    {
        const Mathematics::Matrix4x4 invProj = Mathematics::Inverse(proj);
        std::vector<Mathematics::Vector4> slots(kMatrixSlots + raws.size() * 2u);
        for (int column = 0; column < 4; ++column)
        {
            slots[column] = {invProj[column].x, invProj[column].y, invProj[column].z, invProj[column].w};
            slots[4 + column] = {column == 0 ? 1.0f : 0.0f, column == 1 ? 1.0f : 0.0f, column == 2 ? 1.0f : 0.0f,
                                 column == 3 ? 1.0f : 0.0f};
        }
        for (size_t i = 0; i < raws.size(); ++i)
            slots[kMatrixSlots + i * 2u] = {raws[i], 0.5f, 0.5f, 0.0f};

        const size_t bytes = slots.size() * sizeof(Mathematics::Vector4);
        BufferDesc bd{};
        bd.size = bytes;
        bd.usage = static_cast<uint32_t>(BufferUsage::Storage) | static_cast<uint32_t>(BufferUsage::TransferSrc) |
                   static_cast<uint32_t>(BufferUsage::TransferDst);
        bd.memoryUsage = BufferMemoryUsage::Readback;
        bd.flags = BufferCreateFlags::PersistentlyMapped;
        bd.debugName = "ScreenSpaceDepthProbe.Data";
        const BufferHandle buffer = m_Device->CreateBuffer(bd);
        m_Buffers.push_back(buffer);
        m_Device->UpdateBuffer(buffer, 0, bytes, slots.data());
        DescriptorSetDesc dsDesc{};
        dsDesc.layout = m_Layout;
        dsDesc.transient = true;
        dsDesc.debugName = "ScreenSpaceDepthProbe.DS";
        const DescriptorSetHandle ds = m_Device->CreateDescriptorSet(dsDesc);
        m_Device->UpdateStorageBufferBinding(ds, 0, buffer, 0, bytes);
        const Mathematics::Vector4 pushConstants{static_cast<float>(raws.size()), 0.0f, 0.0f, 0.0f};
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Compute);
        cl->Begin();
        cl->SetPipeline(m_Pipeline);
        cl->BindDescriptorSet(0, ds, m_Pipeline);
        cl->SetPushConstants(pushConstants);
        cl->Dispatch(static_cast<uint32_t>((raws.size() + 63u) / 64u), 1u, 1u);
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
        const void* mapped = m_Device->MapBuffer(buffer);
        EXPECT_NE(mapped, nullptr);
        if (mapped)
            std::memcpy(slots.data(), mapped, bytes);
        m_Device->UnmapBuffer(buffer);
        std::vector<Mathematics::Vector4> out(raws.size());
        for (size_t i = 0; i < raws.size(); ++i)
            out[i] = slots[kMatrixSlots + i * 2u + 1u];
        return out;
    }

    std::unique_ptr<IDevice> m_Device;
    DescriptorSetLayoutDesc m_Layout{};
    PipelineHandle m_Pipeline{};
    std::vector<BufferHandle> m_Buffers;
};

} // namespace

// A sea seen from orbit lies millions of meters away: its eye depth and the seabed's must keep their
// distance, or the water reads as zero meters deep (a white intersection-foam wash, no depth fog).
TEST_F(ScreenSpaceDepthShaderTest, EyeDepthAndPositionHoldAtPlanetRange)
{
    const Mathematics::Matrix4x4 proj =
        Mathematics::MakePerspectiveLH_ZO_ReverseZ(kFieldOfViewY, kAspect, kNearPlane, kPlanetFarPlane);
    // raw = proj[2][2] + proj[3][2] / z (the LH reverse-Z perspective, w = z).
    const double depthBias = proj[2][2];
    const double depthScale = proj[3][2];
    const std::vector<double> distances = {50.0, 5.0e4, 2.0e5, 6.371e6, 1.5e7};
    std::vector<float> raws;
    for (const double distance : distances)
        raws.push_back(static_cast<float>(depthBias + depthScale / distance));

    const std::vector<Mathematics::Vector4> unprojected = Unproject(proj, raws);
    ASSERT_EQ(unprojected.size(), distances.size());
    for (size_t i = 0; i < distances.size(); ++i)
    {
        const double tolerance = kRelativeTolerance * distances[i];
        EXPECT_NEAR(unprojected[i].x, distances[i], tolerance) << "eye depth at " << distances[i] << " m";
        EXPECT_NEAR(unprojected[i].w, distances[i], tolerance) << "relative position z at " << distances[i] << " m";
    }
}

// The sky (raw depth 0) reads as the far plane's distance. Under an infinite far plane w is 0 and the
// guard kScreenSpaceMinViewW of screen_space.glsl reads it as 1e20 m: finite, past any view's range.
TEST_F(ScreenSpaceDepthShaderTest, SkyReadsAsTheFarPlaneOrTheGuardDistance)
{
    constexpr double kScreenSpaceMinViewW = 1.0e-20;
    const Mathematics::Matrix4x4 finiteProj =
        Mathematics::MakePerspectiveLH_ZO_ReverseZ(kFieldOfViewY, kAspect, kNearPlane, kPlanetFarPlane);
    // The limit of the finite projection as the far plane goes to infinity: raw = near / z.
    Mathematics::Matrix4x4 infiniteProj = finiteProj;
    infiniteProj[2][2] = 0.0f;
    infiniteProj[3][2] = kNearPlane;

    const std::vector<Mathematics::Vector4> finite = Unproject(finiteProj, {0.0f});
    const std::vector<Mathematics::Vector4> infinite = Unproject(infiniteProj, {0.0f});
    ASSERT_EQ(finite.size(), 1u);
    ASSERT_EQ(infinite.size(), 1u);
    const double finiteTolerance = kRelativeTolerance * kPlanetFarPlane;
    EXPECT_NEAR(finite[0].x, kPlanetFarPlane, finiteTolerance) << "eye depth of the sky";
    EXPECT_NEAR(finite[0].w, kPlanetFarPlane, finiteTolerance) << "relative position z of the sky";
    const double guardDistance = 1.0 / kScreenSpaceMinViewW;
    EXPECT_NEAR(infinite[0].x, guardDistance, kRelativeTolerance * guardDistance) << "eye depth of the sky";
    EXPECT_NEAR(infinite[0].w, guardDistance, kRelativeTolerance * guardDistance) << "relative position z of the sky";
}
