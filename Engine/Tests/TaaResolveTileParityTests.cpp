#include "Engine/Rendering/Pipeline/Nodes/TemporalAANode.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "StorageImageLayoutHelper.h"
#include "TestGraphicsInterfaces.h"
#include "Types/Color.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <ostream>
#include <string>
#include <tuple>
#include <vector>

using namespace GameEngine::Rendering;

namespace
{
// The tile form of the TAA upscaling resolve reads its history neighborhood
// from a tile that the group loads once. The reference is the per-pixel form,
// which reads every history texel per pixel.
constexpr const char* kTilePackage = "Shaders/taa_resolve_upscale_tile.shaderpkg";
constexpr const char* kPerPixelPackage = "Shaders/taa_resolve_upscale.shaderpkg";
constexpr uint32_t kGroupSize = 8; // local_size of taa_resolve_upscale.comp
constexpr uint32_t kReactiveBinding = 8; // uReactive of taa_resolve_upscale.comp
constexpr uint32_t kTexelBytes = 8; // R16G16B16A16_FLOAT
constexpr float kMotionSentinel = 100.f; // above kMVSentinel: reproject from depth
constexpr float kDebugOff = 0.f;
constexpr float kDebugRejection = 2.f; // r = depth reject, b = shading change or offscreen

struct ParityCase
{
    const char* Name;
    uint32_t OutWidth, OutHeight; // display extent: history and output
    uint32_t InWidth, InHeight;   // internal extent: scene colour, depth, motion
    float SceneHistory;           // uParams2.w: -1 unchanged scene, 0 per-pixel proof, +1 changed scene
    bool CameraMoves;             // the previous view is shifted: no pixel is still
    bool HistoryValid = true;     // uParams0.y: false seeds history from the current frame
    bool ExtremeHistory = false;  // history at the shading test's boundary, with +inf, NaN and huge texels
};

void PrintTo(const ParityCase& c, std::ostream* os) { *os << c.Name; }

using Pixel = std::array<float, 4>; // One R32G32B32A32_FLOAT texel, the layout of each image the test uploads.

uint32_t Hash(uint32_t x, uint32_t y, uint32_t salt)
{
    uint32_t h = x * 0x8da6b343u ^ y * 0xd8163841u ^ salt * 0xcb1ab31fu;
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    return h ^ (h >> 15);
}

// Reverse-Z raster depth: 0.5 and 0.55 in blocks of 5 texels, so pixels near a
// block edge use the wide shading radius and the others radius 1. A sky corner.
float RasterDepth(const ParityCase& c, uint32_t x, uint32_t y)
{
    if (x < c.InWidth / 6 && y < c.InHeight / 6)
        return 0.f;
    return ((x / 5 + y / 5) & 1u) ? .55f : .5f;
}

// Internal texels 3..12 on both axes move, except texel (6, 6). At render
// scale 0.75 that texel is the only still pixel of display group (1, 1).
bool Moves(uint32_t x, uint32_t y)
{
    return x >= 3 && x <= 12 && y >= 3 && y <= 12 && !(x == 6 && y == 6);
}

// A bright texel at the first tile entry of some groups, at the last tile
// entry of others, and at random. A window with no bright texel has a
// shading change; a 3x3 window with none is uniform.
bool BrightHistory(uint32_t x, uint32_t y)
{
    const bool firstEntry = (x + 4) % kGroupSize == 0 && (y + 4) % kGroupSize == 0 &&
                            ((x + 4) / kGroupSize + (y + 4) / kGroupSize) % 3 == 0;
    const bool lastEntry = x >= 11 && y >= 11 && (x - 11) % kGroupSize == 0 && (y - 11) % kGroupSize == 0 &&
                           ((x - 11) / kGroupSize + (y - 11) / kGroupSize) % 3 == 1;
    return firstEntry || lastEntry || Hash(x, y, 2) % 200u == 0;
}

constexpr GameEngine::ColorLinear kSceneColor{.6f, .54f, .66f};
constexpr float kHistoryScale = 1.25f; // pre-exposure 1.25 over a previous 1.0

// The history channel that the resolve scales to the scene channel minus the
// shading test's tolerance, moved by step float steps.
float ShadingBoundaryTexel(float scene, int32_t step)
{
    const float boundary = (scene - (scene * .002f + 1e-5f * kHistoryScale)) / kHistoryScale;
    return std::bit_cast<float>(std::bit_cast<int32_t>(boundary) + step);
}

// A ramp of 129 float steps across the shading test's boundary, and some
// texels at +inf, NaN, the half-float maximum and above it.
GameEngine::ColorLinear ExtremeHistoryColor(const ParityCase& c, uint32_t x, uint32_t y)
{
    const uint32_t h = Hash(x, y, 3);
    if (h % 61u == 0)
    {
        constexpr std::array<float, 4> kExtremes = {std::numeric_limits<float>::infinity(),
                                                    std::numeric_limits<float>::quiet_NaN(), 65504.f, 1e7f};
        const float e = kExtremes[(h / 61u) % kExtremes.size()];
        return {e, e, e};
    }
    const int32_t step = int32_t((x + y * c.OutWidth) % 129u) - 64;
    return {ShadingBoundaryTexel(kSceneColor.r, step), ShadingBoundaryTexel(kSceneColor.g, step),
            ShadingBoundaryTexel(kSceneColor.b, step)};
}

// History: grey, with noise on the right half, the bright texels above, and
// the raster depth of the pixel, except in a disoccluded block.
Pixel HistoryTexel(const ParityCase& c, uint32_t x, uint32_t y)
{
    float v = BrightHistory(x, y) ? 1.f : .3f;
    if (x >= c.OutWidth / 2)
        v += float(Hash(x, y, 1) % 1000u) * 1e-4f;
    const float u = (float(x) + .5f) / float(c.OutWidth);
    const float w = (float(y) + .5f) / float(c.OutHeight);
    const uint32_t xIn = std::min(uint32_t(u * float(c.InWidth)), c.InWidth - 1);
    const uint32_t yIn = std::min(uint32_t(w * float(c.InHeight)), c.InHeight - 1);
    const bool disoccluded = x >= c.OutWidth * 5 / 8 && x < c.OutWidth * 7 / 8 && y >= c.OutHeight / 2;
    const float depth = disoccluded ? .3f : RasterDepth(c, xIn, yIn);
    if (c.ExtremeHistory)
    {
        const GameEngine::ColorLinear rgb = ExtremeHistoryColor(c, x, y);
        return {rgb.r, rgb.g, rgb.b, depth};
    }
    return {v, .9f * v, 1.1f * v, depth};
}

// Metal compiles the same SPIR-V through its own translator, so each API gets its own parity run.
std::unique_ptr<IDevice> CreateParityDevice(GraphicsAPI api, std::string& skipReason)
{
    DeviceDesc desc{};
    desc.preferredAPI = api;
    desc.enableSwapchain = false;
    return GameEngine::TestUtils::CreateTestDeviceOfInterface(desc, skipReason);
}

class TaaResolveTileParityTest : public testing::TestWithParam<std::tuple<ParityCase, GraphicsAPI>>
{
protected:
    std::unique_ptr<IDevice> m_Device;

