#include "AssetDatabase/AssetDatabasePaths.h"
#include "Assets/AssetManager.h"
#include "Assets/AuthoredLodImport.h"
#include "Assets/ModelAsset.h"
#include "Assets/ModelAssetSettings.h"
#include "Assets/PackagedTexturePayload.h"
#include "Assets/Packages/PackageMounts.h"
#include "Assets/Packages/PackageResolver.h"
#include "Assets/RuntimeAssetMetadata.h"
#include "Assets/RuntimeHumanoidProfile.h"
#include "Assets/TextureAlphaFacts.h"
#include "Assets/TextureCook.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Engine/Build/BuildPipeline.h"
#include "Engine/Build/EngineFilesReadByName.h"
#include "Engine/Build/ShipRules.h"
#include "ExportWithoutMaterialCook.h"
#include "FileSystem/Content/ContentArchive.h"
#include "FileSystem/Content/ContentSources.h"
#include "Rendering/Sky/SkyRenderer.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/SceneIO.h"
#include "TerrainECS/HeightPageStoreLoader.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <gtest/gtest.h>
#include <array>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <set>
#include <string>
#include <string_view>
#include <vector>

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
struct ExpectedSetting
{
    const char* Asset;
    const char* Key;
    std::string Value;
};
// A project's database in which every asset ships: the folder is set to Always, as for a game that loads its assets by
// path.
constexpr std::string_view kShipEveryAsset = "{\"format\":\"assetdb\",\"version\":2}\n"
                                             "{\"folder_rule\":\"\",\"ship\":\"always\"}\n";
class PackagedAssetManifestTest : public testing::Test
{
protected:
    explicit PackagedAssetManifestTest(std::string_view project = "Project")
        : Project(Temporary.Path() / PathFromUtf8(project)) {}
    void SetUp() override
    {
        WriteFile(Project / "AssetDatabase.assetdb", kShipEveryAsset);
        WriteFile(Assets / "Model.obj", "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");
        WriteFile(Assets / "Low.obj", "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");
        WriteFile(Assets / "Image.svg", R"(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="16"><rect width="32" height="16" fill="red"/></svg>)");
        const std::array<unsigned char, 46> wave = {
            'R','I','F','F',38,0,0,0,'W','A','V','E','f','m','t',' ',16,0,0,0,
            1,0,1,0,0x40,0x1f,0,0,0x80,0x3e,0,0,2,0,16,0,'d','a','t','a',2,0,0,0,0,0};
        WriteFile(Assets / "Sound.wav", {reinterpret_cast<const char*>(wave.data()), wave.size()});
        // Opaque mandatory dependencies: this export test does not render or play.
        WriteFile(Assets / "Fonts/Roboto-Regular.ttf", "TTFDATA");
        WriteFile(Assets / kRuntimeHumanoidProfilePath, "{}");
        // The public prebuilt-runtime route stages this header without launching it.
        std::array<char, 20> elf{};
        elf[0] = 0x7f; elf[1] = 'E'; elf[2] = 'L'; elf[3] = 'F';
        elf[4] = 2; elf[5] = 1; elf[18] = 62;
        WriteFile(Runtime / "Player", {elf.data(), elf.size()});
        StartEngine();
    }
    void StartEngine()
    {
        ApplicationConfig config;
        config.WorkspaceDirectory = Project;
        config.AssetDirectory = Assets;
        config.AssetDatabaseFile = Project / "AssetDatabase.assetdb";
        config.AssetDatabaseCacheDirectory = Project / ".Cache/AssetDatabase";
        ASSERT_TRUE(Engine.Initialize(config));
        Engine.GetAssetManager().WaitForStartupScan();
    }
    void TearDown() override
    {
        Engine.Shutdown();
        fs::current_path(PreviousDirectory);
    }
    // Exports the project, with no scripts and a runtime that is only a header.
    void Export()
    {
        BuildSettings build;
        build.platformName = "Linux";
        build.projectRoot = Project;
        build.prebuiltPlayerDirectory = Runtime;
        build.outputDirectory = Output;
        build.compileScripts = false;
        build.buildConfiguration = "Release";
        build.playerConfig.gameName = "ManifestProbe";
        TestUtils::ExportWithoutMaterialCook pipeline;
        BuildProgress progress;
        ASSERT_TRUE(pipeline.Execute(build, [&progress](const BuildProgress& current) { progress = current; }))
            << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);
        ASSERT_TRUE(fs::exists(Output / "Assets/.assetmanifest"));
    }
    // Opens the assets of the export as the Player does.
    void OpenExport(AssetManager& playerAssets) const
    {
        ASSERT_TRUE(playerAssets.Initialize(Output / "Assets", nullptr,
                                            Temporary.Path() / "UserData/AssetDatabase.assetdb",
                                            Temporary.Path() / "UserData/.Cache/AssetDatabase"));
    }
    // Mounts the packed file of the export, as the Player does. The caller mounts empty content at its end.
    void MountExport() const
    {
        FileSystem::ContentSources packed;
        std::string error;
        ASSERT_TRUE(packed.AddArchive(Output / FileSystem::kContentArchiveFileName, Output, error)) << error;
        FileSystem::MountContent(std::move(packed));
    }
    // Reads a scene of the export as the scene load of the game does. `material` is the one that its mesh uses.
    void ReadMaterialOfExportedScene(AssetManager& player, const fs::path& scene, GUID& material) const
    {
        const fs::path root = Output / "Assets";
        ASSERT_NO_FATAL_FAILURE(MountExport());
        Scene::AssetManagerSceneResolver resolver(player, root,
                                                  Scene::AssetManagerSceneResolver::UnknownFile::AssignGuid);
        ECS::World world;
        const Scene::SceneInstantiateResult read =
            Scene::ReadSceneInto(world, root / scene, {.AssetResolver = &resolver, .AssetRootOverride = root});
        FileSystem::MountContent({});
        ASSERT_TRUE(read) << read.Error->message;
        world.Query<ECS::Read<Components::MeshRenderer>>().Each(
            [&material](ECS::EntityHandle, const Components::MeshRenderer& mesh)
            { material = mesh.materialAssetGuid.ToGuid(); });
    }
    AssetRegistry& Registry() { return Engine.GetAssetManager().GetRegistry(); }
    // Adds a material to the project. `fields` are the JSON fields after the lighting model.
    void AddMaterialWithFields(const std::string& name, const std::string& fields)
    {
        const fs::path material = Assets / (name + ".material");
        WriteFile(material, "{\"schemaVersion\": 3, \"materialName\": \"Wall\", \"lightingModel\": \"StandardPBR\", " +
                                fields + "}");
        ASSERT_TRUE(Registry().RegisterAssetByPath(material).IsOk());
    }
    // Adds a material to the project that names its texture by `texture`.
    void AddMaterial(const std::string& name, const GUID& texture)
    {
        AddMaterialWithFields(name, "\"textures\": {\"normalMap\": \"" + texture.ToString() + "\"}");
    }
    static std::string NameOf(const AssetMetadata& asset) { return PathToUtf8(asset.Path.OnDisk().filename()); }
    TestUtils::ScopedTempDir Temporary{TestUtils::MakeUniqueTempDirectory("packaged_asset_manifest")};
    const fs::path PreviousDirectory = fs::current_path();
    const fs::path Project;
    const fs::path Assets = Project / "Assets";
    const fs::path Runtime = Temporary.Path() / "Runtime";
    const fs::path Output = Temporary.Path() / "Export";
    EngineCore Engine;
};

