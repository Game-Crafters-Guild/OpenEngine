// The sheet's source of the water inputs (Water/water_sheet_source.glsl) shades a level sheet through the shared water
// shading. water_sheet_probe.frag draws a sheet with a fixed look and no scene grab or environment; its push constants
// set the sun's shadow. It writes the water body, the foam, the wave normal, the still depth and the roughness per pixel.

#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/ViewParamsLayout.h"
#include "Rendering/Materials/MaterialBuilder.h"
#include "Rendering/Materials/Shader/ShaderReflection.h"
#include "StagedTestPaths.h"
#include "TestDeviceHelper.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine::Rendering;

namespace
{
using Texels = std::vector<float>; // RGBA, row by row

// The probe's screen, in pixels.
constexpr uint32_t kSize = 16;
constexpr size_t kPixels = static_cast<size_t>(kSize) * kSize;
// The screen the shading measures its pixel footprint against: a 1080-line view.
constexpr float kFootprintScreenWidth = 1920.0f;
constexpr float kFootprintScreenHeight = 1080.0f;
// The probe's shore foam forms under this still depth where the gusts are average (the Lake material's default), and
// the gusts widen the band by up to this factor.
constexpr float kShoreFoamDepth = 0.3f;
constexpr float kShoreBandWidest = 1.5f;
// The ripple strength and size of the Lake material's defaults.
constexpr float kRippleStrength = 0.5f;
constexpr float kRippleSize = 2.0f;
// The probe's roughness without ripples.
constexpr float kRoughness = 0.12f;
// The mean square slope of all ripples at strength 1: 0.00087 x (1 + 1.8 + 1.8^2 + 1.8^3 + 1.8^4).
constexpr float kRippleSlopeVariance = 0.00087f * (1.0f + 1.8f + 3.24f + 5.832f + 10.4976f);
// The largest mean square slope that faded ripples add to the roughness.
constexpr float kFadedSlopeVarianceCap = 0.02f;
// The bed depth of a sheet without depth data (kWaterSheetNoDepth).
constexpr float kNoDepth = 1.0e6f;
// Meters per pixel where every ripple of the default size is resolved, and where every one has faded.
constexpr float kNearSpacing = 0.002f;
constexpr float kFarSpacing = 50.0f;

// The push constants of water_sheet_probe.frag.
struct ProbeConstants
{
    float Depth[4]{0.0f, 0.0f, 1.0f, 3.0f};                      // left depth, right depth, Depth From Mesh, time (s)
    float Place[4]{10.0f, -4.0f, kRippleSize, kRippleStrength};  // XZ of pixel (0, 0), ripple size, ripple strength
    float Eye[4]{0.0f, 4.0f, -4.0f, static_cast<float>(kSize)}; // surface to eye (m), the screen's width in pixels
    float Spacing[4]{0.05f, 0.05f, 0.0f, 0.0f};                  // m per pixel along X and Z, gust amount
    int32_t Sector[4]{0, 0, 0, 0};                               // the render origin's sector
    float Points[4]{0.0f, 0.0f, 0.0f, 0.0f}; // m between quad columns along X and Z, m between quad rows along Z, s
    float Wind[4]{8.0f, 0.0f, 0.0f, 0.0f};   // the steady wind along X and Z (m/s): full ripples from 6 m/s
    float Shade[4]{0.0f, 0.0f, 0.0f, 0.0f};  // sunlight held back by the scene, the clouds and the water's field (0..1); w the field's kind
};
static_assert(sizeof(ProbeConstants) == 128);

struct ProbeResult
{
    Texels Shade;   // rgb water body, a foam coverage
    Texels Normal;  // xyz wave normal, w still depth
    Texels Surface; // x roughness, y shore foam depth
};

float Luminance(const Texels& texels, size_t pixel)
{
    return 0.2126f * texels[pixel * 4] + 0.7152f * texels[pixel * 4 + 1] + 0.0722f * texels[pixel * 4 + 2];
}

class WaterSheetShaderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        m_Sampler = m_Device->CreateSampler(SamplerDesc::PointClamp("WaterSheetShaderTest"));
        ASSERT_TRUE(m_Sampler.IsValid());
        ASSERT_TRUE(CreatePipeline());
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
        if (m_Pipeline.IsValid())
            m_Device->DestroyPipeline(m_Pipeline);
        if (m_Sampler.IsValid())
            m_Device->DestroySampler(m_Sampler);
        m_Device->Shutdown();
    }

    bool CreatePipeline()
    {
        const auto vertex = Utils::ReadFile((GameEngine::TestPaths::StagedRoot() / "Shaders" /
                                             "fullscreen_noinput.vert.spv").string());
        const auto fragment = Utils::ReadFile((GameEngine::TestPaths::StagedRoot() / "Shaders" /
                                               "water_sheet_probe.frag.spv").string());
        EXPECT_FALSE(vertex.empty());
        EXPECT_FALSE(fragment.empty());
        if (vertex.empty() || fragment.empty())
            return false;
        StageReflectionResult vertexReflection{}, fragmentReflection{};
        const ReflectionOptions options{};
        EXPECT_TRUE(ReflectSpirv(ShaderStageKind::Vertex, reinterpret_cast<const uint32_t*>(vertex.data()),
                                 vertex.size() / 4, options, vertexReflection, nullptr));
        EXPECT_TRUE(ReflectSpirv(ShaderStageKind::Fragment, reinterpret_cast<const uint32_t*>(fragment.data()),
                                 fragment.size() / 4, options, fragmentReflection, nullptr));
        m_Meta = MergeStages({vertexReflection, fragmentReflection});
        EXPECT_EQ(m_Meta.Sets.size(), 1u);
        EXPECT_EQ(m_Meta.PushConstants.size(), 1u);
        if (m_Meta.Sets.size() != 1u || m_Meta.PushConstants.size() != 1u)
            return false;
        m_Desc.type = PipelineType::Graphics;
        m_Desc.vertexShader = vertex;
        m_Desc.pixelShader = fragment;
        MaterialBuilder::FormatsHint formats{};
        formats.ColorFormats = {static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT),
                                static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT),
                                static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT)};
        std::string why;
        EXPECT_TRUE(MaterialBuilder::BuildPipelineDescFromMeta(m_Meta, m_Desc, formats, MaterialBuilder::MergeMode::Auto,
                                                               MaterialBuilder::PushConstantPolicy{}, &why))
            << why;
        m_Desc.rasterizationState.cullMode = CullModeFlagBits::None;
        m_Pipeline = m_Device->CreatePipeline(m_Desc);
        EXPECT_TRUE(m_Pipeline.IsValid());
        return m_Pipeline.IsValid();
    }

    TextureHandle CreateTarget(uint32_t width, uint32_t height)
    {
        TextureDesc desc{};
        desc.width = width;
        desc.height = height;
        desc.depth = 1;
        desc.mipLevels = desc.arrayLayers = desc.sampleCount = 1;
        desc.format = static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT);
        desc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::RenderTarget |
                                           TextureUsage::TransferSrc);
        desc.debugName = "WaterSheetShaderTest.Target";
        const auto texture = m_Device->CreateTexture(desc);
        EXPECT_TRUE(texture.IsValid());
        m_Textures.push_back(texture);
        return texture;
    }

    // The view of a 1080-line screen: the shading's pixel footprint is that of a full-size view. The probe reads no
    // scene depth (no grab, no intersection foam), and its fragment coordinates stay on the small screen.
    BufferHandle CreateViewParams()
    {
        ViewParamsUBO view{};
        for (int i = 0; i < 4; ++i)
        {
            view.ge_invProj[i * 5] = 1.0f;
            view.ge_viewRel[i * 5] = 1.0f;
        }
        view.ge_screenSize[0] = kFootprintScreenWidth;
        view.ge_screenSize[1] = kFootprintScreenHeight;
        view.ge_screenSize[2] = 1.0f / kFootprintScreenWidth;
        view.ge_screenSize[3] = 1.0f / kFootprintScreenHeight;
        BufferDesc desc{};
        desc.size = sizeof(view);
        desc.usage = static_cast<uint32_t>(BufferUsage::Uniform);
        desc.memoryUsage = BufferMemoryUsage::Upload;
        const auto buffer = m_Device->CreateBuffer(desc);
        EXPECT_TRUE(buffer.IsValid());
        m_Buffers.push_back(buffer);
        m_Device->UpdateBuffer(buffer, 0, sizeof(view), &view);
        return buffer;
    }

    // Draws the probe over a screen of `width` by `height` pixels; the textures hold the pixels row by row.
    ProbeResult Draw(const ProbeConstants& constants, uint32_t width = kSize, uint32_t height = kSize)
    {
        const std::array<TextureHandle, 3> targets{CreateTarget(width, height), CreateTarget(width, height),
                                                   CreateTarget(width, height)};
        const auto sceneDepth = CreateTarget(1, 1);
        const auto view = CreateViewParams();
        DescriptorSetDesc setDesc{};
        setDesc.layout = m_Desc.descriptorSetLayouts[0];
        setDesc.transient = false;
        const auto set = m_Device->CreateDescriptorSet(setDesc);
        EXPECT_TRUE(set.IsValid());
        for (const auto& binding : m_Meta.Sets[0].Bindings)
        {
            if (binding.Name == "ge_sceneDepth")
                m_Device->UpdateCombinedImageSamplerBinding(set, binding.Binding, sceneDepth, m_Sampler);
            else if (binding.Name.find("ViewParams") != std::string::npos)
                m_Device->UpdateBufferBinding(set, binding.Binding, view, 0, sizeof(ViewParamsUBO));
            else
                ADD_FAILURE() << "unexpected binding " << binding.Name;
        }

        const size_t pixels = static_cast<size_t>(width) * height;
        const size_t bytes = pixels * 4 * sizeof(float);
        std::array<BufferHandle, 3> readbacks{};
        for (auto& readback : readbacks)
        {
            readback = m_Device->CreateReadbackBuffer(bytes, "WaterSheetShaderTest.Readback");
            m_Buffers.push_back(readback);
        }
        auto command = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        command->Begin();
        command->Barrier(ResourceBarrier::CreateTextureBarrier(sceneDepth, ResourceState::Undefined,
                                                               ResourceState::ShaderResource));
        RenderPassDesc pass{};
        for (size_t i = 0; i < targets.size(); ++i)
        {
            command->Barrier(ResourceBarrier::CreateTextureBarrier(targets[i], ResourceState::Undefined,
                                                                   ResourceState::RenderTarget));
            pass.colorTargets[i] = targets[i];
            pass.clearColor[i] = true;
            pass.colorStoreOp[i] = RenderPassDesc::StoreOp::Store;
        }
        pass.colorTargetCount = static_cast<uint32_t>(targets.size());
        command->BeginRenderPass(pass);
        command->SetViewport(0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height));
        command->SetScissor(0, 0, static_cast<int>(width), static_cast<int>(height));
        command->SetPipeline(m_Pipeline);
        command->BindDescriptorSet(0, set, m_Pipeline);
        std::vector<uint8_t> push(m_Meta.PushConstants[0].Size, 0);
        std::memcpy(push.data(), &constants, std::min(push.size(), sizeof(constants)));
        command->SetPushConstantsById(0, push.data(), push.size(), 0);
        command->Draw(3, 1);
        command->EndRenderPass();
        for (size_t i = 0; i < targets.size(); ++i)
        {
            command->Barrier(ResourceBarrier::CreateTextureBarrier(targets[i], ResourceState::RenderTarget,
                                                                   ResourceState::CopySource));
            command->CopyTextureToBuffer(targets[i], readbacks[i], width, height, 0, 0, 0, 0);
        }
        command->End();
        m_Device->ExecuteCommandLists({command.get()});
        m_Device->WaitForIdle();
        m_Device->DestroyDescriptorSet(set);

        ProbeResult result{Texels(pixels * 4, -17.0f), Texels(pixels * 4, -17.0f), Texels(pixels * 4, -17.0f)};
        const std::array<Texels*, 3> outputs{&result.Shade, &result.Normal, &result.Surface};
        for (size_t i = 0; i < readbacks.size(); ++i)
        {
            const void* mapped = m_Device->MapBuffer(readbacks[i]);
            EXPECT_NE(mapped, nullptr);
            if (mapped)
                std::memcpy(outputs[i]->data(), mapped, bytes);
            m_Device->UnmapBuffer(readbacks[i]);
        }
        return result;
    }

    // The tilt of the wave normal (x and z) of each quad of a draw whose quads each shade one point (Points not zero):
    // quad by quad, row by row, two values per quad.
    std::vector<float> QuadTilts(const ProbeConstants& constants, uint32_t quadColumns, uint32_t quadRows)
    {
        const uint32_t width = quadColumns * 2;
        const ProbeResult result = Draw(constants, width, quadRows * 2);
        std::vector<float> tilts;
        tilts.reserve(static_cast<size_t>(quadColumns) * quadRows * 2);
        for (uint32_t row = 0; row < quadRows; ++row)
        {
            for (uint32_t column = 0; column < quadColumns; ++column)
            {
                const size_t pixel = static_cast<size_t>(row) * 2 * width + static_cast<size_t>(column) * 2;
                tilts.push_back(result.Normal[pixel * 4]);
                tilts.push_back(result.Normal[pixel * 4 + 2]);
            }
        }
        return tilts;
    }

    std::unique_ptr<IDevice> m_Device;
    SamplerHandle m_Sampler{};
    ShaderMeta m_Meta{};
    PipelineDesc m_Desc{};
    PipelineHandle m_Pipeline{};
    std::vector<TextureHandle> m_Textures;
    std::vector<BufferHandle> m_Buffers;
};

