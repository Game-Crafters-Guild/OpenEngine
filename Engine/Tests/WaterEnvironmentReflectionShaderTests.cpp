// The environment reflection of the water (Water/water_shading.glsl with the environment term of Includes/ibl.glsl).
// water_environment_reflection_probe.frag shades one point of a level sheet with a set wave normal and evaluates the
// environment term on a cube whose upper half is the sky and whose lower half is the ground the sky capture bakes.

#include "Mathematics/Angle.h"
#include "Mathematics/HalfFloat.h"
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
#include <string>
#include <vector>

using namespace GameEngine::Rendering;

namespace
{
// The cube's sky (upper half) and ground (lower half), linear radiance.
constexpr std::array<float, 3> kSky{0.0f, 0.0f, 1.0f};
constexpr std::array<float, 3> kGround{1.0f, 0.0f, 0.0f};

// The cube and the environment the probe reads.
struct ProbeEnvironment
{
    // Texels along a cube face: the horizon lies between rows FaceSize / 2 - 1 and FaceSize / 2 of each side face.
    uint32_t FaceSize = 8;
    // Rows of each side face over the horizon that hold the ground, as the prefiltered lobe of the ground reaches.
    uint32_t GroundRowsOverHorizon = 0;
    // Env.iblUp.w: 1 where an environment source has content, else 0, and the procedural sky stands in. The engine
    // writes no value between; a test that sets one sees both skies at once.
    float SourceShare = 1.0f;
    // Env.iblIntensity: the scale of the sky's light. The engine sets it to 0 without a source.
    float IblIntensity = 1.0f;
    // The flat irradiance floor of an AmbientLight, in every channel; 0 is no floor.
    float AmbientFloor = 0.0f;
};

// The push constants of water_environment_reflection_probe.frag.
struct ProbeConstants
{
    float Eye[4];    // from the surface point to the eye (m)
    float Normal[4]; // the wave normal
    float Water[4];  // the attenuation of the light per meter of water, and the water above the point (m)
    float Surface[4]; // 1 for a white surface in the water's place, its clear coat, its transmission weight
};
static_assert(sizeof(ProbeConstants) == 64);

// Includes/env_data_ubo.glsl without the sky light fields (std140).
struct EnvData
{
    float IblIntensity;
    float PrefilterMaxMip;
    float LocalBoxProjection;
    float LowerHemisphereDarkness;
    float LocalProbe[6][4];
    float AmbientTint[3][4];
    float AmbientFloor[4][4];
    float LocalReflectionSector[4];
    float IblUp[4];
};
static_assert(sizeof(EnvData) == 256);
static_assert(offsetof(EnvData, IblUp) == 240);

struct ProbeResult
{
    std::array<float, 4> Environment; // rgb the environment term, a the reflected ray's y
    std::array<float, 4> Emitted;     // rgb the water's emission, a its environment reflection weight
};

// Whether texel `row` of cube face `face` (+X, -X, +Y, -Y, +Z, -Z) holds the sky in `environment`. The rows of a side
// face run from its top down.
bool CubeTexelIsSky(const ProbeEnvironment& environment, uint32_t face, uint32_t row)
{
    switch (face)
    {
    case 2:
        return true;
    case 3:
        return false;
    default:
        return row + environment.GroundRowsOverHorizon < environment.FaceSize / 2;
    }
}

class WaterEnvironmentReflectionShaderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        m_Sampler = m_Device->CreateSampler(SamplerDesc::PointClamp("WaterEnvironmentReflectionShaderTest"));
        ASSERT_TRUE(m_Sampler.IsValid());
        ASSERT_TRUE(CreatePipeline());
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        for (const auto view : m_Views)
            m_Device->DestroyTextureView(view);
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
                                               "water_environment_reflection_probe.frag.spv").string());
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

    TextureHandle CreateTexture(uint32_t size, uint32_t layers, TextureFormat format, uint32_t usage,
                                const char* name)
    {
        TextureDesc desc{};
        desc.width = desc.height = size;
        desc.depth = 1;
        desc.mipLevels = desc.sampleCount = 1;
        desc.arrayLayers = layers;
        desc.format = static_cast<uint32_t>(format);
        desc.usage = usage;
        if (layers == 6)
            desc.flags = TextureCreateFlags::CubeCompatible;
        desc.debugName = name;
        const auto texture = m_Device->CreateTexture(desc);
        EXPECT_TRUE(texture.IsValid());
        m_Textures.push_back(texture);
        return texture;
    }

    BufferHandle CreateBuffer(const void* data, size_t bytes, BufferUsage usage)
    {
        BufferDesc desc{};
        desc.size = bytes;
        desc.usage = static_cast<uint32_t>(usage);
        desc.memoryUsage = BufferMemoryUsage::Upload;
        const auto buffer = m_Device->CreateBuffer(desc);
        EXPECT_TRUE(buffer.IsValid());
        m_Buffers.push_back(buffer);
        m_Device->UpdateBuffer(buffer, 0, bytes, data);
        return buffer;
    }

    // The cube: kSky where a texel holds the sky (CubeTexelIsSky), kGround elsewhere.
    TextureViewHandle CreateSkyAndGroundCube(const ProbeEnvironment& environment)
    {
        const uint32_t faceSize = environment.FaceSize;
        const auto cube = CreateTexture(faceSize, 6, TextureFormat::R16G16B16A16_FLOAT,
                                        static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst),
                                        "WaterEnvironmentReflectionShaderTest.Cube");
        const size_t faceTexels = static_cast<size_t>(faceSize) * faceSize;
        std::vector<uint16_t> texels(6 * faceTexels * 4);
        for (uint32_t face = 0; face < 6; ++face)
        {
            for (uint32_t row = 0; row < faceSize; ++row)
            {
                for (uint32_t column = 0; column < faceSize; ++column)
                {
                    const auto& color = CubeTexelIsSky(environment, face, row) ? kSky : kGround;
                    const size_t base = ((face * faceSize + row) * faceSize + column) * 4;
                    for (size_t c = 0; c < 3; ++c)
                        texels[base + c] = GameEngine::Mathematics::FloatToHalf(color[c]);
                    texels[base + 3] = GameEngine::Mathematics::FloatToHalf(1.0f);
                }
            }
        }
        const auto upload = CreateBuffer(texels.data(), texels.size() * sizeof(uint16_t), BufferUsage::TransferSrc);
        auto command = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        command->Begin();
        command->Barrier(
            ResourceBarrier::CreateTextureBarrier(cube, ResourceState::Undefined, ResourceState::CopyDest, 0, 1, 0, 6));
        for (uint32_t face = 0; face < 6; ++face)
            command->CopyBufferToTextureSubresource(upload, cube, 0, face, faceSize, faceSize,
                                                    face * faceTexels * 4 * sizeof(uint16_t));
        command->Barrier(ResourceBarrier::CreateTextureBarrier(cube, ResourceState::CopyDest,
                                                               ResourceState::ShaderResource, 0, 1, 0, 6));
        command->End();
        m_Device->ExecuteCommandLists({command.get()});
        m_Device->WaitForIdle();
        TextureViewDesc viewDesc{};
        viewDesc.viewType = TextureViewType::ViewCube;
        viewDesc.debugName = "WaterEnvironmentReflectionShaderTest.CubeView";
        const auto view = m_Device->CreateTextureView(cube, viewDesc);
        EXPECT_TRUE(view.IsValid());
        m_Views.push_back(view);
        return view;
    }

    // A one-texel split-sum table of scale 1 and bias 0.
    TextureHandle CreateBrdfTable()
    {
        const auto table = CreateTexture(1, 1, TextureFormat::R16G16B16A16_FLOAT,
                                         static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst),
                                         "WaterEnvironmentReflectionShaderTest.Brdf");
        const std::array<uint16_t, 4> texel{GameEngine::Mathematics::FloatToHalf(1.0f), 0, 0, 0};
        const auto upload = CreateBuffer(texel.data(), sizeof(texel), BufferUsage::TransferSrc);
        auto command = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        command->Begin();
        command->Barrier(ResourceBarrier::CreateTextureBarrier(table, ResourceState::Undefined, ResourceState::CopyDest));
        command->CopyBufferToTextureSubresource(upload, table, 0, 0, 1, 1, 0);
        command->Barrier(
            ResourceBarrier::CreateTextureBarrier(table, ResourceState::CopyDest, ResourceState::ShaderResource));
        command->End();
        m_Device->ExecuteCommandLists({command.get()});
        m_Device->WaitForIdle();
        return table;
    }

    ProbeResult Draw(const ProbeConstants& constants, const ProbeEnvironment& environment = {})
    {
        constexpr uint32_t kSize = 2; // one quad: every pixel shades the same point
        const uint32_t targetUsage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::RenderTarget |
                                                           TextureUsage::TransferSrc);
        const std::array<TextureHandle, 2> targets{
            CreateTexture(kSize, 1, TextureFormat::R32G32B32A32_FLOAT, targetUsage, "WaterEnvironmentReflection.A"),
            CreateTexture(kSize, 1, TextureFormat::R32G32B32A32_FLOAT, targetUsage, "WaterEnvironmentReflection.B")};
        const auto sceneDepth =
            CreateTexture(1, 1, TextureFormat::R32G32B32A32_FLOAT, targetUsage, "WaterEnvironmentReflection.Depth");
        const auto cube = CreateSkyAndGroundCube(environment);
        const auto brdf = CreateBrdfTable();

        ViewParamsUBO view{};
        for (int i = 0; i < 4; ++i)
        {
            view.ge_invProj[i * 5] = 1.0f;
            view.ge_viewRel[i * 5] = 1.0f;
        }
        view.ge_screenSize[0] = view.ge_screenSize[1] = 1080.0f;
        view.ge_screenSize[2] = view.ge_screenSize[3] = 1.0f / 1080.0f;
        const auto viewBuffer = CreateBuffer(&view, sizeof(view), BufferUsage::Uniform);
        EnvData env{};
        env.IblIntensity = environment.IblIntensity;
        for (auto& tint : env.AmbientTint)
            std::fill(tint, tint + 3, 1.0f);
        env.IblUp[1] = 1.0f;
        env.IblUp[3] = environment.SourceShare;
        if (environment.AmbientFloor > 0.0f)
        {
            std::fill(env.AmbientFloor[0], env.AmbientFloor[0] + 3, environment.AmbientFloor);
            env.AmbientFloor[3][0] = 1.0f; // the flat mode
        }
        const auto envBuffer = CreateBuffer(&env, sizeof(env), BufferUsage::Uniform);

        DescriptorSetDesc setDesc{};
        setDesc.layout = m_Desc.descriptorSetLayouts[0];
        setDesc.transient = false;
        const auto set = m_Device->CreateDescriptorSet(setDesc);
        EXPECT_TRUE(set.IsValid());
        for (const auto& binding : m_Meta.Sets[0].Bindings)
        {
            if (binding.Name == "ge_sceneDepth")
                m_Device->UpdateCombinedImageSamplerBinding(set, binding.Binding, sceneDepth, m_Sampler);
            else if (binding.Name == "ge_irradianceCube" || binding.Name == "ge_prefilterCube")
                m_Device->UpdateCombinedImageSamplerBinding(set, binding.Binding, cube, m_Sampler);
            else if (binding.Name == "ge_brdfLUT")
                m_Device->UpdateCombinedImageSamplerBinding(set, binding.Binding, brdf, m_Sampler);
            else if (binding.Name.find("ViewParams") != std::string::npos)
                m_Device->UpdateBufferBinding(set, binding.Binding, viewBuffer, 0, sizeof(view));
            else if (binding.Name.find("Env") != std::string::npos)
                m_Device->UpdateBufferBinding(set, binding.Binding, envBuffer, 0, sizeof(env));
            else
                ADD_FAILURE() << "unexpected binding " << binding.Name;
        }

        const size_t bytes = static_cast<size_t>(kSize) * kSize * 4 * sizeof(float);
        std::array<BufferHandle, 2> readbacks{};
        for (auto& readback : readbacks)
        {
            readback = m_Device->CreateReadbackBuffer(bytes, "WaterEnvironmentReflectionShaderTest.Readback");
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
        command->SetViewport(0.0f, 0.0f, static_cast<float>(kSize), static_cast<float>(kSize));
        command->SetScissor(0, 0, static_cast<int>(kSize), static_cast<int>(kSize));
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
            command->CopyTextureToBuffer(targets[i], readbacks[i], kSize, kSize, 0, 0, 0, 0);
        }
        command->End();
        m_Device->ExecuteCommandLists({command.get()});
        m_Device->WaitForIdle();
        m_Device->DestroyDescriptorSet(set);

        ProbeResult result{};
        const std::array<std::array<float, 4>*, 2> outputs{&result.Environment, &result.Emitted};
        for (size_t i = 0; i < readbacks.size(); ++i)
        {
            const void* mapped = m_Device->MapBuffer(readbacks[i]);
            EXPECT_NE(mapped, nullptr);
            if (mapped)
                std::memcpy(outputs[i]->data(), mapped, sizeof(float) * 4);
            m_Device->UnmapBuffer(readbacks[i]);
        }
        return result;
    }

    std::unique_ptr<IDevice> m_Device;
    SamplerHandle m_Sampler{};
    ShaderMeta m_Meta{};
    PipelineDesc m_Desc{};
    PipelineHandle m_Pipeline{};
    std::vector<TextureHandle> m_Textures;
    std::vector<TextureViewHandle> m_Views;
    std::vector<BufferHandle> m_Buffers;
};

