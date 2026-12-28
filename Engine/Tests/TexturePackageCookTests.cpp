#include <gtest/gtest.h>

#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "Assets/AssetManager.h"
#include "Assets/MaterialAsset.h"
#include "Assets/PackagedTexturePayload.h"
#include "Assets/Packages/PackageMounts.h"
#include "Engine/Build/TexturePackageCook.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/TextureService.h"
#include "EngineLogCapture.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RendererProfile.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <chrono>
#include <future>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#if defined(GE_HAVE_KTX)
#include <ktx.h>
#endif

using namespace GameEngine;
namespace
{
namespace fs = std::filesystem;
using Metadata = decltype(AssetDatabase::AssetRecord::kv);

Vector<uint8> SmallTga(uint8 red = 80, bool cutout = false)
{
    Vector<uint8> bytes(18, 0);
    const uint8 width = cutout ? 19 : 8, height = cutout ? 13 : 8;
    bytes[2] = 2; bytes[12] = width; bytes[14] = height; bytes[16] = 32; bytes[17] = 0x28;
    for (size_t i = 0; i != static_cast<size_t>(width) * height; ++i)
    {
        bytes.push_back(180); bytes.push_back(120); bytes.push_back(red);
        constexpr uint8 alpha[] = {0, 0, 17, 63, 127, 128, 190, 255, 255, 255, 1};
        bytes.push_back(cutout ? alpha[(i * 7 + i / width) % std::size(alpha)] : 255);
    }
    return bytes;
}

// Names the derived cache actually holds, so a missing artifact reports what
// landed instead of only that nothing matched.
std::string ListDirectory(const fs::path& directory)
{
    std::string names;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(directory, ec))
        names += entry.path().filename().string() + " ";
    return names.empty() ? "<nothing>" : names;
}

std::string ReadWholeFile(const fs::path& path)
{
    std::ifstream stream(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

void WriteBytes(const fs::path& path, const Vector<uint8>& bytes)
{
    fs::create_directories(FileSystem::ExtendedLengthPath(path.parent_path()));
    fs::path extended;
    std::ofstream stream(FileSystem::SystemPathOf(path, extended), std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    ASSERT_TRUE(stream.good());
}

TextureCookInputs Inputs(const Metadata& metadata)
{
    TextureCookInputs inputs;
    std::string error;
    EXPECT_TRUE(ResolveTextureCookInputs(".tga", [&](const char* key, std::string& value) {
        const auto it = metadata.find(key);
        if (it == metadata.end()) return false;
        value = it->second;
        return true;
    }, inputs, error)) << error;
    return inputs;
}

#if defined(GE_HAVE_KTX)
// A KTX2 container of BC7 levels for an 8x8 sRGB texture (8, 4, 2 and 1 texels:
// 4, 1, 1 and 1 blocks), each block byte its level index plus one, so an
// adopted payload is recognizable byte for byte. Written by hand because a
// host without a BC encoder cannot bake one.
Vector<uint8> HandWrittenBc7Ktx2()
{
    constexpr ktx_uint32_t kVkFormatBc7SrgbBlock = 146;
    constexpr uint32_t kLevels = 4;
    constexpr size_t kBc7BlockBytes = 16;
    ktxTextureCreateInfo createInfo{};
    createInfo.vkFormat = kVkFormatBc7SrgbBlock;
    createInfo.baseWidth = 8;
    createInfo.baseHeight = 8;
    createInfo.baseDepth = 1;
    createInfo.numDimensions = 2;
    createInfo.numLevels = kLevels;
    createInfo.numLayers = 1;
    createInfo.numFaces = 1;
    createInfo.isArray = KTX_FALSE;
    createInfo.generateMipmaps = KTX_FALSE;
    ktxTexture2* texture = nullptr;
    EXPECT_EQ(ktxTexture2_Create(&createInfo, KTX_TEXTURE_CREATE_ALLOC_STORAGE, &texture), KTX_SUCCESS);
    if (!texture)
        return {};
    for (uint32_t level = 0; level < kLevels; ++level)
    {
        const std::vector<uint8> blocks((level == 0 ? 4 : 1) * kBc7BlockBytes, static_cast<uint8>(level + 1));
        EXPECT_EQ(ktxTexture_SetImageFromMemory(ktxTexture(texture), level, 0, 0, blocks.data(), blocks.size()),
                  KTX_SUCCESS);
    }
    ktx_uint8_t* bytes = nullptr;
    ktx_size_t size = 0;
    EXPECT_EQ(ktxTexture_WriteToMemory(ktxTexture(texture), &bytes, &size), KTX_SUCCESS);
    ktxTexture_Destroy(ktxTexture(texture));
    Vector<uint8> out;
    if (bytes)
    {
        out.assign(bytes, bytes + size);
        free(bytes);
    }
    return out;
}
#endif

// Null off Apple platforms, where asking the factory for Metal would bring up
// another backend's device only for the test to skip.
std::unique_ptr<Rendering::IDevice> CreateHeadlessMetalDevice()
{
#if defined(__APPLE__)
    Rendering::DeviceDesc desc{};
    desc.preferredAPI = Rendering::GraphicsAPI::Metal;
    desc.enableSwapchain = false;
    auto device = Rendering::DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        return nullptr;
    if (device->GetAPI() != Rendering::GraphicsAPI::Metal)
    {
        device->Shutdown();
        return nullptr;
    }
    return device;
#else
    return nullptr;
#endif
}

// Shuts a texture service and its device down when the test leaves, also
// through a failed ASSERT.
struct TextureServiceShutdown
{
    Engine::Renderer::TextureService& Textures;
    Rendering::IDevice& Device;
    ~TextureServiceShutdown()
    {
        Textures.Shutdown();
        Device.Shutdown();
    }
};

class TexturePackageCookTest : public testing::Test
{
protected:
    TestUtils::ScopedTempDir Temp{TestUtils::MakeUniqueTempDirectory("texture-package")};
    AssetManager Manager;
    AssetManifest Manifest;
    TexturePackageCookStats Stats;
    std::vector<fs::path> ReplacedSources;
    std::string Error;
    std::shared_ptr<std::atomic<bool>> Cancel = std::make_shared<std::atomic<bool>>(false);
    TextureGpuTranscodeTarget PreviousTarget = TextureAsset::GetGpuTranscodeTarget();
    const GUID Id = GUID::Derive(GUID::Null(), "texture-package-test");
    Metadata Meta{{kTextureColorSpaceMetaKey, "srgb"}, {kTextureCompressionMetaKey, "none"},
                  {kTextureUsageMetaKey, "color"}, {kTextureFilterMetaKey, "point"}};
    // The export's content root: the staged project, with its Assets and Tex folders.
    fs::path ContentRoot = Temp.Path();
    fs::path MountRoot;
    bool Cutout = false;
    // A project source infers import settings as the editor does; a package source does not.
    bool InfersImportSettings = false;
    JobSystem::WorkStealingThreadPool* ManifestParsePool = nullptr;

    void SetUp() override
    {
        ASSERT_TRUE(Manager.Initialize());
        StageSource();
    }
    void TearDown() override
    {
        TextureAsset::SetGpuTranscodeTarget(PreviousTarget);
        Manager.Shutdown();
    }
    // `folder`: the source's folder under Assets, '/' separated; empty for Assets itself.
    void StageSource(const std::string& alias = "project", uint8 red = 80, const std::string& folder = {})
    {
        MountRoot = alias == "project" ? ContentRoot : ContentRoot / "Packages" / alias;
        const std::string relativePath = folder.empty() ? "Leaves.tga" : folder + "/Leaves.tga";
        const auto source = MountRoot / "Assets" / PathFromUtf8(relativePath);
        WriteBytes(source, SmallTga(red, Cutout));
        AssetDatabase::AssetRecord record;
        record.guid = Id; record.type = AssetType::Texture; record.path = relativePath;
        // Exercise the shipping key list before serializing the same manifest
        // format consumed by the bake and the Player mount.
        for (const auto& key : kRuntimeAssetMetadataKeys)
        {
            if (key.Type != AssetType::Texture)
                continue;
            if (const auto found = Meta.find(key.Name); found != Meta.end())
                record.kv[key.Name] = found->second;
        }
        AssetDatabase::AssetStore_TextJsonl store(nullptr);
        ASSERT_TRUE(store.UpsertAsset(record, &Error)) << Error;
        ASSERT_TRUE(store.SaveToFile(MountRoot / "Assets" / ".assetmanifest", &Error)) << Error;
        Manifest.entries = {{Id, AssetType::Texture, source,
            source.lexically_relative(ContentRoot), alias}};
    }
    // Stages one material per alpha mode in `materials` (the material JSON's "alphaMode" and
    // "properties" members, empty for an Opaque material) that binds `bindings`.
    void StageMaterialBindings(const std::vector<std::pair<std::string, std::string>>& bindings,
                               const std::vector<std::string>& materials = {""})
    {
        std::string textures;
        for (const auto& [slot, reference] : bindings)
        {
            if (!textures.empty()) textures += ',';
            textures += "\"" + slot + "\":\"" + reference + "\"";
        }
        for (size_t index = 0; index < materials.size(); ++index)
        {
            const auto materialPath = MountRoot / "Assets" / ("Cold" + std::to_string(index) + ".material");
            const std::string json = R"({"schemaVersion":3,)" + materials[index] + R"("textures":{)" + textures + "}}";
            WriteBytes(materialPath, Vector<uint8>(json.begin(), json.end()));
            Manifest.entries.push_back({GUID::Derive(Id, "material" + std::to_string(index)), AssetType::Material,
                                        materialPath, materialPath.lexically_relative(Temp.Path()), "project"});
        }
        StageCollectedBindings();
    }
    // Stages a render graph with the passes of `leadingPasses` (JSON objects, each followed by a comma), then one
    // pass of `passType` whose "assetTextures" maps uTexture to `reference`.
    void StageRenderGraphBinding(const std::string& reference, const std::string& passType = "FullscreenShader",
                                 const std::string& leadingPasses = {})
    {
        const auto graphPath = MountRoot / "Assets" / "Game.rendergraph";
        const std::string json = R"({"schemaVersion":2,"passes":[)" + leadingPasses +
                                 R"({"id":"Dirt","type":")" + passType +
                                 R"(","assetTextures":{"uTexture":")" + reference + R"("}}]})";
        WriteBytes(graphPath, Vector<uint8>(json.begin(), json.end()));
        Manifest.entries.push_back({GUID::Derive(Id, "graph"), AssetType::RenderPipeline, graphPath,
                                    graphPath.lexically_relative(Temp.Path()), "project"});
        StageCollectedBindings();
    }
    // Mounts the staged tree, collects the bindings of the manifest and stages the texture's metadata.
    void StageCollectedBindings()
    {
        Mount();
        const auto bindingsByTexture = CollectPackagedTextureBindings(Temp.Path(), Manifest, Manager);
        AssetDatabase::AssetRecord record;
        record.guid = Id; record.type = AssetType::Texture; record.path = "Leaves.tga";
        const PackagedTextureBinding* binding = bindingsByTexture.Find(Id);
        StageTextureImportMetadata(Manager.GetRegistry(), Manifest.entries[0],
            binding ? *binding : PackagedTextureBinding{}, record);
        AssetDatabase::AssetStore_TextJsonl store(nullptr);
        ASSERT_TRUE(store.UpsertAsset(record, &Error)) << Error;
        ASSERT_TRUE(store.SaveToFile(MountRoot / "Assets" / ".assetmanifest", &Error)) << Error;
        // Source registry remains at its original metadata until the Player remount.
        std::string original;
        EXPECT_EQ(Manager.GetRegistry().TryGetMetaValue(Manifest.entries[0].sourcePath,
                                                      kTextureUsageMetaKey, original), Meta.contains(kTextureUsageMetaKey));
        if (Meta.contains(kTextureUsageMetaKey))
        {
            EXPECT_EQ(original, Meta.at(kTextureUsageMetaKey));
        }
        Meta = record.kv;
    }
    bool Bake()
    {
        return StagePackagedTextureCooks(ContentRoot, Manifest, Manager.GetRegistry(),
            /*encodeWorkers=*/nullptr, ManifestParsePool,
            [this]() { return Cancel->load(); }, Stats, ReplacedSources, Error);
    }
    fs::path Artifact(TextureCookOutput output, uint8 red = 80) const
    {
        const auto bytes = SmallTga(red, Cutout);
        return MountRoot / "Tex" / TextureCookArtifactName(Id,
            ComputeTextureCookSourceHash(bytes.data(), bytes.size()), Inputs(Meta), output);
    }
    void Mount()
    {
        AssetSourceDesc source = MakePackageMount("project", MountRoot / "Assets");
        source.InfersTextureImportSettings = InfersImportSettings;
        ASSERT_TRUE(Manager.RegisterSource(source));
        const DerivedArtifactPolicy policy = Manager.GetRegistry().GetDerivedArtifactPolicy(Id);
        EXPECT_EQ(policy.InfersTextureImportSettings, InfersImportSettings);
        EXPECT_FALSE(policy.CooksOnMiss);
    }
    std::unique_ptr<TextureAsset> LoadInWorkerContext()
    {
        AssetManager::ScopedThreadAssetManager context(&Manager);
        auto texture = std::make_unique<TextureAsset>(Id, MountRoot / "Assets" / "Leaves.tga");
        EXPECT_TRUE(texture->Load());
        return texture;
    }
};

