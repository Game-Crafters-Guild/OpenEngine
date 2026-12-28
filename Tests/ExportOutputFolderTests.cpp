// DescribeUnrecordedEntriesRefusal and PromoteFinishedExport: an export replaces its whole output folder, so it
// refuses a folder that holds entries it did not write, and it accepts a missing folder, an empty folder and its own
// previous export. The check only reads the folder.

#include "Engine/Build/OutputPromotion.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace
{

void WriteText(const fs::path& path, const char* text)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path) << text;
}

class ExportOutputFolder : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        const auto id = std::chrono::steady_clock::now().time_since_epoch().count();
        m_Root = fs::temp_directory_path() / ("ge-export-output-" + std::to_string(id));
        // Written with '/', as a saved folder setting can be on Windows; a message shows native separators.
        m_Output = fs::path((m_Root / "game").generic_string());
    }

    void TearDown() override
    {
        std::error_code ec;
        fs::remove_all(m_Root, ec);
    }

    // An export: a Player and an Assets folder in the staging folder, then the record and the replace.
    void WritePreviousExport()
    {
        const fs::path staging = GameEngine::ExportStagingFolder(m_Output);
        WriteText(staging / "Player", "previous");
        WriteText(staging / "Assets" / "Scenes" / "Main.scene", "scene");
        std::vector<std::string> errors;
        std::vector<std::string> warnings;
        ASSERT_TRUE(GameEngine::PromoteFinishedExport(staging, m_Output, errors, warnings))
            << ::testing::PrintToString(errors);
    }

    fs::path m_Root;
    fs::path m_Output;
};

} // namespace

TEST_F(ExportOutputFolder, AFolderWithOtherFilesIsRefusedWithTheFixAndKeepsThem)
{
    WriteText(m_Output / "notes.txt", "mine");
    WriteText(m_Output / "Saves" / "slot1.sav", "mine");

    EXPECT_EQ(GameEngine::DescribeUnrecordedEntriesRefusal(m_Output),
              "The build folder holds files that no export wrote (Saves and notes.txt), and an export replaces the "
              "whole folder. Move those files out, or choose another build path: '" +
                  m_Output.lexically_normal().string() + "'");
    EXPECT_TRUE(fs::exists(m_Output / "notes.txt"));
    EXPECT_TRUE(fs::exists(m_Output / "Saves" / "slot1.sav"));
}

// A drive root has no folder beside it for the staging folder, and the export would replace the whole drive.
TEST_F(ExportOutputFolder, ADriveRootIsRefusedWithTheFix)
{
    const fs::path root = m_Root.root_path();
    EXPECT_EQ(GameEngine::DescribeUnrecordedEntriesRefusal(root),
              "The build path is the root of a drive or has no folder name, and an export replaces the whole folder. "
              "Add the name of a new folder to the build path: '" +
                  root.lexically_normal().string() + "'");
}

TEST_F(ExportOutputFolder, AMissingOrEmptyFolderIsAccepted)
{
    EXPECT_EQ(GameEngine::DescribeUnrecordedEntriesRefusal(m_Output), "");
    fs::create_directories(m_Output);
    EXPECT_EQ(GameEngine::DescribeUnrecordedEntriesRefusal(m_Output), "");
    // A file manager writes these into a folder that it shows.
    WriteText(m_Output / "desktop.ini", "[.ShellClassInfo]");
    WriteText(m_Output / ".DS_Store", "view");
    // The names are compared without case.
    WriteText(m_Output / "Thumbs.DB", "thumbnails");
    EXPECT_EQ(GameEngine::DescribeUnrecordedEntriesRefusal(m_Output), "");
}

TEST_F(ExportOutputFolder, APreviousExportIsAccepted)
{
    WritePreviousExport();
    EXPECT_EQ(GameEngine::DescribeUnrecordedEntriesRefusal(m_Output), "");

    // A run of a development export from the folder writes the script host's trace beside the Player. The record
    // does not list it, and the next export replaces it.
    WriteText(m_Output / "coreclrhost-debug.txt", "trace");
    EXPECT_EQ(GameEngine::DescribeUnrecordedEntriesRefusal(m_Output), "");
}