// The eye 30 degrees over the water and a wave face turned about the x axis so that the reflected ray's up component
// is `reflectedUp`: with the eye's elevation v and the face's tilt t, the ray's elevation is v - 2t.
ProbeConstants WaveFaceReflectingAtUp(float reflectedUp)
{
    constexpr float kView = GameEngine::Mathematics::ToRadians(30.0f);
    const float tilt = 0.5f * (kView - std::asin(reflectedUp));
    ProbeConstants constants{};
    constants.Eye[1] = std::sin(kView);
    constants.Eye[2] = -std::cos(kView);
    constants.Normal[1] = std::cos(tilt);
    constants.Normal[2] = std::sin(tilt);
    return constants;
}

// The water's radiance at one point: its emission and the environment term, per channel.
std::array<float, 3> WaterRadiance(const ProbeResult& result)
{
    return {result.Emitted[0] + result.Environment[0], result.Emitted[1] + result.Environment[1],
            result.Emitted[2] + result.Environment[2]};
}

// A reflected ray under the horizon meets the sea again, never the planet's ground: the water's environment
// reflection reads the sky, at a weight under the sky's, and none of the ground's radiance.
TEST_F(WaterEnvironmentReflectionShaderTest, RayUnderTheHorizonReadsTheSkyNotTheGround)
{
    // A wave face tilted 25 degrees away from the eye: the reflected ray goes 20 degrees under the horizon.
    const ProbeResult result = Draw(WaveFaceReflectingAtUp(-std::sin(GameEngine::Mathematics::ToRadians(20.0f))));
    ASSERT_LT(result.Environment[3], -0.3f) << "the probe's reflected ray must go under the horizon";
    ASSERT_GT(result.Emitted[3], 0.0f) << "the open water must take an environment reflection";
    EXPECT_LT(result.Environment[0], 1.0e-4f) << "the reflection must not read the cube's ground";
    EXPECT_GT(result.Environment[2], 0.0f) << "the reflection must read the sky";
    EXPECT_LE(result.Environment[2], result.Emitted[3] * kSky[2] + 1.0e-5f)
        << "the reflection must be no brighter than the sky at the water's reflection weight";
}