// An export whose content root is kContentRootLength characters long: its Assets files and its manifest stay under
// the 260 characters of a plain Windows file path, and the path of a cooked texture in its Tex folder passes them.
class TexturePackageCookUnderALongPath : public TexturePackageCookTest
{
protected:
    static constexpr size_t kContentRootLength = 200;
    // In characters: a plain Windows file path of this length or more does not open.
    static constexpr size_t kPlainPathLimit = 260;

    TexturePackageCookUnderALongPath()
    {
        if (Temp.Path().native().size() + 1 < kContentRootLength)
            ContentRoot = TestUtils::FolderOfLength(Temp.Path(), kContentRootLength);
    }
    void TearDown() override
    {
        TexturePackageCookTest::TearDown();
        std::error_code error;
        fs::remove_all(FileSystem::ExtendedLengthPath(Temp.Path()), error);
    }
};

TEST_F(TexturePackageCookTest, ColdMaterialExportInfersColorWithoutViewingOrMutatingSource)
{
    if (!IsTextureCookEncoderAvailable()) GTEST_SKIP() << "BC encoder unavailable";
    Meta.clear(); StageSource();
    StageMaterialBindings({{"albedoMap", Id.ToString()}, {"emissiveMap", Id.ToString()}});
    EXPECT_EQ(Meta.at(kTextureUsageMetaKey), "color");
    EXPECT_FALSE(Meta.contains(kTextureColorSpaceMetaKey));
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_EQ(Stats.UnclassifiedTextures, 0u);
    EXPECT_TRUE(fs::exists(Artifact(TextureCookOutput::BC7)));
    AssetDatabase::AssetStore_TextJsonl store(nullptr);
    ASSERT_TRUE(store.LoadFromFile(MountRoot / "Assets" / ".assetmanifest", &Error));
    AssetDatabase::AssetRecord record;
    ASSERT_TRUE(store.TryGetAsset(Id, record));
    for (const auto& [key, value] : Meta) EXPECT_EQ(record.kv.at(key), value);
    EXPECT_EQ(record.kv.at(kTexturePackagedMetaKey), Artifact(TextureCookOutput::BC7).filename().string());
    EXPECT_EQ(Stats.Artifacts, 1u);
    EXPECT_FALSE(fs::exists(Artifact(TextureCookOutput::Uncompressed)));
    EXPECT_FALSE(fs::exists(MountRoot / "Assets" / "Leaves.tga"));
    // Remount in a fresh Player context to consume the staged metadata and cook.
    AssetManager player;
    ASSERT_TRUE(player.Initialize());
    ASSERT_TRUE(player.RegisterSource(MakePackageMount("project", MountRoot / "Assets")));
    {
        AssetManager::ScopedThreadAssetManager context(&player);
        TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
        TextureAsset texture(Id, MountRoot / "Assets" / "Leaves.tga");
        ASSERT_TRUE(texture.Load());
        EXPECT_EQ(texture.GetFormat(), TextureFormat::BC7);
        EXPECT_EQ(texture.GetMipmapLevels(), 4u);
    }
    player.Shutdown();
}

// A staged manifest past the store's parallel threshold is parsed on the
// cook's manifest pool: the bake publishes the parse to it (the census's
// cumulative global pushes grow; nothing else in the bake uses that pool).
TEST_F(TexturePackageCookTest, ALargeStagedManifestParsesOnTheManifestPool)
{
    if (!IsTextureCookEncoderAvailable()) GTEST_SKIP() << "BC encoder unavailable";
    const fs::path manifestPath = MountRoot / "Assets" / ".assetmanifest";
    {
        AssetDatabase::AssetStore_TextJsonl store(nullptr);
        ASSERT_TRUE(store.LoadFromFile(manifestPath, &Error)) << Error;
        // Past AssetStore_TextJsonl's 4000-line parallel threshold.
        for (int i = 0; i < 4500; ++i)
        {
            AssetDatabase::AssetRecord padding;
            padding.guid = GUID::Derive(Id, "padding-" + std::to_string(i));
            padding.type = AssetType::Material;
            padding.path = "Padding/pad_" + std::to_string(i) + ".material";
            ASSERT_TRUE(store.UpsertAsset(padding, &Error)) << Error;
        }
        ASSERT_TRUE(store.SaveToFile(manifestPath, &Error)) << Error;
    }

    JobSystem::WorkStealingThreadPool pool(4);
    ManifestParsePool = &pool;
    const auto before = pool.GetStatistics();
    ASSERT_TRUE(Bake()) << Error;
    const auto after = pool.GetStatistics();
    EXPECT_EQ(Stats.Textures, 1u);
    EXPECT_GT(after.GlobalPushes - before.GlobalPushes, 0u) << "the staged manifest was parsed on the calling thread";
}

// The packaged Player mounts its content through AssetManager::Initialize with a
// writable cache root in the user directory. The shipped content is read-only and
// never cooks, so that root must not move where it looks for bakes: they are the
// ones the export published beside the content, and nothing else fills a cache.
TEST_F(TexturePackageCookTest, PackagedPlayerMountAdoptsTheBakeTheExportShipped)
{
    if (!IsTextureCookEncoderAvailable()) GTEST_SKIP() << "BC encoder unavailable";
    Meta.clear(); StageSource();
    StageMaterialBindings({{"albedoMap", Id.ToString()}});
    ASSERT_TRUE(Bake()) << Error;
    ASSERT_TRUE(fs::exists(Artifact(TextureCookOutput::BC7)));

    AssetManager player;
    const fs::path userData = Temp.Path() / "UserData";
    ASSERT_TRUE(player.Initialize(MountRoot / "Assets", nullptr, userData / "AssetDatabase.assetdb",
                                  userData / ".Cache" / "AssetDatabase"));
    std::vector<std::string> logLines;
    {
        TestLog::ScopedEngineLogCapture capture(&logLines);
        Logger::Log::Info("probe: the capture is live");
        AssetManager::ScopedThreadAssetManager context(&player);
        TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
        TextureAsset texture(Id, MountRoot / "Assets" / "Leaves.tga");
        ASSERT_TRUE(texture.Load());
        EXPECT_EQ(texture.GetFormat(), TextureFormat::BC7);
        EXPECT_EQ(texture.GetMipmapLevels(), 4u);
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "probe: the capture is live"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "packaged texture bake missing"), 0u)
        << TestLog::FirstLineContaining(logLines, "packaged texture bake missing");
    EXPECT_FALSE(fs::exists(userData / ".Cache" / "Tex")) << "a packaged Player wrote a texture cache";
    player.Shutdown();
}

TEST_F(TexturePackageCookTest, MaterialXUsesStagedBytesWithSourcePathAndNoRegistryMutation)
{
    Meta.clear(); StageSource(); Mount();
    const auto authoringMaterial = MountRoot / "Assets" / "Cold.mtlx";
    const auto stagedPath = "StagingElsewhere/Cold.mtlx";
    const std::string xml = R"(<materialx version="1.39">
      <image name="base" type="color3"><input name="file" type="filename" value="Leaves.tga"/></image>
      <image name="missing" type="color3"><input name="file" type="filename" value="NeverRegistered.tga"/></image>
      <open_pbr_surface name="M" type="surfaceshader">
        <input name="base_color" type="color3" nodename="base"/>
        <input name="emission_color" type="color3" nodename="missing"/>
      </open_pbr_surface></materialx>)";
    WriteBytes(Temp.Path() / stagedPath, Vector<uint8>(xml.begin(), xml.end()));
    Manifest.entries.push_back({GUID::Derive(Id, "mtlx"), AssetType::Material, authoringMaterial,
                                stagedPath, "project"});
    AssetManager::ScopedThreadAssetManager callerContext(&Manager);
    const auto bindings = CollectPackagedTextureBindings(Temp.Path(), Manifest, Manager);
    const PackagedTextureBinding* binding = bindings.Find(Id);
    ASSERT_NE(binding, nullptr);
    EXPECT_EQ(binding->Usage, TextureCookUsage::Color);
    EXPECT_EQ(AssetManager::GetThreadCurrent(), &Manager);
    EXPECT_TRUE(Manager.GetRegistry().GetAssetGUID(MountRoot / "Assets" / "NeverRegistered.tga").IsNull());
    EXPECT_FALSE(fs::exists(authoringMaterial)); // Only the staged bytes were read.
}

TEST_F(TexturePackageCookTest, StaleGuidUsesSourceAwarePathCompanion)
{
    Meta.clear(); StageSource(); Mount();
    const auto material = MountRoot / "Assets" / "Cold.material";
    const std::string json = R"({"schemaVersion":3,"textures":{"normalMap":{"guid":")" +
        GUID::Derive(Id, "old").ToString() + R"(","path":"Leaves.tga"}}})";
    WriteBytes(material, Vector<uint8>(json.begin(), json.end()));
    Manifest.entries.push_back({GUID::Derive(Id, "material"), AssetType::Material, material,
                                material.lexically_relative(Temp.Path()), "project"});
    const auto bindings = CollectPackagedTextureBindings(Temp.Path(), Manifest, Manager);
    const PackagedTextureBinding* binding = bindings.Find(Id);
    ASSERT_NE(binding, nullptr);
    EXPECT_EQ(binding->Usage, TextureCookUsage::Normal);
}

