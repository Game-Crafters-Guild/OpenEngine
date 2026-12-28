#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "Assets/AssetManager.h"
#include "Assets/TextureCook.h"
#include "Components/Rendering/Skybox.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/SkyEnvironmentSystem.h"
#include "EngineLogCapture.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ResidentTextureReport.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Engine/Rendering/TextureService.h"
#include "Rendering/Core/CommandList.h"
#include "StagedTestPaths.h"
#include "TestDeviceHelper.h"
#include "TestEnvVar.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
// The SDK headers declare ::GUID, which collides with GameEngine::GUID under this file's using-directive:
// declare the one kernel32 function as fileapi.h does (DWORD is unsigned long, LPCWSTR is const wchar_t*).
extern "C" __declspec(dllimport) unsigned long __stdcall GetShortPathNameW(const wchar_t* longPath, wchar_t* shortPath,
                                                                          unsigned long shortPathLength);
#endif

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace GameEngine::Engine::Renderer
{
// Seed the existing worker-completion boundary without depending on thread
// timing. All admission, GPU publication and pending-bind cleanup run normally.
struct TextureCoverageUploadTestAccess
{
    static void Queue(TextureService& service, const GUID& texture, const GUID& material,
                      const SharedPtr<Asset>& decoded, StringId slot = StringId{})
    {
        std::lock_guard lock(service.m_PendingTexturesMutex);
        const auto epoch = service.m_TextureEpochByGuid[texture];
        service.m_PendingGpuUploads.push_back({texture, decoded, epoch});
        service.m_PendingTextureBinds.push_back({material, slot, texture});
        service.m_TextureLoadHandles.try_emplace(texture);
    }
    static bool HasLoadHandle(TextureService& service, const GUID& texture)
    {
        std::lock_guard lock(service.m_PendingTexturesMutex);
        return service.m_TextureLoadHandles.contains(texture);
    }
    static bool UploadJobsIdle(TextureService& service) { return service.m_UploadJobCounter.IsZero(); }
    // What an Evict does to a load's epoch, without the rest of the Evict: a queued result stays.
    static void SupersedeLoadEpoch(TextureService& service, const GUID& texture)
    {
        std::lock_guard lock(service.m_PendingTexturesMutex);
        ++service.m_TextureEpochByGuid[texture];
    }
    static void FillImageSlots(TextureService& service, TextureHandle texture)
    {
        BindlessTextureDesc desc{};
        desc.textureHandle = texture;
        desc.debugName = "Coverage";
        const uint32_t count = service.m_Device->GetCapabilities().maxBindlessTextures;
        const uint32_t used = service.m_Bindless->GetStats().totalBindlessTextures;
        // Reserve the remaining slots in the manager without uploading more textures.
        for (uint32_t slot = used + 1; slot < count; ++slot)
            ASSERT_NE(service.m_Bindless->CreateBindlessTexture(desc), kInvalidBindlessTexture);
    }
    static bool Uploaded(TextureService& service, const GUID& texture)
    {
        return service.m_TextureGPUCache.Contains(texture);
    }
    static TextureHandle Cached(TextureService& service, const GUID& texture)
    {
        TextureGPUCache::Entry entry;
        service.m_TextureGPUCache.TryGet(texture, entry);
        return entry.Texture;
    }
    static TextureHandle CachedCompanion(TextureService& service, const GUID& texture)
    {
        TextureGPUCache::Entry entry;
        service.m_TextureGPUCache.TryGet(texture, entry);
        return entry.NormalVarianceCompanion;
    }
};
} // namespace GameEngine::Engine::Renderer

namespace
{
namespace fs = std::filesystem;

#if defined(_WIN32)
// The 8.3 short spelling of an existing path. Empty when the volume keeps no short name for it,
// or when GetShortPathNameW fails.
fs::path ShortSpelling(const fs::path& path)
{
    const unsigned long size = ::GetShortPathNameW(path.c_str(), nullptr, 0);
    if (size == 0)
        return {};
    std::wstring buffer(size, L'\0');
    const unsigned long length = ::GetShortPathNameW(path.c_str(), buffer.data(), size);
    if (length == 0 || length >= size)
        return {};
    buffer.resize(length);
    return buffer == path.native() ? fs::path{} : fs::path(buffer);
}
#endif

class TextureCoverageGPU : public testing::Test
{
  protected:
    inline static fs::path s_Workspace, s_PreviousDirectory;
    // Windows: the long-named temp root, its 8.3 spelling (empty where the volume keeps none) and
    // what temp_directory_path() reported while TMP held that spelling.
    inline static fs::path s_LongTempRoot, s_ShortTempRoot, s_ReportedTempRoot;
    std::unique_ptr<IDevice> m_Device;
    Engine::Renderer::MaterialRegistry m_Materials;
    Engine::Renderer::TextureService m_Textures;
    PipelineHandle m_Pipeline;
    SamplerHandle m_Sampler;
    DescriptorSetLayoutDesc m_Layout;
    TextureGpuTranscodeTarget m_PreviousTranscodeTarget = TextureAsset::GetGpuTranscodeTarget();

