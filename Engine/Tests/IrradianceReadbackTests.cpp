// The IBL irradiance on an up-facing surface, read back from the irradiance cube after each bake
// (IrradianceReadbackFeature). Two halves:
//
//   * On the device: a copy of the cube's +Y center texels lands, after its frame's submission,
//     as pi x luminance x 203 lux (the cube stores E / pi in the scene-linear unit), carries the
//     digest of the bake it was read from, holds between copies and moves with the next one; the
//     rest of the face holds another value, so only the center gives the expected reading.
//   * At declaration, against the production SkyEnvironmentSource and
//     SceneReflectionProbeEnvironmentSource, which bake into the same cube: the copy is declared in
//     the bake frame, after the diffuse convolve and reading the cube it writes; a steady
//     environment declares none; a changed sky declares it again; and a readback created after
//     the last bake gets one copy of the resting cube without a bake.
//
// The sky's own LUTs are computed by the pipeline's sky node, which this file does not run, so
// the bake's numbers are not asserted here; the device half asserts the numbers on known texels.

#include <gtest/gtest.h>

#include "Components/Rendering/LightPhotometry.h"
#include "Components/Rendering/SkyEnvironment.h" // Components::SkyMode
#include "EngineLogCapture.h"
#include "Engine/Rendering/IEnvironmentSource.h" // complete type for ImageBasedLightingFeature's unique_ptr
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneReflectionProbeEnvironmentSource.h"
#include "Engine/Rendering/SkyEnvironmentSource.h"
#include "Engine/Rendering/IrradianceReadbackFeature.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Mathematics/HalfFloat.h"
#include "Mathematics/Vector3.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Sky/SkySettings.h"
#include "Rendering/Sky/SkySystem.h"
#include "Rendering/Sky/SkyViewLutDigestState.h"
#include "TestDeviceHelper.h"
#include "Types/ColorUtils.h"
#include "TextureUsagePolicy.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <numbers>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using Engine::Renderer::ImageBasedLightingFeature;
using Engine::Renderer::RenderServices;
using Engine::Renderer::SkyEnvironmentSource;
using Engine::Renderer::IrradianceReadbackFeature;
using Engine::Renderer::SkyRenderFeature;
using Mathematics::Vector3;