// A sheet with one still depth everywhere.
ProbeConstants AtDepth(float depth)
{
    ProbeConstants constants;
    constants.Depth[0] = depth;
    constants.Depth[1] = depth;
    return constants;
}

// A deep sheet whose pixels are `spacingX` by `spacingZ` meters.
ProbeConstants AtSpacing(float spacingX, float spacingZ)
{
    ProbeConstants constants = AtDepth(20.0f);
    constants.Spacing[0] = spacingX;
    constants.Spacing[1] = spacingZ;
    return constants;
}

float MeanLuminance(const ProbeResult& result)
{
    float sum = 0.0f;
    for (size_t pixel = 0; pixel < kPixels; ++pixel)
        sum += Luminance(result.Shade, pixel);
    return sum / static_cast<float>(kPixels);
}

void ExpectFinite(const ProbeResult& result)
{
    for (const auto* texels : {&result.Shade, &result.Normal, &result.Surface})
        for (size_t i = 0; i < texels->size(); ++i)
            ASSERT_TRUE(std::isfinite((*texels)[i])) << "component " << i;
}

// The roughness of every pixel, from the smallest to the largest.
std::array<float, 2> RoughnessRange(const ProbeResult& result)
{
    std::array<float, 2> range{result.Surface[0], result.Surface[0]};
    for (size_t pixel = 0; pixel < kPixels; ++pixel)
    {
        range[0] = std::min(range[0], result.Surface[pixel * 4]);
        range[1] = std::max(range[1], result.Surface[pixel * 4]);
    }
    return range;
}