// The export and the packaged game both find a texture that the material names by its path only: the cook takes the
// slot's usage, and the game's load gives the slot the texture's GUID.
TEST_F(TexturePackageCookTest, ATextureNamedByItsPathOnlyCooksForItsSlotAndLoadsInTheGame)
{
    Meta.clear(); StageSource(); Mount();
    const auto material = MountRoot / "Assets" / "Cold.material";
    const std::string json = R"({"schemaVersion":3,"textures":{"normalMap":{"path":"Leaves.tga"}}})";
    WriteBytes(material, Vector<uint8>(json.begin(), json.end()));
    Manifest.entries.push_back({GUID::Derive(Id, "material"), AssetType::Material, material,
                                material.lexically_relative(Temp.Path()), "project"});
    const auto bindings = CollectPackagedTextureBindings(Temp.Path(), Manifest, Manager);
    const PackagedTextureBinding* binding = bindings.Find(Id);
    ASSERT_NE(binding, nullptr);
    EXPECT_EQ(binding->Usage, TextureCookUsage::Normal);

    // The cook replaces the source file, so the game has only the manifest's row for it.
    ASSERT_TRUE(fs::remove(MountRoot / "Assets" / "Leaves.tga"));
    AssetManager player;
    ASSERT_TRUE(player.Initialize());
    ASSERT_TRUE(player.RegisterSource(MakePackageMount("project", MountRoot / "Assets")));
    {
        AssetManager::ScopedThreadAssetManager context(&player);
        MaterialAsset loaded(GUID::Derive(Id, "material"), material);
        ASSERT_TRUE(loaded.Load());
        EXPECT_EQ(loaded.GetDocument().textures.at("normalMap"), Id.ToString());
    }
    player.Shutdown();
}

constexpr const char* kMaskAt04 = R"("alphaMode":"Mask","properties":{"alphaCutoff":0.4},)";
constexpr const char* kMaskAt06 = R"("alphaMode":"Mask","properties":{"alphaCutoff":0.6},)";
constexpr const char* kBlend = R"("alphaMode":"Blend",)";

class TexturePackageMaskOrderTest : public TexturePackageCookTest,
                                    public testing::WithParamInterface<std::vector<std::string>> {};

// A texture that no editor session tagged ships with the coverage default of the Mask materials
// that read it as opacity, at the lowest of their cutoffs in either manifest order; a Blend
// material beside them changes nothing.
TEST_P(TexturePackageMaskOrderTest, AnExportStoresTheCoverageDefaultAtTheLowestCutoff)
{
    Cutout = true;
    InfersImportSettings = true;
    Meta.clear(); StageSource();
    StageMaterialBindings({{"albedoMap", Id.ToString()}}, GetParam());
    EXPECT_EQ(Meta.at(kTextureUsageMetaKey), "color");
    ASSERT_TRUE(Meta.contains(kTextureAlphaCoverageMetaKey));
    EXPECT_EQ(Meta.at(kTextureAlphaCoverageMetaKey), kTextureAlphaCoverageDefault);
    EXPECT_EQ(Meta.at(kTextureAlphaCutoffMetaKey), TextureAlphaCutoffMetaValue(0.4f));
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_EQ(Stats.Artifacts, 1u);
}

INSTANTIATE_TEST_SUITE_P(Orders, TexturePackageMaskOrderTest,
                         testing::Values(std::vector<std::string>{kMaskAt06, kBlend, kMaskAt04},
                                         std::vector<std::string>{kMaskAt04, kBlend, kMaskAt06}));

// The export stages what the file holds and the exported materials need. The values that the
// editor session's binds recorded do not reach it, so an export does not depend on what was opened.
TEST_F(TexturePackageCookTest, AnExportStagesTheSameSettingsWhateverTheSessionBound)
{
    Cutout = true;
    InfersImportSettings = true;
    Meta.clear(); StageSource();
    auto& registry = Manager.GetRegistry();
    registry.SetSessionMetaValue(Id, kTextureUsageMetaKey, "packed");
    registry.SetSessionMetaValue(Id, kTextureColorSpaceMetaKey, "linear");
    registry.SetSessionMetaValue(Id, kTextureAlphaCoverageMetaKey, kTextureAlphaCoverageDefault);
    registry.SetSessionMetaValue(Id, kTextureAlphaCutoffMetaKey, TextureAlphaCutoffMetaValue(0.2f));
    StageMaterialBindings({{"albedoMap", Id.ToString()}}, {kMaskAt04});
    EXPECT_EQ(Meta.at(kTextureUsageMetaKey), "color");
    EXPECT_FALSE(Meta.contains(kTextureColorSpaceMetaKey));
    EXPECT_EQ(Meta.at(kTextureAlphaCoverageMetaKey), kTextureAlphaCoverageDefault);
    EXPECT_EQ(Meta.at(kTextureAlphaCutoffMetaKey), TextureAlphaCutoffMetaValue(0.4f));
}

// A stored default keeps the lower of its cutoff and the exported Mask materials'; with no
// exported Mask material left, the default goes.
TEST_F(TexturePackageCookTest, AnExportKeepsAStoredDefaultAtTheLowestCutoffAndDropsItWithoutAMaskUser)
{
    Cutout = true;
    InfersImportSettings = true;
    Meta = {{kTextureAlphaCoverageMetaKey, kTextureAlphaCoverageDefault}, {kTextureAlphaCutoffMetaKey, "0.3"}};
    StageSource();
    StageMaterialBindings({{"albedoMap", Id.ToString()}}, {kMaskAt04});
    EXPECT_EQ(Meta.at(kTextureAlphaCoverageMetaKey), kTextureAlphaCoverageDefault);
    EXPECT_EQ(Meta.at(kTextureAlphaCutoffMetaKey), "0.3");
}

TEST_F(TexturePackageCookTest, AnExportDropsAStoredDefaultThatNoMaskMaterialReads)
{
    Cutout = true;
    InfersImportSettings = true;
    Meta = {{kTextureAlphaCoverageMetaKey, kTextureAlphaCoverageDefault}, {kTextureAlphaCutoffMetaKey, "0.3"}};
    StageSource();
    StageMaterialBindings({{"albedoMap", Id.ToString()}}, {kBlend});
    EXPECT_FALSE(Meta.contains(kTextureAlphaCoverageMetaKey));
    EXPECT_FALSE(Meta.contains(kTextureAlphaCutoffMetaKey));
}

// A package source never infers import settings, in the editor or in an export: its texture
// cooks the same in both.
TEST_F(TexturePackageCookTest, AnExportLeavesAPackageTextureWithoutTheCoverageDefault)
{
    Cutout = true;
    Meta.clear(); StageSource();
    StageMaterialBindings({{"albedoMap", Id.ToString()}}, {kMaskAt04});
    EXPECT_FALSE(Meta.contains(kTextureAlphaCoverageMetaKey));
    EXPECT_FALSE(Meta.contains(kTextureAlphaCutoffMetaKey));
}

// A texture the Mask default leaves alone at export, and the coverage policy it ships with
// (nullptr: no policy key).
struct UncoveredExportCase
{
    const char* Name;
    Metadata Authored;
    const char* Slot;
    const char* Material;
    const char* ExpectedPolicy;
};

void PrintTo(const UncoveredExportCase& test, std::ostream* stream)
{
    *stream << test.Name;
}

const UncoveredExportCase kUncoveredExportCases[] = {
    {"AuthoredOff", {{kTextureAlphaCoverageMetaKey, "0"}}, "albedoMap", kMaskAt04, "0"},
    {"BlendOnly", {}, "albedoMap", kBlend, nullptr},
    {"OpaqueOnly", {}, "albedoMap", "", nullptr},
    {"EmissiveSlot", {}, "emissiveMap", kMaskAt04, nullptr},
    {"ExplicitBc1", {{kTextureCompressionMetaKey, "bc1"}}, "albedoMap", kMaskAt04, nullptr},
};

class TexturePackageUncoveredTest : public TexturePackageCookTest,
                                    public testing::WithParamInterface<UncoveredExportCase> {};

// The export leaves the coverage policy alone where the default does not apply: an authored
// choice, a texture no Mask material reads as opacity, and a requested compression that drops
// alpha (enabling coverage there would refuse the texture).
TEST_P(TexturePackageUncoveredTest, AnExportKeepsTheMipsOfTexturesTheMaskDefaultDoesNotCover)
{
    const UncoveredExportCase& test = GetParam();
    Cutout = true;
    InfersImportSettings = true;
    Meta = test.Authored;
    StageSource();
    StageMaterialBindings({{test.Slot, Id.ToString()}}, {test.Material});
    if (test.ExpectedPolicy)
    {
        ASSERT_TRUE(Meta.contains(kTextureAlphaCoverageMetaKey));
        EXPECT_EQ(Meta.at(kTextureAlphaCoverageMetaKey), test.ExpectedPolicy);
    }
    else
    {
        EXPECT_FALSE(Meta.contains(kTextureAlphaCoverageMetaKey));
    }
    EXPECT_FALSE(Meta.contains(kTextureAlphaCutoffMetaKey));
}

INSTANTIATE_TEST_SUITE_P(Classes, TexturePackageUncoveredTest, testing::ValuesIn(kUncoveredExportCases),
                         [](const testing::TestParamInfo<UncoveredExportCase>& info) { return info.param.Name; });

// An exported normal map ships its variance companion beside the BC5 payload, and the packaged
// Player loads the pair; a payload whose companion is missing is refused, as a corrupt one is.
TEST_F(TexturePackageCookTest, APackagedNormalMapShipsItsVarianceCompanionAndThePlayerLoadsIt)
{
    if (!IsTextureCookEncoderAvailable()) GTEST_SKIP() << "BC encoder unavailable";
    Meta = {{kTextureColorSpaceMetaKey, "auto"}};
    StageSource();
    StageMaterialBindings({{"normalMap", "Leaves.tga"}});
    ASSERT_TRUE(Bake()) << Error;
    const fs::path payload = Artifact(TextureCookOutput::BC5);
    ASSERT_TRUE(fs::exists(payload));
    ASSERT_TRUE(fs::exists(TextureCookVarianceCompanionPath(payload))) << "the export left the companion behind";

    AssetManager player;
    const fs::path userData = Temp.Path() / "UserData";
    ASSERT_TRUE(player.Initialize(MountRoot / "Assets", nullptr, userData / "AssetDatabase.assetdb",
                                  userData / ".Cache" / "AssetDatabase"));
    {
        AssetManager::ScopedThreadAssetManager context(&player);
        TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
        TextureAsset texture(Id, MountRoot / "Assets" / "Leaves.tga");
        ASSERT_TRUE(texture.Load());
        EXPECT_EQ(texture.GetFormat(), TextureFormat::BC5);
        ASSERT_NE(texture.GetNormalVarianceCompanion(), nullptr) << "the Player loaded the normal map without its variance";
        EXPECT_EQ(texture.GetNormalVarianceCompanion()->GetFormat(), TextureFormat::BC4);

        fs::remove(TextureCookVarianceCompanionPath(payload));
        TextureAsset orphan(Id, MountRoot / "Assets" / "Leaves.tga");
        EXPECT_FALSE(orphan.Load()) << "a payload without its companion loaded as if it had zero variance";
    }
    player.Shutdown();
}

