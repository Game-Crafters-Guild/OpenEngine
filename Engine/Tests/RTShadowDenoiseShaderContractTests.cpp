// Spatial-denoise contract on rt_shadow_denoise.comp. The RT shadow mask is a
// per-frame binary stipple; in a view without TAA history no jitter phase
// advances, so nothing resolves it temporally. This pass resolves it spatially
// instead. Three
// invariants are load-bearing and invisible to a pixel comparison:
//
//   * The blur is a JOINT BILATERAL keyed on the receiver's tangent PLANE, not a
//     plain box — otherwise it leaks light across occluder/receiver depth
//     discontinuities (contact shadows) and smears silhouettes. The plane
//     distance is dot(tap - center, normal).
//   * Sky taps (reverse-Z raw depth <= 0, staged with a non-positive view z) are
//     excluded, so a shadowed silhouette edge never averages in fully-lit sky.
//   * The output stays FRACTIONAL: the mask is a 0..1 occlusion, so the pass
//     writes the weighted mean directly with no threshold to {0,1}.
//
// Reads the repo shader source via GE_RENDERER_REPO_ROOT (dev-only anchor): a
// shader-only edit does not rebuild the staged copy, so the repo file is the
// artifact and is never stale. Follows RTShadowMaskShaderContractTests.

