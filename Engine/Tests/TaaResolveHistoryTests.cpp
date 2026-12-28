#include <gtest/gtest.h>
#include "TestDeviceHelper.h"
#include "StorageImageLayoutHelper.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include <array>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine::Rendering;
namespace
{
using Pixel = std::array<float, 4>;
// The reactive mask's binding in both resolve forms (taa_resolve.comp, taa_resolve_upscale.comp).
constexpr uint32_t kReactiveBinding = 8;
// The exposure history's binding in both resolve forms: the resolve reads the pre-exposure from it.
constexpr uint32_t kExposureBinding = 7;

// ExposureHistoryBlock (pre_exposure.glsl).
struct ExposureHistory
{
    float ExposureScale;
    uint32_t Valid;
    float PreExposure;
    float PreviousPreExposure;
};

// An exposure history of `preExposure`, held since the last frame.
BufferHandle UploadExposure(IDevice& device, float preExposure)
{
    const ExposureHistory exposure{preExposure, 1u, preExposure, preExposure};
    BufferDesc bd{};
    bd.size = sizeof(exposure);
    bd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    bd.memoryUsage = BufferMemoryUsage::Upload;
    const BufferHandle buffer = device.CreateBuffer(bd);
    if (void* mapped = device.MapBuffer(buffer))
        std::memcpy(mapped, &exposure, sizeof(exposure));
    device.UnmapBuffer(buffer);
    return buffer;
}

// An RGBA32F image the resolve samples, uploaded and ready to read.
TextureHandle UploadImage(IDevice& device, CommandList& cl, std::vector<BufferHandle>& buffers, uint32_t width,
                          uint32_t height, const std::vector<Pixel>& pixels)
{
    TextureDesc td{};
    td.width = width;
    td.height = height;
    td.depth = td.mipLevels = td.arrayLayers = td.sampleCount = 1;
    td.format = static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT);
    td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
    const TextureHandle texture = device.CreateTexture(td);
    BufferDesc bd{};
    bd.size = pixels.size() * sizeof(Pixel);
    bd.usage = static_cast<uint32_t>(BufferUsage::TransferSrc);
    bd.memoryUsage = BufferMemoryUsage::Upload;
    const BufferHandle upload = device.CreateBuffer(bd);
    buffers.push_back(upload);
    if (void* mapped = device.MapBuffer(upload))
        std::memcpy(mapped, pixels.data(), bd.size);
    device.UnmapBuffer(upload);
    cl.CopyBufferToTextureSubresource(upload, texture, 0, 0, width, height);
    cl.Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::CopyDest, ResourceState::ShaderResource));
    return texture;
}

float DecodeHalf(uint16_t h)
{
    const int exponent = (h >> 10) & 31;
    const float mantissa = float((h & 1023) + (exponent ? 1024 : 0));
    return exponent == 31 ? std::numeric_limits<float>::quiet_NaN()
                          : (h & 0x8000 ? -1.f : 1.f) * std::ldexp(mantissa, exponent ? exponent - 25 : -24);
}

// Run the shipped compute kernels, with authored current/history/depth inputs.
// Native uses 8x8; TAAU uses an 8x8 raster and a 16x16 history/output grid.
class TaaResolveHistoryTests : public testing::TestWithParam<bool>
{
protected:
    std::unique_ptr<IDevice> device;
    void SetUp() override
    {
        device = CreateVulkanDeviceFast();
        if (!device) GTEST_SKIP() << "No Vulkan device";
    }
    void TearDown() override { if (device) device->Shutdown(); }

