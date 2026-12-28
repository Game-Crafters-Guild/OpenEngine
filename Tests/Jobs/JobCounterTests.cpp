// Slice-5 JobCounter + participating-Wait coverage.
//
// Covers: zero-crossing memory ordering, exception-decrements, the
// stack-lifetime (UAF-pattern) churn, reuse across waves, filtered
// participation (workers execute ONLY same-counter tasks), nested
// counters, external-thread joins, Run-vs-Shutdown, and the slice-1-pattern
// strand detector across the consumption path (backstop past the hang guard).

#include "JobSystem/JobChannel.h"
#include "JobSystem/JobCounter.h"
#include "JobSystem/ParallelAlgorithms.h"
#include "JobSystem/TaskSlabPool.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/ScopedAllocationRecord.h"

#include "HeldWorkers.h"
#include "LatencyBudget.h"
#include "LostWakeGuard.h"
#include "TestPlatform.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace GameEngine::Tests {

namespace {

using SteadyClock = std::chrono::steady_clock;

double ElapsedUs(SteadyClock::time_point t0, SteadyClock::time_point t1)
{
    return std::chrono::duration<double, std::micro>(t1 - t0).count();
}

void BusyWaitUs(int us)
{
    if (us <= 0)
        return;
    const auto deadline = SteadyClock::now() + std::chrono::microseconds(us);
    while (SteadyClock::now() < deadline)
    {
        std::this_thread::yield();
    }
}

// Deadline for one parked-waiter handshake. A genuine lost wakeup pins the
// waiter forever; a saturated CI box merely stretches legitimate iterations
// (join latency is scheduling-bound, condvar-shaped — see the PR #342 wedge
// triage), so the deadline scales with GE_TEST_DEADLINE_SCALE (integer
// multiplier, default 1).
std::chrono::seconds ParkedWaiterDeadline()
{
    long scale = 1;
    if (const char* env = std::getenv("GE_TEST_DEADLINE_SCALE"))
    {
        scale = std::max(1L, std::strtol(env, nullptr, 10));
    }
    return std::chrono::seconds(30 * scale);
}

} // namespace

// F16: task writes happen-before Wait() returns (fetch_sub acq_rel + waiter
// acquire over the release sequence). Every slot written by a task must be
// visible to the joining thread, across many waves.
TEST(JobCounterTest, ZeroCrossingPublishesTaskWrites)
{
    JobSystem::WorkStealingThreadPool pool(4);

    constexpr int kWaves = 500;
    constexpr int kTasks = 16;
    std::vector<uint64_t> slots(kTasks, 0);

    for (int wave = 1; wave <= kWaves; ++wave)
    {
        JobSystem::JobCounter counter;
        for (int t = 0; t < kTasks; ++t)
        {
            // Plain non-atomic writes: visibility is carried by the counter.
            pool.Run([&slots, t, wave] { slots[t] = static_cast<uint64_t>(wave); }, counter);
        }
        pool.Wait(counter);
        for (int t = 0; t < kTasks; ++t)
        {
            ASSERT_EQ(slots[t], static_cast<uint64_t>(wave))
                << "task write not visible after Wait (wave " << wave << ", slot " << t << ")";
        }
        EXPECT_TRUE(counter.IsZero());
        EXPECT_FALSE(counter.HasAnyFailed());
    }
}

// F16: exceptions ALWAYS decrement (scope guard in the envelope). A throwing
// task must release the waiter, and F19's sticky flag must be set by the time
// the Wait it releases returns.
TEST(JobCounterTest, ThrowingTaskStillReleasesWaiter)
{
    JobSystem::WorkStealingThreadPool pool(4);

    JobSystem::JobCounter counter;
    std::atomic<int> ran{0};
    for (int t = 0; t < 8; ++t)
    {
        pool.Run(
            [&ran, t]
            {
                ran.fetch_add(1, std::memory_order_relaxed);
                if ((t % 2) == 0)
                {
                    throw std::runtime_error("intentional test failure");
                }
            },
            counter);
    }
    pool.Wait(counter); // hangs here if an exception skipped a decrement
    EXPECT_EQ(ran.load(), 8);
    EXPECT_TRUE(counter.IsZero());
    EXPECT_TRUE(counter.HasAnyFailed()); // F19 sticky, no per-task attribution
}

// Decrement contract: once per counted unit, on any thread, after the
// matching Add. A driver's completion thread that is not a pool thread
// releases the waiter exactly as a pool task's envelope does.
TEST(JobCounterTest, DecrementFromAForeignThreadReleasesWait)
{
    JobSystem::WorkStealingThreadPool pool(2);

    constexpr int kUnits = 3;
    JobSystem::JobCounter counter;
    counter.Add(kUnits);

    int completed = 0; // plain write: visibility is carried by the counter
    std::thread driver(
        [&counter, &completed]
        {
            for (int unit = 0; unit < kUnits; ++unit)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                ++completed;
                counter.Decrement();
            }
        });

    pool.Wait(counter); // parks until the driver's last Decrement
    EXPECT_EQ(completed, kUnits);
    EXPECT_TRUE(counter.IsZero());
    driver.join();
}

// The stack-lifetime UAF pattern (binding rationale carried over from the
// pre-slice-5 ParallelAlgorithms barrier): the counter is destroyed the
// instant Wait() returns, so the last decrementer must already be out of the
// counter's mutex by then. A violation shows up as a crash / assert / ASan
// report under this churn.
TEST(JobCounterTest, StackLifetimeChurn)
{
    JobSystem::WorkStealingThreadPool pool(4);

    constexpr int kIterations = 20000;
    std::atomic<uint64_t> sink{0};
    for (int i = 0; i < kIterations; ++i)
    {
        JobSystem::JobCounter counter; // stack-owned, destroyed immediately after Wait
        for (int t = 0; t < 2; ++t)
        {
            pool.Run([&sink] { sink.fetch_add(1, std::memory_order_relaxed); }, counter);
        }
        pool.Wait(counter);
    }
    EXPECT_EQ(sink.load(), static_cast<uint64_t>(kIterations) * 2);
}

// Reuse across waves: one counter, many Add/Run/Wait cycles, including
// Add()/Decrement() used directly as a bare barrier (the ParallelAlgorithms
// shape) between Run-based waves.
TEST(JobCounterTest, ReuseAcrossWaves)
{
    JobSystem::WorkStealingThreadPool pool(4);

    JobSystem::JobCounter counter;
    std::atomic<int> total{0};

    for (int wave = 0; wave < 100; ++wave)
    {
        const int fanout = 1 + (wave % 7);
        for (int t = 0; t < fanout; ++t)
        {
            pool.Run([&total] { total.fetch_add(1, std::memory_order_relaxed); }, counter);
        }
        pool.Wait(counter);
        ASSERT_TRUE(counter.IsZero());

        // Bare-barrier wave through the same counter (Add before publish, F16).
        counter.Add(1);
        pool.EnqueueWork(
            [&total, &counter]
            {
                total.fetch_add(1, std::memory_order_relaxed);
                counter.Decrement();
            });
        pool.Wait(counter);
        ASSERT_TRUE(counter.IsZero());
    }
    EXPECT_GT(total.load(), 0);
}

namespace {

// Which thread asked: a worker of the pool by its worker id, the test thread or another thread.
std::string NameAskingThread(std::thread::id thread, std::thread::id testThread,
                             std::span<const std::thread::id> workerThreads)
{
    for (size_t worker = 0; worker < workerThreads.size(); ++worker)
    {
        if (thread == workerThreads[worker])
            return "pool worker " + std::to_string(worker);
    }
    return thread == testThread ? "the test thread" : "another thread";
}

// One line for each request the record holds: its size and the thread that asked. `counted` is
// the scope's count; the counted requests that the record does not hold are given as a number.
std::string DescribeRecordedRequests(const Memory::Testing::ScopedAllocationRecord& record, std::uint64_t counted,
                                     std::thread::id testThread, std::span<const std::thread::id> workerThreads)
{
    // Read once: a worker still in the hook can claim a slot while the lines are built.
    const std::uint32_t recorded = record.RecordedCount();
    std::string lines;
    for (std::uint32_t i = 0; i < recorded; ++i)
    {
        const Memory::Testing::ScopedAllocationRecord::Request request = record.At(i);
        lines += "request " + std::to_string(i + 1) + ": ";
        // A claimed slot reads 0 bytes until its thread, still inside the allocation hook, writes it.
        if (request.Bytes == 0)
            lines += "not written yet (its thread is still in the allocation hook)\n";
        else
            lines += std::to_string(request.Bytes) + " bytes, asked by " +
                     NameAskingThread(request.Thread, testThread, workerThreads) + "\n";
    }
    if (counted > recorded)
        lines += std::to_string(counted - recorded) + " counted requests not recorded (past the record's " +
                 std::to_string(Memory::Testing::ScopedAllocationRecord::kCapacity) + ", or not claimed yet)\n";
    return lines;
}

// The forks from one WaitUntilEveryQueueIsEmpty to the next in the counted loops of the fork tests. They publish 128
// queue visits, which fit in the blocks that a lane starts with.
constexpr int kForksPerWait = 16;

// Returns when each published task has left its queue, so no worker holds a slot of a queue: the counts go down after
// the slot is free. A worker that stalls with a slot makes the publishers take blocks (LaneQueues), which is not the
// steady state that a test counts. A job can call it: a task that runs is not counted.
void WaitUntilEveryQueueIsEmpty(const JobSystem::WorkStealingThreadPool& pool)
{
    while (pool.GetApproximateQueueSize() != 0 || pool.GetBackgroundQueuedForTests() != 0)
        std::this_thread::yield();
}

// Flags and results of AskOnAWorkerWhenTheWindowOpens.
struct WorkerAsk
{
    std::atomic<bool> WindowOpen{false};
    std::atomic<bool> Asked{false};
    size_t WorkerId = 0;
    void* Block = nullptr;
};

// Asks for `bytes` once the window opens, on the worker that runs it: stores the worker's id and
// its thread in `workerThreads`, keeps the block, then sets `Asked`.
void AskOnAWorkerWhenTheWindowOpens(const JobSystem::WorkStealingThreadPool& pool, size_t bytes, WorkerAsk& ask,
                                    std::span<std::thread::id> workerThreads)
{
    while (!ask.WindowOpen.load(std::memory_order_acquire))
        std::this_thread::yield();
    ask.WorkerId = pool.GetCurrentWorkerId();
    if (ask.WorkerId < workerThreads.size())
        workerThreads[ask.WorkerId] = std::this_thread::get_id();
    ask.Block = ::operator new(bytes);
    ask.Asked.store(true, std::memory_order_release);
}

} // namespace

// The fork test's failure message names each request: one request of a known size on a worker
// and one on the test thread, inside a process window, read back as two lines.
TEST(JobCounterTest, ForkAllocationMessageNamesEachRequestBySizeAndThread)
{
    constexpr size_t kTestThreadBytes = 1037;
    constexpr size_t kWorkerBytes = 2053;
    constexpr size_t kWorkers = 1;

    JobSystem::WorkStealingThreadPool pool(kWorkers);
    // A worker's first job releases its slab after the body, which builds the worker's producer in
    // the slab freelist; the second job starts after that release.
    for (int warmup = 0; warmup < 2; ++warmup)
    {
        std::atomic<bool> ran{false};
        pool.EnqueueWork([&ran] { ran.store(true, std::memory_order_release); });
        while (!ran.load(std::memory_order_acquire))
            std::this_thread::yield();
    }
    std::array<std::thread::id, kWorkers> workerThreads{};
    WorkerAsk ask;
    // The test thread never waits on the pool, so a worker runs this job.
    pool.EnqueueWork([&pool, &ask, &workerThreads]
                     { AskOnAWorkerWhenTheWindowOpens(pool, kWorkerBytes, ask, workerThreads); });

    const Memory::Testing::ScopedAllocationRecord record;
    std::uint64_t counted = 0;
    void* testThreadRequest = nullptr;
    {
        const Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
        testThreadRequest = ::operator new(kTestThreadBytes);
        ask.WindowOpen.store(true, std::memory_order_release);
        while (!ask.Asked.load(std::memory_order_acquire))
            std::this_thread::yield();
        counted = allocations.Count();
    }
    ::operator delete(testThreadRequest);
    ::operator delete(ask.Block);

    ASSERT_LT(ask.WorkerId, kWorkers) << "the job ran on a thread that is not a worker of the pool";
    EXPECT_EQ(counted, 2u);
    EXPECT_EQ(DescribeRecordedRequests(record, counted, std::this_thread::get_id(), workerThreads),
              "request 1: " + std::to_string(kTestThreadBytes) + " bytes, asked by the test thread\nrequest 2: " +
                  std::to_string(kWorkerBytes) + " bytes, asked by pool worker " + std::to_string(ask.WorkerId) + "\n");
}

