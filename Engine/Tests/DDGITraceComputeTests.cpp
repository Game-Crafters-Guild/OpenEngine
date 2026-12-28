// Dispatch the shipped DDGI trace kernels (ddgi_trace_sw and ddgi_trace_hw) on an identical
// authored quad scene to verify single-sided back-face zeroing, collision-free negative distance
// encoding, double-sided shading, and mirrored-transform parity across both backends. The same
// scene checks that both traces and the GI cache's material resolve read a turned albedo map.
#include <gtest/gtest.h>

#include "Components/Rendering/LightPhotometry.h"
#include "DDGIShippedKernel.h"
#include "Engine/Rendering/GIWorldLightGrid.h"
#include "Engine/Rendering/GIWorldRadianceCache.h"
#include "Engine/Rendering/MaterialSsboLayout.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "Mathematics/HalfFloat.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/VectorOps.h"
#include "RayQueryTestDevice.h"
#include "Rendering/Common/MatrixUtils.h"
#include "Rendering/Core/AccelerationStructure.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Materials/MaterialParamsLayout.h"
#include "SceneBvh/MeshGeometryView.h"
#include "SceneBvh/ThreadedBvh.h"
#include "SceneBvh/ThreadedBvhBuilder.h"
#include "SceneBvh/TlasPacker.h"
#include "SceneBvh/UberMaterial.h"
#include "TestDeviceHelper.h"
#include "Types/Color.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine::Rendering;

namespace
{

using Vec4 = std::array<float, 4>;

constexpr uint32_t kProbeCount = 8u;
constexpr uint32_t kRaysPerProbe = 64u;
constexpr float kBackfaceDistanceOffset = 2.0f;
constexpr float kSkyMissDistance = -1.0f;
constexpr size_t kMaterialDataRowBytes = 784u;
static_assert(sizeof(GameEngine::MaterialGpuParams) <= kMaterialDataRowBytes,
              "MaterialGpuParams must fit within the 784-byte MaterialData SSBO row stride");

constexpr GameEngine::ColorLinear kQuadBaseColor{0.6f, 0.3f, 0.2f, 1.0f};
constexpr GameEngine::ColorLinear kQuadEmissive{0.4f, 0.8f, 0.2f, 1.0f};
constexpr GameEngine::ColorLinear kSkyRadiance{0.125f, 0.25f, 0.5f, 1.0f};
constexpr GameEngine::ColorLinear kPreviousIrradiance{0.5f, 0.5f, 0.5f, 1.0f};

// GPU boundary: std140 mirror of DDGIVolumeParams in ddgi_trace_hw.comp (112 bytes).
struct TraceParamsUboGpu
{
    Vec4 GridMinWS{-1.0f, -1.0f, -2.0f, 6.0f};                  // w = depthOctRes (6)
    Vec4 GridSizeWS{2.0f, 2.0f, 4.0f, 1.0f};                    // w = bounceIntensity (1.0)
    std::array<int32_t, 4> ProbeCount{2, 2, 2, static_cast<int32_t>(kProbeCount)};
    Vec4 Params0{2.0f, 1.0f, 0.97f, 1.0f};                      // x = minCellWS, y = normalBiasScale
    std::array<uint32_t, 4> Dispatch0{0, kRaysPerProbe, 0, 2};  // probeBase=0, rays=64, frame=0, lights=2
    Vec4 Params1{10.0f, 0.0f, 1.0f, 0.0f};                      // radianceClamp=10, cheby=0, skyScale=1, classify=0
    std::array<int32_t, 4> GridMinCell{0, 0, 0, 0};
};
static_assert(sizeof(TraceParamsUboGpu) == 112u, "TraceParamsUboGpu must match ddgi_trace_hw.comp std140");

// GPU boundary: std140 mirror of DDGIVolumeParams in ddgi_trace_sw.comp (128 bytes).
struct TraceSwParamsUboGpu
{
    TraceParamsUboGpu Base{};
    std::array<uint32_t, 4> SwScene{0u, 0u, 0u, 0u};
};
static_assert(sizeof(TraceSwParamsUboGpu) == 128u, "TraceSwParamsUboGpu must match ddgi_trace_sw.comp std140");

// GPU boundary: std430 mirror of GE_DDGILightPacked in Includes/ddgi_hit_shade.glsl (144 bytes).
struct PackedLightGpu
{
    std::array<uint32_t, 4> Meta{};
    Vec4 PosRange{};
    Vec4 DirIntensity{};
    Vec4 ColorAreaWidth{};
    Vec4 AreaParams{};
    Vec4 SpotParams{};
    Vec4 AreaRight{};
    Vec4 AreaUp{};
    std::array<int32_t, 4> ShadowSlots{-1, 0, 0, 0};
};
static_assert(sizeof(PackedLightGpu) == 144u, "PackedLightGpu must match GE_DDGILightPacked std430");

// GPU boundary: std430 mirror of DDGILightBuffer (16-byte header + packed light array).
struct LightBufferGpu
{
    std::array<uint32_t, 4> Header{2u, 0u, 0u, 0u};
    std::array<PackedLightGpu, 2> Lights{};
};

// GPU boundary: std430 mirror of GE_DDGIMaterialMapRecord in Includes/ddgi_trace_common.glsl (16 bytes).
struct MaterialMapRowGpu
{
    Vec4 Layers{-1.0f, -1.0f, -1.0f, 0.0f};
};
static_assert(sizeof(MaterialMapRowGpu) == 16u, "MaterialMapRowGpu must match GE_DDGIMaterialMapRecord std430");

// The turned-map case every reader test shares. Atlas layer 0 is a 2x2 picture of four colors, the quad's
// uv is (position + 1) / 16 + 0.5, and material row 1 turns the albedo map 90 degrees, scales it 8 x 10
// and moves it: u' = -8 v + 4.5, v' = 10 u - 4.5. The color of a hit tells a row from a column.
struct TurnedMapScene
{
    static constexpr uint32_t kMaterialRow = 1u;  // Row 0 is the untextured quad of the other tests.
    static constexpr uint32_t kMaterialRowCount = 2u;
    // Texels in upload order: (column 0, row 0), (1, 0), (0, 1), (1, 1). The peak 0.8 stays under the bounce
    // gain bound (GE_DDGI_MAX_BOUNCE_ALBEDO, 0.9) that ExpectedShadedRadiance does not model.
    static constexpr std::array<std::array<uint8_t, 4>, 4> kTexels{{
        {204u, 0u, 0u, 255u}, {0u, 204u, 0u, 255u}, {0u, 0u, 204u, 255u}, {204u, 204u, 204u, 255u}}};
    // The slot's two rows as the material row holds them (TextureST[0], TextureST2[0]).
    static constexpr std::array<float, 8> kRows{0.0f, -8.0f, 4.5f, 0.0f, 10.0f, 0.0f, -4.5f, 0.0f};
    // Linear filtering blends the two texels between 0.25 and 0.75; a check skips that band and this margin.
    static constexpr float kBlendMargin = 0.02f;

    static std::array<float, 2> VertexUV(float x, float y)
    {
        return {(x + 1.0f) / 16.0f + 0.5f, (y + 1.0f) / 16.0f + 0.5f};
    }

    // The texel the main pass reads at mesh uv (u, v) (GE_TransformUV), or -1 inside the blend band.
    static int TexelAt(float u, float v)
    {
        const auto texelColumn = [](float t)
        { return t <= 0.25f - kBlendMargin ? 0 : (t >= 0.75f + kBlendMargin ? 1 : -1); };
        const int column = texelColumn(kRows[0] * u + kRows[1] * v + kRows[2]);
        const int row = texelColumn(kRows[4] * u + kRows[5] * v + kRows[6]);
        return (column < 0 || row < 0) ? -1 : row * 2 + column;
    }