    float Resolve(float currentValue, float historyValue, float historyDepth,
                  bool mixedDepth = false, bool isolatedHistory = false, bool debugRejection = false, float surfaceDepth = .5f,
                  std::vector<Pixel>* feedback = nullptr, int phase = 0,
                  bool sceneMoving = false, bool currentContrast = false,
                  bool stableScene = false, bool thinOverGround = false, bool varyingHistory = false)
    {
        const uint32_t outputSize = GetParam() ? 16u : 8u;
        const float jitterY = feedback && phase >= 0 ? ((phase % 8) - 3.5f) / 8.f : 0.f;
        ShaderPackage pkg{};
        std::string error;
        const char* path = GetParam() ? "Shaders/taa_resolve_upscale.shaderpkg" : "Shaders/taa_resolve.shaderpkg";
        if (!LoadShaderPkg(path, device->PreferredShaderSource(), pkg, &error))
        {
            ADD_FAILURE() << path << ": " << error;
            return NAN;
        }
        DescriptorSetLayoutDesc layout{};
        for (uint32_t i = 0; i <= kReactiveBinding; ++i)
        {
            DescriptorBinding b{};
            b.binding = i;
            b.count = 1;
            b.shaderStages = kShaderStageCompute;
            b.type = i < 2 ? DescriptorType::StorageImage
                   : i == 6 ? DescriptorType::UniformBuffer
                   : i == kExposureBinding ? DescriptorType::StorageBuffer : DescriptorType::CombinedImageSampler;
            layout.bindings.push_back(b);
        }
        ComputePipelineDesc pd{};
        pd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(pkg.stageBytes.at("cs"));
        pd.DescriptorSetLayouts.push_back(device->InternDescriptorSetLayout(layout));
        auto pipeline = device->GetOrCreateComputePipeline(device->InternComputePipeline(pd));
        EXPECT_TRUE(pipeline.IsValid());
        DescriptorSetDesc sd{};
        sd.layout = layout;
        sd.transient = true;
        auto set = device->CreateDescriptorSet(sd);
        auto sampler = device->CreateSampler(SamplerDesc::MaterialLinearClamp("TaaOracle"));
        std::vector<TextureHandle> textures;
        std::vector<BufferHandle> buffers;
        auto cl = device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        for (uint32_t binding = 0; binding < 6; ++binding)
        {
            const uint32_t size = binding < 2 || binding == 5 ? outputSize : 8u;
            TextureDesc td{};
            td.width = td.height = size;
            td.depth = td.mipLevels = td.arrayLayers = td.sampleCount = 1;
            td.format = static_cast<uint32_t>(binding < 2 ? TextureFormat::R16G16B16A16_FLOAT : TextureFormat::R32G32B32A32_FLOAT);
            td.usage = static_cast<uint32_t>(TextureUsage::UnorderedAccess | TextureUsage::ShaderResource | TextureUsage::TransferSrc | TextureUsage::TransferDst);
            auto texture = device->CreateTexture(td);
            textures.push_back(texture);
            if (binding < 2)
            {
                TransitionForStorageAccess(cl.get(), texture, ResourceState::Undefined, 0, 1);
                device->UpdateStorageImageBinding(set, binding, texture);
                continue;
            }
            std::vector<Pixel> pixels(size * size);
            for (uint32_t y = 0; y < size; ++y)
                for (uint32_t x = 0; x < size; ++x)
                {
                    const float current = currentContrast && (x & 1u)
                        ? 2.f * historyValue - currentValue : currentValue;
                    Pixel p{current,current,current,1};
                    if (binding == 3) p = {mixedDepth ? (x < 4 ? .25f : .75f) : surfaceDepth,0,0,0};
                    if (binding == 4) p = {100,100,0,0}; // analytic stationary reprojection
                    if (binding == 5)
                    {
                        float v = isolatedHistory && (x != size / 2 || y != size / 2) ? currentValue : historyValue;
                        if (varyingHistory) v *= .5f + float(x) / float(size);
                        p = {v,v,v,historyDepth};
                    }
                    if (feedback)
                    {
                        // Analytic raster samples of one stationary silhouette
                        // across eight jitter phases, not a changing material.
                        const float sampleY = float(y) - jitterY;
                        if (binding == 2 && phase >= 0)
                        {
                            const float v = sampleY >= 3.5f && sampleY < 3.75f ? 32.f : .25f;
                            p = {v,v,v,1};
                        }
                        if (binding == 3 && phase >= 0)
                        {
                            // The steep grazing facet moves between raster rows
                            // 3 and 4; the flatter interior remains visible. Sky
                            // may sit two input texels from the evaluated pixel.
                            const float d = sampleY < 3.25f ? 0.f : sampleY < 4.f ?
                                .46f + (sampleY - 3.25f) * .05f : .4975f + (sampleY - 4.f) * .005f;
                            p = {d,0,0,0};
                            if (thinOverGround)
                                p[0] = sampleY >= 3.5f && sampleY < 3.75f ? .75f : .25f;
                        }
                        if (binding == 5 && !feedback->empty())
                            p = (*feedback)[y * size + x];
                    }
                    pixels[y * size + x] = p;
                }
            BufferDesc bd{};
            bd.size = pixels.size() * sizeof(Pixel);
            bd.usage = static_cast<uint32_t>(BufferUsage::TransferSrc);
            bd.memoryUsage = BufferMemoryUsage::Upload;
            auto upload = device->CreateBuffer(bd);
            buffers.push_back(upload);
            auto mapped = device->MapBuffer(upload);
            EXPECT_NE(mapped, nullptr);
            if (mapped) std::memcpy(mapped, pixels.data(), bd.size);
            device->UnmapBuffer(upload);
            cl->CopyBufferToTextureSubresource(upload, texture, 0, 0, size, size);
            cl->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::CopyDest, ResourceState::ShaderResource));
            device->UpdateCombinedImageSamplerBinding(set, binding, texture, sampler);
        }
        // No late transparent drew: the reactive mask is 0 everywhere.
        textures.push_back(UploadImage(*device, *cl, buffers, 8u, 8u, std::vector<Pixel>(64, Pixel{})));
        device->UpdateCombinedImageSamplerBinding(set, kReactiveBinding, textures.back(), sampler);
        std::vector<float> params(32, 0);
        for (int i = 0; i < 16; i += 5) params[i] = params[i + 16] = 1;
        auto append = [&](std::initializer_list<float> values) { params.insert(params.end(), values); };
        append({8,8,1.f/8,1.f/8});
        if (GetParam()) append({float(outputSize),float(outputSize),1.f/outputSize,1.f/outputSize});
        append({.95f,1,debugRejection ? 2.f : 0.f,0});
        append({1.25f,.01f,0,.5f});
        append({0,jitterY / 8.f,0,sceneMoving ? 1.f : stableScene ? -1.f : 0.f});
        BufferDesc bd{};
        bd.size = params.size() * sizeof(float);
        bd.usage = static_cast<uint32_t>(BufferUsage::Uniform);
        bd.memoryUsage = BufferMemoryUsage::Upload;
        auto ubo = device->CreateBuffer(bd);
        buffers.push_back(ubo);
        auto mapped = device->MapBuffer(ubo);
        EXPECT_NE(mapped, nullptr);
        if (mapped) std::memcpy(mapped, params.data(), bd.size);
        device->UnmapBuffer(ubo);
        device->UpdateBufferBinding(set, 6, ubo, 0, bd.size);
        const BufferHandle exposure = UploadExposure(*device, 1.0f);
        buffers.push_back(exposure);
        device->UpdateStorageBufferBinding(set, kExposureBinding, exposure, 0, sizeof(ExposureHistory));
        auto readback = device->CreateReadbackBuffer(outputSize * outputSize * 8);
        buffers.push_back(readback);
        cl->SetPipeline(pipeline);
        cl->BindDescriptorSet(0, set, pipeline);
        cl->Dispatch(outputSize / 8, outputSize / 8, 1);
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(textures[debugRejection ? 1 : 0], ResourceState::UnorderedAccess, ResourceState::CopySource));
        cl->CopyTextureSubresourceToBuffer(textures[debugRejection ? 1 : 0], 0, 0, readback, outputSize, outputSize, 0, 0, 0, 0);
        cl->End();
        device->ExecuteCommandLists({cl.get()});
        device->FinalizeFrame();
        device->WaitForIdle();
        float result = NAN;
        if (const auto* data = static_cast<const uint16_t*>(device->MapBuffer(readback)))
        {
            auto decode = [](uint16_t h)
            {
                const int exponent = (h >> 10) & 31;
                const float mantissa = float((h & 1023) + (exponent ? 1024 : 0));
                return exponent == 31 ? std::numeric_limits<float>::quiet_NaN() :
                    (h & 0x8000 ? -1.f : 1.f) * std::ldexp(mantissa, exponent ? exponent - 25 : -24);
            };
            result = decode(data[(outputSize / 2 * outputSize + outputSize / 2) * 4]);
            if (feedback)
            {
                feedback->resize(outputSize * outputSize);
                for (size_t i = 0; i < feedback->size(); ++i)
                    for (size_t c = 0; c < 4; ++c)
                        (*feedback)[i][c] = decode(data[i * 4 + c]);
            }
            device->UnmapBuffer(readback);
        }
        EXPECT_TRUE(std::isfinite(result));
        for (auto t : textures) device->DestroyTexture(t);
        for (auto b : buffers) device->DestroyBuffer(b);
        device->DestroySampler(sampler);
        return result;
    }
};
TEST_P(TaaResolveHistoryTests, RetainsBrightDetailWhenCurrentPhaseMissesIt)
{
    EXPECT_GT(Resolve(0, 1, .5f, false, true), .8f);
}
TEST_P(TaaResolveHistoryTests, RetainsDarkDetailWhenCurrentPhaseMissesIt)
{
    EXPECT_LT(Resolve(1, 0, .5f, false, true), .2f);
}
// Shadow receivers remain stationary when a caster moves elsewhere. Their
// depth and motion vectors are unchanged, but stale lighting must be clipped.
TEST_P(TaaResolveHistoryTests, ClipsOldBrightOutlineOnStationaryMovingShadowReceiver)
{
    EXPECT_NEAR(Resolve(0, 1, .5f, false, true, false, .5f, nullptr, 0, true), 0.f, .001f);
}
TEST_P(TaaResolveHistoryTests, ClipsOldDarkOutlineOnStationaryMovingShadowReceiver)
{
    EXPECT_NEAR(Resolve(1, 0, .5f, false, true, false, .5f, nullptr, 0, true), 1.f, .001f);
}
TEST_P(TaaResolveHistoryTests, AccumulatesInRangeHistoryWhileOtherObjectsMove)
{
    EXPECT_GT(Resolve(.4f, .6f, .5f, false, false, false, .5f, nullptr, 0, true, true), .53f);
}
TEST_P(TaaResolveHistoryTests, RejectsDepthBetweenButAbsentFromCurrentSurfaces)
{
    EXPECT_GT(Resolve(.25f, 1, .5f, true, true, true), .9f);
}
TEST_P(TaaResolveHistoryTests, RetainsDepthThatActuallyOccursInTheFootprint)
{
    EXPECT_GT(Resolve(.25f, 1, .25f, true, true), .8f);
}
TEST_P(TaaResolveHistoryTests, RejectsSmallDepthChangesOnFlatSurfaces)
{
    EXPECT_GT(Resolve(.25f, 1, .505f, false, true, true), .9f);
}
TEST_P(TaaResolveHistoryTests, RejectsSurfaceHistoryWhenOnlySkyRemains)
{
    EXPECT_GT(Resolve(.25f, 1, .5f, false, true, true, 0), .9f);
}
TEST_P(TaaResolveHistoryTests, HdrSkyCoverageAccumulatesWithoutDarkHistoryLock)
{
    const float appearing = Resolve(1000, 0, 0, false, true, false, 0);
    EXPECT_GT(appearing, 10); // old dark samples must not dominate HDR input
    EXPECT_LT(appearing, 200); // retain missed dark coverage instead of clipping it away
    const float missed = Resolve(0, 1000, 0, false, true, false, 0);
    EXPECT_GT(missed, 800);
    EXPECT_LT(missed, 1000);
}
TEST_P(TaaResolveHistoryTests, UniformHdrLightingChangesDoNotLockDarkHistory)
{
    EXPECT_NEAR(Resolve(1000, 0, .5f), 1000, 1);
    EXPECT_NEAR(Resolve(0, 1000, .5f), 0, .002f);
}
TEST_P(TaaResolveHistoryTests, SlopedSilhouetteAccumulatesAcrossJitterPhases)
{
    std::vector<Pixel> history;
    std::vector<float> settled;
    for (int frame = 0; frame < 96; ++frame)
    {
        // Feed the actual FP16 GPU history (color AND point depth) into the
        // next resolve. A single hand-authored history input misses this bug.
        const float result = Resolve(.25f, .25f, .5f, false, false, false, .5f, &history, frame);
        ASSERT_TRUE(std::isfinite(result));
        if (frame >= 64) settled.push_back(result);
    }
    const auto [low, high] = std::minmax_element(settled.begin(), settled.end());
    EXPECT_GT(*low, 2.f) << "retain the HDR rim even when a raster phase misses it";
    EXPECT_LT(*high - *low, 3.f) << "do not reset accumulated coverage on each depth phase";
    // Replacing the sloped foreground with a flat background must still
    // discard the bright accumulated rim immediately, not leave a ghost.
    // Use the depth of the old interior, so an unconstrained neighbor-history
    // fallback would accept it and ghost despite the rim facet being gone.
    EXPECT_NEAR(Resolve(.25f, .25f, .5f, false, false, false, .5f, &history, -1), .25f, .002f);
}
// Every sample of this subpixel strip can miss the foreground in one jitter
// phase. A finite-depth ground plane remains, with no current foreground anchor.
TEST_P(TaaResolveHistoryTests, ThinStripOverGroundAccumulatesWithoutFlashing)
{
    std::vector<Pixel> history;
    std::vector<float> settled;
    float expected = .25f;
    for (int frame = 0; frame < 96; ++frame)
    {
        const float result = Resolve(.25f, .25f, .25f, false, false, false, .25f,
                                     &history, frame, false, false, true, true);
        const float jitter = ((frame % 8) - 3.5f) / 8.f;
        const float rasterCenter = GetParam() ? 3.75f : 4.f;
        const float coverage = frame % 8 >= 6 ? 1.f - std::abs(rasterCenter + jitter - 4.f) : 0.f;
        const float current = .25f + (32.f - .25f) * coverage;
        expected = .95f * expected + .05f * current;
        if (frame >= 64)
        {
            settled.push_back(result);
            EXPECT_NEAR(result, expected, .08f) << "linear jitter-coverage integration, frame " << frame;
        }
    }
    const auto [low, high] = std::minmax_element(settled.begin(), settled.end());
    EXPECT_GT(*low, 2.f) << "integrate foreground coverage even on fully missed phases";
    EXPECT_LT(*high - *low, 3.f) << "a missed foreground must not reset its accumulated color";
    // The world's render-content epoch changes on removal. The same ground
    // sample must then clear the strip on the first frame, without a trail.
    EXPECT_NEAR(Resolve(.25f, .25f, .25f, false, false, false, .25f,
                        &history, -1, true), .25f, .002f);
}
TEST_P(TaaResolveHistoryTests, CertifiedStaticCoverageCanHaveDisjointColorNeighborhoods)
{
    // A fully missed phase sees only background. Accumulated mixed coverage
    // need not contain that pure background even in the reconstruction footprint.
    EXPECT_NEAR(Resolve(4, 1, .5f, false, false, false, .5f, nullptr, 0,
                        false, false, true, false, true), 1.15f, .01f);
    // The same color difference on a changed scene is stale lighting.
    EXPECT_NEAR(Resolve(4, 1, .5f, false, false, false, .5f, nullptr, 0,
                        true, false, false, false, true), 4.f, .002f);
}
TEST_P(TaaResolveHistoryTests, UntrackedUniformLightingChangesStillConvergeAtRest)
{
    EXPECT_NEAR(Resolve(1000, 0, .5f, false, false, false, .5f, nullptr, 0,
                        false, false, true), 1000, 1);
    EXPECT_NEAR(Resolve(0, 1000, .5f, false, false, false, .5f, nullptr, 0,
                        false, false, true), 0, .002f);
}
INSTANTIATE_TEST_SUITE_P(NativeAndUpscale, TaaResolveHistoryTests, testing::Values(false, true));