// Every ECS wave and parallel query forks on a fresh stack counter. Its tagged
// queue is recycled whole, so after warmup a fork on a fresh counter
// allocates nothing. The allocation counter sees the queue object and, through
// JobSystem::QueueAllocationTraits, the queue's blocks, producer and block
// index, so a fork that constructs or grows a queue reads nonzero.
//
// A thread's first slab release builds its producer in the slab freelist, a
// one-time allocation per thread. The waiting test thread runs most of its own
// jobs, so a worker can reach its first release late; the warm-up lasts until
// every worker has released a slab, which its jobs do before marking it primed.
// A nonzero count prints the size and the asking thread of each request.
TEST(JobCounterTest, ForkOnAFreshCounterAllocatesNothingAfterWarmup)
{
    constexpr int kWarmup = 1000;
    constexpr int kForks = 10000;
    constexpr int kFanout = 8;
    constexpr size_t kWorkers = 4;

    JobSystem::WorkStealingThreadPool pool(kWorkers);
    std::atomic<uint64_t> sink{0};
    std::array<std::atomic<bool>, kWorkers> primed{};
    std::array<std::thread::id, kWorkers> workerThreads{};
    auto fork = [&pool, &sink, &primed, &workerThreads](bool prime)
    {
        JobSystem::JobCounter counter;
        for (int t = 0; t < kFanout; ++t)
        {
            pool.Run([&pool, &sink, &primed, &workerThreads, prime]
                     {
                         sink.fetch_add(1, std::memory_order_relaxed);
                         if (const size_t worker = pool.GetCurrentWorkerId(); prime && worker < primed.size())
                         {
                             JobSystem::Detail::ReleaseTaskSlab(JobSystem::Detail::AcquireTaskSlab());
                             workerThreads[worker] = std::this_thread::get_id();
                             primed[worker].store(true, std::memory_order_release);
                         }
                     },
                     counter);
        }
        pool.Wait(counter);
    };
    const auto everyWorkerPrimed = [&primed]
    { return std::all_of(primed.begin(), primed.end(), [](const std::atomic<bool>& p) { return p.load(std::memory_order_acquire); }); };

    int warmups = 0;
    const SteadyClock::time_point deadline = SteadyClock::now() + ParkedWaiterDeadline();
    while (warmups < kWarmup || (!everyWorkerPrimed() && SteadyClock::now() < deadline))
    {
        fork(true);
        ++warmups;
    }
    ASSERT_TRUE(everyWorkerPrimed()) << "a worker ran none of the warm-up's jobs";
    const Memory::Testing::ScopedAllocationRecord record;
    std::uint64_t forkAllocations = 0;
    {
        const Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
        for (int i = 0; i < kForks; ++i)
        {
            if (i % kForksPerWait == 0)
                WaitUntilEveryQueueIsEmpty(pool);
            fork(false);
        }
        forkAllocations = allocations.Count();
    }

    const double allocsPerFork = static_cast<double>(forkAllocations) / kForks;
    std::printf("[JobCounterAlloc] %.3f heap allocs per fresh-counter fork of %d\n", allocsPerFork,
                kFanout);
    EXPECT_EQ(sink.load(), static_cast<uint64_t>(warmups + kForks) * kFanout);
    // Sizes as measured on macOS arm64, DebugFast, libc++ (other platforms can differ by padding): 328 is one
    // more job queue block; about 1,060 to 1,080 is a queue's block index doubling to 64 entries; 128 is a task
    // slab; 656, 656, 136 and 551 together are a new counter queue.
    EXPECT_EQ(forkAllocations, 0u) << DescribeRecordedRequests(record, forkAllocations, std::this_thread::get_id(),
                                                               workerThreads);
}

namespace {

// The shared pool's slot count (kSharedTaggedJobsSlots in JobCounter.cpp).
constexpr int kSharedTaggedJobsSlots = 64;

// Forks once on each of kSharedTaggedJobsSlots counters held alive together,
// so they take this thread's cached queue and every pooled one before any is
// constructed, then releases them all; returns the operator-new calls made on
// every thread meanwhile.
// Each counter's last user drops here: the first released is cached on this
// thread and the rest are pooled.
unsigned long long ForkOnEveryPooledQueue(JobSystem::WorkStealingThreadPool& pool)
{
    constexpr auto kStubRetireWait = std::chrono::milliseconds(50);

    const Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
    {
        std::array<JobSystem::JobCounter, kSharedTaggedJobsSlots> counters;
        for (JobSystem::JobCounter& counter : counters)
        {
            pool.Run([] {}, counter);
            pool.Wait(counter);
        }
        std::this_thread::sleep_for(kStubRetireWait);
    }
    return allocations.Count();
}

std::string ForkLaneName(const ::testing::TestParamInfo<JobSystem::JobPriority>& info)
{
    switch (info.param)
    {
        case JobSystem::JobPriority::Awaited:
            return "Awaited";
        case JobSystem::JobPriority::Background:
            return "Background";
        case JobSystem::JobPriority::Normal:
            break;
    }
    return "Normal";
}

} // namespace

// A Run made inside a job forks from a worker, into the lane of that job. After the warm-up of the test above
// (forks from this thread only) and with every shared queue pooled, a fork on a fresh counter from a worker
// allocates nothing in any lane.
class JobCounterForkFromAWorkerTest : public ::testing::TestWithParam<JobSystem::JobPriority>
{
};

INSTANTIATE_TEST_SUITE_P(Lanes, JobCounterForkFromAWorkerTest,
                         ::testing::Values(JobSystem::JobPriority::Normal, JobSystem::JobPriority::Awaited,
                                           JobSystem::JobPriority::Background),
                         ForkLaneName);

TEST_P(JobCounterForkFromAWorkerTest, AllocatesNothingAfterWarmup)
{
    constexpr int kWarmup = 1000;
    constexpr int kForks = 2000;
    constexpr int kFanout = 8;
    constexpr size_t kWorkers = 4;
    const JobSystem::JobPriority lane = GetParam();

    JobSystem::WorkStealingThreadPool pool(kWorkers);
    std::atomic<uint64_t> sink{0};
    std::array<std::atomic<bool>, kWorkers> primed{};
    const auto fork = [&pool, &sink, &primed](bool prime)
    {
        JobSystem::JobCounter counter;
        for (int t = 0; t < kFanout; ++t)
        {
            pool.Run([&pool, &sink, &primed, prime]
                     {
                         sink.fetch_add(1, std::memory_order_relaxed);
                         if (const size_t worker = pool.GetCurrentWorkerId(); prime && worker < primed.size())
                         {
                             JobSystem::Detail::ReleaseTaskSlab(JobSystem::Detail::AcquireTaskSlab());
                             primed[worker].store(true, std::memory_order_release);
                         }
                     },
                     counter);
        }
        pool.Wait(counter);
    };
    // One job type for the warm-up and the counted jobs, so that both take the same envelope. A worker runs the
    // job from the lane under test, and its Run publishes into that lane.
    std::atomic<int> forksFromAWorker{0};
    std::atomic<int> jobsDone{0};
    const auto makeJob = [&pool, &fork, &forksFromAWorker, &jobsDone](bool forks)
    {
        return [&pool, &fork, &forksFromAWorker, &jobsDone, forks]
        {
            if (forks)
            {
                if (pool.GetCurrentWorkerId() < kWorkers)
                    forksFromAWorker.fetch_add(1, std::memory_order_relaxed);
                fork(false);
            }
            jobsDone.fetch_add(1, std::memory_order_release);
        };
    };
    int jobs = 0;
    const auto runJob = [&pool, &makeJob, &jobsDone, &jobs, lane](bool forks)
    {
        pool.EnqueueWork(makeJob(forks), lane);
        ++jobs;
        while (jobsDone.load(std::memory_order_acquire) != jobs)
        {
            std::this_thread::yield();
        }
    };
    const auto everyWorkerPrimed = [&primed]
    { return std::all_of(primed.begin(), primed.end(), [](const std::atomic<bool>& p) { return p.load(std::memory_order_acquire); }); };

    int warmups = 0;
    const SteadyClock::time_point deadline = SteadyClock::now() + ParkedWaiterDeadline();
    while (warmups < kWarmup || (!everyWorkerPrimed() && SteadyClock::now() < deadline))
    {
        fork(true);
        runJob(false);
        ++warmups;
    }
    ASSERT_TRUE(everyWorkerPrimed()) << "a worker ran none of the warm-up's jobs";
    ForkOnEveryPooledQueue(pool);
    std::uint64_t forkAllocations = 0;
    {
        const Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
        for (int i = 0; i < kForks; ++i)
        {
            if (i % kForksPerWait == 0)
                WaitUntilEveryQueueIsEmpty(pool);
            runJob(true);
        }
        forkAllocations = allocations.Count();
    }

    EXPECT_EQ(forksFromAWorker.load(), kForks);
    EXPECT_EQ(sink.load(), static_cast<uint64_t>(warmups + kForks) * kFanout);
    EXPECT_EQ(forkAllocations, 0u) << "heap allocations over " << kForks << " forks from a job on a worker";
}

// A pool thread's producer in a lane keeps the blocks it takes until the pool ends. With more workers than the 32
// blocks a default queue starts with, the first fork from a job on each worker still allocates nothing in any lane.
TEST_P(JobCounterForkFromAWorkerTest, FirstForkOnEachOfFortyWorkersAllocatesNothing)
{
    // Over the 32 blocks and under the 64 pooled shared queues; a blocking budget of 1, so the workers alone pass 32.
    constexpr size_t kWorkers = 40;
    constexpr int kWarmup = 1000;
    constexpr int kFanout = 8;
    const JobSystem::JobPriority lane = GetParam();

    JobSystem::WorkStealingThreadPool pool(kWorkers, 1);
    std::atomic<uint64_t> sink{0};
    const auto fork = [&pool, &sink]
    {
        JobSystem::JobCounter counter;
        for (int t = 0; t < kFanout; ++t)
        {
            pool.Run([&sink] { sink.fetch_add(1, std::memory_order_relaxed); }, counter);
        }
        pool.Wait(counter);
    };
    for (int i = 0; i < kWarmup; ++i)
    {
        fork();
    }
    ForkOnEveryPooledQueue(pool);

    // A job of the lane holds each worker until every worker holds one, so the forks come from kWorkers distinct
    // workers. They fork one at a time: forks at the same time take more stock than one block a thread.
    std::array<size_t, kWorkers> forkedOn{};
    std::array<std::uint64_t, kWorkers> forkAllocations{};
    std::atomic<size_t> arrived{0};
    std::atomic<size_t> turn{0};
    for (size_t i = 0; i < kWorkers; ++i)
    {
        pool.EnqueueWork(
            [&pool, &fork, &forkedOn, &forkAllocations, &arrived, &turn]
            {
                const size_t mine = arrived.fetch_add(1, std::memory_order_acq_rel);
                while (arrived.load(std::memory_order_acquire) != kWorkers ||
                       turn.load(std::memory_order_acquire) != mine)
                {
                    if (pool.IsShuttingDown())
                        return;
                    std::this_thread::yield();
                }
                forkedOn[mine] = pool.GetCurrentWorkerId();
                JobSystem::Detail::ReleaseTaskSlab(JobSystem::Detail::AcquireTaskSlab());
                {
                    const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
                    fork();
                    forkAllocations[mine] = allocations.Count();
                }
                turn.store(mine + 1, std::memory_order_release);
            },
            lane);
    }
    const bool everyWorkerForked =
        WaitUntil([&turn] { return turn.load(std::memory_order_acquire) == kWorkers; }, ParkedWaiterDeadline());
    if (!everyWorkerForked)
        pool.Shutdown();
    ASSERT_TRUE(everyWorkerForked) << "the workers did not each hold a job of the lane";

    std::array<size_t, kWorkers> workers = forkedOn;
    std::sort(workers.begin(), workers.end());
    const auto distinct = static_cast<size_t>(std::unique(workers.begin(), workers.end()) - workers.begin());
    std::uint64_t allocations = 0;
    size_t allocatingForks = 0;
    for (const std::uint64_t count : forkAllocations)
    {
        allocations += count;
        allocatingForks += count != 0 ? 1 : 0;
    }
    EXPECT_EQ(distinct, kWorkers);
    EXPECT_LT(workers.back(), kWorkers) << "a fork ran on a thread that is no worker";
    EXPECT_EQ(sink.load(), static_cast<uint64_t>(kWarmup + kWorkers) * kFanout);
    EXPECT_EQ(allocations, 0u) << "heap allocations in the first forks of " << allocatingForks << " of " << kWorkers
                               << " workers";
}

namespace {

constexpr size_t kBatchWorkers = 4;
constexpr size_t kBatchSize = 8;

// One job of a batch: adds 1 to Ran; in a warm-up batch it also primes the task slab of the worker that runs it.
struct BatchJob
{
    JobSystem::WorkStealingThreadPool* Pool = nullptr;
    std::atomic<uint64_t>* Ran = nullptr;
    std::array<std::atomic<bool>, kBatchWorkers>* Primed = nullptr;
    bool Prime = false;

    void operator()() const
    {
        if (const size_t worker = Pool->GetCurrentWorkerId(); Prime && worker < Primed->size())
        {
            JobSystem::Detail::ReleaseTaskSlab(JobSystem::Detail::AcquireTaskSlab());
            (*Primed)[worker].store(true, std::memory_order_release);
        }
        Ran->fetch_add(1, std::memory_order_release);
    }
};

// Publishes kBatchSize copies of `job` into `lane` with one EnqueueWorkBatch from the calling thread.
void PublishBatch(const BatchJob& job, JobSystem::JobPriority lane)
{
    std::array<BatchJob, kBatchSize> jobs;
    jobs.fill(job);
    job.Pool->EnqueueWorkBatch(jobs.data(), jobs.size(), lane);
}

} // namespace