// The roughness that GE_SpecularAAFloor gives the probe's roughness with the added mean square slope `variance`.
float WidenedRoughness(float variance)
{
    return std::pow(std::pow(kRoughness, 4.0f) + variance, 0.25f);
}

// The mean square slope at strength 1 that the fade removes from the ripples of the default size on pixels of
// `spacing` m along X and Z: a CPU form of the sheet's 15 waves. Each wave keeps fade^2 of its share s^2 / 2.
float FadedSlopeVariance(float spacing)
{
    constexpr float kTile = 32.0f * kRippleSize;
    constexpr float kFadeStart = 1.0f / 6.0f;
    constexpr float kFadeEnd = 1.0f / 3.0f;
    // The wave vectors in cycles over the tile, octave by octave (WaterSheetRippleSlope).
    constexpr std::array<std::array<float, 2>, 15> kWaves{{{32.0f, 0.0f},
                                                           {20.0f, 30.0f},
                                                           {18.0f, -30.0f},
                                                           {-60.0f, -27.0f},
                                                           {-6.0f, -77.0f},
                                                           {53.0f, -34.0f},
                                                           {89.0f, 144.0f},
                                                           {-91.0f, 157.0f},
                                                           {-146.0f, 35.0f},
                                                           {-70.0f, -300.0f},
                                                           {-296.0f, 271.0f},
                                                           {377.0f, 100.0f},
                                                           {179.0f, -793.0f},
                                                           {865.0f, -271.0f},
                                                           {-478.0f, -639.0f}}};
    float waveShare = 0.00087f / 3.0f;
    float variance = 0.0f;
    for (size_t wave = 0; wave < kWaves.size(); ++wave)
    {
        const float cyclesPerPixel = std::max(std::abs(kWaves[wave][0]), std::abs(kWaves[wave][1])) * spacing / kTile;
        const float t = std::clamp((cyclesPerPixel - kFadeStart) / (kFadeEnd - kFadeStart), 0.0f, 1.0f);
        const float fade = 1.0f - t * t * (3.0f - 2.0f * t);
        variance += (1.0f - fade * fade) * waveShare;
        if (wave % 3 == 2)
            waveShare *= 1.8f;
    }
    return variance;
}