namespace
{
constexpr std::string_view kCopyPass = "IBLGen.IrradianceReadback";
constexpr std::string_view kConvolvePass = "IBLGen.DiffuseConvolve";
// ImageBasedLightingFeature::Initialize seeds the irradiance cube with this ambient.
constexpr float kSeedAmbient = 0.1f;

struct FramePools
{
    RenderGraph::RGResourcePool Persistent;
    RenderGraph::RGTransientPool Transient;
    RenderGraph::RGUploadRing Ring;
    explicit FramePools(IDevice* d) : Persistent(d), Transient(d), Ring(d, 2, 262144) {}
};

float ExpectedLux(const ColorLinear& linear)
{
    return std::numbers::pi_v<float> * ColorUtils::LinearRec709Luminance(linear) * Components::kReferenceWhiteNits;
}

// The value a float takes after a round trip through RGBA16F.
float AsHalf(float value)
{
    return std::ldexp(std::round(std::ldexp(value, 10 - std::ilogb(value))), std::ilogb(value) - 10);
}

RenderGraph::RGPassId FindPass(const RenderGraph::RGGraph& graph, std::string_view name)
{
    for (uint32_t p = 0; p < graph.PassCount(); ++p)
        if (graph.PassName(p) && std::string_view(graph.PassName(p)) == name)
            return p;
    return RenderGraph::kInvalidId;
}

// The pass `name` of the frame's declaration when it is not idle (RGPassBuilder::Idle), else kInvalidId.
RenderGraph::RGPassId FindDuePass(const RenderGraph::RGFrame& frame, std::string_view name)
{
    const RenderGraph::RGPassId p = FindPass(frame.Graph(), name);
    return p != RenderGraph::kInvalidId && !frame.IsPassIdle(p) ? p : RenderGraph::kInvalidId;
}

RenderGraph::RGResourceId FindResource(const RenderGraph::RGGraph& graph, std::string_view name)
{
    for (uint32_t r = 0; r < graph.ResourceCount(); ++r)
        if (graph.ResourceName(r) && std::string_view(graph.ResourceName(r)) == name)
            return r;
    return RenderGraph::kInvalidId;
}

class IrradianceReadbackTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        m_Services = std::make_unique<RenderServices>();
        ASSERT_TRUE(m_Services->Initialize(m_Device.get()));
        ASSERT_TRUE(m_Services->EnsureFeature<ImageBasedLightingFeature>().Initialize(m_Device.get()));
        m_Pools = std::make_unique<FramePools>(m_Device.get());
        // One frame stream for the whole test, as a window has: a submission's token belongs to
        // its frame, so a frame destroyed before the read leaves a token nothing can query.
        m_Frame = std::make_unique<RenderGraph::RGFrame>(m_Device.get(), &m_Pools->Persistent,
                                                         &m_Pools->Transient, &m_Pools->Ring);
    }

    void TearDown() override
    {
        m_Frame.reset();
        m_Pools.reset();
        if (m_Services)
            m_Services->Shutdown();
        m_Services.reset();
        if (m_Device)
            m_Device->Shutdown();
    }

    ImageBasedLightingFeature& Ibl() { return *m_Services->GetFeature<ImageBasedLightingFeature>(); }

    // Fill every face of the cube with `background` and the 2x2 block at (originX, originY) of face `face`
    // with `block` (RGBA16F bit patterns), leaving it at rest (ShaderResource). Two values, so a copy taken
    // anywhere but that block reads the wrong one.
    void FillCube(const ColorLinear& background, uint32_t face, uint32_t originX, uint32_t originY, const uint16_t block[4])
    {
        constexpr uint32_t kSpan = IrradianceReadbackFeature::kTexelSpan;
        constexpr uint32_t kPitch = IrradianceReadbackFeature::kRowPitchBytes;
        std::vector<uint8_t> texels(static_cast<size_t>(kPitch) * kSpan, 0);
        for (uint32_t y = 0; y < kSpan; ++y)
            for (uint32_t x = 0; x < kSpan; ++x)
                std::memcpy(texels.data() + y * kPitch + x * 4 * sizeof(uint16_t), block, 4 * sizeof(uint16_t));
        const BufferHandle upload = m_Device->CreateUploadBuffer(texels.size(), "IrradianceReadbackTest.Block");
        ASSERT_TRUE(upload.IsValid());
        m_Device->UpdateBuffer(upload, 0, texels.size(), texels.data());

        const TextureHandle cube = Ibl().GetIrradianceCube();
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        for (uint32_t layer = 0; layer < ImageBasedLightingFeature::kNumCaptureFaces; ++layer)
            cl->ClearColorImageSubresource(cube, 0, layer, background);
        cl->CopyBufferToTextureSubresource(upload, cube, 0, face, kSpan, kSpan, 0, kPitch, 1, 0, originX, originY,
                                           ResourceState::CopyDest);
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(cube, ResourceState::CopyDest, ResourceState::ShaderResource,
                                                          0, 1, 0, ImageBasedLightingFeature::kNumCaptureFaces));
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
        m_Device->DestroyBuffer(upload);
    }

    // One frame that copies the cube as it rests, submitted and completed.
    void CopyRestingCube(IrradianceReadbackFeature& readback, uint64_t frameIndex, uint64_t bakeDigest,
                         const Vector3& up = Vector3(0.0f, 1.0f, 0.0f))
    {
        RenderGraph::RGFrame& frame = *m_Frame;
        frame.BeginFrame(frameIndex);
        const RenderGraph::RGTexture cube = frame.ImportExternalTexture(
            "IBL_Irradiance", Ibl().GetIrradianceCube(), ResourceState::ShaderResource,
            TextureFormat::R16G16B16A16_FLOAT, 1, ImageBasedLightingFeature::kNumCaptureFaces);
        readback.DeclareCopy(*m_Device, frame, cube, ImageBasedLightingFeature::kIrradianceSize, up, bakeDigest,
                             /*due=*/true);
        frame.Execute();
        readback.OnFrameSubmittedRG(frame, frame.SubmissionToken());
        m_Device->WaitForIdle();
    }

    // The RGB of texel (x, y) of layer `face`, mip 0, of the environment capture cube (RGBA16F, at rest).
    Vector3 ReadEnvCaptureTexel(uint32_t face, uint32_t x, uint32_t y)
    {
        BufferDesc desc{};
        desc.size = IrradianceReadbackFeature::kRowPitchBytes;
        desc.usage = static_cast<uint32_t>(BufferUsage::TransferDst);
        desc.memoryUsage = BufferMemoryUsage::Readback;
        desc.debugName = "IrradianceReadbackTest.EnvTexel";
        const BufferHandle readback = m_Device->CreateBuffer(desc);
        const TextureHandle cube = Ibl().GetEnvCaptureTex();
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(cube, ResourceState::ShaderResource, ResourceState::CopySource,
                                                          0, 1, face, 1));
        cl->CopyTextureSubresourceToBuffer(cube, 0, face, readback, 1, 1, x, y, 0,
                                           IrradianceReadbackFeature::kRowPitchBytes);
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(cube, ResourceState::CopySource, ResourceState::ShaderResource,
                                                          0, 1, face, 1));
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
        uint16_t texel[4] = {};
        if (const void* mapped = m_Device->MapBuffer(readback))
        {
            std::memcpy(texel, mapped, sizeof(texel));
            m_Device->UnmapBuffer(readback);
        }
        m_Device->DestroyBuffer(readback);
        return Vector3(Mathematics::HalfToFloat(texel[0]), Mathematics::HalfToFloat(texel[1]),
                       Mathematics::HalfToFloat(texel[2]));
    }

    // Schedules and executes one frame of the sky's bake (the schedule ticks the frames since the
    // last bake); returns whether a bake was declared.
    bool RunSkyBakeFrame(SkyEnvironmentSource& source, uint64_t frameIndex)
    {
        RenderGraph::RGFrame& frame = *m_Frame;
        frame.BeginFrame(frameIndex);
        Engine::Renderer::EnvironmentBakeContext ctx{};
        ctx.Frame = &frame;
        ctx.Device = m_Device.get();
        ctx.Feature = &Ibl();
        source.ScheduleBake(ctx);
        const bool bakes = FindDuePass(frame, kConvolvePass) != RenderGraph::kInvalidId;
        frame.Execute();
        m_Device->WaitForIdle();
        return bakes;
    }

    std::unique_ptr<IDevice> m_Device;
    std::unique_ptr<RenderServices> m_Services;
    std::unique_ptr<FramePools> m_Pools;
    std::unique_ptr<RenderGraph::RGFrame> m_Frame;
};