// An EnqueueWorkBatch inside a job publishes from a worker, into the lane of the batch. After a warm-up of
// batches from this thread only, a batch from a worker allocates nothing in any lane.
TEST_P(JobCounterForkFromAWorkerTest, ABatchAllocatesNothingAfterWarmup)
{
    constexpr int kWarmup = 1000;
    constexpr int kBatches = 2000;
    const JobSystem::JobPriority lane = GetParam();

    JobSystem::WorkStealingThreadPool pool(kBatchWorkers);
    std::atomic<uint64_t> ran{0};
    std::array<std::atomic<bool>, kBatchWorkers> primed{};
    std::atomic<int> batchesFromAWorker{0};
    uint64_t published = 0;
    const auto waitForEveryJob = [&ran, &published]
    {
        while (ran.load(std::memory_order_acquire) != published)
        {
            std::this_thread::yield();
        }
    };
    // One outer job type for the warm-up and the counted jobs, so that both take the same envelope.
    const auto runJob = [&pool, &ran, &primed, &batchesFromAWorker, &published, &waitForEveryJob, lane](bool batches)
    {
        pool.EnqueueWork(
            [&pool, &ran, &primed, &batchesFromAWorker, lane, batches]
            {
                if (batches)
                {
                    if (pool.GetCurrentWorkerId() < kBatchWorkers)
                        batchesFromAWorker.fetch_add(1, std::memory_order_relaxed);
                    PublishBatch({&pool, &ran, &primed, false}, lane);
                }
                ran.fetch_add(1, std::memory_order_release);
            },
            lane);
        published += batches ? kBatchSize + 1 : 1;
        waitForEveryJob();
    };
    const auto everyWorkerPrimed = [&primed]
    { return std::all_of(primed.begin(), primed.end(), [](const std::atomic<bool>& p) { return p.load(std::memory_order_acquire); }); };

    int warmups = 0;
    const SteadyClock::time_point deadline = SteadyClock::now() + ParkedWaiterDeadline();
    while (warmups < kWarmup || (!everyWorkerPrimed() && SteadyClock::now() < deadline))
    {
        PublishBatch({&pool, &ran, &primed, true}, lane);
        published += kBatchSize;
        waitForEveryJob();
        runJob(false);
        ++warmups;
    }
    ASSERT_TRUE(everyWorkerPrimed()) << "a worker ran none of the warm-up's jobs";
    std::uint64_t batchAllocations = 0;
    {
        const Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
        for (int i = 0; i < kBatches; ++i)
        {
            runJob(true);
        }
        batchAllocations = allocations.Count();
    }

    EXPECT_EQ(batchesFromAWorker.load(), kBatches);
    EXPECT_EQ(ran.load(), published);
    EXPECT_EQ(batchAllocations, 0u) << "heap allocations over " << kBatches << " batches from a job on a worker";
}

// A job on a worker of one pool forks onto another pool: the fork's visit goes to the other pool's lane, and
// both pools end with no task pending.
TEST(JobCounterTest, AForkFromAWorkerOfAnotherPoolPublishesToThePoolItForksOn)
{
    std::atomic<int> ran{0};
    std::atomic<bool> done{false};
    JobSystem::WorkStealingThreadPool target(2);
    JobSystem::WorkStealingThreadPool source(1);

    source.EnqueueWork(
        [&target, &ran, &done]
        {
            JobSystem::JobCounter counter;
            for (int t = 0; t < 16; ++t)
            {
                target.Run([&ran] { ran.fetch_add(1, std::memory_order_relaxed); }, counter);
            }
            target.Wait(counter);
            done.store(true, std::memory_order_release);
        });

    const SteadyClock::time_point deadline = SteadyClock::now() + ParkedWaiterDeadline();
    const auto idle = [&source, &target]
    { return source.GetPendingTasksApprox() == 0 && target.GetPendingTasksApprox() == 0; };
    while (!(done.load(std::memory_order_acquire) && idle()) && SteadyClock::now() < deadline)
    {
        std::this_thread::yield();
    }
    EXPECT_TRUE(done.load(std::memory_order_acquire));
    EXPECT_EQ(ran.load(), 16);
    EXPECT_EQ(source.GetPendingTasksApprox(), 0u) << "the fork's visit went to the pool of the forking worker";
    EXPECT_EQ(target.GetPendingTasksApprox(), 0u);
}

// A Run inside a channel's job forks from a blocking thread of the pool, into the Normal lane. After the warm-up
// (forks from this thread only, every shared queue pooled, the blocking thread's task slab primed), the forks
// allocate nothing on the blocking thread. The window counts that thread only: the channel's own dispatch
// allocates on this thread and is not the subject.
TEST(JobCounterTest, AForkFromABlockingThreadAllocatesNothingAfterWarmup)
{
    constexpr int kWarmup = 1000;
    constexpr int kForks = 2000;
    constexpr int kFanout = 8;

    JobSystem::WorkStealingThreadPool pool(4);
    JobSystem::JobChannel channel(pool, {.Name = "Test fork from a blocking thread", .MaxRunning = 1});
    std::atomic<uint64_t> sink{0};
    const auto fork = [&pool, &sink]
    {
        JobSystem::JobCounter counter;
        for (int t = 0; t < kFanout; ++t)
        {
            pool.Run([&sink] { sink.fetch_add(1, std::memory_order_relaxed); }, counter);
        }
        pool.Wait(counter);
    };
    for (int i = 0; i < kWarmup; ++i)
    {
        fork();
    }
    ForkOnEveryPooledQueue(pool);

    const std::thread::id testThread = std::this_thread::get_id();
    bool onABlockingThread = false;
    std::uint64_t forkAllocations = 0;
    std::atomic<bool> done{false};
    channel.Enqueue(
        [&pool, &fork, &onABlockingThread, &forkAllocations, &done, testThread]
        {
            onABlockingThread = pool.GetCurrentWorkerId() == SIZE_MAX && std::this_thread::get_id() != testThread;
            JobSystem::Detail::ReleaseTaskSlab(JobSystem::Detail::AcquireTaskSlab());
            {
                const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
                for (int i = 0; i < kForks; ++i)
                {
                    if (i % kForksPerWait == 0)
                        WaitUntilEveryQueueIsEmpty(pool);
                    fork();
                }
                forkAllocations = allocations.Count();
            }
            done.store(true, std::memory_order_release);
        });
    while (!done.load(std::memory_order_acquire))
    {
        std::this_thread::yield();
    }

    EXPECT_TRUE(onABlockingThread);
    EXPECT_EQ(sink.load(), static_cast<uint64_t>(kWarmup + kForks) * kFanout);
    EXPECT_EQ(forkAllocations, 0u) << "heap allocations over " << kForks << " forks from a job on a blocking thread";
}

// A thread that forked keeps one queue cached until it exits, then returns it
// to the shared pool. The first thread leaves the pool one short of full and
// its cached queue in hand; the second thread's forks need every pooled queue
// plus that one, so they construct none only if the exit returned it.
TEST(JobCounterTest, ExitingThreadReturnsItsCachedQueueToThePool)
{
    JobSystem::WorkStealingThreadPool pool(2);
    std::thread([&pool] { ForkOnEveryPooledQueue(pool); }).join();
    unsigned long long secondThreadNews = 0;
    std::thread([&pool, &secondThreadNews] { secondThreadNews = ForkOnEveryPooledQueue(pool); }).join();

    std::printf("[JobCounterThreadExit] %llu operator-new calls on the second thread\n", secondThreadNews);
    EXPECT_EQ(secondThreadNews, 0u) << "the exiting thread's cached queue did not reach the shared pool";
}

namespace {

// One job more than a queue block holds.
constexpr int kBlockCrossingJobs = static_cast<int>(JobSystem::ConcurrentQueue<void*>::BLOCK_SIZE) + 1;

// Takes every pooled queue and fills the slab cache, then holds every worker and
// forks kBlockCrossingJobs jobs on a fresh queue, each adding 1 to ran; returns
// the operator-new calls on this thread over every fork after the first.
unsigned long long ForkAcrossABlockOnAFreshQueue(JobSystem::WorkStealingThreadPool& pool, std::atomic<int>& ran)
{
    // Each Run takes at most two slabs: its job and its visit.
    constexpr int kSlabs = 2 * kBlockCrossingJobs;

    std::array<JobSystem::JobCounter, kSharedTaggedJobsSlots> pooled;
    for (JobSystem::JobCounter& counter : pooled)
    {
        pool.Run([] {}, counter);
        pool.Wait(counter);
    }
    std::array<void*, kSlabs> slabs{};
    for (void*& slab : slabs)
    {
        slab = JobSystem::Detail::AcquireTaskSlab();
    }
    for (void* slab : slabs)
    {
        JobSystem::Detail::ReleaseTaskSlab(slab);
    }

    HeldWorkers held(pool);
    JobSystem::JobCounter counter;
    const auto job = [&ran] { ran.fetch_add(1, std::memory_order_relaxed); };
    pool.Run(job, counter);
    unsigned long long crossingAllocations = 0;
    {
        const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
        for (int t = 1; t < kBlockCrossingJobs; ++t)
        {
            pool.Run(job, counter);
        }
        crossingAllocations = allocations.Count();
    }
    pool.Wait(counter);
    held.Release();
    return crossingAllocations;
}

} // namespace

// With every worker held, a fork of BLOCK_SIZE + 1 jobs crosses a block boundary
// of its queue before the block ahead drains. The thread first takes every pooled
// queue, so the first Run builds a fresh queue for the counter, outside the window.
TEST(JobCounterTest, AForkCrossingABlockBeforeAnyJobRunsAllocatesNothing)
{
    JobSystem::WorkStealingThreadPool pool(2);
    std::atomic<int> ran{0};
    unsigned long long crossingAllocations = 0;
    std::thread([&pool, &ran, &crossingAllocations] { crossingAllocations = ForkAcrossABlockOnAFreshQueue(pool, ran); }).join();

    std::printf("[JobCounterBlockCrossing] %llu allocations over a fork of %d unrun jobs\n",
                crossingAllocations, kBlockCrossingJobs);
    EXPECT_EQ(ran.load(), kBlockCrossingJobs);
    EXPECT_EQ(crossingAllocations, 0u);
}

// With every worker held, the forking thread runs every job of its forks
// itself, and the tasks the forks leave queued for the workers stay within
// the pool's budget of unstarted fork tasks instead of one per job. Those
// tasks never keep a fork's queue from being recycled, so the forks construct
// nothing. Once the workers are free the queued tasks drain and give their
// budget back: a fork publishes a task for each of its jobs again.
TEST(JobCounterTest, ForksWhileEveryWorkerIsHeldStayBoundedAndAllocationFree)
{
    constexpr int kForks = 2000;
    constexpr int kFanout = 8;

    JobSystem::WorkStealingThreadPool pool(4);
    const size_t bound = JobSystem::WorkStealingThreadPool::kMaxUnstartedForkTasksPerWorker * pool.GetWorkerCount();
    std::atomic<uint64_t> sink{0};
    auto publish = [&pool, &sink](JobSystem::JobCounter& counter)
    {
        for (int t = 0; t < kFanout; ++t)
        {
            pool.Run([&sink] { sink.fetch_add(1, std::memory_order_relaxed); }, counter);
        }
    };
    auto fork = [&pool, &publish]
    {
        JobSystem::JobCounter counter;
        publish(counter);
        pool.Wait(counter);
    };

    HeldWorkers held(pool);
    fork();
    std::uint64_t forkAllocations = 0;
    {
        const Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
        for (int i = 0; i < kForks; ++i)
        {
            fork();
        }
        forkAllocations = allocations.Count();
    }
    const size_t queuedWhileHeld = pool.GetApproximateQueueSize();
    held.Release();
    std::printf("[JobCounterHeld] %llu allocations over %d forks, %zu tasks queued (bound %zu)\n",
                static_cast<unsigned long long>(forkAllocations), kForks, queuedWhileHeld, bound);
    EXPECT_EQ(forkAllocations, 0u);
    EXPECT_LE(queuedWhileHeld, bound);

    ASSERT_TRUE(WaitUntil([&pool] { return pool.GetPendingTasksApprox() == 0; }, ParkedWaiterDeadline()));
    HeldWorkers heldAgain(pool);
    size_t publishedAfterTheDrain = 0;
    {
        JobSystem::JobCounter counter;
        publish(counter);
        publishedAfterTheDrain = pool.GetApproximateQueueSize();
        pool.Wait(counter);
    }
    heldAgain.Release();
    EXPECT_EQ(publishedAfterTheDrain, static_cast<size_t>(kFanout)) << "the drained tasks did not give their budget back";
    EXPECT_EQ(sink.load(), static_cast<uint64_t>(kForks + 2) * kFanout);
}

// A Run the budget refuses still has its job run by a worker when nobody
// waits on its counter: a caller that publishes and polls IsZero (the scene
// TLAS request) is never stranded. The workers are held while another
// counter's Runs take the whole budget, then the polled counter's three
// Runs are refused; the workers are freed and nobody waits.
TEST(JobCounterTest, ARefusedRunStillRunsWithoutAWaiter)
{
    JobSystem::WorkStealingThreadPool pool(2);
    const size_t bound = JobSystem::WorkStealingThreadPool::kMaxUnstartedForkTasksPerWorker * pool.GetWorkerCount();
    std::atomic<int> ran{0};
    JobSystem::JobCounter spent;
    JobSystem::JobCounter polled;

    HeldWorkers held(pool);
    for (size_t i = 0; i < bound; ++i)
    {
        pool.Run([] {}, spent);
    }
    for (int i = 0; i < 3; ++i)
    {
        pool.Run([&ran] { ran.fetch_add(1, std::memory_order_relaxed); }, polled);
    }
    held.Release();
    const bool ranWithoutAWaiter = WaitUntil([&polled] { return polled.IsZero(); }, ParkedWaiterDeadline());
    pool.Wait(polled);
    pool.Wait(spent);

    EXPECT_TRUE(ranWithoutAWaiter) << "a refused Run's job waited for a waiter";
    EXPECT_EQ(ran.load(), 3);
}

