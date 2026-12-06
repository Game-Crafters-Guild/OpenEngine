// The MSAA depth resolve of Includes/depth_resolve_center.glsl, evaluated on the device by
// depth_resolve_center_probe.comp: one surface resolves to its depth at the pixel center, a depth edge
// to sample 0.
//
// Skips ONLY without a Vulkan device. A missing staged probe FAILS: the same target builds it.

#include "Mathematics/Vector2.h"
#include "Mathematics/Vector4.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "StagedTestPaths.h"
#include "TestDeviceHelper.h"

#include <array>
#include <cmath>
#include <cstring>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{

constexpr uint32_t kSlotsPerQuery = 3u;
constexpr uint32_t kMaxSamples = 8u;
// Sample offsets from the pixel center at the Vulkan standard 2x, 4x and 8x locations.
const std::array<Mathematics::Vector2, 2> kOffsets2 = {{{0.25f, 0.25f}, {-0.25f, -0.25f}}};
const std::array<Mathematics::Vector2, 4> kOffsets4 = {{{-0.125f, -0.375f}, {0.375f, -0.125f}, {-0.375f, 0.125f}, {0.125f, 0.375f}}};
const std::array<Mathematics::Vector2, 8> kOffsets8 = {{{0.0625f, -0.1875f},
                                                       {-0.0625f, 0.1875f},
                                                       {0.3125f, 0.0625f},
                                                       {-0.1875f, -0.3125f},
                                                       {-0.3125f, 0.3125f},
                                                       {-0.4375f, -0.0625f},
                                                       {0.1875f, 0.4375f},
                                                       {0.4375f, -0.4375f}}};
// The reverse-Z raw depth of the ground at an Earth-size planet seen from one radius up (near 0.0075 m),
// and a slope of 1e-3 of it per pixel: about 6 km of distance per pixel near the limb.
constexpr float kPlanetRawDepth = 1.177e-9f;
constexpr float kPlanetSlopePerPixel = 1.2e-12f;
// A wall 5 m away under a 0.1 m near plane, and a slope of 1e-2 of it per pixel.
constexpr float kRoomRawDepth = 0.02f;
constexpr float kRoomSlopePerPixel = 2.0e-4f;
// The mean of eight fp32 depths keeps 1e-6 of the depth: 6 m at 6371 km.
constexpr float kRelativeTolerance = 1.0e-6f;

struct ResolveQuery
{
    uint32_t SampleCount = 4u;
    std::array<float, kMaxSamples> Depths{};
};

class DepthResolveCenterShaderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        const std::vector<uint8_t> spv = Utils::ReadFile(
            (TestPaths::StagedRoot() / "Shaders" / "depth_resolve_center_probe.comp.spv").string());
        ASSERT_FALSE(spv.empty()) << "the shader target stages the probe; missing SPIR-V is a build error";
        DescriptorBinding data{};
        data.binding = 0;
        data.type = DescriptorType::StorageBuffer;
        data.count = 1;
        data.shaderStages = kShaderStageCompute;
        m_Layout.debugName = "DepthResolveCenterProbe.Set0";
        m_Layout.bindings = {data};
        ComputePipelineDesc cd{};
        cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(spv);
        cd.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(m_Layout));
        cd.PushConstants.Size = sizeof(float) * 4u;
        cd.PushConstants.StageMask = kShaderStageCompute;
        cd.DebugName = "DepthResolveCenterProbe";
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

    // Returns the resolved depth of each query.
    std::vector<float> Resolve(const std::vector<ResolveQuery>& queries)
    {
        std::vector<Mathematics::Vector4> slots(queries.size() * kSlotsPerQuery);
        for (size_t i = 0; i < queries.size(); ++i)
        {
            const std::array<float, kMaxSamples>& d = queries[i].Depths;
            slots[i * kSlotsPerQuery] = {static_cast<float>(queries[i].SampleCount), d[0], d[1], d[2]};
            slots[i * kSlotsPerQuery + 1u] = {d[3], d[4], d[5], d[6]};
            slots[i * kSlotsPerQuery + 2u] = {d[7], 0.0f, 0.0f, 0.0f};
        }
        const size_t bytes = slots.size() * sizeof(Mathematics::Vector4);
        BufferDesc bd{};
        bd.size = bytes;
        bd.usage = static_cast<uint32_t>(BufferUsage::Storage) | static_cast<uint32_t>(BufferUsage::TransferSrc) |
                   static_cast<uint32_t>(BufferUsage::TransferDst);
        bd.memoryUsage = BufferMemoryUsage::Readback;
        bd.flags = BufferCreateFlags::PersistentlyMapped;
        bd.debugName = "DepthResolveCenterProbe.Data";
        m_Buffer = m_Device->CreateBuffer(bd);
        m_Device->UpdateBuffer(m_Buffer, 0, bytes, slots.data());
        DescriptorSetDesc dsDesc{};
        dsDesc.layout = m_Layout;
        dsDesc.transient = true;
        dsDesc.debugName = "DepthResolveCenterProbe.DS";
        const DescriptorSetHandle ds = m_Device->CreateDescriptorSet(dsDesc);
        m_Device->UpdateStorageBufferBinding(ds, 0, m_Buffer, 0, bytes);
        const Mathematics::Vector4 pushConstants{static_cast<float>(queries.size()), 0.0f, 0.0f, 0.0f};
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Compute);
        cl->Begin();
        cl->SetPipeline(m_Pipeline);
        cl->BindDescriptorSet(0, ds, m_Pipeline);
        cl->SetPushConstants(pushConstants);
        cl->Dispatch(static_cast<uint32_t>((queries.size() + 63u) / 64u), 1u, 1u);
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
        const void* mapped = m_Device->MapBuffer(m_Buffer);
        EXPECT_NE(mapped, nullptr);
        if (mapped)
            std::memcpy(slots.data(), mapped, bytes);
        m_Device->UnmapBuffer(m_Buffer);
        std::vector<float> out(queries.size());
        for (size_t i = 0; i < queries.size(); ++i)
            out[i] = slots[i * kSlotsPerQuery + 2u].y;
        return out;
    }

    std::unique_ptr<IDevice> m_Device;
    DescriptorSetLayoutDesc m_Layout{};
    PipelineHandle m_Pipeline{};
    BufferHandle m_Buffer{};
};

// A plane through the pixel center at `centerDepth`, sampled at the standard locations of `sampleCount`.
ResolveQuery PlaneQuery(uint32_t sampleCount, float centerDepth, float slopeX, float slopeY)
{
    ResolveQuery query{};
    query.SampleCount = sampleCount;
    for (uint32_t i = 0; i < sampleCount; ++i)
    {
        const Mathematics::Vector2 offset = sampleCount == 8u ? kOffsets8[i] : (sampleCount == 2u ? kOffsets2[i] : kOffsets4[i]);
        query.Depths[i] = centerDepth + slopeX * offset.x + slopeY * offset.y;
    }
    return query;
}

} // namespace

TEST_F(DepthResolveCenterShaderTest, OneSurfaceResolvesToItsDepthAtThePixelCenter)
{
    const std::vector<ResolveQuery> queries = {
        PlaneQuery(4u, kPlanetRawDepth, 0.0f, kPlanetSlopePerPixel),
        PlaneQuery(4u, kPlanetRawDepth, -kPlanetSlopePerPixel, 0.5f * kPlanetSlopePerPixel),
        PlaneQuery(8u, kPlanetRawDepth, 0.0f, kPlanetSlopePerPixel),
        PlaneQuery(8u, kPlanetRawDepth, kPlanetSlopePerPixel, -kPlanetSlopePerPixel),
        PlaneQuery(2u, kPlanetRawDepth, kPlanetSlopePerPixel, kPlanetSlopePerPixel),
        PlaneQuery(4u, 0.25f, 0.0f, 0.0f),
        PlaneQuery(2u, kRoomRawDepth, kRoomSlopePerPixel, 0.5f * kRoomSlopePerPixel),
        PlaneQuery(4u, kRoomRawDepth, kRoomSlopePerPixel, 0.5f * kRoomSlopePerPixel),
        PlaneQuery(8u, kRoomRawDepth, -kRoomSlopePerPixel, kRoomSlopePerPixel),
    };
    const std::vector<float> resolved = Resolve(queries);
    ASSERT_EQ(resolved.size(), queries.size());
    const float centers[] = {kPlanetRawDepth, kPlanetRawDepth, kPlanetRawDepth, kPlanetRawDepth, kPlanetRawDepth,
                             0.25f,           kRoomRawDepth,   kRoomRawDepth,   kRoomRawDepth};
    for (size_t i = 0; i < queries.size(); ++i)
        EXPECT_NEAR(resolved[i], centers[i], kRelativeTolerance * centers[i])
            << "query " << i << ": sample 0 reads " << queries[i].Depths[0];
}

