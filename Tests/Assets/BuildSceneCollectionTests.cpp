// What a build ships for a scene. The export walks the dependency graph from each
// built scene, so an asset the scene loads but the walk never reaches is missing from
// the package, and the packaged Player fails to load the scene (#2652). A scene names
// the prefabs its [prefab ...] instances spawn in [resource] headers.

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/TexturePackageCook.h"
#include "EngineLogCapture.h"
#include "FileSystem/FileOpenRecorder.h"
#include "FileSystem/FileSystem.h"
#include "ScopedDeepTempDir.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>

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

class BuildSceneCollection : public ::testing::Test
{
  protected:
    void SetUp() override { fs::create_directories(m_ProjectAssets); }

    void TearDown() override { m_AssetManager.Shutdown(); }

    void Mount()
    {
        ASSERT_TRUE(m_AssetManager.Initialize(m_ProjectAssets, nullptr,
                                              m_Root.Path() / "project" / "AssetDatabase.assetdb",
                                              m_Root.Path() / "project" / ".Cache" / "AssetDatabase"));
        m_AssetManager.WaitForStartupScan();
    }

    GUID GuidOf(const fs::path& file) { return m_AssetManager.GetRegistry().GetAssetGUID(file); }

    const TestUtils::ScopedTempDir m_Root{TestUtils::MakeUniqueTempDirectory("ge_build_scene_collect")};
    const fs::path m_ProjectAssets = m_Root.Path() / "project" / "Assets";
    AssetManager m_AssetManager;
};

std::string Prefab(const std::string& name, const std::string& texturePath)
{
    return "[prefab name=\"" + name + "\" version=1]\n"
           "[entity id=\"root\"]\n"
           "Name.value = \"" + name + "\"\n"
           "MeshRenderer.material = [path=\"" + texturePath + "\"]\n";
}

// A GUID that no file of a test has.
constexpr const char* kUnknownTexture = "0badc0de-0000-4000-8000-000000000003";

// A material whose albedo entry names the texture `guid` and the path `texturePath`.
std::string MaterialWithAlbedo(const std::string& guid, const std::string& texturePath)
{
    return R"({"schemaVersion":3,"textures":{"albedoMap":{"guid":")" + guid + R"(","path":")" + texturePath +
           R"("}}})";
}

// A scene with one entity whose renderer names the material at `materialPath`.
std::string SceneWithMaterial(const std::string& name, const std::string& materialPath)
{
    return "[scene name=\"" + name + "\" version=1]\n"
           "[entity id=\"rock\"]\n"
           "MeshRenderer.material = [path=\"" + materialPath + "\"]\n";
}

// How many manifest entries stage at `outputPath`.
std::ptrdiff_t ShipCount(const AssetManifest& manifest, const std::string& outputPath)
{
    return std::count_if(manifest.entries.begin(), manifest.entries.end(),
                         [&outputPath](const AssetManifestEntry& entry) { return PathToUtf8(entry.outputPath) == outputPath; });
}

} // namespace

TEST_F(BuildSceneCollection, PrefabsAScenesInstancesSpawnShipWithWhatTheyReference)
{
    // A path-only reference: the resource names its prefab by path only, and the prefab
    // names its own content. A second resource carries the GUID the editor's save heals in.
    WriteTextFile(m_ProjectAssets / "Textures" / "Well.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Textures" / "Rock.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Prefabs" / "Env" / "Well.prefab", Prefab("Well", "Textures/Well.png"));
    WriteTextFile(m_ProjectAssets / "Prefabs" / "Rock.prefab", Prefab("Rock", "Textures/Rock.png"));
    WriteTextFile(m_ProjectAssets / "Scenes" / "Lake.scene", "[scene name=\"Lake\" version=1]\n");
    Mount();
    const GUID wellGuid = GuidOf(m_ProjectAssets / "Prefabs" / "Env" / "Well.prefab");
    const GUID rockGuid = GuidOf(m_ProjectAssets / "Prefabs" / "Rock.prefab");
    const GUID wellTextureGuid = GuidOf(m_ProjectAssets / "Textures" / "Well.png");
    const GUID rockTextureGuid = GuidOf(m_ProjectAssets / "Textures" / "Rock.png");
    ASSERT_FALSE(wellGuid.IsNull());
    ASSERT_FALSE(rockGuid.IsNull());
    ASSERT_FALSE(wellTextureGuid.IsNull());
    ASSERT_FALSE(rockTextureGuid.IsNull());
    WriteTextFile(m_ProjectAssets / "Scenes" / "Lake.scene",
                  "[scene name=\"Lake\" version=1]\n"
                  "[resource id=\"well\" path=\"Prefabs/Env/Well.prefab\"]\n"
                  "[resource id=\"rock\" path=\"Prefabs/Rock.prefab\" guid=\"" + rockGuid.ToString() + "\"]\n"
                  "\n"
                  "[prefab id=\"well_0\" source=\"well\"]\n"
                  "Transform.position = (0, 0, 0)\n"
                  "\n"
                  "[prefab id=\"rock_0\" source=\"rock\"]\n"
                  "Transform.position = (4, 0, 0)\n");

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Lake.scene"});

    const AssetManifestEntry* well = manifest.FindByGuid(wellGuid);
    ASSERT_NE(well, nullptr) << "the prefab a resource names by path did not ship";
    EXPECT_EQ(well->outputPath.generic_string(), "Assets/Prefabs/Env/Well.prefab");
    const AssetManifestEntry* rock = manifest.FindByGuid(rockGuid);
    ASSERT_NE(rock, nullptr) << "the prefab a resource names by GUID did not ship";
    EXPECT_EQ(rock->outputPath.generic_string(), "Assets/Prefabs/Rock.prefab");
    // A nested prefab is read from its file in this collection, and its entry keeps the edges read.
    for (const AssetManifestEntry* prefab : {well, rock})
    {
        ASSERT_TRUE(prefab->dependencyEdges.has_value()) << prefab->outputPath << " has no record of its edges";
        EXPECT_FALSE(prefab->dependencyEdges->empty()) << prefab->outputPath << " has no edge to its texture";
    }
    EXPECT_NE(manifest.FindByGuid(wellTextureGuid), nullptr) << "what the spawned prefab names did not ship";
    EXPECT_NE(manifest.FindByGuid(rockTextureGuid), nullptr) << "what the spawned prefab names did not ship";
    EXPECT_TRUE(manifest.unresolvedDependencies.empty());
}

TEST_F(BuildSceneCollection, DataFileShipsTheJsonSvgAndAnimItNamesByPath)
{
    // A game reads a data file by path, and the data file names other assets by path.
    // A string that only mentions a file in a sentence does not ship it.
    WriteTextFile(m_ProjectAssets / "Textures" / "Portrait.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Maps" / "lake.json", "{}");
    WriteTextFile(m_ProjectAssets / "Icons" / "attack.svg", "<svg xmlns=\"http://www.w3.org/2000/svg\"/>");
    WriteTextFile(m_ProjectAssets / "Animations" / "Cast.anim", "{\"channels\": []}");
    WriteTextFile(m_ProjectAssets / "Maps" / "old.json", "{}");
    WriteTextFile(m_ProjectAssets / "Data" / "units.json",
                  "{\"portrait\": \"Textures/Portrait.png\", \"map\": \"Maps/lake.json\",\n"
                  " \"icon\": \"Icons/attack.svg\", \"cast\": \"Animations/Cast.anim\",\n"
                  " \"note\": \"The first layout used Maps/old.json\"}\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Lake.scene",
                  "[scene name=\"Lake\" version=1]\n"
                  "[resource id=\"units\" path=\"Data/units.json\"]\n");
    Mount();

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Lake.scene"});

    EXPECT_EQ(ShipCount(manifest, "Assets/Data/units.json"), 1);
    EXPECT_EQ(ShipCount(manifest, "Assets/Textures/Portrait.png"), 1);
    EXPECT_EQ(ShipCount(manifest, "Assets/Maps/lake.json"), 1);
    EXPECT_EQ(ShipCount(manifest, "Assets/Icons/attack.svg"), 1);
    EXPECT_EQ(ShipCount(manifest, "Assets/Animations/Cast.anim"), 1);
    EXPECT_EQ(ShipCount(manifest, "Assets/Maps/old.json"), 0);
}

