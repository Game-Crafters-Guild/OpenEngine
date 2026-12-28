// GPU and contract tests for the 64x64 mipmapped diffuse DDGIMaterialMapAtlas and 4-byte overflow fallback.
#include <gtest/gtest.h>

#include "DDGIMaterialMapAtlasTestAccess.h"
#include "Engine/Rendering/DDGIMaterialMapAtlas.h"
#include "Engine/Rendering/DDGIUberMaterialBake.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/RenderServices.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Mathematics/Vector4.h"
#include "RayQueryTestDevice.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "SceneBvh/UberMaterial.h"
#include "Types/Color.h"
#include "Types/StringId.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Rendering;
namespace RG = GameEngine::Rendering::RenderGraph;

namespace
{

constexpr StringId kAlbedoMap = HashStringId("albedoMap");
constexpr StringId kMetallicMap = HashStringId("metallicRoughnessMap");
constexpr StringId kEmissiveMap = HashStringId("emissiveMap");
constexpr StringId kBaseColor = HashStringId("baseColor");
constexpr StringId kMetallic = HashStringId("metallic");
constexpr StringId kAlphaCutoff = HashStringId("alphaCutoff");

struct TableRowGPU
{
    Mathematics::Vector4 Layers;
};
static_assert(sizeof(TableRowGPU) == 16u, "TableRowGPU must match GE_DDGIMaterialMapRecord std430");

struct TestKernel
{
    ComputePipelineId PipelineId{};
    std::unique_ptr<ShaderMeta> Meta;
    DescriptorSetLayoutDesc Set0Layout{};
};

void ExpectSlotMeanNear(const std::vector<uint32_t>& meanBuf, const std::vector<TableRowGPU>& rows,
                        uint32_t slot, float expR, float expG, float expB, const char* label)
{
    const ColorLinear bufRgb = DDGIMaterialMapAtlas::UnpackMeanDiffuseRgb(meanBuf[slot]);
    EXPECT_NEAR(bufRgb.r, expR, 0.02f) << label << " meanBuf.r";
    EXPECT_NEAR(bufRgb.g, expG, 0.02f) << label << " meanBuf.g";
    EXPECT_NEAR(bufRgb.b, expB, 0.02f) << label << " meanBuf.b";
    const uint32_t rgb24 = static_cast<uint32_t>(std::round(-rows[slot].Layers.z)) - 1u;
    const ColorLinear rowRgb = DDGIMaterialMapAtlas::UnpackMeanDiffuseRgb(rgb24);
    EXPECT_NEAR(rowRgb.r, expR, 0.02f) << label << " row.r";
    EXPECT_NEAR(rowRgb.g, expG, 0.02f) << label << " row.g";
    EXPECT_NEAR(rowRgb.b, expB, 0.02f) << label << " row.b";
}

class DDGIMaterialMapAtlasMipTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateRayQueryDevice(/*enableVulkanValidation=*/true);
        if (!m_Device)
            GTEST_SKIP() << "No device with ray query and an acceleration-structure backend";
        if (m_Device->GetAPI() == GraphicsAPI::Vulkan && !m_Device->GetValidationStats().Enabled)
            GTEST_SKIP() << "Vulkan validation layer unavailable";
        m_Device->ResetValidationStats();
        m_ValidationReady = true;

        m_Services = std::make_unique<RenderServices>();
        ASSERT_TRUE(m_Services->Initialize(m_Device.get()));

        m_PersistentPool = std::make_unique<RG::RGResourcePool>(m_Device.get());
        m_TransientPool = std::make_unique<RG::RGTransientPool>(m_Device.get());
        m_UploadRing = std::make_unique<RG::RGUploadRing>(m_Device.get(), 3u, 1024u * 1024u);
        m_Frame = std::make_unique<RG::RGFrame>(m_Device.get(), m_PersistentPool.get(),
                                                m_TransientPool.get(), m_UploadRing.get());

