// Ship rules: a folder's rule in the asset database sets Always, Never or Inferred for what is under it,
// and the export's collection (every target's) applies them. A game that opens files by path
// marks their folder Always; a folder of content that must not ship is Never.

#include "Assets/AssetManager.h"
#include "AssetDatabase/AssetRecord.h"
#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "Assets/AssetRegistry.h"
#include "Assets/RuntimeHumanoidProfile.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/ShipRules.h"
#include "Engine/GameUI/GameUIHost.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "ShippedSceneRead.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "UI/ControlAssetPaths.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <set>
#include <sstream>
#include <string>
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

std::string Prefab(const std::string& name, const std::string& texturePath)
{
    return "[prefab name=\"" + name + "\" version=1]\n"
           "[entity id=\"root\"]\n"
           "Name.value = \"" + name + "\"\n"
           "MeshRenderer.material = [path=\"" + texturePath + "\"]\n";
}

std::string SceneSpawning(const std::string& name, const std::string& prefabPath)
{
    return "[scene name=\"" + name + "\" version=1]\n"
           "[resource id=\"thing\" path=\"" + prefabPath + "\"]\n"
           "\n"
           "[prefab id=\"thing_0\" source=\"thing\"]\n"
           "Transform.position = (0, 0, 0)\n";
}

// A scene whose UI document uses the style sheet at `sheetPath`.
std::string SceneStyledBy(const std::string& sheetPath)
{
    return "[scene name=\"Hud\" version=1]\n"
           "[entity id=\"ui\"]\n"
           "Name.value = \"UI\"\n"
           "UIDocument.Style = [path=\"" + sheetPath + "\"]\n";
}

// The lines of `lines` that hold `text`.
std::vector<std::string> LinesWith(const std::vector<std::string>& lines, std::string_view text)
{
    std::vector<std::string> found;
    std::copy_if(lines.begin(), lines.end(), std::back_inserter(found),
                 [text](const std::string& line) { return line.find(text) != std::string::npos; });
    return found;
}

class ShipRulesCollection : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        WriteTextFile(m_EditorAssets / GameUIHost::kDefaultFontPath, "TTFDATA");
        WriteTextFile(m_EditorAssets / kRuntimeHumanoidProfilePath, "{}");
        for (std::string_view path : UI::kControlAssetPaths)
            WriteTextFile(m_EditorAssets / path, ".x { width: 1px; }\n");
        WriteTextFile(m_ProjectAssets / "Scenes" / "Main.scene", "[scene name=\"Main\" version=1]\n");
    }

    void TearDown() override { m_AssetManager.Shutdown(); }

    void Mount()
    {
        ASSERT_TRUE(m_AssetManager.Initialize(m_ProjectAssets, nullptr,
                                              m_Root.Path() / "project" / "AssetDatabase.assetdb",
                                              m_Root.Path() / "project" / ".Cache" / "AssetDatabase"));
        AssetSourceDesc editorSource{};
        editorSource.Alias = std::string(kAssetSourceAliasEditor);
        editorSource.Root = m_EditorAssets;
        editorSource.RegisterFileWatcher = false;
        ASSERT_TRUE(m_AssetManager.RegisterSource(editorSource));
        m_AssetManager.WaitForStartupScan(std::string(kAssetSourceAliasEditor));
        m_AssetManager.WaitForStartupScan();
        m_Mounted = true;
        for (const auto& [folder, rule] : m_PendingFolderRules)
            SetFolderRule(folder, rule);
        m_PendingFolderRules.clear();
    }

    // Sets a folder's ship rule through the registry. A rule set before Mount is set when Mount ends.
    void SetFolderRule(const std::string& folder, const std::string& rule)
    {
        if (!m_Mounted)
        {
            m_PendingFolderRules.emplace_back(folder, rule);
            return;
        }
        ASSERT_TRUE(m_AssetManager.GetRegistry().SetSourceFolderShipRule(kAssetSourceAliasProject, folder, rule))
            << folder;
    }

    // A fresh clone has Assets/ and AssetDatabase.assetdb, and no .Cache/.
    void RemountLikeAFreshClone()
    {
        m_AssetManager.Shutdown();
        fs::remove_all(m_Root.Path() / "project" / ".Cache");
        Mount();
    }

    // The staged paths of a collection, or the error when it fails.
    bool Collect(const std::vector<std::string>& scenes, std::set<std::string>& outShipped, std::string& outError)
    {
        AssetCollector collector(m_AssetManager);
        AssetManifest manifest;
        m_Warnings.clear();
        if (!collector.CollectGameContent(scenes, {}, m_ProjectAssets, manifest, m_Warnings, outError))
            return false;
        for (const AssetManifestEntry& entry : manifest.entries)
            outShipped.insert(PathToUtf8(entry.outputPath));
        return true;
    }

    std::set<std::string> WithEngineDefaults(std::set<std::string> paths) const
    {
        paths.insert(std::string("Assets/") + GameUIHost::kDefaultFontPath);
        paths.insert(std::string("Assets/") + kRuntimeHumanoidProfilePath);
        for (std::string_view path : UI::kControlAssetPaths)
            paths.insert("Assets/" + std::string(path));
        return paths;
    }

    // Mounts a database that holds `line` and a Data/ folder. The export stops on the line, a rule change and a
    // save that rewrites the file whole keep the line, and the export stops on it again.
    void ExpectTheExportStopsOnTheLineAndASaveKeepsIt(const std::string& line)
    {
        WriteTextFile(m_ProjectAssets / "Data" / "units.json", "{}");
        const fs::path database = m_Root.Path() / "project" / "AssetDatabase.assetdb";
        WriteTextFile(database, "{\"format\":\"assetdb\",\"version\":2}\n" + line + "\n");
        Mount();
        const std::string expected = "The asset database holds a folder ship rule that cannot be read: " + line +
                                     ". A rule names a folder under the asset root and one of always, never or "
                                     "inferred. Fix or delete the line in AssetDatabase.assetdb, then set Ship in "
                                     "builds on the folder again in the Inspector.";
        std::set<std::string> shipped;
        std::string error;
        EXPECT_FALSE(Collect({"Scenes/Main.scene"}, shipped, error));
        EXPECT_EQ(error, expected);

        // A folder rule change makes the next save a snapshot.
        SetFolderRule("Data", "always");
        RemountLikeAFreshClone();
        std::ifstream in(database, std::ios::binary);
        std::ostringstream text;
        text << in.rdbuf();
        EXPECT_NE(text.str().find(line + "\n"), std::string::npos) << text.str();
        EXPECT_NE(text.str().find("{\"folder_rule\":\"Data\",\"ship\":\"always\"}"), std::string::npos) << text.str();
        error.clear();
        EXPECT_FALSE(Collect({"Scenes/Main.scene"}, shipped, error));
        EXPECT_EQ(error, expected);
    }

    const TestUtils::ScopedTempDir m_Root{TestUtils::MakeUniqueTempDirectory("ge_ship_rules")};
    const fs::path m_ProjectAssets = m_Root.Path() / "project" / "Assets";
    const fs::path m_EditorAssets = m_Root.Path() / "editor" / "Assets";
    AssetManager m_AssetManager;
    std::vector<std::string> m_Warnings; // The last Collect's warnings.
    bool m_Mounted = false;
    std::vector<std::pair<std::string, std::string>> m_PendingFolderRules;
};

void SetOwnRule(AssetRegistry& registry, const fs::path& asset, std::string_view rule)
{
    ASSERT_TRUE(registry.SetMetaValue(asset, std::string(ShipRules::kAssetMetaKey), std::string(rule))) << asset;
}

// Holds the one worker of `pool` until `release` is set, so a scan on that pool waits.
JobSystem::TaskHandle HoldWorker(JobSystem::WorkStealingThreadPool& pool, std::promise<void>& release)
{
    const auto held = std::make_shared<std::promise<void>>();
    const JobSystem::TaskHandle holder = pool.Submit([held, released = release.get_future().share()] {
        held->set_value();
        released.wait();
    });
    held->get_future().wait();
    return holder;
}
} // namespace

TEST_F(ShipRulesCollection, AnAlwaysFolderShipsWhatNothingUsesWithWhatItNames)
{
    SetFolderRule("Data", "always");
    WriteTextFile(m_ProjectAssets / "Data" / "units.json", R"({"model": "Textures/Unit.png"})");
    WriteTextFile(m_ProjectAssets / "Data" / "maps" / "lakeside.json", "{}");
    SetFolderRule("Data/drafts", "inferred");
    WriteTextFile(m_ProjectAssets / "Data" / "drafts" / "next.json", "{}");
    WriteTextFile(m_ProjectAssets / "Data" / "Loader.cpp", "int Load();");
    WriteTextFile(m_ProjectAssets / "Data" / "Menu.backup.scene", "[scene name=\"Menu\" version=1]\n");
    WriteTextFile(m_ProjectAssets / "Textures" / "Unit.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Textures" / "Unused.png", "PNGDATA");
    Mount();

    std::set<std::string> shipped;
    std::string error;
    ASSERT_TRUE(Collect({"Scenes/Main.scene"}, shipped, error)) << error;
    EXPECT_EQ(shipped, WithEngineDefaults({"Assets/Scenes/Main.scene", "Assets/Data/units.json",
                                           "Assets/Data/maps/lakeside.json", "Assets/Data/Menu.backup.scene",
                                           "Assets/Textures/Unit.png"}));
}