void ExpectSameVector(const Vector3& actual, const Vector3& expected, const char* field)
{
    EXPECT_EQ(actual.x, expected.x) << field;
    EXPECT_EQ(actual.y, expected.y) << field;
    EXPECT_EQ(actual.z, expected.z) << field;
}
} // namespace

TEST_F(IrradianceReadbackTest, ACopyLandsInLuxAndMovesWithTheNextBake)
{
    IrradianceReadbackFeature readback;
    float lux = -1.0f;
    uint64_t digest = 0;
    EXPECT_FALSE(readback.TryGetUpIrradianceLux(lux, &digest)) << "nothing was copied yet";

    CopyRestingCube(readback, 0, 7);
    ASSERT_TRUE(readback.TryGetUpIrradianceLux(lux, &digest));
    const ColorLinear seed(AsHalf(kSeedAmbient), AsHalf(kSeedAmbient), AsHalf(kSeedAmbient));
    EXPECT_NEAR(lux, ExpectedLux(seed), 1e-3f) << "pi x the texel luminance x 203";
    EXPECT_EQ(digest, 7u) << "the reading carries the digest of the bake it was copied from";

    // Between copies the reading holds (a steady sky declares no copy: the test below).
    float held = -1.0f;
    uint64_t heldDigest = 0;
    ASSERT_TRUE(readback.TryGetUpIrradianceLux(held, &heldDigest));
    EXPECT_EQ(held, lux);
    EXPECT_EQ(heldDigest, 7u);

    // The face around the center holds another value, so only the center texels give this reading.
    const ColorLinear face(2.0f, 1.0f, 0.5f, 1.0f);
    const uint16_t centerHalves[4] = {0x3C00u, 0x3800u, 0x3400u, 0x3C00u}; // 1, 0.5, 0.25, 1
    const ColorLinear center(1.0f, 0.5f, 0.25f);
    constexpr uint32_t kUpFace = 2; // +Y
    const uint32_t centerOrigin = (ImageBasedLightingFeature::kIrradianceSize - IrradianceReadbackFeature::kTexelSpan) / 2u;
    FillCube(face, kUpFace, centerOrigin, centerOrigin, centerHalves);
    CopyRestingCube(readback, 1, 8);
    ASSERT_TRUE(readback.TryGetUpIrradianceLux(lux, &digest));
    EXPECT_NEAR(lux, ExpectedLux(center), 1e-2f)
        << "the reading is the face's center, read by its luminance (the rest of the face reads "
        << ExpectedLux(face) << " lx)";
    EXPECT_EQ(digest, 8u);
}

