// What a Web export ships from a project. The export script stages exactly the list the
// engine writes (StageWebExportContent), which is the desktop export's collection: the walk
// from the configured scenes plus the shippable-content filter, so a project's C# and C++
// sources and its Editor/ folders never reach a published web build (#2858); and its scenes
// ship as the desktop export ships them, without their editor-only components.

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/RecordedMeshBounds.h"
#include "Assets/RuntimeHumanoidProfile.h"
#include "Core/Application.h"
#include "Engine/Build/BuildPipeline.h"
#include "Engine/Build/EditorOnlyComponentNames.h"
#include "Engine/GameUI/GameUIHost.h"
#include "PlayerCacheScope.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "WebExportContent.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace
{

void WriteTextFile(const fs::path& path, const std::string& text)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << text;
}

// A glTF file of one triangle under the file's one material, `material` (glTF JSON).
std::string TriangleModel(const std::string& material)
{
    return R"({"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "materials": [)" + material + R"(],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "material": 0}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA"}]})";
}

// Copies each file of the content list in `scratch` to its place below `game`, as the export script does.
void CopyListedFiles(const fs::path& scratch, const fs::path& game)
{
    std::ifstream in(scratch / kWebExportContentListName, std::ios::binary);
    const nlohmann::json list = nlohmann::json::parse(in);
    for (const nlohmann::json& file : list.at("files"))
    {
        const fs::path staged = game / file.at("path").get<std::string>();
        fs::create_directories(staged.parent_path());
        fs::copy_file(file.at("source").get<std::string>(), staged);
    }
}

// Opens the content of a web game as its player does: the default file names, and .workspace as the workspace folder.
void OpenWebGame(AssetManager& player, const fs::path& game)
{
    ASSERT_TRUE(player.Initialize(game / kDefaultAssetDirectory, nullptr,
                                  game / ".workspace" / kDefaultAssetDatabaseFile,
                                  game / ".workspace" / kDefaultAssetDatabaseCacheDirectory));
    player.WaitForStartupScan();
}

// Opens the project and the editor's assets below `root`.
void OpenProject(AssetManager& assets, const fs::path& root)
{
    ASSERT_TRUE(assets.Initialize(root / "project" / "Assets", nullptr, root / "project" / "AssetDatabase.assetdb",
                                  root / "project" / ".Cache" / "AssetDatabase"));
    AssetSourceDesc editorSource{};
    editorSource.Alias = std::string(kAssetSourceAliasEditor);
    editorSource.Root = root / "editor" / "Assets";
    editorSource.RegisterFileWatcher = false;
    ASSERT_TRUE(assets.RegisterSource(editorSource));
    assets.WaitForStartupScan(std::string(kAssetSourceAliasEditor));
    assets.WaitForStartupScan();
}

} // namespace

