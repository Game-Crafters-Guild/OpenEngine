// The height fog is evaluated where each surface is shaded, by the surface's own distance, and the
// sky pass applies the fog's sky fill where it draws the sky. These tests run the shipped shaders on
// single pixels and read back what they write:
// - the sky pass's height fog variant (sky_render_fog.frag) over a gradient sky, for the sky fill;
// - forward_fog.glsl, the fog adapter_forward.glsl applies, through test probes that call it for one
//   surface at a chosen place (Shaders/forward_fog_probe*.frag), with the blend keywords;
// - an anti-aliased edge drawn the way the pipeline draws it under 4x MSAA: the sky over every sample,
//   then a surface over the samples its primitive covers, then the hardware resolve.
//
// The camera stands at the origin looking down +z with the identity view, so a surface on +z at
// distance d is at view distance d. With the fog colour green, a red surface and no sun, the output is
// (T, 1 - T, 0) for the fog's transmittance T, so the green channel reads the fog's opacity directly.
//
// Skips ONLY without a Vulkan device. A missing shader FAILS: the same target builds it.
#include <gtest/gtest.h>

#include "Components/Rendering/PostProcessEffects/HeightFogEffect.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/SkyEnvironmentSystem.h"
#include "Engine/Rendering/CameraUtils.h"
#include "Engine/Rendering/ExposureReadbackFeature.h"
#include "Engine/Rendering/HeightFogParamsUBO.h"
#include "Engine/Rendering/Pipeline/Nodes/EngineNodeTypes.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/MatrixOps.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/ViewParamsLayout.h"
#include "Rendering/Materials/MaterialBuilder.h"
#include "Rendering/Materials/Shader/ShaderReflection.h"
#include "Rendering/Sky/SkyPlanet.h"
#include "Rendering/Sky/SkyRenderer.h"
#include "TestCameraEye.h"
#include "TestDeviceHelper.h"
#include "Types/ColorUtils.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <numbers>
#include <stdexcept>
#include <string>
#include <vector>

using namespace GameEngine::Rendering;
using GameEngine::Engine::Renderer::HeightFogColorSource;
using GameEngine::Engine::Renderer::HeightFogFlagDistanceEnabled;
using GameEngine::Engine::Renderer::HeightFogFlagHeightEnabled;
using GameEngine::Engine::Renderer::HeightFogFlagSkyEnabled;
using GameEngine::Engine::Renderer::HeightFogParamsUBO;

namespace
{
// Raw RGBA32F texel layout at the GPU readback boundary.
using Pixel = std::array<float, 4>;

constexpr float kNear = 0.5f;
constexpr float kFar = 1800.0f;
constexpr uint32_t kEdgeSamples = 4;
const Pixel kRed{1.0f, 0.0f, 0.0f, 1.0f};
const Pixel kBlue{0.0f, 0.0f, 1.0f, 1.0f};

void Require(bool condition, const std::string& why)
{
    if (!condition)
        throw std::runtime_error(why);
}

GameEngine::Mathematics::Matrix4x4 Projection()
{
    return GameEngine::Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0f, 1.0f, kNear, kFar);
}

// One shader pair, its reflected set 0 and the pipeline for one sample count and blend.
struct Program
{
    PipelineHandle Handle{};
    PipelineDesc Desc{};
    ShaderMeta Meta{};
};

// What a draw covers: the whole pixel, or the edge probe's triangle over the half of a pixel that
// holds samples 2 and 3 of the standard 4x pattern (msaa_edge_cover_probe.vert).
enum class Cover
{
    Fullscreen,
    HalfPixel
};

// One draw: the fragment shader, what it covers, the probe's push constants and whether it blends
// straight alpha over what is there.
struct DrawStep
{
    std::string Fragment;
    Cover Covers = Cover::Fullscreen;
    std::array<float, 8> Push{};
    bool AlphaBlend = false;
};

// The sky pass's height fog variant, over the whole pixel.
DrawStep Sky()
{
    return {"sky_render_fog"};
}

// A surface of `color` (rgb, a = alpha) on +z at `distance`, shaded through the forward fog with the
// blend keyword the probe `probe` defines.
DrawStep Surface(float distance, Pixel color, Cover cover = Cover::Fullscreen,
                 const std::string& probe = "forward_fog_probe", bool alphaBlend = false)
{
    return {probe, cover, {color[0], color[1], color[2], color[3], 0.0f, 0.0f, distance, 1.0f}, alphaBlend};
}

void ExpectPixelNear(const Pixel& actual, const Pixel& expected, float tolerance, const std::string& what)
{
    for (int c = 0; c < 3; ++c)
        EXPECT_NEAR(actual[c], expected[c], tolerance) << what << ", channel " << c;
}