// The readback copies from the cube, so the cube must declare TransferSrc. WebGPU rejects a copy from a
// texture without it; Vulkan adds the bit itself unless GE_STRICT_TEXTURE_USAGE is set, so the audit shows it.
TEST_F(IrradianceReadbackTest, TheCubeDeclaresTheCopySourceItsReadbackNeeds)
{
    if (!TextureUsagePolicy::IsAuditEnabled())
        GTEST_SKIP() << "The texture usage audit is off in this build; GE_TEXTURE_USAGE_AUDIT=1 turns it on";
    IrradianceReadbackFeature readback;
    const TextureUsageSnapshot beforeCopy = TextureUsagePolicy::Snapshot();
    CopyRestingCube(readback, 0, 7);
    const TextureUsageSnapshot afterCopy = TextureUsagePolicy::Snapshot();
    EXPECT_GT(afterCopy.ObservedUses, beforeCopy.ObservedUses) << "the readback copy must reach the usage audit";
    EXPECT_EQ(afterCopy.UnresolvedUses, beforeCopy.UnresolvedUses) << "the audit must resolve the copied cube";
    EXPECT_EQ(std::count(afterCopy.ViolationKeys.begin(), afterCopy.ViolationKeys.end(), "IBL_Irradiance#TransferSrc"), 0)
        << "the irradiance cube must declare the transfer-source use its readback needs";
}

// The cube is on world axes, so the reading is at the bake eye's up, on whichever face holds it. For an up
// on each face, the cube holds the reading's block where a cube map lookup reads that up (the Vulkan face
// selection, worked by hand for a 64-texel face) and another value everywhere else.
TEST_F(IrradianceReadbackTest, TheReadingIsAtTheUpOnTheFaceThatHoldsIt)
{
    ASSERT_EQ(ImageBasedLightingFeature::kIrradianceSize, 64u) << "the texels below are worked for 64";
    struct Case
    {
        Vector3 Up;
        uint32_t Face;
        uint32_t OriginX;
        uint32_t OriginY;
        const char* Name;
    };
    const Case cases[] = {
        {Vector3(1.0f, 0.25f, 0.5f), 0u, 15u, 23u, "+X: s = (1 - z / x) / 2, t = (1 - y / x) / 2"},
        {Vector3(-1.0f, 0.25f, 0.5f), 1u, 47u, 23u, "-X: s = (1 + z / |x|) / 2, t = (1 - y / |x|) / 2"},
        {Vector3(0.5f, 1.0f, 0.25f), 2u, 47u, 39u, "+Y: s = (1 + x / y) / 2, t = (1 + z / y) / 2"},
        {Vector3(0.5f, -1.0f, 0.25f), 3u, 47u, 23u, "-Y: s = (1 + x / |y|) / 2, t = (1 - z / |y|) / 2"},
        {Vector3(0.5f, 0.25f, 1.0f), 4u, 47u, 23u, "+Z: s = (1 + x / z) / 2, t = (1 - y / z) / 2"},
        {Vector3(0.5f, 0.25f, -1.0f), 5u, 15u, 23u, "-Z: s = (1 - x / |z|) / 2, t = (1 - y / |z|) / 2"},
        // t = 0.9995 puts the up in the last texel row: the block stays inside the face, one row higher.
        {Vector3(1.0f, -0.999f, 0.0f), 0u, 31u, 62u, "+X at the bottom edge"},
    };
    const ColorLinear background(2.0f, 1.0f, 0.5f, 1.0f);
    const uint16_t blockHalves[4] = {0x3C00u, 0x3800u, 0x3400u, 0x3C00u}; // 1, 0.5, 0.25, 1
    const ColorLinear block(1.0f, 0.5f, 0.25f);
    IrradianceReadbackFeature readback;
    uint64_t frameIndex = 0;
    for (const Case& c : cases)
    {
        FillCube(background, c.Face, c.OriginX, c.OriginY, blockHalves);
        CopyRestingCube(readback, frameIndex, frameIndex + 1, c.Up.NormalizeOr(Vector3(0.0f, 1.0f, 0.0f)));
        ++frameIndex;
        float lux = -1.0f;
        ASSERT_TRUE(readback.TryGetUpIrradianceLux(lux)) << c.Name;
        EXPECT_NEAR(lux, ExpectedLux(block), 1e-2f)
            << c.Name << ": the reading is not the block at the up (elsewhere the cube reads " << ExpectedLux(background)
            << " lx)";
    }
}