// The quads of SpreadPoints: 128 x 64 points over about 47 m by 41 m.
constexpr uint32_t kSpreadColumns = 128;
constexpr uint32_t kSpreadRows = 64;

// A deep sheet whose quads each shade one point at `time`, with no footprint, so that every ripple shows.
ProbeConstants SpreadPoints(float time)
{
    ProbeConstants constants = AtDepth(20.0f);
    constants.Depth[3] = time;
    constants.Points[0] = 0.37f;
    constants.Points[1] = 0.11f;
    constants.Points[2] = 0.53f;
    return constants;
}

// The correlation of two sets of tilts: 1 for one pattern, near 0 for unrelated patterns.
float Correlation(std::span<const float> a, std::span<const float> b)
{
    double ab = 0.0;
    double aa = 0.0;
    double bb = 0.0;
    for (size_t i = 0; i < a.size(); ++i)
    {
        ab += static_cast<double>(a[i]) * b[i];
        aa += static_cast<double>(a[i]) * a[i];
        bb += static_cast<double>(b[i]) * b[i];
    }
    return static_cast<float>(ab / std::sqrt(aa * bb));
}

// The root mean square of a set of tilts.
float RootMeanSquare(std::span<const float> tilts)
{
    double sum = 0.0;
    for (const float tilt : tilts)
        sum += static_cast<double>(tilt) * tilt;
    return static_cast<float>(std::sqrt(sum / static_cast<double>(tilts.size())));
}
} // namespace

// The color follows the depth: 20 m of water shades the deep water color, 1 m (beyond the shore foam) the shallow
// tint, and the deep sheet is at most half as bright.
TEST_F(WaterSheetShaderTest, DeepWaterIsDarkerThanShallowWater)
{
    const ProbeResult shallow = Draw(AtDepth(1.0f));
    const ProbeResult deep = Draw(AtDepth(20.0f));
    ExpectFinite(shallow);
    ExpectFinite(deep);
    EXPECT_GT(MeanLuminance(deep), 0.0f);
    EXPECT_LT(MeanLuminance(deep), 0.5f * MeanLuminance(shallow));
}

// Shore foam forms only where the water is shallower than the shore foam depth, which the gusts widen by at most half:
// none on any pixel at or beyond that, and over most of the sheet at the waterline.
TEST_F(WaterSheetShaderTest, ShoreFoamFormsOnlyUnderTheShoreFoamDepth)
{
    for (const float depth : {kShoreFoamDepth * kShoreBandWidest, 1.0f, 5.0f})
    {
        ProbeConstants constants = AtDepth(depth);
        constants.Spacing[2] = 0.8f;
        const ProbeResult result = Draw(constants);
        for (size_t pixel = 0; pixel < kPixels; ++pixel)
            ASSERT_EQ(result.Shade[pixel * 4 + 3], 0.0f) << depth << " m, pixel " << pixel;
    }
    const ProbeResult waterline = Draw(AtDepth(0.02f));
    float coverage = 0.0f;
    for (size_t pixel = 0; pixel < kPixels; ++pixel)
        coverage += waterline.Shade[pixel * 4 + 3];
    EXPECT_GT(coverage / static_cast<float>(kPixels), 0.5f);
}