// The water's radiance runs smooth where the reflected ray crosses the horizon and where the join meets the mirror at
// either end of its span: in value and in slope, for both skies. The second difference there shrinks with the square
// of the step, as it does on a smooth curve; across a crease it shrinks only with the step.
TEST_F(WaterEnvironmentReflectionShaderTest, TheReflectionRunsSmoothThroughTheHorizon)
{
    // The join's span at the probe's roughness 0.12 (water_sheet_probe_look.glsl): twice 2a / (1 + a^2), a = 0.12^2.
    constexpr float kAlpha = 0.12f * 0.12f;
    constexpr float kSpan = 4.0f * kAlpha / (1.0f + kAlpha * kAlpha);
    // Steps in the reflected ray's up component, smaller than the span (0.058).
    constexpr std::array<float, 2> kSteps{0.01f, 0.005f};
    // A crease halves the second difference when the step halves, a smooth curve quarters it: the bound between.
    constexpr float kSmoothShrink = 0.375f;
    ProbeEnvironment environment;
    environment.SourceShare = 0.5f;
    environment.IblIntensity = 0.5f;
    for (const float center : {0.0f, kSpan, -kSpan})
    {
        std::array<std::array<float, 3>, 2> secondDifference{};
        for (size_t stepIndex = 0; stepIndex < kSteps.size(); ++stepIndex)
        {
            const float step = kSteps[stepIndex];
            std::array<std::array<float, 3>, 3> radiance{};
            for (int32_t sample = 0; sample < 3; ++sample)
            {
                const float reflectedUp = center + static_cast<float>(sample - 1) * step;
                const ProbeResult result = Draw(WaveFaceReflectingAtUp(reflectedUp), environment);
                ASSERT_NEAR(result.Environment[3], reflectedUp, 1.0e-5f) << "the probe's reflected ray";
                radiance[sample] = WaterRadiance(result);
            }
            for (size_t channel = 0; channel < 3; ++channel)
                secondDifference[stepIndex][channel] =
                    radiance[2][channel] - 2.0f * radiance[1][channel] + radiance[0][channel];
        }
        for (size_t channel = 0; channel < 3; ++channel)
        {
            SCOPED_TRACE(::testing::Message() << "reflected up " << center << ", channel " << channel
                                              << ": second difference " << secondDifference[0][channel] << " at step "
                                              << kSteps[0] << ", " << secondDifference[1][channel] << " at step "
                                              << kSteps[1]);
            EXPECT_LE(std::abs(secondDifference[1][channel]),
                      kSmoothShrink * std::abs(secondDifference[0][channel]))
                << "the water's radiance has a crease at the horizon or at an end of the join";
        }
    }
}