// The Player's decode job takes no file from the disk, so its reader reads the companion with the payload.
TEST_F(TexturePackageCookTest, APackagedNormalMapsDecodeJobTakesTheCompanionItsReaderRead)
{
    if (!IsTextureCookEncoderAvailable()) GTEST_SKIP() << "BC encoder unavailable";
    Meta = {{kTextureColorSpaceMetaKey, "auto"}};
    StageSource();
    StageMaterialBindings({{"normalMap", "Leaves.tga"}});
    ASSERT_TRUE(Bake()) << Error;
    ASSERT_TRUE(fs::exists(TextureCookVarianceCompanionPath(Artifact(TextureCookOutput::BC5))));

    JobSystem::WorkStealingThreadPool pool(2);
    FileSystem::FileReadQueue readQueue{pool};
    AssetManager player;
    const fs::path userData = Temp.Path() / "UserData";
    ASSERT_TRUE(player.Initialize(MountRoot / "Assets", &readQueue, userData / "AssetDatabase.assetdb",
                                  userData / ".Cache" / "AssetDatabase"));
    player.WaitForStartupScan();
    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
    auto result = std::make_shared<std::promise<SharedPtr<Asset>>>();
    std::future<SharedPtr<Asset>> loaded = result->get_future();
    AssetLoadHandle handle = player.LoadAsset(Id, [result](Result<SharedPtr<Asset>, AssetError> loadResult) {
        result->set_value(loadResult.IsOk() ? loadResult.Value() : SharedPtr<Asset>{});
    });
    ASSERT_EQ(loaded.wait_for(std::chrono::seconds(20)), std::future_status::ready);
    const SharedPtr<Asset> asset = loaded.get();
    const auto* texture = dynamic_cast<const TextureAsset*>(asset.get());
    ASSERT_NE(texture, nullptr) << "the decode job did not load the packaged normal map";
    EXPECT_EQ(texture->GetFormat(), TextureFormat::BC5);
    ASSERT_NE(texture->GetNormalVarianceCompanion(), nullptr);
    EXPECT_EQ(texture->GetNormalVarianceCompanion()->GetFormat(), TextureFormat::BC4);
    handle = {};
    player.Shutdown();
    pool.Shutdown();
}

TEST_F(TexturePackageCookTest, ColdPathBoundNormalGetsLinearBC5)
{
    if (!IsTextureCookEncoderAvailable()) GTEST_SKIP() << "BC encoder unavailable";
    Meta = {{kTextureColorSpaceMetaKey, "auto"}};
    StageSource();
    StageMaterialBindings({{"normalMap", "Leaves.tga"}});
    EXPECT_EQ(Meta.at(kTextureUsageMetaKey), "normal");
    EXPECT_EQ(Meta.at(kTextureColorSpaceMetaKey), "linear");
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_TRUE(fs::exists(Artifact(TextureCookOutput::BC5)));
}

TEST_F(TexturePackageCookTest, AutoColorSpaceRemainsInferableForDataSlots)
{
    Meta = {{kTextureColorSpaceMetaKey, "auto"}};
    StageSource();
    StageMaterialBindings({{"metallicRoughnessMap", Id.ToString()}});
    EXPECT_EQ(Meta.at(kTextureUsageMetaKey), "packed");
    EXPECT_EQ(Meta.at(kTextureColorSpaceMetaKey), "linear");
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_EQ(Stats.UnclassifiedTextures, 0u);
}

TEST_F(TexturePackageCookTest, UnresolvedMaterialReferenceKeepsTextureConservative)
{
    Meta.clear(); StageSource();
    StageMaterialBindings({{"normalMap", "missing-texture.tga"}});
    EXPECT_FALSE(Meta.contains(kTextureUsageMetaKey));
    EXPECT_FALSE(Meta.contains(kTextureColorSpaceMetaKey));
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_EQ(Stats.UnclassifiedTextures, 1u);
}

TEST_F(TexturePackageCookTest, ColdOrmSharedWithAoPreservesPackedChannels)
{
    if (!IsTextureCookEncoderAvailable()) GTEST_SKIP() << "BC encoder unavailable";
    Meta.clear(); StageSource();
    StageMaterialBindings({{"aoMap", Id.ToString()}, {"metallicRoughnessMap", Id.ToString()}});
    EXPECT_EQ(Meta.at(kTextureUsageMetaKey), "packed");
    EXPECT_EQ(Meta.at(kTextureColorSpaceMetaKey), "linear");
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_TRUE(fs::exists(Artifact(TextureCookOutput::BC7)));
    EXPECT_FALSE(fs::exists(Artifact(TextureCookOutput::BC4)));
}

// The occlusion-roughness-metallic map a first aoMap bind tagged Mask ships Packed, not BC4.
TEST_F(TexturePackageCookTest, AuthoredMaskWidensForAPackedBinding)
{
    if (!IsTextureCookEncoderAvailable()) GTEST_SKIP() << "BC encoder unavailable";
    Meta = {{kTextureUsageMetaKey, "mask"}};
    StageSource();
    StageMaterialBindings({{"aoMap", Id.ToString()}, {"metallicRoughnessMap", Id.ToString()}});
    EXPECT_EQ(Meta.at(kTextureUsageMetaKey), "packed");
    EXPECT_EQ(Meta.at(kTextureColorSpaceMetaKey), "linear");
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_TRUE(fs::exists(Artifact(TextureCookOutput::BC7)));
    EXPECT_FALSE(fs::exists(Artifact(TextureCookOutput::BC4)));
}

// The lens dirt shape: no material binds the texture, a FullscreenShader pass names it by path.
TEST_F(TexturePackageCookTest, ATextureOnlyARenderGraphNamesCooksAsColorWithNoWarning)
{
    Meta.clear(); StageSource();
    // A pass before it whose type is a number neither stops the collection nor hides the pass after it.
    StageRenderGraphBinding("Leaves.tga", "FullscreenShader", R"({"id":"Odd","type":5},)");
    EXPECT_EQ(Manager.ResolveAssetGuid(fs::path("Leaves.tga")), Id)
        << "the node resolves the path to the texture that the export classified";
    ASSERT_TRUE(Meta.contains(kTextureUsageMetaKey));
    EXPECT_EQ(Meta.at(kTextureUsageMetaKey), "color");
    EXPECT_FALSE(Meta.contains(kTextureColorSpaceMetaKey)) << "the color space stays the source's own";
    if (!IsTextureCookEncoderAvailable()) GTEST_SKIP() << "BC encoder unavailable";
    std::vector<std::string> logLines;
    {
        TestLog::ScopedEngineLogCapture capture(&logLines);
        Logger::Log::Info("probe: the capture is live");
        ASSERT_TRUE(Bake()) << Error;
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(logLines, "probe: the capture is live"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "Auto keeps uncompressed pixels"), 0u);
    EXPECT_EQ(Stats.UnclassifiedTextures, 0u);
    EXPECT_TRUE(fs::exists(Artifact(TextureCookOutput::BC7)));
    EXPECT_FALSE(fs::exists(MountRoot / "Assets" / "Leaves.tga")) << "no reader needs the source";
}

// A TemporalFullscreenShader pass reads its asset textures as a FullscreenShader pass does.
TEST_F(TexturePackageCookTest, ATextureATemporalPassNamesCooksAsColor)
{
    Meta.clear(); StageSource();
    StageRenderGraphBinding("Leaves.tga", "TemporalFullscreenShader");
    ASSERT_TRUE(Meta.contains(kTextureUsageMetaKey));
    EXPECT_EQ(Meta.at(kTextureUsageMetaKey), "color");
}

// A ComputeShader pass reads no asset textures, so the texture it names stays unclassified.
TEST_F(TexturePackageCookTest, AnAssetTextureOfAnotherPassTypeStaysUnclassified)
{
    Meta.clear(); StageSource();
    StageRenderGraphBinding("Leaves.tga", "ComputeShader");
    EXPECT_FALSE(Meta.contains(kTextureUsageMetaKey));
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_EQ(Stats.UnclassifiedTextures, 1u);
}

TEST_F(TexturePackageCookTest, ConflictingBindingsStayConservative)
{
    Meta.clear(); StageSource();
    StageMaterialBindings({{"albedoMap", Id.ToString()}, {"normalMap", Id.ToString()}});
    EXPECT_FALSE(Meta.contains(kTextureUsageMetaKey));
    EXPECT_FALSE(Meta.contains(kTextureColorSpaceMetaKey));
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_EQ(Stats.UnclassifiedTextures, 1u);
    EXPECT_EQ(Stats.Artifacts, 1u);
}

TEST_F(TexturePackageCookTest, UnknownSlotPreventsGuessingFromAnotherKnownBinding)
{
    Meta.clear(); StageSource();
    StageMaterialBindings({{"customLookup", Id.ToString()}, {"normalMap", Id.ToString()}});
    EXPECT_FALSE(Meta.contains(kTextureUsageMetaKey));
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_EQ(Stats.UnclassifiedTextures, 1u);
}

TEST_F(TexturePackageCookTest, ExplicitImportMetadataWinsOverMaterialInference)
{
    StageMaterialBindings({{"normalMap", Id.ToString()}});
    EXPECT_EQ(Meta.at(kTextureUsageMetaKey), "color");
    EXPECT_EQ(Meta.at(kTextureColorSpaceMetaKey), "srgb");
    EXPECT_EQ(Meta.at(kTextureCompressionMetaKey), "none");
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_EQ(Stats.Artifacts, 1u);
    EXPECT_TRUE(fs::exists(Artifact(TextureCookOutput::Uncompressed)));
}

// A surface of the material's own folder: `dissolveMask` holds data, `tint` holds color.
void WriteDissolveSurface(const fs::path& assets)
{
    const std::string source = "// @texture dissolveMask linear\n// @texture tint\n";
    WriteBytes(assets / "Dissolve.glsl", Vector<uint8>(source.begin(), source.end()));
}

// A slot that its surface declares `linear` holds data, so the export stages a linear row for its
// texture, as the Editor reads it.
TEST_F(TexturePackageCookTest, AnExportStagesLinearForASlotItsSurfaceDeclaresLinear)
{
    Meta.clear(); StageSource();
    WriteDissolveSurface(MountRoot / "Assets");
    StageMaterialBindings({{"dissolveMask", Id.ToString()}}, {R"("surfaceShader":"Dissolve.glsl",)"});
    ASSERT_TRUE(Meta.contains(kTextureColorSpaceMetaKey));
    EXPECT_EQ(Meta.at(kTextureColorSpaceMetaKey), "linear");
}