    static void SetUpTestSuite()
    {
        s_PreviousDirectory = fs::current_path();
        s_Workspace = MakeWorkspace();
        fs::create_directories(s_Workspace / "Assets");
        auto& engine = EngineCore::GetInstance();
        ScriptsConfig scripts;
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        engine.SetScriptsConfig(scripts);
        ApplicationConfig config;
        config.WorkspaceDirectory = s_Workspace.string();
        config.EnableEditor = false;
        ASSERT_TRUE(engine.Initialize(config));
    }
    static void TearDownTestSuite()
    {
        EngineCore::GetInstance().Shutdown();
        fs::current_path(s_PreviousDirectory);
        std::error_code error;
        fs::remove_all(s_Workspace, error);
        if (!s_LongTempRoot.empty())
            fs::remove_all(s_LongTempRoot, error);
    }
    // On Windows the workspace is made while TMP holds an 8.3 spelling: the engine resolves its
    // workspace root to the long form, so the fixture's paths match it only through the helper.
    static fs::path MakeWorkspace()
    {
#if defined(_WIN32)
        s_LongTempRoot = TestUtils::MakeUniqueTempDirectory("ge-coverage-gpu-long-root");
        s_ShortTempRoot = ShortSpelling(s_LongTempRoot);
        if (!s_ShortTempRoot.empty())
        {
            const Testing::ScopedEnvVar shortTmp("TMP", PathToUtf8(s_ShortTempRoot));
            std::error_code error;
            s_ReportedTempRoot = fs::temp_directory_path(error);
            return TestUtils::MakeUniqueTempDirectory("ge-coverage-gpu");
        }
#endif
        return TestUtils::MakeUniqueTempDirectory("ge-coverage-gpu");
    }
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "Vulkan m_Device unavailable";
        m_Materials.Initialize(m_Device.get());
        ASSERT_TRUE(m_Textures.Initialize(m_Device.get(), m_Materials,
                                          RendererProfile::FromCapabilities(m_Device->GetCapabilities())));
        m_Sampler = m_Device->CreateSampler(SamplerDesc::MaterialLinearRepeat("Coverage.Trilinear"));
        ASSERT_TRUE(m_Sampler.IsValid());
        DescriptorBinding binding{};
        binding.binding = 0;
        binding.type = DescriptorType::CombinedImageSampler;
        binding.count = 1;
        binding.shaderStages = kShaderStageFragment;
        m_Layout.bindings.push_back(binding);
        PipelineDesc desc{};
        desc.type = PipelineType::Graphics;
        desc.vertexShader = Read(TestPaths::StagedRoot() / "Shaders/texture_coverage_probe.vert.spv");
        desc.pixelShader = Read(TestPaths::StagedRoot() / "Shaders/texture_coverage_probe.frag.spv");
        ASSERT_FALSE(desc.vertexShader.empty());
        ASSERT_FALSE(desc.pixelShader.empty());
        desc.topology = PrimitiveTopology::TriangleList;
        desc.AddDynamicState(DynamicState::Viewport);
        desc.AddDynamicState(DynamicState::Scissor);
        desc.EnableDepthTest(false);
        desc.SetCullingMode(CullModeFlagBits::None);
        desc.descriptorSetLayouts = {m_Layout};
        desc.pushConstantSize = 24;
        desc.pushConstantStagesMask = kShaderStageFragment;
        desc.colorAttachmentFormats = {uint32_t(Rendering::TextureFormat::R32G32B32A32_FLOAT)};
        m_Pipeline = m_Device->CreatePipeline(desc);
        ASSERT_TRUE(m_Pipeline.IsValid());
    }
    void TearDown() override
    {
        TextureAsset::SetGpuTranscodeTarget(m_PreviousTranscodeTarget);
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        if (m_Pipeline.IsValid())
            m_Device->DestroyPipeline(m_Pipeline);
        if (m_Sampler.IsValid())
            m_Device->DestroySampler(m_Sampler);
        m_Textures.Shutdown();
        m_Materials.Shutdown();
        m_Device.reset();
    }
    void BindCookedNormalMap(const GUID& material, GUID& outTexture);
    // Feeds the asset manager and the upload drain until the material's textures are bound, at most 20 s.
    void WaitForMaterialBinding(const GUID& material);
    static std::vector<uint8> Read(const fs::path& path)
    {
        std::ifstream stream(path, std::ios::binary);
        return std::vector<uint8>(std::istreambuf_iterator<char>(stream), {});
    }
    // Writes a square TGA of `size` texels a side from `texels`, already in file order (B, G, R, A,
    // or gray and alpha), into the workspace and returns its path.
    static fs::path WriteTga(int size, bool grayAlpha, const std::vector<uint8>& texels)
    {
        const auto path = s_Workspace / "Assets" / (GUID::Generate().ToString() + ".tga");
        std::vector<uint8> bytes(18, 0);
        bytes[2] = grayAlpha ? 3 : 2;
        bytes[12] = uint8(size & 0xff);
        bytes[13] = uint8(size >> 8);
        bytes[14] = uint8(size & 0xff);
        bytes[15] = uint8(size >> 8);
        bytes[16] = grayAlpha ? 16 : 32;
        bytes[17] = 0x28;
        bytes.insert(bytes.end(), texels.begin(), texels.end());
        std::ofstream stream(path, std::ios::binary);
        stream.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        stream.close();
        return path;
    }
    // A square TGA of `size` texels a side (64 unless a test needs a slow decode).
    fs::path Image(bool grayAlpha = false, int size = 64)
    {
        std::vector<uint8> texels;
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x)
            {
                // Repeated small, irregular leaf islands produce meaningful erosion
                // at intermediate levels while retaining tied coarse tail levels.
                const int dx = x % 16 - 7, dy = y % 16 - 7;
                const uint8 alpha = dx * dx + 2 * dy * dy < 37 ? 255 : 0;
                if (grayAlpha)
                    texels.insert(texels.end(), {uint8(91 + x + y), alpha});
                else
                    texels.insert(texels.end(), {uint8(51 + x), uint8(77 + y), uint8(91 + x + y), alpha});
            }
        return WriteTga(size, grayAlpha, texels);
    }
    // A 256 x 256 leaf atlas with sparse cut-out alpha: in each 32 x 32 cell one leaf, 18 by 9
    // texels at alpha 255, on alpha 0. About 12% of the texels pass, as in a sparse foliage card.
    fs::path SparseLeaves()
    {
        constexpr int kSize = 256, kCell = 32;
        std::vector<uint8> texels;
        for (int y = 0; y < kSize; ++y)
            for (int x = 0; x < kSize; ++x)
            {
                const float dx = float(x % kCell - kCell / 2) / 9.0f, dy = float(y % kCell - kCell / 2) / 4.5f;
                const uint8 alpha = dx * dx + dy * dy <= 1.0f ? 255 : 0;
                texels.insert(texels.end(), {uint8(40), uint8(120), uint8(60), alpha});
            }
        return WriteTga(kSize, false, texels);
    }
    // A sparse leaf atlas registered in the workspace, with no coverage choice.
    std::pair<fs::path, GUID> RegisteredSparseLeaves()
    {
        const fs::path path = SparseLeaves();
        const auto id = EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetByPath(path);
        EXPECT_TRUE(id.IsOk());
        return {path, id.IsOk() ? id.Value() : GUID::Null()};
    }
    static std::string Stored(const fs::path& path, const char* key)
    {
        std::string value;
        EngineCore::GetInstance().GetAssetManager().GetRegistry().TryGetMetaValue(path, key, value);
        return value;
    }
    // The value of `key` that the cook and the upload apply: recorded for the session or stored.
    static std::string Applied(const fs::path& path, const char* key)
    {
        std::string value;
        EngineCore::GetInstance().GetAssetManager().GetRegistry().TryGetSessionOrStoredMetaValue(path, key, value);
        return value;
    }
    // The bytes the project's asset database saves now.
    static std::string SavedDatabase()
    {
        const fs::path file = s_Workspace / "saved.assetdb";
        EXPECT_TRUE(EngineCore::GetInstance().GetAssetManager().GetRegistry().SaveToFile(file));
        std::ifstream in(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    // Binds `texture` to the albedo slot of a new material with `alphaMode` and `cutoff`, as the
    // editor binds a material document. Returns the material.
    GUID AssignAlbedo(const GUID& texture, MaterialAlphaMode alphaMode, float cutoff)
    {
        MaterialDocument doc{};
        doc.schemaVersion = 3;
        doc.materialName = "Leaves";
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = "Surfaces/standard_pbr.glsl";
        doc.alphaMode = alphaMode;
        doc.properties["alphaCutoff"] = cutoff;
        const GUID material = GUID::Generate();
        EXPECT_NE(m_Materials.Register(material, doc), nullptr);
        doc.textures["albedoMap"] = texture.ToString();
        m_Textures.UpdateMaterialTextures(material, doc);
        return material;
    }
    // Uploads `texture` for the albedo slot of a new material and returns the material.
    GUID ShowOnAMaterial(const GUID& texture)
    {
        const GUID material = AssignAlbedo(texture, MaterialAlphaMode::Opaque, .5f);
        EXPECT_TRUE(WaitForUpload(texture).IsValid());
        WaitForMaterialBinding(material);
        return material;
    }
    // Feeds the asset manager and the upload drain until `done`, at most 20 s, and expects the albedo slot of
    // `material` to show a texture that is alive after each flush.
    template <typename Done>
    void PumpWhileTheSlotShowsATexture(const GUID& material, Done done)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!done() && std::chrono::steady_clock::now() < deadline)
        {
            EngineCore::GetInstance().GetAssetManager().Update();
            m_Textures.FlushPendingUploads();
            const TextureHandle shown = m_Materials.Find(material)->GetTexture(HashStringId("albedoMap"));
            ASSERT_TRUE(shown.IsValid()) << "the slot went back to its default";
            ASSERT_TRUE(m_Device->IsTextureAlive(shown)) << "the slot shows a destroyed texture";
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    // AssignAlbedo at the probe's cutoff, then the texture's upload once the bind has loaded it.
    TextureHandle BindAlbedo(const GUID& texture, MaterialAlphaMode alphaMode)
    {
        AssignAlbedo(texture, alphaMode, .538f);
        return WaitForUpload(texture);
    }
    // A square SVG of `size` px a side. The import cook does not read SVG, so its assign runs an
    // upload job that rasterizes it on a worker; at 2048 px that is still running when a test
    // evicts it or shuts the service down.
    fs::path Svg(int size)
    {
        const auto path = s_Workspace / "Assets" / (GUID::Generate().ToString() + ".svg");
        std::ofstream(path) << "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" << size << "\" height=\"" << size
                            << "\"><circle cx=\"50%\" cy=\"50%\" r=\"40%\" fill=\"#4a7\"/></svg>";
        return path;
    }
    void Set(const fs::path& path, const char* key, const char* value)
    {
        ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().GetRegistry().SetMetaValue(path, key, value));
    }
    GUID Register(const fs::path& path, bool coverage)
    {
        Set(path, kTextureCompressionMetaKey, "none");
        Set(path, kTextureColorSpaceMetaKey, "srgb");
        Set(path, kTextureAlphaCoverageMetaKey, coverage ? "1" : "0");
        Set(path, kTextureAlphaCutoffMetaKey, ".538");
        return EngineCore::GetInstance().GetAssetManager().GetRegistry().GetAssetGUID(path);
    }
    // The cooked artifacts the derived cache holds for `texture`.
    static size_t CookedArtifacts(const GUID& texture)
    {
        const auto root = EngineCore::GetInstance().GetAssetManager().GetRegistry().TryGetCacheRoot(texture);
        if (!root)
            return 0;
        size_t count = 0;
        std::error_code error;
        for (const auto& entry : fs::directory_iterator(*root / "Tex", error))
            count += entry.path().filename().string().rfind(texture.ToString(), 0) == 0 ? 1 : 0;
        return count;
    }
    // Pumps the asset manager and the upload drain until GetOrUpload's load of the texture has
    // an outcome (an upload, or a refusal cached as no texture), and returns it.
    TextureHandle WaitForUpload(const GUID& texture)
    {
        using Access = Engine::Renderer::TextureCoverageUploadTestAccess;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        TextureHandle handle = m_Textures.GetOrUpload(texture);
        while (!Access::Uploaded(m_Textures, texture) && std::chrono::steady_clock::now() < deadline)
        {
            EngineCore::GetInstance().GetAssetManager().Update();
            m_Textures.FlushPendingUploads();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            handle = m_Textures.GetOrUpload(texture);
        }
        return handle;
    }
    std::vector<float> Render(TextureHandle texture, uint32 width, uint32 height, float lod,
                              uint32 mode = 0, float phase = 0.0f)
    {
        TextureDesc desc{};
        desc.width = width;
        desc.height = height;
        desc.format = uint32_t(Rendering::TextureFormat::R32G32B32A32_FLOAT);
        desc.usage = uint32_t(TextureUsage::RenderTarget | TextureUsage::TransferSrc);
        const auto target = m_Device->CreateTexture(desc);
        const auto readback = m_Device->CreateReadbackBuffer(size_t(width) * height * 16);
        const auto set = m_Device->CreateDescriptorSet({m_Layout, "Coverage.Image", true});
        EXPECT_TRUE(target.IsValid());
        EXPECT_TRUE(readback.IsValid());
        EXPECT_TRUE(set.IsValid());
        m_Device->UpdateCombinedImageSamplerBinding(set, 0, texture, m_Sampler);
        struct Push
        {
            float lod, cutoff, phaseX, phaseY;
            uint32 mode, pad0;
        };
        const Push push{lod, .538f, phase, phase * .37f, mode, 0u};
        auto commands = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        commands->Begin();
        commands->Barrier(ResourceBarrier::CreateTextureBarrier(target, ResourceState::Undefined, ResourceState::RenderTarget));
        RenderPassDesc pass{};
        pass.colorTargetCount = 1;
        pass.colorTargets[0] = target;
        pass.clearColor[0] = true;
        pass.colorStoreOp[0] = RenderPassDesc::StoreOp::Store;
        pass.clearColorValue[0] = ColorLinear(0.0f, 0.0f, 0.0f, 0.0f);
        commands->BeginRenderPass(pass);
        commands->SetViewport(0, 0, static_cast<float>(width), static_cast<float>(height));
        commands->SetScissor(0, 0, width, height);
        commands->SetPipeline(m_Pipeline);
        commands->BindDescriptorSet(0, set, m_Pipeline);
        commands->SetPushConstants(push);
        commands->Draw(6);
        commands->EndRenderPass();
        commands->Barrier(ResourceBarrier::CreateTextureBarrier(target, ResourceState::RenderTarget, ResourceState::CopySource));
        commands->CopyTextureToBuffer(target, readback, width, height);
        commands->End();
        m_Device->ExecuteCommandLists({commands.get()});
        m_Device->WaitForIdle();
        const auto* mapped = static_cast<const float*>(m_Device->MapBuffer(readback));
        EXPECT_NE(mapped, nullptr);
        std::vector<float> pixels;
        if (mapped)
            pixels.assign(mapped, mapped + size_t(width) * height * 4);
        m_Device->UnmapBuffer(readback);
        m_Device->DestroyBuffer(readback);
        m_Device->DestroyTexture(target);
        m_Device->DestroyDescriptorSet(set);
        return pixels;
    }
    static double Coverage(const std::vector<float>& pixels)
    {
        size_t passing = 0;
        for (size_t i = 3; i < pixels.size(); i += 4)
            passing += pixels[i] > .5f;
        return double(passing) / (pixels.size() / 4);
    }
    static float LinearByte(uint8 value)
    {
        const float srgb = value / 255.0f;
        return srgb <= 0.04045f ? srgb / 12.92f : std::pow((srgb + 0.055f) / 1.055f, 2.4f);
    }
};
} // namespace

// The workspace must have the spelling that the engine resolves. The other cases stay green when
// it keeps the 8.3 spelling, so this case is the only check of it.
TEST_F(TextureCoverageGPU, TheWorkspaceIsMadeUnderAnEightDotThreeTempRootOnWindows)
{
#if defined(_WIN32)
    if (s_ShortTempRoot.empty())
        GTEST_SKIP() << "no 8.3 spelling of " << s_LongTempRoot.string()
                     << ": the volume keeps no short names, or GetShortPathNameW failed";
    // A leaf on both sides makes a trailing separator on the reported root compare equal.
    EXPECT_EQ((s_ReportedTempRoot / "leaf").parent_path(), (s_ShortTempRoot / "leaf").parent_path())
        << "TMP did not reach temp_directory_path(), so the short spelling was not exercised";
    EXPECT_EQ(s_Workspace.parent_path(), fs::canonical(s_LongTempRoot))
        << "the workspace keeps the 8.3 spelling: " << s_Workspace.string();
#else
    GTEST_SKIP() << "8.3 short names exist only on Windows";
#endif
}