// A reflected ray near the horizon reads the environment a lobe's width over it, on both sides of the crossing, so
// the prefiltered lobe of the ground under the horizon does not reach the read. The cube's ground reaches one texel
// row (1/64 of a face) over the horizon here: about half the lobe's half-width at the probe's roughness (0.029).
TEST_F(WaterEnvironmentReflectionShaderTest, ARayNearTheHorizonReadsNoGroundOnEitherSide)
{
    ProbeEnvironment environment;
    environment.FaceSize = 128;
    environment.GroundRowsOverHorizon = 1;
    for (const float reflectedUp : {-0.012f, -0.006f, 0.0f, 0.006f, 0.012f})
    {
        SCOPED_TRACE(::testing::Message() << "reflected up " << reflectedUp);
        const ProbeResult result = Draw(WaveFaceReflectingAtUp(reflectedUp), environment);
        ASSERT_NEAR(result.Environment[3], reflectedUp, 1.0e-5f) << "the probe's reflected ray";
        ASSERT_GT(result.Emitted[3], 0.0f) << "the open water must take an environment reflection";
        EXPECT_LT(result.Environment[0], 1.0e-4f) << "the reflection must not read the cube's ground";
        EXPECT_GT(result.Environment[2], 0.0f) << "the reflection must read the sky";
    }
}

} // namespace

