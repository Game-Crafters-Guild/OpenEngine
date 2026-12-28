// Device coverage for the volumetric clouds' shader functions, through their probes: GE_CloudInScatter
// (volumetric_clouds_inscatter.glsl), the light of one point of a cloud; volumetric_clouds_half_rate.glsl, the pixels
// that the march draws in a frame; volumetric_clouds_sun_samples.glsl, where the march reads the cloud toward the sun;
// volumetric_clouds_detail_noise.glsl, the noise that the samples toward the sun leave out; and
// volumetric_clouds_resolve.glsl, which completes the view.

#include <gtest/gtest.h>

#include "Mathematics/Vector4.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#include "TestDeviceHelper.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using Mathematics::Vector4;

namespace
{

// One probe input, as volumetric_clouds_inscatter_probe.comp reads it. The look is the component's defaults.
struct InScatterInput
{
    float SunDepth = 0.0f;
    float SkyDepth = 0.0f;
    float LocalDepth = 0.0f;
    float CosAngle = 0.0f;
    float DarknessThreshold = 0.2f;
    float PhaseForward = 0.83f;
    float PhaseBack = 0.3f;
    float PhaseBase = 0.8f;
    float PhaseFactor = 0.15f;
    float MultipleScattering = 1.0f;
    float Padding[2] = {};
};
static_assert(sizeof(InScatterInput) == 48, "InScatterInput mirrors the probe's std430 struct");

// The light of single scattering: the first order, with the darkness threshold as its floor.
double SingleScattering(const InScatterInput& i)
{
    const auto lobe = [&i](double g) {
        return (1.0 - g * g) / (4.0 * 3.1415 * std::pow(1.0 + g * g - 2.0 * g * i.CosAngle, 1.5));
    };
    const double phase = i.PhaseBase + (0.5 * lobe(i.PhaseForward) + 0.5 * lobe(-i.PhaseBack)) * i.PhaseFactor;
    return (i.DarknessThreshold + std::exp(-double(i.SunDepth)) * (1.0 - i.DarknessThreshold)) * phase;
}

// One probe input, as volumetric_clouds_half_rate_probe.comp reads it.
struct HalfRateInput
{
    int32_t TexelPhase[4] = {}; // xy = the march texel, z = the phase
    float Size[2] = {};
    float Depths[2] = {};
};
static_assert(sizeof(HalfRateInput) == 32, "HalfRateInput mirrors the probe's std430 struct");

// One probe input, as volumetric_clouds_sun_samples_probe.comp reads it.
struct SunSampleInput
{
    int32_t Index = 0;
    int32_t Count = 1;
    float Way = 0.0f;       // meters from the point through the layer toward the sun
    float Thickness = 0.0f; // of the layer, meters
};
static_assert(sizeof(SunSampleInput) == 16, "SunSampleInput mirrors the probe's std430 struct");

// One probe input, as volumetric_clouds_detail_noise_probe.comp reads it.
struct DetailNoiseInput
{
    int32_t Texel[3] = {};
    int32_t AsksForConstants = 0;
};
static_assert(sizeof(DetailNoiseInput) == 16, "DetailNoiseInput mirrors the probe's std430 vector");

// What the ray of a probe pixel meets, as volumetric_clouds_resolve_probe.comp reads it.
enum class CloudRay : int32_t
{
    MeetsClouds = 0,
    MeetsClearAir = 1, // the ray crosses the volume and gathers no cloud
    MissesTheVolume = 2,
};

// One probe input, as volumetric_clouds_resolve_probe.comp reads it.
struct ResolveInput
{
    int32_t Pixel[2] = {};
    int32_t Columns[2] = {}; // the object's first column and the one past its last
    int32_t Size[2] = {24, 24};
    int32_t Frames = 1;
    int32_t Gap = 0; // 1 = the columns are a gap in the object
    float HistoryWeight = 0.85f;
    float Drift = 0.0f;          // what the sky's transmittance gains in a frame
    int32_t WritesTheMarch = 0;  // 1 = the probe writes the march of the pixel: x = its B, y = its surface distance
    CloudRay Ray = CloudRay::MeetsClouds;
    // The object's distance in meters. A ray that meets the volume enters it 790 m away and has the march's first
    // sample 800 m away, and an object takes all of the sky's clouds 400 m past it.
    float Distance = 10.0f;
    float CameraMotion = 0.0f; // how far the camera moves the object across the view in a frame, in pixels
    float ObjectMotion = 0.0f;      // how far the object moves across the view by itself in a frame, in pixels
    float DistancePerColumn = 0.0f; // how much farther each next column of the object is, in meters
};
static_assert(sizeof(ResolveInput) == 64, "ResolveInput mirrors the probe's std430 struct");

class CloudProbeTest : public ::testing::Test
{
  protected:
    explicit CloudProbeTest(const char* shaderPkg) : m_ShaderPkg(shaderPkg) {}

    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";

