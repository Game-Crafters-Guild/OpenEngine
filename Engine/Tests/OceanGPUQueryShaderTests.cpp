#include <gtest/gtest.h>

#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Ocean/OceanAnchor.h"
#include "Ocean/OceanGPUQuery.h"
#include "Ocean/OceanTypes.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "StagedTestPaths.h"
#include "TestDeviceHelper.h"

#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Ocean;

namespace
{
using Mathematics::WorldPosition;

// Mirrors QueryResult in ocean_gpu_query.comp.
struct GPUQueryResult
{
    Mathematics::Vector4 Position;
    Mathematics::Vector4 Normal;
    Mathematics::Vector4 Displacement;
};
static_assert(sizeof(GPUQueryResult) == 48);

// The FFT array the query samples: one layer per cascade, the tile of cascade c is 0.5 m * 2^c.
constexpr uint32_t kFFTExtent = 32;
constexpr uint32_t kFFTLayers = 16;
// One FFT pattern period, the largest cascade tile.
constexpr double kPatternPeriod = 16384.0;

// A point and its twin in the first pattern period: X and Z moved by whole periods.
WorldPosition TwinNearTheOrigin(const WorldPosition& point)
{
    return WorldPosition{point.X - kPatternPeriod * std::floor(point.X / kPatternPeriod), point.Y,
                         point.Z - kPatternPeriod * std::floor(point.Z / kPatternPeriod)};
}

OceanGPUQueryToken EnqueueAt(OceanGPUQuery& query, const std::vector<WorldPosition>& points)
{
    return query.Enqueue(points.data(), static_cast<uint32>(points.size()), 0.0f);
}

class OceanGPUQueryShaderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        // The shader target compiles and stages every ocean compute shader; missing SPIR-V is a build error.
        const auto bytes =
            Utils::ReadFile((TestPaths::StagedRoot() / "Shaders" / "ocean_gpu_query.comp.spv").string());
        ASSERT_FALSE(bytes.empty());

