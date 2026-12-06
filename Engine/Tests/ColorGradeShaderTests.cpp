// The white balance and the vignette in the shipped shaders, read back as floats:
// - hdr_color_fx.frag applies the white balance matrix that FillColorGradeParamsUBO builds;
// - post_fx_ldr_stack.frag darkens by natural vignetting, light falling as cos^n of the field angle.
//
// Skips ONLY without a Vulkan device. A missing shader FAILS: the same target builds it.
#include <gtest/gtest.h>

#include "Engine/Rendering/ColorGradeParamsUBO.h"
#include "Engine/Rendering/ExposureReadbackFeature.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Mathematics/Vector3.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/NamedPushConstantWriter.h"
#include "Rendering/Materials/MaterialBuilder.h"
#include "Rendering/Materials/Shader/ShaderReflection.h"
#include "Rendering/Utils/CubeLut/CubeLutGpuUpload.h"
#include "Types/Color.h"
#include "TestDeviceHelper.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

using namespace GameEngine::Rendering;
using GameEngine::Engine::Renderer::ColorGradeParamsUBO;
using GameEngine::Engine::Renderer::FillColorGradeParamsUBO;
using GameEngine::Engine::Renderer::PostProcessSettings;

namespace
{
using Texels = std::vector<float>; // RGBA, row by row

// The vignette's published law as VignetteEffect documents it: tan(theta) is 1.5 x Intensity at the
// frame corner and grows with the distance from the center, and the cosine power is 20 x Smoothness.
constexpr double kCornerTangentAtFullIntensity = 1.5;
constexpr double kCosinePowerPerSmoothness = 20.0;
// A 16:9 frame, small enough to read back whole.
constexpr uint32_t kFrameWidth = 64;
constexpr uint32_t kFrameHeight = 36;

void Require(bool condition, const std::string& why)
{
    if (!condition)
        throw std::runtime_error(why);
}

ShaderMeta ReflectFragment(const std::string& fragment, std::vector<uint8_t>* outBytes = nullptr)
{
    auto vs = Utils::LoadShaderFile("Shaders/fullscreen_noinput.vert.spv");
    auto fs = Utils::LoadShaderFile(("Shaders/" + fragment + ".frag.spv").c_str());
    Require(!vs.empty() && !fs.empty(), "missing shader: " + fragment);
    StageReflectionResult rvs{}, rfs{};
    ReflectionOptions opts{};
    Require(ReflectSpirv(ShaderStageKind::Vertex, reinterpret_cast<const uint32_t*>(vs.data()), vs.size() / 4, opts,
                         rvs, nullptr),
            "vertex reflection failed");
    Require(ReflectSpirv(ShaderStageKind::Fragment, reinterpret_cast<const uint32_t*>(fs.data()), fs.size() / 4,
                         opts, rfs, nullptr),
            "fragment reflection failed: " + fragment);
    if (outBytes)
        *outBytes = fs;
    return MergeStages({rvs, rfs});
}

// The shader's point of view on one pixel center of the frame: uv in [0, 1].
double PixelU(uint32_t x)
{
    return (static_cast<double>(x) + 0.5) / static_cast<double>(kFrameWidth);
}

double PixelV(uint32_t y)
{
    return (static_cast<double>(y) + 0.5) / static_cast<double>(kFrameHeight);
}

// The fraction of light the vignette keeps at a pixel, from cos^n(theta) directly.
double VignetteFalloff(uint32_t x, uint32_t y, double intensity, double smoothness, bool rounded)
{
    double px = 2.0 * PixelU(x) - 1.0;
    const double py = 2.0 * PixelV(y) - 1.0;
    if (rounded)
        px *= static_cast<double>(kFrameWidth) / static_cast<double>(kFrameHeight);
    const double radius = std::sqrt(0.5 * (px * px + py * py)); // 1 at the frame corner
    const double theta = std::atan(intensity * kCornerTangentAtFullIntensity * radius);
    return std::pow(std::cos(theta), smoothness * kCosinePowerPerSmoothness);
}

struct VignetteSetting
{
    float Intensity = 0.0f;
    float Smoothness = 0.2f;
    bool Rounded = false;
    GameEngine::ColorLinear Color{0.0f, 0.0f, 0.0f};
};

// The red, green or blue value of a color, for channel 0, 1 or 2.
float ChannelOf(const GameEngine::ColorLinear& color, int channel)
{
    return channel == 0 ? color.r : channel == 1 ? color.g : color.b;
}

class ColorGradeShaders : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No usable Vulkan device";
        m_Sampler = m_Device->CreateSampler(SamplerDesc::PointClamp("ColorGradeShaderTests"));
        ASSERT_TRUE(m_Sampler.IsValid());
        m_Lut = CreateIdentityCubeLutTextures(m_Device.get());
        ASSERT_TRUE(m_Lut.Lut3D.IsValid() && m_Lut.Lut1DStrip.IsValid());
        // The view's ExposureHistory as the pipeline binds it: exposure 1, stored at pre-exposure 1.
        m_Exposure = CreateBuffer(GameEngine::Engine::Renderer::ExposureReadbackFeature::kStateBytes,
                                  BufferUsage::Storage);
        GameEngine::Engine::Renderer::ExposureReadbackFeature::State exposure{};
        exposure.Scale = 1.0f;
        exposure.Valid = 1u;
        exposure.PreExposure = 1.0f;
        exposure.PreviousPreExposure = 1.0f;
        m_Device->UpdateBuffer(m_Exposure, 0, sizeof(exposure), &exposure);
        m_Grade = CreateBuffer(sizeof(ColorGradeParamsUBO), BufferUsage::Uniform);
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        for (auto image : m_Images)
            m_Device->DestroyTexture(image);
        for (auto& [name, program] : m_Programs)
            m_Device->DestroyPipeline(program.Handle);
        for (auto texture : {m_Lut.Lut3D, m_Lut.Lut1DStrip})
            if (texture.IsValid())
                m_Device->DestroyTexture(texture);
        if (m_Sampler.IsValid())
            m_Device->DestroySampler(m_Sampler);
        for (auto buffer : {m_Exposure, m_Grade})
            if (buffer.IsValid())
                m_Device->DestroyBuffer(buffer);
        m_Device->Shutdown();
    }

    struct Program
    {
        PipelineHandle Handle{};
        PipelineDesc Desc{};
        ShaderMeta Meta{};
    };

    BufferHandle CreateBuffer(size_t size, BufferUsage usage)
    {
        BufferDesc bd{};
        bd.size = size;
        bd.usage = static_cast<uint32_t>(usage);
        bd.memoryUsage = BufferMemoryUsage::Upload;
        auto buffer = m_Device->CreateBuffer(bd);
        Require(buffer.IsValid(), "buffer allocation failed");
        return buffer;
    }

    TextureHandle Allocate(uint32_t width, uint32_t height)
    {
        TextureDesc td{};
        td.width = width;
        td.height = height;
        td.depth = 1;
        td.mipLevels = td.arrayLayers = 1;
        td.sampleCount = 1;
        td.format = static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT);
        td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::RenderTarget |
                                         TextureUsage::TransferSrc | TextureUsage::TransferDst);
        td.debugName = "ColorGradeShaderTests.Image";
        auto image = m_Device->CreateTexture(td);
        Require(image.IsValid(), "image allocation failed");
        m_Images.push_back(image);
        return image;
    }

    TextureHandle Upload(const Texels& texels, uint32_t width, uint32_t height)
    {
        Require(texels.size() == static_cast<size_t>(width) * height * 4, "texel count");
        auto image = Allocate(width, height);
        const size_t bytes = texels.size() * sizeof(float);
        auto upload = m_Device->CreateUploadBuffer(bytes, "ColorGradeShaderTests.Upload");
        Require(upload.IsValid(), "upload allocation failed");
        m_Device->UpdateBuffer(upload, 0, bytes, texels.data());
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(image, ResourceState::Undefined, ResourceState::CopyDest));
        cl->CopyBufferToTextureSubresource(upload, image, 0, 0, width, height, 0, static_cast<size_t>(width) * 4 * sizeof(float));
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(image, ResourceState::CopyDest, ResourceState::ShaderResource));
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
        m_Device->DestroyBuffer(upload);
        return image;
    }

    const Program& GetProgram(const std::string& fragment)
    {
        auto [it, added] = m_Programs.try_emplace(fragment);
        Program& p = it->second;
        if (!added)
            return p;
        std::vector<uint8_t> fs;
        p.Meta = ReflectFragment(fragment, &fs);
        Require(p.Meta.Sets.size() == 1 && p.Meta.Sets[0].Set == 0, "unexpected descriptor sets in " + fragment);
        p.Desc.type = PipelineType::Graphics;
        p.Desc.vertexShader = Utils::LoadShaderFile("Shaders/fullscreen_noinput.vert.spv");
        p.Desc.pixelShader = fs;
        MaterialBuilder::FormatsHint formats{};
        formats.ColorFormats = {static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT)};
        std::string why;
        Require(MaterialBuilder::BuildPipelineDescFromMeta(p.Meta, p.Desc, formats, MaterialBuilder::MergeMode::Auto,
                                                           MaterialBuilder::PushConstantPolicy{}, &why),
                why);
        p.Desc.rasterizationState.cullMode = CullModeFlagBits::None;
        p.Handle = m_Device->CreatePipeline(p.Desc);
        Require(p.Handle.IsValid(), "pipeline creation failed: " + fragment);
        return p;
    }

    DescriptorSetHandle BindSet(const Program& p, TextureHandle source)
    {
        DescriptorSetDesc sd{};
        sd.layout = p.Desc.descriptorSetLayouts[0];
        sd.transient = false;
        auto ds = m_Device->CreateDescriptorSet(sd);
        Require(ds.IsValid(), "descriptor allocation failed");
        for (const auto& binding : p.Meta.Sets[0].Bindings)
        {
            const std::string& name = binding.Name;
            if (name == "uSceneColor")
                m_Device->UpdateCombinedImageSamplerBinding(ds, binding.Binding, source, m_Sampler);
            else if (name == "uLut3d")
                m_Device->UpdateCombinedImageSamplerBinding(ds, binding.Binding, m_Lut.Lut3D, m_Sampler);
            else if (name == "uLut1d")
                m_Device->UpdateCombinedImageSamplerBinding(ds, binding.Binding, m_Lut.Lut1DStrip, m_Sampler);
            else if (binding.Type == ShaderMetaBindingType::kStorageBuffer)
                m_Device->UpdateStorageBufferBinding(ds, binding.Binding, m_Exposure, 0,
                                                     GameEngine::Engine::Renderer::ExposureReadbackFeature::kStateBytes);
            else if (name == "ColorGradeParams")
                m_Device->UpdateBufferBinding(ds, binding.Binding, m_Grade, 0, sizeof(ColorGradeParamsUBO));
            else
                throw std::runtime_error("unexpected binding " + name);
        }
        return ds;
    }

    // One fullscreen draw of `fragment` over `source`, into a target of the same size, read back.
    Texels Render(const std::string& fragment, const Texels& source, uint32_t width, uint32_t height,
                  const std::function<void(NamedPushConstantWriter&)>& push)
    {
        const Program& p = GetProgram(fragment);
        const TextureHandle input = Upload(source, width, height);
        const DescriptorSetHandle ds = BindSet(p, input);
        const TextureHandle target = Allocate(width, height);
        NamedPushConstantWriter pcw(p.Meta, p.Meta.PushConstants[0].Name);
        push(pcw);
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(target, ResourceState::Undefined, ResourceState::RenderTarget));
        RenderPassDesc rp{};
        rp.colorTargets[0] = target;
        rp.colorTargetCount = 1;
        rp.clearColor[0] = true;
        rp.colorStoreOp[0] = RenderPassDesc::StoreOp::Store;
        cl->BeginRenderPass(rp);
        cl->SetViewport(0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height));
        cl->SetScissor(0, 0, static_cast<int>(width), static_cast<int>(height));
        cl->SetPipeline(p.Handle);
        cl->BindDescriptorSet(0, ds, p.Handle);
        pcw.Flush(cl.get());
        cl->Draw(3, 1);
        cl->EndRenderPass();
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(target, ResourceState::RenderTarget, ResourceState::CopySource));
        const size_t bytes = source.size() * sizeof(float);
        auto rb = m_Device->CreateReadbackBuffer(bytes, "ColorGradeShaderTests.Readback");
        Require(rb.IsValid(), "readback allocation failed");
        cl->CopyTextureToBuffer(target, rb, width, height, 0, 0, 0, 0);
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
        m_Device->DestroyDescriptorSet(ds);

        Texels out(source.size());
        auto* data = m_Device->MapBuffer(rb);
        Require(data != nullptr, "readback map failed");
        std::memcpy(out.data(), data, bytes);
        m_Device->UnmapBuffer(rb);
        m_Device->DestroyBuffer(rb);
        return out;
    }

    // hdr_color_fx at exposure 1 with no filter and no LUT, over one row: only the grade block acts.
    Texels Grade(const PostProcessSettings& settings, const Texels& row)
    {
        ColorGradeParamsUBO ubo{};
        FillColorGradeParamsUBO(settings, ubo);
        m_Device->UpdateBuffer(m_Grade, 0, sizeof(ubo), &ubo);
        return Render("hdr_color_fx", row, static_cast<uint32_t>(row.size() / 4), 1,
                      [](NamedPushConstantWriter& pcw)
                      {
                          pcw.Add("colorFilterIntensity", 0.0f);
                          pcw.Add("exposure", 1.0f);
                          pcw.Add("useAutoExposure", int32_t{0});
                      });
    }

    // post_fx_ldr_stack with the vignette alone (no sharpening) over a frame of one gray.
    Texels Vignette(const VignetteSetting& setting, float gray)
    {
        Texels frame(static_cast<size_t>(kFrameWidth) * kFrameHeight * 4, gray);
        for (size_t i = 3; i < frame.size(); i += 4)
            frame[i] = 1.0f;
        return Render("post_fx_ldr_stack", frame, kFrameWidth, kFrameHeight,
                      [&setting](NamedPushConstantWriter& pcw)
                      {
                          pcw.Add("casStrength", 0.0f);
                          pcw.Add("casStackOrder", int32_t{1});
                          pcw.Add("vignetteIntensity", setting.Intensity);
                          pcw.Add("vignetteSmoothness", setting.Smoothness);
                          pcw.Add("vignetteRounded", int32_t{setting.Rounded ? 1 : 0});
                          pcw.Add("vignetteColorR", setting.Color.r);
                          pcw.Add("vignetteColorG", setting.Color.g);
                          pcw.Add("vignetteColorB", setting.Color.b);
                          pcw.Add("vignetteStackOrder", int32_t{0});
                      });
    }

    std::unique_ptr<IDevice> m_Device;
    SamplerHandle m_Sampler{};
    CubeLutGpuTextures m_Lut{};
    BufferHandle m_Exposure{}, m_Grade{};
    std::map<std::string, Program> m_Programs;
    std::vector<TextureHandle> m_Images;
};