        ShaderPackage pkg{};
        std::string err;
        if (!LoadShaderPkg(m_ShaderPkg, ShaderSourceKind::SpirV, pkg, &err))
            FAIL() << m_ShaderPkg << " not available: " << err;
        const auto itCs = pkg.stageBytes.find("cs");
        ASSERT_NE(itCs, pkg.stageBytes.end());

        m_Layout.debugName = "CloudProbe_SetLayout";
        for (uint32_t i = 0; i < 2u; ++i)
            m_Layout.bindings.push_back({i, DescriptorType::StorageBuffer, 1u, kShaderStageCompute});
        ComputePipelineDesc cd{};
        cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(itCs->second);
        cd.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(m_Layout));
        cd.DebugName = "CloudProbe";
        m_Pipeline = m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(cd));
        ASSERT_TRUE(m_Pipeline.IsValid());
    }

    void TearDown() override
    {
        for (BufferHandle& b : m_Buffers)
            if (b.IsValid())
                m_Device->DestroyBuffer(b);
        if (m_Device)
            m_Device->Shutdown();
    }

    BufferHandle MakeHostBuffer(size_t bytes, const char* name)
    {
        BufferDesc d{};
        d.size = bytes;
        d.usage = static_cast<uint32_t>(BufferUsage::Storage) | static_cast<uint32_t>(BufferUsage::TransferDst);
        d.memoryUsage = BufferMemoryUsage::Upload;
        d.debugName = name;
        BufferHandle h = m_Device->CreateBuffer(d);
        m_Buffers.push_back(h);
        return h;
    }

    // What the probe writes for each input; empty when it did not write.
    template <typename Input>
    std::vector<Vector4> DeviceOutputs(const std::vector<Input>& inputs)
    {
        const size_t inBytes = inputs.size() * sizeof(Input);
        const size_t outBytes = inputs.size() * sizeof(float) * 4u;
        BufferHandle inBuf = MakeHostBuffer(inBytes, "CloudProbe.Inputs");
        void* mapped = m_Device->MapBuffer(inBuf);
        if (!mapped)
            return {};
        std::memcpy(mapped, inputs.data(), inBytes);
        m_Device->UnmapBuffer(inBuf);

        BufferHandle outBuf = MakeHostBuffer(outBytes, "CloudProbe.Outputs");
        mapped = m_Device->MapBuffer(outBuf);
        if (!mapped)
            return {};
        std::memset(mapped, 0, outBytes);
        m_Device->UnmapBuffer(outBuf);

        DescriptorSetDesc setDesc{};
        setDesc.layout = m_Layout;
        setDesc.transient = true;
        setDesc.debugName = "CloudProbe.DS";
        DescriptorSetHandle ds = m_Device->CreateDescriptorSet(setDesc);
        m_Device->UpdateStorageBufferBinding(ds, 0, inBuf, 0, inBytes);
        m_Device->UpdateStorageBufferBinding(ds, 1, outBuf, 0, outBytes);

        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->SetPipeline(m_Pipeline);
        cl->BindDescriptorSet(0, ds, m_Pipeline);
        cl->Dispatch(static_cast<uint32_t>(inputs.size()), 1, 1);
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();

        std::vector<Vector4> out(inputs.size());
        mapped = m_Device->MapBuffer(outBuf);
        if (!mapped)
            return {};
        std::memcpy(out.data(), mapped, outBytes);
        m_Device->UnmapBuffer(outBuf);
        for (const Vector4& written : out)
            if (written.w != 1.0f)
                return {};
        return out;
    }

    const char* m_ShaderPkg;
    std::unique_ptr<IDevice> m_Device;
    DescriptorSetLayoutDesc m_Layout{};
    PipelineHandle m_Pipeline{};
    std::vector<BufferHandle> m_Buffers;
};

// An output is the light of the point: x = of the sun, y = of the sky.
class VolumetricCloudsInScatterTest : public CloudProbeTest
{
  protected:
    VolumetricCloudsInScatterTest() : CloudProbeTest("Shaders/volumetric_clouds_inscatter_probe.shaderpkg") {}
};