    static GameEngine::ColorLinear TexelColor(int texel)
    {
        const std::array<uint8_t, 4>& bytes = kTexels[static_cast<size_t>(texel)];
        return GameEngine::ColorLinear(bytes[0] / 255.0f, bytes[1] / 255.0f, bytes[2] / 255.0f, 1.0f);
    }
};

struct TraceScenario
{
    const char* Name;
    bool DoubleSided;
    GameEngine::Mathematics::Vector3 Scale;
    // True when the world transform flips the local +Z face normal to -Z (e.g. Z mirror),
    // swapping which side of the z = 0 quad is front-facing.
    bool FrontNormalFacesNegZ;
};

// Mirrors GE_DDGISphericalFibonacci(rayIndex, rayCount) in Includes/ddgi_common.glsl.
GameEngine::Mathematics::Vector3 SphericalFibonacciDirection(uint32_t rayIndex, uint32_t rayCount)
{
    constexpr float kGoldenAngle = 2.39996322972865332f;
    const float parameter = (static_cast<float>(rayIndex) + 0.5f) / static_cast<float>(rayCount);
    const float azimuth = kGoldenAngle * static_cast<float>(rayIndex);
    const float cosTheta = 1.0f - 2.0f * parameter;
    const float sinTheta = std::sqrt(GameEngine::Math::Clamp01(1.0f - cosTheta * cosTheta));
    return GameEngine::Mathematics::Vector3(std::cos(azimuth) * sinTheta, std::sin(azimuth) * sinTheta, cosTheta);
}

GameEngine::ColorLinear ExpectedShadedRadiance(const GameEngine::ColorLinear& albedo,
                                               const GameEngine::ColorLinear& directLightColor, float directIntensity)
{
    const float invPi = 1.0f / GameEngine::Mathematics::Pi;
    return GameEngine::ColorLinear(
        albedo.r * invPi * directLightColor.r * directIntensity + kQuadEmissive.r + albedo.r * kPreviousIrradiance.r,
        albedo.g * invPi * directLightColor.g * directIntensity + kQuadEmissive.g + albedo.g * kPreviousIrradiance.g,
        albedo.b * invPi * directLightColor.b * directIntensity + kQuadEmissive.b + albedo.b * kPreviousIrradiance.b,
        1.0f);
}

void ExpectColorNear(const Vec4& actual, const GameEngine::ColorLinear& expected, float tolerance,
                     const char* label, uint32_t rayIndex)
{
    EXPECT_NEAR(actual[0], expected.r, tolerance) << label << " ray " << rayIndex << " red";
    EXPECT_NEAR(actual[1], expected.g, tolerance) << label << " ray " << rayIndex << " green";
    EXPECT_NEAR(actual[2], expected.b, tolerance) << label << " ray " << rayIndex << " blue";
}

void VerifyTraceLane(const char* laneName, const TraceScenario& scenario, const std::vector<Vec4>& rays,
                     const GameEngine::ColorLinear& expectedPosZRadiance,
                     const GameEngine::ColorLinear& expectedNegZRadiance)
{
    SCOPED_TRACE(laneName);
    uint32_t negZProbeHitsChecked = 0u;
    uint32_t posZProbeHitsChecked = 0u;
    uint32_t missesChecked = 0u;

    // Probe 0 sits at (-1, -1, -2): hits on the z = 0 quad arrive from the -Z side (dir.z > 0).
    // When FrontNormalFacesNegZ is false, that is the quad's back face; when true (Z mirror),
    // that is the quad's front face.
    const bool negZProbeSeesBackface = !scenario.FrontNormalFacesNegZ;
    for (uint32_t rayIndex = 0u; rayIndex < kRaysPerProbe; ++rayIndex)
    {
        const GameEngine::Mathematics::Vector3 rayDirection = SphericalFibonacciDirection(rayIndex, kRaysPerProbe);
        const Vec4& rayOutput = rays[rayIndex];
        if (rayDirection.z > 0.25f)
        {
            ++negZProbeHitsChecked;
            const float expectedDistance = 2.0f / rayDirection.z;
            if (negZProbeSeesBackface && !scenario.DoubleSided)
            {
                EXPECT_FLOAT_EQ(rayOutput[0], 0.0f) << "backface ray " << rayIndex << " leaked red";
                EXPECT_FLOAT_EQ(rayOutput[1], 0.0f) << "backface ray " << rayIndex << " leaked green";
                EXPECT_FLOAT_EQ(rayOutput[2], 0.0f) << "backface ray " << rayIndex << " leaked blue";
                EXPECT_LE(rayOutput[3], -kBackfaceDistanceOffset) << "backface ray " << rayIndex;
                EXPECT_NEAR(rayOutput[3], -(expectedDistance + kBackfaceDistanceOffset), 1.0e-3f)
                    << "backface ray " << rayIndex;
            }
            else
            {
                ExpectColorNear(rayOutput, expectedNegZRadiance, 2.0e-3f, "negZ-side shaded", rayIndex);
                EXPECT_NEAR(rayOutput[3], expectedDistance, 1.0e-3f) << "negZ-side shaded ray " << rayIndex;
            }
        }
        else if (rayDirection.z < -0.25f)
        {
            ++missesChecked;
            ExpectColorNear(rayOutput, kSkyRadiance, 2.0e-3f, "negZ-probe sky miss", rayIndex);
            EXPECT_FLOAT_EQ(rayOutput[3], kSkyMissDistance) << "negZ-probe sky miss ray " << rayIndex;
        }
    }

    // Probe 4 sits at (-1, -1, +2): hits on the z = 0 quad arrive from the +Z side (dir.z < 0).
    const bool posZProbeSeesBackface = scenario.FrontNormalFacesNegZ;
    for (uint32_t rayIndex = 0u; rayIndex < kRaysPerProbe; ++rayIndex)
    {
        const GameEngine::Mathematics::Vector3 rayDirection = SphericalFibonacciDirection(rayIndex, kRaysPerProbe);
        const Vec4& rayOutput = rays[4u * kRaysPerProbe + rayIndex];
        if (rayDirection.z < -0.25f)
        {
            ++posZProbeHitsChecked;
            const float expectedDistance = 2.0f / (-rayDirection.z);
            if (posZProbeSeesBackface && !scenario.DoubleSided)
            {
                EXPECT_FLOAT_EQ(rayOutput[0], 0.0f) << "posZ backface ray " << rayIndex << " leaked red";
                EXPECT_FLOAT_EQ(rayOutput[1], 0.0f) << "posZ backface ray " << rayIndex << " leaked green";
                EXPECT_FLOAT_EQ(rayOutput[2], 0.0f) << "posZ backface ray " << rayIndex << " leaked blue";
                EXPECT_LE(rayOutput[3], -kBackfaceDistanceOffset) << "posZ backface ray " << rayIndex;
                EXPECT_NEAR(rayOutput[3], -(expectedDistance + kBackfaceDistanceOffset), 1.0e-3f)
                    << "posZ backface ray " << rayIndex;
            }
            else
            {
                ExpectColorNear(rayOutput, expectedPosZRadiance, 2.0e-3f, "posZ-side shaded", rayIndex);
                EXPECT_NEAR(rayOutput[3], expectedDistance, 1.0e-3f) << "posZ-side shaded ray " << rayIndex;
            }
        }
        else if (rayDirection.z > 0.25f)
        {
            ExpectColorNear(rayOutput, kSkyRadiance, 2.0e-3f, "posZ-probe sky miss", rayIndex);
            EXPECT_FLOAT_EQ(rayOutput[3], kSkyMissDistance) << "posZ-probe sky miss ray " << rayIndex;
        }
    }

    EXPECT_GE(negZProbeHitsChecked, 16u);
    EXPECT_GE(posZProbeHitsChecked, 16u);
    EXPECT_GE(missesChecked, 16u);
}

class DDGITraceComputeTestBase : public ::testing::Test
{
  protected:
    static constexpr std::array<TraceScenario, 4> kScenarios{{
        {"SingleSided_Identity", false, GameEngine::Mathematics::Vector3(1.0f, 1.0f, 1.0f), false},
        {"DoubleSided_Identity", true, GameEngine::Mathematics::Vector3(1.0f, 1.0f, 1.0f), false},
        {"SingleSided_MirroredX", false, GameEngine::Mathematics::Vector3(-1.0f, 1.0f, 1.0f), false},
        {"SingleSided_MirroredZ", false, GameEngine::Mathematics::Vector3(1.0f, 1.0f, -1.0f), true},
    }};

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();

        // Release hardware acceleration structures before destroying the vertex/index/instance buffers they reference.
        if (IAccelerationStructureBackend* asBackend = m_Device->GetAccelerationStructureBackend())
        {
            if (m_HardwareTlasSlot.IsValid())
            {
                asBackend->ReleaseTlasSlot(m_HardwareTlasSlot);
                m_HardwareTlasSlot = {};
            }
            if (m_HardwareBlas.IsValid())
            {
                asBackend->DestroyBlas(m_HardwareBlas);
                m_HardwareBlas = {};
            }
            asBackend->CollectGarbage();
        }

        for (BufferHandle buffer : m_Buffers)
            m_Device->DestroyBuffer(buffer);
        for (TextureViewHandle view : m_Views)
            m_Device->DestroyTextureView(view);
        for (TextureHandle texture : m_Textures)
            m_Device->DestroyTexture(texture);
        for (SamplerHandle sampler : m_Samplers)
            m_Device->DestroySampler(sampler);
        m_Device->Shutdown();
    }

    // Host-written input buffer flushed via UpdateBuffer for Vulkan non-coherent memory safety.
    BufferHandle CreateUploadBuffer(const void* data, size_t bytes, uint32_t usageFlags, const char* debugName)
    {
        BufferDesc bufferDesc{};
        bufferDesc.size = bytes;
        bufferDesc.usage = usageFlags | static_cast<uint32_t>(BufferUsage::TransferDst);
        bufferDesc.memoryUsage = BufferMemoryUsage::Upload;
        bufferDesc.debugName = debugName;
        const BufferHandle buffer = m_Device->CreateBuffer(bufferDesc);
        EXPECT_TRUE(buffer.IsValid()) << debugName;
        if (buffer.IsValid())
        {
            m_Buffers.push_back(buffer);
            m_Device->UpdateBuffer(buffer, 0u, bytes, data);
        }
        return buffer;
    }