TEST_F(ShipRulesCollection, AnAlwaysClosureShipsAFileThatCameAfterTheLastReadOfItsReferrer)
{
    // The material names its texture by path, and nothing names the texture by GUID.
    SetFolderRule("Data", "always");
    WriteTextFile(m_ProjectAssets / "Data" / "units.json", R"({"material": "Materials/Unit.material"})");
    WriteTextFile(m_ProjectAssets / "Materials" / "Unit.material", R"({"textures": {"Albedo": "Textures/Unit.png"}})");
    Mount();
    // A second session: the edge cache opens only when the asset database existed at mount.
    m_AssetManager.Shutdown();
    Mount();
    // The cache keeps the edges of this read, and the texture is not there yet.
    AssetRegistry& registry = m_AssetManager.GetRegistry();
    const GUID material = registry.GetAssetGUID(m_ProjectAssets / "Materials" / "Unit.material");
    ASSERT_FALSE(material.IsNull());
    ASSERT_TRUE(registry.RefreshDependencies(material).empty());
    WriteTextFile(m_ProjectAssets / "Textures" / "Unit.png", "PNGDATA");
    ASSERT_TRUE(registry.RegisterAsset(m_ProjectAssets / "Textures" / "Unit.png"));

    const std::set<std::string> expected = WithEngineDefaults(
        {"Assets/Scenes/Main.scene", "Assets/Data/units.json", "Assets/Materials/Unit.material",
         "Assets/Textures/Unit.png"});
    for (int exportIndex = 0; exportIndex < 2; ++exportIndex)
    {
        std::set<std::string> shipped;
        std::string error;
        ASSERT_TRUE(Collect({"Scenes/Main.scene"}, shipped, error)) << error;
        EXPECT_EQ(shipped, expected) << "export " << exportIndex;
    }
}

TEST_F(ShipRulesCollection, ANeverAssetAShippedAssetUsesFailsTheExportAndNamesTheChain)
{
    WriteTextFile(m_ProjectAssets / "Scenes" / "Castle.scene", SceneSpawning("Castle", "Prefabs/Wall.prefab"));
    WriteTextFile(m_ProjectAssets / "Prefabs" / "Wall.prefab", Prefab("Wall", "Textures/Old/Wall.png"));
    SetFolderRule("Textures/Old", "never");
    WriteTextFile(m_ProjectAssets / "Textures" / "Old" / "Wall.png", "PNGDATA");
    Mount();

    std::set<std::string> shipped;
    std::string error;
    EXPECT_FALSE(Collect({"Scenes/Castle.scene"}, shipped, error));
    EXPECT_EQ(error, "Textures/Old/Wall.png is set to Never ship (from its folder Textures/Old/), but a shipped "
                     "asset uses it: Scenes/Castle.scene -> Prefabs/Wall.prefab -> Textures/Old/Wall.png. Remove the "
                     "reference, or change the rule.");
}

// A sheet names a family, not a file: a face under a Never rule leaves the family, and the export goes on.
TEST_F(ShipRulesCollection, AFaceUnderANeverRuleLeavesTheFamilyAndTheOtherFaceShips)
{
    WriteTextFile(m_ProjectAssets / "Scenes" / "Hud.scene", SceneStyledBy("UI/Hud.css"));
    WriteTextFile(m_ProjectAssets / "UI" / "Hud.css", ".score { font-family: GameSans; }\n");
    WriteTextFile(m_ProjectAssets / "Fonts" / "GameSans-Regular.ttf", "TTFDATA");
    SetFolderRule("Fonts/Old", "never");
    WriteTextFile(m_ProjectAssets / "Fonts" / "Old" / "GameSans-Bold.ttf", "TTFDATA");
    Mount();

    std::set<std::string> shipped;
    std::string error;
    ASSERT_TRUE(Collect({"Scenes/Hud.scene"}, shipped, error)) << error;
    EXPECT_EQ(shipped.count("Assets/Fonts/GameSans-Regular.ttf"), 1u);
    EXPECT_EQ(shipped.count("Assets/Fonts/Old/GameSans-Bold.ttf"), 0u);
    EXPECT_TRUE(LinesWith(m_Warnings, "Font family").empty()) << LinesWith(m_Warnings, "Font family")[0];
}

TEST_F(ShipRulesCollection, AFamilyWhoseEveryFaceIsUnderANeverRuleWarnsOnceAndShipsNoFace)
{
    WriteTextFile(m_ProjectAssets / "Scenes" / "Hud.scene", SceneStyledBy("UI/Hud.css"));
    WriteTextFile(m_ProjectAssets / "UI" / "Hud.css", ".score { font-family: GameSans; }\n");
    SetFolderRule("Fonts/Old", "never");
    WriteTextFile(m_ProjectAssets / "Fonts" / "Old" / "GameSans-Regular.ttf", "TTFDATA");
    WriteTextFile(m_ProjectAssets / "Fonts" / "Old" / "GameSans-Bold.ttf", "TTFDATA");
    Mount();

    std::set<std::string> shipped;
    std::string error;
    ASSERT_TRUE(Collect({"Scenes/Hud.scene"}, shipped, error)) << error;
    EXPECT_EQ(shipped.count("Assets/Fonts/Old/GameSans-Regular.ttf"), 0u);
    EXPECT_EQ(shipped.count("Assets/Fonts/Old/GameSans-Bold.ttf"), 0u);
    const std::vector<std::string> warnings = LinesWith(m_Warnings, "Font family");
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_EQ(warnings[0], "Font family 'GameSans' that UI/Hud.css names has font files, but each is kept out of the "
                           "export by a Never rule or is not shippable content, so the export ships no face for it. "
                           "Change the rule, move a font file that is not shippable content (one under an Editor "
                           "folder, for example), or change the family.");
}

TEST_F(ShipRulesCollection, AFaceThatIsNotShippableContentLeavesTheFamily)
{
    WriteTextFile(m_ProjectAssets / "Scenes" / "Hud.scene", SceneStyledBy("UI/Hud.css"));
    WriteTextFile(m_ProjectAssets / "UI" / "Hud.css", ".score { font-family: GameSans; }\n");
    WriteTextFile(m_ProjectAssets / "Editor" / "Fonts" / "GameSans-Regular.ttf", "TTFDATA");
    Mount();
    ASSERT_FALSE(m_AssetManager.GetRegistry().GetAssetGUID(m_ProjectAssets / "Editor" / "Fonts" / "GameSans-Regular.ttf")
                     .IsNull());

    std::set<std::string> shipped;
    std::string error;
    ASSERT_TRUE(Collect({"Scenes/Hud.scene"}, shipped, error)) << error;
    EXPECT_EQ(shipped.count("Assets/Editor/Fonts/GameSans-Regular.ttf"), 0u);
    const std::vector<std::string> warnings = LinesWith(m_Warnings, "Font family 'GameSans'");
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings[0].find("each is kept out of the export"), std::string::npos) << warnings[0];
}

// A family warning names a sheet of another mount by the mount and the path in it, never by its absolute path.
TEST_F(ShipRulesCollection, AFamilyWarningNamesASheetOutsideTheProjectByItsMount)
{
    std::string sheet;
    for (std::string_view path : UI::kControlAssetPaths)
        if (sheet.empty() && path.ends_with(".css"))
            sheet = std::string(path);
    ASSERT_FALSE(sheet.empty());
    WriteTextFile(m_EditorAssets / sheet, ".x { font-family: Missing; }\n");
    Mount();

    std::set<std::string> shipped;
    std::string error;
    ASSERT_TRUE(Collect({"Scenes/Main.scene"}, shipped, error)) << error;
    const std::vector<std::string> warnings = LinesWith(m_Warnings, "Font family 'Missing'");
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_TRUE(warnings[0].starts_with("Font family 'Missing' that editor/" + sheet + " names has no font file"))
        << warnings[0];
}

TEST_F(ShipRulesCollection, AnAssetsOwnNeverRuleAShippedAssetUsesFailsTheExportAndNamesTheChain)
{
    WriteTextFile(m_ProjectAssets / "Scenes" / "Castle.scene", SceneSpawning("Castle", "Prefabs/Wall.prefab"));
    WriteTextFile(m_ProjectAssets / "Prefabs" / "Wall.prefab", Prefab("Wall", "Textures/Wall.png"));
    WriteTextFile(m_ProjectAssets / "Textures" / "Wall.png", "PNGDATA");
    Mount();
    SetOwnRule(m_AssetManager.GetRegistry(), m_ProjectAssets / "Textures" / "Wall.png", "never");

    std::set<std::string> shipped;
    std::string error;
    EXPECT_FALSE(Collect({"Scenes/Castle.scene"}, shipped, error));
    EXPECT_EQ(error, "Textures/Wall.png is set to Never ship (from its own rule), but a shipped asset uses it: "
                     "Scenes/Castle.scene -> Prefabs/Wall.prefab -> Textures/Wall.png. Remove the reference, or "
                     "change the rule.");
}