// A gray ramp from black to an HDR highlight, then colors with skin, foliage, sky and saturated hues.
Texels GradeProbeRow()
{
    Texels row;
    for (const float gray : {0.0f, 0.02f, 0.09f, 0.18f, 0.36f, 0.72f, 1.44f, 4.0f})
        row.insert(row.end(), {gray, gray, gray, 1.0f});
    const GameEngine::ColorLinear colors[] = {{0.45f, 0.29f, 0.22f}, {0.10f, 0.15f, 0.06f}, {0.13f, 0.20f, 0.34f},
                                              {0.60f, 0.05f, 0.04f}, {0.05f, 0.45f, 0.08f}, {0.04f, 0.06f, 0.55f},
                                              {0.80f, 0.70f, 0.05f}, {0.55f, 0.08f, 0.40f}};
    for (const GameEngine::ColorLinear& c : colors)
        row.insert(row.end(), {c.r, c.g, c.b, 1.0f});
    return row;
}

constexpr size_t kGrayRampTexels = 8;

// The red channel of the frame's pixel at (x, y).
float RedAt(const Texels& frame, uint32_t x, uint32_t y)
{
    return frame[(static_cast<size_t>(y) * kFrameWidth + x) * 4];
}

} // namespace

// The grade block's layout in the shader is the C++ struct's: the size and the offsets of the vec4s
// the white balance and the hue rotation use.
//
// REDDENS IF: ColorGradeParamsUBO and the ColorGradeParams block in hdr_color_fx.frag drift apart.
TEST(ColorGradeShaderLayout, GradeBlockMatchesTheCppStruct)
{
    const ShaderMeta meta = ReflectFragment("hdr_color_fx");
    const DescriptorBindingMeta* block = nullptr;
    for (const auto& set : meta.Sets)
        for (const auto& binding : set.Bindings)
            if (binding.Name == "ColorGradeParams" && binding.Block)
                block = &binding;
    ASSERT_NE(block, nullptr) << "hdr_color_fx.frag has no ColorGradeParams block";
    EXPECT_EQ(block->Block->Size, sizeof(ColorGradeParamsUBO));
    const std::map<std::string, size_t> expected{
        {"uGlobals", offsetof(ColorGradeParamsUBO, contrastMinusOne)},
        {"uWhiteBalanceRow0", offsetof(ColorGradeParamsUBO, whiteBalanceRow0X)},
        {"uWhiteBalanceRow1", offsetof(ColorGradeParamsUBO, whiteBalanceRow1X)},
        {"uWhiteBalanceRow2", offsetof(ColorGradeParamsUBO, whiteBalanceRow2X)},
    };
    for (const auto& [name, offset] : expected)
    {
        const auto member = std::find_if(block->Block->Members.begin(), block->Block->Members.end(),
                                         [&name](const auto& member) { return member.Name == name; });
        ASSERT_NE(member, block->Block->Members.end()) << name;
        EXPECT_EQ(member->Offset, offset) << name;
    }
}