#if GE_DEBUG_INSTRUMENTATION
namespace {

using TaggedPoint = JobSystem::WorkStealingThreadPool::TaggedJobPoint;

// The state of one TaggedJobPoint in TaggedPointHolds.
struct TaggedPointHold
{
    std::atomic<bool> Armed{false};
    std::atomic<bool> Held{false};
    std::atomic<bool> Released{false};
};

// A tagged-job hook that holds the next thread to reach an armed point
// until that point is released, and counts the visits that reach ProvedEmpty.
struct TaggedPointHolds
{
    using Hold = TaggedPointHold;
    // One hold for each TaggedJobPoint; FailedTake is the last point.
    static constexpr size_t kTaggedJobPoints = static_cast<size_t>(TaggedPoint::FailedTake) + 1;
    static inline std::array<Hold, kTaggedJobPoints> Holds;
    static inline std::atomic<int> ProvedEmptyCount{0};

    static Hold& At(TaggedPoint point) { return Holds[static_cast<size_t>(point)]; }

    static void Hook(TaggedPoint point)
    {
        if (point == TaggedPoint::ProvedEmpty)
            ProvedEmptyCount.fetch_add(1);
        Hold& hold = At(point);
        if (!hold.Armed.exchange(false))
            return;
        hold.Held.store(true);
        while (!hold.Released.load())
            std::this_thread::yield();
    }

    TaggedPointHolds()
    {
        for (Hold& hold : Holds)
        {
            hold.Armed.store(false);
            hold.Held.store(false);
            hold.Released.store(false);
        }
        ProvedEmptyCount.store(0);
        JobSystem::WorkStealingThreadPool::SetTaggedJobHookForTests(&TaggedPointHolds::Hook);
    }
    ~TaggedPointHolds()
    {
        for (Hold& hold : Holds)
        {
            hold.Armed.store(false);
            hold.Released.store(true);
        }
        JobSystem::WorkStealingThreadPool::SetTaggedJobHookForTests(nullptr);
    }

    static void Arm(TaggedPoint point) { At(point).Armed.store(true); }
    static bool IsHeld(TaggedPoint point) { return At(point).Held.load(); }
    static void Release(TaggedPoint point) { At(point).Released.store(true); }
};

uint64_t FailedTakesOfClaimedJobs()
{
    return JobSystem::WorkStealingThreadPool::GetFailedTakesOfClaimedJobsForTests();
}

} // namespace
#endif

// A visit that has drained its queue and is leaving as a refused Run
// publishes into that queue never strands the job: either the Run sees no
// visit pending and publishes one, or the leaving visit sees the job and
// stays. The only worker's visit is held between proving the queue empty and
// re-reading its job count while another counter's Runs take the whole
// budget, then the queue's counter forks once more; nobody waits on it.
TEST(JobCounterTest, AVisitLeavingAsAJobArrivesStays)
{
#if !GE_DEBUG_INSTRUMENTATION
    GTEST_SKIP() << "needs the Debug-only tagged-job hook (GE_DEBUG_INSTRUMENTATION)";
#else
    // Declared before the pool: a job can still use them when an ASSERT returns early.
    std::atomic<int> ran{0};
    JobSystem::JobCounter leaving;
    JobSystem::WorkStealingThreadPool pool(1);
    const size_t bound = JobSystem::WorkStealingThreadPool::kMaxUnstartedForkTasksPerWorker * pool.GetWorkerCount();
    JobSystem::JobCounter spent;
    bool ranWithoutAWaiter = false;
    {
        TaggedPointHolds holds;
        holds.Arm(TaggedPoint::ProvedEmpty);
        pool.Run([&ran] { ran.fetch_add(1, std::memory_order_relaxed); }, leaving);
        ASSERT_TRUE(WaitUntil([] { return TaggedPointHolds::IsHeld(TaggedPoint::ProvedEmpty); }, ParkedWaiterDeadline()))
            << "the visit never proved its queue empty";
        for (size_t i = 0; i < bound; ++i)
        {
            pool.Run([] {}, spent);
        }
        pool.Run([&ran] { ran.fetch_add(1, std::memory_order_relaxed); }, leaving);
        holds.Release(TaggedPoint::ProvedEmpty);
        ranWithoutAWaiter = WaitUntil([&leaving] { return leaving.IsZero(); }, ParkedWaiterDeadline());
    }
    pool.Wait(leaving);
    pool.Wait(spent);

    EXPECT_TRUE(ranWithoutAWaiter) << "the job published as the visit left was stranded";
    EXPECT_EQ(ran.load(), 2);
#endif
}

// A joiner that finds its counter's last job claimed by another thread parks
// on the counter at once, and the join returns when that job ends. The only
// worker's visit is held between its claim of the job and its take.
TEST(JobCounterTest, AJoinerParksWhileAConsumerHoldsItsLastJob)
{
#if !GE_DEBUG_INSTRUMENTATION
    GTEST_SKIP() << "needs the Debug-only tagged-job hook (GE_DEBUG_INSTRUMENTATION)";
#else
    // Declared before the pool: a job can still use them when an ASSERT returns early.
    std::atomic<int> ran{0};
    JobSystem::JobCounter counter;
    JobSystem::WorkStealingThreadPool pool(1);
    TaggedPointHolds holds;
    const uint64_t failedTakesBefore = FailedTakesOfClaimedJobs();

    holds.Arm(TaggedPoint::ClaimedJob);
    pool.Run([&ran] { ran.fetch_add(1, std::memory_order_relaxed); }, counter);
    ASSERT_TRUE(WaitUntil([] { return TaggedPointHolds::IsHeld(TaggedPoint::ClaimedJob); }, ParkedWaiterDeadline()))
        << "the visit never claimed the job";

    const uint64_t parksBefore = JobSystem::WorkStealingThreadPool::GetWaitParksForTests();
    std::thread joiner([&pool, &counter] { pool.Wait(counter); });
    const bool parked = WaitUntil(
        [parksBefore] { return JobSystem::WorkStealingThreadPool::GetWaitParksForTests() > parksBefore; },
        ParkedWaiterDeadline());
    const uint64_t failedTakes = FailedTakesOfClaimedJobs() - failedTakesBefore;
    const int ranWhileHeld = ran.load();
    holds.Release(TaggedPoint::ClaimedJob);
    joiner.join();

    EXPECT_TRUE(parked) << "the joiner did not park while another thread held its counter's last job";
    EXPECT_EQ(failedTakes, 0u) << "a thread looked into the queue for a job that was not there for it";
    EXPECT_EQ(ranWhileHeld, 0);
    EXPECT_EQ(ran.load(), 1);
#endif
}

// A visit that finds its queue's last job claimed by another visit proves the
// queue empty and leaves. One visit is held between its claim and its take
// while a second fork brings the other worker's visit to the queue.
TEST(JobCounterTest, AVisitLeavesWhileAConsumerHoldsTheLastJob)
{
#if !GE_DEBUG_INSTRUMENTATION
    GTEST_SKIP() << "needs the Debug-only tagged-job hook (GE_DEBUG_INSTRUMENTATION)";
#else
    // Declared before the pool: a job can still use them when an ASSERT returns early.
    std::atomic<int> ran{0};
    JobSystem::JobCounter counter;
    JobSystem::WorkStealingThreadPool pool(2);
    TaggedPointHolds holds;
    const uint64_t failedTakesBefore = FailedTakesOfClaimedJobs();

    holds.Arm(TaggedPoint::ClaimedJob);
    pool.Run([&ran] { ran.fetch_add(1, std::memory_order_relaxed); }, counter);
    ASSERT_TRUE(WaitUntil([] { return TaggedPointHolds::IsHeld(TaggedPoint::ClaimedJob); }, ParkedWaiterDeadline()))
        << "the first visit never claimed its job";

    pool.Run([&ran] { ran.fetch_add(1, std::memory_order_relaxed); }, counter);
    const bool left =
        WaitUntil([] { return TaggedPointHolds::ProvedEmptyCount.load() > 0; }, ParkedWaiterDeadline());
    const uint64_t failedTakes = FailedTakesOfClaimedJobs() - failedTakesBefore;
    const int ranWhileHeld = ran.load();
    holds.Release(TaggedPoint::ClaimedJob);
    pool.Wait(counter);

    EXPECT_TRUE(left) << "the second visit did not leave while another visit held the queue's last job";
    EXPECT_EQ(failedTakes, 0u) << "a thread looked into the queue for a job that was not there for it";
    EXPECT_EQ(ranWhileHeld, 1);
    EXPECT_EQ(ran.load(), 2);
#endif
}

// A visit that comes to a queue while a Run has enqueued a job and not yet
// counted it leaves, and the Run's own visit runs the job. A task queued
// behind the held visit shows that the worker left it.
TEST(JobCounterTest, AVisitLeavesWhileARunHasNotCountedItsJob)
{
#if !GE_DEBUG_INSTRUMENTATION
    GTEST_SKIP() << "needs the Debug-only tagged-job hook (GE_DEBUG_INSTRUMENTATION)";
#else
    // Declared before the pool: a job can still use them when an ASSERT returns early.
    std::atomic<int> ran{0};
    std::atomic<bool> workerLeftTheVisit{false};
    JobSystem::JobCounter counter;
    JobSystem::WorkStealingThreadPool pool(1);
    TaggedPointHolds holds;
    const uint64_t failedTakesBefore = FailedTakesOfClaimedJobs();

    holds.Arm(TaggedPoint::ProvedEmpty);
    pool.Run([&ran] { ran.fetch_add(1, std::memory_order_relaxed); }, counter);
    ASSERT_TRUE(WaitUntil([] { return TaggedPointHolds::IsHeld(TaggedPoint::ProvedEmpty); }, ParkedWaiterDeadline()))
        << "the visit never proved its queue empty";

    holds.Arm(TaggedPoint::EnqueuedJob);
    std::thread forker([&pool, &counter, &ran] {
        pool.Run([&ran] { ran.fetch_add(1, std::memory_order_relaxed); }, counter);
    });
    const bool runHeld =
        WaitUntil([] { return TaggedPointHolds::IsHeld(TaggedPoint::EnqueuedJob); }, ParkedWaiterDeadline());
    pool.EnqueueWork([&workerLeftTheVisit] { workerLeftTheVisit.store(true); });
    holds.Release(TaggedPoint::ProvedEmpty);
    const bool left = WaitUntil([&workerLeftTheVisit] { return workerLeftTheVisit.load(); }, ParkedWaiterDeadline());
    const uint64_t failedTakes = FailedTakesOfClaimedJobs() - failedTakesBefore;
    holds.Release(TaggedPoint::EnqueuedJob);
    forker.join();
    pool.Wait(counter);

    EXPECT_TRUE(runHeld) << "the second Run never reached its enqueue";
    EXPECT_TRUE(left) << "the visit did not leave while a Run had not yet counted its job";
    EXPECT_EQ(failedTakes, 0u) << "a thread looked into the queue for a job that was not there for it";
    EXPECT_EQ(ran.load(), 2);
#endif
}

#if GE_DEBUG_INSTRUMENTATION
namespace {

// A tagged-job hook that counts the claims, and the failed takes of a
// thread that holds no claim. Each claim spins for kClaimDwell before its
// take, so other consumers come to the queue while a job is claimed.
struct ClaimedTakes
{
    static constexpr auto kClaimDwell = std::chrono::microseconds(20);
    static inline thread_local bool HoldsClaim = false;
    static inline std::atomic<uint64_t> Claims{0};
    static inline std::atomic<uint64_t> FailedTakesWithoutAClaim{0};

