// The classification of the program that a Windows start of the Platform module runs. The tests call the
// classification only: nothing starts, and every file is a plain file in the test's own temporary folder.

#include <gtest/gtest.h>

#if defined(_WIN32)
#include "Program/ProgramLaunch_Win32.h"
#include "Platform/Process.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

using GameEngine::Platform::ClassifyGivenProgram;
using GameEngine::Platform::GivenProgramKind;
using GameEngine::Platform::ProgramToLaunch;

namespace
{
// Made-up names that no installed program has.
constexpr const char* kStandInStem = "ge-launch-stand-in-4c7e";

std::filesystem::path WriteFile(const std::filesystem::path& file)
{
    std::ofstream(file, std::ios::binary) << "not a real program";
    return file;
}

// A directory link in the test's temporary folder, removed by itself before its folder goes.
class ScopedDirectoryLink
{
public:
    ScopedDirectoryLink(const std::filesystem::path& target, const std::filesystem::path& link) : m_Link(link)
    {
        std::filesystem::create_directory_symlink(target, link, m_Error);
    }
    ~ScopedDirectoryLink()
    {
        std::error_code error;
        if (!m_Error)
            std::filesystem::remove(m_Link, error);
    }
    ScopedDirectoryLink(const ScopedDirectoryLink&) = delete;
    ScopedDirectoryLink& operator=(const ScopedDirectoryLink&) = delete;

    const std::error_code& Error() const { return m_Error; }

private:
    std::filesystem::path m_Link;
    std::error_code m_Error;
};
} // namespace

TEST(ProgramLaunch, AFullPathStartsTheNativeProgramThatTheSearchFindsByItsFoundPath)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("program launch native"));
    const std::filesystem::path native = WriteFile(directory.Path() / (std::string(kStandInStem) + ".exe"));

    EXPECT_EQ(ProgramToLaunch(native), native);
    EXPECT_EQ(ProgramToLaunch(directory.Path() / kStandInStem), native);
}

TEST(ProgramLaunch, AFullPathThatTheSearchDoesNotFindAsANativeProgramStartsNothing)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("program launch other kinds"));
    const std::filesystem::path script = WriteFile(directory.Path() / "ge-export-stand-in-4c7e.cmd");
    const std::filesystem::path other = WriteFile(directory.Path() / (std::string(kStandInStem) + ".txt"));

    EXPECT_EQ(ProgramToLaunch(script), std::filesystem::path());
    EXPECT_EQ(ProgramToLaunch(other), std::filesystem::path());
}

// The stream suffix is only text in the path: the test creates no stream.
TEST(ProgramLaunch, AFullPathStartsOnlyTheFileThatItNames)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("program launch named file"));
    const std::filesystem::path document = WriteFile(directory.Path() / (std::string(kStandInStem) + ".txt"));
    WriteFile(directory.Path() / (std::string(kStandInStem) + ".txt.exe"));
    const std::filesystem::path native = WriteFile(directory.Path() / (std::string(kStandInStem) + ".exe"));

    EXPECT_EQ(ProgramToLaunch(document), std::filesystem::path());
    EXPECT_EQ(ProgramToLaunch(directory.Path() / (std::string(kStandInStem) + ".exe:4c7e")), std::filesystem::path());
    EXPECT_EQ(ProgramToLaunch(native), native);
}

// A folder of app execution aliases is named WindowsApps; its name makes no script or folder in it an alias.
TEST(ProgramLaunch, AScriptOrAFolderInAFolderOfAliasesStartsNothing)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("program launch alias folder"));
    const std::filesystem::path aliases = directory.Path() / "Microsoft" / "WindowsApps";
    std::filesystem::create_directories(aliases);
    const std::filesystem::path script = WriteFile(aliases / "ge-export-stand-in-4c7e.cmd");
    const std::filesystem::path folder = aliases / (std::string(kStandInStem) + ".exe");
    std::filesystem::create_directory(folder);

    EXPECT_EQ(ProgramToLaunch(script), std::filesystem::path());
    EXPECT_EQ(ProgramToLaunch(folder), std::filesystem::path());
}

// Each name is only text in the path: the test creates no stream and no file whose name ends in a dot or a space.
TEST(ProgramLaunch, ANameThatIsNotInItsPlainFormStartsNothing)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("program launch plain form"));
    WriteFile(directory.Path() / (std::string(kStandInStem) + ".exe"));

    EXPECT_EQ(ProgramToLaunch(directory.Path() / (std::string(kStandInStem) + ":4c7e")), std::filesystem::path());
    EXPECT_EQ(ProgramToLaunch(directory.Path() / (std::string(kStandInStem) + ".exe.")), std::filesystem::path());
    EXPECT_EQ(ProgramToLaunch(directory.Path() / (std::string(kStandInStem) + ".exe ")), std::filesystem::path());
    EXPECT_EQ(ProgramToLaunch(std::string(kStandInStem) + ".exe."), std::filesystem::path());
}

