// VCSCommandExecutor's argument-vector Execute runs the VCS binary with no shell
// in between, so a commit message or path reaches the child as one argv entry
// and shell syntax inside it stays literal text, and its environment overrides
// reach the child on top of the inherited environment. The ArgvEcho and
// EnvEcho fixtures report what arrived; DetachedStartProbe shows which program started.

#include "VCSIntegration/VCSCommandExecutor.h"

#include "EngineLogCapture.h"
#include "GitCommandExecutor.h"
#include "VCSProcessTreeTestSupport.h"
#include "VCSTimeLimitTestSupport.h"
#include "Logger/Logger.h"
#include "Platform/Shell.h"
#include "Types/PathUtils.h"

#include "../HangGuard.h"
#include "../InheritablePipe.h"
#include "../ScopedCurrentPath.h"
#include "../TestEnvVar.h"
#include "../TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <optional>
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

using VCSTestSupport::ComesFarEnoughInTime;
using VCSTestSupport::kOutlivesTheHangGuard;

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

// Runs git in `repository` with no system or global configuration, so the settings of the machine's user do not
// apply and nothing is written outside the repository.
VCSCommandExecutor::Result RunIsolatedGit(const std::filesystem::path& git,
                                          const std::filesystem::path& repository,
                                          const std::vector<std::string>& arguments)
{
    const VCSCommandExecutor::Environment environment = {
        {"GIT_CONFIG_NOSYSTEM", "1"},
        {"GIT_CONFIG_GLOBAL", PathToUtf8(repository.parent_path() / "no-global-config")},
    };
    return VCSCommandExecutor::Execute(git, repository, arguments, true, environment);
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

// An inheritable event in this process, named so ProcessStreamProbe's "holds"
// mode can tell whether the handle value it was given names this event in the child.
class VcsInheritableMarker
{
public:
    VcsInheritableMarker() : m_Name("GE_VCS_Marker_" + std::to_string(::GetCurrentProcessId()))
    {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = static_cast<DWORD>(sizeof(sa));
        sa.bInheritHandle = TRUE;
        m_Event = ::CreateEventA(&sa, TRUE, FALSE, m_Name.c_str());
    }

    ~VcsInheritableMarker()
    {
        if (m_Event != nullptr)
            ::CloseHandle(m_Event);
    }

    VcsInheritableMarker(const VcsInheritableMarker&) = delete;
    VcsInheritableMarker& operator=(const VcsInheritableMarker&) = delete;

    bool IsValid() const { return m_Event != nullptr; }
    const std::string& Name() const { return m_Name; }
    std::string HandleValue() const { return std::to_string(reinterpret_cast<std::uintptr_t>(m_Event)); }

private:
    std::string m_Name;
    HANDLE m_Event = nullptr;
};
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

// The folder, the file and the commit message hold Hebrew and CJK letters: no single code page of Windows holds
// both, so the test does not depend on the code page of the machine. Git reads its arguments as UTF-8 text and
// writes the names and the message back in UTF-8.
TEST(VCSCommandExecutorTests, ArgumentsWithLettersOutsideAsciiReachGitAsWritten)
{
    const std::filesystem::path git = GitCommandExecutor::FindGitExecutable();
    if (git.empty())
        GTEST_SKIP() << "this test runs the git executable; install git or put it on PATH";

    // A name with a space is quoted in the status, so only the folder and the message hold one.
    const std::string letters = "\xD7\x90\xD7\x91\xD7\x92\xD7\x93\xE6\xBC\xA2\xE5\xAD\x97";
    const std::string fileName = letters + ".txt";
    const std::string message = "Add " + letters;
    const TestUtils::ScopedTempDir directory(TestUtils::MakeUniqueTempDirectory("vcs-letters"));
    const std::filesystem::path repository = directory.Path() / PathFromUtf8(letters + " repository");
    std::filesystem::create_directories(repository);
    std::ofstream(repository / PathFromUtf8(fileName), std::ios::binary) << "text\n";

    const VCSCommandExecutor::Result init = RunIsolatedGit(git, repository, {"init", "-q"});
    ASSERT_TRUE(init.success) << init.error;
    const VCSCommandExecutor::Result status =
        RunIsolatedGit(git, repository, {"-c", "core.quotepath=false", "status", "--porcelain"});
    EXPECT_EQ(WithoutCarriageReturns(status.output), "?? " + fileName + "\n") << status.error;
    const VCSCommandExecutor::Result add = RunIsolatedGit(git, repository, {"add", "--", fileName});
    ASSERT_TRUE(add.success) << add.error;
    const VCSCommandExecutor::Result commit =
        RunIsolatedGit(git, repository,
                       {"-c", "user.name=Test", "-c", "user.email=test@example.com", "-c", "commit.gpgsign=false",
                        "commit", "-q", "--no-verify", "-m", message});
    ASSERT_TRUE(commit.success) << commit.error;

    const VCSCommandExecutor::Result log = RunIsolatedGit(
        git, repository, {"-c", "core.quotepath=false", "log", "-1", "--name-only", "--format=%s"});
    EXPECT_EQ(WithoutCarriageReturns(log.output), message + "\n\n" + fileName + "\n") << log.error;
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

TEST(VCSCommandExecutorTests, CommandExceedingTimeoutIsTerminated)
{
    const std::filesystem::path probe = VCSTestSupport::ProcessStreamProbePath();
    ASSERT_FALSE(probe.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(probe)) << probe.string();

    constexpr std::chrono::milliseconds kLimit{200};
    const auto start = std::chrono::steady_clock::now();
    const VCSCommandExecutor::Result result =
        VCSCommandExecutor::Execute(probe, probe.parent_path(),
                                    {"linger", std::to_string(kOutlivesTheHangGuard.count())}, true, {}, kLimit);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.stopReason, VCSCommandExecutor::StopReason::TimedOut);
    EXPECT_EQ(result.exitCode, -1);
    EXPECT_NE(result.error.find("ProcessStreamProbe"), std::string::npos) << result.error;
    EXPECT_NE(result.error.find("linger"), std::string::npos) << result.error;
    EXPECT_NE(result.error.find("Run the command in a terminal"), std::string::npos) << result.error;
    EXPECT_GE(elapsed, kLimit);
    EXPECT_LT(elapsed, Tests::kHangGuard) << "the command was not ended; this bound is a hang guard";
}

TEST(VCSCommandExecutorTests, CommandExceedingTimeoutWithoutCaptureIsTerminated)
{
    const std::filesystem::path probe = VCSTestSupport::ProcessStreamProbePath();
    ASSERT_FALSE(probe.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(probe)) << probe.string();

    constexpr std::chrono::milliseconds kLimit{200};
    const auto start = std::chrono::steady_clock::now();
    const VCSCommandExecutor::Result result =
        VCSCommandExecutor::Execute(probe, probe.parent_path(),
                                    {"linger", std::to_string(kOutlivesTheHangGuard.count())}, false, {}, kLimit);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.stopReason, VCSCommandExecutor::StopReason::TimedOut);
    EXPECT_EQ(result.exitCode, -1);
    EXPECT_FALSE(result.error.empty());
    EXPECT_GE(elapsed, kLimit);
    EXPECT_LT(elapsed, Tests::kHangGuard) << "the uncaptured command was not ended; this bound is a hang guard";
}