    static void Hook(TaggedPoint point)
    {
        if (point == TaggedPoint::ClaimedJob)
        {
            HoldsClaim = true;
            Claims.fetch_add(1, std::memory_order_relaxed);
            const auto until = std::chrono::steady_clock::now() + kClaimDwell;
            while (std::chrono::steady_clock::now() < until)
            {
            }
        }
        else if (point == TaggedPoint::FailedTake && !HoldsClaim)
        {
            FailedTakesWithoutAClaim.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // The body of every job: the claim of the thread that runs it ends.
    static void RunJob(std::atomic<int>& ran)
    {
        HoldsClaim = false;
        ran.fetch_add(1, std::memory_order_relaxed);
    }
};

} // namespace
#endif

// Consumers that race for the jobs of many queues look into a queue only for
// a job that they claimed, and each claim runs its job. A take can miss on a
// stale read of the queue and take again; the test prints those retries.
TEST(JobCounterTest, ManyJoinsLookIntoAQueueOnlyForAJobTheyClaimed)
{
#if !GE_DEBUG_INSTRUMENTATION
    GTEST_SKIP() << "needs the Debug-only tagged-job hook (GE_DEBUG_INSTRUMENTATION)";
#else
    constexpr int kRounds = 40;
    constexpr int kCounters = 64;
    constexpr int kMostForksACounter = 4;

    std::atomic<int> ran{0};
    JobSystem::WorkStealingThreadPool pool(4);
    const uint64_t failedTakesBefore = FailedTakesOfClaimedJobs();
    ClaimedTakes::Claims.store(0);
    ClaimedTakes::FailedTakesWithoutAClaim.store(0);
    JobSystem::WorkStealingThreadPool::SetTaggedJobHookForTests(&ClaimedTakes::Hook);
    int forked = 0;
    for (int round = 0; round < kRounds; ++round)
    {
        std::array<JobSystem::JobCounter, kCounters> counters;
        HeldWorkers held(pool);
        for (int counterIndex = 0; counterIndex < kCounters; ++counterIndex)
        {
            const int forks = 1 + (round + counterIndex) % kMostForksACounter;
            for (int fork = 0; fork < forks; ++fork)
            {
                pool.Run([&ran] { ClaimedTakes::RunJob(ran); }, counters[static_cast<size_t>(counterIndex)]);
            }
            forked += forks;
        }
        held.Release();
        for (JobSystem::JobCounter& counter : counters)
        {
            pool.Wait(counter);
        }
    }
    JobSystem::WorkStealingThreadPool::SetTaggedJobHookForTests(nullptr);

    const uint64_t failedTakes = FailedTakesOfClaimedJobs() - failedTakesBefore;
    std::printf("[ManyJoins] %llu failed takes of a claimed job in %d jobs\n",
                static_cast<unsigned long long>(failedTakes), forked);
    ::testing::Test::RecordProperty("FailedTakesOfClaimedJobs", std::to_string(failedTakes));
    EXPECT_EQ(ran.load(), forked);
    EXPECT_EQ(ClaimedTakes::Claims.load(), static_cast<uint64_t>(forked)) << "a job was not taken through a claim";
    EXPECT_EQ(ClaimedTakes::FailedTakesWithoutAClaim.load(), 0u)
        << "a thread looked into a queue for a job that was not there for it";
#endif
}

// A queue whose counter is gone while tasks the counter's Runs published are
// still queued is recycled at once; when the cache and the shared pool are
// full it is deleted, but only after the last of those tasks has run. One
// more counter than the pool's slots and a thread's cache hold together
// forks while the workers are held, so at least one queue is released into
// full slots with its tasks still queued (ASan reads the use after free).
TEST(JobCounterTest, AnOrphanedQueueOutlivesItsQueuedTasks)
{
    constexpr int kCounters = 66; // kSharedTaggedJobsSlots, this thread's cache, one more

    JobSystem::WorkStealingThreadPool pool(2);
    HeldWorkers held(pool);
    {
        std::array<JobSystem::JobCounter, kCounters> counters;
        for (JobSystem::JobCounter& counter : counters)
        {
            pool.Run([] {}, counter);
            pool.Wait(counter);
        }
    }
    held.Release();
    EXPECT_TRUE(WaitUntil([&pool] { return pool.GetPendingTasksApprox() == 0; }, ParkedWaiterDeadline()));
}

// A visit queued for one counter runs the jobs of the counter now using its
// recycled queue, and that counter's counts come out exact. While the only
// worker is held, counters forked and joined one after another on this
// thread reuse its cached queue and leave the whole budget of visits queued
// for it; the next counter on that queue has its Runs refused with a visit
// pending, so they publish nothing. Only the stale visits can run its jobs
// before anyone waits.
TEST(JobCounterTest, AStaleVisitRunsTheJobsOfTheCounterNowUsingItsQueue)
{
    constexpr int kLaterJobs = 3;

    JobSystem::WorkStealingThreadPool pool(1);
    const size_t bound = JobSystem::WorkStealingThreadPool::kMaxUnstartedForkTasksPerWorker * pool.GetWorkerCount();
    std::atomic<int> ran{0};
    std::atomic<int> ranOnWorker{0};
    JobSystem::JobCounter later;

    HeldWorkers held(pool);
    for (size_t i = 0; i < bound; ++i)
    {
        JobSystem::JobCounter earlier;
        pool.Run([] {}, earlier);
        pool.Wait(earlier);
    }
    const uint64_t publishedBefore = pool.GetPublishedJobCount();
    for (int i = 0; i < kLaterJobs; ++i)
    {
        pool.Run(
            [&]
            {
                if (pool.GetCurrentWorkerId() < pool.GetWorkerCount())
                    ranOnWorker.fetch_add(1, std::memory_order_relaxed);
                ran.fetch_add(1, std::memory_order_relaxed);
            },
            later);
    }
    const uint64_t publishedByLater = pool.GetPublishedJobCount() - publishedBefore;
    held.Release();
    const bool ranWithoutAWaiter = WaitUntil([&later] { return later.IsZero(); }, ParkedWaiterDeadline());
    pool.Wait(later);

    EXPECT_EQ(publishedByLater, 0u) << "the later counter's Runs published a visit of their own";
    EXPECT_TRUE(ranWithoutAWaiter) << "no stale visit ran the later counter's jobs";
    EXPECT_EQ(ranOnWorker.load(), kLaterJobs);
    EXPECT_EQ(ran.load(), kLaterJobs);
    EXPECT_TRUE(later.IsZero());
}

// The Normal fork-task budget is full, so the budget refuses the Normal Run. The only pending visit on its queue is a
// stale Background visit behind a Background body that runs until released. The one worker takes every Normal job
// before a Background job, so the Normal job must run before that body starts.
TEST(JobCounterTest, ARefusedNormalRunIsNotLeftToAStaleBackgroundVisit)
{
    std::atomic<bool> bodyStarted{false};
    std::atomic<bool> floodQueued{false};
    std::atomic<bool> floodStarted{false};
    std::atomic<bool> releaseFlood{false};
    std::atomic<bool> normalRan{false};
    std::atomic<bool> normalRanBeforeTheFlood{false};
    std::atomic<uint64_t> publishedByTheBackgroundFork{0};
    std::atomic<uint64_t> publishedByTheRefusedRun{0};
    std::atomic<uint64_t> publishedBySpent{0};
    // `spent` keeps the main thread's queue. The worker's recycled queue goes to `later`.
    JobSystem::JobCounter spent;
    JobSystem::JobCounter later;
    JobSystem::WorkStealingThreadPool pool(1);
    const size_t bound = JobSystem::WorkStealingThreadPool::kMaxUnstartedForkTasksPerWorker * pool.GetWorkerCount();

    pool.Run([] {}, spent);
    pool.Wait(spent);
    ASSERT_TRUE(WaitUntil([&pool] { return pool.GetPendingTasksApprox() == 0; }, ParkedWaiterDeadline()));

    pool.EnqueueWork(
        [&pool, &bodyStarted, &floodQueued, &publishedByTheBackgroundFork]
        {
            bodyStarted.store(true);
            while (!floodQueued.load())
                std::this_thread::yield();
            const uint64_t publishedBefore = pool.GetPublishedJobCount();
            JobSystem::JobCounter earlier;
            pool.Run([] {}, earlier);
            pool.Wait(earlier);
            publishedByTheBackgroundFork.store(pool.GetPublishedJobCount() - publishedBefore);
        },
        JobSystem::JobPriority::Background);
    ASSERT_TRUE(WaitUntil([&bodyStarted] { return bodyStarted.load(); }, ParkedWaiterDeadline()));
    pool.EnqueueWork(
        [&pool, &floodStarted, &releaseFlood, &normalRan, &normalRanBeforeTheFlood]
        {
            normalRanBeforeTheFlood.store(normalRan.load());
            floodStarted.store(true);
            while (!releaseFlood.load() && !pool.IsShuttingDown())
                std::this_thread::yield();
        },
        JobSystem::JobPriority::Background);
    pool.EnqueueWork(
        [&pool, &spent, &later, &normalRan, &publishedByTheRefusedRun, &publishedBySpent, bound]
        {
            const uint64_t spentBefore = pool.GetPublishedJobCount();
            for (size_t i = 0; i < bound; ++i)
                pool.Run([] {}, spent);
            publishedBySpent.store(pool.GetPublishedJobCount() - spentBefore);
            const uint64_t publishedBefore = pool.GetPublishedJobCount();
            pool.Run([&normalRan] { normalRan.store(true); }, later);
            publishedByTheRefusedRun.store(pool.GetPublishedJobCount() - publishedBefore);
        });
    floodQueued.store(true);

    const bool floodRan = WaitUntil([&floodStarted] { return floodStarted.load(); }, ParkedWaiterDeadline());
    releaseFlood.store(true);
    const bool drained = WaitUntil([&later] { return later.IsZero(); }, ParkedWaiterDeadline());
    pool.Wait(later);
    pool.Wait(spent);

    ASSERT_TRUE(floodRan);
    EXPECT_GE(publishedByTheBackgroundFork.load(), 1u) << "the Background fork left no visit to be stale";
    ASSERT_EQ(publishedBySpent.load(), static_cast<uint64_t>(bound)) << "the Normal budget is not full";
    EXPECT_EQ(publishedByTheRefusedRun.load(), 1u) << "the refused Normal Run published no visit at its own lane";
    EXPECT_TRUE(normalRanBeforeTheFlood.load()) << "the refused Normal job waited for the stale Background visit";
    EXPECT_TRUE(drained);
}

// One worker forks at `pendingLane` and holds its visit queued. The other fills the `runLane` fork-task budget, then Runs
// on the same counter. Every consumer dequeues `pendingLane` first, so that visit covers the refused Run: no visit more.
static void ExpectAVisitAtAnEarlierLaneCoversARefusedRun(JobSystem::JobPriority pendingLane,
                                                         JobSystem::JobPriority runLane)
{
    std::atomic<int> started{0};
    std::atomic<bool> pendingPublished{false};
    std::atomic<bool> refusedRunDone{false};
    std::atomic<uint64_t> publishedByThePendingFork{0};
    std::atomic<uint64_t> publishedBySpent{0};
    std::atomic<uint64_t> publishedByTheRefusedRun{0};
    std::atomic<int> ran{0};
    JobSystem::JobCounter spent;
    JobSystem::JobCounter covered;
    JobSystem::WorkStealingThreadPool pool(2);
    const size_t bound = JobSystem::WorkStealingThreadPool::kMaxUnstartedForkTasksPerWorker * pool.GetWorkerCount();

    pool.EnqueueWork(
        [&started, &pool, &ran, &covered, &publishedByThePendingFork, &pendingPublished, &refusedRunDone]
        {
            started.fetch_add(1);
            while (started.load() < 2 && !pool.IsShuttingDown())
                std::this_thread::yield();
            const uint64_t before = pool.GetPublishedJobCount();
            pool.Run([&ran] { ran.fetch_add(1); }, covered);
            publishedByThePendingFork.store(pool.GetPublishedJobCount() - before);
            pendingPublished.store(true);
            while (!refusedRunDone.load() && !pool.IsShuttingDown())
                std::this_thread::yield();
        },
        pendingLane);
    pool.EnqueueWork(
        [&started, &pendingPublished, &pool, &spent, &publishedBySpent, &ran, &covered, &publishedByTheRefusedRun,
         &refusedRunDone, bound]
        {
            started.fetch_add(1);
            while (!pendingPublished.load() && !pool.IsShuttingDown())
                std::this_thread::yield();
            const uint64_t spentBefore = pool.GetPublishedJobCount();
            for (size_t i = 0; i < bound; ++i)
                pool.Run([] {}, spent);
            publishedBySpent.store(pool.GetPublishedJobCount() - spentBefore);
            const uint64_t before = pool.GetPublishedJobCount();
            pool.Run([&ran] { ran.fetch_add(1); }, covered);
            publishedByTheRefusedRun.store(pool.GetPublishedJobCount() - before);
            refusedRunDone.store(true);
        },
        runLane);

    const bool bothHeld = WaitUntil([&refusedRunDone] { return refusedRunDone.load(); }, ParkedWaiterDeadline());
    const bool ranWithoutAWaiter = WaitUntil([&covered] { return covered.IsZero(); }, ParkedWaiterDeadline());
    pool.Wait(covered);
    pool.Wait(spent);

    ASSERT_TRUE(bothHeld) << "the two bodies did not run at once";
    EXPECT_EQ(publishedByThePendingFork.load(), 1u) << "the fork at the earlier lane published no visit";
    ASSERT_EQ(publishedBySpent.load(), static_cast<uint64_t>(bound)) << "the Run's lane budget is not full";
    EXPECT_EQ(publishedByTheRefusedRun.load(), 0u) << "a visit at an earlier lane did not cover the refused Run";
    EXPECT_TRUE(ranWithoutAWaiter) << "the visit at the earlier lane did not run the refused Run's job";
    EXPECT_EQ(ran.load(), 2);
}

TEST(JobCounterTest, AVisitPendingAtNormalCoversARefusedBackgroundRun)
{
    ExpectAVisitAtAnEarlierLaneCoversARefusedRun(JobSystem::JobPriority::Normal, JobSystem::JobPriority::Background);
}

// Awaited is dequeued first though its enum value is the highest.
TEST(JobCounterTest, AVisitPendingAtAwaitedCoversARefusedNormalRun)
{
    ExpectAVisitAtAnEarlierLaneCoversARefusedRun(JobSystem::JobPriority::Awaited, JobSystem::JobPriority::Normal);
}

TEST(JobCounterTest, AVisitPendingAtAwaitedCoversARefusedBackgroundRun)
{
    ExpectAVisitAtAnEarlierLaneCoversARefusedRun(JobSystem::JobPriority::Awaited, JobSystem::JobPriority::Background);
}

// The Awaited fork-task budget is full, so the budget refuses the Awaited Run. The only pending visit on its queue is a
// stale visit at `staleLane` behind a `staleLane` body that runs until released. The one worker takes every Awaited job
// before a job of any other lane, so the Awaited job must run before that body starts.
static void ExpectARefusedAwaitedRunIsNotLeftToAStaleVisitAt(JobSystem::JobPriority staleLane)
{
    std::atomic<bool> bodyStarted{false};
    std::atomic<bool> floodQueued{false};
    std::atomic<bool> floodStarted{false};
    std::atomic<bool> releaseFlood{false};
    std::atomic<bool> awaitedRan{false};
    std::atomic<bool> awaitedRanBeforeTheFlood{false};
    std::atomic<uint64_t> publishedByTheStaleFork{0};
    std::atomic<uint64_t> publishedByTheRefusedRun{0};
    std::atomic<uint64_t> publishedBySpent{0};
    // `spent` keeps the main thread's queue. The worker's recycled queue goes to `later`.
    JobSystem::JobCounter spent;
    JobSystem::JobCounter later;
    JobSystem::WorkStealingThreadPool pool(1);
    const size_t bound = JobSystem::WorkStealingThreadPool::kMaxUnstartedForkTasksPerWorker * pool.GetWorkerCount();

    pool.Run([] {}, spent);
    pool.Wait(spent);
    ASSERT_TRUE(WaitUntil([&pool] { return pool.GetPendingTasksApprox() == 0; }, ParkedWaiterDeadline()));

    pool.EnqueueWork(
        [&pool, &bodyStarted, &floodQueued, &publishedByTheStaleFork]
        {
            bodyStarted.store(true);
            while (!floodQueued.load())
                std::this_thread::yield();
            const uint64_t publishedBefore = pool.GetPublishedJobCount();
            JobSystem::JobCounter earlier;
            pool.Run([] {}, earlier);
            pool.Wait(earlier);
            publishedByTheStaleFork.store(pool.GetPublishedJobCount() - publishedBefore);
        },
        staleLane);
    ASSERT_TRUE(WaitUntil([&bodyStarted] { return bodyStarted.load(); }, ParkedWaiterDeadline()));
    pool.EnqueueWork(
        [&pool, &floodStarted, &releaseFlood, &awaitedRan, &awaitedRanBeforeTheFlood]
        {
            awaitedRanBeforeTheFlood.store(awaitedRan.load());
            floodStarted.store(true);
            while (!releaseFlood.load() && !pool.IsShuttingDown())
                std::this_thread::yield();
        },
        staleLane);
    pool.EnqueueWork(
        [&pool, &spent, &later, &awaitedRan, &publishedByTheRefusedRun, &publishedBySpent, bound]
        {
            const uint64_t spentBefore = pool.GetPublishedJobCount();
            for (size_t i = 0; i < bound; ++i)
                pool.Run([] {}, spent);
            publishedBySpent.store(pool.GetPublishedJobCount() - spentBefore);
            const uint64_t publishedBefore = pool.GetPublishedJobCount();
            pool.Run([&awaitedRan] { awaitedRan.store(true); }, later);
            publishedByTheRefusedRun.store(pool.GetPublishedJobCount() - publishedBefore);
        },
        JobSystem::JobPriority::Awaited);
    floodQueued.store(true);

    const bool floodRan = WaitUntil([&floodStarted] { return floodStarted.load(); }, ParkedWaiterDeadline());
    releaseFlood.store(true);
    const bool drained = WaitUntil([&later] { return later.IsZero(); }, ParkedWaiterDeadline());
    pool.Wait(later);
    pool.Wait(spent);

    ASSERT_TRUE(floodRan);
    EXPECT_GE(publishedByTheStaleFork.load(), 1u) << "the fork at the stale lane left no visit to be stale";
    ASSERT_EQ(publishedBySpent.load(), static_cast<uint64_t>(bound)) << "the Awaited budget is not full";
    EXPECT_EQ(publishedByTheRefusedRun.load(), 1u) << "the refused Awaited Run published no visit at its own lane";
    EXPECT_TRUE(awaitedRanBeforeTheFlood.load()) << "the refused Awaited job waited for the stale visit";
    EXPECT_TRUE(drained);
}

TEST(JobCounterTest, ARefusedAwaitedRunIsNotLeftToAStaleBackgroundVisit)
{
    ExpectARefusedAwaitedRunIsNotLeftToAStaleVisitAt(JobSystem::JobPriority::Background);
}

TEST(JobCounterTest, ARefusedAwaitedRunIsNotLeftToAStaleNormalVisit)
{
    ExpectARefusedAwaitedRunIsNotLeftToAStaleVisitAt(JobSystem::JobPriority::Normal);
}

// A visit published at one lane does not cover a Run at a more urgent lane. A Background body forks and joins on the
// only worker, so its visit waits behind a held Background task. A Normal body on that thread then forks into the
// recycled queue and nobody waits: the job gets a visit at Normal and runs while the Background task is still held.
TEST(JobCounterTest, AStaleBackgroundVisitDoesNotCoverANormalRun)
{
    // Declared before the pool: a job can still use them when an ASSERT returns early.
    std::atomic<bool> bodyStarted{false};
    std::atomic<bool> floodQueued{false};
    std::atomic<bool> releaseFlood{false};
    std::atomic<bool> normalRan{false};
    std::atomic<uint64_t> publishedByTheBackgroundFork{0};
    JobSystem::JobCounter later;
    JobSystem::WorkStealingThreadPool pool(1);

    pool.EnqueueWork(
        [&pool, &bodyStarted, &floodQueued, &publishedByTheBackgroundFork]
        {
            bodyStarted.store(true);
            while (!floodQueued.load())
                std::this_thread::yield();
            const uint64_t publishedBefore = pool.GetPublishedJobCount();
            JobSystem::JobCounter earlier;
            pool.Run([] {}, earlier);
            pool.Wait(earlier);
            publishedByTheBackgroundFork.store(pool.GetPublishedJobCount() - publishedBefore);
        },
        JobSystem::JobPriority::Background);
    ASSERT_TRUE(WaitUntil([&bodyStarted] { return bodyStarted.load(); }, ParkedWaiterDeadline()));
    pool.EnqueueWork(
        [&pool, &releaseFlood]
        {
            while (!releaseFlood.load() && !pool.IsShuttingDown())
                std::this_thread::yield();
        },
        JobSystem::JobPriority::Background);
    pool.EnqueueWork([&pool, &later, &normalRan] { pool.Run([&normalRan] { normalRan.store(true); }, later); });
    floodQueued.store(true);

    const bool ranBeforeTheFlood = WaitUntil([&normalRan] { return normalRan.load(); }, ParkedWaiterDeadline());
    releaseFlood.store(true);
    const bool drained = WaitUntil([&later] { return later.IsZero(); }, ParkedWaiterDeadline());
    pool.Wait(later);

    EXPECT_GE(publishedByTheBackgroundFork.load(), 1u) << "the Background fork left no visit behind to be stale";
    EXPECT_TRUE(ranBeforeTheFlood) << "the Normal job waited behind the Background lane for a stale visit";
    EXPECT_TRUE(drained);
}

// Reset() re-arms a reused counter: wave 1 fails and sets the sticky flag,
// Reset clears it at quiescence, and a clean wave 2 reads false — without
// Reset, reuse-across-waves inherits wave 1's failure forever (F19).
TEST(JobCounterTest, ResetClearsStickyFailureBetweenWaves)
{
    JobSystem::WorkStealingThreadPool pool(4);

    JobSystem::JobCounter counter;

    // Wave 1: one task throws.
    for (int t = 0; t < 4; ++t)
    {
        pool.Run(
            [t]
            {
                if (t == 2)
                {
                    throw std::runtime_error("intentional wave-1 failure");
                }
            },
            counter);
    }
    pool.Wait(counter);
    ASSERT_TRUE(counter.IsZero());
    ASSERT_TRUE(counter.HasAnyFailed());

    counter.Reset();
    EXPECT_FALSE(counter.HasAnyFailed());

    // Wave 2: clean — must not read wave 1's failure.
    std::atomic<int> ran{0};
    for (int t = 0; t < 4; ++t)
    {
        pool.Run([&ran] { ran.fetch_add(1, std::memory_order_relaxed); }, counter);
    }
    pool.Wait(counter);
    EXPECT_EQ(ran.load(), 4);
    EXPECT_TRUE(counter.IsZero());
    EXPECT_FALSE(counter.HasAnyFailed());

    // A failing wave AFTER a Reset still flips the flag (Reset clears state,
    // not the mechanism).
    pool.Run([] { throw std::runtime_error("post-reset failure"); }, counter);
    pool.Wait(counter);
    EXPECT_TRUE(counter.HasAnyFailed());
}

#if GTEST_HAS_DEATH_TEST && !defined(NDEBUG)
// Reset is legal only at quiescence: count != 0 trips the Debug assert.
TEST(JobCounterDeathTest, ResetWithOutstandingTasksAsserts)
{
    JobSystem::JobCounter counter;
    counter.Add(1);
    EXPECT_DEATH(
        {
            GameEngine::Tests::DisableAbortDialogs();
            counter.Reset();
        },
        "Reset with outstanding tasks");
    counter.Decrement(); // keep the parent counter's dtor assert satisfied
}
#endif

// F17: a worker-thread waiter executes ONLY tasks tagged with the same
// counter. A single-worker pool pins the scenario: while the sole worker is
// parked/participating inside Wait(counter), planted FOREIGN tasks (published
// before the tagged ones) must remain untouched — arbitrary drain would
// execute them from inside the Wait. They run only after the worker task
// finishes, in publication order.
TEST(ParticipatingWaitTest, WorkerWaiterExecutesOnlySameCounterTasks)
{
    // Declared before the pool: the worker task can still use them after the release, or when an
    // ASSERT returns early.
    std::atomic<bool> foreignPlanted{false};
    std::atomic<bool> workerTaskStarted{false};
    std::atomic<int> foreignRan{0};
    std::atomic<int> taggedRan{0};
    std::atomic<int> foreignSeenDuringWait{-1};
    std::atomic<int> taggedSeenAfterWait{-1};
    std::atomic<bool> done{false};
    JobSystem::WorkStealingThreadPool pool(1);

    pool.EnqueueWork(
        [&]
        {
            workerTaskStarted.store(true, std::memory_order_release);
            while (!foreignPlanted.load(std::memory_order_acquire))
            {
                std::this_thread::yield();
            }

            // The foreign tasks now sit in the pool queues ahead of anything
            // below. Fork tagged work and join it from this WORKER thread.
            JobSystem::JobCounter counter;
            for (int t = 0; t < 8; ++t)
            {
                pool.Run([&taggedRan] { taggedRan.fetch_add(1, std::memory_order_relaxed); },
                         counter);
            }
            pool.Wait(counter); // participates: consumes ONLY the 8 tagged tasks

            foreignSeenDuringWait.store(foreignRan.load(std::memory_order_relaxed),
                                        std::memory_order_relaxed);
            taggedSeenAfterWait.store(taggedRan.load(std::memory_order_relaxed),
                                      std::memory_order_relaxed);
            done.store(true, std::memory_order_release);
        });

    while (!workerTaskStarted.load(std::memory_order_acquire))
    {
        std::this_thread::yield();
    }
    for (int f = 0; f < 4; ++f)
    {
        pool.EnqueueWork([&foreignRan] { foreignRan.fetch_add(1, std::memory_order_relaxed); });
    }
    foreignPlanted.store(true, std::memory_order_release);

    const auto deadline = SteadyClock::now() + std::chrono::seconds(30);
    while (!done.load(std::memory_order_acquire) && SteadyClock::now() < deadline)
    {
        std::this_thread::yield();
    }
    ASSERT_TRUE(done.load()) << "participating wait deadlocked on the single-worker pool";

    EXPECT_EQ(foreignSeenDuringWait.load(), 0)
        << "participating Wait executed foreign (non-counter) tasks — arbitrary drain";
    EXPECT_EQ(taggedSeenAfterWait.load(), 8);

    // The foreign tasks were never dropped: the worker reaches them after the
    // waiting task returns.
    const auto foreignDeadline = SteadyClock::now() + std::chrono::seconds(30);
    while (foreignRan.load(std::memory_order_relaxed) < 4 && SteadyClock::now() < foreignDeadline)
    {
        std::this_thread::yield();
    }
    EXPECT_EQ(foreignRan.load(), 4);
}

// F17 nested counters: a task counted into A forks counter-B work and waits
// on B from the worker — on a single-worker pool this deadlocks unless the
// waiter participates in B.
TEST(ParticipatingWaitTest, NestedCountersNoDeadlock)
{
    JobSystem::WorkStealingThreadPool pool(1);

    std::atomic<int> innerRan{0};
    std::atomic<bool> outerDone{false};

    JobSystem::JobCounter counterA;
    pool.Run(
        [&]
        {
            JobSystem::JobCounter counterB;
            for (int t = 0; t < 4; ++t)
            {
                pool.Run([&innerRan] { innerRan.fetch_add(1, std::memory_order_relaxed); },
                         counterB);
            }
            pool.Wait(counterB); // worker waits on B while executing an A task
            outerDone.store(true, std::memory_order_release);
        },
        counterA);

    pool.Wait(counterA); // external join
    EXPECT_TRUE(outerDone.load());
    EXPECT_EQ(innerRan.load(), 4);
}

// A waiter that is not a worker joins only at the last decrement: it runs
// the gated jobs it can claim itself (participation, design decision D1) and
// parks for the ones the workers hold, so Wait returns with every job done.
TEST(ParticipatingWaitTest, ExternalWaiterJoinsUntilLastDecrement)
{
    // Declared before the pool: the held job can still read it after the release.
    std::atomic<bool> release{false};
    JobSystem::WorkStealingThreadPool pool(2);

    std::atomic<int> ran{0};
    JobSystem::JobCounter counter;
    for (int t = 0; t < 4; ++t)
    {
        pool.Run(
            [&release, &ran]
            {
                while (!release.load(std::memory_order_acquire))
                {
                    std::this_thread::yield();
                }
                ran.fetch_add(1, std::memory_order_relaxed);
            },
            counter);
    }

    std::thread releaser(
        [&release]
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            release.store(true, std::memory_order_release);
        });