// The gust patches change the depth under which shore foam forms along the shore, between half and one and a half
// times the setting, so the band is not an outline of one width. Without gusts it is the setting everywhere.
TEST_F(WaterSheetShaderTest, GustsChangeTheWidthOfTheShoreFoam)
{
    ProbeConstants calm = AtDepth(0.1f);
    calm.Spacing[0] = calm.Spacing[1] = 4.0f;
    const ProbeResult even = Draw(calm);
    ProbeConstants gusty = calm;
    gusty.Spacing[2] = 0.8f;
    const ProbeResult varied = Draw(gusty);
    float narrowest = kShoreFoamDepth * 2.0f;
    float widest = 0.0f;
    for (size_t pixel = 0; pixel < kPixels; ++pixel)
    {
        EXPECT_FLOAT_EQ(even.Surface[pixel * 4 + 1], kShoreFoamDepth);
        narrowest = std::min(narrowest, varied.Surface[pixel * 4 + 1]);
        widest = std::max(widest, varied.Surface[pixel * 4 + 1]);
    }
    EXPECT_GE(narrowest, kShoreFoamDepth * 0.5f - 1.0e-6f);
    EXPECT_LE(widest, kShoreFoamDepth * kShoreBandWidest + 1.0e-6f);
    EXPECT_GT(widest - narrowest, 0.5f * kShoreFoamDepth);
}

// The ripples tilt the wave normal near the camera, by a different amount at each pixel, and fade out where one pixel
// covers them. A strength of 0 keeps the mesh normal.
TEST_F(WaterSheetShaderTest, RipplesTiltTheNormalWithNoWaves)
{
    const ProbeResult near = Draw(AtSpacing(kNearSpacing * 10.0f, kNearSpacing * 10.0f));
    float largest = 0.0f;
    float smallest = 1.0f;
    for (size_t pixel = 0; pixel < kPixels; ++pixel)
    {
        const float tilt = std::hypot(near.Normal[pixel * 4], near.Normal[pixel * 4 + 2]);
        largest = std::max(largest, tilt);
        smallest = std::min(smallest, tilt);
    }
    EXPECT_GT(largest, 0.05f);
    EXPECT_GT(largest - smallest, 0.03f);

    ProbeConstants flat = AtSpacing(kNearSpacing * 10.0f, kNearSpacing * 10.0f);
    flat.Place[3] = 0.0f;
    for (const ProbeConstants& constants : {AtSpacing(kFarSpacing, kFarSpacing), flat})
    {
        const ProbeResult result = Draw(constants);
        for (size_t pixel = 0; pixel < kPixels; ++pixel)
        {
            EXPECT_NEAR(result.Normal[pixel * 4], 0.0f, 1.0e-5f);
            EXPECT_NEAR(result.Normal[pixel * 4 + 1], 1.0f, 1.0e-5f);
            EXPECT_NEAR(result.Normal[pixel * 4 + 2], 0.0f, 1.0e-5f);
        }
    }
}

// The ripples that the footprint fades out widen the roughness by their mean square slope: none where every ripple is
// resolved, the share that the fade removes where a wave is partly faded, all of them where every ripple has faded,
// and no more than the cap at any strength.
TEST_F(WaterSheetShaderTest, FadedRipplesWidenTheRoughness)
{
    const auto near = RoughnessRange(Draw(AtSpacing(kNearSpacing, kNearSpacing)));
    EXPECT_NEAR(near[0], kRoughness, 1.0e-6f);
    EXPECT_NEAR(near[1], kRoughness, 1.0e-6f);

    // At 0.045 m per pixel octave 3 is in its fade band, octave 4 has faded and octaves 0 to 2 are resolved.
    constexpr float kBandSpacing = 0.045f;
    const float band = WidenedRoughness(FadedSlopeVariance(kBandSpacing) * kRippleStrength * kRippleStrength);
    const auto partial = RoughnessRange(Draw(AtSpacing(kBandSpacing, kBandSpacing)));
    EXPECT_NEAR(partial[0], band, 1.0e-4f);
    EXPECT_NEAR(partial[1], band, 1.0e-4f);

    const float faded = WidenedRoughness(kRippleSlopeVariance * kRippleStrength * kRippleStrength);
    const auto far = RoughnessRange(Draw(AtSpacing(kFarSpacing, kFarSpacing)));
    EXPECT_NEAR(far[0], faded, 1.0e-4f);
    EXPECT_NEAR(far[1], faded, 1.0e-4f);

    ProbeConstants strong = AtSpacing(kFarSpacing, kFarSpacing);
    strong.Place[3] = 2.0f;
    const auto capped = RoughnessRange(Draw(strong));
    EXPECT_NEAR(capped[0], WidenedRoughness(kFadedSlopeVarianceCap), 1.0e-4f);
    EXPECT_NEAR(capped[1], WidenedRoughness(kFadedSlopeVarianceCap), 1.0e-4f);
}

// At a grazing angle a pixel covers 7.5 times more along the view than across it. A ripple fades by its own change
// per pixel, so the ripples whose crests run away from the camera stay sharp: the roughness lies between that of
// pixels as small as the short side and that of pixels as large as the long side.
TEST_F(WaterSheetShaderTest, RipplesAcrossTheViewStaySharpAtAGrazingAngle)
{
    const auto shortSide = RoughnessRange(Draw(AtSpacing(0.004f, 0.004f)));
    const auto grazing = RoughnessRange(Draw(AtSpacing(0.004f, 0.03f)));
    const auto longSide = RoughnessRange(Draw(AtSpacing(0.03f, 0.03f)));
    EXPECT_GT(grazing[0], shortSide[1] + 0.01f);
    EXPECT_LT(grazing[1], longSide[0] - 0.01f);
}