// The shipped resolve and tuning, no jitter, on a 16x16 raster (upscale: into 32x32). A one-pixel bright sprite
// with no motion crosses a gray ground at a pixel per frame, so the resolve reprojects the ground's history
// under it; each frame's history feeds the next.
class TaaResolveReactiveTests : public testing::TestWithParam<bool>
{
protected:
    static constexpr uint32_t kRaster = 16;
    static constexpr uint32_t kRow = 8;
    static constexpr uint32_t kFirstColumn = 3;
    static constexpr uint32_t kPartialColumn = 7;
    static constexpr uint32_t kCrossingFrames = 8;
    static constexpr uint32_t kJitteredFrames = 6;
    static constexpr float kGround = 0.18f;
    static constexpr float kSprite = 8.0f;
    static constexpr float kDepth = 0.5f;

    struct Frame
    {
        std::vector<Pixel> Color;    // raster, stored at the pre-exposure
        std::vector<Pixel> Reactive; // raster, the mask in .r
        std::vector<Pixel> History;  // display, rgb and raster depth in a; empty seeds the history
        std::vector<Pixel> Motion;   // raster; empty: no exact motion anywhere
        float PreExposure = 1.0f;
        // The raster jitter in raster pixels: the resolve reads the raster at each pixel plus the jitter.
        float JitterX = 0.0f;
        float JitterY = 0.0f;
        // The base history weight: 0.95 is the shipped tuning; 0 resolves from this frame's samples alone.
        float HistoryWeight = 0.95f;
        // Taa.uParams2.w: 1 for a scene with movers, -1 for a scene certified still.
        float SceneState = 1.0f;
    };
    struct Images
    {
        std::vector<Pixel> History;
        std::vector<Pixel> Output;
    };

