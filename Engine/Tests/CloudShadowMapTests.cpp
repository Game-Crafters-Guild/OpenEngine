// Where the volumetric clouds' shadow map lies in the world (CloudShadowMap.h), and how a point of the world reads it
// (cloud_shadow.glsl, through its probe).

#include <gtest/gtest.h>

#include "Engine/Rendering/CloudShadowMap.h"
#include "Engine/Rendering/PostProcessSettings.h"

#include "Mathematics/Angle.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#include "TestDeviceHelper.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using GameEngine::Engine::Renderer::CloudShadowProjection;
using GameEngine::Engine::Renderer::CloudShadowSteps;
using GameEngine::Engine::Renderer::CloudShadowSunStrength;
using GameEngine::Engine::Renderer::ComputeCloudShadowProjection;
using GameEngine::Engine::Renderer::kCloudShadowMapSide;
using GameEngine::Engine::Renderer::PostProcessSettings;
using Mathematics::Vector3;
using Mathematics::Vector4;
using Mathematics::WorldPosition;

namespace
{
constexpr double kFloor = 900.0;
constexpr float kDistance = 4000.0f;
constexpr double kTexel = 2.0 * kDistance / kCloudShadowMapSide;

// The unit direction to a sun `elevation` degrees up, toward +X and a little toward +Z.
Vector3 TowardSun(float elevation)
{
    const float e = Mathematics::ToRadians(elevation);
    return Vector3{std::cos(e) * 0.8f, std::sin(e), std::cos(e) * 0.6f};
}

// How far a center is from the world's lattice of texels, in meters.
double OffLattice(double meters)
{
    return std::abs(meters - std::round(meters / kTexel) * kTexel);
}
} // namespace

TEST(CloudShadowMap, TheMapReachesTheShadowDistanceAroundTheSunRayThroughTheEye)
{
    const WorldPosition eye{120.0, 40.0, -300.0};
    const Vector3 sun = TowardSun(45.0f);
    const auto projection = ComputeCloudShadowProjection(eye, sun, kFloor, kDistance);
    ASSERT_TRUE(projection);
    EXPECT_FLOAT_EQ(projection->Span, 2.0f * kDistance);
    EXPECT_EQ(projection->Center.Y, kFloor);
    // At 45 degrees the ray goes as far sideways as it goes up.
    EXPECT_NEAR(projection->Center.X, eye.X + 0.8 * (kFloor - eye.Y), 0.5 * kTexel + 1e-3);
    EXPECT_NEAR(projection->Center.Z, eye.Z + 0.6 * (kFloor - eye.Y), 0.5 * kTexel + 1e-3);
    EXPECT_NEAR(projection->PathPerHeight, std::sqrt(2.0f), 1e-5f);
}

// The shadow must not crawl over the ground: whatever the eye and the sun do, the map's texels are the same places of
// the world, also far from the world's origin.
TEST(CloudShadowMap, TheMapMovesByWholeTexelsOfTheWorld)
{
    for (const double away : {0.0, 300000.0, -5.0e6})
        for (int step = 0; step < 40; ++step)
        {
            const WorldPosition eye{away + 3.7 * step, 10.0 + 1.3 * step, away - 2.9 * step};
            const auto projection =
                ComputeCloudShadowProjection(eye, TowardSun(30.0f + 0.1f * static_cast<float>(step)), kFloor, kDistance);
            ASSERT_TRUE(projection);
            EXPECT_LT(OffLattice(projection->Center.X), 1e-6) << away << " step " << step;
            EXPECT_LT(OffLattice(projection->Center.Z), 1e-6) << away << " step " << step;
        }
}

TEST(CloudShadowMap, AnEyeAboveTheLayersFloorLooksAtTheMapUnderIt)
{
    const WorldPosition eye{500.0, 3000.0, 800.0};
    const auto projection = ComputeCloudShadowProjection(eye, TowardSun(30.0f), kFloor, kDistance);
    ASSERT_TRUE(projection);
    EXPECT_NEAR(projection->Center.X, eye.X, 0.5 * kTexel);
    EXPECT_NEAR(projection->Center.Z, eye.Z, 0.5 * kTexel);
}

