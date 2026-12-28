#include <gtest/gtest.h>

#include "Engine/Rendering/RenderOrigin.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Mathematics/HalfFloat.h"
#include "Ocean/OceanFFT.h"
#include "Ocean/OceanRenderFeature.h"
#include "Ocean/OceanTypes.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "TestDeviceHelper.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Ocean;
using namespace GameEngine::Rendering;

namespace GameEngine::Ocean
{
struct OceanFFTTestAccess
{
    static uint32 CascadesWithEnergy(const OceanFFTParamsGPU& params) { return OceanFFT::CascadesWithEnergy(params); }
    // Cascades that the last RecordDispatch updated and transformed.
    static uint32 GetDispatchedCascadeCount(const OceanFFT& fft) { return fft.m_DispatchedCascades; }
    // Every texture that RecordDispatch writes, the displacement last.
    static std::array<TextureHandle, 8> GetWrittenTextures(const OceanFFT& fft)
    {
        return {fft.m_H0, fft.m_SpecH, fft.m_SpecX, fft.m_SpecZ, fft.m_TmpH, fft.m_TmpX, fft.m_TmpZ, fft.m_Displacement};
    }
    static ComputePipelineId GetInitPipeline(const OceanFFT& fft) { return fft.m_InitPipe; }
    // An invalid id stands in for an init pipeline whose build failed: the device gives no pipeline for it.
    static void SetInitPipeline(OceanFFT& fft, ComputePipelineId pipeline) { fft.m_InitPipe = pipeline; }
    static ComputePipelineId GetVerticalPipeline(const OceanFFT& fft) { return fft.m_FFTVPipe; }
    static void SetVerticalPipeline(OceanFFT& fft, ComputePipelineId pipeline) { fft.m_FFTVPipe = pipeline; }
    // The readback copies each cascade texture to a buffer, so the textures declare that use.
    static void AllowReadback(OceanFFT& fft) { fft.m_ExtraTextureUsage = TextureUsage::TransferSrc; }
    // The init then finds no staged FFT shader and fails. No staged file changes.
    static void LookForAShaderThatIsNotStaged(OceanFFT& fft) { fft.m_FirstShaderFile = "ocean_fft_not_staged.comp"; }
};
} // namespace GameEngine::Ocean