// Two seconds later the ripples show another pattern: their waves do not return together after 2 s. One frame (1/60 s)
// later most of the pattern is still there, so the measure sees the motion.
TEST_F(WaterSheetShaderTest, RipplesTwoSecondsApartShowAnotherPattern)
{
    for (const float time : {3.0f, 7.3f, 11.9f})
    {
        const auto now = QuadTilts(SpreadPoints(time), kSpreadColumns, kSpreadRows);
        const auto nextFrame = QuadTilts(SpreadPoints(time + 1.0f / 60.0f), kSpreadColumns, kSpreadRows);
        const auto later = QuadTilts(SpreadPoints(time + 2.0f), kSpreadColumns, kSpreadRows);
        EXPECT_GT(Correlation(now, nextFrame), 0.8f) << time << " s";
        EXPECT_LT(Correlation(now, later), 0.5f) << time << " s";
    }
}

// The ripples have no period shorter than 10 s: at no lag up to 10 s do they come back at that lag, at twice it and at
// three times it (a correlation over 0.5 at each), as waves whose frequencies stand in small whole ratios do. Each of
// 64 points is followed for 32 s in steps of 5 ms; the correlation at a lag compares the first 2 s with the 2 s that
// start one lag later.
TEST_F(WaterSheetShaderTest, RipplesHaveNoPeriodShorterThanTenSeconds)
{
    constexpr uint32_t kPoints = 64;
    constexpr uint32_t kRowsPerDraw = 128;
    constexpr float kStep = 0.005f;
    constexpr size_t kWindow = 400;
    constexpr size_t kShortestLag = 80;
    constexpr size_t kLongestLag = 2000;
    constexpr size_t kStride = kPoints * 2;
    std::vector<float> series;
    series.reserve((kWindow + 3 * kLongestLag + kRowsPerDraw) * kStride);
    for (size_t first = 0; first <= kWindow + 3 * kLongestLag; first += kRowsPerDraw)
    {
        ProbeConstants constants = SpreadPoints(1.5f + static_cast<float>(first) * kStep);
        constants.Points[2] = 0.0f;
        constants.Points[3] = kStep;
        const auto tilts = QuadTilts(constants, kPoints, kRowsPerDraw);
        series.insert(series.end(), tilts.begin(), tilts.end());
    }
    const std::span<const float> start(series.data(), kWindow * kStride);
    std::vector<float> correlation(3 * kLongestLag + 1, 0.0f);
    for (size_t lag = kShortestLag; lag < correlation.size(); ++lag)
        correlation[lag] = Correlation(start, std::span<const float>(series.data() + lag * kStride, kWindow * kStride));

    float strongestReturn = -1.0f;
    size_t strongestLag = 0;
    for (size_t lag = kShortestLag; lag <= kLongestLag; ++lag)
    {
        const float returns = std::min({correlation[lag], correlation[2 * lag], correlation[3 * lag]});
        if (returns > strongestReturn)
        {
            strongestReturn = returns;
            strongestLag = lag;
        }
    }
    EXPECT_LT(strongestReturn, 0.5f) << "the ripples come back every " << static_cast<float>(strongestLag) * kStep
                                     << " s";
}

// A long run keeps the ripples exact. The scroll clock that the ripples read wraps every 1000 s, so 10 hours and
// 999.9 s into a run it reads 999.9 s. Each ripple makes whole turns in 1000 s, so the ripples there, and one frame
// later, equal those 1000 s earlier: the wrap makes no step and the clock loses no precision.
TEST_F(WaterSheetShaderTest, ALongRunKeepsTheRipplesExact)
{
    constexpr double kTenHours = 36000.0;
    for (const double offset : {999.9, 999.9 + 1.0 / 60.0})
    {
        const auto wrapped = QuadTilts(SpreadPoints(static_cast<float>(std::fmod(kTenHours + offset, 1000.0))), 32, 16);
        const auto earlier = QuadTilts(SpreadPoints(static_cast<float>(offset - 1000.0)), 32, 16);
        for (size_t i = 0; i < wrapped.size(); ++i)
            ASSERT_NEAR(wrapped[i], earlier[i], 2.0e-3f) << offset << " s, value " << i;
    }
}

// The ripples travel downwind. Along a 2.56 m line on X, the ripples 50 ms later match the earlier ones best a few
// millimeters downwind: toward +X in a wind toward +X, toward -X in a wind toward -X.
TEST_F(WaterSheetShaderTest, RipplesTravelDownwind)
{
    constexpr uint32_t kLine = 512;
    constexpr int kLargestShift = 24;
    for (const float wind : {7.0f, -7.0f})
    {
        ProbeConstants constants = AtSpacing(0.005f, 0.0f);
        constants.Wind[0] = wind;
        const ProbeResult before = Draw(constants, kLine, 2);
        constants.Depth[3] += 0.05f;
        const ProbeResult after = Draw(constants, kLine, 2);
        int bestShift = 0;
        float best = -1.0f;
        for (int shift = -kLargestShift; shift <= kLargestShift; ++shift)
        {
            std::vector<float> earlier;
            std::vector<float> later;
            for (int pixel = kLargestShift; pixel < static_cast<int>(kLine) - kLargestShift; ++pixel)
            {
                earlier.push_back(before.Normal[static_cast<size_t>(pixel) * 4]);
                earlier.push_back(before.Normal[static_cast<size_t>(pixel) * 4 + 2]);
                later.push_back(after.Normal[static_cast<size_t>(pixel + shift) * 4]);
                later.push_back(after.Normal[static_cast<size_t>(pixel + shift) * 4 + 2]);
            }
            const float correlation = Correlation(earlier, later);
            if (correlation > best)
            {
                best = correlation;
                bestShift = shift;
            }
        }
        EXPECT_GT(best, 0.5f) << "wind " << wind << " m/s";
        if (wind > 0.0f)
            EXPECT_GT(bestShift, 0) << "the ripples move upwind: best match " << bestShift << " pixels along X";
        else
            EXPECT_LT(bestShift, 0) << "the ripples move upwind: best match " << bestShift << " pixels along X";
    }
}

