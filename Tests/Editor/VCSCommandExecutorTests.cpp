// VCSCommandExecutor's argument-vector Execute runs the VCS binary with no shell
// in between, so a commit message or path reaches the child as one argv entry
// and shell syntax inside it stays literal text, and its environment overrides
// reach the child on top of the inherited environment. The ArgvEcho and
// EnvEcho fixtures report what arrived; DetachedStartProbe shows which program started.

#include "VCSIntegration/VCSCommandExecutor.h"

#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Platform/Shell.h"
#include "Types/PathUtils.h"

#include "../ScopedCurrentPath.h"
#include "../TestEnvVar.h"
#include "../TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

namespace GameEngine
{
namespace
{

#if defined(_WIN32)
constexpr const char* kExecutableSuffix = ".exe";
#else
constexpr const char* kExecutableSuffix = "";
#endif

// Anchored to this executable, never to the working directory: the fixtures
// are staged beside the test binary.
std::filesystem::path FixturePath(const std::string& name)
{
    const std::filesystem::path self = Platform::GetExecutablePath();
    if (self.empty())
        return {};
    return self.parent_path() / (name + kExecutableSuffix);
}

std::filesystem::path ArgvEchoPath()
{
    return FixturePath("ArgvEcho");
}

std::filesystem::path EnvEchoPath()
{
    return FixturePath("EnvEcho");
}

std::string WithoutCarriageReturns(std::string text)
{
    text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
    return text;
}

#if defined(_WIN32)
// A made-up program name that no installed tool has: the tests copy the DetachedStartProbe fixture under it. Each
// copy writes its mark file beside itself and exits, so the folder of the mark shows which copy ran.
constexpr const char* kStandInFile = "ge-vcs-stand-in-4c7e.exe";
constexpr const char* kMarkFile = "detached-start-mark.txt";
// The variable that makes the system skip the current folder for a bare name. The tests remove it, as in an Editor that
// a user starts.
constexpr const char* kSkipCurrentFolderVariable = "NoDefaultCurrentDirectoryInExePath";
// The words of the fix that each refused start states.
constexpr const char* kFixWords = "version control settings";
// A line of the test's own that shows the log capture works before a count is read from it.
constexpr const char* kLiveProbe = "VCSCommandExecutorTests: the capture is live";

std::filesystem::path CopyStartProbe(const std::filesystem::path& folder)
{
    std::filesystem::create_directories(folder);
    const std::filesystem::path copy = folder / kStandInFile;
    std::filesystem::copy_file(FixturePath("DetachedStartProbe"), copy);
    return copy;
}

bool HasMark(const std::filesystem::path& folder)
{
    std::error_code error;
    return std::filesystem::is_regular_file(folder / kMarkFile, error);
}
#endif

} // namespace

TEST(VCSCommandExecutorTests, ArgumentsReachTheChildVerbatim)
{
    const std::filesystem::path echo = ArgvEchoPath();
    ASSERT_FALSE(echo.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(echo)) << echo.string();

    // A multi-word commit message, a path with a space, an empty argument,
    // embedded quotes, a trailing backslash, and shell syntax that a
    // /bin/sh -c line would split, expand or run.
    const std::vector<std::string> arguments = {
        "commit", "-m", "Fix the bug", "Assets/My Scene.scene", "", "say \"hi\"", "it's",
        "dir name\\", "$(echo injected)", "`echo injected`", "a;b", "x|y", "$HOME",
    };
    const VCSCommandExecutor::Result result =
        VCSCommandExecutor::Execute(echo, echo.parent_path(), arguments, true);

    std::string expected;
    for (const std::string& argument : arguments)
        expected += "[" + argument + "]\n";

    // The Windows CRT writes stdout in text mode, so the child's \n reaches the
    // pipe as \r\n; the argument text itself carries no carriage returns.
    const std::string actual = WithoutCarriageReturns(result.output);
    EXPECT_EQ(actual, expected) << result.error;
    // Callers branch on success, so a captured run must report the child's exit.
    EXPECT_EQ(result.exitCode, 0);
    EXPECT_TRUE(result.success);
}

// Each form that the quoting treats apart: white space, quotes, runs of backslashes before a quote and at the end,
// backslashes with nothing to quote, and the empty argument.
TEST(VCSCommandExecutorTests, ArgumentsWithBackslashesQuotesAndWhiteSpaceReachTheChildAsWritten)
{
    const std::filesystem::path echo = ArgvEchoPath();
    ASSERT_FALSE(echo.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(echo)) << echo.string();

    const std::vector<std::string> arguments = {
        "plain",           "inner\\back\\slashes", "trail\\",          "with space",
        "tab\there",       "new\nline",            "vertical\vtab",    "folder name\\",
        "folder name\\\\", "one\\\"quote",         "two\\\\\"quote",   "three\\\\\\\"quote",
        "\"",              "",
    };
    const VCSCommandExecutor::Result result =
        VCSCommandExecutor::Execute(echo, echo.parent_path(), arguments, true);

    std::string expected;
    for (const std::string& argument : arguments)
        expected += "[" + argument + "]\n";
    EXPECT_EQ(WithoutCarriageReturns(result.output), expected) << result.error;
    EXPECT_TRUE(result.success) << result.error;
}

TEST(VCSCommandExecutorTests, OutputWrittenJustBeforeExitIsCaptured)
{
    const std::filesystem::path echo = ArgvEchoPath();
    ASSERT_FALSE(echo.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(echo)) << echo.string();

    // About 26 KB of output: several pipe reads' worth, written in one burst
    // before the child exits, and still under the Windows command-line limit.
    constexpr size_t kArgumentCount = 200;
    constexpr size_t kArgumentLength = 128;
    std::vector<std::string> arguments;
    std::string expected;
    for (size_t i = 0; i < kArgumentCount; ++i)
    {
        std::string argument = std::to_string(i);
        argument.resize(kArgumentLength, 'x');
        expected += "[" + argument + "]\n";
        arguments.push_back(std::move(argument));
    }

    const VCSCommandExecutor::Result result =
        VCSCommandExecutor::Execute(echo, echo.parent_path(), arguments, true);

    const std::string actual = WithoutCarriageReturns(result.output);
    EXPECT_EQ(actual.size(), expected.size());
    EXPECT_EQ(actual, expected) << result.error;
}

TEST(VCSCommandExecutorTests, EnvironmentOverridesReachTheChild)
{
    const std::filesystem::path echo = EnvEchoPath();
    ASSERT_FALSE(echo.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(echo)) << echo.string();

    // Shell syntax in the value stays literal: no shell expands it.
    const VCSCommandExecutor::Environment environment = {{"GE_VCS_TEST_TOKEN", "a b $HOME `x`"}};
    const std::vector<std::string> variables = {"GE_VCS_TEST_TOKEN", "PATH"};
    const VCSCommandExecutor::Result result =
        VCSCommandExecutor::Execute(echo, echo.parent_path(), variables, true, environment);

    const std::string output = WithoutCarriageReturns(result.output);
    EXPECT_NE(output.find("[GE_VCS_TEST_TOKEN=a b $HOME `x`]\n"), std::string::npos) << output;
    // The override adds to the inherited environment instead of replacing it.
    EXPECT_EQ(output.find("[PATH unset]"), std::string::npos) << output;
    EXPECT_TRUE(result.success) << result.error;
}

TEST(VCSCommandExecutorTests, NoOverridesLeaveTheInheritedEnvironment)
{
    const std::filesystem::path echo = EnvEchoPath();
    ASSERT_FALSE(echo.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(echo)) << echo.string();

    const std::vector<std::string> variables = {"GE_VCS_TEST_TOKEN", "PATH"};
    const VCSCommandExecutor::Result result =
        VCSCommandExecutor::Execute(echo, echo.parent_path(), variables, true);

    const std::string output = WithoutCarriageReturns(result.output);
    EXPECT_NE(output.find("[GE_VCS_TEST_TOKEN unset]\n"), std::string::npos) << output;
    EXPECT_EQ(output.find("[PATH unset]"), std::string::npos) << output;
}

#if defined(_WIN32)
// The Editor's current folder is the root of the open project, so the test makes a current folder of its own.
TEST(VCSCommandExecutorTests, ANameWithoutAFolderStartsTheProgramInAPathFolderAndNotTheOneInTheCurrentFolder)
{
    const TestUtils::ScopedTempDir directory(TestUtils::MakeUniqueTempDirectory("vcs start bare name"));
    const std::filesystem::path current = directory.Path() / "current";
    const std::filesystem::path onPath = directory.Path() / "on-path";
    CopyStartProbe(current);
    CopyStartProbe(onPath);
    const Testing::ScopedEnvVar searchCurrentFolder(kSkipCurrentFolderVariable, "");
    const Testing::ScopedEnvVar path("PATH", PathToUtf8(onPath));
    const TestUtils::ScopedCurrentPath currentGuard(current);
    ASSERT_TRUE(currentGuard.IsActive());

    const VCSCommandExecutor::Result result = VCSCommandExecutor::Execute(kStandInFile, directory.Path(), {}, true);

    EXPECT_TRUE(result.success) << result.error;
    EXPECT_TRUE(HasMark(onPath));
    EXPECT_FALSE(HasMark(current));
}

// The test changes the current folder because the system's own search for a bare name reads it.
TEST(VCSCommandExecutorTests, ANameWithoutAFolderThatNoPathFolderHoldsStartsNothingAndTheErrorStatesTheFix)
{
    const TestUtils::ScopedTempDir directory(TestUtils::MakeUniqueTempDirectory("vcs start bare name missing"));
    const std::filesystem::path current = directory.Path() / "current";
    const std::filesystem::path emptyPathFolder = directory.Path() / "empty-path";
    CopyStartProbe(current);
    std::filesystem::create_directories(emptyPathFolder);
    const Testing::ScopedEnvVar searchCurrentFolder(kSkipCurrentFolderVariable, "");
    const Testing::ScopedEnvVar path("PATH", PathToUtf8(emptyPathFolder));
    const TestUtils::ScopedCurrentPath currentGuard(current);
    ASSERT_TRUE(currentGuard.IsActive());

    const VCSCommandExecutor::Result result = VCSCommandExecutor::Execute(kStandInFile, directory.Path(), {}, true);

    EXPECT_FALSE(result.success);
    EXPECT_NE(result.error.find("a PATH folder"), std::string::npos) << result.error;
    EXPECT_NE(result.error.find(kFixWords), std::string::npos) << result.error;
    EXPECT_FALSE(HasMark(current));
}

// The test changes the current folder because a relative path is read against it.
TEST(VCSCommandExecutorTests, ARelativePathWithAFolderStartsNothingAndTheErrorStatesTheFix)
{
    const TestUtils::ScopedTempDir directory(TestUtils::MakeUniqueTempDirectory("vcs start relative path"));
    const std::filesystem::path current = directory.Path() / "current";
    CopyStartProbe(current / "tools");
    const TestUtils::ScopedCurrentPath currentGuard(current);
    ASSERT_TRUE(currentGuard.IsActive());

    const VCSCommandExecutor::Result result =
        VCSCommandExecutor::Execute(std::filesystem::path("tools") / kStandInFile, directory.Path(), {}, true);

    EXPECT_FALSE(result.success);
    EXPECT_NE(result.error.find("relative path"), std::string::npos) << result.error;
    EXPECT_NE(result.error.find(kFixWords), std::string::npos) << result.error;
    EXPECT_FALSE(HasMark(current / "tools"));
}

// The script only prints its first argument. A command processor reads the argument again and prints the variable's
// value in its place, so no output may hold that value. Each refused value logs its error once, also when it is
// started again.
TEST(VCSCommandExecutorTests, AFullPathThatIsNotANativeProgramStartsNothingAndTheErrorStatesTheFix)
{
    const TestUtils::ScopedTempDir directory(TestUtils::MakeUniqueTempDirectory("vcs start given path"));
    const std::filesystem::path script = directory.Path() / "ge-vcs-stand-in-4c7e.cmd";
    std::ofstream(script, std::ios::binary) << "@echo %1\r\n";
    const std::filesystem::path document = directory.Path() / "ge-vcs-stand-in-4c7e.txt";
    std::ofstream(document, std::ios::binary) << "not a program";
    const VCSCommandExecutor::Environment environment = {{"GE_STAND_IN_MARK_4C7E", "read-again-4c7e"}};

    std::vector<std::string> warnings;
    VCSCommandExecutor::Result scriptResult;
    VCSCommandExecutor::Result scriptAgainResult;
    VCSCommandExecutor::Result documentResult;
    {
        const TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        Logger::Log::Warning("{}", kLiveProbe);
        scriptResult =
            VCSCommandExecutor::Execute(script, directory.Path(), {"%GE_STAND_IN_MARK_4C7E%"}, true, environment);
        scriptAgainResult =
            VCSCommandExecutor::Execute(script, directory.Path(), {"%GE_STAND_IN_MARK_4C7E%"}, true, environment);
        documentResult = VCSCommandExecutor::Execute(document, directory.Path(), {}, true);
        Logger::Log::Flush();
    }

    ASSERT_EQ(TestLog::CountLinesContaining(warnings, kLiveProbe), 1u) << "the capture saw nothing";
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, scriptResult.error), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, documentResult.error), 1u);
    EXPECT_FALSE(scriptAgainResult.success);
    EXPECT_FALSE(scriptResult.success);
    EXPECT_EQ(scriptResult.output.find("read-again-4c7e"), std::string::npos) << scriptResult.output;
    EXPECT_NE(scriptResult.error.find("command script"), std::string::npos) << scriptResult.error;
    EXPECT_NE(scriptResult.error.find(kFixWords), std::string::npos) << scriptResult.error;
    EXPECT_FALSE(documentResult.success);
    EXPECT_NE(documentResult.error.find("not a native program"), std::string::npos) << documentResult.error;
    EXPECT_NE(documentResult.error.find(kFixWords), std::string::npos) << documentResult.error;
}
#endif

} // namespace GameEngine