TEST_F(BuildSceneCollection, DataFileShipsNothingForAMissingFileAPathOutsideTheMountsOrANameBesideIt)
{
    // A string ships a file only when the whole string is the path of an existing asset in a mount. The export
    // does not look in the folder of the data file.
    WriteTextFile(m_ProjectAssets / "Data" / "Beside.png", "PNGDATA");
    WriteTextFile(m_Root.Path() / "project" / "Outside" / "Out.png", "PNGDATA");
    const std::string absolute = PathToUtf8(m_Root.Path() / "project" / "Outside" / "Out.png");
    WriteTextFile(m_ProjectAssets / "Data" / "units.json",
                  "{\"missing\": \"Textures/Missing.png\", \"outside\": \"../Outside/Out.png\",\n"
                  " \"absolute\": \"" + absolute + "\", \"beside\": \"Beside.png\"}\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Lake.scene",
                  "[scene name=\"Lake\" version=1]\n"
                  "[resource id=\"units\" path=\"Data/units.json\"]\n");
    Mount();

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Lake.scene"});
    EXPECT_EQ(ShipCount(manifest, "Assets/Data/units.json"), 1);
    EXPECT_EQ(ShipCount(manifest, "Assets/Data/Beside.png"), 0);
    EXPECT_EQ(manifest.entries.size(), 2u) << "only the scene and the data file ship";
}

TEST_F(BuildSceneCollection, DataFileShipsAFileItNamesWithANonAsciiPath)
{
    // A data file holds UTF-8 text. On Windows a path built from it as a narrow string reads the active code page.
    WriteTextFile(m_ProjectAssets / "Textures" / PathFromUtf8("H\xC3\xB6hle.png"), "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Data" / "caves.json", "{\"portrait\": \"Textures/H\xC3\xB6hle.png\"}\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Lake.scene",
                  "[scene name=\"Lake\" version=1]\n"
                  "[resource id=\"caves\" path=\"Data/caves.json\"]\n");
    Mount();

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Lake.scene"});
    EXPECT_EQ(ShipCount(manifest, "Assets/Textures/H\xC3\xB6hle.png"), 1);
}

TEST_F(BuildSceneCollection, DataFileShipsAFileItNamesWithACharacterNoWindowsCodePageHolds)
{
    // The common Windows code pages hold "ö" but not "洞" (U+6D1E). A path that goes through narrow text on the way
    // from the data file to the asset throws on Windows for this name.
    WriteTextFile(m_ProjectAssets / "Textures" / PathFromUtf8("\xE6\xB4\x9E.png"), "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Data" / "caves.json", "{\"portrait\": \"Textures/\xE6\xB4\x9E.png\"}\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Lake.scene",
                  "[scene name=\"Lake\" version=1]\n"
                  "[resource id=\"caves\" path=\"Data/caves.json\"]\n");
    Mount();

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Lake.scene"});
    EXPECT_EQ(ShipCount(manifest, "Assets/Textures/\xE6\xB4\x9E.png"), 1);
}

TEST_F(BuildSceneCollection, DataFileWithAStringThatIsNotValidUtf8ShipsTheGoodPathsItNames)
{
    // "H\xF6hle" is "Höhle" in a single-byte code page, not UTF-8, and on Windows its conversion to a path throws.
    // The damaged string is first, so the good path after it shows that the walk goes on.
    WriteTextFile(m_ProjectAssets / "Textures" / "Lake.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Data" / "caves.json",
                  "{\"damaged\": \"Textures/H\xF6hle.png\", \"portrait\": \"Textures/Lake.png\"}\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Lake.scene",
                  "[scene name=\"Lake\" version=1]\n"
                  "[resource id=\"caves\" path=\"Data/caves.json\"]\n");
    Mount();

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Lake.scene"});
    EXPECT_EQ(ShipCount(manifest, "Assets/Data/caves.json"), 1);
    EXPECT_EQ(ShipCount(manifest, "Assets/Textures/Lake.png"), 1);
}

TEST_F(BuildSceneCollection, ResourceAScenesFieldNamesByIdShips)
{
    // `#id` field values resolve through the [resource] table, so the header is the
    // only place the scene names the asset.
    WriteTextFile(m_ProjectAssets / "Textures" / "Ground.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Field.scene",
                  "[scene name=\"Field\" version=1]\n"
                  "[resource id=\"ground\" path=\"Textures/Ground.png\"]\n"
                  "\n"
                  "[entity id=\"e_1\"]\n"
                  "MeshRenderer.material = #ground\n");
    Mount();
    const GUID groundGuid = GuidOf(m_ProjectAssets / "Textures" / "Ground.png");
    ASSERT_FALSE(groundGuid.IsNull());

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Field.scene"});
    EXPECT_NE(manifest.FindByGuid(groundGuid), nullptr) << "the asset a #id field names did not ship";
}

TEST_F(BuildSceneCollection, ResourceWithAStaleGuidShipsByItsPath)
{
    // The load tries a resource's GUID first and its path when the registry does not
    // know the GUID (the asset was deleted and recreated, or the database rebuilt), so
    // the editor and the packaged Player load the prefab by its path. It has to ship.
    WriteTextFile(m_ProjectAssets / "Textures" / "Well.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Prefabs" / "Well.prefab", Prefab("Well", "Textures/Well.png"));
    WriteTextFile(m_ProjectAssets / "Scenes" / "Lake.scene", "[scene name=\"Lake\" version=1]\n");
    Mount();
    const GUID wellGuid = GuidOf(m_ProjectAssets / "Prefabs" / "Well.prefab");
    const GUID wellTextureGuid = GuidOf(m_ProjectAssets / "Textures" / "Well.png");
    ASSERT_FALSE(wellGuid.IsNull());
    ASSERT_FALSE(wellTextureGuid.IsNull());
    const GUID staleGuid("0badc0de-0000-4000-8000-000000000001");
    ASSERT_NE(staleGuid, wellGuid);
    WriteTextFile(m_ProjectAssets / "Scenes" / "Lake.scene",
                  "[scene name=\"Lake\" version=1]\n"
                  "[resource id=\"well\" path=\"Prefabs/Well.prefab\" guid=\"" + staleGuid.ToString() + "\"]\n"
                  "\n"
                  "[prefab id=\"well_0\" source=\"well\"]\n"
                  "Transform.position = (0, 0, 0)\n");

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Lake.scene"});

    EXPECT_NE(manifest.FindByGuid(wellGuid), nullptr) << "the prefab the load finds by path did not ship";
    EXPECT_NE(manifest.FindByGuid(wellTextureGuid), nullptr) << "what the spawned prefab names did not ship";
    // The stale GUID itself names nothing, and the build still reports it.
    ASSERT_EQ(manifest.unresolvedDependencies.size(), 1u);
    EXPECT_EQ(manifest.unresolvedDependencies[0], staleGuid);
}

TEST_F(BuildSceneCollection, FieldWithAStaleGuidShipsByItsPath)
{
    // The same fallback for a `[path=... guid=...]` field value (TryResolveAssetReference).
    WriteTextFile(m_ProjectAssets / "Textures" / "Ground.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Field.scene", "[scene name=\"Field\" version=1]\n");
    Mount();
    const GUID groundGuid = GuidOf(m_ProjectAssets / "Textures" / "Ground.png");
    ASSERT_FALSE(groundGuid.IsNull());
    WriteTextFile(m_ProjectAssets / "Scenes" / "Field.scene",
                  "[scene name=\"Field\" version=1]\n"
                  "\n"
                  "[entity id=\"e_1\"]\n"
                  "MeshRenderer.material = [path=\"Textures/Ground.png\" guid=\"0badc0de-0000-4000-8000-000000000002\"]\n");

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Field.scene"});
    EXPECT_NE(manifest.FindByGuid(groundGuid), nullptr) << "the asset the load finds by path did not ship";
}