    // GPU-written output storage buffer initialized via UpdateBuffer and read back after WaitForIdle.
    BufferHandle CreateReadbackStorageBuffer(const void* initialData, size_t bytes, const char* debugName)
    {
        BufferDesc bufferDesc{};
        bufferDesc.size = bytes;
        bufferDesc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferDst);
        bufferDesc.memoryUsage = BufferMemoryUsage::Readback;
        bufferDesc.debugName = debugName;
        const BufferHandle buffer = m_Device->CreateBuffer(bufferDesc);
        EXPECT_TRUE(buffer.IsValid()) << debugName;
        if (buffer.IsValid())
        {
            m_Buffers.push_back(buffer);
            m_Device->UpdateBuffer(buffer, 0u, bytes, initialData);
        }
        return buffer;
    }

    TextureHandle CreateSeededTexture2D(uint32_t width, uint32_t height, const Vec4& fillValue, const char* debugName)
    {
        TextureDesc textureDesc{};
        textureDesc.width = width;
        textureDesc.height = height;
        textureDesc.depth = 1u;
        textureDesc.mipLevels = 1u;
        textureDesc.arrayLayers = 1u;
        textureDesc.sampleCount = 1u;
        textureDesc.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
        textureDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
        textureDesc.debugName = debugName;
        const TextureHandle texture = m_Device->CreateTexture(textureDesc);
        EXPECT_TRUE(texture.IsValid()) << debugName;
        if (!texture.IsValid())
            return {};
        m_Textures.push_back(texture);

        const std::array<uint16_t, 4> halfFill{
            GameEngine::Mathematics::FloatToHalf(fillValue[0]),
            GameEngine::Mathematics::FloatToHalf(fillValue[1]),
            GameEngine::Mathematics::FloatToHalf(fillValue[2]),
            GameEngine::Mathematics::FloatToHalf(fillValue[3]),
        };
        std::vector<uint16_t> pixelBytes(static_cast<size_t>(width) * height * 4u);
        for (size_t pixelIndex = 0u; pixelIndex < static_cast<size_t>(width) * height; ++pixelIndex)
        {
            for (size_t channel = 0u; channel < 4u; ++channel)
                pixelBytes[pixelIndex * 4u + channel] = halfFill[channel];
        }
        const BufferHandle uploadBuffer = CreateUploadBuffer(
            pixelBytes.data(), pixelBytes.size() * sizeof(uint16_t),
            static_cast<uint32_t>(BufferUsage::TransferSrc), "DDGI.TraceTest.TextureUpload");
        if (!uploadBuffer.IsValid())
            return {};

        auto commandList = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        commandList->Begin();
        commandList->Barrier(
            ResourceBarrier::CreateTextureBarrier(texture, ResourceState::Undefined, ResourceState::CopyDest));
        commandList->CopyBufferToTextureSubresource(uploadBuffer, texture, 0u, 0u, width, height, 0u);
        commandList->Barrier(
            ResourceBarrier::CreateTextureBarrier(texture, ResourceState::CopyDest, ResourceState::ShaderResource));
        commandList->End();
        m_Device->ExecuteCommandLists({commandList.get()});
        m_Device->WaitForIdle();
        return texture;
    }

    TextureViewHandle CreateSkyCubemap(const GameEngine::ColorLinear& skyColor)
    {
        TextureDesc skyDesc{};
        skyDesc.width = 1u;
        skyDesc.height = 1u;
        skyDesc.depth = 1u;
        skyDesc.mipLevels = 1u;
        skyDesc.arrayLayers = 6u;
        skyDesc.sampleCount = 1u;
        skyDesc.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
        skyDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
        skyDesc.flags = TextureCreateFlags::CubeCompatible;
        skyDesc.debugName = "DDGI.TraceTest.SkyCube";
        const TextureHandle skyTexture = m_Device->CreateTexture(skyDesc);
        EXPECT_TRUE(skyTexture.IsValid());
        if (!skyTexture.IsValid())
            return {};
        m_Textures.push_back(skyTexture);

        TextureViewDesc skyViewDesc{};
        skyViewDesc.viewType = TextureViewType::ViewCube;
        skyViewDesc.debugName = "DDGI.TraceTest.SkyCubeView";
        const TextureViewHandle skyView = m_Device->CreateTextureView(skyTexture, skyViewDesc);
        EXPECT_TRUE(skyView.IsValid());
        if (!skyView.IsValid())
            return {};
        m_Views.push_back(skyView);

        std::array<uint16_t, 6u * 4u> skyPixels{};
        for (size_t faceIndex = 0u; faceIndex < 6u; ++faceIndex)
        {
            skyPixels[faceIndex * 4u + 0u] = GameEngine::Mathematics::FloatToHalf(skyColor.r);
            skyPixels[faceIndex * 4u + 1u] = GameEngine::Mathematics::FloatToHalf(skyColor.g);
            skyPixels[faceIndex * 4u + 2u] = GameEngine::Mathematics::FloatToHalf(skyColor.b);
            skyPixels[faceIndex * 4u + 3u] = GameEngine::Mathematics::FloatToHalf(skyColor.a);
        }
        const BufferHandle uploadBuffer =
            CreateUploadBuffer(skyPixels.data(), sizeof(skyPixels),
                               static_cast<uint32_t>(BufferUsage::TransferSrc), "DDGI.TraceTest.SkyUpload");
        if (!uploadBuffer.IsValid())
            return {};

        auto commandList = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        commandList->Begin();
        commandList->Barrier(ResourceBarrier::CreateTextureBarrier(skyTexture, ResourceState::Undefined,
                                                                   ResourceState::CopyDest, 0u, 1u, 0u, 6u));
        for (uint32_t faceIndex = 0u; faceIndex < 6u; ++faceIndex)
        {
            commandList->CopyBufferToTextureSubresource(uploadBuffer, skyTexture, 0u, faceIndex, 1u, 1u,
                                                        faceIndex * 4u * sizeof(uint16_t));
        }
        commandList->Barrier(ResourceBarrier::CreateTextureBarrier(skyTexture, ResourceState::CopyDest,
                                                                   ResourceState::ShaderResource, 0u, 1u, 0u, 6u));
        commandList->End();
        m_Device->ExecuteCommandLists({commandList.get()});
        m_Device->WaitForIdle();
        return skyView;
    }

    void InitializeSharedScene(bool initializeHardwareLane)
    {
        using GameEngine::Engine::Renderer::SceneAccelerationStructureService;
        using GameEngine::Mathematics::Vector3;
        using namespace GameEngine::SceneBvh;

        std::string errorMessage;
        ASSERT_TRUE(LoadDDGIShippedKernel(*m_Device, "ddgi_trace_sw", m_SoftwareKernel, errorMessage)) << errorMessage;
        if (initializeHardwareLane)
        {
            ASSERT_TRUE(LoadDDGIShippedKernel(*m_Device, "ddgi_trace_hw", m_HardwareKernel, errorMessage))
                << errorMessage;
        }

        // Two opposing directional lights so +Z and -Z faces receive distinct, non-zero direct NEE radiance.
        m_LightData = LightBufferGpu{};
        m_LightData.Lights[0].Meta = {0u, 0u, 0u, 1u};
        m_LightData.Lights[0].DirIntensity = {0.0f, 0.0f, -1.0f, 3.0f};  // toLight = +Z
        m_LightData.Lights[0].ColorAreaWidth = {1.0f, 0.5f, 0.25f, 0.0f};
        m_LightData.Lights[1].Meta = {0u, 0u, 0u, 1u};
        m_LightData.Lights[1].DirIntensity = {0.0f, 0.0f, 1.0f, 2.0f};   // toLight = -Z
        m_LightData.Lights[1].ColorAreaWidth = {0.25f, 0.5f, 1.0f, 0.0f};
        m_LightBuffer = CreateUploadBuffer(&m_LightData, sizeof(m_LightData),
                                           static_cast<uint32_t>(BufferUsage::Storage), "DDGI.TraceTest.Lights");
        ASSERT_TRUE(m_LightBuffer.IsValid());

        m_ExpectedPosZRadiance =
            ExpectedShadedRadiance(kQuadBaseColor, GameEngine::ColorLinear(1.0f, 0.5f, 0.25f, 1.0f), 3.0f);
        m_ExpectedNegZRadiance =
            ExpectedShadedRadiance(kQuadBaseColor, GameEngine::ColorLinear(0.25f, 0.5f, 1.0f, 1.0f), 2.0f);

        const std::vector<Vec4> probeStates(kProbeCount, Vec4{0.0f, 0.0f, 0.0f, 1.0f});
        m_ProbeStateBuffer =
            CreateUploadBuffer(probeStates.data(), probeStates.size() * sizeof(Vec4),
                               static_cast<uint32_t>(BufferUsage::Storage), "DDGI.TraceTest.ProbeState");
        ASSERT_TRUE(m_ProbeStateBuffer.IsValid());

        m_LinearSampler = m_Device->CreateSampler(SamplerDesc::MaterialLinearClamp("DDGI.TraceTest.Sampler"));
        ASSERT_TRUE(m_LinearSampler.IsValid());
        m_Samplers.push_back(m_LinearSampler);

        m_SkyCubeView = CreateSkyCubemap(kSkyRadiance);
        ASSERT_TRUE(m_SkyCubeView.IsValid());

        m_PrevIrradianceTexture = CreateSeededTexture2D(
            16u, 32u, {kPreviousIrradiance.r, kPreviousIrradiance.g, kPreviousIrradiance.b, 1.0f},
            "DDGI.TraceTest.PrevIrradiance");
        m_PrevDepthTexture = CreateSeededTexture2D(
            16u, 32u, {100.0f, 10000.0f, 100.0f, 10000.0f}, "DDGI.TraceTest.PrevDepth");
        ASSERT_TRUE(m_PrevIrradianceTexture.IsValid() && m_PrevDepthTexture.IsValid());

        // Material map atlas: layer 0 is the turned-map picture. One mip: the trace footprint asks for level 5 or more.
        TextureDesc mapAtlasDesc{};
        mapAtlasDesc.width = 2u;
        mapAtlasDesc.height = 2u;
        mapAtlasDesc.depth = 1u;
        mapAtlasDesc.mipLevels = 1u;
        mapAtlasDesc.arrayLayers = 1u;
        mapAtlasDesc.sampleCount = 1u;
        mapAtlasDesc.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
        mapAtlasDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
        mapAtlasDesc.flags = TextureCreateFlags::ForceArrayView;
        mapAtlasDesc.debugName = "DDGI.TraceTest.MapAtlas";
        m_MapAtlasTexture = m_Device->CreateTexture(mapAtlasDesc);
        ASSERT_TRUE(m_MapAtlasTexture.IsValid());
        m_Textures.push_back(m_MapAtlasTexture);
        const BufferHandle atlasUpload =
            CreateUploadBuffer(TurnedMapScene::kTexels.data(), sizeof(TurnedMapScene::kTexels),
                               static_cast<uint32_t>(BufferUsage::TransferSrc), "DDGI.TraceTest.MapAtlasUpload");
        ASSERT_TRUE(atlasUpload.IsValid());
        auto atlasCommandList = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        atlasCommandList->Begin();
        atlasCommandList->Barrier(ResourceBarrier::CreateTextureBarrier(m_MapAtlasTexture, ResourceState::Undefined,
                                                                        ResourceState::CopyDest));
        atlasCommandList->CopyBufferToTextureSubresource(atlasUpload, m_MapAtlasTexture, 0u, 0u, 2u, 2u, 0u);
        atlasCommandList->Barrier(ResourceBarrier::CreateTextureBarrier(m_MapAtlasTexture, ResourceState::CopyDest,
                                                                        ResourceState::ShaderResource));
        atlasCommandList->End();
        m_Device->ExecuteCommandLists({atlasCommandList.get()});
        m_Device->WaitForIdle();

        // Material rows 0 (untextured) and TurnedMapScene::kMaterialRow, with their map table rows.
        alignas(16) std::array<uint8_t, kMaterialDataRowBytes * TurnedMapScene::kMaterialRowCount> materialRows{};
        GameEngine::MaterialGpuParams materialParams{};
        materialParams.uParams[0] = {kQuadBaseColor.r, kQuadBaseColor.g, kQuadBaseColor.b, kQuadBaseColor.a};
        materialParams.uParams[1] = {0.0f, 0.5f, 0.0f, 0.0f};
        materialParams.uParams[19] = {kQuadEmissive.r, kQuadEmissive.g, kQuadEmissive.b,
                                      GameEngine::Components::kReferenceWhiteNits};
        std::array<MaterialMapRowGpu, TurnedMapScene::kMaterialRowCount> mapRows{};
        for (uint32_t row = 0u; row < TurnedMapScene::kMaterialRowCount; ++row)
        {
            uint8_t* rowBytes = materialRows.data() + row * kMaterialDataRowBytes;
            std::memcpy(rowBytes, &materialParams, sizeof(materialParams));
            GameEngine::Engine::Renderer::WriteIdentityTextureTransforms(rowBytes);
        }
        uint8_t* turnedRow = materialRows.data() + TurnedMapScene::kMaterialRow * kMaterialDataRowBytes;
        float* slotRows = reinterpret_cast<float*>(turnedRow + GameEngine::Engine::Renderer::kMaterialParamBytes +
                                                   GameEngine::Engine::Renderer::kTextureIndexBytes);
        std::memcpy(slotRows, TurnedMapScene::kRows.data(), 4u * sizeof(float));  // TextureST[0]
        std::memcpy(slotRows + GameEngine::Engine::Renderer::kTextureSlotArraySize * 4u,
                    TurnedMapScene::kRows.data() + 4u, 4u * sizeof(float));      // TextureST2[0]
        mapRows[TurnedMapScene::kMaterialRow].Layers[0] = 0.0f;
        m_MaterialBuffer = CreateUploadBuffer(materialRows.data(), materialRows.size(),
                                              static_cast<uint32_t>(BufferUsage::Storage), "DDGI.TraceTest.MaterialParams");
        m_MapTableBuffer = CreateUploadBuffer(mapRows.data(), sizeof(mapRows), static_cast<uint32_t>(BufferUsage::Storage),
                                              "DDGI.TraceTest.MapTable");
        ASSERT_TRUE(m_MaterialBuffer.IsValid() && m_MapTableBuffer.IsValid());

        // CCW quad in z = 0 plane spanning [-20, 20] x [-20, 20] with local geometric normal (0, 0, +1).
        const std::array<Vector3, 4> quadPositions{
            Vector3(-20.0f, -20.0f, 0.0f),
            Vector3( 20.0f, -20.0f, 0.0f),
            Vector3( 20.0f,  20.0f, 0.0f),
            Vector3(-20.0f,  20.0f, 0.0f),
        };
        std::array<float, 8> quadTexCoords{};
        std::array<float, 20> hardwareVertices{};  // position, then uv, per vertex
        for (size_t vertex = 0u; vertex < quadPositions.size(); ++vertex)
        {
            const std::array<float, 2> uv = TurnedMapScene::VertexUV(quadPositions[vertex].x, quadPositions[vertex].y);
            quadTexCoords[vertex * 2u + 0u] = uv[0];
            quadTexCoords[vertex * 2u + 1u] = uv[1];
            hardwareVertices[vertex * 5u + 0u] = quadPositions[vertex].x;
            hardwareVertices[vertex * 5u + 1u] = quadPositions[vertex].y;
            hardwareVertices[vertex * 5u + 2u] = quadPositions[vertex].z;
            hardwareVertices[vertex * 5u + 3u] = uv[0];
            hardwareVertices[vertex * 5u + 4u] = uv[1];
        }
        const std::array<uint16_t, 6> quadIndices16{0u, 1u, 2u, 0u, 2u, 3u};
        const std::array<uint32_t, 6> quadIndices32{0u, 1u, 2u, 0u, 2u, 3u};
        const std::array<float, 12> softwarePositions{
            quadPositions[0].x, quadPositions[0].y, quadPositions[0].z,
            quadPositions[1].x, quadPositions[1].y, quadPositions[1].z,
            quadPositions[2].x, quadPositions[2].y, quadPositions[2].z,
            quadPositions[3].x, quadPositions[3].y, quadPositions[3].z,
        };

        MeshGeometryView softwareGeometryView{};
        softwareGeometryView.Positions = softwarePositions;
        softwareGeometryView.TexCoords = quadTexCoords;
        softwareGeometryView.Indices = quadIndices32;
        m_SoftwareBlas = ThreadedBvhBuilder::Build(softwareGeometryView);
        ASSERT_FALSE(m_SoftwareBlas.IsEmpty());
        m_SoftwareNodesBuffer = CreateUploadBuffer(
            m_SoftwareBlas.Nodes.data(), m_SoftwareBlas.Nodes.size() * sizeof(uint32_t),
            static_cast<uint32_t>(BufferUsage::Storage), "DDGI.TraceTest.SwNodes");
        m_SoftwareTriIndicesBuffer = CreateUploadBuffer(
            m_SoftwareBlas.TriangleIndices.data(), m_SoftwareBlas.TriangleIndices.size() * sizeof(uint32_t),
            static_cast<uint32_t>(BufferUsage::Storage), "DDGI.TraceTest.SwTriIndices");
        m_SoftwareTriMaterialsBuffer = CreateUploadBuffer(
            m_SoftwareBlas.TriangleMaterials.data(), m_SoftwareBlas.TriangleMaterials.size() * sizeof(uint32_t),
            static_cast<uint32_t>(BufferUsage::Storage), "DDGI.TraceTest.SwTriMaterials");
        m_SoftwareVertexBuffer = CreateUploadBuffer(
            m_SoftwareBlas.VertexData.data(), m_SoftwareBlas.VertexData.size() * sizeof(float),
            static_cast<uint32_t>(BufferUsage::Storage), "DDGI.TraceTest.SwVertexData");
        ASSERT_TRUE(m_SoftwareNodesBuffer.IsValid() && m_SoftwareTriIndicesBuffer.IsValid() &&
                    m_SoftwareTriMaterialsBuffer.IsValid() && m_SoftwareVertexBuffer.IsValid());

        if (!initializeHardwareLane)
            return;

        IAccelerationStructureBackend* asBackend = m_Device->GetAccelerationStructureBackend();
        ASSERT_NE(asBackend, nullptr);

        const BufferHandle vertexBuffer = CreateUploadBuffer(
            hardwareVertices.data(), sizeof(hardwareVertices),
            static_cast<uint32_t>(BufferUsage::Vertex | BufferUsage::AccelerationStructureBuildInput |
                                  BufferUsage::ShaderDeviceAddress),
            "DDGI.TraceTest.QuadVB");
        const BufferHandle indexBuffer = CreateUploadBuffer(
            quadIndices16.data(), sizeof(quadIndices16),
            static_cast<uint32_t>(BufferUsage::Index | BufferUsage::AccelerationStructureBuildInput |
                                  BufferUsage::ShaderDeviceAddress),
            "DDGI.TraceTest.QuadIB");
        ASSERT_TRUE(vertexBuffer.IsValid() && indexBuffer.IsValid());

        BlasTriangleGeometry blasGeometry{};
        blasGeometry.VertexAddress = m_Device->GetBufferDeviceAddress(vertexBuffer);
        blasGeometry.VertexStrideBytes = 5u * sizeof(float);
        blasGeometry.FirstVertex = 0u;
        blasGeometry.MaxVertex = 3u;
        blasGeometry.IndexAddress = m_Device->GetBufferDeviceAddress(indexBuffer);
        blasGeometry.FirstIndex = 0u;
        blasGeometry.IndexCount = 6u;
        blasGeometry.IndexKind = IndexType::Uint16;

        m_HardwareBlas = asBackend->CreateBlas(BlasDesc{blasGeometry});
        ASSERT_TRUE(m_HardwareBlas.IsValid());
        ASSERT_TRUE(asBackend->ReserveBlasScratch(m_HardwareBlas, BlasBuildMode::Build));
        auto blasCommandList = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        blasCommandList->Begin();
        asBackend->RecordPreBuildBarrier(*blasCommandList);
        asBackend->RecordBlasBuild(*blasCommandList, m_HardwareBlas, blasGeometry);
        blasCommandList->End();
        m_Device->ExecuteCommandLists({blasCommandList.get()});
        m_Device->WaitForIdle();
        asBackend->CollectGarbage();

        m_HardwareTlasSlot = asBackend->AcquireTlasSlot("DDGI.TraceTest.TLAS");
        ASSERT_TRUE(m_HardwareTlasSlot.IsValid());

        SceneAccelerationStructureService::MeshGeometryDescGPU meshDesc{};
        meshDesc.VertexAddress = blasGeometry.VertexAddress;
        meshDesc.IndexAddress = blasGeometry.IndexAddress;
        meshDesc.VertexStrideBytes = blasGeometry.VertexStrideBytes;
        meshDesc.FirstVertex = 0u;
        meshDesc.FirstIndex = 0u;
        meshDesc.IndexKind = static_cast<uint32_t>(IndexType::Uint16);
        meshDesc.UV0OffsetBytes = 3u * sizeof(float);
        m_HardwareMeshGeomBuffer = CreateUploadBuffer(
            &meshDesc, sizeof(meshDesc), static_cast<uint32_t>(BufferUsage::Storage), "DDGI.TraceTest.MeshGeom");

        const uint32_t noSkinnedOverride = 0xFFFFFFFFu;
        m_HardwareSkinnedRowMapBuffer = CreateUploadBuffer(
            &noSkinnedOverride, sizeof(noSkinnedOverride), static_cast<uint32_t>(BufferUsage::Storage),
            "DDGI.TraceTest.SkinnedRowMap");
        const SceneAccelerationStructureService::MeshGeometryDescGPU dummySkinnedRow{};
        m_HardwareSkinnedRowsBuffer = CreateUploadBuffer(
            &dummySkinnedRow, sizeof(dummySkinnedRow), static_cast<uint32_t>(BufferUsage::Storage),
            "DDGI.TraceTest.SkinnedRows");
        // Zero-initialized GridParamsGPU disables light-grid lookup (uGridConfig.w == 0) so HW trace uses linear NEE.
        const GameEngine::Engine::Renderer::GIWorldLightGrid::GridParamsGPU disabledLightGridParams{};
        m_HardwareLightGridParamsBuffer = CreateUploadBuffer(
            &disabledLightGridParams, sizeof(disabledLightGridParams), static_cast<uint32_t>(BufferUsage::Uniform),
            "DDGI.TraceTest.LightGridParams");
        const GameEngine::Engine::Renderer::GIWorldLightGrid::LightTemporalGPU dummyLightGridSlot{};
        m_HardwareLightGridDummyBuffer = CreateUploadBuffer(
            &dummyLightGridSlot, sizeof(dummyLightGridSlot), static_cast<uint32_t>(BufferUsage::Storage),
            "DDGI.TraceTest.LightGridDummy");
        // Zero-initialized ParamsGPU disables L2 radiance-cache lookup (uConfig.w == 0) so HW trace shades directly.
        const GameEngine::Engine::Renderer::GIWorldRadianceCache::ParamsGPU disabledRadianceCacheParams{};
        m_HardwareRadianceCacheParamsBuffer = CreateUploadBuffer(
            &disabledRadianceCacheParams, sizeof(disabledRadianceCacheParams), static_cast<uint32_t>(BufferUsage::Uniform),
            "DDGI.TraceTest.RadianceCacheParams");
        const std::array<uint8_t, 256u> dummyRadianceCacheBytes{};
        m_HardwareRadianceCacheDummyBuffer = CreateUploadBuffer(
            dummyRadianceCacheBytes.data(), dummyRadianceCacheBytes.size(), static_cast<uint32_t>(BufferUsage::Storage),
            "DDGI.TraceTest.RadianceCacheDummy");
        ASSERT_TRUE(m_HardwareMeshGeomBuffer.IsValid() && m_HardwareSkinnedRowMapBuffer.IsValid() &&
                    m_HardwareSkinnedRowsBuffer.IsValid() && m_HardwareLightGridParamsBuffer.IsValid() &&
                    m_HardwareLightGridDummyBuffer.IsValid() && m_HardwareRadianceCacheParamsBuffer.IsValid() &&
                    m_HardwareRadianceCacheDummyBuffer.IsValid());
    }

    // With turnedMap, the quad's material is the TurnedMapScene one: atlas layer 0 and the turned rows.
    std::vector<Vec4> DispatchSoftwareTrace(const TraceScenario& scenario,
                                            const GameEngine::Mathematics::Matrix4x4& worldMatrix,
                                            bool turnedMap = false)
    {
        using namespace GameEngine::SceneBvh;

        UberMaterial softwareMaterial{};
        softwareMaterial.BaseColorR = kQuadBaseColor.r;
        softwareMaterial.BaseColorG = kQuadBaseColor.g;
        softwareMaterial.BaseColorB = kQuadBaseColor.b;
        softwareMaterial.Metalness = 0.0f;
        softwareMaterial.Roughness = 0.5f;
        softwareMaterial.EmissiveR = kQuadEmissive.r;
        softwareMaterial.EmissiveG = kQuadEmissive.g;
        softwareMaterial.EmissiveB = kQuadEmissive.b;
        if (turnedMap)
        {
            softwareMaterial.AlbedoMapLayer = 0.0f;
            softwareMaterial.UvRow0X = TurnedMapScene::kRows[0];
            softwareMaterial.UvRow0Y = TurnedMapScene::kRows[1];
            softwareMaterial.UvRow0Z = TurnedMapScene::kRows[2];
            softwareMaterial.UvRow1X = TurnedMapScene::kRows[4];
            softwareMaterial.UvRow1Y = TurnedMapScene::kRows[5];
            softwareMaterial.UvRow1Z = TurnedMapScene::kRows[6];
        }

        TlasInstance softwareInstance{};
        softwareInstance.WorldFromLocal = worldMatrix;
        softwareInstance.LocalBounds = m_SoftwareBlas.LocalBounds;
        softwareInstance.BlasRoot = 0u;
        softwareInstance.BlasEnd = m_SoftwareBlas.NodeCount();
        softwareInstance.MaterialSlot = 0u;
        softwareInstance.GIEmitter = false;
        softwareInstance.DoubleSided = scenario.DoubleSided;
        const std::array<UberMaterial, 1> softwareMaterials{softwareMaterial};
        const std::array<TlasInstance, 1> softwareInstances{softwareInstance};
        const PackedTlas packedTlas = TlasPacker::Pack(softwareMaterials, softwareInstances);
        EXPECT_FALSE(packedTlas.IsEmpty());
        if (packedTlas.IsEmpty())
            return {};

        const BufferHandle packedSceneBuffer = CreateUploadBuffer(
            packedTlas.Buffer.data(), packedTlas.Buffer.size() * sizeof(float),
            static_cast<uint32_t>(BufferUsage::Storage), "DDGI.TraceTest.SwPackedScene");
        TraceSwParamsUboGpu softwareParams{};
        softwareParams.SwScene = {packedTlas.TlasNodeCount, packedTlas.InstanceBase, packedTlas.TlasBase, 0u};
        const BufferHandle paramsBuffer = CreateUploadBuffer(
            &softwareParams, sizeof(softwareParams), static_cast<uint32_t>(BufferUsage::Uniform),
            "DDGI.TraceTest.SwParams");
        std::vector<Vec4> rays(kProbeCount * kRaysPerProbe, Vec4{99.0f, 99.0f, 99.0f, 99.0f});
        const BufferHandle rayBuffer =
            CreateReadbackStorageBuffer(rays.data(), rays.size() * sizeof(Vec4), "DDGI.TraceTest.SwRays");
        if (!packedSceneBuffer.IsValid() || !paramsBuffer.IsValid() || !rayBuffer.IsValid())
            return {};

        DescriptorSetDesc descriptorSetDesc{};
        descriptorSetDesc.layout = m_SoftwareKernel.Layout;
        const DescriptorSetHandle descriptorSet = m_Device->CreateDescriptorSet(descriptorSetDesc);
        {
            NamedDescriptorWriter descriptorWriter(m_Device.get(), descriptorSet, m_SoftwareKernel.Meta, 0u);
            descriptorWriter.AddStorageBuffer("DDGILightBuffer", m_LightBuffer, 0u, sizeof(m_LightData));
            descriptorWriter.AddUniformBuffer("DDGIParams", paramsBuffer, 0u, sizeof(softwareParams));
            descriptorWriter.AddCombinedImageSampler("uPrevIrradianceAtlas", m_PrevIrradianceTexture, m_LinearSampler);
            descriptorWriter.AddCombinedImageSampler("uPrevDepthAtlas", m_PrevDepthTexture, m_LinearSampler);
            descriptorWriter.AddStorageBuffer("DDGIRayBuffer", rayBuffer, 0u, rays.size() * sizeof(Vec4));
            descriptorWriter.AddStorageBuffer("DDGIProbeStateRO", m_ProbeStateBuffer, 0u, kProbeCount * sizeof(Vec4));
            descriptorWriter.AddStorageBuffer("DDGISwPackedScene", packedSceneBuffer, 0u,
                                              packedTlas.Buffer.size() * sizeof(float));
            descriptorWriter.AddStorageBuffer("DDGISwNodes", m_SoftwareNodesBuffer, 0u,
                                              m_SoftwareBlas.Nodes.size() * sizeof(uint32_t));
            descriptorWriter.AddStorageBuffer("DDGISwTriangleIndices", m_SoftwareTriIndicesBuffer, 0u,
                                              m_SoftwareBlas.TriangleIndices.size() * sizeof(uint32_t));
            descriptorWriter.AddStorageBuffer("DDGISwTriangleMaterials", m_SoftwareTriMaterialsBuffer, 0u,
                                              m_SoftwareBlas.TriangleMaterials.size() * sizeof(uint32_t));
            descriptorWriter.AddStorageBuffer("DDGISwVertexData", m_SoftwareVertexBuffer, 0u,
                                              m_SoftwareBlas.VertexData.size() * sizeof(float));
            descriptorWriter.AddCombinedImageSampler("ge_ddgiMapAtlas", m_MapAtlasTexture, m_LinearSampler);
            EXPECT_TRUE(descriptorWriter.TryAddCombinedImageSampler("ge_ddgiSkyIrradiance", m_SkyCubeView, m_LinearSampler));
            descriptorWriter.Flush();
        }

        auto commandList = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        commandList->Begin();
        commandList->SetPipeline(m_SoftwareKernel.Pipeline);
        commandList->BindDescriptorSet(0u, descriptorSet, m_SoftwareKernel.Pipeline);
        commandList->Dispatch(kProbeCount, 1u, 1u);
        commandList->End();
        m_Device->ExecuteCommandLists({commandList.get()});
        m_Device->WaitForIdle();

        const void* mapped = m_Device->MapBuffer(rayBuffer);
        EXPECT_NE(mapped, nullptr);
        if (mapped != nullptr)
        {
            std::memcpy(rays.data(), mapped, rays.size() * sizeof(Vec4));
            m_Device->UnmapBuffer(rayBuffer);
        }
        return rays;
    }

    // With turnedMap, the instance takes material row TurnedMapScene::kMaterialRow.
    std::vector<Vec4> DispatchHardwareTrace(const TraceScenario& scenario,
                                            const GameEngine::Mathematics::Matrix4x4& worldMatrix,
                                            bool turnedMap = false)
    {
        using GameEngine::Engine::Renderer::SceneAccelerationStructureService;
        using GameEngine::Mathematics::Vector3;
        using GameEngine::Mathematics::Vector4;

        IAccelerationStructureBackend* asBackend = m_Device->GetAccelerationStructureBackend();
        EXPECT_NE(asBackend, nullptr);
        if (asBackend == nullptr)
            return {};

        GPUInstance gpuInstance{};
        gpuInstance.transform = worldMatrix;
        gpuInstance.prevTransform = worldMatrix;
        Vector4 normalColumn0;
        Vector4 normalColumn1;
        Vector4 normalColumn2;
        bool mirroredOut = false;
        MatrixUtils::ComputeNormalMatrixColumns(worldMatrix.Data(), normalColumn0, normalColumn1, normalColumn2,
                                                &mirroredOut);
        const bool expectMirrored = (scenario.Scale.x * scenario.Scale.y * scenario.Scale.z) < 0.0f;
        EXPECT_EQ(mirroredOut, expectMirrored);
        gpuInstance.normalMatrixCol0 = Vector3(normalColumn0.x, normalColumn0.y, normalColumn0.z);
        gpuInstance.normalMatrixCol1 = normalColumn1;
        gpuInstance.normalMatrixCol2 = normalColumn2;
        gpuInstance.meshIndex = 0u;
        gpuInstance.materialIndex = turnedMap ? TurnedMapScene::kMaterialRow : 0u;
        gpuInstance.flags = (expectMirrored ? kInstanceFlagMirrored : 0u) |
                            (scenario.DoubleSided ? kInstanceFlagDoubleSided : 0u);
        const BufferHandle instanceBuffer = CreateUploadBuffer(
            &gpuInstance, sizeof(gpuInstance), static_cast<uint32_t>(BufferUsage::Storage), "DDGI.TraceTest.HwInst");

        TlasInstanceData tlasInstance{};
        const float* matrixElements = worldMatrix.Data();
        for (uint32_t rowIndex = 0u; rowIndex < 3u; ++rowIndex)
        {
            for (uint32_t columnIndex = 0u; columnIndex < 4u; ++columnIndex)
                tlasInstance.Transform[rowIndex * 4u + columnIndex] = matrixElements[columnIndex * 4u + rowIndex];
        }
        tlasInstance.CustomIndexAndMask = (0u & 0x00FFFFFFu) | (0xFFu << 24u);
        tlasInstance.SbtOffsetAndFlags = kTlasInstanceFlagTriangleFacingCullDisable << 24u;
        tlasInstance.BlasAddress = asBackend->GetBlasDeviceAddress(m_HardwareBlas);

        const BufferHandle tlasInstanceBuffer = CreateUploadBuffer(
            &tlasInstance, sizeof(tlasInstance),
            static_cast<uint32_t>(BufferUsage::AccelerationStructureBuildInput | BufferUsage::ShaderDeviceAddress),
            "DDGI.TraceTest.TlasInstance");
        const bool prepared = asBackend->PrepareTlas(m_HardwareTlasSlot, 1u);
        EXPECT_TRUE(prepared);

        const TraceParamsUboGpu hardwareParams{};
        const BufferHandle paramsBuffer = CreateUploadBuffer(
            &hardwareParams, sizeof(hardwareParams), static_cast<uint32_t>(BufferUsage::Uniform),
            "DDGI.TraceTest.HwParams");
        std::vector<Vec4> rays(kProbeCount * kRaysPerProbe, Vec4{99.0f, 99.0f, 99.0f, 99.0f});
        const BufferHandle rayBuffer =
            CreateReadbackStorageBuffer(rays.data(), rays.size() * sizeof(Vec4), "DDGI.TraceTest.HwRays");
        if (!prepared || !instanceBuffer.IsValid() || !tlasInstanceBuffer.IsValid() || !paramsBuffer.IsValid() ||
            !rayBuffer.IsValid())
        {
            return {};
        }

        DescriptorSetDesc descriptorSetDesc{};
        descriptorSetDesc.layout = m_HardwareKernel.Layout;
        const DescriptorSetHandle descriptorSet = m_Device->CreateDescriptorSet(descriptorSetDesc);
        {
            NamedDescriptorWriter descriptorWriter(m_Device.get(), descriptorSet, m_HardwareKernel.Meta, 0u);
            descriptorWriter.AddStorageBuffer("DDGIInstanceBuffer", instanceBuffer, 0u, sizeof(gpuInstance));
            descriptorWriter.AddStorageBuffer("DDGIMaterialBuffer", m_MaterialBuffer, 0u,
                                              kMaterialDataRowBytes * TurnedMapScene::kMaterialRowCount);
            descriptorWriter.AddStorageBuffer("DDGILightBuffer", m_LightBuffer, 0u, sizeof(m_LightData));
            descriptorWriter.AddStorageBuffer("DDGIMeshGeometryBuffer", m_HardwareMeshGeomBuffer, 0u,
                                              sizeof(SceneAccelerationStructureService::MeshGeometryDescGPU));
            descriptorWriter.AddStorageBuffer("DDGISkinnedRowMap", m_HardwareSkinnedRowMapBuffer, 0u, sizeof(uint32_t));
            descriptorWriter.AddStorageBuffer("DDGISkinnedGeomRows", m_HardwareSkinnedRowsBuffer, 0u,
                                              sizeof(SceneAccelerationStructureService::MeshGeometryDescGPU));
            descriptorWriter.AddUniformBuffer("DDGIParams", paramsBuffer, 0u, sizeof(hardwareParams));
            descriptorWriter.AddCombinedImageSampler("uPrevIrradianceAtlas", m_PrevIrradianceTexture, m_LinearSampler);
            descriptorWriter.AddCombinedImageSampler("uPrevDepthAtlas", m_PrevDepthTexture, m_LinearSampler);
            descriptorWriter.AddStorageBuffer("DDGIRayBuffer", rayBuffer, 0u, rays.size() * sizeof(Vec4));
            descriptorWriter.AddStorageBuffer("DDGIProbeStateRO", m_ProbeStateBuffer, 0u, kProbeCount * sizeof(Vec4));
            descriptorWriter.AddUniformBuffer(
                "GICacheParams", m_HardwareRadianceCacheParamsBuffer, 0u,
                sizeof(GameEngine::Engine::Renderer::GIWorldRadianceCache::ParamsGPU));
            descriptorWriter.AddStorageBuffer("GICacheCheck", m_HardwareRadianceCacheDummyBuffer, 0u, 256u);
            descriptorWriter.AddStorageBuffer("GICachePayload", m_HardwareRadianceCacheDummyBuffer, 0u, 256u);
            descriptorWriter.AddStorageBuffer("GICacheWorklists", m_HardwareRadianceCacheDummyBuffer, 0u, 256u);
            descriptorWriter.AddStorageBuffer("GICacheNonStaticMask", m_HardwareRadianceCacheDummyBuffer, 0u, 256u);
            descriptorWriter.AddUniformBuffer(
                "GILightGridParams", m_HardwareLightGridParamsBuffer, 0u,
                sizeof(GameEngine::Engine::Renderer::GIWorldLightGrid::GridParamsGPU));
            descriptorWriter.AddStorageBuffer(
                "GILightGridCellMeta", m_HardwareLightGridDummyBuffer, 0u,
                sizeof(GameEngine::Engine::Renderer::GIWorldLightGrid::LightTemporalGPU));
            descriptorWriter.AddStorageBuffer(
                "GILightGridCellIndices", m_HardwareLightGridDummyBuffer, 0u,
                sizeof(GameEngine::Engine::Renderer::GIWorldLightGrid::LightTemporalGPU));
            descriptorWriter.AddStorageBuffer(
                "GILightTemporalBuffer", m_HardwareLightGridDummyBuffer, 0u,
                sizeof(GameEngine::Engine::Renderer::GIWorldLightGrid::LightTemporalGPU));
            descriptorWriter.AddCombinedImageSampler("ge_ddgiMapAtlas", m_MapAtlasTexture, m_LinearSampler);
            descriptorWriter.AddStorageBuffer("DDGIMapTable", m_MapTableBuffer, 0u,
                                              sizeof(MaterialMapRowGpu) * TurnedMapScene::kMaterialRowCount);
            EXPECT_TRUE(descriptorWriter.TryAddAccelerationStructure("uTlas", m_HardwareTlasSlot));
            EXPECT_TRUE(descriptorWriter.TryAddCombinedImageSampler("ge_ddgiSkyIrradiance", m_SkyCubeView, m_LinearSampler));
            descriptorWriter.Flush();
        }

        auto commandList = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        commandList->Begin();
        asBackend->RecordPreBuildBarrier(*commandList);
        asBackend->RecordTlasBuild(*commandList, m_HardwareTlasSlot, tlasInstanceBuffer, 0u, 1u);
        commandList->SetPipeline(m_HardwareKernel.Pipeline);
        commandList->BindDescriptorSet(0u, descriptorSet, m_HardwareKernel.Pipeline);
        commandList->Dispatch(kProbeCount, 1u, 1u);
        commandList->End();
        m_Device->ExecuteCommandLists({commandList.get()});
        m_Device->WaitForIdle();

        // Rewind the AS backend's frame scratch cursor between scenario dispatches.
        asBackend->CollectGarbage();

        const void* mapped = m_Device->MapBuffer(rayBuffer);
        EXPECT_NE(mapped, nullptr);
        if (mapped != nullptr)
        {
            std::memcpy(rays.data(), mapped, rays.size() * sizeof(Vec4));
            m_Device->UnmapBuffer(rayBuffer);
        }
        return rays;
    }

    // Every probe 0 and probe 4 hit clear of the blend band must shade with its TurnedMapScene texel as the
    // albedo; probe 0 sees the quad's -Z side (light 1), probe 4 its +Z side (light 0). Needs a double-sided quad.
    void VerifyTurnedMapLane(const char* laneName, const std::vector<Vec4>& rays) const
    {
        SCOPED_TRACE(laneName);
        std::array<uint32_t, 4> hitsPerTexel{};
        for (const uint32_t probe : {0u, 4u})
        {
            const PackedLightGpu& light = m_LightData.Lights[probe == 0u ? 1u : 0u];
            const GameEngine::ColorLinear lightColor(light.ColorAreaWidth[0], light.ColorAreaWidth[1],
                                                     light.ColorAreaWidth[2], 1.0f);
            for (uint32_t rayIndex = 0u; rayIndex < kRaysPerProbe; ++rayIndex)
            {
                const GameEngine::Mathematics::Vector3 direction = SphericalFibonacciDirection(rayIndex, kRaysPerProbe);
                const float towardQuad = probe == 0u ? direction.z : -direction.z;
                if (towardQuad <= 0.25f)
                    continue;
                const float hitT = 2.0f / towardQuad;
                const std::array<float, 2> uv =
                    TurnedMapScene::VertexUV(-1.0f + direction.x * hitT, -1.0f + direction.y * hitT);
                const int texel = TurnedMapScene::TexelAt(uv[0], uv[1]);
                if (texel < 0)
                    continue;
                ++hitsPerTexel[static_cast<size_t>(texel)];
                ExpectColorNear(rays[probe * kRaysPerProbe + rayIndex],
                                ExpectedShadedRadiance(TurnedMapScene::TexelColor(texel), lightColor,
                                                       light.DirIntensity[3]),
                                2.0e-3f, probe == 0u ? "probe 0 texel" : "probe 4 texel", rayIndex);
            }
        }
        for (size_t texel = 0u; texel < hitsPerTexel.size(); ++texel)
            EXPECT_GE(hitsPerTexel[texel], 5u) << "texel " << texel;
    }

    std::unique_ptr<IDevice> m_Device;
    DDGIShippedKernel m_SoftwareKernel;
    DDGIShippedKernel m_HardwareKernel;
    LightBufferGpu m_LightData{};
    GameEngine::ColorLinear m_ExpectedPosZRadiance{};
    GameEngine::ColorLinear m_ExpectedNegZRadiance{};

    BufferHandle m_LightBuffer{};
    BufferHandle m_ProbeStateBuffer{};
    SamplerHandle m_LinearSampler{};
    TextureViewHandle m_SkyCubeView{};
    TextureHandle m_PrevIrradianceTexture{};
    TextureHandle m_PrevDepthTexture{};
    TextureHandle m_MapAtlasTexture{};
    BufferHandle m_MaterialBuffer{};
    BufferHandle m_MapTableBuffer{};

    GameEngine::SceneBvh::ThreadedBvh m_SoftwareBlas{};
    BufferHandle m_SoftwareNodesBuffer{};
    BufferHandle m_SoftwareTriIndicesBuffer{};
    BufferHandle m_SoftwareTriMaterialsBuffer{};
    BufferHandle m_SoftwareVertexBuffer{};

    AccelerationStructureHandle m_HardwareBlas{};
    TlasSlotHandle m_HardwareTlasSlot{};
    BufferHandle m_HardwareMeshGeomBuffer{};
    BufferHandle m_HardwareSkinnedRowMapBuffer{};
    BufferHandle m_HardwareSkinnedRowsBuffer{};
    BufferHandle m_HardwareLightGridParamsBuffer{};
    BufferHandle m_HardwareLightGridDummyBuffer{};
    BufferHandle m_HardwareRadianceCacheParamsBuffer{};
    BufferHandle m_HardwareRadianceCacheDummyBuffer{};

    std::vector<BufferHandle> m_Buffers;
    std::vector<TextureHandle> m_Textures;
    std::vector<TextureViewHandle> m_Views;
    std::vector<SamplerHandle> m_Samplers;
};

