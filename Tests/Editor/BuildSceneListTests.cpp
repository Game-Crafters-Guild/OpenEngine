// The scenes a build ships (LoadEffectiveBuildScenes): the global list, else the platform's
// own list, else the project's startup scene, so a project fresh from a template builds with
// no setup.
//
// Its own process: the store reads the settings of EngineCore's workspace root, so each test
// points that process-wide root at a temporary project.

#include "Core/Engine.h"
#include "Editor/Settings/BuildSettingsStore.h"
#include "Editor/Settings/EditorSettingsRegistry.h"
#include "Editor/Settings/SettingsStore.h"
#include "Engine/Build/GameConfig.h"
#include "LogCapture.h"
#include "ScopedEditorUserDataRoot.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "UI/EditorTags.h"
#include "UndoRedo/TagCommands.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace
{

class BuildSceneList : public ::testing::Test
{
  protected:
    void WriteProjectSettings(const std::string& json)
    {
        const fs::path settingsPath = m_ProjectRoot / ".Editor" / "ProjectSettings.json";
        fs::create_directories(settingsPath.parent_path());
        std::ofstream(settingsPath, std::ios::binary) << json;
        EngineCore::GetInstance().SetWorkspaceRoot(m_ProjectRoot);
    }

    void WriteScene(const std::string& assetRelative)
    {
        const fs::path scenePath = m_ProjectRoot / "Assets" / assetRelative;
        fs::create_directories(scenePath.parent_path());
        std::ofstream(scenePath, std::ios::binary) << "[scene name=\"Main\"]\n";
    }

    const TestUtils::ScopedTempDir m_Root{TestUtils::MakeUniqueTempDirectory("ge_build_scene_list")};
    const fs::path m_ProjectRoot = m_Root.Path() / "project";
};

TEST_F(BuildSceneList, ProjectWithNoSceneListShipsItsStartupScene)
{
    WriteScene("Scenes/Main.scene");
    WriteProjectSettings(R"({ "project.startupScene": "Scenes/Main.scene" })");

    EXPECT_EQ(Editor::LoadEffectiveBuildScenes("Windows", m_ProjectRoot, false),
              std::vector<std::string>{"Scenes/Main.scene"});
}

TEST_F(BuildSceneList, MissingStartupSceneShipsNone)
{
    WriteProjectSettings(R"({ "project.startupScene": "Scenes/Deleted.scene" })");

    EXPECT_TRUE(Editor::LoadEffectiveBuildScenes("Windows", m_ProjectRoot, false).empty());
}

TEST_F(BuildSceneList, ANestedStartupSceneShipsNoneAndWarnsOnceWithTheKeyToUse)
{
    WriteScene("Scenes/Main.scene");
    WriteProjectSettings(R"({ "project": { "startupScene": "Scenes/Main.scene" } })");

    std::vector<std::string> lines;
    {
        TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
        EXPECT_TRUE(Editor::LoadEffectiveBuildScenes("Windows", m_ProjectRoot, false).empty());
    }
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find(R"(use the top-level key "project.startupScene")"), std::string::npos) << lines[0];
}

TEST_F(BuildSceneList, GlobalListWinsOverTheStartupScene)
{
    WriteProjectSettings(R"({ "project.startupScene": "Scenes/Main.scene",
                              "build.globalScenes": "Scenes/Menu.scene\nScenes/Level.scene" })");

    EXPECT_EQ(Editor::LoadEffectiveBuildScenes("Windows", m_ProjectRoot, false),
              (std::vector<std::string>{"Scenes/Menu.scene", "Scenes/Level.scene"}));
}

TEST_F(BuildSceneList, ListLinesAreTrimmedAndBlankLinesSkipped)
{
    WriteProjectSettings(R"({ "build.globalScenes": "  Scenes/My Level.scene\r\n\n\tScenes/Zürich.scene \n" })");

    EXPECT_EQ(Editor::LoadEffectiveBuildScenes("Windows", m_ProjectRoot, false),
              (std::vector<std::string>{"Scenes/My Level.scene", "Scenes/Z\xC3\xBCrich.scene"}));
}

TEST_F(BuildSceneList, PlatformOffTheGlobalListShipsItsOwnList)
{
    WriteProjectSettings(R"({ "project.startupScene": "Scenes/Main.scene",
                              "build.globalScenes": "Scenes/Menu.scene",
                              "build.platform.Windows.useGlobalScenes": false,
                              "build.platform.Windows.scenes": "Scenes/Desktop.scene" })");

    EXPECT_EQ(Editor::LoadEffectiveBuildScenes("Windows", m_ProjectRoot, false),
              std::vector<std::string>{"Scenes/Desktop.scene"});
}