// The rule keys and the chain sentence are UTF-8 on every platform, so a folder name that is not
// ASCII matches its rule.
TEST_F(ShipRulesCollection, ANeverFolderWithANameThatIsNotAsciiFailsTheExportAndNamesTheChain)
{
    const fs::path folder(u8"\u4E2D");
    const std::string folderName = PathToUtf8(folder);
    WriteTextFile(m_ProjectAssets / "Scenes" / "Castle.scene", SceneSpawning("Castle", "Prefabs/Wall.prefab"));
    WriteTextFile(m_ProjectAssets / "Prefabs" / "Wall.prefab", Prefab("Wall", folderName + "/Wall.png"));
    SetFolderRule(PathToUtf8(folder), "never");
    WriteTextFile(m_ProjectAssets / folder / "Wall.png", "PNGDATA");
    Mount();

    std::set<std::string> shipped;
    std::string error;
    EXPECT_FALSE(Collect({"Scenes/Castle.scene"}, shipped, error));
    EXPECT_EQ(error, folderName + "/Wall.png is set to Never ship (from its folder " + folderName +
                         "/), but a shipped asset uses it: Scenes/Castle.scene -> Prefabs/Wall.prefab -> " + folderName +
                         "/Wall.png. Remove the reference, or change the rule.");
}

TEST_F(ShipRulesCollection, ANeverSceneInTheSceneListFailsTheExport)
{
    SetFolderRule("Scenes/Tests", "never");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Tests" / "Probe.scene", "[scene name=\"Probe\" version=1]\n");
    Mount();

    std::set<std::string> shipped;
    std::string error;
    EXPECT_FALSE(Collect({"Scenes/Main.scene", "Scenes/Tests/Probe.scene"}, shipped, error));
    EXPECT_EQ(error, "Scenes/Tests/Probe.scene is set to Never ship (from its folder Scenes/Tests/), but it is in "
                     "the build's scene list. Remove it from the list, or change the rule.");
}

TEST_F(ShipRulesCollection, ADataFileThatNamesANeverAssetByPathFailsTheExport)
{
    SetFolderRule("Data", "always");
    WriteTextFile(m_ProjectAssets / "Data" / "units.json", "{\"map\": \"Old/lake.json\"}");
    SetFolderRule("Old", "never");
    WriteTextFile(m_ProjectAssets / "Old" / "lake.json", "{}");
    Mount();

    std::set<std::string> shipped;
    std::string error;
    EXPECT_FALSE(Collect({"Scenes/Main.scene"}, shipped, error));
    EXPECT_EQ(error, "Old/lake.json is set to Never ship (from its folder Old/), but a shipped asset uses it: "
                     "Data/units.json -> Old/lake.json. Remove the reference, or change the rule.");
}

TEST_F(ShipRulesCollection, WithNoSceneAnAlwaysFolderShipsAloneAndSkipsNever)
{
    SetFolderRule("Data", "always");
    WriteTextFile(m_ProjectAssets / "Data" / "units.json", "{}");
    SetFolderRule("Old", "never");
    WriteTextFile(m_ProjectAssets / "Old" / "units.json", "{}");
    WriteTextFile(m_ProjectAssets / "Textures" / "Unused.png", "PNGDATA");
    Mount();

    std::set<std::string> shipped;
    std::string error;
    ASSERT_TRUE(Collect({}, shipped, error)) << error;
    EXPECT_EQ(shipped, WithEngineDefaults({"Assets/Data/units.json"}));
}

TEST_F(ShipRulesCollection, AnExportThatFindsNoListedSceneFailsAndNamesTheMissingScenes)
{
    WriteTextFile(m_ProjectAssets / "Textures" / "Unused.png", "PNGDATA");
    Mount();

    std::set<std::string> shipped;
    std::string error;
    EXPECT_FALSE(Collect({"Scenes/Missing.scene", "Maps/Lake.scene"}, shipped, error));
    EXPECT_TRUE(shipped.empty());
    EXPECT_EQ(error, "The build's scene list names scenes that are not in the project: Scenes/Missing.scene, "
                     "Maps/Lake.scene. Restore them, or remove them from the list, then export again.");
}

// The scene list holds UTF-8 text. On Windows a path built from it as a narrow string reads the active code page,
// so the scene is not found.
TEST_F(ShipRulesCollection, AListedSceneWithANonAsciiNameShips)
{
    WriteTextFile(m_ProjectAssets / "Scenes" / PathFromUtf8("H\xC3\xB6hle.scene"), "[scene name=\"Cave\" version=1]\n");
    Mount();

    std::set<std::string> shipped;
    std::string error;
    ASSERT_TRUE(Collect({"Scenes/H\xC3\xB6hle.scene"}, shipped, error)) << error;
    EXPECT_EQ(shipped.count("Assets/Scenes/H\xC3\xB6hle.scene"), 1u);
}

// Autosave writes no backup beside a scene, so a scene whose name ends in .backup.scene, in any letter case, is a
// scene like any other: listed in the build, it ships.
TEST_F(ShipRulesCollection, AListedSceneNamedLikeABackupShips)
{
    WriteTextFile(m_ProjectAssets / "Scenes" / "Lake.Backup.scene", "[scene name=\"Lake\" version=1]\n");
    Mount();

    std::set<std::string> shipped;
    std::string error;
    ASSERT_TRUE(Collect({"Scenes/Lake.Backup.scene"}, shipped, error)) << error;
    EXPECT_EQ(shipped.count("Assets/Scenes/Lake.Backup.scene"), 1u);
}

// game.config holds UTF-8 text. On Windows a path built from it as a narrow string reads the active code page, and
// the common code pages do not hold "洞" (U+6D1E).
TEST_F(ShipRulesCollection, ARenderPipelineWithACharacterNoWindowsCodePageHoldsShips)
{
    WriteTextFile(m_ProjectAssets / "Scenes" / "Main.scene", "[scene name=\"Main\" version=1]\n");
    WriteTextFile(m_ProjectAssets / "RenderPipelines" / PathFromUtf8("\xE6\xB4\x9E.rendergraph"),
                  R"({"schemaVersion": 2, "passes": []})");
    Mount();

    AssetCollector collector(m_AssetManager);
    AssetManifest manifest;
    std::string error;
    ASSERT_TRUE(collector.CollectGameContent({"Scenes/Main.scene"}, "RenderPipelines/\xE6\xB4\x9E.rendergraph",
                                             m_ProjectAssets, manifest, m_Warnings, error))
        << error;
    std::set<std::string> shipped;
    for (const AssetManifestEntry& entry : manifest.entries)
        shipped.insert(PathToUtf8(entry.outputPath));
    EXPECT_EQ(shipped.count("Assets/RenderPipelines/\xE6\xB4\x9E.rendergraph"), 1u);
}

// A windowed Player does not start without its render pipeline. The export stops when the pipeline is in no asset
// source, never ships or is left out of the asset scan, with the pipeline's path and the fix.
TEST_F(ShipRulesCollection, ARenderPipelineThatCannotShipStopsTheExportWithItsPathAndTheFix)
{
    struct RefusedCase
    {
        std::string Pipeline;
        std::string Error;
    };
    const RefusedCase cases[] = {
        {"RenderPipelines/Gone.rendergraph",
         "The render pipeline RenderPipelines/Gone.rendergraph is not in the project or in an enabled package, so the "
         "exported game does not start with a window. Restore the file, or choose another render pipeline in Settings > "
         "Build, then export again. A game that runs only with --headless needs one too."},
        {"Editor/Night.rendergraph",
         "The render pipeline Editor/Night.rendergraph never ships, because it is in an Editor folder, so the exported "
         "game does not start with a window. Move or rename the file, or choose another render pipeline in Settings > "
         "Build, then export again. A game that runs only with --headless needs one too."},
        // The scan leaves out the next two files.
        {"RenderPipelines/.Hidden.rendergraph",
         "The render pipeline RenderPipelines/.Hidden.rendergraph never ships, because it is a hidden file, so the "
         "exported game does not start with a window. Move or rename the file, or choose another render pipeline in "
         "Settings > Build, then export again. A game that runs only with --headless needs one too."},
        {"Library/Old.rendergraph",
         "The render pipeline Library/Old.rendergraph is not in the asset registry, so it cannot ship and the exported "
         "game does not start with a window. The asset scan leaves out what .assetignore names and the folders build, "
         "out, Library and Generated at the top of the assets. Move or rename the file, or choose another render "
         "pipeline in Settings > Build, then export again. A game that runs only with --headless needs one too."},
    };
    for (const char* present :
         {"Editor/Night.rendergraph", "RenderPipelines/.Hidden.rendergraph", "Library/Old.rendergraph"})
        WriteTextFile(m_ProjectAssets / present, R"({"schemaVersion": 2, "passes": []})");
    Mount();
    for (const RefusedCase& refused : cases)
    {
        AssetCollector collector(m_AssetManager);
        AssetManifest manifest;
        std::string error;
        EXPECT_FALSE(collector.CollectGameContent({"Scenes/Main.scene"}, refused.Pipeline, m_ProjectAssets, manifest,
                                                  m_Warnings, error))
            << refused.Pipeline;
        EXPECT_EQ(error, refused.Error);
    }
}