namespace
{

constexpr uint32 kTexelCount = kOceanFFTResolution * kOceanFFTResolution;
constexpr size_t kLayerBytesFloat = size_t(kTexelCount) * 16u; // rgba32f
constexpr uint32 kDisplacementIndex = 7u;                       // last of OceanFFTTestAccess::GetWrittenTextures

OceanFFTParamsGPU MakeParams(float windSpeed, uint32 frame)
{
    OceanFFTParamsGPU params{};
    params.WindSpeed = windSpeed;
    params.Time = 0.37f * static_cast<float>(frame);
    for (size_t octave = 0; octave < std::size(params.SpectrumPower); ++octave)
    {
        params.SpectrumPower[octave] = 1.0e-4f;
        params.ChopScales[octave] = 1.0f;
        params.GravityScales[octave] = 1.0f;
    }
    return params;
}

// A loop period of 5 s: it rounds each frequency up to a multiple of 2 pi / 5.
void SetLoopPeriod(OceanFFTParamsGPU& params)
{
    params.Period = 5.0f;
}

// Octaves 9 to 12 at gravity scale 4: their waves move faster than octave 0's.
void SetLargeGravityScales(OceanFFTParamsGPU& params)
{
    for (size_t octave = 9; octave <= 12; ++octave)
        params.GravityScales[octave] = 4.0f;
}

// True when any texel of one layer of an rgba32f readback is not zero.
bool LayerHasEnergy(const std::vector<uint8_t>& layers, uint32 layer)
{
    const size_t layerBytes = layers.size() / kOceanFFTCascades;
    const float* texels = reinterpret_cast<const float*>(layers.data() + layer * layerBytes);
    return std::any_of(texels, texels + layerBytes / sizeof(float), [](float v) { return v != 0.0f; });
}

class OceanFFTCascadeEnergyTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        m_Readback = m_Device->CreateReadbackBuffer(kLayerBytesFloat * kOceanFFTCascades, "OceanFFTEnergy.Readback");
        ASSERT_TRUE(m_Readback.IsValid());
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        m_Device->DestroyBuffer(m_Readback);
        m_Device->Shutdown();
    }

    // Initializes `fft` with cascade textures that ReadLayers can copy.
    bool InitializeForReadback(OceanFFT& fft)
    {
        OceanFFTTestAccess::AllowReadback(fft);
        return fft.Initialize(m_Device.get());
    }

    // One frame as the ocean pass records it: the displacement leaves ShaderResource for
    // the dispatch and returns to it.
    void RunFrame(OceanFFT& fft, const OceanFFTParamsGPU& params, bool spectrumDirty)
    {
        fft.SetParams(params, spectrumDirty);
        OceanFFTParamsGPU upload{};
        m_LayersToSum = fft.FillParams(upload);
        BufferDesc desc{};
        desc.size = sizeof(upload);
        desc.usage = static_cast<uint32_t>(BufferUsage::Uniform);
        desc.memoryUsage = BufferMemoryUsage::Upload;
        const BufferHandle buffer = m_Device->CreateBuffer(desc);
        ASSERT_TRUE(buffer.IsValid());
        std::memcpy(m_Device->MapBuffer(buffer), &upload, sizeof(upload));
        m_Device->UnmapBuffer(buffer);

        const TextureHandle displacement = fft.GetDisplacementTexture();
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(displacement, ResourceState::ShaderResource,
                                                          ResourceState::UnorderedAccess, 0, 1, 0, kOceanFFTCascades));
        fft.RecordDispatch(m_Device.get(), cl.get(), buffer, 0);
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(displacement, ResourceState::UnorderedAccess,
                                                          ResourceState::ShaderResource, 0, 1, 0, kOceanFFTCascades));
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
        m_Device->DestroyBuffer(buffer);
    }

    // All 16 layers of one written texture. The internal textures rest in UnorderedAccess.
    std::vector<uint8_t> ReadLayers(const OceanFFT& fft, uint32 textureIndex)
    {
        const TextureHandle texture = OceanFFTTestAccess::GetWrittenTextures(fft)[textureIndex];
        const bool half = textureIndex == kDisplacementIndex;
        uint32 width = 0;
        uint32 height = 0;
        m_Device->GetTextureSize(texture, width, height);
        const size_t layerBytes = size_t(width) * height * (half ? 8u : 16u);
        const ResourceState rest = half ? ResourceState::ShaderResource : ResourceState::UnorderedAccess;
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(texture, rest, ResourceState::CopySource, 0, 1, 0,
                                                          kOceanFFTCascades));
        for (uint32 layer = 0; layer < kOceanFFTCascades; ++layer)
            cl->CopyTextureSubresourceToBuffer(texture, 0, layer, m_Readback, width, height, 0, 0, layer * layerBytes);
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::CopySource, rest, 0, 1, 0,
                                                          kOceanFFTCascades));
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
        std::vector<uint8_t> bytes(layerBytes * kOceanFFTCascades);
        std::memcpy(bytes.data(), m_Device->MapBuffer(m_Readback), bytes.size());
        m_Device->UnmapBuffer(m_Readback);
        return bytes;
    }

    // Bit-equal, except that -0 equals +0: an all-zero cascade's sign bits follow its
    // phase, and a sum that starts at +0 is the same with either zero added.
    void ExpectSameOutputs(const OceanFFT& trimmed, const OceanFFT& full, const char* when)
    {
        for (uint32 textureIndex = 0; textureIndex <= kDisplacementIndex; ++textureIndex)
        {
            const std::vector<uint8_t> a = ReadLayers(trimmed, textureIndex);
            const std::vector<uint8_t> b = ReadLayers(full, textureIndex);
            const bool half = textureIndex == kDisplacementIndex;
            const size_t wordBytes = half ? 2u : 4u;
            const uint32 signBit = half ? 0x8000u : 0x80000000u;
            const size_t layerBytes = a.size() / kOceanFFTCascades;
            size_t mismatches = 0;
            size_t first = 0;
            // Most layers match byte for byte. Only a differing layer needs the signed-zero rule.
            for (size_t base = 0; base < a.size(); base += layerBytes)
            {
                if (std::memcmp(a.data() + base, b.data() + base, layerBytes) == 0)
                    continue;
                for (size_t offset = base; offset < base + layerBytes; offset += wordBytes)
                {
                    uint32 wa = 0;
                    uint32 wb = 0;
                    std::memcpy(&wa, a.data() + offset, wordBytes);
                    std::memcpy(&wb, b.data() + offset, wordBytes);
                    if (wa == signBit)
                        wa = 0;
                    if (wb == signBit)
                        wb = 0;
                    if (wa != wb && mismatches++ == 0)
                        first = offset;
                }
            }
            EXPECT_EQ(mismatches, 0u) << when << ": texture " << textureIndex << ", first difference in layer "
                                      << first / layerBytes << " (dispatched " << OceanFFTTestAccess::GetDispatchedCascadeCount(trimmed)
                                      << " of " << kOceanFFTCascades << ")";
        }
    }

    // Each wind runs a spectrum change, then two frames that skip the cascades without
    // energy. The reference marks every frame as a change, so it runs every cascade.
    // shape, when set, changes the spectrum params of every frame.
    void ExpectTrimmedMatchesFull(const std::vector<float>& winds, void (*shape)(OceanFFTParamsGPU&) = nullptr)
    {
        OceanFFT trimmed;
        OceanFFT full;
        ASSERT_TRUE(InitializeForReadback(trimmed));
        ASSERT_TRUE(InitializeForReadback(full));
        uint32 frame = 0;
        for (const float wind : winds)
        {
            for (uint32 step = 0; step < 3u; ++step, ++frame)
            {
                OceanFFTParamsGPU params = MakeParams(wind, frame);
                if (shape)
                    shape(params);
                RunFrame(trimmed, params, step == 0u);
                EXPECT_EQ(m_LayersToSum, step == 0u ? kOceanFFTCascades : OceanFFTTestAccess::CascadesWithEnergy(params));
                RunFrame(full, params, true);
                EXPECT_EQ(m_LayersToSum, kOceanFFTCascades);
                if (step == 0u)
                    continue;
                const std::string when = "wind " + std::to_string(wind) + ", frame " + std::to_string(frame);
                ExpectSameOutputs(trimmed, full, when.c_str());
            }
        }
    }

    std::unique_ptr<IDevice> m_Device;
    BufferHandle m_Readback{};
    uint32 m_LayersToSum = 0;
};

} // namespace

