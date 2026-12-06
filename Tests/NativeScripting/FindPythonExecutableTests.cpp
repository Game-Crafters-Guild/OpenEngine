// The Python interpreter that engine tools start: GE_PYTHON first, then PATH, and never a
// Windows app execution alias, which opens the Microsoft Store instead of Python.

#include "Engine/Build/CancellableShellProcess.h"

#include "TestEnvVar.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

using namespace GameEngine;

namespace
{

#if defined(_WIN32)
constexpr const char* kPythonFileName = "python.exe";
constexpr char kPathSeparator = ';';
#else
constexpr const char* kPythonFileName = "python3";
constexpr char kPathSeparator = ':';
#endif

// The stub has the execute bit on POSIX, so the PATH search takes it as a program.
std::filesystem::path WriteStubPython(const std::filesystem::path& folder)
{
    std::filesystem::create_directories(folder);
    const std::filesystem::path file = folder / kPythonFileName;
    std::ofstream(file).put('\n');
#if !defined(_WIN32)
    std::filesystem::permissions(file, std::filesystem::perms::owner_all);
#endif
    return file;
}

} // namespace

TEST(FindPythonExecutable, GePythonIsChosenBeforePath)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("FindPythonOverride"));
    WriteStubPython(root.Path() / "OnPath");
    const std::filesystem::path chosen = WriteStubPython(root.Path() / "Chosen");
    Testing::ScopedEnvVar path("PATH", PathToUtf8(root.Path() / "OnPath"));
    Testing::ScopedEnvVar configured("GE_PYTHON", PathToUtf8(chosen));

    EXPECT_EQ(FindPythonExecutable().Executable, chosen);
}

// A relative value names a file of the current folder, the root of the open project. The test makes no file.
TEST(FindPythonExecutable, ARelativeGePythonIsAnErrorThatStatesTheFix)
{
    const std::string relative = "ge-python-stand-in-4c7e/interpreter-4c7e";
    Testing::ScopedEnvVar configured("GE_PYTHON", relative);

    const PythonExecutableSearch search = FindPythonExecutable();
    EXPECT_TRUE(search.Executable.empty()) << "a relative GE_PYTHON came back as the interpreter: " << search.Executable;
    EXPECT_EQ(search.Error, "GE_PYTHON names " + relative +
                                ", which is a relative path: set it to the full path of the interpreter, or unset it.");
}

TEST(FindPythonExecutable, AWindowsAppsFolderOnPathIsSkipped)
{
#if !defined(_WIN32)
    GTEST_SKIP() << "only Windows has app execution aliases";
#endif
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("FindPythonAlias"));
    // The alias folder comes first on PATH, as it does on a Windows host with the Store aliases on.
    // Its name is in lower case: Windows paths ignore case, so the skip must ignore it too.
    const std::filesystem::path aliasFolder = root.Path() / "windowsapps";
    WriteStubPython(aliasFolder);
    const std::filesystem::path installed = WriteStubPython(root.Path() / "Python");
    const std::string path = PathToUtf8(aliasFolder) + kPathSeparator + PathToUtf8(root.Path() / "Python");
    Testing::ScopedEnvVar pathVariable("PATH", path);
    Testing::ScopedEnvVar noOverride("GE_PYTHON", "");

    EXPECT_EQ(FindPythonExecutable().Executable, installed);
}

TEST(FindPythonExecutable, AGePythonThatIsNotAFileIsAnErrorAndPathIsNotSearched)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("FindPythonMissing"));
    WriteStubPython(root.Path() / "OnPath");
    const std::filesystem::path missing = root.Path() / "Missing" / kPythonFileName;
    Testing::ScopedEnvVar path("PATH", PathToUtf8(root.Path() / "OnPath"));
    Testing::ScopedEnvVar configured("GE_PYTHON", PathToUtf8(missing));

    const PythonExecutableSearch search = FindPythonExecutable();
    EXPECT_TRUE(search.Executable.empty()) << "a GE_PYTHON that is not a file fell back to PATH: " << search.Executable;
    EXPECT_EQ(search.Error, "GE_PYTHON names " + PathToUtf8(missing) + ", which is not a file: correct it or unset it.");
}

TEST(FindPythonExecutable, AGePythonThatNamesAFolderIsAnError)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("FindPythonFolder"));
    const std::filesystem::path folder = WriteStubPython(root.Path() / "Python").parent_path();
    Testing::ScopedEnvVar configured("GE_PYTHON", PathToUtf8(folder));

    const PythonExecutableSearch search = FindPythonExecutable();
    EXPECT_TRUE(search.Executable.empty()) << "a GE_PYTHON folder came back as the interpreter: " << search.Executable;
    EXPECT_NE(search.Error.find("which is not a file"), std::string::npos) << search.Error;
}
