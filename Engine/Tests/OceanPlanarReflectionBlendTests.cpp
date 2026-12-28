#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Engine/Rendering/AntiAliasing.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/ReverseZ.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "StagedTestPaths.h"
#include "TestDeviceHelper.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{
constexpr uint32_t kCaseCount = 4;
// The procedural sky and the environment's share the probe passes to WaterEmittedReflection.
constexpr Mathematics::Vector3 kSky{0.5f, 1.0f, 1.5f};
constexpr float kEnvironmentShare = 0.25f;

// Runs the surface's emitted reflection (ocean_common.glsl and Water/water_optics.glsl, from the staged
// shader tree) on each case: OceanPlanarReflectionRadiance of the sample, then WaterEmittedReflection over
// the sky.
constexpr const char* kEmittedProbeSource = R"(#version 450
#extension GL_GOOGLE_include_directive : require
#include "Ocean/ocean_common.glsl"
layout(local_size_x = 1) in;
layout(std430, set = 0, binding = 0) writeonly buffer PlanarProbeResult
{
    vec4 emitted[4]; // rgb = the reflection emitted per unit of reflection weight, a = its weight
    vec4 shares[4];  // x = the cover, y = the share the environment term evaluates
};
layout(std430, set = 0, binding = 1) readonly buffer PlanarProbeInput
{
    vec4 planar[4];
    float strength[4];
};
void main()
{
    const vec3 kSky = vec3(0.5, 1.0, 1.5);
    const float kEnvironmentShare = 0.25;
    for (int i = 0; i < 4; ++i)
    {
        float cover = -1.0;
        vec3 radiance = OceanPlanarReflectionRadiance(planar[i], strength[i], cover);
        float environment = -1.0;
        emitted[i] = WaterEmittedReflection(radiance, cover, kSky, kEnvironmentShare, 1.0, vec3(0.0), environment);
        shares[i] = vec4(cover, environment, 0.0, 0.0);
    }
}
)";

// Runs WaterEmittedReflection with a sky share the second bounce dims and the sea's radiance for the rest, and
// WaterSecondBounceFresnel at four reflected up components.
constexpr uint32_t kSecondBounceCaseCount = 4;
constexpr const char* kSecondBounceProbeSource = R"(#version 450
#extension GL_GOOGLE_include_directive : require
#include "Ocean/ocean_common.glsl"
layout(local_size_x = 1) in;
layout(std430, set = 0, binding = 0) writeonly buffer SecondBounceProbeResult
{
    vec4 emitted;    // rgb = the reflection emitted per unit of reflection weight, a = its weight
    vec4 shares;     // x = the share the environment term evaluates
    vec4 visibility; // WaterSecondBounceFresnel at each of reflectedUp
};
layout(std430, set = 0, binding = 1) readonly buffer SecondBounceProbeInput
{
    vec4 planar;      // rgb = the premultiplied capture radiance, a = its cover
    vec4 sea;         // rgb = the sea's radiance, a = the sky visibility
    vec4 reflectedUp;
    vec4 fresnel;     // x = F0, y = the Fresnel power
};
void main()
{
    const vec3 kSky = vec3(0.5, 1.0, 1.5);
    const float kEnvironmentShare = 0.25;
    float environment = -1.0;
    emitted = WaterEmittedReflection(planar.rgb, planar.a, kSky, kEnvironmentShare, sea.a, sea.rgb, environment);
    shares = vec4(environment, 0.0, 0.0, 0.0);
    for (int i = 0; i < 4; ++i)
        visibility[i] = WaterSecondBounceFresnel(reflectedUp[i], fresnel.x, fresnel.y);
}
)";

// Runs the weights of the surface's planar-capture lookup on each case, as OceanSamplePlanarReflection
// composes them: OceanMirrorTexelsOverWater, then GE_MaskedBilinearWeights.
constexpr uint32_t kLookupCaseCount = 5;
constexpr const char* kLookupProbeSource = R"(#version 450
#extension GL_GOOGLE_include_directive : require
#include "Ocean/ocean_common.glsl"
#include "Includes/masked_bilinear.glsl"
layout(local_size_x = 1) in;
layout(std430, set = 0, binding = 0) writeonly buffer LookupProbeResult
{
    vec4 weights[5];
};
layout(std430, set = 0, binding = 1) readonly buffer LookupProbeInput
{
    vec4 blend[5]; // xy = the lookup's fractional position between the texels
    vec4 opaqueEyeDepth[5];
    vec4 waterEyeDepth[5];
};
void main()
{
    for (int caseIndex = 0; caseIndex < 5; ++caseIndex)
    {
        vec4 keep = OceanMirrorTexelsOverWater(opaqueEyeDepth[caseIndex], waterEyeDepth[caseIndex]);
        weights[caseIndex] = GE_MaskedBilinearWeights(blend[caseIndex].xy, keep);
    }
}
)";