std::string ReadFile(const fs::path& path)
{
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), {});
}
} // namespace

// The export copies each engine file the Player opens by name from the Editor's install assets
// to the same place under the game's Assets, where the sky looks for the moon. The file's
// neighbors stay behind.
TEST(EngineFilesPlayerReadsByName, AnExportStagesTheMoonPictureWhereTheSkyReadsIt)
{
    TestUtils::ScopedTempDir temporary{TestUtils::MakeUniqueTempDirectory("engine_files_read_by_name")};
    const fs::path installAssets = temporary.Path() / "EditorAssets";
    const fs::path content = temporary.Path() / "Content";
    WriteFile(installAssets / Rendering::kSkyMoonFullTextureRelativePath, Rendering::kSkyMoonFullTextureRelativePath);
    WriteFile(installAssets / fs::path(Rendering::kSkyMoonFullTextureRelativePath).parent_path() / "README.md", "notes");

    std::string error;
    ASSERT_TRUE(StageEngineFilesPlayerReadsByName(installAssets, content, error)) << error;

    ASSERT_TRUE(fs::is_directory(content / "Assets"));
    std::set<std::string> staged;
    for (const auto& entry : fs::recursive_directory_iterator(content))
        if (entry.is_regular_file())
            staged.insert(entry.path().lexically_relative(content / "Assets").generic_string());
    EXPECT_EQ(staged, std::set<std::string>{Rendering::kSkyMoonFullTextureRelativePath});
    EXPECT_EQ(ReadFile(content / "Assets" / Rendering::kSkyMoonFullTextureRelativePath),
              Rendering::kSkyMoonFullTextureRelativePath);
}

// A game exported without the moon picture would draw no moon, so the export stops and names
// the file it did not find.
TEST(EngineFilesPlayerReadsByName, AMissingFileFailsTheExportAndNamesIt)
{
    TestUtils::ScopedTempDir temporary{TestUtils::MakeUniqueTempDirectory("engine_files_read_by_name")};
    const fs::path installAssets = temporary.Path() / "EditorAssets";
    fs::create_directories(installAssets);

    std::string error;
    EXPECT_FALSE(StageEngineFilesPlayerReadsByName(installAssets, temporary.Path() / "Content", error));
    const std::string missing = PathToUtf8((installAssets / Rendering::kSkyMoonFullTextureRelativePath).make_preferred());
    EXPECT_NE(error.find(missing), std::string::npos) << error;
    EXPECT_NE(error.find("Build or reinstall the Editor"), std::string::npos) << error;
}

// A file already at the destination is replaced by the Editor's copy.
TEST(EngineFilesPlayerReadsByName, TheStageReplacesAFileAlreadyAtTheDestination)
{
    TestUtils::ScopedTempDir temporary{TestUtils::MakeUniqueTempDirectory("engine_files_read_by_name")};
    const fs::path installAssets = temporary.Path() / "EditorAssets";
    const fs::path destination = temporary.Path() / "Content/Assets" / Rendering::kSkyMoonFullTextureRelativePath;
    WriteFile(installAssets / Rendering::kSkyMoonFullTextureRelativePath, "editor picture");
    WriteFile(destination, "template picture");

    std::string error;
    ASSERT_TRUE(StageEngineFilesPlayerReadsByName(installAssets, temporary.Path() / "Content", error)) << error;
    EXPECT_EQ(ReadFile(destination), "editor picture");
}