// A gradient sky is fixed to the world: on a spherical planet, with the bake eye 45 degrees from the pole,
// the cubes still hold it by the world direction, as the dome draws it. The world zenith reads the top color.
TEST_F(IrradianceReadbackTest, TheCaptureBakesAGradientSkyByTheWorldDirectionOnASphere)
{
    auto& sky = m_Services->EnsureFeature<SkyRenderFeature>();
    ASSERT_TRUE(sky.Initialize(m_Device.get()));
    SkySettings settings{};
    settings.skyMode = static_cast<uint32_t>(Components::SkyMode::Gradient);
    settings.planet.Spherical = true;
    settings.gradientSkyTopColor = ColorLinear(1.0f, 0.0f, 0.0f);
    settings.gradientSkyHorizonColor = ColorLinear(0.0f, 1.0f, 0.0f);
    settings.gradientSkyBottomColor = ColorLinear(0.0f, 0.0f, 1.0f);
    sky.SetSettings(settings, SkySunState{});
    const Vector3 eyeUp(0.70710678f, 0.70710678f, 0.0f);
    sky.GetRenderer().SkyViewLutState(SkyViewLut::Camera).MarkComputed(1u, eyeUp, 0.0f);
    ASSERT_EQ(sky.GetRenderer().LightingBakeEyeUp().x, eyeUp.x) << "the bake eye is not tilted; the check is void";

    SkyEnvironmentSource source(*m_Services);
    ASSERT_TRUE(RunSkyBakeFrame(source, 0)) << "the first frame with a sky must bake; the check is void";
    constexpr uint32_t kUpFace = 2; // +Y
    const uint32_t center = Ibl().GetEnvCaptureSize() / 2u;
    const Vector3 zenith = ReadEnvCaptureTexel(kUpFace, center, center);
    ASSERT_GT(zenith.x, 0.0f) << "the capture wrote no top color at the world zenith";
    EXPECT_LT(zenith.y, 0.01f * zenith.x) << "the world zenith reads the horizon color: the gradient is baked turned";
    EXPECT_LT(zenith.z, 0.01f * zenith.x) << "the world zenith reads the bottom color";
    const Vector3& bakedUp = Ibl().GetSkyBakeEyeUp();
    EXPECT_TRUE(bakedUp.x == 0.0f && bakedUp.y == 1.0f && bakedUp.z == 0.0f)
        << "a world-fixed sky's cubes carry the held LUT eye's up; the fog, the meter and the darkening read a stale axis";
}