#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "SharedHeadlessDevice.h"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace
{

std::string ReadTextFile(const std::filesystem::path& path)
{
    std::ifstream f(path, std::ios::in | std::ios::binary);
    if (!f.is_open())
        return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Strip //-comments so prose describing the contract never satisfies it.
std::string StripLineComments(const std::string& source)
{
    std::string out;
    out.reserve(source.size());
    std::size_t pos = 0;
    while (pos < source.size())
    {
        const std::size_t comment = source.find("//", pos);
        const std::size_t lineEnd = source.find('\n', pos);
        if (comment == std::string::npos || (lineEnd != std::string::npos && comment > lineEnd))
        {
            if (lineEnd == std::string::npos)
            {
                out.append(source, pos, std::string::npos);
                break;
            }
            out.append(source, pos, lineEnd + 1 - pos);
            pos = lineEnd + 1;
            continue;
        }
        out.append(source, pos, comment - pos);
        if (lineEnd == std::string::npos)
            break;
        out.push_back('\n');
        pos = lineEnd + 1;
    }
    return out;
}

std::string RTShadowDenoiseSource()
{
#ifndef GE_RENDERER_REPO_ROOT
    return {};
#else
    const std::filesystem::path path = std::filesystem::path(GE_RENDERER_REPO_ROOT) /
                                       "Engine/Modules/Rendering/Shaders/rt_shadow_denoise.comp";
    return StripLineComments(ReadTextFile(path));
#endif
}

} // namespace

// The denoise must be a plane-aware joint bilateral: the tap weight falls off with
// distance from the receiver's tangent plane (dot(tap - center, normal)), which is
// what keeps the blur off occluder/receiver discontinuities.
TEST(RTShadowDenoiseShaderContract, PlaneAwareBilateralWeight)
{
    const std::string src = RTShadowDenoiseSource();
    ASSERT_FALSE(src.empty()) << "rt_shadow_denoise.comp not found via GE_RENDERER_REPO_ROOT";

    EXPECT_NE(src.find("dot(tapVP - centerVP, nVS)"), std::string::npos)
        << "the bilateral weight must measure off-tangent-plane distance (normal-aware)";
    EXPECT_NE(src.find("uParams.x"), std::string::npos)
        << "the kernel radius must come from the caller (penumbra-bounded footprint)";
}

// Sky taps (reverse-Z far, staged with view z <= 0) must be dropped so a
// receiver edge never averages in fully-lit sky.
TEST(RTShadowDenoiseShaderContract, SkyTapsExcluded)
{
    const std::string src = RTShadowDenoiseSource();
    ASSERT_FALSE(src.empty());

    const std::size_t skyTest = src.find("if (tapVP.z <= 0.0)");
    ASSERT_NE(skyTest, std::string::npos) << "sky taps must be excluded from the bilateral sum";
    const std::size_t skip = src.find("continue;", skyTest);
    ASSERT_NE(skip, std::string::npos) << "a sky tap must be skipped, not weighted";
    EXPECT_LT(skip - skyTest, std::size_t{64})
        << "the skip must be the sky test's own statement, not a later one";
}

// The mask carries a fractional 0..1 occlusion; the denoise writes the weighted
// mean directly and must never threshold it back to a binary value.
TEST(RTShadowDenoiseShaderContract, OutputStaysFractional)
{
    const std::string src = RTShadowDenoiseSource();
    ASSERT_FALSE(src.empty());

    EXPECT_NE(src.find("sum / wsum"), std::string::npos)
        << "the result must be the weighted mean (fractional), not a thresholded step";
    EXPECT_NE(src.find("imageStore(uMaskOut, pix, vec4(result))"), std::string::npos)
        << "the fractional mean must be stored unmodified";
    EXPECT_EQ(src.find("step("), std::string::npos)
        << "the denoise must not threshold the mask to {0,1}";
    EXPECT_EQ(src.find("result > 0.5"), std::string::npos)
        << "the denoise must not threshold the mask to {0,1}";
}

// Tile early-out tracks quantized [0, 255] minimum and maximum values so fractional
// fringe tiles and distance-fade tiles still run the bilateral filter.
TEST(RTShadowDenoiseShaderContract, UniformTileEarlyOutUsesQuantizedMinMax)
{
    const std::string source = RTShadowDenoiseSource();
    ASSERT_FALSE(source.empty()) << "rt_shadow_denoise.comp not found via GE_RENDERER_REPO_ROOT";

    EXPECT_EQ(source.find("s_TileHasLit"), std::string::npos);
    EXPECT_EQ(source.find("s_TileHasShadow"), std::string::npos);
    EXPECT_EQ(source.find("m > 0.5"), std::string::npos);
    EXPECT_EQ(source.find("m <= 0.5"), std::string::npos);
    EXPECT_NE(source.find("shared uint"), std::string::npos);
    EXPECT_NE(source.find("s_TileMinMask"), std::string::npos);
    EXPECT_NE(source.find("s_TileMaxMask"), std::string::npos);
    EXPECT_NE(source.find("atomicMin(s_TileMinMask"), std::string::npos);
    EXPECT_NE(source.find("atomicMax(s_TileMaxMask"), std::string::npos);
    EXPECT_NE(source.find("s_TileMinMask == s_TileMaxMask || centerVP.z <= 0.0"), std::string::npos);
}

namespace
{

constexpr uint32_t kDenoiseTestSize = 16u;
constexpr uint32_t kDenoiseTestTexels = kDenoiseTestSize * kDenoiseTestSize;
constexpr float kFlatReverseZDepth = 0.5f;

// GPU upload boundary matching RTShadowDenoiseParams (std140) in rt_shadow_denoise.comp.
struct DenoiseParamsUpload
{
    float InvProj[16];
    float Params[4];
};

std::vector<uint8_t> MakeCheckerboardMask(uint8_t lowByte, uint8_t highByte)
{
    std::vector<uint8_t> mask(kDenoiseTestTexels, lowByte);
    for (uint32_t row = 0; row < kDenoiseTestSize; ++row)
    {
        for (uint32_t column = 0; column < kDenoiseTestSize; ++column)
        {
            const bool isOdd = ((row + column) & 1u) != 0u;
            mask[row * kDenoiseTestSize + column] = isOdd ? highByte : lowByte;
        }
    }
    return mask;
}

class RTShadowDenoiseComputeTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        using namespace GameEngine::Rendering;
        DeviceDesc deviceDesc{};
        deviceDesc.preferredAPI = GraphicsAPI::Auto;
        deviceDesc.enableSwapchain = false;
        deviceDesc.enableDebugLayer = false;
        m_Device = CreateTestDevice(deviceDesc);
        if (!m_Device)
            GTEST_SKIP() << "No headless GPU device available";

        ShaderPackage package{};
        std::string errorMessage;
        ASSERT_TRUE(LoadShaderPkg("Shaders/rt_shadow_denoise.shaderpkg", m_Device->PreferredShaderSource(), package,
                                  &errorMessage))
            << errorMessage;
        m_Meta = std::move(package.meta);

        ComputePipelineDesc pipelineDesc{};
        pipelineDesc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(package.stageBytes.at("cs"));
        pipelineDesc.DebugName = "RTShadowDenoiseComputeTest";
        auto captureSet0 = [this](uint32_t setIndex, DescriptorSetLayoutDesc& layout)
        {
            if (setIndex == 0u)
                m_Layout = layout;
        };
        MaterialHelper::ApplyShaderMetaToComputeDesc(*m_Device, m_Meta, pipelineDesc,
                                                     MaterialBuilder::MergeMode::Auto, {true, 128}, captureSet0,
                                                     &errorMessage);
        m_Pipeline = m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(std::move(pipelineDesc)));
        ASSERT_TRUE(m_Pipeline.IsValid()) << errorMessage;

        m_Sampler = m_Device->CreateSampler(SamplerDesc::PointClamp("RTShadowDenoiseComputeTest"));
        ASSERT_TRUE(m_Sampler.IsValid());
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        for (const auto texture : m_Textures)
            m_Device->DestroyTexture(texture);
        for (const auto buffer : m_Buffers)
            m_Device->DestroyBuffer(buffer);
        if (m_Sampler.IsValid())
            m_Device->DestroySampler(m_Sampler);
        m_Device->Shutdown();
    }

    GameEngine::Rendering::BufferHandle CreateTrackedBuffer(size_t byteCount, GameEngine::Rendering::BufferUsage usage,
                                                            GameEngine::Rendering::BufferMemoryUsage memoryUsage)
    {
        GameEngine::Rendering::BufferDesc desc{};
        desc.size = byteCount;
        desc.usage = static_cast<uint32_t>(usage);
        desc.memoryUsage = memoryUsage;
        const auto handle = m_Device->CreateBuffer(desc);
        m_Buffers.push_back(handle);
        return handle;
    }

    GameEngine::Rendering::TextureHandle CreateTrackedTexture(GameEngine::Rendering::TextureFormat format,
                                                              uint32_t usageFlags)
    {
        GameEngine::Rendering::TextureDesc desc{};
        desc.width = kDenoiseTestSize;
        desc.height = kDenoiseTestSize;
        desc.depth = 1u;
        desc.mipLevels = 1u;
        desc.arrayLayers = 1u;
        desc.sampleCount = 1u;
        desc.format = static_cast<uint32_t>(format);
        desc.usage = usageFlags;
        const auto handle = m_Device->CreateTexture(desc);
        m_Textures.push_back(handle);
        return handle;
    }

    std::vector<uint8_t> DispatchDenoise(const std::vector<uint8_t>& inputMask)
    {
        using namespace GameEngine::Rendering;
        constexpr int kKernelRadius = 2;
        constexpr float kSpatialSigma = 1.0f;
        EXPECT_EQ(inputMask.size(), kDenoiseTestTexels);

        const uint32_t sampledUsage =
            static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
        const uint32_t outputUsage =
            static_cast<uint32_t>(TextureUsage::UnorderedAccess | TextureUsage::TransferSrc);
        const TextureHandle maskIn = CreateTrackedTexture(TextureFormat::R8_UNORM, sampledUsage);
        const TextureHandle depthIn = CreateTrackedTexture(TextureFormat::R32_FLOAT, sampledUsage);
        const TextureHandle maskOut = CreateTrackedTexture(TextureFormat::R8_UNORM, outputUsage);
        EXPECT_TRUE(maskIn.IsValid());
        EXPECT_TRUE(depthIn.IsValid());
        EXPECT_TRUE(maskOut.IsValid());

        const BufferHandle maskUpload =
            CreateTrackedBuffer(inputMask.size(), BufferUsage::TransferSrc, BufferMemoryUsage::Upload);
        std::memcpy(m_Device->MapBuffer(maskUpload), inputMask.data(), inputMask.size());
        m_Device->UnmapBuffer(maskUpload);

        const std::vector<float> flatDepth(kDenoiseTestTexels, kFlatReverseZDepth);
        const size_t depthBytes = flatDepth.size() * sizeof(float);
        const BufferHandle depthUpload =
            CreateTrackedBuffer(depthBytes, BufferUsage::TransferSrc, BufferMemoryUsage::Upload);
        std::memcpy(m_Device->MapBuffer(depthUpload), flatDepth.data(), depthBytes);
        m_Device->UnmapBuffer(depthUpload);

        const GameEngine::Mathematics::Matrix4x4 projection =
            GameEngine::Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0472f, 1.0f, 0.1f, 100.0f);
        const GameEngine::Mathematics::Matrix4x4 inverseProjection = GameEngine::Mathematics::Inverse(projection);
        DenoiseParamsUpload params{};
        std::memcpy(params.InvProj, inverseProjection.Data(), sizeof(params.InvProj));
        params.Params[0] = static_cast<float>(kKernelRadius);
        params.Params[1] = 1.0f;
        params.Params[2] = kSpatialSigma;
        params.Params[3] = 0.0f;
        const BufferHandle paramsBuffer =
            CreateTrackedBuffer(sizeof(params), BufferUsage::Uniform, BufferMemoryUsage::Upload);
        std::memcpy(m_Device->MapBuffer(paramsBuffer), &params, sizeof(params));
        m_Device->UnmapBuffer(paramsBuffer);

        DescriptorSetDesc setDesc{};
        setDesc.layout = m_Layout;
        setDesc.transient = true;
        const DescriptorSetHandle descriptorSet = m_Device->CreateDescriptorSet(setDesc);
        NamedDescriptorWriter writer(m_Device.get(), descriptorSet, m_Meta, 0u);
        writer.AddCombinedImageSampler("uMaskIn", maskIn, m_Sampler);
        writer.AddCombinedImageSampler("uDepth", depthIn, m_Sampler);
        writer.AddUniformBuffer("RTShadowDenoiseParams", paramsBuffer, 0u, sizeof(params));
        writer.AddStorageImage("uMaskOut", maskOut);
        writer.Flush();

        const BufferHandle readback = m_Device->CreateReadbackBuffer(kDenoiseTestTexels);
        m_Buffers.push_back(readback);

        auto commandList = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        commandList->Begin();
        commandList->Barrier(
            ResourceBarrier::CreateTextureBarrier(maskIn, ResourceState::Undefined, ResourceState::CopyDest));
        commandList->Barrier(
            ResourceBarrier::CreateTextureBarrier(depthIn, ResourceState::Undefined, ResourceState::CopyDest));
        commandList->Barrier(
            ResourceBarrier::CreateTextureBarrier(maskOut, ResourceState::Undefined, ResourceState::UnorderedAccess));
        commandList->CopyBufferToTextureSubresource(maskUpload, maskIn, 0u, 0u, kDenoiseTestSize, kDenoiseTestSize);
        commandList->CopyBufferToTextureSubresource(depthUpload, depthIn, 0u, 0u, kDenoiseTestSize, kDenoiseTestSize);
        commandList->Barrier(
            ResourceBarrier::CreateTextureBarrier(maskIn, ResourceState::CopyDest, ResourceState::ShaderResource));
        commandList->Barrier(
            ResourceBarrier::CreateTextureBarrier(depthIn, ResourceState::CopyDest, ResourceState::ShaderResource));
        commandList->SetPipeline(m_Pipeline);
        commandList->BindDescriptorSet(0u, descriptorSet, m_Pipeline);
        commandList->Dispatch(kDenoiseTestSize / 8u, kDenoiseTestSize / 8u, 1u);
        commandList->Barrier(
            ResourceBarrier::CreateTextureBarrier(maskOut, ResourceState::UnorderedAccess, ResourceState::CopySource));
        commandList->CopyTextureSubresourceToBuffer(maskOut, 0u, 0u, readback, kDenoiseTestSize, kDenoiseTestSize);
        commandList->End();

        std::vector<CommandList*> lists{commandList.get()};
        m_Device->ExecuteCommandLists(lists);
        m_Device->WaitForIdle();

        std::vector<uint8_t> output(kDenoiseTestTexels, 0u);
        std::memcpy(output.data(), m_Device->MapBuffer(readback), kDenoiseTestTexels);
        m_Device->UnmapBuffer(readback);
        return output;
    }

    std::unique_ptr<GameEngine::Rendering::IDevice> m_Device;
    GameEngine::Rendering::ShaderMeta m_Meta;
    GameEngine::Rendering::DescriptorSetLayoutDesc m_Layout;
    GameEngine::Rendering::PipelineHandle m_Pipeline;
    GameEngine::Rendering::SamplerHandle m_Sampler;
    std::vector<GameEngine::Rendering::TextureHandle> m_Textures;
    std::vector<GameEngine::Rendering::BufferHandle> m_Buffers;
};

} // namespace