// A copy that fails stops the export, and the error names the source and the destination.
TEST(EngineFilesPlayerReadsByName, ACopyThatFailsFailsTheExportAndNamesBothPaths)
{
    TestUtils::ScopedTempDir temporary{TestUtils::MakeUniqueTempDirectory("engine_files_read_by_name")};
    const fs::path installAssets = temporary.Path() / "EditorAssets";
    const fs::path source = installAssets / Rendering::kSkyMoonFullTextureRelativePath;
    const fs::path destination = temporary.Path() / "Content/Assets" / Rendering::kSkyMoonFullTextureRelativePath;
    WriteFile(source, "editor picture");
    fs::create_directories(destination);

    std::string error;
    EXPECT_FALSE(StageEngineFilesPlayerReadsByName(installAssets, temporary.Path() / "Content", error));
    EXPECT_NE(error.find(PathToUtf8(source.lexically_normal().make_preferred())), std::string::npos) << error;
    EXPECT_NE(error.find(PathToUtf8(destination.lexically_normal().make_preferred())), std::string::npos) << error;
}

// The project's database leads an earlier GUID to a file of a package. One material names the file by it and one by the
// GUID that the file has. The game finds the file by both, and the package ships it once.
TEST_F(PackagedAssetManifestTest, TheGameFindsAPackageFileByEachOfItsGuids)
{
    const fs::path package = Project / "Packages/art-pack";
    WriteFile(package / "package.json", R"({ "name": "art-pack", "version": "1.0.0" })");
    WriteFile(package / "Assets/Blue.svg", ReadFile(Assets / "Image.svg"));
    WriteFile(Project / "Packages/manifest.json", R"({ "dependencies": { "art-pack": "embedded" } })");
    const PackageResolution resolution = PackageResolver::Resolve(Project);
    ASSERT_TRUE(resolution.Errors.empty()) << resolution.Errors[0];
    ASSERT_EQ(MountResolvedPackages(Engine.GetAssetManager(), resolution, Project / ".Cache/AssetDatabase").size(), 1u);
    Engine.GetAssetManager().WaitForStartupScan("art-pack");
    const GUID own = Registry().GetAssetGUID(package / "Assets/Blue.svg");
    ASSERT_FALSE(own.IsNull());
    const GUID earlier = GUID::Derive(own, "the name before a rename");
    ASSERT_TRUE(Registry().AddRedirect(earlier, own));
    ASSERT_NO_FATAL_FAILURE(AddMaterial("Earlier", earlier));
    ASSERT_NO_FATAL_FAILURE(AddMaterial("Own", own));
    ASSERT_NO_FATAL_FAILURE(Export());

    AssetManager player;
    ASSERT_NO_FATAL_FAILURE(OpenExport(player));
    const fs::path shipped = Output / "Packages/art-pack/Assets";
    ASSERT_TRUE(player.RegisterSource(MakePackageMount("art-pack", shipped)));
    for (const GUID& guid : {earlier, own})
    {
        SCOPED_TRACE(guid == own ? "the GUID of the file" : "the earlier GUID");
        AssetMetadata found;
        ASSERT_TRUE(player.GetRegistry().TryGetAssetMetadata(guid, found));
        EXPECT_EQ(NameOf(found), "Blue.svg");
        EXPECT_EQ(player.GetRegistry().ResolveGuid(guid), own);
    }
    const std::string rows = ToLowerAscii(ReadFile(shipped / ".assetmanifest"));
    const size_t first = rows.find("blue.svg");
    ASSERT_NE(first, std::string::npos);
    EXPECT_EQ(rows.find("blue.svg", first + 1), std::string::npos) << rows;
    player.Shutdown();
}

// The export of a project with renamed assets. The parameter: the rename is in this session, or an earlier session left
// its redirect in the project's database.
class PackagedRenameTest : public PackagedAssetManifestTest, public testing::WithParamInterface<bool>
{
protected:
    struct RenamedFile
    {
        const char* From;
        const char* To;
        AssetType Type;
    };
    // Gives each file of `files` (now at From) its new name.
    void Rename(std::initializer_list<RenamedFile> files)
    {
        if (!GetParam())
        {
            for (const RenamedFile& file : files)
            {
                ASSERT_TRUE(Registry().RegisterAssetByPath(Assets / file.From).IsOk());
                fs::rename(Assets / file.From, Assets / file.To);
                ASSERT_TRUE(Engine.GetAssetManager().RenameAssetPath(Assets / file.From, Assets / file.To));
            }
            return;
        }
        Engine.Shutdown();
        std::string database = std::string(kShipEveryAsset);
        for (const RenamedFile& file : files)
        {
            fs::rename(Assets / file.From, Assets / file.To);
            const std::string row = GuidOfPath(file.To).ToString();
            database += "{\"guid\":\"" + row + "\",\"path\":\"" + file.To + "\",\"type\":\"" +
                        AssetTypeToString(file.Type) + "\",\"missing\":false}\n{\"redirect_from\":\"" +
                        GuidOfPath(file.From).ToString() + "\",\"redirect_to\":\"" + row + "\"}\n";
        }
        WriteFile(Project / "AssetDatabase.assetdb", database);
        fs::remove_all(Project / ".Cache");
        StartEngine();
    }
    static GUID GuidOfPath(std::string_view path)
    {
        return AssetRegistry::DeriveGuidForSourcePath(kAssetSourceAliasProject, path);
    }
    // The GUIDs by which files of the project can name a renamed asset: the one from before the rename, the one that the
    // asset has, and the one that a save writes for the first.
    std::array<GUID, 3> GuidsOf(const RenamedFile& file)
    {
        const GUID before = GuidOfPath(file.From);
        return {before, Registry().GetAssetGUID(Assets / file.To), Registry().ResolveGuid(before)};
    }
};