    void SetUp() override
    {
        std::string skipReason;
        m_Device = CreateParityDevice(std::get<1>(GetParam()), skipReason);
        if (!m_Device)
            GTEST_SKIP() << skipReason;
    }
    void TearDown() override
    {
        if (m_Device)
            m_Device->Shutdown();
    }

    TextureHandle UploadTexture(CommandList* cl, std::vector<BufferHandle>& buffers, uint32_t width,
                                uint32_t height, const std::vector<Pixel>& pixels)
    {
        TextureDesc td{};
        td.width = width;
        td.height = height;
        td.depth = td.mipLevels = td.arrayLayers = td.sampleCount = 1;
        td.format = static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT);
        td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
        auto texture = m_Device->CreateTexture(td);
        BufferDesc bd{};
        bd.size = pixels.size() * sizeof(Pixel);
        bd.usage = static_cast<uint32_t>(BufferUsage::TransferSrc);
        bd.memoryUsage = BufferMemoryUsage::Upload;
        auto upload = m_Device->CreateBuffer(bd);
        buffers.push_back(upload);
        if (void* mapped = m_Device->MapBuffer(upload))
            std::memcpy(mapped, pixels.data(), bd.size);
        m_Device->UnmapBuffer(upload);
        cl->CopyBufferToTextureSubresource(upload, texture, 0, 0, width, height);
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::CopyDest, ResourceState::ShaderResource));
        return texture;
    }

    BufferHandle UploadBuffer(std::vector<BufferHandle>& buffers, BufferUsage usage, const void* data, size_t size)
    {
        BufferDesc bd{};
        bd.size = size;
        bd.usage = static_cast<uint32_t>(usage);
        bd.memoryUsage = BufferMemoryUsage::Upload;
        auto buffer = m_Device->CreateBuffer(bd);
        buffers.push_back(buffer);
        if (void* mapped = m_Device->MapBuffer(buffer))
            std::memcpy(mapped, data, size);
        m_Device->UnmapBuffer(buffer);
        return buffer;
    }

    // Runs one arm on the case's inputs. Returns the history image, then the
    // output image, kTexelBytes per texel, or nothing on a failure.
    std::vector<uint8_t> Run(const std::vector<uint8_t>& shader, float debugMode)
    {
        const ParityCase& c = std::get<0>(GetParam());
        DescriptorSetLayoutDesc layout{};
        for (uint32_t i = 0; i <= kReactiveBinding; ++i)
        {
            DescriptorBinding b{};
            b.binding = i;
            b.count = 1;
            b.shaderStages = kShaderStageCompute;
            b.type = i < 2 ? DescriptorType::StorageImage
                   : i == 6 ? DescriptorType::UniformBuffer
                   : i == 7 ? DescriptorType::StorageBuffer : DescriptorType::CombinedImageSampler;
            layout.bindings.push_back(b);
        }
        ComputePipelineDesc pd{};
        pd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(shader);
        pd.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(layout));
        auto pipeline = m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(pd));
        if (!pipeline.IsValid())
            return {};
        DescriptorSetDesc sd{};
        sd.layout = layout;
        sd.transient = true;
        auto set = m_Device->CreateDescriptorSet(sd);
        auto sampler = m_Device->CreateSampler(SamplerDesc::MaterialLinearClamp("TaaTileParity"));
        std::vector<TextureHandle> textures;
        std::vector<BufferHandle> buffers;
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();

        for (uint32_t binding = 0; binding < 2; ++binding)
        {
            TextureDesc td{};
            td.width = c.OutWidth;
            td.height = c.OutHeight;
            td.depth = td.mipLevels = td.arrayLayers = td.sampleCount = 1;
            td.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
            td.usage = static_cast<uint32_t>(TextureUsage::UnorderedAccess | TextureUsage::TransferSrc);
            textures.push_back(m_Device->CreateTexture(td));
            TransitionForStorageAccess(cl.get(), textures.back(), ResourceState::Undefined, 0, 1);
            m_Device->UpdateStorageImageBinding(set, binding, textures.back());
        }
        std::vector<Pixel> color, depth, motion, history;
        for (uint32_t y = 0; y < c.InHeight; ++y)
            for (uint32_t x = 0; x < c.InWidth; ++x)
            {
                color.push_back({kSceneColor.r, kSceneColor.g, kSceneColor.b, 1.f});
                depth.push_back({RasterDepth(c, x, y), 0.f, 0.f, 0.f});
                motion.push_back(Moves(x, y) ? Pixel{.003f, -.002f, 0.f, 0.f}
                                             : Pixel{kMotionSentinel, kMotionSentinel, 0.f, 0.f});
            }
        for (uint32_t y = 0; y < c.OutHeight; ++y)
            for (uint32_t x = 0; x < c.OutWidth; ++x)
                history.push_back(HistoryTexel(c, x, y));
        const std::array<const std::vector<Pixel>*, 4> inputs{&color, &depth, &motion, &history};
        for (uint32_t i = 0; i < inputs.size(); ++i)
        {
            const bool display = i == 3;
            textures.push_back(UploadTexture(cl.get(), buffers, display ? c.OutWidth : c.InWidth,
                                             display ? c.OutHeight : c.InHeight, *inputs[i]));
            m_Device->UpdateCombinedImageSamplerBinding(set, 2 + i, textures.back(), sampler);
        }
        // No late transparent drew: the reactive mask is 0 everywhere.
        textures.push_back(UploadTexture(cl.get(), buffers, c.InWidth, c.InHeight,
                                         std::vector<Pixel>(size_t(c.InWidth) * c.InHeight, Pixel{})));
        m_Device->UpdateCombinedImageSamplerBinding(set, kReactiveBinding, textures.back(), sampler);

        // Identity matrices; a camera move shifts the previous view by 0.02 in NDC x.
        std::vector<float> params(32, 0.f);
        for (int i = 0; i < 16; i += 5)
            params[i] = params[i + 16] = 1.f;
        if (c.CameraMoves)
            params[16 + 12] = .02f;
        const float inW = float(c.InWidth), inH = float(c.InHeight);
        const float outW = float(c.OutWidth), outH = float(c.OutHeight);
        params.insert(params.end(), {inW, inH, 1.f / inW, 1.f / inH, outW, outH, 1.f / outW, 1.f / outH,
                                     .95f, c.HistoryValid ? 1.f : 0.f, debugMode, 0.f, 1.25f, .01f, 0.f, .5f,
                                     .25f / inW, -.25f / inH, 0.f, c.SceneHistory});
        auto ubo = UploadBuffer(buffers, BufferUsage::Uniform, params.data(), params.size() * sizeof(float));
        m_Device->UpdateBufferBinding(set, 6, ubo, 0, params.size() * sizeof(float));
        // ExposureHistoryBlock: pre-exposure 1.25 over a previous 1.0 scales history by 1.25.
        struct
        {
            float exposureScale = 1.f;
            uint32_t valid = 1;
            float preExposure = 1.25f;
            float previousPreExposure = 1.f;
        } exposure;
        auto ssbo = UploadBuffer(buffers, BufferUsage::Storage, &exposure, sizeof(exposure));
        m_Device->UpdateStorageBufferBinding(set, 7, ssbo, 0, sizeof(exposure));

        const size_t imageBytes = size_t(c.OutWidth) * c.OutHeight * kTexelBytes;
        auto readback = m_Device->CreateReadbackBuffer(2 * imageBytes);
        buffers.push_back(readback);
        cl->SetPipeline(pipeline);
        cl->BindDescriptorSet(0, set, pipeline);
        cl->Dispatch((c.OutWidth + kGroupSize - 1) / kGroupSize, (c.OutHeight + kGroupSize - 1) / kGroupSize, 1);
        for (uint32_t image = 0; image < 2; ++image)
        {
            cl->Barrier(ResourceBarrier::CreateTextureBarrier(textures[image], ResourceState::UnorderedAccess,
                                                              ResourceState::CopySource));
            cl->CopyTextureSubresourceToBuffer(textures[image], 0, 0, readback, c.OutWidth, c.OutHeight, 0, 0,
                                               image * imageBytes);
        }
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->FinalizeFrame();
        m_Device->WaitForIdle();
        std::vector<uint8_t> result;
        if (const auto* data = static_cast<const uint8_t*>(m_Device->MapBuffer(readback)))
        {
            result.assign(data, data + 2 * imageBytes);
            m_Device->UnmapBuffer(readback);
        }
        for (auto t : textures)
            m_Device->DestroyTexture(t);
        for (auto b : buffers)
            m_Device->DestroyBuffer(b);
        m_Device->DestroySampler(sampler);
        return result;
    }
};