// The child writes lines without a stop, so output arrives up to the deadline.
TEST(VCSCommandExecutorTests, CommandExceedingTimeoutWhileStreamingOutputIsTerminated)
{
    const std::filesystem::path probe = VCSTestSupport::ProcessStreamProbePath();
    ASSERT_FALSE(probe.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(probe)) << probe.string();

    const auto wroteBeforeTheLimit = [&probe](std::chrono::milliseconds limit)
    {
        const auto start = std::chrono::steady_clock::now();
        const VCSCommandExecutor::Result result = VCSCommandExecutor::Execute(
            probe, probe.parent_path(), {"stream-lines", std::to_string(kOutlivesTheHangGuard.count())}, true, {},
            limit);
        const auto elapsed = std::chrono::steady_clock::now() - start;

        EXPECT_FALSE(result.success);
        EXPECT_EQ(result.stopReason, VCSCommandExecutor::StopReason::TimedOut);
        EXPECT_EQ(result.exitCode, -1);
        EXPECT_FALSE(result.error.empty());
        EXPECT_GE(elapsed, limit);
        EXPECT_LT(elapsed, Tests::kHangGuard) << "the command was not ended; this bound is a hang guard";
        return result.output.find("line") != std::string::npos;
    };
    EXPECT_TRUE(ComesFarEnoughInTime(std::chrono::seconds(2), wroteBeforeTheLimit))
        << "the output before the deadline was lost";
}