    pool.Wait(counter); // the tasks are gated: returns only after the last decrement
    EXPECT_EQ(ran.load(), 4);
    EXPECT_TRUE(counter.IsZero());
    releaser.join();
}

// Run() racing / following Shutdown(): the stub inherits EnqueueWork's F13c
// never-drop contract, so the envelope always executes (on a worker, in
// Shutdown's drain, or synchronously on the caller) and Wait() always
// returns with the counter fully drained.
TEST(ParticipatingWaitTest, RunVsShutdownNeverStrandsWaiter)
{
    for (int round = 0; round < 20; ++round)
    {
        JobSystem::WorkStealingThreadPool pool(2);
        JobSystem::JobCounter counter;
        std::atomic<int> ran{0};

        std::thread shutdowner([&pool] { pool.Shutdown(); });
        for (int t = 0; t < 64; ++t)
        {
            pool.Run([&ran] { ran.fetch_add(1, std::memory_order_relaxed); }, counter);
        }
        pool.Wait(counter);
        shutdowner.join();

        EXPECT_EQ(ran.load(), 64) << "a Run() racing Shutdown() dropped work (round "
                                  << round << ")";
        EXPECT_TRUE(counter.IsZero());
    }

    // Forks made inside jobs, on the workers, race Shutdown, and the pool is destroyed after them: every fork runs.
    // The test thread and the shutdown wait until a worker has started a job that forks. A test thread that waited on
    // `outer` at once could run all 8 jobs itself, and then no fork of the round would come from a worker.
    for (int round = 0; round < 20; ++round)
    {
        std::atomic<int> ran{0};
        std::atomic<int> onAWorker{0};
        std::atomic<bool> noWorkerStart{false};
        bool workerStarted = false;
        {
            JobSystem::WorkStealingThreadPool pool(2);
            JobSystem::JobCounter outer;
            for (int outerJob = 0; outerJob < 8; ++outerJob)
            {
                pool.Run(
                    [&pool, &ran, &onAWorker]
                    {
                        if (pool.GetCurrentWorkerId() < 2)
                            onAWorker.fetch_add(1, std::memory_order_release);
                        JobSystem::JobCounter inner;
                        for (int t = 0; t < 8; ++t)
                        {
                            pool.Run([&ran] { ran.fetch_add(1, std::memory_order_relaxed); }, inner);
                        }
                        pool.Wait(inner);
                    },
                    outer);
            }
            std::thread shutdowner(
                [&pool, &onAWorker, &noWorkerStart]
                {
                    while (onAWorker.load(std::memory_order_acquire) == 0 &&
                           !noWorkerStart.load(std::memory_order_acquire))
                    {
                        std::this_thread::yield();
                    }
                    pool.Shutdown();
                });
            workerStarted = WaitUntil([&onAWorker] { return onAWorker.load(std::memory_order_acquire) > 0; },
                                      ParkedWaiterDeadline());
            noWorkerStart.store(!workerStarted, std::memory_order_release);
            pool.Wait(outer);
            shutdowner.join();
        }
        EXPECT_TRUE(workerStarted) << "no pool worker started an outer job within " << ParkedWaiterDeadline().count()
                                   << " s (round " << round
                                   << "): no pool worker ran in that time; on a busy machine raise GE_TEST_DEADLINE_SCALE";
        EXPECT_EQ(ran.load(), 64) << "a fork from a job racing Shutdown() dropped work (round " << round << ")";
        if (!workerStarted)
        {
            break;
        }
    }

    // Post-shutdown Run: executes synchronously on the caller, counter drains.
    JobSystem::WorkStealingThreadPool pool(2);
    pool.Shutdown();
    JobSystem::JobCounter counter;
    std::atomic<int> ran{0};
    pool.Run([&ran] { ran.fetch_add(1, std::memory_order_relaxed); }, counter);
    pool.Wait(counter);
    EXPECT_EQ(ran.load(), 1);
    EXPECT_TRUE(counter.IsZero());
}

// Slice-5 audit findings 1+6: a pool worker PARKED inside a participating
// Wait must be woken by a cross-thread Run() on the same counter — the
// publish-side notify (inside Run's critical section) is the only wake arrow
// that reaches it, and it had zero coverage. Driven deterministically: one
// long-running envelope occupies the other worker (tagged occupancy == 0,
// count > 0 -> the waiter parks), then an EXTERNAL thread Runs a fresh task
// into the counter while the waiter is parked.
//
// The finding-1 UAF shape rides on top: the counter is destroyed IMMEDIATELY
// after the waiter's Wait() returns, while the external Run() may still be in
// its post-publish tail. Post-fix, Run's last counter touch is inside its
// publish critical section, so this is safe; pre-fix, the trailing
// NotifyPublished locks the destroyed counter's mutex (crash/deadlock —
// manifests under the loop without ASan). A main-thread pin (bare Add,
// dropped by the late task itself) keeps the counter provably alive for the
// external Run() call itself without serializing away the racy tail.
TEST(ParticipatingWaitTest, ParkedParticipatingWaiterWokenByCrossThreadRun)
{
    JobSystem::WorkStealingThreadPool pool(2);

    constexpr int kIterations = 1000;
    constexpr int kProgressStride = 100;
    for (int i = 0; i < kIterations; ++i)
    {
        if (i % kProgressStride == 0)
        {
            // Progress heartbeat: under CI load an iteration legitimately
            // stretches to 100s of ms (scheduler-bound), and a silent
            // 1000-iteration loop is externally indistinguishable from a
            // wedge (PR #342 triage).
            std::printf("[ParkedWaiter] iteration %d/%d\n", i, kIterations);
            std::fflush(stdout);
        }

        std::atomic<bool> releaseLong{false};
        std::atomic<bool> longRan{false};
        std::atomic<bool> lateRan{false};
        std::atomic<bool> waiterEntered{false};
        std::atomic<bool> waiterDone{false};
        std::atomic<bool> trueZeroAtWaitReturn{false};

        std::thread runner;
        {
            JobSystem::JobCounter counter;
            counter.Add(1); // pin: dropped by the late task's body

            // Occupies one worker; holds count > 0 while its envelope has
            // already been consumed (tagged occupancy 0 — the parked-
            // participant precondition).
            pool.Run(
                [&releaseLong, &longRan]
                {
                    while (!releaseLong.load(std::memory_order_acquire))
                    {
                        std::this_thread::yield();
                    }
                    longRan.store(true, std::memory_order_release);
                },
                counter);

            // The other worker becomes the participating waiter.
            pool.EnqueueWork(
                [&]
                {
                    waiterEntered.store(true, std::memory_order_release);
                    pool.Wait(counter);
                    // Wait returned => true zero: every counted task (long,
                    // late, pin) already completed, and the counter's
                    // acq_rel decrement chain publishes their writes.
                    trueZeroAtWaitReturn.store(longRan.load(std::memory_order_acquire) &&
                                                   lateRan.load(std::memory_order_acquire),
                                               std::memory_order_release);
                    waiterDone.store(true, std::memory_order_release);
                });

            const auto enterDeadline = SteadyClock::now() + ParkedWaiterDeadline();
            while (!waiterEntered.load(std::memory_order_acquire))
            {
                if (SteadyClock::now() >= enterDeadline)
                {
                    ADD_FAILURE() << "waiter task never started (iter " << i << ")";
                    // Unwedge without destructing live state: release the
                    // long task, drop the pin ourselves (the late Run was
                    // never submitted on this path), then drain the pool so
                    // the queued waiter task executes — against still-alive
                    // captures — and returns on the zeroed counter. Only
                    // then may the counter leave scope. `runner` was never
                    // started (not joinable), so its destructor is safe.
                    releaseLong.store(true, std::memory_order_release);
                    counter.Decrement();
                    pool.Shutdown();
                    return;
                }
                std::this_thread::yield();
            }
            BusyWaitUs(100); // let the waiter actually park (count>0, occupancy 0)

            // EXTERNAL thread publishes into the counter while the waiter is
            // parked. Both workers are busy (long + waiter), so the parked
            // participant is the consumer that must wake for this envelope.
            // The late task drops the main-thread pin, so the counter's zero
            // crossing races the external Run()'s post-publish tail.
            runner = std::thread(
                [&pool, &counter, &lateRan]
                {
                    pool.Run(
                        [&lateRan, &counter]
                        {
                            lateRan.store(true, std::memory_order_release);
                            counter.Decrement(); // drop the main-thread pin
                        },
                        counter);
                });

            releaseLong.store(true, std::memory_order_release);

            const auto deadline = SteadyClock::now() + ParkedWaiterDeadline();
            while (!waiterDone.load(std::memory_order_acquire) && SteadyClock::now() < deadline)
            {
                std::this_thread::yield();
            }
            if (!waiterDone.load(std::memory_order_acquire))
            {
                // Deadline tripped. Do NOT fall off the test body with a
                // live counter: worker B may still be parked inside
                // Wait(counter) — destructing the counter under it is UB on
                // the condvar, trips the dtor's count!=0 Debug assert (a
                // modal dialog without the suite's CRT report-mode fix), and
                // would destruct `runner` joinable (std::terminate). This
                // exact sequence was the ~12-minute "wedge" in the PR #342
                // triage. Record the failure, then unwedge in dependency
                // order: join the runner (its Run is published; F13c — the
                // late task WILL execute and zero the counter), then wait for
                // the waiter to leave Wait() before the counter leaves scope.
                ADD_FAILURE() << "parked participating waiter did not wake within "
                              << ParkedWaiterDeadline().count() << "s (iter " << i
                              << ") — lost wakeup, or set GE_TEST_DEADLINE_SCALE on a "
                                 "saturated box";
                runner.join();
                int waitedMs = 0;
                while (!waiterDone.load(std::memory_order_acquire))
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    waitedMs += 100;
                    if (waitedMs % 5000 == 0)
                    {
                        std::fprintf(stderr,
                                     "[ParkedWaiter] still draining the parked waiter (%ds)\n",
                                     waitedMs / 1000);
                        std::fflush(stderr);
                    }
                }
                return; // counter destructs only now, drained and zero
            }
        } // counter destroyed IMMEDIATELY after Wait returned (finding-1 shape),
          // while the external Run may still be in its post-publish tail
        runner.join();

        // Verified OUTSIDE the counter scope and after the join: an
        // early-returning ASSERT here must not destruct `runner` joinable or
        // race the counter teardown.
        ASSERT_TRUE(trueZeroAtWaitReturn.load())
            << "Wait returned before all counted tasks completed (iter " << i << ")";
        ASSERT_TRUE(lateRan.load());
        ASSERT_TRUE(longRan.load());
    }
}