// The game cannot load a scene that does not parse. It loads a scene without the parts of an instance whose prefab is
// gone or never ships, and without the objects of a subscene with such a fault. The export reads each shipped scene as
// the game does, listed or not, and gives one line for each: the scene, the subscene, the place, the reason and the
// repair. A subscene that is switched off, itself or by the one around it, gives a warning and stops no export. The
// game never opens a scene file of another program: the export does not read it.
TEST_F(ShipRulesCollection, EachShippedSceneThatTheGameDoesNotLoadWholeIsNamedWithThePlaceAndTheReason)
{
    const fs::path scenes = m_ProjectAssets / "Scenes";
    WriteTextFile(scenes / "Merged.scene", "<<<<<<< HEAD\n[scene name=\"Merged\" version=1]\n");
    WriteTextFile(scenes / "House.scene", "[scene name=\"House\" version=1]\n"
                                          "[resource id=\"crate\" path=\"Props/Crate.prefab\"]\n"
                                          "[prefab id=\"crate_1\" source=\"crate\"]\n");
    WriteTextFile(scenes / "Yard.scene", "[scene name=\"Yard\" version=1]\n"
                                         "[resource id=\"probe\" path=\"Editor/Probe.prefab\"]\n"
                                         "[resource id=\"fence\" path=\"Props/Fence.prefab\"]\n"
                                         "[prefab id=\"probe_1\" source=\"probe\"]\n"
                                         "[prefab id=\"fence_1\" source=\"fence\"]\n");
    WriteTextFile(scenes / "Shed.scene", "[scene name=\"Shed\" version=1]\n"
                                         "[resource id=\"lamp\" path=\"Props/.Lamp.prefab\"]\n"
                                         "[prefab id=\"lamp_1\" source=\"lamp\"]\n");
    for (const char* prefab : {"Editor/Probe.prefab", "Props/Fence.prefab", "Props/.Lamp.prefab"})
        WriteTextFile(m_ProjectAssets / prefab, "[prefab name=\"Part\" version=1]\n"
                                                "[entity id=\"root\"]\n"
                                                "Name.value = \"Part\"\n");
    WriteTextFile(m_ProjectAssets / "Maps" / "Town.scene", "[scene name=\"Town\" version=1]\n"
                                                           "[resource id=\"well\" path=\"Maps/Well.scene\"]\n"
                                                           "[resource id=\"probe\" path=\"Editor/Probe.scene\"]\n"
                                                           "[resource id=\"farm\" path=\"Maps/Farm.scene\"]\n"
                                                           "[subscene id=\"well_1\" source=\"well\"]\n"
                                                           "[subscene id=\"probe_1\" source=\"probe\"]\n"
                                                           "[subscene id=\"probe_2\" source=\"probe\"]\n"
                                                           "[subscene id=\"farm_1\" source=\"farm\"]\n");
    WriteTextFile(m_ProjectAssets / "Maps" / "Farm.scene", "[scene name=\"Farm\" version=1]\n"
                                                           "[resource id=\"crate\" path=\"Props/Crate.prefab\"]\n"
                                                           "[prefab id=\"crate_1\" source=\"crate\"]\n");
    WriteTextFile(m_ProjectAssets / "Editor" / "Probe.scene", "[scene name=\"Probe\" version=1]\n");
    WriteTextFile(m_ProjectAssets / "Maps" / "Camp.scene", "[scene name=\"Camp\" version=1]\n"
                                                           "[resource id=\"mine\" path=\"Maps/Mine.scene\"]\n"
                                                           "[resource id=\"probe\" path=\"Editor/Probe.scene\"]\n"
                                                           "[subscene id=\"mine_1\" source=\"mine\"]\n"
                                                           "enabled = false\n"
                                                           "[subscene id=\"probe_1\" source=\"probe\"]\n"
                                                           "enabled = false\n");
    const std::string region = "[scene name=\"Region\" version=1]\n"
                               "[resource id=\"camp\" path=\"Maps/Camp.scene\"]\n"
                               "[resource id=\"town\" path=\"Maps/Town.scene\"]\n"
                               "[subscene id=\"camp_1\" source=\"camp\"]\n"
                               "[subscene id=\"town_1\" source=\"town\"]\n"
                               "enabled = false\n";
    WriteTextFile(m_ProjectAssets / "Maps" / "Region.scene", region);
    WriteTextFile(m_ProjectAssets / "Maps" / "Old.unity", "%YAML 1.1\n");
    SetFolderRule("Maps", "always");
    Mount();
    AssetCollector collector(m_AssetManager);
    AssetManifest manifest;
    std::string error;
    ASSERT_TRUE(collector.CollectGameContent(
        {"Scenes/Main.scene", "Scenes/Merged.scene", "Scenes/House.scene", "Scenes/Yard.scene", "Scenes/Shed.scene"},
        {}, m_ProjectAssets, manifest, m_Warnings, error))
        << error;
    EXPECT_TRUE(std::any_of(manifest.entries.begin(), manifest.entries.end(), [](const AssetManifestEntry& entry) {
        return entry.type == AssetType::Scene && entry.outputPath == fs::path("Assets/Maps/Old.unity");
    })) << "control: the scene file of another program ships as a scene";

    const std::string repair = " Repair the file, remove the scene from the build's scene list, or change its ship "
                               "rule, then export again. ";
    const std::string neverShips =
        ", which never ships. An export leaves out hidden files, files in an Editor, obj or bin folder, what "
        ".assetignore names, and the folders build, out, Library and Generated at the top of the assets. Move or "
        "rename that file, or remove it from the scene, then export again.";
    const std::string noWell = "Maps/Town.scene:5: Subscene file not found at Assets/Maps/Well.scene. The subscene "
                               "on line 5 uses resource \"well\", which line 2 declares. Restore the file, "
                               "change line 2, or remove the subscene on line 5, then open the scene again.";
    const std::string noParts = " has prefab instances without parts in the exported game";
    const std::string repairPrefab = ". Repair the prefab, or remove the instance, then export again. ";
    const std::string noCrate = ":3: Prefab file not found at Assets/Props/Crate.prefab. The prefab on line 3 uses "
                                "resource \"crate\", which line 2 declares. Restore the file, change line 2, or remove "
                                "the prefab on line 3, then open the scene again.";
    const std::vector<std::string> expected = {
        "The exported game cannot load the scene Scenes/Merged.scene." + repair +
            "Scenes/Merged.scene:1: Content before header at line 1",
        "The scene Scenes/House.scene" + noParts + repairPrefab + "Scenes/House.scene" + noCrate,
        "The scene Scenes/Yard.scene" + noParts + ", because it places Editor/Probe.prefab" + neverShips,
        "The scene Scenes/Shed.scene" + noParts + ", because it places Props/.Lamp.prefab" + neverShips,
        "The scene Maps/Farm.scene" + noParts + repairPrefab + "Maps/Farm.scene" + noCrate,
        "The subscene well_1 of the scene Maps/Town.scene has no objects in the exported game. Repair the file, or "
        "switch the subscene off, then export again. " + noWell,
        "The subscene probe_1 of the scene Maps/Town.scene has no objects in the exported game, because it places "
        "Editor/Probe.scene" + neverShips,
        "The subscene farm_1 of the scene Maps/Town.scene" + noParts + repairPrefab + "Maps/Farm.scene" + noCrate,
    };
    std::vector<std::string> warnings;
    EXPECT_EQ(DescribeScenesThatDoNotLoad(m_AssetManager, manifest, m_ProjectAssets, warnings), expected);
    const auto isOff = [](const std::string& id, const std::string& scene)
    {
        return "The subscene " + id + " of the scene " + scene +
               " is switched off, and it has no objects in the exported game";
    };
    const std::string noMine = ". Maps/Camp.scene:4: Subscene file not found at Assets/Maps/Mine.scene. The "
                               "subscene on line 4 uses resource \"mine\", which line 2 declares. Restore the file, "
                               "change line 2, or remove the subscene on line 4, then open the scene again.";
    const std::string probeNeverShips = ", because it places Editor/Probe.scene" + neverShips;
    const std::vector<std::string> expectedWarnings = {
        isOff("mine_1", "Maps/Camp.scene") + noMine,
        isOff("probe_1", "Maps/Camp.scene") + probeNeverShips,
        isOff("camp_1.mine_1", "Maps/Region.scene") + noMine,
        isOff("camp_1.probe_1", "Maps/Region.scene") + probeNeverShips,
        isOff("town_1.well_1", "Maps/Region.scene") + ". " + noWell,
        "The subscene town_1.farm_1 of the scene Maps/Region.scene is switched off, and it" + noParts +
            ". Maps/Farm.scene" + noCrate,
    };
    EXPECT_EQ(warnings, expectedWarnings);
}