class DDGISoftwareTraceComputeTest : public DDGITraceComputeTestBase
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan/Metal compute device available";
        InitializeSharedScene(false);
    }
};

class DDGIHardwareTraceParityTest : public DDGITraceComputeTestBase
{
  protected:
    void SetUp() override
    {
        m_Device = CreateRayQueryDevice();
        if (!m_Device)
            GTEST_SKIP() << "No ray-query capable Vulkan or Metal device available";
        InitializeSharedScene(true);
    }
};

TEST_F(DDGISoftwareTraceComputeTest, SoftwareTraceHandlesBackfacesDoubleSidedAndMirroredQuads)
{
    for (const TraceScenario& scenario : kScenarios)
    {
        SCOPED_TRACE(scenario.Name);
        GameEngine::Mathematics::Matrix4x4 worldMatrix = GameEngine::Mathematics::Matrix4x4::Identity();
        worldMatrix[0][0] = scenario.Scale.x;
        worldMatrix[1][1] = scenario.Scale.y;
        worldMatrix[2][2] = scenario.Scale.z;

        const std::vector<Vec4> softwareRays = DispatchSoftwareTrace(scenario, worldMatrix);
        ASSERT_EQ(softwareRays.size(), size_t{kProbeCount} * kRaysPerProbe);
        VerifyTraceLane("SW", scenario, softwareRays, m_ExpectedPosZRadiance, m_ExpectedNegZRadiance);
    }
}