// Only the displacement leaves the transform. The row pass expands X, the column pass expands Y.
TEST_F(OceanFFTCascadeEnergyTest, OnlyDisplacementNeedsTheFullGrid)
{
    OceanFFT fft;
    ASSERT_TRUE(InitializeForReadback(fft));
    const auto textures = OceanFFTTestAccess::GetWrittenTextures(fft);
    for (uint32 i = 0; i <= kDisplacementIndex; ++i)
    {
        uint32 width = 0;
        uint32 height = 0;
        m_Device->GetTextureSize(textures[i], width, height);
        EXPECT_EQ(width, i < 4u ? 16u : kOceanFFTResolution) << "texture " << i;
        EXPECT_EQ(height, i < kDisplacementIndex ? 16u : kOceanFFTResolution) << "texture " << i;
    }
}

// Full-grid reference at two asymmetric points on the 16 m patch. A different seed or a
// shift on either axis changes these displacements. Allow for device math and half rounding.
TEST_F(OceanFFTCascadeEnergyTest, PreservesTheFullGridWavePattern)
{
    OceanFFT fft;
    ASSERT_TRUE(InitializeForReadback(fft));
    const auto check = [&](uint32 frame, uint32 x, uint32 y, float dx, float height, float dz) {
        RunFrame(fft, MakeParams(8.0f, frame), frame == 0);
        const auto displacement = ReadLayers(fft, kDisplacementIndex);
        constexpr uint32 layer = 5;
        uint16_t texel[4];
        const size_t offset = (layer * kTexelCount + y * kOceanFFTResolution + x) * sizeof(texel);
        ASSERT_GE(displacement.size(), offset + sizeof(texel));
        std::memcpy(texel, displacement.data() + offset, sizeof(texel));
        EXPECT_NEAR(Mathematics::HalfToFloat(texel[0]), dx, 0.00025f);
        EXPECT_NEAR(Mathematics::HalfToFloat(texel[1]), height, 0.00025f);
        EXPECT_NEAR(Mathematics::HalfToFloat(texel[2]), dz, 0.00025f);
    };
    check(0, 7, 19, 0.01660f, -0.05917f, 0.01814f);
    check(1, 224, 135, 0.00673f, -0.02658f, 0.00356f);
}