        ASSERT_TRUE(LoadKernel("Shaders/ddgi_map_atlas_blit.shaderpkg", m_BlitKernel, "Test.MapBlit"));
        ASSERT_TRUE(LoadKernel("Shaders/ddgi_map_atlas_mip.shaderpkg", m_MipKernel, "Test.MapMip"));
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        if (!IsSkipped() && m_ValidationReady && m_Device->GetAPI() == GraphicsAPI::Vulkan)
        {
            const ValidationStats stats = m_Device->GetValidationStats();
            EXPECT_TRUE(stats.Enabled);
            EXPECT_EQ(stats.ErrorCount, 0u);
        }
        m_Frame.reset();
        m_UploadRing.reset();
        m_TransientPool.reset();
        m_PersistentPool.reset();
        for (TextureHandle tex : m_TestTextures)
        {
            if (tex.IsValid())
                m_Device->DestroyTexture(tex);
        }
        m_TestTextures.clear();
        for (BufferHandle buf : m_TestBuffers)
        {
            if (buf.IsValid())
                m_Device->DestroyBuffer(buf);
        }
        m_TestBuffers.clear();
        if (m_Services)
            m_Services->Shutdown();
        m_Services.reset();
        m_Device->Shutdown();
        m_Device.reset();
    }

    bool LoadKernel(const char* path, TestKernel& out, const char* debugName)
    {
        ShaderPackage pkg{};
        std::string err;
        if (!LoadShaderPkg(path, m_Device->PreferredShaderSource(), pkg, &err))
        {
            ADD_FAILURE() << "LoadShaderPkg failed for " << path << ": " << err;
            return false;
        }
        out.Meta = std::make_unique<ShaderMeta>(std::move(pkg.meta));
        ComputePipelineDesc cd{};
        cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(pkg.stageBytes.at("cs"));
        cd.DebugName = debugName;
        auto captureSet0 = [&out](uint32_t set, DescriptorSetLayoutDesc& dsl)
        {
            if (set == 0u)
                out.Set0Layout = dsl;
        };
        MaterialHelper::ApplyShaderMetaToComputeDesc(*m_Device, *out.Meta, cd,
                                                     MaterialBuilder::MergeMode::Auto, {true, 128},
                                                     captureSet0, &err);
        out.PipelineId = m_Device->InternComputePipeline(std::move(cd));
        return out.PipelineId.IsValid();
    }

    TextureHandle CreateRgba8Texture(uint32_t size, const std::vector<uint8_t>& rgbaBytes,
                                     const char* debugName)
    {
        TextureDesc desc{};
        desc.width = size;
        desc.height = size;
        desc.depth = 1u;
        desc.mipLevels = 1u;
        desc.arrayLayers = 1u;
        desc.sampleCount = 1u;
        desc.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
        desc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
        desc.initialState = ResourceState::ShaderResource;
        desc.debugName = debugName;
        TextureHandle tex = m_Device->CreateTexture(desc);
        EXPECT_TRUE(tex.IsValid());
        m_TestTextures.push_back(tex);

        BufferDesc uploadDesc{};
        uploadDesc.size = rgbaBytes.size();
        uploadDesc.usage = static_cast<uint32_t>(BufferUsage::TransferSrc);
        uploadDesc.memoryUsage = BufferMemoryUsage::Upload;
        BufferHandle upload = m_Device->CreateBuffer(uploadDesc);
        m_TestBuffers.push_back(upload);
        void* mapped = m_Device->MapBuffer(upload);
        std::memcpy(mapped, rgbaBytes.data(), rgbaBytes.size());
        m_Device->UnmapBuffer(upload);

        m_Frame->BeginFrame(++m_FrameIndex);
        const RG::RGTexture texRG = m_Frame->ImportExternalTexture(
            debugName, tex, ResourceState::ShaderResource, TextureFormat::RGBA8_UNORM, 1u, 1u);
        m_Frame->AddPass(
            "Test.UploadTex", PassPhase::kEarlySetup,
            [texRG](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Write(texRG, RG::RGTextureWrite::CopyDst);
            },
            [upload, tex, size](RG::RGContext& ctx)
            {
                ctx.Cmd->CopyBufferToTextureSubresource(upload, tex, 0u, 0u, size, size);
            });
        m_Frame->MarkOutput(texRG, RG::RGImageLayout::ShaderReadOnly);
        m_Frame->Execute();
        m_Device->WaitForIdle();
        return tex;
    }

    TextureHandle CreateSolidRgba8(uint32_t size, uint8_t r, uint8_t g, uint8_t b, uint8_t a,
                                   const char* name)
    {
        std::vector<uint8_t> pixels(static_cast<size_t>(size) * size * 4u);
        for (size_t i = 0; i < static_cast<size_t>(size) * size; ++i)
        {
            pixels[i * 4u + 0u] = r;
            pixels[i * 4u + 1u] = g;
            pixels[i * 4u + 2u] = b;
            pixels[i * 4u + 3u] = a;
        }
        return CreateRgba8Texture(size, pixels, name);
    }

    TextureHandle CreateCheckerboard64(const char* name)
    {
        std::vector<uint8_t> checker(64u * 64u * 4u, 0u);
        for (uint32_t y = 0u; y < 64u; ++y)
        {
            for (uint32_t x = 0u; x < 64u; ++x)
            {
                const uint8_t v = ((x + y) & 1u) ? 255u : 0u;
                const size_t idx = (static_cast<size_t>(y) * 64u + x) * 4u;
                checker[idx + 0u] = v;
                checker[idx + 1u] = v;
                checker[idx + 2u] = v;
                checker[idx + 3u] = 255u;
            }
        }
        return CreateRgba8Texture(64u, checker, name);
    }

    Material* RegisterPbrMaterial(const char* name, MaterialAlphaMode alphaMode = MaterialAlphaMode::Opaque)
    {
        MaterialDocument doc = MaterialDocument::CreateDefaultPBR(name);
        doc.alphaMode = alphaMode;
        return m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    }

    DDGIMaterialMapAtlas::AtlasPassKernels MakeKernels() const
    {
        DDGIMaterialMapAtlas::AtlasPassKernels kernels{};
        kernels.BlitPipeline = m_BlitKernel.PipelineId;
        kernels.BlitLayout = m_BlitKernel.Set0Layout;
        kernels.BlitMeta = m_BlitKernel.Meta.get();
        kernels.MipPipeline = m_MipKernel.PipelineId;
        kernels.MipLayout = m_MipKernel.Set0Layout;
        kernels.MipMeta = m_MipKernel.Meta.get();
        return kernels;
    }

    void ExecuteAtlasPasses(DDGIMaterialMapAtlas& atlas)
    {
        const DDGIMaterialMapAtlas::AtlasPassKernels kernels = MakeKernels();
        m_Frame->BeginFrame(++m_FrameIndex);
        atlas.DeclareAtlasPasses(*m_Frame, kernels);
        m_Frame->Execute();
        atlas.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();
    }

    std::vector<uint8_t> ReadbackAtlasSubresource(DDGIMaterialMapAtlas& atlas, uint32_t mip, uint32_t layer)
    {
        const uint32_t dim = std::max(DDGIMaterialMapAtlas::kLayerSize >> mip, 1u);
        const uint64_t bytes = static_cast<uint64_t>(dim) * dim * 4u;
        BufferHandle readback = m_Device->CreateReadbackBuffer(bytes, "Test.AtlasReadback");
        m_TestBuffers.push_back(readback);

        m_Frame->BeginFrame(++m_FrameIndex);
        const TextureHandle tex = atlas.GetTexture();
        const RG::RGTexture atlasRG = m_Frame->ImportExternalTexture(
            "DDGI.MaterialMapAtlas", tex, ResourceState::ShaderResource, TextureFormat::RGBA8_UNORM,
            DDGIMaterialMapAtlas::kMipCount, atlas.GetTextureLayerCount());
        const RG::RGBuffer rbRG = m_Frame->ImportExternalBuffer("Test.AtlasReadback", readback, bytes);
        m_Frame->AddPass(
            "Test.CopyAtlasMip", PassPhase::kDefault,
            [atlasRG, rbRG, mip, layer](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                RG::RGRange range = RG::RGRange::All();
                range.BaseMip = mip;
                range.MipCount = 1u;
                range.BaseLayer = layer;
                range.LayerCount = 1u;
                p.Read(atlasRG, RG::RGTextureRead::CopySrc, range);
                p.Write(rbRG, RG::RGBufferWrite::CopyDst);
            },
            [tex, readback, mip, layer, dim](RG::RGContext& ctx)
            {
                ctx.Cmd->CopyTextureSubresourceToBuffer(tex, mip, layer, readback, dim, dim);
            });
        m_Frame->MarkOutput(atlasRG, RG::RGImageLayout::ShaderReadOnly);
        m_Frame->Execute();
        m_Device->WaitForIdle();

        std::vector<uint8_t> out(bytes, 0u);
        void* mapped = m_Device->MapBuffer(readback);
        if (mapped)
        {
            std::memcpy(out.data(), mapped, bytes);
            m_Device->UnmapBuffer(readback);
        }
        return out;
    }

    template <typename T>
    std::vector<T> ReadbackStorageBuffer(BufferHandle src, uint64_t bytes)
    {
        BufferHandle readback = m_Device->CreateReadbackBuffer(bytes, "Test.BufReadback");
        m_TestBuffers.push_back(readback);

        m_Frame->BeginFrame(++m_FrameIndex);
        const RG::RGBuffer srcRG = m_Frame->ImportExternalBuffer("Test.SrcBuf", src, bytes);
        const RG::RGBuffer rbRG = m_Frame->ImportExternalBuffer("Test.DstBuf", readback, bytes);
        m_Frame->AddPass(
            "Test.CopyBuf", PassPhase::kDefault,
            [srcRG, rbRG](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Read(srcRG, RG::RGBufferRead::CopySrc);
                p.Write(rbRG, RG::RGBufferWrite::CopyDst);
            },
            [src, readback, bytes](RG::RGContext& ctx)
            {
                ctx.Cmd->CopyBuffer(src, readback, bytes);
            });
        m_Frame->Execute();
        m_Device->WaitForIdle();

        std::vector<T> out(bytes / sizeof(T));
        void* mapped = m_Device->MapBuffer(readback);
        if (mapped)
        {
            std::memcpy(out.data(), mapped, bytes);
            m_Device->UnmapBuffer(readback);
        }
        return out;
    }

    std::unique_ptr<IDevice> m_Device;
    std::unique_ptr<RenderServices> m_Services;
    std::unique_ptr<RG::RGResourcePool> m_PersistentPool;
    std::unique_ptr<RG::RGTransientPool> m_TransientPool;
    std::unique_ptr<RG::RGUploadRing> m_UploadRing;
    std::unique_ptr<RG::RGFrame> m_Frame;
    TestKernel m_BlitKernel;
    TestKernel m_MipKernel;
    std::vector<TextureHandle> m_TestTextures;
    std::vector<BufferHandle> m_TestBuffers;
    uint64_t m_FrameIndex = 0u;
    bool m_ValidationReady = false;
};

}  // namespace