// The sky light's intensity scales everything that the environment gives the water, once: its reflection and the
// ambient that lights the water body. No fixed color takes the place of what a dim sky light no longer gives, so the
// water darkens in proportion down to no light at all.
TEST_F(WaterEnvironmentReflectionShaderTest, ADimSkyLightDimsTheWaterInProportion)
{
    const ProbeConstants constants = WaveFaceReflectingAtUp(0.5f);
    ProbeEnvironment dark;
    dark.IblIntensity = 0.0f;
    // What is left with no light of the sky: the sun in the crests.
    const ProbeResult sunOnly = Draw(constants, dark);
    const ProbeResult full = Draw(constants);
    ASSERT_GT(full.Environment[2], 0.0f) << "the water must reflect the cube's blue sky";
    ASSERT_GT(full.Emitted[2], sunOnly.Emitted[2]) << "the sky must light the water body";
    for (const float intensity : {0.5f, 0.02f, 0.0f, 2.0f})
    {
        SCOPED_TRACE(::testing::Message() << "intensity " << intensity);
        ProbeEnvironment environment;
        environment.IblIntensity = intensity;
        const ProbeResult dim = Draw(constants, environment);
        EXPECT_FLOAT_EQ(dim.Emitted[3], full.Emitted[3]) << "the weight of the environment in the reflection";
        for (size_t channel = 0; channel < 3; ++channel)
        {
            EXPECT_NEAR(dim.Environment[channel], intensity * full.Environment[channel], 1.0e-5f)
                << "the reflection, channel " << channel;
            EXPECT_NEAR(dim.Emitted[channel] - sunOnly.Emitted[channel],
                        intensity * (full.Emitted[channel] - sunOnly.Emitted[channel]), 1.0e-5f)
                << "the water body, channel " << channel;
        }
    }
}