// Materials name the texture by each of its GUIDs. The game finds the texture, and a part of the model, by all of them.
TEST_P(PackagedRenameTest, TheGameFindsARenamedAssetByEachOfItsGuids)
{
    constexpr RenamedFile kTexture{"Red.svg", "Blue.svg", AssetType::Texture};
    constexpr RenamedFile kModel{"Model.obj", "House.obj", AssetType::Model};
    WriteFile(Assets / kTexture.From, ReadFile(Assets / "Image.svg"));
    ASSERT_NO_FATAL_FAILURE(Rename({kTexture, kModel}));
    WriteFile(Assets / "Drafts" / "Secret.svg", ReadFile(Assets / "Image.svg"));
    ASSERT_TRUE(Registry().RegisterAssetByPath(Assets / "Drafts" / "Secret.svg").IsOk());
    ASSERT_TRUE(Registry().SetSourceFolderShipRule(kAssetSourceAliasProject, "Drafts", "never"));
    ASSERT_TRUE(Registry().RegisterSubassetDeriveKeys(Assets / kModel.To, {"clip:Walk"}));
    const std::array<GUID, 3> textureGuids = GuidsOf(kTexture);
    const std::array<GUID, 3> modelGuids = GuidsOf(kModel);
    for (size_t i = 0; i < textureGuids.size(); ++i)
    {
        ASSERT_NO_FATAL_FAILURE(AddMaterial("Wall" + std::to_string(i), textureGuids[i]));
    }
    ASSERT_NO_FATAL_FAILURE(Export());

    const std::string shipped = ToLowerAscii(ReadFile(Output / "Assets/.assetmanifest"));
    EXPECT_NE(shipped.find("blue.svg"), std::string::npos) << "control";
    for (const char* name : {"Drafts", "Secret", kTexture.From, kModel.From})
        EXPECT_EQ(shipped.find(ToLowerAscii(name)), std::string::npos)
            << name << " does not ship, but the game names it";

    AssetManager player;
    ASSERT_NO_FATAL_FAILURE(OpenExport(player));
    const AssetRegistry& game = player.GetRegistry();
    for (size_t i = 0; i < textureGuids.size(); ++i)
    {
        SCOPED_TRACE(i);
        AssetMetadata found;
        ASSERT_TRUE(game.TryGetAssetMetadata(textureGuids[i], found));
        EXPECT_EQ(NameOf(found), kTexture.To);
        ASSERT_TRUE(game.TryGetAssetMetadata(modelGuids[i], found));
        EXPECT_EQ(NameOf(found), kModel.To);
        EXPECT_EQ(game.ResolveGuid(GUID::Derive(modelGuids[i], "clip:Walk")),
                  GUID::Derive(found.Guid, "clip:Walk"));
    }
    std::string usage;
    EXPECT_TRUE(game.TryGetMetaValue(Output / "Assets" / kTexture.To, kTextureUsageMetaKey, usage));
    EXPECT_EQ(usage, TextureCookUsageMetaValue(TextureCookUsage::Normal)) << "the slot that the materials bind it to";
    player.Shutdown();
}

// A scene saved before the rename names the material by its old GUID and path, and one saved after it by the new ones.
// The game reads both, and the material is there.
TEST_P(PackagedRenameTest, TheGameFindsARenamedAssetForASceneSavedBeforeTheRenameAndForOneSavedAfterIt)
{
    constexpr RenamedFile kMaterial{"Red.material", "Blue.material", AssetType::Material};
    WriteFile(Assets / kMaterial.From,
              R"({"schemaVersion": 3, "materialName": "Wall", "lightingModel": "StandardPBR"})");
    ASSERT_NO_FATAL_FAILURE(Rename({kMaterial}));
    const auto addScene = [this](const char* name, const char* materialPath) {
        WriteFile(Assets / name, "[scene name=\"Wall\" version=1]\n\n[entity id=\"wall\"]\n"
                                 "MeshRenderer.material = [path=\"" + std::string(materialPath) + "\" guid=\"" +
                                     GuidOfPath(materialPath).ToString() + "\"]\n");
        ASSERT_TRUE(Registry().RegisterAssetByPath(Assets / name).IsOk());
    };
    ASSERT_NO_FATAL_FAILURE(addScene("SavedBefore.scene", kMaterial.From));
    ASSERT_NO_FATAL_FAILURE(addScene("SavedAfter.scene", kMaterial.To));
    ASSERT_NO_FATAL_FAILURE(Export());

    AssetManager player;
    ASSERT_NO_FATAL_FAILURE(OpenExport(player));
    for (const char* scene : {"SavedBefore.scene", "SavedAfter.scene"})
    {
        SCOPED_TRACE(scene);
        GUID material;
        ASSERT_NO_FATAL_FAILURE(ReadMaterialOfExportedScene(player, scene, material));
        AssetMetadata found;
        ASSERT_TRUE(player.GetRegistry().TryGetAssetMetadata(material, found)) << material.ToString();
        EXPECT_EQ(NameOf(found), kMaterial.To);
    }
    player.Shutdown();
}