// Finding-1 accelerant: leftover no-op stubs — stubs whose envelopes were
// eaten by a participating waiter — coexist in the pool queues with FRESH
// Runs on the same counter. A leftover stub can consume and COMPLETE a fresh
// envelope the instant its enqueue commits, which is exactly what makes the
// producer's post-publish window lethal pre-fix: zero-crossing, waiter
// release, and counter destruction can all happen while the producer is
// still inside Run(). The pin (dropped by the last fresh task) keeps the
// counter alive for the producer's Run() calls themselves while leaving the
// post-publish tail of the LAST Run racing the destruction.
TEST(JobCounterStressTest, LeftoverStubsCoexistWithFreshRuns)
{
    JobSystem::WorkStealingThreadPool pool(4);

    constexpr int kIterations = 2000;
    constexpr int kPhase1Fanout = 8;
    constexpr int kFreshRuns = 4;
    std::atomic<uint64_t> sink{0};

    for (int i = 0; i < kIterations; ++i)
    {
        std::thread producer;
        {
            JobSystem::JobCounter counter;

            // Phase 1: fork tagged work and join it from a WORKER. The
            // participating waiter races the stubs for the envelopes, so
            // some stubs are left behind to no-op — they are still draining
            // through the pool queues when phase 2 publishes.
            std::atomic<bool> joined{false};
            pool.EnqueueWork(
                [&pool, &counter, &sink, &joined]
                {
                    for (int t = 0; t < kPhase1Fanout; ++t)
                    {
                        pool.Run([&sink] { sink.fetch_add(1, std::memory_order_relaxed); },
                                 counter);
                    }
                    pool.Wait(counter); // participates: eats envelopes ahead of their stubs
                    joined.store(true, std::memory_order_release);
                });
            while (!joined.load(std::memory_order_acquire))
            {
                std::this_thread::yield();
            }

            // Phase 2: fresh Runs on the SAME counter from another thread,
            // racing the leftover stubs. The last fresh task drops the pin.
            counter.Add(1); // pin
            producer = std::thread(
                [&pool, &counter, &sink]
                {
                    for (int t = 0; t < kFreshRuns - 1; ++t)
                    {
                        pool.Run([&sink] { sink.fetch_add(1, std::memory_order_relaxed); },
                                 counter);
                    }
                    pool.Run(
                        [&sink, &counter]
                        {
                            sink.fetch_add(1, std::memory_order_relaxed);
                            counter.Decrement(); // drop the pin
                        },
                        counter);
                });

            pool.Wait(counter); // external join
        } // counter destroyed immediately; the producer's last Run may still be in its tail
        producer.join();
    }

    EXPECT_EQ(sink.load(),
              static_cast<uint64_t>(kIterations) * (kPhase1Fanout + kFreshRuns));
}

namespace {

// The forks of the strand storm. A fork that never returns keeps this state alive on its thread.
struct StrandStorm
{
    std::atomic<uint64_t> Sink{0};
    std::mt19937 Rng{0x5EED5};
    double WorstUs = 0.0;
    // Declared last: its destructor joins the workers while the state above still exists.
    JobSystem::WorkStealingThreadPool Pool{4};