// A texture entry of a material whose GUID names no asset: the renderer draws the texture at the entry's path
// (TextureService::ResolveTextureRefGuid), so the export ships it, the cook binds it, and the log says once that it
// can be another file.
TEST_F(BuildSceneCollection, MaterialTextureWithAnUnknownGuidShipsByItsPath)
{
    WriteTextFile(m_ProjectAssets / "Textures" / "Moss.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Materials" / "Moss.material", MaterialWithAlbedo(kUnknownTexture, "Textures/Moss.png"));
    WriteTextFile(m_ProjectAssets / "Scenes" / "A.scene", SceneWithMaterial("A", "Materials/Moss.material"));
    WriteTextFile(m_ProjectAssets / "Scenes" / "B.scene", SceneWithMaterial("B", "Materials/Moss.material"));
    Mount();
    const GUID mossGuid = GuidOf(m_ProjectAssets / "Textures" / "Moss.png");
    ASSERT_FALSE(mossGuid.IsNull());

    std::vector<std::string> warnings;
    AssetManifest manifest;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        AssetCollector collector(m_AssetManager);
        manifest = collector.CollectFromScenes({"Scenes/A.scene", "Scenes/B.scene"});
        Logger::Log::Flush();
    }
    ASSERT_NE(manifest.FindByGuid(mossGuid), nullptr) << "the texture that the renderer finds by its path did not ship";
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "Materials/Moss.material uses 'Textures/Moss.png' only because "
                                                      "this file is at the saved path"),
              1u)
        << "one material that two scenes reach";
    EXPECT_TRUE(manifest.unresolvedDependencies.empty()) << "the export also says that the GUID does not ship";
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "Could not find metadata"), 0u);

    // The cook reads the staged copy of each file that ships.
    const fs::path staged = m_Root.Path() / "staged";
    for (const AssetManifestEntry& entry : manifest.entries)
    {
        fs::create_directories((staged / entry.outputPath).parent_path());
        fs::copy_file(entry.sourcePath, staged / entry.outputPath, fs::copy_options::overwrite_existing);
    }
    warnings.clear();
    FlatMap<GUID, PackagedTextureBinding> bindings;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        bindings = CollectPackagedTextureBindings(staged, manifest, m_AssetManager);
        Logger::Log::Flush();
    }
    EXPECT_NE(bindings.Find(mossGuid), nullptr) << "the cook did not bind the texture";
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "Unresolved texture binding"), 0u)
        << TestLog::FirstLineContaining(warnings, "Unresolved texture binding");
}

// When the GUID of the entry names an asset again, the renderer takes that one: the next export ships it and not the
// file at the path, and says nothing about it. A second entry whose GUID names no asset keeps the file read.
TEST_F(BuildSceneCollection, MaterialTextureShipsByItsGuidOnceTheGuidIsKnownAgain)
{
    WriteTextFile(m_ProjectAssets / "Textures" / "Moss.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Textures" / "Bark.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Materials" / "Moss.material",
                  R"({"schemaVersion":3,"textures":{"albedoMap":{"guid":")" + std::string(kUnknownTexture) +
                      R"(","path":"Textures/Moss.png"},"normalMap":{"guid":"0badc0de-0000-4000-8000-000000000004",)"
                      R"("path":"Textures/Bark.png"}}})");
    WriteTextFile(m_ProjectAssets / "Scenes" / "A.scene", SceneWithMaterial("A", "Materials/Moss.material"));
    Mount();
    const GUID mossGuid = GuidOf(m_ProjectAssets / "Textures" / "Moss.png");
    ASSERT_FALSE(mossGuid.IsNull());
    AssetCollector collector(m_AssetManager);
    ASSERT_NE(collector.CollectFromScenes({"Scenes/A.scene"}).FindByGuid(mossGuid), nullptr);

    const fs::path fern = m_ProjectAssets / "Textures" / "Fern.png";
    WriteTextFile(fern, "PNGDATA");
    AssetMetadata fernRecord{};
    fernRecord.Guid = GUID(kUnknownTexture);
    fernRecord.Path = fern;
    fernRecord.Name = "Fern";
    fernRecord.Extension = ".png";
    fernRecord.Type = AssetType::Texture;
    ASSERT_TRUE(m_AssetManager.GetRegistry().RegisterAssetMetadata(fernRecord));

    std::vector<std::string> warnings;
    AssetManifest manifest;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        manifest = collector.CollectFromScenes({"Scenes/A.scene"});
        Logger::Log::Flush();
    }
    EXPECT_NE(manifest.FindByGuid(fernRecord.Guid), nullptr) << "the texture that the GUID names did not ship";
    EXPECT_EQ(manifest.FindByGuid(mossGuid), nullptr) << "the file at the path shipped beside the texture of the GUID";
    EXPECT_NE(manifest.FindByGuid(GuidOf(m_ProjectAssets / "Textures" / "Bark.png")), nullptr);
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "only because this file is at the saved path"), 1u)
        << "one line, for the entry whose GUID still names no asset";
}

TEST_F(BuildSceneCollection, InstanceOverridesBeforeAnyEntityShip)
{
    // A scene made only of prefab instances: an override on an instance's root names
    // an asset the prefab does not, and nothing else in the scene names it.
    WriteTextFile(m_ProjectAssets / "Textures" / "Well.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Textures" / "Override.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Prefabs" / "Well.prefab", Prefab("Well", "Textures/Well.png"));
    WriteTextFile(m_ProjectAssets / "Scenes" / "Lake.scene",
                  "[scene name=\"Lake\" version=1]\n"
                  "[resource id=\"well\" path=\"Prefabs/Well.prefab\"]\n"
                  "\n"
                  "[prefab id=\"well_0\" source=\"well\"]\n"
                  "MeshRenderer.material = [path=\"Textures/Override.png\"]\n");
    Mount();
    const GUID overrideGuid = GuidOf(m_ProjectAssets / "Textures" / "Override.png");
    ASSERT_FALSE(overrideGuid.IsNull());

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Lake.scene"});
    EXPECT_NE(manifest.FindByGuid(overrideGuid), nullptr) << "the asset an instance override names did not ship";
}

TEST_F(BuildSceneCollection, SheetImportedBesideTheImporterShips)
{
    // The runtime resolves an @import against the importing sheet's folder first, so a
    // sheet next to it ships; without it every rule of the theme is missing.
    WriteTextFile(m_ProjectAssets / "UI" / "Theme.css", ".panel { color: #fff; }\n");
    WriteTextFile(m_ProjectAssets / "UI" / "Menu.css", "@import \"Theme.css\";\n.menu { width: 10px; }\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Menu.scene",
                  "[scene name=\"Menu\" version=1]\n"
                  "[entity id=\"ui\"]\n"
                  "Name.value = \"UI\"\n"
                  "UIDocument.Style = [path=\"UI/Menu.css\"]\n");
    Mount();
    const GUID menuGuid = GuidOf(m_ProjectAssets / "UI" / "Menu.css");
    const GUID themeGuid = GuidOf(m_ProjectAssets / "UI" / "Theme.css");
    ASSERT_FALSE(menuGuid.IsNull());
    ASSERT_FALSE(themeGuid.IsNull());

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Menu.scene"});

    ASSERT_NE(manifest.FindByGuid(menuGuid), nullptr) << "the sheet the scene names did not ship";
    const AssetManifestEntry* theme = manifest.FindByGuid(themeGuid);
    ASSERT_NE(theme, nullptr) << "the sheet Menu.css imports did not ship";
    EXPECT_EQ(theme->outputPath.generic_string(), "Assets/UI/Theme.css");
}