// The export cooks a renamed texture as its materials use it: a Mask material names one by its old GUID, and another
// material names one by the new path only. The project's cache gets the cooked file under the name that the editor
// reads, so the next export does not cook it again.
TEST_P(PackagedRenameTest, ARenamedTextureShipsCookedForItsMaterialsAndStaysInTheProjectsCache)
{
    constexpr RenamedFile kLeaves{"Leaves.tga", "Needles.tga", AssetType::Texture};
    constexpr RenamedFile kBark{"Bark.tga", "Rind.tga", AssetType::Texture};
    // 8x8 pixels of 32 bits. The alpha is half in one column and full in the next.
    std::string image("\0\0\2\0\0\0\0\0\0\0\0\0\x08\0\x08\0\x20\x28", 18);
    for (int pixel = 0; pixel < 64; ++pixel)
        image += pixel % 2 == 0 ? "\x20\x80\x40\x7f" : "\x20\x80\x40\xff";
    WriteFile(Assets / kLeaves.From, image);
    WriteFile(Assets / kBark.From, image);
    ASSERT_NO_FATAL_FAILURE(Rename({kLeaves, kBark}));
    ASSERT_NO_FATAL_FAILURE(AddMaterialWithFields(
        "Tree", "\"alphaMode\": \"Mask\", \"properties\": {\"alphaCutoff\": 0.4}, \"textures\": {\"albedoMap\": \"" +
                    GuidOfPath(kLeaves.From).ToString() + "\"}"));
    ASSERT_NO_FATAL_FAILURE(
        AddMaterialWithFields("Trunk", "\"textures\": {\"normalMap\": \"" + std::string(kBark.To) + "\"}"));
    ASSERT_NO_FATAL_FAILURE(Export());

    AssetManager player;
    ASSERT_NO_FATAL_FAILURE(OpenExport(player));
    const auto shippedValue = [&](const RenamedFile& file, const char* key) {
        std::string value;
        (void)player.GetRegistry().TryGetMetaValue(Output / "Assets" / file.To, key, value);
        return value;
    };
    EXPECT_EQ(shippedValue(kLeaves, kTextureAlphaCoverageMetaKey), kTextureAlphaCoverageDefault);
    EXPECT_EQ(shippedValue(kLeaves, kTextureAlphaCutoffMetaKey), TextureAlphaCutoffMetaValue(0.4f));
    EXPECT_EQ(shippedValue(kBark, kTextureUsageMetaKey), TextureCookUsageMetaValue(TextureCookUsage::Normal));
    for (const RenamedFile& file : {kLeaves, kBark})
    {
        SCOPED_TRACE(file.To);
        const std::string cooked = shippedValue(file, kTexturePackagedMetaKey);
        ASSERT_FALSE(cooked.empty());
        EXPECT_TRUE(cooked.starts_with(Registry().GetAssetGUID(Assets / file.To).ToString())) << cooked;
        EXPECT_TRUE(fs::exists(Project / ".Cache" / AssetDatabase::kTextureCacheDirectoryName / cooked)) << cooked;
    }
    player.Shutdown();
}

// A terrain asks for its packaged height pages by the GUID that its scene has for the heightmap.
TEST_P(PackagedRenameTest, ATerrainOpensThePagesOfARenamedHeightmapByEachOfItsGuids)
{
    constexpr RenamedFile kHeightmap{"Hills.r32", "Dunes.r32", AssetType::TerrainHeightmap};
    // A square file needs no import grid.
    const std::vector<float> samples(257 * 257, 100.0f);
    WriteFile(Assets / kHeightmap.From,
              {reinterpret_cast<const char*>(samples.data()), samples.size() * sizeof(float)});
    ASSERT_NO_FATAL_FAILURE(Rename({kHeightmap}));
    ASSERT_NO_FATAL_FAILURE(Export());

    FileSystem::ContentSources packed;
    std::string error;
    ASSERT_TRUE(packed.AddArchive(Output / FileSystem::kContentArchiveFileName, Output, error)) << error;
    FileSystem::MountContent(std::move(packed));
    {
        TerrainECS::HeightPageStoreLoader loader;
        loader.SetLocation({.CacheDirectory = {}, .PackagedDirectory = Output / "Assets/Cooked/Terrain"});
        for (const GUID& guid : GuidsOf(kHeightmap))
            EXPECT_NE(loader.Store(guid, 0, "Island"), nullptr) << guid.ToString();
    }
    FileSystem::MountContent({});
}

// The project's cache names the surface pages of a scene by the GUID of its record. The package has them under the GUID
// of the manifest.
TEST_P(PackagedRenameTest, ARenamedSceneShipsTheSurfacePagesOfItsTerrain)
{
    constexpr RenamedFile kScene{"Town.scene", "City.scene", AssetType::Scene};
    WriteFile(Assets / kScene.From, "[scene name=\"Town\" version=1]\n");
    ASSERT_NO_FATAL_FAILURE(Rename({kScene}));
    const GUID recorded = Registry().GetAssetGUID(Assets / kScene.To);
    const std::string terrain = "-0123456789abcdef";
    WriteFile(Project / ".Cache/TerrainPages" / (recorded.ToString() + terrain + "-splat-00000000000000aa.gepage"),
              "pages");
    ASSERT_NO_FATAL_FAILURE(Export());

    AssetManager player;
    ASSERT_NO_FATAL_FAILURE(OpenExport(player));
    const GUID shipped = player.GetRegistry().GetAssetGUID(Output / "Assets" / kScene.To);
    player.Shutdown();
    std::string error;
    const auto archive = FileSystem::ContentArchive::Open(Output / FileSystem::kContentArchiveFileName, error);
    ASSERT_TRUE(archive.has_value()) << error;
    EXPECT_TRUE(archive->Contains("Assets/Cooked/Terrain/" + shipped.ToString() + terrain + ".geterrain"));
}