// The ripples grow with the wind. Still air leaves a mirror that does not move: the mesh normal and the material's
// roughness, at any time. A wind of 3 m/s gives sqrt(1 - (1 - 3 / 6)^2) = 0.87 of the slope that 6 m/s and more give,
// and Ripple Strength sets that full slope.
TEST_F(WaterSheetShaderTest, RipplesGrowWithTheWindFromAStillMirror)
{
    for (const float time : {3.0f, 4.0f})
    {
        ProbeConstants still = SpreadPoints(time);
        still.Wind[0] = 0.0f;
        for (const float tilt : QuadTilts(still, 32, 16))
            ASSERT_EQ(tilt, 0.0f) << time << " s";
    }
    ProbeConstants stillFar = AtSpacing(kFarSpacing, kFarSpacing);
    stillFar.Wind[0] = 0.0f;
    const auto roughness = RoughnessRange(Draw(stillFar));
    EXPECT_NEAR(roughness[0], kRoughness, 1.0e-6f);
    EXPECT_NEAR(roughness[1], kRoughness, 1.0e-6f);

    std::array<float, 3> slopes{};
    const std::array<float, 3> winds{3.0f, 6.0f, 12.0f};
    for (size_t i = 0; i < winds.size(); ++i)
    {
        ProbeConstants constants = SpreadPoints(5.0f);
        constants.Wind[0] = winds[i] * 0.6f;
        constants.Wind[1] = winds[i] * 0.8f;
        slopes[i] = RootMeanSquare(QuadTilts(constants, kSpreadColumns, kSpreadRows));
    }
    EXPECT_GT(slopes[1], 0.03f);
    EXPECT_NEAR(slopes[0] / slopes[1], std::sqrt(0.75f), 0.02f);
    EXPECT_NEAR(slopes[2] / slopes[1], 1.0f, 1.0e-4f);
}

// Far away, where every ripple has faded, gust patches 18 to 48 m across change the roughness, so the glint of a far
// lake breaks into calmer and rougher patches. Without gusts the roughness is even.
TEST_F(WaterSheetShaderTest, GustPatchesChangeTheRoughnessOfAFarLake)
{
    ProbeConstants calm = AtSpacing(3.0f, 3.0f);
    const auto even = RoughnessRange(Draw(calm));
    EXPECT_NEAR(even[1] - even[0], 0.0f, 1.0e-5f);
    ProbeConstants gusty = calm;
    gusty.Spacing[2] = 0.8f;
    const auto patches = RoughnessRange(Draw(gusty));
    EXPECT_GT(patches[1] - patches[0], 0.05f);
    EXPECT_LE(patches[1], WidenedRoughness(kFadedSlopeVarianceCap) + 1.0e-4f);
}

// The gust patches repeat only with their 256 m square, so a far lake shows no copy of one patch beside it. A third
// of the square along the diagonal, (85.3, -85.3) m, gives other patches.
TEST_F(WaterSheetShaderTest, GustPatchesRepeatOnlyWithTheirSquare)
{
    ProbeConstants here = AtSpacing(3.0f, 3.0f);
    here.Spacing[2] = 0.8f;
    ProbeConstants shifted = here;
    shifted.Place[0] += 256.0f / 3.0f;
    shifted.Place[1] -= 256.0f / 3.0f;
    const ProbeResult a = Draw(here);
    const ProbeResult b = Draw(shifted);
    float largest = 0.0f;
    for (size_t pixel = 0; pixel < kPixels; ++pixel)
        largest = std::max(largest, std::abs(b.Surface[pixel * 4] - a.Surface[pixel * 4]));
    EXPECT_GT(largest, 0.02f);
}

// A lake 100 km from the world's origin shades as one at the origin: the ripples and the gusts read the position
// relative to the render origin's sector, and add the sector's own place in each pattern. With the default ripple
// size every pattern repeats within a sector, so the far sheet equals the near one.
TEST_F(WaterSheetShaderTest, ALakeFarFromTheOriginShadesAsOneAtTheOrigin)
{
    ProbeConstants origin = AtSpacing(0.01f, 0.01f);
    origin.Spacing[2] = 0.8f;
    origin.Place[0] = 600.0f;
    origin.Place[1] = -400.0f;
    ProbeConstants far = origin;
    far.Sector[0] = 97;
    far.Sector[2] = 97;
    const ProbeResult near = Draw(origin);
    const ProbeResult distant = Draw(far);
    for (size_t pixel = 0; pixel < kPixels; ++pixel)
    {
        for (size_t lane = 0; lane < 3; ++lane)
            EXPECT_NEAR(distant.Normal[pixel * 4 + lane], near.Normal[pixel * 4 + lane], 1.0e-4f) << pixel;
        EXPECT_NEAR(distant.Surface[pixel * 4], near.Surface[pixel * 4], 1.0e-4f) << pixel;
    }
}