// Runs the surface's test of one capture texel on each case, as OceanCaptureTexelOverWater composes it after its
// depth gather: OceanMakeRayTerms, then OceanScreenPixelsOverWater.
constexpr uint32_t kFootprintCaseCount = 6;
constexpr const char* kFootprintProbeSource = R"(#version 450
#extension GL_GOOGLE_include_directive : require
#include "Ocean/ocean_common.glsl"
layout(local_size_x = 1) in;
layout(std430, set = 0, binding = 0) writeonly buffer FootprintProbeResult
{
    float overWater[6];
};
layout(std430, set = 0, binding = 1) readonly buffer FootprintProbeInput
{
    mat4 inverseProjection;
    vec4 upView;              // xyz = the world up in view space, w = the water's height over the eye
    vec4 screen[6];           // xy = the capture texel's screen UV, zw = the depth target's size in pixels
    vec4 gatheredRawDepth[6]; // textureGather order
};
void main()
{
    OceanRayTerms terms = OceanMakeRayTerms(inverseProjection, upView.xyz);
    for (int caseIndex = 0; caseIndex < 6; ++caseIndex)
        overWater[caseIndex] = OceanScreenPixelsOverWater(screen[caseIndex].xy, screen[caseIndex].zw,
                                                          gatheredRawDepth[caseIndex], terms, upView.w);
}
)";

// Runs OceanUnjitteredScreenUV on each case.
constexpr uint32_t kJitterCaseCount = 2;
constexpr const char* kJitterProbeSource = R"(#version 450
#extension GL_GOOGLE_include_directive : require
#include "Ocean/ocean_common.glsl"
layout(local_size_x = 1) in;
layout(std430, set = 0, binding = 0) writeonly buffer JitterProbeResult
{
    vec4 unjittered[2]; // xy = the screen UV in the unjittered raster
};
layout(std430, set = 0, binding = 1) readonly buffer JitterProbeInput
{
    vec4 jittered[2]; // xy = the screen UV in the jittered raster, zw = the NDC jitter
};
void main()
{
    for (int caseIndex = 0; caseIndex < 2; ++caseIndex)
        unjittered[caseIndex] = vec4(OceanUnjitteredScreenUV(jittered[caseIndex].xy, jittered[caseIndex].zw), 0.0, 0.0);
}
)";

// The probes' std430 blocks: Vector4 is the layout of a vec4 and float of a float.
struct EmittedProbeInput
{
    Mathematics::Vector4 Planar[kCaseCount];
    float Strength[kCaseCount];
};

struct EmittedProbeResult
{
    Mathematics::Vector4 Emitted[kCaseCount];
    Mathematics::Vector4 Shares[kCaseCount];
};

struct SecondBounceProbeInput
{
    Mathematics::Vector4 Planar;
    Mathematics::Vector4 Sea;
    Mathematics::Vector4 ReflectedUp;
    Mathematics::Vector4 Fresnel;
};

struct SecondBounceProbeResult
{
    Mathematics::Vector4 Emitted;
    Mathematics::Vector4 Shares;
    Mathematics::Vector4 Visibility;
};

struct LookupProbeInput
{
    Mathematics::Vector4 Blend[kLookupCaseCount];
    Mathematics::Vector4 OpaqueEyeDepth[kLookupCaseCount];
    Mathematics::Vector4 WaterEyeDepth[kLookupCaseCount];
};

struct LookupProbeResult
{
    Mathematics::Vector4 Weights[kLookupCaseCount];
};

struct FootprintProbeInput
{
    Mathematics::Matrix4x4 InverseProjection;
    Mathematics::Vector4 UpView;
    Mathematics::Vector4 Screen[kFootprintCaseCount];
    Mathematics::Vector4 GatheredRawDepth[kFootprintCaseCount];
};
static_assert(sizeof(Mathematics::Matrix4x4) == 64, "the probe's mat4 is 16 column-major floats");

struct FootprintProbeResult
{
    float OverWater[kFootprintCaseCount];
};

struct JitterProbeInput
{
    Mathematics::Vector4 Jittered[kJitterCaseCount];
};

struct JitterProbeResult
{
    Mathematics::Vector4 Unjittered[kJitterCaseCount];
};