// A link is not an alias, though the library reads it as no folder.
TEST(ProgramLaunch, ALinkInAFolderOfAliasesStartsNothing)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("program launch alias link"));
    const std::filesystem::path aliases = directory.Path() / "Microsoft" / "WindowsApps";
    const std::filesystem::path target = directory.Path() / "target";
    std::filesystem::create_directories(aliases);
    std::filesystem::create_directory(target);
    const std::filesystem::path linkPath = aliases / (std::string(kStandInStem) + ".exe");
    const ScopedDirectoryLink link(target, linkPath);
    if (link.Error())
        GTEST_SKIP() << "this process may not make a symbolic link (developer mode off, no privilege): "
                     << link.Error().message();

    EXPECT_EQ(ProgramToLaunch(linkPath), std::filesystem::path());
}

// The file that FindPrograms finds is given back only for the three kinds of program; the stream form is only text.
TEST(ProgramLaunch, ClassifyGivenProgramGivesTheKindOfTheFileThatAFullPathNames)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("program launch given kinds"));
    const std::filesystem::path native = WriteFile(directory.Path() / (std::string(kStandInStem) + ".exe"));
    const std::filesystem::path script = WriteFile(directory.Path() / "ge-export-stand-in-4c7e.cmd");
    const std::filesystem::path other = WriteFile(directory.Path() / (std::string(kStandInStem) + ".txt"));
    const std::filesystem::path aliases = directory.Path() / "Microsoft" / "WindowsApps";
    std::filesystem::create_directories(aliases);
    const std::filesystem::path alias = WriteFile(aliases / (std::string(kStandInStem) + ".exe"));

    EXPECT_EQ(ClassifyGivenProgram(native).Kind, GivenProgramKind::Executable);
    EXPECT_EQ(ClassifyGivenProgram(directory.Path() / kStandInStem).Path, native);
    EXPECT_EQ(ClassifyGivenProgram(alias).Kind, GivenProgramKind::AppExecutionAlias);
    EXPECT_EQ(ClassifyGivenProgram(alias).Path, alias);
    EXPECT_EQ(ClassifyGivenProgram(script).Kind, GivenProgramKind::CommandScript);
    EXPECT_EQ(ClassifyGivenProgram(script).Path, script);
    EXPECT_EQ(ClassifyGivenProgram(other).Kind, GivenProgramKind::OtherFile);
    EXPECT_EQ(ClassifyGivenProgram(other).Path, std::filesystem::path());
    EXPECT_EQ(ClassifyGivenProgram(directory.Path() / "ge-no-such-program-4c7e.exe").Kind, GivenProgramKind::NoFile);
    EXPECT_EQ(ClassifyGivenProgram(directory.Path() / (std::string(kStandInStem) + ".exe:4c7e")).Kind,
              GivenProgramKind::NotPlainName);
    EXPECT_EQ(ClassifyGivenProgram(std::filesystem::path("tools") / native.filename()).Kind,
              GivenProgramKind::RelativePath);
    EXPECT_EQ(ClassifyGivenProgram(native.filename()).Kind, GivenProgramKind::RelativePath);
    EXPECT_EQ(ClassifyGivenProgram(std::filesystem::path(L"C:") / native.filename()).Kind,
              GivenProgramKind::RelativePath);
    EXPECT_EQ(ClassifyGivenProgram(std::filesystem::path(L"\\") / native.filename()).Kind,
              GivenProgramKind::RelativePath);
}

// Reads the file manager's program that the module starts; it writes no file.
TEST(ProgramLaunch, WindowsFolderProgramIsTheFullPathOfTheFileManager)
{
    const std::filesystem::path program = GameEngine::Platform::WindowsFolderProgram(L"explorer.exe");
    EXPECT_TRUE(program.is_absolute()) << GameEngine::PathToUtf8(program);
    EXPECT_EQ(program.filename(), std::filesystem::path(L"explorer.exe"));
    EXPECT_TRUE(std::filesystem::is_regular_file(program)) << GameEngine::PathToUtf8(program);
}

// Reads the command processor's program that the shell start runs; it writes no file.
TEST(ProgramLaunch, SystemFolderProgramIsTheFullPathOfTheCommandProcessor)
{
    const std::filesystem::path program = GameEngine::Platform::SystemFolderProgram(L"cmd.exe");
    EXPECT_TRUE(program.is_absolute()) << GameEngine::PathToUtf8(program);
    EXPECT_EQ(program.filename(), std::filesystem::path(L"cmd.exe"));
    EXPECT_TRUE(std::filesystem::is_regular_file(program)) << GameEngine::PathToUtf8(program);
    std::error_code error;
    EXPECT_TRUE(std::filesystem::equivalent(program.parent_path(),
                                            GameEngine::Platform::WindowsFolderProgram(L"System32"), error))
        << GameEngine::PathToUtf8(program);
}
#endif