// A scene of 86 MB at HEAD comes through this pipe. The child writes it in about a second when the pipe takes what the
// child has; with a pipe of 4 KB the same output takes more than a minute, because each refill waits for a poll.
TEST(VCSCommandExecutorTests, ALargeOutputDoesNotWaitForAPollPerPipeRefill)
{
    const std::filesystem::path probe = VCSTestSupport::ProcessStreamProbePath();
    ASSERT_TRUE(std::filesystem::exists(probe)) << PathToUtf8(probe);
    constexpr size_t kOutputBytes = 96u * 1024u * 1024u;
    constexpr std::chrono::seconds kFarAboveTheWriteTime{20};

    const auto result = VCSCommandExecutor::Execute(probe, probe.parent_path(), {"line", std::to_string(kOutputBytes)},
                                                    true, {}, kFarAboveTheWriteTime);

    EXPECT_EQ(result.stopReason, VCSCommandExecutor::StopReason::None) << result.error;
    EXPECT_TRUE(result.success);
    EXPECT_GE(result.output.size(), kOutputBytes);
    EXPECT_TRUE(result.output.starts_with("before"));
    EXPECT_NE(result.output.find("after"), std::string::npos);
}

TEST(VCSCommandExecutorTests, UnboundedTimeoutWaitsForExitWhileShorterLimitTimesOut)
{
    const std::filesystem::path probe = VCSTestSupport::ProcessStreamProbePath();
    ASSERT_FALSE(probe.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(probe)) << probe.string();

    const VCSCommandExecutor::Result unbounded = VCSCommandExecutor::Execute(
        probe, probe.parent_path(), {"linger", "300"}, true, {}, std::nullopt);
    EXPECT_TRUE(unbounded.success) << unbounded.error;
    EXPECT_EQ(unbounded.exitCode, 0);
    EXPECT_EQ(unbounded.stopReason, VCSCommandExecutor::StopReason::None);

    const VCSCommandExecutor::Result bounded = VCSCommandExecutor::Execute(
        probe, probe.parent_path(), {"linger", std::to_string(kOutlivesTheHangGuard.count())}, true, {},
        std::chrono::milliseconds(100));
    EXPECT_FALSE(bounded.success);
    EXPECT_EQ(bounded.stopReason, VCSCommandExecutor::StopReason::TimedOut);
    EXPECT_EQ(bounded.exitCode, -1);
}

TEST(VCSCommandExecutorTests, NormalExitPreservesSurvivingDescendantsAndDoesNotWaitForThem)
{
    const std::filesystem::path probe = VCSTestSupport::ProcessStreamProbePath();
    ASSERT_FALSE(probe.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(probe)) << probe.string();

    const TestUtils::ScopedTempDir directory(TestUtils::MakeUniqueTempDirectory("vcs-surviving-descendant"));
    const std::filesystem::path pidFile = directory.Path() / "pids.txt";

    const VCSCommandExecutor::Result result = VCSCommandExecutor::Execute(
        probe, directory.Path(),
        {"spawn-detached-linger", std::to_string(kOutlivesTheHangGuard.count()), PathToUtf8(pidFile)}, true, {},
        Tests::kHangGuard);

    const std::optional<VCSTestSupport::ChildTreePids> pids = VCSTestSupport::TryReadPidFile(pidFile);
    ASSERT_TRUE(pids.has_value()) << "spawn-detached-linger fixture did not write its pid file";
    VCSTestSupport::WatchedProcess descendant(pids->Grandchild);

    EXPECT_TRUE(result.success) << result.error;
    EXPECT_EQ(result.exitCode, 0);
    EXPECT_EQ(result.stopReason, VCSCommandExecutor::StopReason::None);
    EXPECT_NE(WithoutCarriageReturns(result.output).find("parent-done"), std::string::npos) << result.output;
    EXPECT_TRUE(descendant.IsAlive()) << "the normal exit ended its descendant or waited for its end";
}