#if defined(GE_HAVE_KTX)
// The raw upload and the worker cook of a 64 x 64 texture that keeps its coverage hold the same
// five levels, 64 x 64 to 4 x 4, and match at every texel. Past 4 x 4 the sampler holds that level.
TEST_F(TextureCoverageGPU, RawUploadAndWorkerCookMatchEveryTexelThroughTheirLastLevel)
{
    constexpr uint32 kKeptLevels = 5;
    constexpr uint32 kWholeChainLevels = 7;
    for (bool grayAlpha : {false, true})
    {
        SCOPED_TRACE(grayAlpha);
        const auto path = Image(grayAlpha);
        const GUID guid = Register(path, true);
        ASSERT_FALSE(guid.IsNull());
        auto decoded = MakeShared<TextureAsset>(guid, path);
        ASSERT_TRUE(decoded->Load());
        ASSERT_EQ(decoded->GetChannels(), grayAlpha ? 2u : 4u);
        Engine::Renderer::TextureCoverageUploadTestAccess::Queue(m_Textures, guid, GUID::Generate(), decoded);
        m_Textures.FlushPendingUploads();
        const auto raw = m_Textures.GetOrUpload(guid);
        ASSERT_TRUE(raw.IsValid());
        std::vector<std::vector<float>> rawLevels;
        for (uint32 level = 0, extent = 64; level < kKeptLevels; ++level, extent = std::max(extent / 2, 1u))
            rawLevels.push_back(Render(raw, extent, extent, float(level)));
        // The alpha-tested probe (mode 1) samples past the last level as it samples the last level.
        constexpr uint32 kProbeExtent = 64;
        const auto atLastLevel = Render(raw, kProbeExtent, kProbeExtent, float(kKeptLevels - 1), 1);
        for (uint32 level = kKeptLevels; level < kWholeChainLevels; ++level)
            EXPECT_EQ(Render(raw, kProbeExtent, kProbeExtent, float(level), 1), atLastLevel) << "lod " << level;
        auto& assets = EngineCore::GetInstance().GetAssetManager();
        {
            AssetManager::ScopedThreadAssetManager context(&assets);
            TextureAsset cooked(guid, path);
            ASSERT_TRUE(cooked.Load());
            ASSERT_EQ(cooked.GetMipChain().size(), kKeptLevels);
            for (uint32 level = 0; level < kKeptLevels; ++level)
            {
                const auto& mip = cooked.GetMipChain()[level];
                ASSERT_EQ(rawLevels[level].size(), size_t(mip.Width) * mip.Height * 4);
                for (size_t i = 0; i < rawLevels[level].size(); ++i)
                {
                    const auto byte = cooked.GetPixelData()[mip.Offset + i];
                    if (i % 4 == 3)
                        EXPECT_NEAR(rawLevels[level][i], byte / 255.0f, 1e-6f);
                    else
                    {
                        // Hardware sRGB decode is approximate. Bound it by the
                        // neighbouring source codes; raw/adopted GPU arrays below
                        // must still match exactly, including every RGB value.
                        const auto lower = uint8(std::max(int(byte) - 1, 0));
                        const auto upper = uint8(std::min(int(byte) + 1, 255));
                        EXPECT_GE(rawLevels[level][i], LinearByte(lower) - 1e-6f);
                        EXPECT_LE(rawLevels[level][i], LinearByte(upper) + 1e-6f);
                    }
                }
            }
        }
        m_Textures.Evict(guid);
        const auto adopted = WaitForUpload(guid);
        ASSERT_TRUE(adopted.IsValid());
        for (uint32 level = 0, extent = 64; level < kKeptLevels; ++level, extent = std::max(extent / 2, 1u))
            EXPECT_EQ(Render(adopted, extent, extent, float(level)), rawLevels[level]);
    }
}

#endif

// Assigning a texture that is not loaded (the editor's texture assign, UpdateMaterialTextures)
// never decodes it on the calling thread: the call returns with the binding pending, the
// AssetManager load cooks the texture on a worker (a cold cache misses), and FlushPendingUploads
// submits and binds the cooked artifact (#1819).
TEST_F(TextureCoverageGPU, AssigningATextureThatIsNotLoadedCooksItOnAWorkerAndBindsIt)
{
    const fs::path path = Image();
    const GUID texture = Register(path, false);
    MaterialDocument doc{};
    doc.schemaVersion = 3;
    doc.materialName = "TextureAssign";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    const GUID material = GUID::Generate();
    ASSERT_NE(m_Materials.Register(material, doc), nullptr);

    doc.textures["albedoMap"] = texture.ToString();
    m_Textures.UpdateMaterialTextures(material, doc);
    EXPECT_FALSE(m_Textures.IsMaterialTextureBindingComplete(material))
        << "the assign loaded and uploaded the texture on the calling thread";

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!m_Textures.IsMaterialTextureBindingComplete(material) && std::chrono::steady_clock::now() < deadline)
    {
        EngineCore::GetInstance().GetAssetManager().Update();
        m_Textures.FlushPendingUploads();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(m_Textures.IsMaterialTextureBindingComplete(material)) << "the worker load never bound";
    const Engine::Renderer::Material* bound = m_Materials.Find(material);
    ASSERT_NE(bound, nullptr);
    EXPECT_TRUE(bound->GetTexture(HashStringId("albedoMap")).IsValid());
    EXPECT_EQ(CookedArtifacts(texture), 1u) << "the assign uploaded a raw decode instead of cooking";
}

// A normal map's cook writes a BC4 variance companion beside it. Binding the map to the normal
// slot puts the companion's bindless index in the material's row lane, and an eviction returns
// the lane to the black default and frees the companion with its parent.
TEST_F(TextureCoverageGPU, ANormalMapsVarianceCompanionBindsWithTheNormalSlotAndLeavesWithIt)
{
    const GUID material = GUID::Generate();
    GUID texture;
    BindCookedNormalMap(material, texture);
    if (IsSkipped() || HasFatalFailure())
        return;
    const uint32_t black = m_Textures.DefaultBlackBindlessIndex();
    const Engine::Renderer::Material* bound = m_Materials.Find(material);
    const uint32_t normalIndex = bound->GetBindlessTextureIndex(Engine::Renderer::TextureSlot::kNormal);
    EXPECT_NE(bound->GetNormalVarianceIndex(), black) << "the cooked normal map's companion did not bind";
    EXPECT_NE(bound->GetNormalVarianceIndex(), 0u);
    EXPECT_NE(bound->GetNormalVarianceIndex(), normalIndex);
    const TextureHandle parent = Engine::Renderer::TextureCoverageUploadTestAccess::Cached(m_Textures, texture);
    const TextureHandle companion = Engine::Renderer::TextureCoverageUploadTestAccess::CachedCompanion(m_Textures, texture);
    ASSERT_TRUE(companion.IsValid()) << "the cache entry does not own the companion";
    ASSERT_TRUE(m_Device->IsTextureAlive(companion));

    m_Textures.Evict(texture);
    EXPECT_EQ(bound->GetNormalVarianceIndex(), black) << "the evicted normal map left its companion's index bound";
    EXPECT_FALSE(m_Device->IsTextureAlive(parent)) << "the evicted normal map is still alive";
    EXPECT_FALSE(m_Device->IsTextureAlive(companion)) << "the eviction freed the parent but not its companion";
}

// A hot swap re-uploads the normal map with a new companion: the lane moves to the new
// companion's index, and the old companion is freed with the old texture.
TEST_F(TextureCoverageGPU, AHotSwapRetiresTheOldVarianceCompanionWithTheOldTexture)
{
    const GUID material = GUID::Generate();
    GUID texture;
    BindCookedNormalMap(material, texture);
    if (IsSkipped() || HasFatalFailure())
        return;
    const Engine::Renderer::Material* bound = m_Materials.Find(material);
    const uint32_t oldLane = bound->GetNormalVarianceIndex();
    const TextureHandle oldParent = Engine::Renderer::TextureCoverageUploadTestAccess::Cached(m_Textures, texture);
    const TextureHandle oldCompanion = Engine::Renderer::TextureCoverageUploadTestAccess::CachedCompanion(m_Textures, texture);
    ASSERT_TRUE(oldCompanion.IsValid()) << "the cache entry does not own the companion";

    m_Textures.RequestReupload(texture);
    m_Textures.FlushPendingUploads();
    const TextureHandle newParent = Engine::Renderer::TextureCoverageUploadTestAccess::Cached(m_Textures, texture);
    const TextureHandle newCompanion = Engine::Renderer::TextureCoverageUploadTestAccess::CachedCompanion(m_Textures, texture);
    ASSERT_TRUE(newParent.IsValid()) << "the swap left no texture";
    ASSERT_NE(newParent, oldParent) << "the swap kept the old texture";
    ASSERT_TRUE(newCompanion.IsValid()) << "the swapped normal map has no companion";
    EXPECT_NE(newCompanion, oldCompanion);
    EXPECT_EQ(bound->GetNormalVarianceIndex(), m_Textures.GetBindlessIndex(newCompanion))
        << "the lane does not point at the new companion";
    EXPECT_NE(bound->GetNormalVarianceIndex(), oldLane);
    EXPECT_FALSE(m_Device->IsTextureAlive(oldParent)) << "the swap kept the old texture alive";
    EXPECT_FALSE(m_Device->IsTextureAlive(oldCompanion)) << "the swap retired the old texture but not its companion";
}

TEST_F(TextureCoverageGPU, AHotSwapWithoutAnImageSlotKeepsTheUploadedPairAndBindsSafeDefaults)
{
    using Access = Engine::Renderer::TextureCoverageUploadTestAccess;
    const GUID material = GUID::Generate();
    GUID texture;
    BindCookedNormalMap(material, texture);
    if (IsSkipped() || HasFatalFailure())
        return;

    const auto* bound = m_Materials.Find(material);
    const auto oldParent = Access::Cached(m_Textures, texture);
    const auto oldCompanion = Access::CachedCompanion(m_Textures, texture);
    ASSERT_TRUE(m_Device->IsTextureAlive(oldParent));
    ASSERT_TRUE(m_Device->IsTextureAlive(oldCompanion));
    const uint32_t flatNormal = m_Textures.DefaultFlatNormalBindlessIndex();
    const uint32_t black = m_Textures.DefaultBlackBindlessIndex();
    ASSERT_NE(flatNormal, 0u);
    ASSERT_NE(black, 0u);
    ASSERT_NE(bound->GetBindlessTextureIndex(Engine::Renderer::TextureSlot::kNormal), flatNormal);
    ASSERT_NE(bound->GetNormalVarianceIndex(), black);
    ASSERT_NO_FATAL_FAILURE(Access::FillImageSlots(m_Textures, oldParent));

    m_Textures.RequestReupload(texture);
    m_Textures.FlushPendingUploads();

    const auto newParent = Access::Cached(m_Textures, texture);
    const auto newCompanion = Access::CachedCompanion(m_Textures, texture);
    EXPECT_EQ(bound->GetBindlessTextureIndex(Engine::Renderer::TextureSlot::kNormal), flatNormal);
    EXPECT_EQ(bound->GetNormalVarianceIndex(), black);
    EXPECT_EQ(bound->GetTexture(HashStringId("normalMap")), newParent);
    EXPECT_TRUE(m_Device->IsTextureAlive(newParent));
    EXPECT_TRUE(m_Device->IsTextureAlive(newCompanion));
    EXPECT_FALSE(m_Device->IsTextureAlive(oldParent));
    EXPECT_FALSE(m_Device->IsTextureAlive(oldCompanion));
}