INSTANTIATE_TEST_SUITE_P(, PackagedRenameTest, testing::Bool(), [](const auto& parameter) {
    return parameter.param ? "RenamedInAnEarlierSession" : "RenamedInThisSession";
});

TEST_F(PackagedAssetManifestTest, RuntimeSettingsSurviveExportAndPlayerManifestMount)
{
    auto& registry = Engine.GetAssetManager().GetRegistry();
    const auto lowGuid = registry.GetAssetGUID(Assets / "Low.obj");
    ASSERT_FALSE(lowGuid.IsNull());
    const auto slot = EncodeLodSlotValue("Low.obj", lowGuid);
    const std::vector<ExpectedSetting> settings = {
        {"Sound.wav", "audio.loadPolicy", "Stream"},
        {"Sound.wav", "audio.allowVirtualization", "false"},
        {"Model.obj", "assets.lod.slot1", slot},
        {"Model.obj", "assets.lod.slot2", slot},
        {"Model.obj", "assets.lod.slot3", slot},
        {"Model.obj", "assets.model.rigKind", "none"},
        {"Image.svg", "assets.texture.svgRasterSize", "64"},
        {"Model.obj", "assets.lod.generate", "false"},
        {"Model.obj", "assets.lod.impostor", "1"},
        {"Image.svg", "assets.texture.filter", "point"},
    };
    for (const auto& setting : settings)
        ASSERT_TRUE(registry.SetMetaValue(Assets / setting.Asset, setting.Key, setting.Value)) << setting.Key;
    // Then only the LOD slots of Model.obj make Low.obj ship.
    ASSERT_TRUE(registry.SetMetaValue(Assets / "Low.obj", std::string(ShipRules::kAssetMetaKey), "inferred"));
    ASSERT_NO_FATAL_FAILURE(Export());
    // The export stages the moon picture, and the pack takes it into the packed file with no loose copy.
    std::string archiveError;
    const auto archive = FileSystem::ContentArchive::Open(Output / FileSystem::kContentArchiveFileName, archiveError);
    ASSERT_TRUE(archive.has_value()) << archiveError;
    EXPECT_TRUE(archive->Contains(std::string("Assets/") + Rendering::kSkyMoonFullTextureRelativePath));
    EXPECT_FALSE(fs::exists(Output / "Assets" / Rendering::kSkyMoonFullTextureRelativePath));
    AssetManager playerAssets;
    ASSERT_NO_FATAL_FAILURE(OpenExport(playerAssets));
    const auto& playerRegistry = playerAssets.GetRegistry();
    EXPECT_FALSE(playerRegistry.AcceptsDerivedRecords(Output / "Assets/Model.obj"));
    for (const auto& setting : settings)
    {
        SCOPED_TRACE(setting.Key);
        std::string value;
        EXPECT_TRUE(playerRegistry.TryGetMetaValue(Output / "Assets" / setting.Asset, setting.Key, value));
        EXPECT_EQ(value, setting.Value);
    }
    EXPECT_EQ(ModelAssetSettings::Load(playerRegistry, Output / "Assets/Model.obj").RigKind,
              ModelRigKind::NotHumanoid);

    // The game takes each LOD of the model from the model that the slot names.
    ASSERT_NO_FATAL_FAILURE(MountExport());
    {
        AssetManager::ScopedThreadAssetManager current(&playerAssets);
        const fs::path path = Output / "Assets/Model.obj";
        ModelAsset model(playerRegistry.GetAssetGUID(path), path);
        EXPECT_TRUE(model.Load());
        model.PostLoad();
        const auto& meshes = model.GetMeshes();
        EXPECT_TRUE(meshes.size() == 1u && meshes.front().ExtraLODVertices.size() == kMaxLodSlots);
    }
    FileSystem::MountContent({});
    playerAssets.Shutdown();
}
namespace
{
// An 8 by 8 TGA: 24 bits a pixel with no alpha channel, or 32 bits whose alpha is `alpha` but one texel of
// `lowestAlpha`.
std::string SmallTga(bool withAlpha, uint8_t alpha = 255, uint8_t lowestAlpha = 255)
{
    constexpr uint8_t kSide = 8;
    std::string bytes(18, '\0');
    bytes[2] = 2;
    bytes[12] = static_cast<char>(kSide);
    bytes[14] = static_cast<char>(kSide);
    bytes[16] = static_cast<char>(withAlpha ? 32 : 24);
    bytes[17] = static_cast<char>(withAlpha ? 0x28 : 0x20);
    for (int texel = 0; texel != kSide * kSide; ++texel)
    {
        bytes += {static_cast<char>(180), static_cast<char>(120), static_cast<char>(80)};
        if (withAlpha)
            bytes += static_cast<char>(texel == 9 ? lowestAlpha : alpha);
    }
    return bytes;
}
} // namespace