// A neutral grade passes every input through bit for bit: the white balance rows are zero and the
// shader skips the stage.
//
// REDDENS IF: a neutral grade runs a rounded white balance or any other stage.
TEST_F(ColorGradeShaders, NeutralGradeLeavesEveryInputUnchanged)
{
    const Texels row = GradeProbeRow();
    const Texels out = Grade(PostProcessSettings{}, row);
    for (size_t i = 0; i < row.size(); ++i)
        EXPECT_EQ(out[i], row[i]) << "texel " << i / 4 << ", channel " << i % 4;
}

// On the GPU the white balance is the C++ matrix: each output is (I + rows) x input, clamped at
// zero, for each control at its range ends and for both together; and a gray ramp rises in every
// channel.
//
// REDDENS IF: the shader applies the rows as columns, reads them at the wrong offsets, or skips them.
TEST_F(ColorGradeShaders, WhiteBalanceOnTheGpuIsTheCppMatrix)
{
    const Texels row = GradeProbeRow();
    for (const auto [temperature, tint] : {std::pair{-100.0f, 0.0f}, std::pair{100.0f, 0.0f}, std::pair{0.0f, -100.0f},
                                           std::pair{0.0f, 100.0f}, std::pair{40.0f, -30.0f}})
    {
        SCOPED_TRACE("temperature " + std::to_string(temperature) + ", tint " + std::to_string(tint));
        PostProcessSettings settings{};
        settings.ColorGradeTemperature = temperature;
        settings.ColorGradeTint = tint;
        ColorGradeParamsUBO ubo{};
        FillColorGradeParamsUBO(settings, ubo);
        const GameEngine::Mathematics::Vector3 rows[3] = {{1.0f + ubo.whiteBalanceRow0X, ubo.whiteBalanceRow0Y, ubo.whiteBalanceRow0Z},
                                  {ubo.whiteBalanceRow1X, 1.0f + ubo.whiteBalanceRow1Y, ubo.whiteBalanceRow1Z},
                                  {ubo.whiteBalanceRow2X, ubo.whiteBalanceRow2Y, 1.0f + ubo.whiteBalanceRow2Z}};
        const Texels out = Grade(settings, row);
        for (size_t texel = 0; texel < row.size() / 4; ++texel)
        {
            const float* in = &row[texel * 4];
            for (int c = 0; c < 3; ++c)
            {
                const float expected = std::max(rows[c][0] * in[0] + rows[c][1] * in[1] + rows[c][2] * in[2], 0.0f);
                EXPECT_NEAR(out[texel * 4 + c], expected, 1e-5f + 1e-5f * expected) << "texel " << texel << ", channel " << c;
            }
        }
        for (size_t texel = 1; texel < kGrayRampTexels; ++texel)
            for (int c = 0; c < 3; ++c)
                EXPECT_GT(out[texel * 4 + c], out[(texel - 1) * 4 + c]) << "gray ramp step " << texel << ", channel " << c;
    }
}