TEST(VCSCommandExecutorTests, CommandCancelledByFlagTerminatesChildAndDescendants)
{
    const std::filesystem::path probe = VCSTestSupport::ProcessStreamProbePath();
    ASSERT_FALSE(probe.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(probe)) << probe.string();

    const TestUtils::ScopedTempDir directory(TestUtils::MakeUniqueTempDirectory("vcs-cancel-tree"));
    const std::filesystem::path pidFile = directory.Path() / "pids.txt";
    std::atomic<bool> cancelFlag{false};

    struct CancelOnExit
    {
        std::atomic<bool>& Flag;
        ~CancelOnExit() { Flag.store(true); }
    };

    std::future<VCSCommandExecutor::Result> running = std::async(
        std::launch::async,
        [&probe, &directory, &pidFile, &cancelFlag] {
            return VCSCommandExecutor::Execute(
                probe, directory.Path(),
                {"child-tree", std::to_string(kOutlivesTheHangGuard.count()), PathToUtf8(pidFile)}, true, {},
                kOutlivesTheHangGuard, &cancelFlag);
        });
    const CancelOnExit cancelGuard{cancelFlag};

    const std::optional<VCSTestSupport::ChildTreePids> pids =
        VCSTestSupport::WaitForPidFile(pidFile, Tests::kHangGuard);
    ASSERT_TRUE(pids.has_value()) << "child-tree fixture did not write its pid file before the hang guard";
    VCSTestSupport::WatchedProcess child(pids->Child);
    VCSTestSupport::WatchedProcess grandchild(pids->Grandchild);

    cancelFlag.store(true);

    ASSERT_TRUE(Tests::IsReadyBeforeHangGuard(running));
    const VCSCommandExecutor::Result result = running.get();

    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.stopReason, VCSCommandExecutor::StopReason::Cancelled);
    EXPECT_EQ(result.exitCode, -1);
    EXPECT_FALSE(result.error.empty());
    EXPECT_TRUE(child.WaitUntilDead(Tests::kHangGuard)) << "child process survived cancellation";
    EXPECT_TRUE(grandchild.WaitUntilDead(Tests::kHangGuard)) << "grandchild process survived cancellation";
}

TEST(VCSCommandExecutorTests, CommandExceedingTimeoutTerminatesChildAndDescendants)
{
    const std::filesystem::path probe = VCSTestSupport::ProcessStreamProbePath();
    ASSERT_FALSE(probe.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(probe)) << probe.string();

    const TestUtils::ScopedTempDir directory(TestUtils::MakeUniqueTempDirectory("vcs-timeout-tree"));
    const std::filesystem::path pidFile = directory.Path() / "pids.txt";

    const auto childTree = [&probe, &directory, &pidFile](std::chrono::milliseconds limit) {
        return VCSCommandExecutor::Execute(
            probe, directory.Path(),
            {"child-tree", std::to_string(kOutlivesTheHangGuard.count()), PathToUtf8(pidFile)}, true, {}, limit);
    };
    EXPECT_TRUE(VCSTestSupport::TimeLimitEndsTheChildTree(pidFile, std::chrono::seconds(2), childTree));
}

TEST(VCSCommandExecutorTests, CommandCompletingBeforeTimeoutSucceedsWithUnsetCancelFlag)
{
    const std::filesystem::path echo = ArgvEchoPath();
    ASSERT_FALSE(echo.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(echo)) << echo.string();

    const std::atomic<bool> cancelFlag{false};
    const VCSCommandExecutor::Result result = VCSCommandExecutor::Execute(
        echo, echo.parent_path(), {"ok"}, true, {}, Tests::kHangGuard, &cancelFlag);

    EXPECT_TRUE(result.success) << result.error;
    EXPECT_EQ(result.stopReason, VCSCommandExecutor::StopReason::None);
    EXPECT_EQ(result.exitCode, 0);
    EXPECT_EQ(WithoutCarriageReturns(result.output), "[ok]\n");
}

TEST(VCSCommandExecutorTests, NonPositiveTimeoutSetsNoDeadlineAndCompletesNormally)
{
    const std::filesystem::path probe = VCSTestSupport::ProcessStreamProbePath();
    ASSERT_FALSE(probe.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(probe)) << probe.string();

    for (const std::chrono::milliseconds nonPositive : {std::chrono::milliseconds(0), std::chrono::milliseconds(-5)})
    {
        const VCSCommandExecutor::Result result = VCSCommandExecutor::Execute(
            probe, probe.parent_path(), {"linger", "100"}, true, {}, nonPositive);
        EXPECT_TRUE(result.success) << result.error;
        EXPECT_EQ(result.stopReason, VCSCommandExecutor::StopReason::None);
        EXPECT_EQ(result.exitCode, 0);
    }
}