TEST_F(BuildSceneList, ProjectThatNamesNoSceneShipsNone)
{
    WriteProjectSettings(R"({ "schemaVersion": 1 })");

    EXPECT_TRUE(Editor::LoadEffectiveBuildScenes("Windows", m_ProjectRoot, false).empty());
}

// The Build page's window rows: what they refuse, and what they store is what the export ships.
using BuildWindowRows = BuildSceneList;

TEST_F(BuildWindowRows, StoreTheSizeAndVsyncTheExportShipsAndRefuseWhatIsNotASize)
{
    WriteProjectSettings("{}");
    EXPECT_EQ(Editor::LoadBuildWindowExtent(kProjectWindowWidthKey, 1920), "1920");
    Editor::SaveBuildWindowExtent(kProjectWindowWidthKey, "1920", 1920);
    {
        // The stream closes before the next save: on Windows a save cannot replace a file that is open.
        std::ifstream untouched(m_ProjectRoot / ".Editor" / "ProjectSettings.json", std::ios::binary);
        EXPECT_EQ(std::string(std::istreambuf_iterator<char>(untouched), {}), "{}"); // a retyped default writes nothing
    }
    EXPECT_TRUE(Editor::ValidateBuildWindowExtent(" 1280 ").empty());
    EXPECT_TRUE(Editor::ValidateBuildWindowExtent("320").empty());
    EXPECT_TRUE(Editor::ValidateBuildWindowExtent("7680").empty());
    EXPECT_EQ(Editor::ValidateBuildWindowExtent("319"), "Enter a whole number of pixels from 320 to 7680.");
    EXPECT_EQ(Editor::ValidateBuildWindowExtent("7681"), "Enter a whole number of pixels from 320 to 7680.");
    EXPECT_FALSE(Editor::ValidateBuildWindowExtent("0").empty());
    EXPECT_FALSE(Editor::ValidateBuildWindowExtent("wide").empty());

    Editor::SaveBuildWindowExtent(kProjectWindowWidthKey, "1280", 1920);
    Editor::SaveBuildWindowExtent(kProjectWindowHeightKey, "720", 1080);
    Editor::SaveBuildWindowExtent(kProjectWindowHeightKey, "0", 1080);
    Editor::SaveBuildBoolSetting(kProjectWindowVsyncKey, false);

    const GameConfig config = LoadProjectGameConfig(m_ProjectRoot);
    EXPECT_EQ(config.windowWidth, 1280u);
    EXPECT_EQ(config.windowHeight, 720u);
    EXPECT_FALSE(config.vsync);
    EXPECT_EQ(Editor::LoadBuildWindowExtent(kProjectWindowWidthKey, 1920), "1280");
    Editor::SaveBuildWindowExtent(kProjectWindowWidthKey, "1920", 1920); // the row's reset over a stored size
    EXPECT_EQ(LoadProjectGameConfig(m_ProjectRoot).windowWidth, 1920u);

    WriteProjectSettings(R"({ "window.width": 7681, "window.height": -3 })");
    EXPECT_EQ(Editor::LoadBuildWindowExtent(kProjectWindowWidthKey, 1920), "7680");
    EXPECT_EQ(Editor::LoadBuildWindowExtent(kProjectWindowHeightKey, 1080), "1080");
    WriteProjectSettings(R"({ "window.width": 319 })");
    EXPECT_EQ(Editor::LoadBuildWindowExtent(kProjectWindowWidthKey, 1920), "320");
    Editor::SaveBuildWindowExtent(kProjectWindowWidthKey, "319", 1920);
    {
        // A refused size stores nothing.
        std::ifstream refused(m_ProjectRoot / ".Editor" / "ProjectSettings.json", std::ios::binary);
        EXPECT_EQ(std::string(std::istreambuf_iterator<char>(refused), {}), R"({ "window.width": 319 })");
    }
    // The size that the row shows, typed over a stored size outside the bound, replaces it.
    Editor::SaveBuildWindowExtent(kProjectWindowWidthKey, "320", 1920);
    {
        std::ifstream replaced(m_ProjectRoot / ".Editor" / "ProjectSettings.json", std::ios::binary);
        const std::string text(std::istreambuf_iterator<char>(replaced), {});
        EXPECT_NE(text.find("320"), std::string::npos) << text;
        EXPECT_EQ(text.find("319"), std::string::npos) << text;
    }
    EXPECT_EQ(LoadProjectGameConfig(m_ProjectRoot).windowWidth, 320u);
}