// The Player does not start with a render pipeline that does not compile, and a packaged game has no stand-in. The
// export compiles the pipeline it ships and stops with the pipeline's path and the compiler's reason, each fault once.
TEST_F(ShipRulesCollection, ARenderPipelineThatDoesNotCompileStopsTheExportWithItsPathAndReason)
{
    // An absolute package path is checked with no shader path resolver.
    std::string missingPackage = PathToUtf8(m_ProjectAssets.parent_path() / "Missing" / "absent.shaderpkg");
    std::replace(missingPackage.begin(), missingPackage.end(), '\\', '/');
    struct FailureCase
    {
        std::string Pipeline;
        std::string Text;
        std::string Reason;
        // A word of the reason that the error holds once: the person reads each fault once.
        std::string Fault;
    };
    const FailureCase cases[] = {
        {"RenderPipelines/Unparsed.rendergraph", R"({ "schemaVersion": 2, "passes": [ )", "JSON parse failed: ",
         "JSON parse failed"},
        {"RenderPipelines/Empty.rendergraph", "", "asset contains no JSON text", "JSON"},
        {"RenderPipelines/OldSchema.rendergraph", R"({"schemaVersion": 1, "passes": []})",
         "unsupported schemaVersion (expected 2)", "schemaVersion"},
        {"RenderPipelines/NoSchema.rendergraph", R"({"passes": []})", "unsupported schemaVersion (expected 2)",
         "schemaVersion"},
        {"RenderPipelines/NoPasses.rendergraph", R"({"schemaVersion": 2})", "missing required array field 'passes'",
         "'passes'"},
        {"RenderPipelines/NoShader.rendergraph",
         R"({"schemaVersion": 2, "passes": [{"id": "Tint", "type": "FullscreenShader", "shaderPkg": ")" +
             missingPackage + R"("}]})",
         "absent.shaderpkg' could not be loaded", "absent.shaderpkg' could not be loaded"},
        // The compile leaves out a pass for the other shader source and does not find its loader fault again.
        {"RenderPipelines/OmittedNoId.rendergraph",
         R"({"schemaVersion": 2, "passes": [{"type": "WorldRender", "shaderSourceOverrides": {"spirv": null}}]})",
         "pass is missing string field 'id' (passes[0])", "'id'"},
    };
    WriteTextFile(m_ProjectAssets / "Scenes" / "Main.scene", "[scene name=\"Main\" version=1]\n");
    for (const FailureCase& failure : cases)
        WriteTextFile(m_ProjectAssets / failure.Pipeline, failure.Text);
    Mount();
    for (const FailureCase& failure : cases)
    {
        AssetCollector collector(m_AssetManager);
        AssetManifest manifest;
        std::string error;
        EXPECT_FALSE(collector.CollectGameContent({"Scenes/Main.scene"}, failure.Pipeline, m_ProjectAssets, manifest,
                                                  m_Warnings, error))
            << failure.Pipeline;
        EXPECT_NE(error.find("The render pipeline " + failure.Pipeline + " does not compile"), std::string::npos)
            << error;
        EXPECT_NE(error.find(failure.Reason), std::string::npos) << error;
        EXPECT_EQ(error.find(failure.Fault), error.rfind(failure.Fault)) << "a fault is told twice: " << error;
        EXPECT_EQ(error.find("RenderPipelineAsset"), std::string::npos) << error;
    }
}

// A file renamed while the editor runs has more than one GUID and one manifest entry. The export finds that entry and
// compiles the renamed pipeline.
TEST_F(ShipRulesCollection, ARenderPipelineRenamedInThisSessionIsCompiled)
{
    const fs::path before = m_ProjectAssets / "RenderPipelines" / "Dusk.rendergraph";
    const fs::path after = m_ProjectAssets / "RenderPipelines" / "Night.rendergraph";
    WriteTextFile(before, R"({"passes": []})");
    Mount();
    fs::rename(before, after);
    ASSERT_TRUE(m_AssetManager.RenameAssetPath(before, after));
    AssetCollector collector(m_AssetManager);
    AssetManifest manifest;
    std::string error;
    EXPECT_FALSE(collector.CollectGameContent({"Scenes/Main.scene"}, "RenderPipelines/Night.rendergraph",
                                              m_ProjectAssets, manifest, m_Warnings, error));
    EXPECT_NE(error.find("The render pipeline RenderPipelines/Night.rendergraph does not compile"), std::string::npos)
        << error;
}

// The pipeline left its name for Editor/, and a merge of two branches brings a row at that name back. A file that is
// put back there has the GUID that leads to Editor/ until the next start. The export stops.
TEST_F(ShipRulesCollection, ARenderPipelineThatIsPutBackStopsTheExportUntilTheNextStart)
{
    const fs::path pipeline = m_ProjectAssets / "RenderPipelines" / "Dusk.rendergraph";
    const fs::path moved = m_ProjectAssets / "Editor" / "Dusk.rendergraph";
    WriteTextFile(pipeline, R"({"schemaVersion": 2, "passes": []})");
    fs::create_directories(moved.parent_path());
    Mount();
    fs::rename(pipeline, moved);
    ASSERT_TRUE(m_AssetManager.RenameAssetPath(pipeline, moved));
    m_AssetManager.Shutdown();
    {
        const fs::path tableFile = m_Root.Path() / "project" / "AssetDatabase.assetdb";
        AssetDatabase::AssetStore_TextJsonl table(nullptr);
        ASSERT_TRUE(table.LoadFromFile(tableFile, nullptr));
        AssetDatabase::AssetRecord row;
        row.guid = AssetRegistry::DeriveGuidForSourcePath(kAssetSourceAliasProject, "RenderPipelines/Dawn.rendergraph");
        row.path = "RenderPipelines/Dusk.rendergraph";
        ASSERT_TRUE(table.UpsertAsset(row, nullptr));
        ASSERT_TRUE(table.SaveToFile(tableFile, nullptr));
    }
    Mount();
    fs::copy_file(moved, pipeline);
    AssetMetadata atPath;
    AssetMetadata byGuid;
    ASSERT_TRUE(m_AssetManager.GetRegistry().TryGetAssetMetadata(pipeline, atPath));
    ASSERT_TRUE(m_AssetManager.GetRegistry().TryGetAssetMetadata(atPath.Guid, byGuid));
    ASSERT_NE(byGuid.Path, atPath.Path) << "the GUID of the path leads to the file in Editor/";

    AssetCollector collector(m_AssetManager);
    AssetManifest manifest;
    std::string error;
    EXPECT_FALSE(collector.CollectGameContent({"Scenes/Main.scene"}, "RenderPipelines/Dusk.rendergraph", m_ProjectAssets,
                                              manifest, m_Warnings, error));
    EXPECT_EQ(error, "The asset registry finds another file in place of the render pipeline "
                     "RenderPipelines/Dusk.rendergraph, so it cannot ship and the exported game does not start with a "
                     "window. Restart the editor, then export again.");

    m_AssetManager.Shutdown();
    Mount();
    AssetCollector afterAStart(m_AssetManager);
    EXPECT_TRUE(afterAStart.CollectRenderPipeline("RenderPipelines/Dusk.rendergraph", manifest));
    EXPECT_TRUE(afterAStart.ShipErrors().empty());
}

// The export loads no project or package code, so it cannot know what a pass of such a type writes. With such a pass,
// a resource name that nothing provides does not stop the export, and one warning names the type. Without it, the
// name stops the export, and so does any other error, such as a missing shader package.
TEST_F(ShipRulesCollection, AResourceNameAScriptPassMayWriteDoesNotStopTheExportAndOtherErrorsDo)
{
    std::string missingPackage = PathToUtf8(m_ProjectAssets.parent_path() / "Missing" / "absent.shaderpkg");
    std::replace(missingPackage.begin(), missingPackage.end(), '\\', '/');
    const std::string resources =
        R"("resources": {"FogColor": {"kind": "Texture", "format": "R16G16B16A16_FLOAT", "scope": "PerView"}},
           "outputs": {"FinalColor": "FogMask"},)";
    const std::string fog = R"({"id": "Fog", "type": "MissionFog"}, )";
    const std::string exposure = R"({"id": "Exposure", "type": "AutoExposure", "input": "FogColor"})";
    const std::string tint = R"(, {"id": "Tint", "type": "FullscreenShader", "output": "View.Resolve", "shaderPkg": ")" +
                             missingPackage + R"("})";
    WriteTextFile(m_ProjectAssets / "Scenes" / "Main.scene", "[scene name=\"Main\" version=1]\n");
    WriteTextFile(m_ProjectAssets / "RenderPipelines" / "Fog.rendergraph",
                  R"({"schemaVersion": 2, )" + resources + R"( "passes": [)" + fog + exposure + "]}");
    WriteTextFile(m_ProjectAssets / "RenderPipelines" / "NoFog.rendergraph",
                  R"({"schemaVersion": 2, )" + resources + R"( "passes": [)" + exposure + "]}");
    WriteTextFile(m_ProjectAssets / "RenderPipelines" / "FogNoShader.rendergraph",
                  R"({"schemaVersion": 2, )" + resources + R"( "passes": [)" + fog + exposure + tint + "]}");
    Mount();
    const auto collect = [&](const std::string& pipeline, std::string& error)
    {
        AssetCollector collector(m_AssetManager);
        AssetManifest manifest;
        m_Warnings.clear();
        return collector.CollectGameContent({"Scenes/Main.scene"}, pipeline, m_ProjectAssets, manifest, m_Warnings,
                                            error);
    };

    std::string error;
    EXPECT_TRUE(collect("RenderPipelines/Fog.rendergraph", error)) << error;
    const auto isPipelineWarning = [](const std::string& line)
    { return line.find("render pipeline") != std::string::npos; };
    ASSERT_EQ(std::count_if(m_Warnings.begin(), m_Warnings.end(), isPipelineWarning), 1);
    const std::string& warning = *std::find_if(m_Warnings.begin(), m_Warnings.end(), isPipelineWarning);
    EXPECT_NE(warning.find("('MissionFog')"), std::string::npos) << warning;
    EXPECT_NE(warning.find("the game checks them when it starts"), std::string::npos) << warning;

    error.clear();
    EXPECT_FALSE(collect("RenderPipelines/NoFog.rendergraph", error));
    EXPECT_NE(error.find("reads 'FogColor', which the pipeline declares but no pass writes"), std::string::npos)
        << error;
    EXPECT_NE(error.find("unresolvable resource reference 'FogMask'"), std::string::npos) << error;

    error.clear();
    EXPECT_FALSE(collect("RenderPipelines/FogNoShader.rendergraph", error));
    EXPECT_NE(error.find("absent.shaderpkg' could not be loaded"), std::string::npos) << error;
    EXPECT_EQ(error.find("FogColor"), std::string::npos) << error;
}

