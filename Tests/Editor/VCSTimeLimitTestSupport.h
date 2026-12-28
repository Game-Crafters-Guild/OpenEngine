#pragma once

#include "VCSIntegration/VCSCommandExecutor.h"
#include "VCSProcessTreeTestSupport.h"

#include "../HangGuard.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <functional>
#include <future>
#include <optional>

// This header is apart because suites with no path to the version control module read VCSProcessTreeTestSupport.h.
namespace GameEngine::VCSTestSupport
{

// A command that starts the child tree of ProcessStreamProbe under a time limit and returns when it ended.
using TimeLimitedCommand = std::function<VCSCommandExecutor::Result(std::chrono::milliseconds limit)>;

// Runs `command` under `limit` and checks that the limit ended the command and its tree. False, with nothing checked,
// when the limit came before both processes ran.
inline bool RunsTheChildTreeUntilTheLimit(const std::filesystem::path& pidFile, const TimeLimitedCommand& command,
                                          std::chrono::milliseconds limit)
{
    std::filesystem::remove(pidFile);
    const auto start = std::chrono::steady_clock::now();
    std::future<VCSCommandExecutor::Result> running =
        std::async(std::launch::async, [&command, limit] { return command(limit); });

    std::optional<ChildTreePids> pids;
    EXPECT_TRUE(Tests::HoldsBeforeHangGuard([&pids, &pidFile, &running] {
        pids = TryReadPidFile(pidFile);
        return pids.has_value() || running.wait_for(std::chrono::milliseconds(10)) == std::future_status::ready;
    }));
    if (!pids)
        return false;
    // Pin handles while both processes are live so exit checks cannot be fooled by PID reuse.
    WatchedProcess child(pids->Child);
    WatchedProcess grandchild(pids->Grandchild);
    if (!child.IsAlive() || !grandchild.IsAlive())
        return false;

    const testing::AssertionResult ended = Tests::IsReadyBeforeHangGuard(running);
    EXPECT_TRUE(ended);
    if (!ended)
        return true;
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const VCSCommandExecutor::Result result = running.get();

    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.stopReason, VCSCommandExecutor::StopReason::TimedOut);
    EXPECT_EQ(result.exitCode, -1);
    EXPECT_FALSE(result.error.empty());
    EXPECT_GE(elapsed, limit);
    EXPECT_TRUE(child.WaitUntilDead(Tests::kHangGuard)) << "child process survived timeout";
    EXPECT_TRUE(grandchild.WaitUntilDead(Tests::kHangGuard)) << "grandchild process survived timeout";
    return true;
}

// Checks that a time limit ends `command`, its child and its grandchild. The limit doubles from `first` until both
// processes run before it. The tree must write its process ids to `pidFile` and outlive the hang guard.
inline testing::AssertionResult TimeLimitEndsTheChildTree(const std::filesystem::path& pidFile,
                                                          std::chrono::milliseconds first,
                                                          const TimeLimitedCommand& command)
{
    return ComesFarEnoughInTime(first, [&pidFile, &command](std::chrono::milliseconds limit) {
        return RunsTheChildTreeUntilTheLimit(pidFile, command, limit);
    });
}

} // namespace GameEngine::VCSTestSupport