// With no project open (no workspace, or the staging root the Editor starts on without a project) the Build pages
// show one card and no row, the store opens neither the Editor's preferences nor the staging root's settings, and a
// build ships no scene.
TEST_F(BuildWindowRows, WithNoProjectOpenThePageShowsTheCardAndTheStoreWritesNoPreferences)
{
    const ScopedEditorUserDataRoot pinnedUserData(m_Root.Path() / "userdata");
    const fs::path stagingRoot = m_Root.Path() / "staging";
    fs::create_directories(stagingRoot / ".Editor");
    std::ofstream(stagingRoot / ".Editor" / "ProjectSettings.json", std::ios::binary)
        << R"({ "build.globalScenes": "Scenes/Staged.scene" })";

    EXPECT_FALSE(Editor::OpenBuildSettingsStore({}, false).has_value());
    EXPECT_FALSE(Editor::OpenBuildSettingsStore(stagingRoot, true).has_value());
    EXPECT_TRUE(Editor::LoadEffectiveBuildScenes("Windows", {}, false).empty());
    EXPECT_TRUE(Editor::LoadEffectiveBuildScenes("Windows", stagingRoot, true).empty());
    for (const bool isStagingRoot : {false, true})
    {
        Editor::SettingsCategoryDescriptor page;
        page.Fields.emplace_back();
        Editor::ShowBuildPageRowsOnlyWithProjectAt(page, isStagingRoot ? stagingRoot : fs::path{}, isStagingRoot);
        EXPECT_TRUE(page.Fields.empty());
        EXPECT_EQ(page.Description, Editor::kBuildSettingsNeedProjectText);
        EXPECT_TRUE(page.DescriptionAlwaysVisible);
    }

    WriteProjectSettings("{}");
    EXPECT_TRUE(Editor::OpenBuildSettingsStore(m_ProjectRoot, false).has_value());
    Editor::SettingsCategoryDescriptor projectPage;
    projectPage.Fields.emplace_back();
    Editor::ShowBuildPageRowsOnlyWithProject(projectPage);
    EXPECT_EQ(projectPage.Fields.size(), 1u);
    EXPECT_TRUE(projectPage.Description.empty());
    EXPECT_FALSE(projectPage.DescriptionAlwaysVisible);
}

// The `get_build_settings` debug reply (DescribeBuildSettings): with no project open it keeps the workspace root, says
// that no project is open and reads no build key from the staging root; with a project it reads the project's file.
using BuildSettingsReply = BuildSceneList;

TEST_F(BuildSettingsReply, WithNoProjectOpenTheReplyKeepsTheRootAndReadsNoKeyOfTheStagingRoot)
{
    const ScopedEditorUserDataRoot pinnedUserData(m_Root.Path() / "userdata");
    const fs::path stagingRoot = m_Root.Path() / "staging";
    const fs::path stagingSettings = stagingRoot / ".Editor" / "ProjectSettings.json";
    fs::create_directories(stagingSettings.parent_path());
    std::ofstream(stagingSettings, std::ios::binary)
        << R"({ "build.platform.Windows.outputDir": "StagingOutputDir", "build.globalScenes": "Scenes/Staging.scene",
                "rendering": { "activeRenderPipeline": "StagingPipeline" } })";

    const nlohmann::json reply = Editor::DescribeBuildSettings(stagingRoot, true);

    ASSERT_TRUE(reply.is_object());
    ASSERT_FALSE(reply.empty());
    EXPECT_EQ(reply.value("workspaceRoot", std::string()), PathToUtf8(stagingRoot));
    EXPECT_EQ(reply.value("projectOpen", true), false);
    const nlohmann::json& buildSettings = reply.at("buildSettings");
    EXPECT_FALSE(buildSettings.contains("settingsPath"));
    EXPECT_FALSE(buildSettings.contains("activeRenderPipeline"));
    EXPECT_TRUE(buildSettings.at("globalScenes").empty());
    ASSERT_FALSE(buildSettings.at("platforms").empty());
    EXPECT_EQ(reply.dump().find("Staging"), std::string::npos) << reply.dump();
}