TEST(DDGIMaterialMapAtlasUnitTests, SelectMaxLayersForCapabilitiesMatchesDeviceTierAndArrayLimit)
{
    constexpr uint64_t kGiB = 1024ull * 1024ull * 1024ull;

    RenderingDeviceCapabilities webgpu{};
    webgpu.supportsBindlessResources = false;
    webgpu.supportsRayQuery = false;
    webgpu.maxTextureArrayLayers = 256u;
    EXPECT_EQ(DDGIMaterialMapAtlas::SelectMaxLayersForCapabilities(webgpu),
              DDGIMaterialMapAtlas::kTier0MaxLayers);

    RenderingDeviceCapabilities lowArrayLimit = webgpu;
    lowArrayLimit.maxTextureArrayLayers = 48u;
    EXPECT_EQ(DDGIMaterialMapAtlas::SelectMaxLayersForCapabilities(lowArrayLimit), 48u);

    RenderingDeviceCapabilities swDesktop{};
    swDesktop.supportsBindlessResources = true;
    swDesktop.supportsRayQuery = false;
    swDesktop.maxTextureArrayLayers = 2048u;
    swDesktop.dedicatedVideoMemory = 8ull * kGiB;
    EXPECT_EQ(DDGIMaterialMapAtlas::SelectMaxLayersForCapabilities(swDesktop),
              DDGIMaterialMapAtlas::kTier1MaxLayers);

    RenderingDeviceCapabilities midRt{};
    midRt.supportsBindlessResources = true;
    midRt.supportsRayQuery = true;
    midRt.maxTextureArrayLayers = 2048u;
    midRt.dedicatedVideoMemory = 8ull * kGiB;
    EXPECT_EQ(DDGIMaterialMapAtlas::SelectMaxLayersForCapabilities(midRt),
              DDGIMaterialMapAtlas::kTier2MaxLayers);

    RenderingDeviceCapabilities highRt = midRt;
    highRt.dedicatedVideoMemory = 16ull * kGiB;
    EXPECT_EQ(DDGIMaterialMapAtlas::SelectMaxLayersForCapabilities(highRt),
              DDGIMaterialMapAtlas::kTier3MaxLayers);
}

TEST_F(DDGIMaterialMapAtlasMipTest, TierCapsAndExactMemoryBudgets)
{
    DDGIMaterialMapAtlas atlas(m_Device.get(), &m_Services->Materials());
    EXPECT_EQ(DDGIMaterialMapAtlasTestAccess::GetMaxLayers(atlas),
              DDGIMaterialMapAtlas::SelectMaxLayersForCapabilities(m_Device->GetCapabilities()));

    constexpr uint64_t kMiB = 1024ull * 1024ull;
    EXPECT_EQ(DDGIMaterialMapAtlas::kBytesPerLayer, 21844u);
    EXPECT_LE(static_cast<uint64_t>(DDGIMaterialMapAtlas::kTier3MaxLayers) *
                  DDGIMaterialMapAtlas::kBytesPerLayer,
              16ull * kMiB);
    EXPECT_LE(static_cast<uint64_t>(DDGIMaterialMapAtlas::kTier2MaxLayers) *
                  DDGIMaterialMapAtlas::kBytesPerLayer,
              8ull * kMiB);
    EXPECT_LE(static_cast<uint64_t>(DDGIMaterialMapAtlas::kTier1MaxLayers) *
                  DDGIMaterialMapAtlas::kBytesPerLayer,
              4ull * kMiB);
    EXPECT_LE(static_cast<uint64_t>(DDGIMaterialMapAtlas::kTier0MaxLayers) *
                  DDGIMaterialMapAtlas::kBytesPerLayer,
              2ull * kMiB);

    DDGIMaterialMapAtlasTestAccess::SetMaxLayers(atlas, DDGIMaterialMapAtlas::kTier0MaxLayers);
    EXPECT_EQ(DDGIMaterialMapAtlasTestAccess::GetMaxLayers(atlas), 96u);
    atlas.Refresh();
    EXPECT_EQ(DDGIMaterialMapAtlasTestAccess::GetAtlasTextureBytes(atlas),
              DDGIMaterialMapAtlas::kBytesPerLayer);
    EXPECT_GE(DDGIMaterialMapAtlasTestAccess::GetTotalGpuBytes(atlas),
              DDGIMaterialMapAtlasTestAccess::GetAtlasTextureBytes(atlas));
    for (uint32_t mip = 0u; mip < DDGIMaterialMapAtlas::kMipCount; ++mip)
    {
        EXPECT_TRUE(DDGIMaterialMapAtlasTestAccess::GetMipView(atlas, mip).IsValid())
            << "missing single-mip view " << mip;
    }
    EXPECT_FALSE(
        DDGIMaterialMapAtlasTestAccess::GetMipView(atlas, DDGIMaterialMapAtlas::kMipCount).IsValid());
}

TEST_F(DDGIMaterialMapAtlasMipTest, NonEmissiveMaterialConsumesOneLayerAndEmissiveAllocatesOnlyWhenBound)
{
    Material* mat = RegisterPbrMaterial("OneLayerTest");
    ASSERT_NE(mat, nullptr);
    const TextureHandle albedoTex = CreateSolidRgba8(16u, 200u, 100u, 50u, 255u, "AlbedoTex");
    const TextureHandle metalTex = CreateSolidRgba8(16u, 0u, 128u, 0u, 255u, "MetalTex");
    const TextureHandle emissiveTex = CreateSolidRgba8(16u, 255u, 128u, 0u, 255u, "EmissiveTex");
    mat->SetTexture(kAlbedoMap, albedoTex);
    mat->SetTexture(kMetallicMap, metalTex);

    DDGIMaterialMapAtlas atlas(m_Device.get(), &m_Services->Materials());
    atlas.Refresh();

    const uint32_t slot = mat->GetGpuSceneMaterialIndex();
    EXPECT_EQ(DDGIMaterialMapAtlasTestAccess::GetLayerCount(atlas), 1u)
        << "albedo + metallicRoughness without emissive must bake into 1 diffuse layer";
    EXPECT_EQ(atlas.GetRecordForMaterialSlot(slot).AlbedoLayer, 0.0f);
    EXPECT_EQ(atlas.GetRecordForMaterialSlot(slot).EmissiveLayer, DDGIMaterialMapAtlas::kNoLayer);

    mat->SetTexture(kEmissiveMap, emissiveTex);
    atlas.Refresh();
    EXPECT_EQ(DDGIMaterialMapAtlasTestAccess::GetLayerCount(atlas), 2u);
    EXPECT_EQ(atlas.GetRecordForMaterialSlot(slot).EmissiveLayer, 1.0f);
}