TEST(WebExportContent, OnlyWhatTheScenesReachShipsWithoutSourcesEditorFoldersOrEditorOnlyComponents)
{
    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_web_export_content")};
    const fs::path projectAssets = root.Path() / "project" / "Assets";
    const fs::path editorAssets = root.Path() / "editor" / "Assets";
    WriteTextFile(projectAssets / "Textures" / "Rock.png", "PNGDATA");
    WriteTextFile(projectAssets / "Textures" / "Unused.png", "PNGDATA");
    WriteTextFile(projectAssets / "Scenes" / "Main.scene",
                  "[scene name=\"Main\" version=1]\n"
                  "[resource id=\"rock\" path=\"Textures/Rock.png\"]\n"
                  "\n"
                  "[entity id=\"e_1\"]\n"
                  "MeshRenderer.material = #rock\n"
                  "\n"
                  "[entity id=\"plan\"]\n"
                  "Markup.description = \"the team's private plan\"\n");
    WriteTextFile(projectAssets / "Scripts" / "Player.cs", "class Player {}");
    WriteTextFile(projectAssets / "Scripts" / "Native" / "AI.cpp", "int Think();");
    WriteTextFile(projectAssets / "Editor" / "MyTool.cs", "class MyTool {}");
    WriteTextFile(editorAssets / GameUIHost::kDefaultFontPath, "TTFDATA");
    WriteTextFile(editorAssets / kRuntimeHumanoidProfilePath, "{}");

    AssetManager assets;
    ASSERT_NO_FATAL_FAILURE(OpenProject(assets, root.Path()));

    BuildSettings settings;
    settings.scenes = {"Scenes/Main.scene"};
    const fs::path scratch = root.Path() / "scratch";
    std::vector<std::string> warnings;
    std::string error;
    ASSERT_TRUE(StageWebExportContent(assets, settings, projectAssets, scratch,
                                      EditorOnlyComponentNames::OfRegisteredComponents(), warnings, error)) << error;
    assets.Shutdown();

    std::ifstream in(scratch / kWebExportContentListName, std::ios::binary);
    const nlohmann::json list = nlohmann::json::parse(in);
    std::set<std::string> staged;
    fs::path sceneSource;
    for (const nlohmann::json& file : list.at("files"))
    {
        const fs::path source(file.at("source").get<std::string>());
        EXPECT_TRUE(fs::is_regular_file(source));
        staged.insert(file.at("path").get<std::string>());
        if (file.at("path") == "Assets/Scenes/Main.scene")
            sceneSource = source;
    }
    const std::set<std::string> expected = {
        ".workspace/AssetDatabase.assetdb",
        "Assets/Scenes/Main.scene",
        "Assets/Textures/Rock.png",
        std::string("Assets/") + GameUIHost::kDefaultFontPath,
        std::string("Assets/") + kRuntimeHumanoidProfilePath,
    };
    EXPECT_EQ(staged, expected);

    // The scene ships stripped, not as authored: the mark-up's note stays in the project.
    std::ifstream sceneIn(sceneSource, std::ios::binary);
    const std::string shipped((std::istreambuf_iterator<char>(sceneIn)), std::istreambuf_iterator<char>());
    EXPECT_NE(shipped.find("MeshRenderer.material"), std::string::npos) << shipped;
    EXPECT_EQ(shipped.find("the team's private plan"), std::string::npos) << shipped;
}

TEST(WebExportContent, AnAlwaysFolderShipsAndANeverChainFailsTheExport)
{
    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_web_export_ship_rules")};
    const fs::path projectAssets = root.Path() / "project" / "Assets";
    const fs::path editorAssets = root.Path() / "editor" / "Assets";
    WriteTextFile(projectAssets / "Textures" / "Rock.png", "PNGDATA");
    WriteTextFile(projectAssets / "Scenes" / "Main.scene",
                  "[scene name=\"Main\" version=1]\n"
                  "[resource id=\"rock\" path=\"Textures/Rock.png\"]\n"
                  "\n"
                  "[entity id=\"e_1\"]\n"
                  "MeshRenderer.material = #rock\n");
    WriteTextFile(projectAssets / "Data" / "units.json", "{}");
    WriteTextFile(editorAssets / GameUIHost::kDefaultFontPath, "TTFDATA");
    WriteTextFile(editorAssets / kRuntimeHumanoidProfilePath, "{}");

    AssetManager assets;
    ASSERT_NO_FATAL_FAILURE(OpenProject(assets, root.Path()));
    ASSERT_TRUE(assets.GetRegistry().SetSourceFolderShipRule(kAssetSourceAliasProject, "Data", "always"));

    BuildSettings settings;
    settings.scenes = {"Scenes/Main.scene"};
    const fs::path scratch = root.Path() / "scratch";
    std::vector<std::string> warnings;
    std::string error;
    ASSERT_TRUE(StageWebExportContent(assets, settings, projectAssets, scratch,
                                      EditorOnlyComponentNames::OfRegisteredComponents(), warnings, error)) << error;
    std::set<std::string> staged;
    {
        std::ifstream in(scratch / kWebExportContentListName, std::ios::binary);
        const nlohmann::json list = nlohmann::json::parse(in);
        for (const nlohmann::json& file : list.at("files"))
            staged.insert(file.at("path").get<std::string>());
    }
    EXPECT_EQ(staged.count("Assets/Data/units.json"), 1u) << testing::PrintToString(staged);

    ASSERT_TRUE(assets.GetRegistry().SetSourceFolderShipRule(kAssetSourceAliasProject, "Textures", "never"));
    EXPECT_FALSE(StageWebExportContent(assets, settings, projectAssets, scratch,
                                       EditorOnlyComponentNames::OfRegisteredComponents(), warnings, error));
    EXPECT_EQ(error, "Textures/Rock.png is set to Never ship (from its folder Textures/), but a shipped asset "
                     "uses it: Scenes/Main.scene -> Textures/Rock.png. Remove the reference, or change the rule.");
    assets.Shutdown();
}

