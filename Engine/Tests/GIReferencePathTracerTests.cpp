// Headless cross-backend GPU and service tests for GIReferencePathTracer and gi_reference_pathtrace.comp.
// Covers the closed-box analytic gate (<= 1%), alpha cutout, back-face blocking, light filtering,
// atlas alphaCutoff, TLAS channel lifecycle, and live RenderGraph accumulation.

#include <gtest/gtest.h>

#include "Assets/ModelAsset.h"
#include "CBTTerrain/GITerrainClipmap.h"
#include "CBTTerrain/GIWaterPlaneList.h"
#include "CBTTerrainECS/CBTRenderFeature.h"
#include "CBTTerrainECS/GITraceSceneFeature.h"
#include "CBTTerrainECS/Systems/RegisterCBTSystems.h"
#include "Components/Rendering/LightPhotometry.h"
#include "Components/Terrain/Terrain.h"
#include "Engine/Rendering/DDGIMaterialMapAtlas.h"
#include "Engine/Rendering/DDGISceneService.h"
#include "Engine/Rendering/GIReferencePathTracer.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialSsboLayout.h"
#include "Engine/Rendering/Pipeline/Nodes/EngineNodeTypes.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"
#include "EngineLogCapture.h"
#include "GIReferenceTestKernel.h"
#include "GlslShim.h"
#include "Logger/Logger.h"
#include "Mathematics/VectorOps.h"
#include "Mathematics/HalfFloat.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Memory/AllocationCountScope.h"
#include "Ocean/OceanRenderFeature.h"
#include "PageStreaming/Height/HeightPageLayer.h"
#include "RayQueryTestDevice.h"
#include "Rendering/Common/MatrixUtils.h"
#include "Rendering/Core/AccelerationStructure.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/RenderGraph/RGWindowFrame.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/MaterialParamsLayout.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "TerrainECS/Systems/RegisterTerrainSystems.h"
#include "TerrainECS/TerrainPageFeature.h"
#include "TerrainECS/TerrainRenderFeature.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainPagedField.h"
#include "Types/Color.h"
#include "Types/StringId.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <glm/glm.hpp>

using namespace GameEngine::Rendering;
using GameEngine::ColorLinear;
using GameEngine::Engine::Renderer::DDGIMaterialMapAtlas;
using GameEngine::Engine::Renderer::ExtractedLight;
using GameEngine::Engine::Renderer::GIReferenceAirPoint;
using GameEngine::Engine::Renderer::GIReferenceMode;
using GameEngine::Engine::Renderer::GIReferencePathTracer;
using GameEngine::Engine::Renderer::GIReferenceSessionConfig;
using GameEngine::Engine::Renderer::ImageBasedLightingFeature;
using GameEngine::Engine::Renderer::Material;
using GameEngine::Engine::Renderer::PackDDGIAnalyticLights;
using GameEngine::Engine::Renderer::PaletteAllocation;
using GameEngine::Engine::Renderer::RenderServices;
using GameEngine::Engine::Renderer::SceneAccelerationStructureService;
using GameEngine::Engine::Renderer::SkinPalette;
using GameEngine::Engine::Renderer::SkinPaletteAtlas;
using GameEngine::Engine::Renderer::GIReferenceDetail::PackGIReferenceAirPoints;
using GameEngine::Tests::GIReferenceDirectDispatchDesc;
using GameEngine::Tests::GIReferenceTestKernel;
using GameEngine::Mathematics::MakeLookAtLH;
using GameEngine::Mathematics::MakePerspectiveLH_ZO_ReverseZ;
using GameEngine::Mathematics::Matrix4x4;
using GameEngine::Mathematics::Vector2;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::Vector4;

namespace GameEngine::Engine::Renderer
{

struct SceneAccelerationStructureServiceTestAccess
{
    static uint32_t HeldChannelCount(const SceneAccelerationStructureService& service)
    {
        return service.GetHeldChannelCount();
    }
};

struct GIReferencePathTracerTestAccess
{
    static bool HasReadbackRing(const GIReferencePathTracer& tracer)
    {
        return tracer.m_ReadbackRing.IsInitialized();
    }

    static uint32_t ReadbackRingCount(const GIReferencePathTracer& tracer)
    {
        return tracer.m_ReadbackRing.Count();
    }

    static bool IsReadbackInFlight(const GIReferencePathTracer& tracer)
    {
        return tracer.m_ReadbackInFlight;
    }

    static bool TickTlas(GIReferencePathTracer& tracer, Rendering::RenderGraph::RGFrame& frame,
                         RenderServices& services, bool anyBlasBecameReady,
                         bool& outHasPendingBlasBuilds, bool& outSceneChanged)
    {
        return tracer.TickTlas(frame, services, anyBlasBecameReady, outHasPendingBlasBuilds,
                               outSceneChanged);
    }
};

}  // namespace GameEngine::Engine::Renderer

namespace
{

template <typename CleanupFn>
class ScopeExit
{
  public:
    explicit ScopeExit(CleanupFn&& cleanup) : m_Cleanup(std::move(cleanup)) {}
    ~ScopeExit()
    {
        if (m_Active)
            m_Cleanup();
    }
    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;

  private:
    CleanupFn m_Cleanup;
    bool m_Active = true;
};

template <typename CleanupFn>
ScopeExit<CleanupFn> MakeScopeExit(CleanupFn&& cleanup)
{
    return ScopeExit<CleanupFn>(std::move(cleanup));
}

constexpr size_t kMaterialDataRowBytes = 784u;
static_assert(sizeof(GameEngine::MaterialGpuParams) <= kMaterialDataRowBytes,
              "MaterialGpuParams must fit within the 784-byte MaterialData SSBO row stride");

// GPU boundary: interleaved position + UV0 vertex (20 bytes) matching BlasTriangleGeometry.
struct PosUvVertexGpu
{
    float Position[3] = {};
    float Uv0[2] = {};
};
static_assert(sizeof(PosUvVertexGpu) == 20u, "PosUvVertexGpu stride must stay 20 bytes");
static_assert(offsetof(PosUvVertexGpu, Uv0) == 12u, "UV0 must start at byte offset 12");

// GPU boundary: std430 mirror of GE_DDGIMaterialMapRecord (16 bytes).
struct MaterialMapRowGpu
{
    float Layers[4] = {-1.0f, -1.0f, -1.0f, 0.0f};
};
static_assert(sizeof(MaterialMapRowGpu) == 16u, "MaterialMapRowGpu must stay 16 bytes");

// GPU boundary: 784-byte MaterialParamsSSBO row.
struct MaterialDataRowGpu
{
    std::array<uint8_t, kMaterialDataRowBytes> Bytes{};
};

std::unique_ptr<IDevice> CreateValidatedRayQueryDevice(std::string& outSkipReason)
{
    auto device = CreateRayQueryDevice(/*enableVulkanValidation=*/true);
    if (!device)
    {
        outSkipReason = "No hardware ray-query device available on this host";
        return nullptr;
    }
    if (device->GetAPI() == GraphicsAPI::Vulkan && !device->GetValidationStats().Enabled)
    {
        device->Shutdown();
        outSkipReason = "Vulkan validation layer unavailable";
        return nullptr;
    }
    return device;
}

void AssertVulkanValidationClean(const IDevice& device)
{
    if (device.GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(device.GetValidationStats().Enabled);
        EXPECT_EQ(device.GetValidationStats().ErrorCount, 0u);
    }
}

// Closed-form irradiance at (0, 0, 0) with upward normal (0, 1, 0) under a centered horizontal
// Lambertian emitter spanning [-halfX, +halfX] x [-halfZ, +halfZ] at height `height` above it
// with uniform emitted radiance `emittedRadiance` in an otherwise black open space.
double ExactCenteredRectangleIrradiance(double halfX, double halfZ, double height,
                                        double emittedRadiance)
{
    const double x = halfX / height;
    const double y = halfZ / height;
    const double denomX = std::sqrt(1.0 + x * x);
    const double denomY = std::sqrt(1.0 + y * y);
    const double termX = (x / denomX) * std::atan(y / denomX);
    const double termY = (y / denomY) * std::atan(x / denomY);
    return 2.0 * emittedRadiance * (termX + termY);
}

CameraData MakePerspectiveCamera(const Vector3& eye, const Vector3& target, const Vector3& up,
                                 float fovYRadians, float aspect)
{
    CameraData camera{};
    const Matrix4x4 view = MakeLookAtLH(eye, target, up);
    const Matrix4x4 proj = MakePerspectiveLH_ZO_ReverseZ(fovYRadians, aspect, 0.05f, 100.0f);
    camera.view = view;
    camera.proj = proj;
    camera.viewProj = proj * view;
    camera.viewRel = view;
    camera.viewProjRel = camera.viewProj;
    camera.cameraPos = Vector4(eye.x, eye.y, eye.z, 0.0f);
    return camera;
}

// Appends a quad centered at `center` spanned by unit axes `axisU` and `axisV`.
// Front face normal points along cross(axisU, axisV).
void AppendQuad(std::vector<PosUvVertexGpu>& vertices, std::vector<uint16_t>& indices,
                const Vector3& center, const Vector3& axisU, float halfU,
                const Vector3& axisV, float halfV)
{
    const auto base = static_cast<uint16_t>(vertices.size());
    const std::array<Vector3, 4> corners{
        center - axisU * halfU - axisV * halfV,
        center + axisU * halfU - axisV * halfV,
        center + axisU * halfU + axisV * halfV,
        center - axisU * halfU + axisV * halfV,
    };
    const std::array<Vector2, 4> uvs{
        Vector2(0.0f, 0.0f),
        Vector2(1.0f, 0.0f),
        Vector2(1.0f, 1.0f),
        Vector2(0.0f, 1.0f),
    };
    for (size_t i = 0u; i < 4u; ++i)
    {
        PosUvVertexGpu v{};
        v.Position[0] = corners[i].x;
        v.Position[1] = corners[i].y;
        v.Position[2] = corners[i].z;
        v.Uv0[0] = uvs[i].x;
        v.Uv0[1] = uvs[i].y;
        vertices.push_back(v);
    }
    const std::array<uint16_t, 6> quadIdx{0u, 1u, 2u, 0u, 2u, 3u};
    for (uint16_t idx : quadIdx)
        indices.push_back(static_cast<uint16_t>(base + idx));
}

// Builds a watertight 6-face cube spanning [-halfExtent, +halfExtent]^3 with inward-facing normals.
void BuildInwardClosedBox(float halfExtent, std::vector<PosUvVertexGpu>& vertices,
                          std::vector<uint16_t>& indices)
{
    vertices.clear();
    indices.clear();
    // +X wall (inward normal -X): cross((0,0,1), (0,1,0)) = (-1,0,0)
    AppendQuad(vertices, indices, Vector3(halfExtent, 0.0f, 0.0f),
               Vector3(0.0f, 0.0f, 1.0f), halfExtent, Vector3(0.0f, 1.0f, 0.0f), halfExtent);
    // -X wall (inward normal +X): cross((0,1,0), (0,0,1)) = (+1,0,0)
    AppendQuad(vertices, indices, Vector3(-halfExtent, 0.0f, 0.0f),
               Vector3(0.0f, 1.0f, 0.0f), halfExtent, Vector3(0.0f, 0.0f, 1.0f), halfExtent);
    // +Y ceiling (inward normal -Y): cross((1,0,0), (0,0,1)) = (0,-1,0)
    AppendQuad(vertices, indices, Vector3(0.0f, halfExtent, 0.0f),
               Vector3(1.0f, 0.0f, 0.0f), halfExtent, Vector3(0.0f, 0.0f, 1.0f), halfExtent);
    // -Y floor (inward normal +Y): cross((0,0,1), (1,0,0)) = (0,+1,0)
    AppendQuad(vertices, indices, Vector3(0.0f, -halfExtent, 0.0f),
               Vector3(0.0f, 0.0f, 1.0f), halfExtent, Vector3(1.0f, 0.0f, 0.0f), halfExtent);
    // +Z wall (inward normal -Z): cross((0,1,0), (1,0,0)) = (0,0,-1)
    AppendQuad(vertices, indices, Vector3(0.0f, 0.0f, halfExtent),
               Vector3(0.0f, 1.0f, 0.0f), halfExtent, Vector3(1.0f, 0.0f, 0.0f), halfExtent);
    // -Z wall (inward normal +Z): cross((1,0,0), (0,1,0)) = (0,0,+1)
    AppendQuad(vertices, indices, Vector3(0.0f, 0.0f, -halfExtent),
               Vector3(1.0f, 0.0f, 0.0f), halfExtent, Vector3(0.0f, 1.0f, 0.0f), halfExtent);
}

constexpr std::array<float, 8> kIdentityUvRows{1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
// u' = v, v' = 1 - u: the albedo map turned 90 degrees.
constexpr std::array<float, 8> kQuarterTurnUvRows{0.0f, 1.0f, 0.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f};

// Writes the albedo slot's uv rows where MaterialSystem packs them: TextureST[0] and TextureST2[0].
void SetAlbedoUvRows(MaterialDataRowGpu& row, const std::array<float, 8>& uvRows)
{
    using GameEngine::Engine::Renderer::kMaterialParamBytes;
    using GameEngine::Engine::Renderer::kTextureIndexBytes;
    using GameEngine::Engine::Renderer::kTextureSlotArraySize;
    const size_t row0Offset = kMaterialParamBytes + kTextureIndexBytes;
    const size_t row1Offset = row0Offset + kTextureSlotArraySize * 4u * sizeof(float);
    std::memcpy(row.Bytes.data() + row0Offset, uvRows.data(), 4u * sizeof(float));
    std::memcpy(row.Bytes.data() + row1Offset, uvRows.data() + 4u, 4u * sizeof(float));
}

MaterialDataRowGpu MakeMaterialRow(const ColorLinear& baseColor, const ColorLinear& emissiveColor,
                                   float emissiveScale = 1.0f, float metallic = 0.0f)
{
    MaterialDataRowGpu row{};
    SetAlbedoUvRows(row, kIdentityUvRows);
    GameEngine::MaterialGpuParams params{};
    params.uParams[0] = {baseColor.r, baseColor.g, baseColor.b, baseColor.a};
    params.uParams[1] = {metallic, 0.5f, 0.0f, 0.0f};
    params.uParams[19] = {emissiveColor.r, emissiveColor.g, emissiveColor.b,
                          emissiveScale * GameEngine::Components::kReferenceWhiteNits};
    std::memcpy(row.Bytes.data(), &params, sizeof(params));
    return row;
}

GPUInstance MakeIdentityInstance(uint32_t meshIndex, uint32_t materialIndex, uint32_t flags = 0u)
{
    GPUInstance inst{};
    inst.transform = Matrix4x4::Identity();
    inst.normalMatrixCol0 = Vector3(1.0f, 0.0f, 0.0f);
    inst.normalMatrixCol1 = Vector4(0.0f, 1.0f, 0.0f, 0.0f);
    inst.normalMatrixCol2 = Vector4(0.0f, 0.0f, 1.0f, 0.0f);
    inst.meshIndex = meshIndex;
    inst.materialIndex = materialIndex;
    inst.flags = flags;
    inst.boundingRadius = 100.0f;
    return inst;
}

TlasInstanceData MakeIdentityTlasRow(uint32_t customIndex, uint64_t blasAddress)
{
    TlasInstanceData row{};
    row.Transform[0] = 1.0f;
    row.Transform[5] = 1.0f;
    row.Transform[10] = 1.0f;
    row.CustomIndexAndMask = (customIndex & 0x00FFFFFFu) | (0xFFu << 24u);
    row.SbtOffsetAndFlags = kTlasInstanceFlagTriangleFacingCullDisable << 24u;
    row.BlasAddress = blasAddress;
    return row;
}

class GIReferencePathTracerGpuTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        std::string skipReason;
        m_Device = CreateValidatedRayQueryDevice(skipReason);
        if (!m_Device)
            GTEST_SKIP() << skipReason;
        ASSERT_TRUE(m_Kernel.Initialize(m_Device.get()));

        m_Sampler = m_Device->CreateSampler(SamplerDesc::MaterialLinearClamp("GIReference.Test.Sampler"));
        ASSERT_TRUE(m_Sampler.IsValid());
        m_Samplers.push_back(m_Sampler);

        m_SkyCubeView = CreateSkyCubemap(ColorLinear(0.0f, 0.0f, 0.0f, 1.0f));
        ASSERT_TRUE(m_SkyCubeView.IsValid());

        const uint32_t noSkinnedOverride = 0xFFFFFFFFu;
        m_DummySkinnedRowMap = CreateUploadBuffer(
            &noSkinnedOverride, sizeof(noSkinnedOverride),
            static_cast<uint32_t>(BufferUsage::Storage), "GIReference.Test.SkinnedRowMap");
        const SceneAccelerationStructureService::MeshGeometryDescGPU dummySkinnedRow{};
        m_DummySkinnedRows = CreateUploadBuffer(
            &dummySkinnedRow, sizeof(dummySkinnedRow),
            static_cast<uint32_t>(BufferUsage::Storage), "GIReference.Test.SkinnedRows");
        ASSERT_TRUE(m_DummySkinnedRowMap.IsValid() && m_DummySkinnedRows.IsValid());
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        m_Kernel.Shutdown();

        if (IAccelerationStructureBackend* asBackend = m_Device->GetAccelerationStructureBackend())
        {
            for (TlasSlotHandle slot : m_TlasSlots)
            {
                if (slot.IsValid())
                    asBackend->ReleaseTlasSlot(slot);
            }
            for (AccelerationStructureHandle blas : m_BlasHandles)
            {
                if (blas.IsValid())
                    asBackend->DestroyBlas(blas);
            }
            asBackend->CollectGarbage();
        }
        m_TlasSlots.clear();
        m_BlasHandles.clear();

        for (BufferHandle buffer : m_Buffers)
            m_Device->DestroyBuffer(buffer);
        for (TextureViewHandle view : m_Views)
            m_Device->DestroyTextureView(view);
        for (TextureHandle texture : m_Textures)
            m_Device->DestroyTexture(texture);
        for (SamplerHandle sampler : m_Samplers)
            m_Device->DestroySampler(sampler);
        AssertVulkanValidationClean(*m_Device);
        m_Device->Shutdown();
    }

    BufferHandle CreateUploadBuffer(const void* data, size_t bytes, uint32_t usageFlags,
                                    const char* debugName)
    {
        BufferDesc desc{};
        desc.size = bytes;
        desc.usage = usageFlags | static_cast<uint32_t>(BufferUsage::TransferDst);
        desc.memoryUsage = BufferMemoryUsage::Upload;
        desc.debugName = debugName;
        const BufferHandle buffer = m_Device->CreateBuffer(desc);
        EXPECT_TRUE(buffer.IsValid()) << debugName;
        if (buffer.IsValid())
        {
            m_Buffers.push_back(buffer);
            if (data != nullptr && bytes > 0u)
                m_Device->UpdateBuffer(buffer, 0u, bytes, data);
        }
        return buffer;
    }

    BufferHandle CreateReadbackBuffer(size_t bytes, uint32_t extraUsage, const char* debugName)
    {
        BufferDesc desc{};
        desc.size = bytes;
        desc.usage = extraUsage | static_cast<uint32_t>(BufferUsage::TransferDst);
        desc.memoryUsage = BufferMemoryUsage::Readback;
        desc.debugName = debugName;
        const BufferHandle buffer = m_Device->CreateBuffer(desc);
        EXPECT_TRUE(buffer.IsValid()) << debugName;
        if (buffer.IsValid())
        {
            m_Buffers.push_back(buffer);
            const std::vector<uint8_t> zeros(bytes, 0u);
            m_Device->UpdateBuffer(buffer, 0u, bytes, zeros.data());
        }
        return buffer;
    }

    TextureHandle CreateAccumTarget(uint32_t width, uint32_t height, const char* debugName)
    {
        TextureDesc desc{};
        desc.width = width;
        desc.height = height;
        desc.depth = 1u;
        desc.mipLevels = 1u;
        desc.arrayLayers = 1u;
        desc.sampleCount = 1u;
        desc.format = static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT);
        desc.usage = static_cast<uint32_t>(TextureUsage::UnorderedAccess |
                                           TextureUsage::ShaderResource |
                                           TextureUsage::TransferSrc);
        desc.initialState = ResourceState::UnorderedAccess;
        desc.debugName = debugName;
        const TextureHandle texture = m_Device->CreateTexture(desc);
        EXPECT_TRUE(texture.IsValid()) << debugName;
        if (texture.IsValid())
            m_Textures.push_back(texture);
        return texture;
    }

    TextureHandle CreateMapAtlasArray(uint32_t width, uint32_t height,
                                      const std::vector<uint8_t>& rgbaPixels, const char* debugName)
    {
        TextureDesc desc{};
        desc.width = width;
        desc.height = height;
        desc.depth = 1u;
        desc.mipLevels = 1u;
        desc.arrayLayers = 1u;
        desc.sampleCount = 1u;
        desc.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
        desc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
        desc.flags = TextureCreateFlags::ForceArrayView;
        desc.debugName = debugName;
        const TextureHandle texture = m_Device->CreateTexture(desc);
        EXPECT_TRUE(texture.IsValid()) << debugName;
        if (!texture.IsValid())
            return {};
        m_Textures.push_back(texture);

        const BufferHandle upload = CreateUploadBuffer(
            rgbaPixels.data(), rgbaPixels.size(),
            static_cast<uint32_t>(BufferUsage::TransferSrc), "GIReference.Test.MapAtlasUpload");
        if (!upload.IsValid())
            return {};

        auto cmd = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cmd->Begin();
        cmd->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::Undefined,
                                                           ResourceState::CopyDest));
        cmd->CopyBufferToTextureSubresource(upload, texture, 0u, 0u, width, height, 0u);
        cmd->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::CopyDest,
                                                           ResourceState::ShaderResource));
        cmd->End();
        m_Device->ExecuteCommandLists({cmd.get()});
        m_Device->WaitForIdle();
        return texture;
    }

    TextureViewHandle CreateSkyCubemapFaces(const std::array<ColorLinear, 6>& faceColors)
    {
        // Use 4x4 faces so seamless linear cubemap filtering near a face center stays strictly
        // inside that face without blending across neighboring faces.
        constexpr uint32_t kFaceSize = 4u;
        constexpr size_t kFacePixels = static_cast<size_t>(kFaceSize) * static_cast<size_t>(kFaceSize);

        TextureDesc skyDesc{};
        skyDesc.width = kFaceSize;
        skyDesc.height = kFaceSize;
        skyDesc.depth = 1u;
        skyDesc.mipLevels = 1u;
        skyDesc.arrayLayers = 6u;
        skyDesc.sampleCount = 1u;
        skyDesc.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
        skyDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
        skyDesc.flags = TextureCreateFlags::CubeCompatible;
        skyDesc.debugName = "GIReference.Test.SkyCube";
        const TextureHandle skyTex = m_Device->CreateTexture(skyDesc);
        EXPECT_TRUE(skyTex.IsValid());
        if (!skyTex.IsValid())
            return {};
        m_Textures.push_back(skyTex);

        TextureViewDesc viewDesc{};
        viewDesc.viewType = TextureViewType::ViewCube;
        viewDesc.debugName = "GIReference.Test.SkyCubeView";
        const TextureViewHandle view = m_Device->CreateTextureView(skyTex, viewDesc);
        EXPECT_TRUE(view.IsValid());
        if (!view.IsValid())
            return {};
        m_Views.push_back(view);

        std::vector<uint16_t> pixels(6u * kFacePixels * 4u, 0u);
        for (size_t face = 0u; face < 6u; ++face)
        {
            const uint16_t hr = GameEngine::Mathematics::FloatToHalf(faceColors[face].r);
            const uint16_t hg = GameEngine::Mathematics::FloatToHalf(faceColors[face].g);
            const uint16_t hb = GameEngine::Mathematics::FloatToHalf(faceColors[face].b);
            const uint16_t ha = GameEngine::Mathematics::FloatToHalf(faceColors[face].a);
            for (size_t px = 0u; px < kFacePixels; ++px)
            {
                const size_t base = (face * kFacePixels + px) * 4u;
                pixels[base + 0u] = hr;
                pixels[base + 1u] = hg;
                pixels[base + 2u] = hb;
                pixels[base + 3u] = ha;
            }
        }
        const BufferHandle upload = CreateUploadBuffer(
            pixels.data(), pixels.size() * sizeof(uint16_t),
            static_cast<uint32_t>(BufferUsage::TransferSrc), "GIReference.Test.SkyUpload");
        if (!upload.IsValid())
            return {};

        auto cmd = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cmd->Begin();
        cmd->Barrier(ResourceBarrier::CreateTextureBarrier(skyTex, ResourceState::Undefined,
                                                           ResourceState::CopyDest, 0u, 1u, 0u, 6u));
        for (uint32_t face = 0u; face < 6u; ++face)
        {
            cmd->CopyBufferToTextureSubresource(upload, skyTex, 0u, face, kFaceSize, kFaceSize,
                                                static_cast<size_t>(face) * kFacePixels * 4u * sizeof(uint16_t));
        }
        cmd->Barrier(ResourceBarrier::CreateTextureBarrier(skyTex, ResourceState::CopyDest,
                                                           ResourceState::ShaderResource, 0u, 1u, 0u, 6u));
        cmd->End();
        m_Device->ExecuteCommandLists({cmd.get()});
        m_Device->WaitForIdle();
        return view;
    }

    TextureViewHandle CreateSkyCubemap(const ColorLinear& skyColor)
    {
        return CreateSkyCubemapFaces(
            {skyColor, skyColor, skyColor, skyColor, skyColor, skyColor});
    }

    struct BuiltMesh
    {
        AccelerationStructureHandle Blas{};
        uint64_t BlasAddress = 0u;
        SceneAccelerationStructureService::MeshGeometryDescGPU GeomDesc{};
    };

    BuiltMesh BuildMeshBlas(const std::vector<PosUvVertexGpu>& vertices,
                            const std::vector<uint16_t>& indices, const char* debugName)
    {
        BuiltMesh result{};
        IAccelerationStructureBackend* asBackend = m_Device->GetAccelerationStructureBackend();
        EXPECT_NE(asBackend, nullptr);
        if (!asBackend)
            return result;

        const uint32_t vbUsage =
            static_cast<uint32_t>(BufferUsage::Vertex | BufferUsage::AccelerationStructureBuildInput |
                                  BufferUsage::ShaderDeviceAddress | BufferUsage::Storage);
        const uint32_t ibUsage =
            static_cast<uint32_t>(BufferUsage::Index | BufferUsage::AccelerationStructureBuildInput |
                                  BufferUsage::ShaderDeviceAddress | BufferUsage::Storage);
        const BufferHandle vb = CreateUploadBuffer(
            vertices.data(), vertices.size() * sizeof(PosUvVertexGpu), vbUsage, debugName);
        const BufferHandle ib = CreateUploadBuffer(
            indices.data(), indices.size() * sizeof(uint16_t), ibUsage, debugName);
        if (!vb.IsValid() || !ib.IsValid())
            return result;

        BlasTriangleGeometry geom{};
        geom.VertexAddress = m_Device->GetBufferDeviceAddress(vb);
        geom.VertexStrideBytes = sizeof(PosUvVertexGpu);
        geom.FirstVertex = 0u;
        geom.MaxVertex = static_cast<uint32_t>(vertices.size() - 1u);
        geom.IndexAddress = m_Device->GetBufferDeviceAddress(ib);
        geom.FirstIndex = 0u;
        geom.IndexCount = static_cast<uint32_t>(indices.size());
        geom.IndexKind = IndexType::Uint16;

        result.Blas = asBackend->CreateBlas(BlasDesc{geom});
        EXPECT_TRUE(result.Blas.IsValid()) << debugName;
        if (!result.Blas.IsValid())
            return result;
        m_BlasHandles.push_back(result.Blas);
        EXPECT_TRUE(asBackend->ReserveBlasScratch(result.Blas, BlasBuildMode::Build));

        auto cmd = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cmd->Begin();
        asBackend->RecordPreBuildBarrier(*cmd);
        asBackend->RecordBlasBuild(*cmd, result.Blas, geom);
        cmd->End();
        m_Device->ExecuteCommandLists({cmd.get()});
        m_Device->WaitForIdle();
        asBackend->CollectGarbage();

        result.BlasAddress = asBackend->GetBlasDeviceAddress(result.Blas);
        result.GeomDesc.VertexAddress = geom.VertexAddress;
        result.GeomDesc.IndexAddress = geom.IndexAddress;
        result.GeomDesc.VertexStrideBytes = geom.VertexStrideBytes;
        result.GeomDesc.FirstVertex = 0u;
        result.GeomDesc.FirstIndex = 0u;
        result.GeomDesc.IndexKind = static_cast<uint32_t>(IndexType::Uint16);
        result.GeomDesc.UV0OffsetBytes = static_cast<uint32_t>(offsetof(PosUvVertexGpu, Uv0));
        return result;
    }

    TlasSlotHandle BuildTlas(const std::vector<TlasInstanceData>& rows, const char* debugName)
    {
        IAccelerationStructureBackend* asBackend = m_Device->GetAccelerationStructureBackend();
        EXPECT_NE(asBackend, nullptr);
        if (!asBackend)
            return {};
        const TlasSlotHandle slot = asBackend->AcquireTlasSlot(debugName);
        EXPECT_TRUE(slot.IsValid()) << debugName;
        if (!slot.IsValid())
            return {};
        m_TlasSlots.push_back(slot);

        const BufferHandle instBuf = CreateUploadBuffer(
            rows.data(), rows.size() * sizeof(TlasInstanceData),
            static_cast<uint32_t>(BufferUsage::AccelerationStructureBuildInput |
                                  BufferUsage::ShaderDeviceAddress),
            debugName);
        EXPECT_TRUE(asBackend->PrepareTlas(slot, static_cast<uint32_t>(rows.size())));

        auto cmd = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cmd->Begin();
        asBackend->RecordPreBuildBarrier(*cmd);
        asBackend->RecordTlasBuild(*cmd, slot, instBuf, 0u, static_cast<uint32_t>(rows.size()));
        cmd->End();
        m_Device->ExecuteCommandLists({cmd.get()});
        m_Device->WaitForIdle();
        asBackend->CollectGarbage();
        return slot;
    }

    std::vector<ColorLinear> ReadbackTextureRGBA32F(TextureHandle texture, uint32_t width, uint32_t height)
    {
        const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
        const size_t bytes = pixelCount * 4u * sizeof(float);
        const BufferHandle readback = CreateReadbackBuffer(bytes, 0u, "GIReference.Test.TexReadback");
        auto cmd = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cmd->Begin();
        cmd->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::UnorderedAccess,
                                                           ResourceState::CopySource));
        cmd->CopyTextureToBuffer(texture, readback, width, height, 0u, 0u, 0u,
                                 static_cast<size_t>(width) * 4u * sizeof(float));
        cmd->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::CopySource,
                                                           ResourceState::UnorderedAccess));
        cmd->End();
        m_Device->ExecuteCommandLists({cmd.get()});
        m_Device->WaitForIdle();

        std::vector<ColorLinear> result(pixelCount);
        const void* mapped = m_Device->MapBuffer(readback);
        EXPECT_NE(mapped, nullptr);
        if (mapped)
        {
            const auto* floats = static_cast<const float*>(mapped);
            for (size_t i = 0u; i < pixelCount; ++i)
                result[i] = ColorLinear(floats[i * 4u + 0u], floats[i * 4u + 1u],
                                        floats[i * 4u + 2u], floats[i * 4u + 3u]);
            m_Device->UnmapBuffer(readback);
        }
        return result;
    }

    std::vector<ColorLinear> ReadbackColorBuffer(BufferHandle buffer, uint32_t count)
    {
        std::vector<ColorLinear> result(count);
        const void* mapped = m_Device->MapBuffer(buffer);
        EXPECT_NE(mapped, nullptr);
        if (mapped)
        {
            const auto* floats = static_cast<const float*>(mapped);
            for (uint32_t i = 0u; i < count; ++i)
                result[i] = ColorLinear(floats[i * 4u + 0u], floats[i * 4u + 1u],
                                        floats[i * 4u + 2u], floats[i * 4u + 3u]);
            m_Device->UnmapBuffer(buffer);
        }
        return result;
    }

    void DispatchFarOriginGroundPlane(const CameraData& camera, uint32_t width, uint32_t height,
                                      uint32_t seedSalt, std::string_view debugPrefix,
                                      std::vector<ColorLinear>& outPixels)
    {
        const std::string prefix(debugPrefix);
        // Flat horizontal ground quad at y = 0 centered ahead of the far-from-origin camera so every
        // center-column row intersects the plane cleanly.
        std::vector<PosUvVertexGpu> verts;
        std::vector<uint16_t> indices;
        AppendQuad(verts, indices, Vector3(2240.0f, 0.0f, -1180.0f), Vector3(0.0f, 0.0f, 1.0f), 1500.0f,
                   Vector3(1.0f, 0.0f, 0.0f), 1500.0f);
        const std::string groundMeshName = prefix + ".GroundMesh";
        const BuiltMesh groundMesh = BuildMeshBlas(verts, indices, groundMeshName.c_str());
        ASSERT_NE(groundMesh.BlasAddress, 0u);

        const std::string meshGeomName = prefix + ".MeshGeom";
        const BufferHandle meshGeomBuf = CreateUploadBuffer(
            &groundMesh.GeomDesc, sizeof(groundMesh.GeomDesc),
            static_cast<uint32_t>(BufferUsage::Storage), meshGeomName.c_str());
        const GPUInstance groundInst = MakeIdentityInstance(0u, 0u, kInstanceFlagDoubleSided);
        const std::string instName = prefix + ".Inst";
        const BufferHandle instBuf = CreateUploadBuffer(
            &groundInst, sizeof(groundInst), static_cast<uint32_t>(BufferUsage::Storage), instName.c_str());
        const std::string tlasName = prefix + ".TLAS";
        const TlasSlotHandle tlasSlot =
            BuildTlas({MakeIdentityTlasRow(0u, groundMesh.BlasAddress)}, tlasName.c_str());
        ASSERT_TRUE(tlasSlot.IsValid());

        const MaterialDataRowGpu matRow = MakeMaterialRow(ColorLinear(0.5f, 0.5f, 0.5f, 1.0f),
                                                          ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), 0.0f);
        const std::string matName = prefix + ".Mat";
        const BufferHandle matBuf = CreateUploadBuffer(
            &matRow, sizeof(matRow), static_cast<uint32_t>(BufferUsage::Storage), matName.c_str());

        std::vector<uint8_t> emptyLightBytes;
        uint32_t emptyLightCount = 0u;
        PackDDGIAnalyticLights({}, emptyLightBytes, emptyLightCount);
        const std::string lightsName = prefix + ".Lights";
        const BufferHandle lightBuf = CreateUploadBuffer(
            emptyLightBytes.data(), emptyLightBytes.size(), static_cast<uint32_t>(BufferUsage::Storage),
            lightsName.c_str());

        const std::vector<uint8_t> white1x1{255u, 255u, 255u, 255u};
        const std::string atlasName = prefix + ".Atlas";
        const TextureHandle dummyAtlas = CreateMapAtlasArray(1u, 1u, white1x1, atlasName.c_str());
        const MaterialMapRowGpu opaqueRow{};
        const std::string mapTableName = prefix + ".MapTable";
        const BufferHandle mapTableBuf = CreateUploadBuffer(
            &opaqueRow, sizeof(opaqueRow), static_cast<uint32_t>(BufferUsage::Storage),
            mapTableName.c_str());

        const std::vector<GIReferenceAirPoint> airPoints{
            {Vector3(camera.cameraPos.x, camera.cameraPos.y, camera.cameraPos.z),
             Vector3(0.0f, 1.0f, 0.0f), false}};
        std::vector<uint8_t> airInBytes;
        PackGIReferenceAirPoints(airPoints, airInBytes);
        const std::string airInName = prefix + ".AirIn";
        const BufferHandle airInBuf = CreateUploadBuffer(
            airInBytes.data(), airInBytes.size(), static_cast<uint32_t>(BufferUsage::Storage),
            airInName.c_str());
        const std::string airAccumName = prefix + ".AirAccum";
        const BufferHandle airAccumBuf = CreateReadbackBuffer(
            airPoints.size() * 4u * sizeof(float), static_cast<uint32_t>(BufferUsage::Storage),
            airAccumName.c_str());

        const std::string accumName = prefix + ".Accum";
        const TextureHandle accumTex = CreateAccumTarget(width, height, accumName.c_str());

        GIReferenceDirectDispatchDesc desc{};
        desc.TlasSlot = tlasSlot;
        desc.InstanceBuffer = instBuf;
        desc.InstanceBufferBytes = sizeof(groundInst);
        desc.MaterialBuffer = matBuf;
        desc.MaterialBufferBytes = sizeof(matRow);
        desc.LightBuffer = lightBuf;
        desc.LightBufferBytes = emptyLightBytes.size();
        desc.LightCount = emptyLightCount;
        desc.MeshGeometryBuffer = meshGeomBuf;
        desc.MeshGeometryBufferBytes = sizeof(groundMesh.GeomDesc);
        desc.SkyCubeView = m_SkyCubeView;
        desc.SkySampler = m_Sampler;
        desc.MapAtlas = dummyAtlas;
        desc.MapSampler = m_Sampler;
        desc.MapTableBuffer = mapTableBuf;
        desc.MapTableBytes = sizeof(opaqueRow);
        desc.SkinnedRowMapBuffer = m_DummySkinnedRowMap;
        desc.SkinnedRowMapBytes = sizeof(uint32_t);
        desc.SkinnedGeomRowsBuffer = m_DummySkinnedRows;
        desc.SkinnedGeomRowsBytes = sizeof(SceneAccelerationStructureService::MeshGeometryDescGPU);
        desc.AccumTarget = accumTex;
        desc.AirPointInputBuffer = airInBuf;
        desc.AirPointInputBytes = airInBytes.size();
        desc.AirPointAccumBuffer = airAccumBuf;
        desc.AirPointAccumBytes = airPoints.size() * 4u * sizeof(float);
        desc.Mode = GIReferenceMode::Full;
        desc.Width = width;
        desc.Height = height;
        desc.AirPointCount = 1u;
        desc.SampleBase = 0u;
        desc.SamplesPerDispatch = 1u;
        desc.MaxBounces = 1u;
        desc.RussianRouletteStartBounce = 1u;
        desc.SeedSalt = seedSalt;
        desc.SkyIntensityScale = 0.0f;
        desc.Camera = camera;
        ASSERT_TRUE(m_Kernel.Dispatch(desc));

        outPixels = ReadbackTextureRGBA32F(accumTex, width, height);
        ASSERT_EQ(outPixels.size(), static_cast<size_t>(width) * height);
    }

    std::unique_ptr<IDevice> m_Device;
    GIReferenceTestKernel m_Kernel;
    SamplerHandle m_Sampler{};
    TextureViewHandle m_SkyCubeView{};
    BufferHandle m_DummySkinnedRowMap{};
    BufferHandle m_DummySkinnedRows{};
    std::vector<BufferHandle> m_Buffers;
    std::vector<TextureHandle> m_Textures;
    std::vector<TextureViewHandle> m_Views;
    std::vector<SamplerHandle> m_Samplers;
    std::vector<AccelerationStructureHandle> m_BlasHandles;
    std::vector<TlasSlotHandle> m_TlasSlots;
};

}  // namespace

// Step 0a closed-box analytic gate (<= 1.0% error at rho = 0.5 and rho = 0.75).
// Inward-facing Lambertian cube with uniform L_e = 1.0 must converge to L_e / (1 - rho)
// for Full radiance and pi * L_e / (1 - rho) for IndirectDiffuse and each AirPoint.
TEST_F(GIReferencePathTracerGpuTest, ClosedBoxAnalyticGateWithinOnePercent)
{
    std::vector<PosUvVertexGpu> boxVertices;
    std::vector<uint16_t> boxIndices;
    BuildInwardClosedBox(2.0f, boxVertices, boxIndices);
    const BuiltMesh boxMesh = BuildMeshBlas(boxVertices, boxIndices, "ClosedBoxMesh");
    ASSERT_NE(boxMesh.BlasAddress, 0u);

    const BufferHandle meshGeomBuf = CreateUploadBuffer(
        &boxMesh.GeomDesc, sizeof(boxMesh.GeomDesc),
        static_cast<uint32_t>(BufferUsage::Storage), "ClosedBox.MeshGeom");
    const GPUInstance boxInst = MakeIdentityInstance(/*meshIndex=*/0u, /*materialIndex=*/0u, /*flags=*/0u);
    const BufferHandle instBuf = CreateUploadBuffer(
        &boxInst, sizeof(boxInst), static_cast<uint32_t>(BufferUsage::Storage), "ClosedBox.Inst");
    const TlasSlotHandle tlasSlot = BuildTlas({MakeIdentityTlasRow(0u, boxMesh.BlasAddress)}, "ClosedBox.TLAS");
    ASSERT_TRUE(tlasSlot.IsValid());

    std::vector<uint8_t> emptyLightBytes;
    uint32_t emptyLightCount = 0u;
    PackDDGIAnalyticLights({}, emptyLightBytes, emptyLightCount);
    const BufferHandle lightBuf = CreateUploadBuffer(
        emptyLightBytes.data(), emptyLightBytes.size(),
        static_cast<uint32_t>(BufferUsage::Storage), "ClosedBox.Lights");

    const std::vector<uint8_t> white1x1{255u, 255u, 255u, 255u};
    const TextureHandle dummyAtlas = CreateMapAtlasArray(1u, 1u, white1x1, "ClosedBox.MapAtlas");
    const MaterialMapRowGpu opaqueMapRow{};
    const BufferHandle mapTableBuf = CreateUploadBuffer(
        &opaqueMapRow, sizeof(opaqueMapRow), static_cast<uint32_t>(BufferUsage::Storage), "ClosedBox.MapTable");

    const std::vector<GIReferenceAirPoint> airPoints{
        {Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), false},
        {Vector3(0.5f, -0.4f, 0.3f), Vector3(-1.0f, 0.0f, 0.0f), false},
        {Vector3(-0.6f, 0.5f, -0.2f), Vector3(0.0f, 0.0f, -1.0f), false},
        {Vector3(0.2f, 0.1f, -0.3f), Vector3(0.0f, 1.0f, 0.0f), true},
    };
    std::vector<uint8_t> airInputBytes;
    PackGIReferenceAirPoints(airPoints, airInputBytes);
    const BufferHandle airInputBuf = CreateUploadBuffer(
        airInputBytes.data(), airInputBytes.size(),
        static_cast<uint32_t>(BufferUsage::Storage), "ClosedBox.AirIn");
    const BufferHandle airAccumBuf = CreateReadbackBuffer(
        airPoints.size() * 4u * sizeof(float), static_cast<uint32_t>(BufferUsage::Storage), "ClosedBox.AirAccum");

    constexpr uint32_t kWidth = 32u;
    constexpr uint32_t kHeight = 32u;
    const TextureHandle accumTex = CreateAccumTarget(kWidth, kHeight, "ClosedBox.Accum");
    const CameraData camera = MakePerspectiveCamera(
        Vector3(0.0f, 0.0f, -0.5f), Vector3(0.0f, 0.0f, 1.0f), Vector3(0.0f, 1.0f, 0.0f),
        1.0471976f, 1.0f);

    const std::array<float, 2> kAlbedos{0.5f, 0.75f};
    constexpr float kEmission = 1.0f;
    constexpr uint32_t kImageTotalSpp = 512u;
    constexpr uint32_t kImageChunkSpp = 64u;
    constexpr uint32_t kAirTotalSpp = 32768u;
    constexpr uint32_t kAirChunkSpp = 512u;

    for (float rho : kAlbedos)
    {
        SCOPED_TRACE(::testing::Message() << "rho=" << rho);
        const MaterialDataRowGpu matRow = MakeMaterialRow(
            ColorLinear(rho, rho, rho, 1.0f), ColorLinear(kEmission, kEmission, kEmission, 1.0f), 1.0f);
        const BufferHandle matBuf = CreateUploadBuffer(
            &matRow, sizeof(matRow), static_cast<uint32_t>(BufferUsage::Storage), "ClosedBox.Mat");

        GIReferenceDirectDispatchDesc desc{};
        desc.TlasSlot = tlasSlot;
        desc.InstanceBuffer = instBuf;
        desc.InstanceBufferBytes = sizeof(boxInst);
        desc.MaterialBuffer = matBuf;
        desc.MaterialBufferBytes = sizeof(matRow);
        desc.LightBuffer = lightBuf;
        desc.LightBufferBytes = emptyLightBytes.size();
        desc.LightCount = emptyLightCount;
        desc.MeshGeometryBuffer = meshGeomBuf;
        desc.MeshGeometryBufferBytes = sizeof(boxMesh.GeomDesc);
        desc.SkyCubeView = m_SkyCubeView;
        desc.SkySampler = m_Sampler;
        desc.MapAtlas = dummyAtlas;
        desc.MapSampler = m_Sampler;
        desc.MapTableBuffer = mapTableBuf;
        desc.MapTableBytes = sizeof(opaqueMapRow);
        desc.SkinnedRowMapBuffer = m_DummySkinnedRowMap;
        desc.SkinnedRowMapBytes = sizeof(uint32_t);
        desc.SkinnedGeomRowsBuffer = m_DummySkinnedRows;
        desc.SkinnedGeomRowsBytes = sizeof(SceneAccelerationStructureService::MeshGeometryDescGPU);
        desc.AccumTarget = accumTex;
        desc.AirPointInputBuffer = airInputBuf;
        desc.AirPointInputBytes = airInputBytes.size();
        desc.AirPointAccumBuffer = airAccumBuf;
        desc.AirPointAccumBytes = airPoints.size() * 4u * sizeof(float);
        desc.Width = kWidth;
        desc.Height = kHeight;
        desc.AirPointCount = static_cast<uint32_t>(airPoints.size());
        desc.MaxBounces = 64u;
        desc.RussianRouletteStartBounce = 3u;
        desc.SeedSalt = (rho > 0.6f) ? 7919u : 104729u;
        desc.SkyIntensityScale = 0.0f;
        desc.Camera = camera;

        const double expectedRadiance = static_cast<double>(kEmission) / (1.0 - static_cast<double>(rho));
        const double expectedIrradiance = static_cast<double>(GameEngine::Mathematics::Pi) * expectedRadiance;

        // Mode 0: Full outgoing radiance L_out = L_e / (1 - rho).
        desc.Mode = GIReferenceMode::Full;
        for (uint32_t base = 0u; base < kImageTotalSpp; base += kImageChunkSpp)
        {
            desc.SampleBase = base;
            desc.SamplesPerDispatch = kImageChunkSpp;
            ASSERT_TRUE(m_Kernel.Dispatch(desc));
        }
        const std::vector<ColorLinear> fullPixels = ReadbackTextureRGBA32F(accumTex, kWidth, kHeight);
        double fullMean = 0.0;
        for (const ColorLinear& pixel : fullPixels)
            fullMean += (static_cast<double>(pixel.r) + pixel.g + pixel.b) / 3.0;
        fullMean /= static_cast<double>(fullPixels.size());
        const double fullRelErrorPct = std::fabs(fullMean - expectedRadiance) / expectedRadiance * 100.0;

        // Mode 1: IndirectDiffuse incoming irradiance E_in = pi * L_e / (1 - rho).
        desc.Mode = GIReferenceMode::IndirectDiffuse;
        for (uint32_t base = 0u; base < kImageTotalSpp; base += kImageChunkSpp)
        {
            desc.SampleBase = base;
            desc.SamplesPerDispatch = kImageChunkSpp;
            ASSERT_TRUE(m_Kernel.Dispatch(desc));
        }
        const std::vector<ColorLinear> indirectPixels = ReadbackTextureRGBA32F(accumTex, kWidth, kHeight);
        double indirectMean = 0.0;
        for (const ColorLinear& pixel : indirectPixels)
            indirectMean += (static_cast<double>(pixel.r) + pixel.g + pixel.b) / 3.0;
        indirectMean /= static_cast<double>(indirectPixels.size());
        const double indirectRelErrorPct =
            std::fabs(indirectMean - expectedIrradiance) / expectedIrradiance * 100.0;

        // Mode 2: AirPoints interior irradiance E_air = pi * L_e / (1 - rho).
        desc.Mode = GIReferenceMode::AirPoints;
        for (uint32_t base = 0u; base < kAirTotalSpp; base += kAirChunkSpp)
        {
            desc.SampleBase = base;
            desc.SamplesPerDispatch = kAirChunkSpp;
            ASSERT_TRUE(m_Kernel.Dispatch(desc));
        }
        const std::vector<ColorLinear> airResults =
            ReadbackColorBuffer(airAccumBuf, static_cast<uint32_t>(airPoints.size()));
        const std::string rhoTag = (rho > 0.6f) ? "rho075" : "rho050";
        double airMean = 0.0;
        double maxAirPointErrPct = 0.0;
        for (size_t pointIdx = 0u; pointIdx < airResults.size(); ++pointIdx)
        {
            const ColorLinear& air = airResults[pointIdx];
            const double pointIrr = (static_cast<double>(air.r) + air.g + air.b) / 3.0;
            const double pointErrPct = std::fabs(pointIrr - expectedIrradiance) / expectedIrradiance * 100.0;
            airMean += pointIrr;
            maxAirPointErrPct = std::max(maxAirPointErrPct, pointErrPct);
            ::testing::Test::RecordProperty(
                std::format("closed_box_{}_air_p{}_mean", rhoTag, pointIdx),
                std::format("{:.6f}", pointIrr));
            ::testing::Test::RecordProperty(
                std::format("closed_box_{}_air_p{}_err_pct", rhoTag, pointIdx),
                std::format("{:.4f}", pointErrPct));
            EXPECT_LE(pointErrPct, 1.0) << "AirPoint " << pointIdx << " exceeded 1% analytic gate";
        }
        airMean /= static_cast<double>(airResults.size());
        const double airRelErrorPct =
            std::fabs(airMean - expectedIrradiance) / expectedIrradiance * 100.0;

        ::testing::Test::RecordProperty(
            std::format("closed_box_{}_full_mean", rhoTag), std::format("{:.6f}", fullMean));
        ::testing::Test::RecordProperty(
            std::format("closed_box_{}_full_err_pct", rhoTag), std::format("{:.4f}", fullRelErrorPct));
        ::testing::Test::RecordProperty(
            std::format("closed_box_{}_indirect_mean", rhoTag), std::format("{:.6f}", indirectMean));
        ::testing::Test::RecordProperty(
            std::format("closed_box_{}_indirect_err_pct", rhoTag),
            std::format("{:.4f}", indirectRelErrorPct));
        ::testing::Test::RecordProperty(
            std::format("closed_box_{}_air_mean", rhoTag), std::format("{:.6f}", airMean));
        ::testing::Test::RecordProperty(
            std::format("closed_box_{}_air_err_pct", rhoTag), std::format("{:.4f}", airRelErrorPct));
        ::testing::Test::RecordProperty(
            std::format("closed_box_{}_air_max_err_pct", rhoTag),
            std::format("{:.4f}", maxAirPointErrPct));

        Logger::Log::Info(
            "GIReference ClosedBox rho={:.2f}: Full={:.5f} (expected {:.5f}, err={:.4f}%) | "
            "IndirectDiffuse={:.5f} (expected {:.5f}, err={:.4f}%) | "
            "AirPointsMean={:.5f} (expected {:.5f}, err={:.4f}%, maxPointErr={:.4f}%)",
            rho, fullMean, expectedRadiance, fullRelErrorPct, indirectMean, expectedIrradiance,
            indirectRelErrorPct, airMean, expectedIrradiance, airRelErrorPct, maxAirPointErrPct);

        EXPECT_LE(fullRelErrorPct, 1.0) << "Full closed-box radiance exceeded 1% analytic gate";
        EXPECT_LE(indirectRelErrorPct, 1.0) << "IndirectDiffuse closed-box irradiance exceeded 1% analytic gate";
        EXPECT_LE(airRelErrorPct, 1.0) << "AirPoints closed-box irradiance exceeded 1% analytic gate";
    }
}

// Non-furnace analytic gate (<= 1.0% error in AirPoints and IndirectDiffuse): irradiance under
// one horizontal emissive rectangle in black space; uniform-hemisphere sampling shifts by > 40%.
TEST_F(GIReferencePathTracerGpuTest, EmissiveRectangleFormFactorGateWithinOnePercent)
{
    constexpr float kHalfX = 1.0f;
    constexpr float kHalfZ = 0.75f;
    constexpr float kHeight = 1.0f;
    constexpr float kEmission = 2.5f;

    // Receiver floor at y = 0 facing +Y (albedo = 0, emissive = 0: zero multi-bounce reflection).
    std::vector<PosUvVertexGpu> floorVerts;
    std::vector<uint16_t> floorIndices;
    AppendQuad(floorVerts, floorIndices, Vector3(0.0f, 0.0f, 0.0f),
               Vector3(0.0f, 0.0f, 1.0f), 0.5f, Vector3(1.0f, 0.0f, 0.0f), 0.5f);
    const BuiltMesh floorMesh = BuildMeshBlas(floorVerts, floorIndices, "FormFactor.Floor");
    ASSERT_NE(floorMesh.BlasAddress, 0u);

    // Centered horizontal emissive rectangle at y = kHeight facing -Y toward the floor.
    std::vector<PosUvVertexGpu> emitterVerts;
    std::vector<uint16_t> emitterIndices;
    AppendQuad(emitterVerts, emitterIndices, Vector3(0.0f, kHeight, 0.0f),
               Vector3(1.0f, 0.0f, 0.0f), kHalfX, Vector3(0.0f, 0.0f, 1.0f), kHalfZ);
    const BuiltMesh emitterMesh = BuildMeshBlas(emitterVerts, emitterIndices, "FormFactor.Emitter");
    ASSERT_NE(emitterMesh.BlasAddress, 0u);

    const std::array<SceneAccelerationStructureService::MeshGeometryDescGPU, 2> geomRows{
        floorMesh.GeomDesc,
        emitterMesh.GeomDesc,
    };
    const BufferHandle meshGeomBuf = CreateUploadBuffer(
        geomRows.data(), sizeof(geomRows), static_cast<uint32_t>(BufferUsage::Storage), "FormFactor.MeshGeom");

    const std::array<GPUInstance, 2> instances{
        MakeIdentityInstance(/*meshIndex=*/0u, /*materialIndex=*/0u, /*flags=*/0u),
        MakeIdentityInstance(/*meshIndex=*/1u, /*materialIndex=*/1u, /*flags=*/0u),
    };
    const BufferHandle instBuf = CreateUploadBuffer(
        instances.data(), sizeof(instances), static_cast<uint32_t>(BufferUsage::Storage), "FormFactor.Inst");
    const TlasSlotHandle tlasSlot = BuildTlas(
        {MakeIdentityTlasRow(0u, floorMesh.BlasAddress), MakeIdentityTlasRow(1u, emitterMesh.BlasAddress)},
        "FormFactor.TLAS");
    ASSERT_TRUE(tlasSlot.IsValid());

    const std::array<MaterialDataRowGpu, 2> materials{
        MakeMaterialRow(ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), 0.0f),
        MakeMaterialRow(ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), ColorLinear(kEmission, kEmission, kEmission, 1.0f), 1.0f),
    };
    const BufferHandle matBuf = CreateUploadBuffer(
        materials.data(), sizeof(materials), static_cast<uint32_t>(BufferUsage::Storage), "FormFactor.Mat");

    std::vector<uint8_t> noLightBytes;
    uint32_t noLightCount = 0u;
    PackDDGIAnalyticLights({}, noLightBytes, noLightCount);
    const BufferHandle lightBuf = CreateUploadBuffer(
        noLightBytes.data(), noLightBytes.size(), static_cast<uint32_t>(BufferUsage::Storage), "FormFactor.Lights");

    const std::vector<uint8_t> white1x1{255u, 255u, 255u, 255u};
    const TextureHandle dummyAtlas = CreateMapAtlasArray(1u, 1u, white1x1, "FormFactor.Atlas");
    const std::array<MaterialMapRowGpu, 2> mapRows{MaterialMapRowGpu{}, MaterialMapRowGpu{}};
    const BufferHandle mapTableBuf = CreateUploadBuffer(
        mapRows.data(), sizeof(mapRows), static_cast<uint32_t>(BufferUsage::Storage), "FormFactor.MapTable");

    constexpr float kAirY = 0.002f;
    const std::vector<GIReferenceAirPoint> airPoints{
        {Vector3(0.0f, kAirY, 0.0f), Vector3(0.0f, 1.0f, 0.0f), false},
    };
    std::vector<uint8_t> airInBytes;
    PackGIReferenceAirPoints(airPoints, airInBytes);
    const BufferHandle airInBuf = CreateUploadBuffer(
        airInBytes.data(), airInBytes.size(), static_cast<uint32_t>(BufferUsage::Storage), "FormFactor.AirIn");
    const BufferHandle airAccumBuf = CreateReadbackBuffer(
        airPoints.size() * 4u * sizeof(float), static_cast<uint32_t>(BufferUsage::Storage), "FormFactor.AirAccum");

    constexpr uint32_t kWidth = 32u;
    constexpr uint32_t kHeightPx = 32u;
    const TextureHandle accumTex = CreateAccumTarget(kWidth, kHeightPx, "FormFactor.Accum");
    // Camera at y = 0.5 looking straight down at a tiny patch around (0, 0, 0) on the black floor.
    const CameraData camera = MakePerspectiveCamera(
        Vector3(0.0f, 0.5f, 0.0f), Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f),
        0.02f, 1.0f);

    GIReferenceDirectDispatchDesc desc{};
    desc.TlasSlot = tlasSlot;
    desc.InstanceBuffer = instBuf;
    desc.InstanceBufferBytes = sizeof(instances);
    desc.MaterialBuffer = matBuf;
    desc.MaterialBufferBytes = sizeof(materials);
    desc.LightBuffer = lightBuf;
    desc.LightBufferBytes = noLightBytes.size();
    desc.LightCount = noLightCount;
    desc.MeshGeometryBuffer = meshGeomBuf;
    desc.MeshGeometryBufferBytes = sizeof(geomRows);
    desc.SkyCubeView = m_SkyCubeView;
    desc.SkySampler = m_Sampler;
    desc.MapAtlas = dummyAtlas;
    desc.MapSampler = m_Sampler;
    desc.MapTableBuffer = mapTableBuf;
    desc.MapTableBytes = sizeof(mapRows);
    desc.SkinnedRowMapBuffer = m_DummySkinnedRowMap;
    desc.SkinnedRowMapBytes = sizeof(uint32_t);
    desc.SkinnedGeomRowsBuffer = m_DummySkinnedRows;
    desc.SkinnedGeomRowsBytes = sizeof(SceneAccelerationStructureService::MeshGeometryDescGPU);
    desc.AccumTarget = accumTex;
    desc.AirPointInputBuffer = airInBuf;
    desc.AirPointInputBytes = airInBytes.size();
    desc.AirPointAccumBuffer = airAccumBuf;
    desc.AirPointAccumBytes = airPoints.size() * 4u * sizeof(float);
    desc.Width = kWidth;
    desc.Height = kHeightPx;
    desc.AirPointCount = static_cast<uint32_t>(airPoints.size());
    desc.MaxBounces = 4u;
    desc.RussianRouletteStartBounce = 3u;
    desc.SeedSalt = 31337u;
    desc.SkyIntensityScale = 0.0f;
    desc.Camera = camera;

    // 1. AirPoints mode at (0, kAirY, 0).
    constexpr uint32_t kAirTotalSpp = 131072u;
    constexpr uint32_t kAirChunkSpp = 512u;
    desc.Mode = GIReferenceMode::AirPoints;
    for (uint32_t base = 0u; base < kAirTotalSpp; base += kAirChunkSpp)
    {
        desc.SampleBase = base;
        desc.SamplesPerDispatch = kAirChunkSpp;
        ASSERT_TRUE(m_Kernel.Dispatch(desc));
    }
    const std::vector<ColorLinear> airResults = ReadbackColorBuffer(airAccumBuf, 1u);
    const double airMean = (static_cast<double>(airResults[0].r) + airResults[0].g + airResults[0].b) / 3.0;
    const double expectedAir = ExactCenteredRectangleIrradiance(kHalfX, kHalfZ, kHeight - kAirY, kEmission);
    const double airErrPct = std::fabs(airMean - expectedAir) / expectedAir * 100.0;

    // 2. IndirectDiffuse mode on the black floor at y = 0.
    constexpr uint32_t kImageTotalSpp = 512u;
    constexpr uint32_t kImageChunkSpp = 64u;
    desc.Mode = GIReferenceMode::IndirectDiffuse;
    for (uint32_t base = 0u; base < kImageTotalSpp; base += kImageChunkSpp)
    {
        desc.SampleBase = base;
        desc.SamplesPerDispatch = kImageChunkSpp;
        ASSERT_TRUE(m_Kernel.Dispatch(desc));
    }
    const std::vector<ColorLinear> indirectPixels = ReadbackTextureRGBA32F(accumTex, kWidth, kHeightPx);
    double indirectMean = 0.0;
    for (const ColorLinear& pixel : indirectPixels)
        indirectMean += (static_cast<double>(pixel.r) + pixel.g + pixel.b) / 3.0;
    indirectMean /= static_cast<double>(indirectPixels.size());
    const double expectedFloor = ExactCenteredRectangleIrradiance(kHalfX, kHalfZ, kHeight, kEmission);
    const double indirectErrPct = std::fabs(indirectMean - expectedFloor) / expectedFloor * 100.0;

    ::testing::Test::RecordProperty("rect_form_factor_air_mean", std::format("{:.6f}", airMean));
    ::testing::Test::RecordProperty("rect_form_factor_air_expected", std::format("{:.6f}", expectedAir));
    ::testing::Test::RecordProperty("rect_form_factor_air_err_pct", std::format("{:.4f}", airErrPct));
    ::testing::Test::RecordProperty("rect_form_factor_indirect_mean", std::format("{:.6f}", indirectMean));
    ::testing::Test::RecordProperty("rect_form_factor_indirect_expected", std::format("{:.6f}", expectedFloor));
    ::testing::Test::RecordProperty("rect_form_factor_indirect_err_pct", std::format("{:.4f}", indirectErrPct));

    Logger::Log::Info(
        "GIReference EmissiveRectangleFormFactor: AirPoints={:.5f} (expected {:.5f}, err={:.4f}%) | "
        "IndirectDiffuse={:.5f} (expected {:.5f}, err={:.4f}%)",
        airMean, expectedAir, airErrPct, indirectMean, expectedFloor, indirectErrPct);

    EXPECT_LE(airErrPct, 1.0) << "AirPoints rectangle form factor exceeded 1% analytic gate";
    EXPECT_LE(indirectErrPct, 1.0) << "IndirectDiffuse rectangle form factor exceeded 1% analytic gate";
}

// Sky miss radiance contract: rays that miss geometry must sample the directional sky radiance
// cube (mip 0) scaled by skyIntensityScale, without cosine blurring or 1/PI division.
TEST_F(GIReferencePathTracerGpuTest, SkyMissReadsDirectionalRadianceNotIrradiance)
{
    // Place one small quad far behind the camera so the TLAS is non-empty while forward rays miss.
    std::vector<PosUvVertexGpu> behindVerts;
    std::vector<uint16_t> behindIndices;
    AppendQuad(behindVerts, behindIndices, Vector3(0.0f, 0.0f, -20.0f),
               Vector3(1.0f, 0.0f, 0.0f), 0.5f, Vector3(0.0f, 1.0f, 0.0f), 0.5f);
    const BuiltMesh behindMesh = BuildMeshBlas(behindVerts, behindIndices, "SkyMiss.BehindQuad");
    ASSERT_NE(behindMesh.BlasAddress, 0u);

    const BufferHandle meshGeomBuf = CreateUploadBuffer(
        &behindMesh.GeomDesc, sizeof(behindMesh.GeomDesc),
        static_cast<uint32_t>(BufferUsage::Storage), "SkyMiss.MeshGeom");
    const GPUInstance inst = MakeIdentityInstance(0u, 0u, 0u);
    const BufferHandle instBuf = CreateUploadBuffer(
        &inst, sizeof(inst), static_cast<uint32_t>(BufferUsage::Storage), "SkyMiss.Inst");
    const TlasSlotHandle tlasSlot = BuildTlas({MakeIdentityTlasRow(0u, behindMesh.BlasAddress)}, "SkyMiss.TLAS");
    ASSERT_TRUE(tlasSlot.IsValid());

    const MaterialDataRowGpu blackMat = MakeMaterialRow(
        ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), 0.0f);
    const BufferHandle matBuf = CreateUploadBuffer(
        &blackMat, sizeof(blackMat), static_cast<uint32_t>(BufferUsage::Storage), "SkyMiss.Mat");

    std::vector<uint8_t> noLightBytes;
    uint32_t noLightCount = 0u;
    PackDDGIAnalyticLights({}, noLightBytes, noLightCount);
    const BufferHandle lightBuf = CreateUploadBuffer(
        noLightBytes.data(), noLightBytes.size(), static_cast<uint32_t>(BufferUsage::Storage), "SkyMiss.Lights");

    const std::vector<uint8_t> white1x1{255u, 255u, 255u, 255u};
    const TextureHandle dummyAtlas = CreateMapAtlasArray(1u, 1u, white1x1, "SkyMiss.Atlas");
    const MaterialMapRowGpu opaqueRow{};
    const BufferHandle mapTableBuf = CreateUploadBuffer(
        &opaqueRow, sizeof(opaqueRow), static_cast<uint32_t>(BufferUsage::Storage), "SkyMiss.MapTable");

    const std::vector<GIReferenceAirPoint> dummyAir{{Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), false}};
    std::vector<uint8_t> airInBytes;
    PackGIReferenceAirPoints(dummyAir, airInBytes);
    const BufferHandle airInBuf = CreateUploadBuffer(
        airInBytes.data(), airInBytes.size(), static_cast<uint32_t>(BufferUsage::Storage), "SkyMiss.AirIn");
    const BufferHandle airAccumBuf = CreateReadbackBuffer(
        16u, static_cast<uint32_t>(BufferUsage::Storage), "SkyMiss.AirAccum");

    // Non-uniform directional sky: only +Z (face 4) carries radiance (3.0, 0.5, 0.25); other 5 faces are black.
    const std::array<ColorLinear, 6> directionalFaces{
        ColorLinear(0.0f, 0.0f, 0.0f, 1.0f),    // +X
        ColorLinear(0.0f, 0.0f, 0.0f, 1.0f),    // -X
        ColorLinear(0.0f, 0.0f, 0.0f, 1.0f),    // +Y
        ColorLinear(0.0f, 0.0f, 0.0f, 1.0f),    // -Y
        ColorLinear(3.0f, 0.5f, 0.25f, 1.0f),   // +Z
        ColorLinear(0.0f, 0.0f, 0.0f, 1.0f),    // -Z
    };
    const TextureViewHandle directionalSkyView = CreateSkyCubemapFaces(directionalFaces);
    ASSERT_TRUE(directionalSkyView.IsValid());

    constexpr uint32_t kWidth = 8u;
    constexpr uint32_t kHeight = 8u;
    const TextureHandle accumTex = CreateAccumTarget(kWidth, kHeight, "SkyMiss.Accum");

    GIReferenceDirectDispatchDesc desc{};
    desc.TlasSlot = tlasSlot;
    desc.InstanceBuffer = instBuf;
    desc.InstanceBufferBytes = sizeof(inst);
    desc.MaterialBuffer = matBuf;
    desc.MaterialBufferBytes = sizeof(blackMat);
    desc.LightBuffer = lightBuf;
    desc.LightBufferBytes = noLightBytes.size();
    desc.LightCount = noLightCount;
    desc.MeshGeometryBuffer = meshGeomBuf;
    desc.MeshGeometryBufferBytes = sizeof(behindMesh.GeomDesc);
    desc.SkyCubeView = directionalSkyView;
    desc.SkySampler = m_Sampler;
    desc.MapAtlas = dummyAtlas;
    desc.MapSampler = m_Sampler;
    desc.MapTableBuffer = mapTableBuf;
    desc.MapTableBytes = sizeof(opaqueRow);
    desc.SkinnedRowMapBuffer = m_DummySkinnedRowMap;
    desc.SkinnedRowMapBytes = sizeof(uint32_t);
    desc.SkinnedGeomRowsBuffer = m_DummySkinnedRows;
    desc.SkinnedGeomRowsBytes = sizeof(SceneAccelerationStructureService::MeshGeometryDescGPU);
    desc.AccumTarget = accumTex;
    desc.AirPointInputBuffer = airInBuf;
    desc.AirPointInputBytes = airInBytes.size();
    desc.AirPointAccumBuffer = airAccumBuf;
    desc.AirPointAccumBytes = 16u;
    desc.Mode = GIReferenceMode::Full;
    desc.Width = kWidth;
    desc.Height = kHeight;
    desc.AirPointCount = 1u;
    desc.SampleBase = 0u;
    desc.SamplesPerDispatch = 4u;
    desc.MaxBounces = 2u;
    desc.RussianRouletteStartBounce = 2u;
    desc.SeedSalt = 123u;
    desc.SkyIntensityScale = 2.0f;

    // Looking along +Z hits the bright +Z face: exact radiance * skyScale = (6.0, 1.0, 0.5).
    desc.Camera = MakePerspectiveCamera(
        Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f), Vector3(0.0f, 1.0f, 0.0f),
        0.2f, 1.0f);
    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const ColorLinear plusZCenter =
        ReadbackTextureRGBA32F(accumTex, kWidth, kHeight)[(kHeight / 2u) * kWidth + (kWidth / 2u)];
    EXPECT_NEAR(plusZCenter.r, 6.0f, 0.05f);
    EXPECT_NEAR(plusZCenter.g, 1.0f, 0.05f);
    EXPECT_NEAR(plusZCenter.b, 0.5f, 0.05f);

    // Looking along +X hits the black +X face: exact zero.
    desc.Camera = MakePerspectiveCamera(
        Vector3(0.0f, 0.0f, 0.0f), Vector3(1.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f),
        0.2f, 1.0f);
    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const ColorLinear plusXCenter =
        ReadbackTextureRGBA32F(accumTex, kWidth, kHeight)[(kHeight / 2u) * kWidth + (kWidth / 2u)];
    EXPECT_FLOAT_EQ(plusXCenter.r, 0.0f);
    EXPECT_FLOAT_EQ(plusXCenter.g, 0.0f);
    EXPECT_FLOAT_EQ(plusXCenter.b, 0.0f);
}

// Alpha-tested cutout traversal: left half (u < 0.5) is opaque red, right half (u >= 0.5) is transparent.
// Verifies BOTH primary rays (red on opaque left, green back wall through transparent right) AND
// NEE shadow rays (opaque left casts shadow on green back wall, transparent right passes sunlight).
TEST_F(GIReferencePathTracerGpuTest, AlphaCutoutPrimaryAndShadowRaysRespectCutoff)
{
    // Place the cutout quad at z = 0 spanning [-2, +2]^2 facing -Z toward the camera at z < 0.
    // Axis U runs along +X so x < 0 maps to u < 0.5 and x > 0 maps to u > 0.5.
    std::vector<PosUvVertexGpu> cutoutVerts;
    std::vector<uint16_t> cutoutIndices;
    AppendQuad(cutoutVerts, cutoutIndices, Vector3(0.0f, 0.0f, 0.0f),
               Vector3(1.0f, 0.0f, 0.0f), 2.0f, Vector3(0.0f, -1.0f, 0.0f), 2.0f);
    const BuiltMesh cutoutMesh = BuildMeshBlas(cutoutVerts, cutoutIndices, "CutoutQuad");
    ASSERT_NE(cutoutMesh.BlasAddress, 0u);

    // Back green opaque wall at z = +2 facing -Z.
    std::vector<PosUvVertexGpu> backVerts;
    std::vector<uint16_t> backIndices;
    AppendQuad(backVerts, backIndices, Vector3(0.0f, 0.0f, 2.0f),
               Vector3(1.0f, 0.0f, 0.0f), 6.0f, Vector3(0.0f, -1.0f, 0.0f), 6.0f);
    const BuiltMesh backMesh = BuildMeshBlas(backVerts, backIndices, "BackWall");
    ASSERT_NE(backMesh.BlasAddress, 0u);

    const std::array<SceneAccelerationStructureService::MeshGeometryDescGPU, 2> geomRows{
        cutoutMesh.GeomDesc,
        backMesh.GeomDesc,
    };
    const BufferHandle meshGeomBuf = CreateUploadBuffer(
        geomRows.data(), sizeof(geomRows), static_cast<uint32_t>(BufferUsage::Storage), "Cutout.MeshGeom");

    const std::array<GPUInstance, 2> instances{
        MakeIdentityInstance(/*meshIndex=*/0u, /*materialIndex=*/0u, /*flags=*/0u),
        MakeIdentityInstance(/*meshIndex=*/1u, /*materialIndex=*/1u, /*flags=*/0u),
    };
    const BufferHandle instBuf = CreateUploadBuffer(
        instances.data(), sizeof(instances), static_cast<uint32_t>(BufferUsage::Storage), "Cutout.Inst");

    const TlasSlotHandle tlasSlot = BuildTlas(
        {MakeIdentityTlasRow(0u, cutoutMesh.BlasAddress), MakeIdentityTlasRow(1u, backMesh.BlasAddress)},
        "Cutout.TLAS");
    ASSERT_TRUE(tlasSlot.IsValid());

    const std::array<MaterialDataRowGpu, 2> materials{
        MakeMaterialRow(ColorLinear(1.0f, 0.0f, 0.0f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), 0.0f),
        MakeMaterialRow(ColorLinear(0.0f, 1.0f, 0.0f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), 0.0f),
    };
    const BufferHandle matBuf = CreateUploadBuffer(
        materials.data(), sizeof(materials), static_cast<uint32_t>(BufferUsage::Storage), "Cutout.Mat");

    // 16x16 baked diffuse cutout map: left half opaque red (255, 0, 0, 255), right half transparent (255, 0, 0, 0).
    constexpr uint32_t kAtlasSide = 16u;
    std::vector<uint8_t> cutoutAtlasPixels(kAtlasSide * kAtlasSide * 4u, 0u);
    for (uint32_t y = 0u; y < kAtlasSide; ++y)
    {
        for (uint32_t x = 0u; x < kAtlasSide; ++x)
        {
            const size_t base = (y * kAtlasSide + x) * 4u;
            cutoutAtlasPixels[base + 0u] = 255u;
            cutoutAtlasPixels[base + 3u] = (x < kAtlasSide / 2u) ? 255u : 0u;
        }
    }
    const TextureHandle mapAtlas =
        CreateMapAtlasArray(kAtlasSide, kAtlasSide, cutoutAtlasPixels, "Cutout.MapAtlas");

    MaterialMapRowGpu cutoutMapRow{};
    cutoutMapRow.Layers[0] = 0.0f;  // albedo atlas layer 0
    cutoutMapRow.Layers[3] = 0.5f;  // alphaCutoff = 0.5
    const MaterialMapRowGpu opaqueMapRow{};
    const std::array<MaterialMapRowGpu, 2> mapRows{cutoutMapRow, opaqueMapRow};
    const BufferHandle mapTableBuf = CreateUploadBuffer(
        mapRows.data(), sizeof(mapRows), static_cast<uint32_t>(BufferUsage::Storage), "Cutout.MapTable");

    // Directional light shining along +Z (toLight = (0, 0, -1), aligned with both surface normals).
    ExtractedLight sun{};
    sun.type = GameEngine::Components::LightType::Directional;
    sun.directionWS[0] = 0.0f;
    sun.directionWS[1] = 0.0f;
    sun.directionWS[2] = 1.0f;
    sun.intensity = GameEngine::Mathematics::Pi;
    sun.color[0] = 1.0f;
    sun.color[1] = 1.0f;
    sun.color[2] = 1.0f;
    sun.castsLight = 1u;
    std::vector<uint8_t> lightBytes;
    uint32_t lightCount = 0u;
    PackDDGIAnalyticLights({&sun, 1u}, lightBytes, lightCount);
    const BufferHandle lightBuf = CreateUploadBuffer(
        lightBytes.data(), lightBytes.size(), static_cast<uint32_t>(BufferUsage::Storage), "Cutout.Lights");

    const std::vector<GIReferenceAirPoint> dummyAir{{Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), false}};
    std::vector<uint8_t> airInBytes;
    PackGIReferenceAirPoints(dummyAir, airInBytes);
    const BufferHandle airInBuf = CreateUploadBuffer(
        airInBytes.data(), airInBytes.size(), static_cast<uint32_t>(BufferUsage::Storage), "Cutout.AirIn");
    const BufferHandle airAccumBuf = CreateReadbackBuffer(
        16u, static_cast<uint32_t>(BufferUsage::Storage), "Cutout.AirAccum");

    constexpr uint32_t kWidth = 32u;
    constexpr uint32_t kHeight = 32u;
    const TextureHandle accumTex = CreateAccumTarget(kWidth, kHeight, "Cutout.Accum");

    GIReferenceDirectDispatchDesc desc{};
    desc.TlasSlot = tlasSlot;
    desc.InstanceBuffer = instBuf;
    desc.InstanceBufferBytes = sizeof(instances);
    desc.MaterialBuffer = matBuf;
    desc.MaterialBufferBytes = sizeof(materials);
    desc.LightBuffer = lightBuf;
    desc.LightBufferBytes = lightBytes.size();
    desc.LightCount = lightCount;
    desc.MeshGeometryBuffer = meshGeomBuf;
    desc.MeshGeometryBufferBytes = sizeof(geomRows);
    desc.SkyCubeView = m_SkyCubeView;
    desc.SkySampler = m_Sampler;
    desc.MapAtlas = mapAtlas;
    desc.MapSampler = m_Sampler;
    desc.MapTableBuffer = mapTableBuf;
    desc.MapTableBytes = sizeof(mapRows);
    desc.SkinnedRowMapBuffer = m_DummySkinnedRowMap;
    desc.SkinnedRowMapBytes = sizeof(uint32_t);
    desc.SkinnedGeomRowsBuffer = m_DummySkinnedRows;
    desc.SkinnedGeomRowsBytes = sizeof(SceneAccelerationStructureService::MeshGeometryDescGPU);
    desc.AccumTarget = accumTex;
    desc.AirPointInputBuffer = airInBuf;
    desc.AirPointInputBytes = airInBytes.size();
    desc.AirPointAccumBuffer = airAccumBuf;
    desc.AirPointAccumBytes = 16u;
    desc.Mode = GIReferenceMode::Full;
    desc.Width = kWidth;
    desc.Height = kHeight;
    desc.AirPointCount = 1u;
    desc.SampleBase = 0u;
    desc.SamplesPerDispatch = 16u;
    desc.MaxBounces = 2u;
    desc.RussianRouletteStartBounce = 2u;
    desc.SeedSalt = 42u;
    desc.SkyIntensityScale = 0.0f;

    // Pass A: Camera in front of cutout quad (z = -3 -> +Z).
    // Left half hits opaque red cutout; right half passes through cutout to lit green back wall.
    desc.Camera = MakePerspectiveCamera(
        Vector3(0.0f, 0.0f, -3.0f), Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f),
        0.8f, 1.0f);
    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const std::vector<ColorLinear> primaryPixels = ReadbackTextureRGBA32F(accumTex, kWidth, kHeight);

    const ColorLinear leftPrimary = primaryPixels[(kHeight / 2u) * kWidth + (kWidth / 4u)];
    const ColorLinear rightPrimary = primaryPixels[(kHeight / 2u) * kWidth + (3u * kWidth / 4u)];
    EXPECT_GT(leftPrimary.r, 0.85f) << "opaque cutout half should hit red quad";
    EXPECT_LT(leftPrimary.g, 0.1f) << "opaque cutout half must not leak green wall behind it";
    EXPECT_GT(rightPrimary.g, 0.85f) << "transparent cutout half must let primary & shadow rays reach green wall";
    EXPECT_LT(rightPrimary.r, 0.1f) << "transparent cutout half must not shade red cutout";

    // Pass B: Camera between cutout quad (z = 0) and green back wall (z = +2), looking at green back wall.
    // Shadow rays travel along -Z through the cutout quad: left half is shadowed, right half is lit.
    desc.Camera = MakePerspectiveCamera(
        Vector3(0.0f, 0.0f, 0.8f), Vector3(0.0f, 0.0f, 2.0f), Vector3(0.0f, 1.0f, 0.0f),
        1.2f, 1.0f);
    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const std::vector<ColorLinear> shadowPixels = ReadbackTextureRGBA32F(accumTex, kWidth, kHeight);

    const ColorLinear shadowedHalf = shadowPixels[(kHeight / 2u) * kWidth + (kWidth / 4u)];
    const ColorLinear litHalf = shadowPixels[(kHeight / 2u) * kWidth + (3u * kWidth / 4u)];
    EXPECT_LT(shadowedHalf.g, 0.05f) << "opaque left half of cutout quad must cast shadow on back wall";
    EXPECT_GT(litHalf.g, 0.85f) << "transparent right half of cutout quad must transmit shadow rays";

    // Pass C: the cutout map turned 90 degrees in the material row moves the split from the columns to the rows.
    std::array<MaterialDataRowGpu, 2> turnedMaterials = materials;
    SetAlbedoUvRows(turnedMaterials[0], kQuarterTurnUvRows);
    desc.MaterialBuffer = CreateUploadBuffer(turnedMaterials.data(), sizeof(turnedMaterials),
                                             static_cast<uint32_t>(BufferUsage::Storage), "Cutout.TurnedMat");
    desc.Camera = MakePerspectiveCamera(
        Vector3(0.0f, 0.0f, -3.0f), Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f),
        0.8f, 1.0f);
    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const std::vector<ColorLinear> turnedPixels = ReadbackTextureRGBA32F(accumTex, kWidth, kHeight);
    const auto isRed = [](const ColorLinear& c) { return c.r > 0.85f && c.g < 0.1f; };
    const auto isGreen = [](const ColorLinear& c) { return c.g > 0.85f && c.r < 0.1f; };
    const ColorLinear upperLeft = turnedPixels[(kHeight / 4u) * kWidth + (kWidth / 4u)];
    const ColorLinear upperRight = turnedPixels[(kHeight / 4u) * kWidth + (3u * kWidth / 4u)];
    const ColorLinear lowerLeft = turnedPixels[(3u * kHeight / 4u) * kWidth + (kWidth / 4u)];
    const ColorLinear lowerRight = turnedPixels[(3u * kHeight / 4u) * kWidth + (3u * kWidth / 4u)];
    for (const ColorLinear& c : {upperLeft, upperRight, lowerLeft, lowerRight})
        EXPECT_TRUE(isRed(c) || isGreen(c)) << "each quarter shows the red cutout or the green wall";
    EXPECT_EQ(isRed(upperLeft), isRed(upperRight)) << "a turned cutout splits the rows, not the columns";
    EXPECT_EQ(isRed(lowerLeft), isRed(lowerRight)) << "a turned cutout splits the rows, not the columns";
    EXPECT_NE(isRed(upperLeft), isRed(lowerLeft)) << "one row is the opaque half and the other the transparent half";

    // Pass D: an opaque two-color albedo map (left red, right blue) under the same turn. The hit's albedo
    // read must split the rows too; rows without the off-diagonal terms give one color everywhere.
    std::vector<uint8_t> twoColorPixels(kAtlasSide * kAtlasSide * 4u, 0u);
    for (uint32_t y = 0u; y < kAtlasSide; ++y)
    {
        for (uint32_t x = 0u; x < kAtlasSide; ++x)
        {
            const size_t base = (y * kAtlasSide + x) * 4u;
            twoColorPixels[base + 0u] = (x < kAtlasSide / 2u) ? 255u : 0u;
            twoColorPixels[base + 2u] = (x < kAtlasSide / 2u) ? 0u : 255u;
            twoColorPixels[base + 3u] = 255u;
        }
    }
    desc.MapAtlas = CreateMapAtlasArray(kAtlasSide, kAtlasSide, twoColorPixels, "Cutout.TwoColorAtlas");
    MaterialMapRowGpu twoColorMapRow{};
    twoColorMapRow.Layers[0] = 0.0f;  // albedo atlas layer 0, no alpha cutoff
    const std::array<MaterialMapRowGpu, 2> twoColorMapRows{twoColorMapRow, opaqueMapRow};
    desc.MapTableBuffer = CreateUploadBuffer(twoColorMapRows.data(), sizeof(twoColorMapRows),
                                             static_cast<uint32_t>(BufferUsage::Storage), "Cutout.TwoColorMapTable");
    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const std::vector<ColorLinear> albedoPixels = ReadbackTextureRGBA32F(accumTex, kWidth, kHeight);
    const auto isBlue = [](const ColorLinear& c) { return c.b > 0.85f && c.r < 0.1f; };
    const ColorLinear albedoUpperLeft = albedoPixels[(kHeight / 4u) * kWidth + (kWidth / 4u)];
    const ColorLinear albedoUpperRight = albedoPixels[(kHeight / 4u) * kWidth + (3u * kWidth / 4u)];
    const ColorLinear albedoLowerLeft = albedoPixels[(3u * kHeight / 4u) * kWidth + (kWidth / 4u)];
    const ColorLinear albedoLowerRight = albedoPixels[(3u * kHeight / 4u) * kWidth + (3u * kWidth / 4u)];
    for (const ColorLinear& c : {albedoUpperLeft, albedoUpperRight, albedoLowerLeft, albedoLowerRight})
        EXPECT_TRUE(isRed(c) || isBlue(c)) << "each quarter shows the red or the blue half of the map";
    EXPECT_EQ(isRed(albedoUpperLeft), isRed(albedoUpperRight)) << "a turned albedo map splits the rows";
    EXPECT_EQ(isRed(albedoLowerLeft), isRed(albedoLowerRight)) << "a turned albedo map splits the rows";
    EXPECT_NE(isRed(albedoUpperLeft), isRed(albedoLowerLeft)) << "one row is red and the other blue";
}

// Indirect-only vs Full separation and clean sampleIndex = 0 accumulation reset:
// Non-emissive white floor + sun-lit bright red wall. Full includes direct white sun on the floor;
// IndirectDiffuse excludes direct sun on the primary hit while capturing real red 1st-bounce light.
TEST_F(GIReferencePathTracerGpuTest, IndirectDiffuseExcludesDirectSunAndResetsCleanly)
{
    // White floor at y = 0 facing +Y: cross((0,0,1), (1,0,0)) = (0,+1,0).
    std::vector<PosUvVertexGpu> floorVerts;
    std::vector<uint16_t> floorIndices;
    AppendQuad(floorVerts, floorIndices, Vector3(0.0f, 0.0f, 0.0f),
               Vector3(0.0f, 0.0f, 1.0f), 4.0f, Vector3(1.0f, 0.0f, 0.0f), 4.0f);
    const BuiltMesh floorMesh = BuildMeshBlas(floorVerts, floorIndices, "FloorQuad");
    ASSERT_NE(floorMesh.BlasAddress, 0u);

    // Tall red wall at x = +1.5 facing -X: cross((0,0,1), (0,1,0)) = (-1,0,0).
    std::vector<PosUvVertexGpu> wallVerts;
    std::vector<uint16_t> wallIndices;
    AppendQuad(wallVerts, wallIndices, Vector3(1.5f, 2.0f, 0.0f),
               Vector3(0.0f, 0.0f, 1.0f), 4.0f, Vector3(0.0f, 1.0f, 0.0f), 2.0f);
    const BuiltMesh wallMesh = BuildMeshBlas(wallVerts, wallIndices, "RedWall");
    ASSERT_NE(wallMesh.BlasAddress, 0u);

    const std::array<SceneAccelerationStructureService::MeshGeometryDescGPU, 2> geomRows{
        floorMesh.GeomDesc,
        wallMesh.GeomDesc,
    };
    const BufferHandle meshGeomBuf = CreateUploadBuffer(
        geomRows.data(), sizeof(geomRows), static_cast<uint32_t>(BufferUsage::Storage), "Sep.MeshGeom");

    const std::array<GPUInstance, 2> instances{
        MakeIdentityInstance(/*meshIndex=*/0u, /*materialIndex=*/0u, /*flags=*/0u),
        MakeIdentityInstance(/*meshIndex=*/1u, /*materialIndex=*/1u, /*flags=*/0u),
    };
    const BufferHandle instBuf = CreateUploadBuffer(
        instances.data(), sizeof(instances), static_cast<uint32_t>(BufferUsage::Storage), "Sep.Inst");

    const TlasSlotHandle tlasSlot = BuildTlas(
        {MakeIdentityTlasRow(0u, floorMesh.BlasAddress), MakeIdentityTlasRow(1u, wallMesh.BlasAddress)},
        "Sep.TLAS");
    ASSERT_TRUE(tlasSlot.IsValid());

    const std::array<MaterialDataRowGpu, 2> materials{
        MakeMaterialRow(ColorLinear(0.8f, 0.8f, 0.8f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), 0.0f),
        MakeMaterialRow(ColorLinear(0.95f, 0.02f, 0.02f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), 0.0f),
    };
    const BufferHandle matBuf = CreateUploadBuffer(
        materials.data(), sizeof(materials), static_cast<uint32_t>(BufferUsage::Storage), "Sep.Mat");

    const std::vector<uint8_t> white1x1{255u, 255u, 255u, 255u};
    const TextureHandle dummyAtlas = CreateMapAtlasArray(1u, 1u, white1x1, "Sep.MapAtlas");
    const std::array<MaterialMapRowGpu, 2> mapRows{MaterialMapRowGpu{}, MaterialMapRowGpu{}};
    const BufferHandle mapTableBuf = CreateUploadBuffer(
        mapRows.data(), sizeof(mapRows), static_cast<uint32_t>(BufferUsage::Storage), "Sep.MapTable");

    // White directional sun shining toward (+0.8, -0.6, 0) so toLight = (-0.8, +0.6, 0) lights both floor and red wall.
    ExtractedLight sun{};
    sun.type = GameEngine::Components::LightType::Directional;
    sun.directionWS[0] = 0.8f;
    sun.directionWS[1] = -0.6f;
    sun.directionWS[2] = 0.0f;
    sun.intensity = 4.0f;
    sun.color[0] = 1.0f;
    sun.color[1] = 1.0f;
    sun.color[2] = 1.0f;
    sun.castsLight = 1u;
    std::vector<uint8_t> lightBytes;
    uint32_t lightCount = 0u;
    PackDDGIAnalyticLights({&sun, 1u}, lightBytes, lightCount);
    const BufferHandle lightBuf = CreateUploadBuffer(
        lightBytes.data(), lightBytes.size(), static_cast<uint32_t>(BufferUsage::Storage), "Sep.Lights");

    const std::vector<GIReferenceAirPoint> dummyAir{{Vector3(0.0f, 0.5f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), false}};
    std::vector<uint8_t> airInBytes;
    PackGIReferenceAirPoints(dummyAir, airInBytes);
    const BufferHandle airInBuf = CreateUploadBuffer(
        airInBytes.data(), airInBytes.size(), static_cast<uint32_t>(BufferUsage::Storage), "Sep.AirIn");
    const BufferHandle airAccumBuf = CreateReadbackBuffer(
        16u, static_cast<uint32_t>(BufferUsage::Storage), "Sep.AirAccum");

    constexpr uint32_t kWidth = 16u;
    constexpr uint32_t kHeight = 16u;
    const TextureHandle accumTex = CreateAccumTarget(kWidth, kHeight, "Sep.Accum");

    // Camera looks steeply down onto the floor patch near (0.7, 0, 0) right beside the lit red wall.
    const CameraData camera = MakePerspectiveCamera(
        Vector3(0.7f, 1.5f, -0.3f), Vector3(0.7f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f),
        0.5f, 1.0f);

    GIReferenceDirectDispatchDesc desc{};
    desc.TlasSlot = tlasSlot;
    desc.InstanceBuffer = instBuf;
    desc.InstanceBufferBytes = sizeof(instances);
    desc.MaterialBuffer = matBuf;
    desc.MaterialBufferBytes = sizeof(materials);
    desc.LightBuffer = lightBuf;
    desc.LightBufferBytes = lightBytes.size();
    desc.LightCount = lightCount;
    desc.MeshGeometryBuffer = meshGeomBuf;
    desc.MeshGeometryBufferBytes = sizeof(geomRows);
    desc.SkyCubeView = m_SkyCubeView;
    desc.SkySampler = m_Sampler;
    desc.MapAtlas = dummyAtlas;
    desc.MapSampler = m_Sampler;
    desc.MapTableBuffer = mapTableBuf;
    desc.MapTableBytes = sizeof(mapRows);
    desc.SkinnedRowMapBuffer = m_DummySkinnedRowMap;
    desc.SkinnedRowMapBytes = sizeof(uint32_t);
    desc.SkinnedGeomRowsBuffer = m_DummySkinnedRows;
    desc.SkinnedGeomRowsBytes = sizeof(SceneAccelerationStructureService::MeshGeometryDescGPU);
    desc.AccumTarget = accumTex;
    desc.AirPointInputBuffer = airInBuf;
    desc.AirPointInputBytes = airInBytes.size();
    desc.AirPointAccumBuffer = airAccumBuf;
    desc.AirPointAccumBytes = 16u;
    desc.Width = kWidth;
    desc.Height = kHeight;
    desc.AirPointCount = 1u;
    desc.MaxBounces = 8u;
    desc.RussianRouletteStartBounce = 3u;
    desc.SeedSalt = 1337u;
    desc.SkyIntensityScale = 0.0f;
    desc.Camera = camera;

    // 1. Full mode includes direct white sun on the floor (strong blue channel).
    desc.Mode = GIReferenceMode::Full;
    desc.SampleBase = 0u;
    desc.SamplesPerDispatch = 64u;
    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const std::vector<ColorLinear> fullPixels = ReadbackTextureRGBA32F(accumTex, kWidth, kHeight);
    double fullRed = 0.0;
    double fullBlue = 0.0;
    for (const ColorLinear& px : fullPixels)
    {
        fullRed += px.r;
        fullBlue += px.b;
    }
    fullRed /= static_cast<double>(fullPixels.size());
    fullBlue /= static_cast<double>(fullPixels.size());
    // Direct white sun contribution on floor = (0.8 / pi) * 4.0 * 0.6 ~= 0.611 per channel.
    EXPECT_GT(fullBlue, 0.55) << "Full mode must include direct white sun on floor";
    EXPECT_GT(fullRed, fullBlue + 0.05) << "Full mode must also include red indirect bounce from wall";

    // 2. IndirectDiffuse reuses the SAME accumTex with SampleBase = 0: must cleanly reset prior Full
    //    contents, exclude direct white sun on floor, and capture red 1st-bounce irradiance from wall.
    desc.Mode = GIReferenceMode::IndirectDiffuse;
    desc.SampleBase = 0u;
    desc.SamplesPerDispatch = 128u;
    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const std::vector<ColorLinear> indirectPixels = ReadbackTextureRGBA32F(accumTex, kWidth, kHeight);
    double indirectRed = 0.0;
    double indirectBlue = 0.0;
    for (const ColorLinear& px : indirectPixels)
    {
        indirectRed += px.r;
        indirectBlue += px.b;
    }
    indirectRed /= static_cast<double>(indirectPixels.size());
    indirectBlue /= static_cast<double>(indirectPixels.size());
    EXPECT_GT(indirectRed, 0.5) << "IndirectDiffuse must capture real 1st-bounce red irradiance from lit wall";
    EXPECT_LT(indirectBlue, 0.08) << "IndirectDiffuse must exclude direct white sun and reset prior Full state";
    EXPECT_GT(indirectRed, indirectBlue * 10.0) << "IndirectDiffuse chromaticity must reflect red wall bounce";

    // 3. Zero-light reset check with SampleBase = 0 overwrites IndirectDiffuse cleanly to zero.
    std::vector<uint8_t> noLightBytes;
    uint32_t noLightCount = 0u;
    PackDDGIAnalyticLights({}, noLightBytes, noLightCount);
    const BufferHandle noLightBuf = CreateUploadBuffer(
        noLightBytes.data(), noLightBytes.size(), static_cast<uint32_t>(BufferUsage::Storage), "Sep.NoLights");
    desc.LightBuffer = noLightBuf;
    desc.LightBufferBytes = noLightBytes.size();
    desc.LightCount = noLightCount;
    desc.SampleBase = 0u;
    desc.SamplesPerDispatch = 8u;
    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const std::vector<ColorLinear> resetPixels = ReadbackTextureRGBA32F(accumTex, kWidth, kHeight);
    for (const ColorLinear& px : resetPixels)
    {
        EXPECT_FLOAT_EQ(px.r, 0.0f) << "sampleIndex=0 must cleanly clear prior accumulation";
        EXPECT_FLOAT_EQ(px.g, 0.0f);
        EXPECT_FLOAT_EQ(px.b, 0.0f);
    }
}

// Single-sided back-face rule: a back-facing single-sided quad blocks as dark (zero radiance)
// while an identical quad carrying kInstanceFlagDoubleSided shades its flipped face normally.
TEST_F(GIReferencePathTracerGpuTest, SingleSidedBackFaceBlocksWhileDoubleSidedPasses)
{
    // Quad at z = 0 facing +Z (away from camera at z = -3): cross((1,0,0), (0,1,0)) = (0,0,+1).
    std::vector<PosUvVertexGpu> backFacingVerts;
    std::vector<uint16_t> backFacingIndices;
    AppendQuad(backFacingVerts, backFacingIndices, Vector3(0.0f, 0.0f, 0.0f),
               Vector3(1.0f, 0.0f, 0.0f), 4.0f, Vector3(0.0f, 1.0f, 0.0f), 4.0f);
    const BuiltMesh quadMesh = BuildMeshBlas(backFacingVerts, backFacingIndices, "BackFaceQuad");
    ASSERT_NE(quadMesh.BlasAddress, 0u);

    // Bright green emitter behind at z = +2 facing -Z to confirm single-sided back-face blocks it.
    std::vector<PosUvVertexGpu> behindVerts;
    std::vector<uint16_t> behindIndices;
    AppendQuad(behindVerts, behindIndices, Vector3(0.0f, 0.0f, 2.0f),
               Vector3(1.0f, 0.0f, 0.0f), 6.0f, Vector3(0.0f, -1.0f, 0.0f), 6.0f);
    const BuiltMesh behindMesh = BuildMeshBlas(behindVerts, behindIndices, "BehindWall");
    ASSERT_NE(behindMesh.BlasAddress, 0u);

    const std::array<SceneAccelerationStructureService::MeshGeometryDescGPU, 2> geomRows{
        quadMesh.GeomDesc,
        behindMesh.GeomDesc,
    };
    const BufferHandle meshGeomBuf = CreateUploadBuffer(
        geomRows.data(), sizeof(geomRows), static_cast<uint32_t>(BufferUsage::Storage), "BackFace.MeshGeom");

    const std::array<MaterialDataRowGpu, 2> materials{
        MakeMaterialRow(ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), ColorLinear(1.0f, 0.0f, 0.0f, 1.0f), 2.0f),
        MakeMaterialRow(ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), ColorLinear(0.0f, 1.0f, 0.0f, 1.0f), 2.0f),
    };
    const BufferHandle matBuf = CreateUploadBuffer(
        materials.data(), sizeof(materials), static_cast<uint32_t>(BufferUsage::Storage), "BackFace.Mat");

    const TlasSlotHandle tlasSlot = BuildTlas(
        {MakeIdentityTlasRow(0u, quadMesh.BlasAddress), MakeIdentityTlasRow(1u, behindMesh.BlasAddress)},
        "BackFace.TLAS");
    ASSERT_TRUE(tlasSlot.IsValid());

    std::vector<uint8_t> noLightBytes;
    uint32_t noLightCount = 0u;
    PackDDGIAnalyticLights({}, noLightBytes, noLightCount);
    const BufferHandle lightBuf = CreateUploadBuffer(
        noLightBytes.data(), noLightBytes.size(), static_cast<uint32_t>(BufferUsage::Storage), "BackFace.Lights");

    const std::vector<uint8_t> white1x1{255u, 255u, 255u, 255u};
    const TextureHandle dummyAtlas = CreateMapAtlasArray(1u, 1u, white1x1, "BackFace.Atlas");
    const std::array<MaterialMapRowGpu, 2> mapRows{MaterialMapRowGpu{}, MaterialMapRowGpu{}};
    const BufferHandle mapTableBuf = CreateUploadBuffer(
        mapRows.data(), sizeof(mapRows), static_cast<uint32_t>(BufferUsage::Storage), "BackFace.MapTable");

    const std::vector<GIReferenceAirPoint> dummyAir{{Vector3(0.0f, 0.0f, -1.0f), Vector3(0.0f, 0.0f, 1.0f), false}};
    std::vector<uint8_t> airInBytes;
    PackGIReferenceAirPoints(dummyAir, airInBytes);
    const BufferHandle airInBuf = CreateUploadBuffer(
        airInBytes.data(), airInBytes.size(), static_cast<uint32_t>(BufferUsage::Storage), "BackFace.AirIn");
    const BufferHandle airAccumBuf = CreateReadbackBuffer(
        16u, static_cast<uint32_t>(BufferUsage::Storage), "BackFace.AirAccum");

    constexpr uint32_t kWidth = 8u;
    constexpr uint32_t kHeight = 8u;
    const TextureHandle accumTex = CreateAccumTarget(kWidth, kHeight, "BackFace.Accum");

    GIReferenceDirectDispatchDesc desc{};
    desc.TlasSlot = tlasSlot;
    desc.MaterialBuffer = matBuf;
    desc.MaterialBufferBytes = sizeof(materials);
    desc.LightBuffer = lightBuf;
    desc.LightBufferBytes = noLightBytes.size();
    desc.LightCount = noLightCount;
    desc.MeshGeometryBuffer = meshGeomBuf;
    desc.MeshGeometryBufferBytes = sizeof(geomRows);
    desc.SkyCubeView = m_SkyCubeView;
    desc.SkySampler = m_Sampler;
    desc.MapAtlas = dummyAtlas;
    desc.MapSampler = m_Sampler;
    desc.MapTableBuffer = mapTableBuf;
    desc.MapTableBytes = sizeof(mapRows);
    desc.SkinnedRowMapBuffer = m_DummySkinnedRowMap;
    desc.SkinnedRowMapBytes = sizeof(uint32_t);
    desc.SkinnedGeomRowsBuffer = m_DummySkinnedRows;
    desc.SkinnedGeomRowsBytes = sizeof(SceneAccelerationStructureService::MeshGeometryDescGPU);
    desc.AccumTarget = accumTex;
    desc.AirPointInputBuffer = airInBuf;
    desc.AirPointInputBytes = airInBytes.size();
    desc.AirPointAccumBuffer = airAccumBuf;
    desc.AirPointAccumBytes = 16u;
    desc.Mode = GIReferenceMode::Full;
    desc.Width = kWidth;
    desc.Height = kHeight;
    desc.AirPointCount = 1u;
    desc.SampleBase = 0u;
    desc.SamplesPerDispatch = 8u;
    desc.MaxBounces = 4u;
    desc.RussianRouletteStartBounce = 2u;
    desc.SeedSalt = 77u;
    desc.SkyIntensityScale = 0.0f;
    desc.Camera = MakePerspectiveCamera(
        Vector3(0.0f, 0.0f, -3.0f), Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f),
        0.8f, 1.0f);

    // Case A: Single-sided back-face (flags = 0) terminates as black blocker.
    const std::array<GPUInstance, 2> singleSidedInsts{
        MakeIdentityInstance(/*meshIndex=*/0u, /*materialIndex=*/0u, /*flags=*/0u),
        MakeIdentityInstance(/*meshIndex=*/1u, /*materialIndex=*/1u, /*flags=*/0u),
    };
    const BufferHandle singleInstBuf = CreateUploadBuffer(
        singleSidedInsts.data(), sizeof(singleSidedInsts), static_cast<uint32_t>(BufferUsage::Storage),
        "BackFace.SingleInst");
    desc.InstanceBuffer = singleInstBuf;
    desc.InstanceBufferBytes = sizeof(singleSidedInsts);
    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const ColorLinear singleCenter = ReadbackTextureRGBA32F(accumTex, kWidth, kHeight)[(kHeight / 2u) * kWidth + (kWidth / 2u)];
    EXPECT_FLOAT_EQ(singleCenter.r, 0.0f) << "single-sided back-face must not emit";
    EXPECT_FLOAT_EQ(singleCenter.g, 0.0f) << "single-sided back-face must block light behind it";

    // Case B: Double-sided quad shades its back face (red emission = 2.0).
    const std::array<GPUInstance, 2> doubleSidedInsts{
        MakeIdentityInstance(/*meshIndex=*/0u, /*materialIndex=*/0u, kInstanceFlagDoubleSided),
        MakeIdentityInstance(/*meshIndex=*/1u, /*materialIndex=*/1u, /*flags=*/0u),
    };
    const BufferHandle doubleInstBuf = CreateUploadBuffer(
        doubleSidedInsts.data(), sizeof(doubleSidedInsts), static_cast<uint32_t>(BufferUsage::Storage),
        "BackFace.DoubleInst");
    desc.InstanceBuffer = doubleInstBuf;
    desc.InstanceBufferBytes = sizeof(doubleSidedInsts);
    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const ColorLinear doubleCenter = ReadbackTextureRGBA32F(accumTex, kWidth, kHeight)[(kHeight / 2u) * kWidth + (kWidth / 2u)];
    EXPECT_NEAR(doubleCenter.r, 2.0f, 0.05f) << "double-sided back-face must emit normally";
    EXPECT_FLOAT_EQ(doubleCenter.g, 0.0f);
}

// Analytic-only light filter: both PackAnalyticLights and gi_reference_pathtrace.comp
// must ignore DDGI sphere-proxy lights (type 3) and volumetric lights (LightType::Volume = 5).
TEST_F(GIReferencePathTracerGpuTest, ExcludesDDGISphereProxiesAndVolumeLights)
{
    ExtractedLight ddgiProxy{};
    ddgiProxy.type = static_cast<GameEngine::Components::LightType>(3u);
    ddgiProxy.positionWS = GameEngine::Mathematics::WorldPosition{0.0, 0.0, -1.0};
    ddgiProxy.range = 20.0f;
    ddgiProxy.intensity = 100.0f;
    ddgiProxy.color[0] = 1.0f;
    ddgiProxy.color[1] = 1.0f;
    ddgiProxy.color[2] = 1.0f;
    ddgiProxy.castsLight = 1u;

    ExtractedLight volumeLight{};
    volumeLight.type = GameEngine::Components::LightType::Volume;
    volumeLight.positionWS = GameEngine::Mathematics::WorldPosition{0.0, 0.0, -1.0};
    volumeLight.range = 20.0f;
    volumeLight.intensity = 100.0f;
    volumeLight.color[0] = 1.0f;
    volumeLight.color[1] = 1.0f;
    volumeLight.color[2] = 1.0f;
    volumeLight.castsLight = 1u;

    const std::array<ExtractedLight, 2> filteredInputs{ddgiProxy, volumeLight};
    std::vector<uint8_t> packedBytes;
    uint32_t packedCount = 99u;
    PackDDGIAnalyticLights(filteredInputs, packedBytes, packedCount);
    EXPECT_EQ(packedCount, 0u) << "PackAnalyticLights must drop DDGI sphere proxies and Volume lights";

    // Also verify shader-side guard directly by forging raw type-3 and type-5 entries in DDGILightBuffer.
    std::vector<PosUvVertexGpu> wallVerts;
    std::vector<uint16_t> wallIndices;
    AppendQuad(wallVerts, wallIndices, Vector3(0.0f, 0.0f, 0.0f),
               Vector3(1.0f, 0.0f, 0.0f), 4.0f, Vector3(0.0f, -1.0f, 0.0f), 4.0f);
    const BuiltMesh wallMesh = BuildMeshBlas(wallVerts, wallIndices, "FilterWall");
    ASSERT_NE(wallMesh.BlasAddress, 0u);

    const BufferHandle meshGeomBuf = CreateUploadBuffer(
        &wallMesh.GeomDesc, sizeof(wallMesh.GeomDesc), static_cast<uint32_t>(BufferUsage::Storage), "Filter.MeshGeom");
    const GPUInstance inst = MakeIdentityInstance(0u, 0u, 0u);
    const BufferHandle instBuf = CreateUploadBuffer(
        &inst, sizeof(inst), static_cast<uint32_t>(BufferUsage::Storage), "Filter.Inst");
    const TlasSlotHandle tlasSlot = BuildTlas({MakeIdentityTlasRow(0u, wallMesh.BlasAddress)}, "Filter.TLAS");
    ASSERT_TRUE(tlasSlot.IsValid());

    const MaterialDataRowGpu whiteMat = MakeMaterialRow(
        ColorLinear(1.0f, 1.0f, 1.0f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), 0.0f);
    const BufferHandle matBuf = CreateUploadBuffer(
        &whiteMat, sizeof(whiteMat), static_cast<uint32_t>(BufferUsage::Storage), "Filter.Mat");

    // Start from a valid Point light buffer, then patch its type field to 3 (proxy) and 5 (volume).
    ExtractedLight pointLight{};
    pointLight.type = GameEngine::Components::LightType::Point;
    pointLight.positionWS = GameEngine::Mathematics::WorldPosition{0.0, 0.0, -1.0};
    pointLight.range = 20.0f;
    pointLight.intensity = 50.0f;
    pointLight.color[0] = 1.0f;
    pointLight.color[1] = 1.0f;
    pointLight.color[2] = 1.0f;
    pointLight.castsLight = 1u;

    const std::array<ExtractedLight, 2> rawTwo{pointLight, pointLight};
    std::vector<uint8_t> forgedBytes;
    uint32_t forgedCount = 0u;
    PackDDGIAnalyticLights(rawTwo, forgedBytes, forgedCount);
    ASSERT_EQ(forgedCount, 2u);
    constexpr size_t kLightStride = 144u;
    const uint32_t typeProxy = 3u;
    const uint32_t typeVolume = 5u;
    std::memcpy(forgedBytes.data() + 16u, &typeProxy, sizeof(uint32_t));
    std::memcpy(forgedBytes.data() + 16u + kLightStride, &typeVolume, sizeof(uint32_t));
    const BufferHandle forgedLightBuf = CreateUploadBuffer(
        forgedBytes.data(), forgedBytes.size(), static_cast<uint32_t>(BufferUsage::Storage), "Filter.ForgedLights");

    const std::vector<uint8_t> white1x1{255u, 255u, 255u, 255u};
    const TextureHandle dummyAtlas = CreateMapAtlasArray(1u, 1u, white1x1, "Filter.Atlas");
    const MaterialMapRowGpu opaqueRow{};
    const BufferHandle mapTableBuf = CreateUploadBuffer(
        &opaqueRow, sizeof(opaqueRow), static_cast<uint32_t>(BufferUsage::Storage), "Filter.MapTable");

    const std::vector<GIReferenceAirPoint> dummyAir{{Vector3(0.0f, 0.0f, -1.0f), Vector3(0.0f, 0.0f, 1.0f), false}};
    std::vector<uint8_t> airInBytes;
    PackGIReferenceAirPoints(dummyAir, airInBytes);
    const BufferHandle airInBuf = CreateUploadBuffer(
        airInBytes.data(), airInBytes.size(), static_cast<uint32_t>(BufferUsage::Storage), "Filter.AirIn");
    const BufferHandle airAccumBuf = CreateReadbackBuffer(
        16u, static_cast<uint32_t>(BufferUsage::Storage), "Filter.AirAccum");

    constexpr uint32_t kWidth = 8u;
    constexpr uint32_t kHeight = 8u;
    const TextureHandle accumTex = CreateAccumTarget(kWidth, kHeight, "Filter.Accum");

    GIReferenceDirectDispatchDesc desc{};
    desc.TlasSlot = tlasSlot;
    desc.InstanceBuffer = instBuf;
    desc.InstanceBufferBytes = sizeof(inst);
    desc.MaterialBuffer = matBuf;
    desc.MaterialBufferBytes = sizeof(whiteMat);
    desc.LightBuffer = forgedLightBuf;
    desc.LightBufferBytes = forgedBytes.size();
    desc.LightCount = forgedCount;
    desc.MeshGeometryBuffer = meshGeomBuf;
    desc.MeshGeometryBufferBytes = sizeof(wallMesh.GeomDesc);
    desc.SkyCubeView = m_SkyCubeView;
    desc.SkySampler = m_Sampler;
    desc.MapAtlas = dummyAtlas;
    desc.MapSampler = m_Sampler;
    desc.MapTableBuffer = mapTableBuf;
    desc.MapTableBytes = sizeof(opaqueRow);
    desc.SkinnedRowMapBuffer = m_DummySkinnedRowMap;
    desc.SkinnedRowMapBytes = sizeof(uint32_t);
    desc.SkinnedGeomRowsBuffer = m_DummySkinnedRows;
    desc.SkinnedGeomRowsBytes = sizeof(SceneAccelerationStructureService::MeshGeometryDescGPU);
    desc.AccumTarget = accumTex;
    desc.AirPointInputBuffer = airInBuf;
    desc.AirPointInputBytes = airInBytes.size();
    desc.AirPointAccumBuffer = airAccumBuf;
    desc.AirPointAccumBytes = 16u;
    desc.Mode = GIReferenceMode::Full;
    desc.Width = kWidth;
    desc.Height = kHeight;
    desc.AirPointCount = 1u;
    desc.SampleBase = 0u;
    desc.SamplesPerDispatch = 8u;
    desc.MaxBounces = 2u;
    desc.RussianRouletteStartBounce = 2u;
    desc.SeedSalt = 99u;
    desc.SkyIntensityScale = 0.0f;
    desc.Camera = MakePerspectiveCamera(
        Vector3(0.0f, 0.0f, -3.0f), Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f),
        0.8f, 1.0f);

    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const std::vector<ColorLinear> pixels = ReadbackTextureRGBA32F(accumTex, kWidth, kHeight);
    for (const ColorLinear& px : pixels)
    {
        EXPECT_FLOAT_EQ(px.r, 0.0f) << "shader must ignore forged type-3 proxy and type-5 volume lights";
        EXPECT_FLOAT_EQ(px.g, 0.0f);
        EXPECT_FLOAT_EQ(px.b, 0.0f);
    }
}

// Verifies DDGIMaterialMapAtlas records AlphaCutoff = 0 for Opaque and exact Clamp01(alphaCutoff) for Mask.
TEST(GIReferenceMaterialAtlasTests, PopulatesAlphaCutoffForMaskMaterials)
{
    std::string skipReason;
    auto device = CreateValidatedRayQueryDevice(skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    const auto shutdownDevice = MakeScopeExit(
        [&device]()
        {
            AssertVulkanValidationClean(*device);
            device->Shutdown();
        });

    RenderServices services;
    ASSERT_TRUE(services.Initialize(device.get()));
    const auto shutdownServices = MakeScopeExit([&services]() { services.Shutdown(); });

    GameEngine::MaterialDocument opaqueDoc = GameEngine::MaterialDocument::CreateDefaultPBR("RefOpaqueMat");
    opaqueDoc.alphaMode = GameEngine::MaterialAlphaMode::Opaque;
    Material* opaqueMat = services.Materials().RegisterMaterialFromDocument(GameEngine::GUID::Generate(), opaqueDoc);
    ASSERT_NE(opaqueMat, nullptr);

    GameEngine::MaterialDocument maskDoc = GameEngine::MaterialDocument::CreateDefaultPBR("RefMaskMat");
    maskDoc.alphaMode = GameEngine::MaterialAlphaMode::Mask;
    maskDoc.properties["alphaCutoff"] = 0.37f;
    Material* maskMat = services.Materials().RegisterMaterialFromDocument(GameEngine::GUID::Generate(), maskDoc);
    ASSERT_NE(maskMat, nullptr);

    GameEngine::MaterialDocument zeroMaskDoc = GameEngine::MaterialDocument::CreateDefaultPBR("RefZeroMaskMat");
    zeroMaskDoc.alphaMode = GameEngine::MaterialAlphaMode::Mask;
    zeroMaskDoc.properties["alphaCutoff"] = 0.0f;
    Material* zeroMaskMat =
        services.Materials().RegisterMaterialFromDocument(GameEngine::GUID::Generate(), zeroMaskDoc);
    ASSERT_NE(zeroMaskMat, nullptr);

    ASSERT_NE(opaqueMat->GetGpuSceneMaterialIndex(), Material::kInvalidSSBOIndex);
    ASSERT_NE(maskMat->GetGpuSceneMaterialIndex(), Material::kInvalidSSBOIndex);
    ASSERT_NE(zeroMaskMat->GetGpuSceneMaterialIndex(), Material::kInvalidSSBOIndex);

    DDGIMaterialMapAtlas atlas(device.get(), &services.Materials());
    atlas.Refresh();

    const auto& opaqueRecord = atlas.GetRecordForMaterialSlot(opaqueMat->GetGpuSceneMaterialIndex());
    const auto& maskRecord = atlas.GetRecordForMaterialSlot(maskMat->GetGpuSceneMaterialIndex());
    const auto& zeroMaskRecord = atlas.GetRecordForMaterialSlot(zeroMaskMat->GetGpuSceneMaterialIndex());
    EXPECT_FLOAT_EQ(opaqueRecord.AlphaCutoff, 0.0f);
    EXPECT_NEAR(maskRecord.AlphaCutoff, 0.37f, 1.0e-5f);
    EXPECT_FLOAT_EQ(zeroMaskRecord.AlphaCutoff, 0.0f);
}

// Verifies TLAS channel claim/release across StartSession, invalid restart, StopSession, and OnDeviceRebuilt.
TEST(GIReferenceSessionLifecycleTests, AcquiresAndReleasesTlasChannelOnlyWhileActive)
{
    using GameEngine::Engine::Renderer::GIReferencePathTracerTestAccess;
    using GameEngine::Engine::Renderer::SceneAccelerationStructureServiceTestAccess;

    std::string skipReason;
    auto device = CreateValidatedRayQueryDevice(skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    const auto shutdownDevice = MakeScopeExit(
        [&device]()
        {
            AssertVulkanValidationClean(*device);
            device->Shutdown();
        });

    RenderServices services;
    ASSERT_TRUE(services.Initialize(device.get()));
    const auto shutdownServices = MakeScopeExit([&services]() { services.Shutdown(); });

    SceneAccelerationStructureService sceneAS(
        device.get(), &services.GetMeshGPURegistry(), services.GetGPUScene());
    GIReferencePathTracer tracer;
    ASSERT_TRUE(tracer.Initialize(device.get(), &sceneAS, services.GetGPUScene(),
                                  &services.GetMeshGPURegistry(), &services.Materials()));
    const auto stopTracer = MakeScopeExit([&tracer]() { tracer.StopSession(); });

    EXPECT_FALSE(tracer.IsActive());
    EXPECT_FALSE(tracer.GetStatus().Active);
    EXPECT_EQ(SceneAccelerationStructureServiceTestAccess::HeldChannelCount(sceneAS), 0u);
    EXPECT_FALSE(GIReferencePathTracerTestAccess::HasReadbackRing(tracer));

    GIReferenceSessionConfig config{};
    config.Mode = GIReferenceMode::Full;
    config.Width = 16u;
    config.Height = 16u;
    config.TargetSamples = 8u;
    config.SamplesPerFrame = 4u;
    config.Camera = MakePerspectiveCamera(
        Vector3(0.0f, 0.0f, -2.0f), Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f),
        1.0f, 1.0f);
    ASSERT_TRUE(tracer.StartSession(config));
    EXPECT_TRUE(tracer.IsActive());
    EXPECT_EQ(SceneAccelerationStructureServiceTestAccess::HeldChannelCount(sceneAS), 1u);
    EXPECT_FALSE(GIReferencePathTracerTestAccess::HasReadbackRing(tracer))
        << "readback ring must stay unallocated until RequestReadback is called";
    EXPECT_EQ(tracer.GetStatus().Width, 16u);
    EXPECT_EQ(tracer.GetStatus().TargetSamples, 8u);
    EXPECT_FALSE(tracer.GetStatus().Complete);

    // An invalid StartSession request must not clobber the already-active session.
    GIReferenceSessionConfig invalidConfig = config;
    invalidConfig.Mode = GIReferenceMode::AirPoints;
    invalidConfig.AirPoints.clear();
    EXPECT_FALSE(tracer.StartSession(invalidConfig));
    EXPECT_TRUE(tracer.IsActive());
    EXPECT_EQ(SceneAccelerationStructureServiceTestAccess::HeldChannelCount(sceneAS), 1u);

    tracer.StopSession();
    EXPECT_FALSE(tracer.IsActive());
    EXPECT_FALSE(tracer.GetStatus().Active);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 0u);
    EXPECT_EQ(SceneAccelerationStructureServiceTestAccess::HeldChannelCount(sceneAS), 0u);

    // OnDeviceRebuilt while active must release the held TLAS channel cleanly.
    ASSERT_TRUE(tracer.StartSession(config));
    EXPECT_EQ(SceneAccelerationStructureServiceTestAccess::HeldChannelCount(sceneAS), 1u);
    tracer.OnDeviceRebuilt(device.get());
    EXPECT_FALSE(tracer.IsActive());
    EXPECT_EQ(SceneAccelerationStructureServiceTestAccess::HeldChannelCount(sceneAS), 0u);
}

// Verifies the live RenderGraph session path (TickAccumulate + RequestReadback + TryConsumeReadback)
// builds BLAS/TLAS, allocates the single-slot readback buffer lazily and releases it after capture,
// accumulates progressive samples, and returns both image pixels and air points.
TEST(GIReferenceSessionLifecycleTests, LiveRenderGraphSessionAccumulatesAndReadsBack)
{
    using GameEngine::Engine::Renderer::GIReferencePathTracerTestAccess;

    std::string skipReason;
    auto device = CreateValidatedRayQueryDevice(skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    const auto shutdownDevice = MakeScopeExit(
        [&device]()
        {
            AssertVulkanValidationClean(*device);
            device->Shutdown();
        });

    RenderServices services;
    ASSERT_TRUE(services.Initialize(device.get()));
    const auto shutdownServices = MakeScopeExit([&services]() { services.Shutdown(); });

    std::vector<PosUvVertexGpu> boxVerts;
    std::vector<uint16_t> boxIndices;
    BuildInwardClosedBox(2.0f, boxVerts, boxIndices);
    GameEngine::Mesh mesh{};
    mesh.Name = "LiveRgClosedBox";
    mesh.Vertices.resize(boxVerts.size());
    for (size_t i = 0u; i < boxVerts.size(); ++i)
    {
        mesh.Vertices[i].Position[0] = boxVerts[i].Position[0];
        mesh.Vertices[i].Position[1] = boxVerts[i].Position[1];
        mesh.Vertices[i].Position[2] = boxVerts[i].Position[2];
        mesh.Vertices[i].TexCoords[0] = boxVerts[i].Uv0[0];
        mesh.Vertices[i].TexCoords[1] = boxVerts[i].Uv0[1];
    }
    mesh.Indices.assign(boxIndices.begin(), boxIndices.end());
    const GameEngine::Engine::Renderer::MeshGPUHandle meshHandle =
        services.GetMeshGPURegistry().RegisterSubmesh({GameEngine::GUID::Generate(), 0u}, mesh, false);
    const auto* meshEntry = services.GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(meshEntry, nullptr);

    GameEngine::MaterialDocument matDoc = GameEngine::MaterialDocument::CreateDefaultPBR("LiveRgBoxMat");
    matDoc.properties["baseColor"] = std::vector<float>{0.5f, 0.5f, 0.5f, 1.0f};
    matDoc.properties["emissive"] = std::vector<float>{1.0f, 1.0f, 1.0f};
    matDoc.properties["emissionLuminance"] = GameEngine::Components::kReferenceWhiteNits;
    Material* material =
        services.Materials().RegisterMaterialFromDocument(GameEngine::GUID::Generate(), matDoc);
    ASSERT_NE(material, nullptr);

    const GPUInstance inst =
        MakeIdentityInstance(meshEntry->gpuMeshIndex, material->GetGpuSceneMaterialIndex(), 0u);
    services.GetGPUScene()->AddInstance(inst);
    services.GetGPUScene()->FlushGPUBuffers();

    SceneAccelerationStructureService* sceneAS = services.EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    auto& tracer = services.EnsureFeature<GIReferencePathTracer>();
    ASSERT_TRUE(tracer.Initialize(device.get(), sceneAS, services.GetGPUScene(),
                                  &services.GetMeshGPURegistry(), &services.Materials()));
    const auto stopTracer = MakeScopeExit([&tracer]() { tracer.StopSession(); });

    GIReferenceSessionConfig config{};
    config.Mode = GIReferenceMode::Full;
    config.Width = 16u;
    config.Height = 16u;
    config.TargetSamples = 32u;
    config.SamplesPerFrame = 16u;
    config.MaxBounces = 32u;
    config.RussianRouletteStartBounce = 3u;
    config.SkyIntensityScale = 0.0f;
    config.Camera = MakePerspectiveCamera(
        Vector3(0.0f, 0.0f, -0.5f), Vector3(0.0f, 0.0f, 1.0f), Vector3(0.0f, 1.0f, 0.0f),
        1.0471976f, 1.0f);
    config.AirPoints = {{Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), false}};
    ASSERT_TRUE(tracer.StartSession(config));
    EXPECT_FALSE(GIReferencePathTracerTestAccess::HasReadbackRing(tracer));

    RenderGraph::RGWindowFrame rgStream = RenderGraph::MakeWindowRGFrame(*device);
    ASSERT_NE(rgStream.Frame, nullptr);
    const auto resetStream = MakeScopeExit([&rgStream]() { rgStream.Frame.reset(); });

    GameEngine::Engine::Renderer::GIReferenceReadbackResult readback{};
    bool consumed = false;
    bool observedLazyRing = false;
    for (uint64_t frameIdx = 0u; frameIdx < 8u && !consumed; ++frameIdx)
    {
        rgStream.Frame->BeginFrame(frameIdx);
        services.BeginWorldDrawFrame();
        services.Materials().FinalizeFrameBuffers();
        sceneAS->BeginFrame();
        if (tracer.GetStatus().Complete)
        {
            ASSERT_TRUE(tracer.RequestReadback());
            observedLazyRing = GIReferencePathTracerTestAccess::HasReadbackRing(tracer) &&
                               (GIReferencePathTracerTestAccess::ReadbackRingCount(tracer) == 1u);
        }
        tracer.TickAccumulate(*rgStream.Frame, services, sceneAS->BlasBecameReadyThisFrame());
        rgStream.Frame->Execute();
        tracer.OnFrameSubmittedRG(*rgStream.Frame, rgStream.Frame->SubmissionToken());
        device->WaitForIdle();
        consumed = tracer.TryConsumeReadback(readback);
    }

    EXPECT_TRUE(tracer.GetStatus().Complete);
    EXPECT_TRUE(observedLazyRing) << "RequestReadback must lazily create a 1-slot readback ring";
    ASSERT_TRUE(consumed) << "live RenderGraph session readback did not resolve";
    EXPECT_FALSE(GIReferencePathTracerTestAccess::HasReadbackRing(tracer))
        << "TryConsumeReadback must release the readback ring once the capture finishes";
    EXPECT_EQ(readback.Width, 16u);
    EXPECT_EQ(readback.Height, 16u);
    EXPECT_EQ(readback.SampleCount, 32u);
    EXPECT_EQ(readback.Pixels.size(), 16u * 16u);
    ASSERT_EQ(readback.AirPointIrradiance.size(), 1u);
    EXPECT_GT(readback.MeanLuminance, 1.5);
    EXPECT_LT(readback.MeanLuminance, 2.5);
    EXPECT_GT(readback.AirPointIrradiance[0].r, 4.5f);
    EXPECT_LT(readback.AirPointIrradiance[0].r, 8.0f);

    // Timeout/retry recovery: re-arming while already requested reuses the ring; abandoning an
    // unconsumed completed in-flight readback lets the next RequestReadback drain and re-arm.
    ASSERT_TRUE(tracer.RequestReadback());
    ASSERT_TRUE(tracer.RequestReadback()) << "re-arming an already-requested readback must succeed";
    rgStream.Frame->BeginFrame(10u);
    services.BeginWorldDrawFrame();
    services.Materials().FinalizeFrameBuffers();
    sceneAS->BeginFrame();
    tracer.TickAccumulate(*rgStream.Frame, services, sceneAS->BlasBecameReadyThisFrame());
    rgStream.Frame->Execute();
    tracer.OnFrameSubmittedRG(*rgStream.Frame, rgStream.Frame->SubmissionToken());
    device->WaitForIdle();
    ASSERT_TRUE(tracer.RequestReadback())
        << "RequestReadback must drain a completed unconsumed in-flight readback instead of wedging";
    EXPECT_TRUE(GIReferencePathTracerTestAccess::HasReadbackRing(tracer));
}

namespace
{

void TickSkinnedReferenceFrame(RenderGraph::RGWindowFrame& rgStream, RenderServices& services,
                               GameEngine::Rendering::GPUInstance& skinnedInst, uint32_t instIndex,
                               SceneAccelerationStructureService* sceneAS, GIReferencePathTracer& tracer,
                               IDevice& device, uint64_t frameIdx, float boneOffsetX)
{
    rgStream.Frame->BeginFrame(frameIdx);
    services.BeginWorldDrawFrame();
    services.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(frameIdx) + 1u);
    SkinPaletteAtlas& paletteAtlas = services.GetSkinPaletteAtlas();
    paletteAtlas.BeginFrame(services.GetPerFrameWritePool(), 2u);
    const std::array<Matrix4x4, 2> bones{
        Matrix4x4::Identity(),
        Matrix4x4::Translation(Vector3(boneOffsetX, 0.0f, 0.0f)),
    };
    SkinPalette palette;
    palette.Write().assign(bones[0].Data(), bones[0].Data() + bones.size() * 16u);
    const PaletteAllocation alloc = paletteAtlas.Upload(1u, palette, 2u);
    ASSERT_TRUE(alloc.valid);
    if (skinnedInst.skinPaletteOffset != alloc.OffsetInBones())
    {
        skinnedInst.skinPaletteOffset = alloc.OffsetInBones();
        services.GetGPUScene()->UpdateInstance(instIndex, skinnedInst);
        services.GetGPUScene()->FlushGPUBuffers();
    }
    services.Materials().FinalizeFrameBuffers();
    sceneAS->BeginFrame();
    tracer.TickAccumulate(*rgStream.Frame, services, sceneAS->BlasBecameReadyThisFrame());
    rgStream.Frame->Execute();
    tracer.OnFrameSubmittedRG(*rgStream.Frame, rgStream.Frame->SubmissionToken());
    device.WaitForIdle();
}

void TickLitReferenceFrame(RenderGraph::RGWindowFrame& rgStream, RenderServices& services, uint64_t worldId,
                           const GameEngine::Engine::Renderer::ExtractedLight& lamp,
                           SceneAccelerationStructureService* sceneAS, GIReferencePathTracer& tracer,
                           IDevice& device, uint64_t& frameIdx)
{
    rgStream.Frame->BeginFrame(frameIdx++);
    services.BeginWorldDrawFrame();
    services.ResetWorldLights(worldId);
    services.SubmitLight(worldId, lamp);
    services.FinalizeWorldLights(worldId);
    services.Materials().FinalizeFrameBuffers();
    sceneAS->BeginFrame();
    tracer.TickAccumulate(*rgStream.Frame, services, sceneAS->BlasBecameReadyThisFrame());
    rgStream.Frame->Execute();
    tracer.OnFrameSubmittedRG(*rgStream.Frame, rgStream.Frame->SubmissionToken());
    device.WaitForIdle();
}

void FillCubeMip0(IDevice& device, TextureHandle cube, uint32_t size, const ColorLinear& color)
{
    const size_t facePixels = static_cast<size_t>(size) * static_cast<size_t>(size);
    std::vector<uint16_t> halfPixels(facePixels * 4u);
    const uint16_t hr = GameEngine::Mathematics::FloatToHalf(color.r);
    const uint16_t hg = GameEngine::Mathematics::FloatToHalf(color.g);
    const uint16_t hb = GameEngine::Mathematics::FloatToHalf(color.b);
    const uint16_t ha = GameEngine::Mathematics::FloatToHalf(color.a);
    for (size_t i = 0u; i < facePixels; ++i)
    {
        halfPixels[i * 4u + 0u] = hr;
        halfPixels[i * 4u + 1u] = hg;
        halfPixels[i * 4u + 2u] = hb;
        halfPixels[i * 4u + 3u] = ha;
    }
    BufferDesc uploadDesc{};
    uploadDesc.size = halfPixels.size() * sizeof(uint16_t);
    uploadDesc.usage = static_cast<uint32_t>(BufferUsage::TransferSrc | BufferUsage::TransferDst);
    uploadDesc.memoryUsage = BufferMemoryUsage::Upload;
    uploadDesc.debugName = "GIReference.Test.CubeFillUpload";
    const BufferHandle upload = device.CreateBuffer(uploadDesc);
    ASSERT_TRUE(upload.IsValid());
    const auto destroyUpload = MakeScopeExit([&device, upload]() { device.DestroyBuffer(upload); });
    device.UpdateBuffer(upload, 0u, uploadDesc.size, halfPixels.data());

    auto cmd = device.CreateCommandList(IDevice::QueueType::Graphics);
    cmd->Begin();
    cmd->Barrier(ResourceBarrier::CreateTextureBarrier(
        cube, ResourceState::ShaderResource, ResourceState::CopyDest, 0u, 1u, 0u, 6u));
    for (uint32_t face = 0u; face < 6u; ++face)
        cmd->CopyBufferToTextureSubresource(upload, cube, 0u, face, size, size, 0u);
    cmd->Barrier(ResourceBarrier::CreateTextureBarrier(
        cube, ResourceState::CopyDest, ResourceState::ShaderResource, 0u, 1u, 0u, 6u));
    cmd->End();
    device.ExecuteCommandLists({cmd.get()});
    device.WaitForIdle();
}

}  // namespace

// Verifies a stationary skinned mesh does not reset progressive accumulation each frame,
// while an actual bone-palette pose change resets m_SampleCount cleanly.
TEST(GIReferenceSessionLifecycleTests, StationarySkinnedMeshAccumulatesAndPoseChangeResets)
{
    std::string skipReason;
    auto device = CreateValidatedRayQueryDevice(skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    const auto shutdownDevice = MakeScopeExit(
        [&device]()
        {
            AssertVulkanValidationClean(*device);
            device->Shutdown();
        });

    RenderServices services;
    ASSERT_TRUE(services.Initialize(device.get()));
    const auto shutdownServices = MakeScopeExit([&services]() { services.Shutdown(); });

    GameEngine::Mesh skinnedMesh{};
    skinnedMesh.Name = "SkinnedAccumQuad";
    skinnedMesh.Skinned = true;
    const std::array<Vector2, 4> corners{
        Vector2(-1.0f, -1.0f), Vector2(1.0f, -1.0f), Vector2(1.0f, 1.0f), Vector2(-1.0f, 1.0f)};
    for (const Vector2& c : corners)
    {
        GameEngine::Vertex v{};
        v.Position[0] = c.x;
        v.Position[1] = c.y;
        v.Position[2] = 0.0f;
        v.Normal[2] = -1.0f;
        skinnedMesh.Vertices.push_back(v);
        skinnedMesh.Joints0.insert(skinnedMesh.Joints0.end(), {0u, 1u, 0u, 0u});
        skinnedMesh.Weights0.insert(skinnedMesh.Weights0.end(), {0.5f, 0.5f, 0.0f, 0.0f});
    }
    skinnedMesh.Indices = {0u, 1u, 2u, 0u, 2u, 3u};
    const GameEngine::Engine::Renderer::MeshGPUHandle meshHandle =
        services.GetMeshGPURegistry().RegisterSubmesh({GameEngine::GUID::Generate(), 0u}, skinnedMesh, false);
    const auto* meshEntry = services.GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(meshEntry, nullptr);

    GameEngine::MaterialDocument matDoc = GameEngine::MaterialDocument::CreateDefaultPBR("SkinnedQuadMat");
    Material* material =
        services.Materials().RegisterMaterialFromDocument(GameEngine::GUID::Generate(), matDoc);
    ASSERT_NE(material, nullptr);

    GPUInstance skinnedInst =
        MakeIdentityInstance(meshEntry->gpuMeshIndex, material->GetGpuSceneMaterialIndex(), 0u);
    skinnedInst.runtimeId = 42u;
    const uint32_t instIndex = services.GetGPUScene()->AddInstance(skinnedInst);
    services.GetGPUScene()->FlushGPUBuffers();

    SceneAccelerationStructureService* sceneAS = services.EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    auto& tracer = services.EnsureFeature<GIReferencePathTracer>();
    ASSERT_TRUE(tracer.Initialize(device.get(), sceneAS, services.GetGPUScene(),
                                  &services.GetMeshGPURegistry(), &services.Materials()));
    const auto stopTracer = MakeScopeExit([&tracer]() { tracer.StopSession(); });

    GIReferenceSessionConfig config{};
    config.Mode = GIReferenceMode::Full;
    config.Width = 8u;
    config.Height = 8u;
    config.TargetSamples = 16u;
    config.SamplesPerFrame = 4u;
    config.MaxBounces = 4u;
    config.SkyIntensityScale = 0.0f;
    config.Camera = MakePerspectiveCamera(
        Vector3(0.0f, 0.0f, -3.0f), Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f),
        0.8f, 1.0f);
    ASSERT_TRUE(tracer.StartSession(config));

    RenderGraph::RGWindowFrame rgStream = RenderGraph::MakeWindowRGFrame(*device);
    ASSERT_NE(rgStream.Frame, nullptr);
    const auto resetStream = MakeScopeExit([&rgStream]() { rgStream.Frame.reset(); });

    // Frame 0 builds the skinned BLAS; frame 1 joins the TLAS; frames 2-4 keep the exact same pose
    // and must accumulate smoothly to TargetSamples = 16 without resetting.
    for (uint64_t frameIdx = 0u; frameIdx < 5u; ++frameIdx)
    {
        ASSERT_NO_FATAL_FAILURE(TickSkinnedReferenceFrame(
            rgStream, services, skinnedInst, instIndex, sceneAS, tracer, *device, frameIdx, 0.0f));
    }
    EXPECT_EQ(tracer.GetStatus().SampleCount, 16u)
        << "stationary skinned mesh must accumulate to TargetSamples without per-frame resets";
    EXPECT_TRUE(tracer.GetStatus().Complete);

    // Changing a bone transform must reset accumulation cleanly to one frame's batch (4 samples).
    ASSERT_NO_FATAL_FAILURE(TickSkinnedReferenceFrame(
        rgStream, services, skinnedInst, instIndex, sceneAS, tracer, *device, 5u, 0.75f));
    EXPECT_EQ(tracer.GetStatus().SampleCount, 4u)
        << "moving skinned bone pose must reset accumulation cleanly";
    EXPECT_FALSE(tracer.GetStatus().Complete);
}

// Verifies TickAccumulate restarts sample count whenever an analytic light, material parameter,
// or sky intensity / bake state changes — both mid-session and after reaching TargetSamples.
TEST(GIReferenceSessionLifecycleTests, LiveSessionResetsAccumulationOnLightMaterialOrSkyChange)
{
    std::string skipReason;
    auto device = CreateValidatedRayQueryDevice(skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    const auto shutdownDevice = MakeScopeExit(
        [&device]()
        {
            AssertVulkanValidationClean(*device);
            device->Shutdown();
        });

    RenderServices services;
    ASSERT_TRUE(services.Initialize(device.get()));
    const auto shutdownServices = MakeScopeExit([&services]() { services.Shutdown(); });

    auto& ibl = services.EnsureFeature<ImageBasedLightingFeature>();
    ASSERT_TRUE(ibl.Initialize(device.get()));
    ibl.SetIblIntensity(1.0f);

    std::vector<PosUvVertexGpu> boxVerts;
    std::vector<uint16_t> boxIndices;
    BuildInwardClosedBox(2.0f, boxVerts, boxIndices);
    GameEngine::Mesh mesh{};
    mesh.Name = "ResetCheckBox";
    mesh.Vertices.resize(boxVerts.size());
    for (size_t i = 0u; i < boxVerts.size(); ++i)
    {
        mesh.Vertices[i].Position[0] = boxVerts[i].Position[0];
        mesh.Vertices[i].Position[1] = boxVerts[i].Position[1];
        mesh.Vertices[i].Position[2] = boxVerts[i].Position[2];
    }
    mesh.Indices.assign(boxIndices.begin(), boxIndices.end());
    const GameEngine::Engine::Renderer::MeshGPUHandle meshHandle =
        services.GetMeshGPURegistry().RegisterSubmesh({GameEngine::GUID::Generate(), 0u}, mesh, false);
    const auto* meshEntry = services.GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(meshEntry, nullptr);

    GameEngine::MaterialDocument matDoc = GameEngine::MaterialDocument::CreateDefaultPBR("ResetCheckMat");
    matDoc.properties["baseColor"] = std::vector<float>{0.5f, 0.5f, 0.5f, 1.0f};
    Material* material =
        services.Materials().RegisterMaterialFromDocument(GameEngine::GUID::Generate(), matDoc);
    ASSERT_NE(material, nullptr);

    const GPUInstance inst =
        MakeIdentityInstance(meshEntry->gpuMeshIndex, material->GetGpuSceneMaterialIndex(), 0u);
    services.GetGPUScene()->AddInstance(inst);
    services.GetGPUScene()->FlushGPUBuffers();

    SceneAccelerationStructureService* sceneAS = services.EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    auto& tracer = services.EnsureFeature<GIReferencePathTracer>();
    ASSERT_TRUE(tracer.Initialize(device.get(), sceneAS, services.GetGPUScene(),
                                  &services.GetMeshGPURegistry(), &services.Materials()));
    const auto stopTracer = MakeScopeExit([&tracer]() { tracer.StopSession(); });

    constexpr uint64_t kWorldId = 7u;
    GIReferenceSessionConfig config{};
    config.Mode = GIReferenceMode::Full;
    config.WorldId = kWorldId;
    config.Width = 8u;
    config.Height = 8u;
    config.TargetSamples = 16u;
    config.SamplesPerFrame = 4u;
    config.MaxBounces = 4u;
    config.SkyIntensityScale = 1.0f;
    config.Camera = MakePerspectiveCamera(
        Vector3(0.0f, 0.0f, -0.5f), Vector3(0.0f, 0.0f, 1.0f), Vector3(0.0f, 1.0f, 0.0f),
        1.0f, 1.0f);
    ASSERT_TRUE(tracer.StartSession(config));

    RenderGraph::RGWindowFrame rgStream = RenderGraph::MakeWindowRGFrame(*device);
    ASSERT_NE(rgStream.Frame, nullptr);
    const auto resetStream = MakeScopeExit([&rgStream]() { rgStream.Frame.reset(); });

    ExtractedLight lamp{};
    lamp.type = GameEngine::Components::LightType::Point;
    lamp.positionWS = GameEngine::Mathematics::WorldPosition{0.0, 1.0, 0.0};
    lamp.range = 10.0f;
    lamp.intensity = 5.0f;
    lamp.color[0] = 1.0f;
    lamp.color[1] = 1.0f;
    lamp.color[2] = 1.0f;
    lamp.castsLight = 1u;

    uint64_t frameIdx = 0u;

    // Frame 0 builds the static BLAS; frames 1 and 2 accumulate 4 + 4 = 8 samples.
    TickLitReferenceFrame(rgStream, services, kWorldId, lamp, sceneAS, tracer, *device, frameIdx);
    TickLitReferenceFrame(rgStream, services, kWorldId, lamp, sceneAS, tracer, *device, frameIdx);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 4u);
    TickLitReferenceFrame(rgStream, services, kWorldId, lamp, sceneAS, tracer, *device, frameIdx);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 8u);

    // 1. Changing a light between ticks must restart accumulation to 4 (not 12).
    lamp.intensity = 12.0f;
    TickLitReferenceFrame(rgStream, services, kWorldId, lamp, sceneAS, tracer, *device, frameIdx);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 4u)
        << "light change must reset progressive accumulation";

    TickLitReferenceFrame(rgStream, services, kWorldId, lamp, sceneAS, tracer, *device, frameIdx);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 8u);

    // 2. Editing a material parameter must restart accumulation to 4.
    const float newColor[4] = {0.9f, 0.2f, 0.2f, 1.0f};
    material->SetColor(GameEngine::HashStringId("baseColor"), newColor);
    TickLitReferenceFrame(rgStream, services, kWorldId, lamp, sceneAS, tracer, *device, frameIdx);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 4u)
        << "material parameter edit must reset progressive accumulation";

    TickLitReferenceFrame(rgStream, services, kWorldId, lamp, sceneAS, tracer, *device, frameIdx);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 8u);

    // 3. Changing IBL intensity must restart accumulation to 4.
    ibl.SetIblIntensity(2.25f);
    TickLitReferenceFrame(rgStream, services, kWorldId, lamp, sceneAS, tracer, *device, frameIdx);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 4u)
        << "sky IBL intensity change must reset progressive accumulation";

    TickLitReferenceFrame(rgStream, services, kWorldId, lamp, sceneAS, tracer, *device, frameIdx);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 8u);

    // 4. Re-baking the sky cube (e.g., sun angle change) must restart accumulation to 4.
    ibl.MarkBaked();
    TickLitReferenceFrame(rgStream, services, kWorldId, lamp, sceneAS, tracer, *device, frameIdx);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 4u)
        << "sky rebake must reset progressive accumulation";

    // 5. Reaching completion and then moving a light must still restart accumulation.
    TickLitReferenceFrame(rgStream, services, kWorldId, lamp, sceneAS, tracer, *device, frameIdx);
    TickLitReferenceFrame(rgStream, services, kWorldId, lamp, sceneAS, tracer, *device, frameIdx);
    TickLitReferenceFrame(rgStream, services, kWorldId, lamp, sceneAS, tracer, *device, frameIdx);
    EXPECT_TRUE(tracer.GetStatus().Complete);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 16u);

    lamp.positionWS = GameEngine::Mathematics::WorldPosition{0.5, 1.0, 0.0};
    TickLitReferenceFrame(rgStream, services, kWorldId, lamp, sceneAS, tracer, *device, frameIdx);
    EXPECT_FALSE(tracer.GetStatus().Complete);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 4u)
        << "light change after completion must restart progressive accumulation";
}

// Verifies production GIReferencePathTracer binds ImageBasedLightingFeature::GetPrefilterCube
// (sky radiance cube mip 0) on ray miss rather than GetIrradianceCube (cosine-blurred E/PI).
TEST(GIReferenceSessionLifecycleTests, LiveSessionSamplesSkyPrefilterCubeNotIrradianceCube)
{
    std::string skipReason;
    auto device = CreateValidatedRayQueryDevice(skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    const auto shutdownDevice = MakeScopeExit(
        [&device]()
        {
            AssertVulkanValidationClean(*device);
            device->Shutdown();
        });

    RenderServices services;
    ASSERT_TRUE(services.Initialize(device.get()));
    const auto shutdownServices = MakeScopeExit([&services]() { services.Shutdown(); });

    auto& ibl = services.EnsureFeature<ImageBasedLightingFeature>();
    ASSERT_TRUE(ibl.Initialize(device.get()));
    ibl.SetIblIntensity(1.0f);

    // Overwrite prefilter mip 0 with pure red (4, 0, 0) and irradiance cube with pure green (0, 4, 0).
    ASSERT_NO_FATAL_FAILURE(FillCubeMip0(
        *device, ibl.GetPrefilterCube(), ibl.GetPrefilterSize(), ColorLinear(4.0f, 0.0f, 0.0f, 1.0f)));
    ASSERT_NO_FATAL_FAILURE(FillCubeMip0(*device, ibl.GetIrradianceCube(),
                                         ImageBasedLightingFeature::kIrradianceSize,
                                         ColorLinear(0.0f, 4.0f, 0.0f, 1.0f)));

    // Place a small quad far behind the camera so the TLAS has 1 instance while forward rays miss.
    std::vector<PosUvVertexGpu> behindVerts;
    std::vector<uint16_t> behindIndices;
    AppendQuad(behindVerts, behindIndices, Vector3(0.0f, 0.0f, -20.0f),
               Vector3(1.0f, 0.0f, 0.0f), 0.5f, Vector3(0.0f, 1.0f, 0.0f), 0.5f);
    GameEngine::Mesh mesh{};
    mesh.Name = "SkyCubeCheckBehind";
    mesh.Vertices.resize(behindVerts.size());
    for (size_t i = 0u; i < behindVerts.size(); ++i)
    {
        mesh.Vertices[i].Position[0] = behindVerts[i].Position[0];
        mesh.Vertices[i].Position[1] = behindVerts[i].Position[1];
        mesh.Vertices[i].Position[2] = behindVerts[i].Position[2];
    }
    mesh.Indices.assign(behindIndices.begin(), behindIndices.end());
    const GameEngine::Engine::Renderer::MeshGPUHandle meshHandle =
        services.GetMeshGPURegistry().RegisterSubmesh({GameEngine::GUID::Generate(), 0u}, mesh, false);
    const auto* meshEntry = services.GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(meshEntry, nullptr);

    GameEngine::MaterialDocument matDoc = GameEngine::MaterialDocument::CreateDefaultPBR("SkyCubeCheckMat");
    Material* material =
        services.Materials().RegisterMaterialFromDocument(GameEngine::GUID::Generate(), matDoc);
    ASSERT_NE(material, nullptr);

    const GPUInstance inst =
        MakeIdentityInstance(meshEntry->gpuMeshIndex, material->GetGpuSceneMaterialIndex(), 0u);
    services.GetGPUScene()->AddInstance(inst);
    services.GetGPUScene()->FlushGPUBuffers();

    SceneAccelerationStructureService* sceneAS = services.EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    auto& tracer = services.EnsureFeature<GIReferencePathTracer>();
    ASSERT_TRUE(tracer.Initialize(device.get(), sceneAS, services.GetGPUScene(),
                                  &services.GetMeshGPURegistry(), &services.Materials()));
    const auto stopTracer = MakeScopeExit([&tracer]() { tracer.StopSession(); });

    GIReferenceSessionConfig config{};
    config.Mode = GIReferenceMode::Full;
    config.Width = 8u;
    config.Height = 8u;
    config.TargetSamples = 4u;
    config.SamplesPerFrame = 4u;
    config.MaxBounces = 2u;
    config.SkyIntensityScale = 1.0f;
    config.Camera = MakePerspectiveCamera(
        Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f), Vector3(0.0f, 1.0f, 0.0f),
        0.5f, 1.0f);
    ASSERT_TRUE(tracer.StartSession(config));

    RenderGraph::RGWindowFrame rgStream = RenderGraph::MakeWindowRGFrame(*device);
    ASSERT_NE(rgStream.Frame, nullptr);
    const auto resetStream = MakeScopeExit([&rgStream]() { rgStream.Frame.reset(); });

    GameEngine::Engine::Renderer::GIReferenceReadbackResult readback{};
    bool consumed = false;
    for (uint64_t frameIdx = 0u; frameIdx < 6u && !consumed; ++frameIdx)
    {
        rgStream.Frame->BeginFrame(frameIdx);
        services.BeginWorldDrawFrame();
        services.Materials().FinalizeFrameBuffers();
        sceneAS->BeginFrame();
        if (tracer.GetStatus().Complete)
            ASSERT_TRUE(tracer.RequestReadback());
        tracer.TickAccumulate(*rgStream.Frame, services, sceneAS->BlasBecameReadyThisFrame());
        rgStream.Frame->Execute();
        tracer.OnFrameSubmittedRG(*rgStream.Frame, rgStream.Frame->SubmissionToken());
        device->WaitForIdle();
        consumed = tracer.TryConsumeReadback(readback);
    }

    ASSERT_TRUE(consumed);
    ASSERT_FALSE(readback.Pixels.empty());
    const ColorLinear center = readback.Pixels[(4u * 8u) + 4u];
    EXPECT_NEAR(center.r, 4.0f, 0.05f) << "ray miss must read prefilter radiance cube mip 0 (red)";
    EXPECT_LT(center.g, 0.05f) << "ray miss must not read cosine-blurred irradiance cube (green)";
}

namespace
{

bool GraphHasPassNamed(const RenderGraph::RGFrame& frame, std::string_view passName)
{
    const auto& graph = frame.Graph();
    for (uint32_t passIndex = 0u; passIndex < graph.PassCount(); ++passIndex)
    {
        const char* rawName = graph.PassName(passIndex);
        if (rawName != nullptr && std::string_view(rawName) == passName)
            return true;
    }
    return false;
}

GameEngine::Mesh MakeCompactableGridMesh(uint32_t cells, float halfExtent, float zPos)
{
    GameEngine::Mesh mesh{};
    mesh.Name = "GIReferenceCompactionGrid";
    const uint32_t rowStride = cells + 1u;
    mesh.Vertices.reserve(static_cast<size_t>(rowStride) * rowStride);
    for (uint32_t y = 0u; y <= cells; ++y)
    {
        const float fy = static_cast<float>(y) / static_cast<float>(cells);
        for (uint32_t x = 0u; x <= cells; ++x)
        {
            const float fx = static_cast<float>(x) / static_cast<float>(cells);
            GameEngine::Vertex v{};
            v.Position[0] = (fx * 2.0f - 1.0f) * halfExtent;
            v.Position[1] = (fy * 2.0f - 1.0f) * halfExtent;
            v.Position[2] = zPos;
            v.Normal[2] = -1.0f;
            v.TexCoords[0] = fx;
            v.TexCoords[1] = fy;
            mesh.Vertices.push_back(v);
        }
    }
    mesh.Indices.reserve(static_cast<size_t>(cells) * cells * 6u);
    for (uint32_t y = 0u; y < cells; ++y)
    {
        for (uint32_t x = 0u; x < cells; ++x)
        {
            const uint32_t i0 = y * rowStride + x;
            const uint32_t i1 = i0 + 1u;
            const uint32_t i2 = i0 + rowStride;
            const uint32_t i3 = i2 + 1u;
            // Winding produces geometric normal (0, 0, -1), facing the camera at z = -2.
            mesh.Indices.insert(mesh.Indices.end(), {i0, i2, i1, i1, i2, i3});
        }
    }
    return mesh;
}

void TickReferenceTracerFrame(IDevice& device, RenderGraph::RGFrame& frame, uint64_t& frameIdx,
                              RenderServices& services, GIReferencePathTracer& tracer,
                              bool passBlasReady, bool expectAsBuild)
{
    frame.BeginFrame(frameIdx++);
    services.BeginWorldDrawFrame();
    services.Materials().FinalizeFrameBuffers();
    tracer.TickAccumulate(frame, services, passBlasReady);
    EXPECT_EQ(GraphHasPassNamed(frame, "GIReference.ASBuild"), expectAsBuild);
    frame.Execute();
    tracer.OnFrameSubmittedRG(frame, frame.SubmissionToken());
    device.WaitForIdle();
}

void UpdateInstanceAndTickReferenceTracer(IDevice& device, RenderGraph::RGFrame& frame, uint64_t& frameIdx,
                                          RenderServices& services, SceneAccelerationStructureService& sceneAS,
                                          GIReferencePathTracer& tracer, uint32_t instanceIndex,
                                          const GPUInstance& instance, bool expectAsBuild)
{
    const uint64_t epochBefore = services.GetGPUScene()->GetContentEpoch();
    services.GetGPUScene()->UpdateInstance(instanceIndex, instance);
    services.GetGPUScene()->FlushGPUBuffers();
    EXPECT_NE(services.GetGPUScene()->GetContentEpoch(), epochBefore);

    sceneAS.BeginFrame();
    TickReferenceTracerFrame(device, frame, frameIdx, services, tracer,
                             /*passBlasReady=*/false, expectAsBuild);
}

}  // namespace

// Verifies a BLAS compaction epoch bump rebuilds the reference TLAS even when the tracer missed
// the one-frame BlasBecameReadyThisFrame pulse, without resetting accumulated samples.
TEST(GIReferenceSessionLifecycleTests, BlasCompactionRefreshesTlasWithoutResettingSamples)
{
    std::string skipReason;
    auto device = CreateValidatedRayQueryDevice(skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    const auto shutdownDevice = MakeScopeExit(
        [&device]()
        {
            AssertVulkanValidationClean(*device);
            device->Shutdown();
        });

    RenderServices services;
    ASSERT_TRUE(services.Initialize(device.get()));
    const auto shutdownServices = MakeScopeExit([&services]() { services.Shutdown(); });

    const GameEngine::Engine::Renderer::MeshGPUHandle meshHandle =
        services.GetMeshGPURegistry().RegisterSubmesh(
            {GameEngine::GUID::Generate(), 0u}, MakeCompactableGridMesh(32u, 4.0f, 2.0f), false);
    const auto* meshEntry = services.GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(meshEntry, nullptr);

    GameEngine::MaterialDocument matDoc = GameEngine::MaterialDocument::CreateDefaultPBR("CompactionMat");
    matDoc.properties["baseColor"] = std::vector<float>{0.0f, 0.0f, 0.0f, 1.0f};
    matDoc.properties["emissive"] = std::vector<float>{1.0f, 1.0f, 1.0f};
    matDoc.properties["emissionLuminance"] = GameEngine::Components::kReferenceWhiteNits;
    Material* material =
        services.Materials().RegisterMaterialFromDocument(GameEngine::GUID::Generate(), matDoc);
    ASSERT_NE(material, nullptr);

    const GPUInstance inst =
        MakeIdentityInstance(meshEntry->gpuMeshIndex, material->GetGpuSceneMaterialIndex(), 0u);
    services.GetGPUScene()->AddInstance(inst);
    services.GetGPUScene()->FlushGPUBuffers();

    SceneAccelerationStructureService* sceneAS = services.EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    auto& tracer = services.EnsureFeature<GIReferencePathTracer>();
    ASSERT_TRUE(tracer.Initialize(device.get(), sceneAS, services.GetGPUScene(),
                                  &services.GetMeshGPURegistry(), &services.Materials()));
    const auto stopTracer = MakeScopeExit([&tracer]() { tracer.StopSession(); });

    GIReferenceSessionConfig config{};
    config.Mode = GIReferenceMode::Full;
    config.Width = 8u;
    config.Height = 8u;
    config.TargetSamples = 32u;
    config.SamplesPerFrame = 4u;
    config.MaxBounces = 2u;
    config.SkyIntensityScale = 0.0f;
    config.Camera = MakePerspectiveCamera(
        Vector3(0.0f, 0.0f, -2.0f), Vector3(0.0f, 0.0f, 2.0f), Vector3(0.0f, 1.0f, 0.0f),
        0.8f, 1.0f);
    ASSERT_TRUE(tracer.StartSession(config));

    RenderGraph::RGWindowFrame rgStream = RenderGraph::MakeWindowRGFrame(*device);
    ASSERT_NE(rgStream.Frame, nullptr);
    const auto resetStream = MakeScopeExit([&rgStream]() { rgStream.Frame.reset(); });

    uint64_t frameIdx = 0u;

    // Frame 0: build static BLAS.
    sceneAS->BeginFrame();
    TickReferenceTracerFrame(*device, *rgStream.Frame, frameIdx, services, tracer,
                             sceneAS->BlasBecameReadyThisFrame(), /*expectAsBuild=*/true);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 0u);

    // Frame 1: static BLAS ready -> build initial TLAS and accumulate 4 samples.
    sceneAS->BeginFrame();
    ASSERT_TRUE(sceneAS->IsBlasReady(meshEntry->gpuMeshIndex));
    TickReferenceTracerFrame(*device, *rgStream.Frame, frameIdx, services, tracer,
                             sceneAS->BlasBecameReadyThisFrame(), /*expectAsBuild=*/true);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 4u);

    // Frame 2: steady state -> no TLAS rebuild, accumulate to 8 samples.
    sceneAS->BeginFrame();
    TickReferenceTracerFrame(*device, *rgStream.Frame, frameIdx, services, tracer,
                             /*passBlasReady=*/false, /*expectAsBuild=*/false);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 8u);

    // Compact the static BLAS while the tracer is idle, then clear BlasBecameReadyThisFrame().
    const uint64_t epochBeforeCompaction = sceneAS->GetBlasAddressEpoch();
    bool compacted = false;
    for (uint32_t iter = 0u; iter < 8u && !compacted; ++iter)
    {
        rgStream.Frame->BeginFrame(frameIdx++);
        sceneAS->ScheduleCompaction(*rgStream.Frame);
        rgStream.Frame->Execute();
        device->WaitForIdle();
        sceneAS->BeginFrame();
        compacted = sceneAS->GetBlasAddressEpoch() > epochBeforeCompaction;
    }
    ASSERT_TRUE(compacted) << "static BLAS must finish compaction and bump GetBlasAddressEpoch";
    sceneAS->BeginFrame();
    ASSERT_FALSE(sceneAS->BlasBecameReadyThisFrame());

    // Tracer wakes up with anyBlasBecameReady=false and unchanged GPUScene epoch:
    // GetBlasAddressEpoch mismatch must rebuild the TLAS without restarting samples.
    TickReferenceTracerFrame(*device, *rgStream.Frame, frameIdx, services, tracer,
                             /*passBlasReady=*/false, /*expectAsBuild=*/true);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 12u)
        << "compaction-only BLAS address swap must refresh the TLAS without resetting samples";

    // Subsequent steady frame needs no ASBuild and reads back valid emissive radiance.
    ASSERT_TRUE(tracer.RequestReadback());
    sceneAS->BeginFrame();
    TickReferenceTracerFrame(*device, *rgStream.Frame, frameIdx, services, tracer,
                             /*passBlasReady=*/false, /*expectAsBuild=*/false);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 16u);

    GameEngine::Engine::Renderer::GIReferenceReadbackResult readback{};
    ASSERT_TRUE(tracer.TryConsumeReadback(readback));
    EXPECT_EQ(readback.SampleCount, 16u);
    EXPECT_NEAR(readback.MeanLuminance, 1.0, 0.1);
}

// Verifies an in-place material swap on a traced instance restarts accumulation once and latches
// sceneContentHash without a TLAS build, so subsequent shadows-only scene edits keep accumulating.
TEST(GIReferenceSessionLifecycleTests, InPlaceMaterialSwapRestartsOnceThenAccumulates)
{
    std::string skipReason;
    auto device = CreateValidatedRayQueryDevice(skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    const auto shutdownDevice = MakeScopeExit(
        [&device]()
        {
            AssertVulkanValidationClean(*device);
            device->Shutdown();
        });

    RenderServices services;
    ASSERT_TRUE(services.Initialize(device.get()));
    const auto shutdownServices = MakeScopeExit([&services]() { services.Shutdown(); });

    const GameEngine::Engine::Renderer::MeshGPUHandle meshHandle =
        services.GetMeshGPURegistry().RegisterSubmesh(
            {GameEngine::GUID::Generate(), 0u}, MakeCompactableGridMesh(4u, 4.0f, 2.0f), false);
    const auto* meshEntry = services.GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(meshEntry, nullptr);

    GameEngine::MaterialDocument matDocA = GameEngine::MaterialDocument::CreateDefaultPBR("InPlaceSwapMatA");
    matDocA.properties["baseColor"] = std::vector<float>{0.0f, 0.0f, 0.0f, 1.0f};
    matDocA.properties["emissive"] = std::vector<float>{1.0f, 1.0f, 1.0f};
    matDocA.properties["emissionLuminance"] = GameEngine::Components::kReferenceWhiteNits;
    Material* matA =
        services.Materials().RegisterMaterialFromDocument(GameEngine::GUID::Generate(), matDocA);
    ASSERT_NE(matA, nullptr);

    GameEngine::MaterialDocument matDocB = GameEngine::MaterialDocument::CreateDefaultPBR("InPlaceSwapMatB");
    matDocB.properties["baseColor"] = std::vector<float>{0.0f, 0.0f, 0.0f, 1.0f};
    matDocB.properties["emissive"] = std::vector<float>{2.0f, 2.0f, 2.0f};
    matDocB.properties["emissionLuminance"] = GameEngine::Components::kReferenceWhiteNits;
    Material* matB =
        services.Materials().RegisterMaterialFromDocument(GameEngine::GUID::Generate(), matDocB);
    ASSERT_NE(matB, nullptr);
    ASSERT_NE(matA->GetGpuSceneMaterialIndex(), matB->GetGpuSceneMaterialIndex());

    GPUInstance tracedInst =
        MakeIdentityInstance(meshEntry->gpuMeshIndex, matA->GetGpuSceneMaterialIndex(), 0u);
    const uint32_t tracedIndex = services.GetGPUScene()->AddInstance(tracedInst);
    GPUInstance shadowsOnlyInst = MakeIdentityInstance(
        meshEntry->gpuMeshIndex, matA->GetGpuSceneMaterialIndex(), kInstanceFlagShadowsOnly);
    const uint32_t shadowsOnlyIndex = services.GetGPUScene()->AddInstance(shadowsOnlyInst);
    services.GetGPUScene()->FlushGPUBuffers();

    SceneAccelerationStructureService* sceneAS = services.EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    auto& tracer = services.EnsureFeature<GIReferencePathTracer>();
    ASSERT_TRUE(tracer.Initialize(device.get(), sceneAS, services.GetGPUScene(),
                                  &services.GetMeshGPURegistry(), &services.Materials()));
    const auto stopTracer = MakeScopeExit([&tracer]() { tracer.StopSession(); });

    GIReferenceSessionConfig config{};
    config.Mode = GIReferenceMode::Full;
    config.Width = 8u;
    config.Height = 8u;
    config.TargetSamples = 32u;
    config.SamplesPerFrame = 4u;
    config.MaxBounces = 2u;
    config.SkyIntensityScale = 0.0f;
    config.Camera = MakePerspectiveCamera(
        Vector3(0.0f, 0.0f, -2.0f), Vector3(0.0f, 0.0f, 2.0f), Vector3(0.0f, 1.0f, 0.0f),
        0.8f, 1.0f);
    ASSERT_TRUE(tracer.StartSession(config));

    RenderGraph::RGWindowFrame rgStream = RenderGraph::MakeWindowRGFrame(*device);
    ASSERT_NE(rgStream.Frame, nullptr);
    const auto resetStream = MakeScopeExit([&rgStream]() { rgStream.Frame.reset(); });

    uint64_t frameIdx = 0u;

    // Frame 0: build static BLAS.
    sceneAS->BeginFrame();
    TickReferenceTracerFrame(*device, *rgStream.Frame, frameIdx, services, tracer,
                             sceneAS->BlasBecameReadyThisFrame(), /*expectAsBuild=*/true);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 0u);

    // Frame 1: static BLAS ready -> build initial TLAS and accumulate 4 samples.
    sceneAS->BeginFrame();
    ASSERT_TRUE(sceneAS->IsBlasReady(meshEntry->gpuMeshIndex));
    TickReferenceTracerFrame(*device, *rgStream.Frame, frameIdx, services, tracer,
                             sceneAS->BlasBecameReadyThisFrame(), /*expectAsBuild=*/true);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 4u);

    // Frame 2: steady state -> no TLAS rebuild, accumulate to 8 samples.
    sceneAS->BeginFrame();
    TickReferenceTracerFrame(*device, *rgStream.Frame, frameIdx, services, tracer,
                             /*passBlasReady=*/false, /*expectAsBuild=*/false);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 8u);

    // Control: 3 edits of the shadows-only row bump contentEpoch without changing traced rows -> climb to 20.
    for (uint32_t step = 0u; step < 3u; ++step)
    {
        shadowsOnlyInst.transform = Matrix4x4::Translation(Vector3(static_cast<float>(step + 1u), 0.0f, 0.0f));
        UpdateInstanceAndTickReferenceTracer(*device, *rgStream.Frame, frameIdx, services, *sceneAS, tracer,
                                             shadowsOnlyIndex, shadowsOnlyInst, /*expectAsBuild=*/false);
        EXPECT_EQ(tracer.GetStatus().SampleCount, 8u + 4u * (step + 1u));
    }
    EXPECT_EQ(tracer.GetStatus().SampleCount, 20u);

    // In-place material swap on the traced row: TLAS rows do not change (no ASBuild), but sceneContentHash does ->
    // restart once to 4 samples.
    tracedInst.materialIndex = matB->GetGpuSceneMaterialIndex();
    UpdateInstanceAndTickReferenceTracer(*device, *rgStream.Frame, frameIdx, services, *sceneAS, tracer,
                                         tracedIndex, tracedInst, /*expectAsBuild=*/false);
    EXPECT_EQ(tracer.GetStatus().SampleCount, 4u);

    // 3 more shadows-only edits force TickTlas refresh again; latched sceneContentHash must keep samples climbing
    // to 8, 12, 16 instead of restarting on every refresh (4, 4, 4).
    for (uint32_t step = 0u; step < 3u; ++step)
    {
        shadowsOnlyInst.transform = Matrix4x4::Translation(Vector3(static_cast<float>(step + 4u), 0.0f, 0.0f));
        UpdateInstanceAndTickReferenceTracer(*device, *rgStream.Frame, frameIdx, services, *sceneAS, tracer,
                                             shadowsOnlyIndex, shadowsOnlyInst, /*expectAsBuild=*/false);
        EXPECT_EQ(tracer.GetStatus().SampleCount, 4u * (step + 2u))
            << "shadows-only refresh " << step
            << " after in-place material swap must continue accumulating rather than re-restarting";
    }
}

// Verifies OnFrameStreamRetiredRG releases the readback ring and clears m_ReadbackInFlight when
// the declaring stream retires before submission, keeps stamped readbacks, and allows re-capture.
TEST(GIReferenceSessionLifecycleTests, RetiredUnsubmittedReadbackReleasesRingAndRecovers)
{
    using GameEngine::Engine::Renderer::GIReferencePathTracerTestAccess;

    std::string skipReason;
    auto device = CreateValidatedRayQueryDevice(skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    const auto shutdownDevice = MakeScopeExit(
        [&device]()
        {
            AssertVulkanValidationClean(*device);
            device->Shutdown();
        });

    RenderServices services;
    ASSERT_TRUE(services.Initialize(device.get()));
    const auto shutdownServices = MakeScopeExit([&services]() { services.Shutdown(); });

    std::vector<PosUvVertexGpu> boxVerts;
    std::vector<uint16_t> boxIndices;
    BuildInwardClosedBox(2.0f, boxVerts, boxIndices);
    GameEngine::Mesh mesh{};
    mesh.Name = "RetireCheckBox";
    mesh.Vertices.resize(boxVerts.size());
    for (size_t i = 0u; i < boxVerts.size(); ++i)
    {
        mesh.Vertices[i].Position[0] = boxVerts[i].Position[0];
        mesh.Vertices[i].Position[1] = boxVerts[i].Position[1];
        mesh.Vertices[i].Position[2] = boxVerts[i].Position[2];
    }
    mesh.Indices.assign(boxIndices.begin(), boxIndices.end());
    const GameEngine::Engine::Renderer::MeshGPUHandle meshHandle =
        services.GetMeshGPURegistry().RegisterSubmesh({GameEngine::GUID::Generate(), 0u}, mesh, false);
    const auto* meshEntry = services.GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(meshEntry, nullptr);

    GameEngine::MaterialDocument matDoc = GameEngine::MaterialDocument::CreateDefaultPBR("RetireCheckMat");
    matDoc.properties["baseColor"] = std::vector<float>{0.5f, 0.5f, 0.5f, 1.0f};
    matDoc.properties["emissive"] = std::vector<float>{1.0f, 1.0f, 1.0f};
    matDoc.properties["emissionLuminance"] = GameEngine::Components::kReferenceWhiteNits;
    Material* material =
        services.Materials().RegisterMaterialFromDocument(GameEngine::GUID::Generate(), matDoc);
    ASSERT_NE(material, nullptr);

    const GPUInstance inst =
        MakeIdentityInstance(meshEntry->gpuMeshIndex, material->GetGpuSceneMaterialIndex(), 0u);
    services.GetGPUScene()->AddInstance(inst);
    services.GetGPUScene()->FlushGPUBuffers();

    SceneAccelerationStructureService* sceneAS = services.EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    auto& tracer = services.EnsureFeature<GIReferencePathTracer>();
    ASSERT_TRUE(tracer.Initialize(device.get(), sceneAS, services.GetGPUScene(),
                                  &services.GetMeshGPURegistry(), &services.Materials()));
    const auto stopTracer = MakeScopeExit([&tracer]() { tracer.StopSession(); });

    GIReferenceSessionConfig config{};
    config.Mode = GIReferenceMode::Full;
    config.Width = 8u;
    config.Height = 8u;
    config.TargetSamples = 8u;
    config.SamplesPerFrame = 8u;
    config.MaxBounces = 16u;
    config.SkyIntensityScale = 0.0f;
    config.Camera = MakePerspectiveCamera(
        Vector3(0.0f, 0.0f, -0.5f), Vector3(0.0f, 0.0f, 1.0f), Vector3(0.0f, 1.0f, 0.0f),
        1.0f, 1.0f);
    ASSERT_TRUE(tracer.StartSession(config));

    RenderGraph::RGWindowFrame rgStream = RenderGraph::MakeWindowRGFrame(*device);
    RenderGraph::RGWindowFrame otherStream = RenderGraph::MakeWindowRGFrame(*device);
    ASSERT_NE(rgStream.Frame, nullptr);
    ASSERT_NE(otherStream.Frame, nullptr);
    const auto resetStreams = MakeScopeExit(
        [&rgStream, &otherStream]()
        {
            otherStream.Frame.reset();
            rgStream.Frame.reset();
        });

    uint64_t frameIdx = 0u;
    for (uint32_t i = 0u; i < 4u && !tracer.GetStatus().Complete; ++i)
    {
        rgStream.Frame->BeginFrame(frameIdx++);
        services.BeginWorldDrawFrame();
        services.Materials().FinalizeFrameBuffers();
        sceneAS->BeginFrame();
        tracer.TickAccumulate(*rgStream.Frame, services, sceneAS->BlasBecameReadyThisFrame());
        rgStream.Frame->Execute();
        tracer.OnFrameSubmittedRG(*rgStream.Frame, rgStream.Frame->SubmissionToken());
        device->WaitForIdle();
    }
    ASSERT_TRUE(tracer.GetStatus().Complete);

    // Arm readback and declare on rgStream, then retire rgStream WITHOUT executing/submitting it.
    ASSERT_TRUE(tracer.RequestReadback());
    rgStream.Frame->BeginFrame(frameIdx++);
    services.BeginWorldDrawFrame();
    services.Materials().FinalizeFrameBuffers();
    sceneAS->BeginFrame();
    tracer.TickAccumulate(*rgStream.Frame, services, sceneAS->BlasBecameReadyThisFrame());
    EXPECT_TRUE(GIReferencePathTracerTestAccess::HasReadbackRing(tracer));
    EXPECT_TRUE(GIReferencePathTracerTestAccess::IsReadbackInFlight(tracer));

    // Retiring an unrelated frame stream must leave the active readback untouched.
    tracer.OnFrameStreamRetiredRG(*otherStream.Frame);
    EXPECT_TRUE(GIReferencePathTracerTestAccess::HasReadbackRing(tracer));
    EXPECT_TRUE(GIReferencePathTracerTestAccess::IsReadbackInFlight(tracer));

    // Retiring the declaring stream before submission drops its unstamped pending and frees the ring.
    tracer.OnFrameStreamRetiredRG(*rgStream.Frame);
    EXPECT_FALSE(GIReferencePathTracerTestAccess::HasReadbackRing(tracer));
    EXPECT_FALSE(GIReferencePathTracerTestAccess::IsReadbackInFlight(tracer));

    GameEngine::Engine::Renderer::GIReferenceReadbackResult readback{};
    EXPECT_FALSE(tracer.TryConsumeReadback(readback));

    // Re-arm and capture cleanly on otherStream; retiring after submission must keep the stamped slot.
    ASSERT_TRUE(tracer.RequestReadback());
    otherStream.Frame->BeginFrame(0u);
    services.BeginWorldDrawFrame();
    services.Materials().FinalizeFrameBuffers();
    sceneAS->BeginFrame();
    tracer.TickAccumulate(*otherStream.Frame, services, sceneAS->BlasBecameReadyThisFrame());
    otherStream.Frame->Execute();
    tracer.OnFrameSubmittedRG(*otherStream.Frame, otherStream.Frame->SubmissionToken());
    tracer.OnFrameStreamRetiredRG(*otherStream.Frame);
    EXPECT_TRUE(GIReferencePathTracerTestAccess::HasReadbackRing(tracer))
        << "stamped readback must survive stream retirement until consumed";
    device->WaitForIdle();

    ASSERT_TRUE(tracer.TryConsumeReadback(readback));
    EXPECT_FALSE(GIReferencePathTracerTestAccess::HasReadbackRing(tracer));
    EXPECT_FALSE(GIReferencePathTracerTestAccess::IsReadbackInFlight(tracer));
    EXPECT_EQ(readback.Width, 8u);
    EXPECT_EQ(readback.Height, 8u);
    EXPECT_GT(readback.MeanLuminance, 1.4);
}

// Verifies warmed GIReferencePathTracer::TickTlas declarations perform zero heap allocations
// across repeated TLAS rebuild ticks (wrapping every instance ring slot), while preserving
// TLAS execution confirmation, unexecuted-pass retry, pending BLAS builds, and teardown safety.
TEST(GIReferenceSessionLifecycleTests,
     WarmedAccelerationStructurePassMakesNoHeapAllocationAndPreservesConfirmation)
{
    using GameEngine::Engine::Renderer::GIReferencePathTracerTestAccess;

    std::string skipReason;
    auto device = CreateValidatedRayQueryDevice(skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    const auto shutdownDevice = MakeScopeExit(
        [&device]()
        {
            AssertVulkanValidationClean(*device);
            device->Shutdown();
        });

    RenderServices services;
    ASSERT_TRUE(services.Initialize(device.get()));
    const auto shutdownServices = MakeScopeExit([&services]() { services.Shutdown(); });

    const GameEngine::Engine::Renderer::MeshGPUHandle meshHandle =
        services.GetMeshGPURegistry().RegisterSubmesh(
            {GameEngine::GUID::Generate(), 0u}, MakeCompactableGridMesh(4u, 4.0f, 2.0f), false);
    const auto* meshEntry = services.GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(meshEntry, nullptr);

    GameEngine::MaterialDocument matDoc = GameEngine::MaterialDocument::CreateDefaultPBR("AsPassAllocMat");
    matDoc.properties["baseColor"] = std::vector<float>{0.5f, 0.5f, 0.5f, 1.0f};
    matDoc.properties["emissive"] = std::vector<float>{1.0f, 1.0f, 1.0f};
    matDoc.properties["emissionLuminance"] = GameEngine::Components::kReferenceWhiteNits;
    Material* material =
        services.Materials().RegisterMaterialFromDocument(GameEngine::GUID::Generate(), matDoc);
    ASSERT_NE(material, nullptr);

    GPUInstance inst =
        MakeIdentityInstance(meshEntry->gpuMeshIndex, material->GetGpuSceneMaterialIndex(), 0u);
    const uint32_t instIndex = services.GetGPUScene()->AddInstance(inst);
    services.GetGPUScene()->FlushGPUBuffers();

    SceneAccelerationStructureService* sceneAS = services.EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    auto& tracer = services.EnsureFeature<GIReferencePathTracer>();
    ASSERT_TRUE(tracer.Initialize(device.get(), sceneAS, services.GetGPUScene(),
                                  &services.GetMeshGPURegistry(), &services.Materials()));
    const auto stopTracer = MakeScopeExit([&tracer]() { tracer.StopSession(); });

    GIReferenceSessionConfig config{};
    config.Mode = GIReferenceMode::Full;
    config.Width = 8u;
    config.Height = 8u;
    config.TargetSamples = 32u;
    config.SamplesPerFrame = 4u;
    config.MaxBounces = 2u;
    config.SkyIntensityScale = 0.0f;
    config.Camera = MakePerspectiveCamera(
        Vector3(0.0f, 0.0f, -2.0f), Vector3(0.0f, 0.0f, 2.0f), Vector3(0.0f, 1.0f, 0.0f),
        0.8f, 1.0f);
    ASSERT_TRUE(tracer.StartSession(config));

    RenderGraph::RGWindowFrame rgStream = RenderGraph::MakeWindowRGFrame(*device);
    ASSERT_NE(rgStream.Frame, nullptr);
    const auto resetStream = MakeScopeExit([&rgStream]() { rgStream.Frame.reset(); });

    uint64_t frameIdx = 0u;

    // Frame 0: build the static BLAS.
    {
        rgStream.Frame->BeginFrame(frameIdx++);
        services.BeginWorldDrawFrame();
        services.Materials().FinalizeFrameBuffers();
        sceneAS->BeginFrame();
        bool hasPendingBlasBuilds = false;
        bool sceneChanged = false;
        EXPECT_TRUE(GIReferencePathTracerTestAccess::TickTlas(
            tracer, *rgStream.Frame, services, sceneAS->BlasBecameReadyThisFrame(),
            hasPendingBlasBuilds, sceneChanged));
        EXPECT_TRUE(hasPendingBlasBuilds);
        EXPECT_TRUE(GraphHasPassNamed(*rgStream.Frame, "GIReference.ASBuild"));
        rgStream.Frame->Execute();
        tracer.OnFrameSubmittedRG(*rgStream.Frame, rgStream.Frame->SubmissionToken());
        device->WaitForIdle();
    }

    // Warm up every TLAS instance persistent ring slot, backend staging slot, and frame arena block.
    constexpr uint32_t kWarmupTlasTicks =
        std::max(IDevice::kMaxSupportedFramesInFlight + 1u, IDevice::kMaxFrameRingDepth + 1u) + 3u;
    for (uint32_t tick = 0u; tick < kWarmupTlasTicks; ++tick)
    {
        inst.transform = Matrix4x4::Translation(Vector3(0.05f * static_cast<float>(tick + 1u), 0.0f, 0.0f));
        services.GetGPUScene()->UpdateInstance(instIndex, inst);
        services.GetGPUScene()->FlushGPUBuffers();

        rgStream.Frame->BeginFrame(frameIdx++);
        services.BeginWorldDrawFrame();
        services.Materials().FinalizeFrameBuffers();
        sceneAS->BeginFrame();
        if (tick == 0u)
            ASSERT_TRUE(sceneAS->IsBlasReady(meshEntry->gpuMeshIndex));
        bool hasPendingBlasBuilds = false;
        bool sceneChanged = false;
        ASSERT_TRUE(GIReferencePathTracerTestAccess::TickTlas(
            tracer, *rgStream.Frame, services, sceneAS->BlasBecameReadyThisFrame(),
            hasPendingBlasBuilds, sceneChanged));
        EXPECT_FALSE(hasPendingBlasBuilds);
        EXPECT_TRUE(GraphHasPassNamed(*rgStream.Frame, "GIReference.ASBuild"));
        rgStream.Frame->Execute();
        tracer.OnFrameSubmittedRG(*rgStream.Frame, rgStream.Frame->SubmissionToken());
        device->WaitForIdle();
    }

    // Measure repeated warmed TLAS-rebuild ticks wrapping every persistent ring slot.
    constexpr uint32_t kMeasuredTicks = IDevice::kMaxSupportedFramesInFlight + 2u;
    uint64_t totalMeasuredAllocs = 0u;
    uint64_t maxTickAllocs = 0u;
    for (uint32_t step = 0u; step < kMeasuredTicks; ++step)
    {
        inst.transform = Matrix4x4::Translation(
            Vector3(1.0f + 0.05f * static_cast<float>(step + 1u), 0.0f, 0.0f));
        services.GetGPUScene()->UpdateInstance(instIndex, inst);
        services.GetGPUScene()->FlushGPUBuffers();

        rgStream.Frame->BeginFrame(frameIdx++);
        services.BeginWorldDrawFrame();
        services.Materials().FinalizeFrameBuffers();
        sceneAS->BeginFrame();

        bool tlasReady = false;
        bool hasPendingBlasBuilds = false;
        bool sceneChanged = false;
        uint64_t tickAllocs = ~0ull;
        {
            const GameEngine::Memory::AllocationCountScope scope(
                GameEngine::Memory::CountWindow::ThisThread);
            tlasReady = GIReferencePathTracerTestAccess::TickTlas(
                tracer, *rgStream.Frame, services, sceneAS->BlasBecameReadyThisFrame(),
                hasPendingBlasBuilds, sceneChanged);
            tickAllocs = scope.Count();
        }
        totalMeasuredAllocs += tickAllocs;
        maxTickAllocs = std::max(maxTickAllocs, tickAllocs);
        EXPECT_TRUE(tlasReady);
        EXPECT_FALSE(hasPendingBlasBuilds);
        EXPECT_TRUE(sceneChanged);
        EXPECT_TRUE(GraphHasPassNamed(*rgStream.Frame, "GIReference.ASBuild"));
        EXPECT_EQ(tickAllocs, 0u) << "warmed TickTlas tick " << step << " allocated on the heap";

        rgStream.Frame->Execute();
        tracer.OnFrameSubmittedRG(*rgStream.Frame, rgStream.Frame->SubmissionToken());
        device->WaitForIdle();
    }
    ::testing::Test::RecordProperty("WarmTickMaxAllocs", std::to_string(maxTickAllocs));
    ::testing::Test::RecordProperty("WarmTickTotalAllocs", std::to_string(totalMeasuredAllocs));

    // Unexecuted-pass retry parity: declare a TLAS rebuild without calling Execute(), then verify
    // the next tick with unchanged scene re-declares GIReference.ASBuild with zero heap allocations
    // and confirms cleanly once executed.
    inst.transform = Matrix4x4::Translation(Vector3(3.0f, 0.0f, 0.0f));
    services.GetGPUScene()->UpdateInstance(instIndex, inst);
    services.GetGPUScene()->FlushGPUBuffers();
    {
        rgStream.Frame->BeginFrame(frameIdx++);
        services.BeginWorldDrawFrame();
        services.Materials().FinalizeFrameBuffers();
        sceneAS->BeginFrame();

        bool hasPendingBlasBuilds = false;
        bool sceneChanged = false;
        uint64_t allocs = ~0ull;
        {
            const GameEngine::Memory::AllocationCountScope scope(
                GameEngine::Memory::CountWindow::ThisThread);
            EXPECT_TRUE(GIReferencePathTracerTestAccess::TickTlas(
                tracer, *rgStream.Frame, services, sceneAS->BlasBecameReadyThisFrame(),
                hasPendingBlasBuilds, sceneChanged));
            allocs = scope.Count();
        }
        EXPECT_FALSE(hasPendingBlasBuilds);
        EXPECT_TRUE(sceneChanged);
        EXPECT_TRUE(GraphHasPassNamed(*rgStream.Frame, "GIReference.ASBuild"));
        EXPECT_EQ(allocs, 0u);
    }
    {
        // Unchanged scene after unexecuted pass: must retry TLAS build.
        rgStream.Frame->BeginFrame(frameIdx++);
        services.BeginWorldDrawFrame();
        services.Materials().FinalizeFrameBuffers();
        sceneAS->BeginFrame();

        bool hasPendingBlasBuilds = false;
        bool sceneChanged = false;
        uint64_t allocs = ~0ull;
        {
            const GameEngine::Memory::AllocationCountScope scope(
                GameEngine::Memory::CountWindow::ThisThread);
            EXPECT_TRUE(GIReferencePathTracerTestAccess::TickTlas(
                tracer, *rgStream.Frame, services, sceneAS->BlasBecameReadyThisFrame(),
                hasPendingBlasBuilds, sceneChanged));
            allocs = scope.Count();
        }
        EXPECT_FALSE(hasPendingBlasBuilds);
        EXPECT_TRUE(GraphHasPassNamed(*rgStream.Frame, "GIReference.ASBuild"))
            << "unexecuted prior TLAS build must not confirm validity";
        EXPECT_EQ(allocs, 0u);

        rgStream.Frame->Execute();
        tracer.OnFrameSubmittedRG(*rgStream.Frame, rgStream.Frame->SubmissionToken());
        device->WaitForIdle();
    }
    {
        // Unchanged scene after executed pass: must confirm validity and skip ASBuild.
        rgStream.Frame->BeginFrame(frameIdx++);
        services.BeginWorldDrawFrame();
        services.Materials().FinalizeFrameBuffers();
        sceneAS->BeginFrame();

        bool hasPendingBlasBuilds = false;
        bool sceneChanged = false;
        uint64_t allocs = ~0ull;
        {
            const GameEngine::Memory::AllocationCountScope scope(
                GameEngine::Memory::CountWindow::ThisThread);
            EXPECT_TRUE(GIReferencePathTracerTestAccess::TickTlas(
                tracer, *rgStream.Frame, services, sceneAS->BlasBecameReadyThisFrame(),
                hasPendingBlasBuilds, sceneChanged));
            allocs = scope.Count();
        }
        EXPECT_FALSE(hasPendingBlasBuilds);
        EXPECT_FALSE(sceneChanged);
        EXPECT_FALSE(GraphHasPassNamed(*rgStream.Frame, "GIReference.ASBuild"))
            << "confirmed TLAS build with unchanged scene must skip ASBuild";
        EXPECT_EQ(allocs, 0u);
    }

    // Pending static BLAS build parity: registering a second mesh builds its BLAS via ASBuild,
    // confirms it on the next frame, and refreshes the TLAS.
    const GameEngine::Engine::Renderer::MeshGPUHandle secondMeshHandle =
        services.GetMeshGPURegistry().RegisterSubmesh(
            {GameEngine::GUID::Generate(), 0u}, MakeCompactableGridMesh(2u, 2.0f, 1.0f), false);
    const auto* secondMeshEntry = services.GetMeshGPURegistry().Find(secondMeshHandle);
    ASSERT_NE(secondMeshEntry, nullptr);
    const GPUInstance secondInst =
        MakeIdentityInstance(secondMeshEntry->gpuMeshIndex, material->GetGpuSceneMaterialIndex(), 0u);
    services.GetGPUScene()->AddInstance(secondInst);
    services.GetGPUScene()->FlushGPUBuffers();

    {
        rgStream.Frame->BeginFrame(frameIdx++);
        services.BeginWorldDrawFrame();
        services.Materials().FinalizeFrameBuffers();
        sceneAS->BeginFrame();
        bool hasPendingBlasBuilds = false;
        bool sceneChanged = false;
        EXPECT_TRUE(GIReferencePathTracerTestAccess::TickTlas(
            tracer, *rgStream.Frame, services, sceneAS->BlasBecameReadyThisFrame(),
            hasPendingBlasBuilds, sceneChanged));
        EXPECT_TRUE(hasPendingBlasBuilds);
        EXPECT_TRUE(GraphHasPassNamed(*rgStream.Frame, "GIReference.ASBuild"));
        rgStream.Frame->Execute();
        tracer.OnFrameSubmittedRG(*rgStream.Frame, rgStream.Frame->SubmissionToken());
        device->WaitForIdle();
    }
    {
        rgStream.Frame->BeginFrame(frameIdx++);
        services.BeginWorldDrawFrame();
        services.Materials().FinalizeFrameBuffers();
        sceneAS->BeginFrame();
        ASSERT_TRUE(sceneAS->IsBlasReady(secondMeshEntry->gpuMeshIndex));
        bool hasPendingBlasBuilds = false;
        bool sceneChanged = false;
        EXPECT_TRUE(GIReferencePathTracerTestAccess::TickTlas(
            tracer, *rgStream.Frame, services, sceneAS->BlasBecameReadyThisFrame(),
            hasPendingBlasBuilds, sceneChanged));
        EXPECT_FALSE(hasPendingBlasBuilds);
        EXPECT_TRUE(sceneChanged);
        EXPECT_TRUE(GraphHasPassNamed(*rgStream.Frame, "GIReference.ASBuild"));
        rgStream.Frame->Execute();
        tracer.OnFrameSubmittedRG(*rgStream.Frame, rgStream.Frame->SubmissionToken());
        device->WaitForIdle();
    }

    // Verify buffer-reusing CollectPendingBuilds overload preserves caller storage and makes no heap allocation when idle.
    {
        std::vector<SceneAccelerationStructureService::PendingBlasBuild> scratch;
        scratch.reserve(4u);
        const auto* reservedData = scratch.data();
        std::shared_ptr<SceneAccelerationStructureService::BuildConfirmToken> token;
        uint64_t collectAllocs = ~0ull;
        {
            const GameEngine::Memory::AllocationCountScope scope(
                GameEngine::Memory::CountWindow::ThisThread);
            sceneAS->CollectPendingBuilds(scratch, token);
            collectAllocs = scope.Count();
        }
        EXPECT_EQ(collectAllocs, 0u);
        EXPECT_TRUE(scratch.empty());
        EXPECT_EQ(token, nullptr);
        EXPECT_EQ(scratch.data(), reservedData);
    }

    // Teardown safety: stopping the session while an unexecuted ASBuild pass is still queued
    // in RGFrame must discard cleanly and allow restarting a session.
    inst.transform = Matrix4x4::Translation(Vector3(4.0f, 0.0f, 0.0f));
    services.GetGPUScene()->UpdateInstance(instIndex, inst);
    services.GetGPUScene()->FlushGPUBuffers();
    {
        rgStream.Frame->BeginFrame(frameIdx++);
        services.BeginWorldDrawFrame();
        services.Materials().FinalizeFrameBuffers();
        sceneAS->BeginFrame();
        bool hasPendingBlasBuilds = false;
        bool sceneChanged = false;
        EXPECT_TRUE(GIReferencePathTracerTestAccess::TickTlas(
            tracer, *rgStream.Frame, services, sceneAS->BlasBecameReadyThisFrame(),
            hasPendingBlasBuilds, sceneChanged));
        EXPECT_TRUE(GraphHasPassNamed(*rgStream.Frame, "GIReference.ASBuild"));
    }
    tracer.StopSession();
    rgStream.Frame->DiscardRecordedPasses();
    EXPECT_TRUE(tracer.StartSession(config));
}

namespace
{

using HeightEvalFn = float (*)(float, float);
using ColorEvalFn = ColorLinear (*)(float, float);

float OutdoorRidgeValleyHeight(float x, float z)
{
    const float baseFloor = 2.0f + 0.5f * std::sin(x * 0.05f) * std::cos(z * 0.04f);
    const float westRidge = 20.0f * std::exp(-((x + 24.0f) * (x + 24.0f)) / 128.0f);
    const float eastRidge =
        16.0f * std::exp(-((x - 28.0f) * (x - 28.0f)) / 180.0f) * (0.75f + 0.25f * std::cos(z * 0.07f));
    const float farHill = 14.0f * std::exp(-((z - 72.0f) * (z - 72.0f)) / 250.0f);
    return baseFloor + westRidge + eastRidge + farHill;
}

ColorLinear OutdoorRidgeValleyColor(float x, float z)
{
    const float r = x > 0.0f ? 0.42f : 0.24f;
    const float g = z > 0.0f ? 0.50f : 0.36f;
    return ColorLinear(r, g, 0.20f, 1.0f);
}

float WestShadowRidgeHeight(float x, float /*z*/)
{
    return 14.0f * std::exp(-((x + 12.0f) * (x + 12.0f)) / 18.0f);
}

ColorLinear NeutralGrayTerrainColor(float /*x*/, float /*z*/)
{
    return ColorLinear(0.75f, 0.75f, 0.75f, 1.0f);
}

float FlatZeroTerrainHeight(float /*x*/, float /*z*/)
{
    return 0.0f;
}

ColorLinear BrightGreenTerrainColor(float /*x*/, float /*z*/)
{
    return ColorLinear(0.05f, 0.90f, 0.05f, 1.0f);
}

float DualValleyWallsHeight(float x, float /*z*/)
{
    const float leftWall = 24.0f * std::exp(-((x + 10.0f) * (x + 10.0f)) / 16.0f);
    const float rightWall = 24.0f * std::exp(-((x - 10.0f) * (x - 10.0f)) / 16.0f);
    return leftWall + rightWall;
}

struct CpuTerrainRayHit
{
    bool Hit = false;
    float HitT = 0.0f;
};

CpuTerrainRayHit DenseCpuTerrainMarch(HeightEvalFn heightFn,
                                      const GameEngine::CBTTerrain::PlanarTerrainBounds& bounds,
                                      const Vector3& origin, const Vector3& dir, float tMin, float tMax,
                                      float stepSize)
{
    const float minX = static_cast<float>(bounds.TerrainX);
    const float maxX = minX + bounds.CasterSizeX;
    const float minZ = static_cast<float>(bounds.TerrainZ);
    const float maxZ = minZ + bounds.CasterSizeZ;
    float prevT = tMin;
    bool prevValid = false;
    float prevDiff = 0.0f;
    for (float t = tMin; t <= tMax; t += stepSize)
    {
        const float px = origin.x + dir.x * t;
        const float py = origin.y + dir.y * t;
        const float pz = origin.z + dir.z * t;
        if (px < minX || px > maxX || pz < minZ || pz > maxZ)
        {
            prevValid = false;
            prevT = t;
            continue;
        }
        const float diff = heightFn(px, pz) - py;
        if (diff >= 0.0f)
        {
            if (prevValid && prevDiff < 0.0f)
            {
                float lo = prevT;
                float hi = t;
                for (int iter = 0; iter < 8; ++iter)
                {
                    const float mid = 0.5f * (lo + hi);
                    const float mx = origin.x + dir.x * mid;
                    const float my = origin.y + dir.y * mid;
                    const float mz = origin.z + dir.z * mid;
                    if (heightFn(mx, mz) - my >= 0.0f)
                        hi = mid;
                    else
                        lo = mid;
                }
                return {true, 0.5f * (lo + hi)};
            }
            return {true, t};
        }
        prevValid = true;
        prevDiff = diff;
        prevT = t;
    }
    return {false, tMax};
}

void ComputeCameraRayAtPixelCenter(const CameraData& camera, uint32_t x, uint32_t y, uint32_t width,
                                   uint32_t height, Vector3& outOrigin, Vector3& outDir)
{
    const Matrix4x4& viewSource =
        (camera.view != Matrix4x4(glm::mat4(0.0f))) ? camera.view : camera.viewRel;
    const glm::dmat4 viewRot(glm::dmat3(glm::dmat4(viewSource.GetGLM())));
    const glm::dmat4 projD(camera.proj.GetGLM());
    const glm::dmat4 invCamRel = glm::inverse(projD * viewRot);
    const double u = (static_cast<double>(x) + 0.5) / static_cast<double>(width);
    const double v = (static_cast<double>(y) + 0.5) / static_cast<double>(height);
    const double ndcX = u * 2.0 - 1.0;
    const double ndcY = 1.0 - v * 2.0;
    const glm::dvec4 nearClip = invCamRel * glm::dvec4(ndcX, ndcY, 1.0, 1.0);
    const glm::dvec4 midClip = invCamRel * glm::dvec4(ndcX, ndcY, 0.5, 1.0);
    const double nearW = std::max(std::fabs(nearClip.w), 1.0e-7);
    const double midW = std::max(std::fabs(midClip.w), 1.0e-7);
    const glm::dvec3 pNearRel(nearClip.x / nearW, nearClip.y / nearW, nearClip.z / nearW);
    const glm::dvec3 pMidRel(midClip.x / midW, midClip.y / midW, midClip.z / midW);
    const glm::dvec3 dirD = glm::normalize(pMidRel - pNearRel);
    outDir = Vector3(static_cast<float>(dirD.x), static_cast<float>(dirD.y), static_cast<float>(dirD.z));
    const Vector3 eyeF(camera.cameraPos.x, camera.cameraPos.y, camera.cameraPos.z);
    outOrigin = camera.cameraPos.w > 0.5f
                    ? (eyeF + Vector3(static_cast<float>(pNearRel.x), static_cast<float>(pNearRel.y),
                                      static_cast<float>(pNearRel.z)))
                    : eyeF;
}

float ClipmapTexelSizeAtPoint(const GameEngine::CBTTerrain::GITerrainClipmapGPUParams& params, float x,
                              float z)
{
    const uint32_t count = std::min(params.LevelCount, GameEngine::CBTTerrain::kGITerrainClipmapLevels);
    for (uint32_t lv = 0u; lv < count; ++lv)
    {
        const Vector4& o = params.LevelOriginRelXZTexel[lv];
        const float span = static_cast<float>(GameEngine::CBTTerrain::kGITerrainClipmapRes - 1u) * o.z;
        if (x >= o.x && x <= o.x + span && z >= o.y && z <= o.y + span)
            return o.z;
    }
    return 1.0f;
}

struct UploadedTerrainClipmap
{
    TextureHandle BaseTex{};
    TextureHandle MinMaxTex{};
    SamplerHandle PointSampler{};
    GameEngine::CBTTerrain::GITerrainClipmapGPUParams Params{};
    std::array<std::vector<GameEngine::CBTTerrain::GITerrainClipmapTexel>,
               GameEngine::CBTTerrain::kGITerrainClipmapLevels>
        BaseCpu{};
    std::array<std::array<std::vector<Vector2>, GameEngine::CBTTerrain::kGITerrainClipmapMinMaxMips>,
               GameEngine::CBTTerrain::kGITerrainClipmapLevels>
        MinMaxCpu{};
};

const UploadedTerrainClipmap* gTerrainMarchCpuClipmap = nullptr;

namespace MarchShader
{
using GameEngine::GlslShim::abs;
using GameEngine::GlslShim::clamp;
using GameEngine::GlslShim::dot;
using GameEngine::GlslShim::floatBitsToUint;
using GameEngine::GlslShim::floor;
using GameEngine::GlslShim::max;
using GameEngine::GlslShim::min;
using GameEngine::GlslShim::mix;
using GameEngine::GlslShim::normalize;
using GameEngine::GlslShim::sqrt;
using GameEngine::GlslShim::uint;
using GameEngine::GlslShim::uintBitsToFloat;
using GameEngine::GlslShim::unpackUnorm4x8;
using GameEngine::GlslShim::uvec2;
using GameEngine::GlslShim::vec2;
using GameEngine::GlslShim::vec3;
using GameEngine::GlslShim::vec4;

uvec2 GE_GIClipmapFetchBase(int level, int sx, int sz)
{
    const GameEngine::CBTTerrain::GITerrainClipmapTexel t =
        gTerrainMarchCpuClipmap->BaseCpu[static_cast<size_t>(level)]
                                        [static_cast<size_t>(sz) *
                                             GameEngine::CBTTerrain::kGITerrainClipmapRes +
                                         static_cast<size_t>(sx)];
    return {t.HeightBits, t.ColorAndValid};
}

vec2 GE_GIClipmapFetchMinMax(int level, int mip, int mx, int mz)
{
    const uint32_t dim =
        std::max(GameEngine::CBTTerrain::kGITerrainClipmapMinMaxRes >> static_cast<uint32_t>(mip), 1u);
    const Vector2 v = gTerrainMarchCpuClipmap->MinMaxCpu[static_cast<size_t>(level)]
                                                        [static_cast<size_t>(mip)]
                                                        [static_cast<size_t>(mz) * dim +
                                                         static_cast<size_t>(mx)];
    return {v.x, v.y};
}

#include "GITerrainMarchExtracted.h"
}  // namespace MarchShader

MarchShader::GE_GITerrainClipmapDesc MakeMarchShaderDesc(
    const GameEngine::CBTTerrain::GITerrainClipmapGPUParams& params, int maxSteps)
{
    MarchShader::GE_GITerrainClipmapDesc d{};
    d.LevelCount = static_cast<int>(params.LevelCount);
    d.MaxMarchSteps = maxSteps;
    for (uint32_t i = 0u; i < GameEngine::CBTTerrain::kGITerrainClipmapLevels; ++i)
    {
        const Vector4& v = params.LevelOriginRelXZTexel[i];
        d.LevelOriginRelXZTexel[i] = {v.x, v.y, v.z, v.w};
        d.LevelStorageOriginX[i] = params.LevelStorageOrigin[i].OriginX;
        d.LevelStorageOriginZ[i] = params.LevelStorageOrigin[i].OriginZ;
    }
    d.CurvatureParams = {params.CurvatureParams.x, params.CurvatureParams.y,
                         params.CurvatureParams.z, params.CurvatureParams.w};
    d.TangentRight = {params.TangentRight.x, params.TangentRight.y, params.TangentRight.z,
                      params.TangentRight.w};
    d.TangentUp = {params.TangentUp.x, params.TangentUp.y, params.TangentUp.z, params.TangentUp.w};
    d.TangentForward = {params.TangentForward.x, params.TangentForward.y, params.TangentForward.z,
                        params.TangentForward.w};
    return d;
}

UploadedTerrainClipmap UploadSyntheticTerrainClipmap(
    IDevice& device, std::vector<TextureHandle>& ownedTextures,
    std::vector<SamplerHandle>& ownedSamplers, HeightEvalFn heightFn, ColorEvalFn colorFn,
    const GameEngine::CBTTerrain::PlanarTerrainBounds& bounds, double centerX, double centerZ)
{
    using namespace GameEngine::CBTTerrain;
    UploadedTerrainClipmap out{};

    out.PointSampler = device.CreateSampler(SamplerDesc::PointClamp("GIReference.Test.ClipmapPoint"));
    EXPECT_TRUE(out.PointSampler.IsValid());
    if (!out.PointSampler.IsValid())
        return out;
    ownedSamplers.push_back(out.PointSampler);

    std::array<GITerrainClipmapLevelState, kGITerrainClipmapLevels> states{};
    const GITerrainClipmapUpdatePlan plan = PlanGITerrainClipmapUpdate(
        states, centerX, centerZ, bounds, GITerrainClipmapDirtyUV{}, /*forceFullRebuild=*/true,
        kGITerrainClipmapBaseTexelSize);
    out.Params = BuildGITerrainClipmapGPUParams(states, 0.0, 0.0, kGITerrainClipmapBaseTexelSize);

    constexpr size_t kBaseTexelsPerLayer =
        static_cast<size_t>(kGITerrainClipmapRes) * static_cast<size_t>(kGITerrainClipmapRes);
    std::array<std::vector<GITerrainClipmapTexel>, kGITerrainClipmapLevels> baseCpu;
    for (uint32_t lv = 0u; lv < kGITerrainClipmapLevels; ++lv)
        baseCpu[lv].assign(kBaseTexelsPerLayer, GITerrainClipmapTexel{});

    for (const GITerrainClipmapBakeRect& rect : plan.Rects)
    {
        for (uint32_t lz = 0u; lz < rect.Height; ++lz)
        {
            for (uint32_t lx = 0u; lx < rect.Width; ++lx)
            {
                const uint32_t sx = (rect.StorageOriginX + lx) & kGITerrainClipmapResMask;
                const uint32_t sz = (rect.StorageOriginZ + lz) & kGITerrainClipmapResMask;
                const float localX = rect.TerrainLocalOriginX + static_cast<float>(lx) * rect.TexelSize;
                const float localZ = rect.TerrainLocalOriginZ + static_cast<float>(lz) * rect.TexelSize;
                const float eps = std::max(1e-4f * rect.TexelSize, 1e-4f);
                const bool valid = localX >= -eps && localX <= bounds.CasterSizeX + eps &&
                                   localZ >= -eps && localZ <= bounds.CasterSizeZ + eps;
                float h = 0.0f;
                ColorLinear col(0.0f, 0.0f, 0.0f, 1.0f);
                if (valid)
                {
                    const float wx = static_cast<float>(bounds.TerrainX) + localX;
                    const float wz = static_cast<float>(bounds.TerrainZ) + localZ;
                    h = heightFn(wx, wz);
                    col = colorFn(wx, wz);
                }
                baseCpu[rect.Level][static_cast<size_t>(sz) * kGITerrainClipmapRes + sx] =
                    PackGITerrainClipmapTexel(h, col, valid);
            }
        }
    }

    // Build conservative 8-mip min/max pyramid matching gi_terrain_clipmap_minmax.comp.
    std::array<std::array<std::vector<Vector2>, kGITerrainClipmapMinMaxMips>, kGITerrainClipmapLevels>
        minMaxCpu;
    for (uint32_t lv = 0u; lv < kGITerrainClipmapLevels; ++lv)
    {
        minMaxCpu[lv][0].assign(
            static_cast<size_t>(kGITerrainClipmapMinMaxRes) * kGITerrainClipmapMinMaxRes,
            Vector2(kGITerrainClipmapInvalidMinH, kGITerrainClipmapInvalidMaxH));
        for (uint32_t y = 0u; y < kGITerrainClipmapMinMaxRes; ++y)
        {
            for (uint32_t x = 0u; x < kGITerrainClipmapMinMaxRes; ++x)
            {
                float minH = kGITerrainClipmapInvalidMinH;
                float maxH = kGITerrainClipmapInvalidMaxH;
                for (uint32_t dz = 0u; dz < 3u; ++dz)
                {
                    for (uint32_t dx = 0u; dx < 3u; ++dx)
                    {
                        const uint32_t sx = (x * 2u + dx) & kGITerrainClipmapResMask;
                        const uint32_t sz = (y * 2u + dz) & kGITerrainClipmapResMask;
                        float h = 0.0f;
                        ColorLinear col{};
                        bool valid = false;
                        UnpackGITerrainClipmapTexel(
                            baseCpu[lv][static_cast<size_t>(sz) * kGITerrainClipmapRes + sx], h, col,
                            valid);
                        if (valid)
                        {
                            minH = std::min(minH, h);
                            maxH = std::max(maxH, h);
                        }
                    }
                }
                minMaxCpu[lv][0][static_cast<size_t>(y) * kGITerrainClipmapMinMaxRes + x] =
                    Vector2(minH, maxH);
            }
        }
        for (uint32_t mip = 1u; mip < kGITerrainClipmapMinMaxMips; ++mip)
        {
            const uint32_t srcDim = std::max(kGITerrainClipmapMinMaxRes >> (mip - 1u), 1u);
            const uint32_t dstDim = std::max(kGITerrainClipmapMinMaxRes >> mip, 1u);
            minMaxCpu[lv][mip].assign(static_cast<size_t>(dstDim) * dstDim,
                                      Vector2(kGITerrainClipmapInvalidMinH, kGITerrainClipmapInvalidMaxH));
            for (uint32_t y = 0u; y < dstDim; ++y)
            {
                for (uint32_t x = 0u; x < dstDim; ++x)
                {
                    float minH = kGITerrainClipmapInvalidMinH;
                    float maxH = kGITerrainClipmapInvalidMaxH;
                    for (uint32_t dz = 0u; dz < 2u; ++dz)
                    {
                        for (uint32_t dx = 0u; dx < 2u; ++dx)
                        {
                            const Vector2 c = minMaxCpu[lv][mip - 1u][static_cast<size_t>(y * 2u + dz) *
                                                                          srcDim +
                                                                      (x * 2u + dx)];
                            if (c.x <= c.y)
                            {
                                minH = std::min(minH, c.x);
                                maxH = std::max(maxH, c.y);
                            }
                        }
                    }
                    minMaxCpu[lv][mip][static_cast<size_t>(y) * dstDim + x] = Vector2(minH, maxH);
                }
            }
        }
    }

    TextureDesc baseDesc{};
    baseDesc.width = kGITerrainClipmapRes;
    baseDesc.height = kGITerrainClipmapRes;
    baseDesc.depth = 1u;
    baseDesc.mipLevels = 1u;
    baseDesc.arrayLayers = kGITerrainClipmapLevels;
    baseDesc.sampleCount = 1u;
    baseDesc.format = static_cast<uint32_t>(TextureFormat::R32G32_UINT);
    baseDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
    baseDesc.flags = TextureCreateFlags::ForceArrayView;
    baseDesc.debugName = "GIReference.Test.ClipmapBase";
    out.BaseTex = device.CreateTexture(baseDesc);
    EXPECT_TRUE(out.BaseTex.IsValid());
    if (!out.BaseTex.IsValid())
        return out;
    ownedTextures.push_back(out.BaseTex);

    TextureDesc mmDesc{};
    mmDesc.width = kGITerrainClipmapMinMaxRes;
    mmDesc.height = kGITerrainClipmapMinMaxRes;
    mmDesc.depth = 1u;
    mmDesc.mipLevels = kGITerrainClipmapMinMaxMips;
    mmDesc.arrayLayers = kGITerrainClipmapLevels;
    mmDesc.sampleCount = 1u;
    mmDesc.format = static_cast<uint32_t>(TextureFormat::R32G32_FLOAT);
    mmDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
    mmDesc.flags = TextureCreateFlags::ForceArrayView;
    mmDesc.debugName = "GIReference.Test.ClipmapMinMax";
    out.MinMaxTex = device.CreateTexture(mmDesc);
    EXPECT_TRUE(out.MinMaxTex.IsValid());
    if (!out.MinMaxTex.IsValid())
        return out;
    ownedTextures.push_back(out.MinMaxTex);

    const size_t totalBytes = static_cast<size_t>(GITerrainClipmapTotalBytes());
    std::vector<uint8_t> stagingBytes(totalBytes, 0u);
    size_t writeOffset = 0u;
    std::array<size_t, kGITerrainClipmapLevels> baseOffsets{};
    for (uint32_t lv = 0u; lv < kGITerrainClipmapLevels; ++lv)
    {
        baseOffsets[lv] = writeOffset;
        const size_t layerBytes = baseCpu[lv].size() * sizeof(GITerrainClipmapTexel);
        std::memcpy(stagingBytes.data() + writeOffset, baseCpu[lv].data(), layerBytes);
        writeOffset += layerBytes;
    }
    std::array<std::array<size_t, kGITerrainClipmapMinMaxMips>, kGITerrainClipmapLevels> mmOffsets{};
    for (uint32_t lv = 0u; lv < kGITerrainClipmapLevels; ++lv)
    {
        for (uint32_t mip = 0u; mip < kGITerrainClipmapMinMaxMips; ++mip)
        {
            mmOffsets[lv][mip] = writeOffset;
            const size_t subBytes = minMaxCpu[lv][mip].size() * sizeof(Vector2);
            std::memcpy(stagingBytes.data() + writeOffset, minMaxCpu[lv][mip].data(), subBytes);
            writeOffset += subBytes;
        }
    }

    BufferDesc stageDesc{};
    stageDesc.size = totalBytes;
    stageDesc.usage = static_cast<uint32_t>(BufferUsage::TransferSrc | BufferUsage::TransferDst);
    stageDesc.memoryUsage = BufferMemoryUsage::Upload;
    stageDesc.debugName = "GIReference.Test.ClipmapStage";
    const BufferHandle stageBuf = device.CreateBuffer(stageDesc);
    EXPECT_TRUE(stageBuf.IsValid());
    if (!stageBuf.IsValid())
        return out;
    device.UpdateBuffer(stageBuf, 0u, totalBytes, stagingBytes.data());

    auto cmd = device.CreateCommandList(IDevice::QueueType::Graphics);
    cmd->Begin();
    cmd->Barrier(ResourceBarrier::CreateTextureBarrier(
        out.BaseTex, ResourceState::Undefined, ResourceState::CopyDest, 0u, 1u, 0u,
        kGITerrainClipmapLevels));
    cmd->Barrier(ResourceBarrier::CreateTextureBarrier(
        out.MinMaxTex, ResourceState::Undefined, ResourceState::CopyDest, 0u,
        kGITerrainClipmapMinMaxMips, 0u, kGITerrainClipmapLevels));
    for (uint32_t lv = 0u; lv < kGITerrainClipmapLevels; ++lv)
    {
        cmd->CopyBufferToTextureSubresource(stageBuf, out.BaseTex, 0u, lv, kGITerrainClipmapRes,
                                            kGITerrainClipmapRes, baseOffsets[lv],
                                            static_cast<size_t>(kGITerrainClipmapRes) * 8u, 1u, 0u, 0u,
                                            0u, ResourceState::CopyDest);
        for (uint32_t mip = 0u; mip < kGITerrainClipmapMinMaxMips; ++mip)
        {
            const uint32_t dim = std::max(kGITerrainClipmapMinMaxRes >> mip, 1u);
            cmd->CopyBufferToTextureSubresource(stageBuf, out.MinMaxTex, mip, lv, dim, dim,
                                                mmOffsets[lv][mip], static_cast<size_t>(dim) * 8u, 1u,
                                                0u, 0u, 0u, ResourceState::CopyDest);
        }
    }
    cmd->Barrier(ResourceBarrier::CreateTextureBarrier(
        out.BaseTex, ResourceState::CopyDest, ResourceState::ShaderResource, 0u, 1u, 0u,
        kGITerrainClipmapLevels));
    cmd->Barrier(ResourceBarrier::CreateTextureBarrier(
        out.MinMaxTex, ResourceState::CopyDest, ResourceState::ShaderResource, 0u,
        kGITerrainClipmapMinMaxMips, 0u, kGITerrainClipmapLevels));
    cmd->End();
    device.ExecuteCommandLists({cmd.get()});
    device.WaitForIdle();
    device.DestroyBuffer(stageBuf);
    out.BaseCpu = std::move(baseCpu);
    out.MinMaxCpu = std::move(minMaxCpu);
    return out;
}

CameraData MakeOutdoorPerspectiveCamera(const Vector3& eye, const Vector3& target, const Vector3& up,
                                        float fovYRadians, float aspect)
{
    CameraData camera{};
    const Matrix4x4 view = MakeLookAtLH(eye, target, up);
    const Matrix4x4 proj = MakePerspectiveLH_ZO_ReverseZ(fovYRadians, aspect, 0.25f, 2000.0f);
    camera.view = view;
    camera.proj = proj;
    camera.viewProj = proj * view;
    camera.viewRel = view;
    camera.viewProjRel = camera.viewProj;
    camera.cameraPos = Vector4(eye.x, eye.y, eye.z, 0.0f);
    GameEngine::Engine::Renderer::SetCameraEye(camera, GameEngine::Mathematics::WorldPosition(eye.x, eye.y, eye.z));
    return camera;
}

ExtractedLight MakeDirectionalSun(const Vector3& directionToGround, const ColorLinear& color,
                                  float intensity)
{
    ExtractedLight sun{};
    sun.type = GameEngine::Components::LightType::Directional;
    const float len = std::sqrt(directionToGround.x * directionToGround.x +
                                directionToGround.y * directionToGround.y +
                                directionToGround.z * directionToGround.z);
    sun.directionWS[0] = directionToGround.x / len;
    sun.directionWS[1] = directionToGround.y / len;
    sun.directionWS[2] = directionToGround.z / len;
    sun.color[0] = color.r;
    sun.color[1] = color.g;
    sun.color[2] = color.b;
    sun.intensity = intensity;
    return sun;
}

TextureHandle UploadRidgeHeightTextureForLiveSession(IDevice& device, uint32_t side)
{
    std::vector<float> heights(static_cast<size_t>(side) * side, 0.0f);
    for (uint32_t z = 0u; z < side; ++z)
    {
        for (uint32_t x = 0u; x < side; ++x)
        {
            const float dx = static_cast<float>(x) - static_cast<float>(side) * 0.5f;
            heights[static_cast<size_t>(z) * side + x] = 0.45f * std::exp(-0.5f * dx * dx / 64.0f);
        }
    }
    TextureDesc td{};
    td.width = side;
    td.height = side;
    td.depth = 1u;
    td.mipLevels = 1u;
    td.arrayLayers = 1u;
    td.sampleCount = 1u;
    td.format = static_cast<uint32_t>(TextureFormat::R32_FLOAT);
    td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
    td.debugName = "GIReference.LiveOutdoor.Height";
    const TextureHandle tex = device.CreateTexture(td);
    if (!tex.IsValid())
        return {};

    BufferDesc bd{};
    bd.size = heights.size() * sizeof(float);
    bd.usage = static_cast<uint32_t>(BufferUsage::TransferSrc | BufferUsage::TransferDst);
    bd.memoryUsage = BufferMemoryUsage::Upload;
    const BufferHandle staging = device.CreateBuffer(bd);
    device.UpdateBuffer(staging, 0u, bd.size, heights.data());

    auto cl = device.CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    const size_t rowPitch = static_cast<size_t>(side) * sizeof(float);
    cl->CopyBufferToTextureSubresource(staging, tex, 0u, 0u, side, side, 0u, rowPitch, 1u, 0u, 0u, 0u,
                                       ResourceState::Undefined);
    cl->Barrier(ResourceBarrier::CreateTextureBarrier(tex, ResourceState::CopyDest,
                                                      ResourceState::ShaderResource));
    cl->End();
    device.ExecuteCommandLists({cl.get()});
    device.WaitForIdle();
    device.DestroyBuffer(staging);
    return tex;
}

GameEngine::Engine::Renderer::Pipeline::RenderPipelineBlueprint MakeOutdoorTerrainBlueprint()
{
    using GameEngine::Engine::Renderer::Pipeline::RenderPipelineBlueprint;
    RenderPipelineBlueprint bp;
    bp.pipelineName = "GIReferenceOutdoorLive";
    RenderPipelineBlueprint::Pass uploadPass;
    uploadPass.id = "Upload";
    uploadPass.type = "TerrainUpload";
    uploadPass.enabled = true;
    uploadPass.perView = true;
    uploadPass.passJson = R"({"id":"Upload","type":"TerrainUpload"})";
    bp.passes.push_back(uploadPass);

    RenderPipelineBlueprint::Pass terrainPass;
    terrainPass.id = "Terrain";
    terrainPass.type = "CBTRender";
    terrainPass.enabled = true;
    terrainPass.perView = true;
    terrainPass.passJson = R"({"id":"Terrain","type":"CBTRender"})";
    bp.passes.push_back(terrainPass);

    RenderPipelineBlueprint::Pass worldPass;
    worldPass.id = "World";
    worldPass.type = "WorldRender";
    worldPass.enabled = true;
    worldPass.perView = true;
    worldPass.passJson = R"({"id":"World","type":"WorldRender"})";
    bp.passes.push_back(worldPass);

    bp.outputs.push_back({"FinalColor", "View.Resolve"});
    return bp;
}

void ShutdownValidatedDevice(IDevice* device)
{
    if (!device)
        return;
    AssertVulkanValidationClean(*device);
    device->Shutdown();
}

void DestroyTextureIfValid(IDevice* device, TextureHandle tex)
{
    if (device && tex.IsValid())
        device->DestroyTexture(tex);
}

uint32_t CountRGPassesWithPrefix(const GameEngine::Rendering::RenderGraph::RGFrame& frame,
                                 std::string_view prefix)
{
    const GameEngine::Rendering::RenderGraph::RGGraph& g = frame.Graph();
    uint32_t count = 0u;
    for (GameEngine::Rendering::RenderGraph::RGPassId i = 0u; i < g.PassCount(); ++i)
    {
        const std::string& passName = g.PassName(i);
        if (passName.size() >= prefix.size() && passName.compare(0u, prefix.size(), prefix) == 0)
            ++count;
    }
    return count;
}

}  // namespace

// Primary terrain hit distance over a non-trivial ridge/valley terrain must agree with an
// independent CPU height march within <= 1 texel.
TEST_F(GIReferencePathTracerGpuTest, OutdoorTerrainDepthParityWithinOneHeightTexel)
{
    GameEngine::CBTTerrain::PlanarTerrainBounds bounds{};
    bounds.TerrainX = -256.0;
    bounds.TerrainZ = -256.0;
    bounds.BaseY = 0.0;
    bounds.SizeX = 512.0f;
    bounds.SizeZ = 512.0f;
    bounds.CasterSizeX = 512.0f;
    bounds.CasterSizeZ = 512.0f;
    bounds.HeightScale = 64.0f;

    const Vector3 eye(0.0f, 38.0f, -50.0f);
    const UploadedTerrainClipmap clipmap = UploadSyntheticTerrainClipmap(
        *m_Device, m_Textures, m_Samplers, &OutdoorRidgeValleyHeight, &OutdoorRidgeValleyColor, bounds,
        static_cast<double>(eye.x), static_cast<double>(eye.z));
    ASSERT_TRUE(clipmap.BaseTex.IsValid() && clipmap.MinMaxTex.IsValid());

    // Place one out-of-frustum marker quad so TLAS has a valid instance while camera rays hit terrain.
    std::vector<PosUvVertexGpu> dummyVerts;
    std::vector<uint16_t> dummyIndices;
    AppendQuad(dummyVerts, dummyIndices, Vector3(0.0f, -500.0f, -500.0f), Vector3(1.0f, 0.0f, 0.0f),
               0.5f, Vector3(0.0f, 0.0f, 1.0f), 0.5f);
    const BuiltMesh dummyMesh = BuildMeshBlas(dummyVerts, dummyIndices, "TerrainParity.DummyMesh");
    ASSERT_NE(dummyMesh.BlasAddress, 0u);
    const BufferHandle meshGeomBuf = CreateUploadBuffer(
        &dummyMesh.GeomDesc, sizeof(dummyMesh.GeomDesc), static_cast<uint32_t>(BufferUsage::Storage),
        "TerrainParity.MeshGeom");
    const GPUInstance dummyInst = MakeIdentityInstance(0u, 0u, 0u);
    const BufferHandle instBuf = CreateUploadBuffer(
        &dummyInst, sizeof(dummyInst), static_cast<uint32_t>(BufferUsage::Storage), "TerrainParity.Inst");
    const TlasSlotHandle tlasSlot =
        BuildTlas({MakeIdentityTlasRow(0u, dummyMesh.BlasAddress)}, "TerrainParity.TLAS");
    ASSERT_TRUE(tlasSlot.IsValid());

    const MaterialDataRowGpu matRow = MakeMaterialRow(ColorLinear(0.5f, 0.5f, 0.5f, 1.0f),
                                                      ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), 0.0f);
    const BufferHandle matBuf = CreateUploadBuffer(
        &matRow, sizeof(matRow), static_cast<uint32_t>(BufferUsage::Storage), "TerrainParity.Mat");

    const std::vector<ExtractedLight> lights{
        MakeDirectionalSun(Vector3(0.4f, -0.8f, 0.3f), ColorLinear(1.0f, 0.96f, 0.9f, 1.0f), 4.0f)};
    std::vector<uint8_t> lightBytes;
    uint32_t lightCount = 0u;
    PackDDGIAnalyticLights(lights, lightBytes, lightCount);
    const BufferHandle lightBuf = CreateUploadBuffer(
        lightBytes.data(), lightBytes.size(), static_cast<uint32_t>(BufferUsage::Storage),
        "TerrainParity.Lights");

    const std::vector<uint8_t> white1x1{255u, 255u, 255u, 255u};
    const TextureHandle dummyAtlas = CreateMapAtlasArray(1u, 1u, white1x1, "TerrainParity.Atlas");
    const MaterialMapRowGpu opaqueRow{};
    const BufferHandle mapTableBuf = CreateUploadBuffer(
        &opaqueRow, sizeof(opaqueRow), static_cast<uint32_t>(BufferUsage::Storage),
        "TerrainParity.MapTable");

    const std::vector<GIReferenceAirPoint> airPoints{
        {Vector3(0.0f, 10.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), false}};
    std::vector<uint8_t> airInBytes;
    PackGIReferenceAirPoints(airPoints, airInBytes);
    const BufferHandle airInBuf = CreateUploadBuffer(
        airInBytes.data(), airInBytes.size(), static_cast<uint32_t>(BufferUsage::Storage),
        "TerrainParity.AirIn");
    const BufferHandle airAccumBuf = CreateReadbackBuffer(
        airPoints.size() * 4u * sizeof(float), static_cast<uint32_t>(BufferUsage::Storage),
        "TerrainParity.AirAccum");

    constexpr uint32_t kWidth = 32u;
    constexpr uint32_t kHeight = 32u;
    const TextureHandle accumTex = CreateAccumTarget(kWidth, kHeight, "TerrainParity.Accum");
    const CameraData camera = MakeOutdoorPerspectiveCamera(
        eye, Vector3(2.0f, 6.0f, 20.0f), Vector3(0.0f, 1.0f, 0.0f), 0.84f, 1.0f);

    GIReferenceDirectDispatchDesc desc{};
    desc.TlasSlot = tlasSlot;
    desc.InstanceBuffer = instBuf;
    desc.InstanceBufferBytes = sizeof(dummyInst);
    desc.MaterialBuffer = matBuf;
    desc.MaterialBufferBytes = sizeof(matRow);
    desc.LightBuffer = lightBuf;
    desc.LightBufferBytes = lightBytes.size();
    desc.LightCount = lightCount;
    desc.MeshGeometryBuffer = meshGeomBuf;
    desc.MeshGeometryBufferBytes = sizeof(dummyMesh.GeomDesc);
    desc.SkyCubeView = m_SkyCubeView;
    desc.SkySampler = m_Sampler;
    desc.MapAtlas = dummyAtlas;
    desc.MapSampler = m_Sampler;
    desc.MapTableBuffer = mapTableBuf;
    desc.MapTableBytes = sizeof(opaqueRow);
    desc.SkinnedRowMapBuffer = m_DummySkinnedRowMap;
    desc.SkinnedRowMapBytes = sizeof(uint32_t);
    desc.SkinnedGeomRowsBuffer = m_DummySkinnedRows;
    desc.SkinnedGeomRowsBytes = sizeof(SceneAccelerationStructureService::MeshGeometryDescGPU);
    desc.AccumTarget = accumTex;
    desc.AirPointInputBuffer = airInBuf;
    desc.AirPointInputBytes = airInBytes.size();
    desc.AirPointAccumBuffer = airAccumBuf;
    desc.AirPointAccumBytes = airPoints.size() * 4u * sizeof(float);
    desc.TerrainClipmap = clipmap.Params;
    desc.ClipmapBase = clipmap.BaseTex;
    desc.ClipmapMinMax = clipmap.MinMaxTex;
    desc.ClipmapPointSampler = clipmap.PointSampler;
    desc.Mode = GIReferenceMode::Full;
    desc.Width = kWidth;
    desc.Height = kHeight;
    desc.AirPointCount = 1u;
    desc.SampleBase = 0u;
    desc.SamplesPerDispatch = 4u;
    desc.MaxBounces = 4u;
    desc.RussianRouletteStartBounce = 2u;
    desc.SeedSalt = 101u;
    desc.SkyIntensityScale = 0.0f;
    desc.Camera = camera;
    ASSERT_TRUE(m_Kernel.Dispatch(desc));

    const std::vector<ColorLinear> pixels = ReadbackTextureRGBA32F(accumTex, kWidth, kHeight);
    ASSERT_EQ(pixels.size(), static_cast<size_t>(kWidth) * kHeight);

    uint32_t hitPixels = 0u;
    uint32_t mismatchCount = 0u;
    float maxErrTexels = 0.0f;
    double sumErrTexels = 0.0;
    float minDepth = 1.0e9f;
    float maxDepth = 0.0f;
    for (uint32_t y = 0u; y < kHeight; ++y)
    {
        for (uint32_t x = 0u; x < kWidth; ++x)
        {
            const ColorLinear& px = pixels[static_cast<size_t>(y) * kWidth + x];
            EXPECT_TRUE(std::isfinite(px.r) && std::isfinite(px.g) && std::isfinite(px.b) &&
                        std::isfinite(px.a));
            Vector3 rayOrigin{};
            Vector3 rayDir{};
            ComputeCameraRayAtPixelCenter(camera, x, y, kWidth, kHeight, rayOrigin, rayDir);
            const CpuTerrainRayHit cpuHit =
                DenseCpuTerrainMarch(&OutdoorRidgeValleyHeight, bounds, rayOrigin, rayDir, 1.0e-4f,
                                     500.0f, 1.0f / 64.0f);
            const float gpuHitT = px.a;
            const bool gpuHit = gpuHitT > 0.0f;
            if (cpuHit.Hit != gpuHit)
            {
                ++mismatchCount;
                continue;
            }
            if (!cpuHit.Hit)
                continue;

            const Vector3 hitPt = rayOrigin + rayDir * cpuHit.HitT;
            const float texelSize = ClipmapTexelSizeAtPoint(clipmap.Params, hitPt.x, hitPt.z);
            const float errTexels = std::fabs(gpuHitT - cpuHit.HitT) / texelSize;
            EXPECT_LE(errTexels, 1.0f) << "pixel (" << x << "," << y << ") gpuT=" << gpuHitT
                                       << " cpuT=" << cpuHit.HitT << " texel=" << texelSize;
            maxErrTexels = std::max(maxErrTexels, errTexels);
            sumErrTexels += static_cast<double>(errTexels);
            minDepth = std::min(minDepth, gpuHitT);
            maxDepth = std::max(maxDepth, gpuHitT);
            ++hitPixels;
        }
    }

    const double meanErrTexels = hitPixels > 0u ? (sumErrTexels / static_cast<double>(hitPixels)) : 0.0;
    RecordProperty("TerrainHitPixels", std::to_string(hitPixels));
    RecordProperty("MaxDepthErrorTexels", std::format("{:.4f}", maxErrTexels));
    RecordProperty("MeanDepthErrorTexels", std::format("{:.4f}", meanErrTexels));

    EXPECT_GT(hitPixels, 500u);
    EXPECT_EQ(mismatchCount, 0u);
    EXPECT_GT(maxDepth - minDepth, 30.0f) << "camera must span non-trivial ridge/valley depth range";
    EXPECT_LE(maxErrTexels, 1.0f);

    // Progressive continuation (sampleBase > 0) must preserve sampleBase == 0's un-jittered hit depth.
    desc.SampleBase = 4u;
    desc.SamplesPerDispatch = 4u;
    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const std::vector<ColorLinear> pixelsSecond = ReadbackTextureRGBA32F(accumTex, kWidth, kHeight);
    ASSERT_EQ(pixelsSecond.size(), pixels.size());
    for (size_t i = 0u; i < pixels.size(); ++i)
        EXPECT_FLOAT_EQ(pixelsSecond[i].a, pixels[i].a);

    // Step-cap distance parity: dispatch the same clipmap with MaxMarchSteps = 2 (SampleBase = 0)
    // and pin every negative alpha (-stopDist) against the CPU twin of the shipped march.
    constexpr uint32_t kStepCapMaxSteps = 2u;
    GIReferenceDirectDispatchDesc cappedDesc = desc;
    cappedDesc.TerrainClipmap.MaxMarchSteps = kStepCapMaxSteps;
    cappedDesc.SampleBase = 0u;
    cappedDesc.SamplesPerDispatch = 1u;
    ASSERT_TRUE(m_Kernel.Dispatch(cappedDesc));

    const std::vector<ColorLinear> cappedPixels = ReadbackTextureRGBA32F(accumTex, kWidth, kHeight);
    ASSERT_EQ(cappedPixels.size(), static_cast<size_t>(kWidth) * kHeight);

    gTerrainMarchCpuClipmap = &clipmap;
    const auto clearCpuClipmap = MakeScopeExit([]() { gTerrainMarchCpuClipmap = nullptr; });
    const MarchShader::GE_GITerrainClipmapDesc marchDesc =
        MakeMarchShaderDesc(cappedDesc.TerrainClipmap, static_cast<int>(kStepCapMaxSteps));

    uint32_t stepCapPixelCount = 0u;
    float maxStepCapDistErr = 0.0f;
    float minStepCapDist = 1.0e9f;
    float maxStepCapDist = 0.0f;
    for (uint32_t y = 0u; y < kHeight; ++y)
    {
        for (uint32_t x = 0u; x < kWidth; ++x)
        {
            const float alpha = cappedPixels[static_cast<size_t>(y) * kWidth + x].a;
            EXPECT_TRUE(std::isfinite(alpha));
            if (alpha >= 0.0f)
                continue;

            ++stepCapPixelCount;
            Vector3 rayOrigin{};
            Vector3 rayDir{};
            ComputeCameraRayAtPixelCenter(camera, x, y, kWidth, kHeight, rayOrigin, rayDir);
            const MarchShader::GE_GITerrainMarchHit twin = MarchShader::GE_GITerrainMarch(
                marchDesc, {rayOrigin.x, rayOrigin.y, rayOrigin.z},
                {rayDir.x, rayDir.y, rayDir.z}, 1.0e-4f, 1.0e5f);
            EXPECT_TRUE(twin.Hit) << "pixel (" << x << "," << y << ") alpha=" << alpha;
            EXPECT_TRUE(twin.StepCapHit) << "pixel (" << x << "," << y << ") alpha=" << alpha;
            const float gpuStopDist = -alpha;
            const float err = std::fabs(gpuStopDist - twin.HitT);
            const float tol = std::max(1.0e-4f, 1.0e-5f * twin.HitT);
            EXPECT_LE(err, tol) << "pixel (" << x << "," << y << ") alpha=" << alpha
                                << " gpuStopDist=" << gpuStopDist << " twinHitT=" << twin.HitT
                                << " err=" << err << " tol=" << tol;
            maxStepCapDistErr = std::max(maxStepCapDistErr, err);
            minStepCapDist = std::min(minStepCapDist, gpuStopDist);
            maxStepCapDist = std::max(maxStepCapDist, gpuStopDist);
        }
    }
    EXPECT_GT(stepCapPixelCount, 0u)
        << "MaxMarchSteps = 2 on the synthetic ridge/valley clipmap must produce step-capped pixels";
    RecordProperty("StepCapPixelCount", std::to_string(stepCapPixelCount));
    RecordProperty("MaxStepCapStopDistanceErrorMeters", std::format("{:.6f}", maxStepCapDistErr));
    RecordProperty("StepCapStopDistanceRangeMeters",
                   std::format("{:.6f}..{:.6f}", minStepCapDist, maxStepCapDist));
}

// Ridge casts a crisp shadow onto the valley floor, sunlit green terrain bounces onto an
// overhanging white panel and AirPoints, sunlit red wall bounces onto shadowed terrain, and valley
// ridges occlude sky irradiance at an AirPoint.
TEST_F(GIReferencePathTracerGpuTest, OutdoorTerrainShadowBounceAndAirPointIrradiance)
{
    GameEngine::CBTTerrain::PlanarTerrainBounds bounds{};
    bounds.TerrainX = -128.0;
    bounds.TerrainZ = -128.0;
    bounds.BaseY = 0.0;
    bounds.SizeX = 256.0f;
    bounds.SizeZ = 256.0f;
    bounds.CasterSizeX = 256.0f;
    bounds.CasterSizeZ = 256.0f;
    bounds.HeightScale = 32.0f;

    const std::vector<uint8_t> white1x1{255u, 255u, 255u, 255u};
    const TextureHandle dummyAtlas = CreateMapAtlasArray(1u, 1u, white1x1, "TerrainBounce.Atlas");
    const std::array<MaterialMapRowGpu, 2> mapRows{MaterialMapRowGpu{}, MaterialMapRowGpu{}};
    const BufferHandle mapTableBuf = CreateUploadBuffer(
        mapRows.data(), sizeof(mapRows), static_cast<uint32_t>(BufferUsage::Storage),
        "TerrainBounce.MapTable");

    // Part A: West ridge along x = -12 casts crisp shadow onto valley floor at x = +2 under low sun from -X.
    // Sunlit red vertical wall at x = +4 facing -X bounces red light onto the shadowed valley strip at x = +2.
    {
        const UploadedTerrainClipmap ridgeClip = UploadSyntheticTerrainClipmap(
            *m_Device, m_Textures, m_Samplers, &WestShadowRidgeHeight, &NeutralGrayTerrainColor,
            bounds, 0.0, 0.0);
        ASSERT_TRUE(ridgeClip.BaseTex.IsValid());

        std::vector<PosUvVertexGpu> wallVerts;
        std::vector<uint16_t> wallIndices;
        // Tall vertical wall at x = +4 spanning y in [0, 12], z in [-12, 12], normal = -X.
        AppendQuad(wallVerts, wallIndices, Vector3(4.0f, 6.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f),
                   12.0f, Vector3(0.0f, 1.0f, 0.0f), 6.0f);
        const BuiltMesh redWall = BuildMeshBlas(wallVerts, wallIndices, "TerrainBounce.RedWall");
        ASSERT_NE(redWall.BlasAddress, 0u);

        const BufferHandle meshGeomBuf = CreateUploadBuffer(
            &redWall.GeomDesc, sizeof(redWall.GeomDesc), static_cast<uint32_t>(BufferUsage::Storage),
            "TerrainBounce.WallGeom");
        const GPUInstance wallInst = MakeIdentityInstance(0u, 0u, 0u);
        const BufferHandle instBuf = CreateUploadBuffer(
            &wallInst, sizeof(wallInst), static_cast<uint32_t>(BufferUsage::Storage),
            "TerrainBounce.WallInst");
        const TlasSlotHandle tlasSlot =
            BuildTlas({MakeIdentityTlasRow(0u, redWall.BlasAddress)}, "TerrainBounce.WallTLAS");
        ASSERT_TRUE(tlasSlot.IsValid());

        const MaterialDataRowGpu redMat = MakeMaterialRow(
            ColorLinear(0.95f, 0.04f, 0.04f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), 0.0f);
        const BufferHandle matBuf = CreateUploadBuffer(
            &redMat, sizeof(redMat), static_cast<uint32_t>(BufferUsage::Storage),
            "TerrainBounce.RedMat");

        // Low sun from -X shines onto x=-30 and onto the red wall (top part clears the ridge), while
        // the 14 m ridge at x=-12 completely blocks direct sun at x=+2 (ridge top y=14 vs ray height 5.0).
        const std::vector<ExtractedLight> lights{
            MakeDirectionalSun(Vector3(1.0f, -0.35f, 0.0f), ColorLinear(1.0f, 1.0f, 1.0f, 1.0f), 16.0f)};
        std::vector<uint8_t> lightBytes;
        uint32_t lightCount = 0u;
        PackDDGIAnalyticLights(lights, lightBytes, lightCount);
        const BufferHandle lightBuf = CreateUploadBuffer(
            lightBytes.data(), lightBytes.size(), static_cast<uint32_t>(BufferUsage::Storage),
            "TerrainBounce.SunA");

        const std::vector<GIReferenceAirPoint> airPoints{
            {Vector3(0.0f, 2.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), false}};
        std::vector<uint8_t> airInBytes;
        PackGIReferenceAirPoints(airPoints, airInBytes);
        const BufferHandle airInBuf = CreateUploadBuffer(
            airInBytes.data(), airInBytes.size(), static_cast<uint32_t>(BufferUsage::Storage),
            "TerrainBounce.AirInA");
        const BufferHandle airAccumBuf = CreateReadbackBuffer(
            airPoints.size() * 4u * sizeof(float), static_cast<uint32_t>(BufferUsage::Storage),
            "TerrainBounce.AirAccumA");

        constexpr uint32_t kSide = 8u;
        const TextureHandle accumTex = CreateAccumTarget(kSide, kSide, "TerrainBounce.AccumA");

        GIReferenceDirectDispatchDesc desc{};
        desc.TlasSlot = tlasSlot;
        desc.InstanceBuffer = instBuf;
        desc.InstanceBufferBytes = sizeof(wallInst);
        desc.MaterialBuffer = matBuf;
        desc.MaterialBufferBytes = sizeof(redMat);
        desc.LightBuffer = lightBuf;
        desc.LightBufferBytes = lightBytes.size();
        desc.LightCount = lightCount;
        desc.MeshGeometryBuffer = meshGeomBuf;
        desc.MeshGeometryBufferBytes = sizeof(redWall.GeomDesc);
        desc.SkyCubeView = m_SkyCubeView;
        desc.SkySampler = m_Sampler;
        desc.MapAtlas = dummyAtlas;
        desc.MapSampler = m_Sampler;
        desc.MapTableBuffer = mapTableBuf;
        desc.MapTableBytes = sizeof(mapRows);
        desc.SkinnedRowMapBuffer = m_DummySkinnedRowMap;
        desc.SkinnedRowMapBytes = sizeof(uint32_t);
        desc.SkinnedGeomRowsBuffer = m_DummySkinnedRows;
        desc.SkinnedGeomRowsBytes = sizeof(SceneAccelerationStructureService::MeshGeometryDescGPU);
        desc.AccumTarget = accumTex;
        desc.AirPointInputBuffer = airInBuf;
        desc.AirPointInputBytes = airInBytes.size();
        desc.AirPointAccumBuffer = airAccumBuf;
        desc.AirPointAccumBytes = airPoints.size() * 4u * sizeof(float);
        desc.TerrainClipmap = ridgeClip.Params;
        desc.ClipmapBase = ridgeClip.BaseTex;
        desc.ClipmapMinMax = ridgeClip.MinMaxTex;
        desc.ClipmapPointSampler = ridgeClip.PointSampler;
        desc.Mode = GIReferenceMode::Full;
        desc.Width = kSide;
        desc.Height = kSide;
        desc.AirPointCount = 1u;
        desc.SampleBase = 0u;
        desc.SamplesPerDispatch = 64u;
        desc.MaxBounces = 4u;
        desc.RussianRouletteStartBounce = 2u;
        desc.SeedSalt = 201u;
        desc.SkyIntensityScale = 0.0f;

        // 1. Sunlit terrain at x = -30 (west of ridge).
        desc.Camera = MakeOutdoorPerspectiveCamera(
            Vector3(-30.0f, 8.0f, 0.0f), Vector3(-30.0f, 0.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f),
            0.2f, 1.0f);
        ASSERT_TRUE(m_Kernel.Dispatch(desc));
        const std::vector<ColorLinear> sunlitPixels = ReadbackTextureRGBA32F(accumTex, kSide, kSide);
        double sunlitMean = 0.0;
        for (const ColorLinear& p : sunlitPixels)
            sunlitMean += static_cast<double>(p.g);
        sunlitMean /= static_cast<double>(sunlitPixels.size());
        EXPECT_GT(sunlitMean, 1.0) << "unoccluded west terrain must receive full direct sun";

        // 2. Shadowed valley strip at x = +2 (east of ridge, beside the sunlit red wall at x = +4).
        desc.Camera = MakeOutdoorPerspectiveCamera(
            Vector3(2.0f, 8.0f, 0.0f), Vector3(2.0f, 0.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f),
            0.2f, 1.0f);
        ASSERT_TRUE(m_Kernel.Dispatch(desc));
        const std::vector<ColorLinear> shadowPixels = ReadbackTextureRGBA32F(accumTex, kSide, kSide);
        double shadowRed = 0.0;
        double shadowGreen = 0.0;
        double shadowBlue = 0.0;
        for (const ColorLinear& p : shadowPixels)
        {
            shadowRed += static_cast<double>(p.r);
            shadowGreen += static_cast<double>(p.g);
            shadowBlue += static_cast<double>(p.b);
        }
        const double invN = 1.0 / static_cast<double>(shadowPixels.size());
        shadowRed *= invN;
        shadowGreen *= invN;
        shadowBlue *= invN;
        EXPECT_LT(shadowGreen, sunlitMean * 0.12)
            << "ridge must cast a crisp shadow onto the valley floor (green channel lacks direct sun)";
        EXPECT_GT(shadowRed, 0.04) << "sunlit red wall must bounce red light onto shadowed terrain";
        EXPECT_GT(shadowRed, shadowGreen * 3.0)
            << "shadowed terrain strip beside sunlit red wall must pick up red bounce";
        EXPECT_GT(shadowRed, shadowBlue * 3.0);

        // 3. IndirectDiffuse mode on the same shadowed terrain strip picks up red wall irradiance.
        desc.Mode = GIReferenceMode::IndirectDiffuse;
        ASSERT_TRUE(m_Kernel.Dispatch(desc));
        const std::vector<ColorLinear> indirectPixels = ReadbackTextureRGBA32F(accumTex, kSide, kSide);
        double indRed = 0.0;
        double indGreen = 0.0;
        for (const ColorLinear& p : indirectPixels)
        {
            indRed += static_cast<double>(p.r);
            indGreen += static_cast<double>(p.g);
        }
        indRed *= invN;
        indGreen *= invN;
        EXPECT_GT(indRed, 0.15) << "IndirectDiffuse on terrain must pick up red wall bounce";
        EXPECT_GT(indRed, indGreen * 3.0);
    }

    // Part B: Sunlit bright-green terrain bounces green light onto an overhanging white diffuse panel
    // (facing -Y, shadowed from the overhead sun) AND into outdoor AirPoints.
    {
        const UploadedTerrainClipmap greenClip = UploadSyntheticTerrainClipmap(
            *m_Device, m_Textures, m_Samplers, &FlatZeroTerrainHeight, &BrightGreenTerrainColor,
            bounds, 0.0, 0.0);
        ASSERT_TRUE(greenClip.BaseTex.IsValid());

        std::vector<PosUvVertexGpu> panelVerts;
        std::vector<uint16_t> panelIndices;
        // Overhanging panel at y = 3.0 spanning [-3, 3]^2, front normal = -Y (facing the terrain).
        AppendQuad(panelVerts, panelIndices, Vector3(0.0f, 3.0f, 0.0f), Vector3(1.0f, 0.0f, 0.0f),
                   3.0f, Vector3(0.0f, 0.0f, 1.0f), 3.0f);
        const BuiltMesh panelMesh = BuildMeshBlas(panelVerts, panelIndices, "TerrainBounce.WhitePanel");
        ASSERT_NE(panelMesh.BlasAddress, 0u);

        const BufferHandle meshGeomBuf = CreateUploadBuffer(
            &panelMesh.GeomDesc, sizeof(panelMesh.GeomDesc),
            static_cast<uint32_t>(BufferUsage::Storage), "TerrainBounce.PanelGeom");
        const GPUInstance panelInst = MakeIdentityInstance(0u, 0u, kInstanceFlagDoubleSided);
        const BufferHandle instBuf = CreateUploadBuffer(
            &panelInst, sizeof(panelInst), static_cast<uint32_t>(BufferUsage::Storage),
            "TerrainBounce.PanelInst");
        const TlasSlotHandle tlasSlot =
            BuildTlas({MakeIdentityTlasRow(0u, panelMesh.BlasAddress)}, "TerrainBounce.PanelTLAS");
        ASSERT_TRUE(tlasSlot.IsValid());

        const MaterialDataRowGpu whiteMat = MakeMaterialRow(
            ColorLinear(0.9f, 0.9f, 0.9f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), 0.0f);
        const BufferHandle matBuf = CreateUploadBuffer(
            &whiteMat, sizeof(whiteMat), static_cast<uint32_t>(BufferUsage::Storage),
            "TerrainBounce.WhiteMat");

        const std::vector<ExtractedLight> lights{
            MakeDirectionalSun(Vector3(0.0f, -1.0f, 0.0f), ColorLinear(1.0f, 1.0f, 1.0f, 1.0f), 12.0f)};
        std::vector<uint8_t> lightBytes;
        uint32_t lightCount = 0u;
        PackDDGIAnalyticLights(lights, lightBytes, lightCount);
        const BufferHandle lightBuf = CreateUploadBuffer(
            lightBytes.data(), lightBytes.size(), static_cast<uint32_t>(BufferUsage::Storage),
            "TerrainBounce.SunB");

        const std::vector<GIReferenceAirPoint> airPoints{
            {Vector3(10.0f, 4.0f, 0.0f), Vector3(0.0f, -1.0f, 0.0f), false},
            {Vector3(10.0f, 4.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), true},
        };
        std::vector<uint8_t> airInBytes;
        PackGIReferenceAirPoints(airPoints, airInBytes);
        const BufferHandle airInBuf = CreateUploadBuffer(
            airInBytes.data(), airInBytes.size(), static_cast<uint32_t>(BufferUsage::Storage),
            "TerrainBounce.AirInB");
        const BufferHandle airAccumBuf = CreateReadbackBuffer(
            airPoints.size() * 4u * sizeof(float), static_cast<uint32_t>(BufferUsage::Storage),
            "TerrainBounce.AirAccumB");

        constexpr uint32_t kSide = 8u;
        const TextureHandle accumTex = CreateAccumTarget(kSide, kSide, "TerrainBounce.AccumB");

        GIReferenceDirectDispatchDesc desc{};
        desc.TlasSlot = tlasSlot;
        desc.InstanceBuffer = instBuf;
        desc.InstanceBufferBytes = sizeof(panelInst);
        desc.MaterialBuffer = matBuf;
        desc.MaterialBufferBytes = sizeof(whiteMat);
        desc.LightBuffer = lightBuf;
        desc.LightBufferBytes = lightBytes.size();
        desc.LightCount = lightCount;
        desc.MeshGeometryBuffer = meshGeomBuf;
        desc.MeshGeometryBufferBytes = sizeof(panelMesh.GeomDesc);
        desc.SkyCubeView = m_SkyCubeView;
        desc.SkySampler = m_Sampler;
        desc.MapAtlas = dummyAtlas;
        desc.MapSampler = m_Sampler;
        desc.MapTableBuffer = mapTableBuf;
        desc.MapTableBytes = sizeof(mapRows);
        desc.SkinnedRowMapBuffer = m_DummySkinnedRowMap;
        desc.SkinnedRowMapBytes = sizeof(uint32_t);
        desc.SkinnedGeomRowsBuffer = m_DummySkinnedRows;
        desc.SkinnedGeomRowsBytes = sizeof(SceneAccelerationStructureService::MeshGeometryDescGPU);
        desc.AccumTarget = accumTex;
        desc.AirPointInputBuffer = airInBuf;
        desc.AirPointInputBytes = airInBytes.size();
        desc.AirPointAccumBuffer = airAccumBuf;
        desc.AirPointAccumBytes = airPoints.size() * 4u * sizeof(float);
        desc.TerrainClipmap = greenClip.Params;
        desc.ClipmapBase = greenClip.BaseTex;
        desc.ClipmapMinMax = greenClip.MinMaxTex;
        desc.ClipmapPointSampler = greenClip.PointSampler;
        desc.Mode = GIReferenceMode::Full;
        desc.Width = kSide;
        desc.Height = kSide;
        desc.AirPointCount = static_cast<uint32_t>(airPoints.size());
        desc.SampleBase = 0u;
        desc.SamplesPerDispatch = 128u;
        desc.MaxBounces = 4u;
        desc.RussianRouletteStartBounce = 2u;
        desc.SeedSalt = 202u;
        desc.SkyIntensityScale = 0.0f;
        desc.Camera = MakeOutdoorPerspectiveCamera(
            Vector3(0.0f, 1.0f, 0.0f), Vector3(0.0f, 3.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f),
            0.35f, 1.0f);
        ASSERT_TRUE(m_Kernel.Dispatch(desc));

        const std::vector<ColorLinear> panelPixels = ReadbackTextureRGBA32F(accumTex, kSide, kSide);
        double panelR = 0.0;
        double panelG = 0.0;
        double panelB = 0.0;
        for (const ColorLinear& p : panelPixels)
        {
            panelR += static_cast<double>(p.r);
            panelG += static_cast<double>(p.g);
            panelB += static_cast<double>(p.b);
        }
        const double invN = 1.0 / static_cast<double>(panelPixels.size());
        panelR *= invN;
        panelG *= invN;
        panelB *= invN;
        EXPECT_GT(panelG, 0.25) << "sunlit green terrain must bounce green radiance onto white panel";
        EXPECT_GT(panelG, panelR * 6.0);
        EXPECT_GT(panelG, panelB * 6.0);

        desc.Mode = GIReferenceMode::AirPoints;
        desc.SamplesPerDispatch = 256u;
        ASSERT_TRUE(m_Kernel.Dispatch(desc));
        const std::vector<ColorLinear> airIrr = ReadbackColorBuffer(airAccumBuf, 2u);
        ASSERT_EQ(airIrr.size(), 2u);
        EXPECT_GT(airIrr[0].g, 2.0f) << "downward AirPoint above sunlit green terrain must read ground bounce";
        EXPECT_GT(airIrr[0].g, airIrr[0].r * 6.0f);
        EXPECT_GT(airIrr[0].g, airIrr[0].b * 6.0f);
        EXPECT_GT(airIrr[1].g, 1.0f) << "full-sphere AirPoint above sunlit terrain must read ground bounce";
        EXPECT_GT(airIrr[1].g, airIrr[1].r * 6.0f);
    }

    // Part C: Deep valley between two 24 m ridges occludes sky irradiance on an outdoor AirPoint.
    {
        const UploadedTerrainClipmap valleyClip = UploadSyntheticTerrainClipmap(
            *m_Device, m_Textures, m_Samplers, &DualValleyWallsHeight, &NeutralGrayTerrainColor,
            bounds, 0.0, 0.0);
        ASSERT_TRUE(valleyClip.BaseTex.IsValid());

        std::vector<PosUvVertexGpu> dummyVerts;
        std::vector<uint16_t> dummyIndices;
        AppendQuad(dummyVerts, dummyIndices, Vector3(0.0f, -500.0f, -500.0f),
                   Vector3(1.0f, 0.0f, 0.0f), 0.5f, Vector3(0.0f, 0.0f, 1.0f), 0.5f);
        const BuiltMesh dummyMesh = BuildMeshBlas(dummyVerts, dummyIndices, "ValleyOcc.DummyMesh");
        ASSERT_NE(dummyMesh.BlasAddress, 0u);
        const BufferHandle meshGeomBuf = CreateUploadBuffer(
            &dummyMesh.GeomDesc, sizeof(dummyMesh.GeomDesc),
            static_cast<uint32_t>(BufferUsage::Storage), "ValleyOcc.MeshGeom");
        const GPUInstance dummyInst = MakeIdentityInstance(0u, 0u, 0u);
        const BufferHandle instBuf = CreateUploadBuffer(
            &dummyInst, sizeof(dummyInst), static_cast<uint32_t>(BufferUsage::Storage),
            "ValleyOcc.Inst");
        const TlasSlotHandle tlasSlot =
            BuildTlas({MakeIdentityTlasRow(0u, dummyMesh.BlasAddress)}, "ValleyOcc.TLAS");
        ASSERT_TRUE(tlasSlot.IsValid());
        const MaterialDataRowGpu dummyMat = MakeMaterialRow(
            ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), 0.0f);
        const BufferHandle matBuf = CreateUploadBuffer(
            &dummyMat, sizeof(dummyMat), static_cast<uint32_t>(BufferUsage::Storage), "ValleyOcc.Mat");
        std::vector<uint8_t> emptyLightBytes;
        uint32_t emptyLightCount = 0u;
        PackDDGIAnalyticLights({}, emptyLightBytes, emptyLightCount);
        const BufferHandle lightBuf = CreateUploadBuffer(
            emptyLightBytes.data(), emptyLightBytes.size(),
            static_cast<uint32_t>(BufferUsage::Storage), "ValleyOcc.Lights");

        const TextureViewHandle whiteSky = CreateSkyCubemap(ColorLinear(1.0f, 1.0f, 1.0f, 1.0f));
        ASSERT_TRUE(whiteSky.IsValid());

        const std::vector<GIReferenceAirPoint> airPoints{
            {Vector3(0.0f, 2.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), false},
            {Vector3(0.0f, 60.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), false},
        };
        std::vector<uint8_t> airInBytes;
        PackGIReferenceAirPoints(airPoints, airInBytes);
        const BufferHandle airInBuf = CreateUploadBuffer(
            airInBytes.data(), airInBytes.size(), static_cast<uint32_t>(BufferUsage::Storage),
            "ValleyOcc.AirIn");
        const BufferHandle airAccumBuf = CreateReadbackBuffer(
            airPoints.size() * 4u * sizeof(float), static_cast<uint32_t>(BufferUsage::Storage),
            "ValleyOcc.AirAccum");
        const TextureHandle accumTex = CreateAccumTarget(1u, 1u, "ValleyOcc.Accum");

        GIReferenceDirectDispatchDesc desc{};
        desc.TlasSlot = tlasSlot;
        desc.InstanceBuffer = instBuf;
        desc.InstanceBufferBytes = sizeof(dummyInst);
        desc.MaterialBuffer = matBuf;
        desc.MaterialBufferBytes = sizeof(dummyMat);
        desc.LightBuffer = lightBuf;
        desc.LightBufferBytes = emptyLightBytes.size();
        desc.LightCount = emptyLightCount;
        desc.MeshGeometryBuffer = meshGeomBuf;
        desc.MeshGeometryBufferBytes = sizeof(dummyMesh.GeomDesc);
        desc.SkyCubeView = whiteSky;
        desc.SkySampler = m_Sampler;
        desc.MapAtlas = dummyAtlas;
        desc.MapSampler = m_Sampler;
        desc.MapTableBuffer = mapTableBuf;
        desc.MapTableBytes = sizeof(mapRows);
        desc.SkinnedRowMapBuffer = m_DummySkinnedRowMap;
        desc.SkinnedRowMapBytes = sizeof(uint32_t);
        desc.SkinnedGeomRowsBuffer = m_DummySkinnedRows;
        desc.SkinnedGeomRowsBytes = sizeof(SceneAccelerationStructureService::MeshGeometryDescGPU);
        desc.AccumTarget = accumTex;
        desc.AirPointInputBuffer = airInBuf;
        desc.AirPointInputBytes = airInBytes.size();
        desc.AirPointAccumBuffer = airAccumBuf;
        desc.AirPointAccumBytes = airPoints.size() * 4u * sizeof(float);
        desc.TerrainClipmap = valleyClip.Params;
        desc.ClipmapBase = valleyClip.BaseTex;
        desc.ClipmapMinMax = valleyClip.MinMaxTex;
        desc.ClipmapPointSampler = valleyClip.PointSampler;
        desc.Mode = GIReferenceMode::AirPoints;
        desc.Width = 1u;
        desc.Height = 1u;
        desc.AirPointCount = 2u;
        desc.SampleBase = 0u;
        desc.SamplesPerDispatch = 512u;
        desc.MaxBounces = 1u;
        desc.RussianRouletteStartBounce = 1u;
        desc.SeedSalt = 203u;
        desc.SkyIntensityScale = 1.0f;
        ASSERT_TRUE(m_Kernel.Dispatch(desc));

        const std::vector<ColorLinear> skyIrr = ReadbackColorBuffer(airAccumBuf, 2u);
        ASSERT_EQ(skyIrr.size(), 2u);
        EXPECT_GT(skyIrr[1].r, 2.8f) << "high-altitude AirPoint must see full sky (~PI)";
        EXPECT_LT(skyIrr[0].r, skyIrr[1].r * 0.65f)
            << "valley ridges must visibly occlude sky irradiance at the valley AirPoint";
    }
}

// Analytic water plane hits at exact distance, occludes below-water geometry on primary
// and shadow rays, reflects sky/sunlit walls with Schlick Fresnel F0=0.02 angle scaling, and stays finite.
TEST_F(GIReferencePathTracerGpuTest, OutdoorWaterPlaneFresnelReflectionAndOcclusion)
{
    using namespace GameEngine::CBTTerrain;

    GIWaterSceneInput waterInput{};
    waterInput.HasOcean = true;
    waterInput.ConstrainSurface = false;
    waterInput.OceanSeaLevel = 5.0f;
    waterInput.OceanBaseColor = ColorLinear(0.05f, 0.12f, 0.50f, 1.0f);
    GIWaterPlaneBufferGPU waterGpu{};
    BuildGIWaterPlaneBuffer(waterInput, waterGpu);
    ASSERT_EQ(waterGpu.Header.PlaneCount, 1u);
    const BufferHandle waterBuf = CreateUploadBuffer(
        &waterGpu, sizeof(waterGpu), static_cast<uint32_t>(BufferUsage::Storage), "WaterGate.Planes");

    // Submerged bright red floor at y = 0 (5 m below water plane) + bright emissive green wall at z = +30.
    std::vector<PosUvVertexGpu> floorVerts;
    std::vector<uint16_t> floorIndices;
    AppendQuad(floorVerts, floorIndices, Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f),
               40.0f, Vector3(1.0f, 0.0f, 0.0f), 40.0f);
    const BuiltMesh floorMesh = BuildMeshBlas(floorVerts, floorIndices, "WaterGate.SubmergedFloor");

    std::vector<PosUvVertexGpu> wallVerts;
    std::vector<uint16_t> wallIndices;
    AppendQuad(wallVerts, wallIndices, Vector3(0.0f, 15.0f, 30.0f), Vector3(0.0f, 1.0f, 0.0f),
               10.0f, Vector3(1.0f, 0.0f, 0.0f), 30.0f);
    const BuiltMesh wallMesh = BuildMeshBlas(wallVerts, wallIndices, "WaterGate.EmissiveWall");
    ASSERT_NE(floorMesh.BlasAddress, 0u);
    ASSERT_NE(wallMesh.BlasAddress, 0u);

    const std::array<SceneAccelerationStructureService::MeshGeometryDescGPU, 2> geomDescs{
        floorMesh.GeomDesc, wallMesh.GeomDesc};
    const BufferHandle meshGeomBuf = CreateUploadBuffer(
        geomDescs.data(), sizeof(geomDescs), static_cast<uint32_t>(BufferUsage::Storage),
        "WaterGate.MeshGeom");

    const std::array<GPUInstance, 2> instances{
        MakeIdentityInstance(0u, 0u, kInstanceFlagDoubleSided),
        MakeIdentityInstance(1u, 1u, kInstanceFlagDoubleSided),
    };
    const BufferHandle instBuf = CreateUploadBuffer(
        instances.data(), sizeof(instances), static_cast<uint32_t>(BufferUsage::Storage),
        "WaterGate.Inst");
    const TlasSlotHandle tlasSlot = BuildTlas(
        {MakeIdentityTlasRow(0u, floorMesh.BlasAddress), MakeIdentityTlasRow(1u, wallMesh.BlasAddress)},
        "WaterGate.TLAS");
    ASSERT_TRUE(tlasSlot.IsValid());

    const std::array<MaterialDataRowGpu, 2> materials{
        MakeMaterialRow(ColorLinear(0.95f, 0.05f, 0.05f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f),
                        0.0f),
        MakeMaterialRow(ColorLinear(0.1f, 0.1f, 0.1f, 1.0f), ColorLinear(0.0f, 6.0f, 0.0f, 1.0f),
                        1.0f),
    };
    const BufferHandle matBuf = CreateUploadBuffer(
        materials.data(), sizeof(materials), static_cast<uint32_t>(BufferUsage::Storage),
        "WaterGate.Mats");

    const std::vector<ExtractedLight> lights{
        MakeDirectionalSun(Vector3(0.0f, -1.0f, 0.0f), ColorLinear(1.0f, 1.0f, 1.0f, 1.0f), 8.0f)};
    std::vector<uint8_t> lightBytes;
    uint32_t lightCount = 0u;
    PackDDGIAnalyticLights(lights, lightBytes, lightCount);
    const BufferHandle lightBuf = CreateUploadBuffer(
        lightBytes.data(), lightBytes.size(), static_cast<uint32_t>(BufferUsage::Storage),
        "WaterGate.Lights");

    const std::vector<uint8_t> white1x1{255u, 255u, 255u, 255u};
    const TextureHandle dummyAtlas = CreateMapAtlasArray(1u, 1u, white1x1, "WaterGate.Atlas");
    const std::array<MaterialMapRowGpu, 2> mapRows{MaterialMapRowGpu{}, MaterialMapRowGpu{}};
    const BufferHandle mapTableBuf = CreateUploadBuffer(
        mapRows.data(), sizeof(mapRows), static_cast<uint32_t>(BufferUsage::Storage),
        "WaterGate.MapTable");

    const std::vector<GIReferenceAirPoint> airPoints{
        {Vector3(0.0f, 7.0f, 0.0f), Vector3(0.0f, -1.0f, 0.0f), false}};
    std::vector<uint8_t> airInBytes;
    PackGIReferenceAirPoints(airPoints, airInBytes);
    const BufferHandle airInBuf = CreateUploadBuffer(
        airInBytes.data(), airInBytes.size(), static_cast<uint32_t>(BufferUsage::Storage),
        "WaterGate.AirIn");
    const BufferHandle airAccumBuf = CreateReadbackBuffer(
        airPoints.size() * 4u * sizeof(float), static_cast<uint32_t>(BufferUsage::Storage),
        "WaterGate.AirAccum");

    constexpr uint32_t kSide = 8u;
    const TextureHandle accumTex = CreateAccumTarget(kSide, kSide, "WaterGate.Accum");

    GIReferenceDirectDispatchDesc desc{};
    desc.TlasSlot = tlasSlot;
    desc.InstanceBuffer = instBuf;
    desc.InstanceBufferBytes = sizeof(instances);
    desc.MaterialBuffer = matBuf;
    desc.MaterialBufferBytes = sizeof(materials);
    desc.LightBuffer = lightBuf;
    desc.LightBufferBytes = lightBytes.size();
    desc.LightCount = lightCount;
    desc.MeshGeometryBuffer = meshGeomBuf;
    desc.MeshGeometryBufferBytes = sizeof(geomDescs);
    desc.SkyCubeView = m_SkyCubeView;
    desc.SkySampler = m_Sampler;
    desc.MapAtlas = dummyAtlas;
    desc.MapSampler = m_Sampler;
    desc.MapTableBuffer = mapTableBuf;
    desc.MapTableBytes = sizeof(mapRows);
    desc.SkinnedRowMapBuffer = m_DummySkinnedRowMap;
    desc.SkinnedRowMapBytes = sizeof(uint32_t);
    desc.SkinnedGeomRowsBuffer = m_DummySkinnedRows;
    desc.SkinnedGeomRowsBytes = sizeof(SceneAccelerationStructureService::MeshGeometryDescGPU);
    desc.AccumTarget = accumTex;
    desc.AirPointInputBuffer = airInBuf;
    desc.AirPointInputBytes = airInBytes.size();
    desc.AirPointAccumBuffer = airAccumBuf;
    desc.AirPointAccumBytes = airPoints.size() * 4u * sizeof(float);
    desc.WaterPlanesBuffer = waterBuf;
    desc.WaterPlanesBytes = sizeof(waterGpu);
    desc.WaterEnabled = true;
    desc.Mode = GIReferenceMode::Full;
    desc.Width = kSide;
    desc.Height = kSide;
    desc.AirPointCount = 1u;
    desc.SampleBase = 0u;
    desc.SamplesPerDispatch = 128u;
    desc.MaxBounces = 4u;
    desc.RussianRouletteStartBounce = 2u;
    desc.SeedSalt = 301u;
    desc.SkyIntensityScale = 0.0f;

    // 1. Steep downward view at y=15 looking at water plane y=5: hits water at t=10 (occluding red floor at y=0).
    desc.Camera = MakeOutdoorPerspectiveCamera(
        Vector3(0.0f, 15.0f, 0.0f), Vector3(0.0f, 5.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f), 0.15f,
        1.0f);
    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const std::vector<ColorLinear> steepPixels = ReadbackTextureRGBA32F(accumTex, kSide, kSide);
    double steepR = 0.0;
    double steepG = 0.0;
    double steepB = 0.0;
    for (const ColorLinear& p : steepPixels)
    {
        EXPECT_TRUE(std::isfinite(p.r) && std::isfinite(p.g) && std::isfinite(p.b) && std::isfinite(p.a));
        steepR += static_cast<double>(p.r);
        steepG += static_cast<double>(p.g);
        steepB += static_cast<double>(p.b);
    }
    const double invN = 1.0 / static_cast<double>(steepPixels.size());
    steepR *= invN;
    steepG *= invN;
    steepB *= invN;
    const ColorLinear centerSteep = steepPixels[(kSide / 2u) * kSide + (kSide / 2u)];
    EXPECT_NEAR(centerSteep.a, 10.0f, 0.15f) << "water plane at y=5 must beat submerged floor at y=0";
    EXPECT_GT(steepB, steepR * 4.0) << "steep view must read blue water diffuse, not submerged red floor";

    // 2. Grazing view reflects the bright emissive green wall at z=+30 with strong Fresnel (~0.46 -> ~2.92).
    desc.SamplesPerDispatch = 256u;
    desc.Camera = MakeOutdoorPerspectiveCamera(
        Vector3(0.0f, 6.5f, -10.0f), Vector3(0.0f, 5.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), 0.12f,
        1.0f);
    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const std::vector<ColorLinear> grazingPixels = ReadbackTextureRGBA32F(accumTex, kSide, kSide);
    double grazingG = 0.0;
    for (const ColorLinear& p : grazingPixels)
    {
        EXPECT_TRUE(std::isfinite(p.r) && std::isfinite(p.g) && std::isfinite(p.b) && std::isfinite(p.a));
        grazingG += static_cast<double>(p.g);
    }
    grazingG *= invN;
    EXPECT_NEAR(grazingG, 2.92, 0.45)
        << "grazing water ray must match unbiased Schlick Fresnel reflection (~2.92)";
    EXPECT_GT(grazingG, steepG * 3.0) << "grazing Fresnel reflection must far exceed steep reflection";

    // 3. Water shadows the submerged floor at y=0 from the overhead sun (compare enabled vs disabled).
    desc.Camera = MakeOutdoorPerspectiveCamera(
        Vector3(0.0f, 2.0f, 0.0f), Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f), 0.2f, 1.0f);
    desc.SamplesPerDispatch = 32u;
    desc.WaterEnabled = true;
    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const std::vector<ColorLinear> submergedShadowed = ReadbackTextureRGBA32F(accumTex, kSide, kSide);
    double shadowedFloorR = 0.0;
    for (const ColorLinear& p : submergedShadowed)
        shadowedFloorR += static_cast<double>(p.r);
    shadowedFloorR *= invN;

    desc.WaterEnabled = false;
    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const std::vector<ColorLinear> submergedLit = ReadbackTextureRGBA32F(accumTex, kSide, kSide);
    double litFloorR = 0.0;
    for (const ColorLinear& p : submergedLit)
        litFloorR += static_cast<double>(p.r);
    litFloorR *= invN;

    EXPECT_GT(litFloorR, 1.5) << "without water plane, floor at y=0 must be brightly lit by sun";
    EXPECT_LT(shadowedFloorR, 0.05) << "water plane at y=5 must shadow submerged floor from overhead sun";

    // 4. AirPoint above sunlit water picks up positive finite bounce irradiance.
    desc.WaterEnabled = true;
    desc.Mode = GIReferenceMode::AirPoints;
    desc.SamplesPerDispatch = 128u;
    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const std::vector<ColorLinear> waterAir = ReadbackColorBuffer(airAccumBuf, 1u);
    ASSERT_EQ(waterAir.size(), 1u);
    EXPECT_TRUE(std::isfinite(waterAir[0].r) && std::isfinite(waterAir[0].g) &&
                std::isfinite(waterAir[0].b));
    EXPECT_GT(waterAir[0].b, 0.5f) << "AirPoint above sunlit water must pick up blue water bounce";

    // 5. IndirectDiffuse mode on water collects indirect green wall bounce and excludes direct white sun.
    desc.Mode = GIReferenceMode::IndirectDiffuse;
    desc.SamplesPerDispatch = 128u;
    desc.SkyIntensityScale = 0.0f;
    desc.Camera = MakeOutdoorPerspectiveCamera(
        Vector3(0.0f, 15.0f, 0.0f), Vector3(0.0f, 5.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f), 0.15f,
        1.0f);
    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const std::vector<ColorLinear> indPixels = ReadbackTextureRGBA32F(accumTex, kSide, kSide);
    double indR = 0.0;
    double indG = 0.0;
    double indB = 0.0;
    for (const ColorLinear& p : indPixels)
    {
        EXPECT_TRUE(std::isfinite(p.r) && std::isfinite(p.g) && std::isfinite(p.b) && std::isfinite(p.a));
        indR += static_cast<double>(p.r);
        indG += static_cast<double>(p.g);
        indB += static_cast<double>(p.b);
    }
    indR *= invN;
    indG *= invN;
    indB *= invN;
    EXPECT_NEAR(indPixels[(kSide / 2u) * kSide + (kSide / 2u)].a, 10.0f, 0.15f);
    EXPECT_GT(indG, 0.15) << "IndirectDiffuse on water must collect indirect green wall irradiance";
    EXPECT_GT(indG, indR * 10.0);
    EXPECT_GT(indG, indB * 10.0);

    // 6. Underwater upward ray hits water underside (!FrontFace -> dark) instead of passing through to sky.
    const TextureViewHandle whiteSky = CreateSkyCubemap(ColorLinear(1.0f, 1.0f, 1.0f, 1.0f));
    ASSERT_TRUE(whiteSky.IsValid());
    desc.Mode = GIReferenceMode::Full;
    desc.SkyCubeView = whiteSky;
    desc.SkyIntensityScale = 1.0f;
    desc.SamplesPerDispatch = 32u;
    desc.Camera = MakeOutdoorPerspectiveCamera(
        Vector3(0.0f, 2.0f, 0.0f), Vector3(0.0f, 5.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f), 0.15f,
        1.0f);
    desc.WaterEnabled = true;
    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const std::vector<ColorLinear> underWater = ReadbackTextureRGBA32F(accumTex, kSide, kSide);
    double underSum = 0.0;
    for (const ColorLinear& p : underWater)
        underSum += static_cast<double>(p.r + p.g + p.b);
    EXPECT_NEAR(underWater[(kSide / 2u) * kSide + (kSide / 2u)].a, 3.0f, 0.15f);
    EXPECT_LT(underSum * invN, 1.0e-4) << "underwater upward hit on water back-face must return dark";

    desc.WaterEnabled = false;
    ASSERT_TRUE(m_Kernel.Dispatch(desc));
    const std::vector<ColorLinear> underSky = ReadbackTextureRGBA32F(accumTex, kSide, kSide);
    double underSkyR = 0.0;
    for (const ColorLinear& p : underSky)
        underSkyR += static_cast<double>(p.r);
    EXPECT_GT(underSkyR * invN, 0.9) << "without water plane, upward ray must see white sky";

    // 7. White-furnace energy conservation (L_sky = 1, waterAlbedo = 1 -> 1.0 +/- 0.03) at y=5 and y=2048.
    {
        std::vector<PosUvVertexGpu> dummyVerts;
        std::vector<uint16_t> dummyIndices;
        AppendQuad(dummyVerts, dummyIndices, Vector3(0.0f, -500.0f, -500.0f),
                   Vector3(1.0f, 0.0f, 0.0f), 0.5f, Vector3(0.0f, 0.0f, 1.0f), 0.5f);
        const BuiltMesh dummyMesh = BuildMeshBlas(dummyVerts, dummyIndices, "WaterFurnace.DummyMesh");
        ASSERT_NE(dummyMesh.BlasAddress, 0u);
        const BufferHandle fGeomBuf = CreateUploadBuffer(
            &dummyMesh.GeomDesc, sizeof(dummyMesh.GeomDesc),
            static_cast<uint32_t>(BufferUsage::Storage), "WaterFurnace.MeshGeom");
        const GPUInstance fInst = MakeIdentityInstance(0u, 0u, 0u);
        const BufferHandle fInstBuf = CreateUploadBuffer(
            &fInst, sizeof(fInst), static_cast<uint32_t>(BufferUsage::Storage), "WaterFurnace.Inst");
        const TlasSlotHandle fTlas =
            BuildTlas({MakeIdentityTlasRow(0u, dummyMesh.BlasAddress)}, "WaterFurnace.TLAS");
        ASSERT_TRUE(fTlas.IsValid());

        std::vector<uint8_t> noLightBytes;
        uint32_t noLightCount = 0u;
        PackDDGIAnalyticLights({}, noLightBytes, noLightCount);
        const BufferHandle noLightBuf = CreateUploadBuffer(
            noLightBytes.data(), noLightBytes.size(), static_cast<uint32_t>(BufferUsage::Storage),
            "WaterFurnace.NoLights");

        for (const float seaY : {5.0f, 2048.0f})
        {
            GIWaterSceneInput wfInput{};
            wfInput.HasOcean = true;
            wfInput.ConstrainSurface = false;
            wfInput.OceanSeaLevel = seaY;
            wfInput.OceanBaseColor = ColorLinear(1.0f, 1.0f, 1.0f, 1.0f);
            GIWaterPlaneBufferGPU wfGpu{};
            BuildGIWaterPlaneBuffer(wfInput, wfGpu);
            const BufferHandle wfBuf = CreateUploadBuffer(
                &wfGpu, sizeof(wfGpu), static_cast<uint32_t>(BufferUsage::Storage),
                "WaterFurnace.Planes");

            GIReferenceDirectDispatchDesc wfDesc = desc;
            wfDesc.TlasSlot = fTlas;
            wfDesc.InstanceBuffer = fInstBuf;
            wfDesc.InstanceBufferBytes = sizeof(fInst);
            wfDesc.MeshGeometryBuffer = fGeomBuf;
            wfDesc.MeshGeometryBufferBytes = sizeof(dummyMesh.GeomDesc);
            wfDesc.LightBuffer = noLightBuf;
            wfDesc.LightBufferBytes = noLightBytes.size();
            wfDesc.LightCount = noLightCount;
            wfDesc.WaterPlanesBuffer = wfBuf;
            wfDesc.WaterPlanesBytes = sizeof(wfGpu);
            wfDesc.WaterEnabled = true;
            wfDesc.Mode = GIReferenceMode::Full;
            wfDesc.SkyCubeView = whiteSky;
            wfDesc.SkyIntensityScale = 1.0f;
            wfDesc.SamplesPerDispatch = 256u;
            wfDesc.MaxBounces = 4u;
            wfDesc.RussianRouletteStartBounce = 3u;

            wfDesc.Camera = MakeOutdoorPerspectiveCamera(
                Vector3(0.0f, seaY + 10.0f, 0.0f), Vector3(0.0f, seaY, 0.0f),
                Vector3(0.0f, 0.0f, 1.0f), 0.15f, 1.0f);
            ASSERT_TRUE(m_Kernel.Dispatch(wfDesc));
            const std::vector<ColorLinear> wfSteep = ReadbackTextureRGBA32F(accumTex, kSide, kSide);
            double wfSteepR = 0.0;
            for (const ColorLinear& p : wfSteep)
                wfSteepR += static_cast<double>(p.r);
            EXPECT_NEAR(wfSteepR * invN, 1.0, 0.03) << "steep white-furnace failed at seaY=" << seaY;
            EXPECT_NEAR(wfSteep[(kSide / 2u) * kSide + (kSide / 2u)].a, 10.0f, 0.15f);

            wfDesc.Camera = MakeOutdoorPerspectiveCamera(
                Vector3(0.0f, seaY + 1.5f, -10.0f), Vector3(0.0f, seaY, 0.0f),
                Vector3(0.0f, 1.0f, 0.0f), 0.12f, 1.0f);
            ASSERT_TRUE(m_Kernel.Dispatch(wfDesc));
            const std::vector<ColorLinear> wfGrazing = ReadbackTextureRGBA32F(accumTex, kSide, kSide);
            double wfGrazingR = 0.0;
            for (const ColorLinear& p : wfGrazing)
                wfGrazingR += static_cast<double>(p.r);
            EXPECT_NEAR(wfGrazingR * invN, 1.0, 0.03)
                << "grazing white-furnace failed at seaY=" << seaY;
        }

        // 8. Colored water diffuse bounce under uniform white sky (L_sky = 1, zero analytic lights):
        // steep view (cosTheta ~ 1, F ~ 0.02) must equal F * 1 + (1 - F) * waterAlbedo = (0.069, 0.138, 0.510).
        // Pins throughput *= waterAlbedo on the diffuse continuation branch (white-furnace uses albedo 1).
        {
            GIWaterSceneInput colInput{};
            colInput.HasOcean = true;
            colInput.ConstrainSurface = false;
            colInput.OceanSeaLevel = 5.0f;
            colInput.OceanBaseColor = ColorLinear(0.05f, 0.12f, 0.50f, 1.0f);
            GIWaterPlaneBufferGPU colGpu{};
            BuildGIWaterPlaneBuffer(colInput, colGpu);
            const BufferHandle colBuf = CreateUploadBuffer(
                &colGpu, sizeof(colGpu), static_cast<uint32_t>(BufferUsage::Storage),
                "WaterDiffuseAlbedo.Planes");

            GIReferenceDirectDispatchDesc colDesc = desc;
            colDesc.TlasSlot = fTlas;
            colDesc.InstanceBuffer = fInstBuf;
            colDesc.InstanceBufferBytes = sizeof(fInst);
            colDesc.MeshGeometryBuffer = fGeomBuf;
            colDesc.MeshGeometryBufferBytes = sizeof(dummyMesh.GeomDesc);
            colDesc.LightBuffer = noLightBuf;
            colDesc.LightBufferBytes = noLightBytes.size();
            colDesc.LightCount = noLightCount;
            colDesc.WaterPlanesBuffer = colBuf;
            colDesc.WaterPlanesBytes = sizeof(colGpu);
            colDesc.WaterEnabled = true;
            colDesc.Mode = GIReferenceMode::Full;
            colDesc.SkyCubeView = whiteSky;
            colDesc.SkyIntensityScale = 1.0f;
            colDesc.SamplesPerDispatch = 256u;
            colDesc.MaxBounces = 4u;
            colDesc.RussianRouletteStartBounce = 3u;
            colDesc.Camera = MakeOutdoorPerspectiveCamera(
                Vector3(0.0f, 15.0f, 0.0f), Vector3(0.0f, 5.0f, 0.0f),
                Vector3(0.0f, 0.0f, 1.0f), 0.15f, 1.0f);

            ASSERT_TRUE(m_Kernel.Dispatch(colDesc));
            const std::vector<ColorLinear> colPixels = ReadbackTextureRGBA32F(accumTex, kSide, kSide);
            double colR = 0.0;
            double colG = 0.0;
            double colB = 0.0;
            for (const ColorLinear& p : colPixels)
            {
                colR += static_cast<double>(p.r);
                colG += static_cast<double>(p.g);
                colB += static_cast<double>(p.b);
            }
            colR *= invN;
            colG *= invN;
            colB *= invN;
            EXPECT_NEAR(colR, 0.02 + 0.98 * 0.05, 0.04)
                << "colored water diffuse bounce must scale sky throughput by waterAlbedo.r";
            EXPECT_NEAR(colG, 0.02 + 0.98 * 0.12, 0.04)
                << "colored water diffuse bounce must scale sky throughput by waterAlbedo.g";
            EXPECT_NEAR(colB, 0.02 + 0.98 * 0.50, 0.05)
                << "colored water diffuse bounce must scale sky throughput by waterAlbedo.b";
        }
    }
}

// Verifies GIReferencePathTracer::TickAccumulate keeps GITraceSceneFeature uninstantiated on indoor
// scenes (Class 0 consumer-pull gate) and automatically pulls terrain + water on outdoor scenes.
TEST(GIReferenceSessionLifecycleTests, LiveOutdoorSessionPullsGITraceSceneFeatureAndIndoorSkipsIt)
{
    using namespace GameEngine::Engine::Renderer::Pipeline;

    std::string skipReason;
    auto device = CreateValidatedRayQueryDevice(skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    const auto shutdownDevice =
        MakeScopeExit([dev = device.get()]() { ShutdownValidatedDevice(dev); });

    GameEngine::TerrainECS::TerrainService::Initialize();
    const auto shutdownTerrainService =
        MakeScopeExit([]() { GameEngine::TerrainECS::TerrainService::Shutdown(); });

    RenderServices services;
    ASSERT_TRUE(services.Initialize(device.get()));
    const auto shutdownServices = MakeScopeExit([rs = &services]() { rs->Shutdown(); });

    SceneAccelerationStructureService* sceneAS = services.EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    auto& tracer = services.EnsureFeature<GIReferencePathTracer>();
    ASSERT_TRUE(tracer.Initialize(device.get(), sceneAS, services.GetGPUScene(),
                                  &services.GetMeshGPURegistry(), &services.Materials()));
    const auto stopTracer = MakeScopeExit([t = &tracer]() { t->StopSession(); });

    RenderGraph::RGWindowFrame rgStream = RenderGraph::MakeWindowRGFrame(*device);
    ASSERT_NE(rgStream.Frame, nullptr);
    const auto resetStream = MakeScopeExit([stream = &rgStream]() { stream->Frame.reset(); });

    // Part A: Indoor session with no CBT terrain and no Ocean must NOT instantiate GITraceSceneFeature.
    {
        GIReferenceSessionConfig indoorCfg{};
        indoorCfg.Mode = GIReferenceMode::Full;
        indoorCfg.Width = 8u;
        indoorCfg.Height = 8u;
        indoorCfg.TargetSamples = 2u;
        indoorCfg.SamplesPerFrame = 2u;
        indoorCfg.MaxBounces = 4u;
        indoorCfg.Camera = MakeOutdoorPerspectiveCamera(
            Vector3(0.0f, 2.0f, -4.0f), Vector3(0.0f, 2.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f),
            1.0f, 1.0f);
        ASSERT_TRUE(tracer.StartSession(indoorCfg));

        rgStream.Frame->BeginFrame(0u);
        services.BeginWorldDrawFrame();
        services.Materials().FinalizeFrameBuffers();
        sceneAS->BeginFrame();
        tracer.TickAccumulate(*rgStream.Frame, services, sceneAS->BlasBecameReadyThisFrame());
        rgStream.Frame->Execute();
        tracer.OnFrameSubmittedRG(*rgStream.Frame, rgStream.Frame->SubmissionToken());
        device->WaitForIdle();

        EXPECT_EQ(services.GetFeature<GameEngine::CBTTerrainECS::GITraceSceneFeature>(), nullptr)
            << "indoor session without terrain or water must not instantiate GITraceSceneFeature";
        tracer.StopSession();
    }

    // Part B: Outdoor pipeline with active CBT terrain + Ocean automatically pulls GITraceSceneFeature.
    RenderPipelineNodeRegistry registry;
    Nodes::RegisterEngineNodeTypes(registry);
    GameEngine::TerrainECS::RegisterTerrainPipelineNodes(registry);
    GameEngine::CBTTerrainECS::RegisterCBTPipelineNodes(registry);

    auto& terrainFeature = services.EnsureFeature<GameEngine::TerrainECS::TerrainRenderFeature>();
    ASSERT_TRUE(terrainFeature.Initialize(device.get()));
    auto& cbtFeature = services.EnsureFeature<GameEngine::CBTTerrainECS::CBTRenderFeature>();
    if (!cbtFeature.EnsureInitialized(*device, services))
        GTEST_SKIP() << "CBT kernels unavailable in staged test directory";

    const TextureHandle heights = UploadRidgeHeightTextureForLiveSession(*device, 65u);
    const auto destroyHeights =
        MakeScopeExit([dev = device.get(), heights]() { DestroyTextureIfValid(dev, heights); });
    ASSERT_TRUE(heights.IsValid());

    GameEngine::TerrainECS::TerrainInstanceInfo info{};
    info.Corner = GameEngine::TerrainECS::TerrainCorner(
        GameEngine::Mathematics::WorldPosition(0.0, 0.0, 0.0), 64.0f, 64.0f);
    info.SizeX = 64.0f;
    info.SizeZ = 64.0f;
    info.AuthoredSizeX = 64.0f;
    info.AuthoredSizeZ = 64.0f;
    info.HeightScale = 24.0f;
    info.WorldMaxY = 24.0f;
    info.HeightmapTexture = heights;
    info.RenderLayers = RenderLayerMask::All();
    info.Handle = {1u, 1u};
    terrainFeature.SetActiveTerrains({info});

    GameEngine::CBTTerrain::CBTClassifyDesc classify{};
    classify.TargetDepth = 10u;
    cbtFeature.SetActive(true, classify, 8.0f, GameEngine::Components::kNoTerrainSeaLevel,
                         GameEngine::CBTTerrainECS::CBTRenderFeature::DomainConfig{}, 0u);

    auto& ocean = services.EnsureFeature<GameEngine::Ocean::OceanRenderFeature>();
    ocean.SetHasOcean(true);
    GameEngine::Ocean::OceanParamsGPU oceanParams{};
    oceanParams.SeaLevel = 4.0f;
    oceanParams.DeepColor = ColorLinear(0.03f, 0.08f, 0.45f, 1.0f);
    oceanParams.SubSurfaceShallowCol = ColorLinear(0.05f, 0.20f, 0.65f, 1.0f);
    ocean.SetParams(oceanParams);

    const CameraData outdoorCam = MakeOutdoorPerspectiveCamera(
        Vector3(0.0f, 22.0f, 0.0f), Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f), 0.7f,
        1.0f);
    const CameraId camId = services.Views().AllocateCamera("GIOutdoorLiveCam");
    services.Views().SetCameraData(camId, outdoorCam, CameraRanges{0.25f, 2000.0f});
    const ViewId viewId = services.Views().AllocateView("GIOutdoorLiveView", camId, ViewPurpose::Game);
    services.Views().SetViewTargets(viewId, 64u, 64u, 1u, ViewClearConfig{});

    RenderPipelineInstance instance(services, registry);
    instance.SetBlueprint(MakeOutdoorTerrainBlueprint());

    GIReferenceSessionConfig outdoorCfg{};
    outdoorCfg.Mode = GIReferenceMode::Full;
    outdoorCfg.WorldId = 7u;
    outdoorCfg.Width = 16u;
    outdoorCfg.Height = 16u;
    outdoorCfg.TargetSamples = 8u;
    outdoorCfg.SamplesPerFrame = 4u;
    outdoorCfg.MaxBounces = 4u;
    outdoorCfg.SkyIntensityScale = 0.0f;
    outdoorCfg.Camera = outdoorCam;
    outdoorCfg.AirPoints = {{Vector3(0.0f, 18.0f, 0.0f), Vector3(0.0f, -1.0f, 0.0f), false}};
    ASSERT_TRUE(tracer.StartSession(outdoorCfg));

    TextureDesc colorDesc{};
    colorDesc.width = 64u;
    colorDesc.height = 64u;
    colorDesc.depth = 1u;
    colorDesc.mipLevels = 1u;
    colorDesc.arrayLayers = 1u;
    colorDesc.sampleCount = 1u;
    colorDesc.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
    colorDesc.usage = static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource |
                                            TextureUsage::TransferSrc | TextureUsage::TransferDst);
    colorDesc.debugName = "GIOutdoorLive.Color";

    TextureDesc depthDesc{};
    depthDesc.width = 64u;
    depthDesc.height = 64u;
    depthDesc.depth = 1u;
    depthDesc.mipLevels = 1u;
    depthDesc.arrayLayers = 1u;
    depthDesc.sampleCount = 1u;
    depthDesc.format = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
    depthDesc.usage = static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource);
    depthDesc.debugName = "GIOutdoorLive.Depth";

    const ExtractedLight sun = MakeDirectionalSun(
        Vector3(0.0f, -1.0f, 0.0f), ColorLinear(1.0f, 1.0f, 1.0f, 1.0f), 10.0f);

    uint64_t nextFrameIdx = 1u;
    GameEngine::Engine::Renderer::GIReferenceReadbackResult readback{};
    bool consumed = false;
    uint32_t terrainTicks = 0u;
    for (; terrainTicks < 10u && !consumed; ++terrainTicks, ++nextFrameIdx)
    {
        RenderGraph::RGFrame& frame = *rgStream.Frame;
        frame.BeginFrame(nextFrameIdx);
        const RenderGraph::RGTexture color = frame.ImportPersistentTexture("GIOutdoorLive.Color", colorDesc);
        const RenderGraph::RGTexture depth = frame.ImportPersistentTexture("GIOutdoorLive.Depth", depthDesc);
        services.BeginWorldDrawFrame();
        services.ResetWorldLights(outdoorCfg.WorldId);
        services.SubmitLight(outdoorCfg.WorldId, sun);
        services.FinalizeWorldLights(outdoorCfg.WorldId);
        services.Materials().FinalizeFrameBuffers();
        services.BuildWorldBatchKeys();
        sceneAS->BeginFrame();

        const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
        const std::vector<ViewDesc> views(services.Views().GetViews().begin(),
                                          services.Views().GetViews().end());
        instance.Declare(frame, targets, views);

        if (tracer.GetStatus().Complete)
            ASSERT_TRUE(tracer.RequestReadback());
        tracer.TickAccumulate(frame, services, sceneAS->BlasBecameReadyThisFrame());
        frame.MarkOutput(color);
        frame.Execute();
        tracer.OnFrameSubmittedRG(frame, frame.SubmissionToken());
        device->WaitForIdle();
        consumed = tracer.TryConsumeReadback(readback);
    }

    auto* giTraceScene = services.GetFeature<GameEngine::CBTTerrainECS::GITraceSceneFeature>();
    EXPECT_NE(giTraceScene, nullptr) << "outdoor session must automatically pull GITraceSceneFeature";
    ASSERT_TRUE(consumed);
    EXPECT_GE(terrainTicks, 3u) << "2x4 progressive accumulation plus readback must take >= 3 frames";
    ASSERT_EQ(readback.PrimaryHitDistance.size(), 16u * 16u);
    ASSERT_EQ(readback.AirPointIrradiance.size(), 1u);

    // Ridge crest at x=0 is 0.45 * 24 = 10.8 m -> center camera ray from y=22 hits at t ~ 11.2 m.
    const float centerDistance = readback.PrimaryHitDistance[(8u * 16u) + 8u];
    EXPECT_TRUE(std::isfinite(centerDistance));
    EXPECT_NEAR(centerDistance, 22.0f - 10.8f, 1.5f)
        << "live outdoor readback must return terrain ridge primary hit distance";
    EXPECT_GT(readback.MeanLuminance, 0.05);
    EXPECT_GT(readback.AirPointIrradiance[0].r + readback.AirPointIrradiance[0].g +
                  readback.AirPointIrradiance[0].b,
              0.1f);
    tracer.StopSession();

    // Part C: Exposed Ocean water above terrain flank (x = -28, h ~ 0.02 m < SeaLevel = 4 m),
    // followed by a SeaLevel edit that must reset accumulation and shift hit depth from 12 m to 10 m.
    {
        GIReferenceSessionConfig waterCfg = outdoorCfg;
        waterCfg.AirPoints.clear();
        waterCfg.Camera = MakeOutdoorPerspectiveCamera(
            Vector3(-28.0f, 16.0f, 0.0f), Vector3(-28.0f, 0.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f),
            0.15f, 1.0f);
        ASSERT_TRUE(tracer.StartSession(waterCfg));

        GameEngine::Engine::Renderer::GIReferenceReadbackResult waterRb1{};
        bool waterConsumed1 = false;
        for (uint32_t tick = 0u; tick < 10u && !waterConsumed1; ++tick, ++nextFrameIdx)
        {
            RenderGraph::RGFrame& frame = *rgStream.Frame;
            frame.BeginFrame(nextFrameIdx);
            const RenderGraph::RGTexture color =
                frame.ImportPersistentTexture("GIOutdoorLive.Color", colorDesc);
            const RenderGraph::RGTexture depth =
                frame.ImportPersistentTexture("GIOutdoorLive.Depth", depthDesc);
            services.BeginWorldDrawFrame();
            services.ResetWorldLights(waterCfg.WorldId);
            services.SubmitLight(waterCfg.WorldId, sun);
            services.FinalizeWorldLights(waterCfg.WorldId);
            services.Materials().FinalizeFrameBuffers();
            services.BuildWorldBatchKeys();
            sceneAS->BeginFrame();

            const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
            const std::vector<ViewDesc> views(services.Views().GetViews().begin(),
                                              services.Views().GetViews().end());
            instance.Declare(frame, targets, views);

            if (tracer.GetStatus().Complete)
                ASSERT_TRUE(tracer.RequestReadback());
            tracer.TickAccumulate(frame, services, sceneAS->BlasBecameReadyThisFrame());
            frame.MarkOutput(color);
            frame.Execute();
            tracer.OnFrameSubmittedRG(frame, frame.SubmissionToken());
            device->WaitForIdle();
            waterConsumed1 = tracer.TryConsumeReadback(waterRb1);
        }
        ASSERT_TRUE(waterConsumed1);
        ASSERT_EQ(waterRb1.PrimaryHitDistance.size(), 16u * 16u);
        EXPECT_NEAR(waterRb1.PrimaryHitDistance[(8u * 16u) + 8u], 12.0f, 0.25f)
            << "camera at y=16 above SeaLevel=4 must hit exposed Ocean water at distance 12 m";
        double waterR = 0.0;
        double waterB = 0.0;
        for (const ColorLinear& p : waterRb1.Pixels)
        {
            waterR += static_cast<double>(p.r);
            waterB += static_cast<double>(p.b);
        }
        EXPECT_GT(waterB, waterR * 3.0) << "exposed Ocean water must return blue diffuse radiance";

        // Raise SeaLevel from 4 m to 6 m without restarting session: accumulation must reset cleanly.
        oceanParams.SeaLevel = 6.0f;
        ocean.SetParams(oceanParams);

        bool sawResetAfterSeaLevelEdit = false;
        GameEngine::Engine::Renderer::GIReferenceReadbackResult waterRb2{};
        bool waterConsumed2 = false;
        for (uint32_t tick = 0u; tick < 10u && !waterConsumed2; ++tick, ++nextFrameIdx)
        {
            RenderGraph::RGFrame& frame = *rgStream.Frame;
            frame.BeginFrame(nextFrameIdx);
            const RenderGraph::RGTexture color =
                frame.ImportPersistentTexture("GIOutdoorLive.Color", colorDesc);
            const RenderGraph::RGTexture depth =
                frame.ImportPersistentTexture("GIOutdoorLive.Depth", depthDesc);
            services.BeginWorldDrawFrame();
            services.ResetWorldLights(waterCfg.WorldId);
            services.SubmitLight(waterCfg.WorldId, sun);
            services.FinalizeWorldLights(waterCfg.WorldId);
            services.Materials().FinalizeFrameBuffers();
            services.BuildWorldBatchKeys();
            sceneAS->BeginFrame();

            const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
            const std::vector<ViewDesc> views(services.Views().GetViews().begin(),
                                              services.Views().GetViews().end());
            instance.Declare(frame, targets, views);

            if (sawResetAfterSeaLevelEdit && tracer.GetStatus().Complete)
                ASSERT_TRUE(tracer.RequestReadback());
            tracer.TickAccumulate(frame, services, sceneAS->BlasBecameReadyThisFrame());
            if (tick == 0u)
            {
                const auto st = tracer.GetStatus();
                EXPECT_LT(st.SampleCount, waterCfg.TargetSamples)
                    << "SeaLevel edit must reset m_SampleCount on a completed session";
                EXPECT_FALSE(st.Complete);
                sawResetAfterSeaLevelEdit = true;
            }
            frame.MarkOutput(color);
            frame.Execute();
            tracer.OnFrameSubmittedRG(frame, frame.SubmissionToken());
            device->WaitForIdle();
            waterConsumed2 = tracer.TryConsumeReadback(waterRb2);
        }
        ASSERT_TRUE(waterConsumed2);
        ASSERT_EQ(waterRb2.PrimaryHitDistance.size(), 16u * 16u);
        EXPECT_NEAR(waterRb2.PrimaryHitDistance[(8u * 16u) + 8u], 10.0f, 0.25f)
            << "after raising SeaLevel to 6 m, water hit distance must update from 12 m to 10 m";
        tracer.StopSession();
    }

    // Part D: Indoor-after-outdoor Class 0 skip, unedited spherical planet tracing, and edited-planet refusal.
    {
        ASSERT_NE(giTraceScene, nullptr);
        cbtFeature.SetActive(false, classify, 8.0f, GameEngine::Components::kNoTerrainSeaLevel,
                             GameEngine::CBTTerrainECS::CBTRenderFeature::DomainConfig{}, 0u);
        ocean.SetHasOcean(false);

        GIReferenceSessionConfig indoorAfterCfg{};
        indoorAfterCfg.Mode = GIReferenceMode::Full;
        indoorAfterCfg.Width = 8u;
        indoorAfterCfg.Height = 8u;
        indoorAfterCfg.TargetSamples = 2u;
        indoorAfterCfg.SamplesPerFrame = 2u;
        indoorAfterCfg.MaxBounces = 4u;
        indoorAfterCfg.Camera = MakeOutdoorPerspectiveCamera(
            Vector3(0.0f, 2.0f, -4.0f), Vector3(0.0f, 2.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f),
            1.0f, 1.0f);
        ASSERT_TRUE(tracer.StartSession(indoorAfterCfg));

        RenderGraph::RGFrame& frame = *rgStream.Frame;
        frame.BeginFrame(nextFrameIdx++);
        services.BeginWorldDrawFrame();
        services.Materials().FinalizeFrameBuffers();
        sceneAS->BeginFrame();
        tracer.TickAccumulate(frame, services, sceneAS->BlasBecameReadyThisFrame());
        EXPECT_FALSE(GameEngine::CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(services))
            << "indoor session after outdoor session must not see traceable terrain or water";
        EXPECT_EQ(CountRGPassesWithPrefix(frame, "GI.TerrainClipmap."), 0u);
        EXPECT_EQ(CountRGPassesWithPrefix(frame, "GI.WaterPlanes."), 0u);
        frame.Execute();
        tracer.OnFrameSubmittedRG(frame, frame.SubmissionToken());
        device->WaitForIdle();
        tracer.StopSession();

        // Unedited spherical CBT planet (no water) pulls GI.TerrainClipmap.* and traces the planet ground cleanly.
        GameEngine::CBTTerrainECS::CBTRenderFeature::DomainConfig sphericalDomain{};
        sphericalDomain.DomainMode = GameEngine::CBTTerrain::kDomainSpherical;
        sphericalDomain.PlanetRadius = 2000.0f;
        sphericalDomain.ReliefAmplitude = 0.0f;
        sphericalDomain.ReliefFrequency = 1.0f;
        sphericalDomain.ReliefOctaves = 1u;
        sphericalDomain.PlanetCenter = GameEngine::Mathematics::WorldPosition(0.0, -2000.0, 0.0);
        cbtFeature.SetActive(true, classify, 8.0f, GameEngine::Components::kNoTerrainSeaLevel,
                             sphericalDomain, 0u);
        EXPECT_TRUE(GameEngine::CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(services))
            << "spherical CBT planet must be reported as traceable terrain";

        const CameraData sphereCam = MakeOutdoorPerspectiveCamera(
            Vector3(0.0f, 20.0f, 0.0f), Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f),
            0.7f, 1.0f);
        services.Views().SetCameraData(camId, sphereCam, CameraRanges{0.25f, 4000.0f});

        GIReferenceSessionConfig sphereCfg = outdoorCfg;
        sphereCfg.Width = 8u;
        sphereCfg.Height = 8u;
        sphereCfg.TargetSamples = 4u;
        sphereCfg.SamplesPerFrame = 2u;
        sphereCfg.AirPoints.clear();
        sphereCfg.Camera = sphereCam;
        ASSERT_TRUE(tracer.StartSession(sphereCfg));

        bool sawSphericalClipmapPass = false;
        GameEngine::Engine::Renderer::GIReferenceReadbackResult sphereRb{};
        bool sphereConsumed = false;
        for (uint32_t tick = 0u; tick < 10u && !sphereConsumed; ++tick, ++nextFrameIdx)
        {
            frame.BeginFrame(nextFrameIdx);
            const RenderGraph::RGTexture color =
                frame.ImportPersistentTexture("GIOutdoorLive.Color", colorDesc);
            const RenderGraph::RGTexture depth =
                frame.ImportPersistentTexture("GIOutdoorLive.Depth", depthDesc);
            services.BeginWorldDrawFrame();
            services.ResetWorldLights(sphereCfg.WorldId);
            services.SubmitLight(sphereCfg.WorldId, sun);
            services.FinalizeWorldLights(sphereCfg.WorldId);
            services.Materials().FinalizeFrameBuffers();
            services.BuildWorldBatchKeys();
            sceneAS->BeginFrame();

            const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
            const std::vector<ViewDesc> views(services.Views().GetViews().begin(),
                                              services.Views().GetViews().end());
            instance.Declare(frame, targets, views);

            if (tracer.GetStatus().Complete)
                ASSERT_TRUE(tracer.RequestReadback());
            tracer.TickAccumulate(frame, services, sceneAS->BlasBecameReadyThisFrame());
            if (tick == 0u)
                sawSphericalClipmapPass = CountRGPassesWithPrefix(frame, "GI.TerrainClipmap.") > 0u;
            else
                EXPECT_EQ(CountRGPassesWithPrefix(frame, "GI.WaterPlanes."), 0u);
            frame.MarkOutput(color);
            frame.Execute();
            tracer.OnFrameSubmittedRG(frame, frame.SubmissionToken());
            device->WaitForIdle();
            sphereConsumed = tracer.TryConsumeReadback(sphereRb);
        }
        EXPECT_TRUE(sawSphericalClipmapPass)
            << "spherical planet session must pull GI.TerrainClipmap.* passes";
        ASSERT_TRUE(sphereConsumed);
        ASSERT_EQ(sphereRb.PrimaryHitDistance.size(), 8u * 8u);
        EXPECT_NEAR(sphereRb.PrimaryHitDistance[(4u * 8u) + 4u], 20.0f, 0.5f)
            << "camera 20 m above smooth spherical planet pole must hit the planet ground at ~20 m";
        EXPECT_GT(sphereRb.MeanLuminance, 0.05);
        tracer.StopSession();

        // Edited-page spherical CBT planet with NO water must pass HasTraceableTerrainOrWater so
        // TryDeclareActiveTerrainClipmap refuses it with 0 clipmap passes, 1 warning across ticks, and 0 warm allocs.
        GameEngine::TerrainECS::PlanetPagedRequest editedPlanetReq =
            GameEngine::TerrainECS::Test::FlatPlanetRequest(/*gpuPages=*/true);
        const uint32_t editedFaceSamples = editedPlanetReq.Shape.FaceSamples;
        const std::vector<GameEngine::PageStreaming::PageStoreLevel> editedLevels =
            GameEngine::PageStreaming::BuildPageStoreLevels(editedFaceSamples, editedFaceSamples);
        const GameEngine::PageStreaming::PageSampleRect editedBump{64u, 64u, 64u, 64u};
        const GameEngine::float32 editedDelta = 5.0f;
        auto editedOverlay = std::make_shared<GameEngine::PageStreaming::HeightPageLayer>(
            GameEngine::PageStreaming::kPageStoreMaxFaces, editedLevels);
        editedOverlay->WriteLevel0(/*face=*/2u, editedBump,
                                   std::span<const GameEngine::float32>(&editedDelta, 1u));
        editedPlanetReq.Overlay = editedOverlay;
        editedPlanetReq.OverlayVersion = 1u;
        editedPlanetReq.OverlayChanged[2u] = editedBump;
        editedPlanetReq.OverlayChangedSince = 0u;

        GameEngine::TerrainECS::TerrainInstanceInfo editedInfo = info;
        editedInfo.Handle = {editedPlanetReq.RenderTerrain, 1u};
        terrainFeature.SetActiveTerrains({editedInfo});

        sphericalDomain.PlanetEntity = editedPlanetReq.Planet;
        sphericalDomain.PlanetRadius = static_cast<float>(editedPlanetReq.Shape.ReferenceRadius);
        sphericalDomain.PlanetCenter = GameEngine::Mathematics::WorldPosition(0.0, -editedPlanetReq.Shape.ReferenceRadius, 0.0);
        cbtFeature.SetActive(true, classify, 8.0f, GameEngine::Components::kNoTerrainSeaLevel,
                             sphericalDomain, 0u);
        ocean.SetHasOcean(false);

        GameEngine::TerrainECS::TerrainPages editedPages(
            nullptr,
            GameEngine::TerrainECS::HeightPageProfile{64u, GameEngine::TerrainECS::kDesktopHeightPages.DenseTableWords},
            GameEngine::TerrainECS::DesktopSurfacePageProfile());
        const Vector3 editedPlanetCam{0.0f, static_cast<float>(editedPlanetReq.Shape.ReferenceRadius + 20.0), 0.0f};
        const GameEngine::TerrainECS::PageLevelView editedPageView =
            GameEngine::TerrainECS::MakePageLevelView(GameEngine::TerrainECS::kPageLevelReferenceRows, 1.0f, 11.0f);
        editedPages.Update(1u, 1.0f / 60.0f, false, 2u);
        for (uint64_t step = 2u;
             step < 30u && (editedPages.Uploads().empty() ||
                            editedPages.PackedTable(editedPlanetReq.RenderTerrain) == nullptr);
             ++step)
        {
            editedPages.RequestPlanet(editedPlanetReq, std::span<const Vector3>(&editedPlanetCam, 1u), editedPageView);
            editedPages.Update(step, 1.0f / 60.0f, false, 2u);
        }
        ASSERT_FALSE(editedPages.Uploads().empty());
        ASSERT_NE(editedPages.PackedTable(editedPlanetReq.RenderTerrain), nullptr);

        auto& pageFeature = services.EnsureFeature<GameEngine::TerrainECS::TerrainPageFeature>();
        pageFeature.Publish(editedPages);

        // Execute one pipeline frame so TerrainUploadNode clears and populates the height page cache on GPU.
        {
            frame.BeginFrame(nextFrameIdx++);
            const RenderGraph::RGTexture color = frame.ImportPersistentTexture("GIOutdoorLive.Color", colorDesc);
            const RenderGraph::RGTexture depth = frame.ImportPersistentTexture("GIOutdoorLive.Depth", depthDesc);
            services.BeginWorldDrawFrame();
            services.Materials().FinalizeFrameBuffers();
            services.BuildWorldBatchKeys();
            const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
            const std::vector<ViewDesc> views(services.Views().GetViews().begin(),
                                              services.Views().GetViews().end());
            instance.Declare(frame, targets, views);
            frame.MarkOutput(color);
            frame.Execute();
            device->WaitForIdle();
        }

        GIReferenceSessionConfig editedSphereCfg = sphereCfg;
        editedSphereCfg.TargetSamples = 8u;
        editedSphereCfg.SamplesPerFrame = 2u;
        ASSERT_TRUE(tracer.StartSession(editedSphereCfg));

        std::vector<std::string> editedWarnings;
        uint64_t warmRefusedAllocs = ~0ull;
        {
            GameEngine::TestLog::ScopedEngineLogCapture logCapture(&editedWarnings, ::Logger::LogLevel::Warning);
            for (uint32_t tick = 0u; tick < 3u; ++tick, ++nextFrameIdx)
            {
                frame.BeginFrame(nextFrameIdx);
                const RenderGraph::RGTexture color = frame.ImportPersistentTexture("GIOutdoorLive.Color", colorDesc);
                const RenderGraph::RGTexture depth = frame.ImportPersistentTexture("GIOutdoorLive.Depth", depthDesc);
                services.BeginWorldDrawFrame();
                services.ResetWorldLights(editedSphereCfg.WorldId);
                services.SubmitLight(editedSphereCfg.WorldId, sun);
                services.FinalizeWorldLights(editedSphereCfg.WorldId);
                services.Materials().FinalizeFrameBuffers();
                services.BuildWorldBatchKeys();
                sceneAS->BeginFrame();

                const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
                const std::vector<ViewDesc> views(services.Views().GetViews().begin(),
                                                  services.Views().GetViews().end());
                instance.Declare(frame, targets, views);

                ASSERT_TRUE(cbtFeature.GetDrawPageCache().IsValid())
                    << "edited spherical planet must be actively reading GPU height pages";
                EXPECT_TRUE(GameEngine::CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(services))
                    << "edited spherical planet without water must pass HasTraceableTerrainOrWater";
                tracer.TickAccumulate(frame, services, sceneAS->BlasBecameReadyThisFrame());
                EXPECT_EQ(CountRGPassesWithPrefix(frame, "GI.TerrainClipmap."), 0u);
                EXPECT_EQ(CountRGPassesWithPrefix(frame, "GI.WaterPlanes."), 0u);
                frame.MarkOutput(color);
                frame.Execute();
                tracer.OnFrameSubmittedRG(frame, frame.SubmissionToken());
                device->WaitForIdle();
            }
            ::Logger::Log::Flush();
        }
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(
                      editedWarnings, "reference rays see no ground on this planet; water still traces"),
                  1u)
            << "live no-water edited spherical planet session must emit exactly 1 user-facing refusal warning";

        // Warm refused frame allocation check (tick 3): gate + refused DeclareForConsumer must allocate 0 bytes.
        {
            frame.BeginFrame(nextFrameIdx++);
            const RenderGraph::RGTexture color = frame.ImportPersistentTexture("GIOutdoorLive.Color", colorDesc);
            const RenderGraph::RGTexture depth = frame.ImportPersistentTexture("GIOutdoorLive.Depth", depthDesc);
            services.BeginWorldDrawFrame();
            services.ResetWorldLights(editedSphereCfg.WorldId);
            services.SubmitLight(editedSphereCfg.WorldId, sun);
            services.FinalizeWorldLights(editedSphereCfg.WorldId);
            services.Materials().FinalizeFrameBuffers();
            services.BuildWorldBatchKeys();
            sceneAS->BeginFrame();

            const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
            const std::vector<ViewDesc> views(services.Views().GetViews().begin(),
                                              services.Views().GetViews().end());
            instance.Declare(frame, targets, views);

            const GameEngine::CBTTerrainECS::GITraceSceneRequest warmReq{
                GameEngine::Mathematics::Vector3Int{0, 0, 0},
                GameEngine::Mathematics::WorldPosition(0.0, 20.0, 0.0)};
            {
                const GameEngine::Memory::AllocationCountScope scope(
                    GameEngine::Memory::CountWindow::ThisThread);
                const bool gate =
                    GameEngine::CBTTerrainECS::GITraceSceneFeature::HasTraceableTerrainOrWater(services);
                const GameEngine::CBTTerrainECS::GITraceSceneFrame warmScene =
                    giTraceScene->DeclareForConsumer(services, frame, warmReq);
                warmRefusedAllocs = scope.Count();
                EXPECT_TRUE(gate);
                EXPECT_FALSE(warmScene.HasTerrainClipmap());
            }
            tracer.TickAccumulate(frame, services, sceneAS->BlasBecameReadyThisFrame());
            EXPECT_EQ(CountRGPassesWithPrefix(frame, "GI.TerrainClipmap."), 0u);
            frame.MarkOutput(color);
            frame.Execute();
            tracer.OnFrameSubmittedRG(frame, frame.SubmissionToken());
            device->WaitForIdle();
        }
        EXPECT_EQ(warmRefusedAllocs, 0u) << "warm refused spherical frame must allocate 0 bytes on heap";
        ::testing::Test::RecordProperty("LiveWarmRefusedSphericalAllocs", std::to_string(warmRefusedAllocs));
        tracer.StopSession();
    }
}

// Verifies outdoor captures refuse camera or air points at 1,000 km from the world origin with an
// actionable 128 km error message, while indoor captures and outdoor captures within 128 km proceed.
TEST(GIReferenceSessionLifecycleTests, OutdoorOriginDistanceLimitRefusesAt1000KmAndAllowsIndoorAndWithinLimit)
{
    std::string skipReason;
    auto device = CreateValidatedRayQueryDevice(skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    const auto shutdownDevice =
        MakeScopeExit([dev = device.get()]() { ShutdownValidatedDevice(dev); });

    RenderServices services;
    ASSERT_TRUE(services.Initialize(device.get()));
    const auto shutdownServices = MakeScopeExit([rs = &services]() { rs->Shutdown(); });

    SceneAccelerationStructureService* sceneAS = services.EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    auto& tracer = services.EnsureFeature<GIReferencePathTracer>();
    ASSERT_TRUE(tracer.Initialize(device.get(), sceneAS, services.GetGPUScene(),
                                  &services.GetMeshGPURegistry(), &services.Materials()));
    const auto stopTracer = MakeScopeExit([t = &tracer]() { t->StopSession(); });

    constexpr double kOneThousandKm = 1000000.0;
    GIReferenceSessionConfig farCameraCfg{};
    farCameraCfg.Mode = GIReferenceMode::Full;
    farCameraCfg.Width = 8u;
    farCameraCfg.Height = 8u;
    farCameraCfg.TargetSamples = 2u;
    farCameraCfg.SamplesPerFrame = 2u;
    farCameraCfg.MaxBounces = 4u;
    farCameraCfg.Camera = MakeOutdoorPerspectiveCamera(
        Vector3(static_cast<float>(kOneThousandKm), 20.0f, 0.0f),
        Vector3(static_cast<float>(kOneThousandKm), 0.0f, 0.0f),
        Vector3(0.0f, 0.0f, 1.0f), 0.7f, 1.0f);
    GameEngine::Engine::Renderer::SetCameraEye(
        farCameraCfg.Camera, GameEngine::Mathematics::WorldPosition(kOneThousandKm, 20.0, 0.0));

    // Indoor (no planar CBT terrain and no Ocean): 1,000 km is allowed.
    std::string error;
    EXPECT_TRUE(GIReferencePathTracer::ValidateOutdoorOriginDistance(services, farCameraCfg, error))
        << error;
    EXPECT_TRUE(error.empty());

    // Activate Ocean water -> outdoor distance limit applies.
    auto& ocean = services.EnsureFeature<GameEngine::Ocean::OceanRenderFeature>();
    ocean.SetHasOcean(true);

    // Outdoor camera at 1,000 km must be refused with the 128 km limit and actionable fix.
    EXPECT_FALSE(GIReferencePathTracer::ValidateOutdoorOriginDistance(services, farCameraCfg, error));
    EXPECT_NE(error.find("128 km"), std::string::npos) << error;
    EXPECT_NE(error.find("Move the camera and air points within 128 km"), std::string::npos) << error;

    // Outdoor camera at origin with an air point at 1,000 km must also be refused.
    GIReferenceSessionConfig farAirCfg = farCameraCfg;
    farAirCfg.Camera = MakeOutdoorPerspectiveCamera(
        Vector3(0.0f, 20.0f, 0.0f), Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f), 0.7f, 1.0f);
    farAirCfg.AirPoints = {{Vector3(0.0f, 20.0f, static_cast<float>(kOneThousandKm)),
                            Vector3(0.0f, 1.0f, 0.0f), false}};
    EXPECT_FALSE(GIReferencePathTracer::ValidateOutdoorOriginDistance(services, farAirCfg, error));
    EXPECT_NE(error.find("airPoints[0]"), std::string::npos) << error;
    EXPECT_NE(error.find("128 km"), std::string::npos) << error;

    // Outdoor camera and air point within 128 km must be accepted.
    GIReferenceSessionConfig withinLimitCfg = farCameraCfg;
    withinLimitCfg.Camera = MakeOutdoorPerspectiveCamera(
        Vector3(100000.0f, 20.0f, 0.0f), Vector3(100000.0f, 0.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f),
        0.7f, 1.0f);
    GameEngine::Engine::Renderer::SetCameraEye(
        withinLimitCfg.Camera, GameEngine::Mathematics::WorldPosition(100000.0, 20.0, 0.0));
    withinLimitCfg.AirPoints = {{Vector3(100000.0f, 20.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), false}};
    EXPECT_TRUE(GIReferencePathTracer::ValidateOutdoorOriginDistance(services, withinLimitCfg, error))
        << error;

    // Live TickAccumulate at 1,000 km on an outdoor scene refuses accumulation, blocks RequestReadback,
    // skips GITraceSceneFeature declaration, and logs an actionable error.
    RenderGraph::RGWindowFrame rgStream = RenderGraph::MakeWindowRGFrame(*device);
    ASSERT_NE(rgStream.Frame, nullptr);
    const auto resetStream = MakeScopeExit([stream = &rgStream]() { stream->Frame.reset(); });

    std::vector<std::string> errorLines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture logCapture(&errorLines, ::Logger::LogLevel::Error);
        ASSERT_TRUE(tracer.StartSession(farCameraCfg));

        RenderGraph::RGFrame& frame = *rgStream.Frame;
        frame.BeginFrame(0u);
        services.BeginWorldDrawFrame();
        services.Materials().FinalizeFrameBuffers();
        sceneAS->BeginFrame();
        tracer.TickAccumulate(frame, services, sceneAS->BlasBecameReadyThisFrame());
        EXPECT_EQ(CountRGPassesWithPrefix(frame, "GI.TerrainClipmap."), 0u);
        EXPECT_EQ(CountRGPassesWithPrefix(frame, "GI.WaterPlanes."), 0u);
        frame.Execute();
        tracer.OnFrameSubmittedRG(frame, frame.SubmissionToken());
        device->WaitForIdle();

        EXPECT_EQ(tracer.GetStatus().SampleCount, 0u);
        EXPECT_FALSE(tracer.GetLastError().empty());
        EXPECT_NE(tracer.GetLastError().find("128 km"), std::string::npos) << tracer.GetLastError();
        EXPECT_FALSE(tracer.RequestReadback());
        EXPECT_EQ(services.GetFeature<GameEngine::CBTTerrainECS::GITraceSceneFeature>(), nullptr);
        ::Logger::Log::Flush();
    }
    EXPECT_GT(GameEngine::TestLog::CountLinesContaining(errorLines, "128 km"), 0u);
}

namespace
{

void RunOutdoorTerrainCapture(IDevice& device, RenderGraph::RGFrame& frame, uint64_t& nextFrameIdx,
                              RenderServices& services, SceneAccelerationStructureService& sceneAS,
                              GameEngine::Engine::Renderer::Pipeline::RenderPipelineInstance& instance,
                              GIReferencePathTracer& tracer, ViewId viewId,
                              const TextureDesc& colorDesc, const TextureDesc& depthDesc,
                              const ExtractedLight& sun, const GIReferenceSessionConfig& cfg,
                              GameEngine::Engine::Renderer::GIReferenceReadbackResult& outRb)
{
    ASSERT_TRUE(tracer.StartSession(cfg));
    bool consumed = false;
    for (uint32_t tick = 0u; tick < 10u && !consumed; ++tick, ++nextFrameIdx)
    {
        frame.BeginFrame(nextFrameIdx);
        const RenderGraph::RGTexture color =
            frame.ImportPersistentTexture("GITerrainCounter.Color", colorDesc);
        const RenderGraph::RGTexture depth =
            frame.ImportPersistentTexture("GITerrainCounter.Depth", depthDesc);
        services.BeginWorldDrawFrame();
        services.ResetWorldLights(cfg.WorldId);
        services.SubmitLight(cfg.WorldId, sun);
        services.FinalizeWorldLights(cfg.WorldId);
        services.Materials().FinalizeFrameBuffers();
        services.BuildWorldBatchKeys();
        sceneAS.BeginFrame();

        using GameEngine::Engine::Renderer::Pipeline::ViewTargetsRG;
        const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
        const std::vector<ViewDesc> views(services.Views().GetViews().begin(),
                                          services.Views().GetViews().end());
        instance.Declare(frame, targets, views);

        if (tracer.GetStatus().Complete)
            ASSERT_TRUE(tracer.RequestReadback());
        tracer.TickAccumulate(frame, services, sceneAS.BlasBecameReadyThisFrame());
        frame.MarkOutput(color);
        frame.Execute();
        tracer.OnFrameSubmittedRG(frame, frame.SubmissionToken());
        device.WaitForIdle();
        consumed = tracer.TryConsumeReadback(outRb);
    }
    ASSERT_TRUE(consumed);
    tracer.StopSession();
}

struct LiveOutdoorRidgeTerrainHarness
{
    std::unique_ptr<IDevice> Device;
    bool TerrainServiceInitialized = false;
    std::unique_ptr<RenderServices> Services;
    bool ServicesInitialized = false;
    SceneAccelerationStructureService* SceneAS = nullptr;
    std::unique_ptr<GameEngine::Engine::Renderer::Pipeline::RenderPipelineNodeRegistry> Registry;
    TextureHandle Heights{};
    CameraData ObliqueCam{};
    ViewId View{};
    std::unique_ptr<GameEngine::Engine::Renderer::Pipeline::RenderPipelineInstance> Instance;
    GIReferencePathTracer* Tracer = nullptr;
    RenderGraph::RGWindowFrame RGStream{};
    std::string CamName;
    std::string ViewName;
    std::string ColorName;
    std::string DepthName;
    TextureDesc ColorDesc{};
    TextureDesc DepthDesc{};
    ExtractedLight Sun{};
    uint64_t NextFrameIdx = 0u;

    LiveOutdoorRidgeTerrainHarness() = default;
    LiveOutdoorRidgeTerrainHarness(const LiveOutdoorRidgeTerrainHarness&) = delete;
    LiveOutdoorRidgeTerrainHarness& operator=(const LiveOutdoorRidgeTerrainHarness&) = delete;

    ~LiveOutdoorRidgeTerrainHarness()
    {
        RGStream.Frame.reset();
        RGStream.UploadRing.reset();
        RGStream.TransientPool.reset();
        RGStream.PersistentPool.reset();
        if (Tracer)
            Tracer->StopSession();
        Instance.reset();
        DestroyTextureIfValid(Device.get(), Heights);
        Registry.reset();
        if (ServicesInitialized && Services)
            Services->Shutdown();
        Services.reset();
        if (TerrainServiceInitialized)
            GameEngine::TerrainECS::TerrainService::Shutdown();
        if (Device)
            ShutdownValidatedDevice(Device.get());
    }

    bool Initialize(std::string_view namePrefix, std::string& outSkipReason)
    {
        using namespace GameEngine::Engine::Renderer::Pipeline;

        Device = CreateValidatedRayQueryDevice(outSkipReason);
        if (!Device)
            return false;

        GameEngine::TerrainECS::TerrainService::Initialize();
        TerrainServiceInitialized = true;

        Services = std::make_unique<RenderServices>();
        if (!Services->Initialize(Device.get()))
        {
            ADD_FAILURE() << "RenderServices::Initialize failed";
            return false;
        }
        ServicesInitialized = true;

        SceneAS = Services->EnsureSceneAccelerationStructureService();
        if (!SceneAS)
        {
            ADD_FAILURE() << "SceneAccelerationStructureService unavailable";
            return false;
        }

        Registry = std::make_unique<RenderPipelineNodeRegistry>();
        Nodes::RegisterEngineNodeTypes(*Registry);
        GameEngine::TerrainECS::RegisterTerrainPipelineNodes(*Registry);
        GameEngine::CBTTerrainECS::RegisterCBTPipelineNodes(*Registry);

        auto& terrainFeature = Services->EnsureFeature<GameEngine::TerrainECS::TerrainRenderFeature>();
        if (!terrainFeature.Initialize(Device.get()))
        {
            ADD_FAILURE() << "TerrainRenderFeature::Initialize failed";
            return false;
        }
        auto& cbtFeature = Services->EnsureFeature<GameEngine::CBTTerrainECS::CBTRenderFeature>();
        if (!cbtFeature.EnsureInitialized(*Device, *Services))
        {
            outSkipReason = "CBT kernels unavailable in staged test directory";
            return false;
        }

        Heights = UploadRidgeHeightTextureForLiveSession(*Device, 65u);
        if (!Heights.IsValid())
        {
            ADD_FAILURE() << "UploadRidgeHeightTextureForLiveSession failed";
            return false;
        }

        GameEngine::TerrainECS::TerrainInstanceInfo info{};
        info.Corner = GameEngine::TerrainECS::TerrainCorner(
            GameEngine::Mathematics::WorldPosition(0.0, 0.0, 0.0), 64.0f, 64.0f);
        info.SizeX = 64.0f;
        info.SizeZ = 64.0f;
        info.AuthoredSizeX = 64.0f;
        info.AuthoredSizeZ = 64.0f;
        info.HeightScale = 24.0f;
        info.WorldMaxY = 24.0f;
        info.HeightmapTexture = Heights;
        info.RenderLayers = RenderLayerMask::All();
        info.Handle = {1u, 1u};
        terrainFeature.SetActiveTerrains({info});

        GameEngine::CBTTerrain::CBTClassifyDesc classify{};
        classify.TargetDepth = 10u;
        cbtFeature.SetActive(true, classify, 8.0f, GameEngine::Components::kNoTerrainSeaLevel,
                             GameEngine::CBTTerrainECS::CBTRenderFeature::DomainConfig{}, 0u);

        ObliqueCam = MakeOutdoorPerspectiveCamera(
            Vector3(-24.0f, 18.0f, -24.0f), Vector3(12.0f, 4.0f, 12.0f),
            Vector3(0.0f, 1.0f, 0.0f), 0.8f, 1.0f);
        CamName = std::string(namePrefix) + "Cam";
        ViewName = std::string(namePrefix) + "View";
        const CameraId camId = Services->Views().AllocateCamera(CamName.c_str());
        Services->Views().SetCameraData(camId, ObliqueCam, CameraRanges{0.25f, 2000.0f});
        View = Services->Views().AllocateView(ViewName.c_str(), camId, ViewPurpose::Game);
        Services->Views().SetViewTargets(View, 64u, 64u, 1u, ViewClearConfig{});

        Instance = std::make_unique<RenderPipelineInstance>(*Services, *Registry);
        Instance->SetBlueprint(MakeOutdoorTerrainBlueprint());

        Tracer = &Services->EnsureFeature<GIReferencePathTracer>();
        if (!Tracer->Initialize(Device.get(), SceneAS, Services->GetGPUScene(),
                                &Services->GetMeshGPURegistry(), &Services->Materials()))
        {
            ADD_FAILURE() << "GIReferencePathTracer::Initialize failed";
            return false;
        }

        RGStream = RenderGraph::MakeWindowRGFrame(*Device);
        if (!RGStream.Frame)
        {
            ADD_FAILURE() << "MakeWindowRGFrame returned null";
            return false;
        }

        ColorName = std::string(namePrefix) + ".Color";
        DepthName = std::string(namePrefix) + ".Depth";

        ColorDesc.width = 64u;
        ColorDesc.height = 64u;
        ColorDesc.depth = 1u;
        ColorDesc.mipLevels = 1u;
        ColorDesc.arrayLayers = 1u;
        ColorDesc.sampleCount = 1u;
        ColorDesc.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
        ColorDesc.usage = static_cast<uint32_t>(TextureUsage::RenderTarget |
                                                TextureUsage::ShaderResource |
                                                TextureUsage::TransferSrc | TextureUsage::TransferDst);
        ColorDesc.debugName = ColorName.c_str();

        DepthDesc.width = 64u;
        DepthDesc.height = 64u;
        DepthDesc.depth = 1u;
        DepthDesc.mipLevels = 1u;
        DepthDesc.arrayLayers = 1u;
        DepthDesc.sampleCount = 1u;
        DepthDesc.format = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
        DepthDesc.usage = static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource);
        DepthDesc.debugName = DepthName.c_str();

        Sun = MakeDirectionalSun(Vector3(0.3f, -1.0f, 0.2f), ColorLinear(1.0f, 1.0f, 1.0f, 1.0f),
                                 10.0f);
        return true;
    }

    void Capture(const GIReferenceSessionConfig& cfg,
                 GameEngine::Engine::Renderer::GIReferenceReadbackResult& outRb)
    {
        RunOutdoorTerrainCapture(*Device, *RGStream.Frame, NextFrameIdx, *Services, *SceneAS,
                                 *Instance, *Tracer, View, ColorDesc, DepthDesc, Sun, cfg, outRb);
    }
};

}  // namespace

// Verifies unresolved terrain step-cap and back-facing terminations are counted on the GPU, read back
// in GIReferenceReadbackResult, and logged as an actionable warning, while default 160 steps stay clean.
TEST(GIReferenceSessionLifecycleTests, TerrainCountersReportStepCapAndBackFacingAndStayZeroAtDefaultSteps)
{
    LiveOutdoorRidgeTerrainHarness harness;
    std::string skipReason;
    if (!harness.Initialize("GITerrainCounter", skipReason))
    {
        if (!skipReason.empty())
            GTEST_SKIP() << skipReason;
        return;
    }

    // Part A: MaxMarchSteps = 2 forces step-cap terminations and emits an actionable warning.
    {
        GIReferenceSessionConfig cappedCfg{};
        cappedCfg.Mode = GIReferenceMode::Full;
        cappedCfg.WorldId = 9u;
        cappedCfg.Width = 16u;
        cappedCfg.Height = 16u;
        cappedCfg.TargetSamples = 4u;
        cappedCfg.SamplesPerFrame = 4u;
        cappedCfg.MaxBounces = 4u;
        cappedCfg.TerrainMaxMarchSteps = 2u;
        cappedCfg.SkyIntensityScale = 0.0f;
        cappedCfg.Camera = harness.ObliqueCam;

        std::vector<std::string> warnings;
        GameEngine::Engine::Renderer::GIReferenceReadbackResult cappedRb{};
        {
            GameEngine::TestLog::ScopedEngineLogCapture capture(&warnings, ::Logger::LogLevel::Warning);
            harness.Capture(cappedCfg, cappedRb);
            ::Logger::Log::Flush();
        }
        EXPECT_GT(cappedRb.TerrainStepCapTerminations, 0u)
            << "MaxMarchSteps=2 across the terrain ridge must record step-cap terminations";
        EXPECT_GT(GameEngine::TestLog::CountLinesContaining(warnings, "stepCapTerminations="), 0u)
            << "non-zero TerrainStepCapTerminations must emit an actionable warning";
    }

    // Part B: Default MaxMarchSteps (160) resolves the same view with zero unresolved events and no warning.
    {
        GIReferenceSessionConfig defaultCfg{};
        defaultCfg.Mode = GIReferenceMode::Full;
        defaultCfg.WorldId = 9u;
        defaultCfg.Width = 16u;
        defaultCfg.Height = 16u;
        defaultCfg.TargetSamples = 4u;
        defaultCfg.SamplesPerFrame = 4u;
        defaultCfg.MaxBounces = 4u;
        defaultCfg.TerrainMaxMarchSteps = 0u;
        defaultCfg.SkyIntensityScale = 0.0f;
        defaultCfg.Camera = harness.ObliqueCam;

        std::vector<std::string> warnings;
        GameEngine::Engine::Renderer::GIReferenceReadbackResult defaultRb{};
        {
            GameEngine::TestLog::ScopedEngineLogCapture capture(&warnings, ::Logger::LogLevel::Warning);
            ::Logger::Log::Warning("GITerrainCounterSinkLiveProbe");
            harness.Capture(defaultCfg, defaultRb);
            ::Logger::Log::Flush();
        }
        ASSERT_GT(GameEngine::TestLog::CountLinesContaining(warnings, "GITerrainCounterSinkLiveProbe"), 0u);
        EXPECT_EQ(defaultRb.TerrainStepCapTerminations, 0u)
            << "default 160 march steps must resolve the ridge cleanly with zero step-cap terminations";
        EXPECT_EQ(defaultRb.TerrainBackFacingTerminations, 0u)
            << "above-terrain camera at default march steps must record zero back-facing terminations";
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(warnings, "unresolved terrain events"), 0u);
    }

    // Part C: Upward rays originating beneath the ridge crest (y = 2 m < crest 10.8 m) hit the
    // terrain bilinear surface from below (dot(normal, dir) >= 0) and increment BackFacingTerminations.
    {
        GIReferenceSessionConfig buriedAirCfg{};
        buriedAirCfg.Mode = GIReferenceMode::AirPoints;
        buriedAirCfg.WorldId = 9u;
        buriedAirCfg.Width = 1u;
        buriedAirCfg.Height = 1u;
        buriedAirCfg.TargetSamples = 4u;
        buriedAirCfg.SamplesPerFrame = 4u;
        buriedAirCfg.MaxBounces = 2u;
        buriedAirCfg.TerrainMaxMarchSteps = 0u;
        buriedAirCfg.SkyIntensityScale = 0.0f;
        buriedAirCfg.Camera = harness.ObliqueCam;
        buriedAirCfg.AirPoints = {{Vector3(0.0f, 2.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), false}};

        std::vector<std::string> warnings;
        GameEngine::Engine::Renderer::GIReferenceReadbackResult buriedRb{};
        {
            GameEngine::TestLog::ScopedEngineLogCapture capture(&warnings, ::Logger::LogLevel::Warning);
            harness.Capture(buriedAirCfg, buriedRb);
            ::Logger::Log::Flush();
        }
        EXPECT_GT(buriedRb.TerrainBackFacingTerminations, 0u)
            << "rays starting beneath the terrain height field must record back-facing terminations";
        EXPECT_GT(GameEngine::TestLog::CountLinesContaining(warnings, "backFacingTerminations="), 0u);
    }
}

// Verifies primary hit-distance channel tri-state encoding across step-capped terrain marches (< 0,
// storing -stoppedT), terrain surface hits (> 0), and sky misses (== 0), preserved across
// progressive accumulation dispatches.
TEST(GIReferenceSessionLifecycleTests,
     PrimaryHitDistanceEncodesStepCapNegativeHitPositiveAndSkyMissZero)
{
    LiveOutdoorRidgeTerrainHarness harness;
    std::string skipReason;
    if (!harness.Initialize("GITerrainStepCapDist", skipReason))
    {
        if (!skipReason.empty())
            GTEST_SKIP() << skipReason;
        return;
    }

    constexpr uint32_t kWidth = 16u;
    constexpr uint32_t kHeight = 16u;
    constexpr size_t kCenterIdx = static_cast<size_t>(kHeight / 2u) * kWidth + (kWidth / 2u);

    // Step-capped capture (MaxMarchSteps = 2, two progressive dispatches of 2 spp each).
    GIReferenceSessionConfig cappedCfg{};
    cappedCfg.Mode = GIReferenceMode::Full;
    cappedCfg.WorldId = 9u;
    cappedCfg.Width = kWidth;
    cappedCfg.Height = kHeight;
    cappedCfg.TargetSamples = 4u;
    cappedCfg.SamplesPerFrame = 2u;
    cappedCfg.MaxBounces = 4u;
    cappedCfg.TerrainMaxMarchSteps = 2u;
    cappedCfg.SkyIntensityScale = 0.0f;
    cappedCfg.Camera = harness.ObliqueCam;

    GameEngine::Engine::Renderer::GIReferenceReadbackResult cappedRb{};
    harness.Capture(cappedCfg, cappedRb);
    ASSERT_EQ(cappedRb.SampleCount, 4u);
    ASSERT_EQ(cappedRb.PrimaryHitDistance.size(), static_cast<size_t>(kWidth) * kHeight);
    ASSERT_EQ(cappedRb.Pixels.size(), static_cast<size_t>(kWidth) * kHeight);

    const float cappedCenterDist = cappedRb.PrimaryHitDistance[kCenterIdx];
    EXPECT_TRUE(std::isfinite(cappedCenterDist));
    EXPECT_LT(cappedCenterDist, 0.0f)
        << "step-capped primary terrain march must encode a negative hit distance, got "
        << cappedCenterDist;
    EXPECT_FLOAT_EQ(cappedRb.Pixels[kCenterIdx].a, cappedCenterDist)
        << "Pixels alpha channel must mirror PrimaryHitDistance verbatim";
    EXPECT_GT(-cappedCenterDist, 0.0f)
        << "magnitude of negative hit distance must preserve the stopped march distance in meters";
    EXPECT_GT(cappedRb.TerrainStepCapTerminations, 0u);

    // Same pose at default MaxMarchSteps (160) resolves the ridge cleanly with positive distance.
    GIReferenceSessionConfig defaultCfg = cappedCfg;
    defaultCfg.TerrainMaxMarchSteps = 0u;

    GameEngine::Engine::Renderer::GIReferenceReadbackResult defaultRb{};
    harness.Capture(defaultCfg, defaultRb);
    ASSERT_EQ(defaultRb.SampleCount, 4u);
    ASSERT_EQ(defaultRb.PrimaryHitDistance.size(), static_cast<size_t>(kWidth) * kHeight);
    ASSERT_EQ(defaultRb.Pixels.size(), static_cast<size_t>(kWidth) * kHeight);

    const float resolvedCenterDist = defaultRb.PrimaryHitDistance[kCenterIdx];
    EXPECT_TRUE(std::isfinite(resolvedCenterDist));
    EXPECT_GT(resolvedCenterDist, 0.0f)
        << "default MaxMarchSteps must resolve the center terrain hit with positive distance";
    EXPECT_FLOAT_EQ(defaultRb.Pixels[kCenterIdx].a, resolvedCenterDist);
    EXPECT_LT(-cappedCenterDist, resolvedCenterDist)
        << "step-capped stop distance (" << -cappedCenterDist
        << " m) must be strictly less than the resolved terrain hit distance ("
        << resolvedCenterDist << " m)";
    EXPECT_EQ(defaultRb.TerrainStepCapTerminations, 0u);
    for (size_t i = 0u; i < defaultRb.PrimaryHitDistance.size(); ++i)
    {
        const float d = defaultRb.PrimaryHitDistance[i];
        EXPECT_TRUE(std::isfinite(d));
        EXPECT_GE(d, 0.0f) << "resolved default-steps capture must not contain step-cap markers";
        EXPECT_FLOAT_EQ(defaultRb.Pixels[i].a, d);
    }

    // Upward sky-miss pose stays exact 0.0f (distinct from both real hits > 0 and step-cap < 0).
    GIReferenceSessionConfig skyCfg = defaultCfg;
    skyCfg.Camera = MakeOutdoorPerspectiveCamera(
        Vector3(-24.0f, 18.0f, -24.0f), Vector3(-24.0f, 40.0f, -24.0f), Vector3(0.0f, 0.0f, 1.0f),
        0.5f, 1.0f);

    GameEngine::Engine::Renderer::GIReferenceReadbackResult skyRb{};
    harness.Capture(skyCfg, skyRb);
    ASSERT_EQ(skyRb.PrimaryHitDistance.size(), static_cast<size_t>(kWidth) * kHeight);
    ASSERT_EQ(skyRb.Pixels.size(), static_cast<size_t>(kWidth) * kHeight);
    EXPECT_FLOAT_EQ(skyRb.PrimaryHitDistance[kCenterIdx], 0.0f)
        << "sky miss must report exact 0.0f primary hit distance";
    EXPECT_FLOAT_EQ(skyRb.Pixels[kCenterIdx].a, 0.0f);
    EXPECT_EQ(skyRb.TerrainStepCapTerminations, 0u);

    RecordProperty("CappedCenterHitDistanceMeters", std::format("{:.6f}", cappedCenterDist));
    RecordProperty("ResolvedCenterHitDistanceMeters", std::format("{:.6f}", resolvedCenterDist));
    RecordProperty("SkyCenterHitDistanceMeters",
                   std::format("{:.6f}", skyRb.PrimaryHitDistance[kCenterIdx]));
    RecordProperty("CappedStepCapTerminations", std::to_string(cappedRb.TerrainStepCapTerminations));
}

TEST(GIReferenceSessionLifecycleTests, ParamsUboMatchesReflectedShaderBlockAndPacksCurvatureFrame)
{
    using namespace GameEngine::Engine::Renderer::GIReferenceDetail;
    using GameEngine::CBTTerrain::GITerrainClipmapGPUParams;

    // Load compiled gi_reference_pathtrace.shaderpkg and verify C++ UBO size and member offsets against SPIR-V reflection.
    ShaderPackage pkg{};
    std::string err;
    ASSERT_TRUE(LoadShaderPkg("Shaders/gi_reference_pathtrace.shaderpkg", ShaderSourceKind::SpirV, pkg, &err))
        << err;

    const BlockLayout* paramsBlock = nullptr;
    for (const DescriptorSetMeta& set : pkg.meta.Sets)
    {
        if (set.Set != 0u)
            continue;
        for (const DescriptorBindingMeta& binding : set.Bindings)
        {
            if (binding.Name == "GIReferenceParams" &&
                binding.Type == ShaderMetaBindingType::kUniformBuffer && binding.Block.has_value())
            {
                paramsBlock = &(*binding.Block);
                break;
            }
        }
    }
    ASSERT_NE(paramsBlock, nullptr) << "gi_reference_pathtrace.shaderpkg missing reflected GIReferenceParams UBO";

    auto findMemberOffset = [&](std::string_view name) -> uint32_t {
        for (const Member& member : paramsBlock->Members)
        {
            if (member.Name == name)
                return member.Offset;
        }
        return ~0u;
    };

    uint32_t reflectedEnd = 0u;
    for (const Member& member : paramsBlock->Members)
        reflectedEnd = std::max(reflectedEnd, member.Offset + member.Size);
    EXPECT_EQ(paramsBlock->Size, sizeof(GIReferenceParamsUboGpu));
    EXPECT_EQ(reflectedEnd, sizeof(GIReferenceParamsUboGpu));

    EXPECT_EQ(findMemberOffset("uInvViewProjCamRel"),
              static_cast<uint32_t>(offsetof(GIReferenceParamsUboGpu, InvViewProjCamRel)));
    const uint32_t clipmapBase = static_cast<uint32_t>(offsetof(GIReferenceParamsUboGpu, TerrainClipmap));
    EXPECT_EQ(findMemberOffset("uClipmapHeader"), clipmapBase);
    EXPECT_EQ(findMemberOffset("uClipmapLevelOriginRelXZTexel"),
              clipmapBase + static_cast<uint32_t>(offsetof(GITerrainClipmapGPUParams, LevelOriginRelXZTexel)));
    EXPECT_EQ(findMemberOffset("uClipmapLevelStorageOrigin"),
              clipmapBase + static_cast<uint32_t>(offsetof(GITerrainClipmapGPUParams, LevelStorageOrigin)));
    EXPECT_EQ(findMemberOffset("uClipmapCurvatureParams"),
              clipmapBase + static_cast<uint32_t>(offsetof(GITerrainClipmapGPUParams, CurvatureParams)));
    EXPECT_EQ(findMemberOffset("uClipmapTangentRight"),
              clipmapBase + static_cast<uint32_t>(offsetof(GITerrainClipmapGPUParams, TangentRight)));
    EXPECT_EQ(findMemberOffset("uClipmapTangentUp"),
              clipmapBase + static_cast<uint32_t>(offsetof(GITerrainClipmapGPUParams, TangentUp)));
    EXPECT_EQ(findMemberOffset("uClipmapTangentForward"),
              clipmapBase + static_cast<uint32_t>(offsetof(GITerrainClipmapGPUParams, TangentForward)));

    const CameraData cam = MakeOutdoorPerspectiveCamera(
        Vector3(0.0f, 10.0f, -10.0f), Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), 1.0f, 1.0f);

    const GIReferenceParamsUboGpu nullClip = BuildGIReferenceParamsUbo(
        cam, GIReferenceMode::Full, 16u, 16u, 1u, 0u, 1u, 4u, 3u, 0u, 7u, 1.0f, nullptr, false);
    EXPECT_EQ(nullClip.TerrainClipmap.LevelCount, 0u);
    EXPECT_FLOAT_EQ(nullClip.TerrainClipmap.CurvatureParams.z, 0.0f);
    EXPECT_FLOAT_EQ(nullClip.TerrainClipmap.TangentRight.x, 1.0f);
    EXPECT_FLOAT_EQ(nullClip.TerrainClipmap.TangentUp.y, 1.0f);
    EXPECT_FLOAT_EQ(nullClip.TerrainClipmap.TangentForward.z, 1.0f);

    GITerrainClipmapGPUParams curved{};
    curved.LevelCount = GameEngine::CBTTerrain::kGITerrainClipmapLevels;
    curved.CurvatureParams = Vector4(12.5f, -7.25f, 1.0e-5f, 50000.0f);
    curved.TangentRight = Vector4(0.8f, 0.6f, 0.0f, 0.0f);
    curved.TangentUp = Vector4(-0.6f, 0.8f, 0.0f, 321.5f);
    curved.TangentForward = Vector4(0.0f, 0.0f, 1.0f, 0.0f);

    const GIReferenceParamsUboGpu withClip = BuildGIReferenceParamsUbo(
        cam, GIReferenceMode::Full, 16u, 16u, 1u, 0u, 1u, 4u, 3u, 0u, 7u, 1.0f, &curved, true);
    EXPECT_EQ(withClip.TerrainClipmap.LevelCount, curved.LevelCount);
    EXPECT_FLOAT_EQ(withClip.TerrainClipmap.CurvatureParams.x, 12.5f);
    EXPECT_FLOAT_EQ(withClip.TerrainClipmap.CurvatureParams.y, -7.25f);
    EXPECT_FLOAT_EQ(withClip.TerrainClipmap.CurvatureParams.z, 1.0e-5f);
    EXPECT_FLOAT_EQ(withClip.TerrainClipmap.CurvatureParams.w, 50000.0f);
    EXPECT_FLOAT_EQ(withClip.TerrainClipmap.TangentRight.x, 0.8f);
    EXPECT_FLOAT_EQ(withClip.TerrainClipmap.TangentRight.y, 0.6f);
    EXPECT_FLOAT_EQ(withClip.TerrainClipmap.TangentUp.x, -0.6f);
    EXPECT_FLOAT_EQ(withClip.TerrainClipmap.TangentUp.y, 0.8f);
    EXPECT_FLOAT_EQ(withClip.TerrainClipmap.TangentUp.w, 321.5f);
    EXPECT_FLOAT_EQ(withClip.TerrainClipmap.TangentForward.z, 1.0f);
}

namespace
{

struct AnalyticalCameraBasisD
{
    glm::dvec3 Eye{0.0, 0.0, 0.0};
    glm::dvec3 Right{1.0, 0.0, 0.0};
    glm::dvec3 Up{0.0, 1.0, 0.0};
    glm::dvec3 Forward{0.0, 0.0, 1.0};
};

AnalyticalCameraBasisD MakeLookAtBasisD(const glm::dvec3& eye, const glm::dvec3& target,
                                        const glm::dvec3& worldUp)
{
    AnalyticalCameraBasisD basis{};
    basis.Eye = eye;
    basis.Forward = glm::normalize(target - eye);
    basis.Right = glm::normalize(glm::cross(worldUp, basis.Forward));
    basis.Up = glm::cross(basis.Forward, basis.Right);
    return basis;
}

Matrix4x4 BuildLookAtViewFromBasisD(const AnalyticalCameraBasisD& basis)
{
    glm::mat4 view(1.0f);
    view[0][0] = static_cast<float>(basis.Right.x);
    view[1][0] = static_cast<float>(basis.Right.y);
    view[2][0] = static_cast<float>(basis.Right.z);
    view[0][1] = static_cast<float>(basis.Up.x);
    view[1][1] = static_cast<float>(basis.Up.y);
    view[2][1] = static_cast<float>(basis.Up.z);
    view[0][2] = static_cast<float>(basis.Forward.x);
    view[1][2] = static_cast<float>(basis.Forward.y);
    view[2][2] = static_cast<float>(basis.Forward.z);
    view[3][0] = static_cast<float>(-glm::dot(basis.Right, basis.Eye));
    view[3][1] = static_cast<float>(-glm::dot(basis.Up, basis.Eye));
    view[3][2] = static_cast<float>(-glm::dot(basis.Forward, basis.Eye));
    return Matrix4x4(view);
}

Matrix4x4 MakeInfiniteReverseZPerspective(float fovYRadians, float aspect, float zNear)
{
    const float f = 1.0f / std::tan(fovYRadians * 0.5f);
    glm::mat4 proj(0.0f);
    proj[0][0] = f / aspect;
    proj[1][1] = f;
    proj[2][2] = 0.0f;
    proj[2][3] = 1.0f;
    proj[3][2] = zNear;
    return Matrix4x4(proj);
}

// Mirrors GE_GIREFGenerateCameraRayAtUv in float32 using camera-relative unprojection.
void UnprojectCameraRelativeRayFloat32(const Matrix4x4& invViewProjCamRel, const Vector4& cameraPosWS,
                                       float ndcX, float ndcY, Vector3& outOrigin, Vector3& outDir)
{
    const Vector4 nearClip = invViewProjCamRel.Transform(Vector4(ndcX, ndcY, 1.0f, 1.0f));
    const Vector4 midClip = invViewProjCamRel.Transform(Vector4(ndcX, ndcY, 0.5f, 1.0f));
    const float nearW = std::max(std::fabs(nearClip.w), 1.0e-7f);
    const float midW = std::max(std::fabs(midClip.w), 1.0e-7f);
    const Vector3 pNearRel(nearClip.x / nearW, nearClip.y / nearW, nearClip.z / nearW);
    const Vector3 pMidRel(midClip.x / midW, midClip.y / midW, midClip.z / midW);
    const Vector3 delta = pMidRel - pNearRel;
    const float len = std::sqrt(delta.x * delta.x + delta.y * delta.y + delta.z * delta.z);
    outDir = Vector3(delta.x / len, delta.y / len, delta.z / len);
    const Vector3 eyeF(cameraPosWS.x, cameraPosWS.y, cameraPosWS.z);
    outOrigin = (cameraPosWS.w > 0.5f) ? (eyeF + pNearRel) : eyeF;
}

double RayAngularErrorRadians(const Vector3& actualDir, const glm::dvec3& expectedDir)
{
    const glm::dvec3 a = glm::normalize(glm::dvec3(actualDir.x, actualDir.y, actualDir.z));
    const glm::dvec3 e = glm::normalize(expectedDir);
    return std::acos(std::clamp(glm::dot(a, e), -1.0, 1.0));
}

void VerifyPerspectiveCameraRelativeCase(const char* label, const glm::dvec3& eyeD,
                                         const Matrix4x4& proj, float fovYRadians, float aspect,
                                         bool viewProjFallbackOnly, bool viewRelOnly)
{
    using namespace GameEngine::Engine::Renderer::GIReferenceDetail;
    using GameEngine::Mathematics::WorldPosition;

    SCOPED_TRACE(label);
    constexpr std::array<float, 5> kNdcSamples{-0.9f, -0.37f, 0.0f, 0.41f, 0.9f};
    const double tanHalfY = std::tan(0.5 * static_cast<double>(fovYRadians));
    const double tanHalfX = tanHalfY * static_cast<double>(aspect);

    const AnalyticalCameraBasisD basis =
        MakeLookAtBasisD(eyeD, eyeD + glm::dvec3(120.0, -120.0, 160.0), glm::dvec3(0.0, 1.0, 0.0));
    const Matrix4x4 view = BuildLookAtViewFromBasisD(basis);

    CameraData cam{};
    cam.cameraPos = Vector4(static_cast<float>(eyeD.x), static_cast<float>(eyeD.y),
                            static_cast<float>(eyeD.z), 0.0f);
    if (viewProjFallbackOnly)
    {
        cam.viewProj = proj * view;
    }
    else if (viewRelOnly)
    {
        cam.proj = proj;
        cam.viewRel = view;
        cam.viewProj = proj * view;
    }
    else
    {
        cam.view = view;
        cam.proj = proj;
        cam.viewProj = proj * view;
        GameEngine::Engine::Renderer::SetCameraEye(cam, WorldPosition(eyeD.x, eyeD.y, eyeD.z));
    }

    const GIReferenceParamsUboGpu ubo = BuildGIReferenceParamsUbo(
        cam, GIReferenceMode::Full, 320u, 180u, 0u, 0u, 1u, 1u, 1u, 0u, 1u, 0.0f, nullptr, false);

    double maxAngleErr = 0.0;
    for (float ndcY : kNdcSamples)
    {
        for (float ndcX : kNdcSamples)
        {
            Vector3 origin{};
            Vector3 dir{};
            UnprojectCameraRelativeRayFloat32(ubo.InvViewProjCamRel, ubo.CameraPosWS, ndcX, ndcY, origin,
                                              dir);
            ASSERT_TRUE(std::isfinite(dir.x) && std::isfinite(dir.y) && std::isfinite(dir.z))
                << "ndc=(" << ndcX << "," << ndcY << ")";
            const glm::dvec3 exactDir = glm::normalize(
                basis.Forward + basis.Right * (static_cast<double>(ndcX) * tanHalfX) +
                basis.Up * (static_cast<double>(ndcY) * tanHalfY));
            const double angleErr = RayAngularErrorRadians(dir, exactDir);
            maxAngleErr = std::max(maxAngleErr, angleErr);
            EXPECT_LT(angleErr, 1.0e-5) << "ndc=(" << ndcX << "," << ndcY << ")";
            EXPECT_FLOAT_EQ(origin.x, cam.cameraPos.x);
            EXPECT_FLOAT_EQ(origin.y, cam.cameraPos.y);
            EXPECT_FLOAT_EQ(origin.z, cam.cameraPos.z);
        }
    }
    ::testing::Test::RecordProperty(std::string(label) + "_MaxAngleErrRad",
                                    std::format("{:.3e}", maxAngleErr));
}

void VerifyOrthographicCameraRelativeCase(const char* label, const glm::dvec3& eyeD, float left,
                                          float right, float bottom, float top, float zNear,
                                          float zFar, bool viewProjFallbackOnly)
{
    using namespace GameEngine::Engine::Renderer::GIReferenceDetail;
    using GameEngine::Mathematics::MakeOrthographicLH_ZO_ReverseZ;
    using GameEngine::Mathematics::WorldPosition;

    SCOPED_TRACE(label);
    constexpr std::array<float, 5> kNdcSamples{-0.9f, -0.37f, 0.0f, 0.41f, 0.9f};
    const AnalyticalCameraBasisD basis =
        MakeLookAtBasisD(eyeD, eyeD + glm::dvec3(120.0, -120.0, 160.0), glm::dvec3(0.0, 1.0, 0.0));
    const Matrix4x4 view = BuildLookAtViewFromBasisD(basis);
    const Matrix4x4 proj = MakeOrthographicLH_ZO_ReverseZ(left, right, bottom, top, zNear, zFar);

    CameraData cam{};
    cam.cameraPos = Vector4(static_cast<float>(eyeD.x), static_cast<float>(eyeD.y),
                            static_cast<float>(eyeD.z), 1.0f);
    if (viewProjFallbackOnly)
    {
        cam.viewProj = proj * view;
    }
    else
    {
        cam.view = view;
        cam.proj = proj;
        cam.viewProj = proj * view;
        GameEngine::Engine::Renderer::SetCameraEye(cam, WorldPosition(eyeD.x, eyeD.y, eyeD.z));
    }

    const GIReferenceParamsUboGpu ubo = BuildGIReferenceParamsUbo(
        cam, GIReferenceMode::Full, 320u, 180u, 0u, 0u, 1u, 1u, 1u, 0u, 1u, 0.0f, nullptr, false);

    double maxAngleErr = 0.0;
    double maxOriginErr = 0.0;
    for (float ndcY : kNdcSamples)
    {
        for (float ndcX : kNdcSamples)
        {
            Vector3 origin{};
            Vector3 dir{};
            UnprojectCameraRelativeRayFloat32(ubo.InvViewProjCamRel, ubo.CameraPosWS, ndcX, ndcY, origin,
                                              dir);
            ASSERT_TRUE(std::isfinite(dir.x) && std::isfinite(dir.y) && std::isfinite(dir.z));
            ASSERT_TRUE(std::isfinite(origin.x) && std::isfinite(origin.y) && std::isfinite(origin.z));

            const double viewX = 0.5 * (static_cast<double>(left) + static_cast<double>(right)) +
                                 0.5 * (static_cast<double>(right) - static_cast<double>(left)) *
                                     static_cast<double>(ndcX);
            const double viewY = 0.5 * (static_cast<double>(bottom) + static_cast<double>(top)) +
                                 0.5 * (static_cast<double>(top) - static_cast<double>(bottom)) *
                                     static_cast<double>(ndcY);
            const glm::dvec3 exactOrigin = basis.Eye + basis.Right * viewX + basis.Up * viewY +
                                           basis.Forward * static_cast<double>(zNear);
            const double angleErr = RayAngularErrorRadians(dir, basis.Forward);
            const double originErr = glm::length(glm::dvec3(origin.x, origin.y, origin.z) - exactOrigin);
            maxAngleErr = std::max(maxAngleErr, angleErr);
            maxOriginErr = std::max(maxOriginErr, originErr);
            EXPECT_LT(angleErr, 1.0e-5) << "ndc=(" << ndcX << "," << ndcY << ")";
            EXPECT_LT(originErr, 1.0e-3) << "ndc=(" << ndcX << "," << ndcY << ")";
        }
    }
    ::testing::Test::RecordProperty(std::string(label) + "_MaxAngleErrRad",
                                    std::format("{:.3e}", maxAngleErr));
    ::testing::Test::RecordProperty(std::string(label) + "_MaxOriginErrMeters",
                                    std::format("{:.3e}", maxOriginErr));
}

}  // namespace

TEST(GIReferenceSessionLifecycleTests,
     CameraRelativeInvViewProjMatchesDoublePrecisionForPerspectiveAndOrthoFarFromOrigin)
{
    constexpr float kFovY = 0.6981317008f;  // 40 degrees
    constexpr float kAspect = 16.0f / 9.0f;
    constexpr float kNear = 0.01f;
    constexpr float kFar = 10000.0f;

    const Matrix4x4 finitePersp = MakePerspectiveLH_ZO_ReverseZ(kFovY, kAspect, kNear, kFar);
    const Matrix4x4 infinitePersp = MakeInfiniteReverseZPerspective(kFovY, kAspect, kNear);
    const glm::dvec3 eye2Km(2000.0, 120.0, -1500.0);
    const glm::dvec3 eye100Km(80000.0, 1200.0, -60000.0);

    VerifyPerspectiveCameraRelativeCase("Perspective2KmFinite", eye2Km, finitePersp, kFovY, kAspect,
                                        false, false);
    VerifyPerspectiveCameraRelativeCase("Perspective100KmFinite", eye100Km, finitePersp, kFovY, kAspect,
                                        false, false);
    VerifyPerspectiveCameraRelativeCase("Perspective2KmInfiniteReverseZ", eye2Km, infinitePersp, kFovY,
                                        kAspect, false, false);
    VerifyPerspectiveCameraRelativeCase("Perspective100KmInfiniteReverseZ", eye100Km, infinitePersp,
                                        kFovY, kAspect, false, false);
    VerifyPerspectiveCameraRelativeCase("Perspective2KmViewRelOnly", eye2Km, finitePersp, kFovY, kAspect,
                                        false, true);
    VerifyPerspectiveCameraRelativeCase("Perspective2KmViewProjFallback", eye2Km, finitePersp, kFovY,
                                        kAspect, true, false);

    VerifyOrthographicCameraRelativeCase("Ortho2KmSymmetric", eye2Km, -40.0f, 40.0f, -22.5f, 22.5f,
                                         kNear, kFar, false);
    VerifyOrthographicCameraRelativeCase("Ortho2KmAsymmetric", eye2Km, -25.0f, 55.0f, -10.0f, 35.0f,
                                         kNear, kFar, false);
    VerifyOrthographicCameraRelativeCase("Ortho2KmViewProjFallback", eye2Km, -40.0f, 40.0f, -22.5f,
                                         22.5f, kNear, kFar, true);
}

TEST_F(GIReferencePathTracerGpuTest, FarFromOriginPerspectiveRaysHaveSmoothMonotonicHitDistances)
{
    constexpr uint32_t kWidth = 16u;
    constexpr uint32_t kHeight = 256u;
    constexpr float kFovY = 0.6981317008f;  // 40 degrees
    constexpr float kAspect = 16.0f / 9.0f;
    constexpr float kNear = 0.01f;
    constexpr float kFar = 10000.0f;

    const glm::dvec3 eyeD(2000.0, 120.0, -1500.0);
    const glm::dvec3 targetD(2120.0, 0.0, -1340.0);
    const AnalyticalCameraBasisD basis = MakeLookAtBasisD(eyeD, targetD, glm::dvec3(0.0, 1.0, 0.0));

    CameraData camera{};
    camera.view = MakeLookAtLH(Vector3(static_cast<float>(eyeD.x), static_cast<float>(eyeD.y),
                                       static_cast<float>(eyeD.z)),
                               Vector3(static_cast<float>(targetD.x), static_cast<float>(targetD.y),
                                       static_cast<float>(targetD.z)),
                               Vector3(0.0f, 1.0f, 0.0f));
    camera.proj = MakePerspectiveLH_ZO_ReverseZ(kFovY, kAspect, kNear, kFar);
    camera.viewProj = camera.proj * camera.view;
    camera.cameraPos = Vector4(static_cast<float>(eyeD.x), static_cast<float>(eyeD.y),
                               static_cast<float>(eyeD.z), 0.0f);
    GameEngine::Engine::Renderer::SetCameraEye(
        camera, GameEngine::Mathematics::WorldPosition(eyeD.x, eyeD.y, eyeD.z));

    std::vector<ColorLinear> pixels;
    DispatchFarOriginGroundPlane(camera, kWidth, kHeight, 17u, "FarOrigin", pixels);
    ASSERT_FALSE(HasFatalFailure());

    const uint32_t centerX = kWidth / 2u;
    const double uCenter = (static_cast<double>(centerX) + 0.5) / static_cast<double>(kWidth);
    const double ndcX = uCenter * 2.0 - 1.0;
    const double tanHalfY = std::tan(0.5 * static_cast<double>(kFovY));
    const double tanHalfX = tanHalfY * static_cast<double>(kAspect);

    uint32_t invertedPairs = 0u;
    double maxHitErrMeters = 0.0;
    double maxStepErrMeters = 0.0;
    double maxGpuStepMeters = 0.0;
    double prevGpuHitT = 0.0;
    double prevExactHitT = 0.0;
    for (uint32_t y = 0u; y < kHeight; ++y)
    {
        const double v = (static_cast<double>(y) + 0.5) / static_cast<double>(kHeight);
        const double ndcY = 1.0 - v * 2.0;
        const glm::dvec3 exactDir =
            glm::normalize(basis.Forward + basis.Right * (ndcX * tanHalfX) + basis.Up * (ndcY * tanHalfY));
        ASSERT_LT(exactDir.y, -1.0e-3) << "row " << y << " must look downward at ground plane";
        const double exactHitT = -basis.Eye.y / exactDir.y;

        const float gpuHitTF = pixels[static_cast<size_t>(y) * kWidth + centerX].a;
        ASSERT_TRUE(std::isfinite(gpuHitTF) && gpuHitTF > 0.0f) << "row " << y << " missed ground plane";
        const double gpuHitT = static_cast<double>(gpuHitTF);
        const double hitErr = std::fabs(gpuHitT - exactHitT);
        maxHitErrMeters = std::max(maxHitErrMeters, hitErr);

        if (y > 0u)
        {
            // Moving down the image increases downward pitch, so ground hit distance strictly decreases.
            if (gpuHitT >= prevGpuHitT)
                ++invertedPairs;
            const double gpuStep = prevGpuHitT - gpuHitT;
            const double exactStep = prevExactHitT - exactHitT;
            maxGpuStepMeters = std::max(maxGpuStepMeters, std::fabs(gpuStep));
            maxStepErrMeters = std::max(maxStepErrMeters, std::fabs(gpuStep - exactStep));
        }
        prevGpuHitT = gpuHitT;
        prevExactHitT = exactHitT;
    }

    RecordProperty("TestedRows", std::to_string(kHeight));
    RecordProperty("InvertedRowPairs", std::to_string(invertedPairs));
    RecordProperty("MaxHitDistanceErrorMeters", std::format("{:.6f}", maxHitErrMeters));
    RecordProperty("MaxAdjacentStepErrorMeters", std::format("{:.6f}", maxStepErrMeters));
    RecordProperty("MaxGpuAdjacentStepMeters", std::format("{:.6f}", maxGpuStepMeters));

    EXPECT_EQ(invertedPairs, 0u) << "center-column hit distances must decrease strictly without inversions";
    EXPECT_LT(maxHitErrMeters, 0.05) << "GPU primary hitT must match analytical double-precision plane intersection";
    EXPECT_LT(maxStepErrMeters, 0.05) << "adjacent-row hitT steps must match analytical steps without staircase jumps";
}

TEST_F(GIReferencePathTracerGpuTest,
       FarFromOriginEditor2DOrthographicRaysStartOnNearPlaneAtCameraEye)
{
    using GameEngine::Mathematics::MakeOrthographicLH_ZO_ReverseZ;

    constexpr uint32_t kWidth = 16u;
    constexpr uint32_t kHeight = 256u;
    constexpr float kLeft = -40.0f;
    constexpr float kRight = 40.0f;
    constexpr float kBottom = -22.5f;
    constexpr float kTop = 22.5f;
    constexpr float kNear = 10.0f;
    constexpr float kFar = 10000.0f;

    const glm::dvec3 eyeD(2000.0, 120.0, -1500.0);
    const glm::dvec3 targetD(2120.0, 0.0, -1340.0);
    const AnalyticalCameraBasisD basis = MakeLookAtBasisD(eyeD, targetD, glm::dvec3(0.0, 1.0, 0.0));
    ASSERT_LT(basis.Forward.y, -1.0e-3);

    CameraData camera{};
    camera.view = MakeLookAtLH(Vector3(static_cast<float>(eyeD.x), static_cast<float>(eyeD.y),
                                       static_cast<float>(eyeD.z)),
                               Vector3(static_cast<float>(targetD.x), static_cast<float>(targetD.y),
                                       static_cast<float>(targetD.z)),
                               Vector3(0.0f, 1.0f, 0.0f));
    camera.proj = MakeOrthographicLH_ZO_ReverseZ(kLeft, kRight, kBottom, kTop, kNear, kFar);
    camera.viewProj = camera.proj * camera.view;
    camera.cameraPos = Vector4(static_cast<float>(eyeD.x), static_cast<float>(eyeD.y),
                               static_cast<float>(eyeD.z), 1.0f);
    GameEngine::Engine::Renderer::SetCameraEye(
        camera, GameEngine::Mathematics::WorldPosition(eyeD.x, eyeD.y, eyeD.z));

    std::vector<ColorLinear> pixels;
    DispatchFarOriginGroundPlane(camera, kWidth, kHeight, 19u, "FarOriginOrtho", pixels);
    ASSERT_FALSE(HasFatalFailure());

    const uint32_t centerX = kWidth / 2u;
    const double uCenter = (static_cast<double>(centerX) + 0.5) / static_cast<double>(kWidth);
    const double ndcX = uCenter * 2.0 - 1.0;
    const double viewX = 0.5 * (static_cast<double>(kLeft) + static_cast<double>(kRight)) +
                         0.5 * (static_cast<double>(kRight) - static_cast<double>(kLeft)) * ndcX;

    uint32_t invertedPairs = 0u;
    double maxHitErrMeters = 0.0;
    double maxStepErrMeters = 0.0;
    double maxGpuStepMeters = 0.0;
    double prevGpuHitT = 0.0;
    double prevExactHitT = 0.0;
    for (uint32_t y = 0u; y < kHeight; ++y)
    {
        const double v = (static_cast<double>(y) + 0.5) / static_cast<double>(kHeight);
        const double ndcY = 1.0 - v * 2.0;
        const double viewY = 0.5 * (static_cast<double>(kBottom) + static_cast<double>(kTop)) +
                             0.5 * (static_cast<double>(kTop) - static_cast<double>(kBottom)) * ndcY;
        const glm::dvec3 nearOffsetRel =
            basis.Right * viewX + basis.Up * viewY + basis.Forward * static_cast<double>(kNear);
        const glm::dvec3 exactOrigin = basis.Eye + nearOffsetRel;
        ASSERT_GT(exactOrigin.y, 1.0) << "row " << y << " near-plane origin must stay above y = 0";
        const double exactHitT = -exactOrigin.y / basis.Forward.y;

        const float gpuHitTF = pixels[static_cast<size_t>(y) * kWidth + centerX].a;
        ASSERT_TRUE(std::isfinite(gpuHitTF) && gpuHitTF > 0.0f)
            << "row " << y << " missed ground plane (orthographic ray origin not at camera eye)";
        const double gpuHitT = static_cast<double>(gpuHitTF);
        const double hitErr = std::fabs(gpuHitT - exactHitT);
        maxHitErrMeters = std::max(maxHitErrMeters, hitErr);
        EXPECT_LT(hitErr, 0.05) << "row " << y << " gpuHitT=" << gpuHitT << " exactHitT=" << exactHitT;

        if (y > 0u)
        {
            // Moving down the image lowers the near-plane ray origin along camera up, so parallel
            // downward rays hit y = 0 strictly closer.
            if (gpuHitT >= prevGpuHitT)
                ++invertedPairs;
            const double gpuStep = prevGpuHitT - gpuHitT;
            const double exactStep = prevExactHitT - exactHitT;
            maxGpuStepMeters = std::max(maxGpuStepMeters, std::fabs(gpuStep));
            maxStepErrMeters = std::max(maxStepErrMeters, std::fabs(gpuStep - exactStep));
        }
        prevGpuHitT = gpuHitT;
        prevExactHitT = exactHitT;
    }

    RecordProperty("TestedRows", std::to_string(kHeight));
    RecordProperty("InvertedRowPairs", std::to_string(invertedPairs));
    RecordProperty("MaxHitDistanceErrorMeters", std::format("{:.6f}", maxHitErrMeters));
    RecordProperty("MaxAdjacentStepErrorMeters", std::format("{:.6f}", maxStepErrMeters));
    RecordProperty("MaxGpuAdjacentStepMeters", std::format("{:.6f}", maxGpuStepMeters));

    EXPECT_EQ(invertedPairs, 0u)
        << "orthographic center-column hit distances must decrease strictly without inversions";
    EXPECT_LT(maxHitErrMeters, 0.05)
        << "GPU orthographic hitT must match analytical near-plane origin intersection at camera eye";
    EXPECT_LT(maxStepErrMeters, 0.05)
        << "adjacent-row orthographic hitT steps must match analytical steps smoothly";
}
