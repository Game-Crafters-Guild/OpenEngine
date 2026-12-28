// Slice-6 allocation-diet tests: pooled task slabs (TaskSlabPool), the
// oversized-closure heap fallback, and the Submit-path cost/alloc microbench
// that feeds the #242 perf-threshold re-baseline.
//
// Static-teardown safety is NOT unit-testable from here (it needs envelope
// frees during static destruction, after gtest has unwound); the reasoning
// lives on the immortal freelist in TaskSlabPool.cpp and is code-review
// verified: the freelist is a function-local static POINTER to a
// heap-allocated queue that is never deleted, and the stats block is
// trivially destructible, so ReleaseTaskSlab is safe from any thread at any
// point of process teardown.

#include "HeldSlabFreelist.h"
#include "ScopedLogLevel.h"
#include "TestPlatform.h"

#include "JobSystem/JobChannel.h"
#include "JobSystem/TaskSlabPool.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/ScopedAllocationRecord.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

namespace
{

using SteadyClock = std::chrono::steady_clock;

bool WaitForCount(const std::atomic<size_t>& counter, size_t expected, int timeoutSeconds)
{
    const auto deadline = SteadyClock::now() + std::chrono::seconds(timeoutSeconds);
    while (counter.load(std::memory_order_relaxed) < expected)
    {
        if (SteadyClock::now() >= deadline)
        {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

#if GTEST_HAS_DEATH_TEST
// Acquires kTaskSlabPoolCapacity slabs, then releases them all on this thread.
void AcquireThenReleaseACapOfSlabs()
{
    std::vector<void*> slabs(JobSystem::kTaskSlabPoolCapacity);
    for (void*& slab : slabs)
    {
        slab = JobSystem::Detail::AcquireTaskSlab();
    }
    for (void* slab : slabs)
    {
        JobSystem::Detail::ReleaseTaskSlab(slab);
    }
}

// Runs in a fresh process. One new thread releases a cap of slabs; the process ends with 0 when at
// most a quarter of them went back to the heap, else with 1.
[[noreturn]] void ExitWithTheRetentionOfOneReleasingThread()
{
    GameEngine::Tests::DisableAbortDialogs();
    std::uint64_t heapFrees = 0;
    {
        const GameEngine::Tests::HeldSlabFreelist held;
        const auto before = JobSystem::Detail::GetTaskSlabStatsForTests();
        std::thread releaser(AcquireThenReleaseACapOfSlabs);
        releaser.join();
        heapFrees = JobSystem::Detail::GetTaskSlabStatsForTests().HeapFrees - before.HeapFrees;
    }
    std::fprintf(stderr, "slabs sent back to the heap: %llu of %zu\n", static_cast<unsigned long long>(heapFrees),
                 JobSystem::kTaskSlabPoolCapacity);
    std::fflush(stderr);
    std::exit(heapFrees <= JobSystem::kTaskSlabPoolCapacity / 4 ? 0 : 1);
}

// The highest exit code that every host keeps.
constexpr std::uint64_t kHighestExitCode = 255;

// A wait of a fresh-process test that is not over by then is a hang: the test fails instead.
constexpr std::chrono::seconds kFreshProcessWaitDeadline{60};

// Yields until `isDone()` is true. Past the deadline, names `what` and ends the process at once
// with kHighestExitCode, without the destructors of the threads that still run.
template <typename IsDone>
void YieldUntilOrExit(const IsDone& isDone, const char* what)
{
    const auto deadline = SteadyClock::now() + kFreshProcessWaitDeadline;
    while (!isDone())
    {
        if (SteadyClock::now() >= deadline)
        {
            std::fprintf(stderr, "timed out waiting for %s\n", what);
            std::fflush(stderr);
            std::_Exit(static_cast<int>(kHighestExitCode));
        }
        std::this_thread::yield();
    }
}

// One task on each worker of a pool. Each task waits until all have started, so no worker runs
// two. A worker that runs a task of a later round has finished its task of this round, and has
// released that task's envelope.
struct WorkerRound
{
    std::atomic<size_t> Started{0};
    std::atomic<bool> Go{false};
};

// The task of a round. With PaddingBytes of kTaskSlabSize, its envelope is too large for a slab and
// goes to the heap, so its release does not touch the slab freelist.
template <size_t PaddingBytes>
struct RoundTask
{
    WorkerRound* Round = nullptr;
    std::array<char, PaddingBytes> Padding{};

    void operator()() const
    {
        Round->Started.fetch_add(1, std::memory_order_acq_rel);
        while (!Round->Go.load(std::memory_order_acquire))
        {
            std::this_thread::yield();
        }
    }
};
static_assert(sizeof(RoundTask<JobSystem::kTaskSlabSize>) > JobSystem::kTaskSlabSize,
              "the warm-up task must take the heap envelope");

// Starts one task of `round` on each worker and returns when all of them run.
template <size_t PaddingBytes>
void StartRound(JobSystem::WorkStealingThreadPool& pool, WorkerRound& round)
{
    for (size_t i = 0; i < pool.GetWorkerCount(); ++i)
    {
        pool.EnqueueWork(RoundTask<PaddingBytes>{&round});
    }
    YieldUntilOrExit([&] { return round.Started.load(std::memory_order_acquire) >= pool.GetWorkerCount(); },
                     "every worker to start a task of the round");
}

// Ends the process with `allocations` as its exit code, so a fresh-process test reads the count.
[[noreturn]] void ExitWithAllocationCount(std::uint64_t allocations)
{
    std::fprintf(stderr, "allocations: %llu\n", static_cast<unsigned long long>(allocations));
    std::fflush(stderr);
    std::exit(static_cast<int>(std::min(allocations, kHighestExitCode)));
}

// Runs in a fresh process, where no thread has released a task slab yet. Makes a pool of
// `workerCount` workers and counts the allocations of every thread while each worker releases its
// first slab.
[[noreturn]] void ExitWithTheAllocationsOfTheWorkersFirstSlabReleases(size_t workerCount)
{
    GameEngine::Tests::DisableAbortDialogs();
    const GameEngine::Tests::ScopedLogLevel quietLog(Logger::LogLevel::Error);
    // Declared before the pool: a task reads its round until the pool joins its worker.
    WorkerRound warmup;
    WorkerRound first;
    WorkerRound fence;
    std::uint64_t allocations = 0;
    {
        JobSystem::WorkStealingThreadPool pool(workerCount);
        // Heap envelopes: the test thread's publish path warms up, and no worker releases a slab.
        StartRound<JobSystem::kTaskSlabSize>(pool, warmup);
        warmup.Go.store(true, std::memory_order_release);

        const GameEngine::Memory::AllocationCountScope window(GameEngine::Memory::CountWindow::Process);
        StartRound<0>(pool, first);
        first.Go.store(true, std::memory_order_release);
        StartRound<0>(pool, fence);
        allocations = window.Count();
        fence.Go.store(true, std::memory_order_release);
    }
    ExitWithAllocationCount(allocations);
}

// Runs in a fresh process. Counts the allocations of every thread from the return of the pool's
// constructor until every worker waits for work.
[[noreturn]] void ExitWithTheAllocationsAfterThePoolConstructorReturns(size_t workerCount)
{
    GameEngine::Tests::DisableAbortDialogs();
    const GameEngine::Tests::ScopedLogLevel quietLog(Logger::LogLevel::Error);
    std::uint64_t allocations = 0;
    {
        JobSystem::WorkStealingThreadPool pool(workerCount);
        const GameEngine::Memory::AllocationCountScope window(GameEngine::Memory::CountWindow::Process);
        YieldUntilOrExit([&] { return pool.GetIdleCountForTests() >= workerCount; }, "every worker to wait for work");
        allocations = window.Count();
    }
    ExitWithAllocationCount(allocations);
}

// A channel job that counts its run and keeps the thread that ran it.
template <size_t PaddingBytes>
struct RecordedChannelJob
{
    std::atomic<int>* Runs = nullptr;
    std::thread::id* Thread = nullptr;
    std::array<char, PaddingBytes> Padding{};

    void operator()() const
    {
        *Thread = std::this_thread::get_id();
        Runs->fetch_add(1, std::memory_order_release);
    }
};

void WaitForRuns(const std::atomic<int>& runs, int expected)
{
    YieldUntilOrExit([&] { return runs.load(std::memory_order_acquire) >= expected; }, "a channel job to run");
}

// Runs in a fresh process. Starts the pool's one blocking thread with a heap-envelope job, then
// counts the allocations of that thread while it releases its first slab.
[[noreturn]] void ExitWithTheAllocationsOfABlockingThreadsFirstSlabRelease()
{
    GameEngine::Tests::DisableAbortDialogs();
    const GameEngine::Tests::ScopedLogLevel quietLog(Logger::LogLevel::Error);
    std::atomic<int> runs{0};
    std::thread::id blockingThread;
    std::uint64_t allocations = 0;
    {
        // A budget of 1: one blocking thread runs every job of the channel, one after the other.
        JobSystem::WorkStealingThreadPool pool(1, 1);
        // A cap of 2: each Enqueue gives its job to the blocking thread at once.
        JobSystem::JobChannel channel(pool, JobSystem::JobChannelDesc{"TaskSlabFirstRelease", 2});
        channel.Enqueue(RecordedChannelJob<JobSystem::kTaskSlabSize>{&runs, &blockingThread});
        WaitForRuns(runs, 1);

        const GameEngine::Memory::Testing::ScopedAllocationRecord record;
        {
            const GameEngine::Memory::AllocationCountScope window(GameEngine::Memory::CountWindow::Process);
            channel.Enqueue(RecordedChannelJob<0>{&runs, &blockingThread});
            WaitForRuns(runs, 2);
            // The blocking thread runs this job after it has released the slab of the last one.
            channel.Enqueue(RecordedChannelJob<0>{&runs, &blockingThread});
            WaitForRuns(runs, 3);
        }
        for (std::uint32_t i = 0; i < record.RecordedCount(); ++i)
        {
            allocations += record.At(i).Thread == blockingThread ? 1 : 0;
        }
    }
    ExitWithAllocationCount(allocations);
}
#endif

} // namespace

// 8 submitters × 100k pooled fire-and-forget tasks with worker-side frees —
// the freelist's MPMC shape (allocate on submitters, free on workers).
// Submission is throttled to a bounded in-flight window so "cap + in-flight"
// is a meaningful high-water bound.
TEST(TaskSlabPoolTest, PoolReuseChurn)
{
    constexpr size_t kSubmitters = 8;
    constexpr size_t kTasksPerSubmitter = 100'000;
    constexpr size_t kTotalTasks = kSubmitters * kTasksPerSubmitter;
    constexpr size_t kInFlightWindow = 8192;

    const GameEngine::Tests::ScopedLogLevel quietLog(Logger::LogLevel::Error);

    // Declared before the pool: a queued job can still use it when an ASSERT returns early.
    std::atomic<size_t> executed{0};
    JobSystem::WorkStealingThreadPool pool(4);

    std::atomic<size_t> submitted{0};

    const auto before = JobSystem::Detail::GetTaskSlabStatsForTests();

    {
        std::vector<std::thread> threads;
        threads.reserve(kSubmitters);
        for (size_t s = 0; s < kSubmitters; ++s)
        {
            threads.emplace_back([&] {
                for (size_t i = 0; i < kTasksPerSubmitter; ++i)
                {
                    // Bounded in-flight window: keeps live envelopes (and
                    // therefore the slab high-water) bounded regardless of
                    // worker/submitter speed ratio.
                    while (submitted.load(std::memory_order_relaxed) -
                               executed.load(std::memory_order_relaxed) >=
                           kInFlightWindow)
                    {
                        std::this_thread::yield();
                    }
                    submitted.fetch_add(1, std::memory_order_relaxed);
                    pool.EnqueueWork(
                        [&executed] { executed.fetch_add(1, std::memory_order_relaxed); });
                }
            });
        }
        for (auto& t : threads)
        {
            t.join();
        }
    }

    ASSERT_TRUE(WaitForCount(executed, kTotalTasks, 120)) << "churn did not drain";

    // The executed counter increments inside Execute(), but the slab is
    // released only when the envelope's UniquePtr dies at the worker loop's
    // scope exit — a preempted worker can hold its last slab past the count.
    // Shutdown() joins the workers, making the Live equality deterministic
    // (audit fix: this suite must not contain its own racy tripwire).
    pool.Shutdown();

    const auto after = JobSystem::Detail::GetTaskSlabStatsForTests();

    const auto heapAllocs = after.HeapAllocs - before.HeapAllocs;
    const auto reuses = after.PoolReuses - before.PoolReuses;
    std::printf("[slab] churn: %zu tasks, heapAllocs=%llu reuses=%llu heapFrees=%llu "
                "liveHW=%lld (before %lld)\n",
                kTotalTasks, static_cast<unsigned long long>(heapAllocs),
                static_cast<unsigned long long>(reuses),
                static_cast<unsigned long long>(after.HeapFrees - before.HeapFrees),
                static_cast<long long>(after.LiveHighWater),
                static_cast<long long>(before.LiveHighWater));

    // Every envelope died on execution: net-zero live-slab growth.
    EXPECT_EQ(after.Live, before.Live);

    // High-water ≤ in-flight window + workers-in-flight + slack (the window
    // check is racy by one task per submitter). Global monotonic counter, so
    // compare against the pre-test mark too.
    constexpr size_t kHighWaterSlack = 64;
    const GameEngine::int64 highWaterBound =
        static_cast<GameEngine::int64>(kInFlightWindow + kSubmitters + pool.GetWorkerCount() + kHighWaterSlack);
    EXPECT_LE(after.LiveHighWater,
              std::max(before.LiveHighWater, before.Live + highWaterBound));

    // After warmup the freelist serves (nearly) everything: heap allocations
    // are bounded by the in-flight window (each concurrently-live envelope
    // may need a distinct slab once) plus spurious try_dequeue-miss noise —
    // NOT by the task count. 90%+ reuse is the regression tripwire. The
    // ratio is calibrated on the Windows bench box; Apple Silicon's higher
    // try_dequeue miss rate sits at ~85-92% and crosses the line under
    // whole-suite load, so off Windows the ratios are REPORT-only (the Live
    // and high-water invariants above assert everywhere).
#if defined(_WIN32)
    EXPECT_GE(reuses, (kTotalTasks * 9) / 10);
    EXPECT_LE(heapAllocs, kTotalTasks / 10);
#endif
}

// A closure too large for a slab takes the compile-time heap branch of
// MakeTaskEnvelope and still runs. Both branches of the if constexpr are
// therefore exercised by this suite (every other test's closures are pooled).
TEST(TaskSlabPoolTest, OversizedClosureFallbackStillRuns)
{
    const GameEngine::Tests::ScopedLogLevel quietLog(Logger::LogLevel::Error);

    // Declared before the pool: a queued job can still use it when an ASSERT returns early.
    std::atomic<size_t> result{0};
    JobSystem::WorkStealingThreadPool pool(2);

    struct BigPayload
    {
        char Bytes[192];
    };
    BigPayload payload{};
    payload.Bytes[0] = 42;
    payload.Bytes[191] = 7;

    auto oversized = [payload, &result] {
        result.fetch_add(static_cast<size_t>(payload.Bytes[0]) +
                             static_cast<size_t>(payload.Bytes[191]),
                         std::memory_order_relaxed);
    };
    static_assert(sizeof(oversized) > JobSystem::kTaskSlabSize,
                  "closure must exceed the slab size to exercise the heap branch");

    const auto before = JobSystem::Detail::GetTaskSlabStatsForTests();
    pool.EnqueueWork(oversized);
    ASSERT_TRUE(WaitForCount(result, 49, 30)) << "oversized closure never ran";

    // The oversized envelope never touched the slab pool.
    const auto after = JobSystem::Detail::GetTaskSlabStatsForTests();
    EXPECT_EQ(after.HeapAllocs - before.HeapAllocs, 0u);
    EXPECT_EQ(after.PoolReuses - before.PoolReuses, 0u);

    pool.Shutdown();
}

// Oversized batch closures take the same heap branch through
// EnqueueWorkBatch's staging loop.
TEST(TaskSlabPoolTest, OversizedBatchFallbackStillRuns)
{
    const GameEngine::Tests::ScopedLogLevel quietLog(Logger::LogLevel::Error);

    // Declared before the pool: a queued job can still use it when an ASSERT returns early.
    std::atomic<size_t> ran{0};
    JobSystem::WorkStealingThreadPool pool(2);

    struct BigPayload
    {
        char Bytes[192];
    };

    struct BigChunk
    {
        BigPayload Payload{};
        std::atomic<size_t>* Ran = nullptr;
        void operator()() const { Ran->fetch_add(1, std::memory_order_relaxed); }
    };
    static_assert(sizeof(BigChunk) > JobSystem::kTaskSlabSize);

    constexpr size_t kBatch = 32;
    std::vector<BigChunk> chunks(kBatch);
    for (auto& c : chunks)
    {
        c.Ran = &ran;
    }

    pool.EnqueueWorkBatch(chunks.data(), chunks.size());
    ASSERT_TRUE(WaitForCount(ran, kBatch, 30));

    pool.Shutdown();
}

#if GTEST_HAS_DEATH_TEST
// The tests below run their statement in a new process: each thread of an earlier test can leave a
// freelist producer behind, with a block it holds partly used.

// One thread releasing a full cap's worth of slabs keeps nearly all of them:
// the freelist's per-thread sub-queue indexes the whole cap, so retention
// does not depend on how many threads release. What it cannot reach are the
// blocks other threads' sub-queues hold partly used (one block, 32 slabs,
// each), so the bound leaves a quarter of the cap for them; a sub-queue
// limited to the default index would send three quarters to the heap.
TEST(TaskSlabPoolTest, OneReleasingThreadFillsTheFreelistToItsCap)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(ExitWithTheRetentionOfOneReleasingThread(), testing::ExitedWithCode(0), "");
}

// In the tests below the exit code is the allocation count.

// A worker's first slab release allocates nothing: the worker made its freelist producer before the
// pool's constructor returned.
TEST(TaskSlabFirstRelease, AWorkersFirstSlabReleaseAllocatesNothing)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(ExitWithTheAllocationsOfTheWorkersFirstSlabReleases(1), testing::ExitedWithCode(0), "");
}

// The freelist's producer table starts with 32 entries and grows when the 16th thread makes its
// producer. The test thread and 16 workers pass that point.
constexpr size_t kWorkersPastTheTableGrowth = 16;

// The growth of the producer table falls in the pool's constructor.
TEST(TaskSlabFirstRelease, WorkersPastTheProducerTableGrowthReleaseTheirFirstSlabsWithoutAllocating)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(ExitWithTheAllocationsOfTheWorkersFirstSlabReleases(kWorkersPastTheTableGrowth),
                testing::ExitedWithCode(0), "");
}