class HeightFogRendering : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No usable Vulkan device";
        m_Sampler = m_Device->CreateSampler(SamplerDesc::MaterialLinearClamp("HeightFogTests"));
        ASSERT_TRUE(m_Sampler.IsValid());
        m_RepeatSampler = m_Device->CreateSampler(SamplerDesc::MaterialLinearRepeat("HeightFogTestsRepeat"));
        ASSERT_TRUE(m_RepeatSampler.IsValid());

        m_View = CreateBuffer(sizeof(ViewParamsUBO), BufferUsage::Uniform);
        m_Fog = CreateBuffer(sizeof(HeightFogParamsUBO), BufferUsage::Uniform);
        m_Sky = CreateBuffer(sizeof(SkyUBOGPU), BufferUsage::Uniform);
        m_Atmosphere = CreateBuffer(sizeof(AtmosphereParametersGPU), BufferUsage::Uniform);
        // The view's ExposureHistory, as the pipeline binds it: scene colour stored at pre-exposure 1.
        m_Exposure = CreateBuffer(GameEngine::Engine::Renderer::ExposureReadbackFeature::kStateBytes,
                                  BufferUsage::Storage);
        GameEngine::Engine::Renderer::ExposureReadbackFeature::State exposure{};
        exposure.Scale = 1.0f;
        exposure.Valid = 1u;
        exposure.PreExposure = 1.0f;
        exposure.PreviousPreExposure = 1.0f;
        m_Device->UpdateBuffer(m_Exposure, 0, sizeof(exposure), &exposure);

        ViewParamsUBO view{};
        const auto proj = Projection();
        const auto invProj = GameEngine::Mathematics::Inverse(proj);
        std::memcpy(view.ge_invProj, invProj.Data(), sizeof(view.ge_invProj));
        std::memcpy(view.ge_proj, proj.Data(), sizeof(view.ge_proj));
        for (int diagonal = 0; diagonal < 4; ++diagonal)
        {
            view.ge_viewRel[diagonal * 5] = 1.0f;
            view.ge_invViewRel[diagonal * 5] = 1.0f;
        }
        view.ge_renderOrigin[3] = 1024.0f;
        const auto depthTerms = GameEngine::Engine::Renderer::ProjectionDepthTerms::Of(proj);
        view.ge_depthTerms[0] = depthTerms.M22;
        view.ge_depthTerms[1] = depthTerms.M32;
        view.ge_depthTerms[2] = depthTerms.M23;
        view.ge_depthTerms[3] = depthTerms.M33;
        view.ge_viewRanges[0] = kNear;
        view.ge_viewRanges[1] = kFar;
        for (float& f : view.ge_screenSize)
            f = 1.0f;
        view.ge_exposureParams[0] = 1.0f;
        m_Device->UpdateBuffer(m_View, 0, sizeof(view), &view);

        // A gradient sky that is red in every direction, seen by the same camera: the sky's basis is
        // the identity view's, a 90 degree square frustum.
        SkyUBOGPU sky{};
        sky.cameraRight[0] = 1.0f;
        sky.cameraUp[1] = 1.0f;
        sky.cameraForward[2] = 1.0f;
        sky.viewportAspect = 1.0f;
        sky.tanHalfFovY = 1.0f;
        sky.viewportResolution[0] = sky.viewportResolution[1] = 1.0f;
        sky.skyboxParams[1] = -1.0f;
        sky.gradientSkyTop.x = 1.0f;
        sky.gradientSkyHorizon.x = 1.0f;
        sky.gradientSkyBottom.x = 1.0f;
        sky.gradientSkyTop[3] = 1.0f;
        m_Device->UpdateBuffer(m_Sky, 0, sizeof(sky), &sky);
        const AtmosphereParametersGPU atmosphere{};
        m_Device->UpdateBuffer(m_Atmosphere, 0, sizeof(atmosphere), &atmosphere);

        m_Black = Upload({0, 0, 0, 1});
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        if (m_SkyBake)
            m_SkyBake->Shutdown();
        m_SkyBake.reset();
        for (auto image : m_Images)
            m_Device->DestroyTexture(image);
        for (auto& [key, program] : m_Programs)
            m_Device->DestroyPipeline(program.Handle);
        if (m_RepeatSampler.IsValid())
            m_Device->DestroySampler(m_RepeatSampler);
        if (m_Sampler.IsValid())
            m_Device->DestroySampler(m_Sampler);
        for (auto buffer : {m_View, m_Fog, m_Sky, m_Atmosphere, m_Exposure})
            if (buffer.IsValid())
                m_Device->DestroyBuffer(buffer);
        m_Device->Shutdown();
    }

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

    // Distance fog only, green, reaching the far plane: a fourth of the way to opaque per fourth of
    // the far distance, with no sun and no sky fill unless a test turns it on.
    static HeightFogParamsUBO DistanceFog()
    {
        HeightFogParamsUBO fog{};
        fog.intensity = 1.0f;
        fog.density = 1.0f;
        fog.maxOpacity = 1.0f;
        fog.minDistance = 0.0f;
        fog.smoothLength = 1.0f;
        fog.maxDistance = kFar;
        fog.flags = HeightFogFlagDistanceEnabled;
        fog.emissiveR = 0.0f;
        fog.emissiveG = 1.0f;
        fog.emissiveB = 0.0f;
        fog.sunIntensity = 0.0f;
        fog.colorSource = static_cast<int32_t>(HeightFogColorSource::Fixed);
        return fog;
    }

    // Uploads `fog` with the sky fill's horizon depth that FillHeightFogParamsUBO derives from its fields.
    void SetFog(HeightFogParamsUBO fog)
    {
        fog.skyHorizonOpticalDepth = GameEngine::Engine::Renderer::HeightFogSkyHorizonOpticalDepth(fog);
        m_Device->UpdateBuffer(m_Fog, 0, sizeof(fog), &fog);
    }

    TextureHandle Allocate(uint32_t samples = 1)
    {
        TextureDesc td{};
        td.width = td.height = td.depth = 1;
        td.mipLevels = td.arrayLayers = 1;
        td.sampleCount = samples;
        td.format = static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT);
        td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::RenderTarget |
                                         TextureUsage::TransferSrc | TextureUsage::TransferDst);
        td.debugName = "HeightFogTests.Image";
        auto image = m_Device->CreateTexture(td);
        Require(image.IsValid(), "image allocation failed");
        m_Images.push_back(image);
        return image;
    }

    TextureHandle Upload(Pixel pixel)
    {
        auto image = Allocate();
        auto upload = m_Device->CreateUploadBuffer(sizeof(Pixel), "HeightFogTests.Upload");
        Require(upload.IsValid(), "upload allocation failed");
        m_Device->UpdateBuffer(upload, 0, sizeof(Pixel), pixel.data());
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(image, ResourceState::Undefined, ResourceState::CopyDest));
        cl->CopyBufferToTextureSubresource(upload, image, 0, 0, 1, 1, 0, sizeof(Pixel));
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(image, ResourceState::CopyDest, ResourceState::ShaderResource));
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
        m_Device->DestroyBuffer(upload);
        return image;
    }

    const Program& GetProgram(const DrawStep& step, uint32_t samples)
    {
        const std::string key = step.Fragment + (step.Covers == Cover::HalfPixel ? "|half|" : "|full|") +
                                std::to_string(samples) + (step.AlphaBlend ? "|blend" : "");
        auto [it, added] = m_Programs.try_emplace(key);
        Program& p = it->second;
        if (!added)
            return p;
        const char* vertex = step.Covers == Cover::HalfPixel ? "Shaders/msaa_edge_cover_probe.vert.spv"
                                                             : "Shaders/fullscreen_noinput.vert.spv";
        auto vs = Utils::LoadShaderFile(vertex);
        auto fs = Utils::LoadShaderFile(("Shaders/" + step.Fragment + ".frag.spv").c_str());
        Require(!vs.empty() && !fs.empty(), "missing shader: " + step.Fragment);
        StageReflectionResult rvs{}, rfs{};
        ReflectionOptions opts{};
        Require(ReflectSpirv(ShaderStageKind::Vertex, reinterpret_cast<const uint32_t*>(vs.data()), vs.size() / 4,
                             opts, rvs, nullptr),
                "vertex reflection failed");
        Require(ReflectSpirv(ShaderStageKind::Fragment, reinterpret_cast<const uint32_t*>(fs.data()), fs.size() / 4,
                             opts, rfs, nullptr),
                "fragment reflection failed: " + step.Fragment);
        p.Meta = MergeStages({rvs, rfs});
        Require(p.Meta.Sets.size() == 1 && p.Meta.Sets[0].Set == 0, "unexpected descriptor sets in " + step.Fragment);
        p.Desc.type = PipelineType::Graphics;
        p.Desc.vertexShader = vs;
        p.Desc.pixelShader = fs;
        MaterialBuilder::FormatsHint formats{};
        formats.ColorFormats = {static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT)};
        std::string why;
        Require(MaterialBuilder::BuildPipelineDescFromMeta(p.Meta, p.Desc, formats, MaterialBuilder::MergeMode::Auto,
                                                           MaterialBuilder::PushConstantPolicy{}, &why),
                why);
        p.Desc.rasterizationSamples = samples;
        p.Desc.rasterizationState.cullMode = CullModeFlagBits::None;
        if (step.AlphaBlend)
            p.Desc.EnableBlending(true, BlendFactor::SrcAlpha, BlendFactor::OneMinusSrcAlpha);
        p.Handle = m_Device->CreatePipeline(p.Desc);
        Require(p.Handle.IsValid(), "pipeline creation failed: " + step.Fragment);
        return p;
    }

    // A program's set 0, bound by name: the view, the fog, the sky's own blocks, the exposure state
    // and, for every texture m_Textures does not name, black (the gradient sky and the fixed fog
    // colour sample none of them).
    DescriptorSetHandle BindSet(const Program& program)
    {
        DescriptorSetDesc setDesc{};
        setDesc.layout = program.Desc.descriptorSetLayouts[0];
        setDesc.transient = false;
        auto descriptorSet = m_Device->CreateDescriptorSet(setDesc);
        Require(descriptorSet.IsValid(), "descriptor allocation failed");
        for (const auto& binding : program.Meta.Sets[0].Bindings)
        {
            const std::string& name = binding.Name;
            if (binding.Type == ShaderMetaBindingType::kCombinedImageSampler)
            {
                const auto texture = m_Textures.find(name);
                const bool useRepeat = (name == "uSkyBackdrop" || name == "ge_skyBackdrop" || name == "uHeightFogBackdrop");
                m_Device->UpdateCombinedImageSamplerBinding(
                    descriptorSet, binding.Binding, texture == m_Textures.end() ? m_Black : texture->second,
                    useRepeat ? m_RepeatSampler : m_Sampler);
            }
            else if (name == "uExposure" || name == "ExposureHistory")
                m_Device->UpdateStorageBufferBinding(descriptorSet, binding.Binding, m_Exposure, 0,
                                                     GameEngine::Engine::Renderer::ExposureReadbackFeature::kStateBytes);
            else if (name.find("HeightFog") != std::string::npos)
                m_Device->UpdateBufferBinding(descriptorSet, binding.Binding, m_Fog, 0, sizeof(HeightFogParamsUBO));
            else if (name.find("ViewParams") != std::string::npos)
                m_Device->UpdateBufferBinding(descriptorSet, binding.Binding, m_View, 0, sizeof(ViewParamsUBO));
            else if (name == "uSky")
                m_Device->UpdateBufferBinding(descriptorSet, binding.Binding, m_Sky, 0, sizeof(SkyUBOGPU));
            else if (name == "uAtmos")
                m_Device->UpdateBufferBinding(descriptorSet, binding.Binding, m_Atmosphere, 0, sizeof(AtmosphereParametersGPU));
            else
                throw std::runtime_error("unexpected binding " + name);
        }
        return descriptorSet;
    }

    // Draws `steps` in order into one pixel of `samples` samples, resolves a multisampled pixel with
    // the render pass's resolve, as the world pass resolves scene colour, and reads it back.
    Pixel Render(const std::vector<DrawStep>& steps, uint32_t samples = 1)
    {
        std::vector<std::pair<const Program*, DescriptorSetHandle>> bound;
        for (const DrawStep& step : steps)
        {
            const Program& p = GetProgram(step, samples);
            bound.push_back({&p, BindSet(p)});
        }
        const TextureHandle target = Allocate(samples);
        const TextureHandle resolved = samples > 1 ? Allocate() : target;
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(target, ResourceState::Undefined, ResourceState::RenderTarget));
        if (samples > 1)
            cl->Barrier(
                ResourceBarrier::CreateTextureBarrier(resolved, ResourceState::Undefined, ResourceState::RenderTarget));
        RenderPassDesc rp{};
        rp.colorTargets[0] = target;
        rp.colorTargetCount = 1;
        rp.clearColor[0] = true;
        rp.clearColorValue[0].r = rp.clearColorValue[0].g = rp.clearColorValue[0].b = 0.0f;
        rp.clearColorValue[0].a = 1.0f;
        rp.colorStoreOp[0] = RenderPassDesc::StoreOp::Store;
        if (samples > 1)
            rp.resolveColorTargets[0] = resolved;
        cl->BeginRenderPass(rp);
        cl->SetViewport(0.0f, 0.0f, 1.0f, 1.0f);
        cl->SetScissor(0, 0, 1, 1);
        for (size_t i = 0; i < steps.size(); ++i)
        {
            const Program& p = *bound[i].first;
            cl->SetPipeline(p.Handle);
            cl->BindDescriptorSet(0, bound[i].second, p.Handle);
            if (!p.Meta.PushConstants.empty())
                cl->SetPushConstantsById(0, steps[i].Push.data(),
                                         std::min<size_t>(p.Meta.PushConstants[0].Size, sizeof(steps[i].Push)), 0);
            cl->Draw(3, 1);
        }
        cl->EndRenderPass();
        cl->Barrier(
            ResourceBarrier::CreateTextureBarrier(resolved, ResourceState::RenderTarget, ResourceState::CopySource));
        auto rb = m_Device->CreateReadbackBuffer(sizeof(Pixel), "HeightFogTests.Readback");
        Require(rb.IsValid(), "readback allocation failed");
        cl->CopyTextureToBuffer(resolved, rb, 1, 1, 0, 0, 0, 0);
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
        for (auto& [program, ds] : bound)
            m_Device->DestroyDescriptorSet(ds);

        Pixel px{};
        auto* data = m_Device->MapBuffer(rb);
        Require(data != nullptr, "readback map failed");
        std::memcpy(px.data(), data, sizeof(px));
        m_Device->UnmapBuffer(rb);
        m_Device->DestroyBuffer(rb);
        for (float channel : px)
            Require(std::isfinite(channel), "nonfinite output");
        return px;
    }

    std::unique_ptr<IDevice> m_Device;
    SamplerHandle m_Sampler{};
    SamplerHandle m_RepeatSampler{};
    BufferHandle m_View{}, m_Fog{}, m_Sky{}, m_Atmosphere{}, m_Exposure{};
    TextureHandle m_Black{};
    // Textures bound by name instead of black.
    std::map<std::string, TextureHandle> m_Textures;
    std::map<std::string, Program> m_Programs;
    std::vector<TextureHandle> m_Images;

    TextureHandle Allocate2D(uint32_t width, uint32_t height, TextureFormat format = TextureFormat::R32G32B32A32_FLOAT,
                             uint32_t usage = static_cast<uint32_t>(TextureUsage::ShaderResource |
                                                                    TextureUsage::RenderTarget |
                                                                    TextureUsage::TransferSrc |
                                                                    TextureUsage::TransferDst),
                             uint32_t mipLevels = 1)
    {
        TextureDesc textureDesc{};
        textureDesc.width = width;
        textureDesc.height = height;
        textureDesc.depth = 1;
        textureDesc.mipLevels = mipLevels;
        textureDesc.arrayLayers = 1;
        textureDesc.sampleCount = 1;
        textureDesc.format = static_cast<uint32_t>(format);
        textureDesc.usage = usage;
        textureDesc.debugName = "HeightFogTests.Image2D";
        auto image = m_Device->CreateTexture(textureDesc);
        Require(image.IsValid(), "2D image allocation failed");
        m_Images.push_back(image);
        return image;
    }

    TextureHandle Upload2DWithMipChain(uint32_t width, uint32_t height, const std::vector<float>& baseRgba)
    {
        uint32_t mipLevels = 1u;
        for (uint32_t maxDim = std::max(width, height); maxDim > 1u; maxDim >>= 1u)
            ++mipLevels;

        struct MipData
        {
            uint32_t Width = 0;
            uint32_t Height = 0;
            std::vector<float> Rgba;
        };
        std::vector<MipData> mips;
        mips.reserve(mipLevels);
        mips.push_back({width, height, baseRgba});
        for (uint32_t level = 1u; level < mipLevels; ++level)
        {
            const MipData& prev = mips.back();
            const uint32_t nextWidth = std::max(1u, prev.Width >> 1u);
            const uint32_t nextHeight = std::max(1u, prev.Height >> 1u);
            std::vector<float> nextRgba(static_cast<size_t>(nextWidth) * nextHeight * 4u, 0.0f);
            for (uint32_t y = 0; y < nextHeight; ++y)
            {
                for (uint32_t x = 0; x < nextWidth; ++x)
                {
                    const uint32_t srcX0 = std::min(x * 2u, prev.Width - 1u);
                    const uint32_t srcX1 = std::min(x * 2u + 1u, prev.Width - 1u);
                    const uint32_t srcY0 = std::min(y * 2u, prev.Height - 1u);
                    const uint32_t srcY1 = std::min(y * 2u + 1u, prev.Height - 1u);
                    float* dst = &nextRgba[(static_cast<size_t>(y) * nextWidth + x) * 4u];
                    for (uint32_t channel = 0; channel < 4u; ++channel)
                    {
                        const float p00 = prev.Rgba[(static_cast<size_t>(srcY0) * prev.Width + srcX0) * 4u + channel];
                        const float p10 = prev.Rgba[(static_cast<size_t>(srcY0) * prev.Width + srcX1) * 4u + channel];
                        const float p01 = prev.Rgba[(static_cast<size_t>(srcY1) * prev.Width + srcX0) * 4u + channel];
                        const float p11 = prev.Rgba[(static_cast<size_t>(srcY1) * prev.Width + srcX1) * 4u + channel];
                        dst[channel] = 0.25f * (p00 + p10 + p01 + p11);
                    }
                }
            }
            mips.push_back({nextWidth, nextHeight, std::move(nextRgba)});
        }

        auto image = Allocate2D(width, height, TextureFormat::R32G32B32A32_FLOAT,
                                static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst),
                                mipLevels);
        std::vector<BufferHandle> uploads;
        uploads.reserve(mipLevels);
        auto commands = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        commands->Begin();
        commands->Barrier(
            ResourceBarrier::CreateTextureBarrier(image, ResourceState::Undefined, ResourceState::CopyDest, 0u, mipLevels));
        for (uint32_t level = 0; level < mipLevels; ++level)
        {
            const MipData& mip = mips[level];
            const size_t bytes = mip.Rgba.size() * sizeof(float);
            auto upload = m_Device->CreateUploadBuffer(bytes, "HeightFogTests.UploadMip");
            Require(upload.IsValid(), "uploadMip allocation failed");
            m_Device->UpdateBuffer(upload, 0, bytes, mip.Rgba.data());
            uploads.push_back(upload);
            commands->CopyBufferToTextureSubresource(upload, image, level, 0, mip.Width, mip.Height, 0,
                                                     static_cast<size_t>(mip.Width) * 4u * sizeof(float));
        }
        commands->Barrier(ResourceBarrier::CreateTextureBarrier(image, ResourceState::CopyDest,
                                                                ResourceState::ShaderResource, 0u, mipLevels));
        commands->End();
        m_Device->ExecuteCommandLists({commands.get()});
        m_Device->WaitForIdle();
        for (BufferHandle upload : uploads)
            m_Device->DestroyBuffer(upload);
        return image;
    }

    TextureHandle Upload2D(uint32_t width, uint32_t height, const std::vector<float>& rgba)
    {
        auto image = Allocate2D(width, height, TextureFormat::R32G32B32A32_FLOAT,
                                static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst));
        const size_t bytes = rgba.size() * sizeof(float);
        auto upload = m_Device->CreateUploadBuffer(bytes, "HeightFogTests.Upload2D");
        Require(upload.IsValid(), "upload2D allocation failed");
        m_Device->UpdateBuffer(upload, 0, bytes, rgba.data());
        auto commands = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        commands->Begin();
        commands->Barrier(ResourceBarrier::CreateTextureBarrier(image, ResourceState::Undefined, ResourceState::CopyDest));
        commands->CopyBufferToTextureSubresource(upload, image, 0, 0, width, height, 0,
                                                 static_cast<size_t>(width) * 4u * sizeof(float));
        commands->Barrier(
            ResourceBarrier::CreateTextureBarrier(image, ResourceState::CopyDest, ResourceState::ShaderResource));
        commands->End();
        m_Device->ExecuteCommandLists({commands.get()});
        m_Device->WaitForIdle();
        m_Device->DestroyBuffer(upload);
        return image;
    }

    // Drives the production SkyRenderer and SkyRenderNode through RenderPipelineInstance so sky-view
    // LUT baking and horizon ring mean reduction cannot drift from production kernel bindings.
    struct RealSkyBakeSession
    {
        IDevice* Device = nullptr;
        GameEngine::Engine::Renderer::RenderServices Services;
        GameEngine::Engine::Renderer::Pipeline::RenderPipelineNodeRegistry Registry;
        std::unique_ptr<GameEngine::Engine::Renderer::Pipeline::RenderPipelineInstance> Instance;
        std::unique_ptr<RenderGraph::RGResourcePool> Persistent;
        std::unique_ptr<RenderGraph::RGTransientPool> Transient;
        std::unique_ptr<RenderGraph::RGUploadRing> UploadRing;
        std::unique_ptr<RenderGraph::RGFrame> Frame;
        CameraId Camera{};
        ViewId View{};
        uint64_t FrameIndex = 0;

        void Initialize(IDevice* device)
        {
            Device = device;
            Require(Services.Initialize(device), "RenderServices init failed");
            Camera = Services.Views().AllocateCamera("HeightFogSkyBakeCam");
            View = Services.Views().AllocateView("HeightFogSkyBakeView", Camera);
            Services.Views().SetViewRenderLayerMask(View, RenderLayerMask::Default());
            ViewClearConfig clear{};
            clear.clearColor = true;
            clear.clearDepth = true;
            Services.Views().SetViewTargets(View, 0, 0, 0, clear);
            auto& sky = Services.EnsureFeature<GameEngine::Engine::Renderer::SkyRenderFeature>();
            Require(sky.Initialize(device), "SkyRenderFeature init failed");
            GameEngine::Engine::Renderer::Pipeline::Nodes::RegisterEngineNodeTypes(Registry);

            GameEngine::Engine::Renderer::Pipeline::RenderPipelineBlueprint blueprint;
            blueprint.pipelineName = "HeightFogSkyBake";
            blueprint.passes.push_back(
                {"ViewParamsUpload", "ViewParamsUpload", true, true,
                 R"({"id":"ViewParamsUpload","type":"ViewParamsUpload","buffer":"ViewParams"})"});
            blueprint.passes.push_back(
                {"HeightFogParamsUpload", "HeightFogParamsUpload", true, true,
                 R"({"id":"HeightFogParamsUpload","type":"HeightFogParamsUpload","buffer":"HeightFogParams"})"});
            blueprint.passes.push_back(
                {"Sky", "SkyRender", true, true, R"({"id":"Sky","type":"SkyRender","output":"View.Color"})"});
            blueprint.outputs.push_back({"FinalColor", "View.Resolve"});

            Instance = std::make_unique<GameEngine::Engine::Renderer::Pipeline::RenderPipelineInstance>(Services, Registry);
            Instance->SetBlueprint(blueprint);
            Persistent = std::make_unique<RenderGraph::RGResourcePool>(device);
            Transient = std::make_unique<RenderGraph::RGTransientPool>(device);
            UploadRing = std::make_unique<RenderGraph::RGUploadRing>(device, 2, 262144);
            Frame = std::make_unique<RenderGraph::RGFrame>(device, Persistent.get(), Transient.get(), UploadRing.get());
        }

        void Shutdown()
        {
            if (Device)
                Device->WaitForIdle();
            Frame.reset();
            UploadRing.reset();
            Transient.reset();
            Persistent.reset();
            Instance.reset();
            Services.Shutdown();
        }

        TextureHandle BakeAndReadHorizonMean(const SkySettings& settings,
                                             const GameEngine::Engine::Renderer::PostProcessSettings& post,
                                             float altitudeMeters, GameEngine::ColorLinear& outMean)
        {
            const GameEngine::Mathematics::Vector3 eye(0.0f, altitudeMeters, 0.0f);
            const GameEngine::Mathematics::Matrix4x4 viewMat = GameEngine::Mathematics::MakeLookAtLH(
                eye, eye + GameEngine::Mathematics::Vector3(0.0f, 0.0f, 1.0f),
                GameEngine::Mathematics::Vector3(0.0f, 1.0f, 0.0f));
            const GameEngine::Mathematics::Matrix4x4 projMat =
                GameEngine::Mathematics::MakePerspectiveLH_ZO_ReverseZ(GameEngine::Mathematics::ToRadians(60.0f), 1.0f,
                                                                       0.5f, 20000.0f);
            CameraData camera{};
            camera.view = viewMat;
            camera.proj = projMat;
            camera.viewProj = projMat * viewMat;
            camera.cameraPos.x = eye.x;
            camera.cameraPos.y = eye.y;
            camera.cameraPos.z = eye.z;
            Services.Views().SetCameraData(Camera, GameEngine::Tests::TestCameraWithEye(camera), {0.5f, 20000.0f});
            Services.Views().SetViewPostProcessOverride(View, post);

            auto& sky = Services.EnsureFeature<GameEngine::Engine::Renderer::SkyRenderFeature>();
            sky.SetSettings(settings, SkySunState{});

            Frame->BeginFrame(FrameIndex++);
            TextureDesc colorDesc{};
            colorDesc.width = 16;
            colorDesc.height = 16;
            colorDesc.depth = 1;
            colorDesc.mipLevels = 1;
            colorDesc.arrayLayers = 1;
            colorDesc.sampleCount = 1;
            colorDesc.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
            colorDesc.usage = static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource);
            const RenderGraph::RGTexture color = Frame->ImportPersistentTexture("HF.BakeColor", colorDesc);
            TextureDesc depthDesc = colorDesc;
            depthDesc.format = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
            depthDesc.usage = static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource);
            const RenderGraph::RGTexture depth = Frame->ImportPersistentTexture("HF.BakeDepth", depthDesc);

            Services.BeginWorldDrawFrame();
            Services.BuildWorldBatchKeys();
            const std::vector<GameEngine::Engine::Renderer::Pipeline::ViewTargetsRG> targets = {{View, color, depth, {}}};
            const std::vector<ViewDesc> views(Services.Views().GetViews().begin(), Services.Views().GetViews().end());
            Instance->Declare(*Frame, targets, views);
            const RenderGraph::RGBuffer meanImport = Frame->FindBuffer("Sky_Horizon_Mean");
            Require(meanImport.IsValid(), "the frame imported no Sky_Horizon_Mean");
            const BufferHandle meanBuffer = Frame->PhysicalBuffer(meanImport);
            Frame->MarkOutput(color);
            Frame->Execute();
            Device->WaitForIdle();

            Require(meanBuffer.IsValid(), "Sky_Horizon_Mean buffer invalid");
            const BufferHandle readback = Device->CreateReadbackBuffer(sizeof(Pixel), "HeightFogTests.SkyMeanReadback");
            Require(readback.IsValid(), "sky mean readback allocation failed");
            auto commands = Device->CreateCommandList(IDevice::QueueType::Graphics);
            commands->Begin();
            commands->CopyBuffer(meanBuffer, readback, sizeof(Pixel));
            commands->End();
            Device->ExecuteCommandLists({commands.get()});
            Device->WaitForIdle();

            Pixel meanRaw{};
            void* mapped = Device->MapBuffer(readback);
            Require(mapped != nullptr, "sky mean readback map failed");
            std::memcpy(meanRaw.data(), mapped, sizeof(meanRaw));
            Device->UnmapBuffer(readback);
            Device->DestroyBuffer(readback);
            outMean = GameEngine::ColorLinear(meanRaw[0], meanRaw[1], meanRaw[2], meanRaw[3]);

            return settings.environmentTexture.IsValid() ? settings.environmentTexture
                                                         : sky.GetRenderer().GetSkyViewLutTexture();
        }
    };

    RealSkyBakeSession& EnsureSkyBake()
    {
        if (!m_SkyBake)
        {
            m_SkyBake = std::make_unique<RealSkyBakeSession>();
            m_SkyBake->Initialize(m_Device.get());
        }
        return *m_SkyBake;
    }

    static SkySettings ResolveSkySettingsAt(float timeOfDayHours)
    {
        GameEngine::ECS::World world;
        GameEngine::Engine::Renderer::RenderServices services;
        GameEngine::Engine::Renderer::SkyEnvironmentSystem system{&services};
        const GameEngine::ECS::EntityHandle entity = world.CreateEntity();
        GameEngine::Components::SkyEnvironment env{};
        env.TimeOfDayHours = timeOfDayHours;
        world.AddComponentImmediate(entity, env);
        system.Update(world, 0.0f);
        const auto* feature = services.GetFeature<GameEngine::Engine::Renderer::SkyRenderFeature>();
        Require(feature != nullptr && feature->HasActiveSettings(), "sky system produced no settings");
        return feature->GetSettings();
    }

    static GameEngine::Engine::Renderer::PostProcessSettings DefaultSkyHorizonFogPost()
    {
        GameEngine::Engine::Renderer::PostProcessSettings post{};
        post.HeightFogIntensity = 1.0f;
        post.HeightFogDensity = 1.0f;
        post.HeightFogMaxOpacity = 1.0f;
        post.HeightFogDistanceFogEnabled = true;
        post.HeightFogMinDistance = 150.0f;
        post.HeightFogSmoothLength = 150.0f;
        post.HeightFogMaxDistance = 3000.0f;
        post.HeightFogHeightFogEnabled = false;
        post.HeightFogColorMode =
            static_cast<GameEngine::int32>(GameEngine::Components::HeightFogColorMode::SkyHorizon);
        return post;
    }

    // Configures m_View looking straight down at (0, 0, 0) from (0, altitudeMeters, 0) and returns
    // the reverse-Z depth of the flat ground plane at y = 0.
    float ConfigureDownwardView(uint32_t frameSize, float altitudeMeters, float farPlaneMeters, float verticalFovRad)
    {
        const auto viewMatrix = GameEngine::Mathematics::MakeLookAtLH(
            GameEngine::Mathematics::Vector3(0.0f, altitudeMeters, 0.0f),
            GameEngine::Mathematics::Vector3(0.0f, 0.0f, 0.0f),
            GameEngine::Mathematics::Vector3(0.0f, 0.0f, 1.0f));
        const auto projMatrix =
            GameEngine::Mathematics::MakePerspectiveLH_ZO_ReverseZ(verticalFovRad, 1.0f, kNear, farPlaneMeters);
        const auto invProjMatrix = GameEngine::Mathematics::Inverse(projMatrix);
        const auto invViewMatrix = GameEngine::Mathematics::Inverse(viewMatrix);

        ViewParamsUBO view{};
        std::memcpy(view.ge_viewRel, viewMatrix.Data(), sizeof(view.ge_viewRel));
        std::memcpy(view.ge_invViewRel, invViewMatrix.Data(), sizeof(view.ge_invViewRel));
        std::memcpy(view.ge_proj, projMatrix.Data(), sizeof(view.ge_proj));
        std::memcpy(view.ge_invProj, invProjMatrix.Data(), sizeof(view.ge_invProj));
        view.ge_cameraPosRel[1] = altitudeMeters;
        view.ge_cameraPosRel[3] = 1.0f;
        view.ge_renderOrigin[3] = 1024.0f;
        view.ge_viewRanges[0] = kNear;
        view.ge_viewRanges[1] = farPlaneMeters;
        view.ge_screenSize[0] = static_cast<float>(frameSize);
        view.ge_screenSize[1] = static_cast<float>(frameSize);
        view.ge_screenSize[2] = 1.0f / static_cast<float>(frameSize);
        view.ge_screenSize[3] = 1.0f / static_cast<float>(frameSize);
        view.ge_exposureParams[0] = 1.0f;
        m_Device->UpdateBuffer(m_View, 0, sizeof(view), &view);

        const GameEngine::Mathematics::Vector4 groundClip =
            projMatrix.Transform(GameEngine::Mathematics::Vector4(0.0f, 0.0f, altitudeMeters, 1.0f));
        return groundClip.z / groundClip.w;
    }

    TextureHandle BakeSkyAndApplyFog(const SkySettings& sky,
                                     const GameEngine::Engine::Renderer::PostProcessSettings& post,
                                     float altitudeMeters)
    {
        GameEngine::ColorLinear horizonMean{};
        const TextureHandle backdrop = EnsureSkyBake().BakeAndReadHorizonMean(sky, post, altitudeMeters, horizonMean);
        m_Textures["uSkyBackdrop"] = backdrop;
        HeightFogParamsUBO fog{};
        GameEngine::Engine::Renderer::FillHeightFogParamsUBO(post, fog);
        GameEngine::Engine::Renderer::FillHeightFogSkyColor(post, &sky, fog);
        fog.skyHorizonMeanR = horizonMean.r;
        fog.skyHorizonMeanG = horizonMean.g;
        fog.skyHorizonMeanB = horizonMean.b;
        SetFog(fog);
        return backdrop;
    }

    std::unique_ptr<RealSkyBakeSession> m_SkyBake;

    std::vector<Pixel> Render2D(const DrawStep& step, uint32_t width, uint32_t height)
    {
        const Program& program = GetProgram(step, 1);
        const DescriptorSetHandle descriptorSet = BindSet(program);
        const TextureHandle target = Allocate2D(width, height);
        auto commands = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        commands->Begin();
        commands->Barrier(ResourceBarrier::CreateTextureBarrier(target, ResourceState::Undefined, ResourceState::RenderTarget));
        RenderPassDesc renderPass{};
        renderPass.colorTargets[0] = target;
        renderPass.colorTargetCount = 1;
        renderPass.clearColor[0] = true;
        renderPass.clearColorValue[0].a = 1.0f;
        renderPass.colorStoreOp[0] = RenderPassDesc::StoreOp::Store;
        commands->BeginRenderPass(renderPass);
        commands->SetViewport(0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height));
        commands->SetScissor(0, 0, width, height);
        commands->SetPipeline(program.Handle);
        commands->BindDescriptorSet(0, descriptorSet, program.Handle);
        commands->Draw(3, 1);
        commands->EndRenderPass();
        commands->Barrier(ResourceBarrier::CreateTextureBarrier(target, ResourceState::RenderTarget, ResourceState::CopySource));
        const size_t bytes = static_cast<size_t>(width) * height * sizeof(Pixel);
        auto readback = m_Device->CreateReadbackBuffer(bytes, "HeightFogTests.Readback2D");
        Require(readback.IsValid(), "readback2D allocation failed");
        commands->CopyTextureToBuffer(target, readback, width, height, 0, 0, 0, 0);
        commands->End();
        m_Device->ExecuteCommandLists({commands.get()});
        m_Device->WaitForIdle();
        m_Device->DestroyDescriptorSet(descriptorSet);

        std::vector<Pixel> pixels(static_cast<size_t>(width) * height);
        auto* data = m_Device->MapBuffer(readback);
        Require(data != nullptr, "readback2D map failed");
        std::memcpy(pixels.data(), data, bytes);
        m_Device->UnmapBuffer(readback);
        m_Device->DestroyBuffer(readback);
        return pixels;
    }
};