TEST_F(DepthResolveCenterShaderTest, DepthEdgeResolvesToSampleZero)
{
    // One sample on a nearer surface, then three: each pixel keeps a depth one surface wrote.
    ResolveQuery nearSampleZero = PlaneQuery(4u, 0.5f, 0.0f, 0.0f);
    nearSampleZero.Depths[0] = 0.8f;
    ResolveQuery farSampleZero = PlaneQuery(4u, 0.8f, 0.0f, 0.0f);
    farSampleZero.Depths[0] = 0.5f;
    ResolveQuery eightSamples = PlaneQuery(8u, 0.5f, 0.0f, 0.0f);
    eightSamples.Depths[3] = 0.8f;
    // Two to two along a horizontal and a vertical edge: a plane fits both exactly, the spread does not.
    ResolveQuery horizontalEdge = PlaneQuery(4u, 0.5f, 0.0f, 0.0f);
    horizontalEdge.Depths[2] = 0.8f;
    horizontalEdge.Depths[3] = 0.8f;
    ResolveQuery verticalEdge = PlaneQuery(4u, 0.5f, 0.0f, 0.0f);
    verticalEdge.Depths[1] = 0.8f;
    verticalEdge.Depths[3] = 0.8f;
    ResolveQuery twoSamples = PlaneQuery(2u, 0.3f, 0.0f, 0.0f);
    twoSamples.Depths[1] = 0.6f;
    ResolveQuery againstSky = PlaneQuery(4u, kPlanetRawDepth, 0.0f, 0.0f);
    againstSky.Depths[1] = 0.0f;
    const std::vector<float> resolved =
        Resolve({nearSampleZero, farSampleZero, eightSamples, horizontalEdge, verticalEdge, twoSamples, againstSky});
    ASSERT_EQ(resolved.size(), 7u);
    EXPECT_EQ(resolved[0], 0.8f);
    EXPECT_EQ(resolved[1], 0.5f);
    EXPECT_EQ(resolved[2], 0.5f);
    EXPECT_EQ(resolved[3], 0.5f);
    EXPECT_EQ(resolved[4], 0.5f);
    EXPECT_EQ(resolved[5], 0.3f);
    EXPECT_EQ(resolved[6], kPlanetRawDepth);
}

// A pixel with every sample on the sky (raw depth 0) stays on the sky at each sample count.
TEST_F(DepthResolveCenterShaderTest, AllSamplesOnTheSkyResolveToTheSky)
{
    const std::vector<float> resolved =
        Resolve({PlaneQuery(2u, 0.0f, 0.0f, 0.0f), PlaneQuery(4u, 0.0f, 0.0f, 0.0f), PlaneQuery(8u, 0.0f, 0.0f, 0.0f)});
    ASSERT_EQ(resolved.size(), 3u);
    for (size_t i = 0; i < resolved.size(); ++i)
        EXPECT_EQ(resolved[i], 0.0f) << "query " << i;
}

// Two surfaces within the spread bound, split two to two: the kernel's stated limit, a mean.
TEST_F(DepthResolveCenterShaderTest, TwoSurfacesWithinTheSpreadBoundResolveToTheirMean)
{
    ResolveQuery horizontalSplit = PlaneQuery(4u, 0.47f, 0.0f, 0.0f);
    horizontalSplit.Depths[2] = 0.5f;
    horizontalSplit.Depths[3] = 0.5f;
    const std::vector<float> resolved = Resolve({horizontalSplit});
    ASSERT_EQ(resolved.size(), 1u);
    EXPECT_NEAR(resolved[0], 0.485f, 1.0e-6f);
}