// Intensity 0 and Smoothness 0 each leave the frame unchanged, bit for bit.
//
// REDDENS IF: an off vignette still touches a pixel.
TEST_F(ColorGradeShaders, VignetteOffLeavesTheFrameUnchanged)
{
    for (const VignetteSetting& off : {VignetteSetting{0.0f, 0.2f}, VignetteSetting{1.0f, 0.0f}})
    {
        const Texels out = Vignette(off, 0.5f);
        for (size_t i = 0; i < out.size(); ++i)
            ASSERT_EQ(out[i], i % 4 == 3 ? 1.0f : 0.5f) << "intensity " << off.Intensity << ", texel " << i / 4;
    }
}

// Every pixel keeps cos^n(theta) of its light, theta the field angle at its distance from the center,
// at the range ends and a typical setting, framed and rounded. At Smoothness 0.2 that is the
// cosine-fourth law of a real lens.
//
// REDDENS IF: the falloff departs from the cosine-power law, its corner angle or its power.
TEST_F(ColorGradeShaders, VignetteFollowsTheCosinePowerLaw)
{
    constexpr float kGray = 0.8f;
    for (const VignetteSetting& setting :
         {VignetteSetting{1.0f, 0.2f}, VignetteSetting{1.0f, 1.0f}, VignetteSetting{0.35f, 0.2f},
          VignetteSetting{0.35f, 0.5f, true}, VignetteSetting{1.0f, 0.2f, true}})
    {
        SCOPED_TRACE("intensity " + std::to_string(setting.Intensity) + ", smoothness " +
                     std::to_string(setting.Smoothness) + (setting.Rounded ? ", rounded" : ""));
        const Texels out = Vignette(setting, kGray);
        for (uint32_t y = 0; y < kFrameHeight; ++y)
            for (uint32_t x = 0; x < kFrameWidth; ++x)
            {
                const double expected =
                    kGray * VignetteFalloff(x, y, setting.Intensity, setting.Smoothness, setting.Rounded);
                const size_t texel = (static_cast<size_t>(y) * kFrameWidth + x) * 4;
                ASSERT_NEAR(out[texel], expected, 2e-5) << "pixel " << x << ", " << y;
            }
    }
}

