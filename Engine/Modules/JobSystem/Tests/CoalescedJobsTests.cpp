// CoalescedJobs: one job a key, the newest request wins. A gate inside a job holds it; no test waits on wall time.
// Each test declares what its jobs touch before the pool, so the pool joins its workers before that goes.

#include "JobSystem/CoalescedJobs.h"
#include "JobSystem/JobChannel.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <utility>
#include <vector>

namespace {

using Jobs = JobSystem::CoalescedJobs<int, int>;
using Delivered = std::vector<std::pair<int, int>>;
constexpr int kKey = 7;
constexpr int kOtherKey = 9;

// Holds each job that waits on it until Open.
class Gate
{
  public:
    void Wait() const { m_Opened.wait(); }
    void Open() { m_Open.set_value(); }

  private:
    std::promise<void> m_Open;
    std::shared_future<void> m_Opened = m_Open.get_future().share();
};

// What a request's makeJob and its job did, as the test reads them.
struct Probe
{
    std::atomic<int> Built{0};
    std::atomic<int> Ran{0};
    std::atomic<bool> SawAbort{false};
    std::thread::id BuiltOn;
};

// A makeJob that records its run in `probe` and builds a job that returns `value`, held by `gate` when given.
JobSystem::Function<Jobs::Job()> MakeJob(Probe& probe, int value, const Gate* gate = nullptr)
{
    return [&probe, value, gate] {
        probe.Built.fetch_add(1);
        probe.BuiltOn = std::this_thread::get_id();
        return Jobs::Job([&probe, value, gate](const std::atomic<bool>& abort) {
            if (gate) gate->Wait();
            probe.SawAbort.store(abort.load());
            probe.Ran.fetch_add(1);
            return value;
        });
    };
}

// One update that makes no request: takes the finished results, then starts the waiting requests.
Delivered Take(Jobs& jobs)
{
    Delivered delivered;
    jobs.TakeFinished([&delivered](const int& key, int&& value) { delivered.emplace_back(key, value); });
    jobs.StartWaitingRequests();
    return delivered;
}

TEST(CoalescedJobs, OneRunningPerKeyNewerRequestReplacesQueued)
{
    Gate gate;
    Probe first, replaced, newest;
    JobSystem::WorkStealingThreadPool pool(2);
    Jobs jobs;
    jobs.Request(pool, kKey, MakeJob(first, 1, &gate));
    jobs.Request(pool, kKey, MakeJob(replaced, 2));
    jobs.Request(pool, kKey, MakeJob(newest, 3));
    gate.Open();
    jobs.WaitForRunningJobsForTests();
    EXPECT_EQ(first.Ran.load() + replaced.Ran.load() + newest.Ran.load(), 1) << "a second job of the key ran";

    EXPECT_EQ(Take(jobs), (Delivered{{kKey, 1}}));
    jobs.WaitForRunningJobsForTests();
    EXPECT_EQ(Take(jobs), (Delivered{{kKey, 3}}));
    EXPECT_EQ(Take(jobs), Delivered{}) << "a result was delivered twice";
    EXPECT_EQ(replaced.Ran.load(), 0);
}

TEST(CoalescedJobs, ReplacedRequestNeverBuildsInputs)
{
    Gate gate;
    Probe first, replaced, newest;
    JobSystem::WorkStealingThreadPool pool(1);
    Jobs jobs;
    jobs.Request(pool, kKey, MakeJob(first, 1, &gate));
    EXPECT_EQ(first.Built.load(), 1) << "a request on an idle key did not build at once";
    jobs.Request(pool, kKey, MakeJob(replaced, 2));
    jobs.Request(pool, kKey, MakeJob(newest, 3));
    EXPECT_EQ(newest.Built.load(), 0) << "a waiting request built its inputs before it started";
    gate.Open();
    jobs.WaitForRunningJobsForTests();
    Take(jobs);

    EXPECT_EQ(replaced.Built.load(), 0) << "the replaced request built its inputs";
    EXPECT_EQ(newest.Built.load(), 1);
    EXPECT_EQ(first.BuiltOn, std::this_thread::get_id());
    EXPECT_EQ(newest.BuiltOn, std::this_thread::get_id()) << "a waiting request built its inputs off the caller";
    jobs.WaitForRunningJobsForTests();
}

TEST(CoalescedJobs, FinishedResultOfForgottenKeyIsDelivered)
{
    Probe forgotten, asked, again;
    JobSystem::WorkStealingThreadPool pool(2);
    Jobs jobs;
    jobs.Request(pool, kKey, MakeJob(forgotten, 1));
    jobs.Request(pool, kOtherKey, MakeJob(asked, 2));
    jobs.WaitForRunningJobsForTests();

    EXPECT_EQ(Take(jobs), (Delivered{{kKey, 1}, {kOtherKey, 2}}));
    jobs.Request(pool, kKey, MakeJob(again, 3));
    EXPECT_EQ(again.Built.load(), 1) << "the delivered key was not freed";
    jobs.WaitForRunningJobsForTests();
}

TEST(CoalescedJobs, RefusedJobFreesItsKey)
{
    Probe refused, next;
    JobSystem::WorkStealingThreadPool closed(1);
    closed.Shutdown();
    JobSystem::WorkStealingThreadPool pool(1);
    Jobs jobs;
    jobs.Request(closed, kKey, MakeJob(refused, 1));
    EXPECT_TRUE(jobs.IsBusy(kKey)) << "a requested key is not busy before the take";
    EXPECT_EQ(Take(jobs), Delivered{});
    EXPECT_FALSE(jobs.IsBusy(kKey)) << "the refused job keeps its key busy after the take";
    jobs.Request(closed, kKey, MakeJob(refused, 1));
    jobs.Request(pool, kKey, MakeJob(next, 2));
    EXPECT_EQ(next.Built.load(), 0);
    EXPECT_TRUE(jobs.IsBusy(kKey)) << "the refused job's end is not taken yet";

    EXPECT_EQ(Take(jobs), Delivered{});
    EXPECT_EQ(refused.Ran.load(), 0);
    EXPECT_EQ(next.Built.load(), 1) << "the refused job kept its key";
    jobs.WaitForRunningJobsForTests();
    EXPECT_TRUE(jobs.IsBusy(kKey)) << "a job that ended was free before its result was taken";
    EXPECT_EQ(Take(jobs), (Delivered{{kKey, 2}}));
    EXPECT_FALSE(jobs.IsBusy(kKey)) << "a delivered key stayed busy";
}

// TakeFinished counts every job that ended: one with a result and one the pool refused.
TEST(CoalescedJobs, TakeFinishedCountsTheJobsThatEndedWithOrWithoutAResult)
{
    Probe refused, finished;
    JobSystem::WorkStealingThreadPool closed(1);
    closed.Shutdown();
    JobSystem::WorkStealingThreadPool pool(1);
    Jobs jobs;
    jobs.Request(closed, kKey, MakeJob(refused, 1));
    jobs.Request(pool, kOtherKey, MakeJob(finished, 2));
    jobs.WaitForRunningJobsForTests();

    Delivered delivered;
    const std::size_t ended =
        jobs.TakeFinished([&delivered](const int& key, int&& value) { delivered.emplace_back(key, value); });
    jobs.StartWaitingRequests();
    EXPECT_EQ(ended, 2u);
    EXPECT_EQ(delivered, (Delivered{{kOtherKey, 2}}));
    EXPECT_EQ(jobs.TakeFinished([](const int&, int&&) {}), 0u) << "an idle take counted a job";
    jobs.StartWaitingRequests();
}

TEST(CoalescedJobs, AbortedKeyDeliversNothing)
{
    Gate gate;
    std::promise<void> started;
    Probe running, waiting, notStarted, after;
    JobSystem::WorkStealingThreadPool pool(1);
    Jobs jobs;
    jobs.Request(pool, kKey, [&] {
        running.Built.fetch_add(1);
        return Jobs::Job([&](const std::atomic<bool>& abort) {
            started.set_value();
            gate.Wait();
            running.SawAbort.store(abort.load());
            return 1;
        });
    });
    started.get_future().wait();
    jobs.Request(pool, kKey, MakeJob(waiting, 2));
    jobs.Request(pool, kOtherKey, MakeJob(notStarted, 4)); // queued behind the held worker
    jobs.Abort(kKey);
    jobs.AbortAll();
    gate.Open();
    jobs.WaitForRunningJobsForTests();

    EXPECT_TRUE(running.SawAbort.load()) << "the running job was not flagged";
    EXPECT_EQ(notStarted.Ran.load(), 0) << "an aborted job the pool had not started ran";
    EXPECT_EQ(Take(jobs), Delivered{});
    EXPECT_EQ(waiting.Built.load(), 0) << "the aborted key's waiting request started";
    jobs.Request(pool, kKey, MakeJob(after, 3));
    EXPECT_EQ(after.Built.load(), 1) << "the aborted key did not free when its job ended";
    jobs.WaitForRunningJobsForTests();
    EXPECT_EQ(Take(jobs), (Delivered{{kKey, 3}}));
}

// A pool with no worker runs a job inside the call that starts it: Request on an idle key, StartWaitingRequests for
// a waiting request. The next TakeFinished delivers it.
TEST(CoalescedJobs, InlinePoolRunsTheJobWhereItStartsAndTheNextTakeDeliversIt)
{
    Probe first, waiting;
    JobSystem::WorkStealingThreadPool pool(0);
    Jobs jobs;
    jobs.Request(pool, kKey, MakeJob(first, 1));
    EXPECT_EQ(first.Ran.load(), 1);
    jobs.Request(pool, kKey, MakeJob(waiting, 2));
    EXPECT_EQ(waiting.Ran.load(), 0) << "a request for a key with an untaken result started";

    EXPECT_EQ(Take(jobs), (Delivered{{kKey, 1}}));
    EXPECT_EQ(waiting.Ran.load(), 1);
    EXPECT_EQ(Take(jobs), (Delivered{{kKey, 2}}));
}

TEST(CoalescedJobs, ARequestMadeWhileDeliveringStartsAfterTheDeliveries)
{
    Probe first, fromDeliver;
    int builtDuringDeliver = -1;
    JobSystem::WorkStealingThreadPool pool(0);
    Jobs jobs;
    jobs.Request(pool, kKey, MakeJob(first, 1));
    jobs.TakeFinished([&](const int&, int&&) {
        jobs.Request(pool, kOtherKey, MakeJob(fromDeliver, 5));
        builtDuringDeliver = fromDeliver.Built.load();
    });
    EXPECT_TRUE(jobs.IsBusy(kOtherKey)) << "a request that waits left its key free";
    jobs.StartWaitingRequests();

    EXPECT_EQ(builtDuringDeliver, 0) << "a request made inside deliver started at once";
    EXPECT_EQ(fromDeliver.Ran.load(), 1);
    EXPECT_EQ(Take(jobs), (Delivered{{kOtherKey, 5}}));
}

TEST(CoalescedJobs, AnEmptyJobLeavesTheKeyFree)
{
    Probe next;
    int inPlace = 0;
    JobSystem::WorkStealingThreadPool pool(1);
    Jobs jobs;
    jobs.Request(pool, kKey, [&inPlace] {
        ++inPlace;
        return Jobs::Job{};
    });
    jobs.Request(pool, kKey, MakeJob(next, 2));

    EXPECT_EQ(inPlace, 1);
    EXPECT_EQ(next.Built.load(), 1) << "a request that ran no job kept its key";
    jobs.WaitForRunningJobsForTests();
    EXPECT_EQ(Take(jobs), (Delivered{{kKey, 2}}));
}

// deliver may abort a key whose result is not delivered yet in the same call: that result is dropped, the key frees.
TEST(CoalescedJobs, AnAbortInsideDeliverDropsALaterFinishedKey)
{
    Probe first, aborted, again;
    JobSystem::WorkStealingThreadPool pool(2);
    Jobs jobs;
    jobs.Request(pool, kKey, MakeJob(first, 1));
    jobs.Request(pool, kOtherKey, MakeJob(aborted, 2));
    jobs.WaitForRunningJobsForTests();

    Delivered delivered;
    jobs.TakeFinished([&](const int& key, int&& value) {
        delivered.emplace_back(key, value);
        jobs.Abort(kOtherKey);
    });
    EXPECT_EQ(delivered, (Delivered{{kKey, 1}})) << "a key aborted inside deliver was delivered";
    jobs.Request(pool, kOtherKey, MakeJob(again, 3));
    EXPECT_EQ(again.Built.load(), 1) << "the key aborted inside deliver did not free";
    jobs.WaitForRunningJobsForTests();
}

// An aborted job keeps its key until it ends, so a request made meanwhile waits: two jobs of a key never run.
TEST(CoalescedJobs, AnAbortedKeyStaysBusyUntilItsJobEnds)
{
    Gate gate;
    std::promise<void> started;
    Probe next;
    JobSystem::WorkStealingThreadPool pool(2);
    Jobs jobs;
    jobs.Request(pool, kKey, [&] {
        return Jobs::Job([&](const std::atomic<bool>&) {
            started.set_value();
            gate.Wait();
            return 1;
        });
    });
    started.get_future().wait();
    jobs.Abort(kKey);
    EXPECT_EQ(Take(jobs), Delivered{});
    EXPECT_TRUE(jobs.IsBusy(kKey)) << "an aborted job that still runs freed its key";
    jobs.Request(pool, kKey, MakeJob(next, 2));
    EXPECT_EQ(next.Built.load(), 0) << "a request started while the aborted job of its key still ran";

    gate.Open();
    jobs.WaitForRunningJobsForTests();
    EXPECT_EQ(Take(jobs), Delivered{});
    EXPECT_EQ(next.Built.load(), 1);
    jobs.WaitForRunningJobsForTests();
    EXPECT_EQ(Take(jobs), (Delivered{{kKey, 2}}));
}

// A job that waits on a process belongs on a channel: its blocking threads, not the pool's workers, run it.
TEST(CoalescedJobs, AJobOfAChannelTakesNoWorkerOfThePool)
{
    Gate gate;
    std::promise<void> started;
    std::promise<void> workerRan;
    JobSystem::WorkStealingThreadPool pool(1);
    JobSystem::JobChannel channel(pool, {.Name = "CoalescedJobsTests", .MaxRunning = 1});
    JobSystem::CoalescedJobs<int, int, JobSystem::JobChannel> jobs;
    jobs.Request(channel, kKey, [&] {
        return JobSystem::Function<int(const std::atomic<bool>&)>([&](const std::atomic<bool>&) {
            started.set_value();
            gate.Wait();
            return 1;
        });
    });
    started.get_future().wait();
    pool.EnqueueWork([&workerRan] { workerRan.set_value(); });
    workerRan.get_future().wait();
    gate.Open();
    jobs.WaitForRunningJobsForTests();
    Delivered delivered;
    jobs.TakeFinished([&delivered](const int& key, int&& value) { delivered.emplace_back(key, value); });
    EXPECT_EQ(delivered, (Delivered{{kKey, 1}}));
}

TEST(CoalescedJobs, AbortAllAndWaitReturnsAfterTheRunningJobAndFreesTheKeys)
{
    Gate gate;
    std::promise<void> started, sawAbort, returned;
    Probe waiting, after;
    JobSystem::WorkStealingThreadPool pool(1);
    Jobs jobs;
    jobs.Request(pool, kKey, [&] {
        return Jobs::Job([&](const std::atomic<bool>& abort) {
            started.set_value();
            while (!abort.load()) std::this_thread::yield();
            sawAbort.set_value();
            gate.Wait();
            return 1;
        });
    });
    started.get_future().wait();
    jobs.Request(pool, kKey, MakeJob(waiting, 2));
    // The gate opens only after the call had time to return too early.
    std::future<bool> returnedEarly = std::async(std::launch::async, [&] {
        sawAbort.get_future().wait();
        const bool early = returned.get_future().wait_for(std::chrono::milliseconds(100)) == std::future_status::ready;
        gate.Open();
        return early;
    });
    jobs.AbortAllAndWait();
    returned.set_value();

    EXPECT_FALSE(returnedEarly.get()) << "the job still read what its owner is about to destroy";
    EXPECT_EQ(Take(jobs), Delivered{});
    EXPECT_EQ(waiting.Built.load(), 0);
    jobs.Request(pool, kKey, MakeJob(after, 3));
    EXPECT_EQ(after.Built.load(), 1) << "the key stayed busy";
    jobs.WaitForRunningJobsForTests();
    EXPECT_EQ(Take(jobs), (Delivered{{kKey, 3}}));
}

// A waiting request starts at StartWaitingRequests, once its key's job ended and was taken. A request made after
// TakeFinished starts at once and drops it, so the update's newest request is the one that runs.
TEST(CoalescedJobs, AWaitingRequestStartsOnlyAtStartWaitingRequestsAndARequestBeforeItReplacesIt)
{
    Gate gate;
    Probe first, replaced, newest;
    JobSystem::WorkStealingThreadPool pool(1);
    Jobs jobs;
    jobs.Request(pool, kKey, MakeJob(first, 1, &gate));
    jobs.Request(pool, kKey, MakeJob(replaced, 2));
    jobs.StartWaitingRequests();
    EXPECT_EQ(replaced.Built.load(), 0) << "a request started while its key's job ran";
    gate.Open();
    jobs.WaitForRunningJobsForTests();

    Delivered delivered;
    jobs.TakeFinished([&delivered](const int& key, int&& value) { delivered.emplace_back(key, value); });
    EXPECT_EQ(delivered, (Delivered{{kKey, 1}}));
    EXPECT_EQ(replaced.Built.load(), 0) << "TakeFinished started a waiting request";
    jobs.Request(pool, kKey, MakeJob(newest, 3));
    EXPECT_EQ(newest.Built.load(), 1) << "a request on a taken key waited";
    jobs.StartWaitingRequests();
    jobs.WaitForRunningJobsForTests();
    EXPECT_EQ(Take(jobs), (Delivered{{kKey, 3}}));
    jobs.WaitForRunningJobsForTests();
    EXPECT_EQ(Take(jobs), Delivered{}) << "the replaced request ran after the newest";
    EXPECT_EQ(replaced.Built.load(), 0);
}

#if GTEST_HAS_DEATH_TEST && !defined(NDEBUG)
// Takes results twice with a request left waiting on a free key: the contract's last step is skipped.
void TakeAgainWithoutStartingTheWaitingRequests()
{
    Probe first;
    Probe fromDeliver;
    JobSystem::WorkStealingThreadPool pool(0);
    Jobs jobs;
    jobs.Request(pool, kKey, MakeJob(first, 1));
    jobs.TakeFinished([&](const int&, int&&) { jobs.Request(pool, kOtherKey, MakeJob(fromDeliver, 5)); });
    jobs.TakeFinished([](const int&, int&&) {});
}

// Built where asserts are live: the test reads the assert's text from the child's stderr.
TEST(CoalescedJobsDeathTest, TakingAgainWithoutStartingTheWaitingRequestsAsserts)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(TakeAgainWithoutStartingTheWaitingRequests(),
                 "StartWaitingRequests was not called after TakeFinished");
}
#endif

} // namespace