    std::unique_ptr<IDevice> device;
    void SetUp() override
    {
        device = CreateVulkanDeviceFast();
        if (!device)
            GTEST_SKIP() << "No Vulkan device";
    }
    void TearDown() override
    {
        if (device)
            device->Shutdown();
    }

    uint32_t Display() const { return GetParam() ? 2u * kRaster : kRaster; }

    static std::vector<Pixel> Image(uint32_t size, float value) { return std::vector<Pixel>(size * size, {value, value, value, 1.f}); }

    // The mask a late transparent pass writes for an opaque gray sprite of `stored` colour that covers its
    // pixel: the luminance of its colour (reactive_mask.glsl, GE_ReactiveLight).
    static float SpriteMask(float stored) { return stored; }

    Frame SpriteFrame(uint32_t column, bool withMask) const
    {
        Frame frame;
        frame.Color = Image(kRaster, kGround);
        frame.Color[kRow * kRaster + column] = {kSprite, kSprite, kSprite, 1.f};
        frame.Reactive = std::vector<Pixel>(kRaster * kRaster, Pixel{});
        if (withMask)
            frame.Reactive[kRow * kRaster + column][0] = SpriteMask(kSprite);
        return frame;
    }

    Images Resolve(const Frame& frame)
    {
        const bool upscale = GetParam();
        const uint32_t display = Display();
        ShaderPackage pkg{};
        std::string error;
        const char* path = upscale ? "Shaders/taa_resolve_upscale.shaderpkg" : "Shaders/taa_resolve.shaderpkg";
        if (!LoadShaderPkg(path, device->PreferredShaderSource(), pkg, &error))
        {
            ADD_FAILURE() << path << ": " << error;
            return {};
        }
        DescriptorSetLayoutDesc layout{};
        for (uint32_t i = 0; i <= kReactiveBinding; ++i)
        {
            DescriptorBinding b{};
            b.binding = i;
            b.count = 1;
            b.shaderStages = kShaderStageCompute;
            b.type = i < 2 ? DescriptorType::StorageImage
                   : i == 6 ? DescriptorType::UniformBuffer
                   : i == kExposureBinding ? DescriptorType::StorageBuffer : DescriptorType::CombinedImageSampler;
            layout.bindings.push_back(b);
        }
        ComputePipelineDesc pd{};
        pd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(pkg.stageBytes.at("cs"));
        pd.DescriptorSetLayouts.push_back(device->InternDescriptorSetLayout(layout));
        const auto pipeline = device->GetOrCreateComputePipeline(device->InternComputePipeline(pd));
        EXPECT_TRUE(pipeline.IsValid());
        DescriptorSetDesc sd{};
        sd.layout = layout;
        sd.transient = true;
        const auto set = device->CreateDescriptorSet(sd);
        const auto sampler = device->CreateSampler(SamplerDesc::MaterialLinearClamp("TaaReactive"));
        std::vector<TextureHandle> textures;
        std::vector<BufferHandle> buffers;
        auto cl = device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        for (uint32_t binding = 0; binding < 2; ++binding)
        {
            TextureDesc td{};
            td.width = td.height = display;
            td.depth = td.mipLevels = td.arrayLayers = td.sampleCount = 1;
            td.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
            td.usage = static_cast<uint32_t>(TextureUsage::UnorderedAccess | TextureUsage::TransferSrc);
            textures.push_back(device->CreateTexture(td));
            TransitionForStorageAccess(cl.get(), textures.back(), ResourceState::Undefined, 0, 1);
            device->UpdateStorageImageBinding(set, binding, textures.back());
        }
        std::vector<Pixel> history = frame.History;
        if (history.empty())
            history = Image(display, 0.f);
        const std::vector<Pixel> depth(kRaster * kRaster, Pixel{kDepth, 0.f, 0.f, 0.f});
        const std::vector<Pixel> motion = frame.Motion.empty()
            ? std::vector<Pixel>(kRaster * kRaster, Pixel{100.f, 100.f, 0.f, 0.f}) : frame.Motion;
        const std::array<std::pair<uint32_t, const std::vector<Pixel>*>, 5> inputs = {{
            {2u, &frame.Color}, {3u, &depth}, {4u, &motion}, {5u, &history}, {kReactiveBinding, &frame.Reactive}}};
        for (const auto& [binding, pixels] : inputs)
        {
            const uint32_t size = binding == 5 ? display : kRaster;
            textures.push_back(UploadImage(*device, *cl, buffers, size, size, *pixels));
            device->UpdateCombinedImageSamplerBinding(set, binding, textures.back(), sampler);
        }
        // The shipped tuning: base weight, velocity falloff, clip gamma, depth reject, sharpen, motion gate.
        std::vector<float> params(32, 0.f);
        for (int i = 0; i < 16; i += 5)
            params[i] = params[i + 16] = 1.f;
        params.insert(params.end(), {float(kRaster), float(kRaster), 1.f / kRaster, 1.f / kRaster});
        if (upscale)
            params.insert(params.end(), {float(display), float(display), 1.f / display, 1.f / display});
        params.insert(params.end(), {frame.HistoryWeight, frame.History.empty() ? 0.f : 1.f, 0.f, .01f, 1.f, .08f, .35f,
                                     2.f, frame.JitterX / kRaster, frame.JitterY / kRaster, 0.f, frame.SceneState});
        BufferDesc ubd{};
        ubd.size = params.size() * sizeof(float);
        ubd.usage = static_cast<uint32_t>(BufferUsage::Uniform);
        ubd.memoryUsage = BufferMemoryUsage::Upload;
        const auto ubo = device->CreateBuffer(ubd);
        buffers.push_back(ubo);
        if (void* mapped = device->MapBuffer(ubo))
            std::memcpy(mapped, params.data(), ubd.size);
        device->UnmapBuffer(ubo);
        device->UpdateBufferBinding(set, 6, ubo, 0, ubd.size);
        // The view's exposure is the pre-exposure, held since the last frame.
        const BufferHandle exposure = UploadExposure(*device, frame.PreExposure);
        buffers.push_back(exposure);
        device->UpdateStorageBufferBinding(set, kExposureBinding, exposure, 0, sizeof(ExposureHistory));

        const size_t imageBytes = size_t(display) * display * 8u;
        const auto readback = device->CreateReadbackBuffer(2 * imageBytes);
        buffers.push_back(readback);
        cl->SetPipeline(pipeline);
        cl->BindDescriptorSet(0, set, pipeline);
        cl->Dispatch((display + 7) / 8, (display + 7) / 8, 1);
        for (uint32_t image = 0; image < 2; ++image)
        {
            cl->Barrier(ResourceBarrier::CreateTextureBarrier(textures[image], ResourceState::UnorderedAccess,
                                                              ResourceState::CopySource));
            cl->CopyTextureSubresourceToBuffer(textures[image], 0, 0, readback, display, display, 0, 0,
                                               image * imageBytes);
        }
        cl->End();
        device->ExecuteCommandLists({cl.get()});
        device->FinalizeFrame();
        device->WaitForIdle();
        Images images;
        if (const auto* data = static_cast<const uint16_t*>(device->MapBuffer(readback)))
        {
            for (std::vector<Pixel>* target : {&images.History, &images.Output})
            {
                const uint16_t* source = data + (target == &images.Output ? imageBytes / 2 : 0u);
                target->resize(size_t(display) * display);
                for (size_t i = 0; i < target->size(); ++i)
                    for (size_t c = 0; c < 4; ++c)
                        (*target)[i][c] = DecodeHalf(source[i * 4 + c]);
            }
            device->UnmapBuffer(readback);
        }
        for (const auto texture : textures)
            device->DestroyTexture(texture);
        for (const auto buffer : buffers)
            device->DestroyBuffer(buffer);
        device->DestroySampler(sampler);
        return images;
    }

