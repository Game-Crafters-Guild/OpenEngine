// Detached starts and monitored ChildProcess handles on macOS and Linux: no thread of this process waits for a detached
// child, ended detached children are reaped at the next detached start, a child that the caller started itself stays
// the caller's to wait on, and ChildProcess polls exit status and signals cleanly without zombies.

#include <gtest/gtest.h>

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
#include "Platform/Shell.h"
#include "ProcessThreadCount.h"
#include "TestTempDir.h"

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <signal.h>
#include <spawn.h>
#include <sys/types.h>
#include <sys/wait.h>
#if defined(__APPLE__)
#include <sys/proc.h>
#include <sys/sysctl.h>
#endif

extern char** environ;

namespace
{
using namespace GameEngine;

constexpr std::size_t kStarts = 4;
// Every wait of these tests ends by this bound; the children they start end within milliseconds.
constexpr std::chrono::seconds kWaitBound{5};
constexpr std::chrono::milliseconds kPollStep{10};
// The exit status of the child that the test starts and waits on itself.
constexpr int kOwnChildExitStatus = 7;

enum class ChildState
{
    Running,
    Zombie,
    Gone
};

ChildState ReadChildState(pid_t pid)
{
#if defined(__APPLE__)
    int name[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
    kinfo_proc info{};
    size_t size = sizeof(info);
    if (sysctl(name, 4, &info, &size, nullptr, 0) != 0 || size == 0)
        return ChildState::Gone;
    return info.kp_proc.p_stat == SZOMB ? ChildState::Zombie : ChildState::Running;
#else
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    std::string line;
    if (!std::getline(stat, line))
        return ChildState::Gone;
    // The state follows the command name, which is in parentheses and may itself hold ") ".
    const std::size_t nameEnd = line.rfind(')');
    if (nameEnd == std::string::npos || nameEnd + 2 >= line.size())
        return ChildState::Gone;
    return line[nameEnd + 2] == 'Z' ? ChildState::Zombie : ChildState::Running;
#endif
}

bool WaitUntilEnded(pid_t pid)
{
    const auto deadline = std::chrono::steady_clock::now() + kWaitBound;
    while (ReadChildState(pid) == ChildState::Running)
    {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        std::this_thread::sleep_for(kPollStep);
    }
    return true;
}

// The ids that `count` children wrote to `file`, one a line; fewer when they did not all write within the bound.
std::vector<pid_t> WaitForChildIds(const std::filesystem::path& file, std::size_t count)
{
    const auto deadline = std::chrono::steady_clock::now() + kWaitBound;
    std::vector<pid_t> ids;
    while (std::chrono::steady_clock::now() <= deadline)
    {
        ids.clear();
        std::ifstream lines(file);
        pid_t id = 0;
        while (lines >> id)
            ids.push_back(id);
        if (ids.size() >= count)
            break;
        std::this_thread::sleep_for(kPollStep);
    }
    return ids;
}

bool StartDetachedShell(const std::string& command, const std::vector<std::string>& arguments = {})
{
    std::vector<std::string> shellArguments{"-c", command};
    shellArguments.insert(shellArguments.end(), arguments.begin(), arguments.end());
    return Platform::LaunchDetached("/bin/sh", shellArguments);
}

// Starts a child of the test's own, which no code of the engine waits on, that exits with kOwnChildExitStatus.
pid_t StartOwnChildThatExits()
{
    const std::string exitCommand = "exit " + std::to_string(kOwnChildExitStatus);
    std::string shell = "/bin/sh";
    std::string commandFlag = "-c";
    char* const argv[] = {shell.data(), commandFlag.data(), const_cast<char*>(exitCommand.c_str()), nullptr};
    pid_t ownChild = 0;
    return posix_spawn(&ownChild, shell.c_str(), nullptr, nullptr, argv, environ) == 0 ? ownChild : 0;
}

void ExpectOwnChildExitStatus(pid_t ownChild)
{
    int status = 0;
    ASSERT_EQ(waitpid(ownChild, &status, WNOHANG), ownChild);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), kOwnChildExitStatus);
}

} // namespace

TEST(DetachedLaunch, StartsOfAProgramThatIsStillRunningAddNoThreadToThisProcess)
{
    const std::size_t threadsBefore = TestUtils::CountProcessThreads();
    ASSERT_GT(threadsBefore, 0u);

    for (std::size_t start = 0; start < kStarts; ++start)
        ASSERT_TRUE(Platform::LaunchDetached("/bin/sleep", {"1"}));

    EXPECT_EQ(TestUtils::CountProcessThreads(), threadsBefore);
}

TEST(DetachedLaunch, TheNextStartReapsTheChildrenThatEnded)
{
    const TestUtils::ScopedTempDir folder(TestUtils::MakeUniqueTempDirectory("DetachedLaunch"));
    const std::filesystem::path idFile = folder.Path() / "child-ids.txt";

    // "$0" is the first argument after the command string: the file each child appends its own id to.
    for (std::size_t start = 0; start < kStarts; ++start)
        ASSERT_TRUE(StartDetachedShell("echo $$ >> \"$0\"", {idFile.string()}));

    const std::vector<pid_t> childIds = WaitForChildIds(idFile, kStarts);
    ASSERT_EQ(childIds.size(), kStarts);
    for (const pid_t childId : childIds)
        ASSERT_TRUE(WaitUntilEnded(childId)) << "child " << childId << " still runs";

    ASSERT_TRUE(StartDetachedShell(":"));

    for (const pid_t childId : childIds)
        EXPECT_EQ(ReadChildState(childId), ChildState::Gone) << "child " << childId << " is left a zombie";
}