// A small depth target, so the four rays of one 2x2 footprint differ by degrees, far more than the lookup's slack.
constexpr float kFootprintDepthSize = 8.0f;
// The far plane of the footprint view, in meters.
constexpr float kFootprintFarPlane = 10000.0f;

// The view of the footprint cases: a 60 degree square frustum, pitched 10 degrees down and rolled 20 degrees, so the
// height of a ray changes along both screen axes. The water lies 5 m under the eye.
struct FootprintView
{
    Mathematics::Matrix4x4 Projection =
        Mathematics::MakePerspectiveLH_ZO_ReverseZ(Mathematics::ToRadians(60.0f), 1.0f, 0.1f, kFootprintFarPlane);
    Mathematics::Vector3 UpView{std::sin(Mathematics::ToRadians(20.0f)) * std::cos(Mathematics::ToRadians(10.0f)),
                                std::cos(Mathematics::ToRadians(20.0f)) * std::cos(Mathematics::ToRadians(10.0f)),
                                -std::sin(Mathematics::ToRadians(10.0f))};
    float WaterHeightOverEye = -5.0f;

    // The view-space direction, at eye depth 1, of the ray through the center of pixel (x, y), y down the screen.
    Mathematics::Vector3 PixelRay(int32_t x, int32_t y) const
    {
        const float ndcX = (static_cast<float>(x) + 0.5f) / kFootprintDepthSize * 2.0f - 1.0f;
        const float ndcY = 1.0f - (static_cast<float>(y) + 0.5f) / kFootprintDepthSize * 2.0f;
        return Mathematics::Vector3(ndcX / Projection[0][0], ndcY / Projection[1][1], 1.0f);
    }

    // The eye depth at which the ray through pixel (x, y) meets the water plane; 0 or less when it does not.
    float WaterEyeDepth(int32_t x, int32_t y) const
    {
        return WaterHeightOverEye / Mathematics::Vector3::Dot(UpView, PixelRay(x, y));
    }

    // The reverse-Z raw depth of the point at `eyeDepth` on the ray through pixel (x, y).
    float RawDepth(int32_t x, int32_t y, float eyeDepth) const
    {
        const Mathematics::Vector4 clip = Projection.Transform(Mathematics::Vector4(PixelRay(x, y) * eyeDepth, 1.0f));
        return clip.z / clip.w;
    }

    // The probe's screen input for the footprint with corner pixel (x0, y0): a point between its four pixel centers.
    static Mathematics::Vector4 Screen(int32_t x0, int32_t y0)
    {
        return Mathematics::Vector4((static_cast<float>(x0) + 1.2f) / kFootprintDepthSize,
                                    (static_cast<float>(y0) + 0.9f) / kFootprintDepthSize, kFootprintDepthSize,
                                    kFootprintDepthSize);
    }

    // The gathered raw depths of the footprint with corner pixel (x0, y0): each pixel's opaque point lies at
    // `share` of its own ray's water eye depth (under 1: in front of the plane, land).
    Mathematics::Vector4 GatheredRawDepth(int32_t x0, int32_t y0, const Mathematics::Vector4& share) const;
};

struct PixelOffset
{
    int32_t X;
    int32_t Y;
};

// The screen pixels of textureGather's components, from the 2x2 footprint's corner (x0, y0): (x0 y1, x1 y1, x1 y0,
// x0 y0), y down the screen. The Vulkan specification fixes the order.
constexpr std::array<PixelOffset, 4> kGatherOffsets{PixelOffset{0, 1}, PixelOffset{1, 1}, PixelOffset{1, 0},
                                                    PixelOffset{0, 0}};

Mathematics::Vector4 FootprintView::GatheredRawDepth(int32_t x0, int32_t y0, const Mathematics::Vector4& share) const
{
    Mathematics::Vector4 rawDepth;
    for (uint32_t component = 0; component < 4; ++component)
    {
        const int32_t x = x0 + kGatherOffsets[component].X;
        const int32_t y = y0 + kGatherOffsets[component].Y;
        rawDepth[component] = RawDepth(x, y, share[component] * WaterEyeDepth(x, y));
    }
    return rawDepth;
}

// The screen UV at which `projection` puts a view-space point. NDC y points up and screen V points down.
Mathematics::Vector2 ScreenUV(const Mathematics::Matrix4x4& projection, const Mathematics::Vector3& point)
{
    const Mathematics::Vector4 clip = projection.Transform(Mathematics::Vector4(point, 1.0f));
    return Mathematics::Vector2(0.5f + 0.5f * clip.x / clip.w, 0.5f - 0.5f * clip.y / clip.w);
}

class OceanPlanarReflectionBlendTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        namespace fs = std::filesystem;
        m_ShaderDir = TestPaths::StagedRenderingShadersDir();
        if (!fs::exists(m_ShaderDir / "Ocean" / "ocean_common.glsl"))
            GTEST_SKIP() << "Staged engine shader tree not found: " << m_ShaderDir.string();
        if (!ShaderCompileService::IsCompilerAvailable())
            GTEST_SKIP() << "no shader compiler in this build";
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        for (const BufferHandle buffer : m_Buffers)
            if (buffer.IsValid())
                m_Device->DestroyBuffer(buffer);
        m_Device->Shutdown();
    }

    // Compiles one probe source against the staged shader tree; empty, with a failure, when it does not compile.
    std::vector<uint8_t> CompileProbe(const char* source)
    {
        namespace fs = std::filesystem;
        const fs::path root = fs::temp_directory_path() / ("ge_ocean_planar_probe_" + GUID::Generate().ToString());
        ShaderProgramCompileRequest request{};
        request.debugName = "OceanPlanarReflectionProbe";
        request.baseDirectory = root;
        request.cacheRoot = root / ".Cache" / "Shaders";
        request.includeDirs = {m_ShaderDir};
        ShaderStageCompileSpec compute{};
        compute.stage = "cs";
        compute.sourcePath = root / "ocean_planar_reflection_probe.comp";
        compute.inlineSource = source;
        request.stages = {compute};
        ShaderProgramCompileResult compiled{};
        std::string error;
        const bool ok = ShaderCompileService::CompileProgramToCache(request, ShaderSourceKind::SpirV, compiled, &error);
        std::error_code ec;
        fs::remove_all(root, ec);
        const bool compiledStage = ok && compiled.stageBytes.count("cs") != 0;
        EXPECT_TRUE(compiledStage) << error;
        return compiledStage ? compiled.stageBytes.at("cs") : std::vector<uint8_t>{};
    }

    BufferHandle MakeBuffer(size_t size, const void* data)
    {
        BufferDesc desc{};
        desc.size = size;
        desc.usage = static_cast<uint32_t>(BufferUsage::Storage);
        desc.memoryUsage = BufferMemoryUsage::Upload;
        const BufferHandle buffer = m_Device->CreateBuffer(desc);
        m_Buffers.push_back(buffer);
        if (void* mapped = buffer.IsValid() ? m_Device->MapBuffer(buffer) : nullptr)
        {
            std::memcpy(mapped, data, size);
            m_Device->UnmapBuffer(buffer);
        }
        return buffer;
    }

    // Dispatches `probe` once with `input` at binding 1 and reads binding 0 back into `result`. The output starts
    // as -17 in every float, so a value the probe does not write shows.
    void Run(const std::vector<uint8_t>& probe, const void* input, size_t inputSize, void* result, size_t resultSize)
    {
        ASSERT_FALSE(probe.empty());
        DescriptorSetLayoutDesc layout{};
        for (const uint32_t slot : {0u, 1u})
        {
            DescriptorBinding binding{};
            binding.binding = slot;
            binding.type = DescriptorType::StorageBuffer;
            binding.count = 1;
            binding.shaderStages = kShaderStageCompute;
            layout.bindings.push_back(binding);
        }
        ComputePipelineDesc pipelineDesc{};
        pipelineDesc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(probe);
        pipelineDesc.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(layout));
        const auto pipeline = m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(pipelineDesc));
        ASSERT_TRUE(pipeline.IsValid());

        const std::vector<float> poison(resultSize / sizeof(float), -17.0f);
        const BufferHandle output = MakeBuffer(resultSize, poison.data());
        const BufferHandle inputBuffer = MakeBuffer(inputSize, input);
        DescriptorSetDesc descriptor{};
        descriptor.layout = layout;
        const auto set = m_Device->CreateDescriptorSet(descriptor);
        ASSERT_TRUE(output.IsValid() && inputBuffer.IsValid() && set.IsValid());
        m_Device->UpdateStorageBufferBinding(set, 0, output, 0, resultSize);
        m_Device->UpdateStorageBufferBinding(set, 1, inputBuffer, 0, inputSize);

        auto command = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        command->Begin();
        command->SetPipeline(pipeline);
        command->BindDescriptorSet(0, set, pipeline);
        command->Dispatch(1, 1, 1);
        command->End();
        m_Device->ExecuteCommandLists({command.get()});
        m_Device->WaitForIdle();
        if (void* mapped = m_Device->MapBuffer(output))
        {
            std::memcpy(result, mapped, resultSize);
            m_Device->UnmapBuffer(output);
        }
    }

    std::filesystem::path m_ShaderDir;
    std::unique_ptr<IDevice> m_Device;
    std::vector<BufferHandle> m_Buffers;
};
} // namespace