    // The display pixels that resolve the raster pixel (column, row).
    std::vector<size_t> DisplayPixels(uint32_t column, uint32_t row) const
    {
        const uint32_t scale = Display() / kRaster;
        std::vector<size_t> pixels;
        for (uint32_t y = row * scale; y < (row + 1) * scale; ++y)
            for (uint32_t x = column * scale; x < (column + 1) * scale; ++x)
                pixels.push_back(size_t(y) * Display() + x);
        return pixels;
    }

    // The brightest resolved pixel of the sprite's raster pixel, as a fraction of the sprite above the ground.
    float SpriteFraction(const Images& images, uint32_t column) const
    {
        float brightest = 0.f;
        for (const size_t pixel : DisplayPixels(column, kRow))
            brightest = std::max(brightest, images.Output[pixel][0]);
        return (brightest - kGround) / (kSprite - kGround);
    }

    // The sprite's fraction on each frame of its crossing after the first, which seeds the history.
    std::vector<float> CrossingFractions(bool withMask)
    {
        Images images = Resolve(SpriteFrame(kFirstColumn, withMask));
        std::vector<float> fractions;
        for (uint32_t frame = 1; frame <= kCrossingFrames; ++frame)
        {
            Frame next = SpriteFrame(kFirstColumn + frame, withMask);
            next.History = images.History;
            images = Resolve(next);
            fractions.push_back(SpriteFraction(images, kFirstColumn + frame));
        }
        return fractions;
    }