TEST_F(DDGIHardwareTraceParityTest, HardwareAndSoftwareTraceAgreeOnBackfacesDoubleSidedAndMirroredQuads)
{
    for (const TraceScenario& scenario : kScenarios)
    {
        SCOPED_TRACE(scenario.Name);
        GameEngine::Mathematics::Matrix4x4 worldMatrix = GameEngine::Mathematics::Matrix4x4::Identity();
        worldMatrix[0][0] = scenario.Scale.x;
        worldMatrix[1][1] = scenario.Scale.y;
        worldMatrix[2][2] = scenario.Scale.z;

        const std::vector<Vec4> softwareRays = DispatchSoftwareTrace(scenario, worldMatrix);
        const std::vector<Vec4> hardwareRays = DispatchHardwareTrace(scenario, worldMatrix);
        ASSERT_EQ(softwareRays.size(), size_t{kProbeCount} * kRaysPerProbe);
        ASSERT_EQ(hardwareRays.size(), softwareRays.size());

        VerifyTraceLane("SW", scenario, softwareRays, m_ExpectedPosZRadiance, m_ExpectedNegZRadiance);
        VerifyTraceLane("HW", scenario, hardwareRays, m_ExpectedPosZRadiance, m_ExpectedNegZRadiance);

        for (size_t raySlot = 0u; raySlot < softwareRays.size(); ++raySlot)
        {
            for (size_t channel = 0u; channel < 4u; ++channel)
            {
                EXPECT_NEAR(hardwareRays[raySlot][channel], softwareRays[raySlot][channel], 2.0e-3f)
                    << "HW/SW mismatch at ray slot " << raySlot << " channel " << channel;
            }
        }
    }
}

