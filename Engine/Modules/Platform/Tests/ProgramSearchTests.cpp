#include <gtest/gtest.h>

#include "CaseSensitiveVolume.h"
#include "Platform/Process.h"
#include "ScopedCurrentPath.h"
#include "TestEnvVar.h"
#include "Types/PathUtils.h"

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

using GameEngine::PathFromUtf8;
using GameEngine::Platform::FindNativeProgramOnPath;
using GameEngine::Platform::FindPrograms;
using GameEngine::Platform::FoundProgram;
using GameEngine::Platform::FoundProgramKind;
using GameEngine::Platform::PathFolders;

namespace
{
#if defined(_WIN32)
constexpr const char* kProgramFile = "tool.exe";
constexpr const char* kStandInFile = "ge-stand-in-4c7e.exe";
#else
constexpr const char* kProgramFile = "tool";
constexpr const char* kStandInFile = "ge-stand-in-4c7e";
#endif

// A folder tree of the test's own under the temp folder, removed at the end.
class ScratchFolder
{
public:
    explicit ScratchFolder(const char* name) : m_Root(std::filesystem::temp_directory_path() / name)
    {
        std::filesystem::remove_all(m_Root);
        std::filesystem::create_directories(m_Root);
    }
    ~ScratchFolder()
    {
        std::error_code error;
        std::filesystem::remove_all(m_Root, error);
    }

    // Creates `relative` under the root as a file the search may report; an execute bit on POSIX.
    std::filesystem::path File(const std::filesystem::path& relative, bool executable = true) const
    {
        const std::filesystem::path file = m_Root / relative;
        std::filesystem::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << "not a real program";
#if !defined(_WIN32)
        using std::filesystem::perms;
        std::filesystem::permissions(file, executable ? perms::owner_all : (perms::owner_read | perms::owner_write));
#else
        (void)executable;
#endif
        return file;
    }

    std::filesystem::path Folder(const std::filesystem::path& relative) const
    {
        std::filesystem::create_directories(m_Root / relative);
        return m_Root / relative;
    }

    const std::filesystem::path& Root() const { return m_Root; }

private:
    std::filesystem::path m_Root;
};

std::vector<std::filesystem::path> Paths(const std::vector<FoundProgram>& found)
{
    std::vector<std::filesystem::path> paths;
    for (const FoundProgram& program : found)
        paths.push_back(program.Path);
    return paths;
}

#if defined(_WIN32)
// The folders as generic UTF-8 text, so that a failed comparison prints a folder name outside the code page.
std::vector<std::string> Utf8Folders(const std::vector<std::filesystem::path>& folders)
{
    std::vector<std::string> names;
    for (const std::filesystem::path& folder : folders)
        names.push_back(GameEngine::PathToUtf8(folder));
    return names;
}
#endif
} // namespace

TEST(ProgramSearch, ListsEveryMatchInFolderOrder)
{
    const ScratchFolder scratch("ge-program-search-order");
    const std::filesystem::path second = scratch.File(std::filesystem::path("b") / kProgramFile);
    const std::filesystem::path first = scratch.File(std::filesystem::path("a") / kProgramFile);
    const std::filesystem::path empty = scratch.Folder("empty");
    const std::vector<std::filesystem::path> folders = {empty, first.parent_path(), second.parent_path()};

    const std::vector<FoundProgram> found = FindPrograms("tool", folders);

    EXPECT_EQ(Paths(found), (std::vector<std::filesystem::path>{first, second}));
    for (const FoundProgram& program : found)
        EXPECT_EQ(program.Kind, FoundProgramKind::Executable);
}

TEST(ProgramSearch, ListsAFileOnceWhenTwoEntriesReachIt)
{
    const ScratchFolder scratch("ge-program-search-once");
    const std::filesystem::path program = scratch.File(std::filesystem::path("bin") / kProgramFile);
    const std::filesystem::path folder = program.parent_path();
    std::vector<std::filesystem::path> folders = {folder, folder / "", scratch.Root() / "bin" / ".." / "bin"};
    // Where the file system ignores case, another spelling of the folder is the same folder: the program's identity
    // is its resolved path, which has the letter case on disk.
    const std::filesystem::path upperCaseFolder =
        PathFromUtf8(GameEngine::ToUpperAscii(GameEngine::PathToUtf8(folder)));
    std::error_code error;
    if (std::filesystem::exists(upperCaseFolder / kProgramFile, error))
        folders.push_back(upperCaseFolder);

    const std::vector<FoundProgram> found = FindPrograms("tool", folders);

    ASSERT_EQ(found.size(), 1u);
    EXPECT_EQ(found.front().Path, program);
}