// Quality-mode bright fringe tiles ({0.75, 1.0}) sit wholly above 0.5 and must still be smoothed.
TEST_F(RTShadowDenoiseComputeTest, BrightFringeTileIsSmoothed)
{
    constexpr uint8_t kThreeQuarters = 191u;
    constexpr uint8_t kFullLit = 255u;
    const std::vector<uint8_t> output = DispatchDenoise(MakeCheckerboardMask(kThreeQuarters, kFullLit));

    for (uint32_t row = 4u; row < kDenoiseTestSize - 4u; ++row)
    {
        for (uint32_t column = 4u; column < kDenoiseTestSize - 4u; ++column)
        {
            const uint8_t value = output[row * kDenoiseTestSize + column];
            EXPECT_GT(value, kThreeQuarters + 10u) << "pixel (" << column << ", " << row << ") skipped denoise";
            EXPECT_LT(value, kFullLit - 10u) << "pixel (" << column << ", " << row << ") skipped denoise";
        }
    }
}

// Quality-mode dark fringe tiles ({0.0, 0.25}) sit wholly at or below 0.5 and must still be smoothed.
TEST_F(RTShadowDenoiseComputeTest, DarkFringeTileIsSmoothed)
{
    constexpr uint8_t kFullShadow = 0u;
    constexpr uint8_t kOneQuarter = 64u;
    const std::vector<uint8_t> output = DispatchDenoise(MakeCheckerboardMask(kFullShadow, kOneQuarter));

    for (uint32_t row = 4u; row < kDenoiseTestSize - 4u; ++row)
    {
        for (uint32_t column = 4u; column < kDenoiseTestSize - 4u; ++column)
        {
            const uint8_t value = output[row * kDenoiseTestSize + column];
            EXPECT_GT(value, kFullShadow + 10u) << "pixel (" << column << ", " << row << ") skipped denoise";
            EXPECT_LT(value, kOneQuarter - 10u) << "pixel (" << column << ", " << row << ") skipped denoise";
        }
    }
}

// Uniform tiles pass through bit-identically without running the bilateral loop.
TEST_F(RTShadowDenoiseComputeTest, UniformTilesPassThroughBitIdentically)
{
    for (const uint8_t level : {uint8_t{0u}, uint8_t{64u}, uint8_t{191u}, uint8_t{255u}})
    {
        const std::vector<uint8_t> input(kDenoiseTestTexels, level);
        const std::vector<uint8_t> output = DispatchDenoise(input);
        EXPECT_EQ(output, input) << "uniform level " << static_cast<unsigned>(level) << " changed";
    }
}