// The web game finds each file by the GUIDs that the project's files name it by. The parameter: the project was closed
// and opened again after the renames.
class WebExportRenameTest : public testing::TestWithParam<bool>
{
};

TEST_P(WebExportRenameTest, TheGameFindsARenamedAssetByEachOfItsGuids)
{
    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_web_export_renames")};
    const fs::path projectAssets = root.Path() / "project" / "Assets";
    const fs::path editorAssets = root.Path() / "editor" / "Assets";
    const auto guidOf = [](std::string_view path)
    { return AssetRegistry::DeriveGuidForSourcePath(kAssetSourceAliasProject, path); };
    WriteTextFile(projectAssets / "Textures" / "Rock.png", "PNGDATA");
    WriteTextFile(projectAssets / "Textures" / "Grass.png", "PNGDATA");
    WriteTextFile(projectAssets / "Textures" / "Secret.png", "PNGDATA");
    WriteTextFile(projectAssets / "Scenes" / "Main.scene",
                  "[scene name=\"Main\" version=1]\n"
                  "[resource id=\"rock\" path=\"Textures/Rock.png\" guid=\"" +
                      guidOf("Textures/Rock.png").ToString() + "\"]\n"
                  "[resource id=\"grass\" path=\"Textures/Grass.png\" guid=\"" +
                      guidOf("Textures/Grass.png").ToString() + "\"]\n"
                  "\n"
                  "[entity id=\"e_1\"]\n"
                  "MeshRenderer.material = #rock\n"
                  "\n"
                  "[entity id=\"e_2\"]\n"
                  "MeshRenderer.material = #grass\n");
    WriteTextFile(editorAssets / GameUIHost::kDefaultFontPath, "TTFDATA");
    WriteTextFile(editorAssets / kRuntimeHumanoidProfilePath, "{}");

    AssetManager assets;
    ASSERT_NO_FATAL_FAILURE(OpenProject(assets, root.Path()));
    const auto rename = [&](const char* from, const char* to)
    {
        fs::rename(projectAssets / "Textures" / from, projectAssets / "Textures" / to);
        ASSERT_TRUE(assets.RenameAssetPath(projectAssets / "Textures" / from, projectAssets / "Textures" / to));
    };
    ASSERT_NO_FATAL_FAILURE(rename("Rock.png", "Stone.png"));
    ASSERT_NO_FATAL_FAILURE(rename("Grass.png", "Moss.png"));
    ASSERT_NO_FATAL_FAILURE(rename("Moss.png", "Fern.png"));
    ASSERT_NO_FATAL_FAILURE(rename("Secret.png", "Hidden.png"));
    if (GetParam())
    {
        ASSERT_TRUE(assets.GetRegistry().SaveToFile({}));
        assets.Shutdown();
        ASSERT_NO_FATAL_FAILURE(OpenProject(assets, root.Path()));
    }
    const GUID font = assets.GetRegistry().GetAssetGUID(editorAssets / GameUIHost::kDefaultFontPath);
    BuildSettings settings;
    settings.scenes = {"Scenes/Main.scene"};
    const fs::path scratch = root.Path() / "scratch";
    std::vector<std::string> warnings;
    std::string error;
    ASSERT_TRUE(StageWebExportContent(assets, settings, projectAssets, scratch,
                                      EditorOnlyComponentNames::OfRegisteredComponents(), warnings, error)) << error;
    assets.Shutdown();

    const fs::path game = root.Path() / "game";
    CopyListedFiles(scratch, game);
    std::ifstream databaseIn(game / ".workspace" / kDefaultAssetDatabaseFile, std::ios::binary);
    const std::string database((std::istreambuf_iterator<char>(databaseIn)), std::istreambuf_iterator<char>());
    for (const char* name : {"Secret", "Hidden", "Rock", "Grass", "Moss"})
        EXPECT_EQ(database.find(name), std::string::npos) << "a file that does not ship is named: " << database;

    const PlayerCacheScope noCache;
    AssetManager player;
    ASSERT_NO_FATAL_FAILURE(OpenWebGame(player, game));
    const auto fileOf = [&](const GUID& guid)
    {
        AssetMetadata found;
        return player.GetRegistry().TryGetAssetMetadata(guid, found)
                   ? PathToUtf8(found.Path.OnDisk().filename())
                   : "no file";
    };
    for (const char* path : {"Textures/Rock.png", "Textures/Stone.png"})
        EXPECT_EQ(fileOf(guidOf(path)), "Stone.png") << path;
    for (const char* path : {"Textures/Grass.png", "Textures/Fern.png"})
        EXPECT_EQ(fileOf(guidOf(path)), "Fern.png") << path;
    EXPECT_EQ(fileOf(font), PathToUtf8(fs::path(GameUIHost::kDefaultFontPath).filename()));
    player.Shutdown();
}