// Two folders whose names differ only in letter case are two folders on a volume that keeps letter case
// (TestUtils::CaseSensitiveVolume): a program in each is two programs, so the search lists both.
TEST(ProgramSearch, ListsTheFilesOfTwoFoldersWhoseNamesDifferOnlyInLetterCaseOnAVolumeThatKeepsCase)
{
    const GameEngine::TestUtils::CaseSensitiveVolume volume;
    if (!volume.SkipReason().empty())
        GTEST_SKIP() << volume.SkipReason();
    std::vector<std::filesystem::path> programs;
    for (const char* folder : {"bin", "BIN"})
    {
        const std::filesystem::path program = volume.Root() / folder / kProgramFile;
        std::filesystem::create_directories(program.parent_path());
        std::ofstream(program, std::ios::binary) << "not a real program";
        std::filesystem::permissions(program, std::filesystem::perms::owner_all);
        programs.push_back(program);
    }

    const std::vector<std::filesystem::path> folders = {programs.front().parent_path(), programs.back().parent_path()};
    const std::vector<FoundProgram> found = FindPrograms("tool", folders);

    EXPECT_EQ(Paths(found), programs);
}

TEST(ProgramSearch, SkipsARelativeFolderThatTheCurrentFolderHolds)
{
    const ScratchFolder scratch("ge-program-search-relative");
    const std::filesystem::path program = scratch.File(std::filesystem::path("bin") / kProgramFile);
    const GameEngine::TestUtils::ScopedCurrentPath current(scratch.Root());
    ASSERT_TRUE(current.IsActive());
    ASSERT_TRUE(std::filesystem::exists(std::filesystem::path("bin") / kProgramFile));

    const std::vector<std::filesystem::path> folders = {"bin", "./bin", program.parent_path()};
    const std::vector<FoundProgram> found = FindPrograms("tool", folders);

    ASSERT_EQ(found.size(), 1u) << "only the absolute entry";
    EXPECT_EQ(found.front().Path, program);
}

// The search skips the copy in the current folder, which only the relative PATH entry "." names, and the copy in an
// earlier PATH folder that is no native program. The files hold text, and the search starts nothing.
TEST(ProgramSearch, TheNativeProgramOnPathIsNeverTheCurrentFolderCopyOrAScript)
{
    const ScratchFolder scratch("ge-program-search-native-on-path");
    scratch.File(std::filesystem::path("current") / kStandInFile);
#if defined(_WIN32)
    const std::filesystem::path script = scratch.File("scripts/ge-stand-in-4c7e.cmd");
    constexpr char kPathListSeparator = ';';
#else
    const std::filesystem::path script = scratch.File("scripts/ge-stand-in-4c7e", /*executable=*/false);
    constexpr char kPathListSeparator = ':';
#endif
    const std::filesystem::path native = scratch.File(std::filesystem::path("bin") / kStandInFile);
    const GameEngine::TestUtils::ScopedCurrentPath current(scratch.Root() / "current");
    ASSERT_TRUE(current.IsActive());
    const std::string path = std::string(".") + kPathListSeparator + GameEngine::PathToUtf8(script.parent_path()) +
                             kPathListSeparator + GameEngine::PathToUtf8(native.parent_path());
    const GameEngine::Testing::ScopedEnvVar pathVariable("PATH", path);

    EXPECT_EQ(FindNativeProgramOnPath("ge-stand-in-4c7e"), native);
}

TEST(ProgramSearch, FindsAProgramUnderAFolderNameWithSpacesAndNonAsciiLetters)
{
    const ScratchFolder scratch("ge-program-search-names");
    // "Outils de développement/工具": a space, a Latin letter with an accent and two CJK characters.
    const std::filesystem::path folder =
        scratch.Folder(PathFromUtf8("Outils de d\xC3\xA9veloppement/\xE5\xB7\xA5\xE5\x85\xB7"));
    const std::filesystem::path program = scratch.File(folder.lexically_relative(scratch.Root()) / kProgramFile);

    const std::vector<FoundProgram> found = FindPrograms("tool", std::vector{folder});

    ASSERT_EQ(found.size(), 1u);
    EXPECT_EQ(found.front().Path, program);
}

TEST(ProgramSearch, SkipsAFolderAndAFileThatCannotRun)
{
    const ScratchFolder scratch("ge-program-search-skips");
    const std::filesystem::path folder = scratch.Folder("bin");
    // A folder with the program's file name is not a program.
    scratch.Folder(std::filesystem::path("bin") / kProgramFile);
#if defined(_WIN32)
    // Without an extension Windows does not start a file.
    scratch.File(std::filesystem::path("bin") / "tool");
#else
    scratch.File(std::filesystem::path("other") / "tool", /*executable=*/false);
#endif

    const std::vector<std::filesystem::path> folders = {folder, scratch.Root() / "other"};
    EXPECT_TRUE(FindPrograms("tool", folders).empty());
}