TEST(CloudShadowMap, ASunAtTheHorizonCastsNoCloudShadowAndAHigherOneFadesItIn)
{
    EXPECT_EQ(CloudShadowSunStrength(TowardSun(-20.0f)), 0.0f);
    EXPECT_EQ(CloudShadowSunStrength(TowardSun(2.0f)), 0.0f);
    EXPECT_EQ(CloudShadowSunStrength(Vector3{0.0f, 0.0f, 0.0f}), 0.0f);
    EXPECT_FLOAT_EQ(CloudShadowSunStrength(TowardSun(15.0f)), 1.0f);
    float last = 0.0f;
    for (float elevation = 3.0f; elevation <= 12.0f; elevation += 0.5f)
    {
        const float strength = CloudShadowSunStrength(TowardSun(elevation));
        EXPECT_GE(strength, last) << elevation;
        last = strength;
    }

    const WorldPosition eye{};
    EXPECT_FALSE(ComputeCloudShadowProjection(eye, TowardSun(-20.0f), kFloor, kDistance));
    EXPECT_FALSE(ComputeCloudShadowProjection(eye, TowardSun(2.0f), kFloor, kDistance));
    EXPECT_FALSE(ComputeCloudShadowProjection(eye, TowardSun(45.0f), kFloor, 0.0f));
    EXPECT_FALSE(ComputeCloudShadowProjection(eye, TowardSun(45.0f), std::numeric_limits<double>::quiet_NaN(), kDistance));
}

TEST(CloudShadowMap, AMarchTakesMoreStepsForALongerRayWithinItsBounds)
{
    EXPECT_EQ(CloudShadowSteps(100.0f, 1.0f), 12);
    EXPECT_EQ(CloudShadowSteps(3000.0f, 1.0f), 20);
    EXPECT_EQ(CloudShadowSteps(3000.0f, 1.5f), 30);
    EXPECT_EQ(CloudShadowSteps(20000.0f, 5.0f), 40);
}

TEST(CloudShadowMap, TheShadowNeedsCloudsThatDrawAndAStrength)
{
    PostProcessSettings settings{};
    settings.CloudsRadius = 9000.0f;
    settings.CloudsThickness = 1400.0f;
    settings.CloudsDensityMultiplier = 1.0f;
    ASSERT_TRUE(settings.IsVolumetricCloudsActive());
    EXPECT_FALSE(settings.IsVolumetricCloudsShadowActive()) << "off by default";
    settings.CloudsShadowStrength = 1.0f;
    EXPECT_TRUE(settings.IsVolumetricCloudsShadowActive());
    settings.CloudsDensityMultiplier = 0.0f;
    EXPECT_FALSE(settings.IsVolumetricCloudsShadowActive());
}

namespace
{
// One probe input, as cloud_shadow_probe.comp reads it.
struct ProbeInput
{
    Vector4 Point; // xyz relative to the render origin, w = the map's transmittance
    Vector4 Plane;
    Vector4 Map;
    Vector4 Size;
};
static_assert(sizeof(ProbeInput) == 64, "ProbeInput mirrors the probe's std430 struct");

struct ProbeOutput
{
    Vector4 Read;   // xy = the texel, z = the sunlight that arrives
    Vector4 Filter; // xy = the texel that the filter's taps come to
};

class CloudShadowProbeTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        ShaderPackage pkg{};
        std::string error;
        ASSERT_TRUE(LoadShaderPkg("Shaders/cloud_shadow_probe.shaderpkg", ShaderSourceKind::SpirV, pkg, &error)) << error;
        m_Layout.debugName = "CloudShadowProbe_SetLayout";
        for (uint32_t i = 0; i < 2u; ++i)
            m_Layout.bindings.push_back({i, DescriptorType::StorageBuffer, 1u, kShaderStageCompute});
        ComputePipelineDesc desc{};
        desc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(pkg.stageBytes.at("cs"));
        desc.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(m_Layout));
        desc.DebugName = "CloudShadowProbe";
        m_Pipeline = m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(desc));
        ASSERT_TRUE(m_Pipeline.IsValid());
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        for (const BufferHandle buffer : m_Buffers)
            m_Device->DestroyBuffer(buffer);
        m_Device->Shutdown();
    }

    BufferHandle HostBuffer(const void* contents, size_t bytes, const char* name)
    {
        BufferDesc desc{};
        desc.size = bytes;
        desc.usage = static_cast<uint32_t>(BufferUsage::Storage);
        desc.memoryUsage = BufferMemoryUsage::Upload;
        desc.debugName = name;
        m_Buffers.push_back(m_Device->CreateBuffer(desc));
        void* mapped = m_Device->MapBuffer(m_Buffers.back());
        std::memcpy(mapped, contents, bytes);
        m_Device->UnmapBuffer(m_Buffers.back());
        return m_Buffers.back();
    }

    // What the probe says of each input; empty when it did not write.
    std::vector<ProbeOutput> Probe(const std::vector<ProbeInput>& inputs)
    {
        std::vector<ProbeOutput> outputs(inputs.size());
        const size_t inBytes = inputs.size() * sizeof(ProbeInput);
        const size_t outBytes = outputs.size() * sizeof(ProbeOutput);
        const BufferHandle in = HostBuffer(inputs.data(), inBytes, "CloudShadowProbe.Inputs");
        const BufferHandle out = HostBuffer(outputs.data(), outBytes, "CloudShadowProbe.Outputs");
        DescriptorSetDesc setDesc{};
        setDesc.layout = m_Layout;
        setDesc.transient = true;
        setDesc.debugName = "CloudShadowProbe.DS";
        const DescriptorSetHandle set = m_Device->CreateDescriptorSet(setDesc);
        m_Device->UpdateStorageBufferBinding(set, 0, in, 0, inBytes);
        m_Device->UpdateStorageBufferBinding(set, 1, out, 0, outBytes);
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->SetPipeline(m_Pipeline);
        cl->BindDescriptorSet(0, set, m_Pipeline);
        cl->Dispatch(static_cast<uint32_t>(2 * inputs.size()), 1, 1);
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
        const void* mapped = m_Device->MapBuffer(out);
        std::memcpy(outputs.data(), mapped, outBytes);
        m_Device->UnmapBuffer(out);
        for (const ProbeOutput& output : outputs)
            if (output.Read.w != 1.0f || output.Filter.w != 1.0f)
                return {};
        return outputs;
    }

    std::unique_ptr<IDevice> m_Device;
    DescriptorSetLayoutDesc m_Layout{};
    PipelineHandle m_Pipeline{};
    std::vector<BufferHandle> m_Buffers;
};