// A linear sample across a reflected edge is premultiplied: coverage f of radiance R reads (f R, f).
// The surface emits f R per unit of strength once and the sky over the rest. Weighting the sample by
// its cover again gives f^2 R: a dark rim on every reflected skyline.
TEST_F(OceanPlanarReflectionBlendTest, AnEdgeSampleAddsItsRadianceOnce)
{
    constexpr Mathematics::Vector3 kRadiance{2.0f, 4.0f, 8.0f};
    struct Case
    {
        float Coverage;
        float Strength;
    };
    constexpr std::array<Case, kCaseCount> kCases{Case{0.5f, 1.0f}, Case{1.0f, 1.0f}, Case{0.25f, 0.5f},
                                                  Case{0.5f, 3.0f}};
    EmittedProbeInput input{};
    for (uint32_t i = 0; i < kCaseCount; ++i)
    {
        input.Planar[i] = Mathematics::Vector4(kRadiance * kCases[i].Coverage, kCases[i].Coverage);
        input.Strength[i] = kCases[i].Strength;
    }
    EmittedProbeResult result{};
    Run(CompileProbe(kEmittedProbeSource), &input, sizeof(input), &result, sizeof(result));
    for (uint32_t i = 0; i < kCaseCount; ++i)
    {
        SCOPED_TRACE(::testing::Message() << "coverage=" << kCases[i].Coverage << " strength=" << kCases[i].Strength);
        const float cover = kCases[i].Strength * kCases[i].Coverage;
        const float skyShare = std::max(1.0f - cover, 0.0f);
        const float skyWeight = skyShare * (1.0f - kEnvironmentShare);
        const Mathematics::Vector3 expected = kSky * skyWeight + kRadiance * cover;
        for (uint32_t channel = 0; channel < 3; ++channel)
            EXPECT_FLOAT_EQ(result.Emitted[i][channel], expected[channel]) << "channel " << channel;
        EXPECT_FLOAT_EQ(result.Emitted[i].w, skyWeight + cover) << "the emitted weight";
        EXPECT_FLOAT_EQ(result.Shares[i].x, cover) << "the cover";
        EXPECT_FLOAT_EQ(result.Shares[i].y, skyShare * kEnvironmentShare) << "the environment's share";
    }
}

// A reflected ray under the rest level meets the sea again: the sea reflects WaterFresnel at the rest level of the sky
// share up into the sky, and its own radiance takes the rest of that share. The weight is 1 at and above the level
// and runs on with no step just under it.
TEST_F(OceanPlanarReflectionBlendTest, TheSeaTakesTheSkyShareThatTheSecondBounceDoesNotReflect)
{
    constexpr Mathematics::Vector3 kPlanarRadiance{2.0f, 4.0f, 8.0f};
    constexpr float kCover = 0.4f;
    constexpr Mathematics::Vector3 kSeaRadiance{0.1f, 0.2f, 0.3f};
    constexpr float kSkyVisibility = 0.25f;
    constexpr float kF0 = 0.02f;
    constexpr float kFresnelPower = 5.0f;
    constexpr std::array<float, kSecondBounceCaseCount> kReflectedUp{0.0f, 0.5f, -0.34f, -1.0e-4f};
    SecondBounceProbeInput input{};
    input.Planar = Mathematics::Vector4(kPlanarRadiance * kCover, kCover);
    input.Sea = Mathematics::Vector4(kSeaRadiance, kSkyVisibility);
    input.ReflectedUp = Mathematics::Vector4(kReflectedUp[0], kReflectedUp[1], kReflectedUp[2], kReflectedUp[3]);
    input.Fresnel = Mathematics::Vector4(kF0, kFresnelPower, 0.0f, 0.0f);
    SecondBounceProbeResult result{};
    Run(CompileProbe(kSecondBounceProbeSource), &input, sizeof(input), &result, sizeof(result));

    const float skyShare = 1.0f - kCover;
    const float environmentWeight = skyShare * kEnvironmentShare * kSkyVisibility;
    const float skyWeight = skyShare * (1.0f - kEnvironmentShare) * kSkyVisibility;
    const float seaWeight = skyShare * (1.0f - kSkyVisibility);
    const Mathematics::Vector3 expected = kSky * skyWeight + kSeaRadiance * seaWeight + kPlanarRadiance * kCover;
    for (uint32_t channel = 0; channel < 3; ++channel)
        EXPECT_FLOAT_EQ(result.Emitted[channel], expected[channel]) << "channel " << channel;
    EXPECT_FLOAT_EQ(result.Emitted.w, skyWeight + seaWeight + kCover) << "the emitted weight";
    EXPECT_FLOAT_EQ(result.Shares.x, environmentWeight) << "the environment's share";

    const float underTheLevel = kF0 + (1.0f - kF0) * std::pow(1.0f - 0.34f, kFresnelPower);
    EXPECT_FLOAT_EQ(result.Visibility[0], 1.0f) << "at the level";
    EXPECT_FLOAT_EQ(result.Visibility[1], 1.0f) << "above the level";
    EXPECT_NEAR(result.Visibility[2], underTheLevel, 1e-5f) << "under the level: WaterFresnel at the rest level";
    EXPECT_NEAR(result.Visibility[3], 1.0f, 1e-3f) << "just under the level: no step";
}

