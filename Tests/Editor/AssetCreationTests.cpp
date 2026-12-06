// A create from the Assets panel's folder menu: the file and its undo step come together, and a create that writes
// nothing records no step, and a Redo that cannot write the file is refused. The notice names the item and the folder,
// and the Log line gives the cause and the fix.

#include <gtest/gtest.h>

#include "Assets/AssetCreation.h"
#include "UndoRedo/UndoRedoService.h"
#include "LogCapture.h"
#include "ScopedNewFilesDenied.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

namespace GameEngine::Editor
{
namespace
{

std::string ProgramText(const std::string&)
{
    return "{}\n";
}

class AssetCreationTests : public ::testing::Test
{
  protected:
    TestUtils::ScopedTempDir Directory{TestUtils::MakeUniqueTempDirectory("AssetCreationTests")};
    UndoRedoService Undo;
};

// One error line of the form "<start>: <the system's reason>. <fix>", with a reason that is not empty.
void ExpectOneFailedCreateError(const std::vector<Logger::LogMessage>& errors, const std::string& start,
                                const std::string& fix)
{
    ASSERT_EQ(errors.size(), 1u) << "a failed create logged no error, or more than one";
    EXPECT_EQ(errors.front().Level, Logger::LogLevel::Error);
    const std::string& line = errors.front().Message;
    ASSERT_TRUE(line.starts_with(start + ": ")) << line;
    ASSERT_TRUE(line.ends_with(". " + fix)) << line;
    EXPECT_GT(line.size(), start.size() + 2 + 2 + fix.size()) << "the line holds no reason: " << line;
}

} // namespace

// A create writes the file and records it as one undo step; Undo removes the file and Redo writes it again.
TEST_F(AssetCreationTests, ACreateIsOneUndoStepThatUndoRemovesAndRedoWritesAgain)
{
    const AssetFileResult created =
        CreateAssetFile(Directory.Path(), "NewProgram", ".scribe", &ProgramText, "Create Program", &Undo, nullptr);

    ASSERT_EQ(created.path, Directory.Path() / "NewProgram.scribe");
    EXPECT_TRUE(std::filesystem::exists(created.path));
    EXPECT_EQ(Undo.GetUndoCount(), 1u);
    Undo.Undo();
    EXPECT_FALSE(std::filesystem::exists(created.path)) << "an undo of the create left the file";
    Undo.Redo();
    EXPECT_TRUE(std::filesystem::exists(created.path)) << "a redo of the create did not write the file";
}

// A create in a folder that refuses new files writes nothing, gives no path and records no undo step.
TEST_F(AssetCreationTests, ACreateInAFolderThatRefusesNewFilesRecordsNoUndoStep)
{
    const std::filesystem::path locked = Directory.Path() / "Locked";
    std::filesystem::create_directories(locked);
    const ScopedNewFilesDenied denied(locked);
    ASSERT_TRUE(denied.IsDenied()) << "the test cannot deny new files in " << locked.string();
    if (std::ofstream(locked / "Probe.txt").is_open())
        GTEST_SKIP() << "the user that runs the test can still write " << locked.string();

    const AssetFileResult created =
        CreateAssetFile(locked, "NewProgram", ".scribe", &ProgramText, "Create Program", &Undo, nullptr);

    EXPECT_TRUE(created.path.empty()) << "the create gave " << created.path.string() << ", which was not written";
    EXPECT_EQ(Undo.GetUndoCount(), 0u) << "a create that wrote nothing recorded an undo step";
    EXPECT_TRUE(std::filesystem::is_empty(locked));
}

// A Redo of a create into a folder that now refuses new files writes nothing and is refused: the create stays undone
// and the history says why.
TEST_F(AssetCreationTests, ARedoThatCannotWriteTheFileLeavesTheCreateUndone)
{
    const std::filesystem::path folder = Directory.Path() / "Locked";
    std::filesystem::create_directories(folder);
    const AssetFileResult created =
        CreateAssetFile(folder, "NewProgram", ".scribe", &ProgramText, "Create Program", &Undo, nullptr);
    ASSERT_FALSE(created.path.empty());
    Undo.Undo();
    ASSERT_FALSE(std::filesystem::exists(created.path));

    const ScopedNewFilesDenied denied(folder);
    ASSERT_TRUE(denied.IsDenied()) << "the test cannot deny new files in " << folder.string();
    if (std::ofstream(folder / "Probe.txt").is_open())
        GTEST_SKIP() << "the user that runs the test can still write " << folder.string();

    std::vector<Logger::LogMessage> errors;
    {
        const TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        Undo.Redo();
    }

    EXPECT_EQ(Undo.GetRedoCount(), 1u) << "the history shows the create as done";
    EXPECT_FALSE(std::filesystem::exists(created.path));
    EXPECT_FALSE(Undo.GetLastError().empty()) << "the refused Redo left no reason";
    ASSERT_EQ(errors.size(), 1u) << "the refused Redo logged no error, or more than one";
    EXPECT_EQ(errors.front().Level, Logger::LogLevel::Error);
}

// The notice of a failed create names what was not created and the folder, and points to the Log.
TEST_F(AssetCreationTests, TheFailedCreateNoticeNamesTheItemAndTheFolder)
{
    EXPECT_EQ(DescribeFailedCreate("AI Program", Directory.Path() / "Locked"),
              "AI Program was not created in the folder \"Locked\". The Log has the details.");
}

// A file create that cannot write logs one error: the item, the file, the folder, the system's reason and the fix.
TEST_F(AssetCreationTests, AFileCreateThatCannotWriteLogsOneErrorWithTheReasonAndTheFix)
{
    const std::filesystem::path locked = Directory.Path() / "Locked";
    std::filesystem::create_directories(locked);
    const ScopedNewFilesDenied denied(locked);
    ASSERT_TRUE(denied.IsDenied()) << "the test cannot deny new files in " << locked.string();
    if (std::ofstream(locked / "Probe.txt").is_open())
        GTEST_SKIP() << "the user that runs the test can still write " << locked.string();

    std::vector<Logger::LogMessage> errors;
    {
        const TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        (void)CreateAssetFile(locked, "NewProgram", ".scribe", &ProgramText, "Create Program", &Undo, nullptr);
    }

    ExpectOneFailedCreateError(errors, "Create Program: could not create \"NewProgram.scribe\" in " + locked.string(),
                               "Make sure that you can write to the folder and that the disk has free space, then "
                               "try again.");
}

// New Folder in a folder that refuses new folders logs one error in the same form.
TEST_F(AssetCreationTests, ANewFolderThatCannotBeMadeLogsOneErrorWithTheReasonAndTheFix)
{
    const std::filesystem::path locked = Directory.Path() / "Locked";
    std::filesystem::create_directories(locked);
    const ScopedNewFilesDenied denied(locked);
    ASSERT_TRUE(denied.IsDenied()) << "the test cannot deny new folders in " << locked.string();
    std::error_code probeError;
    if (std::filesystem::create_directory(locked / "Probe", probeError))
        GTEST_SKIP() << "the user that runs the test can still make folders in " << locked.string();

    std::vector<Logger::LogMessage> errors;
    AssetFileResult created;
    {
        const TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        created = CreateFolder(locked, "New Folder", "Create New Folder");
    }

    EXPECT_TRUE(created.path.empty());
    ExpectOneFailedCreateError(errors, "Create New Folder: could not create \"New Folder\" in " + locked.string(),
                               "Make sure that you can write to the folder, then try again.");
}

// Navigation Grid in a path that is a file logs one error in the same form, with the fix for a missing folder.
TEST_F(AssetCreationTests, ANavigationGridInAPathThatIsNotAFolderLogsOneErrorWithTheFix)
{
    const std::filesystem::path notAFolder = Directory.Path() / "Notes.txt";
    std::ofstream(notAFolder) << "notes\n";

    std::vector<Logger::LogMessage> errors;
    AssetFileResult created;
    {
        const TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        created = CreateDefaultNavGridFile(notAFolder, "NewNavGrid", &Undo, nullptr);
    }

    EXPECT_TRUE(created.path.empty());
    ExpectOneFailedCreateError(errors,
                               "Create Navigation Grid: could not create \"NewNavGrid.navgrid\" in " +
                                   notAFolder.string(),
                               "Make the folder, or choose another one, then try again.");
}

// Navigation Grid in a folder that refuses new files logs one error in the same form, with the system's reason.
TEST_F(AssetCreationTests, ANavigationGridThatCannotBeWrittenLogsOneErrorWithTheReasonAndTheFix)
{
    const std::filesystem::path locked = Directory.Path() / "Locked";
    std::filesystem::create_directories(locked);
    const ScopedNewFilesDenied denied(locked);
    ASSERT_TRUE(denied.IsDenied()) << "the test cannot deny new files in " << locked.string();
    if (std::ofstream(locked / "Probe.txt").is_open())
        GTEST_SKIP() << "the user that runs the test can still write " << locked.string();

    std::vector<Logger::LogMessage> errors;
    AssetFileResult created;
    {
        const TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        created = CreateDefaultNavGridFile(locked, "NewNavGrid", &Undo, nullptr);
    }

    EXPECT_TRUE(created.path.empty());
    ExpectOneFailedCreateError(errors, "Create Navigation Grid: could not create \"NewNavGrid.navgrid\" in " +
                                           locked.string(),
                               "Make sure that you can write to the folder and that the disk has free space, then "
                               "try again.");
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(errors.front().Message.find("the file could not be written"), std::string::npos)
        << "the line gives no system's reason: " << errors.front().Message;
}

// A unique file path reads its stem as UTF-8. On Windows a path made from a std::string reads the active code
// page. Only Windows can fail this test.
TEST_F(AssetCreationTests, AUniqueFilePathReadsTheStemAsUtf8)
{
    const std::string stem = "F\xC3\xBC" "chsin";

    EXPECT_EQ(MakeUniqueFilePath(Directory.Path(), stem, ".humanoidrig.json"),
              (Directory.Path() / PathFromUtf8(stem + ".humanoidrig.json")).lexically_normal());
}

// New Folder makes "New Folder", then "New Folder (2)", then "New Folder (3)".
TEST_F(AssetCreationTests, NewFolderNumbersTheSecondFolderTwo)
{
    std::filesystem::create_directory(Directory.Path() / "New Folder");

    EXPECT_EQ(CreateFolder(Directory.Path(), "New Folder", "Create New Folder").path,
              Directory.Path() / "New Folder (2)");
    EXPECT_EQ(CreateFolder(Directory.Path(), "New Folder", "Create New Folder").path,
              Directory.Path() / "New Folder (3)");
}

} // namespace GameEngine::Editor