// The project's folder name is not ASCII: the reply gives both paths as UTF-8, which path::string() does not on Windows.
TEST_F(BuildSettingsReply, WithAProjectOpenTheReplyReadsItsSettingsAndSaysWhyTheyDidNotLoad)
{
    const fs::path projectRoot = m_Root.Path() / fs::path(u8"project中");
    const fs::path settingsPath = projectRoot / ".Editor" / "ProjectSettings.json";
    fs::create_directories(settingsPath.parent_path());
    std::ofstream(settingsPath, std::ios::binary) << R"({ "build.platform.Windows.outputDir": "ProjectOutputDir" })";

    const nlohmann::json reply = Editor::DescribeBuildSettings(projectRoot, false);

    EXPECT_EQ(reply.value("projectOpen", false), true);
    EXPECT_EQ(reply.value("workspaceRoot", std::string()), PathToUtf8(projectRoot));
    const nlohmann::json& buildSettings = reply.at("buildSettings");
    EXPECT_EQ(buildSettings.value("settingsPath", std::string()), PathToUtf8(settingsPath));
    EXPECT_FALSE(buildSettings.contains("settingsError"));
    EXPECT_NE(reply.dump().find("ProjectOutputDir"), std::string::npos) << reply.dump();

    std::ofstream(settingsPath, std::ios::binary) << "{ not json";
    const nlohmann::json broken = Editor::DescribeBuildSettings(projectRoot, false);
    EXPECT_FALSE(broken.at("buildSettings").value("settingsError", std::string()).empty()) << broken.dump();
}

// The reply reads every scene list from the settings of the root it is given, not from the engine's workspace.
TEST_F(BuildSettingsReply, TheSceneListsComeFromTheRootItIsGivenNotFromTheEngineWorkspace)
{
    WriteProjectSettings(R"({ "build.globalScenes": "Scenes/EngineGlobal.scene",
                              "build.platform.Windows.scenes": "Scenes/EngineWindows.scene" })");
    const fs::path otherRoot = m_Root.Path() / "other";
    fs::create_directories(otherRoot / ".Editor");
    fs::create_directories(otherRoot / "Assets" / "Scenes");
    std::ofstream(otherRoot / "Assets" / "Scenes" / "OtherStart.scene", std::ios::binary) << "[scene name=\"Main\"]\n";
    std::ofstream(otherRoot / ".Editor" / "ProjectSettings.json", std::ios::binary)
        << R"({ "build.platform.Windows.useGlobalScenes": false, "build.platform.Windows.scenes": "Scenes/OtherWindows.scene",
                "project.startupScene": "Scenes/OtherStart.scene" })";

    const nlohmann::json reply = Editor::DescribeBuildSettings(otherRoot, false);

    const nlohmann::json& buildSettings = reply.at("buildSettings");
    EXPECT_TRUE(buildSettings.at("globalScenes").empty()) << reply.dump();
    ASSERT_GE(buildSettings.at("platforms").size(), 2u);
    for (const nlohmann::json& platform : buildSettings.at("platforms"))
    {
        const bool isWindows = platform.at("name") == "Windows";
        const std::vector<std::string> expected{isWindows ? "Scenes/OtherWindows.scene" : "Scenes/OtherStart.scene"};
        EXPECT_EQ(platform.at("effectiveScenes").get<std::vector<std::string>>(), expected) << platform.dump();
        EXPECT_EQ(platform.at("useGlobalScenes"), !isWindows) << platform.dump();
    }
    EXPECT_EQ(reply.dump().find("Scenes/Engine"), std::string::npos) << reply.dump();
}

// The tags store asks IsProjectOpen: an open project saves its tags and loads them back. This suite does not start the
// engine, so it cannot set the engine's staging-root flag; the no-project answer is pinned through
// OpenBuildSettingsStore above.
using ProjectTags = BuildSceneList;

TEST_F(ProjectTags, AnOpenProjectSavesItsTagsAndLoadsThemBack)
{
    WriteProjectSettings("{}");
    ASSERT_TRUE(Editor::IsProjectOpen());

    EXPECT_TRUE(EditorTags::Save({{"Saved", "#123456"}}));
    const std::vector<EditorTagDefinition> loaded = EditorTags::Load();
    ASSERT_EQ(loaded.size(), 1u);
    EXPECT_EQ(loaded[0].Name, "Saved");
    EXPECT_EQ(loaded[0].Color, "#123456");
}

