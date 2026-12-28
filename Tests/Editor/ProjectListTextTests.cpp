// The project picker reads the title of each project of its list, and tells two projects with one title apart, on the
// card and in the item that deletes.

#include <gtest/gtest.h>

#include "Editor/Settings/SettingsFiles.h"
#include "Projects/ProjectListText.h"
#include "TestTempDir.h"

#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

using GameEngine::Editor::DeleteProjectItemPath;
using GameEngine::Editor::ListedProject;
using GameEngine::Editor::ProjectCardMeta;
using GameEngine::Editor::ReadProjectTitle;

TEST(ProjectListText, ProjectsWithOneTitleShowTheirFolders)
{
    const std::array<ListedProject, 3> projects{
        {{"Game", "Game"}, {"Island", "island-3"}, {"Game", "Game (1)"}}};
    EXPECT_EQ(ProjectCardMeta(projects, 0, "edited yesterday"), "Game · edited yesterday");
    EXPECT_EQ(ProjectCardMeta(projects, 2, "edited yesterday"), "Game (1) · edited yesterday");
    EXPECT_EQ(ProjectCardMeta(projects, 1, "edited yesterday"), "edited yesterday") << "the only project of its title";
}

// A broken file of a project that nobody opened is not one that the user has to repair now.
TEST(ProjectListText, TheTitleIsTheNameInTheSettingsOrTheNameOfTheFolder)
{
    namespace SettingsFiles = GameEngine::Editor::SettingsFiles;
    const GameEngine::TestUtils::ScopedTempDir folder{GameEngine::TestUtils::MakeUniqueTempDirectory("ProjectTitle")};
    const auto makeProject = [&folder](const char* name, std::string_view settings)
    {
        const std::filesystem::path project = folder.Path() / name;
        std::filesystem::create_directories(project / ".Editor");
        std::ofstream(project / ".Editor" / "ProjectSettings.json", std::ios::binary) << settings;
        return project;
    };
    EXPECT_EQ(ReadProjectTitle(makeProject("island-3", "{ \"project.displayName\": \"Island\" } // ours")), "Island");
    EXPECT_EQ(ReadProjectTitle(makeProject("unnamed", "{ \"project.displayName\": \"\" }")), "unnamed");
    EXPECT_EQ(ReadProjectTitle(makeProject("merged", "{\n<<<<<<< HEAD\n")), "merged");
    EXPECT_EQ(ReadProjectTitle(folder.Path() / "gone"), "gone");
    SettingsFiles::TryAgain();
    EXPECT_TRUE(SettingsFiles::ListBroken().empty());
}

TEST(ProjectListText, TheItemThatDeletesNamesTheFolder)
{
    EXPECT_EQ(DeleteProjectItemPath(std::filesystem::path("project") / "Game (1)"), "Delete project/Delete 'Game (1)'");
}