TEST_F(DDGIMaterialMapAtlasMipTest, DiffuseBakeFoldsMetalnessPreservesAlphaAndPublishesAlphaCutoff)
{
    Material* maskMat = RegisterPbrMaterial("MaskMaterial", MaterialAlphaMode::Mask);
    Material* opaqueMat = RegisterPbrMaterial("OpaqueMaterial", MaterialAlphaMode::Opaque);
    ASSERT_NE(maskMat, nullptr);
    ASSERT_NE(opaqueMat, nullptr);

    const Mathematics::Vector4 baseColor(1.0f, 0.5f, 0.25f, 0.8f);
    maskMat->SetVector(kBaseColor, baseColor.v, 4u);
    maskMat->SetFloat(kMetallic, 1.0f);
    maskMat->SetFloat(kAlphaCutoff, 0.35f);
    const TextureHandle albedoTex = CreateSolidRgba8(64u, 204u, 153u, 102u, 191u, "MaskAlbedo");
    const TextureHandle metalTex = CreateSolidRgba8(64u, 0u, 255u, 128u, 255u, "MaskMetal");
    maskMat->SetTexture(kAlbedoMap, albedoTex);
    maskMat->SetTexture(kMetallicMap, metalTex);

    DDGIMaterialMapAtlas atlas(m_Device.get(), &m_Services->Materials());
    ExecuteAtlasPasses(atlas);

    const uint32_t maskSlot = maskMat->GetGpuSceneMaterialIndex();
    const uint32_t opaqueSlot = opaqueMat->GetGpuSceneMaterialIndex();
    const auto& rec = atlas.GetRecordForMaterialSlot(maskSlot);
    ASSERT_GE(rec.AlbedoLayer, 0.0f);
    EXPECT_NEAR(rec.AlphaCutoff, 0.35f, 1.0e-5f);
    EXPECT_FLOAT_EQ(atlas.GetRecordForMaterialSlot(opaqueSlot).AlphaCutoff, 0.0f);

    const std::vector<uint8_t> mip0 =
        ReadbackAtlasSubresource(atlas, 0u, static_cast<uint32_t>(rec.AlbedoLayer));
    ASSERT_EQ(mip0.size(), 64u * 64u * 4u);
    EXPECT_NEAR(static_cast<float>(mip0[0]) / 255.0f, 0.398f, 0.02f);
    EXPECT_NEAR(static_cast<float>(mip0[1]) / 255.0f, 0.149f, 0.02f);
    EXPECT_NEAR(static_cast<float>(mip0[2]) / 255.0f, 0.050f, 0.02f);
    EXPECT_NEAR(static_cast<float>(mip0[3]) / 255.0f, (191.0f / 255.0f) * 0.8f, 0.02f)
        << "diffuse atlas bake must preserve albedo.a * baseColor.a for alpha cutout";

    const auto rows = ReadbackStorageBuffer<TableRowGPU>(atlas.GetTableBuffer(), atlas.GetTableBytes());
    ASSERT_GT(rows.size(), std::max(maskSlot, opaqueSlot));
    EXPECT_NEAR(rows[maskSlot].Layers.w, 0.35f, 1.0e-5f);
    EXPECT_FLOAT_EQ(rows[opaqueSlot].Layers.w, 0.0f);
}

TEST_F(DDGIMaterialMapAtlasMipTest, CheckerboardMipChainDownsamplesToLinearHalfAtMip6)
{
    const TextureHandle checkerTex = CreateCheckerboard64("Checker64");

    Material* mat = RegisterPbrMaterial("CheckerMaterial");
    ASSERT_NE(mat, nullptr);
    const Mathematics::Vector4 white(1.0f, 1.0f, 1.0f, 1.0f);
    mat->SetVector(kBaseColor, white.v, 4u);
    mat->SetFloat(kMetallic, 0.0f);
    mat->SetTexture(kAlbedoMap, checkerTex);

    DDGIMaterialMapAtlas atlas(m_Device.get(), &m_Services->Materials());
    ExecuteAtlasPasses(atlas);

    const uint32_t slot = mat->GetGpuSceneMaterialIndex();
    const auto& rec = atlas.GetRecordForMaterialSlot(slot);
    ASSERT_GE(rec.AlbedoLayer, 0.0f);

    const std::vector<uint8_t> mip6 =
        ReadbackAtlasSubresource(atlas, 6u, static_cast<uint32_t>(rec.AlbedoLayer));
    ASSERT_EQ(mip6.size(), 4u);
    EXPECT_NEAR(static_cast<float>(mip6[0]) / 255.0f, 0.5f, 0.02f);
    EXPECT_NEAR(static_cast<float>(mip6[1]) / 255.0f, 0.5f, 0.02f);
    EXPECT_NEAR(static_cast<float>(mip6[2]) / 255.0f, 0.5f, 0.02f);
    EXPECT_EQ(mip6[3], 255u);

    const auto meanBuf = ReadbackStorageBuffer<uint32_t>(
        DDGIMaterialMapAtlasTestAccess::GetMeanDiffuseBuffer(atlas),
        DDGIMaterialMapAtlasTestAccess::GetMeanDiffuseBytes(atlas));
    ASSERT_GT(meanBuf.size(), slot);
    const ColorLinear meanRgb = DDGIMaterialMapAtlas::UnpackMeanDiffuseRgb(meanBuf[slot]);
    EXPECT_NEAR(meanRgb.r, 0.5f, 0.02f);
    EXPECT_NEAR(meanRgb.g, 0.5f, 0.02f);
    EXPECT_NEAR(meanRgb.b, 0.5f, 0.02f);

    const auto rows = ReadbackStorageBuffer<TableRowGPU>(atlas.GetTableBuffer(), atlas.GetTableBytes());
    ASSERT_GT(rows.size(), slot);
    EXPECT_LE(rows[slot].Layers.z, -1.0f);
    EXPECT_GE(rows[slot].Layers.z, -16777216.0f);
    const uint32_t decodedRgb24 = static_cast<uint32_t>(std::round(-rows[slot].Layers.z)) - 1u;
    const ColorLinear rowRgb = DDGIMaterialMapAtlas::UnpackMeanDiffuseRgb(decodedRgb24);
    EXPECT_NEAR(rowRgb.r, 0.5f, 0.02f);
    EXPECT_NEAR(rowRgb.g, 0.5f, 0.02f);
    EXPECT_NEAR(rowRgb.b, 0.5f, 0.02f);
}