// Cooks a 64x64 normal map, binds it to a new material's normal slot and waits for the bind.
// Writes the texture to outTexture; the caller returns on a skip or a fatal failure.
void TextureCoverageGPU::BindCookedNormalMap(const GUID& material, GUID& outTexture)
{
    if (!IsTextureCookEncoderAvailable() || !m_Device->GetCapabilities().supportsTextureCompressionBC)
        GTEST_SKIP() << "BC encode or BC sampling unavailable";
    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
    constexpr int kSize = 64;
    std::vector<uint8> texels;
    for (int y = 0; y < kSize; ++y)
        for (int x = 0; x < kSize; ++x)
            texels.insert(texels.end(), {uint8(238), uint8(((x + y) & 1) ? 64 : 191), uint8(128), uint8(255)});
    const fs::path path = WriteTga(kSize, false, texels);
    Set(path, kTextureUsageMetaKey, "normal");
    const GUID texture = EngineCore::GetInstance().GetAssetManager().GetRegistry().GetAssetGUID(path);
    MaterialDocument doc{};
    doc.schemaVersion = 3;
    doc.materialName = "NormalVarianceCompanion";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    ASSERT_NE(m_Materials.Register(material, doc), nullptr);
    const uint32_t black = m_Textures.DefaultBlackBindlessIndex();
    ASSERT_NE(black, 0u);
    EXPECT_EQ(m_Materials.Find(material)->GetNormalVarianceIndex(), black) << "an unbound normal slot has no variance";

    doc.textures["normalMap"] = texture.ToString();
    m_Textures.UpdateMaterialTextures(material, doc);
    WaitForMaterialBinding(material);
    ASSERT_TRUE(m_Textures.IsMaterialTextureBindingComplete(material)) << "the normal map never bound";
    ASSERT_NE(m_Materials.Find(material), nullptr);
    outTexture = texture;
}

void TextureCoverageGPU::WaitForMaterialBinding(const GUID& material)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!m_Textures.IsMaterialTextureBindingComplete(material) && std::chrono::steady_clock::now() < deadline)
    {
        EngineCore::GetInstance().GetAssetManager().Update();
        m_Textures.FlushPendingUploads();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

// A terrain material library's texture (a GUID consumer with no Material: TerrainExtractionSystem,
// the grass and the ocean resolve theirs through GetOrUpload) cooks on a cold cache like a
// material's: classified as the terrain classifies an albedo, it lands as a BC7 artifact (#3014).
TEST_F(TextureCoverageGPU, GetOrUploadCooksATerrainLibraryTextureOnAColdCache)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "BC encoder unavailable";
    const fs::path path = Image();
    Set(path, kTextureColorSpaceMetaKey, "srgb");
    const GUID texture = EngineCore::GetInstance().GetAssetManager().GetRegistry().GetAssetGUID(path);
    ASSERT_FALSE(texture.IsNull());
    m_Textures.DeclareTextureClassification(texture, TextureColorSpace::SRGB, TextureCookUsage::Color);
    ASSERT_TRUE(WaitForUpload(texture).IsValid()) << "the texture never uploaded";
    EXPECT_EQ(CookedArtifacts(texture), 1u) << "the texture uploaded from a raw decode";
    const auto resident =
        std::dynamic_pointer_cast<TextureAsset>(EngineCore::GetInstance().GetAssetManager().GetAsset(texture));
    ASSERT_NE(resident, nullptr);
    EXPECT_EQ(resident->GetFormat(), GameEngine::TextureFormat::BC7);
}

// GetOrUpload runs on the render thread and on extraction workers: a cook source it has not
// uploaded yet comes back as no texture at once, and lands through the drain. Nothing about it
// is decoded or mipped on the calling thread (an upload log line names that thread).
TEST_F(TextureCoverageGPU, GetOrUploadNeverPreparesACookSourceOnTheCallingThread)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    const fs::path path = Image();
    const GUID texture = Register(path, false);
    EXPECT_FALSE(m_Textures.GetOrUpload(texture).IsValid()) << "the texture was loaded on the calling thread";
    EXPECT_TRUE(WaitForUpload(texture).IsValid()) << "the texture never uploaded";
    Logger::Log::Flush();
    const std::string name = path.filename().string();
    const auto prepared = std::find_if(lines.begin(), lines.end(), [&](const std::string& line)
                                       { return line.find(name) != std::string::npos &&
                                                line.find("on the render thread") != std::string::npos; });
    EXPECT_EQ(prepared, lines.end()) << *prepared;
}

// A load result whose epoch an Evict has since moved is never published, whatever route queued it.
TEST_F(TextureCoverageGPU, ALoadResultFromASupersededEpochIsNotPublished)
{
    using Access = Engine::Renderer::TextureCoverageUploadTestAccess;
    const auto path = Image();
    const GUID texture = Register(path, false);
    auto decoded = MakeShared<TextureAsset>(texture, path);
    ASSERT_TRUE(decoded->Load());
    Access::Queue(m_Textures, texture, GUID::Generate(), decoded);
    Access::SupersedeLoadEpoch(m_Textures, texture);
    m_Textures.FlushPendingUploads();
    EXPECT_FALSE(Access::Uploaded(m_Textures, texture)) << "a superseded load was published";
}