    // A crossing at two pixels a frame, as a spark at the spark pose moves (two to four pixels a step), that
    // reads the raster at a different offset of up to a quarter pixel on each frame, as a TAA view does. The
    // history under the sprite is then the ground on every frame.
    std::vector<float> JitteredCrossingFractions(float historyWeight)
    {
        constexpr std::array<std::array<float, 2>, kJitteredFrames> kJitter = {
            {{.25f, -.125f}, {-.25f, .25f}, {.125f, .25f}, {-.125f, -.25f}, {.25f, .25f}, {-.25f, -.125f}}};
        Images images = Resolve(SpriteFrame(kFirstColumn, true));
        std::vector<float> fractions;
        for (uint32_t frame = 1; frame <= kJitteredFrames; ++frame)
        {
            Frame next = SpriteFrame(kFirstColumn + 2 * frame, true);
            next.History = images.History;
            next.HistoryWeight = historyWeight;
            next.JitterX = kJitter[frame - 1][0];
            next.JitterY = kJitter[frame - 1][1];
            images = Resolve(next);
            fractions.push_back(SpriteFraction(images, kFirstColumn + 2 * frame));
        }
        return fractions;
    }

    // A still sprite of `opacity` and stored colour `stored` over the ground, five raster pixels square around
    // (kPartialColumn, kRow). The scene is certified still and the history under the sprite is the ground, so the
    // resolve keeps that history unclipped. One history pixel beside the sprite's centre is twice the ground.
    Frame PartialSpriteFrame(float opacity, float stored) const
    {
        Frame frame;
        frame.Color = Image(kRaster, kGround);
        frame.Reactive = std::vector<Pixel>(kRaster * kRaster, Pixel{});
        const float color = opacity * stored + (1.f - opacity) * kGround;
        for (uint32_t y = kRow - 2; y <= kRow + 2; ++y)
            for (uint32_t x = kPartialColumn - 2; x <= kPartialColumn + 2; ++x)
            {
                frame.Color[y * kRaster + x] = {color, color, color, 1.f};
                frame.Reactive[y * kRaster + x][0] = SpriteMask(opacity * stored);
            }
        frame.History = Image(Display(), kGround);
        for (Pixel& pixel : frame.History)
            pixel[3] = kDepth;
        const size_t centre = DisplayPixels(kPartialColumn, kRow).front();
        frame.History[centre + 1] = {2.f * kGround, 2.f * kGround, 2.f * kGround, kDepth};
        frame.SceneState = -1.f;
        return frame;
    }