std::vector<uint8_t> LoadKernel(const char* package)
{
    ShaderPackage pkg{};
    std::string error;
    if (!LoadShaderPkg(package, ShaderSourceKind::SpirV, pkg, &error))
        return {};
    const auto cs = pkg.stageBytes.find("cs");
    return cs == pkg.stageBytes.end() ? std::vector<uint8_t>{} : cs->second;
}

// The half-float bits of channel c at texel i of the output image.
uint16_t OutputChannel(const std::vector<uint8_t>& images, size_t i, size_t c)
{
    uint16_t h = 0;
    std::memcpy(&h, images.data() + images.size() / 2 + i * kTexelBytes + c * 2, 2);
    return h;
}

TEST_P(TaaResolveTileParityTest, TileFormWritesTheSamePixels)
{
    const std::vector<uint8_t> tile = LoadKernel(kTilePackage);
    const std::vector<uint8_t> perPixel = LoadKernel(kPerPixelPackage);
    ASSERT_FALSE(tile.empty()) << kTilePackage;
    ASSERT_FALSE(perPixel.empty()) << kPerPixelPackage;
    const ParityCase& c = std::get<0>(GetParam());
    for (const float debugMode : {kDebugOff, kDebugRejection})
    {
        const std::vector<uint8_t> expected = Run(perPixel, debugMode);
        const std::vector<uint8_t> actual = Run(tile, debugMode);
        ASSERT_FALSE(expected.empty());
        ASSERT_EQ(expected.size(), actual.size());
        const size_t texels = expected.size() / kTexelBytes;
        size_t differing = 0, first = texels;
        for (size_t i = 0; i < texels; ++i)
            if (std::memcmp(expected.data() + i * kTexelBytes, actual.data() + i * kTexelBytes, kTexelBytes) != 0)
            {
                ++differing;
                first = std::min(first, i);
            }
        const size_t imageTexels = texels / 2;
        EXPECT_EQ(differing, 0u) << "debug mode " << debugMode << ": first differing texel at "
                                 << (first % imageTexels) % c.OutWidth << "," << (first % imageTexels) / c.OutWidth
                                 << (first < imageTexels ? " in the history" : " in the output");
        if (debugMode != kDebugRejection || c.CameraMoves || c.SceneHistory < -.5f || !c.HistoryValid)
            continue;
        // The inputs reach both outcomes of the shading test and a depth reject.
        constexpr uint16_t kHalfOne = 0x3c00;
        size_t changed = 0, kept = 0, rejected = 0;
        for (size_t i = 0; i < imageTexels; ++i)
        {
            (OutputChannel(expected, i, 2) == kHalfOne ? changed : kept) += 1;
            rejected += OutputChannel(expected, i, 0) == kHalfOne;
        }
        EXPECT_GT(changed, 0u);
        EXPECT_GT(kept, 0u);
        EXPECT_GT(rejected, 0u);
    }
}