// The declaration also wins over a texture marked sRGB, as it does in the Editor.
TEST_F(TexturePackageCookTest, AnExportStagesLinearForADeclaredLinearSlotOverAnSrgbRow)
{
    Meta = {{kTextureColorSpaceMetaKey, "srgb"}};
    StageSource();
    WriteDissolveSurface(MountRoot / "Assets");
    StageMaterialBindings({{"dissolveMask", Id.ToString()}}, {R"("surfaceShader":"Dissolve.glsl",)"});
    EXPECT_EQ(Meta.at(kTextureColorSpaceMetaKey), "linear");
}

// A slot that the same surface declares without `linear` leaves the texture's own color space.
TEST_F(TexturePackageCookTest, AnExportLeavesTheColorSpaceOfASlotItsSurfaceDeclaresWithoutLinear)
{
    Meta.clear(); StageSource();
    WriteDissolveSurface(MountRoot / "Assets");
    StageMaterialBindings({{"tint", Id.ToString()}}, {R"("surfaceShader":"Dissolve.glsl",)"});
    EXPECT_FALSE(Meta.contains(kTextureColorSpaceMetaKey));
}

TEST_F(TexturePackageCookTest, WholeDirectoryFallbackReportsUnregisteredTexture)
{
    Manifest.entries[0].guid = GUID::Null();
    Manifest.entries[0].type = AssetType::Unknown;
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_EQ(Stats.SkippedTextures, 1u);
    EXPECT_EQ(Stats.Artifacts, 0u);
}

TEST_F(TexturePackageCookTest, PreservesAuthoredLeavesAndPortableSamplerMetadata)
{
    // An authored none/color texture keeps its settings: it cooks to RGBA8 sRGB, not BC7.
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_EQ(Stats.Textures, 1u); EXPECT_EQ(Stats.Artifacts, 1u);
    EXPECT_GT(Stats.Bytes, 0u);
    Mount();
    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
    auto texture = LoadInWorkerContext();
    EXPECT_EQ(texture->GetFormat(), TextureFormat::RGBA8);
    EXPECT_EQ(texture->GetColorSpace(), TextureColorSpace::SRGB);
    EXPECT_EQ(texture->GetMipmapLevels(), 4u);
    std::string value;
    ASSERT_TRUE(Manager.GetRegistry().TryGetMetaValue(MountRoot / "Assets" / "Leaves.tga", kTextureFilterMetaKey, value));
    EXPECT_EQ(value, "point");
}

TEST_F(TexturePackageCookTest, PackedOrmKeepsAllChannelsInOneBc7Payload)
{
    if (!IsTextureCookEncoderAvailable()) GTEST_SKIP() << "BC encoder unavailable";
    Meta[kTextureColorSpaceMetaKey] = "linear";
    Meta[kTextureCompressionMetaKey] = "auto";
    Meta[kTextureUsageMetaKey] = "packed";
    StageSource();
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_EQ(Stats.Artifacts, 1u);
    ASSERT_TRUE(fs::exists(Artifact(TextureCookOutput::BC7)));
    EXPECT_FALSE(fs::exists(Artifact(TextureCookOutput::Uncompressed)));
    Mount();
    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
    auto bc = LoadInWorkerContext();
    EXPECT_EQ(bc->GetFormat(), TextureFormat::BC7); // Never inferred single-channel BC4.
    EXPECT_EQ(bc->GetColorSpace(), TextureColorSpace::Linear);
}

// An FBX material reads three files beside the model: a base color, a normal map and a specular
// map, which the model's material binds as metallicRoughnessMap (the packed slot).
TEST_F(TexturePackageCookTest, AnFbxModelsTexturesCookForTheSlotsTheyFillAndTheirSourcesDoNotShip)
{
    if (!IsTextureCookEncoderAvailable()) GTEST_SKIP() << "BC encoder unavailable";
    static constexpr std::string_view kCrateFbx = R"(; FBX 7.5.0 project file
FBXHeaderExtension:  {
    FBXHeaderVersion: 1003
    FBXVersion: 7500
}
Objects:  {
    Material: 100, "Material::Crate", "" {
        Version: 102
        ShadingModel: "phong"
    }
    Texture: 300, "Texture::Base", "" {
        Type: "TextureVideoClip"
        FileName: "CrateBase.tga"
        RelativeFilename: "CrateBase.tga"
    }
    Texture: 301, "Texture::Normal", "" {
        Type: "TextureVideoClip"
        FileName: "CrateNormal.tga"
        RelativeFilename: "CrateNormal.tga"
    }
    Texture: 302, "Texture::Specular", "" {
        Type: "TextureVideoClip"
        FileName: "CrateSpecular.tga"
        RelativeFilename: "CrateSpecular.tga"
    }
}
Connections:  {
    C: "OP",300,100, "DiffuseColor"
    C: "OP",301,100, "NormalMap"
    C: "OP",302,100, "SpecularColor"
}
)";
    const fs::path assets = MountRoot / "Assets";
    const std::array<std::string, 3> names{"CrateBase.tga", "CrateNormal.tga", "CrateSpecular.tga"};
    const std::array<TextureCookUsage, 3> usages{TextureCookUsage::Color, TextureCookUsage::Normal, TextureCookUsage::Packed};
    const std::array<TextureCookOutput, 3> outputs{TextureCookOutput::BC7, TextureCookOutput::BC5, TextureCookOutput::BC7};
    const std::array<const char*, 3> colorSpaces{"", "linear", "linear"};
    const GUID model = GUID::Derive(Id, "Crate.fbx");
    WriteBytes(assets / "Crate.fbx", Vector<uint8>(kCrateFbx.begin(), kCrateFbx.end()));
    AssetDatabase::AssetRecord modelRecord;
    modelRecord.guid = model; modelRecord.type = AssetType::Model; modelRecord.path = "Crate.fbx";
    std::array<AssetDatabase::AssetRecord, 3> records;
    AssetDatabase::AssetStore_TextJsonl store(nullptr);
    ASSERT_TRUE(store.UpsertAsset(modelRecord, &Error)) << Error;
    Manifest.entries = {{model, AssetType::Model, assets / "Crate.fbx", fs::path("Assets") / "Crate.fbx", "project"}};
    for (size_t index = 0; index < names.size(); ++index)
    {
        WriteBytes(assets / names[index], SmallTga());
        records[index].guid = GUID::Derive(Id, names[index]);
        records[index].type = AssetType::Texture;
        records[index].path = names[index];
        ASSERT_TRUE(store.UpsertAsset(records[index], &Error)) << Error;
        Manifest.entries.push_back({records[index].guid, AssetType::Texture, assets / names[index],
                                    fs::path("Assets") / names[index], "project"});
    }
    ASSERT_TRUE(store.SaveToFile(assets / ".assetmanifest", &Error)) << Error;
    ASSERT_TRUE(Manager.RegisterSource(MakePackageMount("project", assets)));
    const auto dependencies = Manager.GetRegistry().RefreshDependencies(model);
    EXPECT_EQ(dependencies.size(), records.size());
    for (const auto& record : records)
        EXPECT_NE(std::find(dependencies.begin(), dependencies.end(), record.guid), dependencies.end()) << record.path;

    const auto bindings = CollectPackagedTextureBindings(Temp.Path(), Manifest, Manager);
    for (size_t index = 0; index < names.size(); ++index)
    {
        const PackagedTextureBinding* binding = bindings.Find(records[index].guid);
        ASSERT_NE(binding, nullptr) << names[index];
        EXPECT_EQ(binding->Usage, usages[index]) << names[index];
        StageTextureImportMetadata(Manager.GetRegistry(), Manifest.entries[index + 1], *binding, records[index]);
        ASSERT_TRUE(store.UpsertAsset(records[index], &Error)) << Error;
    }
    ASSERT_TRUE(store.SaveToFile(assets / ".assetmanifest", &Error)) << Error;

    ASSERT_TRUE(Bake()) << Error;
    EXPECT_EQ(Stats.UnclassifiedTextures, 0u);
    const auto source = SmallTga();
    const auto sourceHash = ComputeTextureCookSourceHash(source.data(), source.size());
    for (size_t index = 0; index < names.size(); ++index)
    {
        const auto colorSpace = records[index].kv.find(kTextureColorSpaceMetaKey);
        EXPECT_EQ(colorSpace == records[index].kv.end() ? "" : colorSpace->second, colorSpaces[index]) << names[index];
        EXPECT_TRUE(fs::exists(MountRoot / "Tex" / TextureCookArtifactName(records[index].guid, sourceHash,
            Inputs(records[index].kv), outputs[index]))) << names[index];
        // The FBX importer loads the payload by the texture's GUID, so the source does not ship.
        EXPECT_FALSE(fs::exists(assets / names[index])) << names[index];
    }
}

TEST_F(TexturePackageCookTest, ReusesOnlyValidExactSourceAndSettingsKey)
{
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_EQ(Stats.ReusedArtifacts, 0u);
    StageSource();
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_EQ(Stats.ReusedArtifacts, 1u);
    const auto original = Artifact(TextureCookOutput::Uncompressed);
    WriteBytes(original, {1, 2, 3});
    StageSource();
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_EQ(Stats.ReusedArtifacts, 0u);
    StageSource("project", 90);
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_EQ(Stats.ReusedArtifacts, 0u);
    EXPECT_NE(original, Artifact(TextureCookOutput::Uncompressed, 90));
    Meta[kTextureMipLimitMetaKey] = "2";
    StageSource("project", 90);
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_EQ(Stats.ReusedArtifacts, 0u);
    EXPECT_TRUE(fs::exists(Artifact(TextureCookOutput::Uncompressed, 90)));
}

// An export into a deep folder writes its cooked texture, and the packaged game loads the texture from it.
TEST_F(TexturePackageCookUnderALongPath, AnExportWritesItsCookedTextureAndThePackagedGameLoadsIt)
{
    ASSERT_LT(Temp.Path().native().size() + 1, kContentRootLength) << "TEMP is too long for this test";
    ASSERT_TRUE(Bake()) << Error;
    const fs::path artifact = Artifact(TextureCookOutput::Uncompressed);
    EXPECT_GE(artifact.native().size(), kPlainPathLimit);
    ByteBuffer cooked;
    ASSERT_TRUE(ReadFileBytesShared(artifact, cooked)) << "the export wrote no cooked texture";

    AssetManager player;
    ASSERT_TRUE(player.Initialize());
    ASSERT_TRUE(player.RegisterSource(MakePackageMount("project", MountRoot / "Assets")));
    {
        AssetManager::ScopedThreadAssetManager context(&player);
        TextureAsset texture(Id, MountRoot / "Assets" / "Leaves.tga");
        ASSERT_TRUE(texture.Load()) << "the packaged game could not load the cooked texture";
        EXPECT_EQ(texture.GetFormat(), TextureFormat::RGBA8);
        EXPECT_EQ(texture.GetWidth(), 8u);
    }
    player.Shutdown();
}