// Evicting a texture while its upload job runs drops the job's result: it is a pre-eviction
// load, so it is never published, and the slot binds the texture assigned after it. The evicted
// texture is an SVG (the upload job's kind) large enough that its raster and mips are still
// running when Evict lands.
TEST_F(TextureCoverageGPU, EvictingATextureWhileItsUploadJobRunsDropsTheJobResult)
{
    using Access = Engine::Renderer::TextureCoverageUploadTestAccess;
    const StringId slot = HashStringId("albedoMap");
    MaterialDocument doc{};
    doc.schemaVersion = 3;
    doc.materialName = "TextureEvictWhileLoading";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    const GUID material = GUID::Generate();
    ASSERT_NE(m_Materials.Register(material, doc), nullptr);
    const Engine::Renderer::Material* bound = m_Materials.Find(material);
    ASSERT_NE(bound, nullptr);

    for (int round = 0; round < 8; ++round)
    {
        SCOPED_TRACE(round);
        const GUID evicted = Register(Svg(2048), false);
        const GUID kept = Register(Image(), false);
        doc.textures["albedoMap"] = evicted.ToString();
        m_Textures.UpdateMaterialTextures(material, doc);
        doc.textures["albedoMap"] = kept.ToString();
        m_Textures.UpdateMaterialTextures(material, doc);
        m_Textures.Evict(evicted);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while ((!m_Textures.IsMaterialTextureBindingComplete(material) || !Access::UploadJobsIdle(m_Textures)) &&
               std::chrono::steady_clock::now() < deadline)
        {
            m_Textures.FlushPendingUploads();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        m_Textures.FlushPendingUploads();
        ASSERT_TRUE(Access::UploadJobsIdle(m_Textures)) << "an upload job never finished";
        EXPECT_FALSE(Access::Uploaded(m_Textures, evicted)) << "the evicted texture's job result was published";
        EXPECT_EQ(bound->GetTexture(slot), m_Textures.GetOrUpload(kept));
    }
}

// Shutdown with upload jobs in flight waits for them, so none outlives the service.
TEST_F(TextureCoverageGPU, ShutdownWaitsForUploadJobsStillRunning)
{
    using Access = Engine::Renderer::TextureCoverageUploadTestAccess;
    MaterialDocument doc{};
    doc.schemaVersion = 3;
    doc.materialName = "TextureShutdownWhileLoading";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    const GUID material = GUID::Generate();
    ASSERT_NE(m_Materials.Register(material, doc), nullptr);
    // SVGs (the upload job's kind) large enough that the jobs are still rasterizing when
    // Shutdown runs.
    for (int i = 0; i < 4; ++i)
    {
        doc.textures["albedoMap"] = Register(Svg(2048), false).ToString();
        m_Textures.UpdateMaterialTextures(material, doc);
    }
    m_Textures.Shutdown();
    EXPECT_TRUE(Access::UploadJobsIdle(m_Textures)) << "Shutdown returned with an upload job still running";
}

// A second assign to a slot supersedes a first whose load has not landed yet: the first texture's
// upload (here a landed job result queued for the drain) must not bind over the second.
TEST_F(TextureCoverageGPU, ALaterAssignSupersedesAnEarlierOneStillLoading)
{
    using Access = Engine::Renderer::TextureCoverageUploadTestAccess;
    const StringId slot = HashStringId("albedoMap");
    const auto firstPath = Image();
    const GUID first = Register(firstPath, false);
    const GUID second = Register(Image(), false);
    MaterialDocument doc{};
    doc.schemaVersion = 3;
    doc.materialName = "TextureReassign";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    const GUID material = GUID::Generate();
    ASSERT_NE(m_Materials.Register(material, doc), nullptr);

    // The first assign's load has landed but is not uploaded yet.
    auto firstDecoded = MakeShared<TextureAsset>(first, firstPath);
    ASSERT_TRUE(firstDecoded->Load());
    Access::Queue(m_Textures, first, material, firstDecoded, slot);
    doc.textures["albedoMap"] = second.ToString();
    m_Textures.UpdateMaterialTextures(material, doc);
    m_Textures.FlushPendingUploads();
    const Engine::Renderer::Material* bound = m_Materials.Find(material);
    ASSERT_NE(bound, nullptr);
    const Rendering::TextureHandle firstUpload = m_Textures.GetOrUpload(first);
    ASSERT_TRUE(firstUpload.IsValid());
    EXPECT_NE(bound->GetTexture(slot), firstUpload) << "the superseded assign bound when its load landed";

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!m_Textures.IsMaterialTextureBindingComplete(material) && std::chrono::steady_clock::now() < deadline)
    {
        EngineCore::GetInstance().GetAssetManager().Update();
        m_Textures.FlushPendingUploads();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(m_Textures.IsMaterialTextureBindingComplete(material));
    EXPECT_EQ(bound->GetTexture(slot), m_Textures.GetOrUpload(second));
}

TEST_F(TextureCoverageGPU, LateInvalidPolicyDrainsQueuedBindAndLoadHandleThenRecovers)
{
    using Access = Engine::Renderer::TextureCoverageUploadTestAccess;
    const auto path = Image(true);
    const GUID guid = Register(path, true);
    auto decoded = MakeShared<TextureAsset>(guid, path);
    ASSERT_TRUE(decoded->Load());
    ASSERT_EQ(decoded->GetChannels(), 2u);
    const auto material = GUID::Generate();
    Access::Queue(m_Textures, guid, material, decoded);
    ASSERT_EQ(m_Textures.PendingMaterialTextureBindCount(), 1u);
    ASSERT_TRUE(Access::HasLoadHandle(m_Textures, guid));
    // Metadata changed after successful decode but before the render-thread drain.
    Set(path, kTextureAlphaCutoffMetaKey, "nan");
    m_Textures.FlushPendingUploads();
    EXPECT_EQ(m_Textures.PendingMaterialTextureBindCount(), 0u);
    EXPECT_FALSE(Access::HasLoadHandle(m_Textures, guid));
    EXPECT_TRUE(m_Textures.IsMaterialTextureBindingComplete(material));
    EXPECT_FALSE(m_Textures.GetOrUpload(guid).IsValid());
    Set(path, kTextureAlphaCutoffMetaKey, ".538");
    m_Textures.Evict(guid);
    Access::Queue(m_Textures, guid, material, decoded);
    m_Textures.FlushPendingUploads();
    EXPECT_EQ(m_Textures.PendingMaterialTextureBindCount(), 0u);
    EXPECT_FALSE(Access::HasLoadHandle(m_Textures, guid));
    const auto recovered = m_Textures.GetOrUpload(guid);
    ASSERT_TRUE(recovered.IsValid());
    const auto pixels = Render(recovered, 64, 64, 0);
    ASSERT_EQ(pixels.size(), 64u * 64u * 4u);
    bool transparent = false, opaque = false;
    for (size_t i = 0; i < pixels.size(); i += 4)
    {
        EXPECT_FLOAT_EQ(pixels[i], pixels[i + 1]);
        EXPECT_FLOAT_EQ(pixels[i], pixels[i + 2]);
        transparent |= pixels[i + 3] == 0;
        opaque |= pixels[i + 3] == 1;
    }
    EXPECT_TRUE(transparent);
    EXPECT_TRUE(opaque);
}

TEST_F(TextureCoverageGPU, InvalidMetadataCannotPublishUncorrectedRawTexture)
{
    for (const auto& invalid : {std::array<const char*, 3>{"true", ".538", "none"},
                                {"1", "nan", "none"},
                                {"1", ".538", "bc1"},
                                {"1", ".538", "bc4"},
                                {"1", ".538", "bc5"},
                                {"1", ".538", "bc6h"}})
    {
        const auto path = Image();
        const GUID guid = Register(path, true);
        Set(path, kTextureAlphaCoverageMetaKey, invalid[0]);
        Set(path, kTextureAlphaCutoffMetaKey, invalid[1]);
        Set(path, kTextureCompressionMetaKey, invalid[2]);
        EXPECT_FALSE(WaitForUpload(guid).IsValid());
        // The refusal is cached as no texture, so GetOrUpload does not request it every frame.
        EXPECT_TRUE(Engine::Renderer::TextureCoverageUploadTestAccess::Uploaded(m_Textures, guid))
            << "a texture that cannot load was not cached";
        Set(path, kTextureAlphaCoverageMetaKey, "0");
        Set(path, kTextureCompressionMetaKey, "none");
        m_Textures.Evict(guid);
        EXPECT_TRUE(WaitForUpload(guid).IsValid());
    }
}

TEST_F(TextureCoverageGPU, MaskedCardsMeasureIntegerFractionalAndPhaseCoverage)
{
#if defined(GE_HAVE_KTX)
    const auto compressionCases = {false, true};
#else
    const auto compressionCases = {false};
#endif
    for (bool bc7 : compressionCases)
    {
        SCOPED_TRACE(bc7);
        const auto ordinaryPath = Image(), coveredPath = Image();
        const GUID ordinaryGuid = Register(ordinaryPath, false), coveredGuid = Register(coveredPath, true);
        if (bc7)
        {
            if (!IsTextureCookEncoderAvailable() ||
                TextureAsset::GetGpuTranscodeTarget() != TextureGpuTranscodeTarget::BC7)
                GTEST_SKIP() << "BC7 encoder or device sampling unavailable";
            for (const auto& pair : {std::pair{ordinaryPath, ordinaryGuid}, std::pair{coveredPath, coveredGuid}})
            {
                Set(pair.first, kTextureCompressionMetaKey, "bc7");
                AssetManager::ScopedThreadAssetManager context(&EngineCore::GetInstance().GetAssetManager());
                TextureAsset cooked(pair.second, pair.first);
                ASSERT_TRUE(cooked.Load());
                ASSERT_EQ(cooked.GetFormat(), GameEngine::TextureFormat::BC7);
                // The covered chain ends at 4 x 4; the ordinary one goes on to 1 x 1.
                ASSERT_EQ(cooked.GetMipChain().size(), pair.second == coveredGuid ? 5u : 7u);
            }
        }
        const auto ordinary = WaitForUpload(ordinaryGuid);
        const auto covered = WaitForUpload(coveredGuid);
        ASSERT_TRUE(ordinary.IsValid());
        ASSERT_TRUE(covered.IsValid());
        const double reference = Coverage(Render(ordinary, 256, 256, 0, 1));
        double ordinaryError = 0, coveredError = 0;
        for (float lod = 0; lod <= 6; lod += .5f)
            for (float phase : {0.0f, .31f / 64.0f, .73f / 64.0f})
            {
                const double before = Coverage(Render(ordinary, 256, 256, lod, 1, phase));
                const double after = Coverage(Render(covered, 256, 256, lod, 1, phase));
                EXPECT_GE(after, 0.0);
                EXPECT_LE(after, 1.0);
                // Coarsest tied levels are measured, but cannot represent the base ratio.
                // Improvement is asserted only over this complete, explicitly fixed sample set.
                ordinaryError += std::abs(before - reference);
                coveredError += std::abs(after - reference);
                std::cout << "coverage-sample bc7=" << bc7 << " lod=" << lod << " phase=" << phase << " base=" << reference
                          << " ordinary=" << before << " preserved=" << after << '\n';
            }
        EXPECT_LT(coveredError, ordinaryError);
        if (bc7)
        {
            AssetManager::ScopedThreadAssetManager context(&EngineCore::GetInstance().GetAssetManager());
            TextureAsset cooked(coveredGuid, coveredPath);
            ASSERT_TRUE(cooked.Load());
            for (uint32 level = 0; level < cooked.GetMipChain().size(); ++level)
            {
                const auto& mip = cooked.GetMipChain()[level];
                std::vector<uint8> decoded;
                ASSERT_TRUE(DecodeBlockPayloadRGBA8(cooked.GetFormat(), mip.Width, mip.Height,
                                                    cooked.GetPixelData() + mip.Offset, mip.Size, decoded));
                const auto gpu = Render(covered, mip.Width, mip.Height, float(level));
                ASSERT_EQ(decoded.size(), gpu.size());
                for (size_t i = 0; i < decoded.size(); ++i)
                {
                    const float expected = i % 4 == 3 ? decoded[i] / 255.0f : LinearByte(decoded[i]);
                    // Independent BC7 decoders may round by one UNORM8 code;
                    // the RGB allowance also includes the sRGB transfer slope.
                    EXPECT_NEAR(gpu[i], expected, i % 4 == 3 ? 1.0f / 255.0f : 0.012f);
                }
            }
        }
    }
}

// A Mask material's albedo texture keeps its cut-out coverage at coarse mips without a setting
// (#7783); a Blend material's keeps the ordinary mips. Sample set and bound as in
// MaskedCardsMeasureIntegerFractionalAndPhaseCoverage.
TEST_F(TextureCoverageGPU, AMaskMaterialsAlbedoTextureKeepsItsCoverageAtCoarseMipsByDefault)
{
    const auto [maskedPath, maskedGuid] = RegisteredSparseLeaves();
    const auto [blendedPath, blendedGuid] = RegisteredSparseLeaves();
    ASSERT_FALSE(maskedGuid.IsNull());
    ASSERT_FALSE(blendedGuid.IsNull());
    const auto masked = BindAlbedo(maskedGuid, MaterialAlphaMode::Mask);
    const auto blended = BindAlbedo(blendedGuid, MaterialAlphaMode::Blend);
    ASSERT_TRUE(masked.IsValid());
    ASSERT_TRUE(blended.IsValid());
    EXPECT_EQ(Applied(maskedPath, kTextureAlphaCoverageMetaKey), kTextureAlphaCoverageDefault);
    EXPECT_EQ(Applied(maskedPath, kTextureAlphaCutoffMetaKey), TextureAlphaCutoffMetaValue(.538f));
    EXPECT_EQ(Stored(maskedPath, kTextureAlphaCoverageMetaKey), "");
    EXPECT_EQ(Stored(maskedPath, kTextureAlphaCutoffMetaKey), "");
    EXPECT_EQ(Applied(blendedPath, kTextureAlphaCoverageMetaKey), "");

    const double reference = Coverage(Render(blended, 256, 256, 0, 1));
    ASSERT_GT(reference, 0.1);
    double ordinaryError = 0, maskedError = 0;
    for (float lod = 0; lod <= 6; lod += .5f)
        for (float phase : {0.0f, .31f / 64.0f, .73f / 64.0f})
        {
            const double before = Coverage(Render(blended, 256, 256, lod, 1, phase));
            const double after = Coverage(Render(masked, 256, 256, lod, 1, phase));
            ordinaryError += std::abs(before - reference);
            maskedError += std::abs(after - reference);
            std::cout << "mask-default-sample lod=" << lod << " phase=" << phase << " base=" << reference
                      << " blend=" << before << " mask=" << after << '\n';
        }
    EXPECT_LT(maskedError, ordinaryError);
}

// A Mask bind never changes a person's "1" or "0"; it records the default once and afterwards only
// lowers its cutoff, so the order in which materials bind cannot change the result. A stored
// default is the highest cutoff a bind can apply, and the bind does not change it.
TEST_F(TextureCoverageGPU, AMaskBindKeepsAPersonsChoiceAndOnlyLowersItsDefault)
{
    const auto [offPath, offGuid] = RegisteredSparseLeaves();
    Set(offPath, kTextureAlphaCoverageMetaKey, "0");
    AssignAlbedo(offGuid, MaterialAlphaMode::Mask, .4f);
    EXPECT_EQ(Stored(offPath, kTextureAlphaCoverageMetaKey), "0");
    EXPECT_EQ(Stored(offPath, kTextureAlphaCutoffMetaKey), "");

    const auto [onPath, onGuid] = RegisteredSparseLeaves();
    Set(onPath, kTextureAlphaCoverageMetaKey, "1");
    Set(onPath, kTextureAlphaCutoffMetaKey, "0.7");
    AssignAlbedo(onGuid, MaterialAlphaMode::Mask, .4f);
    EXPECT_EQ(Stored(onPath, kTextureAlphaCoverageMetaKey), "1");
    EXPECT_EQ(Stored(onPath, kTextureAlphaCutoffMetaKey), "0.7");

    const auto [defaultPath, defaultGuid] = RegisteredSparseLeaves();
    AssignAlbedo(defaultGuid, MaterialAlphaMode::Mask, .6f);
    EXPECT_EQ(Applied(defaultPath, kTextureAlphaCoverageMetaKey), kTextureAlphaCoverageDefault);
    EXPECT_EQ(Applied(defaultPath, kTextureAlphaCutoffMetaKey), TextureAlphaCutoffMetaValue(.6f));
    AssignAlbedo(defaultGuid, MaterialAlphaMode::Mask, .7f);
    EXPECT_EQ(Applied(defaultPath, kTextureAlphaCutoffMetaKey), TextureAlphaCutoffMetaValue(.6f));
    AssignAlbedo(defaultGuid, MaterialAlphaMode::Mask, .4f);
    EXPECT_EQ(Applied(defaultPath, kTextureAlphaCutoffMetaKey), TextureAlphaCutoffMetaValue(.4f));
    EXPECT_EQ(Stored(defaultPath, kTextureAlphaCoverageMetaKey), "");

    const auto [storedPath, storedGuid] = RegisteredSparseLeaves();
    Set(storedPath, kTextureAlphaCoverageMetaKey, kTextureAlphaCoverageDefault);
    Set(storedPath, kTextureAlphaCutoffMetaKey, "0.5");
    AssignAlbedo(storedGuid, MaterialAlphaMode::Mask, .6f);
    EXPECT_EQ(Applied(storedPath, kTextureAlphaCutoffMetaKey), "0.5");
    AssignAlbedo(storedGuid, MaterialAlphaMode::Mask, .4f);
    EXPECT_EQ(Applied(storedPath, kTextureAlphaCutoffMetaKey), TextureAlphaCutoffMetaValue(.4f));
    EXPECT_EQ(Stored(storedPath, kTextureAlphaCutoffMetaKey), "0.5");
}

// A material bind works its tags out again in each session: a data slot's color space and usage
// and a Mask albedo's coverage reach the cook and the upload through the session lookup, and the
// project's asset database saves the same bytes as before the binds.
TEST_F(TextureCoverageGPU, AMaterialBindRecordsItsTagsForTheSessionAndStoresNothing)
{
    const auto [leavesPath, leaves] = RegisteredSparseLeaves();
    ASSERT_FALSE(leaves.IsNull());
    const fs::path path = WriteTga(8, false, std::vector<uint8>(8 * 8 * 4, 128));
    const auto registered = EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetByPath(path);
    ASSERT_TRUE(registered.IsOk());
    const GUID texture = registered.Value();
    ASSERT_FALSE(texture.IsNull());
    MaterialDocument doc{};
    doc.schemaVersion = 3;
    doc.materialName = "DataSlot";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    const GUID material = GUID::Generate();
    ASSERT_NE(m_Materials.Register(material, doc), nullptr);
    doc.textures["normalMap"] = texture.ToString();
    const std::string before = SavedDatabase();
    m_Textures.UpdateMaterialTextures(material, doc);
    AssignAlbedo(leaves, MaterialAlphaMode::Mask, .5f);
    EXPECT_EQ(Applied(path, kTextureUsageMetaKey), "normal");
    EXPECT_EQ(Applied(path, kTextureColorSpaceMetaKey), "linear");
    EXPECT_EQ(Applied(leavesPath, kTextureAlphaCoverageMetaKey), kTextureAlphaCoverageDefault);
    EXPECT_EQ(Applied(leavesPath, kTextureAlphaCutoffMetaKey), TextureAlphaCutoffMetaValue(.5f));
    EXPECT_EQ(Stored(path, kTextureUsageMetaKey), "");
    EXPECT_EQ(Stored(path, kTextureColorSpaceMetaKey), "");
    EXPECT_EQ(Stored(leavesPath, kTextureAlphaCoverageMetaKey), "");
    EXPECT_EQ(SavedDatabase(), before);
    WaitForMaterialBinding(material);
}

// A material document that names its texture by a GUID that redirects to it binds the texture's
// own GUID, so a second bind finds the first one's value: one coverage record. A session value
// recorded through the redirected GUID is found by the texture's path.
TEST_F(TextureCoverageGPU, ABindThroughARedirectedGuidFindsTheValueItRecorded)
{
    const auto [path, texture] = RegisteredSparseLeaves();
    ASSERT_FALSE(texture.IsNull());
    auto& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    const GUID redirected = GUID::Generate();
    ASSERT_TRUE(registry.AddRedirect(redirected, texture));
    ASSERT_EQ(registry.ResolveGuid(redirected), texture);

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines);
        AssignAlbedo(redirected, MaterialAlphaMode::Mask, .5f);
        AssignAlbedo(redirected, MaterialAlphaMode::Mask, .5f);
        Logger::Log::Flush();
    }
    const auto records = std::count_if(lines.begin(), lines.end(), [](const std::string& line)
                                       { return line.find("keeps its alpha coverage") != std::string::npos; });
    EXPECT_EQ(records, 1);
    EXPECT_EQ(Applied(path, kTextureAlphaCoverageMetaKey), kTextureAlphaCoverageDefault);
    EXPECT_EQ(Applied(path, kTextureAlphaCutoffMetaKey), TextureAlphaCutoffMetaValue(.5f));

    registry.SetSessionMetaValue(redirected, kTextureAlphaCutoffMetaKey, TextureAlphaCutoffMetaValue(.25f));
    EXPECT_EQ(Applied(path, kTextureAlphaCutoffMetaKey), TextureAlphaCutoffMetaValue(.25f));
}