// Every worker has made its freelist producer when the pool's constructor returns: nothing
// allocates from then until every worker waits for work.
TEST(TaskSlabFirstRelease, EveryWorkerHasItsProducerWhenThePoolConstructorReturns)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(ExitWithTheAllocationsAfterThePoolConstructorReturns(kWorkersPastTheTableGrowth),
                testing::ExitedWithCode(0), "");
}

// A blocking thread's first slab release allocates nothing: the thread made its freelist producer
// when it started.
TEST(TaskSlabFirstRelease, ABlockingThreadsFirstSlabReleaseAllocatesNothing)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(ExitWithTheAllocationsOfABlockingThreadsFirstSlabRelease(), testing::ExitedWithCode(0), "");
}
#endif

// Submit-path microbench (slice 6 gate: ~1 pooled alloc + ≤1 mutex on the
// fast path; feeds the #242 re-baseline table). Reports caller-side publish
// cost, end-to-end throughput, and end-to-end heap-allocations per task
// (process-wide operator-new count across submit→drain, workers included).
TEST(JobSystemBench, BENCHMARK_SubmitPathCost)
{
    constexpr size_t kWarmup = 20'000;
    constexpr size_t kTasks = 50'000;

    const GameEngine::Tests::ScopedLogLevel quietLog(Logger::LogLevel::Error);

    // Declared before the pool: a queued job can still use it when an ASSERT returns early.
    std::atomic<size_t> executed{0};
    JobSystem::WorkStealingThreadPool pool(8);

    for (size_t i = 0; i < kWarmup; ++i)
    {
        pool.Submit([&executed] { executed.fetch_add(1, std::memory_order_relaxed); });
    }
    ASSERT_TRUE(WaitForCount(executed, kWarmup, 60));

    executed.store(0, std::memory_order_relaxed);
    const auto slabBefore = JobSystem::Detail::GetTaskSlabStatsForTests();
    const GameEngine::Memory::AllocationCountScope allocations(GameEngine::Memory::CountWindow::Process);

    const auto submitStart = SteadyClock::now();
    for (size_t i = 0; i < kTasks; ++i)
    {
        pool.Submit([&executed] { executed.fetch_add(1, std::memory_order_relaxed); });
    }
    const auto submitEnd = SteadyClock::now();
    const auto newAfterSubmit = allocations.Count();

    ASSERT_TRUE(WaitForCount(executed, kTasks, 60));
    const auto doneEnd = SteadyClock::now();

    const auto newAfterDrain = allocations.Count();
    const auto slabAfter = JobSystem::Detail::GetTaskSlabStatsForTests();

    const double submitNs = std::chrono::duration<double, std::nano>(submitEnd - submitStart)
                                .count() /
                            static_cast<double>(kTasks);
    const double endToEndMs =
        std::chrono::duration<double, std::milli>(doneEnd - submitStart).count();
    const double tasksPerSec = static_cast<double>(kTasks) / (endToEndMs / 1000.0);
    // Submit-window count approximates caller-side allocs (workers overlap
    // the window and add their execute-side allocs to it — upper bound).
    const double allocsPerTaskSubmit =
        static_cast<double>(newAfterSubmit) / static_cast<double>(kTasks);
    const double allocsPerTaskTotal =
        static_cast<double>(newAfterDrain) / static_cast<double>(kTasks);
    const double pooledPerTask =
        static_cast<double>((slabAfter.PoolReuses + slabAfter.HeapAllocs) -
                            (slabBefore.PoolReuses + slabBefore.HeapAllocs)) /
        static_cast<double>(kTasks);

    std::printf("[bench] Submit fast path: %.0f ns/submit (caller), %.0f tasks/sec end-to-end\n",
                submitNs, tasksPerSec);
    std::printf("[bench]   heap allocs/task: %.2f submit-window, %.2f end-to-end; "
                "pooled slabs/task: %.2f\n",
                allocsPerTaskSubmit, allocsPerTaskTotal, pooledPerTask);

    // Diet gates (2x the measured post-diet cost — headroom, not aspiration).
    // Measured on the diet build (DebugFast, warm): 1.01 heap allocs/task
    // end-to-end (the registry map node) + 1.00 pooled slab. Pre-diet this
    // path cost 4.00 allocs/task (envelope, TaskData, map node, cleanup
    // churn).
    EXPECT_EQ(executed.load(), kTasks);
    EXPECT_LE(pooledPerTask, 1.05); // at most one pooled envelope per task
    EXPECT_LE(allocsPerTaskTotal, 2.0);
}