// A sheet names a font by family, not by file, and the game's font resolver picks the face
// by weight and style from every face of that family. All of them ship; no other face does.
TEST_F(BuildSceneCollection, EveryFaceOfAFamilyASheetNamesShips)
{
    WriteTextFile(m_ProjectAssets / "Fonts" / "GameSans-Regular.ttf", "TTFDATA");
    WriteTextFile(m_ProjectAssets / "Fonts" / "GameSans-Bold.ttf", "TTFDATA");
    WriteTextFile(m_ProjectAssets / "Fonts" / "Other-Regular.ttf", "TTFDATA");
    WriteTextFile(m_ProjectAssets / "UI" / "Hud.css", ".score-value { font-family: GameSans; }\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Hud.scene",
                  "[scene name=\"Hud\" version=1]\n"
                  "[entity id=\"ui\"]\n"
                  "Name.value = \"UI\"\n"
                  "UIDocument.Style = [path=\"UI/Hud.css\"]\n");
    Mount();
    const GUID regularGuid = GuidOf(m_ProjectAssets / "Fonts" / "GameSans-Regular.ttf");
    const GUID boldGuid = GuidOf(m_ProjectAssets / "Fonts" / "GameSans-Bold.ttf");
    const GUID otherGuid = GuidOf(m_ProjectAssets / "Fonts" / "Other-Regular.ttf");
    ASSERT_FALSE(regularGuid.IsNull());
    ASSERT_FALSE(boldGuid.IsNull());
    ASSERT_FALSE(otherGuid.IsNull());

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Hud.scene"});

    const AssetManifestEntry* regular = manifest.FindByGuid(regularGuid);
    ASSERT_NE(regular, nullptr) << "the regular face of the family the sheet names did not ship";
    EXPECT_EQ(regular->outputPath.generic_string(), "Assets/Fonts/GameSans-Regular.ttf");
    EXPECT_NE(manifest.FindByGuid(boldGuid), nullptr) << "the bold face of the family the sheet names did not ship";
    EXPECT_EQ(manifest.FindByGuid(otherGuid), nullptr) << "a face of a family no sheet names shipped";
}

TEST_F(BuildSceneCollection, FamilyALayoutInlineStyleNamesShips)
{
    WriteTextFile(m_ProjectAssets / "Fonts" / "GameSans-Regular.ttf", "TTFDATA");
    WriteTextFile(m_ProjectAssets / "UI" / "Hud.uxml",
                  "<UXML>\n  <Label text=\"12,450\" style=\"font-family: 'Game Sans', serif; width: 10px\"/>\n</UXML>\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Hud.scene",
                  "[scene name=\"Hud\" version=1]\n"
                  "[entity id=\"ui\"]\n"
                  "Name.value = \"UI\"\n"
                  "UIDocument.Layout = [path=\"UI/Hud.uxml\"]\n");
    Mount();
    const GUID regularGuid = GuidOf(m_ProjectAssets / "Fonts" / "GameSans-Regular.ttf");
    ASSERT_FALSE(regularGuid.IsNull());
    ASSERT_FALSE(GuidOf(m_ProjectAssets / "UI" / "Hud.uxml").IsNull());

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Hud.scene"});
    EXPECT_NE(manifest.FindByGuid(regularGuid), nullptr) << "the face of the family an inline style names did not ship";
}

// The walk reads every inline style of a layout, not only the first.
TEST_F(BuildSceneCollection, FamilyALayoutsSecondInlineStyleNamesShips)
{
    WriteTextFile(m_ProjectAssets / "Fonts" / "GameSans-Regular.ttf", "TTFDATA");
    WriteTextFile(m_ProjectAssets / "UI" / "Hud.uxml",
                  "<UXML>\n  <Label text=\"Score\" style=\"width: 10px\"/>\n"
                  "  <Label text=\"12,450\" style=\"font-family: GameSans\"/>\n</UXML>\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Hud.scene",
                  "[scene name=\"Hud\" version=1]\n"
                  "[entity id=\"ui\"]\n"
                  "Name.value = \"UI\"\n"
                  "UIDocument.Layout = [path=\"UI/Hud.uxml\"]\n");
    Mount();
    const GUID regularGuid = GuidOf(m_ProjectAssets / "Fonts" / "GameSans-Regular.ttf");
    ASSERT_FALSE(regularGuid.IsNull());

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Hud.scene"});
    EXPECT_NE(manifest.FindByGuid(regularGuid), nullptr)
        << "the face of the family that the layout's second inline style names did not ship";
}

namespace
{

// How many times one collection of `scenes` opens the file UI/Hud.uxml.
uint64_t LayoutOpensInACollection(AssetCollector& collector, const std::vector<std::string>& scenes)
{
    FileOpenRecorder::Start();
    collector.CollectFromScenes(scenes);
    const std::vector<RecordedFileOpen> opens = FileOpenRecorder::Stop();
    const auto layout = std::find_if(opens.begin(), opens.end(), [](const RecordedFileOpen& open)
                                     { return ToLowerAscii(open.Path).ends_with("/ui/hud.uxml"); });
    return layout == opens.end() ? 0 : layout->Opens;
}

} // namespace

// The families of a layout are read once a collection: the walk of a second scene that reaches the layout opens
// no file for them.
TEST_F(BuildSceneCollection, FamiliesOfALayoutTwoScenesReachAreReadOnce)
{
    WriteTextFile(m_ProjectAssets / "Fonts" / "GameSans-Regular.ttf", "TTFDATA");
    WriteTextFile(m_ProjectAssets / "UI" / "Hud.uxml",
                  "<UXML>\n  <Label text=\"12,450\" style=\"font-family: GameSans\"/>\n</UXML>\n");
    for (const char* name : {"A", "B"})
        WriteTextFile(m_ProjectAssets / "Scenes" / (std::string(name) + ".scene"),
                      std::string("[scene name=\"") + name + "\" version=1]\n"
                      "[entity id=\"ui\"]\n"
                      "Name.value = \"UI\"\n"
                      "UIDocument.Layout = [path=\"UI/Hud.uxml\"]\n");
    Mount();

    AssetCollector collector(m_AssetManager);
    collector.CollectFromScenes({"Scenes/A.scene"}); // the registry's first read of the layout is not the walk's
    const uint64_t oneWalk = LayoutOpensInACollection(collector, {"Scenes/A.scene"});
    EXPECT_GE(oneWalk, 1u) << "the collection read no layout";
    EXPECT_EQ(LayoutOpensInACollection(collector, {"Scenes/A.scene", "Scenes/B.scene"}), oneWalk)
        << "the second walk read the layout again";
}

// A collector used again starts a new collection: a face registered since the last one ships, and the
// last collection's warnings are gone.
TEST_F(BuildSceneCollection, SecondCollectionSeesAFaceRegisteredSinceAndDropsTheFirstWarnings)
{
    WriteTextFile(m_ProjectAssets / "UI" / "Hud.css", ".score-value { font-family: Late; }\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Hud.scene",
                  "[scene name=\"Hud\" version=1]\n"
                  "[entity id=\"ui\"]\n"
                  "Name.value = \"UI\"\n"
                  "UIDocument.Style = [path=\"UI/Hud.css\"]\n");
    Mount();

    AssetCollector collector(m_AssetManager);
    collector.CollectFromScenes({"Scenes/Hud.scene"});
    ASSERT_EQ(collector.WalkWarnings().size(), 1u) << "the family has no face at the first collection";

    const fs::path face = m_ProjectAssets / "Fonts" / "Late-Regular.ttf";
    WriteTextFile(face, "TTFDATA");
    m_AssetManager.GetRegistry().RegisterAsset(face);
    const GUID faceGuid = GuidOf(face);
    ASSERT_FALSE(faceGuid.IsNull());

    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Hud.scene"});
    EXPECT_NE(manifest.FindByGuid(faceGuid), nullptr) << "the second collection did not see the face registered since";
    EXPECT_TRUE(collector.WalkWarnings().empty()) << collector.WalkWarnings().front();
}