INSTANTIATE_TEST_SUITE_P(, WebExportRenameTest, testing::Bool(), [](const auto& parameter) {
    return parameter.param ? "RenamedInAnEarlierSession" : "RenamedInThisSession";
});

// The web game cannot load a scene that does not parse, so the export stops and names it.
TEST(WebExportContent, ASceneThatTheGameCannotLoadStopsTheExport)
{
    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_web_export_scene")};
    const fs::path projectAssets = root.Path() / "project" / "Assets";
    WriteTextFile(projectAssets / "Scenes" / "Main.scene", "<<<<<<< HEAD\n[scene name=\"Main\" version=1]\n");
    WriteTextFile(root.Path() / "editor" / "Assets" / GameUIHost::kDefaultFontPath, "TTFDATA");
    WriteTextFile(root.Path() / "editor" / "Assets" / kRuntimeHumanoidProfilePath, "{}");
    AssetManager assets;
    ASSERT_NO_FATAL_FAILURE(OpenProject(assets, root.Path()));

    BuildSettings settings;
    settings.scenes = {"Scenes/Main.scene"};
    std::vector<std::string> warnings;
    std::string error;
    EXPECT_FALSE(StageWebExportContent(assets, settings, projectAssets, root.Path() / "scratch",
                                       EditorOnlyComponentNames::OfRegisteredComponents(), warnings, error));
    assets.Shutdown();
    EXPECT_TRUE(error.starts_with("The exported game cannot load the scene Scenes/Main.scene.")) << error;
}