TEST_F(IrradianceReadbackTest, TheSkyDeclaresTheCopyOnlyWithItsBake)
{
    auto& sky = m_Services->EnsureFeature<SkyRenderFeature>();
    ASSERT_TRUE(sky.Initialize(m_Device.get()));
    SkySettings settings{};
    sky.SetSettings(settings, SkySunState{});

    SkyEnvironmentSource source(*m_Services);
    // Declares and executes this frame's sky bake and returns what it declared to run. This file does not run
    // the sky node that writes the LUTs, so a bake can record digest 0; the test latches the digest of each
    // bake that ran.
    struct Declared
    {
        bool Copies = false;
        bool Bakes = false;
        bool CopyReadsTheConvolvedCube = false;
    };
    auto declareFrame = [&](uint64_t index)
    {
        RenderGraph::RGFrame& frame = *m_Frame;
        frame.BeginFrame(index);
        Engine::Renderer::EnvironmentBakeContext ctx{};
        ctx.Frame = &frame;
        ctx.Device = m_Device.get();
        ctx.Feature = &Ibl();
        source.ScheduleBake(ctx);
        const auto& graph = frame.Graph();
        const RenderGraph::RGPassId copy = FindDuePass(frame, kCopyPass);
        const RenderGraph::RGPassId convolve = FindDuePass(frame, kConvolvePass);
        const RenderGraph::RGResourceId cube = FindResource(graph, "IBL_IrradianceNext");
        Declared out;
        out.Copies = copy != RenderGraph::kInvalidId;
        out.Bakes = convolve != RenderGraph::kInvalidId;
        out.CopyReadsTheConvolvedCube = out.Copies && out.Bakes && cube != RenderGraph::kInvalidId &&
                                        graph.HasWriteAccess(convolve, cube) && graph.HasReadAccess(copy, cube) &&
                                        convolve < copy;
        frame.Execute();
        m_Device->WaitForIdle();
        if (out.Bakes)
            Ibl().SetLastBakedDigest(source.InputDigest());
        return out;
    };

    // No readback: the bake declares no copy.
    Declared first = declareFrame(0);
    ASSERT_TRUE(first.Bakes) << "the first frame with a sky must bake; the check is void";
    EXPECT_FALSE(first.Copies) << "without the readback feature the sky pays nothing";

    // A readback created after that bake gets one copy of the resting cube, with no bake.
    m_Services->EnsureFeature<IrradianceReadbackFeature>();
    Declared late = declareFrame(1);
    EXPECT_FALSE(late.Bakes);
    EXPECT_TRUE(late.Copies) << "a readback that arrives on a steady sky must get a reading";

    // A steady sky declares neither, frame after frame.
    for (uint64_t i = 2; i < 2 + ImageBasedLightingFeature::kIblRebakeIntervalFrames; ++i)
    {
        const Declared steady = declareFrame(i);
        EXPECT_FALSE(steady.Bakes) << "frame " << i;
        EXPECT_FALSE(steady.Copies) << "frame " << i << ": the reading is re-derived only when the sky bakes";
    }

    // The sky changes: the bake reruns, spread over its frames, and the copy follows its convolve in the last.
    settings.primarySunIntensity *= 0.5f;
    sky.SetSettings(settings, SkySunState{});
    uint64_t index = 2 + ImageBasedLightingFeature::kIblRebakeIntervalFrames;
    Declared changed = declareFrame(index++);
    for (uint32_t step = 1; step < SkyEnvironmentSource::kSpreadBakeFrames && !changed.Bakes; ++step)
    {
        EXPECT_FALSE(changed.Copies) << "step " << step << ": the copy is declared before the bake's convolve";
        changed = declareFrame(index++);
    }
    ASSERT_TRUE(changed.Bakes) << "a changed sky must bake again; the check is void";
    EXPECT_TRUE(changed.Copies);
    EXPECT_TRUE(changed.CopyReadsTheConvolvedCube) << "the copy must read the cube the convolve writes, after it";
}

// get_render_stats reports the bake count and the frames since the last bake, and a capture waits
// until the count stops rising. An executed sky bake counts once and restarts the frame count; a
// steady sky bakes nothing. (A reflection probe's bake ends in the same MarkBaked, and needs the
// capture views' culling and extraction, which a bare RenderServices does not run.)
TEST_F(IrradianceReadbackTest, AnExecutedSkyBakeCountsOnceAndRestartsTheFramesSinceBake)
{
    auto& sky = m_Services->EnsureFeature<SkyRenderFeature>();
    ASSERT_TRUE(sky.Initialize(m_Device.get()));
    sky.SetSettings(SkySettings{}, SkySunState{});
    SkyEnvironmentSource source(*m_Services);
    EXPECT_EQ(Ibl().GetBakeCount(), 0u);

    ASSERT_TRUE(RunSkyBakeFrame(source, 0)) << "the first frame with a sky must bake; the check is void";
    EXPECT_EQ(Ibl().GetBakeCount(), 1u) << "one executed bake counts once";
    EXPECT_EQ(Ibl().GetFramesSinceBake(), 0u) << "the bake restarted the frame count";

    ASSERT_FALSE(RunSkyBakeFrame(source, 1)) << "a steady sky must not bake again";
    EXPECT_EQ(Ibl().GetBakeCount(), 1u);
    EXPECT_EQ(Ibl().GetFramesSinceBake(), 1u);
}