TEST(VCSCommandExecutorTests, AlreadySetCancelFlagSkipsStartingTheChild)
{
    const std::filesystem::path echo = ArgvEchoPath();
    ASSERT_FALSE(echo.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(echo)) << echo.string();

    const std::atomic<bool> cancelFlag{true};
    const VCSCommandExecutor::Result result = VCSCommandExecutor::Execute(
        echo, echo.parent_path(), {"should-not-run"}, true, {}, std::chrono::milliseconds(5000), &cancelFlag);

    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.stopReason, VCSCommandExecutor::StopReason::Cancelled);
    EXPECT_EQ(result.exitCode, -1);
    EXPECT_TRUE(result.output.empty());
    EXPECT_FALSE(result.error.empty());
}

// A command line, and each argv entry, ends at its first NUL byte, so such an argument cannot reach the child whole.
TEST(VCSCommandExecutorTests, AnArgumentThatHoldsANulByteStartsNothingAndTheErrorNamesIt)
{
    const std::filesystem::path echo = ArgvEchoPath();
    ASSERT_FALSE(echo.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(echo)) << echo.string();

    const std::string withNul("cut\0here", 8);
    const VCSCommandExecutor::Result result =
        VCSCommandExecutor::Execute(echo, echo.parent_path(), {"before", withNul, "after"}, true);

    EXPECT_FALSE(result.success);
    EXPECT_TRUE(result.output.empty()) << "the child must not start: " << result.output;
    EXPECT_NE(result.error.find("argument 2"), std::string::npos) << result.error;
    EXPECT_NE(result.error.find("NUL byte"), std::string::npos) << result.error;
}

#if !defined(_WIN32)
TEST(VCSCommandExecutorTests, AStartThatFailsNamesTheProgramAndTheFolder)
{
    const TestUtils::ScopedTempDir directory(TestUtils::MakeUniqueTempDirectory("vcs program that may not run"));
    const std::filesystem::path program = directory.Path() / "program";
    std::ofstream(program) << "text";

    const VCSCommandExecutor::Result result = VCSCommandExecutor::Execute(program, directory.Path(), {"arg"}, true);

    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.exitCode, -1) << "an exit code of a program that never ran has a meaning for its caller";
    EXPECT_NE(result.error.find("'" + program.string() + "'"), std::string::npos) << result.error;
    EXPECT_NE(result.error.find("'" + directory.Path().string() + "'"), std::string::npos) << result.error;
}
#endif

#if defined(__APPLE__)
TEST(VCSCommandExecutorTests, ChildInheritsOnlyItsOwnPipeEnds)
{
    const GameEngine::TestUtils::InheritablePipe pipe;
    ASSERT_TRUE(pipe.IsValid());

    const VCSCommandExecutor::Result result = VCSCommandExecutor::Execute(
        "/bin/sh", "/", {"-c", GameEngine::TestUtils::kExitZeroWithoutDescriptor, pipe.WriteEnd()}, true);

    EXPECT_TRUE(result.success) << "the command holds the pipe of another thread: " << result.error;
}
#endif

#if defined(_WIN32)
TEST(VCSCommandExecutorTests, ChildInheritsOnlyItsOwnPipeEnds)
{
    const std::filesystem::path probe = VCSTestSupport::ProcessStreamProbePath();
    ASSERT_FALSE(probe.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(probe)) << probe.string();

    const VcsInheritableMarker marker;
    ASSERT_TRUE(marker.IsValid());

    const VCSCommandExecutor::Result result = VCSCommandExecutor::Execute(
        probe, probe.parent_path(), {"holds", marker.HandleValue(), marker.Name()}, true);

    EXPECT_TRUE(result.success) << result.error;
    EXPECT_EQ(result.exitCode, 0);
    EXPECT_EQ(result.stopReason, VCSCommandExecutor::StopReason::None);
    EXPECT_NE(WithoutCarriageReturns(result.output).find("holds=0"), std::string::npos) << result.output;
}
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