TEST(DetachedLaunch, AChildThatTheCallerStartedKeepsItsExitStatusForTheCallersWait)
{
    // A detached child that is still running, so that the start below reaps over a list that is not empty.
    ASSERT_TRUE(Platform::LaunchDetached("/bin/sleep", {"1"}));

    const pid_t ownChild = StartOwnChildThatExits();
    ASSERT_GT(ownChild, 0);
    ASSERT_TRUE(WaitUntilEnded(ownChild));

    ASSERT_TRUE(StartDetachedShell(":"));

    ExpectOwnChildExitStatus(ownChild);
}

namespace
{
std::optional<Platform::ProcessExitStatus> WaitForChildExit(Platform::ChildProcess& child)
{
    const auto deadline = std::chrono::steady_clock::now() + kWaitBound;
    while (std::chrono::steady_clock::now() <= deadline)
    {
        if (const auto status = child.PollExit())
        {
            return status;
        }
        std::this_thread::sleep_for(kPollStep);
    }
    return std::nullopt;
}
} // namespace

TEST(ChildProcessTests, PollExitReturnsZeroExitStatusAndReapsChild)
{
    Platform::ChildProcess child = Platform::ChildProcess::Launch("/bin/sh", {"-c", "exit 0"});
    ASSERT_TRUE(child.IsValid());
    const pid_t pid = static_cast<pid_t>(child.GetPid());
    ASSERT_GT(pid, 0);

    const auto status = WaitForChildExit(child);
    ASSERT_TRUE(status.has_value());
    EXPECT_TRUE(status->Known);
    EXPECT_TRUE(status->Succeeded());
    EXPECT_EQ(status->ExitCode, 0);
    EXPECT_EQ(status->Signal, 0);
    EXPECT_FALSE(child.IsValid());
    EXPECT_EQ(child.GetPid(), 0);
    EXPECT_FALSE(child.PollExit().has_value());
    EXPECT_EQ(ReadChildState(pid), ChildState::Gone) << "child " << pid << " is left a zombie";
}

TEST(ChildProcessTests, TheChildHasEveryStreamOpen)
{
    Platform::ChildProcess child =
        Platform::ChildProcess::Launch("/bin/sh", {"-c", "[ -e /dev/fd/0 ] && [ -e /dev/fd/1 ] && [ -e /dev/fd/2 ]"});

    const auto status = WaitForChildExit(child);

    ASSERT_TRUE(status.has_value());
    EXPECT_TRUE(status->Succeeded()) << "a file that the child opens would get the number of a closed stream";
}

TEST(ChildProcessTests, PollExitReturnsNonZeroExitCodeAcrossLaterDetachedStarts)
{
    Platform::ChildProcess child = Platform::ChildProcess::Launch("/bin/sh", {"-c", "exit 7"});
    ASSERT_TRUE(child.IsValid());
    const pid_t pid = static_cast<pid_t>(child.GetPid());
    ASSERT_TRUE(WaitUntilEnded(pid));

    // A later detached launch must not reap the monitored child or discard its exit code.
    ASSERT_TRUE(StartDetachedShell(":"));

    const auto status = child.PollExit();
    ASSERT_TRUE(status.has_value());
    EXPECT_TRUE(status->Known);
    EXPECT_FALSE(status->Succeeded());
    EXPECT_EQ(status->ExitCode, 7);
    EXPECT_EQ(status->Signal, 0);
    EXPECT_FALSE(child.IsValid());
    EXPECT_EQ(ReadChildState(pid), ChildState::Gone);
}

TEST(ChildProcessTests, PollExitReturnsNulloptWhileChildRunsAndReportsSignalTermination)
{
    Platform::ChildProcess child = Platform::ChildProcess::Launch("/bin/sleep", {"5"});
    ASSERT_TRUE(child.IsValid());
    const pid_t pid = static_cast<pid_t>(child.GetPid());
    EXPECT_FALSE(child.PollExit().has_value());
    EXPECT_TRUE(child.IsValid());

    ASSERT_EQ(::kill(pid, SIGTERM), 0);

    const auto status = WaitForChildExit(child);
    ASSERT_TRUE(status.has_value());
    EXPECT_TRUE(status->Known);
    EXPECT_FALSE(status->Succeeded());
    EXPECT_EQ(status->Signal, SIGTERM);
    EXPECT_FALSE(child.IsValid());
    EXPECT_EQ(ReadChildState(pid), ChildState::Gone);
}

TEST(ChildProcessTests, DestroyingUnpolledChildReapsEndedChildWithoutZombie)
{
    pid_t pid = 0;
    {
        Platform::ChildProcess child = Platform::ChildProcess::Launch("/bin/sh", {"-c", "exit 3"});
        ASSERT_TRUE(child.IsValid());
        pid = static_cast<pid_t>(child.GetPid());
        ASSERT_TRUE(WaitUntilEnded(pid));
    }

    EXPECT_EQ(ReadChildState(pid), ChildState::Gone) << "ended child " << pid << " was not reaped on destroy";
}

#endif