TEST_F(DDGIMaterialMapAtlasMipTest, MultiLayerSharedDiffuseJoinRetainsGpuMeanWithoutFullReblit)
{
    const TextureHandle checkerTex = CreateCheckerboard64("SharedChecker64");
    const TextureHandle greenTex = CreateSolidRgba8(64u, 0u, 200u, 0u, 255u, "SolidGreen64");
    const TextureHandle emissiveTex = CreateSolidRgba8(16u, 255u, 128u, 0u, 255u, "MultiEmissive");
    const TextureHandle redTex = CreateSolidRgba8(32u, 255u, 0u, 0u, 255u, "MultiOverflowRed");

    const Mathematics::Vector4 white(1.0f, 1.0f, 1.0f, 1.0f);

    // Frame 1: 2 diffuse layers + 1 emissive layer fill the 3-layer cap; 3rd diffuse material overflows.
    Material* matA = RegisterPbrMaterial("MultiLayerCheckerA");
    Material* matB = RegisterPbrMaterial("MultiLayerGreenB");
    Material* matC = RegisterPbrMaterial("MultiLayerOverflowC");
    ASSERT_NE(matA, nullptr);
    ASSERT_NE(matB, nullptr);
    ASSERT_NE(matC, nullptr);

    matA->SetVector(kBaseColor, white.v, 4u);
    matA->SetFloat(kMetallic, 0.0f);
    matA->SetTexture(kAlbedoMap, checkerTex);

    matB->SetVector(kBaseColor, white.v, 4u);
    matB->SetFloat(kMetallic, 0.0f);
    matB->SetTexture(kAlbedoMap, greenTex);
    matB->SetTexture(kEmissiveMap, emissiveTex);

    matC->SetVector(kBaseColor, white.v, 4u);
    matC->SetFloat(kMetallic, 0.0f);
    matC->SetTexture(kAlbedoMap, redTex);

    DDGIMaterialMapAtlas atlas(m_Device.get(), &m_Services->Materials());
    DDGIMaterialMapAtlasTestAccess::SetMaxLayers(atlas, 3u);
    ExecuteAtlasPasses(atlas);
    ASSERT_EQ(DDGIMaterialMapAtlasTestAccess::GetLayerCount(atlas), 3u);

    const uint32_t slotA = matA->GetGpuSceneMaterialIndex();
    const uint32_t slotB = matB->GetGpuSceneMaterialIndex();
    const uint32_t slotC = matC->GetGpuSceneMaterialIndex();

    // Frame 2: register a second material matching matA's diffuse layer so no layer re-blits
    // while UploadTables() recreates m_TableBuffer and m_MeanDiffuseBuffer.
    Material* matA2 = RegisterPbrMaterial("MultiLayerCheckerA2");
    ASSERT_NE(matA2, nullptr);
    matA2->SetVector(kBaseColor, white.v, 4u);
    matA2->SetFloat(kMetallic, 0.0f);
    matA2->SetTexture(kAlbedoMap, checkerTex);

    atlas.Refresh();
    const uint32_t slotA2 = matA2->GetGpuSceneMaterialIndex();
    EXPECT_EQ(atlas.GetRecordForMaterialSlot(slotA).AlbedoLayer, 0.0f);
    EXPECT_EQ(atlas.GetRecordForMaterialSlot(slotA2).AlbedoLayer, 0.0f);
    EXPECT_EQ(atlas.GetRecordForMaterialSlot(slotB).AlbedoLayer, 1.0f);
    EXPECT_EQ(atlas.GetRecordForMaterialSlot(slotB).EmissiveLayer, 2.0f);
    EXPECT_EQ(atlas.GetRecordForMaterialSlot(slotC).AlbedoLayer, DDGIMaterialMapAtlas::kOverflowLayer);
    EXPECT_EQ(DDGIMaterialMapAtlasTestAccess::GetPendingBlitCount(atlas), 0u)
        << "joining an existing diffuse layer must not force a full mip-0..6 re-blit";
    EXPECT_EQ(DDGIMaterialMapAtlasTestAccess::GetPendingMeanWritebackCount(atlas), 2u)
        << "table buffer rebuild must re-arm mip-6 mean writeback for both resident diffuse layers only";

    const DDGIMaterialMapAtlas::AtlasPassKernels kernels = MakeKernels();
    m_Frame->BeginFrame(++m_FrameIndex);
    atlas.DeclareAtlasPasses(*m_Frame, kernels);
    uint32_t joinWritebackPasses = 0u;
    for (RG::RGPassId pid = 0u; pid < m_Frame->Graph().PassCount(); ++pid)
    {
        if (std::string_view(m_Frame->Graph().PassName(pid)) == "DDGI.MapMeanWriteback")
            ++joinWritebackPasses;
    }
    m_Frame->Execute();
    atlas.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();
    EXPECT_EQ(joinWritebackPasses, 1u)
        << "multiple resident diffuse layers must batch into one mean writeback pass";

    const auto meanBuf = ReadbackStorageBuffer<uint32_t>(
        DDGIMaterialMapAtlasTestAccess::GetMeanDiffuseBuffer(atlas),
        DDGIMaterialMapAtlasTestAccess::GetMeanDiffuseBytes(atlas));
    const auto rows = ReadbackStorageBuffer<TableRowGPU>(atlas.GetTableBuffer(), atlas.GetTableBytes());
    const uint32_t maxSlot = std::max({slotA, slotA2, slotB, slotC});
    ASSERT_GT(meanBuf.size(), maxSlot);
    ASSERT_GT(rows.size(), maxSlot);

    ExpectSlotMeanNear(meanBuf, rows, slotA, 0.5f, 0.5f, 0.5f, "matA");
    ExpectSlotMeanNear(meanBuf, rows, slotA2, 0.5f, 0.5f, 0.5f, "matA2");
    ExpectSlotMeanNear(meanBuf, rows, slotB, 0.0f, 200.0f / 255.0f, 0.0f, "matB");
    ExpectSlotMeanNear(meanBuf, rows, slotC, 1.0f, 0.0f, 0.0f, "matC");

    // Frame 3: once writebacks and overflow means record, subsequent refreshes queue zero work.
    atlas.Refresh();
    EXPECT_EQ(DDGIMaterialMapAtlasTestAccess::GetPendingBlitCount(atlas), 0u);
    EXPECT_EQ(DDGIMaterialMapAtlasTestAccess::GetPendingMeanWritebackCount(atlas), 0u);
    EXPECT_EQ(DDGIMaterialMapAtlasTestAccess::GetPendingOverflowCount(atlas), 0u);
}