// An export removes the staged texture source that its cooked texture replaces, also from a folder whose path passes
// the 260 characters of a plain Windows path, so the source does not ship beside its cooked texture.
TEST_F(TexturePackageCookUnderALongPath, AnExportRemovesTheSourceThatItsCookedTextureReplacesInADeepFolder)
{
    ASSERT_LT(Temp.Path().native().size() + 1, kContentRootLength) << "TEMP is too long for this test";
    StageSource("project", 80, TestUtils::LongRelativeFolder(60));
    const fs::path source = Manifest.entries[0].sourcePath;
    ASSERT_GE(source.native().size(), kPlainPathLimit);
    ASSERT_TRUE(Bake()) << Error;
    fs::path extended;
    std::error_code ec;
    EXPECT_FALSE(fs::exists(FileSystem::SystemPathOf(source, extended), ec)) << "the replaced source ships";
}

TEST_F(TexturePackageCookTest, UsesStagedBytesAndMetadataInEachMountNamespace)
{
    StageSource("art");
    Manifest.entries[0].sourcePath = Temp.Path() / "unavailable-authoring-source.tga";
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_TRUE(fs::exists(Artifact(TextureCookOutput::Uncompressed)));
    EXPECT_FALSE(fs::exists(Temp.Path() / "Tex"));
    AssetDatabase::AssetStore_TextJsonl store(nullptr);
    ASSERT_TRUE(store.LoadFromFile(MountRoot / "Assets" / ".assetmanifest", &Error));
    AssetDatabase::AssetRecord record;
    ASSERT_TRUE(store.TryGetAsset(Id, record));
    for (const auto& [key, value] : Meta) EXPECT_EQ(record.kv.at(key), value);
    EXPECT_EQ(record.kv.at(kTexturePackagedMetaKey), Artifact(TextureCookOutput::Uncompressed).filename().string());
    EXPECT_FALSE(fs::exists(MountRoot / "Assets" / "Leaves.tga"));
}

// The staged manifest keeps a texture path as UTF-8 text, so a texture in a folder whose name the Windows
// code page cannot spell cooks. This test is red only on a machine whose code page is not UTF-8.
TEST_F(TexturePackageCookTest, ATextureInAFolderOutsideTheCodePageCooks)
{
    const std::string relative = "\xD7\x90\xD7\x91\xD7\x92\xD7\x93\xE4\xB8\xAD/Leaves.tga";
    const fs::path source = MountRoot / "Assets" / PathFromUtf8(relative);
    WriteBytes(source, SmallTga());
    AssetDatabase::AssetRecord record;
    record.guid = Id; record.type = AssetType::Texture; record.path = relative;
    record.kv = Meta;
    AssetDatabase::AssetStore_TextJsonl store(nullptr);
    ASSERT_TRUE(store.UpsertAsset(record, &Error)) << Error;
    ASSERT_TRUE(store.SaveToFile(MountRoot / "Assets" / ".assetmanifest", &Error)) << Error;
    Manifest.entries = {{Id, AssetType::Texture, source, source.lexically_relative(Temp.Path()), "project"}};

    ASSERT_TRUE(Bake()) << Error;
    EXPECT_TRUE(fs::exists(Artifact(TextureCookOutput::Uncompressed)));
}

TEST_F(TexturePackageCookTest, FreshStagingReusesValidatedAuthoringCacheWithoutReadingAuthoringSettings)
{
    ASSERT_TRUE(Bake()) << Error;
    const auto stagedArtifact = Artifact(TextureCookOutput::Uncompressed);
    const auto authoring = Temp.Path() / "authoring";
    fs::create_directories(authoring / "Assets");
    fs::create_directories(authoring / "Tex");
    fs::copy_file(stagedArtifact, authoring / "Tex" / stagedArtifact.filename());
    AssetDatabase::AssetStore_TextJsonl store(nullptr);
    ASSERT_TRUE(store.LoadFromFile(MountRoot / "Assets" / ".assetmanifest", &Error));
    AssetDatabase::AssetRecord record;
    ASSERT_TRUE(store.TryGetAsset(Id, record));
    record.kv[kTextureColorSpaceMetaKey] = "linear"; // Live authoring changed after copy.
    ASSERT_TRUE(store.UpsertAsset(record, &Error));
    ASSERT_TRUE(store.SaveToFile(authoring / "Assets" / ".assetmanifest", &Error));
    WriteBytes(authoring / "Assets" / "Leaves.tga", SmallTga(90));
    ASSERT_TRUE(Manager.RegisterSource(MakePackageMount("authoring", authoring / "Assets")));
    fs::remove(stagedArtifact);
    StageSource();
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_EQ(Stats.ReusedArtifacts, 1u);
    EXPECT_TRUE(fs::exists(stagedArtifact));
}

TEST_F(TexturePackageCookTest, CancellationAndInvalidSourceFailWithoutPublishingArtifact)
{
    Cancel->store(true);
    EXPECT_FALSE(Bake()); EXPECT_EQ(Error, kTextureCookCancelledError);
    EXPECT_FALSE(fs::exists(MountRoot / "Tex"));
    Cancel->store(false);
    WriteBytes(MountRoot / "Assets" / "Leaves.tga", {1, 2, 3});
    EXPECT_FALSE(Bake()); EXPECT_NE(Error.find("Texture bake failed"), std::string::npos);
    EXPECT_FALSE(fs::exists(MountRoot / "Tex"));
}

TEST_F(TexturePackageCookTest, RejectsMismatchedStagedIdentityAndBakesTheCookBytes)
{
    Manifest.entries[0].outputPath = "Assets/Other.tga";
    EXPECT_FALSE(Bake()); EXPECT_NE(Error.find("path disagrees"), std::string::npos);
    if (!IsTextureCookEncoderAvailable()) return;
    Meta[kTextureCompressionMetaKey] = "bc7";
    StageSource();
    auto bytes = SmallTga();
    for (size_t i = 18; i < bytes.size(); ++i) bytes[i] = static_cast<uint8>((i * 73 + i / 9) % 256);
    WriteBytes(MountRoot / "Assets" / "Leaves.tga", bytes);
    ASSERT_TRUE(StagePackagedTextureCooks(Temp.Path(), Manifest, Manager.GetRegistry(),
        /*encodeWorkers=*/nullptr, /*manifestParsePool=*/nullptr, {}, Stats, ReplacedSources, Error)) << Error;
    const auto name = TextureCookArtifactName(Id, ComputeTextureCookSourceHash(bytes.data(), bytes.size()),
                                              Inputs(Meta), TextureCookOutput::BC7);
    ByteBuffer actual;
    ASSERT_TRUE(ReadFileBytesShared(MountRoot / "Tex" / name, actual));
    std::vector<uint8> expected;
    ASSERT_TRUE(CookTexture(bytes.data(), bytes.size(), "fixture.tga", ".tga", Inputs(Meta), TextureCookOutput::BC7,
                           expected, Error)) << Error;
    EXPECT_EQ(std::vector<uint8>(actual.begin(), actual.end()), expected); // The export bakes the editor cook's bytes under the editor cook's name.
}

// A package texture loads only through its packaged payload. One without payload
// metadata (a package exported before payloads were recorded) raw-decodes: it neither
// adopts a source-hash-keyed artifact sitting in the package nor runs an encoder.
TEST_F(TexturePackageCookTest, PackageTextureWithoutPayloadNeverAdoptsOrCooks)
{
    Meta[kTextureCompressionMetaKey] = "bc7";
    StageSource();
    Mount();
    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
    const auto source = SmallTga();
    for (const auto output : {TextureCookOutput::Uncompressed, TextureCookOutput::BC7})
    {
        if (output == TextureCookOutput::BC7 && !IsTextureCookEncoderAvailable())
            continue;
        std::vector<uint8> cooked;
        ASSERT_TRUE(CookTexture(source.data(), source.size(), "fixture.tga", ".tga", Inputs(Meta), output, cooked, Error)) << Error;
        WriteBytes(Artifact(output), Vector<uint8>(cooked.begin(), cooked.end()));
    }
    const auto before = fs::file_size(Artifact(TextureCookOutput::Uncompressed));
    auto texture = LoadInWorkerContext();
    EXPECT_EQ(texture->GetFormat(), TextureFormat::RGBA8);
    EXPECT_EQ(texture->GetMipmapLevels(), 1u); // An adopted artifact would carry its mip chain.
    EXPECT_EQ(fs::file_size(Artifact(TextureCookOutput::Uncompressed)), before);
}

// The mirror of the test above, on the one published shape that still cooks.
// An engine package is mounted only by a process built from the engine's own
// tree, which is encoder-equipped and keeps the package's derived cache under
// its own cache root — and is the only thing that ever fills it, since the
// export bakes into the packaged game's tree instead. So a miss there is work
// to do, not damage to report, and doing it must not touch the manifest the
// package is committed with: the settings the cook reads are authored, never
// inferred.
TEST_F(TexturePackageCookTest, EnginePackageMountCooksAMissingArtifactAndLeavesItsManifestAlone)
{
    if (!IsTextureCookEncoderAvailable()) GTEST_SKIP() << "BC encoder unavailable";
    Meta[kTextureCompressionMetaKey] = "bc7";
    StageSource("eztree");

    ResolvedPackage package;
    // Alias as the fixture's other mounts do: metadata lookups resolve through
    // the project source, which the registry only names from this alias, and
    // the policy under test belongs to the descriptor rather than the alias.
    package.Alias = "project";
    package.Priority = 25;
    package.SourceKind = PackageSourceKind::Engine;
    package.RootDir = MountRoot;
    package.AssetsDir = MountRoot / "Assets";
    package.AuthoringRootDir = MountRoot;
    ASSERT_TRUE(Manager.RegisterSource(MakeEnginePackageMount(package, Temp.Path() / "host-cache")));
    const DerivedArtifactPolicy policy = Manager.GetRegistry().GetDerivedArtifactPolicy(Id);
    EXPECT_FALSE(policy.InfersTextureImportSettings);
    // Not fatal: the assertions below are what this test is for, and a revoked
    // grant should be reported as the raw upload and the error a user sees.
    EXPECT_TRUE(policy.CooksOnMiss);

    // The cook reads the manifest's authored settings; nothing inferred them.
    AssetMetadata registered{};
    ASSERT_TRUE(Manager.GetRegistry().TryGetAssetMetadata(Id, registered));
    std::string compression;
    ASSERT_TRUE(Manager.GetRegistry().TryGetMetaValue(registered.Path,
                                                      kTextureCompressionMetaKey, compression))
        << "registered at " << registered.Path.Shown();
    EXPECT_EQ(compression, "bc7");

    const fs::path manifest = package.AssetsDir / ".assetmanifest";
    const std::string authored = ReadWholeFile(manifest);
    ASSERT_FALSE(authored.empty());
    const Vector<uint8> sourceBytes = SmallTga();
    const fs::path cookedTextures =
        Temp.Path() / "host-cache" / "Packages" / package.Alias / "Tex";
    const fs::path artifact = cookedTextures /
        TextureCookArtifactName(Id,
                                ComputeTextureCookSourceHash(sourceBytes.data(), sourceBytes.size()),
                                Inputs(Meta), TextureCookOutput::BC7);
    ASSERT_FALSE(fs::exists(artifact));

    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
    ASSERT_EQ(TextureAsset::GetGpuTranscodeTarget(), TextureGpuTranscodeTarget::BC7);
    std::vector<std::string> logLines;
    {
        TestLog::ScopedEngineLogCapture capture(&logLines, Logger::LogLevel::Error);
        Logger::Log::Error("probe: the capture is live");
        auto cooked = LoadInWorkerContext();
        EXPECT_EQ(cooked->GetFormat(), TextureFormat::BC7);
        EXPECT_EQ(cooked->GetMipmapLevels(), 4u);
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "probe: the capture is live"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "packaged texture bake missing"), 0u)
        << TestLog::FirstLineContaining(logLines, "packaged texture bake missing");
    EXPECT_TRUE(fs::exists(artifact))
        << "the host cache holds: " << ListDirectory(cookedTextures);
    EXPECT_EQ(ReadWholeFile(manifest), authored) << "the cook authored the committed manifest";
}