// A pipeline that compiles ships with no new warning, and a compile warning does not stop the export.
TEST_F(ShipRulesCollection, ARenderPipelineThatCompilesShipsAndItsWarningDoesNotStopTheExport)
{
    WriteTextFile(m_ProjectAssets / "Scenes" / "Main.scene", "[scene name=\"Main\" version=1]\n");
    WriteTextFile(m_ProjectAssets / "RenderPipelines" / "Clean.rendergraph", R"({"schemaVersion": 2, "passes": []})");
    // A resource's size variable that shadows a pipeline constant is a compile warning.
    WriteTextFile(m_ProjectAssets / "RenderPipelines" / "Warned.rendergraph", R"({"schemaVersion": 2,
        "constants": {"tile": 16},
        "resources": [{"name": "Grid", "kind": "Buffer",
                       "size": {"expression": "tile * 4", "variables": {"tile": 8}}}],
        "passes": []})");
    Mount();
    for (const char* pipeline : {"RenderPipelines/Clean.rendergraph", "RenderPipelines/Warned.rendergraph"})
    {
        AssetCollector collector(m_AssetManager);
        AssetManifest manifest;
        std::string error;
        m_Warnings.clear();
        EXPECT_TRUE(collector.CollectGameContent({"Scenes/Main.scene"}, pipeline, m_ProjectAssets, manifest, m_Warnings,
                                                 error))
            << pipeline << ": " << error;
        for (const std::string& warning : m_Warnings)
            EXPECT_EQ(warning.find("render pipeline"), std::string::npos) << warning;
    }
}

// A listed scene that the registry holds but that never ships is named with the reason, not as a scene to add.
TEST_F(ShipRulesCollection, AnExportOfAListedSceneThatNeverShipsNamesTheSceneAndTheReason)
{
    WriteTextFile(m_ProjectAssets / "Editor" / "Lake.scene", "[scene name=\"Lake\" version=1]\n");
    Mount();

    std::set<std::string> shipped;
    std::string error;
    EXPECT_FALSE(Collect({"Editor/Lake.scene"}, shipped, error));
    EXPECT_TRUE(shipped.empty());
    EXPECT_NE(error.find("Never ships: Editor/Lake.scene (in an Editor folder)."), std::string::npos) << error;
    EXPECT_NE(error.find("Keep the listed scenes out of Editor, obj and bin folders."), std::string::npos)
        << error;
    EXPECT_EQ(error.find("not in the project"), std::string::npos) << error;
}

TEST_F(ShipRulesCollection, AnExportWithAnEmptySceneListAndNoAlwaysAssetFails)
{
    // A Never folder is a rule too, but not an Always rule: the text still says that no asset is set to Always.
    fs::create_directories(m_ProjectAssets / "Old");
    SetFolderRule("Old", "never");
    WriteTextFile(m_ProjectAssets / "Textures" / "Unused.png", "PNGDATA");
    Mount();

    std::set<std::string> shipped;
    std::string error;
    EXPECT_FALSE(Collect({}, shipped, error));
    EXPECT_TRUE(shipped.empty());
    EXPECT_EQ(error, "Nothing to export. The build's scene list is empty. No asset is set to Always ship. Add a "
                     "scene of the project to the build's scene list, or set a folder of the assets that the game "
                     "loads by path to Always ship: select the folder and set Ship in builds in the Inspector.");
}

TEST_F(ShipRulesCollection, AnExportWithAnEmptySceneListAndAnEmptyAlwaysFolderFailsAndDoesNotAskForTheRule)
{
    // The Always folder holds no asset.
    fs::create_directories(m_ProjectAssets / "Data");
    SetFolderRule("Data", "always");
    WriteTextFile(m_ProjectAssets / "Textures" / "Unused.png", "PNGDATA");
    Mount();

    std::set<std::string> shipped;
    std::string error;
    EXPECT_FALSE(Collect({}, shipped, error));
    EXPECT_TRUE(shipped.empty());
    EXPECT_EQ(error, "Nothing to export. The build's scene list is empty. The assets set to Always ship give nothing "
                     "that can ship. Add a scene of the project to the build's scene list.");
}

// An asset's own Always rule is an Always rule also when no folder rule sets Always.
TEST_F(ShipRulesCollection, AnAssetsOwnAlwaysRuleIsAnAlwaysRuleWithNoAlwaysFolder)
{
    fs::create_directories(m_ProjectAssets / "Old");
    SetFolderRule("Old", "never");
    WriteTextFile(m_ProjectAssets / "Loose" / "credits.json", "{}");
    Mount();
    SetOwnRule(m_AssetManager.GetRegistry(), m_ProjectAssets / "Loose" / "credits.json", "always");

    std::vector<std::string> errors;
    const ShipRules folderRules =
        ShipRules::LoadFolderRules(m_AssetManager.GetRegistry(), kAssetSourceAliasProject, errors);
    EXPECT_FALSE(folderRules.HasAlwaysRule());
    const ShipRules rules =
        ShipRules::LoadForExport(m_AssetManager.GetRegistry(), kAssetSourceAliasProject, m_ProjectAssets, errors);
    EXPECT_TRUE(errors.empty()) << Join(errors, "\n");
    EXPECT_TRUE(rules.HasAlwaysRule());
}

// An export during the project's startup scan says that the scan runs. The scan runs on a pool whose one
// worker is held, so the registry does not hold the listed scene, the render pipeline or a placed prefab yet.
TEST_F(ShipRulesCollection, AnExportDuringTheProjectScanSaysTheScanStillRuns)
{
    JobSystem::WorkStealingThreadPool pool(1);
    FileSystem::FileReadQueue readQueue{pool};
    std::promise<void> release;
    const JobSystem::TaskHandle holder = HoldWorker(pool, release);
    WriteTextFile(m_ProjectAssets / "RenderPipelines" / "New.rendergraph", R"({"schemaVersion": 2, "passes": []})");
    WriteTextFile(m_ProjectAssets / "Props" / "Crate.prefab", "[prefab name=\"Crate\" version=1]\n"
                                                              "[entity id=\"root\"]\n"
                                                              "Name.value = \"Crate\"\n");
    AssetManifestEntry yard;
    yard.sourcePath = m_ProjectAssets / "Scenes" / "Yard.scene";
    yard.type = AssetType::Scene;
    WriteTextFile(yard.sourcePath, "[scene name=\"Yard\" version=1]\n"
                                   "[resource id=\"crate\" path=\"Props/Crate.prefab\"]\n"
                                   "[prefab id=\"crate_1\" source=\"crate\"]\n");

    AssetManager assets;
    bool scanRanDuringExport = false;
    bool collected = true;
    std::string error;
    std::vector<std::string> pipelineErrors;
    std::vector<std::string> sceneErrors;
    if (assets.Initialize(m_ProjectAssets, &readQueue, m_Root.Path() / "scan" / "AssetDatabase.assetdb",
                          m_Root.Path() / "scan" / ".Cache"))
    {
        scanRanDuringExport = assets.GetRegistry().IsStartupScanRunning(kAssetSourceAliasProject);
        AssetCollector collector(assets);
        AssetManifest manifest;
        collected = collector.CollectGameContent({"Scenes/Main.scene"}, {}, m_ProjectAssets, manifest, m_Warnings,
                                                 error);
        AssetCollector pipelineCollector(assets);
        EXPECT_FALSE(pipelineCollector.CollectRenderPipeline("RenderPipelines/New.rendergraph", manifest));
        pipelineErrors = pipelineCollector.ShipErrors();
        AssetManifest withYard;
        withYard.entries.push_back(yard);
        sceneErrors = DescribeScenesThatDoNotLoad(assets, withYard, m_ProjectAssets, m_Warnings);
    }
    release.set_value();
    assets.WaitForStartupScan();
    assets.Shutdown();

    ASSERT_TRUE(holder.IsValid());
    ASSERT_TRUE(scanRanDuringExport) << "the held worker did not hold the scan";
    EXPECT_FALSE(collected);
    EXPECT_NE(error.find("The build's scene list names scenes that are not in the project: Scenes/Main.scene."),
              std::string::npos)
        << error;
    EXPECT_NE(error.find("\nThe project's asset scan is still running, so the registry may not hold a listed scene "
                         "yet. Wait for the scan to end, then export again."),
              std::string::npos)
        << error;
    ASSERT_EQ(pipelineErrors.size(), 1u);
    EXPECT_EQ(pipelineErrors[0], "The asset registry does not hold the render pipeline RenderPipelines/New.rendergraph "
                                 "yet. Wait for the asset scan to end, then export again.");
    ASSERT_EQ(sceneErrors.size(), 1u);
    EXPECT_EQ(sceneErrors[0], "The scene Scenes/Yard.scene has prefab instances without parts in the exported game, "
                              "because it places Props/Crate.prefab, which the asset registry does not hold yet. Wait "
                              "for the asset scan to end, then export again.");
}