// A file where the project's .Editor folder goes: no settings can be saved there, on every platform.
void BlockProjectSettings(const fs::path& projectRoot)
{
    fs::remove_all(projectRoot / ".Editor");
    fs::create_directories(projectRoot);
    std::ofstream(projectRoot / ".Editor", std::ios::binary) << "not a folder\n";
    EngineCore::GetInstance().SetWorkspaceRoot(projectRoot);
}

struct TagRemovalCalls
{
    int Strips = 0;
    int Restores = 0;
};

// Removes the first default tag ("Red"); one asset has it.
std::unique_ptr<Editor::RemoveTagCommand> MakeRemoveFirstTag(TagRemovalCalls& calls, const fs::path& taggedAsset)
{
    return std::make_unique<Editor::RemoveTagCommand>(
        EditorTags::GetDefaults()[0], 0, nullptr, [&calls](const std::string&) { ++calls.Strips; },
        [taggedAsset](const std::string&) { return std::vector<fs::path>{taggedAsset}; },
        [&calls](const std::string&, const std::vector<fs::path>&) { ++calls.Restores; });
}

TEST_F(ProjectTags, ARemovalWhoseListIsNotSavedLeavesTheAssetsAndSaysSoOnce)
{
    BlockProjectSettings(m_ProjectRoot);
    ASSERT_TRUE(Editor::IsProjectOpen());
    ASSERT_FALSE(EditorTags::Save({{"Saved", "#123456"}})) << "precondition: the blocked folder refuses the save";
    TagRemovalCalls calls;
    const auto command = MakeRemoveFirstTag(calls, m_ProjectRoot / "Assets" / "Rock.mesh");

    std::vector<std::string> errors;
    {
        const TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        command->Do();
    }
    EXPECT_EQ(calls.Strips, 0) << "the list still has the tag, so the assets keep it";
    ASSERT_EQ(errors.size(), 1u);
    EXPECT_NE(errors[0].find("'Red'"), std::string::npos) << errors[0];
    EXPECT_NE(errors[0].find("could not be saved: Failed to create directory"), std::string::npos) << "the line names the reason";

    // The removal changed nothing, so its Undo and Redo change nothing either.
    fs::remove(m_ProjectRoot / ".Editor");
    WriteProjectSettings("{}");
    command->Undo();
    command->Redo();
    EXPECT_EQ(calls.Restores, 0);
    EXPECT_EQ(calls.Strips, 0);
    EXPECT_EQ(EditorTags::Load().size(), EditorTags::GetDefaults().size()) << "no second 'Red' in the list";
}

TEST_F(ProjectTags, AnUndoOrRedoWhoseListIsNotSavedIsRefusedAndLeavesTheAssets)
{
    WriteProjectSettings("{}");
    TagRemovalCalls calls;
    const auto command = MakeRemoveFirstTag(calls, m_ProjectRoot / "Assets" / "Rock.mesh");
    command->Do();
    ASSERT_EQ(calls.Strips, 1);
    const fs::path settingsPath = m_ProjectRoot / ".Editor" / "ProjectSettings.json";
    std::ifstream savedFile(settingsPath, std::ios::binary);
    const std::string saved{std::istreambuf_iterator<char>(savedFile), std::istreambuf_iterator<char>()};
    savedFile.close();

    BlockProjectSettings(m_ProjectRoot);
    ASSERT_FALSE(EditorTags::Save({{"Saved", "#123456"}})) << "precondition: the blocked folder refuses the save";
    std::vector<std::string> errors;
    {
        const TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::Refused);
    }
    EXPECT_EQ(calls.Restores, 0) << "the list still lacks the tag, so the assets do too";
    EXPECT_EQ(errors.size(), 1u);

    fs::remove(m_ProjectRoot / ".Editor");
    WriteProjectSettings(saved);
    ASSERT_EQ(command->TryUndo(), Editor::ReplayResult::Written);
    ASSERT_EQ(calls.Restores, 1);

    BlockProjectSettings(m_ProjectRoot);
    errors.clear();
    {
        const TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        EXPECT_EQ(command->TryRedo(), Editor::ReplayResult::Refused);
    }
    EXPECT_EQ(calls.Strips, 1) << "the list still has the tag, so the assets keep it";
    EXPECT_EQ(errors.size(), 1u);
}

