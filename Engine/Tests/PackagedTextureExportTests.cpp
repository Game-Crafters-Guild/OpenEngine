#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ModelAsset.h"
#include "Assets/ParserRegistry.h"
#include "Assets/RuntimeHumanoidProfile.h"
#include "Assets/TextureAsset.h"
#include "Assets/TextureCook.h"
#include "Core/ApplicationPaths.h"
#include "Core/Engine.h"
#include "Engine/Build/BuildPipeline.h"
#include "FileSystem/Content/ContentArchive.h"
#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Rendering/Sky/SkyRenderer.h"
#include "Terrain/Heightfield.h"
#include "Types/FlatMap.h"
#include "Types/ByteBuffer.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "../Source/Assets/ModelAssetLoadFbx.h"
#include "EngineLogCapture.h"
#include "ExportWithoutCookedPrograms.h"
#include "ExportWithoutMaterialCook.h"
#include "PackedExportChecks.h"
#include "ScopedShippedContent.h"
#include "SharedShaderCache.h"
#include "TestTempDir.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
namespace fs = std::filesystem;
namespace
{
void WriteFile(const fs::path& path, std::string_view bytes)
{
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary);
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    ASSERT_TRUE(output.good()) << path;
}

std::set<std::string> DirectoryNames(const fs::path& directory)
{
    std::set<std::string> names;
    std::error_code error;
    for (const auto& entry : fs::directory_iterator(directory, error))
        names.insert(entry.path().filename().string());
    return names;
}

constexpr std::string_view kIconSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="16"><rect width="32" height="16" fill="red"/></svg>)";

std::string ImageBytes()
{
    std::string bytes(18, '\0');
    bytes[2] = 2; bytes[12] = 8; bytes[14] = 8; bytes[16] = 32; bytes[17] = 0x28;
    for (int i = 0; i < 64; ++i)
        bytes.append("\xB4\x78\x50\xFF", 4);
    return bytes;
}

// The engine's scene or prefab parser, found before it, that counts the dependency reads of each file.
class DependencyReadCountingParser final : public AssetParser
{
public:
    DependencyReadCountingParser(std::shared_ptr<AssetParser> engineParser, FlatMap<GUID, int>& reads,
                                 std::mutex& readsMutex)
        : m_EngineParser(std::move(engineParser)), m_Reads(reads), m_ReadsMutex(readsMutex)
    {
    }
    AssetType GetAssetType() const override { return m_EngineParser->GetAssetType(); }
    std::vector<std::string> GetSupportedExtensions() const override { return m_EngineParser->GetSupportedExtensions(); }
    bool CanParse(const fs::path& filePath) const override { return m_EngineParser->CanParse(filePath); }
    AssetParseResult Parse(const AssetMetadata& metadata, AssetManager& assetManager) override
    {
        return m_EngineParser->Parse(metadata, assetManager);
    }
    fs::path ResolveReadPath(const AssetMetadata& metadata, const AssetManager& assetManager) const override
    {
        return m_EngineParser->ResolveReadPath(metadata, assetManager);
    }
    AssetLoadStep NextLoadStep(const AssetMetadata& metadata, AssetLoadState& state,
                               const AssetRegistry& registry) const override
    {
        return m_EngineParser->NextLoadStep(metadata, state, registry);
    }
    int GetPriority() const override { return m_EngineParser->GetPriority() + 1; }
    std::string GetName() const override { return m_EngineParser->GetName(); }
    std::string ComputeIdentityHash(const fs::path& filePath, int64_t fileSize) const override
    {
        return m_EngineParser->ComputeIdentityHash(filePath, fileSize);
    }
    bool ExtractDependencies(const GUID& referrerGuid, const AssetMetadata& metadata, DepEdgeSink& sink) const override
    {
        {
            std::lock_guard<std::mutex> lock(m_ReadsMutex);
            if (int* reads = m_Reads.Find(referrerGuid))
                ++*reads;
            else
                m_Reads.InsertOrAssign(referrerGuid, 1);
        }
        return m_EngineParser->ExtractDependencies(referrerGuid, metadata, sink);
    }
    bool CookForPackage(const fs::path& stagedFile, std::string& error) const override
    {
        return m_EngineParser->CookForPackage(stagedFile, error);
    }

private:
    std::shared_ptr<AssetParser> m_EngineParser;
    FlatMap<GUID, int>& m_Reads;
    std::mutex& m_ReadsMutex;
};