// The web cook has no compiler at run time, so the export writes the set of each shipped imported material that turns
// on a lobe for it (--imported-materials): a shipped model with sheen gives one set, a plain model gives none.
TEST(WebExportContent, AShippedModelWithSheenWritesOneImportedMaterialSetAndAPlainModelNone)
{
    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_web_export_imported_sets")};
    const fs::path projectAssets = root.Path() / "project" / "Assets";
    const fs::path editorAssets = root.Path() / "editor" / "Assets";
    WriteTextFile(projectAssets / "Models" / "Sheen.gltf",
                  TriangleModel(R"({"extensions": {"KHR_materials_sheen": {"sheenColorFactor": [1, 1, 1]}}})"));
    WriteTextFile(projectAssets / "Models" / "Plain.gltf", TriangleModel(R"({"name": "Plain"})"));
    WriteTextFile(projectAssets / "Scenes" / "Plain.scene", "[scene name=\"Plain\" version=1]\n\n[entity id=\"e_1\"]\n"
                                                            "MeshRenderer.meshAsset = [path=\"Models/Plain.gltf\"]\n");
    WriteTextFile(projectAssets / "Scenes" / "Both.scene", "[scene name=\"Both\" version=1]\n\n[entity id=\"e_1\"]\n"
                                                           "MeshRenderer.meshAsset = [path=\"Models/Plain.gltf\"]\n"
                                                           "[entity id=\"e_2\"]\n"
                                                           "MeshRenderer.meshAsset = [path=\"Models/Sheen.gltf\"]\n");
    WriteTextFile(editorAssets / GameUIHost::kDefaultFontPath, "TTFDATA");
    WriteTextFile(editorAssets / kRuntimeHumanoidProfilePath, "{}");

    AssetManager assets;
    ASSERT_NO_FATAL_FAILURE(OpenProject(assets, root.Path()));

    BuildSettings settings;
    settings.scenes = {"Scenes/Plain.scene"};
    const fs::path plainScratch = root.Path() / "plain";
    std::vector<std::string> warnings;
    std::string error;
    ASSERT_TRUE(StageWebExportContent(assets, settings, projectAssets, plainScratch,
                                      EditorOnlyComponentNames::OfRegisteredComponents(), warnings, error)) << error;
    EXPECT_FALSE(fs::exists(plainScratch / kWebExportImportedMaterialsName));

    settings.scenes = {"Scenes/Both.scene"};
    const fs::path bothScratch = root.Path() / "both";
    ASSERT_TRUE(StageWebExportContent(assets, settings, projectAssets, bothScratch,
                                      EditorOnlyComponentNames::OfRegisteredComponents(), warnings, error)) << error;
    assets.Shutdown();
    for (const std::string& warning : warnings)
        EXPECT_FALSE(warning.starts_with("Imported materials")) << warning;
    std::vector<std::string> sets;
    std::error_code ec;
    for (const fs::directory_entry& entry : fs::directory_iterator(bothScratch / kWebExportImportedMaterialsName, ec))
        sets.push_back(entry.path().filename().string());
    ASSERT_EQ(sets.size(), 1u) << ec.message();
    EXPECT_TRUE(sets[0].starts_with("engine-default-pbr-")) << sets[0];
}

// The web game knows the size of a model before it downloads the file, as an exported desktop game does.
TEST(WebExportContent, TheWebGameKnowsTheBoxOfEachMeshOfAShippedModel)
{
    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_web_export_mesh_boxes")};
    const fs::path projectAssets = root.Path() / "project" / "Assets";
    const fs::path editorAssets = root.Path() / "editor" / "Assets";
    WriteTextFile(projectAssets / "Models" / "Triangle.gltf", TriangleModel(R"({"name": "Plain"})"));
    WriteTextFile(projectAssets / "Scenes" / "Main.scene",
                  "[scene name=\"Main\" version=1]\n\n[entity id=\"e_1\"]\n"
                  "MeshRenderer.meshAsset = [path=\"Models/Triangle.gltf\"]\n");
    WriteTextFile(editorAssets / GameUIHost::kDefaultFontPath, "TTFDATA");
    WriteTextFile(editorAssets / kRuntimeHumanoidProfilePath, "{}");
    AssetManager assets;
    ASSERT_NO_FATAL_FAILURE(OpenProject(assets, root.Path()));
    const GUID model = assets.GetRegistry().GetAssetGUID(projectAssets / "Models" / "Triangle.gltf");
    BuildSettings settings;
    settings.scenes = {"Scenes/Main.scene"};
    const fs::path scratch = root.Path() / "scratch";
    std::vector<std::string> warnings;
    std::string error;
    ASSERT_TRUE(StageWebExportContent(assets, settings, projectAssets, scratch,
                                      EditorOnlyComponentNames::OfRegisteredComponents(), warnings, error)) << error;
    assets.Shutdown();

    CopyListedFiles(scratch, root.Path() / "game");
    const PlayerCacheScope noCache;
    AssetManager player;
    ASSERT_NO_FATAL_FAILURE(OpenWebGame(player, root.Path() / "game"));
    std::string text;
    ASSERT_TRUE(player.GetRegistry().TryGetDerivedValue(model, kMeshBoundsDerivedKey, text));
    const std::vector<RecordedMeshBounds> meshes = DecodeMeshBounds(text);
    ASSERT_EQ(meshes.size(), 1u);
    const Mathematics::AABB box = meshes.front().Box.ToAABB();
    EXPECT_EQ(box, (Mathematics::AABB{{-1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}})) << "the import mirrors X";
    player.Shutdown();
}