// A package mount never infers import settings: a Mask bind writes nothing onto its texture.
TEST_F(TextureCoverageGPU, AMaskBindWritesNothingOnAPackageTexture)
{
    const fs::path assets = s_Workspace / "PackageCoverage" / "Assets";
    fs::create_directories(assets);
    fs::rename(SparseLeaves(), assets / "leaf.tga");
    AssetDatabase::AssetRecord record;
    record.guid = GUID::Generate();
    record.type = AssetType::Texture;
    record.path = "leaf.tga";
    AssetDatabase::AssetStore_TextJsonl store(nullptr);
    std::string error;
    ASSERT_TRUE(store.UpsertAsset(record, &error)) << error;
    ASSERT_TRUE(store.SaveToFile(assets / ".assetmanifest", &error)) << error;
    auto& manager = EngineCore::GetInstance().GetAssetManager();
    ASSERT_TRUE(manager.RegisterSource(MakePackageMount("coverage-package", assets)));
    ASSERT_FALSE(manager.GetRegistry().GetDerivedArtifactPolicy(record.guid).InfersTextureImportSettings);
    AssignAlbedo(record.guid, MaterialAlphaMode::Mask, .4f);
    EXPECT_EQ(Stored(assets / "leaf.tga", kTextureAlphaCoverageMetaKey), "");
}

// The raw upload of a source the policy cannot correct (SVG here; KTX takes the same
// branch) loads under the default, which turns itself off.
TEST_F(TextureCoverageGPU, ARawUploadThatCannotCarryCoverageLoadsUnderTheDefault)
{
    auto& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    const fs::path path = Svg(64);
    const auto id = registry.RegisterAssetByPath(path);
    ASSERT_TRUE(id.IsOk());
    Set(path, kTextureAlphaCoverageMetaKey, kTextureAlphaCoverageDefault);
    EXPECT_TRUE(WaitForUpload(id.Value()).IsValid()) << "the default refused a texture it cannot correct";
}

// A hot swap (an inspector setting edit, a reclassification) re-uploads a cook source from the
// AssetManager's resident cooked instance: a new texture, under the new color space, with no
// decode on the render thread.
TEST_F(TextureCoverageGPU, AHotSwapReuploadsACookSourceFromItsResidentInstance)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    const fs::path path = Image();
    const GUID texture = Register(path, false);
    const TextureHandle before = WaitForUpload(texture);
    ASSERT_TRUE(before.IsValid());
    Set(path, kTextureColorSpaceMetaKey, "linear");
    m_Textures.RequestReupload(texture);
    m_Textures.FlushPendingUploads();
    const TextureHandle after = m_Textures.GetOrUpload(texture);
    ASSERT_TRUE(after.IsValid()) << "the swap left no texture";
    EXPECT_NE(after, before) << "the swap kept the old texture";
    Logger::Log::Flush();
    const std::string name = path.filename().string();
    EXPECT_EQ(std::count_if(lines.begin(), lines.end(), [&](const std::string& line)
                            { return line.find(name) != std::string::npos && line.find("raw") != std::string::npos; }),
              0) << "the swap decoded the texture";
}

// A cook source that left memory loads anew for a hot swap. Its slot shows the old texture until the new upload
// takes the place of it.
TEST_F(TextureCoverageGPU, AHotSwapOfATextureThatLeftMemoryLandsWithItsLoad)
{
    using Access = Engine::Renderer::TextureCoverageUploadTestAccess;
    const GUID texture = Register(Image(), false);
    const GUID material = ShowOnAMaterial(texture);
    const TextureHandle before = Access::Cached(m_Textures, texture);
    ASSERT_TRUE(before.IsValid());

    EngineCore::GetInstance().GetAssetManager().UnregisterLoadedAsset(texture);
    m_Textures.RequestReupload(texture);
    ASSERT_NO_FATAL_FAILURE(PumpWhileTheSlotShowsATexture(
        material, [&] { return Access::Cached(m_Textures, texture) != before; }));
    const TextureHandle after = Access::Cached(m_Textures, texture);
    EXPECT_TRUE(after.IsValid());
    EXPECT_NE(after, before) << "the new upload was dropped";
    EXPECT_EQ(m_Materials.Find(material)->GetTexture(HashStringId("albedoMap")), after);
    EXPECT_FALSE(m_Device->IsTextureAlive(before)) << "the old texture stayed on the GPU";
}

// When that load fails, the slot keeps the old texture and the next swap still finds it.
TEST_F(TextureCoverageGPU, AHotSwapWhoseLoadFailsKeepsTheOldTextureAndItsSlots)
{
    using Access = Engine::Renderer::TextureCoverageUploadTestAccess;
    const fs::path path = Image();
    const GUID texture = Register(path, false);
    const GUID material = ShowOnAMaterial(texture);
    const TextureHandle before = Access::Cached(m_Textures, texture);
    ASSERT_TRUE(before.IsValid());

    EngineCore::GetInstance().GetAssetManager().UnregisterLoadedAsset(texture);
    ASSERT_TRUE(fs::remove(path));
    m_Textures.RequestReupload(texture);
    m_Textures.FlushPendingUploads();
    ASSERT_NO_FATAL_FAILURE(PumpWhileTheSlotShowsATexture(
        material, [&] { return !Access::HasLoadHandle(m_Textures, texture); }));
    EXPECT_FALSE(Access::HasLoadHandle(m_Textures, texture)) << "the load never ended";
    EXPECT_EQ(Access::Cached(m_Textures, texture), before);
    EXPECT_EQ(m_Textures.CountMaterialsReferencingTextureForTesting(texture), 1u);
}

// A load can also fail inside the call that asks for it: the cook reads this file type, but the asset manager has no
// loader for it. The slot keeps the old texture, and the next swap finds the slot.
TEST_F(TextureCoverageGPU, ALoadThatFailsInsideTheHotSwapLeavesTheSlotToTheNextSwap)
{
    using Access = Engine::Renderer::TextureCoverageUploadTestAccess;
    auto& assets = EngineCore::GetInstance().GetAssetManager();
    const fs::path source = Image();
    const fs::path path = fs::path(source).replace_extension(".pgm");
    fs::rename(source, path);
    const auto id = assets.GetRegistry().RegisterAssetByPath(path);
    ASSERT_TRUE(id.IsOk());
    const GUID texture = id.Value();
    // Each registration takes a new instance: UnregisterLoadedAsset frees the pixels of the old one.
    const auto registerLoaded = [&assets, &texture, &path]
    {
        const auto loaded = MakeShared<TextureAsset>(texture, path);
        ASSERT_TRUE(loaded->Load());
        assets.RegisterLoadedAsset(texture, loaded);
    };
    ASSERT_NO_FATAL_FAILURE(registerLoaded());
    const GUID material = ShowOnAMaterial(texture);
    const TextureHandle before = Access::Cached(m_Textures, texture);
    ASSERT_TRUE(before.IsValid());

    assets.UnregisterLoadedAsset(texture);
    m_Textures.RequestReupload(texture);
    m_Textures.FlushPendingUploads();
    EXPECT_EQ(Access::Cached(m_Textures, texture), before);
    EXPECT_EQ(m_Textures.CountMaterialsReferencingTextureForTesting(texture), 1u) << "the failed load released the slot";

    ASSERT_NO_FATAL_FAILURE(registerLoaded());
    m_Textures.RequestReupload(texture);
    m_Textures.FlushPendingUploads();
    const TextureHandle after = Access::Cached(m_Textures, texture);
    EXPECT_NE(after, before) << "the next swap kept the old texture";
    EXPECT_TRUE(m_Device->IsTextureAlive(after));
    EXPECT_EQ(m_Materials.Find(material)->GetTexture(HashStringId("albedoMap")), after)
        << "the slot shows a texture that the swap destroyed";
}