class PackagedTextureExportTest : public testing::Test
{
protected:
    void SetUp() override
    {
        // Every project asset ships: the folder is set to Always, as for a game that loads its assets by path.
        WriteFile(Project / "AssetDatabase.assetdb", "{\"format\":\"assetdb\",\"version\":2}\n"
                                                     "{\"folder_rule\":\"\",\"ship\":\"always\"}\n");
        WriteFile(Assets / "Color.tga", ImageBytes());
        WriteFile(Assets / "Unclassified.tga", ImageBytes());
        // A terrain heightmap: no material binds it, and TerrainService opens its source
        // by path for samples deeper than the RGBA8 payload.
        WriteFile(Assets / "Height.tga", ImageBytes());
        // A float terrain stamp mask: no material binds it, and TerrainModifierSystem reads its
        // texels on the CPU (RGB 4, 2, 1 in each of 4x4 texels).
        std::string stamp = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 4 +X 4\n";
        for (int i = 0; i < 16; ++i)
            stamp.append("\x80\x40\x20\x83", 4);
        WriteFile(Assets / "Stamp.hdr", stamp);
        WriteFile(Assets / "Icon.svg", kIconSvg);
        // Opaque mandatory dependencies; this fixture does not render text or retarget a rig.
        WriteFile(Assets / "Fonts/Roboto-Regular.ttf", "TTFDATA");
        WriteFile(Assets / kRuntimeHumanoidProfilePath, "{}");
        // The public prebuilt-runtime route stages this header without launching it.
        std::array<char, 20> elf{};
        elf[0] = 0x7f; elf[1] = 'E'; elf[2] = 'L'; elf[3] = 'F';
        elf[4] = 2; elf[5] = 1; elf[18] = 62;
        WriteFile(Runtime / "Player", {elf.data(), elf.size()});
        Config.WorkspaceDirectory = Project.string();
        Config.AssetDirectory = Assets.string();
        Config.AssetDatabaseFile = (Project / "AssetDatabase.assetdb").string();
        Config.AssetDatabaseCacheDirectory = (Project / ".Cache/AssetDatabase").string();
        ASSERT_NO_FATAL_FAILURE(StartTheProject());
        ASSERT_TRUE(Engine.GetAssetManager().GetRegistry().SetMetaValue(
            Assets / "Color.tga", kTextureUsageMetaKey, "color"));
    }
    void TearDown() override
    {
        TextureAsset::SetGpuTranscodeTarget(PreviousTarget);
        Engine.Shutdown();
        // The engine's shutdown keeps the export's Content.gepak mounted and open; the temporary folder goes after.
        FileSystem::MountContent({});
        TestUtils::ShareCookedPrograms(Project / ".Build/MaterialVariantCook");
        fs::current_path(PreviousDirectory);
    }
    // Starts the engine on the project.
    void StartTheProject()
    {
        ASSERT_TRUE(Engine.Initialize(Config));
        TestUtils::UseSharedShaderCache();
        Engine.GetAssetManager().WaitForStartupScan();
    }
    // The paths under the export's content root that its Content.gepak holds.
    std::set<std::string> PackedFiles() const
    {
        std::string error;
        const auto archive = FileSystem::ContentArchive::Open(Output / FileSystem::kContentArchiveFileName, error);
        EXPECT_TRUE(archive.has_value()) << error;
        if (!archive)
            return {};
        const std::vector<std::string> paths = archive->Paths();
        return {paths.begin(), paths.end()};
    }
    // Starts the engine on the export as its Player starts: the content root is the Linux executable's folder, so the
    // start mounts the export's Content.gepak. The user data is the test's own.
    void StartTheExportedGame()
    {
        Engine.Shutdown();
        ApplicationConfig runtime;
        runtime.WorkspaceDirectory = Output.string();
        runtime.AssetDirectory = (Output / "Assets").string();
        runtime.ContentDirectory = Output;
        runtime.AssetDatabaseFile = (Temporary.Path() / "RuntimeUserData/AssetDatabase.assetdb").string();
        runtime.AssetDatabaseCacheDirectory = (Temporary.Path() / "RuntimeUserData/.Cache/AssetDatabase").string();
        ASSERT_TRUE(Engine.Initialize(runtime));
    }
    // Mounts the project again with two more heightmaps. The scene's entity, the scene's prefab override and
    // the placed prefab's own entity each name a terrain heightmap that carries a usage, beside a layer texture.
    void RemountAndWriteTerrainScene()
    {
        Engine.Shutdown();
        WriteFile(Assets / "Ridge.tga", ImageBytes());
        WriteFile(Assets / "Peak.tga", ImageBytes());
        ASSERT_TRUE(fs::exists(Config.AssetDatabaseFile));
        ASSERT_NO_FATAL_FAILURE(StartTheProject());
        AssetRegistry& registry = Engine.GetAssetManager().GetRegistry();
        const GUID height = registry.GetAssetGUID(Assets / "Height.tga");
        const GUID color = registry.GetAssetGUID(Assets / "Color.tga");
        const GUID ridge = registry.GetAssetGUID(Assets / "Ridge.tga");
        ASSERT_FALSE(height.IsNull());
        ASSERT_FALSE(color.IsNull());
        ASSERT_FALSE(ridge.IsNull());
        const GUID peak = registry.GetAssetGUID(Assets / "Peak.tga");
        ASSERT_FALSE(peak.IsNull());
        ASSERT_TRUE(registry.SetMetaValue(Assets / "Height.tga", kTextureUsageMetaKey, "packed"));
        ASSERT_TRUE(registry.SetMetaValue(Assets / "Ridge.tga", kTextureUsageMetaKey, "packed"));
        ASSERT_TRUE(registry.SetMetaValue(Assets / "Peak.tga", kTextureUsageMetaKey, "packed"));
        WriteFile(Assets / "Prefabs/Hill.prefab", "[prefab name=\"Hill\" version=1]\n[entity id=\"root\"]\n"
                                                  "Name.value = \"Hill\"\n[entity id=\"lid\" parent=\"root\"]\n"
                                                  "Terrain.terrainAsset = \"" + peak.ToString() + "\"\n");
        ASSERT_TRUE(registry.RegisterAsset(Assets / "Prefabs/Hill.prefab"));
        const fs::path scene = Assets / "Scenes/Field.scene";
        WriteFile(scene, "[scene name=\"Field\" version=1]\n"
                         "[resource id=\"hill_prefab\" path=\"Prefabs/Hill.prefab\"]\n\n[entity id=\"e_ground\"]\n"
                         "Terrain.terrainAsset = \"" + height.ToString() + "\"\n"
                         "Terrain.layerAlbedo0 = \"" + color.ToString() + "\"\n\n"
                         "[prefab id=\"hill\" source=\"hill_prefab\"]\n"
                         "lid/Terrain.terrainAsset = \"" + ridge.ToString() + "\"\n");
        ASSERT_TRUE(registry.RegisterAsset(scene));
        TerrainScene = registry.GetAssetGUID(scene);
        ASSERT_FALSE(TerrainScene.IsNull());
        ASSERT_FALSE(registry.RefreshDependencies(TerrainScene).empty()) << "the scene names no asset";
    }
    // Exports the terrain scene with `pipeline`: the three heightmap sources ship, and the layer texture ships its
    // payload only.
    void ExpectTheTerrainExportShipsItsHeightmapSources(BuildPipeline& pipeline)
    {
        BuildSettings build;
        build.platformName = "Linux";
        build.projectRoot = Project;
        build.prebuiltPlayerDirectory = Runtime;
        build.outputDirectory = Output;
        build.compileScripts = false;
        build.buildConfiguration = "Release";
        build.playerConfig.gameName = "TextureExportProbe";
        build.scenes = {"Scenes/Field.scene"};
        BuildProgress progress;
        ASSERT_TRUE(pipeline.Execute(build, [&progress](const BuildProgress& current) { progress = current; }))
            << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);
        ASSERT_TRUE(PackedFiles().contains("Assets/Scenes/Field.scene")) << "the scene did not ship";
        EXPECT_TRUE(TestUtils::ShipsPackedOnly(Output, "Assets/Height.tga", ImageBytes()))
            << "the terrain heightmap's source did not ship";
        EXPECT_TRUE(TestUtils::ShipsPackedOnly(Output, "Assets/Ridge.tga", ImageBytes()))
            << "the prefab override's heightmap source did not ship";
        EXPECT_TRUE(TestUtils::ShipsPackedOnly(Output, "Assets/Peak.tga", ImageBytes()))
            << "the placed prefab's heightmap source did not ship";
        EXPECT_TRUE(TestUtils::ShipsNowhere(Output, "Assets/Color.tga"))
            << "a layer texture's source shipped beside its payload";
        const std::optional<std::vector<uint8_t>> heightBytes = TestUtils::PackedFileBytes(Output, "Assets/Height.tga");
        ASSERT_TRUE(heightBytes.has_value());
        Terrain::HeightfieldData heightfield;
        EXPECT_TRUE(heightfield.LoadFromPNG16(*heightBytes, Output / "Assets/Height.tga"));
    }
    TestUtils::ScopedTempDir Temporary{TestUtils::MakeUniqueTempDirectory("packaged_texture_export")};
    const fs::path PreviousDirectory = fs::current_path();
    const fs::path Project = Temporary.Path() / "Project";
    const fs::path Assets = Project / "Assets";
    const fs::path Runtime = Temporary.Path() / "Runtime";
    const fs::path Output = Temporary.Path() / "Export";
    const TextureGpuTranscodeTarget PreviousTarget = TextureAsset::GetGpuTranscodeTarget();
    ApplicationConfig Config;
    EngineCore Engine;
    GUID TerrainScene;
};
} // namespace