// A low wind leaves the largest cascades without energy. The outputs stay bit-equal to a
// full dispatch while the wind drops, stops and rises.
TEST_F(OceanFFTCascadeEnergyTest, LowWindSkipsCascadesAndKeepsEveryOutput)
{
    EXPECT_EQ(OceanFFTTestAccess::CascadesWithEnergy(MakeParams(0.0f, 0)), 0u);
    ExpectTrimmedMatchesFull({3.0f, 2.0f, 0.0f, 3.0f});
}

TEST_F(OceanFFTCascadeEnergyTest, MiddleWindSkipsCascadesAndKeepsEveryOutput)
{
    ExpectTrimmedMatchesFull({11.0f, 6.0f});
}

// A loop period moves the frequencies up, so the large cascades get energy at a low wind.
TEST_F(OceanFFTCascadeEnergyTest, LoopPeriodKeepsTheCascadesItGivesEnergy)
{
    ExpectTrimmedMatchesFull({3.0f}, SetLoopPeriod);
}

// The bound takes the largest gravity scale of all octaves, not the scale of octave 0.
TEST_F(OceanFFTCascadeEnergyTest, LargeGravityScalesKeepTheCascadesTheyGiveEnergy)
{
    ExpectTrimmedMatchesFull({3.0f}, SetLargeGravityScales);
}

// A high wind gives every cascade energy: the control, where nothing is skipped.
TEST_F(OceanFFTCascadeEnergyTest, HighWindDispatchesEveryCascade)
{
    ExpectTrimmedMatchesFull({16.0f, 20.0f});
    EXPECT_EQ(OceanFFTTestAccess::CascadesWithEnergy(MakeParams(16.0f, 0)), kOceanFFTCascades);
}

// The surface needs the physical count for the last wavelength band and to keep calm FFT water
// on the FFT path. Only its global sampling loop can stop at the last layer with energy.
TEST_F(OceanFFTCascadeEnergyTest, SurfaceKeepsTheWavelengthBandsWhenItSkipsEmptyLayers)
{
    OceanRenderFeature feature;
    OceanFFT& fft = feature.GetFFT();
    ASSERT_TRUE(InitializeForReadback(fft));
    OceanParamsGPU params{};
    params.FFTCascadeCount = kOceanFFTCascades;
    feature.SetParams(params);
    CameraData camera{};
    Engine::Renderer::SetCameraEye(camera, {});
    auto expectSurface = [&](uint32 layersToSum)
    {
        OceanParamsGPU view{};
        feature.FillViewParams(view, camera, OceanAnchor{}, 1u, 0u, false, false, false, false,
                               false, false, false, false, false, false, false);
        EXPECT_EQ(view.FFTCascadeCount, kOceanFFTCascades);
        EXPECT_EQ(view.FFTLayersToSum, layersToSum);
    };

    expectSurface(kOceanFFTCascades);
    const auto breeze = MakeParams(3.0f, 0);
    RunFrame(fft, breeze, true);
    expectSurface(OceanFFTTestAccess::CascadesWithEnergy(breeze));

    const auto calm = MakeParams(0.0f, 1);
    fft.SetParams(calm, true);
    expectSurface(kOceanFFTCascades);
    RunFrame(fft, calm, false);
    expectSurface(0u);
}

// At a low wind fewer than 16 cascades are dispatched, as many as the rule answers, and
// the GPU agrees with the rule: the first skipped cascade's initial spectrum is all zero
// and the last dispatched one's is not.
TEST_F(OceanFFTCascadeEnergyTest, LowWindDispatchesOnlyTheCascadesWithEnergy)
{
    OceanFFT fft;
    ASSERT_TRUE(InitializeForReadback(fft));
    const OceanFFTParamsGPU params = MakeParams(3.0f, 0);
    const uint32 withEnergy = OceanFFTTestAccess::CascadesWithEnergy(params);
    ASSERT_GT(withEnergy, 0u);
    EXPECT_LT(withEnergy, kOceanFFTCascades);

    RunFrame(fft, params, true);
    EXPECT_EQ(OceanFFTTestAccess::GetDispatchedCascadeCount(fft), kOceanFFTCascades) << "a spectrum change runs every cascade";
    RunFrame(fft, MakeParams(3.0f, 1), false);
    EXPECT_EQ(OceanFFTTestAccess::GetDispatchedCascadeCount(fft), withEnergy);
    EXPECT_EQ(m_LayersToSum, withEnergy);

    const std::vector<uint8_t> h0 = ReadLayers(fft, 0u);
    EXPECT_TRUE(LayerHasEnergy(h0, withEnergy - 1u));
    for (uint32 layer = withEnergy; layer < kOceanFFTCascades; ++layer)
        EXPECT_FALSE(LayerHasEnergy(h0, layer)) << "layer " << layer;
}