TEST_F(TexturePackageCookTest, NoopRawAndUnknownUsageHaveStableDefaults)
{
    Meta.clear();
    Meta[kTextureMipsMetaKey] = "0";
    StageSource();
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_EQ(Stats.Artifacts, 0u);
    EXPECT_FALSE(fs::exists(MountRoot / "Tex"));
    Mount();
    auto raw = LoadInWorkerContext();
    EXPECT_EQ(raw->GetFormat(), TextureFormat::RGBA8);
    EXPECT_EQ(raw->GetColorSpace(), TextureColorSpace::SRGB);
    std::string value;
    EXPECT_FALSE(Manager.GetRegistry().TryGetMetaValue(MountRoot / "Assets" / "Leaves.tga", kTextureUsageMetaKey, value));
    EXPECT_FALSE(Manager.GetRegistry().TryGetMetaValue(MountRoot / "Assets" / "Leaves.tga", kTextureColorSpaceMetaKey, value));
}

class TexturePackageCoverageTest : public TexturePackageCookTest,
                                   public testing::WithParamInterface<const char*> {};

TEST_P(TexturePackageCoverageTest, StagedCoverageKeepsExactCutoffAndLoadsBakedMipChain)
{
    Cutout = true;
    const float cutoff = std::nextafter(0.538f, 1.0f);
    Meta[kTextureAlphaCoverageMetaKey] = "1";
    Meta[kTextureAlphaCutoffMetaKey] = TextureAlphaCutoffMetaValue(cutoff);
    StageSource(GetParam());
    AssetDatabase::AssetStore_TextJsonl store(nullptr);
    ASSERT_TRUE(store.LoadFromFile(MountRoot / "Assets" / ".assetmanifest", &Error));
    AssetDatabase::AssetRecord staged;
    ASSERT_TRUE(store.TryGetAsset(Id, staged));
    ASSERT_EQ(staged.kv.at(kTextureAlphaCoverageMetaKey), "1");
    ASSERT_EQ(staged.kv.at(kTextureAlphaCutoffMetaKey), Meta.at(kTextureAlphaCutoffMetaKey));
    const auto inputs = Inputs(staged.kv);
    ASSERT_TRUE(inputs.Settings.PreserveAlphaCoverage);
    EXPECT_EQ(std::bit_cast<uint32>(inputs.Settings.AlphaCoverageCutoff), std::bit_cast<uint32>(cutoff));
    auto ordinaryInputs = inputs;
    ordinaryInputs.Settings.PreserveAlphaCoverage = false;
    const auto source = SmallTga(80, Cutout);
    const auto sourceHash = ComputeTextureCookSourceHash(source.data(), source.size());
    const auto ordinaryName = TextureCookArtifactName(Id, sourceHash, ordinaryInputs, TextureCookOutput::Uncompressed);
    ASSERT_TRUE(Bake()) << Error;
    const auto artifact = Artifact(TextureCookOutput::Uncompressed);
    EXPECT_NE(artifact.filename().string(), ordinaryName);
    ByteBuffer baked;
    ASSERT_TRUE(ReadFileBytesShared(artifact, baked));
    const auto modified = fs::last_write_time(artifact);
    Mount();
    auto loaded = LoadInWorkerContext();
    // 19 x 13 with coverage kept ends at 9 x 6, its last level of 16 texels or more.
    ASSERT_EQ(loaded->GetMipmapLevels(), 2u);
    TextureAsset expected(GUID::Null(), "expected.ktx2");
    ASSERT_TRUE(expected.LoadFromData(baked));
    ASSERT_EQ(loaded->GetDataSize(), expected.GetDataSize());
    EXPECT_EQ(std::memcmp(loaded->GetPixelData(), expected.GetPixelData(), expected.GetDataSize()), 0);
    EXPECT_EQ(fs::last_write_time(artifact), modified); // packaged loading never rewrites the bake
    EXPECT_FALSE(fs::exists(MountRoot / "Tex" / ordinaryName));

    // The uncompressed bake really applied coverage: compare against an ordinary
    // mip chain of the same pixels, independently loaded from its container. The
    // ordinary chain goes on to 1 x 1; level 1 is the one level coverage corrects.
    std::vector<uint8> ordinaryBytes;
    ASSERT_TRUE(CookTexture(source.data(), source.size(), "fixture.tga", ".tga", ordinaryInputs,
                           TextureCookOutput::Uncompressed, ordinaryBytes, Error));
    TextureAsset ordinary(GUID::Null(), "ordinary.ktx2");
    ASSERT_TRUE(ordinary.LoadFromData(Vector<uint8>(ordinaryBytes.begin(), ordinaryBytes.end())));
    ASSERT_EQ(ordinary.GetMipmapLevels(), 5u);
    const auto& keptLevel = loaded->GetMipChain()[1];
    const auto& ordinaryLevel = ordinary.GetMipChain()[1];
    ASSERT_EQ(keptLevel.Size, ordinaryLevel.Size);
    EXPECT_NE(std::memcmp(loaded->GetPixelData() + keptLevel.Offset, ordinary.GetPixelData() + ordinaryLevel.Offset,
                          ordinaryLevel.Size), 0);
}

INSTANTIATE_TEST_SUITE_P(ProjectAndPackage, TexturePackageCoverageTest,
                        testing::Values("project", "art"));

TEST_F(TexturePackageCookTest, CoveredBc7LoadsWithoutRuntimeEncodingOnlyWhereTheDeviceSamplesBc)
{
    if (!IsTextureCookEncoderAvailable()) GTEST_SKIP() << "BC encoder unavailable";
    Cutout = true;
    Meta[kTextureCompressionMetaKey] = "bc7";
    Meta[kTextureAlphaCoverageMetaKey] = "1";
    Meta[kTextureAlphaCutoffMetaKey] = ".538";
    StageSource("art");
    ASSERT_TRUE(Bake()) << Error;
    ASSERT_EQ(Stats.Artifacts, 1u);
    Mount();
    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
    auto texture = LoadInWorkerContext();
    EXPECT_EQ(texture->GetFormat(), TextureFormat::BC7);
    EXPECT_EQ(texture->GetMipmapLevels(), 2u);

    std::vector<std::string> logLines;
    {
        TestLog::ScopedEngineLogCapture capture(&logLines);
        TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::RGBA32);
        AssetManager::ScopedThreadAssetManager context(&Manager);
        TextureAsset upload(Id, MountRoot / "Assets" / "Leaves.tga");
        EXPECT_FALSE(upload.Load());
        EXPECT_EQ(upload.GetState(), AssetState::Failed);
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "cannot sample block-compressed textures"), 1u);
}

// A package exported where a BC encoder exists ships a colour texture once, as
// BC7. On a Mac the texture service publishes the Metal device's BC support at
// init, and the game reads and uploads that artifact.
TEST_F(TexturePackageCookTest, MetalDeviceAdoptsTheShippedBc7Artifact)
{
#if !defined(GE_HAVE_KTX)
    GTEST_SKIP() << "libktx unavailable";
#else
    auto device = CreateHeadlessMetalDevice();
    if (!device)
        GTEST_SKIP() << "Metal backend unavailable";
    Engine::Renderer::MaterialRegistry materials;
    Engine::Renderer::TextureService textures;
    const TextureServiceShutdown shutdown{textures, *device};
    ASSERT_TRUE(textures.Initialize(device.get(), materials,
                                    Rendering::RendererProfile::FromCapabilities(device->GetCapabilities())));
    EXPECT_EQ(TextureAsset::GetGpuTranscodeTarget(), TextureGpuTranscodeTarget::BC7);

    // A host with the BC encoder bakes the BC7 artifact; a host without it bakes uncompressed
    // pixels. The test writes a known BC7 payload as the BC7 artifact and records it in the
    // staged manifest, as an export records it, so the load must read those bytes.
    Meta[kTextureCompressionMetaKey] = "bc7";
    StageSource();
    ASSERT_TRUE(Bake()) << Error;
    const TextureCookOutput baked =
        IsTextureCookEncoderAvailable() ? TextureCookOutput::BC7 : TextureCookOutput::Uncompressed;
    ASSERT_TRUE(fs::exists(Artifact(baked))) << ListDirectory(MountRoot / "Tex");
    const Vector<uint8> bc7 = HandWrittenBc7Ktx2();
    ASSERT_FALSE(bc7.empty());
    WriteBytes(Artifact(TextureCookOutput::BC7), bc7);
    const fs::path manifest = MountRoot / "Assets" / ".assetmanifest";
    AssetDatabase::AssetStore_TextJsonl store(nullptr);
    ASSERT_TRUE(store.LoadFromFile(manifest, &Error)) << Error;
    ASSERT_TRUE(store.SetKeyValue(Id, kTexturePackagedMetaKey,
                                  Artifact(TextureCookOutput::BC7).filename().string(), &Error)) << Error;
    ASSERT_TRUE(store.SaveToFile(manifest, &Error)) << Error;
    Mount();

    auto texture = LoadInWorkerContext();
    EXPECT_EQ(texture->GetFormat(), TextureFormat::BC7);
    ASSERT_EQ(texture->GetMipmapLevels(), 4u);
    ASSERT_EQ(texture->GetMipChain()[0].Size, 64u);
    EXPECT_EQ(texture->GetPixelData()[texture->GetMipChain()[0].Offset], 1u);
    EXPECT_EQ(texture->GetPixelData()[texture->GetMipChain()[3].Offset], 4u);
#endif
}

TEST_F(TexturePackageCookTest, InvalidStagedCoverageFailsBakeAndLoadWithoutRawFallback)
{
    Meta[kTextureAlphaCoverageMetaKey] = "1";
    Meta[kTextureAlphaCutoffMetaKey] = "nan";
    StageSource();
    EXPECT_FALSE(Bake());
    EXPECT_NE(Error.find("Invalid texture import policy"), std::string::npos);
    EXPECT_FALSE(fs::exists(MountRoot / "Tex"));
    Mount();
    AssetManager::ScopedThreadAssetManager context(&Manager);
    TextureAsset file(Id, MountRoot / "Assets" / "Leaves.tga");
    EXPECT_FALSE(file.Load());
    TextureAsset memory(Id, MountRoot / "Assets" / "Leaves.tga");
    EXPECT_FALSE(memory.LoadFromData(SmallTga()));
    EXPECT_FALSE(fs::exists(MountRoot / "Tex"));
}