// A capture texel whose screen point is land holds the scene behind the shore and takes no weight; the texels over
// water share the lookup. A seabed on the plane is water and a ray that misses the plane is land. On the column of
// the dropped texels the kept texels have bilinear weight 0 and share the lookup equally.
TEST_F(OceanPlanarReflectionBlendTest, ACaptureTexelOverLandTakesNoWeight)
{
    using Mathematics::Vector4;
    constexpr float kWaterEye = 640.0f;
    constexpr float kSeabedEye = 900.0f; // behind the water plane: water
    constexpr float kShoreEye = 610.0f;  // in front of the water plane: land
    constexpr float kNoCrossing = -1.0f; // the ray does not reach the water plane
    LookupProbeInput input{};
    // Row 0 (x0 y0, x1 y0) over water, row 1 over the shore.
    input.Blend[0] = Vector4(0.3f, 0.25f, 0.0f, 0.0f);
    input.OpaqueEyeDepth[0] = Vector4(kSeabedEye, kSeabedEye, kShoreEye, kShoreEye);
    input.WaterEyeDepth[0] = Vector4(kWaterEye, kWaterEye, kWaterEye, kWaterEye);
    // All four over water: the plain bilinear weights.
    input.Blend[1] = Vector4(0.3f, 0.25f, 0.0f, 0.0f);
    input.OpaqueEyeDepth[1] = Vector4(kSeabedEye, kSeabedEye, kSeabedEye, kSeabedEye);
    input.WaterEyeDepth[1] = Vector4(kWaterEye, kWaterEye, kWaterEye, kWaterEye);
    // x0 y0: the seabed on the plane; x1 y0: no crossing (the sky above the horizon); x0 y1: the shore.
    input.Blend[2] = Vector4(0.5f, 0.5f, 0.0f, 0.0f);
    input.OpaqueEyeDepth[2] = Vector4(kWaterEye, kSeabedEye, kShoreEye, kSeabedEye);
    input.WaterEyeDepth[2] = Vector4(kWaterEye, kNoCrossing, kWaterEye, kWaterEye);
    // No texel over water: no weight at all.
    input.Blend[3] = Vector4(0.5f, 0.5f, 0.0f, 0.0f);
    input.OpaqueEyeDepth[3] = Vector4(kShoreEye, kShoreEye, kShoreEye, kShoreEye);
    input.WaterEyeDepth[3] = Vector4(kWaterEye, kWaterEye, kWaterEye, kWaterEye);
    // Column x0 over the shore, column x1 over water, and the sample on column x0.
    input.Blend[4] = Vector4(0.0f, 0.25f, 0.0f, 0.0f);
    input.OpaqueEyeDepth[4] = Vector4(kShoreEye, kSeabedEye, kShoreEye, kSeabedEye);
    input.WaterEyeDepth[4] = Vector4(kWaterEye, kWaterEye, kWaterEye, kWaterEye);

    LookupProbeResult result{};
    Run(CompileProbe(kLookupProbeSource), &input, sizeof(input), &result, sizeof(result));

    const std::array<Vector4, kLookupCaseCount> kExpected{
        Vector4(0.7f, 0.3f, 0.0f, 0.0f), Vector4(0.7f * 0.75f, 0.3f * 0.75f, 0.7f * 0.25f, 0.3f * 0.25f),
        Vector4(0.5f, 0.0f, 0.0f, 0.5f), Vector4(0.0f, 0.0f, 0.0f, 0.0f), Vector4(0.0f, 0.5f, 0.0f, 0.5f)};
    for (uint32_t caseIndex = 0; caseIndex < kLookupCaseCount; ++caseIndex)
        for (uint32_t texel = 0; texel < 4; ++texel)
            EXPECT_NEAR(result.Weights[caseIndex][texel], kExpected[caseIndex][texel], 1e-6f)
                << "case " << caseIndex << ", texel " << texel;
}