TEST_F(HeightFogRendering, FogThickensRightUpToTheFarPlane)
{
    // A surface shaded in the last metres before the far plane takes its fog like any other: the fog
    // is evaluated where the surface is shaded, so no depth test can take it for sky.
    SetFog(DistanceFog());
    float previous = 0.0f;
    for (float distance : {1500.0f, 1700.0f, 1790.0f, 1795.0f, 1799.0f, 1799.9f})
    {
        const Pixel px = Render({Surface(distance, kRed)});
        const float opacity = px[1];
        EXPECT_GE(opacity, previous - 1e-5f) << "at " << distance;
        EXPECT_NEAR(px[0] + px[1], 1.0f, 1e-4f) << "at " << distance;
        previous = opacity;
    }
    // Optical depth 4 at the far plane leaves 1 - e^-4 of the surface behind the fog.
    EXPECT_GT(previous, 0.97f);
}

TEST_F(HeightFogRendering, ClearedDepthIsSkyAndKeepsTheSceneWithoutSkyFog)
{
    // The sky pass with the sky fill off leaves the sky as it draws it.
    SetFog(DistanceFog());
    const Pixel px = Render({Sky()});
    EXPECT_EQ(px[0], 1.0f);
    EXPECT_EQ(px[1], 0.0f);
    EXPECT_EQ(px[2], 0.0f);
    EXPECT_EQ(px[3], 1.0f);
}