// A package has a scan of its own. The project's scan has ended here, and the package's scan waits for the held worker.
TEST_F(ShipRulesCollection, APlacedPrefabThatThePackagesScanHasNotReachedSaysToWait)
{
    AssetSourceDesc package{};
    package.Alias = "hud-pack";
    package.Root = m_Root.Path() / "hud-pack";
    package.RegisterFileWatcher = false;
    WriteTextFile(package.Root / "UI" / "Crate.prefab", "[prefab name=\"Crate\" version=1]\n"
                                                        "[entity id=\"root\"]\n"
                                                        "Name.value = \"Crate\"\n");
    AssetManifest manifest;
    AssetManifestEntry& yard = manifest.entries.emplace_back();
    yard.sourcePath = m_ProjectAssets / "Scenes" / "Yard.scene";
    yard.type = AssetType::Scene;
    WriteTextFile(yard.sourcePath, "[scene name=\"Yard\" version=1]\n"
                                   "[resource id=\"crate\" path=\"UI/Crate.prefab\"]\n"
                                   "[prefab id=\"crate_1\" source=\"crate\"]\n");
    JobSystem::WorkStealingThreadPool pool(1);
    FileSystem::FileReadQueue readQueue{pool};
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(m_ProjectAssets, &readQueue, m_Root.Path() / "scan" / "AssetDatabase.assetdb",
                                  m_Root.Path() / "scan" / ".Cache"));
    assets.WaitForStartupScan();

    std::promise<void> release;
    const JobSystem::TaskHandle holder = HoldWorker(pool, release);
    EXPECT_TRUE(assets.RegisterSource(package));
    EXPECT_TRUE(assets.GetRegistry().IsStartupScanRunning("hud-pack")) << "the held worker did not hold the scan";
    EXPECT_FALSE(assets.GetRegistry().IsStartupScanRunning(kAssetSourceAliasProject));
    const std::vector<std::string> errors =
        DescribeScenesThatDoNotLoad(assets, manifest, m_ProjectAssets, m_Warnings);
    release.set_value();
    assets.WaitForStartupScan("hud-pack");
    assets.Shutdown();

    EXPECT_TRUE(holder.IsValid());
    ASSERT_EQ(errors.size(), 1u);
    EXPECT_TRUE(errors[0].ends_with("/hud-pack/UI/Crate.prefab, which the asset registry does not hold yet. Wait for "
                                    "the asset scan to end, then export again."))
        << errors[0];
}

TEST_F(ShipRulesCollection, AnExportOfOneEmptySceneShipsThatSceneAlone)
{
    // Main.scene holds only its header: a scene with no entity still ships itself.
    WriteTextFile(m_ProjectAssets / "Textures" / "Unused.png", "PNGDATA");
    Mount();

    std::set<std::string> shipped;
    std::string error;
    ASSERT_TRUE(Collect({"Scenes/Main.scene"}, shipped, error)) << error;
    EXPECT_EQ(shipped, WithEngineDefaults({"Assets/Scenes/Main.scene"}));
}

TEST_F(ShipRulesCollection, AnAssetsOwnRuleBeatsItsFolderAndAFolderBeatsItsParent)
{
    SetFolderRule("Data", "always");
    WriteTextFile(m_ProjectAssets / "Data" / "units.json", "{}");
    WriteTextFile(m_ProjectAssets / "Data" / "old.json", "{}");
    SetFolderRule("Data/drafts", "inferred");
    WriteTextFile(m_ProjectAssets / "Data" / "drafts" / "next.json", "{}");
    WriteTextFile(m_ProjectAssets / "Data" / "drafts" / "later.json", "{}");
    WriteTextFile(m_ProjectAssets / "Loose" / "credits.json", "{}");
    WriteTextFile(m_ProjectAssets / "Loose" / "draft.json", "{}");
    Mount();
    AssetRegistry& registry = m_AssetManager.GetRegistry();
    SetOwnRule(registry, m_ProjectAssets / "Data" / "old.json", "never");
    SetOwnRule(registry, m_ProjectAssets / "Data" / "drafts" / "next.json", "always");
    SetOwnRule(registry, m_ProjectAssets / "Loose" / "credits.json", "always");
    // An own Never outside an Always folder keeps nothing out, so it has no warning.
    SetOwnRule(registry, m_ProjectAssets / "Loose" / "draft.json", "never");

    std::set<std::string> shipped;
    std::string error;
    ASSERT_TRUE(Collect({"Scenes/Main.scene"}, shipped, error)) << error;
    EXPECT_EQ(shipped, WithEngineDefaults({"Assets/Scenes/Main.scene", "Assets/Data/units.json",
                                           "Assets/Data/drafts/next.json", "Assets/Loose/credits.json"}));
    EXPECT_EQ(m_Warnings, std::vector<std::string>{"Data/old.json is set to Never ship (from its own rule), so it does "
                                                   "not ship, although its folder Data/ is Always."});
}

TEST_F(ShipRulesCollection, TheNearestFolderRecordWinsAndAnInferredRecordIsARule)
{
    WriteTextFile(m_ProjectAssets / "Data" / "units.json", "{}");
    WriteTextFile(m_ProjectAssets / "Data" / "drafts" / "next.json", "{}");
    WriteTextFile(m_Root.Path() / "project" / "AssetDatabase.assetdb", "{\"format\":\"assetdb\",\"version\":2}\n"
                                                                       "{\"folder_rule\":\"Data\",\"ship\":\"always\"}\n"
                                                                       "{\"folder_rule\":\"Data/drafts\",\"ship\":\"inferred\"}\n");
    Mount();

    std::set<std::string> shipped;
    std::string error;
    ASSERT_TRUE(Collect({"Scenes/Main.scene"}, shipped, error)) << error;
    EXPECT_EQ(shipped, WithEngineDefaults({"Assets/Scenes/Main.scene", "Assets/Data/units.json"}));
    EXPECT_TRUE(m_Warnings.empty()) << testing::PrintToString(m_Warnings);
}

TEST_F(ShipRulesCollection, TheNearestFolderRuleWins)
{
    WriteTextFile(m_ProjectAssets / "Data" / "maps" / "a.json", "{}");
    WriteTextFile(m_ProjectAssets / "Data" / "drafts" / "b.json", "{}");
    WriteTextFile(m_ProjectAssets / "Textures" / "Old" / "Wall.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Textures" / "Rock.png", "PNGDATA");
    SetFolderRule("Data", "always");
    SetFolderRule("Data/drafts", "inferred");
    SetFolderRule("Textures/Old", "never");
    Mount();

    std::vector<std::string> errors;
    const ShipRules rules = ShipRules::LoadFolderRules(m_AssetManager.GetRegistry(), kAssetSourceAliasProject, errors);
    EXPECT_TRUE(errors.empty()) << errors.front();
    const ShipRules::Resolved maps = rules.Resolve("Data/maps/a.json");
    EXPECT_EQ(maps.Rule, ShipRule::Always);
    EXPECT_EQ(maps.Folder, "Data/");
    EXPECT_EQ(rules.Resolve("data/Maps/A.json").Rule, ShipRule::Always);
    const ShipRules::Resolved drafts = rules.Resolve("Data/drafts/b.json");
    EXPECT_EQ(drafts.Rule, ShipRule::Inferred);
    EXPECT_EQ(drafts.Folder, "Data/drafts/");
    const ShipRules::Resolved old = rules.Resolve("Textures/Old/Wall.png");
    EXPECT_EQ(old.Rule, ShipRule::Never);
    EXPECT_EQ(old.Folder, "Textures/Old/");
    EXPECT_EQ(rules.Resolve("Textures/Rock.png").Rule, ShipRule::Inferred);
}

TEST_F(ShipRulesCollection, ARuleWhoseFolderIsGoneFailsTheExportAndNamesTheRuleAndTheFolder)
{
    WriteTextFile(m_ProjectAssets / "Data" / "units.json", "{}");
    WriteTextFile(m_ProjectAssets / "Old" / "Maps" / "lake.json", "{}");
    SetFolderRule("Data", "always");
    SetFolderRule("Old/Maps", "never");
    Mount();
    fs::remove_all(m_ProjectAssets / "Old");

    std::set<std::string> shipped;
    std::string error;
    EXPECT_FALSE(Collect({"Scenes/Main.scene"}, shipped, error));
    EXPECT_EQ(error, "The folder Old/Maps/ is set to Never ship, but the folder is gone. Set Ship in builds on the "
                     "folder that replaced it, then clear this rule: make the folder Old/Maps/ again, clear Ship in "
                     "builds in the Inspector, then delete the folder.");
}

TEST_F(ShipRulesCollection, ARuleWhoseFolderIsNowAFileWithANameThatIsNotAsciiFailsTheExport)
{
    const fs::path folder(u8"中");
    const std::string folderName = PathToUtf8(folder);
    WriteTextFile(m_ProjectAssets / folder / "lake.json", "{}");
    SetFolderRule(folderName, "never");
    Mount();
    fs::remove_all(m_ProjectAssets / folder);
    WriteTextFile(m_ProjectAssets / folder, "{}");

    std::set<std::string> shipped;
    std::string error;
    EXPECT_FALSE(Collect({"Scenes/Main.scene"}, shipped, error));
    EXPECT_EQ(error, "The folder " + folderName + "/ is set to Never ship, but the folder is gone. Set Ship in "
                     "builds on the folder that replaced it, then clear this rule: make the folder " + folderName +
                     "/ again, clear Ship in builds in the Inspector, then delete the folder.");
}