// The export records the alpha of each texture it cooks, and the Player reads it with no source left: a texture with
// no alpha channel is opaque at any cutoff, and one with an alpha channel has no record: the Player probes its source.
TEST_F(PackagedAssetManifestTest, AnExportRecordsTheAlphaOfACookedTextureAndThePlayerReadsItWithNoSource)
{
    auto& registry = Engine.GetAssetManager().GetRegistry();
    WriteFile(Assets / "Opaque.tga", SmallTga(false));
    WriteFile(Assets / "Cutout.tga", SmallTga(true, 255, 200));
    for (const char* texture : {"Opaque.tga", "Cutout.tga"})
    {
        registry.RegisterAsset(Assets / texture);
        // A classified texture: the export removes its source once the payload replaces it.
        ASSERT_TRUE(registry.SetMetaValue(Assets / texture, kTextureUsageMetaKey, "color")) << texture;
    }
    BuildSettings build;
    build.platformName = "Linux";
    build.projectRoot = Project;
    build.prebuiltPlayerDirectory = Runtime;
    build.outputDirectory = Output;
    build.compileScripts = false;
    build.buildConfiguration = "Release";
    build.playerConfig.gameName = "AlphaProbe";
    TestUtils::ExportWithoutMaterialCook pipeline;
    BuildProgress progress;
    ASSERT_TRUE(pipeline.Execute(build, [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);

    AssetManager playerAssets;
    ASSERT_TRUE(playerAssets.Initialize(Output / "Assets", nullptr,
                                         Temporary.Path() / "UserData/AssetDatabase.assetdb",
                                         Temporary.Path() / "UserData/.Cache/AssetDatabase"));
    const auto& playerRegistry = playerAssets.GetRegistry();
    std::string recorded;
    EXPECT_TRUE(playerRegistry.TryGetMetaValue(Output / "Assets/Opaque.tga", kTexturePackagedAlphaMetaKey, recorded));
    EXPECT_EQ(recorded, "none");
    // A TGA's lowest alpha is not known: the decode tier answers only a KTX2 container, as in the editor.
    EXPECT_FALSE(playerRegistry.TryGetMetaValue(Output / "Assets/Cutout.tga", kTexturePackagedAlphaMetaKey, recorded));

    const TextureAlphaFacts opaque = ReadTextureAlphaFacts(playerRegistry, Output / "Assets/Opaque.tga");
    const TextureAlphaFacts cutout = ReadTextureAlphaFacts(playerRegistry, Output / "Assets/Cutout.tga");
    for (const char* texture : {"Opaque.tga", "Cutout.tga"})
        EXPECT_FALSE(fs::exists(Output / "Assets" / texture)) << texture << " has a source to probe";
    EXPECT_TRUE(TextureAlphaIsUniformlyOpaque(opaque));
    EXPECT_TRUE(TextureAlphaCannotDiscard(opaque, 0.99f));
    EXPECT_FALSE(TextureAlphaIsUniformlyOpaque(cutout));
    EXPECT_FALSE(TextureAlphaCannotDiscard(cutout, 0.1f));
    playerAssets.Shutdown();

    // The record holds "none" and nothing else: any other value is no answer, and the Player probes the source.
    ASSERT_TRUE(registry.SetMetaValue(Assets / "Cutout.tga", kTexturePackagedAlphaMetaKey, "200"));
    const TextureAlphaFacts probed = ReadTextureAlphaFacts(registry, Assets / "Cutout.tga");
    EXPECT_FALSE(probed.NoAlphaSource);
    EXPECT_FALSE(TextureAlphaCannotDiscard(probed, 0.5f));
}

// An export ships the cooked form of a picture that a material uses, and not the picture. The game has only the row of
// the manifest for it, and the texture is there.
TEST_F(PackagedAssetManifestTest, ATextureThatShipsWithoutItsPictureHasAFile)
{
    constexpr size_t kTgaHeaderSize = 18;
    constexpr size_t kPictureSide = 8;
    std::string picture(kTgaHeaderSize, '\0');
    picture[2] = 2; // true color
    picture[12] = picture[14] = static_cast<char>(kPictureSide);
    picture[16] = 32; // bits of a pixel
    picture.append(kPictureSide * kPictureSide * 4, '\x80');
    WriteFile(Assets / "Bark.tga", picture);
    ASSERT_TRUE(Registry().RegisterAssetByPath(Assets / "Bark.tga").IsOk());
    const GUID bark = Registry().GetAssetGUID(Assets / "Bark.tga");
    ASSERT_NO_FATAL_FAILURE(AddMaterial("Trunk", bark));
    ASSERT_NO_FATAL_FAILURE(Export());

    // The engine opens the export as the Player does.
    Engine.Shutdown();
    ApplicationConfig game;
    game.WorkspaceDirectory = Temporary.Path() / "UserData";
    game.ContentDirectory = Output;
    game.AssetDirectory = (Output / "Assets").string();
    ASSERT_TRUE(Engine.Initialize(game));
    ASSERT_FALSE(FileSystem::ContentOrDiskHasFile(Output / "Assets/Bark.tga")) << "the export ships the picture";
    EXPECT_TRUE(Registry().HasAssetFile(bark));
    EXPECT_FALSE(Registry().HasAssetFile(GUID::Generate())) << "control";
    Engine.Shutdown();
    FileSystem::MountContent({}); // closes the packed file, which the end of the test removes
}

// The key by which the asset registry finds a path has no letter case, "ss" for "ß", and one sign for "é". The project,
// the package and the game have each file under the name that it has on disk.
struct ProjectNames
{
    const char* Case;
    std::string_view Project;
    std::string_view Folder;
    std::string_view Stem;
};

class PackagedNamesTest : public PackagedAssetManifestTest, public testing::WithParamInterface<ProjectNames>
{
protected:
    PackagedNamesTest() : PackagedAssetManifestTest(GetParam().Project) {}
    // The file with this extension, from the folder Assets.
    static std::string Named(std::string_view extension)
    {
        return std::string(GetParam().Folder) + "/" + std::string(GetParam().Stem) + std::string(extension);
    }
    void Add(std::string_view extension, std::string_view text)
    {
        const fs::path file = Assets / PathFromUtf8(Named(extension));
        WriteFile(file, text);
        ASSERT_TRUE(Registry().RegisterAssetByPath(file).IsOk());
    }
    // How a scene file names the asset with this extension.
    std::string Reference(std::string_view extension)
    {
        return "path=\"" + Named(extension) + "\" guid=\"" +
               Registry().GetAssetGUID(Assets / PathFromUtf8(Named(extension))).ToString() + "\"";
    }
    // Each asset of the test is at the path of its file under `assets`.
    static void ExpectNames(AssetRegistry& registry, const fs::path& assets)
    {
        for (const char* extension : {".Svg", ".Obj", ".Material", ".Prefab", ".Scene"})
        {
            SCOPED_TRACE(extension);
            const fs::path file = assets / PathFromUtf8(Named(extension));
            const GUID guid = registry.GetAssetGUID(file);
            AssetMetadata row;
            ASSERT_TRUE(registry.TryGetAssetMetadata(guid, row));
            EXPECT_EQ(PathToUtf8(row.Path), PathToUtf8(file));
            EXPECT_TRUE(registry.HasAssetFile(guid));
        }
    }
    static void ExpectModelLoads(AssetManager& assets, const fs::path& root)
    {
        const GUID guid = assets.GetRegistry().GetAssetGUID(root / PathFromUtf8(Named(".Obj")));
        const auto model = std::dynamic_pointer_cast<ModelAsset>(assets.LoadAssetAsync(guid).get());
        ASSERT_NE(model, nullptr);
        EXPECT_EQ(model->GetMeshCount(), 1u);
    }
};

constexpr ProjectNames kProjectNames[] = {
    {"Capitals", "My Game", "Big Walls", "Red Paint"},
    {"SharpS", "Gro\xC3\x9F" "es Spiel", "Stra\xC3\x9F" "en", "Wei\xC3\x9F"},
    {"AccentAsTwoSigns", "Cafe\xCC\x81", "The\xCC\x81" "a", "E\xCC\x81tage"},
};

INSTANTIATE_TEST_SUITE_P(Names, PackagedNamesTest, testing::ValuesIn(kProjectNames),
                         [](const testing::TestParamInfo<ProjectNames>& info) { return std::string(info.param.Case); });

TEST_P(PackagedNamesTest, TheGameHasEachFileUnderItsNameAndLoadsIt)
{
    ASSERT_NO_FATAL_FAILURE(Add(".Svg", ReadFile(Assets / "Image.svg")));
    ASSERT_NO_FATAL_FAILURE(Add(".Obj", ReadFile(Assets / "Model.obj")));
    ASSERT_NO_FATAL_FAILURE(Add(".Material", "{\"schemaVersion\": 3, \"materialName\": \"Wall\", "
                                             "\"lightingModel\": \"StandardPBR\", \"textures\": {\"normalMap\": \"" +
                                                 Named(".Svg") + "\"}}"));
    ASSERT_NO_FATAL_FAILURE(Add(".Prefab", "[prefab version=1]\n\n[entity id=\"root\"]\nMeshRenderer.material = [" +
                                               Reference(".Material") + "]\n"));
    ASSERT_NO_FATAL_FAILURE(Add(".Scene", "[scene name=\"Wall\" version=1]\n\n[resource id=\"p\" " +
                                              Reference(".Prefab") + "]\n[prefab id=\"placed\" source=\"p\"]\n"));
    const GUID material = Registry().GetAssetGUID(Assets / PathFromUtf8(Named(".Material")));
    {
        SCOPED_TRACE("the project");
        ASSERT_NO_FATAL_FAILURE(ExpectNames(Registry(), Assets));
        ASSERT_NO_FATAL_FAILURE(ExpectModelLoads(Engine.GetAssetManager(), Assets));
    }
    ASSERT_NO_FATAL_FAILURE(Export());

    SCOPED_TRACE("the game");
    AssetManager player;
    ASSERT_NO_FATAL_FAILURE(OpenExport(player));
    ASSERT_NO_FATAL_FAILURE(MountExport());
    ASSERT_NO_FATAL_FAILURE(ExpectNames(player.GetRegistry(), Output / "Assets"));
    ASSERT_NO_FATAL_FAILURE(ExpectModelLoads(player, Output / "Assets"));
    std::string usage;
    EXPECT_TRUE(player.GetRegistry().TryGetMetaValue(Output / "Assets" / PathFromUtf8(Named(".Svg")),
                                                     kTextureUsageMetaKey, usage));
    EXPECT_EQ(usage, TextureCookUsageMetaValue(TextureCookUsage::Normal)) << "the material names the picture by path";
    GUID placed;
    ASSERT_NO_FATAL_FAILURE(ReadMaterialOfExportedScene(player, PathFromUtf8(Named(".Scene")), placed));
    EXPECT_EQ(placed, material) << "the scene places the prefab, and the prefab has the material";
    player.Shutdown();
}