TEST_F(HeightFogRendering, ClearedDepthTakesSkyFogWhenItIsOn)
{
    // A sky fill raised by offset o reads smoothstep(1, 0, o) of its horizon amount. That amount is the opacity
    // of a surface past maxDistance (default distance fog: from 150 m over 150 m, full at 3,000 m).
    HeightFogParamsUBO fog = DistanceFog();
    fog.minDistance = 150.0f;
    fog.smoothLength = 150.0f;
    fog.maxDistance = 3000.0f;
    SetFog(fog);
    const float farSurface = Render({Surface(1.0e6f, kRed)})[1];
    fog.flags |= HeightFogFlagSkyEnabled;
    for (const float offset : {0.25f, 0.5f, 0.75f})
    {
        SCOPED_TRACE("offset " + std::to_string(offset));
        fog.skyHorizonOffset = offset;
        SetFog(fog);
        const Pixel px = Render({Sky()});
        const float skyAmount = (1.0f - offset * offset * (3.0f - 2.0f * offset)) * farSurface;
        EXPECT_NEAR(px[1], skyAmount, 1e-4f);
        EXPECT_NEAR(px[0], 1.0f - skyAmount, 1e-4f);
    }
}

TEST_F(HeightFogRendering, TheSkyAtTheHorizonTakesTheFogOfAFarSurface)
{
    // With distance fog, a surface at or past maxDistance gets the most fog there is. The sky at the
    // horizon takes the same opacity, so a far surface meets the sky with no step: at the engine's
    // default fog and at a thinner one, in the fixed colour and in a sky colour (both green here).
    struct Setting
    {
        const char* Name;
        float Density, MinDistance, SmoothLength, MaxDistance;
    };
    for (const Setting& setting : {Setting{"the default fog", 1.0f, 150.0f, 150.0f, 3000.0f},
                                   Setting{"a thinner fog", 0.7f, 300.0f, 600.0f, 5000.0f}})
    {
        for (const HeightFogColorSource source : {HeightFogColorSource::Fixed, HeightFogColorSource::SkyConstant})
        {
            SCOPED_TRACE(std::string(setting.Name) +
                         (source == HeightFogColorSource::Fixed ? ", fixed colour" : ", sky colour"));
            HeightFogParamsUBO fog = DistanceFog();
            fog.density = setting.Density;
            fog.minDistance = setting.MinDistance;
            fog.smoothLength = setting.SmoothLength;
            fog.maxDistance = setting.MaxDistance;
            fog.flags |= HeightFogFlagSkyEnabled;
            fog.colorSource = static_cast<int32_t>(source);
            fog.skyHorizonColorG = 1.0f;
            SetFog(fog);
            const float sky = Render({Sky()})[1];
            ASSERT_GT(sky, 0.5f) << "the sky fill must be dense at the horizon";
            for (const float distance : {setting.MaxDistance, 1.0e6f})
                EXPECT_NEAR(Render({Surface(distance, kRed)})[1], sky, 1e-4f) << "a surface at " << distance << " m";
        }
    }
}

TEST_F(HeightFogRendering, TheSkyHorizonDepthIsTheSurfaceFogsFarLimit)
{
    // The CPU copy of the distance term gives the opacity that the shader gives a surface far past maxDistance,
    // on each branch: past and inside the smooth length, minDistance past maxDistance, thin fog, maxDistance
    // under 1 m, and no fog (maxDistance 1e8 or infinity). The sky fill at the horizon reads the same opacity.
    struct Setting
    {
        float Density, MinDistance, SmoothLength, MaxDistance;
    };
    for (const Setting& setting :
         {Setting{1.0f, 150.0f, 150.0f, 3000.0f}, Setting{1.0f, 100.0f, 2000.0f, 1500.0f},
          Setting{1.0f, 4000.0f, 150.0f, 3000.0f}, Setting{0.3f, 0.0f, 50.0f, 800.0f}, Setting{1.0f, 0.0f, 1.0f, 0.5f},
          Setting{1.0f, 0.0f, 1.0f, 1.0e8f}, Setting{1.0f, 0.0f, 1.0f, std::numeric_limits<float>::infinity()}})
    {
        SCOPED_TRACE("density " + std::to_string(setting.Density) + ", min " + std::to_string(setting.MinDistance) +
                     ", smooth " + std::to_string(setting.SmoothLength) + ", max " +
                     std::to_string(setting.MaxDistance));
        HeightFogParamsUBO fog = DistanceFog();
        fog.density = setting.Density;
        fog.minDistance = setting.MinDistance;
        fog.smoothLength = setting.SmoothLength;
        fog.maxDistance = setting.MaxDistance;
        SetFog(fog);
        const float shader = Render({Surface(1.0e6f, kRed)})[1];
        const float depth = GameEngine::Engine::Renderer::HeightFogSkyHorizonOpticalDepth(fog);
        EXPECT_TRUE(std::isfinite(depth)) << depth;
        const float cpu = 1.0f - std::exp(-depth);
        EXPECT_NEAR(shader, cpu, 1e-5f);
        fog.flags |= HeightFogFlagSkyEnabled;
        SetFog(fog);
        EXPECT_NEAR(Render({Sky()})[1], cpu, 1e-5f) << "the sky fill at the horizon";
    }

    // With the height term on, the depth along the horizon depends on the eye's height. Then, and with no
    // surface term, the fill keeps 4 density^2: a horizontal ray through the whole fog layer.
    HeightFogParamsUBO fog = DistanceFog();
    fog.density = 0.8f;
    for (const int32_t flags : {static_cast<int32_t>(HeightFogFlagHeightEnabled),
                                HeightFogFlagDistanceEnabled | HeightFogFlagHeightEnabled, 0})
    {
        for (const int32_t layerMode : {0, 1})
        {
            fog.flags = flags;
            fog.layerMode = layerMode;
            EXPECT_FLOAT_EQ(GameEngine::Engine::Renderer::HeightFogSkyHorizonOpticalDepth(fog), 4.0f * 0.8f * 0.8f)
                << "flags " << flags << ", layer mode " << layerMode;
        }
    }

    // FillHeightFogParamsUBO writes the depth into the block that each view uploads. The default fog has the
    // depth 4 x (3,000 - 150 - 75) / 3,000 = 3.7: the opacity of a surface past 3,000 m.
    HeightFogParamsUBO filled{};
    GameEngine::Engine::Renderer::FillHeightFogParamsUBO(DefaultSkyHorizonFogPost(), filled);
    EXPECT_NEAR(1.0f - std::exp(-filled.skyHorizonOpticalDepth), 0.97528f, 1e-5f);
}

