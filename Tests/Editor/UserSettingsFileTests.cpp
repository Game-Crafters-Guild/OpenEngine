// The file of Export and Import in the user settings: only a setting that a group names is in it, and an import takes
// no other one.
#include "Editor/Settings/UserSettingsFile.h"

#include "Editor/Settings/SettingsStore.h"
#include "ScopedEditorUserDataRoot.h"
#include "TestTempDir.h"

#include <filesystem>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{
// A computer whose preferences have a sign-in, a program and the address of a page beside a setting that travels.
class UserSettingsFileTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        std::filesystem::create_directories(m_Project);
        Save(Editor::OpenEditorPreferences(), m_Preferences);
        Save(Editor::OpenUserProjectSettings(m_Project), m_ProjectSettings);
    }

    static void Save(Editor::SettingsStore store, const nlohmann::json& settings)
    {
        for (const auto& [key, value] : settings.items())
            store.SetJson(key, value);
        ASSERT_TRUE(store.Save());
    }

    static nlohmann::json Load(Editor::SettingsStore store)
    {
        EXPECT_TRUE(store.Load());
        return store.Json();
    }

    const nlohmann::json m_Preferences = {{"schemaVersion", 1},
                                          {"gizmo.size", 2},
                                          {"diversion.refreshToken", "ENC:00"},
                                          {"git.executable", "C:/Mine/git.exe"},
                                          {"ui.webpanel.lastUrl", "https://example.com/?key=1"},
                                          {"future.setting", "mine"},
                                          {"recentProjects", nlohmann::json::array({"Mine"})}};
    const nlohmann::json m_ProjectSettings = {{"schemaVersion", 1},
                                              {"cameraBookmarks", {1, 2}},
                                              {"recentScenes", nlohmann::json::array({"Mine"})}};
    const TestUtils::ScopedTempDir m_Root{TestUtils::MakeUniqueTempDirectory("user_settings_file")};
    const std::filesystem::path m_Project = m_Root.Path() / "Project";
    const ScopedEditorUserDataRoot m_Computer{m_Root.Path() / "Computer"};
};

TEST_F(UserSettingsFileTests, AnExportHasOnlyTheSettingsOfItsGroups)
{
    EXPECT_EQ(Editor::MakeUserSettingsDocument(m_Project),
              (nlohmann::json{{"exportVersion", 1},
                              {"editorPreferences", {{"gizmo.size", 2}}},
                              {"userProjectSettings", {{"cameraBookmarks", {1, 2}}}}}));
}

// Files that an older editor exported have each preference of their computer.
TEST_F(UserSettingsFileTests, AnImportOfAnOlderFileKeepsTheSignInAndTheProgramsOfThisComputer)
{
    const nlohmann::json older = {{"exportVersion", 1},
                                  {"editorPreferences",
                                   {{"gizmo.size", 9},
                                    {"diversion.refreshToken", "ENC:99"},
                                    {"git.executable", "//theirs/git.exe"},
                                    {"ui.webpanel.lastUrl", "https://example.com/?key=9"},
                                    {"future.setting", "theirs"},
                                    {"recentProjects", nlohmann::json::array({"Theirs"})}}},
                                  {"userProjectSettings",
                                   {{"cameraBookmarks", {3, 4}},
                                    {"recentScenes", nlohmann::json::array({"Theirs"})}}}};
    const std::vector<const Editor::UserSettingsGroup*> groups = Editor::FindUserSettingsGroups(older);
    std::vector<std::string> labels;
    for (const Editor::UserSettingsGroup* group : groups)
        labels.emplace_back(group->Label);
    EXPECT_EQ(labels, (std::vector<std::string>{"Gizmo Settings", "Camera Bookmarks"}));

    Editor::ImportUserSettings(older, groups, m_Project);
    nlohmann::json preferences = m_Preferences;
    preferences["gizmo.size"] = 9;
    EXPECT_EQ(Load(Editor::OpenEditorPreferences()), preferences);
    nlohmann::json projectSettings = m_ProjectSettings;
    projectSettings["cameraBookmarks"] = {3, 4};
    EXPECT_EQ(Load(Editor::OpenUserProjectSettings(m_Project)), projectSettings);
}

TEST_F(UserSettingsFileTests, AnImportTakesOnlyTheChosenGroups)
{
    const nlohmann::json document = {{"editorPreferences", {{"gizmo.size", 9}, {"sceneView.moveSpeed", 5}}}};
    const std::vector<const Editor::UserSettingsGroup*> groups = Editor::FindUserSettingsGroups(document);
    ASSERT_EQ(groups.size(), 2u);
    ASSERT_STREQ(groups.front()->Label, "Scene View");
    Editor::ImportUserSettings(document, {groups.data(), 1}, m_Project);
    const nlohmann::json preferences = Load(Editor::OpenEditorPreferences());
    EXPECT_EQ(preferences.at("sceneView.moveSpeed"), 5);
    EXPECT_EQ(preferences.at("gizmo.size"), 2);
}
} // namespace