// Only the vertical pass replaces the displacement. After the wind drops, an unavailable
// pipeline leaves the previous waves in the texture until a complete transform clears them.
TEST_F(OceanFFTCascadeEnergyTest, ADeferredDisplacementWriteKeepsEveryLayerUntilTheRefreshCompletes)
{
    OceanFFT fft;
    ASSERT_TRUE(InitializeForReadback(fft));
    RunFrame(fft, MakeParams(16.0f, 0), true);
    const auto windy = ReadLayers(fft, kDisplacementIndex);

    const ComputePipelineId vertical = OceanFFTTestAccess::GetVerticalPipeline(fft);
    OceanFFTTestAccess::SetVerticalPipeline(fft, ComputePipelineId{});
    RunFrame(fft, MakeParams(0.0f, 1), true);
    EXPECT_EQ(m_LayersToSum, kOceanFFTCascades);
    EXPECT_EQ(ReadLayers(fft, kDisplacementIndex), windy);

    OceanFFTTestAccess::SetVerticalPipeline(fft, vertical);
    RunFrame(fft, MakeParams(0.0f, 2), false);
    EXPECT_EQ(m_LayersToSum, kOceanFFTCascades);
    EXPECT_EQ(OceanFFTTestAccess::GetDispatchedCascadeCount(fft), kOceanFFTCascades);
    OceanFFT calm;
    ASSERT_TRUE(InitializeForReadback(calm));
    RunFrame(calm, MakeParams(0.0f, 2), true);
    EXPECT_EQ(ReadLayers(fft, kDisplacementIndex), ReadLayers(calm, kDisplacementIndex));

    RunFrame(fft, MakeParams(0.0f, 3), false);
    EXPECT_EQ(m_LayersToSum, 0u);
}

// A spectrum change whose init pipeline is not available stays pending. The first frame
// with the pipeline runs the init and every cascade, so the outputs match a simulation
// that had the pipeline from the start.
TEST_F(OceanFFTCascadeEnergyTest, SpectrumChangeWaitsForTheInitPipeline)
{
    OceanFFT fft;
    OceanFFT reference;
    ASSERT_TRUE(InitializeForReadback(fft));
    ASSERT_TRUE(InitializeForReadback(reference));
    const OceanFFTParamsGPU params = MakeParams(3.0f, 0);
    const uint32 withEnergy = OceanFFTTestAccess::CascadesWithEnergy(params);
    ASSERT_GT(withEnergy, 0u);
    ASSERT_LT(withEnergy, kOceanFFTCascades);

    const ComputePipelineId initPipeline = OceanFFTTestAccess::GetInitPipeline(fft);
    OceanFFTTestAccess::SetInitPipeline(fft, ComputePipelineId{});
    RunFrame(fft, params, true);
    OceanFFTTestAccess::SetInitPipeline(fft, initPipeline);
    RunFrame(fft, MakeParams(3.0f, 1), false);
    EXPECT_EQ(OceanFFTTestAccess::GetDispatchedCascadeCount(fft), kOceanFFTCascades)
        << "the spectrum change runs on the first frame with the init pipeline";

    RunFrame(reference, params, true);
    RunFrame(reference, MakeParams(3.0f, 1), false);
    EXPECT_TRUE(LayerHasEnergy(ReadLayers(fft, 0u), withEnergy - 1u));
    ExpectSameOutputs(fft, reference, "frame 1");
}

// A local stream whose FFT init fails is tried once on the feature's device, with one warning, and not on each
// update. The stream's FFT looks for a shader that is not staged, so its init fails.
TEST_F(OceanFFTCascadeEnergyTest, AFailedLocalFFTInitIsTriedOnce)
{
    OceanRenderFeature feature;
    ASSERT_TRUE(feature.Initialize(m_Device.get()));
    ASSERT_TRUE(feature.IsFFTReady());
    OceanFFTTestAccess::LookForAShaderThatIsNotStaged(feature.GetLocalFFT(0u));
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        for (uint32 update = 0; update < 6u; ++update)
            feature.SetLocalFFTParams(0u, MakeParams(8.0f, update), update == 0u, true);
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "OceanFFT: FFT compute shaders not found"), 1u) << "init attempts";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "local FFT init failed"), 1u) << "warnings";
}