constexpr float kThickness = 1000.0f;

// The words that ShadowData takes for a projection, with the render origin at the world's origin.
ProbeInput InputAt(const CloudShadowProjection& projection, const Vector3& point, float transmittance, float strength)
{
    const float side = static_cast<float>(kCloudShadowMapSide);
    return {Vector4(point.x, point.y, point.z, transmittance),
            Vector4(projection.ShearX, projection.ShearZ, static_cast<float>(projection.Center.Y), 1.0f / kThickness),
            Vector4(static_cast<float>(projection.Center.X), static_cast<float>(projection.Center.Z),
                    1.0f / projection.Span, strength),
            Vector4(side, side, 0.0f, 0.0f)};
}
} // namespace

// Points on one sun ray stand in the shadow of the same cloud: they read one texel, at any height under the layer.
TEST_F(CloudShadowProbeTest, PointsOnOneSunRayReadOneTexel)
{
    const Vector3 sun = TowardSun(35.0f);
    const auto projection = ComputeCloudShadowProjection(WorldPosition{}, sun, kFloor, kDistance);
    ASSERT_TRUE(projection);
    const Vector3 foot{300.0f, 0.0f, -450.0f};
    std::vector<ProbeInput> inputs;
    for (const float along : {0.0f, 50.0f, 400.0f, 1200.0f})
        inputs.push_back(InputAt(*projection, foot + sun * along, 0.5f, 1.0f));
    const std::vector<ProbeOutput> outputs = Probe(inputs);
    ASSERT_EQ(outputs.size(), inputs.size());
    const double floorX = foot.x + projection->ShearX * kFloor;
    const double floorZ = foot.z + projection->ShearZ * kFloor;
    const double texelX = (floorX - projection->Center.X) / kTexel + 0.5 * kCloudShadowMapSide - 0.5;
    const double texelZ = (floorZ - projection->Center.Z) / kTexel + 0.5 * kCloudShadowMapSide - 0.5;
    for (const ProbeOutput& output : outputs)
    {
        EXPECT_NEAR(output.Read.x, texelX, 0.01);
        EXPECT_NEAR(output.Read.y, texelZ, 0.01);
        EXPECT_NEAR(output.Read.z, 0.5f, 1e-3f) << "the whole layer is over the point";
        // The filter is centered on the point: the taps' mean place is the place it was asked for.
        EXPECT_NEAR(output.Filter.x, output.Read.x, 0.02);
        EXPECT_NEAR(output.Filter.y, output.Read.y, 0.02);
    }
}