TEST_F(DDGIMaterialMapAtlasMipTest, ModifyingOneOfEightMaterialsSchedulesOnlyOneBlitAndSixMipPasses)
{
    std::vector<Material*> mats;
    mats.reserve(8u);
    for (uint32_t i = 0u; i < 8u; ++i)
    {
        const std::string name = "IncrementalMat" + std::to_string(i);
        Material* mat = RegisterPbrMaterial(name.c_str());
        ASSERT_NE(mat, nullptr);
        const TextureHandle tex = CreateSolidRgba8(
            16u, static_cast<uint8_t>(20u + i * 25u), static_cast<uint8_t>(220u - i * 20u), 80u, 255u,
            name.c_str());
        const Mathematics::Vector4 color(1.0f, 1.0f, 1.0f, 1.0f);
        mat->SetVector(kBaseColor, color.v, 4u);
        mat->SetFloat(kMetallic, 0.0f);
        mat->SetTexture(kAlbedoMap, tex);
        mats.push_back(mat);
    }

    DDGIMaterialMapAtlas atlas(m_Device.get(), &m_Services->Materials());
    ExecuteAtlasPasses(atlas);
    ASSERT_EQ(DDGIMaterialMapAtlasTestAccess::GetLayerCount(atlas), 8u);
    const TextureHandle initialTexture = atlas.GetTexture();
    ASSERT_TRUE(initialTexture.IsValid());

    // Edit baseColor on 1 of 8 materials: atlas texture handle must stay alive and only 1 layer re-blits.
    const Mathematics::Vector4 editedColor(0.25f, 0.75f, 0.5f, 1.0f);
    mats[3]->SetVector(kBaseColor, editedColor.v, 4u);
    atlas.Refresh();

    EXPECT_EQ(atlas.GetTexture(), initialTexture)
        << "editing 1 of 8 materials must not recreate the atlas texture";
    EXPECT_EQ(DDGIMaterialMapAtlasTestAccess::GetPendingBlitCount(atlas), 1u)
        << "modifying 1 of 8 materials must queue only 1 dirty layer blit, not all 8";

    const DDGIMaterialMapAtlas::AtlasPassKernels kernels = MakeKernels();
    m_Frame->BeginFrame(++m_FrameIndex);
    atlas.DeclareAtlasPasses(*m_Frame, kernels);
    uint32_t blitPasses = 0u;
    uint32_t mipPasses = 0u;
    uint32_t meanWritebackPasses = 0u;
    for (RG::RGPassId pid = 0u; pid < m_Frame->Graph().PassCount(); ++pid)
    {
        const std::string_view passName = m_Frame->Graph().PassName(pid);
        if (passName == "DDGI.MapBlit")
            ++blitPasses;
        else if (passName == "DDGI.MapMip")
            ++mipPasses;
        else if (passName == "DDGI.MapMeanWriteback")
            ++meanWritebackPasses;
    }
    m_Frame->Execute();
    atlas.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    EXPECT_EQ(blitPasses, 1u) << "modifying 1 of 8 materials must schedule 1 blit pass";
    EXPECT_EQ(mipPasses, 6u) << "modifying 1 of 8 materials must schedule 6 mip passes";
    EXPECT_LE(meanWritebackPasses, 1u)
        << "modifying 1 of 8 materials must schedule at most 1 mean writeback pass";

    // Unchanged layers keep baked pixels and GPU means; dirty layer 3 reflects the edited tint.
    const uint32_t slot0 = mats[0]->GetGpuSceneMaterialIndex();
    const uint32_t slot3 = mats[3]->GetGpuSceneMaterialIndex();
    const uint32_t slot7 = mats[7]->GetGpuSceneMaterialIndex();
    const uint32_t layer0 =
        static_cast<uint32_t>(atlas.GetRecordForMaterialSlot(slot0).AlbedoLayer);
    const uint32_t layer3 =
        static_cast<uint32_t>(atlas.GetRecordForMaterialSlot(slot3).AlbedoLayer);
    const std::vector<uint8_t> unchangedMip6 = ReadbackAtlasSubresource(atlas, 6u, layer0);
    const std::vector<uint8_t> editedMip6 = ReadbackAtlasSubresource(atlas, 6u, layer3);
    EXPECT_NEAR(static_cast<float>(unchangedMip6[0]) / 255.0f, 20.0f / 255.0f, 0.02f);
    EXPECT_NEAR(static_cast<float>(unchangedMip6[1]) / 255.0f, 220.0f / 255.0f, 0.02f);
    EXPECT_NEAR(static_cast<float>(editedMip6[0]) / 255.0f, (95.0f / 255.0f) * 0.25f, 0.02f);
    EXPECT_NEAR(static_cast<float>(editedMip6[1]) / 255.0f, (160.0f / 255.0f) * 0.75f, 0.02f);

    const auto meanBuf = ReadbackStorageBuffer<uint32_t>(
        DDGIMaterialMapAtlasTestAccess::GetMeanDiffuseBuffer(atlas),
        DDGIMaterialMapAtlasTestAccess::GetMeanDiffuseBytes(atlas));
    const auto rows = ReadbackStorageBuffer<TableRowGPU>(atlas.GetTableBuffer(), atlas.GetTableBytes());
    ASSERT_GT(meanBuf.size(), std::max({slot0, slot3, slot7}));
    ASSERT_GT(rows.size(), std::max({slot0, slot3, slot7}));
    ExpectSlotMeanNear(meanBuf, rows, slot0, 20.0f / 255.0f, 220.0f / 255.0f, 80.0f / 255.0f,
                       "unchanged0");
    ExpectSlotMeanNear(meanBuf, rows, slot3, (95.0f / 255.0f) * 0.25f, (160.0f / 255.0f) * 0.75f,
                       (80.0f / 255.0f) * 0.5f, "edited3");
    ExpectSlotMeanNear(meanBuf, rows, slot7, 195.0f / 255.0f, 80.0f / 255.0f, 80.0f / 255.0f,
                       "unchanged7");
}