        const auto binding = [](uint32_t slot, DescriptorType type) {
            DescriptorBinding value{};
            value.binding = slot;
            value.type = type;
            value.count = 1;
            value.shaderStages = kShaderStageCompute;
            return value;
        };
        m_Layout.bindings = {binding(0, DescriptorType::UniformBuffer),
                             binding(1, DescriptorType::CombinedImageSampler),
                             binding(2, DescriptorType::CombinedImageSampler),
                             binding(3, DescriptorType::StorageBuffer)};
        ComputePipelineDesc pipelineDesc{};
        pipelineDesc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(bytes);
        pipelineDesc.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(m_Layout));
        m_Pipeline = m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(pipelineDesc));
        ASSERT_TRUE(m_Pipeline.IsValid());
        CreateFFTArray();
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        if (m_View.IsValid())
            m_Device->DestroyTextureView(m_View);
        if (m_Texture.IsValid())
            m_Device->DestroyTexture(m_Texture);
        if (m_Sampler.IsValid())
            m_Device->DestroySampler(m_Sampler);
        for (const auto buffer : m_Buffers)
        {
            if (buffer.IsValid())
                m_Device->DestroyBuffer(buffer);
        }
        m_Device->Shutdown();
    }

    BufferHandle MakeBuffer(size_t size, BufferUsage usage, const void* data)
    {
        BufferDesc desc{};
        desc.size = size;
        desc.usage = static_cast<uint32_t>(usage);
        desc.memoryUsage = BufferMemoryUsage::Upload;
        const BufferHandle buffer = m_Device->CreateBuffer(desc);
        m_Buffers.push_back(buffer);
        if (buffer.IsValid())
            m_Device->UpdateBuffer(buffer, 0, size, data);
        return buffer;
    }

    // Every texel of every layer holds its own value, so a sample point moved by a fraction of a texel
    // (15.6 mm is half a texel of the 0.5 m tile) reads another displacement.
    void CreateFFTArray()
    {
        TextureDesc textureDesc{};
        textureDesc.width = textureDesc.height = kFFTExtent;
        textureDesc.depth = textureDesc.mipLevels = textureDesc.sampleCount = 1;
        textureDesc.arrayLayers = kFFTLayers;
        textureDesc.format = static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT);
        textureDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
        m_Texture = m_Device->CreateTexture(textureDesc);
        ASSERT_TRUE(m_Texture.IsValid());
        TextureViewDesc viewDesc{};
        viewDesc.viewType = TextureViewType::View2DArray;
        viewDesc.levelCount = 1;
        viewDesc.layerCount = kFFTLayers;
        m_View = m_Device->CreateTextureView(m_Texture, viewDesc);
        ASSERT_TRUE(m_View.IsValid());
        m_Sampler = m_Device->CreateSampler(SamplerDesc::MaterialLinearRepeat("OceanGPUQueryTest"));
        ASSERT_TRUE(m_Sampler.IsValid());

        constexpr size_t kLayerFloats = static_cast<size_t>(kFFTExtent) * kFFTExtent * 4u;
        std::vector<float> texels(kLayerFloats * kFFTLayers);
        for (size_t i = 0; i < texels.size(); ++i)
            texels[i] = 0.2f * std::sin(static_cast<float>(i) * 0.37f) + 0.05f * std::cos(static_cast<float>(i) * 1.9f);
        const BufferHandle upload = MakeBuffer(texels.size() * sizeof(float), BufferUsage::TransferSrc, texels.data());
        ASSERT_TRUE(upload.IsValid());
        auto copy = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        copy->Begin();
        for (uint32_t layer = 0; layer < kFFTLayers; ++layer)
            copy->CopyBufferToTextureSubresource(upload, m_Texture, 0, layer, kFFTExtent, kFFTExtent,
                                                 layer * kLayerFloats * sizeof(float));
        copy->Barrier(ResourceBarrier::CreateTextureBarrier(m_Texture, ResourceState::CopyDest,
                                                            ResourceState::ShaderResource));
        copy->End();
        m_Device->ExecuteCommandLists({copy.get()});
        m_Device->WaitForIdle();
    }

    // Runs one request through the production upload (OceanGPUQuery) and the production shader.
    std::vector<GPUQueryResult> Run(const std::vector<WorldPosition>& points)
    {
        OceanGPUQuery query;
        EXPECT_NE(EnqueueAt(query, points), 0u);
        OceanParamsGPU ocean{};
        ocean.SeaLevel = 37.3f;
        ocean.FFTCascadeCount = kFFTLayers;
        ocean.Weight = 1.0f;
        ocean.MaxHorizontalDisplacement = 15.0f;
        ocean.MaxVerticalDisplacement = 10.0f;
        EXPECT_TRUE(query.PrepareNext(ocean, OceanCascadeLayoutGPU{}, OceanAnchor{}, false));
        OceanGPUQueryParamsGPU params{};
        query.FillParams(params);

        const BufferHandle paramsBuffer = MakeBuffer(sizeof(params), BufferUsage::Uniform, &params);
        std::vector<GPUQueryResult> results(kMaxOceanGPUQueryPointsPerDispatch);
        const BufferHandle output =
            MakeBuffer(results.size() * sizeof(GPUQueryResult), BufferUsage::Storage, results.data());
        DescriptorSetDesc descriptor{};
        descriptor.layout = m_Layout;
        const DescriptorSetHandle set = m_Device->CreateDescriptorSet(descriptor);
        EXPECT_TRUE(set.IsValid());
        m_Device->UpdateBufferBinding(set, 0, paramsBuffer, 0, sizeof(params));
        m_Device->UpdateCombinedImageSamplerBinding(set, 1, m_View, m_Sampler);
        m_Device->UpdateCombinedImageSamplerBinding(set, 2, m_View, m_Sampler);
        m_Device->UpdateStorageBufferBinding(set, 3, output, 0, results.size() * sizeof(GPUQueryResult));
        auto command = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        command->Begin();
        command->SetPipeline(m_Pipeline);
        command->BindDescriptorSet(0, set, m_Pipeline);
        command->Dispatch(1, 1, 1);
        command->End();
        m_Device->ExecuteCommandLists({command.get()});
        m_Device->WaitForIdle();
        const void* mapped = m_Device->MapBuffer(output);
        EXPECT_NE(mapped, nullptr);
        if (mapped)
            std::memcpy(results.data(), mapped, results.size() * sizeof(GPUQueryResult));
        m_Device->UnmapBuffer(output);
        results.resize(points.size());
        return results;
    }

    std::unique_ptr<IDevice> m_Device;
    DescriptorSetLayoutDesc m_Layout{};
    PipelineHandle m_Pipeline{};
    std::vector<BufferHandle> m_Buffers;
    TextureHandle m_Texture{};
    TextureViewHandle m_View{};
    SamplerHandle m_Sampler{};
};