TEST_F(HeightFogRendering, IntensityBlendsTheFogTowardTheScene)
{
    // Half the intensity lands halfway between the unfogged colour and the full fog, on a surface and
    // on the sky fill alike. No intensity, or no density, leaves the colour exactly.
    HeightFogParamsUBO fog = DistanceFog();
    fog.flags |= HeightFogFlagSkyEnabled;
    fog.skyHorizonOffset = 0.5f;
    for (const DrawStep& step : {Surface(900.0f, kRed), Sky()})
    {
        SCOPED_TRACE(step.Fragment);
        fog.intensity = 1.0f;
        SetFog(fog);
        const Pixel full = Render({step});
        ASSERT_GT(full[1], 0.1f) << "the full fog must move the pixel for the blend to be measurable";
        fog.intensity = 0.5f;
        SetFog(fog);
        const Pixel half = Render({step});
        for (int channel = 0; channel < 4; ++channel)
            EXPECT_NEAR(half[channel], 0.5f * (kRed[channel] + full[channel]), 1e-4f) << "channel " << channel;
        fog.intensity = 0.0f;
        SetFog(fog);
        EXPECT_EQ(Render({step}), kRed) << "at intensity 0";
        fog.intensity = 1.0f;
        fog.density = 0.0f;
        SetFog(fog);
        EXPECT_EQ(Render({step}), kRed) << "at density 0";
        fog.density = 1.0f;
    }
}

TEST_F(HeightFogRendering, HalfCoveredEdgePixelTakesItsSurfacesFog)
{
    // An anti-aliased silhouette under 4x MSAA: a surface covers samples 2 and 3 of a pixel, and the
    // sky, or a fogged far surface, the other two. The surface's fragment carries its own fog onto the
    // samples it covers and the far side's stays on the others, so the resolved pixel is exactly the
    // average of the two sides' own fog: the coverage-exact edge. A fog applied once per pixel by one
    // depth (sample 0, which lies on the far side here) gives the whole pixel the far side's fog.
    HeightFogParamsUBO fog = DistanceFog();
    fog.minDistance = 150.0f;
    fog.smoothLength = 150.0f;
    fog.flags |= HeightFogFlagSkyEnabled;
    SetFog(fog);

    // The probe triangle covers half the pixel's samples: a surface drawn over the black clear
    // resolves to half of its colour.
    const Pixel half = Render({Surface(60.0f, kRed, Cover::HalfPixel)}, kEdgeSamples);
    ASSERT_NEAR(half[0], 0.5f, 1e-4f) << "the edge probe no longer covers two of the four samples";

    for (const bool againstSky : {true, false})
    {
        SCOPED_TRACE(againstSky ? "against the sky" : "against a fogged far surface");
        const DrawStep far = againstSky ? Sky() : Surface(1500.0f, kBlue);
        for (float nearDistance : {60.0f, 400.0f})
        {
            SCOPED_TRACE("surface at " + std::to_string(nearDistance) + " m");
            const Pixel farAlone = Render({far});
            const Pixel nearAlone = Render({Surface(nearDistance, kRed)});
            ASSERT_GT(std::abs(farAlone[1] - nearAlone[1]), 0.05f)
                << "the two sides take the same fog, so the fixture cannot tell the rules apart";
            const Pixel edge = Render({far, Surface(nearDistance, kRed, Cover::HalfPixel)}, kEdgeSamples);
            Pixel exact{};
            for (int c = 0; c < 4; ++c)
                exact[c] = 0.5f * (farAlone[c] + nearAlone[c]);
            ExpectPixelNear(edge, exact, 1e-4f, "the edge pixel");
        }
    }
}

TEST_F(HeightFogRendering, BlendedSurfaceInFrontOfAFarSurfaceKeepsItsOwnFog)
{
    // A straight-alpha quad 4 m away in front of a surface 1,500 m away, blended over it as the
    // transparent passes blend: the quad takes the fog of 4 m, almost none, and the far surface its
    // own. A fog applied to the pixel by the far surface's depth fogs the quad as the far surface.
    const Pixel quad{1.0f, 0.0f, 0.0f, 0.5f};
    const auto blendQuad = [&](float intensity, Pixel& farOut)
    {
        HeightFogParamsUBO fog = DistanceFog();
        fog.intensity = intensity;
        SetFog(fog);
        farOut = Render({Surface(1500.0f, kBlue)});
        return Render({Surface(1500.0f, kBlue), Surface(4.0f, quad, Cover::Fullscreen, "forward_fog_probe", true)});
    };
    Pixel far{}, farOff{};
    const Pixel blended = blendQuad(1.0f, far);
    const Pixel quadAlone = Render({Surface(4.0f, quad)});
    for (int c = 0; c < 3; ++c)
        EXPECT_NEAR(blended[c], quadAlone[c] * quad[3] + far[c] * (1.0f - quad[3]), 1e-4f) << "channel " << c;
    // The quad's red excess over the far surface stays within 5 percent of the unfogged quad's.
    const Pixel blendedOff = blendQuad(0.0f, farOff);
    const float excessOff = blendedOff[0] - farOff[0];
    const float excessOn = blended[0] - far[0];
    ASSERT_GT(excessOff, 0.4f);
    EXPECT_GT(excessOn / excessOff, 0.95f) << "the quad keeps " << 100.0f * excessOn / excessOff << " percent";
}

TEST_F(HeightFogRendering, EveryBlendFadesItsSurfaceTowardItsIdentity)
{
    // At 900 m the fog has transmittance T and in-scatter S, read from an opaque surface of the colour
    // and of black. Each blend keyword fades the surface toward the colour that leaves what is behind
    // it unchanged: straight alpha c T + S, premultiplied c T + S a, additive c T, multiply
    // mix(1, c, T), and a blend with no identity colour keeps c.
    SetFog(DistanceFog());
    const Pixel color{0.9f, 0.35f, 0.1f, 0.4f};
    const Pixel opaque = Render({Surface(900.0f, color)});
    const Pixel inScatter = Render({Surface(900.0f, {0.0f, 0.0f, 0.0f, 0.4f})});
    const float transmittance = (opaque[0] - inScatter[0]) / color[0];
    ASSERT_GT(transmittance, 0.05f);
    ASSERT_LT(transmittance, 0.95f);
    Pixel premultiplied{}, additive{}, multiply{};
    for (int c = 0; c < 3; ++c)
    {
        premultiplied[c] = color[c] * transmittance + inScatter[c] * color[3];
        additive[c] = color[c] * transmittance;
        multiply[c] = 1.0f + (color[c] - 1.0f) * transmittance;
    }
    ExpectPixelNear(Render({Surface(900.0f, color, Cover::Fullscreen, "forward_fog_probe_premultiplied")}),
                    premultiplied, 1e-4f, "premultiplied");
    ExpectPixelNear(Render({Surface(900.0f, color, Cover::Fullscreen, "forward_fog_probe_additive")}), additive,
                    1e-4f, "additive");
    ExpectPixelNear(Render({Surface(900.0f, color, Cover::Fullscreen, "forward_fog_probe_multiply")}), multiply,
                    1e-4f, "multiply");
    ExpectPixelNear(Render({Surface(900.0f, color, Cover::Fullscreen, "forward_fog_probe_unfogged")}), color, 1e-6f,
                    "no identity colour");
}

TEST_F(HeightFogRendering, ABlendedSurfaceBeyondTheCloudsTakesTheirTransmittance)
{
    // The late transparents draw after the clouds composite. A blended surface nearer than the clouds'
    // mean distance at its pixel is drawn over them unchanged; one beyond it takes the clouds'
    // transmittance as its blend composites it: straight alpha on its alpha, additive on its colour.
    HeightFogParamsUBO off = DistanceFog();
    off.intensity = 0.0f;
    SetFog(off);
    constexpr float kCloudTransmittance = 0.3f;
    constexpr float kCloudDistance = 500.0f;
    m_Textures["ge_volumetricClouds"] = Upload({0.0f, kCloudTransmittance, kCloudDistance, 0.0f});
    const Pixel sprite{0.8f, 0.4f, 0.2f, 0.5f};
    const Pixel near = Render({Surface(400.0f, sprite, Cover::Fullscreen, "forward_fog_probe_clouds")});
    ExpectPixelNear(near, sprite, 1e-6f, "in front of the clouds");
    EXPECT_FLOAT_EQ(near[3], sprite[3]);
    const Pixel far = Render({Surface(800.0f, sprite, Cover::Fullscreen, "forward_fog_probe_clouds")});
    ExpectPixelNear(far, sprite, 1e-6f, "the colour of a straight-alpha surface beyond the clouds");
    EXPECT_NEAR(far[3], sprite[3] * kCloudTransmittance, 1e-6f);
    const Pixel farAdditive = Render({Surface(800.0f, sprite, Cover::Fullscreen, "forward_fog_probe_clouds_additive")});
    ExpectPixelNear(farAdditive,
                    {sprite[0] * kCloudTransmittance, sprite[1] * kCloudTransmittance, sprite[2] * kCloudTransmittance, 1},
                    1e-6f, "an additive surface beyond the clouds");
}

TEST_F(HeightFogRendering, GlassBeyondTheCloudsKeepsTheLoadedPixelByTheShareTheyHide)
{
    // Glass draws after the clouds composite and writes its pixel whole. Nearer than the clouds' mean distance
    // it is drawn over them unchanged; beyond it the pixel keeps the color it was loaded with (the scene with
    // the clouds over it) by the share that the clouds hide.
    HeightFogParamsUBO off = DistanceFog();
    off.intensity = 0.0f;
    SetFog(off);
    constexpr float kCloudTransmittance = 0.3f;
    constexpr float kCloudDistance = 500.0f;
    m_Textures["ge_volumetricClouds"] = Upload({0.0f, kCloudTransmittance, kCloudDistance, 0.0f});
    const Pixel glass{0.8f, 0.4f, 0.2f, 1.0f};
    const Pixel loaded{0.1f, 0.2f, 0.3f, 1.0f};
    const Pixel near = Render({Surface(400.0f, glass, Cover::Fullscreen, "forward_fog_probe_clouds_glass")});
    ExpectPixelNear(near, glass, 1e-6f, "glass in front of the clouds");
    const Pixel far = Render({Surface(800.0f, glass, Cover::Fullscreen, "forward_fog_probe_clouds_glass")});
    Pixel behind{};
    for (int c = 0; c < 3; ++c)
        behind[c] = loaded[c] + (glass[c] - loaded[c]) * kCloudTransmittance;
    ExpectPixelNear(far, behind, 1e-6f, "glass beyond the clouds");
}

struct NadirRingMetrics
{
    float MeanLuminance = 0.0f;
    float RelativeSpread = 0.0f;
};

float RadiusForBelowHorizonDeg(float focalPixels, float belowHorizonDeg)
{
    const float fromNadirRad = GameEngine::Mathematics::ToRadians(90.0f - belowHorizonDeg);
    return focalPixels * std::tan(fromNadirRad);
}

// Samples a ring of pixels around the image center (nadir) and returns its mean luminance and
// peak-to-peak azimuthal spread relative to that mean.
NadirRingMetrics MeasureNadirRing(const std::vector<Pixel>& pixels, uint32_t imageSize, float radiusPixels)
{
    constexpr int kRingSamples = 128;
    const float centerCoordinate = 0.5f * static_cast<float>(imageSize) - 0.5f;
    const int maxIndex = static_cast<int>(imageSize - 1u);
    float minLuminance = 1e30f;
    float maxLuminance = -1e30f;
    double sumLuminance = 0.0;
    for (int sampleIndex = 0; sampleIndex < kRingSamples; ++sampleIndex)
    {
        const float angle =
            2.0f * std::numbers::pi_v<float> * static_cast<float>(sampleIndex) / static_cast<float>(kRingSamples);
        const int pixelX =
            std::clamp(static_cast<int>(std::lround(centerCoordinate + radiusPixels * std::cos(angle))), 0, maxIndex);
        const int pixelY =
            std::clamp(static_cast<int>(std::lround(centerCoordinate + radiusPixels * std::sin(angle))), 0, maxIndex);
        const Pixel& pixel = pixels[static_cast<size_t>(pixelY) * imageSize + static_cast<size_t>(pixelX)];
        for (float channel : pixel)
            Require(std::isfinite(channel), "nonfinite nadir frame output");
        const float luminance =
            GameEngine::ColorUtils::LinearRec709Luminance(GameEngine::ColorLinear(pixel[0], pixel[1], pixel[2], pixel[3]));
        minLuminance = std::min(minLuminance, luminance);
        maxLuminance = std::max(maxLuminance, luminance);
        sumLuminance += luminance;
    }
    const float meanLuminance = static_cast<float>(sumLuminance / static_cast<double>(kRingSamples));
    const float relativeSpread = (maxLuminance - minLuminance) / std::max(meanLuminance, 1e-12f);
    return {meanLuminance, relativeSpread};
}

