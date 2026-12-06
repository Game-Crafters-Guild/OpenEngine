// Ship rules: a folder's rule in the asset database sets Always, Never or Inferred for what is under it,
// and the export's collection (every target's) applies them. A game that opens files by path
// marks their folder Always; a folder of content that must not ship is Never.

#include "Assets/AssetManager.h"
#include "AssetDatabase/AssetRecord.h"
#include "Assets/AssetRegistry.h"
#include "Assets/RuntimeHumanoidProfile.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/ShipRules.h"
#include "Engine/GameUI/GameUIHost.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "UI/ControlAssetPaths.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <future>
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

TEST_F(ShipRulesCollection, AnAlwaysClosureShipsByPathReferencesTheEdgeCacheDropped)
{
    // The nested reference is by path: the prefab names its texture, and nothing names it by GUID.
    SetFolderRule("Data", "always");
    WriteTextFile(m_ProjectAssets / "Data" / "units.json", R"({"prefab": "Prefabs/Unit.prefab"})");
    WriteTextFile(m_ProjectAssets / "Prefabs" / "Unit.prefab", Prefab("Unit", "Textures/Unit.png"));
    WriteTextFile(m_ProjectAssets / "Textures" / "Unit.png", "PNGDATA");
    Mount();
    // A second session: the edge cache opens only when the asset database existed at mount.
    m_AssetManager.Shutdown();
    Mount();
    // The editor refreshes a prefab's edges when it saves it; the edge cache then drops the by-path edge (#2844).
    AssetRegistry& registry = m_AssetManager.GetRegistry();
    ASSERT_EQ(registry.RefreshDependencies(registry.GetAssetGUID(m_ProjectAssets / "Prefabs" / "Unit.prefab")).size(), 1u);

    const std::set<std::string> expected = WithEngineDefaults(
        {"Assets/Scenes/Main.scene", "Assets/Data/units.json", "Assets/Prefabs/Unit.prefab", "Assets/Textures/Unit.png"});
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
                     "asset uses it: Scenes/Castle.scene → Prefabs/Wall.prefab → Textures/Old/Wall.png. Remove the "
                     "reference, or change the rule.");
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
                     "Scenes/Castle.scene → Prefabs/Wall.prefab → Textures/Wall.png. Remove the reference, or "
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
                         "/), but a shipped asset uses it: Scenes/Castle.scene → Prefabs/Wall.prefab → " + folderName +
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
                     "Data/units.json → Old/lake.json. Remove the reference, or change the rule.");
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
    EXPECT_EQ(error, "Nothing to export. The build's scene list: Scenes/Missing.scene, Maps/Lake.scene. Not found "
                     "in the project: Scenes/Missing.scene, Maps/Lake.scene. No asset is set to Always ship. Add a "
                     "scene of the project to the build's scene list, or set a folder of the assets that the game "
                     "loads by path to Always ship: select the folder and set Ship in builds in the Inspector.");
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
    WriteTextFile(m_ProjectAssets / "RenderPipelines" / PathFromUtf8("\xE6\xB4\x9E.rendergraph"), "{}\n");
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
    EXPECT_EQ(error.find("Not found"), std::string::npos) << error;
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
// worker is held, so the registry does not hold the listed scene yet.
TEST_F(ShipRulesCollection, AnExportDuringTheProjectScanSaysTheScanStillRuns)
{
    JobSystem::WorkStealingThreadPool pool(1);
    FileSystem::FileReadQueue readQueue{pool};
    std::promise<void> held;
    std::promise<void> release;
    const JobSystem::TaskHandle holder = pool.Submit([&held, released = release.get_future().share()] {
        held.set_value();
        released.wait();
    });
    held.get_future().wait();

    AssetManager assets;
    bool scanRanDuringExport = false;
    bool collected = true;
    std::string error;
    if (assets.Initialize(m_ProjectAssets, &readQueue, m_Root.Path() / "scan" / "AssetDatabase.assetdb",
                          m_Root.Path() / "scan" / ".Cache"))
    {
        scanRanDuringExport = assets.GetRegistry().IsStartupScanRunning(kAssetSourceAliasProject);
        AssetCollector collector(assets);
        AssetManifest manifest;
        collected = collector.CollectGameContent({"Scenes/Main.scene"}, {}, m_ProjectAssets, manifest, m_Warnings,
                                                 error);
    }
    release.set_value();
    assets.WaitForStartupScan();
    assets.Shutdown();

    ASSERT_TRUE(holder.IsValid());
    ASSERT_TRUE(scanRanDuringExport) << "the held worker did not hold the scan";
    EXPECT_FALSE(collected);
    EXPECT_NE(error.find("Not found in the project: Scenes/Main.scene."), std::string::npos) << error;
    EXPECT_NE(error.find("\nThe project's asset scan is still running, so the registry may not hold a listed scene "
                         "yet. Wait for the scan to end, then export again."),
              std::string::npos)
        << error;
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