// With async compute on, the sky's convolve writes the cube on the compute queue and the copy
// reads its up face on graphics, so the graph records the face's transition into the copy source
// on the compute list. The copy must still read from that layout, never report it unknown.
TEST_F(IrradianceReadbackTest, ACopyAfterAnAsyncComputeBakeReadsTheFaceInItsGraphState)
{
    if (m_Device->GetComputeQueueFamilyIndex() == m_Device->GetGraphicsQueueFamilyIndex())
        GTEST_SKIP() << "No separate compute queue family: the graph records every transition on one list";
    auto& sky = m_Services->EnsureFeature<SkyRenderFeature>();
    ASSERT_TRUE(sky.Initialize(m_Device.get()));
    sky.SetSettings(SkySettings{}, SkySunState{});
    SkyEnvironmentSource source(*m_Services);
    IrradianceReadbackFeature& readback = m_Services->EnsureFeature<IrradianceReadbackFeature>();

    RenderGraph::RGFrame& frame = *m_Frame;
    frame.SetPhysicalQueueMap(RenderGraph::RGFrame::kIdentityQueueMap);
    std::vector<std::string> log;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);
        frame.BeginFrame(0);
        Engine::Renderer::EnvironmentBakeContext ctx{};
        ctx.Frame = &frame;
        ctx.Device = m_Device.get();
        ctx.Feature = &Ibl();
        source.ScheduleBake(ctx);
        const RenderGraph::RGGraph& graph = frame.Graph();
        const RenderGraph::RGPassId convolve = FindPass(graph, kConvolvePass);
        const RenderGraph::RGPassId copy = FindPass(graph, kCopyPass);
        ASSERT_NE(convolve, RenderGraph::kInvalidId) << "the first frame with a sky must bake; the check is void";
        ASSERT_NE(copy, RenderGraph::kInvalidId)
            << "a bake with the readback present must declare the copy; the check is void";
        const RenderGraph::RGResourceId envCube = FindResource(graph, "IBL_EnvCapture");
        RenderGraph::RGPassId cubeCapture = RenderGraph::kInvalidId;
        for (RenderGraph::RGPassId p = 0; p < convolve; ++p)
            if (graph.HasWriteAccess(p, envCube) && graph.PassQueue(p) == RenderGraph::RGQueue::Graphics)
                cubeCapture = p;
        ASSERT_NE(cubeCapture, RenderGraph::kInvalidId) << "the convolve reads the captured cube";

        // A compute run keeps its queue only when a graphics pass that none of its passes feeds runs
        // beside it: this one runs after the cube's capture and before the copy.
        TextureDesc besideDesc{};
        besideDesc.width = 4;
        besideDesc.height = 4;
        besideDesc.depth = 1;
        besideDesc.mipLevels = 1;
        besideDesc.arrayLayers = 1;
        besideDesc.sampleCount = 1;
        besideDesc.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
        besideDesc.usage = static_cast<uint32_t>(TextureUsage::RenderTarget);
        const RenderGraph::RGTexture besideTarget = frame.CreateTexture("IrradianceReadbackTest.Beside", besideDesc);
        const RenderGraph::RGPass beside = frame.AddPass(
            "IrradianceReadbackTest.Beside", PassPhase::kEarlySetup,
            [&](RenderGraph::RGPassBuilder& p)
            {
                RenderGraph::RGAttachmentOps ops{};
                ops.Load = RenderGraph::RGLoadOp::Clear;
                p.AttachColor(0, besideTarget, ops);
            },
            [](RenderGraph::RGContext&) {});
        frame.MarkOutput(besideTarget);
        frame.AddOrderingEdge(RenderGraph::RGPass{cubeCapture}, beside);
        frame.AddOrderingEdge(beside, RenderGraph::RGPass{copy});
        frame.Execute();
        readback.OnFrameSubmittedRG(frame, frame.SubmissionToken());
        m_Device->WaitForIdle();
        Logger::Log::Flush();
    }

    const RenderGraph::RGResourceId cube = FindResource(frame.Graph(), "IBL_Irradiance");
    ASSERT_NE(cube, RenderGraph::kInvalidId);
    const auto& barriers = frame.Graph().Barriers();
    const auto& placement = frame.Graph().BarrierSubmissions();
    ASSERT_EQ(placement.size(), barriers.size());
    bool relocated = false;
    for (size_t i = 0; i < barriers.size(); ++i)
    {
        const RenderGraph::RGBarrier& b = barriers[i];
        relocated |= b.Resource == cube && b.NewLayout == RenderGraph::RGImageLayout::TransferSrc &&
                     placement[i] != RenderGraph::kInvalidId;
    }
    ASSERT_TRUE(relocated)
        << "the face's transition into the copy source must record on the compute tail; the check is void";

    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(log, "no recorded layout"), 0u)
        << GameEngine::TestLog::FirstLineContaining(log, "no recorded layout");
    float lux = -1.0f;
    EXPECT_TRUE(readback.TryGetUpIrradianceLux(lux)) << "the copy must land";
}