TEST_F(DDGISoftwareTraceComputeTest, SoftwareTraceHitsTakeTheTexelOfATurnedScaledMovedUvTransform)
{
    const TraceScenario& doubleSided = kScenarios[1];
    const std::vector<Vec4> softwareRays =
        DispatchSoftwareTrace(doubleSided, GameEngine::Mathematics::Matrix4x4::Identity(), true);
    ASSERT_EQ(softwareRays.size(), size_t{kProbeCount} * kRaysPerProbe);
    VerifyTurnedMapLane("SW", softwareRays);
}

TEST_F(DDGIHardwareTraceParityTest, HardwareTraceHitsTakeTheTexelOfATurnedScaledMovedUvTransform)
{
    const TraceScenario& doubleSided = kScenarios[1];
    const std::vector<Vec4> hardwareRays =
        DispatchHardwareTrace(doubleSided, GameEngine::Mathematics::Matrix4x4::Identity(), true);
    ASSERT_EQ(hardwareRays.size(), size_t{kProbeCount} * kRaysPerProbe);
    VerifyTurnedMapLane("HW", hardwareRays);
}

// GE_DDGIResolveMaterialSurface is what the GI cache's requests and shade passes call; this kernel calls it
// on material row TurnedMapScene::kMaterialRow at a grid of mesh uvs.
TEST_F(DDGISoftwareTraceComputeTest, CacheMaterialResolveTakesTheTexelOfATurnedScaledMovedUvTransform)
{
#ifndef GE_RENDERER_REPO_ROOT
    GTEST_SKIP() << "GE_RENDERER_REPO_ROOT not defined";
#else
    static constexpr const char* kResolveKernel = R"(
#version 460
#define GE_DDGI_NO_BUFFER_REFERENCE 1
#include "Includes/ddgi_trace_common.glsl"

layout(std430, set = 0, binding = 0) readonly buffer DDGIMaterialBuffer
{
    GE_DDGIMaterialData ge_ddgiMaterials[];
};
layout(std430, set = 0, binding = 1) readonly buffer DDGIMapTable
{
    GE_DDGIMaterialMapRecord ge_ddgiMapTable[];
};
layout(set = 0, binding = 2) uniform sampler2DArray ge_ddgiMapAtlas;
layout(std430, set = 0, binding = 3) readonly buffer ResolveUVs
{
    vec2 ge_resolveUVs[];
};
layout(std430, set = 0, binding = 4) buffer ResolveDiffuse
{
    vec4 ge_resolveDiffuse[];
};

layout(local_size_x = 32, local_size_y = 1, local_size_z = 1) in;

void main()
{
    uint index = gl_GlobalInvocationID.x;
    if (index >= uint(ge_resolveUVs.length()))
        return;
    vec3 diffuse;
    vec3 emission;
    GE_DDGIResolveMaterialSurface(ge_ddgiMapAtlas, ge_ddgiMaterials[1], ge_ddgiMapTable[1], ge_resolveUVs[index],
                                  0.01, false, diffuse, emission);
    ge_resolveDiffuse[index] = vec4(diffuse, 1.0);
}
)";
    DDGIShippedKernel resolveKernel;
    std::string errorMessage;
    ASSERT_TRUE(LoadDDGIInlineKernel(*m_Device, kResolveKernel, "ddgi_resolve_turned_map_test.comp", resolveKernel,
                                     errorMessage))
        << errorMessage;

    constexpr uint32_t kGridSide = 5u;
    std::vector<std::array<float, 2>> uvs;
    for (uint32_t i = 0u; i < kGridSide; ++i)
        for (uint32_t j = 0u; j < kGridSide; ++j)
            uvs.push_back({0.1f + 0.2f * static_cast<float>(i), 0.1f + 0.2f * static_cast<float>(j)});
    const BufferHandle uvBuffer = CreateUploadBuffer(uvs.data(), uvs.size() * sizeof(uvs[0]),
                                                     static_cast<uint32_t>(BufferUsage::Storage),
                                                     "DDGI.TraceTest.ResolveUVs");
    std::vector<Vec4> diffuse(uvs.size(), Vec4{99.0f, 99.0f, 99.0f, 99.0f});
    const BufferHandle diffuseBuffer =
        CreateReadbackStorageBuffer(diffuse.data(), diffuse.size() * sizeof(Vec4), "DDGI.TraceTest.ResolveDiffuse");
    ASSERT_TRUE(uvBuffer.IsValid() && diffuseBuffer.IsValid());

    DescriptorSetDesc descriptorSetDesc{};
    descriptorSetDesc.layout = resolveKernel.Layout;
    const DescriptorSetHandle descriptorSet = m_Device->CreateDescriptorSet(descriptorSetDesc);
    {
        NamedDescriptorWriter descriptorWriter(m_Device.get(), descriptorSet, resolveKernel.Meta, 0u);
        descriptorWriter.AddStorageBuffer("DDGIMaterialBuffer", m_MaterialBuffer, 0u,
                                          kMaterialDataRowBytes * TurnedMapScene::kMaterialRowCount);
        descriptorWriter.AddStorageBuffer("DDGIMapTable", m_MapTableBuffer, 0u,
                                          sizeof(MaterialMapRowGpu) * TurnedMapScene::kMaterialRowCount);
        descriptorWriter.AddCombinedImageSampler("ge_ddgiMapAtlas", m_MapAtlasTexture, m_LinearSampler);
        descriptorWriter.AddStorageBuffer("ResolveUVs", uvBuffer, 0u, uvs.size() * sizeof(uvs[0]));
        descriptorWriter.AddStorageBuffer("ResolveDiffuse", diffuseBuffer, 0u, diffuse.size() * sizeof(Vec4));
        descriptorWriter.Flush();
    }

    auto commandList = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
    commandList->Begin();
    commandList->SetPipeline(resolveKernel.Pipeline);
    commandList->BindDescriptorSet(0u, descriptorSet, resolveKernel.Pipeline);
    commandList->Dispatch(1u, 1u, 1u);
    commandList->End();
    m_Device->ExecuteCommandLists({commandList.get()});
    m_Device->WaitForIdle();

    const void* mapped = m_Device->MapBuffer(diffuseBuffer);
    ASSERT_NE(mapped, nullptr);
    std::memcpy(diffuse.data(), mapped, diffuse.size() * sizeof(Vec4));
    m_Device->UnmapBuffer(diffuseBuffer);

    std::array<uint32_t, 4> uvsPerTexel{};
    for (size_t index = 0u; index < uvs.size(); ++index)
    {
        const int texel = TurnedMapScene::TexelAt(uvs[index][0], uvs[index][1]);
        if (texel < 0)
            continue;
        ++uvsPerTexel[static_cast<size_t>(texel)];
        ExpectColorNear(diffuse[index], TurnedMapScene::TexelColor(texel), 1.0e-3f, "resolve uv",
                        static_cast<uint32_t>(index));
    }
    for (size_t texel = 0u; texel < uvsPerTexel.size(); ++texel)
        EXPECT_EQ(uvsPerTexel[texel], 4u) << "texel " << texel;
#endif
}

}  // namespace