// The only test of this file that proves that an export packs its cooked programs.
TEST_F(PackagedTextureExportTest, ShipsCookedTexturesAndKeepsOnlySourcesAPathReaderOpens)
{
    const GUID color = Engine.GetAssetManager().GetRegistry().GetAssetGUID(Assets / "Color.tga");
    const GUID unclassified = Engine.GetAssetManager().GetRegistry().GetAssetGUID(Assets / "Unclassified.tga");
    ASSERT_FALSE(color.IsNull());
    ASSERT_FALSE(unclassified.IsNull());
    BuildSettings build;
    build.platformName = "Linux";
    build.projectRoot = Project;
    build.prebuiltPlayerDirectory = Runtime;
    build.outputDirectory = Output;
    build.compileScripts = false;
    build.buildConfiguration = "Release";
    build.playerConfig.gameName = "TextureExportProbe";
    BuildPipeline pipeline(nullptr);
    BuildProgress progress;
    ASSERT_TRUE(pipeline.Execute(build, [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);
    EXPECT_TRUE(TestUtils::ShipsNowhere(Output, "Assets/Color.tga"));
    // Unclassified textures ship their sources in Content.gepak beside their payloads.
    EXPECT_TRUE(TestUtils::ShipsPackedOnly(Output, "Assets/Unclassified.tga", ImageBytes()));
    EXPECT_TRUE(TestUtils::ShipsPackedOnly(Output, "Assets/Height.tga", ImageBytes()));
    EXPECT_TRUE(TestUtils::ShipsPackedOnly(Output, "Assets/Icon.svg", kIconSvg));
    // A font ships in Content.gepak only. The game reads it from there when it starts.
    EXPECT_TRUE(PackedFiles().contains("Assets/Fonts/Roboto-Regular.ttf"))
        << "the font is not in Content.gepak: the game does not find it at run time";
    EXPECT_FALSE(fs::exists(Output / "Assets/Fonts/Roboto-Regular.ttf")) << "the font also ships as a loose file";
    // One payload per texture in Content.gepak (BC7 for the colour texture and BC6H for the HDR stamp where
    // the encoder exists, RGBA8 for the two LDR textures no material classifies), and each one also
    // lands in the project's cache.
    std::set<std::string> cooked;
    for (const std::string& file : PackedFiles())
        if (fs::path(file).extension() == ".ktx2")
            cooked.insert(fs::path(file).filename().string());
    EXPECT_EQ(cooked.size(), 4u);
    EXPECT_TRUE(TestUtils::PacksTheCookedPrograms(Output, Project / ".Build/MaterialVariantCook"));
    const fs::path projectCache = Project / ".Cache/Tex";
    for (const auto& name : cooked)
        EXPECT_TRUE(fs::exists(projectCache / name)) << name << " is not in the project cache";

    // The editor's next load of the colour texture adopts the export's artifact: the cook
    // would publish a file under another name and sweep this one.
    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
    const auto cacheBefore = DirectoryNames(projectCache);
    {
        auto future = Engine.GetAssetManager().LoadAssetAsync(color);
        ASSERT_EQ(future.wait_for(std::chrono::seconds(10)), std::future_status::ready);
        const auto texture = std::dynamic_pointer_cast<TextureAsset>(future.get());
        ASSERT_NE(texture, nullptr);
        EXPECT_EQ(texture->GetFormat(), IsTextureCookEncoderAvailable() ? TextureFormat::BC7 : TextureFormat::RGBA8);
    }
    EXPECT_EQ(DirectoryNames(projectCache), cacheBefore);

    // Exercise the same logical paths and GUIDs through both Player load paths, with the export's content mounted.
    ASSERT_NO_FATAL_FAILURE(StartTheExportedGame());
    for (const bool asynchronous : {false, true})
    {
        SCOPED_TRACE(asynchronous ? "read queue" : "synchronous");
        AssetManager player;
        ASSERT_TRUE(player.Initialize(Output / "Assets", asynchronous ? Engine.GetFileReadQueue() : nullptr,
            Temporary.Path() / "UserData/AssetDatabase.assetdb", Temporary.Path() / "UserData/.Cache/AssetDatabase"));
        EXPECT_EQ(player.ResolveAssetGuid("Color.tga"), color);
        EXPECT_EQ(player.ResolveAssetGuid("Unclassified.tga"), unclassified);
        auto future = player.LoadAssetAsync(color);
        ASSERT_EQ(future.wait_for(std::chrono::seconds(10)), std::future_status::ready);
        const auto texture = std::dynamic_pointer_cast<TextureAsset>(future.get());
        ASSERT_NE(texture, nullptr);
        EXPECT_EQ(texture->GetWidth(), 8u);
        EXPECT_EQ(texture->GetMipmapLevels(), 4u);
        EXPECT_EQ(texture->GetFormat(), IsTextureCookEncoderAvailable() ? TextureFormat::BC7 : TextureFormat::RGBA8);
        auto uncompressedFuture = player.LoadAssetAsync(unclassified);
        ASSERT_EQ(uncompressedFuture.wait_for(std::chrono::seconds(10)), std::future_status::ready);
        const auto uncompressed = std::dynamic_pointer_cast<TextureAsset>(uncompressedFuture.get());
        ASSERT_NE(uncompressed, nullptr);
        EXPECT_EQ(uncompressed->GetFormat(), TextureFormat::RGBA8);
        player.Shutdown();
    }

    // A direct CPU reader uses the owning engine outside an async load.
    // The heightmap reads the way TerrainService::ResolveHeightmapAsset does: the registered
    // path, decoded with 16-bit precision.
    AssetMetadata heightmap{};
    ASSERT_TRUE(Engine.GetAssetManager().GetRegistry().TryGetAssetMetadata(
        Engine.GetAssetManager().GetRegistry().GetAssetGUID(Output / "Assets/Height.tga"), heightmap));
    ByteBuffer heightBytes;
    ASSERT_TRUE(ReadFileBytesShared(heightmap.Path, heightBytes)) << heightmap.Path.Shown();
    Terrain::HeightfieldData heightfield;
    EXPECT_TRUE(heightfield.LoadFromPNG16({heightBytes.Data(), heightBytes.Size()}, heightmap.Path))
        << heightmap.Path.Shown();
    // A CPU reader of the BC7 payload reads its RGBA8 decode, every level.
    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
    TextureAsset cpu(color, Output / "Assets/Color.tga");
    ASSERT_TRUE(cpu.Load());
    EXPECT_EQ(cpu.GetFormat(), TextureFormat::RGBA8);
    EXPECT_EQ(cpu.GetMipmapLevels(), 4u);
    ASSERT_EQ(cpu.GetMipChain().size(), 4u);
    EXPECT_EQ(cpu.GetMipChain()[3].Size, 4u);
    ASSERT_NE(cpu.GetPixelData(), nullptr);
    EXPECT_NEAR(cpu.GetPixelData()[0], 80, 2);
    EXPECT_NEAR(cpu.GetPixelData()[2], 180, 2);
}

// A project texture at the path where the sky opens the engine's moon picture by name is cooked, and the cook
// removes its staged source. The exported game's Content.gepak must still hold the engine's moon picture at that path.
TEST_F(PackagedTextureExportTest, AProjectTextureAtTheMoonPathLeavesTheMoonWhereTheSkyReadsIt)
{
    const fs::path engineMoon = ApplicationPaths::GetInstallAssetsRoot() / Rendering::kSkyMoonFullTextureRelativePath;
    const fs::path projectMoon = Assets / Rendering::kSkyMoonFullTextureRelativePath;
    fs::create_directories(projectMoon.parent_path());
    ASSERT_TRUE(fs::copy_file(engineMoon, projectMoon)) << engineMoon;
    AssetRegistry& registry = Engine.GetAssetManager().GetRegistry();
    ASSERT_TRUE(registry.RegisterAsset(projectMoon));
    ASSERT_TRUE(registry.SetMetaValue(projectMoon, kTextureUsageMetaKey, "color"));
    BuildSettings build;
    build.platformName = "Linux";
    build.projectRoot = Project;
    build.prebuiltPlayerDirectory = Runtime;
    build.outputDirectory = Output;
    build.compileScripts = false;
    build.buildConfiguration = "Release";
    build.playerConfig.gameName = "TextureExportProbe";
    TestUtils::ExportWithoutMaterialCook pipeline;
    BuildProgress progress;
    ASSERT_TRUE(pipeline.Execute(build, [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);
    std::ifstream engineMoonFile(engineMoon, std::ios::binary);
    const std::string engineMoonBytes{std::istreambuf_iterator<char>(engineMoonFile), std::istreambuf_iterator<char>()};
    ASSERT_FALSE(engineMoonBytes.empty()) << engineMoon;
    EXPECT_TRUE(TestUtils::ShipsPackedOnly(Output, std::string("Assets/") + Rendering::kSkyMoonFullTextureRelativePath,
                                           engineMoonBytes))
        << "the texture cook removed the moon picture the sky opens by name";
}

// The engine gives its asset manager its own file read queue, so engine loads run on the job
// system of that queue and not on the thread that asks for them.
TEST_F(PackagedTextureExportTest, TheEngineBuildsItsAssetManagerWithItsFileReadQueue)
{
    FileSystem::FileReadQueue* readQueue = Engine.GetFileReadQueue();
    ASSERT_NE(readQueue, nullptr);
    ASSERT_TRUE(Engine.GetAssetManager().HasJobSystem());
    EXPECT_EQ(&Engine.GetAssetManager().GetJobSystem(), &readQueue->Pool());
}

TEST_F(PackagedTextureExportTest, TemplateSymbolsFollowTheRequestedBuildConfiguration)
{
    WriteFile(Runtime / "Player.pdb", "symbols");
    WriteFile(Runtime / "lib/Engine.debug", "symbols");
    WriteFile(Runtime / "lib/Engine.dwp", "symbols");
    WriteFile(Runtime / ".debug/build-id", "symbols");
    WriteFile(Runtime / "lib/libEngine.so", "runtime");
    WriteFile(Runtime / "Assets/stale.tga", "old game content");
    for (const char* configuration : {"Release", "MinSizeRel", "Debug", "RelWithDebInfo"})
    {
        SCOPED_TRACE(configuration);
        BuildSettings build;
        build.platformName = "Linux";
        build.projectRoot = Project;
        build.prebuiltPlayerDirectory = Runtime;
        build.outputDirectory = Output;
        build.compileScripts = false;
        build.buildConfiguration = configuration;
        build.playerConfig.gameName = "TextureExportProbe";
        TestUtils::ExportWithoutMaterialCook pipeline;
        BuildProgress progress;
        ASSERT_TRUE(pipeline.Execute(build, [&progress](const BuildProgress& current) { progress = current; }))
            << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);
        const bool symbols = std::string_view(configuration) == "Debug" || std::string_view(configuration) == "RelWithDebInfo";
        EXPECT_EQ(fs::exists(Output / "Player.pdb"), symbols);
        EXPECT_EQ(fs::exists(Output / "lib/Engine.debug"), symbols);
        EXPECT_EQ(fs::exists(Output / "lib/Engine.dwp"), symbols);
        EXPECT_EQ(fs::exists(Output / ".debug/build-id"), symbols);
        EXPECT_TRUE(fs::exists(Output / "lib/libEngine.so"));
        EXPECT_FALSE(fs::exists(Output / "Assets/stale.tga"));
    }
}

// A packaged HDR texture a CPU reader opens (TerrainModifierSystem's float stamp mask) ships as
// BC6H only, and the reader gets its float decode: the source is not shipped beside it.
TEST_F(PackagedTextureExportTest, ACpuReaderOfAPackagedHdrTextureReadsItsFloatDecode)
{
    BuildSettings build;
    build.platformName = "Linux";
    build.projectRoot = Project;
    build.prebuiltPlayerDirectory = Runtime;
    build.outputDirectory = Output;
    build.compileScripts = false;
    build.buildConfiguration = "Release";
    build.playerConfig.gameName = "TextureExportProbe";
    TestUtils::ExportWithoutMaterialCook pipeline;
    BuildProgress progress;
    ASSERT_TRUE(pipeline.Execute(build, [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);
    EXPECT_TRUE(TestUtils::ShipsNowhere(Output, "Assets/Stamp.hdr"));

    ASSERT_NO_FATAL_FAILURE(StartTheExportedGame());
    const GUID stamp = Engine.GetAssetManager().GetRegistry().GetAssetGUID(Output / "Assets/Stamp.hdr");
    ASSERT_FALSE(stamp.IsNull());
    TextureAsset cpu(stamp, Output / "Assets/Stamp.hdr");
    ASSERT_TRUE(cpu.Load()) << "the packaged HDR texture's CPU read was refused";
    ASSERT_EQ(cpu.GetFormat(), TextureFormat::RGBA32F);
    ASSERT_EQ(cpu.GetWidth(), 4u);
    ASSERT_GE(cpu.GetDataSize(), 4u * sizeof(float));
    float texel[4];
    std::memcpy(texel, cpu.GetPixelData(), sizeof(texel));
    // BC6H keeps a half-float mantissa: well within 1 % here.
    EXPECT_NEAR(texel[0], 4.0f, 0.04f);
    EXPECT_NEAR(texel[1], 2.0f, 0.02f);
    EXPECT_NEAR(texel[2], 1.0f, 0.01f);
}

// The project cache is a convenience: a cache folder the export cannot create (here a file is
// in its place) costs the editor a cook, not the export.
TEST_F(PackagedTextureExportTest, AProjectCacheThatCannotBeWrittenDoesNotFailTheExport)
{
    std::error_code error;
    fs::remove_all(Project / ".Cache/Tex", error);
    WriteFile(Project / ".Cache/Tex", "not a directory");
    BuildSettings build;
    build.platformName = "Linux";
    build.projectRoot = Project;
    build.prebuiltPlayerDirectory = Runtime;
    build.outputDirectory = Output;
    build.compileScripts = false;
    build.buildConfiguration = "Release";
    build.playerConfig.gameName = "TextureExportProbe";
    TestUtils::ExportWithoutMaterialCook pipeline;
    BuildProgress progress;
    EXPECT_TRUE(pipeline.Execute(build, [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);
    EXPECT_TRUE(TestUtils::ShipsNowhere(Output, "Assets/Color.tga")) << "the export did not stage its cooked textures";
}

// Publishing a cooked texture into the project cache removes that texture's artifacts of an older
// source there, in every output (an editor that adopts the export's artifact never cooks it, so
// never sweeps them); another texture's files stay.
TEST_F(PackagedTextureExportTest, PublishingIntoTheProjectCacheRemovesTheTexturesOlderArtifacts)
{
    const GUID color = Engine.GetAssetManager().GetRegistry().GetAssetGUID(Assets / "Color.tga");
    ASSERT_FALSE(color.IsNull());
    const TextureCookOutput output =
        IsTextureCookEncoderAvailable() ? TextureCookOutput::BC7 : TextureCookOutput::Uncompressed;
    const TextureCookOutput otherOutput =
        output == TextureCookOutput::BC7 ? TextureCookOutput::Uncompressed : TextureCookOutput::BC7;
    const fs::path cache = Project / ".Cache/Tex";
    const fs::path stale = cache / TextureCookArtifactName(color, 0, TextureCookInputs{}, output);
    const fs::path otherOutputArtifact = cache / TextureCookArtifactName(color, 0, TextureCookInputs{}, otherOutput);
    const fs::path other = cache / TextureCookArtifactName(GUID::Generate(), 0, TextureCookInputs{}, output);
    WriteFile(stale, "an artifact of an older source");
    WriteFile(otherOutputArtifact, "that source's artifact of another output");
    WriteFile(other, "another texture's artifact");
    BuildSettings build;
    build.platformName = "Linux";
    build.projectRoot = Project;
    build.prebuiltPlayerDirectory = Runtime;
    build.outputDirectory = Output;
    build.compileScripts = false;
    build.buildConfiguration = "Release";
    build.playerConfig.gameName = "TextureExportProbe";
    TestUtils::ExportWithoutMaterialCook pipeline;
    BuildProgress progress;
    ASSERT_TRUE(pipeline.Execute(build, [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);
    size_t current = 0;
    for (const auto& name : DirectoryNames(cache))
        current += name.rfind(color.ToString(), 0) == 0 ? 1 : 0;
    EXPECT_FALSE(fs::exists(stale)) << "the colour texture's older artifact stayed in the project cache";
    EXPECT_FALSE(fs::exists(otherOutputArtifact)) << "the older source's artifact of another output stayed";
    EXPECT_EQ(current, 1u) << "the color texture has files besides its current artifact";
    EXPECT_TRUE(fs::exists(other)) << "another texture's artifact was removed";
}

// A terrain heightmap that carries a usage still ships its source: TerrainService decodes the
// source by path for 16-bit samples, and the cooked payload holds 8 bits. An entity field and a
// prefab override's field both count; a texture bound through another field ships its payload only.
TEST_F(PackagedTextureExportTest, ATerrainHeightmapWithAUsageShipsItsSource)
{
    // The registry opens its dependency cache only for a project whose database exists at
    // mount, as an editor session after the first one does.
    ASSERT_NO_FATAL_FAILURE(RemountAndWriteTerrainScene());
    ASSERT_FALSE(Engine.GetAssetManager().GetRegistry().GetResolvedDependencyEdges(TerrainScene).empty())
        << "the scene has no dependency edge";
    TestUtils::ExportWithoutMaterialCook pipeline;
    ExpectTheTerrainExportShipsItsHeightmapSources(pipeline);
}

// The export reads which textures a scene names as a heightmap from the scene itself: a project
// whose dependency cache did not open (here a file is in its folder's place) ships the same sources.
TEST_F(PackagedTextureExportTest, ATerrainHeightmapShipsItsSourceWhenTheProjectCacheDidNotOpen)
{
    Engine.Shutdown();
    const fs::path cacheFolder = Config.AssetDatabaseCacheDirectory;
    std::error_code error;
    fs::remove_all(cacheFolder, error);
    WriteFile(cacheFolder, "not a directory");
    std::vector<std::string> warnings;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        ASSERT_NO_FATAL_FAILURE(RemountAndWriteTerrainScene());
        Logger::Log::Flush();
    }
    EXPECT_TRUE(std::ranges::any_of(warnings, [](const std::string& line) {
        return line.find("(continuing without cache)") != std::string::npos;
    })) << "the user got no line that the project's dependency cache did not open";
    ASSERT_TRUE(Engine.GetAssetManager().GetRegistry().GetResolvedDependencyEdges(TerrainScene).empty())
        << "the project's dependency cache opened";
    TestUtils::ExportWithoutMaterialCook pipeline;
    ExpectTheTerrainExportShipsItsHeightmapSources(pipeline);
}

// An export reads the edges of each scene and prefab from its file once: the texture cook takes them from the
// asset list. The scene is in the build's list and, with the prefab, in a folder set to Always ship.
TEST_F(PackagedTextureExportTest, AnExportReadsEachSceneAndPrefabFileOnce)
{
    ASSERT_NO_FATAL_FAILURE(RemountAndWriteTerrainScene());
    const GUID hill = Engine.GetAssetManager().GetRegistry().GetAssetGUID(Assets / "Prefabs/Hill.prefab");
    ASSERT_FALSE(hill.IsNull());
    ParserRegistry& parsers = Engine.GetAssetManager().GetParserRegistry();
    FlatMap<GUID, int> reads;
    std::mutex readsMutex;
    for (const char* file : {"Any.scene", "Any.prefab"})
    {
        const std::shared_ptr<AssetParser> engineParser = parsers.FindParser(file);
        ASSERT_NE(engineParser, nullptr) << file;
        ASSERT_TRUE(parsers.RegisterParser(
            std::make_shared<DependencyReadCountingParser>(engineParser, reads, readsMutex)));
        ASSERT_NE(parsers.FindParser(file), engineParser) << "the counting parser is not found first for " << file;
    }
    // The material cook runs, as in the export of a game: it must not read the edges again.
    TestUtils::ExportWithoutCookedPrograms pipeline;
    ExpectTheTerrainExportShipsItsHeightmapSources(pipeline);
    const int* sceneReads = reads.Find(TerrainScene);
    const int* prefabReads = reads.Find(hill);
    EXPECT_EQ(sceneReads != nullptr ? *sceneReads : 0, 1) << "reads of the scene file";
    EXPECT_EQ(prefabReads != nullptr ? *prefabReads : 0, 1) << "reads of the prefab file";
}

// A packaged FBX model loads its texture files as their cooked payloads, so their sources do not ship. The alpha
// merge decodes the opacity map and the base color it merges into, and a folder search reads a source by its path, so
// those sources ship in Content.gepak. A base color whose opacity map is not there is not decoded: only its payload ships.
TEST_F(PackagedTextureExportTest, AnFbxModelLoadsItsCookedTexturesAndShipsOnlyTheSourcesItsImportReads)
{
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
    Material: 101, "Material::Leaf", "" {
        Version: 102
        ShadingModel: "phong"
    }
    Material: 102, "Material::Wood", "" {
        Version: 102
        ShadingModel: "phong"
    }
    Material: 103, "Material::Moss", "" {
        Version: 102
        ShadingModel: "phong"
    }
    Material: 104, "Material::Glass", "" {
        Version: 102
        ShadingModel: "unknown"
        Properties70:  {
            P: "3dsMax|ClassIDa", "int", "Integer", "",1030429932
            P: "3dsMax|ClassIDb", "int", "Integer", "",-559038463
        }
    }
    Texture: 300, "Texture::Base", "" {
        FileName: "CrateBase.tga"
        RelativeFilename: "CrateBase.tga"
    }
    Texture: 301, "Texture::Normal", "" {
        FileName: "CrateNormal.tga"
        RelativeFilename: "CrateNormal.tga"
    }
    Texture: 302, "Texture::Specular", "" {
        FileName: "CrateSpecular.tga"
        RelativeFilename: "CrateSpecular.tga"
    }
    Texture: 303, "Texture::LeafBase", "" {
        FileName: "LeafBase.tga"
        RelativeFilename: "LeafBase.tga"
    }
    Texture: 304, "Texture::LeafAlpha", "" {
        FileName: "LeafAlpha.tga"
        RelativeFilename: "LeafAlpha.tga"
    }
    Texture: 305, "Texture::WoodGrain", "" {
        FileName: "WoodGrain.tga"
        RelativeFilename: "WoodGrain.tga"
    }
    Texture: 306, "Texture::MossBase", "" {
        FileName: "MossBase.tga"
        RelativeFilename: "MossBase.tga"
    }
    Texture: 307, "Texture::MossAlpha", "" {
        FileName: "MossAlpha.tga"
        RelativeFilename: "MossAlpha.tga"
    }
    Texture: 308, "Texture::GlassBase", "" {
        FileName: "GlassBase.tga"
        RelativeFilename: "GlassBase.tga"
    }
    Texture: 309, "Texture::GlassCutout", "" {
        FileName: "GlassCutout.tga"
        RelativeFilename: "GlassCutout.tga"
    }
    Texture: 310, "Texture::GlassTint", "" {
        FileName: "GlassTint.tga"
        RelativeFilename: "GlassTint.tga"
    }
}
Connections:  {
    C: "OP",300,100, "DiffuseColor"
    C: "OP",301,100, "NormalMap"
    C: "OP",302,100, "SpecularColor"
    C: "OP",303,101, "DiffuseColor"
    C: "OP",304,101, "TransparentColor"
    C: "OP",305,102, "DiffuseColor"
    C: "OP",306,103, "DiffuseColor"
    C: "OP",307,103, "TransparentColor"
    C: "OP",308,104, "DiffuseColor"
    C: "OP",309,104, "3dsMax|Parameters|cutout_map"
    C: "OP",310,104, "TransparentColor"
}
)";
    Engine.Shutdown();
    WriteFile(Assets / "Crate.fbx", kCrateFbx);
    // Only the folder search finds WoodGrain: it sits one folder below Textures/. MossAlpha.tga is not there.
    // Glass is a 3ds Max Physical material: its cutout map gives an image, so the load does not read GlassTint.
    const std::array<std::string, 10> names{"CrateBase.tga", "CrateNormal.tga", "CrateSpecular.tga",
                                            "MossBase.tga",  "GlassTint.tga",   "LeafBase.tga",
                                            "LeafAlpha.tga", "GlassBase.tga",   "GlassCutout.tga",
                                            "Textures/Wood/WoodGrain.tga"};
    for (const auto& name : names)
        WriteFile(Assets / name, ImageBytes());
    ASSERT_NO_FATAL_FAILURE(StartTheProject());
    std::array<GUID, 10> textures;
    for (size_t index = 0; index < names.size(); ++index)
        ASSERT_FALSE((textures[index] = Engine.GetAssetManager().GetRegistry().GetAssetGUID(Assets / names[index])).IsNull());
    const GUID crate = Engine.GetAssetManager().GetRegistry().GetAssetGUID(Assets / "Crate.fbx");
    ASSERT_FALSE(crate.IsNull());
    // No material binds GlassTint. A usage classifies it, so its source ships only when the import reads it.
    ASSERT_TRUE(Engine.GetAssetManager().GetRegistry().SetMetaValue(Assets / names[4], kTextureUsageMetaKey, "color"));
    const Vector<GUID> edges = Engine.GetAssetManager().GetRegistry().RefreshDependencies(crate);
    EXPECT_NE(std::find(edges.begin(), edges.end(), textures[8]), edges.end()) << names[8];
    EXPECT_EQ(std::find(edges.begin(), edges.end(), textures[4]), edges.end()) << names[4];

    BuildSettings build;
    build.platformName = "Linux";
    build.projectRoot = Project;
    build.prebuiltPlayerDirectory = Runtime;
    build.outputDirectory = Output;
    build.compileScripts = false;
    build.buildConfiguration = "Release";
    build.playerConfig.gameName = "TextureExportProbe";
    TestUtils::ExportWithoutMaterialCook pipeline;
    BuildProgress progress;
    ASSERT_TRUE(pipeline.Execute(build, [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);
    ASSERT_TRUE(PackedFiles().contains("Assets/Crate.fbx")) << "the model did not ship";
    for (size_t index = 0; index < names.size(); ++index)
    {
        if (index >= 5)
            EXPECT_TRUE(TestUtils::ShipsPackedOnly(Output, "Assets/" + names[index], ImageBytes()));
        else
            EXPECT_TRUE(TestUtils::ShipsNowhere(Output, "Assets/" + names[index]));
    }

    ASSERT_NO_FATAL_FAILURE(StartTheExportedGame());
    ModelAsset model(crate, Output / "Assets/Crate.fbx");
    ASSERT_TRUE(model.Load());
    ASSERT_EQ(model.GetMaterials().size(), 5u);
    EXPECT_EQ(std::string(model.GetMaterials()[2].DiffuseTexture.c_str()), textures[9].ToString())
        << "a texture that only the folder search finds does not load as its texture asset";
    EXPECT_EQ(std::string(model.GetMaterials()[3].DiffuseTexture.c_str()), textures[3].ToString())
        << "a base color whose opacity map is not there does not load as its texture asset";
    const auto& crateMaterial = model.GetMaterials()[0];
    EXPECT_EQ(std::string(crateMaterial.DiffuseTexture.c_str()), textures[0].ToString());
    EXPECT_EQ(std::string(crateMaterial.NormalTexture.c_str()), textures[1].ToString());
    EXPECT_EQ(std::string(crateMaterial.SpecularTexture.c_str()), textures[2].ToString());
    const auto& leafMaterial = model.GetMaterials()[1];
    EXPECT_TRUE(std::string_view(leafMaterial.DiffuseTexture.c_str()).starts_with(kEmbeddedTexturePrefix))
        << "the merged base color is not the model's own image: " << leafMaterial.DiffuseTexture.c_str();
    EXPECT_EQ(leafMaterial.AlphaMode, AlphaMode::Blend);

    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
    const bool encoder = IsTextureCookEncoderAvailable();
    const std::array<TextureFormat, 3> formats{encoder ? TextureFormat::BC7 : TextureFormat::RGBA8,
                                               encoder ? TextureFormat::BC5 : TextureFormat::RGBA8,
                                               encoder ? TextureFormat::BC7 : TextureFormat::RGBA8};
    for (size_t index = 0; index < formats.size(); ++index)
    {
        auto future = Engine.GetAssetManager().LoadAssetAsync(textures[index]);
        ASSERT_EQ(future.wait_for(std::chrono::seconds(10)), std::future_status::ready);
        const auto texture = std::dynamic_pointer_cast<TextureAsset>(future.get());
        ASSERT_NE(texture, nullptr) << names[index];
        EXPECT_EQ(texture->GetFormat(), formats[index]) << names[index];
    }
}

TEST_F(PackagedTextureExportTest, AMissingFbxMapIsNotFilledByAFileWhoseNameSaysItIsAnotherKindOfMap)
{
    static constexpr std::string_view kSlabFbx = R"(; FBX 7.5.0 project file
FBXHeaderExtension:  {
    FBXHeaderVersion: 1003
    FBXVersion: 7500
}
Objects:  {
    Material: 100, "Material::Slab", "" {
        Version: 102
        ShadingModel: "phong"
    }
    Material: 101, "Material::Moss", "" {
        Version: 102
        ShadingModel: "phong"
    }
    Texture: 300, "Texture::SlabBase", "" {
        FileName: "Textures/T_Slab_C.tga"
        RelativeFilename: "Textures/T_Slab_C.tga"
    }
    Texture: 301, "Texture::SlabNormal", "" {
        FileName: "T_Slab_N.tga"
        RelativeFilename: "T_Slab_N.tga"
    }
    Texture: 302, "Texture::MossBase", "" {
        FileName: "T_Moss.tga"
        RelativeFilename: "T_Moss.tga"
    }
}
Connections:  {
    C: "OP",300,100, "DiffuseColor"
    C: "OP",301,100, "NormalMap"
    C: "OP",302,101, "DiffuseColor"
}
)";
    Engine.Shutdown();
    WriteFile(Assets / "Slab.fbx", kSlabFbx);
    // T_Slab_N.tga does not exist. T_Moss.tga does not exist either, and its color slot keeps the stem search.
    const std::array<std::string, 2> names{"Textures/T_Slab_C.tga", "Textures/T_Moss_C.tga"};
    for (const auto& name : names)
        WriteFile(Assets / name, ImageBytes());
    ASSERT_NO_FATAL_FAILURE(StartTheProject());
    std::array<GUID, 2> textures;
    for (size_t index = 0; index < names.size(); ++index)
        ASSERT_FALSE((textures[index] = Engine.GetAssetManager().GetRegistry().GetAssetGUID(Assets / names[index])).IsNull());
    const GUID slab = Engine.GetAssetManager().GetRegistry().GetAssetGUID(Assets / "Slab.fbx");
    ASSERT_FALSE(slab.IsNull());

    BuildSettings build;
    build.platformName = "Linux";
    build.projectRoot = Project;
    build.prebuiltPlayerDirectory = Runtime;
    build.outputDirectory = Output;
    build.compileScripts = false;
    build.buildConfiguration = "Release";
    build.playerConfig.gameName = "TextureExportProbe";
    TestUtils::ExportWithoutMaterialCook pipeline;
    BuildProgress progress;
    ASSERT_TRUE(pipeline.Execute(build, [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);

    ASSERT_NO_FATAL_FAILURE(StartTheExportedGame());
    ModelAsset model(slab, Output / "Assets/Slab.fbx");
    ASSERT_TRUE(model.Load());
    ASSERT_EQ(model.GetMaterials().size(), 2u);
    EXPECT_EQ(std::string(model.GetMaterials()[0].DiffuseTexture.c_str()), textures[0].ToString());
    EXPECT_TRUE(model.GetMaterials()[0].NormalTexture.empty())
        << "a color map fills the missing normal map: " << model.GetMaterials()[0].NormalTexture.c_str();
    EXPECT_EQ(std::string(model.GetMaterials()[1].DiffuseTexture.c_str()), textures[1].ToString())
        << "a color slot no longer finds a color map by its stem";

    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
    auto future = Engine.GetAssetManager().LoadAssetAsync(textures[0]);
    ASSERT_EQ(future.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    const auto texture = std::dynamic_pointer_cast<TextureAsset>(future.get());
    ASSERT_NE(texture, nullptr);
    EXPECT_EQ(texture->GetFormat(), IsTextureCookEncoderAvailable() ? TextureFormat::BC7 : TextureFormat::RGBA8)
        << "the color map does not ship in a color format";
}

namespace
{
// Loads an FBX from the project after a fresh startup scan, so that the image files beside it are tracked.
class FbxMapSearchTest : public PackagedTextureExportTest
{
protected:
    struct Slot
    {
        int Material;
        std::string_view Property; // "DiffuseColor", "NormalMap" or "SpecularColor".
        std::string_view File;     // The file name that the FBX states; slots that state one name share one texture.
    };

    // Where the files under Assets/Textures are when the model loads: loose, or only in a packed file mounted at the
    // project, as an exported game has them. The registry keeps the entries of the startup scan in both.
    enum class TexturePlace
    {
        Loose,
        Packed,
    };

    std::unique_ptr<ModelAsset> Load(int materials, std::initializer_list<Slot> slots,
                                     std::initializer_list<std::string_view> images,
                                     TexturePlace place = TexturePlace::Loose)
    {
        std::string fbx = "; FBX 7.5.0 project file\nFBXHeaderExtension:  {\n    FBXHeaderVersion: 1003\n"
                          "    FBXVersion: 7500\n}\nObjects:  {\n";
        for (int index = 0; index < materials; ++index)
            fbx += "    Material: " + std::to_string(100 + index) + ", \"Material::M" + std::to_string(index) +
                   "\", \"\" {\n        Version: 102\n        ShadingModel: \"phong\"\n    }\n";
        FlatMap<std::string_view, std::string> textures;
        std::string connections;
        for (const Slot& slot : slots)
        {
            const std::string* known = textures.Find(slot.File);
            const std::string id = known ? *known : std::to_string(300 + textures.Size());
            if (!known)
            {
                textures.InsertOrAssign(slot.File, id);
                fbx += "    Texture: " + id + ", \"Texture::T" + id + "\", \"\" {\n        FileName: \"" +
                       std::string(slot.File) + "\"\n        RelativeFilename: \"" + std::string(slot.File) +
                       "\"\n    }\n";
            }
            connections += "    C: \"OP\"," + id + "," + std::to_string(100 + slot.Material) + ", \"" +
                           std::string(slot.Property) + "\"\n";
        }
        fbx += "}\nConnections:  {\n" + connections + "}\n";
        Engine.Shutdown();
        WriteFile(Assets / "Probe.fbx", fbx);
        for (std::string_view image : images)
            WriteFile(Assets / "Textures" / image, ImageBytes());
        if (!Engine.Initialize(Config))
            return nullptr;
        Engine.GetAssetManager().WaitForStartupScan();
        if (place == TexturePlace::Packed)
            ShipTexturesPacked();
        auto model = std::make_unique<ModelAsset>(
            Engine.GetAssetManager().GetRegistry().GetAssetGUID(Assets / "Probe.fbx"), Assets / "Probe.fbx");
        if (!model->Load() || model->GetMaterials().size() != static_cast<size_t>(materials))
            return nullptr;
        return model;
    }

    // The tracked GUID of Assets/Textures/<image>, as a material slot holds it.
    std::string Guid(std::string_view image)
    {
        return Engine.GetAssetManager().GetRegistry().GetAssetGUID((Assets / "Textures" / image).lexically_normal()).ToString();
    }

private:
    // Moves every file under Assets/Textures into a packed file mounted at the project, and removes the folder.
    void ShipTexturesPacked()
    {
        FileSystem::ScopedShippedContent::Files files;
        for (const auto& entry : fs::recursive_directory_iterator(Assets / "Textures"))
        {
            if (!entry.is_regular_file())
                continue;
            std::ifstream input(entry.path(), std::ios::binary);
            files.emplace_back(PathToUtf8(entry.path().lexically_relative(Project)),
                               std::vector<std::uint8_t>(std::istreambuf_iterator<char>(input), {}));
        }
        fs::remove_all(Assets / "Textures");
        Shipped.emplace(Temporary.Path() / "Probe.gepak", Project, files);
    }

    std::optional<FileSystem::ScopedShippedContent> Shipped;
};
} // namespace

TEST_F(FbxMapSearchTest, ADataSlotIsNotFilledByAFileWhoseSuffixStatesNoKind)
{
    const auto model = Load(1,
                            {{0, "DiffuseColor", "Textures/T_Rock_AlbedoTransparency.tga"},
                             {0, "NormalMap", "T_Rock_N.tga"},
                             {0, "SpecularColor", "T_Rock_S.tga"}},
                            {"T_Rock_AlbedoTransparency.tga", "T_Rock_MaskMap.tga", "T_Rock_ORM.tga"});
    ASSERT_NE(model, nullptr);
    const auto& material = model->GetMaterials()[0];
    EXPECT_EQ(std::string(material.DiffuseTexture.c_str()), Guid("T_Rock_AlbedoTransparency.tga"));
    EXPECT_TRUE(material.NormalTexture.empty()) << "normal slot: " << material.NormalTexture.c_str();
    EXPECT_TRUE(material.SpecularTexture.empty()) << "specular slot: " << material.SpecularTexture.c_str();
}

TEST_F(FbxMapSearchTest, AColorSlotTakesAVariantWhoseSuffixStatesNoKind)
{
    // The first material asks for the full stem, the second for a stem whose last part is stripped.
    const auto model = Load(2, {{0, "DiffuseColor", "T_Wood_01.tga"}, {1, "DiffuseColor", "T_Wood_02_ashe.tga"}},
                            {"T_Wood_01_A.tga", "T_Wood_02_B.tga"});
    ASSERT_NE(model, nullptr);
    EXPECT_EQ(std::string(model->GetMaterials()[0].DiffuseTexture.c_str()), Guid("T_Wood_01_A.tga"));
    EXPECT_EQ(std::string(model->GetMaterials()[1].DiffuseTexture.c_str()), Guid("T_Wood_02_B.tga"));
}

TEST_F(FbxMapSearchTest, ACandidateThatStatesTheAskedKindWinsOverOneThatStatesNone)
{
    // T_Bark_A sorts before T_Bark_D; T_Leaf_C sorts before T_Leaf_Z.
    const auto model = Load(2, {{0, "DiffuseColor", "T_Bark.tga"}, {1, "DiffuseColor", "T_Leaf.tga"}},
                            {"T_Bark_A.tga", "T_Bark_D.tga", "T_Leaf_C.tga", "T_Leaf_Z.tga"});
    ASSERT_NE(model, nullptr);
    EXPECT_EQ(std::string(model->GetMaterials()[0].DiffuseTexture.c_str()), Guid("T_Bark_D.tga"));
    EXPECT_EQ(std::string(model->GetMaterials()[1].DiffuseTexture.c_str()), Guid("T_Leaf_C.tga"));
}

TEST_F(FbxMapSearchTest, TheLastKnownPartOfASuffixStatesItsKind)
{
    // _M is a size letter here; _BaseColor states the kind.
    const auto model = Load(1, {{0, "DiffuseColor", "T_Stone.tga"}, {0, "NormalMap", "T_Stone_N.tga"}},
                            {"T_Stone_M_BaseColor.tga"});
    ASSERT_NE(model, nullptr);
    const auto& material = model->GetMaterials()[0];
    EXPECT_EQ(std::string(material.DiffuseTexture.c_str()), Guid("T_Stone_M_BaseColor.tga"));
    EXPECT_TRUE(material.NormalTexture.empty()) << "normal slot: " << material.NormalTexture.c_str();
}

TEST_F(FbxMapSearchTest, OneTextureThatTwoSlotsReadIsSearchedForTheKindOfEachSlot)
{
    // One texture object fills the color and the normal slot; T_Twin.tga does not exist.
    const auto model = Load(1, {{0, "DiffuseColor", "T_Twin.tga"}, {0, "NormalMap", "T_Twin.tga"}},
                            {"T_Twin_C.tga", "T_Twin_N.tga"});
    ASSERT_NE(model, nullptr);
    const auto& material = model->GetMaterials()[0];
    EXPECT_EQ(std::string(material.DiffuseTexture.c_str()), Guid("T_Twin_C.tga"));
    EXPECT_EQ(std::string(material.NormalTexture.c_str()), Guid("T_Twin_N.tga"));
}

TEST_F(FbxMapSearchTest, AStemShortenedToOnePartDoesNotFillASlotWithAnotherAssetsMap)
{
    // T_BaseORM and Rock_D keep their full name (one part would stay); T_Other_Nrm2 shortens to T_Other. The last
    // material connects two textures to its color slot, and the slot reads the first.
    const auto model = Load(4,
                            {{0, "DiffuseColor", "T_BaseORM.tga"},
                             {0, "NormalMap", "T_BaseORM.tga"},
                             {0, "SpecularColor", "T_BaseORM.tga"},
                             {1, "NormalMap", "T_Other_Nrm2.tga"},
                             {2, "DiffuseColor", "Rock_D.tga"},
                             {3, "DiffuseColor", "T_Trim_C.tga"},
                             {3, "DiffuseColor", "T_BaseORM.tga"}},
                            {"T_Other_C.tga", "T_Other_N.tga", "T_Other_S.tga", "T_Trim_C.tga", "Rock_C.tga"});
    ASSERT_NE(model, nullptr);
    const auto& materials = model->GetMaterials();
    EXPECT_TRUE(materials[0].DiffuseTexture.empty()) << "color slot: " << materials[0].DiffuseTexture.c_str();
    EXPECT_TRUE(materials[0].NormalTexture.empty()) << "normal slot: " << materials[0].NormalTexture.c_str();
    EXPECT_TRUE(materials[0].SpecularTexture.empty()) << "specular slot: " << materials[0].SpecularTexture.c_str();
    EXPECT_EQ(std::string(materials[1].NormalTexture.c_str()), Guid("T_Other_N.tga"));
    EXPECT_TRUE(materials[2].DiffuseTexture.empty()) << "color slot: " << materials[2].DiffuseTexture.c_str();
    EXPECT_EQ(std::string(materials[3].DiffuseTexture.c_str()), Guid("T_Trim_C.tga"));
}

TEST_F(FbxMapSearchTest, AMissingFileIsWarnedAboutOncePerFileNameAndSlotKind)
{
    // Two textures state one file name for two color slots, and one of them also fills a normal slot.
    std::vector<std::string> lines;
    std::unique_ptr<ModelAsset> model;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        model = Load(3,
                     {{0, "DiffuseColor", "Missing_C.tga"},
                      {1, "DiffuseColor", "Sub/Missing_C.tga"},
                      {2, "NormalMap", "Missing_C.tga"}},
                     {});
        Logger::Log::Flush();
    }
    ASSERT_NE(model, nullptr);
    int colorWarnings = 0;
    int normalWarnings = 0;
    for (const std::string& line : lines)
    {
        colorWarnings += line.find("the color texture 'Missing_C.tga' is not found") != std::string::npos ? 1 : 0;
        normalWarnings += line.find("the normal texture 'Missing_C.tga' is not found") != std::string::npos ? 1 : 0;
    }
    EXPECT_EQ(colorWarnings, 1);
    EXPECT_EQ(normalWarnings, 1);
}

// The two folder searches find the textures that only the game's packed file holds as they find them loose, and they
// read each folder in name order: one texture by its stem in a subfolder, where a material of that stem sorts first;
// one by its stem and a suffix; and of two pictures of one name in two subfolders, the one in the first folder.
TEST_F(FbxMapSearchTest, TheFolderSearchesFindTheSameTexturesLooseAndPacked)
{
    for (const TexturePlace place : {TexturePlace::Loose, TexturePlace::Packed})
    {
        SCOPED_TRACE(place == TexturePlace::Loose ? "loose" : "packed");
        WriteFile(Assets / "Textures/Sub/T_Stone.material", "not a picture");
        const auto model = Load(3,
                                {{0, "DiffuseColor", "T_Stone.tga"},
                                 {1, "DiffuseColor", "T_Moss.tga"},
                                 {2, "DiffuseColor", "T_Clay.tga"}},
                                {"Sub/T_Stone.tga", "T_Moss_B.tga", "Sub/T_Clay.tga", "Alt/T_Clay.tga"}, place);
        ASSERT_NE(model, nullptr);
        const std::array<std::string_view, 3> expected = {"Sub/T_Stone.tga", "T_Moss_B.tga", "Alt/T_Clay.tga"};
        for (size_t index = 0; index < expected.size(); ++index)
        {
            const std::string guid = Guid(expected[index]);
            EXPECT_NE(guid, GUID().ToString()) << expected[index] << " is not in the registry";
            EXPECT_EQ(std::string(model->GetMaterials()[index].DiffuseTexture.c_str()), guid) << expected[index];
        }
    }
}

// Both searches take every picture the engine reads, the imported formats and the cook's sources alike: a `.ktx2` by
// stem and by stem and suffix, a `.psd` by stem. A `.dds`, which the engine refuses, does not answer before the `.png`
// of its stem. A folder at the path that the FBX names is not a picture: the searches go on to the file.
TEST_F(FbxMapSearchTest, TheFolderSearchesTakeEveryPictureTheEngineReadsLooseAndPacked)
{
    for (const TexturePlace place : {TexturePlace::Loose, TexturePlace::Packed})
    {
        SCOPED_TRACE(place == TexturePlace::Loose ? "loose" : "packed");
        const auto model = Load(5,
                                {{0, "DiffuseColor", "T_Paint.tga"},
                                 {1, "DiffuseColor", "T_Rock.tga"},
                                 {2, "DiffuseColor", "T_Sketch.tga"},
                                 {3, "DiffuseColor", "T_Ink.tga"},
                                 {4, "DiffuseColor", "T_Odd.tga"}},
                                {"Sub/T_Paint.ktx2", "Sub/T_Rock_B.ktx2", "Sub/T_Sketch.psd", "Sub/T_Ink.dds",
                                 "Sub/T_Ink.png", "T_Odd.tga/x.png", "Sub/T_Odd.tga"},
                                place);
        ASSERT_NE(model, nullptr);
        const auto slot = [&](size_t index) { return std::string(model->GetMaterials()[index].DiffuseTexture.c_str()); };
        EXPECT_EQ(slot(0), Guid("Sub/T_Paint.ktx2"));
        EXPECT_EQ(slot(1), Guid("Sub/T_Rock_B.ktx2"));
        EXPECT_FALSE(slot(2).empty()) << "Sub/T_Sketch.psd";
        EXPECT_EQ(slot(3), Guid("Sub/T_Ink.png"));
        EXPECT_EQ(slot(4), Guid("Sub/T_Odd.tga"));
    }
}

// A texture that the searches find only in a format that the engine refuses leaves its slot empty, and the warning
// names the file and the fix: a `.dds` found by its stem, a `.tif` by its stem and a suffix.
TEST_F(FbxMapSearchTest, ATextureFoundOnlyInARefusedFormatIsNamedInTheWarning)
{
    for (const TexturePlace place : {TexturePlace::Loose, TexturePlace::Packed})
    {
        SCOPED_TRACE(place == TexturePlace::Loose ? "loose" : "packed");
        std::vector<std::string> lines;
        std::unique_ptr<ModelAsset> model;
        {
            GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
            model = Load(3,
                         {{0, "DiffuseColor", "T_Ink.tga"}, {1, "DiffuseColor", "T_Scan.tga"},
                          {2, "DiffuseColor", "T_Both.tga"}},
                         {"Sub/T_Ink.dds", "Sub/T_Scan_B.tif", "Sub/T_Both.dds", "Sub/T_Both.png"}, place);
            Logger::Log::Flush();
        }
        ASSERT_NE(model, nullptr);
        EXPECT_TRUE(model->GetMaterials()[0].DiffuseTexture.empty());
        EXPECT_TRUE(model->GetMaterials()[1].DiffuseTexture.empty());
        const auto warned = [&lines](std::string_view text)
        {
            return std::ranges::any_of(lines, [text](const std::string& line)
                                       { return line.find(text) != std::string::npos; });
        };
        EXPECT_TRUE(warned("T_Ink.dds'. Texture 'T_Ink' is DDS, which the engine does not decode; convert it"));
        EXPECT_TRUE(warned("T_Scan_B.tif'. Texture 'T_Scan_B' is TIFF, which the engine does not decode; convert it"));
        // A refused file beside a picture of its stem is not named: the picture fills the slot.
        EXPECT_EQ(std::string(model->GetMaterials()[2].DiffuseTexture.c_str()), Guid("Sub/T_Both.png"));
        EXPECT_TRUE(warned("texture 'T_Ink.tga' is found only as")); // The form of the line below.
        EXPECT_FALSE(warned("texture 'T_Both.tga' is"));
    }
}

// A file that the FBX names in a format the engine refuses is not read: the picture of its stem in the same folder
// fills the slot, and with none the warning names the file: a `.dds` named in Textures and one named beside the model,
// each with and without a `.png` twin (the files beside the model stay loose in both runs), and a `.tif` beside the
// `.tga` that the FBX names. A file without an extension is refused and named too.
TEST_F(FbxMapSearchTest, AFileNamedInARefusedFormatGivesWayToThePictureOfItsStem)
{
    for (const TexturePlace place : {TexturePlace::Loose, TexturePlace::Packed})
    {
        SCOPED_TRACE(place == TexturePlace::Loose ? "loose" : "packed");
        WriteFile(Assets / "T_Bark.dds", "not a picture");
        WriteFile(Assets / "T_Bark.png", ImageBytes());
        WriteFile(Assets / "T_Knot.dds", "not a picture");
        std::vector<std::string> lines;
        std::unique_ptr<ModelAsset> model;
        {
            GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
            model = Load(8,
                         {{0, "DiffuseColor", "T_Wood.dds"}, {1, "DiffuseColor", "T_Tar.dds"},
                          {2, "DiffuseColor", "T_Bark.dds"}, {3, "DiffuseColor", "T_Scan.tga"},
                          {4, "DiffuseColor", "T_Knot.dds"}, {5, "DiffuseColor", "T_Ash.exr"},
                          {6, "DiffuseColor", "T_Leaf.webp"}, {7, "DiffuseColor", "T_Bare"}},
                         {"T_Wood.dds", "T_Wood.png", "T_Tar.dds", "T_Scan.tif", "Sub/T_Scan.png", "T_Ash.exr",
                          "T_Leaf.webp", "T_Bare"},
                         place);
            Logger::Log::Flush();
        }
        ASSERT_NE(model, nullptr);
        const auto slot = [&](size_t index) { return std::string(model->GetMaterials()[index].DiffuseTexture.c_str()); };
        EXPECT_EQ(slot(0), Guid("T_Wood.png"));
        EXPECT_TRUE(slot(1).empty());
        EXPECT_EQ(slot(2), Engine.GetAssetManager().GetRegistry().GetAssetGUID(Assets / "T_Bark.png").ToString());
        EXPECT_EQ(slot(3), Guid("Sub/T_Scan.png"));
        EXPECT_TRUE(slot(4).empty());
        const auto warned = [&lines](std::string_view text)
        {
            return std::ranges::any_of(lines, [text](const std::string& line)
                                       { return line.find(text) != std::string::npos; });
        };
        EXPECT_TRUE(warned("T_Tar.dds'. Texture 'T_Tar' is DDS, which the engine does not decode; convert it"));
        EXPECT_TRUE(warned("T_Knot.dds'. Texture 'T_Knot' is DDS, which the engine does not decode; convert it"));
        // An `.exr`, a texture to the asset types that nothing decodes, and a `.webp` are refused and named too.
        EXPECT_TRUE(slot(5).empty());
        EXPECT_TRUE(slot(6).empty());
        EXPECT_TRUE(warned("T_Ash.exr'. Texture 'T_Ash' is OpenEXR, which the engine does not decode; convert it"));
        EXPECT_TRUE(warned("T_Leaf.webp'. Texture 'T_Leaf' is WebP, which the engine does not decode; convert it"));
        EXPECT_TRUE(slot(7).empty());
        EXPECT_TRUE(warned("T_Bare'. Texture 'T_Bare' is a file without an extension, which the engine does not decode"));
    }
}

// A `.dds` outside the project that the FBX names by a relative path is named as a file outside the project, with its
// format and the fix.
TEST_F(FbxMapSearchTest, ARefusedFileOutsideTheProjectIsNamedWithItsFormat)
{
    WriteFile(Temporary.Path() / "Outside" / "T_Far.dds", "not a picture");
    std::vector<std::string> lines;
    std::unique_ptr<ModelAsset> model;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        model = Load(1, {{0, "DiffuseColor", "../../Outside/T_Far.dds"}}, {});
        Logger::Log::Flush();
    }
    ASSERT_NE(model, nullptr);
    EXPECT_TRUE(std::string(model->GetMaterials()[0].DiffuseTexture.c_str()).empty());
    const auto warned = [&lines](std::string_view text)
    {
        return std::ranges::any_of(lines, [text](const std::string& line) { return line.find(text) != std::string::npos; });
    };
    EXPECT_TRUE(warned("T_Far.dds', which is outside the project"));
    EXPECT_TRUE(warned("T_Far.dds'. Texture 'T_Far' is DDS, which the engine does not decode; convert it"));
}

#if GE_DEBUG_INSTRUMENTATION
// The texture searches of one model load, and those of its list of texture files, list each folder once: two missing
// textures, each searched by stem and by stem and suffix at Textures and at textures, list no folder twice (letter case
// folded where the volume ignores it).
TEST_F(FbxMapSearchTest, OneModelsTextureSearchesListEachFolderOnce)
{
    ASSERT_NE(Load(2, {{0, "DiffuseColor", "T_Gone.tga"}, {1, "NormalMap", "T_Lost.tga"}},
                   {"Sub/T_Other.png", "Sub/Deep/T_Else.png"}, TexturePlace::Packed),
              nullptr);
    const auto expectEachFolderOnce = [](const std::vector<fs::path>& listed, const char* search)
    {
        SCOPED_TRACE(search);
        std::map<std::string, int> times;
        for (const fs::path& folder : listed)
        {
            const std::string text = PathToUtf8(folder.lexically_normal());
            ++times[FileSystem::IsCaseSensitive() ? text : ToLowerAscii(text)];
        }
        // The control: the searches reach the packed subfolders.
        const auto reachesDeep = [](const auto& entry) { return EndsWithIgnoreCase(entry.first, "Sub/Deep"); };
        EXPECT_TRUE(std::ranges::any_of(times, reachesDeep)) << listed.size() << " listings";
        for (const auto& [folder, count] : times)
            EXPECT_EQ(count, 1) << folder;
    };

    ModelAsset model(Engine.GetAssetManager().GetRegistry().GetAssetGUID(Assets / "Probe.fbx"), Assets / "Probe.fbx");
    std::vector<fs::path> listedByLoad;
    FileSystem::SetFolderListingRecordForTest(&listedByLoad);
    const bool loaded = model.Load();
    FileSystem::SetFolderListingRecordForTest(nullptr);
    ASSERT_TRUE(loaded);
    ASSERT_TRUE(model.GetMaterials()[0].DiffuseTexture.empty());
    expectEachFolderOnce(listedByLoad, "load");

    std::vector<fs::path> listedByFileUses;
    FileSystem::SetFolderListingRecordForTest(&listedByFileUses);
    const auto uses = FbxImport::ListTextureFileUses(Assets / "Probe.fbx");
    FileSystem::SetFolderListingRecordForTest(nullptr);
    EXPECT_TRUE(uses.empty());
    expectEachFolderOnce(listedByFileUses, "file uses");
}
#endif