// Switching a skybox's HDRI: the new one loads and cooks on a worker, and until it lands the sky
// keeps sampling the previous one, which stays on the GPU; it is evicted once the new one is bound.
// The sky never samples an evicted texture.
TEST_F(TextureCoverageGPU, SwitchingASkyboxHdriKeepsTheSkyOnALiveTextureUntilTheNewOneLands)
{
    using Access = Engine::Renderer::TextureCoverageUploadTestAccess;
    const auto writeHdr = [](const char* name)
    {
        const auto path = s_Workspace / "Assets" / (GUID::Generate().ToString() + name);
        std::string bytes = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 4 +X 8\n";
        for (int i = 0; i < 32; ++i)
            bytes.append("\x80\x40\x20\x83", 4);
        std::ofstream(path, std::ios::binary).write(bytes.data(), std::streamsize(bytes.size()));
        return path;
    };
    const auto firstPath = writeHdr("-a.hdr"), secondPath = writeHdr("-b.hdr");
    Set(firstPath, kTextureColorSpaceMetaKey, "linear");
    Set(secondPath, kTextureColorSpaceMetaKey, "linear");
    auto& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    const GUID first = registry.GetAssetGUID(firstPath), second = registry.GetAssetGUID(secondPath);
    ASSERT_FALSE(first.IsNull());
    ASSERT_FALSE(second.IsNull());

    Engine::Renderer::RenderServices services;
    ASSERT_TRUE(services.Initialize(m_Device.get()));
    // Shut down on every exit, a failed ASSERT included: the services hold device resources.
    struct ServicesShutdown
    {
        Engine::Renderer::RenderServices& Services;
        ~ServicesShutdown() { Services.Shutdown(); }
    } shutdown{services};
    auto& sky = services.EnsureFeature<Engine::Renderer::SkyRenderFeature>();
    Engine::Renderer::SkyEnvironmentSystem system(&services);
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    const auto setHdri = [&](const GUID& hdri)
    {
        Components::Skybox box{};
        const std::string text = hdri.ToString();
        std::memcpy(box.HDRIAssetGuid, text.c_str(), std::min(text.size(), sizeof(box.HDRIAssetGuid) - 1));
        world.AddComponentImmediate(entity, box);
    };
    const auto skyTexture = [&]() { return sky.HasActiveSettings() ? sky.GetSettings().environmentTexture : TextureHandle{}; };
    const auto pump = [&]()
    {
        EngineCore::GetInstance().GetAssetManager().Update();
        services.Textures().FlushPendingUploads();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    };

    setHdri(first);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (std::chrono::steady_clock::now() < deadline)
    {
        system.Update(world, 0.016f);
        if (skyTexture().IsValid())
            break;
        pump();
    }
    ASSERT_TRUE(skyTexture().IsValid()) << "the first HDRI never reached the sky";
    ASSERT_EQ(skyTexture(), Access::Cached(services.Textures(), first));

    setHdri(second);
    bool landed = false;
    deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!landed && std::chrono::steady_clock::now() < deadline)
    {
        system.Update(world, 0.016f);
        const TextureHandle bound = skyTexture();
        const TextureHandle firstHandle = Access::Cached(services.Textures(), first);
        const TextureHandle secondHandle = Access::Cached(services.Textures(), second);
        ASSERT_TRUE(bound.IsValid() && (bound == firstHandle || bound == secondHandle))
            << "the sky sampled a texture the cache no longer holds (an evicted HDRI)";
        landed = bound == secondHandle;
        pump();
    }
    EXPECT_TRUE(landed) << "the second HDRI never reached the sky";
    EXPECT_FALSE(Access::Uploaded(services.Textures(), first)) << "the replaced HDRI stayed on the GPU";
}

// A material that reads a known texture in a new role changes its import settings. The asset can have left memory
// by then: every slot shows the old texture until the upload under the new settings takes its place.
TEST_F(TextureCoverageGPU, ANewRoleKeepsTheOldTextureUntilTheNewUploadIsReady)
{
    using Access = Engine::Renderer::TextureCoverageUploadTestAccess;
    const GUID texture = RegisteredSparseLeaves().second;
    const GUID opaque = ShowOnAMaterial(texture);
    const TextureHandle before = Access::Cached(m_Textures, texture);
    ASSERT_TRUE(before.IsValid());

    EngineCore::GetInstance().GetAssetManager().UnregisterLoadedAsset(texture);
    // Mask opacity turns the texture's alpha coverage on.
    const GUID masked = AssignAlbedo(texture, MaterialAlphaMode::Mask, .4f);
    const StringId albedo = HashStringId("albedoMap");
    EXPECT_EQ(m_Materials.Find(masked)->GetTexture(albedo), before);
    ASSERT_NO_FATAL_FAILURE(PumpWhileTheSlotShowsATexture(
        opaque, [&] { return Access::Cached(m_Textures, texture) != before; }));
    const TextureHandle after = Access::Cached(m_Textures, texture);
    EXPECT_NE(after, before) << "the new settings never reached the GPU";
    EXPECT_EQ(m_Materials.Find(opaque)->GetTexture(albedo), after);
    EXPECT_EQ(m_Materials.Find(masked)->GetTexture(albedo), after);
}

// Two Mask materials with different cutoffs share an image: it loads for the first cutoff, then for the lower one. Each
// cook runs once, and the next start of the project reads both from the disk.
TEST_F(TextureCoverageGPU, AnImageThatTwoMaterialsReadAtTwoCutoffsCooksForEachOnce)
{
    auto& assets = EngineCore::GetInstance().GetAssetManager();
    const auto [path, texture] = RegisteredSparseLeaves();
    const auto payload = [&assets, texture = texture]
    {
        const auto held = std::dynamic_pointer_cast<TextureAsset>(assets.GetAsset(texture));
        return held ? held->GetPayloadName() : String();
    };
    std::vector<GUID> materials;
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    for (const char* start : {"first start", "next start"})
    {
        SCOPED_TRACE(start);
        // A start holds no material and no texture, and it works the cutoff out again from the materials. The materials
        // leave first: a texture that a material still names loads again when it is evicted.
        for (const GUID& material : std::exchange(materials, {}))
        {
            m_Textures.OnMaterialUnregistered(material);
            m_Materials.Unregister(material);
        }
        assets.UnregisterLoadedAsset(texture);
        m_Textures.Evict(texture);
        assets.GetRegistry().RemoveMetaValue(path, kTextureAlphaCutoffMetaKey);
        assets.GetRegistry().RemoveMetaValue(path, kTextureAlphaCoverageMetaKey);
        materials.push_back(AssignAlbedo(texture, MaterialAlphaMode::Mask, .42f));
        ASSERT_TRUE(WaitForUpload(texture).IsValid());
        const String first = payload();
        ASSERT_FALSE(first.empty());
        materials.push_back(AssignAlbedo(texture, MaterialAlphaMode::Mask, .4f));
        WaitForMaterialBinding(materials.back());
        ASSERT_NO_FATAL_FAILURE(
            PumpWhileTheSlotShowsATexture(materials.back(), [&] { return payload() != first; }));
        EXPECT_NE(payload(), first) << "the lower cutoff never arrived";
    }
    Logger::Log::Flush();
    const std::string cookOfThisImage = "Texture cook: " + path.stem().string() + " -> ";
    EXPECT_EQ(std::count_if(lines.begin(), lines.end(), [&cookOfThisImage](const std::string& line)
                            { return line.find(cookOfThisImage) != std::string::npos &&
                                     line.find(" started") != std::string::npos; }),
              2) << "a cook ran again";
}

// A reload of a loaded texture reaches the frame with no frame in between that has no texture for a system that asks
// for it by GUID. A texture whose asset leaves memory goes with it.
TEST_F(TextureCoverageGPU, AReloadedTextureIsReplacedInItsFrameAndAnUnloadedOneIsEvicted)
{
    using Access = Engine::Renderer::TextureCoverageUploadTestAccess;
    auto& assets = EngineCore::GetInstance().GetAssetManager();
    Engine::Renderer::RenderServices services;
    ASSERT_TRUE(services.Initialize(m_Device.get()));
    // Shut down on every exit, a failed ASSERT included: the services hold device resources.
    struct ServicesShutdown
    {
        Engine::Renderer::RenderServices& Services;
        ~ServicesShutdown() { Services.Shutdown(); }
    } shutdown{services};
    const fs::path path = Image();
    const GUID texture = Register(path, false);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!services.Textures().GetOrUpload(texture).IsValid() && std::chrono::steady_clock::now() < deadline)
    {
        assets.Update();
        services.Textures().FlushPendingUploads();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const TextureHandle before = services.Textures().GetOrUpload(texture);
    ASSERT_TRUE(before.IsValid());

    assets.GetEventDispatcher().DispatchEvent(AssetEvents::AssetReloaded(texture, AssetType::Texture, path));
    services.BeginWorldDrawFrame();
    const TextureHandle after = services.Textures().GetOrUpload(texture);
    EXPECT_TRUE(after.IsValid()) << "the reload left the frame with no texture";
    EXPECT_NE(after, before) << "the reload kept the old texture";

    assets.UnregisterLoadedAsset(texture);
    assets.GetEventDispatcher().DispatchEvent(AssetEvents::AssetUnloaded(texture, AssetType::Texture, path));
    services.BeginWorldDrawFrame();
    EXPECT_FALSE(Access::Uploaded(services.Textures(), texture)) << "the texture outlived its asset";
}

// The texture service and the debug texture lists on a headless Metal device, the device whose
// texture total (DebugGetTextureBytes) the lists must add up to.
class ResidentTextureListOnMetal : public TextureCoverageGPU
{
  protected:
    struct DeviceTextureBytes
    {
        uint64_t All = 0;
        std::map<std::string, uint64_t> ByName;
    };

    void SetUp() override
    {
#if defined(__APPLE__)
        DeviceDesc desc{};
        desc.preferredAPI = GraphicsAPI::Metal;
        desc.enableSwapchain = false;
        m_Device = DeviceFactory::CreateDevice(desc);
        if (!m_Device || !m_Device->Initialize(desc))
        {
            m_Device.reset();
            GTEST_SKIP() << "No Metal device available";
        }
        if (m_Device->GetAPI() != GraphicsAPI::Metal)
        {
            m_Device->Shutdown();
            m_Device.reset();
            GTEST_SKIP() << "No Metal device available";
        }
        m_Materials.Initialize(m_Device.get());
        ASSERT_TRUE(m_Textures.Initialize(m_Device.get(), m_Materials,
                                          RendererProfile::FromCapabilities(m_Device->GetCapabilities())));
#else
        GTEST_SKIP() << "Metal runs only on Apple platforms";
#endif
    }