// A later export of a session reads the references of a model from the cache of the registry. It ships the same files
// as the first export, which read them from the model file.
TEST_F(BuildSceneCollection, ALaterCollectionShipsTheFilesThatAModelNamesByPath)
{
    WriteTextFile(m_ProjectAssets / "Models" / "Hero.bin", std::string(36, 'x'));
    WriteTextFile(m_ProjectAssets / "Models" / "Hero_albedo.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Models" / "Hero.gltf",
                  R"({"asset": {"version": "2.0"}, "buffers": [{"byteLength": 36, "uri": "Hero.bin"}],
  "bufferViews": [{"buffer": 0, "byteLength": 36}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 0]}],
  "images": [{"uri": "Hero_albedo.png"}], "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "nodes": [{"mesh": 0}], "scenes": [{"nodes": [0]}], "scene": 0})");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Field.scene",
                  "[scene name=\"Field\" version=1]\n"
                  "[resource id=\"hero\" path=\"Models/Hero.gltf\"]\n");
    // The registry opens its cache only for a project that has a database, so from the second session on.
    Mount();
    ASSERT_TRUE(m_AssetManager.GetRegistry().SaveToFile({}));
    m_AssetManager.Shutdown();
    Mount();
    const auto project = m_AssetManager.GetRegistry().ProjectSourcePinned();
    ASSERT_TRUE(project && project->Cache) << "without the cache each collection reads the model file";

    for (const char* collection : {"first", "second", "third"})
    {
        AssetCollector collector(m_AssetManager);
        const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Field.scene"});
        EXPECT_EQ(ShipCount(manifest, "Assets/Models/Hero.gltf"), 1) << collection;
        EXPECT_EQ(ShipCount(manifest, "Assets/Models/Hero.bin"), 1) << collection;
        EXPECT_EQ(ShipCount(manifest, "Assets/Models/Hero_albedo.png"), 1) << collection;
    }
}

// A sheet edited between two collections on one collector is read again: the second names the new family only.
TEST_F(BuildSceneCollection, SecondCollectionReadsASheetEditedSinceTheFirst)
{
    WriteTextFile(m_ProjectAssets / "UI" / "Hud.css", ".score-value { font-family: Before; }\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Hud.scene",
                  "[scene name=\"Hud\" version=1]\n"
                  "[entity id=\"ui\"]\n"
                  "Name.value = \"UI\"\n"
                  "UIDocument.Style = [path=\"UI/Hud.css\"]\n");
    Mount();

    AssetCollector collector(m_AssetManager);
    collector.CollectFromScenes({"Scenes/Hud.scene"});
    ASSERT_EQ(collector.WalkWarnings().size(), 1u) << "the family has no face at the first collection";
    EXPECT_NE(collector.WalkWarnings()[0].find("'Before'"), std::string::npos) << collector.WalkWarnings()[0];

    WriteTextFile(m_ProjectAssets / "UI" / "Hud.css", ".score-value { font-family: After; }\n");
    collector.CollectFromScenes({"Scenes/Hud.scene"});
    ASSERT_EQ(collector.WalkWarnings().size(), 1u) << collector.WalkWarnings().size();
    EXPECT_NE(collector.WalkWarnings()[0].find("'After'"), std::string::npos) << collector.WalkWarnings()[0];
}

TEST_F(BuildSceneCollection, FamilyWithNoFaceWarnsOnceNamingTheSheet)
{
    WriteTextFile(m_ProjectAssets / "UI" / "Hud.css", ".score-value { font-family: Missing, sans-serif; }\n");
    for (const char* name : {"A", "B"})
        WriteTextFile(m_ProjectAssets / "Scenes" / (std::string(name) + ".scene"),
                      std::string("[scene name=\"") + name + "\" version=1]\n"
                      "[entity id=\"ui\"]\n"
                      "Name.value = \"UI\"\n"
                      "UIDocument.Style = [path=\"UI/Hud.css\"]\n");
    Mount();

    std::vector<std::string> warnings;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        AssetCollector collector(m_AssetManager);
        collector.CollectFromScenes({"Scenes/A.scene", "Scenes/B.scene"});
        Logger::Log::Flush();
    }
    const auto familyWarnings = std::count_if(warnings.begin(), warnings.end(), [](const std::string& warning)
                                              { return warning.find("Font family") != std::string::npos; });
    EXPECT_EQ(familyWarnings, 1) << "one sheet reached from two scenes";
    const auto missing = std::find_if(warnings.begin(), warnings.end(), [](const std::string& warning)
                                      { return warning.find("Font family 'Missing'") != std::string::npos; });
    ASSERT_NE(missing, warnings.end());
    EXPECT_NE(missing->find("UI/Hud.css"), std::string::npos) << *missing;
}

// The warning is once a family and a sheet: two sheets that name one missing family each get a line.
TEST_F(BuildSceneCollection, FamilyWithNoFaceTwoSheetsNameWarnsOnceForEachSheet)
{
    WriteTextFile(m_ProjectAssets / "UI" / "Hud.css", ".score-value { font-family: Missing; }\n");
    WriteTextFile(m_ProjectAssets / "UI" / "Menu.css", ".title { font-family: Missing; }\n");
    for (const char* name : {"Hud", "Menu"})
        WriteTextFile(m_ProjectAssets / "Scenes" / (std::string(name) + ".scene"),
                      std::string("[scene name=\"") + name + "\" version=1]\n"
                      "[entity id=\"ui\"]\n"
                      "Name.value = \"UI\"\n"
                      "UIDocument.Style = [path=\"UI/" + name + ".css\"]\n");
    Mount();

    AssetCollector collector(m_AssetManager);
    collector.CollectFromScenes({"Scenes/Hud.scene", "Scenes/Menu.scene"});
    const std::vector<std::string>& warnings = collector.WalkWarnings();
    ASSERT_EQ(warnings.size(), 2u) << "one missing family that two sheets name";
    for (const std::string sheet : {"UI/Hud.css", "UI/Menu.css"})
    {
        const std::string start = "Font family 'Missing' that " + sheet + " names";
        EXPECT_EQ(std::count_if(warnings.begin(), warnings.end(),
                                [&start](const std::string& warning) { return warning.starts_with(start); }),
                  1)
            << sheet;
    }
}

TEST_F(BuildSceneCollection, SheetImportedByAssetPathFromASubfolderShips)
{
    // Not beside the importer: the runtime resolves the @import through the asset mounts.
    WriteTextFile(m_ProjectAssets / "UI" / "Theme.css", ".panel { color: #fff; }\n");
    WriteTextFile(m_ProjectAssets / "UI" / "Menus" / "Menu.css",
                  "@import \"UI/Theme.css\";\n.menu { width: 10px; }\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Menu.scene",
                  "[scene name=\"Menu\" version=1]\n"
                  "[entity id=\"ui\"]\n"
                  "Name.value = \"UI\"\n"
                  "UIDocument.Style = [path=\"UI/Menus/Menu.css\"]\n");
    Mount();
    const GUID themeGuid = GuidOf(m_ProjectAssets / "UI" / "Theme.css");
    ASSERT_FALSE(themeGuid.IsNull());

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Menu.scene"});

    EXPECT_NE(manifest.FindByGuid(themeGuid), nullptr) << "the sheet Menu.css imports by asset path did not ship";
}

TEST_F(BuildSceneCollection, ImportByUrlShipsOnlyTheSheetTheRuntimeLoads)
{
    // The runtime loads the sheet beside the importer. The same name at the asset root does not ship.
    WriteTextFile(m_ProjectAssets / "Theme.css", ".root { color: #000; }\n");
    WriteTextFile(m_ProjectAssets / "UI" / "Theme.css", ".panel { color: #fff; }\n");
    WriteTextFile(m_ProjectAssets / "UI" / "Menu.css", "@import url(Theme.css);\n.menu { width: 10px; }\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Menu.scene",
                  "[scene name=\"Menu\" version=1]\n"
                  "[entity id=\"ui\"]\n"
                  "Name.value = \"UI\"\n"
                  "UIDocument.Style = [path=\"UI/Menu.css\"]\n");
    Mount();
    const GUID besideGuid = GuidOf(m_ProjectAssets / "UI" / "Theme.css");
    const GUID rootGuid = GuidOf(m_ProjectAssets / "Theme.css");
    ASSERT_FALSE(besideGuid.IsNull());
    ASSERT_FALSE(rootGuid.IsNull());

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Menu.scene"});

    EXPECT_NE(manifest.FindByGuid(besideGuid), nullptr) << "the sheet the runtime imports did not ship";
    EXPECT_EQ(manifest.FindByGuid(rootGuid), nullptr) << "a sheet the runtime does not import shipped";
}

