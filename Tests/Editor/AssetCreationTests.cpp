// A create from the Assets panel's folder menu: the file and its undo step come together, and a create that writes
// nothing records no step. The undo of a create loses nothing that the user wrote into the file. The notice of a failed
// create names the item and the folder, and the Log line gives the cause and the fix.

#include <gtest/gtest.h>

#include "Assets/AssetCreation.h"
#include "FileSystem/FileSystem.h"
#include "SceneViewNoticeRecorder.h"
#include "UndoRedo/CreateAssetFileCommand.h"
#include "UndoRedo/UndoRedoService.h"
#include "LogCapture.h"
#include "ScopedNewFilesDenied.h"
#include "TestLinks.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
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

std::string ReadText(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void WriteText(const std::filesystem::path& file, const std::string& text)
{
    std::ofstream(file, std::ios::binary) << text;
}

class AssetCreationTests : public ::testing::Test
{
  protected:
    std::filesystem::path CreateProgram()
    {
        return CreateAssetFile(Directory.Path(), "NewProgram", ".scribe", &ProgramText, "Create Program", &Undo,
                               nullptr)
            .path;
    }

    std::vector<std::filesystem::path> CreateShaderWithMaterial()
    {
        const std::vector<std::filesystem::path> files{Directory.Path() / "NewSurface.glsl",
                                                       Directory.Path() / "NewSurface.material"};
        for (const std::filesystem::path& file : files)
            WriteText(file, "new");
        RecordCreatedFiles("Create Surface Shader", files, &Undo, nullptr);
        return files;
    }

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

// A create writes the file and records it as one undo step; Undo removes the file and Redo brings it back.
TEST_F(AssetCreationTests, ACreateIsOneUndoStepThatUndoRemovesAndRedoBringsBack)
{
    const AssetFileResult created =
        CreateAssetFile(Directory.Path(), "NewProgram", ".scribe", &ProgramText, "Create Program", &Undo, nullptr);

    ASSERT_EQ(created.path, Directory.Path() / "NewProgram.scribe");
    EXPECT_TRUE(std::filesystem::exists(created.path));
    EXPECT_EQ(Undo.GetUndoCount(), 1u);
    Undo.Undo();
    EXPECT_FALSE(std::filesystem::exists(created.path)) << "an undo of the create left the file";
    Undo.Redo();
    EXPECT_TRUE(std::filesystem::exists(created.path)) << "a redo of the create did not bring the file back";
}

// The user edits the new file, then undoes the create. The undo asks before it takes the work away, and the redo brings
// the file back as the user left it. An undo of that file asks no more, until somebody writes into it again.
TEST_F(AssetCreationTests, AnUndoOfACreateAsksForWhatTheUserWroteAndRedoBringsItBack)
{
    const std::filesystem::path file = CreateProgram();
    for (const char* text : {"edited", "edited again"})
    {
        SCOPED_TRACE(text);
        WriteText(file, text);
        EXPECT_FALSE(Undo.Undo());
        EXPECT_EQ(ReadText(file), text);
        EXPECT_EQ(Undo.GetUndoCount(), 1u) << "the step of the create is gone";
        ASSERT_TRUE(Undo.GetRefusal());
        const UndoRedoService::ReplayRefusal refusal = *Undo.GetRefusal();
        EXPECT_EQ(refusal.Text, "'NewProgram.scribe' changed since this step made it. Undo would delete it.");
        EXPECT_EQ(refusal.AnywayLabel, "Undo Anyway");
        EXPECT_EQ(refusal.AnywayTooltip, "Deletes the file. Redo brings it back.");

        EXPECT_TRUE(Undo.ReplayAnyway(refusal)) << Undo.GetLastError();
        EXPECT_FALSE(std::filesystem::exists(file));
        EXPECT_TRUE(Undo.Redo()) << Undo.GetLastError();
        EXPECT_EQ(ReadText(file), text);
        EXPECT_TRUE(Undo.Undo()) << "the undo asks for a file that is as the redo left it";
        EXPECT_FALSE(std::filesystem::exists(file));
        EXPECT_TRUE(Undo.Redo()) << Undo.GetLastError();
    }
}

// Somebody deletes the new file outside the editor, and another file gets its name. The undo leaves that file alone
// until the user agrees.
TEST_F(AssetCreationTests, AnUndoOfACreateAsksBeforeItTakesAnotherFileWithTheName)
{
    const std::filesystem::path file = CreateProgram();
    ASSERT_TRUE(std::filesystem::remove(file));
    WriteText(file, "another");

    EXPECT_FALSE(Undo.Undo());
    EXPECT_EQ(ReadText(file), "another");
    ASSERT_TRUE(Undo.GetRefusal());
    const UndoRedoService::ReplayRefusal refusal = *Undo.GetRefusal();
    EXPECT_TRUE(Undo.ReplayAnyway(refusal)) << Undo.GetLastError();
    EXPECT_FALSE(std::filesystem::exists(file));
    EXPECT_TRUE(Undo.Redo()) << Undo.GetLastError();
    EXPECT_EQ(ReadText(file), "another");
}

// Create > Surface Shader makes a shader and its material in one step. The undo asks for both before it deletes one,
// and the redo brings both back.
TEST_F(AssetCreationTests, AnUndoOfACreateOfTwoFilesAsksForEachBeforeItDeletesOne)
{
    const std::vector<std::filesystem::path> files = CreateShaderWithMaterial();
    ASSERT_EQ(Undo.GetUndoCount(), 1u);
    EXPECT_TRUE(Undo.Undo()) << Undo.GetLastError();
    EXPECT_TRUE(Undo.Redo()) << Undo.GetLastError();
    for (const std::filesystem::path& file : files)
        WriteText(file, "edited");

    EXPECT_FALSE(Undo.Undo());
    ASSERT_TRUE(Undo.GetRefusal());
    const UndoRedoService::ReplayRefusal refusal = *Undo.GetRefusal();
    EXPECT_EQ(refusal.Text, "'NewSurface.glsl' and 'NewSurface.material' changed since this step made them. Undo would "
                            "delete them.");
    EXPECT_EQ(refusal.AnywayTooltip, "Deletes the files. Redo brings them back.");
    for (const std::filesystem::path& file : files)
        EXPECT_EQ(ReadText(file), "edited");

    EXPECT_TRUE(Undo.ReplayAnyway(refusal)) << Undo.GetLastError();
    for (const std::filesystem::path& file : files)
        EXPECT_FALSE(std::filesystem::exists(file)) << file;
    EXPECT_TRUE(Undo.Redo()) << Undo.GetLastError();
    for (const std::filesystem::path& file : files)
        EXPECT_EQ(ReadText(file), "edited");
}

// Another program has one of the two files open, and only Windows does not delete it then. The other one comes back,
// and the next undo deletes both.
TEST_F(AssetCreationTests, AnUndoOfACreateThatCannotDeleteOneOfTwoFilesDeletesNone)
{
#ifndef _WIN32
    GTEST_SKIP() << "only Windows keeps a file that another program has open";
#else
    const std::vector<std::filesystem::path> files = CreateShaderWithMaterial();
    for (const std::filesystem::path& open : files)
    {
        SCOPED_TRACE(open.string());
        {
            const std::ifstream held(open, std::ios::binary);
            ASSERT_TRUE(held.is_open());
            EXPECT_FALSE(Undo.Undo());
        }
        for (const std::filesystem::path& file : files)
            EXPECT_TRUE(std::filesystem::exists(file)) << file;
        EXPECT_EQ(Undo.GetUndoCount(), 1u);
    }
    EXPECT_TRUE(Undo.Undo()) << Undo.GetLastError();
    for (const std::filesystem::path& file : files)
        EXPECT_FALSE(std::filesystem::exists(file)) << file;
#endif
}

// Another file takes the name while the create is undone. The redo does not write over it and says so; when the name is
// free again, the next redo brings the first file back.
TEST_F(AssetCreationTests, ARedoOfACreateKeepsAnotherFileAtThePath)
{
    const std::filesystem::path file = CreateProgram();
    WriteText(file, "edited");
    EXPECT_FALSE(Undo.Undo());
    ASSERT_TRUE(Undo.GetRefusal());
    const UndoRedoService::ReplayRefusal refusal = *Undo.GetRefusal();
    ASSERT_TRUE(Undo.ReplayAnyway(refusal)) << Undo.GetLastError();
    WriteText(file, "another");

    Undo.Redo();
    EXPECT_EQ(ReadText(file), "another");
    EXPECT_EQ(Undo.GetRedoCount(), 1u) << "the history shows the create as done";
    EXPECT_NE(TestStubs::LastSceneViewNotice().find("The redo cannot put \"NewProgram.scribe\" back"),
              std::string::npos)
        << TestStubs::LastSceneViewNotice();

    ASSERT_TRUE(std::filesystem::remove(file));
    Undo.Redo();
    EXPECT_EQ(ReadText(file), "edited");
}

// The system does not delete the file: on Windows another program holds it, elsewhere its folder is not writable. The
// create stays done and the notice says what to do, so the next undo deletes the file.
TEST_F(AssetCreationTests, AnUndoOfACreateThatCannotDeleteTheFileIsRefused)
{
    const std::filesystem::path file = CreateProgram();
    {
        const std::ifstream held(file, std::ios::binary);
        const ScopedNewFilesDenied denied(Directory.Path());
        ASSERT_TRUE(held.is_open() && denied.IsDenied());
        Undo.Undo();
    }
    ASSERT_TRUE(std::filesystem::exists(file));
    EXPECT_EQ(Undo.GetUndoCount(), 1u) << "the history shows the create as undone";
    EXPECT_NE(TestStubs::LastSceneViewNotice().find("\"NewProgram.scribe\" was not deleted"), std::string::npos)
        << TestStubs::LastSceneViewNotice();

    Undo.Undo();
    EXPECT_FALSE(std::filesystem::exists(file));
}

// The user deleted the new file outside the editor. The undo has nothing to keep and the history goes on; the redo
// makes no file.
TEST_F(AssetCreationTests, AnUndoOfACreateWhoseFileIsGoneGoesOn)
{
    const std::filesystem::path file = CreateProgram();
    ASSERT_TRUE(std::filesystem::remove(file));
    Undo.Undo();
    EXPECT_EQ(Undo.GetUndoCount(), 0u);
    Undo.Redo();
    EXPECT_EQ(Undo.GetRedoCount(), 0u);
    EXPECT_FALSE(std::filesystem::exists(file));
}

// Play Mode's Apply runs the steps of the session again. The create leaves the file as the user edited it.
TEST_F(AssetCreationTests, ACreateThatRunsAgainKeepsTheFile)
{
    const std::filesystem::path file = CreateProgram();
    WriteText(file, "edited");
    Undo.Execute(std::make_unique<CreateAssetFileCommand>("Create Program", file, nullptr));
    EXPECT_EQ(ReadText(file), "edited");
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

// A Redo of a create into a folder that now refuses new files brings nothing back and is refused: the create stays
// undone and the history says why.
TEST_F(AssetCreationTests, ARedoThatCannotBringTheFileBackLeavesTheCreateUndone)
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

// A drag that moves or copies a file named with a CJK letter and four Hebrew letters, which no single-byte Windows
// code page holds together, into a folder that holds that name: the destination is the name with " (1)". Through the
// code page, the numbered name throws.
TEST_F(AssetCreationTests, ANumberedPathKeepsANameOutsideTheCodePage)
{
    const std::string stem = "\xE4\xB8\xAD\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D";
    const std::filesystem::path fileName = PathFromUtf8(stem + ".css");
    std::ofstream(Directory.Path() / fileName, std::ios::binary) << "{}";

    EXPECT_EQ(MakeNumberedFilePath(Directory.Path(), fileName),
              (Directory.Path() / PathFromUtf8(stem + " (1).css")).lexically_normal());
}

// A picture from a camera card is a year old and read-only. Its copy, also in a folder, is a new file that a save can
// replace; the source stays as it is.
TEST_F(AssetCreationTests, ACopiedAssetHasTheDateOfNowAndCanBeWritten)
{
    using std::filesystem::perms;
    const std::filesystem::path folder = Directory.Path() / "Card";
    const std::filesystem::path source = folder / "bark.png";
    std::filesystem::create_directory(folder);
    std::ofstream(source) << "bark";
    const auto now = std::filesystem::file_time_type::clock::now();
    const auto lastYear = now - std::chrono::hours(365 * 24);
    std::filesystem::last_write_time(source, lastYear);
    std::filesystem::permissions(source, perms::owner_write | perms::group_write | perms::others_write,
                                 std::filesystem::perm_options::remove);

    ASSERT_TRUE(CopyAsNewAsset(source, Directory.Path() / "bark.png"));
    ASSERT_TRUE(CopyAsNewAsset(folder, Directory.Path() / "Bark"));

    for (const std::filesystem::path& copy : {Directory.Path() / "bark.png", Directory.Path() / "Bark" / "bark.png"})
    {
        SCOPED_TRACE(PathToUtf8(copy));
        EXPECT_GT(std::filesystem::last_write_time(copy), now - std::chrono::hours(1));
        EXPECT_NE(std::filesystem::status(copy).permissions() & perms::owner_write, perms::none);
    }
    EXPECT_LT(std::filesystem::last_write_time(source), now - std::chrono::hours(1));
    EXPECT_EQ(std::filesystem::status(source).permissions() & perms::owner_write, perms::none);
    std::filesystem::permissions(source, perms::owner_write, std::filesystem::perm_options::add);
}

// A drag into a folder that has a file of that name, which is almost as long as the system allows: each numbered name
// is too long. The path is one that no file has, so the write fails and the file that is there stays. Only macOS and
// Linux can fail this test.
TEST_F(AssetCreationTests, ANumberedPathOfALongNameIsNotTheFileThatIsThere)
{
    const std::filesystem::path fileName = std::string(249, 'a') + ".png";
    const std::filesystem::path file = Directory.Path() / fileName;
    std::ofstream(FileSystem::ExtendedLengthPath(file), std::ios::binary) << "the user's";
    ASSERT_TRUE(FileSystem::IsNameTaken(file));

    const std::filesystem::path numbered = MakeNumberedFilePath(Directory.Path(), fileName);

    EXPECT_FALSE(numbered.empty()) << "each name that is too long counts as taken";
    EXPECT_FALSE(FileSystem::IsNameTaken(numbered)) << PathToUtf8(numbered) << " is a file of the user";
    std::filesystem::remove(FileSystem::ExtendedLengthPath(file));
}

// A link whose target is gone keeps its name: a move of another item there gets a number and does not replace it.
TEST_F(AssetCreationTests, ANumberedPathDoesNotTakeTheNameOfALinkWhoseTargetIsGone)
{
    ASSERT_TRUE(TestUtils::MakeFolderLink(Directory.Path() / "Shared", Directory.Path() / "Gone"));

    EXPECT_EQ(MakeNumberedFilePath(Directory.Path(), "Shared"), (Directory.Path() / "Shared (1)").lexically_normal());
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
