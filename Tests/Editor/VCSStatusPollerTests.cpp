// VCSStatusPoller runs a provider's status poll as jobs on a VCSStatusPollHost's channel: one at
// Start, then one per interval or Wake, each submitted by PollWhenDue at a time these tests
// supply. No test sleeps to let time pass.

#include "VCSIntegration/VCSCommandExecutor.h"
#include "VCSIntegration/VCSStatusPollHost.h"
#include "VCSIntegration/VCSStatusPoller.h"

#include "VCSProcessTreeTestSupport.h"

#include "JobSystem/JobSystemStatistics.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Types/PathUtils.h"

#include "../HangGuard.h"
#include "../TestTempDir.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

namespace GameEngine
{
namespace
{

using Clock = std::chrono::steady_clock;

constexpr int kNeverSeconds = 3600;
constexpr int kIntervalSeconds = 10;
// The poller's cooldown after a wake-driven poll.
constexpr std::chrono::milliseconds kWakeCooldown{500};
constexpr std::chrono::milliseconds kOneTick{1};
// Long enough for a Stop that does not wait to have returned.
constexpr std::chrono::milliseconds kStopWouldHaveReturned{100};
constexpr int kBurstWakes = 10;

// Holds a poll inside its body until Open, longer than a test waits for a result.
class PollGate
{
public:
    void EnterAndWaitForOpen()
    {
        std::unique_lock<std::mutex> lock(m_Mutex);
        m_Entered = true;
        m_Changed.notify_all();
        m_Changed.wait_for(lock, VCSTestSupport::kOutlivesTheHangGuard, [this] { return m_Open; });
    }

    bool WaitUntilEntered()
    {
        std::unique_lock<std::mutex> lock(m_Mutex);
        return m_Changed.wait_for(lock, Tests::kHangGuard, [this] { return m_Entered; });
    }