TEST_F(BuildSceneCollection, ImportsAndIncludesReadBeforeTheWalkShip)
{
    // Edges read with no current manager resolve next to the file only. The walk reads them again
    // with its manager, so an import and an include under the asset root still ship.
    WriteTextFile(m_ProjectAssets / "UI" / "Theme.css", ".panel { color: #fff; }\n");
    WriteTextFile(m_ProjectAssets / "UI" / "Menus" / "Menu.css",
                  "@import \"UI/Theme.css\";\n.menu { width: 10px; }\n");
    WriteTextFile(m_ProjectAssets / "Shared" / "Noise.glsl", "float Noise() { return 0.5; }\n");
    WriteTextFile(m_ProjectAssets / "Materials" / "Surfaces" / "Stone.glsl",
                  "#include \"Shared/Noise.glsl\"\nvoid EvaluateSurface() {}\n");
    WriteTextFile(m_ProjectAssets / "Materials" / "Stone.mat",
                  "{ \"surfaceShader\": \"Materials/Surfaces/Stone.glsl\" }\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Menu.scene",
                  "[scene name=\"Menu\" version=1]\n"
                  "[entity id=\"ui\"]\n"
                  "Name.value = \"UI\"\n"
                  "UIDocument.Style = [path=\"UI/Menus/Menu.css\"]\n"
                  "[entity id=\"rock\"]\n"
                  "Name.value = \"Rock\"\n"
                  "MeshRenderer.material = [path=\"Materials/Stone.mat\"]\n");
    Mount();
    const GUID menuGuid = GuidOf(m_ProjectAssets / "UI" / "Menus" / "Menu.css");
    const GUID surfaceGuid = GuidOf(m_ProjectAssets / "Materials" / "Surfaces" / "Stone.glsl");
    const GUID themeGuid = GuidOf(m_ProjectAssets / "UI" / "Theme.css");
    const GUID noiseGuid = GuidOf(m_ProjectAssets / "Shared" / "Noise.glsl");
    ASSERT_FALSE(themeGuid.IsNull());
    ASSERT_FALSE(noiseGuid.IsNull());
    ASSERT_EQ(AssetManager::GetThreadCurrent(), nullptr);
    m_AssetManager.GetRegistry().GetDependencies(menuGuid);
    m_AssetManager.GetRegistry().GetDependencies(surfaceGuid);

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Menu.scene"});

    EXPECT_NE(manifest.FindByGuid(themeGuid), nullptr) << "the sheet Menu.css imports by asset path did not ship";
    EXPECT_NE(manifest.FindByGuid(noiseGuid), nullptr) << "the include under the asset root did not ship";
}

TEST_F(BuildSceneCollection, IncludesOfAMaterialSurfaceShip)
{
    // A surface includes a file next to it, and a file by its path under the asset root: the
    // compiler's includer finds both, so both ship.
    WriteTextFile(m_ProjectAssets / "Materials" / "Surfaces" / "Relief.glsl", "float Relief() { return 1.0; }\n");
    WriteTextFile(m_ProjectAssets / "Shared" / "Noise.glsl", "float Noise() { return 0.5; }\n");
    WriteTextFile(m_ProjectAssets / "Materials" / "Surfaces" / "Stone.glsl",
                  "#include \"Relief.glsl\"\n#include \"Shared/Noise.glsl\"\n#include \"Missing.glsl\"\n"
                  "void EvaluateSurface() {}\n");
    WriteTextFile(m_ProjectAssets / "Materials" / "Stone.mat",
                  "{ \"surfaceShader\": \"Materials/Surfaces/Stone.glsl\" }\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Lake.scene",
                  "[scene name=\"Lake\" version=1]\n"
                  "[entity id=\"rock\"]\n"
                  "Name.value = \"Rock\"\n"
                  "MeshRenderer.material = [path=\"Materials/Stone.mat\"]\n");
    Mount();
    const GUID surfaceGuid = GuidOf(m_ProjectAssets / "Materials" / "Surfaces" / "Stone.glsl");
    const GUID reliefGuid = GuidOf(m_ProjectAssets / "Materials" / "Surfaces" / "Relief.glsl");
    const GUID noiseGuid = GuidOf(m_ProjectAssets / "Shared" / "Noise.glsl");
    ASSERT_FALSE(reliefGuid.IsNull());
    ASSERT_FALSE(noiseGuid.IsNull());

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Lake.scene"});

    ASSERT_NE(manifest.FindByGuid(surfaceGuid), nullptr) << "the surface the material names did not ship";
    EXPECT_NE(manifest.FindByGuid(reliefGuid), nullptr) << "the include next to the surface did not ship";
    EXPECT_NE(manifest.FindByGuid(noiseGuid), nullptr) << "the include under the asset root did not ship";
}

TEST_F(BuildSceneCollection, AFileASceneIncludesShipsWithTheFilesAndAssetsItNames)
{
    // The staged scene keeps its [include] lines, and the load reads each included file next to the
    // file that includes it. So the included files ship, with the assets their [resource] headers name.
    // A file of the same name under the asset root is not the one the load reads.
    WriteTextFile(m_ProjectAssets / "Textures" / "Ground.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Textures" / "Rock.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Main.scene",
                  "[scene name=\"Main\" version=1]\n"
                  "[include path=\"Common/Shared.scene\"]\n"
                  "[include path=\"Missing.scene\"]\n"
                  "[include path=\"../../../outside/Leak.scene\"]\n"
                  "\n"
                  "[entity id=\"e_1\"]\n"
                  "MeshRenderer.material = #ground\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Common" / "Shared.scene",
                  "[scene name=\"Shared\" version=1]\n"
                  "[include path=Deeper.scene]\n"
                  "[resource id=\"ground\" path=\"Textures/Ground.png\"]\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Common" / "Deeper.scene",
                  "[scene name=\"Deeper\" version=1]\n"
                  "[resource id=\"rock\" path=\"Textures/Rock.png\"]\n");
    WriteTextFile(m_ProjectAssets / "Common" / "Shared.scene", "[scene name=\"Decoy\" version=1]\n");
    WriteTextFile(m_Root.Path() / "outside" / "Leak.scene", "[scene name=\"Leak\" version=1]\n");
    Mount();
    const GUID sharedGuid = GuidOf(m_ProjectAssets / "Scenes" / "Common" / "Shared.scene");
    const GUID deeperGuid = GuidOf(m_ProjectAssets / "Scenes" / "Common" / "Deeper.scene");
    const GUID decoyGuid = GuidOf(m_ProjectAssets / "Common" / "Shared.scene");
    ASSERT_FALSE(sharedGuid.IsNull());
    ASSERT_FALSE(deeperGuid.IsNull());
    ASSERT_FALSE(decoyGuid.IsNull());

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Main.scene"});

    EXPECT_NE(manifest.FindByGuid(sharedGuid), nullptr) << "the file the scene includes did not ship";
    EXPECT_NE(manifest.FindByGuid(deeperGuid), nullptr) << "the file the included file includes did not ship";
    EXPECT_NE(manifest.FindByGuid(GuidOf(m_ProjectAssets / "Textures" / "Ground.png")), nullptr)
        << "the asset the included file's [resource] header names did not ship";
    EXPECT_NE(manifest.FindByGuid(GuidOf(m_ProjectAssets / "Textures" / "Rock.png")), nullptr)
        << "the asset the nested include's [resource] header names did not ship";
    EXPECT_EQ(manifest.FindByGuid(decoyGuid), nullptr) << "a file under the asset root shipped for an include";
    EXPECT_TRUE(std::none_of(manifest.entries.begin(), manifest.entries.end(), [](const AssetManifestEntry& entry)
                             { return entry.sourcePath.filename() == "Leak.scene"; }))
        << "a file outside every asset source shipped for an include";
    EXPECT_TRUE(manifest.unresolvedDependencies.empty()) << "an include outside every asset source failed the export";
    const AssetManifestEntry* mainScene = manifest.FindByGuid(GuidOf(m_ProjectAssets / "Scenes" / "Main.scene"));
    ASSERT_NE(mainScene, nullptr);
    ASSERT_TRUE(mainScene->dependencyEdges.has_value());
    EXPECT_TRUE(std::any_of(mainScene->dependencyEdges->begin(), mainScene->dependencyEdges->end(),
                            [](const DepEdge& edge)
                            {
                                return edge.Kind == DepEdgeKind::SceneInclude && edge.Target.IsNull() &&
                                       edge.TargetPath.ends_with("Missing.scene");
                            }))
        << "the include of a missing file gave no edge, or an edge with a target";
}