// An output is the pixel of the view (x, y) and whether the two depths match (z).
class VolumetricCloudsHalfRateTest : public CloudProbeTest
{
  protected:
    VolumetricCloudsHalfRateTest() : CloudProbeTest("Shaders/volumetric_clouds_half_rate_probe.shaderpkg") {}
};

// An output is how far from the point the sample lies (x) and the length of the stretch that it stands for (y).
class VolumetricCloudsSunSamplesTest : public CloudProbeTest
{
  protected:
    VolumetricCloudsSunSamplesTest() : CloudProbeTest("Shaders/volumetric_clouds_sun_samples_probe.shaderpkg") {}

    std::vector<Vector4> SamplesOf(int32_t count, float way, float thickness)
    {
        std::vector<SunSampleInput> inputs;
        for (int32_t index = 0; index < count; ++index)
            inputs.push_back({index, count, way, thickness});
        return DeviceOutputs(inputs);
    }
};

// An output is the three channels of a texel before they are stretched to [0,1] (x, y, z), or the mean (x) and the
// volume's resolution (y).
class VolumetricCloudsDetailNoiseTest : public CloudProbeTest
{
  protected:
    VolumetricCloudsDetailNoiseTest() : CloudProbeTest("Shaders/volumetric_clouds_detail_noise_probe.shaderpkg") {}
};

// An output is the transmittance that the pixel shows (x), the one that a march of the pixel itself would give (y), and
// the light energy of the sun that the pixel shows (z).
class VolumetricCloudsResolveTest : public CloudProbeTest
{
  protected:
    VolumetricCloudsResolveTest() : CloudProbeTest("Shaders/volumetric_clouds_resolve_probe.shaderpkg") {}

    // Four frames in a row, so that every phase of the march is the last one once.
    static void AddFrames(std::vector<ResolveInput>& inputs, ResolveInput input)
    {
        for (int32_t frames = 33; frames < 37; ++frames)
        {
            input.Frames = frames;
            inputs.push_back(input);
        }
    }

    // Every pixel of the object in its last frame, in two rows, after 13 to 16 frames of motion.
    static void AddObjectPixels(std::vector<ResolveInput>& inputs, ResolveInput input)
    {
        for (int32_t frames = 13; frames < 17; ++frames)
        {
            input.Frames = frames;
            const auto shift = static_cast<int32_t>(std::floor((input.ObjectMotion - input.CameraMotion) * (frames - 1)));
            for (const int32_t row : {8, 9})
                for (int32_t column = input.Columns[0] + shift; column < input.Columns[1] + shift; ++column)
                {
                    input.Pixel[0] = column;
                    input.Pixel[1] = row;
                    inputs.push_back(input);
                }
        }
    }

    // Exactly no clouds: no light and a transmittance of 1, which no average of the taps or of a history gives.
    void ExpectShowsNoClouds(const std::vector<ResolveInput>& inputs)
    {
        const std::vector<Vector4> shown = DeviceOutputs(inputs);
        ASSERT_EQ(shown.size(), inputs.size()) << "the probe did not write";
        for (size_t i = 0; i < inputs.size(); ++i)
        {
            EXPECT_EQ(shown[i].z, 0.0f) << "pixel " << inputs[i].Pixel[0] << ", " << inputs[i].Pixel[1] << " after "
                                        << inputs[i].Frames << " frames";
            EXPECT_EQ(shown[i].x, 1.0f) << "pixel " << inputs[i].Pixel[0] << ", " << inputs[i].Pixel[1] << " after "
                                        << inputs[i].Frames << " frames";
        }
    }

    void ExpectShowsItsOwnClouds(const std::vector<ResolveInput>& inputs, float tolerance)
    {
        const std::vector<Vector4> shown = DeviceOutputs(inputs);
        ASSERT_EQ(shown.size(), inputs.size()) << "the probe did not write";
        for (size_t i = 0; i < inputs.size(); ++i)
            EXPECT_NEAR(shown[i].x, shown[i].y, tolerance) << "pixel " << inputs[i].Pixel[0] << ", " << inputs[i].Pixel[1]
                                                           << " after " << inputs[i].Frames << " frames";
    }
};

} // namespace