    // The resolved colour of the sprite's centre pixel.
    float PartialSpriteOutput(float opacity, float stored)
    {
        const Images images = Resolve(PartialSpriteFrame(opacity, stored));
        if (images.Output.empty())
            return NAN;
        return images.Output[DisplayPixels(kPartialColumn, kRow).front()][0];
    }
};

std::string JoinedFractions(const std::vector<float>& fractions)
{
    std::string joined;
    for (const float fraction : fractions)
        joined += (joined.empty() ? "" : ",") + std::to_string(fraction);
    return joined;
}

// Without the mask the resolve keeps 95 percent of the ground's history where the sprite is, so a sprite that
// moves a pixel a frame shows a small part of its light. With the mask its pixel takes this frame's colour.
TEST_P(TaaResolveReactiveTests, AMovingBrightSpriteKeepsItsLightWhereTheMaskCoversIt)
{
    const std::vector<float> unmasked = CrossingFractions(false);
    const std::vector<float> masked = CrossingFractions(true);
    RecordProperty("unmaskedFractions", JoinedFractions(unmasked));
    RecordProperty("maskedFractions", JoinedFractions(masked));
    ASSERT_EQ(unmasked.size(), kCrossingFrames);
    ASSERT_EQ(masked.size(), kCrossingFrames);
    for (uint32_t frame = 0; frame < kCrossingFrames; ++frame)
    {
        EXPECT_LT(unmasked[frame], .25f) << "frame " << frame + 1 << ": the ground's history hides the sprite";
        EXPECT_GT(masked[frame], .6f) << "frame " << frame + 1 << ": the mask lets the sprite through";
    }
}