// The bits of one result, but the 1.0 in Position.w.
void ExpectSameBits(const GPUQueryResult& a, const GPUQueryResult& b)
{
    for (uint32_t i = 0; i < 3u; ++i)
    {
        EXPECT_EQ(std::bit_cast<uint32_t>(a.Position[i]), std::bit_cast<uint32_t>(b.Position[i])) << "position " << i;
        EXPECT_EQ(std::bit_cast<uint32_t>(a.Normal[i]), std::bit_cast<uint32_t>(b.Normal[i])) << "normal " << i;
        EXPECT_EQ(std::bit_cast<uint32_t>(a.Displacement[i]), std::bit_cast<uint32_t>(b.Displacement[i]))
            << "displacement " << i;
    }
}

// Points 300 km and 10,000 km out on X and Z, each in a sector whose pattern offset is not zero.
const WorldPosition kFarPoints[] = {{300000.37, 0.0, -299980.61}, {10000000.29, 0.0, -9999488.83}};
} // namespace

// The GPU query 300 km and 10,000 km out reads, bit for bit, what it reads at the point's twin near the origin
// (the same point within the FFT pattern period): the height, the normal and the displacement.
TEST_F(OceanGPUQueryShaderTest, AFarPointReadsTheBitsOfItsTwinNearTheOrigin)
{
    for (const WorldPosition& point : kFarPoints)
    {
        SCOPED_TRACE(::testing::Message() << "x=" << point.X << " z=" << point.Z);
        const std::vector<GPUQueryResult> far = Run({point});
        const std::vector<GPUQueryResult> twin = Run({TwinNearTheOrigin(point)});
        ASSERT_EQ(far.size(), 1u);
        ASSERT_EQ(twin.size(), 1u);
        ExpectSameBits(far[0], twin[0]);
    }
}

// A point's result does not depend on the other points of its request: a request whose points lie in sectors on
// both sides of a sector edge 300 km out returns, for each point, the bits of that point queried alone.
TEST_F(OceanGPUQueryShaderTest, APointReadsTheSameBitsAloneAndInARequestThatCrossesASectorEdge)
{
    const std::vector<WorldPosition> request = {
        {300543.91, 0.0, -300543.75}, {300544.13, 0.0, -300544.27}, {301023.83, 0.0, -300990.12}};
    const std::vector<GPUQueryResult> together = Run(request);
    ASSERT_EQ(together.size(), request.size());
    for (size_t i = 0; i < request.size(); ++i)
    {
        SCOPED_TRACE(::testing::Message() << "point " << i);
        const std::vector<GPUQueryResult> alone = Run({request[i]});
        ASSERT_EQ(alone.size(), 1u);
        ExpectSameBits(together[i], alone[0]);
    }
}