// With no share of the further orders the sun's light is that of single scattering, at every depth and angle: a scene
// that sets MultipleScattering to 0 keeps its look.
TEST_F(VolumetricCloudsInScatterTest, WithoutMultipleScatteringTheSunsLightIsSingleScattering)
{
    std::vector<InScatterInput> inputs;
    for (const float depth : {0.0f, 0.3f, 1.0f, 4.0f, 20.0f})
        for (const float cosAngle : {-1.0f, -0.4f, 0.0f, 0.7f, 1.0f})
        {
            InScatterInput& i = inputs.emplace_back();
            i.SunDepth = depth;
            i.CosAngle = cosAngle;
            i.MultipleScattering = 0.0f;
        }
    const std::vector<Vector4> light = DeviceOutputs(inputs);
    ASSERT_EQ(light.size(), inputs.size()) << "the probe did not write";
    for (size_t i = 0; i < inputs.size(); ++i)
        EXPECT_NEAR(light[i].x, SingleScattering(inputs[i]), SingleScattering(inputs[i]) * 1e-4)
            << "depth " << inputs[i].SunDepth << ", cosine " << inputs[i].CosAngle;
}

// The further orders reach deeper than the first: a point deep in a cloud is brighter with them, by more the deeper it
// lies, and the light still falls with every step into the cloud.
TEST_F(VolumetricCloudsInScatterTest, FurtherOrdersLightTheDepthOfACloud)
{
    std::vector<InScatterInput> inputs;
    for (const float depth : {0.0f, 1.0f, 2.0f, 4.0f, 8.0f})
    {
        InScatterInput& i = inputs.emplace_back();
        i.SunDepth = depth;
        i.LocalDepth = 10.0f;
        i.DarknessThreshold = 0.0f;
    }
    const std::vector<Vector4> light = DeviceOutputs(inputs);
    ASSERT_EQ(light.size(), inputs.size()) << "the probe did not write";
    double gain = 0.0;
    for (size_t i = 1; i < inputs.size(); ++i)
    {
        EXPECT_LT(light[i].x, light[i - 1].x) << "depth " << inputs[i].SunDepth;
        const double ratio = light[i].x / SingleScattering(inputs[i]);
        EXPECT_GT(ratio, gain) << "depth " << inputs[i].SunDepth;
        gain = ratio;
    }
    EXPECT_GT(gain, 10.0) << "eight optical depths in, the first order has nothing left";
}

// The thin rim of a cloud is darker than its body where the sun stands behind the viewer, and not where the viewer
// looks toward the sun.
TEST_F(VolumetricCloudsInScatterTest, AThinRimIsDarkerOnlyAwayFromTheSun)
{
    std::vector<InScatterInput> inputs(4);
    inputs[0].CosAngle = inputs[1].CosAngle = -1.0f;
    inputs[2].CosAngle = inputs[3].CosAngle = 1.0f;
    inputs[1].LocalDepth = inputs[3].LocalDepth = 10.0f;
    const std::vector<Vector4> light = DeviceOutputs(inputs);
    ASSERT_EQ(light.size(), inputs.size()) << "the probe did not write";
    EXPECT_LT(light[0].x, light[1].x * 0.8f);
    EXPECT_NEAR(light[2].x, light[3].x, light[3].x * 1e-4f);
}

// The sky lights a point in the open in full, and less under more cloud; what comes from below keeps the base of the
// deepest cloud from going black.
TEST_F(VolumetricCloudsInScatterTest, TheSkysLightFallsWithTheCloudOverhead)
{
    std::vector<InScatterInput> inputs;
    for (const float depth : {0.0f, 0.5f, 2.0f, 6.0f, 60.0f})
        inputs.emplace_back().SkyDepth = depth;
    const std::vector<Vector4> light = DeviceOutputs(inputs);
    ASSERT_EQ(light.size(), inputs.size()) << "the probe did not write";
    EXPECT_NEAR(light[0].y, 1.0f, 1e-5f);
    for (size_t i = 1; i < light.size(); ++i)
        EXPECT_LT(light[i].y, light[i - 1].y) << "depth " << inputs[i].SkyDepth;
    EXPECT_GT(light.back().y, 0.2f);
}