// Rounded makes the falloff a circle on screen: pixels the same number of pixels from the center
// across and down keep the same light. Unrounded, the falloff follows the 16:9 frame, so the same
// pixel distance darkens more down than across.
//
// REDDENS IF: Rounded stops correcting for the aspect ratio, or the frame mode starts to.
TEST_F(ColorGradeShaders, RoundedVignetteIsACircleOnScreen)
{
    constexpr uint32_t kCenterX = kFrameWidth / 2;
    constexpr uint32_t kCenterY = kFrameHeight / 2;
    constexpr uint32_t kOffset = 14;
    const Texels rounded = Vignette({1.0f, 0.5f, true}, 1.0f);
    EXPECT_NEAR(RedAt(rounded, kCenterX + kOffset, kCenterY), RedAt(rounded, kCenterX, kCenterY + kOffset), 1e-5f);
    const Texels framed = Vignette({1.0f, 0.5f, false}, 1.0f);
    EXPECT_LT(RedAt(framed, kCenterX, kCenterY + kOffset), RedAt(framed, kCenterX + kOffset, kCenterY) - 0.05f);
}

// Color is the edge's transmission per channel: each pixel keeps falloff + (1 - falloff) x Color of its
// light, so a channel at 1 is untouched and a channel at 0 follows the plain law. No pixel gets lighter.
//
// REDDENS IF: Color is faded toward or added instead of tinting the darkening.
TEST_F(ColorGradeShaders, VignetteColorTintsTheDarkening)
{
    constexpr float kGray = 0.25f;
    // A channel at transmission 1 can round one float step above its input.
    constexpr float kRounding = 1e-6f;
    const VignetteSetting setting{0.8f, 0.4f, false, {1.0f, 0.5f, 0.0f}};
    const Texels out = Vignette(setting, kGray);
    for (uint32_t y = 0; y < kFrameHeight; ++y)
        for (uint32_t x = 0; x < kFrameWidth; ++x)
        {
            const double falloff = VignetteFalloff(x, y, setting.Intensity, setting.Smoothness, setting.Rounded);
            const size_t texel = (static_cast<size_t>(y) * kFrameWidth + x) * 4;
            for (int c = 0; c < 3; ++c)
            {
                ASSERT_NEAR(out[texel + c], kGray * (falloff + (1.0 - falloff) * ChannelOf(setting.Color, c)), 2e-5)
                    << "pixel " << x << ", " << y << ", channel " << c;
                ASSERT_LE(out[texel + c], kGray + kRounding) << "pixel " << x << ", " << y << ", channel " << c;
            }
        }
}

// At each range end of Intensity and Smoothness, framed and rounded, a brighter input stays brighter
// at every pixel, so a gray ramp keeps its order.
//
// REDDENS IF: an end setting inverts or flattens the order of two grays.
TEST_F(ColorGradeShaders, VignetteKeepsAGrayRampInOrderAtItsRangeEnds)
{
    for (const bool rounded : {false, true})
        for (const float intensity : {0.0f, 1.0f})
            for (const float smoothness : {0.0f, 1.0f})
            {
                const VignetteSetting setting{intensity, smoothness, rounded};
                const Texels dark = Vignette(setting, 0.2f);
                const Texels light = Vignette(setting, 0.6f);
                for (size_t i = 0; i < dark.size(); i += 4)
                    ASSERT_GT(light[i], dark[i]) << "intensity " << intensity << ", smoothness " << smoothness
                                                 << (rounded ? ", rounded" : "") << ", texel " << i / 4;
            }
}