TEST_F(TexturePackageCookTest, PackagedArtifactPathMatchesOwningMountCacheRoot)
{
    StageSource("art");
    ASSERT_TRUE(Bake()) << Error;
    auto mount = MakePackageMount("project", MountRoot / "Assets");
    ASSERT_TRUE(Manager.RegisterSource(mount));
    EXPECT_EQ(Manager.GetRegistry().TryGetCacheRoot(Id), MountRoot);
    EXPECT_EQ(Manager.GetRegistry().TryGetCacheRoot(MountRoot / "Assets" / "Leaves.tga"), MountRoot);
    auto texture = LoadInWorkerContext();
    EXPECT_EQ(texture->GetMipmapLevels(), 4u);
}

TEST_F(TexturePackageCookTest, DisabledCookingDoesNotRedirectExplicitCacheRoot)
{
    auto mount = MakePackageMount("project", MountRoot / "Assets");
    const auto derivedRoot = Temp.Path() / "authoring-cache";
    mount.CacheRoot = derivedRoot / "AssetDatabase";
    ASSERT_TRUE(Manager.RegisterSource(mount));
    EXPECT_FALSE(Manager.GetRegistry().GetDerivedArtifactPolicy(Id).CooksOnMiss);
    EXPECT_EQ(Manager.GetRegistry().TryGetCacheRoot(Id), derivedRoot);
    EXPECT_EQ(Manager.GetRegistry().TryGetCacheRoot(MountRoot / "Assets" / "Leaves.tga"), derivedRoot);
}

TEST_F(TexturePackageCookTest, HdrBytesUnderLdrExtensionUseSameClassificationInFileMemoryAndBake)
{
    const std::string header = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 1 +X 1\n";
    Vector<uint8> source(header.begin(), header.end());
    source.insert(source.end(), {128, 64, 32, 131});
    const auto path = MountRoot / "Assets" / "Leaves.tga";
    WriteBytes(path, source);
    Mount();
    AssetManager::ScopedThreadAssetManager context(&Manager);
    TextureAsset file(Id, path), memory(Id, path);
    ASSERT_TRUE(file.Load());
    ASSERT_TRUE(memory.LoadFromData(source));
    EXPECT_EQ(file.GetFormat(), TextureFormat::RGB8);
    EXPECT_EQ(memory.GetFormat(), file.GetFormat());
    EXPECT_EQ(memory.GetColorSpace(), file.GetColorSpace());
    ASSERT_EQ(memory.GetDataSize(), file.GetDataSize());
    EXPECT_EQ(std::memcmp(memory.GetPixelData(), file.GetPixelData(), file.GetDataSize()), 0);
    ASSERT_TRUE(Bake()) << Error;
    ASSERT_TRUE(Manager.BeginUnregisterSource("project"));
    Mount(); // A Player mounts the finished manifest after export.
    TextureAsset baked(Id, path);
    ASSERT_TRUE(baked.Load());
    EXPECT_EQ(baked.GetFormat(), TextureFormat::RGBA8);
    EXPECT_EQ(baked.GetColorSpace(), file.GetColorSpace());
    EXPECT_EQ(std::memcmp(baked.GetPixelData(), file.GetPixelData(), 3), 0);
}

TEST_F(TexturePackageCookTest, MissingOrCorruptHdrBakePreservesFloatRangeForFileAndMemoryLoads)
{
    const std::string header = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 1 +X 1\n";
    Vector<uint8> source(header.begin(), header.end());
    source.insert(source.end(), {128, 64, 32, 131}); // RGB = 4, 2, 1
    const auto path = MountRoot / "Assets" / "Light.hdr";
    WriteBytes(path, source);
    AssetDatabase::AssetRecord record;
    record.guid = Id; record.type = AssetType::Texture; record.path = "Light.hdr";
    AssetDatabase::AssetStore_TextJsonl store(nullptr);
    ASSERT_TRUE(store.UpsertAsset(record, &Error));
    ASSERT_TRUE(store.SaveToFile(MountRoot / "Assets" / ".assetmanifest", &Error));
    Mount();
    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
    AssetManager::ScopedThreadAssetManager context(&Manager);
    TextureCookInputs inputs;
    ASSERT_TRUE(ResolveTextureCookInputs(".hdr", [](const char*, std::string&) { return false; }, inputs, Error));
    const auto sourceHash = ComputeTextureCookSourceHash(source.data(), source.size());
    const auto compressed = MountRoot / "Tex" / TextureCookArtifactName(Id, sourceHash, inputs, TextureCookOutput::BC6H);
    const auto uncompressed = MountRoot / "Tex" / TextureCookArtifactName(Id, sourceHash, inputs, TextureCookOutput::Uncompressed);
    for (bool corrupt : {false, true})
    {
        SCOPED_TRACE(corrupt);
        if (corrupt)
        {
            WriteBytes(compressed, {1, 2, 3});
            WriteBytes(uncompressed, {1, 2, 3});
        }
        for (bool fromMemory : {false, true})
        {
            SCOPED_TRACE(fromMemory);
            TextureAsset texture(Id, path);
            ASSERT_TRUE(fromMemory ? texture.LoadFromData(source) : texture.Load());
            EXPECT_EQ(texture.GetFormat(), TextureFormat::RGB32F);
            EXPECT_EQ(texture.GetColorSpace(), TextureColorSpace::Linear);
            ASSERT_EQ(texture.GetDataSize(), 3u * sizeof(float));
            float pixels[3];
            std::memcpy(pixels, texture.GetPixelData(), sizeof(pixels));
            EXPECT_FLOAT_EQ(pixels[0], 4.0f);
            EXPECT_FLOAT_EQ(pixels[1], 2.0f);
            EXPECT_FLOAT_EQ(pixels[2], 1.0f);
            if (corrupt)
            {
                EXPECT_EQ(fs::file_size(compressed), 3u);
                EXPECT_EQ(fs::file_size(uncompressed), 3u);
            }
            else
                EXPECT_FALSE(fs::exists(MountRoot / "Tex"));
        }
    }
}

} // namespace

TEST_F(TexturePackageCookTest, SourceFreePackageKeepsImplicitExplicitAndReferrerPaths)
{
    StageSource("art");
    ASSERT_TRUE(Bake()) << Error;
    ASSERT_FALSE(fs::exists(MountRoot / "Assets" / "Leaves.tga"));
    ASSERT_TRUE(Manager.RegisterSource(MakePackageMount("art", MountRoot / "Assets")));
    EXPECT_EQ(Manager.ResolveAssetGuid("Leaves.tga"), Id);
    EXPECT_EQ(Manager.ResolveAssetGuid("art:Leaves.tga"), Id);
    // A project file has higher implicit priority; references authored in art still prefer art.
    const auto projectRoot = Temp.Path() / "Project" / "Assets";
    WriteBytes(projectRoot / "Leaves.tga", SmallTga(90));
    AssetDatabase::AssetStore_TextJsonl projectStore(nullptr);
    AssetDatabase::AssetRecord projectRecord;
    projectRecord.guid = GUID::Derive(Id, "project");
    projectRecord.path = "Leaves.tga";
    projectRecord.type = AssetType::Texture;
    ASSERT_TRUE(projectStore.UpsertAsset(projectRecord, &Error));
    ASSERT_TRUE(projectStore.SaveToFile(projectRoot / ".assetmanifest", &Error));
    ASSERT_TRUE(Manager.RegisterSource(MakePackageMount("project", projectRoot)));
    EXPECT_EQ(Manager.ResolveAssetGuid("Leaves.tga"), projectRecord.guid);
    EXPECT_EQ(Manager.GetRegistry().GetAssetGUID(
        Manager.ResolveAssetPathFromReference("Leaves.tga", MountRoot / "Assets" / "Cold.material")), Id);
    EXPECT_EQ(Manager.GetRegistry().GetAssetGUID(
        Manager.ResolveAssetPathPreferringSource("Leaves.tga", "art", AssetPathKind::AnyEntry)), Id);
    auto future = Manager.LoadAssetAsync(Id);
    ASSERT_EQ(future.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    const auto texture = std::dynamic_pointer_cast<TextureAsset>(future.get());
    ASSERT_NE(texture, nullptr);
    EXPECT_EQ(texture->GetMipmapLevels(), 4u);
}

TEST_F(TexturePackageCookTest, SourceFreeCompressionWithoutMipsShipsOneBc7Level)
{
    if (!IsTextureCookEncoderAvailable()) GTEST_SKIP() << "BC encoder unavailable";
    Meta[kTextureCompressionMetaKey] = "bc7";
    Meta[kTextureMipsMetaKey] = "0";
    StageSource();
    ASSERT_TRUE(Bake()) << Error;
    EXPECT_EQ(Stats.Artifacts, 1u);
    EXPECT_FALSE(fs::exists(MountRoot / "Assets" / "Leaves.tga"));
    Mount();
    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
    auto texture = LoadInWorkerContext();
    EXPECT_EQ(texture->GetFormat(), TextureFormat::BC7);
    EXPECT_EQ(texture->GetMipmapLevels(), 1u);
}

// A damaged payload is refused with the fix named: nothing else of the texture ships,
// and a package never recooks or reads a source.
TEST_F(TexturePackageCookTest, DamagedPayloadIsRefusedWithoutSourceOrRecook)
{
    if (!IsTextureCookEncoderAvailable()) GTEST_SKIP() << "BC encoder unavailable";
    Meta[kTextureCompressionMetaKey] = "bc7";
    StageSource();
    ASSERT_TRUE(Bake()) << Error;
    const auto compressed = Artifact(TextureCookOutput::BC7);
    WriteBytes(compressed, {1, 2, 3});
    Mount();
    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
    std::vector<std::string> logLines;
    {
        TestLog::ScopedEngineLogCapture capture(&logLines);
        AssetManager::ScopedThreadAssetManager context(&Manager);
        TextureAsset texture(Id, MountRoot / "Assets" / "Leaves.tga");
        EXPECT_FALSE(texture.Load());
        EXPECT_EQ(texture.GetState(), AssetState::Failed);
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "rebuild the package"), 1u);
    EXPECT_EQ(fs::file_size(compressed), 3u);
    EXPECT_FALSE(fs::exists(Artifact(TextureCookOutput::Uncompressed)));
    EXPECT_FALSE(fs::exists(MountRoot / "Assets" / "Leaves.tga"));
}

TEST_F(TexturePackageCookTest, PackagedPayloadFilenameCannotEscapeTheMount)
{
    ASSERT_TRUE(Bake()) << Error;
    AssetDatabase::AssetStore_TextJsonl store(nullptr);
    const auto manifest = MountRoot / "Assets" / ".assetmanifest";
    ASSERT_TRUE(store.LoadFromFile(manifest, &Error));
    ASSERT_TRUE(store.SetKeyValue(Id, kTexturePackagedMetaKey, "../outside.ktx2", &Error));
    ASSERT_TRUE(store.SaveToFile(manifest, &Error));
    Mount();
    AssetManager::ScopedThreadAssetManager context(&Manager);
    TextureAsset texture(Id, MountRoot / "Assets" / "Leaves.tga");
    EXPECT_FALSE(texture.Load());
    EXPECT_EQ(texture.GetState(), AssetState::Failed);
}