    DeviceTextureBytes SumDeviceTextures() const
    {
        DeviceTextureBytes sums;
        m_Device->DebugEnumerateResources([&sums](const DebugResourceInfo& row) {
            if (row.Type != DebugResourceInfo::Kind::Texture)
                return;
            sums.All += row.Bytes;
            sums.ByName[row.Name] += row.Bytes;
        });
        return sums;
    }

    std::vector<Engine::Renderer::ResidentTextureInfo> ResidentTextures() const
    {
        std::vector<Engine::Renderer::ResidentTextureInfo> rows;
        m_Textures.DebugEnumerateResidentTextures(
            [&rows](const Engine::Renderer::ResidentTextureInfo& row) { rows.push_back(row); });
        return rows;
    }
};

// Known answer K1: a 2048 px full chain (12 levels) moves the device's texture total by exactly its
// own bytes, up at create and down at destroy. The bytes lie between the chain's logical size
// (BC7: 16 bytes a 4x4 block, at least one block a level) and that size plus 16 KiB a level.
TEST_F(ResidentTextureListOnMetal, AFullChainMovesTheTextureTotalByItsOwnBytes)
{
    struct Chain
    {
        Rendering::TextureFormat Format;
        uint64_t LogicalBytes;
    };
    using Rendering::TextureFormat;
    constexpr uint32_t kLevels = 12;
    constexpr uint64_t kPagePerLevel = 16 * 1024;
    for (const Chain chain :
         {Chain{TextureFormat::BC7_UNORM, 5'592'432}, Chain{TextureFormat::RGBA8_UNORM, 22'369'620}})
    {
        SCOPED_TRACE(static_cast<uint32_t>(chain.Format));
        if (chain.Format == TextureFormat::BC7_UNORM && !m_Device->GetCapabilities().supportsTextureCompressionBC)
            continue;
        TextureDesc desc{};
        desc.width = 2048;
        desc.height = 2048;
        desc.mipLevels = kLevels;
        desc.format = static_cast<uint32_t>(chain.Format);
        desc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
        desc.debugName = "K1.FullChain";
        const size_t before = m_Device->DebugGetTextureBytes();
        const TextureHandle texture = m_Device->CreateTexture(desc);
        ASSERT_TRUE(texture.IsValid());
        DebugResourceInfo row;
        ASSERT_TRUE(m_Device->DebugDescribeTexture(texture, row));
        EXPECT_EQ(row.Name, "K1.FullChain");
        EXPECT_EQ(row.MipLevels, kLevels);
        EXPECT_EQ(row.ArrayLayers, 1u);
        EXPECT_EQ(row.SampleCount, 1u);
        EXPECT_EQ(m_Device->DebugGetTextureBytes() - before, row.Bytes);
        EXPECT_GE(row.Bytes, chain.LogicalBytes);
        EXPECT_LE(row.Bytes, chain.LogicalBytes + kLevels * kPagePerLevel);
        std::cout << "[ K1 ] format " << static_cast<uint32_t>(chain.Format) << ": logical " << chain.LogicalBytes
                  << " B, allocated " << row.Bytes << " B\n";
        m_Device->DestroyTexture(texture);
        EXPECT_EQ(m_Device->DebugGetTextureBytes(), before);
        EXPECT_FALSE(m_Device->DebugDescribeTexture(texture, row));
    }
}

// Known answer K2, the device half: with a cooked normal map bound, the device's texture rows sum
// to its total, the service's list (texture and companion) equals the rows the service labels,
// and an eviction takes the listed bytes off the total.
TEST_F(ResidentTextureListOnMetal, TheServiceListEqualsTheDeviceRowsItLabels)
{
    const GUID material = GUID::Generate();
    GUID texture;
    BindCookedNormalMap(material, texture);
    if (IsSkipped() || HasFatalFailure())
        return;

    const auto rows = ResidentTextures();
    ASSERT_EQ(rows.size(), 1u);
    const Engine::Renderer::ResidentTextureInfo& row = rows.front();
    EXPECT_EQ(row.Guid, texture);
    EXPECT_EQ(row.Texture.Name, "MaterialTexture");
    EXPECT_EQ(row.Texture.Width, 64u);
    EXPECT_EQ(row.Texture.MipLevels, 7u);
    EXPECT_EQ(row.Companion.Name, "NormalVarianceCompanion");
    EXPECT_GT(row.Companion.Bytes, 0u);

    DeviceTextureBytes device = SumDeviceTextures();
    EXPECT_EQ(device.All, m_Device->DebugGetTextureBytes());
    const uint64_t listed = row.Texture.Bytes + row.Companion.Bytes;
    EXPECT_EQ(listed, device.ByName["MaterialTexture"] + device.ByName["NormalVarianceCompanion"]);
    for (const auto& [name, bytes] : device.ByName)
        std::cout << "[ K2 ] device row '" << name << "': " << bytes << " B\n";

    // An eviction takes the listed bytes off the list and off the device total.
    m_Textures.Evict(texture);
    EXPECT_TRUE(ResidentTextures().empty());
    EXPECT_EQ(device.All - m_Device->DebugGetTextureBytes(), listed);

    // The bound material may load the texture again at the drain: the list then equals the
    // labeled rows again.
    m_Textures.FlushPendingUploads();
    DeviceTextureBytes drained = SumDeviceTextures();
    EXPECT_EQ(drained.All, m_Device->DebugGetTextureBytes());
    uint64_t relisted = 0;
    for (const Engine::Renderer::ResidentTextureInfo& again : ResidentTextures())
        relisted += again.Texture.Bytes + again.Companion.Bytes;
    EXPECT_EQ(relisted, drained.ByName["MaterialTexture"] + drained.ByName["NormalVarianceCompanion"]);
}

// A texture that two materials share is one device texture and one listed row: the cache is keyed
// by the texture's GUID, so the second material binds the cached texture and uploads no copy.
TEST_F(ResidentTextureListOnMetal, ATextureThatTwoMaterialsShareIsListedOnce)
{
    const GUID first = GUID::Generate();
    GUID texture;
    BindCookedNormalMap(first, texture);
    if (IsSkipped() || HasFatalFailure())
        return;
    const uint64_t bytesForOne = m_Device->DebugGetTextureBytes();

    const GUID second = GUID::Generate();
    MaterialDocument doc{};
    doc.schemaVersion = 3;
    doc.materialName = "SharedNormalMap";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    ASSERT_NE(m_Materials.Register(second, doc), nullptr);
    doc.textures["normalMap"] = texture.ToString();
    m_Textures.UpdateMaterialTextures(second, doc);
    WaitForMaterialBinding(second);
    ASSERT_TRUE(m_Textures.IsMaterialTextureBindingComplete(second)) << "the shared normal map never bound";

    const auto report = Engine::Renderer::BuildResidentTextureReport(*m_Device, m_Textures);
    ASSERT_EQ(report.Listed.size(), 1u);
    EXPECT_EQ(report.Listed.front().Guid, texture);
    EXPECT_TRUE(report.Steady);
    EXPECT_TRUE(report.Balanced());
    EXPECT_EQ(report.TotalBytes, bytesForOne) << "the second material uploads no second copy";
    for (const Engine::Renderer::ResidentTextureRemainder& bucket : report.Remainder)
    {
        EXPECT_NE(bucket.Name, "MaterialTexture") << "a second copy of the shared texture is outside the list";
        EXPECT_NE(bucket.Name, "NormalVarianceCompanion");
    }
}

// The report names its backend, so an empty list on a backend without the per-handle read cannot
// pass for an empty cache.
TEST_F(ResidentTextureListOnMetal, TheReportNamesItsBackend)
{
    const auto report = Engine::Renderer::BuildResidentTextureReport(*m_Device, m_Textures);
    EXPECT_EQ(report.Backend, "Metal");
    EXPECT_NE(Engine::Renderer::ResidentTextureReportToJson(report).find("\"backend\": \"Metal\""), std::string::npos);
}

// Every device texture is counted once: in the service's list, or in the remainder under its label.
// A parked texture that keeps the "MaterialTexture" label outside the cache, and a companion whose
// texture is gone, land in the remainder, and list + remainder equals the device total.
TEST_F(ResidentTextureListOnMetal, TheListAndTheRemainderSumToTheDeviceTotal)
{
    const GUID material = GUID::Generate();
    GUID texture;
    BindCookedNormalMap(material, texture);
    if (IsSkipped() || HasFatalFailure())
        return;

    TextureDesc desc{};
    desc.width = 32;
    desc.height = 32;
    desc.mipLevels = 1;
    desc.format = static_cast<uint32_t>(Rendering::TextureFormat::RGBA8_UNORM);
    desc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource);
    desc.debugName = "MaterialTexture";
    const TextureHandle parked = m_Device->CreateTexture(desc);
    ASSERT_TRUE(parked.IsValid());
    DebugResourceInfo parkedRow;
    ASSERT_TRUE(m_Device->DebugDescribeTexture(parked, parkedRow));

    using Engine::Renderer::ResidentTextureRemainder;
    const auto bucket = [](const Engine::Renderer::ResidentTextureReport& report, const std::string& name) {
        const auto it = std::find_if(report.Remainder.begin(), report.Remainder.end(),
                                     [&name](const ResidentTextureRemainder& entry) { return entry.Name == name; });
        return it == report.Remainder.end() ? ResidentTextureRemainder{} : *it;
    };

    const auto withParked = Engine::Renderer::BuildResidentTextureReport(*m_Device, m_Textures);
    ASSERT_EQ(withParked.Listed.size(), 1u);
    EXPECT_TRUE(withParked.Steady);
    EXPECT_EQ(withParked.TotalBytes, m_Device->DebugGetTextureBytes());
    EXPECT_EQ(bucket(withParked, "MaterialTexture").Count, 1u);
    EXPECT_EQ(bucket(withParked, "MaterialTexture").Bytes, parkedRow.Bytes);
    EXPECT_EQ(bucket(withParked, "NormalVarianceCompanion").Count, 0u);
    EXPECT_EQ(withParked.ListedBytes + withParked.RemainderBytes, withParked.TotalBytes);
    EXPECT_TRUE(withParked.Balanced());
    // The checks a reader reads first come before the rows in the JSON.
    const std::string json = Engine::Renderer::ResidentTextureReportToJson(withParked);
    EXPECT_NE(json.find("\"balanced\": true"), std::string::npos);
    EXPECT_LT(json.find("\"steady\": true"), json.find("\"listed\": [")) << json.substr(0, 400);

    // The cached texture goes from the device while its companion stays: the service skips the row.
    const Engine::Renderer::ResidentTextureInfo listed = withParked.Listed.front();
    m_Device->DestroyTexture(listed.Texture.Texture);
    const auto orphan = Engine::Renderer::BuildResidentTextureReport(*m_Device, m_Textures);
    EXPECT_TRUE(orphan.Listed.empty());
    EXPECT_EQ(bucket(orphan, "NormalVarianceCompanion").Count, 1u);
    EXPECT_EQ(bucket(orphan, "NormalVarianceCompanion").Bytes, listed.Companion.Bytes);
    EXPECT_EQ(orphan.ListedBytes + orphan.RemainderBytes, orphan.TotalBytes);
    EXPECT_TRUE(orphan.Balanced());

    m_Device->DestroyTexture(parked);
}