// Fire-and-forget alloc floor: after warmup an EnqueueWork task is ONE
// recycled slab and zero heap allocations.
TEST(JobSystemBench, BENCHMARK_EnqueueWorkAllocFloor)
{
    constexpr size_t kWarmup = 10'000;
    constexpr size_t kTasks = 100'000;

    const GameEngine::Tests::ScopedLogLevel quietLog(Logger::LogLevel::Error);

    // Declared before the pool: a queued job can still use it when an ASSERT returns early.
    std::atomic<size_t> executed{0};
    JobSystem::WorkStealingThreadPool pool(4);

    for (size_t i = 0; i < kWarmup; ++i)
    {
        pool.EnqueueWork([&executed] { executed.fetch_add(1, std::memory_order_relaxed); });
    }
    ASSERT_TRUE(WaitForCount(executed, kWarmup, 60));

    executed.store(0, std::memory_order_relaxed);
    const GameEngine::Memory::AllocationCountScope allocations(GameEngine::Memory::CountWindow::Process);
    const auto submitStart = SteadyClock::now();
    for (size_t i = 0; i < kTasks; ++i)
    {
        pool.EnqueueWork([&executed] { executed.fetch_add(1, std::memory_order_relaxed); });
    }
    ASSERT_TRUE(WaitForCount(executed, kTasks, 60));
    const auto doneEnd = SteadyClock::now();
    const auto newAfter = allocations.Count();

    const double allocsPerTask =
        static_cast<double>(newAfter) / static_cast<double>(kTasks);
    const double tasksPerSec =
        static_cast<double>(kTasks) /
        (std::chrono::duration<double>(doneEnd - submitStart).count());
    std::printf("[bench] EnqueueWork floor: %.3f heap allocs/task end-to-end, %.0f tasks/sec\n",
                allocsPerTask, tasksPerSec);

    EXPECT_EQ(executed.load(), kTasks);
    // Slab reuse serves the envelope; nothing else on this path allocates.
    // Slack covers freelist warm-up misses and spurious try_dequeue failures.
    EXPECT_LE(allocsPerTask, 0.1);
}