// One world point seen from two neighboring sectors shades the same: the ripples at a size whose pattern does not
// repeat within a sector, and the shore foam's cells.
TEST_F(WaterSheetShaderTest, APointShadesTheSameFromEverySector)
{
    ProbeConstants first = AtDepth(0.1f);
    first.Place[0] = 600.0f;
    first.Place[1] = -400.0f;
    first.Place[2] = 1.7f;
    first.Spacing[0] = first.Spacing[1] = 0.02f;
    first.Spacing[2] = 0.8f;
    first.Sector[0] = 97;
    first.Sector[2] = 97;
    ProbeConstants second = first;
    second.Place[0] -= 1024.0f;
    second.Place[1] -= 1024.0f;
    second.Sector[0] = 98;
    second.Sector[2] = 98;
    const ProbeResult a = Draw(first);
    const ProbeResult b = Draw(second);
    float foam = 0.0f;
    for (size_t pixel = 0; pixel < kPixels; ++pixel)
    {
        for (size_t lane = 0; lane < 3; ++lane)
            EXPECT_NEAR(b.Normal[pixel * 4 + lane], a.Normal[pixel * 4 + lane], 2.0e-3f) << pixel;
        EXPECT_NEAR(b.Shade[pixel * 4 + 3], a.Shade[pixel * 4 + 3], 0.02f) << pixel;
        foam += a.Shade[pixel * 4 + 3];
    }
    EXPECT_GT(foam, 0.0f);
}

// A mesh without depth data (Depth From Mesh off) is deep water: the deep color, finite, not black, with no foam.
// With Depth From Mesh on, a fill's rim below the waterline (uv0.y < 0) reads as the waterline.
TEST_F(WaterSheetShaderTest, AMeshWithoutDepthDataIsDeepWater)
{
    ProbeConstants noDepth = AtDepth(0.05f);
    noDepth.Depth[2] = 0.0f;
    const ProbeResult result = Draw(noDepth);
    ExpectFinite(result);
    const ProbeResult deep = Draw(AtDepth(20.0f));
    for (size_t pixel = 0; pixel < kPixels; ++pixel)
    {
        EXPECT_EQ(result.Normal[pixel * 4 + 3], kNoDepth);
        EXPECT_EQ(result.Shade[pixel * 4 + 3], 0.0f);
    }
    EXPECT_GT(MeanLuminance(result), 0.0f);
    EXPECT_NEAR(MeanLuminance(result), MeanLuminance(deep), 1.0e-4f * MeanLuminance(deep));

    const ProbeResult rim = Draw(AtDepth(-0.1f));
    for (size_t pixel = 0; pixel < kPixels; ++pixel)
        EXPECT_EQ(rim.Normal[pixel * 4 + 3], 0.0f);
}

// A sheet 4 m deep whose sunlight the scene, the clouds and the water's own shadow field hold back by these shares;
// `fieldKind` is the probe's: 0 = no field, 1 = the point in a tile of the field, 2 = outside every tile.
ProbeConstants Shaded(float scene, float clouds, float field, float fieldKind)
{
    ProbeConstants constants = AtDepth(4.0f);
    constants.Shade[0] = scene;
    constants.Shade[1] = clouds;
    constants.Shade[2] = field;
    constants.Shade[3] = fieldKind;
    return constants;
}

// The largest difference between the colors of two shades.
float LargestColorDifference(const ProbeResult& a, const ProbeResult& b)
{
    float largest = 0.0f;
    for (size_t pixel = 0; pixel < kPixels; ++pixel)
        for (size_t channel = 0; channel < 3; ++channel)
            largest = std::max(largest, std::abs(a.Shade[pixel * 4 + channel] - b.Shade[pixel * 4 + channel]));
    return largest;
}

// The clouds shade a water once. Where the scene and the clouds each let half of the sun through, the water is shaded
// as under one shadow that lets 0.25 through, and not as under 0.125: with no shadow field, in a tile of its field,
// and outside every tile, where the field falls back to the scene's shadow.
TEST_F(WaterSheetShaderTest, TheCloudsShadeTheWaterOnce)
{
    for (const float fieldKind : {0.0f, 1.0f, 2.0f})
    {
        SCOPED_TRACE("field kind " + std::to_string(static_cast<int>(fieldKind)));
        const ProbeResult both = Draw(Shaded(0.5f, 0.5f, 0.5f, fieldKind));
        const ProbeResult once = Draw(Shaded(0.75f, 0.0f, 0.75f, fieldKind));
        const ProbeResult twice = Draw(Shaded(0.875f, 0.0f, 0.875f, fieldKind));
        ExpectFinite(both);
        const float step = LargestColorDifference(once, twice);
        EXPECT_GT(step, 0.01f * MeanLuminance(once)) << "the probe's shade does not show a shadow of 0.125 beside 0.25";
        EXPECT_LE(LargestColorDifference(both, once), 0.001f * step)
            << "0.5 of the scene and 0.5 of the clouds do not shade as 0.25; a shadow of 0.125 differs by " << step;
    }
}