// Four frames in a row march every pixel of a block once, and an odd size's last texels stay inside the view.
TEST_F(VolumetricCloudsHalfRateTest, FourPhasesMarchEveryPixelOfABlockOnce)
{
    std::vector<HalfRateInput> inputs;
    for (int32_t phase = 0; phase < 4; ++phase)
        inputs.push_back({{7, 4, phase, 0}, {101.0f, 51.0f}, {}});
    for (int32_t phase = 0; phase < 4; ++phase)
        inputs.push_back({{50, 25, phase, 0}, {101.0f, 51.0f}, {}});
    const std::vector<Vector4> marched = DeviceOutputs(inputs);
    ASSERT_EQ(marched.size(), inputs.size()) << "the probe did not write";

    bool seen[2][2] = {};
    for (size_t i = 0; i < 4; ++i)
    {
        const int x = static_cast<int>(marched[i].x) - 14;
        const int y = static_cast<int>(marched[i].y) - 8;
        ASSERT_TRUE(x == 0 || x == 1) << x;
        ASSERT_TRUE(y == 0 || y == 1) << y;
        EXPECT_FALSE(seen[y][x]) << "phase " << i << " marches a pixel again";
        seen[y][x] = true;
    }
    for (size_t i = 4; i < 8; ++i)
    {
        EXPECT_EQ(marched[i].x, 100.0f);
        EXPECT_EQ(marched[i].y, 50.0f);
    }
}

// The sky does not match a surface, however far; two surfaces match within a factor of two of distance.
TEST_F(VolumetricCloudsHalfRateTest, DepthsMatchWhereTheViewEndsAboutAsFarAway)
{
    const auto depths = [](float a, float b) { return HalfRateInput{{}, {1.0f, 1.0f}, {a, b}}; };
    const std::vector<HalfRateInput> inputs = {depths(0.0f, 0.0f), depths(0.01f, 0.008f), depths(0.0f, 1e-5f),
                                               depths(0.01f, 0.004f)};
    const std::vector<Vector4> out = DeviceOutputs(inputs);
    ASSERT_EQ(out.size(), inputs.size()) << "the probe did not write";
    EXPECT_EQ(out[0].z, 1.0f);
    EXPECT_EQ(out[1].z, 1.0f);
    EXPECT_EQ(out[2].z, 0.0f);
    EXPECT_EQ(out[3].z, 0.0f);
}

// The stretches lie end to end from the point on, and each holds its sample. Under a high sun they cover the whole way.
TEST_F(VolumetricCloudsSunSamplesTest, TheStretchesCoverTheWayToTheSunOnce)
{
    constexpr float kThickness = 1600.0f;
    for (const int32_t count : {1, 3, 8, 64})
        for (const float way : {40.0f, 900.0f, kThickness})
        {
            SCOPED_TRACE(std::to_string(count) + " samples over " + std::to_string(way) + " m");
            const std::vector<Vector4> samples = SamplesOf(count, way, kThickness);
            ASSERT_EQ(samples.size(), static_cast<size_t>(count)) << "the probe did not write";
            float end = 0.0f;
            for (const Vector4& sample : samples)
            {
                EXPECT_GT(sample.x, end);
                end += sample.y;
                EXPECT_LT(sample.x, end);
            }
            EXPECT_NEAR(end, way, way * 1e-4f);
        }
}

// A low sun shines through the layer for three times its thickness. The cloud around a point shades it all the same,
// by about its own depth, and a cloud farther off than the layer is thick does not.
TEST_F(VolumetricCloudsSunSamplesTest, UnderALowSunTheCloudAroundAPointShadesIt)
{
    constexpr float kThickness = 1600.0f;
    const std::vector<Vector4> samples = SamplesOf(8, 3.0f * kThickness, kThickness);
    ASSERT_EQ(samples.size(), 8u) << "the probe did not write";
    const auto metersOfCloud = [&samples](float from, float to)
    {
        float meters = 0.0f;
        for (const Vector4& sample : samples)
            meters += sample.x >= from && sample.x <= to ? sample.y : 0.0f;
        return meters;
    };
    for (const float depth : {100.0f, 200.0f, 400.0f, 800.0f})
        EXPECT_NEAR(metersOfCloud(0.0f, depth), depth, 0.5f * depth) << "a cloud of " << depth << " m";
    EXPECT_EQ(metersOfCloud(1.1f * kThickness, 3.0f * kThickness), 0.0f);
}