// Display extents are not multiples of 8. Render scale 0.5 exactly gives
// shading radius 4, the tile border; below 0.5 the radius is 5 and the group
// reads per pixel. At 0.75 and 2/3 the radius is 3. At 0.75, display group
// (1, 1) has one still pixel.
const ParityCase kCases[] = {
    {"HalfScale", 38, 26, 19, 13, 0.f, false},
    {"HalfScaleChangedScene", 38, 26, 19, 13, 1.f, false},
    {"HalfScaleUnchangedScene", 38, 26, 19, 13, -1.f, false},
    {"NearHalfScaleWide", 77, 45, 39, 23, 0.f, false},
    {"ThreeQuarterScale", 44, 36, 33, 27, 0.f, false},
    {"ThreeQuarterScaleExtremeHistory", 44, 36, 33, 27, 0.f, false, true, true},
    {"TwoThirdsScale", 60, 42, 40, 28, 0.f, false},
    {"TwoThirdsScaleExtremeHistory", 60, 42, 40, 28, 0.f, false, true, true},
    {"NativeScale", 21, 13, 21, 13, 0.f, false},
    {"BelowHalfScale", 38, 26, 18, 12, 0.f, false},
    {"OneGroupMostlyOutside", 5, 3, 3, 2, 0.f, false},
    {"CameraMoves", 38, 26, 19, 13, 0.f, true},
    {"HistoryReset", 38, 26, 19, 13, 0.f, false, false},
};