// The filter blends its four reads in the order in which it takes them. Over a map that is bilinear in its texel
// coordinates the filter gives the map's value at the point, and with two reads changed over it gives another.
TEST_F(CloudShadowProbeTest, TheFilterBlendsItsFourReadsInTheirOrder)
{
    const auto projection = ComputeCloudShadowProjection(WorldPosition{}, Vector3{0.0f, 1.0f, 0.0f}, kFloor, kDistance);
    ASSERT_TRUE(projection);
    std::vector<ProbeInput> inputs;
    for (const Vector3& point : {Vector3{300.0f, 0.0f, -450.0f}, Vector3{303.3f, 0.0f, -441.1f},
                                 Vector3{-1207.9f, 0.0f, 88.6f}, Vector3{61.7f, 0.0f, 2010.4f}})
        inputs.push_back(InputAt(*projection, point, 0.5f, 1.0f));
    const std::vector<ProbeOutput> outputs = Probe(inputs);
    ASSERT_EQ(outputs.size(), inputs.size());
    float mostUneven = 0.0f;
    for (const ProbeOutput& output : outputs)
    {
        const float x = output.Read.x;
        const float y = output.Read.y;
        mostUneven = std::max(mostUneven, std::abs((x - std::floor(x)) - (y - std::floor(y))));
        EXPECT_NEAR(output.Filter.z, x + 3.0f * y + 0.25f * x * y, 0.05f);
    }
    EXPECT_GT(mostUneven, 0.2f) << "positive control: a point between texels, unevenly along the two axes";
}

// A mountain in the layer has only a part of it overhead, and what stands above the clouds is in the sun.
TEST_F(CloudShadowProbeTest, TheShadowEndsWithinTheLayer)
{
    const auto projection = ComputeCloudShadowProjection(WorldPosition{}, Vector3{0.0f, 1.0f, 0.0f}, kFloor, kDistance);
    ASSERT_TRUE(projection);
    const float floor = static_cast<float>(kFloor);
    const std::vector<ProbeOutput> outputs =
        Probe({InputAt(*projection, {0.0f, floor, 0.0f}, 0.25f, 1.0f),
               InputAt(*projection, {0.0f, floor + 0.5f * kThickness, 0.0f}, 0.25f, 1.0f),
               InputAt(*projection, {0.0f, floor + kThickness, 0.0f}, 0.25f, 1.0f),
               InputAt(*projection, {0.0f, floor + 3.0f * kThickness, 0.0f}, 0.25f, 1.0f)});
    ASSERT_EQ(outputs.size(), 4u);
    EXPECT_NEAR(outputs[0].Read.z, 0.25f, 1e-3f);
    EXPECT_NEAR(outputs[1].Read.z, 0.5f, 1e-3f);
    EXPECT_NEAR(outputs[2].Read.z, 1.0f, 1e-3f);
    EXPECT_NEAR(outputs[3].Read.z, 1.0f, 1e-3f);
}

// The strength scales what the clouds take, and the shadow has faded out where the map ends.
TEST_F(CloudShadowProbeTest, TheShadowTakesItsStrengthAndFadesOutAtItsDistance)
{
    const auto projection = ComputeCloudShadowProjection(WorldPosition{}, Vector3{0.0f, 1.0f, 0.0f}, kFloor, kDistance);
    ASSERT_TRUE(projection);
    const std::vector<ProbeOutput> outputs = Probe({InputAt(*projection, {0.0f, 0.0f, 0.0f}, 0.2f, 1.0f),
                                                    InputAt(*projection, {0.0f, 0.0f, 0.0f}, 0.2f, 0.5f),
                                                    InputAt(*projection, {0.0f, 0.0f, 0.0f}, 0.2f, 0.0f),
                                                    InputAt(*projection, {0.75f * kDistance, 0.0f, 0.0f}, 0.2f, 1.0f),
                                                    InputAt(*projection, {0.9f * kDistance, 0.0f, 0.0f}, 0.2f, 1.0f),
                                                    InputAt(*projection, {kDistance, 0.0f, 0.0f}, 0.2f, 1.0f),
                                                    InputAt(*projection, {0.0f, 0.0f, 3.0f * kDistance}, 0.2f, 1.0f)});
    ASSERT_EQ(outputs.size(), 7u);
    EXPECT_NEAR(outputs[0].Read.z, 0.2f, 1e-3f);
    EXPECT_NEAR(outputs[1].Read.z, 0.6f, 1e-3f);
    EXPECT_EQ(outputs[2].Read.z, 1.0f);
    EXPECT_NEAR(outputs[3].Read.z, 0.2f, 1e-3f);
    EXPECT_GT(outputs[4].Read.z, 0.3f);
    EXPECT_LT(outputs[4].Read.z, 0.9f);
    EXPECT_NEAR(outputs[5].Read.z, 1.0f, 1e-3f);
    EXPECT_EQ(outputs[6].Read.z, 1.0f);
}