TEST_F(BuildSceneCollection, AResourceHeaderWithABarePathShipsItsAsset)
{
    // The scene reader takes a header value with no quotes up to the next space, so a [resource] header
    // with a bare path names an asset as a quoted one does.
    WriteTextFile(m_ProjectAssets / "Textures" / "Stone.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Main.scene",
                  "[scene name=\"Main\" version=1]\n"
                  "[resource id=stone path=Textures/Stone.png]\n"
                  "\n"
                  "[entity id=\"e_1\"]\n"
                  "MeshRenderer.material = #stone\n");
    Mount();

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Main.scene"});

    EXPECT_NE(manifest.FindByGuid(GuidOf(m_ProjectAssets / "Textures" / "Stone.png")), nullptr)
        << "the asset a [resource] header names by a bare path did not ship";
}

TEST_F(BuildSceneCollection, AResourceHeaderWithAQuotedNonUtf8PathWarnsAndExportContinues)
{
    WriteTextFile(m_ProjectAssets / "Textures" / "Stone.png", "PNGDATA");
    const fs::path scenePath = m_ProjectAssets / "Scenes" / "Main.scene";
    WriteTextFile(scenePath,
                  "[scene name=\"Main\" version=1]\n"
                  "[resource id=\"bad\" path=\"Textures/\xff\xfe.png\"]\n"
                  "[resource id=\"stone\" path=\"Textures/Stone.png\"]\n"
                  "\n"
                  "[entity id=\"e_1\"]\n"
                  "MeshRenderer.material = #stone\n");
    Mount();
    const GUID sceneGuid = GuidOf(scenePath);
    const GUID stoneGuid = GuidOf(m_ProjectAssets / "Textures" / "Stone.png");
    ASSERT_FALSE(sceneGuid.IsNull());
    ASSERT_FALSE(stoneGuid.IsNull());

    AssetManifest manifest;
    std::vector<std::string> warnings;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        AssetCollector collector(m_AssetManager);
        EXPECT_NO_THROW(manifest = collector.CollectFromScenes({"Scenes/Main.scene"}));
        Logger::Log::Flush();
    }

    EXPECT_NE(manifest.FindByGuid(stoneGuid), nullptr) << "the valid resource asset did not ship";
    const AssetManifestEntry* mainScene = manifest.FindByGuid(sceneGuid);
    ASSERT_NE(mainScene, nullptr);
    ASSERT_TRUE(mainScene->dependencyEdges.has_value());
    EXPECT_TRUE(std::none_of(mainScene->dependencyEdges->begin(), mainScene->dependencyEdges->end(),
                             [](const DepEdge& edge) { return edge.FieldLocator == "resources[bad]"; }))
        << "the quoted non-UTF-8 [resource] path produced a dependency edge";

    const std::string expectedFile = PathToUtf8(scenePath);
    size_t utf8Warnings = 0;
    for (const std::string& warning : warnings)
    {
        if (warning.find("not UTF-8 text") != std::string::npos)
        {
            ++utf8Warnings;
            EXPECT_NE(warning.find(expectedFile), std::string::npos) << warning;
            EXPECT_NE(warning.find("[resource id=\"bad\"]"), std::string::npos) << warning;
            EXPECT_NE(warning.find("the scene does not use the file it names and an export does not ship it"),
                      std::string::npos)
                << warning;
            EXPECT_NE(warning.find("Save the file as UTF-8 text."), std::string::npos) << warning;
            EXPECT_TRUE(IsValidUtf8(warning)) << warning;
            EXPECT_FALSE(ContainsControlCharacter(warning)) << warning;
        }
    }
    EXPECT_EQ(utf8Warnings, 1u) << "expected one warning for the quoted non-UTF-8 [resource] header";

    std::vector<DepEdge> refreshed;
    EXPECT_NO_THROW(refreshed = m_AssetManager.GetRegistry().RefreshDependencyEdges(sceneGuid));
    EXPECT_TRUE(std::none_of(refreshed.begin(), refreshed.end(),
                             [](const DepEdge& edge) { return edge.FieldLocator == "resources[bad]"; }));
}

// A flare atlas whose texture is not a string is a file that does not parse: its read throws nothing.
TEST_F(BuildSceneCollection, AFlareAtlasWhoseTextureIsNotAStringDoesNotParse)
{
    WriteTextFile(m_ProjectAssets / "Flares" / "Sun.flareatlas", "{ \"texture\": 5, \"sprites\": [] }\n");
    Mount();
    const GUID atlas = GuidOf(m_ProjectAssets / "Flares" / "Sun.flareatlas");
    ASSERT_FALSE(atlas.IsNull());
    EXPECT_TRUE(m_AssetManager.GetRegistry().GetDependencies(atlas).empty());
    EXPECT_EQ(m_AssetManager.GetRegistry().GetDependencyParseError(atlas), "the field \"texture\" is not a string");
}

// A scene can name an atlas by the GUID that it had before a rename. The export asks with that GUID.
TEST_F(BuildSceneCollection, TheOldGuidOfAFileThatDoesNotParseGivesItsError)
{
    const std::filesystem::path sun = m_ProjectAssets / "Flares" / "Sun.flareatlas";
    const std::filesystem::path moon = m_ProjectAssets / "Flares" / "Moon.flareatlas";
    WriteTextFile(sun, "{ \"texture\": 5, \"sprites\": [] }\n");
    Mount();
    AssetRegistry& registry = m_AssetManager.GetRegistry();
    const GUID oldGuid = GuidOf(sun);
    std::filesystem::rename(sun, moon);
    ASSERT_TRUE(m_AssetManager.RenameAssetPath(sun, moon));
    ASSERT_TRUE(registry.RegisterAsset(moon, "project"));
    ASSERT_NE(GuidOf(moon), oldGuid) << "the registration did not give the file the GUID of its new path";
    EXPECT_TRUE(registry.RefreshDependencies(oldGuid).empty());
    EXPECT_EQ(registry.GetDependencyParseError(oldGuid), "the field \"texture\" is not a string");
}

// A listed scene that the project does not hold stops the export by name, also when the other listed scenes ship.
TEST_F(BuildSceneCollection, AListedSceneThatTheProjectDoesNotHoldStopsTheExportByName)
{
    WriteTextFile(m_ProjectAssets / "Scenes" / "Lake.scene", "[scene name=\"Lake\" version=1]\n");
    Mount();
    const GUID lakeGuid = GuidOf(m_ProjectAssets / "Scenes" / "Lake.scene");
    ASSERT_FALSE(lakeGuid.IsNull());

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest =
        collector.CollectFromScenes({"Scenes/Lake.scene", "Scenes/Gone.scene", "Scenes/Cave.scene"});

    EXPECT_NE(manifest.FindByGuid(lakeGuid), nullptr) << "control: the scene that the project holds did not ship";
    EXPECT_EQ(collector.ShipErrors(),
              std::vector<std::string>{"The build's scene list names scenes that are not in the project: "
                                       "Scenes/Gone.scene, Scenes/Cave.scene. Restore them, or remove them from the "
                                       "list, then export again."});
}