// Where no environment source has content, the procedural sky and its ambient stand in whole.
TEST_F(WaterEnvironmentReflectionShaderTest, TheProceduralSkyStandsInWhereNoSourceHasContent)
{
    const ProbeConstants constants = WaveFaceReflectingAtUp(0.5f);
    const ProbeResult withSource = Draw(constants);
    ProbeEnvironment noSource;
    noSource.SourceShare = 0.0f;
    noSource.IblIntensity = 0.0f;
    const ProbeResult standIn = Draw(constants, noSource);
    EXPECT_EQ(standIn.Emitted[3], 0.0f) << "no weight is left for the environment term";
    ASSERT_GT(withSource.Emitted[3], 0.0f);
    // The red of the probe's procedural sky; the cube's sky has none.
    constexpr float kProceduralRed = 0.4f;
    EXPECT_GT(standIn.Emitted[0] - withSource.Emitted[0], 0.9f * kProceduralRed * withSource.Emitted[3]);
}

// The environment is the sky's light, and it came down through the water above the point: the environment term is the
// dry one times the sky's share after that water.
TEST_F(WaterEnvironmentReflectionShaderTest, TheWaterAboveAPointFiltersTheEnvironment)
{
    constexpr float kBlueAttenuation = 0.05f;
    constexpr float kDepth = 12.0f;
    // The mean cosine of the sky's light under the surface (water_light.glsl).
    constexpr float kSkyCosine = 0.86f;
    ProbeConstants constants = WaveFaceReflectingAtUp(0.5f);
    const ProbeResult dry = Draw(constants);
    constants.Water[2] = kBlueAttenuation;
    constants.Water[3] = kDepth;
    const ProbeResult wet = Draw(constants);
    ASSERT_GT(dry.Environment[2], 0.0f) << "the cube's sky is blue";
    const float share = std::exp(-kBlueAttenuation * kDepth / kSkyCosine);
    EXPECT_NEAR(wet.Environment[2] / dry.Environment[2], share, 1.0e-3f);
}

// Every part of the environment term takes the share: the diffuse light, the ambient floor, the reflection, the coat's
// reflection and the background of glass. The term of a surface that has them is the dry one times the share, so one
// part that keeps its light shows in the ratio.
TEST_F(WaterEnvironmentReflectionShaderTest, EveryPartOfTheEnvironmentTermTakesTheSharesOfTheWater)
{
    constexpr float kDepth = 6.0f;
    constexpr float kSkyCosine = 0.86f;
    constexpr std::array<float, 3> kAttenuation{0.3f, 0.1f, 0.05f};
    struct Surface
    {
        const char* Name;
        float ClearCoat;
        float Transmission;
        float AmbientFloor;
    };
    for (const Surface& surface : {Surface{"plain", 0.0f, 0.0f, 0.0f}, Surface{"with a floor", 0.0f, 0.0f, 0.5f},
                                   Surface{"coated", 1.0f, 0.0f, 0.0f}, Surface{"glass", 0.0f, 1.0f, 0.0f}})
    {
        SCOPED_TRACE(surface.Name);
        ProbeEnvironment environment;
        environment.AmbientFloor = surface.AmbientFloor;
        ProbeConstants constants = WaveFaceReflectingAtUp(0.5f);
        constants.Surface[0] = 1.0f;
        constants.Surface[1] = surface.ClearCoat;
        constants.Surface[2] = surface.Transmission;
        const ProbeResult dry = Draw(constants, environment);
        std::copy(kAttenuation.begin(), kAttenuation.end(), constants.Water);
        constants.Water[3] = kDepth;
        const ProbeResult wet = Draw(constants, environment);
        int channels = 0;
        for (size_t channel = 0; channel < 3; ++channel)
        {
            if (dry.Environment[channel] <= 1.0e-3f)
                continue;
            ++channels;
            EXPECT_NEAR(wet.Environment[channel] / dry.Environment[channel],
                        std::exp(-kAttenuation[channel] * kDepth / kSkyCosine), 1.0e-3f)
                << "channel " << channel;
        }
        EXPECT_GT(channels, 0) << "the surface has no light of the environment";
    }
}