// Names an instance by its case and its interface ("CameraMoves_Metal").
std::string CaseAndInterfaceName(const testing::TestParamInfo<std::tuple<ParityCase, GraphicsAPI>>& info)
{
    return std::string(std::get<0>(info.param).Name) + "_" +
           GameEngine::TestUtils::GraphicsInterfaceName(std::get<1>(info.param));
}

INSTANTIATE_TEST_SUITE_P(Cases, TaaResolveTileParityTest,
                         testing::Combine(testing::ValuesIn(kCases),
                                          testing::ValuesIn(GameEngine::TestUtils::GraphicsInterfacesInThisBuild())),
                         CaseAndInterfaceName);

#if defined(__APPLE__)
// TAA upscaling stays off when the package that the device's capabilities name is not staged.
TEST(TaaUpscaleResolvePackage, TheMetalDeviceFindsThePackageItsCapabilitiesName)
{
    using GameEngine::Engine::Renderer::Pipeline::Nodes::TemporalAANode;
    std::string skipReason;
    const std::unique_ptr<IDevice> device = CreateParityDevice(GraphicsAPI::Metal, skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    const char* package = TemporalAANode::UpscaleResolvePackage(device->GetCapabilities());
    EXPECT_FALSE(LoadKernel(package).empty()) << package;
    device->Shutdown();
}
#endif

// Only a device that prefers shared-memory neighborhoods runs the tile form.
TEST(TaaUpscaleResolvePackage, TheTileFormRunsOnlyWhereTheDevicePrefersSharedMemoryNeighborhoods)
{
    using GameEngine::Engine::Renderer::Pipeline::Nodes::TemporalAANode;
    RenderingDeviceCapabilities capabilities{};
    EXPECT_STREQ(TemporalAANode::UpscaleResolvePackage(capabilities), kPerPixelPackage);
    capabilities.prefersSharedMemoryNeighborhoods = true;
    EXPECT_STREQ(TemporalAANode::UpscaleResolvePackage(capabilities), kTilePackage);
}
} // namespace