// Under jitter the mask and the colour that divides it are read at the same offset with the same bilinear
// footprint, so the moving sprite keeps its light as if the resolve took no history at all: at least 0.9 of
// the fraction that a history weight of 0 gives, on every frame, in both forms.
TEST_P(TaaResolveReactiveTests, AJitteredMovingSpriteKeepsItsLightWhereTheMaskCoversIt)
{
    const std::vector<float> fresh = JitteredCrossingFractions(0.f);
    const std::vector<float> masked = JitteredCrossingFractions(.95f);
    RecordProperty("freshFractions", JoinedFractions(fresh));
    RecordProperty("maskedFractions", JoinedFractions(masked));
    ASSERT_EQ(fresh.size(), kJitteredFrames);
    ASSERT_EQ(masked.size(), kJitteredFrames);
    for (uint32_t frame = 0; frame < kJitteredFrames; ++frame)
    {
        ASSERT_GT(fresh[frame], .3f) << "positive control, frame " << frame + 1 << ": the sprite reaches the pixel";
        EXPECT_GE(masked[frame], .9f * fresh[frame]) << "frame " << frame + 1;
    }
}

// The share is the light the sprite adds over the history it covers, over the pixel's light. The output is
// then this frame's colour C less 0.95 (1 - share) of its step from the history H: C - 0.95 (1 - s) (C - H).
// At 36 percent opacity over 0.18: stored 50 gives s = 0.990, stored 0.5 s = 0.390, stored 0.05 (darker) s = 0.
TEST_P(TaaResolveReactiveTests, ASpriteTakesTheShareOfTheLightItAddsOverItsHistory)
{
    constexpr float kOpacity = .36f;
    const std::array<std::pair<const char*, float>, 3> sprites = {{{"bright", 50.f}, {"dim", .5f}, {"dark", .05f}}};
    for (const auto& [name, stored] : sprites)
    {
        const float mask = kOpacity * stored;
        const float color = mask + (1.f - kOpacity) * kGround;
        const float share = std::clamp(std::min(mask, color - kGround) / color, 0.f, 1.f);
        const float expected = color - .95f * (1.f - share) * (color - kGround);
        const float output = PartialSpriteOutput(kOpacity, stored);
        RecordProperty(std::string(name) + "Output", std::to_string(output));
        EXPECT_NEAR(output, expected, .002f * expected) << name << ": stored " << stored << ", share " << share;
    }
}

// A pixel that no late transparent touched keeps its history weight bit for bit: a mask over the sprite changes
// the pixels that sample it and no other bit. The hash of the frame with a mask of 0 is recorded, so that two
// builds of the resolve can be compared on one device.
TEST_P(TaaResolveReactiveTests, AMaskOfZeroChangesNoBit)
{
    const Images seeded = Resolve(SpriteFrame(kFirstColumn, false));
    Frame unmasked = SpriteFrame(kFirstColumn + 1, false);
    unmasked.History = seeded.History;
    Frame masked = SpriteFrame(kFirstColumn + 1, true);
    masked.History = seeded.History;
    const Images without = Resolve(unmasked);
    const Images with = Resolve(masked);
    ASSERT_EQ(without.Output.size(), size_t(Display()) * Display());
    ASSERT_EQ(with.Output.size(), without.Output.size());

    uint64_t hash = 1469598103934665603ull;
    for (const std::vector<Pixel>* image : {&without.History, &without.Output})
        for (const Pixel& pixel : *image)
            for (const float channel : pixel)
            {
                hash ^= std::bit_cast<uint32_t>(channel);
                hash *= 1099511628211ull;
            }
    RecordProperty("zeroMaskImageHash", std::to_string(hash));

    // The display pixels whose bilinear tap of the mask reaches the sprite's raster pixel.
    const uint32_t scale = Display() / kRaster;
    const uint32_t column = kFirstColumn + 1;
    const auto reaches = [&](uint32_t x, uint32_t y)
    {
        const uint32_t reach = scale > 1 ? 1u : 0u;
        return x + reach >= column * scale && x <= (column + 1) * scale - 1 + reach && y + reach >= kRow * scale &&
               y <= (kRow + 1) * scale - 1 + reach;
    };
    uint32_t changedOutside = 0;
    for (uint32_t y = 0; y < Display(); ++y)
        for (uint32_t x = 0; x < Display(); ++x)
        {
            const size_t i = size_t(y) * Display() + x;
            if (!reaches(x, y) && (std::memcmp(with.Output[i].data(), without.Output[i].data(), sizeof(Pixel)) != 0 ||
                                   std::memcmp(with.History[i].data(), without.History[i].data(), sizeof(Pixel)) != 0))
                ++changedOutside;
        }
    EXPECT_EQ(changedOutside, 0u) << "a pixel the mask does not reach changed";
    EXPECT_GT(SpriteFraction(with, column), SpriteFraction(without, column)) << "the mask acts where it covers";
}

INSTANTIATE_TEST_SUITE_P(NativeAndUpscale, TaaResolveReactiveTests, testing::Values(false, true));
}
