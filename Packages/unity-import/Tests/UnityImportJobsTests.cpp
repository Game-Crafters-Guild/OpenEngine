// The Unity import window's phases: on its job channel, one at a time, and a window torn down
// with a phase in flight cancels it and waits for its end.
#include "UnityImportJobs.h"

#include "JobSystem/WorkStealingThreadPool.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace {

using GameEngine::UnityImportJobs;
using JobSystem::WorkStealingThreadPool;

// For phases that do not throw.
void IgnoreFailure(const std::string&) {}

TEST(UnityImportJobs, APhaseRunsOnABlockingThreadOfTheChannelAndItsResultReachesTheCaller)
{
    WorkStealingThreadPool pool(2);
    struct Seen
    {
        bool InJob = false;
        bool OnComputeWorker = true;
        std::thread::id Thread;
        int Result = 0;
    };
    std::promise<Seen> done;
    std::future<Seen> seen = done.get_future();
    UnityImportJobs jobs;
    ASSERT_TRUE(jobs.Start(pool, [&pool, &done] {
        done.set_value({WorkStealingThreadPool::IsExecutingJob(), WorkStealingThreadPool::IsComputeWorkerOf(&pool),
                        std::this_thread::get_id(), 42});
    }, IgnoreFailure));
    ASSERT_EQ(seen.wait_for(10s), std::future_status::ready) << "the phase never ran";
    const Seen s = seen.get();
    EXPECT_TRUE(s.InJob) << "the phase ran on a thread the job system does not schedule";
    EXPECT_FALSE(s.OnComputeWorker) << "a phase that waits on the disk for minutes held a compute worker";
    EXPECT_NE(s.Thread, std::this_thread::get_id());
    EXPECT_EQ(s.Result, 42);
}

TEST(UnityImportJobs, APhaseStartedWhileOneRunsQueuesBehindItAndTheCallerDoesNotWait)
{
    WorkStealingThreadPool pool(2);
    std::promise<void> release;
    std::shared_future<void> gate = release.get_future().share();
    std::promise<void> firstStarted;
    std::future<void> firstStartedSeen = firstStarted.get_future();
    std::promise<void> secondDone;
    std::future<void> secondDoneSeen = secondDone.get_future();
    std::atomic<int> order{0};
    std::atomic<int> firstEnded{0};
    std::atomic<int> secondStarted{0};
    UnityImportJobs jobs;
    ASSERT_TRUE(jobs.Start(pool, [&] {
        firstStarted.set_value();
        gate.wait_for(3s);
        firstEnded = ++order;
    }, IgnoreFailure));
    ASSERT_EQ(firstStartedSeen.wait_for(10s), std::future_status::ready) << "the first phase never ran";
    ASSERT_TRUE(jobs.Start(pool, [&] {
        secondStarted = ++order;
        secondDone.set_value();
    }, IgnoreFailure));
    EXPECT_EQ(firstEnded.load(), 0) << "starting a phase waited for the phase in flight: the UI thread blocked";
    // Gives a second phase that is not held back the time to start.
    std::this_thread::sleep_for(200ms);
    EXPECT_EQ(secondStarted.load(), 0) << "the second phase started before the first ended";
    release.set_value();
    ASSERT_EQ(secondDoneSeen.wait_for(10s), std::future_status::ready) << "the second phase never ran";
    EXPECT_EQ(firstEnded.load(), 1);
    EXPECT_EQ(secondStarted.load(), 2);
}

TEST(UnityImportJobs, TeardownWithAPhaseInFlightCancelsItAndReturnsWhenItEnds)
{
    WorkStealingThreadPool pool(2);
    struct Shared
    {
        std::promise<void> Started;
        std::atomic<bool> SawCancel{false};
        std::atomic<bool> Ended{false};
    };
    auto shared = std::make_shared<Shared>();
    std::future<void> started = shared->Started.get_future();
    auto jobs = std::make_unique<UnityImportJobs>();
    const std::atomic<bool>* cancel = &jobs->CancelRequested();
    ASSERT_TRUE(jobs->Start(pool, [shared, cancel] {
        shared->Started.set_value();
        // Stands in for the converter, which reads the flag at each output line.
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (!cancel->load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        shared->SawCancel = cancel->load();
        std::this_thread::sleep_for(50ms);
        shared->Ended = true;
    }, IgnoreFailure));
    ASSERT_EQ(started.wait_for(10s), std::future_status::ready) << "the phase never ran";
    const auto t0 = std::chrono::steady_clock::now();
    jobs.reset();
    const auto waited = std::chrono::steady_clock::now() - t0;
    EXPECT_TRUE(shared->Ended.load()) << "the teardown returned while its phase still ran";
    EXPECT_TRUE(shared->SawCancel.load()) << "the teardown did not ask the phase to stop";
    EXPECT_LT(waited, 5s) << "the teardown waited past the phase's end";
}

TEST(UnityImportJobs, AStartAfterThePoolShutsDownIsRefusedAndThePhaseNeverRuns)
{
    // Declared before the pool: a phase that ran by mistake could still write it.
    std::atomic<bool> ran{false};
    WorkStealingThreadPool pool(1);
    UnityImportJobs jobs;
    ASSERT_TRUE(jobs.Start(pool, [] {}, IgnoreFailure));
    pool.Shutdown();
    EXPECT_FALSE(jobs.Start(pool, [&ran] { ran = true; }, IgnoreFailure)) << "a refused phase read as started: the window stays Busy";
    EXPECT_FALSE(ran.load());
}

TEST(UnityImportJobs, APhaseThatThrowsReachesItsFailureHookAndThePhasesAfterItStillRun)
{
    std::mutex mutex;
    std::vector<std::string> failures;
    const auto onFailed = [&mutex, &failures](const std::string& reason) {
        std::lock_guard<std::mutex> lock(mutex);
        failures.push_back(reason);
    };
    std::promise<void> lastRan;
    std::future<void> lastRanSeen = lastRan.get_future();
    WorkStealingThreadPool pool(2);
    UnityImportJobs jobs;
    ASSERT_TRUE(jobs.Start(pool, [] { throw std::runtime_error("the destination cannot be read"); }, onFailed));
    ASSERT_TRUE(jobs.Start(pool, [] { throw 7; }, onFailed));
    ASSERT_TRUE(jobs.Start(pool, [&lastRan] { lastRan.set_value(); }, onFailed));
    ASSERT_EQ(lastRanSeen.wait_for(10s), std::future_status::ready) << "a phase that threw stopped the phases after it";
    jobs.CancelAndWait();
    std::lock_guard<std::mutex> lock(mutex);
    ASSERT_EQ(failures.size(), 2u) << "a phase that threw never reached its failure hook: the window stays Busy";
    EXPECT_EQ(failures[0], "the destination cannot be read");
    EXPECT_EQ(failures[1], "a throw that is not a std::exception");
}

} // namespace