    void Open()
    {
        {
            std::lock_guard<std::mutex> lock(m_Mutex);
            m_Open = true;
        }
        m_Changed.notify_all();
    }

private:
    std::mutex m_Mutex;
    std::condition_variable m_Changed;
    bool m_Entered = false;
    bool m_Open = false;
};

} // namespace

TEST(VCSStatusPollerTests, PollRunsOnTheJobSystem)
{
    {
        // An inline pool runs a channel job inside Submit, so the first poll
        // runs inside Start on this thread: no thread of the poller's own.
        JobSystem::WorkStealingThreadPool inlinePool(0);
        VCSStatusPollHost host(inlinePool);
        std::thread::id pollThread;
        VCSStatusPoller poller;
        poller.SetIntervalSeconds(kNeverSeconds);
        poller.Start(host, "Test Status", [&pollThread] { pollThread = std::this_thread::get_id(); });
        EXPECT_EQ(pollThread, std::this_thread::get_id());
        poller.Stop();
    }
    {
        // With workers, the poll runs on the pool's blocking thread, which the
        // channel creates on its first dispatch.
        JobSystem::WorkStealingThreadPool pool(2);
        VCSStatusPollHost host(pool);
        std::promise<std::thread::id> pollThread;
        VCSStatusPoller poller;
        poller.SetIntervalSeconds(kNeverSeconds);
        poller.Start(host, "Test Status", [&pollThread] { pollThread.set_value(std::this_thread::get_id()); });
        std::future<std::thread::id> polled = pollThread.get_future();
        ASSERT_EQ(polled.wait_for(Tests::kHangGuard), std::future_status::ready);
        EXPECT_NE(polled.get(), std::this_thread::get_id());
        EXPECT_EQ(pool.GetStatistics().BlockingThreads, 1u);
        poller.Stop();
    }
}

TEST(VCSStatusPollerTests, PollsOnceAtStart)
{
    JobSystem::WorkStealingThreadPool pool(0);
    VCSStatusPollHost host(pool);
    std::atomic<int> polls{0};
    VCSStatusPoller poller;
    poller.SetIntervalSeconds(kNeverSeconds);
    poller.Start(host, "Test Status", [&polls] { ++polls; });

    EXPECT_EQ(polls.load(), 1);
    EXPECT_FALSE(poller.IsStopping());
    poller.Stop();
}

TEST(VCSStatusPollerTests, WakePollsAtTheNextTick)
{
    JobSystem::WorkStealingThreadPool pool(0);
    VCSStatusPollHost host(pool);
    std::atomic<int> polls{0};
    VCSStatusPoller poller;
    poller.SetIntervalSeconds(kNeverSeconds);
    poller.Start(host, "Test Status", [&polls] { ++polls; });
    ASSERT_EQ(polls.load(), 1);

    poller.Wake();
    EXPECT_EQ(polls.load(), 1) << "a wake only asks; the tick submits";
    host.PollWhenDue(Clock::now());
    EXPECT_EQ(polls.load(), 2);
    poller.Stop();
}

TEST(VCSStatusPollerTests, BurstOfWakesCollapsesIntoTwoPolls)
{
    JobSystem::WorkStealingThreadPool pool(0);
    VCSStatusPollHost host(pool);
    std::atomic<int> polls{0};
    VCSStatusPoller poller;
    poller.SetIntervalSeconds(kNeverSeconds);
    poller.Start(host, "Test Status", [&polls] { ++polls; });
    ASSERT_EQ(polls.load(), 1);

    // The first wake of a burst polls at the next tick.
    for (int i = 0; i < kBurstWakes; ++i)
        poller.Wake();
    const Clock::time_point beforeWakePoll = Clock::now();
    host.PollWhenDue(beforeWakePoll);
    const Clock::time_point afterWakePoll = Clock::now();
    ASSERT_EQ(polls.load(), 2);

    // The rest of the burst arrives after it and collapses into one poll,
    // which waits out the cooldown.
    for (int i = 0; i < kBurstWakes; ++i)
        poller.Wake();
    host.PollWhenDue(beforeWakePoll + kWakeCooldown - kOneTick);
    EXPECT_EQ(polls.load(), 2) << "inside the cooldown";
    host.PollWhenDue(afterWakePoll + kWakeCooldown);
    EXPECT_EQ(polls.load(), 3) << "one poll after the cooldown";
    host.PollWhenDue(afterWakePoll + kWakeCooldown);
    EXPECT_EQ(polls.load(), 3) << "the burst is spent";
    poller.Stop();
}

TEST(VCSStatusPollerTests, IntervalPollsOnlyWhenDue)
{
    JobSystem::WorkStealingThreadPool pool(0);
    VCSStatusPollHost host(pool);
    std::atomic<int> polls{0};
    VCSStatusPoller poller;
    poller.SetIntervalSeconds(kIntervalSeconds);
    const Clock::time_point beforeFirstPoll = Clock::now();
    poller.Start(host, "Test Status", [&polls] { ++polls; });
    const Clock::time_point afterFirstPoll = Clock::now();
    ASSERT_EQ(polls.load(), 1);

    host.PollWhenDue(beforeFirstPoll + std::chrono::seconds(kIntervalSeconds) - kOneTick);
    EXPECT_EQ(polls.load(), 1) << "the interval has not passed since the poll ended";
    host.PollWhenDue(afterFirstPoll + std::chrono::seconds(kIntervalSeconds));
    EXPECT_EQ(polls.load(), 2);
    poller.Stop();
}

TEST(VCSStatusPollerTests, OnePollAfterALongGapWithoutTicks)
{
    // A throttled Editor ticks late; the next tick polls once and does not
    // catch up on the intervals it missed.
    JobSystem::WorkStealingThreadPool pool(0);
    VCSStatusPollHost host(pool);
    std::atomic<int> polls{0};
    VCSStatusPoller poller;
    poller.SetIntervalSeconds(kIntervalSeconds);
    poller.Start(host, "Test Status", [&polls] { ++polls; });
    ASSERT_EQ(polls.load(), 1);

    host.PollWhenDue(Clock::now() + std::chrono::hours(10));
    EXPECT_EQ(polls.load(), 2);
    host.PollWhenDue(Clock::now());
    host.PollWhenDue(Clock::now() + kOneTick);
    EXPECT_EQ(polls.load(), 2) << "the next interval counts from the poll that just ended";
    poller.Stop();
}

TEST(VCSStatusPollerTests, NoPollAfterStop)
{
    JobSystem::WorkStealingThreadPool pool(0);
    VCSStatusPollHost host(pool);
    std::atomic<int> polls{0};
    VCSStatusPoller poller;
    poller.SetIntervalSeconds(kIntervalSeconds);
    poller.Start(host, "Test Status", [&polls] { ++polls; });
    ASSERT_EQ(polls.load(), 1);

    poller.Wake();
    poller.Stop();
    EXPECT_TRUE(poller.IsStopping());
    poller.Wake();
    host.PollWhenDue(Clock::now() + std::chrono::hours(1));
    EXPECT_EQ(polls.load(), 1) << "neither the pending wake nor the interval polls after Stop";
}

TEST(VCSStatusPollerTests, ThrowingPollDoesNotStopPolling)
{
    JobSystem::WorkStealingThreadPool pool(0);
    VCSStatusPollHost host(pool);
    std::atomic<int> polls{0};
    VCSStatusPoller poller;
    poller.SetIntervalSeconds(kNeverSeconds);
    poller.Start(host, "Test Status", [&polls] {
        if (++polls == 1)
            throw std::runtime_error("status command failed");
    });
    ASSERT_EQ(polls.load(), 1);

    poller.Wake();
    host.PollWhenDue(Clock::now());
    EXPECT_EQ(polls.load(), 2);
    poller.Stop();
}

TEST(VCSStatusPollerTests, StopWaitsForTheRunningPoll)
{
    JobSystem::WorkStealingThreadPool pool(2);
    VCSStatusPollHost host(pool);
    PollGate gate;
    std::atomic<int> polls{0};
    VCSStatusPoller poller;
    poller.SetIntervalSeconds(kNeverSeconds);
    poller.Start(host, "Test Status", [&polls, &gate] {
        ++polls;
        gate.EnterAndWaitForOpen();
    });
    ASSERT_TRUE(gate.WaitUntilEntered());
    // A tick while the poll runs submits no second poll, so Stop has only the running one to wait for.
    poller.Wake();
    host.PollWhenDue(Clock::now() + std::chrono::hours(1));

    std::atomic<bool> stopped{false};
    std::future<void> stopper = std::async(std::launch::async, [&poller, &stopped] {
        poller.Stop();
        stopped = true;
    });
    // The window below starts once Stop has begun, so a late start of the thread cannot hide an early return.
    const Clock::time_point stopDeadline = Clock::now() + Tests::kHangGuard;
    while (!poller.IsStopping() && Clock::now() < stopDeadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    EXPECT_EQ(stopper.wait_for(kStopWouldHaveReturned), std::future_status::timeout);
    EXPECT_FALSE(stopped.load()) << "Stop returned while the poll still ran";
    EXPECT_TRUE(poller.IsStopping()) << "a running poll can read IsStopping to end early";

    gate.Open();
    ASSERT_EQ(stopper.wait_for(Tests::kHangGuard), std::future_status::ready);
    EXPECT_TRUE(stopped.load());
    EXPECT_EQ(polls.load(), 1);
}

TEST(VCSStatusPollerTests, StopCancelsAQueuedPoll)
{
    // The channel runs one poll at a time: a second poller's first poll waits
    // behind a running one, and its Stop cancels it.
    JobSystem::WorkStealingThreadPool pool(2);
    VCSStatusPollHost host(pool);
    PollGate gate;
    VCSStatusPoller running;
    running.SetIntervalSeconds(kNeverSeconds);
    running.Start(host, "Test Running", [&gate] { gate.EnterAndWaitForOpen(); });
    ASSERT_TRUE(gate.WaitUntilEntered());

    std::atomic<int> queuedPolls{0};
    VCSStatusPoller queued;
    queued.SetIntervalSeconds(kNeverSeconds);
    queued.Start(host, "Test Queued", [&queuedPolls] { ++queuedPolls; });
    std::future<void> stopper = std::async(std::launch::async, [&queued] { queued.Stop(); });
    EXPECT_EQ(stopper.wait_for(Tests::kHangGuard), std::future_status::ready)
        << "Stop of a queued poll waited for the poll ahead of it";

    gate.Open();
    running.Stop();
    EXPECT_EQ(queuedPolls.load(), 0) << "a canceled poll never runs";
}

TEST(VCSStatusPollerTests, HostDestroyedFirstStopsItsPollers)
{
    JobSystem::WorkStealingThreadPool pool(0);
    VCSStatusPoller poller;
    auto host = std::make_unique<VCSStatusPollHost>(pool);
    poller.Start(*host, "Test Status", [] {});

    host.reset();
    EXPECT_TRUE(poller.IsStopping()) << "a poll would outlive the host's channel";
}

TEST(VCSStatusPollerTests, NonPositiveIntervalRestoresTheDefault)
{
    VCSStatusPoller poller;
    poller.SetIntervalSeconds(0);
    EXPECT_EQ(poller.GetIntervalSeconds(), VCSStatusPoller::kDefaultIntervalSeconds);
    poller.SetIntervalSeconds(30);
    EXPECT_EQ(poller.GetIntervalSeconds(), 30);
}

TEST(VCSStatusPollerTests, StopCancelsRunningVCSCommandAndTerminatesDescendants)
{
    const std::filesystem::path probe = VCSTestSupport::ProcessStreamProbePath();
    ASSERT_FALSE(probe.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(probe)) << probe.string();

    const TestUtils::ScopedTempDir directory(TestUtils::MakeUniqueTempDirectory("vcs-poller-stop-cmd"));
    const std::filesystem::path pidFile = directory.Path() / "pids.txt";
    JobSystem::WorkStealingThreadPool pool(2);
    VCSStatusPollHost host(pool);
    VCSCommandExecutor::Result commandResult;
    VCSStatusPoller poller;
    poller.SetIntervalSeconds(kNeverSeconds);
    poller.Start(host, "Test Status", [&probe, &directory, &pidFile, &commandResult] {
        commandResult = VCSCommandExecutor::Execute(
            probe, directory.Path(),
            {"child-tree", std::to_string(VCSTestSupport::kOutlivesTheHangGuard.count()), PathToUtf8(pidFile)},
            true, {}, VCSTestSupport::kOutlivesTheHangGuard);
    });

    const std::optional<VCSTestSupport::ChildTreePids> pids =
        VCSTestSupport::WaitForPidFile(pidFile, Tests::kHangGuard);
    ASSERT_TRUE(pids.has_value()) << "child-tree fixture did not write its pid file in time";
    VCSTestSupport::WatchedProcess child(pids->Child);
    VCSTestSupport::WatchedProcess grandchild(pids->Grandchild);

    const auto stopStart = Clock::now();
    poller.Stop();
    const auto stopElapsed = Clock::now() - stopStart;

    EXPECT_LT(stopElapsed, Tests::kHangGuard) << "poller.Stop() waited for the command; this bound is a hang guard";
    EXPECT_FALSE(commandResult.success);
    EXPECT_EQ(commandResult.stopReason, VCSCommandExecutor::StopReason::Cancelled);
    EXPECT_TRUE(child.WaitUntilDead(Tests::kHangGuard)) << "child survived poller.Stop()";
    EXPECT_TRUE(grandchild.WaitUntilDead(Tests::kHangGuard)) << "grandchild survived poller.Stop()";
}

TEST(VCSStatusPollerTests, HostDestructorCancelsRunningVCSCommandAndTerminatesDescendants)
{
    const std::filesystem::path probe = VCSTestSupport::ProcessStreamProbePath();
    ASSERT_FALSE(probe.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(probe)) << probe.string();

    const TestUtils::ScopedTempDir directory(TestUtils::MakeUniqueTempDirectory("vcs-host-dtor-cmd"));
    const std::filesystem::path pidFile = directory.Path() / "pids.txt";
    JobSystem::WorkStealingThreadPool pool(2);
    VCSCommandExecutor::Result commandResult;
    VCSStatusPoller poller;
    poller.SetIntervalSeconds(kNeverSeconds);
    auto host = std::make_unique<VCSStatusPollHost>(pool);
    poller.Start(*host, "Test Status", [&probe, &directory, &pidFile, &commandResult] {
        commandResult = VCSCommandExecutor::Execute(
            probe, directory.Path(),
            {"child-tree", std::to_string(VCSTestSupport::kOutlivesTheHangGuard.count()), PathToUtf8(pidFile)},
            true, {}, VCSTestSupport::kOutlivesTheHangGuard);
    });

    const std::optional<VCSTestSupport::ChildTreePids> pids =
        VCSTestSupport::WaitForPidFile(pidFile, Tests::kHangGuard);
    ASSERT_TRUE(pids.has_value()) << "child-tree fixture did not write its pid file in time";
    VCSTestSupport::WatchedProcess child(pids->Child);
    VCSTestSupport::WatchedProcess grandchild(pids->Grandchild);

    const auto destroyStart = Clock::now();
    host.reset();
    const auto destroyElapsed = Clock::now() - destroyStart;

    EXPECT_LT(destroyElapsed, Tests::kHangGuard)
        << "~VCSStatusPollHost() waited for the command; this bound is a hang guard";
    EXPECT_FALSE(commandResult.success);
    EXPECT_EQ(commandResult.stopReason, VCSCommandExecutor::StopReason::Cancelled);
    EXPECT_TRUE(child.WaitUntilDead(Tests::kHangGuard)) << "child survived ~VCSStatusPollHost()";
    EXPECT_TRUE(grandchild.WaitUntilDead(Tests::kHangGuard)) << "grandchild survived ~VCSStatusPollHost()";
}

} // namespace GameEngine