    void RunForks(int forks)
    {
        std::uniform_int_distribution<int> gapUs(0, 200);
        for (int i = 0; i < forks; ++i)
        {
            const auto t0 = SteadyClock::now();
            JobSystem::JobCounter counter;
            Pool.Run([this] { Sink.fetch_add(1, std::memory_order_relaxed); }, counter);
            Pool.Run([this] { Sink.fetch_add(1, std::memory_order_relaxed); }, counter);
            Pool.Wait(counter);
            WorstUs = std::max(WorstUs, ElapsedUs(t0, SteadyClock::now()));
            BusyWaitUs(gapUs(Rng));
        }
    }
};

} // namespace

// Strand detector for the JobCounter path. The waiter runs each of its jobs that no worker has claimed, so a
// lost worker wake strands no fork. A lost wake of the waiter does: its wait has no backstop, so the fork ends
// at the hang guard.
TEST(JobCounterStrandTest, NoBackstopRescueUnderStorm)
{
    constexpr int kRounds = 300;
    constexpr int kForksPerRound = 100;
    auto storm = std::make_unique<StrandStorm>();
    storm->Pool.SetSleepBackstopForTest(kBackstopPastHangGuardUs);
    const LatencyBudget budget = ReadLatencyBudget();
    for (int round = 0; round < kRounds; ++round)
    {
        if (!ForkReturnsInTime([raw = storm.get()] { raw->RunForks(kForksPerRound); }))
        {
            ADD_FAILURE() << "a fork of round " << round << " never returned: the wake of its waiter was lost";
            // Leaked: the forking thread still refers to it.
            storm.release();
            return;
        }
    }

    std::printf("[JobCounterStrand] forks=%d worst=%.1fus\n", kRounds * kForksPerRound, storm->WorstUs);
    ExpectWithinBudget(storm->WorstUs, kStressLatencyLineUs, budget, "JobCounterStrand worst fork");
    EXPECT_EQ(storm->Sink.load(), static_cast<uint64_t>(kRounds) * kForksPerRound * 2);
}

namespace {

// Spins on the clock for `us` microseconds and yields its core to no other thread, as a job that computes does.
void SpinOnTheClockUs(int us)
{
    const auto deadline = SteadyClock::now() + std::chrono::microseconds(us);
    while (SteadyClock::now() < deadline)
    {
    }
}

double Percentile(std::vector<double>& sorted, double p)
{
    if (sorted.empty())
        return 0.0;
    const double idx = p * static_cast<double>(sorted.size() - 1);
    return sorted[static_cast<size_t>(idx + 0.5)];
}

} // namespace

// JobCounter fork-join round-trip bench (Run x8 + Wait, warm storm shape —
// same gaps as BENCHMARK_WarmStormFork so the rows are comparable). The
// primitive pays one envelope + one stub per task versus ParallelFor's
// single batch publish; the row quantifies that delta. The hard gate is
// deliberately loose (sanity against strands); the <20us warm-storm gate
// lives on the ParallelFor fork bench (WakeProtocolAndSpinTests).
TEST(JobSystemBench, BENCHMARK_JobCounterForkJoin)
{
    const LatencyBudget budget = ReadLatencyBudget();
    JobSystem::WorkStealingThreadPool pool(8);
    pool.SetSpinConfigForTest(100, 2);

    constexpr int kIterations = 3000;
    constexpr int kFanout = 8;
    std::mt19937 rng(0xBE7C);
    std::uniform_int_distribution<int> gapUs(20, 50);

    std::atomic<uint64_t> sink{0};
    auto fork = [&]
    {
        JobSystem::JobCounter counter;
        for (int t = 0; t < kFanout; ++t)
        {
            pool.Run([&sink] { sink.fetch_add(1, std::memory_order_relaxed); }, counter);
        }
        pool.Wait(counter);
    };

    for (int i = 0; i < 100; ++i) // warmup, not measured
    {
        fork();
    }

    std::vector<double> samples;
    samples.reserve(kIterations);
    for (int i = 0; i < kIterations; ++i)
    {
        BusyWaitUs(gapUs(rng));
        const auto t0 = SteadyClock::now();
        fork();
        samples.push_back(ElapsedUs(t0, SteadyClock::now()));
    }

    std::sort(samples.begin(), samples.end());
    std::printf("[bench] jobcounter-forkjoin x%d    median=%8.2fus p99=%8.2fus p99.9=%8.2fus worst=%8.2fus\n",
                kFanout, Percentile(samples, 0.5), Percentile(samples, 0.99), Percentile(samples, 0.999),
                samples.back());
    ExpectWithinBudget(Percentile(samples, 0.5), 100.0, budget, "JobCounterForkJoin median us (a strand)");
}

// The ParallelFor fork at the shape of the JobCounter bench above: 8 chunks of
// one element on an 8-worker pool (the caller and 7 helpers), 20-50 us apart,
// so a fork often meets workers that just went idle.
TEST(JobSystemBench, BENCHMARK_ParallelFor8)
{
    const LatencyBudget budget = ReadLatencyBudget();
    JobSystem::WorkStealingThreadPool pool(8);
    pool.SetSpinConfigForTest(100, 2);

    constexpr int kIterations = 2000;
    constexpr size_t kChunks = 8;
    std::mt19937 rng(0xBE7D);
    std::uniform_int_distribution<int> gapUs(20, 50);

    std::atomic<uint64_t> sink{0};
    auto fork = [&]
    {
        JobSystem::ParallelFor(&pool, kChunks,
                               [&sink](size_t begin, size_t end) { sink.fetch_add(end - begin, std::memory_order_relaxed); },
                               1);
    };

    for (int i = 0; i < 100; ++i) // warmup, not measured
    {
        fork();
    }

    std::vector<double> samples;
    samples.reserve(kIterations);
    for (int i = 0; i < kIterations; ++i)
    {
        BusyWaitUs(gapUs(rng));
        const auto t0 = SteadyClock::now();
        fork();
        samples.push_back(ElapsedUs(t0, SteadyClock::now()));
    }

    std::sort(samples.begin(), samples.end());
    std::printf("[bench] parallelfor x%zu            median=%8.2fus p99=%8.2fus p99.9=%8.2fus worst=%8.2fus\n",
                kChunks, Percentile(samples, 0.5), Percentile(samples, 0.99), Percentile(samples, 0.999),
                samples.back());
    EXPECT_EQ(sink.load(), (100 + kIterations) * kChunks);
    ExpectWithinBudget(Percentile(samples, 0.5), 100.0, budget, "ParallelFor8 median us");
}

// A fork of a few large jobs: 8 Runs of about 200 us of busy work each on the 8-worker pool, then Wait. Two rows: the
// fan-out (the first Run to the start of the last job) and the whole fork and join. The gate is loose, against strands:
// the median fork and join stays under ten times the jobs run one after another.
TEST(JobSystemBench, BENCHMARK_JobCounterFanOutLargeJobs)
{
    const LatencyBudget budget = ReadLatencyBudget();
    JobSystem::WorkStealingThreadPool pool(8);
    pool.SetSpinConfigForTest(100, 2);

    constexpr int kIterations = 1000;
    constexpr int kFanout = 8;
    constexpr int kJobUs = 200;
    std::mt19937 rng(0xBE7E);
    std::uniform_int_distribution<int> gapUs(20, 50);

    std::atomic<uint64_t> sink{0};
    std::array<SteadyClock::time_point, kFanout> starts{};
    SteadyClock::time_point joined{};
    auto fork = [&]
    {
        JobSystem::JobCounter counter;
        for (int t = 0; t < kFanout; ++t)
        {
            pool.Run(
                [&sink, &starts, t]
                {
                    starts[t] = SteadyClock::now();
                    SpinOnTheClockUs(kJobUs);
                    sink.fetch_add(1, std::memory_order_relaxed);
                },
                counter);
        }
        pool.Wait(counter);
        joined = SteadyClock::now();
    };

    for (int i = 0; i < 100; ++i) // warmup, not measured
    {
        fork();
    }

    std::vector<double> fanOut;
    std::vector<double> forkJoin;
    fanOut.reserve(kIterations);
    forkJoin.reserve(kIterations);
    for (int i = 0; i < kIterations; ++i)
    {
        BusyWaitUs(gapUs(rng));
        const auto t0 = SteadyClock::now();
        fork();
        fanOut.push_back(ElapsedUs(t0, *std::max_element(starts.begin(), starts.end())));
        forkJoin.push_back(ElapsedUs(t0, joined));
    }

    std::sort(fanOut.begin(), fanOut.end());
    std::sort(forkJoin.begin(), forkJoin.end());
    std::printf("[bench] jobcounter-fanout-large x%d     median=%8.2fus p99=%8.2fus p99.9=%8.2fus worst=%8.2fus\n",
                kFanout, Percentile(fanOut, 0.5), Percentile(fanOut, 0.99), Percentile(fanOut, 0.999), fanOut.back());
    std::printf("[bench] jobcounter-forkjoin-large x%d   median=%8.2fus p99=%8.2fus p99.9=%8.2fus worst=%8.2fus\n",
                kFanout, Percentile(forkJoin, 0.5), Percentile(forkJoin, 0.99), Percentile(forkJoin, 0.999),
                forkJoin.back());
    EXPECT_EQ(sink.load(), static_cast<uint64_t>(100 + kIterations) * kFanout);
    ExpectWithinBudget(Percentile(forkJoin, 0.5), 10.0 * kFanout * kJobUs, budget,
                       "JobCounterFanOutLargeJobs fork-join median us (a strand)");
}

namespace
{

constexpr uint32_t kParkedWorkers = 8;

// Waits until every worker of the pool is idle (at most 50 ms), then for a gap more. Returns the idle count read
// last: with the spin path off, an idle worker is parked or parks next.
uint32_t WaitUntilEveryWorkerParks(JobSystem::WorkStealingThreadPool& pool, int gapUs)
{
    const auto deadline = SteadyClock::now() + std::chrono::milliseconds(50);
    while (pool.GetIdleCountForTests() < kParkedWorkers && SteadyClock::now() < deadline)
    {
    }
    BusyWaitUs(gapUs);
    return pool.GetIdleCountForTests();
}

// The fan-out bench on a parked pool: the spin path off, the sleep backstop at 100 ms, and every worker parked
// before each fork. A job whose bit in tinyMask is set does no work; the others spin 200 us. The row: the first Run
// to the moment the last job outside tinyMask has started. The row prints how many forks met a fully parked pool.
void RunParkedFanOutBench(const char* row, int fanout, uint32_t tinyMask)
{
    constexpr int kWarmup = 20;
    constexpr int kIterations = 1000;
    constexpr int kJobUs = 200;
    constexpr uint32_t kBackstopUs = 100000;
    ASSERT_LE(fanout, static_cast<int>(kParkedWorkers)) << "starts holds one time for each parked worker";
    JobSystem::WorkStealingThreadPool pool(kParkedWorkers);
    pool.SetSpinConfigForTest(0, 2);
    pool.SetSleepBackstopForTest(kBackstopUs);
    std::mt19937 rng(0xBE7F);
    std::uniform_int_distribution<int> gapUs(100, 200);

    std::atomic<uint64_t> sink{0};
    std::array<SteadyClock::time_point, kParkedWorkers> starts{};
    const auto fork = [&]
    {
        JobSystem::JobCounter counter;
        for (int t = 0; t < fanout; ++t)
        {
            const int us = ((tinyMask >> t) & 1u) ? 0 : kJobUs;
            pool.Run(
                [&sink, &starts, t, us]
                {
                    starts[t] = SteadyClock::now();
                    SpinOnTheClockUs(us);
                    sink.fetch_add(1, std::memory_order_relaxed);
                },
                counter);
        }
        pool.Wait(counter);
    };

    for (int i = 0; i < kWarmup; ++i)
    {
        WaitUntilEveryWorkerParks(pool, gapUs(rng));
        fork();
    }
    std::vector<double> lastStart;
    lastStart.reserve(kIterations);
    int parkedForks = 0;
    for (int i = 0; i < kIterations; ++i)
    {
        const uint32_t idle = WaitUntilEveryWorkerParks(pool, gapUs(rng));
        const auto t0 = SteadyClock::now();
        fork();
        parkedForks += idle == kParkedWorkers ? 1 : 0;
        SteadyClock::time_point last = t0;
        for (int t = 0; t < fanout; ++t)
        {
            if (((tinyMask >> t) & 1u) == 0 && starts[t] > last)
                last = starts[t];
        }
        lastStart.push_back(ElapsedUs(t0, last));
    }

    std::sort(lastStart.begin(), lastStart.end());
    std::printf("[bench] %s x%d median=%8.2fus p99=%8.2fus p99.9=%8.2fus worst=%8.2fus parked=%d/%d\n", row, fanout,
                Percentile(lastStart, 0.5), Percentile(lastStart, 0.99), Percentile(lastStart, 0.999),
                lastStart.back(), parkedForks, kIterations);
    EXPECT_EQ(sink.load(), static_cast<uint64_t>(kWarmup + kIterations) * fanout);
}

} // namespace

// The fan-out bench on a fully parked pool: 8 and 4 large jobs.
TEST(JobSystemBench, BENCHMARK_JobCounterFanOutLargeJobsParked8)
{
    RunParkedFanOutBench("jobcounter-fanout-large-parked", 8, 0u);
}

TEST(JobSystemBench, BENCHMARK_JobCounterFanOutLargeJobsParked4)
{
    RunParkedFanOutBench("jobcounter-fanout-large-parked", 4, 0u);
}

// A wave of mixed sizes on a parked pool: the jobs at even Run indices are tiny, the others large, so a visit that
// claims in Run order takes a tiny job first and a large job next. The row: until the last large job has started.
TEST(JobSystemBench, BENCHMARK_JobCounterFanOutMixedParked)
{
    RunParkedFanOutBench("jobcounter-fanout-mixed-parked", 8, 0x55u);
}

} // namespace GameEngine::Tests