TEST_F(DDGIMaterialMapAtlasMipTest, AddingNinthMaterialWithinGeometricCapacityReusesAtlasWithoutReblittingExistingEight)
{
    std::vector<Material*> mats;
    mats.reserve(9u);
    for (uint32_t i = 0u; i < 8u; ++i)
    {
        const std::string name = "GeomCapMat" + std::to_string(i);
        Material* mat = RegisterPbrMaterial(name.c_str());
        ASSERT_NE(mat, nullptr);
        const TextureHandle tex = CreateSolidRgba8(
            16u, static_cast<uint8_t>(20u + i * 25u), static_cast<uint8_t>(220u - i * 20u), 80u, 255u,
            name.c_str());
        const Mathematics::Vector4 white(1.0f, 1.0f, 1.0f, 1.0f);
        mat->SetVector(kBaseColor, white.v, 4u);
        mat->SetFloat(kMetallic, 0.0f);
        mat->SetTexture(kAlbedoMap, tex);
        mats.push_back(mat);
    }

    DDGIMaterialMapAtlas atlas(m_Device.get(), &m_Services->Materials());
    ExecuteAtlasPasses(atlas);
    ASSERT_EQ(DDGIMaterialMapAtlasTestAccess::GetLayerCount(atlas), 8u);
    EXPECT_GE(atlas.GetTextureLayerCount(), 9u)
        << "geometric capacity growth must reserve headroom past 8 layers up to m_MaxLayers";
    EXPECT_LE(atlas.GetTextureLayerCount(), DDGIMaterialMapAtlasTestAccess::GetMaxLayers(atlas));
    const TextureHandle initialTexture = atlas.GetTexture();
    ASSERT_TRUE(initialTexture.IsValid());

    // Stream in a 9th unique textured material: capacity already holds >= 9, so only layer 8 blits.
    Material* mat9 = RegisterPbrMaterial("GeomCapMat8");
    ASSERT_NE(mat9, nullptr);
    const TextureHandle tex9 = CreateSolidRgba8(16u, 240u, 40u, 200u, 255u, "GeomCapTex8");
    const Mathematics::Vector4 white(1.0f, 1.0f, 1.0f, 1.0f);
    mat9->SetVector(kBaseColor, white.v, 4u);
    mat9->SetFloat(kMetallic, 0.0f);
    mat9->SetTexture(kAlbedoMap, tex9);
    mats.push_back(mat9);

    atlas.Refresh();
    EXPECT_EQ(atlas.GetTexture(), initialTexture)
        << "adding a 9th material within geometric capacity must reuse the atlas texture";
    EXPECT_EQ(DDGIMaterialMapAtlasTestAccess::GetLayerCount(atlas), 9u);
    EXPECT_EQ(DDGIMaterialMapAtlasTestAccess::GetPendingBlitCount(atlas), 1u)
        << "adding a 9th material within capacity must not re-blit the first 8 layers";

    const DDGIMaterialMapAtlas::AtlasPassKernels kernels = MakeKernels();
    m_Frame->BeginFrame(++m_FrameIndex);
    atlas.DeclareAtlasPasses(*m_Frame, kernels);
    uint32_t blitPasses = 0u;
    uint32_t mipPasses = 0u;
    uint32_t meanWritebackPasses = 0u;
    for (RG::RGPassId pid = 0u; pid < m_Frame->Graph().PassCount(); ++pid)
    {
        const std::string_view passName = m_Frame->Graph().PassName(pid);
        if (passName == "DDGI.MapBlit")
            ++blitPasses;
        else if (passName == "DDGI.MapMip")
            ++mipPasses;
        else if (passName == "DDGI.MapMeanWriteback")
            ++meanWritebackPasses;
    }
    m_Frame->Execute();
    atlas.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    EXPECT_EQ(blitPasses, 1u);
    EXPECT_EQ(mipPasses, 6u);
    EXPECT_LE(meanWritebackPasses, 1u);

    const uint32_t slot0 = mats[0]->GetGpuSceneMaterialIndex();
    const uint32_t slot8 = mats[8]->GetGpuSceneMaterialIndex();
    const uint32_t layer0 =
        static_cast<uint32_t>(atlas.GetRecordForMaterialSlot(slot0).AlbedoLayer);
    const uint32_t layer8 =
        static_cast<uint32_t>(atlas.GetRecordForMaterialSlot(slot8).AlbedoLayer);
    const std::vector<uint8_t> keptMip6 = ReadbackAtlasSubresource(atlas, 6u, layer0);
    const std::vector<uint8_t> addedMip6 = ReadbackAtlasSubresource(atlas, 6u, layer8);
    EXPECT_NEAR(static_cast<float>(keptMip6[0]) / 255.0f, 20.0f / 255.0f, 0.02f);
    EXPECT_NEAR(static_cast<float>(keptMip6[1]) / 255.0f, 220.0f / 255.0f, 0.02f);
    EXPECT_NEAR(static_cast<float>(addedMip6[0]) / 255.0f, 240.0f / 255.0f, 0.02f);
    EXPECT_NEAR(static_cast<float>(addedMip6[1]) / 255.0f, 40.0f / 255.0f, 0.02f);
    EXPECT_NEAR(static_cast<float>(addedMip6[2]) / 255.0f, 200.0f / 255.0f, 0.02f);

    const auto meanBuf = ReadbackStorageBuffer<uint32_t>(
        DDGIMaterialMapAtlasTestAccess::GetMeanDiffuseBuffer(atlas),
        DDGIMaterialMapAtlasTestAccess::GetMeanDiffuseBytes(atlas));
    const auto rows = ReadbackStorageBuffer<TableRowGPU>(atlas.GetTableBuffer(), atlas.GetTableBytes());
    ASSERT_GT(meanBuf.size(), std::max(slot0, slot8));
    ASSERT_GT(rows.size(), std::max(slot0, slot8));
    ExpectSlotMeanNear(meanBuf, rows, slot0, 20.0f / 255.0f, 220.0f / 255.0f, 80.0f / 255.0f, "kept0");
    ExpectSlotMeanNear(meanBuf, rows, slot8, 240.0f / 255.0f, 40.0f / 255.0f, 200.0f / 255.0f, "added8");
}

TEST_F(DDGIMaterialMapAtlasMipTest, OverflowWarningLogsOncePerCountWithActionableFix)
{
    const TextureHandle texA = CreateSolidRgba8(16u, 255u, 0u, 0u, 255u, "WarnTexA");
    const TextureHandle texB = CreateSolidRgba8(16u, 0u, 255u, 0u, 255u, "WarnTexB");
    const TextureHandle texC = CreateSolidRgba8(16u, 0u, 0u, 255u, 255u, "WarnTexC");

    Material* matA = RegisterPbrMaterial("WarnMatA");
    Material* matB = RegisterPbrMaterial("WarnMatB");
    ASSERT_NE(matA, nullptr);
    ASSERT_NE(matB, nullptr);
    matA->SetTexture(kAlbedoMap, texA);
    matB->SetTexture(kAlbedoMap, texB);

    TestLog::ScopedUninitializedLoggerRestore loggerRestore;
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);

    DDGIMaterialMapAtlas atlas(m_Device.get(), &m_Services->Materials());
    DDGIMaterialMapAtlasTestAccess::SetMaxLayers(atlas, 1u);
    atlas.Refresh();
    Logger::Log::Flush();

    constexpr std::string_view kFixText =
        "exceeded this device's 1-layer cap and use a 4-byte mean diffuse color. Use fewer unique textured "
        "materials in the scene.";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, kFixText), 1u)
        << "first overflow must log once with actionable fix";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "raise the GI tier"), 0u);

    // An unrelated layout change at the same overflow count (1) must not repeat the warning.
    const Mathematics::Vector4 tinted(0.8f, 0.8f, 0.8f, 1.0f);
    matA->SetVector(kBaseColor, tinted.v, 4u);
    atlas.Refresh();
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, kFixText), 1u)
        << "repeating the same overflow count must not spam the log";

    // Raising overflow count to 2 logs one new warning.
    Material* matC = RegisterPbrMaterial("WarnMatC");
    ASSERT_NE(matC, nullptr);
    matC->SetTexture(kAlbedoMap, texC);
    atlas.Refresh();
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, kFixText), 2u)
        << "a new overflow count must emit a fresh warning";
}