// A removal whose index is past the end of the saved list changes nothing. A Redo that finds the list shorter than
// its index passes over and leaves the assets.
TEST_F(ProjectTags, ARemovalPastTheEndOfTheSavedListLeavesTheAssets)
{
    WriteProjectSettings("{}");
    const std::vector<EditorTagDefinition> defaults = EditorTags::GetDefaults();
    TagRemovalCalls calls;
    const auto countStrips = [&calls](const std::string&) { ++calls.Strips; };
    Editor::RemoveTagCommand pastTheEnd(defaults.back(), defaults.size(), nullptr, countStrips);
    EXPECT_FALSE(pastTheEnd.Apply());
    EXPECT_EQ(calls.Strips, 0);

    Editor::RemoveTagCommand removeLast(defaults.back(), defaults.size() - 1, nullptr, countStrips);
    ASSERT_TRUE(removeLast.Apply());
    ASSERT_EQ(removeLast.TryUndo(), Editor::ReplayResult::Written);
    ASSERT_TRUE(EditorTags::Save({defaults.begin(), defaults.end() - 1}));
    EXPECT_EQ(removeLast.TryRedo(), Editor::ReplayResult::PassedOver);
    EXPECT_EQ(calls.Strips, 1) << "only the Apply stripped the tag";
}

// A Redo checks the name at its index. "Reset to defaults" records no step, so after it another tag can be at the
// index; the Redo then passes over and leaves that tag and the assets.
TEST_F(ProjectTags, ARedoAfterTheListWasResetLeavesTheTagNowAtItsIndex)
{
    WriteProjectSettings("{}");
    const std::vector<EditorTagDefinition> defaults = EditorTags::GetDefaults();
    const EditorTagDefinition custom{"Custom", "#123456"};
    std::vector<EditorTagDefinition> withCustom = defaults;
    withCustom.insert(withCustom.begin() + 1, custom);
    ASSERT_TRUE(EditorTags::Save(withCustom));
    TagRemovalCalls calls;
    Editor::RemoveTagCommand command(custom, 1, nullptr, [&calls](const std::string&) { ++calls.Strips; });
    ASSERT_TRUE(command.Apply());
    ASSERT_EQ(command.TryUndo(), Editor::ReplayResult::Written);
    ASSERT_TRUE(EditorTags::Save(defaults)) << "the reset puts another tag at the command's index";

    EXPECT_EQ(command.TryRedo(), Editor::ReplayResult::PassedOver);
    EXPECT_EQ(calls.Strips, 1) << "only the Apply stripped 'Custom'";
    const std::vector<EditorTagDefinition> loaded = EditorTags::Load();
    ASSERT_EQ(loaded.size(), defaults.size());
    EXPECT_EQ(loaded[1].Name, defaults[1].Name);
}

// An Undo of a removal keeps one entry per name. When the user added the name again, the list keeps that entry and
// its color, and the assets get the tag back: they refer to a tag by its name.
TEST_F(ProjectTags, AnUndoOfARemovalWhoseNameWasAddedAgainKeepsTheNameOnce)
{
    WriteProjectSettings("{}");
    TagRemovalCalls calls;
    const auto command = MakeRemoveFirstTag(calls, m_ProjectRoot / "Assets" / "Rock.mesh");
    ASSERT_TRUE(command->Apply());
    const EditorTagDefinition addedAgain{EditorTags::GetDefaults()[0].Name, "#123456"};
    std::vector<EditorTagDefinition> tags = EditorTags::Load();
    tags.push_back(addedAgain);
    ASSERT_TRUE(EditorTags::Save(tags));

    EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::Written);
    EXPECT_EQ(calls.Restores, 1) << "the name exists, so the assets get the tag back";
    int inList = 0;
    for (const EditorTagDefinition& tag : EditorTags::Load())
        if (tag.Name == addedAgain.Name)
        {
            ++inList;
            EXPECT_EQ(tag.Color, addedAgain.Color) << "the entry the user added stays as it is";
        }
    EXPECT_EQ(inList, 1);
    std::ifstream savedFile(m_ProjectRoot / ".Editor" / "ProjectSettings.json", std::ios::binary);
    const nlohmann::json saved = nlohmann::json::parse(savedFile);
    int inFile = 0;
    for (const nlohmann::json& tag : saved.at("tags"))
        inFile += tag.at("name") == addedAgain.Name ? 1 : 0;
    EXPECT_EQ(inFile, 1) << saved.dump();
}

} // namespace