#if defined(_WIN32)
TEST(ProgramSearch, NamesACommandScriptAndAnAppExecutionAliasForWhatTheyAre)
{
    const ScratchFolder scratch("ge-program-search-kinds");
    const std::filesystem::path script = scratch.File("npm/tool.cmd");
    const std::filesystem::path batch = scratch.File("npm/tool.bat");
    const std::filesystem::path native = scratch.File("npm/tool.exe");
    const std::filesystem::path alias = scratch.File("Microsoft/WindowsApps/tool.exe");
    const std::filesystem::path aliasFolderScript = scratch.File("Microsoft/WindowsApps/tool.cmd");
    const std::vector<std::filesystem::path> folders = {script.parent_path(), alias.parent_path()};

    const std::vector<FoundProgram> found = FindPrograms("tool", folders);

    ASSERT_EQ(found.size(), 5u);
    EXPECT_EQ(found[0].Path, native);
    EXPECT_EQ(found[0].Kind, FoundProgramKind::Executable);
    EXPECT_EQ(found[1].Path, script);
    EXPECT_EQ(found[1].Kind, FoundProgramKind::CommandScript);
    EXPECT_EQ(found[2].Path, batch);
    EXPECT_EQ(found[2].Kind, FoundProgramKind::CommandScript);
    EXPECT_EQ(found[3].Path, alias);
    EXPECT_EQ(found[3].Kind, FoundProgramKind::AppExecutionAlias);
    // A folder of aliases makes no command script an alias.
    EXPECT_EQ(found[4].Path, aliasFolderScript);
    EXPECT_EQ(found[4].Kind, FoundProgramKind::CommandScript);
}

TEST(ProgramSearch, FindsANameTypedWithItsExtensionInAnyCaseAndOnlyThatKind)
{
    const ScratchFolder scratch("ge-program-search-typed-extension");
    const std::filesystem::path native = scratch.File("bin/tool.exe");
    const std::filesystem::path script = scratch.File("bin/tool.cmd");
    const std::vector<std::filesystem::path> folders = {native.parent_path()};

    const std::vector<FoundProgram> typedNative = FindPrograms("tool.EXE", folders);
    ASSERT_EQ(typedNative.size(), 1u);
    EXPECT_EQ(typedNative[0].Path, native);
    EXPECT_EQ(typedNative[0].Kind, FoundProgramKind::Executable);

    const std::vector<FoundProgram> typedScript = FindPrograms("tool.cmd", folders);
    ASSERT_EQ(typedScript.size(), 1u);
    EXPECT_EQ(typedScript[0].Path, script);
    EXPECT_EQ(typedScript[0].Kind, FoundProgramKind::CommandScript);
}

TEST(ProgramSearch, PathFoldersReadsPathInOrderWithoutEmptyEntriesOrQuotes)
{
    const GameEngine::Testing::ScopedEnvVar path("PATH", "C:\\Fake One;;\"C:\\Fake;Two\";C:\\\xE5\xB7\xA5\xE5\x85\xB7\\");
    EXPECT_EQ(PathFolders({}), (std::vector<std::filesystem::path>{L"C:\\Fake One", L"C:\\Fake;Two", L"C:\\\x5DE5\x5177\\"}));
}

// A child's PATH is the last edit of PATH, whatever the case of its name; a removal leaves no folders.
TEST(ProgramSearch, PathFoldersOfAChildReadTheLastEditOfPath)
{
    using GameEngine::Platform::EnvironmentEdit;
    const GameEngine::Testing::ScopedEnvVar path("PATH", "C:\\Process");
    const std::vector<EnvironmentEdit> replaced = {
        {"PATH", "C:\\First"}, {"Path", "C:\\Second;C:\\\xE5\xB7\xA5\xE5\x85\xB7"}, {"OTHER", "C:\\Other"}};
    EXPECT_EQ(Utf8Folders(PathFolders(replaced)), (std::vector<std::string>{"C:/Second", "C:/\xE5\xB7\xA5\xE5\x85\xB7"}));
    EXPECT_EQ(Utf8Folders(PathFolders(std::vector<EnvironmentEdit>{{"path", std::nullopt}})), std::vector<std::string>{});
    EXPECT_EQ(Utf8Folders(PathFolders(std::vector<EnvironmentEdit>{{"OTHER", "C:\\Other"}})),
              std::vector<std::string>{"C:/Process"});
}
#else
TEST(ProgramSearch, PathFoldersReadsPathInOrderWithoutEmptyEntries)
{
    const GameEngine::Testing::ScopedEnvVar path("PATH", "/fake/one::/fake/two/");
    EXPECT_EQ(PathFolders({}), (std::vector<std::filesystem::path>{"/fake/one", "/fake/two/"}));
}

// A child's PATH is the last edit of PATH; a name in another case is another variable; a removal leaves no folders.
TEST(ProgramSearch, PathFoldersOfAChildReadTheLastEditOfPath)
{
    using GameEngine::Platform::EnvironmentEdit;
    const GameEngine::Testing::ScopedEnvVar path("PATH", "/process");
    const std::vector<EnvironmentEdit> replaced = {{"PATH", "/first"}, {"PATH", "/second:/third"}, {"Path", "/other"}};
    EXPECT_EQ(PathFolders(replaced), (std::vector<std::filesystem::path>{"/second", "/third"}));
    EXPECT_EQ(PathFolders(std::vector<EnvironmentEdit>{{"PATH", std::nullopt}}), std::vector<std::filesystem::path>{});
    EXPECT_EQ(PathFolders(std::vector<EnvironmentEdit>{{"Path", "/other"}}), std::vector<std::filesystem::path>{"/process"});
}
#endif