// The accepted names are files that a program writes. A folder with such a name is an entry that no export wrote.
TEST_F(ExportOutputFolder, AFolderWithTheNameOfTheTraceFileIsRefused)
{
    WritePreviousExport();
    fs::create_directories(m_Output / "coreclrhost-debug.txt");

    const std::string refusal = GameEngine::DescribeUnrecordedEntriesRefusal(m_Output);
    EXPECT_TRUE(refusal.starts_with("The build folder holds files that no export wrote (coreclrhost-debug.txt)"))
        << refusal;
}

// Only the exact name is accepted: a longer name with the same start is an entry that no export wrote.
TEST_F(ExportOutputFolder, ANearNameOfTheTraceFileIsRefused)
{
    WritePreviousExport();
    WriteText(m_Output / "coreclrhost-debug.txt.old", "mine");

    const std::string refusal = GameEngine::DescribeUnrecordedEntriesRefusal(m_Output);
    EXPECT_TRUE(refusal.starts_with("The build folder holds files that no export wrote (coreclrhost-debug.txt.old)"))
        << refusal;
}

TEST_F(ExportOutputFolder, APreviousExportWithOtherFilesIsRefusedNamingOnlyThem)
{
    WritePreviousExport();
    WriteText(m_Output / "readme.txt", "mine");

    const std::string refusal = GameEngine::DescribeUnrecordedEntriesRefusal(m_Output);
    EXPECT_TRUE(refusal.starts_with("The build folder holds files that no export wrote (readme.txt)")) << refusal;
}

TEST_F(ExportOutputFolder, ARefusalNamesThreeEntriesAndCountsTheRest)
{
    for (const char* name : {"a.txt", "b.txt", "c.txt", "d.txt", "e.txt"})
        WriteText(m_Output / name, "mine");

    const std::string refusal = GameEngine::DescribeUnrecordedEntriesRefusal(m_Output);
    EXPECT_NE(refusal.find("(a.txt, b.txt, c.txt, and 2 more)"), std::string::npos) << refusal;
}

TEST_F(ExportOutputFolder, AFileWhereTheFolderGoesIsRefused)
{
    WriteText(m_Output, "mine");

    const std::string refusal = GameEngine::DescribeUnrecordedEntriesRefusal(m_Output);
    EXPECT_TRUE(refusal.starts_with("The build path names a file, not a folder. Choose another build path: '"))
        << refusal;
}

// An export made before exports wrote a record has game.config at its top. The refusal says so and names the fix.
TEST_F(ExportOutputFolder, AnExportOfAnEarlierVersionIsRefusedAsThatWithTheFix)
{
    WriteText(m_Output / "game.config", "{}");
    WriteText(m_Output / "Player", "previous");

    const std::string refusal = GameEngine::DescribeUnrecordedEntriesRefusal(m_Output);
    EXPECT_TRUE(refusal.starts_with("The build folder holds an export made by an earlier version, with no export "
                                    "record, and an export replaces the whole folder. Move out any files of yours, "
                                    "delete the old export, or choose another build path: '"))
        << refusal;
}

TEST_F(ExportOutputFolder, ARecordThatCannotBeReadIsRefusedAsThat)
{
    WritePreviousExport();
    WriteText(m_Output / "export-record.json", "{\"entries\": [");

    const std::string refusal = GameEngine::DescribeUnrecordedEntriesRefusal(m_Output);
    EXPECT_TRUE(refusal.starts_with("The export record of the build folder (export-record.json) cannot be read"))
        << refusal;
}

// An interrupted export leaves its staging folder or the moved-aside output beside the output folder. Neither is
// in the output folder, so neither makes the next export refuse it.
TEST_F(ExportOutputFolder, TheFoldersOfAnInterruptedExportBesideTheOutputDoNotCauseARefusal)
{
    WritePreviousExport();
    WriteText(m_Root / "game.staging" / "Player", "candidate");
    WriteText(m_Root / "game.previous" / "Player", "older");

    EXPECT_EQ(GameEngine::DescribeUnrecordedEntriesRefusal(m_Output), "");
}