TEST_F(ShipRulesCollection, AFolderRecordThatIsNotARuleFailsTheExportAndNamesTheFolder)
{
    WriteTextFile(m_ProjectAssets / "Data" / "units.json", "{}");
    WriteTextFile(m_Root.Path() / "project" / "AssetDatabase.assetdb", "{\"format\":\"assetdb\",\"version\":2}\n"
                                                                       "{\"folder_rule\":\"Data\",\"ship\":\"sometimes\"}\n");
    Mount();

    std::set<std::string> shipped;
    std::string error;
    EXPECT_FALSE(Collect({"Scenes/Main.scene"}, shipped, error));
    EXPECT_EQ(error, "The ship rule stored for the folder Data/ is \"sometimes\". Set it again in the Inspector.");
}

// A folder rule line that the store cannot read must not be dropped: a lost Never rule would ship the folder.
TEST_F(ShipRulesCollection, AFolderRuleLineWithNoShipKeyStopsTheExportAndASaveKeepsIt)
{
    ExpectTheExportStopsOnTheLineAndASaveKeepsIt("{\"folder_rule\":\"Old\"}");
}

TEST_F(ShipRulesCollection, AFolderRuleLineWithAFolderThatIsNotAStringStopsTheExportAndASaveKeepsIt)
{
    ExpectTheExportStopsOnTheLineAndASaveKeepsIt("{\"folder_rule\":5,\"ship\":\"never\"}");
}

TEST_F(ShipRulesCollection, AFolderRuleLineThatIsNotJsonStopsTheExportAndASaveKeepsIt)
{
    ExpectTheExportStopsOnTheLineAndASaveKeepsIt("{\"folder_rule\":\"Old\",\"ship\":\"never\"");
}

// A folder outside the asset root holds no asset, so its rule would apply to nothing and say nothing.
TEST_F(ShipRulesCollection, AFolderRuleOutsideTheAssetRootStopsTheExportAndCannotBeSet)
{
    fs::create_directories(m_Root.Path() / "project" / "Outside");
    ExpectTheExportStopsOnTheLineAndASaveKeepsIt("{\"folder_rule\":\"../Outside\",\"ship\":\"never\"}");
    EXPECT_FALSE(
        m_AssetManager.GetRegistry().SetSourceFolderShipRule(kAssetSourceAliasProject, "../Outside", "never"));
    for (const AssetDatabase::FolderShipRuleRecord& record :
         m_AssetManager.GetRegistry().ListSourceFolderShipRules(kAssetSourceAliasProject))
        EXPECT_EQ(record.folder, "Data");
}

// An asset's own rule is read from its UTF-8 path, so it applies and is named under a folder name that is not ASCII.
TEST_F(ShipRulesCollection, AnAssetsOwnRuleUnderAFolderWithANameThatIsNotAsciiAppliesAndIsNamed)
{
    const fs::path folder(u8"\u4E2D");
    const std::string folderName = PathToUtf8(folder);
    SetFolderRule(PathToUtf8(folder), "always");
    WriteTextFile(m_ProjectAssets / folder / "units.json", "{}");
    WriteTextFile(m_ProjectAssets / folder / "old.json", "{}");
    WriteTextFile(m_ProjectAssets / folder / "Unit.cpp", "int unit;\n");
    Mount();
    AssetRegistry& registry = m_AssetManager.GetRegistry();
    SetOwnRule(registry, m_ProjectAssets / folder / "old.json", "never");

    std::set<std::string> shipped;
    std::string error;
    ASSERT_TRUE(Collect({"Scenes/Main.scene"}, shipped, error)) << error;
    EXPECT_EQ(shipped, WithEngineDefaults({"Assets/Scenes/Main.scene", "Assets/" + folderName + "/units.json"}));
    EXPECT_EQ(m_Warnings, std::vector<std::string>{folderName + "/old.json is set to Never ship (from its own rule), so "
                                                                "it does not ship, although its folder " +
                                                   folderName + "/ is Always."});

    SetOwnRule(registry, m_ProjectAssets / folder / "Unit.cpp", "always");
    EXPECT_FALSE(Collect({"Scenes/Main.scene"}, shipped, error));
    EXPECT_EQ(error, folderName + "/Unit.cpp is set to Always ship, but source files, Editor/ folders and build "
                                  "output never ship. Clear the rule.");
}

TEST_F(ShipRulesCollection, AnAssetRuleSurvivesAFreshCloneAndRemoveMetaValueClearsIt)
{
    WriteTextFile(m_ProjectAssets / "Loose" / "credits.json", "{}");
    const fs::path credits = m_ProjectAssets / "Loose" / "credits.json";
    Mount();
    SetOwnRule(m_AssetManager.GetRegistry(), credits, "always");
    RemountLikeAFreshClone();

    std::set<std::string> shipped;
    std::string error;
    ASSERT_TRUE(Collect({"Scenes/Main.scene"}, shipped, error)) << error;
    EXPECT_EQ(shipped, WithEngineDefaults({"Assets/Scenes/Main.scene", "Assets/Loose/credits.json"}));

    ASSERT_TRUE(m_AssetManager.GetRegistry().RemoveMetaValue(credits, std::string(ShipRules::kAssetMetaKey)));
    RemountLikeAFreshClone();
    std::string stored;
    EXPECT_FALSE(m_AssetManager.GetRegistry().TryGetMetaValue(credits, std::string(ShipRules::kAssetMetaKey), stored))
        << stored;
    shipped.clear();
    ASSERT_TRUE(Collect({"Scenes/Main.scene"}, shipped, error)) << error;
    EXPECT_EQ(shipped, WithEngineDefaults({"Assets/Scenes/Main.scene"}));
}

TEST_F(ShipRulesCollection, AFolderRuleSetThroughTheRegistrySurvivesAFreshCloneAndClearRemovesIt)
{
    WriteTextFile(m_ProjectAssets / "Data" / "units.json", "{}");
    Mount();
    ASSERT_TRUE(m_AssetManager.GetRegistry().SetSourceFolderShipRule(kAssetSourceAliasProject, "Data/", "always"));
    RemountLikeAFreshClone();

    std::set<std::string> shipped;
    std::string error;
    ASSERT_TRUE(Collect({"Scenes/Main.scene"}, shipped, error)) << error;
    EXPECT_EQ(shipped, WithEngineDefaults({"Assets/Scenes/Main.scene", "Assets/Data/units.json"}));

    ASSERT_TRUE(m_AssetManager.GetRegistry().ClearSourceFolderShipRule(kAssetSourceAliasProject, "data"));
    EXPECT_TRUE(m_AssetManager.GetRegistry().ListSourceFolderShipRules(kAssetSourceAliasProject).empty());
    RemountLikeAFreshClone();
    shipped.clear();
    ASSERT_TRUE(Collect({"Scenes/Main.scene"}, shipped, error)) << error;
    EXPECT_EQ(shipped, WithEngineDefaults({"Assets/Scenes/Main.scene"}));
}

TEST_F(ShipRulesCollection, AStoredRuleThatIsNotARuleFailsTheExport)
{
    WriteTextFile(m_ProjectAssets / "Data" / "units.json", "{}");
    Mount();
    SetOwnRule(m_AssetManager.GetRegistry(), m_ProjectAssets / "Data" / "units.json", "sometimes");

    std::set<std::string> shipped;
    std::string error;
    EXPECT_FALSE(Collect({"Scenes/Main.scene"}, shipped, error));
    EXPECT_EQ(error, "The ship rule stored for Data/units.json is \"sometimes\". Set it again in the Inspector.");
}

TEST_F(ShipRulesCollection, AnAssetsOwnAlwaysOnContentThatNeverShipsFailsTheExport)
{
    WriteTextFile(m_ProjectAssets / "Scripts" / "Unit.cpp", "int unit;\n");
    Mount();
    SetOwnRule(m_AssetManager.GetRegistry(), m_ProjectAssets / "Scripts" / "Unit.cpp", "always");

    std::set<std::string> shipped;
    std::string error;
    EXPECT_FALSE(Collect({"Scenes/Main.scene"}, shipped, error));
    EXPECT_EQ(error, "Scripts/Unit.cpp is set to Always ship, but source files, Editor/ folders and build output "
                     "never ship. Clear the rule.");
}

TEST_F(ShipRulesCollection, FolderRulesUnderAnotherRootThanTheRegistrysFailTheExport)
{
    const fs::path otherAssets = m_Root.Path() / "other" / "Assets";
    WriteTextFile(otherAssets / "Data" / "units.json", "{}");
    WriteTextFile(m_ProjectAssets / "Data" / "units.json", "{}");
    SetFolderRule("Data", "always");
    Mount();

    AssetCollector collector(m_AssetManager);
    AssetManifest manifest;
    std::vector<std::string> warnings;
    std::string error;
    EXPECT_FALSE(collector.CollectGameContent({"Scenes/Main.scene"}, {}, otherAssets, manifest, warnings, error));
    EXPECT_EQ(error, "The export reads folder rules under " + PathToUtf8(otherAssets) +
                         ", but the asset registry's root is " +
                         PathToUtf8(m_AssetManager.GetRegistry().GetAssetRoot()) +
                         ", so no rule can apply. Open the project again and export again.");
}
