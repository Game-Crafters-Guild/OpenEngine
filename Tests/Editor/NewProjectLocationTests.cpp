// The project picker's Location field opens at the parent folder of the last project created,
// not at the opened project's own folder, and at the fallback when that folder is gone.
// Also the name and the folder that a new or an imported project gets.

#include <gtest/gtest.h>

#include "Editor/Settings/SettingsStore.h"
#include "Projects/NewProjectLocation.h"
#include "ScopedEditorUserDataRoot.h"
#include "Types/PathUtils.h"

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>

namespace fs = std::filesystem;
using GameEngine::Editor::ImportedProjectName;
using GameEngine::Editor::LoadNewProjectLocation;
using GameEngine::Editor::NewProjectFolder;
using GameEngine::Editor::SaveNewProjectLocation;

TEST(NewProjectLocation, OpensAtTheLastParentFolderAndFallsBackWhenItIsGone)
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path root = fs::temp_directory_path() / ("ge_new_project_location_" + std::to_string(stamp));
    fs::create_directories(root / "user");
    fs::create_directories(root / "Games" / "Pong");
    const ScopedEditorUserDataRoot userDataRoot(root / "user");
    const fs::path fallback = root / "home";

    {
        // The opened project's own path is not where the next project is created.
        GameEngine::Editor::SettingsStore prefs = GameEngine::Editor::OpenEditorPreferences();
        (void)prefs.Load();
        prefs.SetString("lastProjectPath", (root / "Games" / "Pong").string());
        ASSERT_TRUE(prefs.Save());
    }
    EXPECT_EQ(LoadNewProjectLocation(fallback), fallback) << "the first run opens at the fallback";

    SaveNewProjectLocation(root / "Games");
    EXPECT_EQ(LoadNewProjectLocation(fallback), root / "Games");

    std::error_code ec;
    fs::remove_all(root / "Games", ec);
    EXPECT_EQ(LoadNewProjectLocation(fallback), fallback);

    fs::remove_all(root, ec);
}

// A parent folder whose name holds a Greek and a Hebrew letter is stored as UTF-8 text and opens again.
TEST(NewProjectLocation, RemembersAFolderWithLettersOutsideTheCodePage)
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path root = fs::temp_directory_path() / ("ge_new_project_location_" + std::to_string(stamp));
    const fs::path parent = root / GameEngine::PathFromUtf8("Games \xCE\xA9\xD7\x90");
    fs::create_directories(root / "user");
    fs::create_directories(parent);
    const ScopedEditorUserDataRoot userDataRoot(root / "user");
    const fs::path fallback = root / "home";

    ASSERT_NO_THROW(SaveNewProjectLocation(parent));
    {
        GameEngine::Editor::SettingsStore prefs = GameEngine::Editor::OpenEditorPreferences();
        ASSERT_TRUE(prefs.Load());
        std::string stored;
        ASSERT_TRUE(prefs.TryGetString(GameEngine::Editor::kNewProjectLocationPrefKey, stored));
        EXPECT_EQ(stored, GameEngine::PathToUtf8(parent));
    }
    EXPECT_EQ(LoadNewProjectLocation(fallback), parent);

    std::error_code ec;
    fs::remove_all(root, ec);
}

// The folder of a new project has the name that the person typed. The picker shows the reason for a name that no folder
// can have, and makes nothing.
TEST(NewProjectLocation, ANewProjectKeepsEveryLetterOfItsName)
{
    const fs::path parent = fs::temp_directory_path();
    for (const std::string name : {"Caf\xC3\xA9", "\xCE\xA9\xD7\x90 \xE5\x90\x8D", "Pong 2.0 (old)"})
    {
        std::string problem;
        EXPECT_EQ(NewProjectFolder(parent, name, problem),
                  (parent / GameEngine::PathFromUtf8(name)).lexically_normal());
        EXPECT_EQ(problem, "") << name;
    }
    for (const std::string name : {"", "a/b", "..", "Pong.", "CON"})
    {
        std::string problem;
        EXPECT_TRUE(NewProjectFolder(parent, name, problem).empty()) << name;
        EXPECT_NE(problem, "") << name;
    }
}

// The name of an archive or a repository becomes the name of a folder, on each system.
TEST(NewProjectLocation, AnImportedProjectHasANameThatEachSystemTakes)
{
    EXPECT_EQ(ImportedProjectName("Caf\xC3\xA9 \xCE\xA9"), "Caf\xC3\xA9 \xCE\xA9");
    EXPECT_EQ(ImportedProjectName("what: a game?"), "what_ a game_");
    EXPECT_EQ(ImportedProjectName(".pong."), "pong");
    EXPECT_EQ(ImportedProjectName("con"), "con_");
    for (const std::string_view nothing : {"", ".", "..", " "})
        EXPECT_EQ(ImportedProjectName(nothing), "Untitled Project") << nothing;
}