// The samples toward the sun take this mean in place of the detail volume. A mean that is not the volume's own makes
// the shade of every cloud too light or too dark.
TEST_F(VolumetricCloudsDetailNoiseTest, TheMeanIsTheMeanOfTheBakedVolume)
{
    const std::vector<Vector4> constants = DeviceOutputs(std::vector{DetailNoiseInput{{}, 1}});
    ASSERT_EQ(constants.size(), 1u) << "the probe did not write";
    const float mean = constants[0].x;
    const auto resolution = static_cast<int32_t>(constants[0].y);
    ASSERT_GT(resolution, 1);

    std::vector<DetailNoiseInput> inputs;
    for (int32_t z = 0; z < resolution; ++z)
        for (int32_t y = 0; y < resolution; ++y)
            for (int32_t x = 0; x < resolution; ++x)
                inputs.push_back({{x, y, z}, 0});
    const std::vector<Vector4> noise = DeviceOutputs(inputs);
    ASSERT_EQ(noise.size(), inputs.size()) << "the probe did not write";

    // The bake stretches each channel to [0,1] by the least and the most of the whole volume.
    for (float Vector4::* channel : {&Vector4::x, &Vector4::y, &Vector4::z})
    {
        const auto lower = [channel](const Vector4& a, const Vector4& b) { return a.*channel < b.*channel; };
        const auto [least, most] = std::minmax_element(noise.begin(), noise.end(), lower);
        const float low = (*least).*channel;
        const float range = (*most).*channel - low;
        ASSERT_GT(range, 0.1f);
        double sum = 0.0;
        for (const Vector4& texel : noise)
            sum += (texel.*channel - low) / range;
        EXPECT_NEAR(sum / static_cast<double>(noise.size()), mean, 0.03);
    }
}

// A wire in front of the clouds, one pixel wide, keeps the view free of them in every frame, and a gap of one pixel keeps
// showing them: in most frames no marched pixel around it ends as far away.
TEST_F(VolumetricCloudsResolveTest, AnObjectOnePixelWideShowsNoCloudsOfTheSkyAroundIt)
{
    std::vector<ResolveInput> inputs;
    for (const int32_t gap : {0, 1})
        for (const int32_t column : {10, 11})
            for (const int32_t row : {8, 9})
                for (const int32_t pixel : {column - 1, column, column + 1})
                {
                    ResolveInput input;
                    input.Pixel[0] = pixel;
                    input.Pixel[1] = row;
                    input.Columns[0] = column;
                    input.Columns[1] = column + 1;
                    input.Gap = gap;
                    AddFrames(inputs, input);
                }
    ExpectShowsItsOwnClouds(inputs, 0.02f);
}

// No frame marches the last column of an odd width: it takes the clouds of the pixels beside it that end as far away.
TEST_F(VolumetricCloudsResolveTest, TheLastColumnOfAnOddWidthTakesTheCloudsOfItsOwnDepth)
{
    std::vector<ResolveInput> inputs;
    for (const int32_t row : {8, 9})
    {
        ResolveInput input;
        input.Pixel[0] = 24;
        input.Pixel[1] = row;
        input.Columns[0] = 23;
        input.Columns[1] = 25;
        input.Size[0] = 25;
        AddFrames(inputs, input);
    }
    ExpectShowsItsOwnClouds(inputs, 0.02f);
}

// A history weight of 0 shows this frame's march alone: clouds that change leave no trail.
TEST_F(VolumetricCloudsResolveTest, AHistoryWeightOfZeroKeepsNoHistory)
{
    std::vector<ResolveInput> inputs;
    for (const int32_t pixel : {14, 15})
        for (const int32_t row : {8, 9})
        {
            ResolveInput input;
            input.Pixel[0] = pixel;
            input.Pixel[1] = row;
            input.HistoryWeight = 0.0f;
            input.Drift = 0.02f;
            AddFrames(inputs, input);
        }
    ExpectShowsItsOwnClouds(inputs, 1e-4f);
}

// An object in front of the clouds shows none of them while the camera moves past it by a pixel in a frame: a history
// found at the clouds' distance holds the sky that was behind it.
TEST_F(VolumetricCloudsResolveTest, AnObjectInFrontOfTheCloudsShowsNoneWhileTheCameraMoves)
{
    std::vector<ResolveInput> inputs;
    for (const float weight : {0.85f, 0.94f})
    {
        ResolveInput input;
        input.Columns[0] = 24;
        input.Columns[1] = 30;
        input.Size[0] = 32;
        input.HistoryWeight = weight;
        input.Drift = 0.02f;
        input.CameraMotion = 1.0f;
        AddObjectPixels(inputs, input);
    }
    ExpectShowsNoClouds(inputs);
}