// A reflection probe the camera stands in replaces the sky as the scene's environment and bakes
// into the same irradiance cube, so the readback follows it. A readback that arrives while the
// probe is idle gets one copy of the cube as it rests, and later frames copy nothing until a bake.
// (The probe's bake itself, which declares the copy after its own diffuse convolve, needs the
// capture views' culling and extraction, which a bare RenderServices does not run.)
TEST_F(IrradianceReadbackTest, AReflectionProbeCopiesTheRestingCubeOnce)
{
    Engine::Renderer::SceneReflectionProbeEnvironmentSource probe(*m_Services);
    Engine::Renderer::SceneReflectionProbeEnvironmentDesc desc{};
    desc.SourceKey = 1;
    desc.UpdateMode = Engine::Renderer::SceneReflectionProbeUpdateMode::Once;
    probe.SetProbe(desc);

    auto declaresCopy = [&](uint64_t index)
    {
        RenderGraph::RGFrame& frame = *m_Frame;
        frame.BeginFrame(index);
        Engine::Renderer::EnvironmentBakeContext ctx{};
        ctx.Frame = &frame;
        ctx.Device = m_Device.get();
        ctx.Feature = &Ibl();
        ctx.DeltaTimeSeconds = 1.0f / 60.0f;
        probe.ScheduleBake(ctx);
        return FindPass(frame.Graph(), kCopyPass) != RenderGraph::kInvalidId;
    };

    // A cube an earlier bake left behind, and a readback that arrives now.
    Ibl().SetLastBakedDigest(5);
    m_Services->EnsureFeature<IrradianceReadbackFeature>();
    EXPECT_TRUE(declaresCopy(0)) << "a readback that arrives between bakes must get a reading";
    for (uint64_t i = 1; i < 4; ++i)
        EXPECT_FALSE(declaresCopy(i)) << "frame " << i << ": the resting cube is copied once";
}

// A box probe hands the image-based lighting its position, box center, half-extents and each
// box axis in that vector's own field, so the shader's box projection uses the probe's own frame.
// A cyclic turn of the axes, so no axis keeps its default.
TEST_F(IrradianceReadbackTest, AReflectionProbeHandsEachBoxVectorToItsOwnLocalReflectionField)
{
    Engine::Renderer::SceneReflectionProbeEnvironmentSource probe(*m_Services);
    Engine::Renderer::SceneReflectionProbeEnvironmentDesc desc{};
    desc.SourceKey = 1;
    desc.BoxProjection = true;
    desc.Position = Mathematics::WorldPosition{1.0, 2.0, 3.0};
    desc.BoxCenter = Mathematics::WorldPosition{4.0, 5.0, 6.0};
    desc.BoxHalfExtents = Vector3(7.0f, 8.0f, 9.0f);
    desc.BoxAxisX = Vector3(0.0f, 1.0f, 0.0f);
    desc.BoxAxisY = Vector3(0.0f, 0.0f, 1.0f);
    desc.BoxAxisZ = Vector3(1.0f, 0.0f, 0.0f);
    probe.SetProbe(desc);

    const Engine::Renderer::EnvironmentLocalReflectionData local = probe.LocalReflectionData();
    ASSERT_TRUE(local.BoxProjection);
    EXPECT_EQ(local.ProbePosition, desc.Position);
    EXPECT_EQ(local.BoxCenter, desc.BoxCenter);
    ExpectSameVector(local.BoxHalfExtentsWS, desc.BoxHalfExtents, "BoxHalfExtentsWS");
    ExpectSameVector(local.BoxAxisXWS, desc.BoxAxisX, "BoxAxisXWS");
    ExpectSameVector(local.BoxAxisYWS, desc.BoxAxisY, "BoxAxisYWS");
    ExpectSameVector(local.BoxAxisZWS, desc.BoxAxisZ, "BoxAxisZWS");
}