// A shipped terrain library that does not parse ships with one warning that names it and gives the parser's error.
// The registry read the file before the export and logged nothing then; the walk serves that stored read.
TEST_F(BuildSceneCollection, AShippedFileThatDoesNotParseWarnsByNameAndTheRegistryLogsNothing)
{
    WriteTextFile(m_ProjectAssets / "Textures" / "Ground.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Terrain" / "Ground.terrainmatlib",
                  "{ \"materials\": [ { \"slotId\": 0, \"albedoTexture\": \"Textures/Ground.png\" }\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Lake.scene",
                  "[scene name=\"Lake\" version=1]\n"
                  "[entity id=\"ground\"]\n"
                  "Name.value = \"Ground\"\n"
                  "Terrain.materialLibrary = [path=\"Terrain/Ground.terrainmatlib\"]\n");
    Mount();
    const GUID libraryGuid = GuidOf(m_ProjectAssets / "Terrain" / "Ground.terrainmatlib");
    ASSERT_FALSE(libraryGuid.IsNull());
    std::vector<std::string> registryWarnings;
    {
        TestLog::ScopedEngineLogCapture capture(&registryWarnings, Logger::LogLevel::Warning);
        EXPECT_TRUE(m_AssetManager.GetRegistry().GetDependencies(libraryGuid).empty());
        Logger::Log::Flush();
    }
    EXPECT_TRUE(registryWarnings.empty()) << registryWarnings.front();

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Lake.scene"});

    ASSERT_NE(manifest.FindByGuid(libraryGuid), nullptr) << "the walk did not reach the library";
    EXPECT_TRUE(collector.ShipErrors().empty()) << collector.ShipErrors().front();
    ASSERT_EQ(collector.WalkWarnings().size(), 1u) << testing::PrintToString(collector.WalkWarnings());
    const std::string& warning = collector.WalkWarnings().front();
    EXPECT_TRUE(warning.starts_with("The export ships Terrain/Ground.terrainmatlib, but the file does not parse"))
        << warning;
    EXPECT_NE(warning.find("parse error"), std::string::npos) << "the parser's error is not in the warning: " << warning;
}

// A shipped scene that the export cannot open stops it by name. An empty scene is read. A folder in the file's
// place fails the open on every platform.
TEST_F(BuildSceneCollection, AnUnreadableSceneStopsTheExportByNameAndAnEmptySceneIsRead)
{
    WriteTextFile(m_ProjectAssets / "Materials" / "Stone.mat", "{}\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Empty.scene", "");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Lake.scene",
                  "[scene name=\"Lake\" version=1]\n"
                  "[entity id=\"rock\"]\n"
                  "Name.value = \"Rock\"\n"
                  "MeshRenderer.material = [path=\"Materials/Stone.mat\"]\n");
    Mount();
    const GUID emptyGuid = GuidOf(m_ProjectAssets / "Scenes" / "Empty.scene");
    const GUID lakeGuid = GuidOf(m_ProjectAssets / "Scenes" / "Lake.scene");
    const GUID stoneGuid = GuidOf(m_ProjectAssets / "Materials" / "Stone.mat");
    ASSERT_FALSE(emptyGuid.IsNull());
    ASSERT_FALSE(lakeGuid.IsNull());
    ASSERT_FALSE(stoneGuid.IsNull());
    fs::remove(m_ProjectAssets / "Scenes" / "Lake.scene");
    fs::create_directory(m_ProjectAssets / "Scenes" / "Lake.scene");

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Empty.scene", "Scenes/Lake.scene"});

    EXPECT_NE(manifest.FindByGuid(emptyGuid), nullptr) << "the empty scene did not ship";
    const AssetManifestEntry* lake = manifest.FindByGuid(lakeGuid);
    ASSERT_NE(lake, nullptr);
    EXPECT_EQ(collector.ShipErrors(),
              std::vector<std::string>{AssetCollector::DescribeUnreadable(lake->sourcePath, {})});
    EXPECT_EQ(AssetCollector::DescribeUnreadable(lake->sourcePath, {}),
              "The export could not read " + PathToUtf8(lake->sourcePath) +
                  ". Close the program that locks it or make it readable, then export again.");
}

// "Gone" sends the person to look for a file that is there, in a folder deeper than a plain Windows path reaches.
TEST(BuildUnreadableFile, AFileInADeepFolderThatDoesNotOpenIsNotCalledGone)
{
    const TestUtils::ScopedDeepTempDir temp{"ge_export_deep"};
    const fs::path file = temp.Path() / TestUtils::LongRelativeFolder(280) / "Stone.mat";
    fs::create_directories(FileSystem::ExtendedLengthPath(file)); // a folder at the name does not open as a file
    EXPECT_TRUE(AssetCollector::DescribeUnreadable(file, {}).starts_with("The export could not read "));
    EXPECT_TRUE(AssetCollector::DescribeUnreadable(file.parent_path() / "None.mat", {}).starts_with("The export ships "))
        << "the control";
}

// A material that a readable scene names and the export cannot open stops it by the material's name. The walk
// does not follow the material's stored edges, so the texture that only the material names does not ship.
TEST_F(BuildSceneCollection, AnUnreadableMaterialStopsTheExportByName)
{
    WriteTextFile(m_ProjectAssets / "Textures" / "Rock.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Materials" / "Stone.mat",
                  "{ \"textures\": { \"albedoMap\": \"Textures/Rock.png\" } }\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Lake.scene",
                  "[scene name=\"Lake\" version=1]\n"
                  "[entity id=\"rock\"]\n"
                  "Name.value = \"Rock\"\n"
                  "MeshRenderer.material = [path=\"Materials/Stone.mat\"]\n");
    Mount();
    const GUID stoneGuid = GuidOf(m_ProjectAssets / "Materials" / "Stone.mat");
    const GUID rockGuid = GuidOf(m_ProjectAssets / "Textures" / "Rock.png");
    ASSERT_FALSE(stoneGuid.IsNull());
    ASSERT_FALSE(rockGuid.IsNull());
    const Vector<GUID> stored = m_AssetManager.GetRegistry().GetDependencies(stoneGuid);
    ASSERT_NE(std::find(stored.begin(), stored.end(), rockGuid), stored.end()) << "the material stores no texture edge";
    fs::remove(m_ProjectAssets / "Materials" / "Stone.mat");
    fs::create_directory(m_ProjectAssets / "Materials" / "Stone.mat");

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Lake.scene"});

    const AssetManifestEntry* stone = manifest.FindByGuid(stoneGuid);
    ASSERT_NE(stone, nullptr) << "the walk did not reach the material";
    EXPECT_EQ(collector.ShipErrors(),
              std::vector<std::string>{AssetCollector::DescribeUnreadable(stone->sourcePath, {})});
    EXPECT_EQ(manifest.FindByGuid(rockGuid), nullptr) << "the walk followed the stored edges of a material it could "
                                                         "not open";
}

// A material that is gone at the export and whose row the registry still holds stops it by name, and the error
// names the scene that uses it. The scene names it by GUID: a path edge to a gone file does not resolve.
TEST_F(BuildSceneCollection, AGoneMaterialStopsTheExportAndNamesTheSceneThatUsesIt)
{
    WriteTextFile(m_ProjectAssets / "Materials" / "Stone.mat", "{}\n");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Lake.scene", "[scene name=\"Lake\" version=1]\n");
    Mount();
    const GUID stoneGuid = GuidOf(m_ProjectAssets / "Materials" / "Stone.mat");
    ASSERT_FALSE(stoneGuid.IsNull());
    WriteTextFile(m_ProjectAssets / "Scenes" / "Lake.scene",
                  "[scene name=\"Lake\" version=1]\n"
                  "[entity id=\"rock\"]\n"
                  "Name.value = \"Rock\"\n"
                  "MeshRenderer.material = [path=\"Materials/Stone.mat\" guid=\"" + stoneGuid.ToString() + "\"]\n");
    fs::remove(m_ProjectAssets / "Materials" / "Stone.mat");

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Lake.scene"});

    const AssetManifestEntry* stone = manifest.FindByGuid(stoneGuid);
    ASSERT_NE(stone, nullptr) << "the walk did not reach the material";
    ASSERT_EQ(collector.ShipErrors().size(), 1u) << testing::PrintToString(collector.ShipErrors());
    const std::string& error = collector.ShipErrors().front();
    EXPECT_TRUE(error.starts_with("The export ships " + PathToUtf8(stone->sourcePath) + ", but the file is gone (a "
                                  "shipped asset uses it: "))
        << error;
    EXPECT_NE(error.find("Lake.scene -> "), std::string::npos) << error;
    // The registry can keep a path in another case than the authored one, so the name comes from the entry.
    EXPECT_TRUE(error.ends_with(PathToUtf8(stone->sourcePath.filename()) +
                                "). Restore it, or remove what uses it, then export again."))
        << error;
}