std::vector<float> MakeUniformRgbaImage(uint32_t imageSize, const GameEngine::ColorLinear& color)
{
    const size_t pixelCount = static_cast<size_t>(imageSize) * imageSize;
    std::vector<float> imageData(pixelCount * 4u);
    for (size_t pixelIndex = 0; pixelIndex < pixelCount; ++pixelIndex)
    {
        imageData[pixelIndex * 4u + 0u] = color.r;
        imageData[pixelIndex * 4u + 1u] = color.g;
        imageData[pixelIndex * 4u + 2u] = color.b;
        imageData[pixelIndex * 4u + 3u] = color.a;
    }
    return imageData;
}

TEST_F(HeightFogRendering, GroundStraightBelowHighCameraHasNoNadirPinwheel)
{
    // A camera 10 km above a flat ground plane looking straight down puts the nadir at the image
    // center. Sky Horizon fog must converge to the horizon ring's azimuthal mean around the nadir
    // so the ground below the camera shows no radial pattern.
    constexpr uint32_t kFrameSize = 256u;
    constexpr float kAltitudeMeters = 10000.0f;
    constexpr float kFarPlaneMeters = 20000.0f;
    constexpr float kGroundAlbedo = 0.2f;
    constexpr float kInnerRingRadius = 4.0f;
    constexpr float kMidRingRadius = 16.0f;
    constexpr float kOuterRingRadius = 48.0f;

    const float groundDepth =
        ConfigureDownwardView(kFrameSize, kAltitudeMeters, kFarPlaneMeters, GameEngine::Mathematics::ToRadians(60.0f));
    ASSERT_GT(groundDepth, 0.0f);
    ASSERT_LT(groundDepth, 1.0f);

    const TextureHandle litGround = Upload2D(
        kFrameSize, kFrameSize,
        MakeUniformRgbaImage(kFrameSize, GameEngine::ColorLinear(kGroundAlbedo, kGroundAlbedo, kGroundAlbedo, 1.0f)));
    const TextureHandle darkGround =
        Upload2D(kFrameSize, kFrameSize, MakeUniformRgbaImage(kFrameSize, GameEngine::ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)));
    m_Textures["uSceneColor"] = litGround;
    m_Textures["uDepth"] =
        Upload2D(kFrameSize, kFrameSize, MakeUniformRgbaImage(kFrameSize, GameEngine::ColorLinear(groundDepth, 0.0f, 0.0f, 1.0f)));

    const GameEngine::Engine::Renderer::PostProcessSettings defaultPost = DefaultSkyHorizonFogPost();

    struct SkyTimeCase
    {
        const char* Name;
        float TimeOfDayHours;
        bool UseDarkGround;
        float MaxSpreadInner;
        float MaxSpreadMid;
        float MaxSpreadOuter;
    };
    const std::array<SkyTimeCase, 3> skyCases{{
        {"day_10h", 10.0f, false, 0.02f, 0.05f, 0.05f},
        {"sunset_17_5h", 17.5f, false, 0.02f, 0.05f, 0.05f},
        {"night_22h", 22.0f, true, 0.06f, 0.06f, 0.06f},
    }};
    for (const SkyTimeCase& skyCase : skyCases)
    {
        m_Textures["uSceneColor"] = skyCase.UseDarkGround ? darkGround : litGround;
        const SkySettings sky = ResolveSkySettingsAt(skyCase.TimeOfDayHours);
        (void)BakeSkyAndApplyFog(sky, defaultPost, kAltitudeMeters);

        const std::vector<Pixel> frame = Render2D({"height_fog_pixel_probe"}, kFrameSize, kFrameSize);
        const NadirRingMetrics innerRing = MeasureNadirRing(frame, kFrameSize, kInnerRingRadius);
        const NadirRingMetrics midRing = MeasureNadirRing(frame, kFrameSize, kMidRingRadius);
        const NadirRingMetrics outerRing = MeasureNadirRing(frame, kFrameSize, kOuterRingRadius);
        EXPECT_GT(innerRing.MeanLuminance, 0.0f) << skyCase.Name << " nadir fog collapsed to black";
        EXPECT_LT(innerRing.RelativeSpread, skyCase.MaxSpreadInner) << skyCase.Name << " at r=4px around nadir";
        EXPECT_LT(midRing.RelativeSpread, skyCase.MaxSpreadMid) << skyCase.Name << " at r=16px around nadir";
        EXPECT_LT(outerRing.RelativeSpread, skyCase.MaxSpreadOuter) << skyCase.Name << " at r=48px around nadir";
    }

    // Fog OFF over uniform ground stays completely flat.
    m_Textures["uSceneColor"] = litGround;
    {
        HeightFogParamsUBO fog{};
        GameEngine::Engine::Renderer::FillHeightFogParamsUBO(defaultPost, fog);
        fog.intensity = 0.0f;
        SetFog(fog);
        const std::vector<Pixel> frame = Render2D({"height_fog_pixel_probe"}, kFrameSize, kFrameSize);
        const NadirRingMetrics innerRing = MeasureNadirRing(frame, kFrameSize, kInnerRingRadius);
        EXPECT_NEAR(innerRing.MeanLuminance, kGroundAlbedo, 1e-4f);
        EXPECT_LT(innerRing.RelativeSpread, 1e-5f);
    }

    // HDRI skybox with strong 6-lobe azimuthal variation along the horizon row.
    {
        constexpr uint32_t kHdriWidth = 256u;
        constexpr uint32_t kHdriHeight = 64u;
        std::vector<float> hdriTexels(static_cast<size_t>(kHdriWidth) * kHdriHeight * 4u);
        for (uint32_t row = 0; row < kHdriHeight; ++row)
        {
            for (uint32_t column = 0; column < kHdriWidth; ++column)
            {
                const float azimuth = 2.0f * std::numbers::pi_v<float> * (static_cast<float>(column) + 0.5f) /
                                      static_cast<float>(kHdriWidth);
                const float lobes = 0.55f + 0.45f * std::cos(6.0f * azimuth);
                const float warm = 0.5f + 0.5f * std::cos(azimuth);
                float* texel = &hdriTexels[(static_cast<size_t>(row) * kHdriWidth + column) * 4u];
                texel[0] = lobes * (0.4f + 0.8f * warm);
                texel[1] = lobes * (0.4f + 0.4f * warm);
                texel[2] = lobes * (0.9f - 0.5f * warm);
                texel[3] = 1.0f;
            }
        }
        const TextureHandle hdriTexture = Upload2D(kHdriWidth, kHdriHeight, hdriTexels);
        SkySettings hdriSky{};
        hdriSky.environmentTexture = hdriTexture;
        hdriSky.hdriIntensity = 1.0f;
        (void)BakeSkyAndApplyFog(hdriSky, defaultPost, kAltitudeMeters);

        const std::vector<Pixel> frame = Render2D({"height_fog_pixel_probe"}, kFrameSize, kFrameSize);
        const NadirRingMetrics innerRing = MeasureNadirRing(frame, kFrameSize, kInnerRingRadius);
        const NadirRingMetrics midRing = MeasureNadirRing(frame, kFrameSize, kMidRingRadius);
        const NadirRingMetrics outerRing = MeasureNadirRing(frame, kFrameSize, kOuterRingRadius);
        EXPECT_GT(innerRing.MeanLuminance, 0.25f) << "hdri_6lobe nadir fog lost horizon mean brightness";
        EXPECT_LT(innerRing.RelativeSpread, 0.02f) << "hdri_6lobe at r=4px around nadir";
        EXPECT_LT(midRing.RelativeSpread, 0.05f) << "hdri_6lobe at r=16px around nadir";
        EXPECT_LT(outerRing.RelativeSpread, 0.05f) << "hdri_6lobe at r=48px around nadir";
    }
}

TEST_F(HeightFogRendering, HdriNadirFogReadsHorizonBandWithoutSkyOrGroundMipBleed)
{
    // A 512x256 HDRI with a full mip chain: horizon rows [120, 136) (exact +/-5.625 deg band covered
    // by mip 3 = 64x32, the horizon tap's LOD) carry warm horizon radiance with azimuthal variation,
    // while sky rows above are bright white (12.0) and ground rows below are black (0.0). At the
    // nadir, the fog color must equal the mean of the horizon row at the horizon tap's LOD, with no
    // contamination from sky/ground rows pulled in by a coarser mip.
    constexpr uint32_t kFrameSize = 64u;
    constexpr uint32_t kHdriWidth = 512u;
    constexpr uint32_t kHdriHeight = 256u;
    constexpr float kAltitudeMeters = 10000.0f;
    constexpr float kFarPlaneMeters = 20000.0f;
    constexpr float kHorizonMeanR = 0.50f;
    constexpr float kHorizonMeanG = 0.30f;
    constexpr float kHorizonMeanB = 0.10f;

    const float groundDepth =
        ConfigureDownwardView(kFrameSize, kAltitudeMeters, kFarPlaneMeters, GameEngine::Mathematics::ToRadians(60.0f));
    m_Textures["uSceneColor"] =
        Upload2D(kFrameSize, kFrameSize, MakeUniformRgbaImage(kFrameSize, GameEngine::ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)));
    m_Textures["uDepth"] =
        Upload2D(kFrameSize, kFrameSize, MakeUniformRgbaImage(kFrameSize, GameEngine::ColorLinear(groundDepth, 0.0f, 0.0f, 1.0f)));

    std::vector<float> hdri(static_cast<size_t>(kHdriWidth) * kHdriHeight * 4u, 0.0f);
    for (uint32_t row = 0; row < kHdriHeight; ++row)
    {
        for (uint32_t column = 0; column < kHdriWidth; ++column)
        {
            float* texel = &hdri[(static_cast<size_t>(row) * kHdriWidth + column) * 4u];
            if (row < 120u)
            {
                texel[0] = 12.0f;
                texel[1] = 12.0f;
                texel[2] = 12.0f;
            }
            else if (row < 136u)
            {
                const float azimuth = 2.0f * std::numbers::pi_v<float> * (static_cast<float>(column) + 0.5f) /
                                      static_cast<float>(kHdriWidth);
                const float modulation = 1.0f + 0.6f * std::cos(azimuth);
                texel[0] = kHorizonMeanR * modulation;
                texel[1] = kHorizonMeanG * modulation;
                texel[2] = kHorizonMeanB * modulation;
            }
            else
            {
                texel[0] = 0.0f;
                texel[1] = 0.0f;
                texel[2] = 0.0f;
            }
            texel[3] = 1.0f;
        }
    }
    const TextureHandle hdriTexture = Upload2DWithMipChain(kHdriWidth, kHdriHeight, hdri);

    const GameEngine::Engine::Renderer::PostProcessSettings post = DefaultSkyHorizonFogPost();
    SkySettings hdriSky{};
    hdriSky.environmentTexture = hdriTexture;
    hdriSky.hdriIntensity = 1.0f;
    (void)BakeSkyAndApplyFog(hdriSky, post, kAltitudeMeters);

    const std::vector<Pixel> frame = Render2D({"height_fog_pixel_probe"}, kFrameSize, kFrameSize);
    const Pixel& center = frame[(kFrameSize / 2u) * kFrameSize + (kFrameSize / 2u)];
    const float fogOpacity = 1.0f - std::exp(-4.0f * (3000.0f - 150.0f - 75.0f) / 3000.0f);
    EXPECT_NEAR(center[0] / fogOpacity, kHorizonMeanR, 0.02f) << "nadir R contaminated by sky/ground mips";
    EXPECT_NEAR(center[1] / fogOpacity, kHorizonMeanG, 0.02f) << "nadir G contaminated by sky/ground mips";
    EXPECT_NEAR(center[2] / fogOpacity, kHorizonMeanB, 0.02f) << "nadir B contaminated by sky/ground mips";
}