// An object that moves in front of the clouds by a pixel in a frame shows none of them: the camera stands still, so
// the history where the object is now holds the sky that was there before it.
TEST_F(VolumetricCloudsResolveTest, AnObjectThatMovesInFrontOfTheCloudsShowsNone)
{
    std::vector<ResolveInput> inputs;
    for (const float weight : {0.85f, 0.94f})
    {
        ResolveInput input;
        input.Columns[0] = 2;
        input.Columns[1] = 8;
        input.Size[0] = 32;
        input.HistoryWeight = weight;
        input.Drift = 0.02f;
        input.ObjectMotion = 1.0f;
        AddObjectPixels(inputs, input);
    }
    ExpectShowsNoClouds(inputs);
}

// An object one pixel wide in front of the clouds has, in some frames, no marched pixel of its own depth around it; it
// shows none of the sky's clouds in those frames either, while the camera moves or the object moves.
TEST_F(VolumetricCloudsResolveTest, AnObjectOnePixelWideInFrontOfTheCloudsShowsNoneWhileItMoves)
{
    std::vector<ResolveInput> inputs;
    for (const bool cameraMoves : {true, false})
    {
        ResolveInput input;
        input.Columns[0] = cameraMoves ? 24 : 4;
        input.Columns[1] = input.Columns[0] + 1;
        input.Size[0] = 32;
        input.Drift = 0.02f;
        (cameraMoves ? input.CameraMotion : input.ObjectMotion) = 1.0f;
        AddObjectPixels(inputs, input);
    }
    ExpectShowsNoClouds(inputs);
}

// The sky that an object in front of the clouds uncovers as it moves shows its own clouds at once: the history there
// is the object's, which held no clouds.
TEST_F(VolumetricCloudsResolveTest, TheSkyThatAMovingObjectUncoversTakesNoneOfItsHistory)
{
    std::vector<ResolveInput> inputs;
    for (int32_t frames = 13; frames < 17; ++frames)
    {
        ResolveInput input;
        input.Columns[0] = 2;
        input.Columns[1] = 8;
        input.Size[0] = 32;
        input.Frames = frames;
        input.ObjectMotion = 1.0f;
        const int32_t firstColumn = input.Columns[0] + frames - 1; // the object's first column in its last frame
        for (const int32_t row : {8, 9})
            for (int32_t column = firstColumn - 3; column < firstColumn; ++column)
            {
                input.Pixel[0] = column;
                input.Pixel[1] = row;
                inputs.push_back(input);
            }
    }
    ExpectShowsItsOwnClouds(inputs, 1e-4f);
}

// A slope that rises into the clouds shows none of them up to the first sample on its rays, although the marched pixels
// of its own depth beside it, a little farther up the slope, have clouds in front of them.
TEST_F(VolumetricCloudsResolveTest, ASlopeIntoTheCloudsShowsNoneBeforeItsFirstSample)
{
    std::vector<ResolveInput> inputs;
    for (const int32_t row : {8, 9})
        for (int32_t column = 3; column <= 12; ++column)
        {
            ResolveInput input;
            input.Pixel[0] = column;
            input.Pixel[1] = row;
            input.Columns[0] = 2;
            input.Columns[1] = 30;
            input.Size[0] = 32;
            input.Distance = 700.0f; // 800 m, the first sample, at column 12
            input.DistancePerColumn = 10.0f;
            input.Drift = 0.01f;
            AddFrames(inputs, input);
        }
    ExpectShowsNoClouds(inputs);
}