TEST_F(DDGIMaterialMapAtlasMipTest, OverflowGltfMaterialWithMetallicFactorOneReturnsRedMeanNotBlack)
{
    // Classic glTF dielectric: metallicFactor=1.0, real metalness=0.0 in metallicRoughnessMap.b.
    const Mathematics::Vector4 white(1.0f, 1.0f, 1.0f, 1.0f);
    const Mathematics::Vector4 nearWhite(0.99f, 1.0f, 1.0f, 1.0f);
    const TextureHandle redAlbedo = CreateSolidRgba8(32u, 255u, 0u, 0u, 204u, "OverflowRed");
    const TextureHandle dielectricMetal = CreateSolidRgba8(32u, 0u, 200u, 0u, 255u, "OverflowDielectric");

    // Two distinct glTF-style materials against a 1-layer cap guarantee one occupies layer 0 and
    // the other deterministically overflows regardless of GUID iteration order.
    Material* matA = RegisterPbrMaterial("OverflowGltfRedA");
    Material* matB = RegisterPbrMaterial("OverflowGltfRedB");
    ASSERT_NE(matA, nullptr);
    ASSERT_NE(matB, nullptr);

    matA->SetVector(kBaseColor, white.v, 4u);
    matA->SetFloat(kMetallic, 1.0f);
    matA->SetTexture(kAlbedoMap, redAlbedo);
    matA->SetTexture(kMetallicMap, dielectricMetal);

    matB->SetVector(kBaseColor, nearWhite.v, 4u);
    matB->SetFloat(kMetallic, 1.0f);
    matB->SetTexture(kAlbedoMap, redAlbedo);
    matB->SetTexture(kMetallicMap, dielectricMetal);

    DDGIMaterialMapAtlas atlas(m_Device.get(), &m_Services->Materials());
    DDGIMaterialMapAtlasTestAccess::SetMaxLayers(atlas, 1u);
    atlas.Refresh();

    ASSERT_EQ(DDGIMaterialMapAtlasTestAccess::GetLayerCount(atlas), 1u);
    ASSERT_EQ(DDGIMaterialMapAtlasTestAccess::GetOverflowMaterialCount(atlas), 1u);

    const uint32_t slotA = matA->GetGpuSceneMaterialIndex();
    const uint32_t slotB = matB->GetGpuSceneMaterialIndex();
    const bool aOverflowed =
        atlas.GetRecordForMaterialSlot(slotA).AlbedoLayer == DDGIMaterialMapAtlas::kOverflowLayer;
    const uint32_t overflowSlot = aOverflowed ? slotA : slotB;
    const Material* overflowMat = aOverflowed ? matA : matB;
    const auto& overflowRec = atlas.GetRecordForMaterialSlot(overflowSlot);
    ASSERT_EQ(overflowRec.AlbedoLayer, DDGIMaterialMapAtlas::kOverflowLayer);

    // Frame-0 CPU seed contract: metallicFactor=1 with a bound metallic map assumes dielectric on CPU.
    const ColorLinear seedRgb = DDGIMaterialMapAtlas::UnpackMeanDiffuseRgb(overflowRec.MeanDiffusePacked);
    EXPECT_GT(seedRgb.r, 0.95f) << "frame-0 CPU seed must not bounce black on glTF metallicFactor=1";
    EXPECT_GT(seedRgb.g, 0.95f);
    EXPECT_GT(seedRgb.b, 0.95f);

    const uint64_t epochBeforeGpu = atlas.GetLayoutEpoch();

    // GPU Mode-2 OverflowMean computes the texture-averaged red diffuse (1, 0, 0) and feeds it back to SW.
    ExecuteAtlasPasses(atlas);
    const auto meanBuf = ReadbackStorageBuffer<uint32_t>(
        DDGIMaterialMapAtlasTestAccess::GetMeanDiffuseBuffer(atlas),
        DDGIMaterialMapAtlasTestAccess::GetMeanDiffuseBytes(atlas));
    ASSERT_GT(meanBuf.size(), overflowSlot);
    const ColorLinear gpuMean = DDGIMaterialMapAtlas::UnpackMeanDiffuseRgb(meanBuf[overflowSlot]);
    EXPECT_GT(gpuMean.r, 0.95f) << "HW GPU overflow mean must be red, not black";
    EXPECT_LT(gpuMean.g, 0.02f);
    EXPECT_LT(gpuMean.b, 0.02f);
    EXPECT_NEAR(static_cast<float>((meanBuf[overflowSlot] >> 24u) & 0xFFu) / 255.0f, 204.0f / 255.0f,
                0.02f);

    const auto rows = ReadbackStorageBuffer<TableRowGPU>(atlas.GetTableBuffer(), atlas.GetTableBytes());
    ASSERT_GT(rows.size(), overflowSlot);
    EXPECT_EQ(rows[overflowSlot].Layers.x, DDGIMaterialMapAtlas::kOverflowLayer);
    const uint32_t rgb24 = static_cast<uint32_t>(std::round(-rows[overflowSlot].Layers.z)) - 1u;
    const ColorLinear rowMean = DDGIMaterialMapAtlas::UnpackMeanDiffuseRgb(rgb24);
    EXPECT_GT(rowMean.r, 0.95f);
    EXPECT_LT(rowMean.g, 0.02f);
    EXPECT_LT(rowMean.b, 0.02f);

    // Poll completed overflow readback on the next Refresh: SW BakeUberMaterial must match HW red mean.
    atlas.Refresh();
    EXPECT_GT(atlas.GetLayoutEpoch(), epochBeforeGpu)
        << "overflow GPU mean readback must bump layout epoch so SW scene re-bakes";
    const SceneBvh::UberMaterial bakedAfterGpu = BakeUberMaterial(overflowMat, &atlas);
    EXPECT_GT(bakedAfterGpu.BaseColorR, 0.95f) << "SW overflow record must match HW red GPU mean";
    EXPECT_LT(bakedAfterGpu.BaseColorG, 0.02f);
    EXPECT_LT(bakedAfterGpu.BaseColorB, 0.02f);
    EXPECT_FLOAT_EQ(bakedAfterGpu.Metalness, 0.0f);
}

TEST(DDGIMaterialMapAtlasEncodingTests, Exact24BitMeanDiffuseFloatRoundTrip)
{
    const uint32_t samples[] = {0x000000u, 0x0000FFu, 0x00FF00u, 0xFF0000u, 0x804020u, 0xFFFFFFu};
    for (uint32_t rgb24 : samples)
    {
        const float encoded = DDGIMaterialMapAtlas::EncodeMeanDiffuseLayerZ(rgb24 | 0xFF000000u);
        ASSERT_TRUE(std::isfinite(encoded));
        EXPECT_LE(encoded, -1.0f);
        EXPECT_GE(encoded, -16777216.0f);
        const uint32_t decoded = static_cast<uint32_t>(std::round(-encoded)) - 1u;
        EXPECT_EQ(decoded, rgb24);
    }
}

#ifdef __APPLE__
TEST(DDGIMaterialMapAtlasMetalTests, ShadersTranslateAndDispatchCleanlyOnNativeMetal)
{
    DeviceDesc desc{};
    desc.preferredAPI = GraphicsAPI::Metal;
    desc.enableDebugLayer = false;
    auto device = DeviceFactory::CreateDevice(desc);
    ASSERT_NE(device, nullptr);
    ASSERT_TRUE(device->Initialize(desc));
    ASSERT_EQ(device->GetAPI(), GraphicsAPI::Metal);

    struct MetalGuard
    {
        IDevice* Dev = nullptr;
        ~MetalGuard()
        {
            if (Dev)
            {
                Dev->WaitForIdle();
                Dev->Shutdown();
            }
        }
    } guard{device.get()};

    for (const char* pkgPath : {"Shaders/ddgi_map_atlas_blit.shaderpkg",
                                "Shaders/ddgi_map_atlas_mip.shaderpkg",
                                "Shaders/gi_light_grid_build.shaderpkg",
                                "Shaders/ddgi_trace_hw.shaderpkg"})
    {
        ShaderPackage pkg{};
        std::string err;
        ASSERT_TRUE(LoadShaderPkg(pkgPath, device->PreferredShaderSource(), pkg, &err))
            << pkgPath << ": " << err;
        ComputePipelineDesc cd{};
        cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(pkg.stageBytes.at("cs"));
        cd.DebugName = pkgPath;
        MaterialHelper::ApplyShaderMetaToComputeDesc(*device, pkg.meta, cd,
                                                     MaterialBuilder::MergeMode::Auto, {true, 128}, {},
                                                     &err);
        const ComputePipelineId id = device->InternComputePipeline(std::move(cd));
        const PipelineHandle pipe = device->GetOrCreateComputePipeline(id);
        EXPECT_TRUE(pipe.IsValid()) << "Native Metal SPIRV-Cross/MSL compile failed for " << pkgPath;
    }
}
#endif