TEST_F(HeightFogRendering, SunAzimuthSweepDoesNotPulseSteepSkyHorizonFog)
{
    // Sweeping the sun azimuth across a 22.5 degree sector (the spacing of a coarse 16-tap ring)
    // must leave the steep-view horizon ring mean steady, both on a narrow synthetic solar Mie lobe
    // and on the real sunset physical atmosphere baked through SkyRenderer.
    constexpr uint32_t kFrameSize = 32u;
    constexpr uint32_t kLutWidth = 256u;
    constexpr uint32_t kLutHeight = 32u;
    constexpr float kAltitudeMeters = 10000.0f;
    constexpr float kFarPlaneMeters = 20000.0f;
    constexpr int kAzimuthSteps = 16;

    const float groundDepth =
        ConfigureDownwardView(kFrameSize, kAltitudeMeters, kFarPlaneMeters, GameEngine::Mathematics::ToRadians(60.0f));
    m_Textures["uSceneColor"] =
        Upload2D(kFrameSize, kFrameSize, MakeUniformRgbaImage(kFrameSize, GameEngine::ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)));
    m_Textures["uDepth"] =
        Upload2D(kFrameSize, kFrameSize, MakeUniformRgbaImage(kFrameSize, GameEngine::ColorLinear(groundDepth, 0.0f, 0.0f, 1.0f)));
    const GameEngine::Engine::Renderer::PostProcessSettings post = DefaultSkyHorizonFogPost();

    // Case 1: Narrow solar Mie forward lobe on a 256-wide horizon row (1 mip -> lod 0).
    {
        constexpr float kLobeSigmaRad = GameEngine::Mathematics::ToRadians(4.5f);
        float minLum = 1e30f;
        float maxLum = -1e30f;
        double sumLum = 0.0;
        for (int step = 0; step < kAzimuthSteps; ++step)
        {
            const float sunAzimuth =
                GameEngine::Mathematics::ToRadians(22.5f * static_cast<float>(step) / static_cast<float>(kAzimuthSteps));
            std::vector<float> lut(static_cast<size_t>(kLutWidth) * kLutHeight * 4u, 0.0f);
            for (uint32_t row = 0; row < kLutHeight; ++row)
            {
                for (uint32_t column = 0; column < kLutWidth; ++column)
                {
                    const float azimuth = 2.0f * std::numbers::pi_v<float> *
                                          ((static_cast<float>(column) + 0.5f) / static_cast<float>(kLutWidth) - 0.5f);
                    const float delta = GameEngine::Mathematics::SignedAngleDifference(sunAzimuth, azimuth);
                    const float lobe = std::exp(-0.5f * (delta / kLobeSigmaRad) * (delta / kLobeSigmaRad));
                    float* texel = &lut[(static_cast<size_t>(row) * kLutWidth + column) * 4u];
                    texel[0] = 0.35f + 10.0f * lobe;
                    texel[1] = 0.40f + 7.0f * lobe;
                    texel[2] = 0.55f + 3.0f * lobe;
                    texel[3] = 1.0f;
                }
            }
            const TextureHandle lobeTexture = Upload2D(kLutWidth, kLutHeight, lut);
            SkySettings lobeSky{};
            lobeSky.environmentTexture = lobeTexture;
            lobeSky.hdriIntensity = 1.0f;
            (void)BakeSkyAndApplyFog(lobeSky, post, kAltitudeMeters);

            const std::vector<Pixel> frame = Render2D({"height_fog_pixel_probe"}, kFrameSize, kFrameSize);
            const Pixel& center = frame[(kFrameSize / 2u) * kFrameSize + (kFrameSize / 2u)];
            const float lum = GameEngine::ColorUtils::LinearRec709Luminance(
                GameEngine::ColorLinear(center[0], center[1], center[2], center[3]));
            minLum = std::min(minLum, lum);
            maxLum = std::max(maxLum, lum);
            sumLum += lum;
        }
        const float meanLum = static_cast<float>(sumLum / static_cast<double>(kAzimuthSteps));
        const float relPulse = (maxLum - minLum) / std::max(meanLum, 1e-6f);
        EXPECT_LT(relPulse, 0.005f) << "sharp-lobe steep-view fog pulsed by " << (100.0f * relPulse) << "%";
    }

    // Case 2: Real physical sunset atmosphere (17:30) with sun azimuth swept across 22.5 degrees.
    {
        const SkySettings baseSunset = ResolveSkySettingsAt(17.5f);
        const GameEngine::Mathematics::Vector3 baseSun = baseSunset.scatteringSunDir;
        float minLum = 1e30f;
        float maxLum = -1e30f;
        double sumLum = 0.0;
        for (int step = 0; step < kAzimuthSteps; ++step)
        {
            const float yaw =
                GameEngine::Mathematics::ToRadians(22.5f * static_cast<float>(step) / static_cast<float>(kAzimuthSteps));
            const float cosYaw = std::cos(yaw);
            const float sinYaw = std::sin(yaw);
            SkySettings rotated = baseSunset;
            rotated.scatteringSunDir = GameEngine::Mathematics::Vector3(
                cosYaw * baseSun.x - sinYaw * baseSun.z, baseSun.y, sinYaw * baseSun.x + cosYaw * baseSun.z);
            (void)BakeSkyAndApplyFog(rotated, post, kAltitudeMeters);

            const std::vector<Pixel> frame = Render2D({"height_fog_pixel_probe"}, kFrameSize, kFrameSize);
            const Pixel& center = frame[(kFrameSize / 2u) * kFrameSize + (kFrameSize / 2u)];
            const float lum = GameEngine::ColorUtils::LinearRec709Luminance(
                GameEngine::ColorLinear(center[0], center[1], center[2], center[3]));
            minLum = std::min(minLum, lum);
            maxLum = std::max(maxLum, lum);
            sumLum += lum;
        }
        const float meanLum = static_cast<float>(sumLum / static_cast<double>(kAzimuthSteps));
        const float relPulse = (maxLum - minLum) / std::max(meanLum, 1e-6f);
        EXPECT_GT(meanLum, 0.0f);
        EXPECT_LT(relPulse, 0.005f) << "physical sunset steep-view fog pulsed by " << (100.0f * relPulse) << "%";
    }
}

TEST_F(HeightFogRendering, BlendBandRingsFadeSmoothlyInRenderedDownwardFrame)
{
    // Wide 130-degree downward view of the sunset sky: rings from 30 degrees below the horizon
    // through the blend band (48, 55, 65 degrees) and across both boundaries (|y| = 0.65 and 0.95)
    // must attenuate azimuthal spread by (1 - poleBlend) without jumping in ring mean.
    constexpr uint32_t kFrameSize = 256u;
    constexpr float kAltitudeMeters = 10000.0f;
    constexpr float kFarPlaneMeters = 20000.0f;
    constexpr float kFovYRad = GameEngine::Mathematics::ToRadians(130.0f);
    const float focalPixels = (0.5f * static_cast<float>(kFrameSize)) / std::tan(0.5f * kFovYRad);

    const float groundDepth = ConfigureDownwardView(kFrameSize, kAltitudeMeters, kFarPlaneMeters, kFovYRad);
    m_Textures["uSceneColor"] =
        Upload2D(kFrameSize, kFrameSize, MakeUniformRgbaImage(kFrameSize, GameEngine::ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)));
    m_Textures["uDepth"] =
        Upload2D(kFrameSize, kFrameSize, MakeUniformRgbaImage(kFrameSize, GameEngine::ColorLinear(groundDepth, 0.0f, 0.0f, 1.0f)));

    const SkySettings sunset = ResolveSkySettingsAt(17.5f);
    (void)BakeSkyAndApplyFog(sunset, DefaultSkyHorizonFogPost(), kAltitudeMeters);
    const std::vector<Pixel> frame = Render2D({"height_fog_pixel_probe"}, kFrameSize, kFrameSize);

    // 30 degrees below the horizon (|y| = 0.50, poleBlend = 0): full unblended azimuthal spread.
    const NadirRingMetrics ref30 = MeasureNadirRing(frame, kFrameSize, RadiusForBelowHorizonDeg(focalPixels, 30.0f));
    ASSERT_GT(ref30.RelativeSpread, 0.5f) << "sunset at 30 deg below horizon must carry strong azimuthal contrast";

    // Inside the blend band: spread shrinks proportionally to (1 - poleBlend).
    for (const float belowDeg : {48.0f, 55.0f, 65.0f})
    {
        const float absY = std::sin(GameEngine::Mathematics::ToRadians(belowDeg));
        const float poleBlend = GameEngine::Math::SmoothStep(0.65f, 0.95f, absY);
        const NadirRingMetrics ring = MeasureNadirRing(frame, kFrameSize, RadiusForBelowHorizonDeg(focalPixels, belowDeg));
        const float expectedSpread = (1.0f - poleBlend) * ref30.RelativeSpread;
        EXPECT_LE(ring.RelativeSpread, expectedSpread + 0.04f) << "below-horizon " << belowDeg << " deg";
        EXPECT_GE(ring.RelativeSpread, std::max(0.0f, expectedSpread - 0.06f)) << "below-horizon " << belowDeg << " deg";
    }

    // No ring-mean jump across |y| = 0.65 (40.54 deg) or |y| = 0.95 (71.81 deg).
    const NadirRingMetrics belowFadeStart =
        MeasureNadirRing(frame, kFrameSize, RadiusForBelowHorizonDeg(focalPixels, 40.0f));
    const NadirRingMetrics aboveFadeStart =
        MeasureNadirRing(frame, kFrameSize, RadiusForBelowHorizonDeg(focalPixels, 41.2f));
    EXPECT_NEAR(aboveFadeStart.MeanLuminance, belowFadeStart.MeanLuminance, 0.01f * belowFadeStart.MeanLuminance);

    const NadirRingMetrics belowFadeEnd =
        MeasureNadirRing(frame, kFrameSize, RadiusForBelowHorizonDeg(focalPixels, 71.0f));
    const NadirRingMetrics aboveFadeEnd =
        MeasureNadirRing(frame, kFrameSize, RadiusForBelowHorizonDeg(focalPixels, 72.6f));
    EXPECT_NEAR(aboveFadeEnd.MeanLuminance, belowFadeEnd.MeanLuminance, 0.01f * belowFadeEnd.MeanLuminance);

    // Pure-mean cap at 75 degrees below the horizon (|y| = 0.966 >= 0.95).
    const NadirRingMetrics cap75 = MeasureNadirRing(frame, kFrameSize, RadiusForBelowHorizonDeg(focalPixels, 75.0f));
    EXPECT_LT(cap75.RelativeSpread, 0.01f) << "at 75 deg below horizon inside pure-mean cap";
}