// A ray that gathers no cloud stores, as its mean cloud distance, its first sample where its surface lies at or before
// that sample (so the resolve keeps no history there), a distance nearer than a surface past it, and the far distance
// where it misses the volume.
TEST_F(VolumetricCloudsResolveTest, ARayWithoutCloudsStoresADistanceThatKeepsNoHistoryOnASurfaceBeforeItsFirstSample)
{
    const auto ray = [](CloudRay kind, bool object, float distance) {
        ResolveInput input;
        input.Pixel[0] = 10;
        input.Columns[0] = object ? 10 : 20;
        input.Columns[1] = input.Columns[0] + 1;
        input.Distance = distance;
        input.WritesTheMarch = 1;
        input.Ray = kind;
        return input;
    };
    // At and before the first sample, also between the volume's entry (790 m) and the first sample (800 m).
    const std::vector<ResolveInput> beforeTheFirstSample = {
        ray(CloudRay::MeetsClearAir, true, 10.0f), ray(CloudRay::MeetsClearAir, true, 795.0f),
        ray(CloudRay::MeetsClearAir, true, 800.0f), ray(CloudRay::MeetsClouds, true, 795.0f)};
    const std::vector<ResolveInput> pastTheFirstSample = {ray(CloudRay::MeetsClearAir, true, 900.0f),
                                                          ray(CloudRay::MeetsClearAir, true, 2500.0f)};
    const std::vector<ResolveInput> missesTheVolume = {ray(CloudRay::MissesTheVolume, true, 900.0f),
                                                       ray(CloudRay::MissesTheVolume, false, 0.0f)};

    const std::vector<Vector4> before = DeviceOutputs(beforeTheFirstSample);
    ASSERT_EQ(before.size(), beforeTheFirstSample.size()) << "the probe did not write";
    for (size_t i = 0; i < before.size(); ++i)
    {
        EXPECT_EQ(before[i].x, 800.0f) << "surface at " << before[i].y << " m";
        EXPECT_GE(before[i].x, before[i].y) << "surface at " << before[i].y << " m keeps a history";
    }

    const std::vector<Vector4> past = DeviceOutputs(pastTheFirstSample);
    ASSERT_EQ(past.size(), pastTheFirstSample.size()) << "the probe did not write";
    for (const Vector4& march : past)
    {
        EXPECT_LT(march.x, march.y) << "surface at " << march.y << " m";
        EXPECT_GE(march.x, 790.0f) << "surface at " << march.y << " m";
    }

    const std::vector<Vector4> missed = DeviceOutputs(missesTheVolume);
    ASSERT_EQ(missed.size(), missesTheVolume.size()) << "the probe did not write";
    for (const Vector4& march : missed)
        EXPECT_EQ(march.x, 60000.0f) << "surface at " << march.y << " m";
}

// A surface behind the clouds keeps its history as the sky beside it does: the clouds that change in front of it show
// as late. A wire in the clouds keeps the clouds in front of it in the frames that do not march it, also while the
// camera moves: it finds its history where its surface was, not where the clouds of the sky behind it were.
TEST_F(VolumetricCloudsResolveTest, ASurfaceBehindTheCloudsKeepsItsHistory)
{
    // Each pixel of the object beside a pixel of the sky that the same frames march: 20 or 21.
    std::vector<ResolveInput> inputs;
    for (const int32_t row : {8, 9})
        for (const int32_t pixel : {8, 12, 15})
            for (const int32_t column : {pixel, 20 + (pixel & 1)})
            {
                ResolveInput input;
                input.Pixel[0] = column;
                input.Pixel[1] = row;
                input.Columns[0] = 8;
                input.Columns[1] = 16;
                input.Distance = 2000.0f;
                input.Drift = 0.01f;
                AddFrames(inputs, input);
            }
    const std::vector<Vector4> shown = DeviceOutputs(inputs);
    ASSERT_EQ(shown.size(), inputs.size()) << "the probe did not write";
    for (size_t i = 0; i < inputs.size(); ++i)
    {
        const size_t sky = i - i % 8 + 4 + i % 4; // the pixel of the sky beside it, after the same frames
        EXPECT_NEAR(shown[i].x, shown[sky].x, 1e-5f) << "pixel " << inputs[i].Pixel[0] << ", " << inputs[i].Pixel[1]
                                                     << " after " << inputs[i].Frames << " frames";
        EXPECT_GT(shown[i].y - shown[i].x, 1e-3f) << "pixel " << inputs[i].Pixel[0] << ", " << inputs[i].Pixel[1]
                                                  << " shows the changing clouds at once";
    }

    std::vector<ResolveInput> wire;
    for (const int32_t row : {8, 9})
        for (const int32_t pixel : {10, 11})
        {
            ResolveInput input;
            input.Pixel[0] = pixel;
            input.Pixel[1] = row;
            input.Columns[0] = pixel;
            input.Columns[1] = pixel + 1;
            input.Distance = 900.0f;
            AddFrames(wire, input);
        }
    ExpectShowsItsOwnClouds(wire, 1e-3f);

    std::vector<ResolveInput> passing;
    ResolveInput input;
    input.Columns[0] = 24;
    input.Columns[1] = 25;
    input.Size[0] = 32;
    input.Distance = 900.0f;
    input.CameraMotion = 1.0f;
    AddObjectPixels(passing, input);
    ExpectShowsItsOwnClouds(passing, 0.02f);
}