// A capture texel is over water only when the main view sees water at its four screen pixels, each on its own ray.
// The rays meet the water at different depths, so a gather read in the wrong order keeps a texel over land or drops
// a texel over water. A ray above the horizon does not meet the water, and the sky there drops the texel.
TEST_F(OceanPlanarReflectionBlendTest, ACaptureTexelIsOverWaterOnlyWhenItsFourPixelsAre)
{
    using Mathematics::Vector4;
    constexpr float kLand = 0.97f;       // of the pixel's water eye depth: in front of the plane, past the slack
    constexpr float kShallow = 1.03f;    // behind the plane on its own ray, in front of it on a farther-reaching ray
    constexpr float kDeep = 4.0f;        // behind the plane on every ray of the footprint
    constexpr int32_t kUnderHorizon = 3; // the footprint of pixels 3 and 4 on both axes
    constexpr int32_t kTopRow = 0;       // rows 0 and 1, above the horizon
    const FootprintView view;
    float nearest = std::numeric_limits<float>::max();
    float farthest = 0.0f;
    for (const PixelOffset offset : kGatherOffsets)
    {
        const float waterEye = view.WaterEyeDepth(kUnderHorizon + offset.X, kUnderHorizon + offset.Y);
        nearest = std::min(nearest, waterEye);
        farthest = std::max(farthest, waterEye);
        ASSERT_LE(view.WaterEyeDepth(kUnderHorizon + offset.X, kTopRow + offset.Y), 0.0f)
            << "a top-row ray meets the water";
    }
    ASSERT_GT(nearest, 0.0f) << "a ray of the footprint misses the water";
    ASSERT_LT(farthest, kDeep * nearest) << "the deep seabed is in front of the plane on a footprint ray";

    FootprintProbeInput input{};
    input.InverseProjection = Mathematics::Inverse(view.Projection);
    input.UpView = Vector4(view.UpView, view.WaterHeightOverEye);
    // Cases 0 to 3: land at gather component 0, 1, 2 or 3, the deep seabed at the others.
    for (uint32_t landComponent = 0; landComponent < 4; ++landComponent)
    {
        Vector4 share(kDeep, kDeep, kDeep, kDeep);
        share[landComponent] = kLand;
        input.Screen[landComponent] = FootprintView::Screen(kUnderHorizon, kUnderHorizon);
        input.GatheredRawDepth[landComponent] = view.GatheredRawDepth(kUnderHorizon, kUnderHorizon, share);
    }
    // Case 4: water just behind the plane at all four pixels.
    input.Screen[4] = FootprintView::Screen(kUnderHorizon, kUnderHorizon);
    input.GatheredRawDepth[4] =
        view.GatheredRawDepth(kUnderHorizon, kUnderHorizon, Vector4(kShallow, kShallow, kShallow, kShallow));
    // Case 5: the sky, at the far plane, above the horizon.
    constexpr float kSkyRawDepth = Rendering::ReverseZ::kClearFar;
    input.Screen[5] = FootprintView::Screen(kUnderHorizon, kTopRow);
    input.GatheredRawDepth[5] = Vector4(kSkyRawDepth, kSkyRawDepth, kSkyRawDepth, kSkyRawDepth);

    FootprintProbeResult result{};
    Run(CompileProbe(kFootprintProbeSource), &input, sizeof(input), &result, sizeof(result));

    constexpr std::array<float, kFootprintCaseCount> kExpected{0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    for (uint32_t caseIndex = 0; caseIndex < kFootprintCaseCount; ++caseIndex)
        EXPECT_EQ(result.OverWater[caseIndex], kExpected[caseIndex]) << "case " << caseIndex;
}

// From high over the sea, the water under the horizon lies past the far plane. The background depth there is no
// opaque surface at the far plane, so the capture texel stays over water. Land and the sky still drop it.
TEST_F(OceanPlanarReflectionBlendTest, PastTheFarPlaneTheBackgroundKeepsACaptureTexelOverWater)
{
    using Mathematics::Vector4;
    constexpr int32_t kUnderHorizon = 3;
    constexpr int32_t kTopRow = 0;
    constexpr std::array<int32_t, 3> kUnderHorizonColumns{0, 2, 4};
    constexpr float kLandEyeDepth = 100.0f;
    FootprintView view;
    view.WaterHeightOverEye = -5000.0f;
    for (const int32_t column : kUnderHorizonColumns)
        for (const PixelOffset offset : kGatherOffsets)
            ASSERT_GT(view.WaterEyeDepth(column + offset.X, kUnderHorizon + offset.Y), kFootprintFarPlane)
                << "a footprint ray meets the water in front of the far plane";

    constexpr float kBackground = Rendering::ReverseZ::kClearFar;
    const Vector4 background(kBackground, kBackground, kBackground, kBackground);
    FootprintProbeInput input{};
    input.InverseProjection = Mathematics::Inverse(view.Projection);
    input.UpView = Vector4(view.UpView, view.WaterHeightOverEye);
    // Cases 0 to 2: the background at all four pixels under the horizon.
    for (uint32_t caseIndex = 0; caseIndex < kUnderHorizonColumns.size(); ++caseIndex)
    {
        input.Screen[caseIndex] = FootprintView::Screen(kUnderHorizonColumns[caseIndex], kUnderHorizon);
        input.GatheredRawDepth[caseIndex] = background;
    }
    // Case 3: the background above the horizon.
    input.Screen[3] = FootprintView::Screen(kUnderHorizon, kTopRow);
    input.GatheredRawDepth[3] = background;
    // Case 4: land at all four pixels; case 5: land at gather component 0, the background at the others.
    Vector4 land;
    for (uint32_t component = 0; component < 4; ++component)
        land[component] = view.RawDepth(kUnderHorizon + kGatherOffsets[component].X,
                                        kUnderHorizon + kGatherOffsets[component].Y, kLandEyeDepth);
    input.Screen[4] = FootprintView::Screen(kUnderHorizon, kUnderHorizon);
    input.GatheredRawDepth[4] = land;
    input.Screen[5] = FootprintView::Screen(kUnderHorizon, kUnderHorizon);
    input.GatheredRawDepth[5] = Vector4(land[0], kBackground, kBackground, kBackground);

    FootprintProbeResult result{};
    Run(CompileProbe(kFootprintProbeSource), &input, sizeof(input), &result, sizeof(result));

    constexpr std::array<float, kFootprintCaseCount> kExpected{1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f};
    for (uint32_t caseIndex = 0; caseIndex < kFootprintCaseCount; ++caseIndex)
        EXPECT_EQ(result.OverWater[caseIndex], kExpected[caseIndex]) << "case " << caseIndex;
}

// The capture renders without the TAA jitter. A view-space point that the jittered projection puts at screen UV u
// lies at OceanUnjitteredScreenUV(u, jitter) in the unjittered raster, where the plain projection puts it.
TEST_F(OceanPlanarReflectionBlendTest, TheUnjitteredScreenUVTakesOutTheJitter)
{
    using Mathematics::Vector3;
    struct Case
    {
        Vector3 Point;
        float JitterX;
        float JitterY;
    };
    const std::array<Case, kJitterCaseCount> kCases{Case{Vector3(1.5f, -0.7f, 12.0f), 0.0013f, -0.0021f},
                                                    Case{Vector3(-4.0f, 2.5f, 40.0f), -0.0017f, 0.0009f}};
    const Mathematics::Matrix4x4 projection =
        Mathematics::MakePerspectiveLH_ZO_ReverseZ(Mathematics::ToRadians(60.0f), 16.0f / 9.0f, 0.1f, 10000.0f);
    JitterProbeInput input{};
    std::array<Mathematics::Vector2, kJitterCaseCount> expected{};
    for (uint32_t caseIndex = 0; caseIndex < kJitterCaseCount; ++caseIndex)
    {
        const Case& jitterCase = kCases[caseIndex];
        Mathematics::Matrix4x4 jittered = projection;
        Engine::Renderer::ApplyNdcJitter(jittered, jitterCase.JitterX, jitterCase.JitterY);
        const Mathematics::Vector2 jitteredUV = ScreenUV(jittered, jitterCase.Point);
        input.Jittered[caseIndex] =
            Mathematics::Vector4(jitteredUV.x, jitteredUV.y, jitterCase.JitterX, jitterCase.JitterY);
        expected[caseIndex] = ScreenUV(projection, jitterCase.Point);
    }

    JitterProbeResult result{};
    Run(CompileProbe(kJitterProbeSource), &input, sizeof(input), &result, sizeof(result));

    for (uint32_t caseIndex = 0; caseIndex < kJitterCaseCount; ++caseIndex)
    {
        EXPECT_NEAR(result.Unjittered[caseIndex].x, expected[caseIndex].x, 2e-6f) << "case " << caseIndex;
        EXPECT_NEAR(result.Unjittered[caseIndex].y, expected[caseIndex].y, 2e-6f) << "case " << caseIndex;
    }
}