TEST_F(HeightFogRendering, HorizonMeanResistsBrightSunSpikeAndPreservesUniformRing)
{
    // Steep Sky Horizon fog uses a robust horizon ring mean so a small bright sun region cannot
    // pull nadir fog brighter than the middle half [Q1, Q3] of horizon directions, while keeping
    // nearly uniform rings and the physical sunset sky centered on the horizon's middle half.
    constexpr float kAltitudeMeters = 10000.0f;
    constexpr float kFarPlaneMeters = 20000.0f;
    const float fogOpacity = 1.0f - std::exp(-4.0f * (3000.0f - 150.0f - 75.0f) / 3000.0f);
    const GameEngine::Engine::Renderer::PostProcessSettings post = DefaultSkyHorizonFogPost();

    // Case 1: One-color horizon ring (95.3%) with a 500x brighter sun on 3/64 (4.69%) of the ring
    // centered near u = 0.5 (inside the middle half of compass indices) in a full-mip 512x256 HDRI.
    // The middle half of ring directions by luminance spans [baseLum, baseLum].
    {
        constexpr uint32_t kFrameSize = 64u;
        constexpr uint32_t kHdriWidth = 512u;
        constexpr uint32_t kHdriHeight = 256u;
        constexpr uint32_t kSunStartColumn = 248u; // 3 of 64 mip-3 columns centered near u = 0.5 (4.69% of ring)
        constexpr uint32_t kSunEndColumn = 272u;
        constexpr float kSunMultiplier = 500.0f;
        const GameEngine::ColorLinear baseColor(0.24f, 0.32f, 0.44f, 1.0f);
        const float baseLuminance = GameEngine::ColorUtils::LinearRec709Luminance(baseColor);

        const float groundDepth =
            ConfigureDownwardView(kFrameSize, kAltitudeMeters, kFarPlaneMeters, GameEngine::Mathematics::ToRadians(60.0f));
        m_Textures["uSceneColor"] =
            Upload2D(kFrameSize, kFrameSize, MakeUniformRgbaImage(kFrameSize, GameEngine::ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)));
        m_Textures["uDepth"] =
            Upload2D(kFrameSize, kFrameSize, MakeUniformRgbaImage(kFrameSize, GameEngine::ColorLinear(groundDepth, 0.0f, 0.0f, 1.0f)));

        std::vector<float> hdri(static_cast<size_t>(kHdriWidth) * kHdriHeight * 4u, 0.0f);
        for (uint32_t row = 0; row < kHdriHeight; ++row)
        {
            for (uint32_t column = 0; column < kHdriWidth; ++column)
            {
                const bool isSunColumn = column >= kSunStartColumn && column < kSunEndColumn;
                const float scale = isSunColumn ? kSunMultiplier : 1.0f;
                float* texel = &hdri[(static_cast<size_t>(row) * kHdriWidth + column) * 4u];
                texel[0] = baseColor.r * scale;
                texel[1] = baseColor.g * scale;
                texel[2] = baseColor.b * scale;
                texel[3] = 1.0f;
            }
        }
        const TextureHandle hdriTexture = Upload2DWithMipChain(kHdriWidth, kHdriHeight, hdri);
        SkySettings hdriSky{};
        hdriSky.environmentTexture = hdriTexture;
        hdriSky.hdriIntensity = 1.0f;
        (void)BakeSkyAndApplyFog(hdriSky, post, kAltitudeMeters);

        const std::vector<Pixel> frame = Render2D({"height_fog_pixel_probe"}, kFrameSize, kFrameSize);
        const Pixel& center = frame[(kFrameSize / 2u) * kFrameSize + (kFrameSize / 2u)];
        const GameEngine::ColorLinear nadirFog(center[0] / fogOpacity, center[1] / fogOpacity, center[2] / fogOpacity, 1.0f);
        const float nadirLuminance = GameEngine::ColorUtils::LinearRec709Luminance(nadirFog);

        EXPECT_GE(nadirLuminance, baseLuminance - 1e-3f) << "one-color + 500x sun nadir fog dropped below Q1";
        EXPECT_LE(nadirLuminance, baseLuminance + 1e-3f) << "one-color + 500x sun nadir fog pulled above Q3";
        EXPECT_NEAR(nadirFog.r, baseColor.r, 1e-3f);
        EXPECT_NEAR(nadirFog.g, baseColor.g, 1e-3f);
        EXPECT_NEAR(nadirFog.b, baseColor.b, 1e-3f);
    }

    // Case 2: Gentle horizon gradient (96.1%) with a 500x brighter sun on 10/256 (3.91%) of the ring.
    // Steep nadir fog luminance must stay inside the ring's [Q1, Q3] luminance interval.
    {
        constexpr uint32_t kFrameSize = 64u;
        constexpr uint32_t kRingWidth = 256u;
        constexpr uint32_t kRingHeight = 64u;
        constexpr uint32_t kSunStartColumn = 246u; // 10 of 256 columns (3.91% of ring)
        constexpr float kSunMultiplier = 500.0f;
        const GameEngine::ColorLinear baseColor(0.28f, 0.36f, 0.48f, 1.0f);

        std::vector<float> ringLuminances(kRingWidth, 0.0f);
        std::vector<float> hdri(static_cast<size_t>(kRingWidth) * kRingHeight * 4u, 0.0f);
        for (uint32_t column = 0; column < kRingWidth; ++column)
        {
            const float azimuth =
                2.0f * std::numbers::pi_v<float> * (static_cast<float>(column) + 0.5f) / static_cast<float>(kRingWidth);
            const float scale = column >= kSunStartColumn ? kSunMultiplier : (1.0f + 0.25f * std::cos(azimuth));
            const GameEngine::ColorLinear tap(baseColor.r * scale, baseColor.g * scale, baseColor.b * scale, 1.0f);
            ringLuminances[column] = GameEngine::ColorUtils::LinearRec709Luminance(tap);
            for (uint32_t row = 0; row < kRingHeight; ++row)
            {
                float* texel = &hdri[(static_cast<size_t>(row) * kRingWidth + column) * 4u];
                texel[0] = tap.r;
                texel[1] = tap.g;
                texel[2] = tap.b;
                texel[3] = 1.0f;
            }
        }
        std::sort(ringLuminances.begin(), ringLuminances.end());
        const float q1Luminance = ringLuminances[kRingWidth / 4u];
        const float q3Luminance = ringLuminances[(3u * kRingWidth) / 4u - 1u];

        const TextureHandle hdriTexture = Upload2D(kRingWidth, kRingHeight, hdri);
        SkySettings hdriSky{};
        hdriSky.environmentTexture = hdriTexture;
        hdriSky.hdriIntensity = 1.0f;
        (void)BakeSkyAndApplyFog(hdriSky, post, kAltitudeMeters);

        const std::vector<Pixel> frame = Render2D({"height_fog_pixel_probe"}, kFrameSize, kFrameSize);
        const Pixel& center = frame[(kFrameSize / 2u) * kFrameSize + (kFrameSize / 2u)];
        const GameEngine::ColorLinear nadirFog(center[0] / fogOpacity, center[1] / fogOpacity, center[2] / fogOpacity, 1.0f);
        const float nadirLuminance = GameEngine::ColorUtils::LinearRec709Luminance(nadirFog);

        EXPECT_GE(nadirLuminance, q1Luminance - 1e-3f) << "gradient + 500x sun nadir fog dropped below Q1";
        EXPECT_LE(nadirLuminance, q3Luminance + 1e-3f) << "gradient + 500x sun nadir fog pulled above Q3";
    }

    // Case 3: Nearly uniform ring keeps the ring's central color within tight tolerance.
    {
        constexpr uint32_t kFrameSize = 64u;
        constexpr uint32_t kRingWidth = 256u;
        constexpr uint32_t kRingHeight = 64u;
        const GameEngine::ColorLinear centralColor(0.42f, 0.54f, 0.72f, 1.0f);

        std::vector<float> hdri(static_cast<size_t>(kRingWidth) * kRingHeight * 4u, 0.0f);
        for (uint32_t row = 0; row < kRingHeight; ++row)
        {
            for (uint32_t column = 0; column < kRingWidth; ++column)
            {
                const float azimuth = 2.0f * std::numbers::pi_v<float> * (static_cast<float>(column) + 0.5f) /
                                      static_cast<float>(kRingWidth);
                const float gentle = 1.0f + 0.08f * std::cos(azimuth);
                const float tint = 0.02f * std::sin(azimuth);
                float* texel = &hdri[(static_cast<size_t>(row) * kRingWidth + column) * 4u];
                texel[0] = centralColor.r * gentle;
                texel[1] = centralColor.g * (gentle + tint);
                texel[2] = centralColor.b * (gentle - tint);
                texel[3] = 1.0f;
            }
        }
        const TextureHandle hdriTexture = Upload2D(kRingWidth, kRingHeight, hdri);
        SkySettings hdriSky{};
        hdriSky.environmentTexture = hdriTexture;
        hdriSky.hdriIntensity = 1.0f;
        (void)BakeSkyAndApplyFog(hdriSky, post, kAltitudeMeters);

        const std::vector<Pixel> frame = Render2D({"height_fog_pixel_probe"}, kFrameSize, kFrameSize);
        const Pixel& center = frame[(kFrameSize / 2u) * kFrameSize + (kFrameSize / 2u)];
        const GameEngine::ColorLinear nadirFog(center[0] / fogOpacity, center[1] / fogOpacity, center[2] / fogOpacity, 1.0f);

        EXPECT_NEAR(nadirFog.r, centralColor.r, 0.005f);
        EXPECT_NEAR(nadirFog.g, centralColor.g, 0.005f);
        EXPECT_NEAR(nadirFog.b, centralColor.b, 0.005f);
    }

    // Case 4: Real 17:30 physical sunset bake keeps nadir fog inside the unblended horizon ring's
    // middle half [Q1, Q3] and within a tight tolerance of its interquartile central color.
    {
        constexpr uint32_t kFrameSize = 256u;
        constexpr int kRingSamples = 256;
        constexpr float kFovYRad = GameEngine::Mathematics::ToRadians(130.0f);
        const float focalPixels = (0.5f * static_cast<float>(kFrameSize)) / std::tan(0.5f * kFovYRad);
        const float groundDepth = ConfigureDownwardView(kFrameSize, kAltitudeMeters, kFarPlaneMeters, kFovYRad);
        m_Textures["uSceneColor"] =
            Upload2D(kFrameSize, kFrameSize, MakeUniformRgbaImage(kFrameSize, GameEngine::ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)));
        m_Textures["uDepth"] =
            Upload2D(kFrameSize, kFrameSize, MakeUniformRgbaImage(kFrameSize, GameEngine::ColorLinear(groundDepth, 0.0f, 0.0f, 1.0f)));

        const SkySettings sunset = ResolveSkySettingsAt(17.5f);
        (void)BakeSkyAndApplyFog(sunset, post, kAltitudeMeters);
        const std::vector<Pixel> frame = Render2D({"height_fog_pixel_probe"}, kFrameSize, kFrameSize);

        const float ringRadius = RadiusForBelowHorizonDeg(focalPixels, 30.0f);
        const float centerCoordinate = 0.5f * static_cast<float>(kFrameSize) - 0.5f;
        const int maxIndex = static_cast<int>(kFrameSize - 1u);
        struct RingSample
        {
            GameEngine::ColorLinear Color{};
            float Luminance = 0.0f;
        };
        std::vector<RingSample> ringSamples;
        ringSamples.reserve(kRingSamples);
        for (int sampleIndex = 0; sampleIndex < kRingSamples; ++sampleIndex)
        {
            const float angle =
                2.0f * std::numbers::pi_v<float> * static_cast<float>(sampleIndex) / static_cast<float>(kRingSamples);
            const int pixelX =
                std::clamp(static_cast<int>(std::lround(centerCoordinate + ringRadius * std::cos(angle))), 0, maxIndex);
            const int pixelY =
                std::clamp(static_cast<int>(std::lround(centerCoordinate + ringRadius * std::sin(angle))), 0, maxIndex);
            const Pixel& pixel = frame[static_cast<size_t>(pixelY) * kFrameSize + static_cast<size_t>(pixelX)];
            const GameEngine::ColorLinear color(pixel[0], pixel[1], pixel[2], 1.0f);
            ringSamples.push_back({color, GameEngine::ColorUtils::LinearRec709Luminance(color)});
        }
        std::sort(ringSamples.begin(), ringSamples.end(),
                  [](const RingSample& a, const RingSample& b) { return a.Luminance < b.Luminance; });

        const float q1Luminance = ringSamples[kRingSamples / 4].Luminance;
        const float q3Luminance = ringSamples[(3 * kRingSamples) / 4 - 1].Luminance;
        double sumR = 0.0;
        double sumG = 0.0;
        double sumB = 0.0;
        for (int rank = kRingSamples / 4; rank < (3 * kRingSamples) / 4; ++rank)
        {
            sumR += ringSamples[rank].Color.r;
            sumG += ringSamples[rank].Color.g;
            sumB += ringSamples[rank].Color.b;
        }
        const float inverseCount = 1.0f / static_cast<float>(kRingSamples / 2);
        const GameEngine::ColorLinear ringCentral(static_cast<float>(sumR) * inverseCount,
                                                  static_cast<float>(sumG) * inverseCount,
                                                  static_cast<float>(sumB) * inverseCount, 1.0f);
        const float ringCentralLuminance = GameEngine::ColorUtils::LinearRec709Luminance(ringCentral);

        const Pixel& center = frame[(kFrameSize / 2u) * kFrameSize + (kFrameSize / 2u)];
        const GameEngine::ColorLinear nadir(center[0], center[1], center[2], 1.0f);
        const float nadirLuminance = GameEngine::ColorUtils::LinearRec709Luminance(nadir);

        EXPECT_GT(nadirLuminance, 0.0f);
        EXPECT_GE(nadirLuminance, q1Luminance) << "17:30 physical sunset nadir fog dropped below Q1";
        EXPECT_LE(nadirLuminance, q3Luminance) << "17:30 physical sunset nadir fog pulled above Q3";
        const float channelTolerance = 0.03f * std::max(ringCentralLuminance, 1e-4f);
        EXPECT_NEAR(nadir.r, ringCentral.r, channelTolerance) << "17:30 physical sunset nadir R drifted from central horizon";
        EXPECT_NEAR(nadir.g, ringCentral.g, channelTolerance) << "17:30 physical sunset nadir G drifted from central horizon";
        EXPECT_NEAR(nadir.b, ringCentral.b, channelTolerance) << "17:30 physical sunset nadir B drifted from central horizon";
    }
}

} // namespace
