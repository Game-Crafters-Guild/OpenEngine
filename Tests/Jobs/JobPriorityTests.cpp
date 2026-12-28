// Class priority (Awaited/Normal/Background) coverage. Background rides one
// dedicated global lane that every consumer polls LAST, so an idle lane costs
// a single relaxed load per scan and Background can never preempt Normal.
// Awaited rides one that every consumer polls FIRST.
//
// Layers:
//  - JobPriorityTest: each class lane executes when the pool is idle (through the
//    shared wake protocol, spin=on and spin=off), an Awaited job starts before a
//    queued flood and before the worker's local queue, a Normal job starts
//    before a queued background flood, an Awaited body's forks
//    stay Awaited; background never enters worker-local
//    queues or the steal ring (census pin), F12 cancellation over the
//    background arm, and mixed-class conservation under an MPMC mix.
//  - JobPriorityShutdownTest: the shutdown contract decision — queued BARE
//    background tasks EXECUTE in the F13 drain, queued background Submit
//    tasks are CANCELLED (waiter woken), post-Shutdown EnqueueWork(bg) runs
//    synchronously — plus background batches racing Shutdown dropping nothing.
//  - JobSystemBench.BENCHMARK_NormalForkUnderBackgroundFlood: the cost a held
//    flood adds to a Normal fork. In-file basis (the #242 pattern): warm-storm
//    fork median measured in the SAME run, then the median of the forks that
//    ran with background tasks queued over the whole fork must stay within 3x
//    the basis (9x off Windows).

#include "JobSystem/ParallelAlgorithms.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "HeldWorkers.h"
#include "LatencyBudget.h"
#include "LostWakeGuard.h"

using namespace JobSystem;

namespace GameEngine::Tests {

namespace {

using SteadyClock = std::chrono::steady_clock;

double ElapsedUs(SteadyClock::time_point t0, SteadyClock::time_point t1)
{
    return std::chrono::duration<double, std::micro>(t1 - t0).count();
}

void BusyWaitUs(int us)
{
    if (us <= 0) {
        return;
    }
    const auto deadline = SteadyClock::now() + std::chrono::microseconds(us);
    while (SteadyClock::now() < deadline) {
        std::this_thread::yield();
    }
}

double Percentile(const std::vector<double>& sorted, double p)
{
    if (sorted.empty()) {
        return 0.0;
    }
    const double idx = p * static_cast<double>(sorted.size() - 1);
    return sorted[static_cast<size_t>(idx + 0.5)];
}

// POD counting functor for batch arrays (the EnqueueWorkBatch staging shape).
struct CountingFn
{
    std::atomic<uint64_t>* Counter = nullptr;
    void operator()() const { Counter->fetch_add(1, std::memory_order_relaxed); }
};

// Opens a gate on scope exit so a failed ASSERT can never leave worker
// blockers spinning into the pool destructor's join.
struct GateGuard
{
    std::atomic<bool>& Gate;
    ~GateGuard() { Gate.store(true, std::memory_order_release); }
};

} // namespace

/**
 * @brief An idle pool consumes Background and Awaited work promptly through
 * the SHARED wake protocol (m_Counters.QueuedTasks counts every class, so sleepers wake
 * and spinners cover class-lane publishes) — in both the shipping spin config
 * and with the spin path disabled. Submit(lane) handles complete and Wait returns.
 */
TEST(JobPriorityTest, ClassLaneExecutesWhenPoolIdle)
{
    // Declared before the pool: a queued job can still use them when an ASSERT returns early.
    std::atomic<uint64_t> ran{0};
    std::atomic<uint64_t> batchRan{0};
    WorkStealingThreadPool pool(4);

    for (const JobPriority lane : {JobPriority::Background, JobPriority::Awaited})
    for (const bool spinOn : {true, false}) {
        pool.SetSpinConfigForTest(spinOn ? 100 : 0, spinOn ? 2 : 0);
        SCOPED_TRACE(lane == JobPriority::Awaited ? "Awaited lane" : "Background lane");

        ran.store(0);
        for (int i = 0; i < 64; ++i) {
            pool.EnqueueWork(CountingFn{&ran}, lane);
        }
        EXPECT_TRUE(WaitUntil([&] { return ran.load() == 64; }, std::chrono::seconds(10)))
            << "idle pool never consumed the lane's singles (spin=" << spinOn << ")";

        // Bulk path (>= kBulkPublishThreshold) into the lane under test.
        batchRan.store(0);
        CountingFn batch[200];
        for (auto& fn : batch) {
            fn = CountingFn{&batchRan};
        }
        pool.EnqueueWorkBatch(std::span<CountingFn>(batch, 200), lane);
        EXPECT_TRUE(WaitUntil([&] { return batchRan.load() == 200; }, std::chrono::seconds(10)))
            << "idle pool never consumed the lane's batch (spin=" << spinOn << ")";

        // Handle path: identical TaskHandle semantics to Normal.
        TaskHandle handle = pool.Submit([] { return 7; }, lane);
        ASSERT_TRUE(handle.IsValid());
        handle.Wait();
        EXPECT_TRUE(handle.IsCompleted());
    }

    EXPECT_TRUE(WaitUntil(
        [&] {
            return pool.GetPendingTasksApprox() == 0 && pool.GetApproximateQueueSize() == 0 &&
                   pool.GetBackgroundQueuedForTests() == 0 && pool.GetStatistics().Awaited.Queued == 0;
        },
        std::chrono::seconds(10)));
    pool.Shutdown();
}

/**
 * @brief Census pin for the lane invariant: background NEVER enters
 * worker-local queues or the steal ring — including background published FROM
 * a worker thread (the PushTask local-queue fast path is graph-only and must
 * not be reached by priority publishes).
 */
TEST(JobPriorityTest, BackgroundNeverEntersLocalQueuesOrStealRing)
{
    // Declared before the pool: a queued job can still use them when an ASSERT returns early.
    std::atomic<uint64_t> ran{0};
    std::atomic<bool> published{false};
    WorkStealingThreadPool pool(2);
    constexpr uint64_t kBackgroundTasks = 256;

    const auto before = pool.GetStatistics();

    // The wrapper is a NORMAL task so the background publishes below happen
    // on a worker thread of this pool (s_CurrentWorker set).
    pool.EnqueueWork([&pool, &ran, &published] {
        for (uint64_t i = 0; i < kBackgroundTasks; ++i) {
            pool.EnqueueWork(CountingFn{&ran}, JobPriority::Background);
        }
        published.store(true, std::memory_order_release);
    });

    ASSERT_TRUE(WaitUntil([&] { return published.load() && ran.load() == kBackgroundTasks; },
                          std::chrono::seconds(10)));
    ASSERT_TRUE(WaitUntil(
        [&] {
            return pool.GetPendingTasksApprox() == 0 && pool.GetBackgroundQueuedForTests() == 0;
        },
        std::chrono::seconds(10)));

    const auto after = pool.GetStatistics();
    EXPECT_EQ(after.BackgroundPushes - before.BackgroundPushes, kBackgroundTasks);
    EXPECT_EQ(after.BackgroundPops - before.BackgroundPops, kBackgroundTasks);
    // The lane invariant: zero worker-local traffic, zero steals — the only
    // local-queue feed remains the worker-side graph path, unused here.
    EXPECT_EQ(after.LocalPushes - before.LocalPushes, 0u)
        << "a worker-side background publish landed in a worker-local queue";
    EXPECT_EQ(after.StealPops - before.StealPops, 0u);
    // The wrapper itself was the only Normal-lane task.
    EXPECT_EQ(after.GlobalPushes - before.GlobalPushes, 1u);

    pool.Shutdown();
}

// The contracts that every class lane keeps, run for the Background and the Awaited lane.
class JobPriorityLaneTest : public ::testing::TestWithParam<JobPriority>
{
};

std::string LaneName(const ::testing::TestParamInfo<JobPriority>& info)
{
    return info.param == JobPriority::Awaited ? "Awaited" : "Background";
}

uint32_t LaneQueued(const WorkStealingThreadPool& pool, JobPriority lane)
{
    const JobSystemStatistics stats = pool.GetStatistics();
    return lane == JobPriority::Awaited ? stats.Awaited.Queued : stats.Background.Queued;
}

INSTANTIATE_TEST_SUITE_P(ClassLanes, JobPriorityLaneTest,
                         ::testing::Values(JobPriority::Background, JobPriority::Awaited), LaneName);

/**
 * @brief F12 over a class lane: a queued Submit task on the lane is
 * cancellable exactly like a Normal one — the canceller wins the CAS, the
 * body never executes, Cancelled callbacks fire exactly once, and the losing
 * workers drop the envelopes conserving both counters (Debug tripwire silent).
 */
TEST_P(JobPriorityLaneTest, CancelQueuedSubmitNeverExecutes)
{
    const JobPriority lane = GetParam();
    // Declared before the pool: a blocker can still read `gate` after the guard opens it, and can
    // still write `blockersRunning` when an ASSERT returns early.
    std::atomic<bool> gate{false};
    std::atomic<size_t> blockersRunning{0};
    WorkStealingThreadPool pool(2);

    // Occupy every worker so the victims stay queued (Pending).
    GateGuard gateGuard{gate};
    for (int i = 0; i < 2; ++i) {
        pool.EnqueueWork([&gate, &blockersRunning] {
            blockersRunning.fetch_add(1, std::memory_order_acq_rel);
            while (!gate.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
        });
    }
    ASSERT_TRUE(WaitUntil([&] { return blockersRunning.load() >= 2; }, std::chrono::seconds(10)));

    constexpr int kTasks = 16;
    std::atomic<int> executed{0};
    std::vector<std::atomic<int>> failureFires(kTasks);
    std::vector<TaskHandle> handles;
    handles.reserve(kTasks);
    for (int i = 0; i < kTasks; ++i) {
        handles.push_back(
            pool.Submit([&executed] { executed.fetch_add(1); }, lane));
    }
    for (int i = 0; i < kTasks; ++i) {
        handles[static_cast<size_t>(i)].OnFailure([&failureFires, i](const String&) {
            failureFires[static_cast<size_t>(i)].fetch_add(1);
        });
    }

    for (auto& handle : handles) {
        EXPECT_TRUE(handle.Cancel()) << "Cancel refused a queued Submit task on the lane";
    }
    for (auto& handle : handles) {
        EXPECT_FALSE(handle.Cancel()); // single-fire: arbitration already decided
        EXPECT_TRUE(handle.IsDone());
        EXPECT_TRUE(handle.IsCancelled());
        EXPECT_FALSE(handle.IsCompleted());
    }

    // Release the workers; they dequeue the cancelled envelopes,
    // lose the arbitration, and drop them (F14) — conserving all counters.
    gate.store(true, std::memory_order_release);
    EXPECT_TRUE(WaitUntil(
        [&] {
            return pool.GetPendingTasksApprox() == 0 && pool.GetApproximateQueueSize() == 0 &&
                   LaneQueued(pool, lane) == 0;
        },
        std::chrono::seconds(10)))
        << "cancelled envelopes did not drain";

    EXPECT_EQ(executed.load(), 0) << "a cancelled queued task executed anyway";
    for (int i = 0; i < kTasks; ++i) {
        EXPECT_EQ(failureFires[static_cast<size_t>(i)].load(), 1);
    }

    pool.Shutdown(); // Debug conservation tripwire
}

/**
 * @brief Mixed-class conservation: concurrent Normal and Background producers
 * (singles + batches) all execute exactly once, every public counter and the
 * background occupancy gate return to zero, and the per-class census
 * conserves (pushes == pops per lane; local/steal untouched).
 */
TEST(JobPriorityTest, MixedClassConservationUnderMpmcMix)
{
    constexpr int kProducersPerClass = 2;
    constexpr int kSinglesPerProducer = 10000;
    constexpr int kBatchRounds = 100;
    constexpr size_t kBatchSize = 64;

    WorkStealingThreadPool pool(4);
    const auto before = pool.GetStatistics();

    std::atomic<uint64_t> normalRan{0};
    std::atomic<uint64_t> backgroundRan{0};

    auto producer = [&pool](std::atomic<uint64_t>& counter, JobPriority priority) {
        CountingFn batch[kBatchSize];
        for (int i = 0; i < kSinglesPerProducer; ++i) {
            pool.EnqueueWork(CountingFn{&counter}, priority);
        }
        for (int round = 0; round < kBatchRounds; ++round) {
            for (auto& fn : batch) {
                fn = CountingFn{&counter};
            }
            pool.EnqueueWorkBatch(batch, kBatchSize, priority);
            // Bound queue growth: 4 producers vs 4 trivial-task consumers.
            while (pool.GetPendingTasksApprox() > 20000) {
                std::this_thread::yield();
            }
        }
    };

    std::vector<std::thread> producers;
    producers.reserve(2 * kProducersPerClass);
    for (int t = 0; t < kProducersPerClass; ++t) {
        producers.emplace_back(producer, std::ref(normalRan), JobPriority::Normal);
        producers.emplace_back(producer, std::ref(backgroundRan), JobPriority::Background);
    }
    for (auto& t : producers) {
        t.join();
    }

    constexpr uint64_t kPerClass =
        uint64_t{kProducersPerClass} * (kSinglesPerProducer + kBatchRounds * kBatchSize);
    EXPECT_TRUE(WaitUntil(
        [&] {
            return normalRan.load() == kPerClass && backgroundRan.load() == kPerClass &&
                   pool.GetPendingTasksApprox() == 0 && pool.GetApproximateQueueSize() == 0 &&
                   pool.GetBackgroundQueuedForTests() == 0;
        },
        std::chrono::seconds(60)))
        << "normal=" << normalRan.load() << "/" << kPerClass
        << " background=" << backgroundRan.load() << "/" << kPerClass
        << " pending=" << pool.GetPendingTasksApprox()
        << " queued=" << pool.GetApproximateQueueSize()
        << " bgQueued=" << pool.GetBackgroundQueuedForTests();

    const auto after = pool.GetStatistics();
    EXPECT_EQ(after.BackgroundPushes - before.BackgroundPushes, kPerClass);
    EXPECT_EQ(after.BackgroundPops - before.BackgroundPops, kPerClass);
    EXPECT_EQ(after.GlobalPushes - before.GlobalPushes, kPerClass);
    EXPECT_EQ(after.GlobalPops - before.GlobalPops, kPerClass);
    EXPECT_EQ(after.LocalPushes - before.LocalPushes, 0u);
    EXPECT_EQ(after.StealPops - before.StealPops, 0u);

    pool.Shutdown(); // Debug conservation tripwire (incl. the background gate)
}

/**
 * @brief The ECS backpressure signals must not see the background backlog
 * (design doc §6, audit revision): consumers poll the background lane LAST,
 * so backlogged background work never delays a Normal submission — a
 * streaming flood must not push Query::Parallel into coarse batches.
 * GetApproximateQueueSize excludes queued background entirely;
 * GetPendingTasksApprox keeps in-flight background (it occupies workers).
 */
TEST(JobPriorityTest, BackpressureSignalsIgnoreBackgroundBacklog)
{
    // Declared before the pool: a blocker can still read `gate` after the guard opens it, and a
    // queued job can still use the counters when an ASSERT returns early.
    std::atomic<bool> gate{false};
    std::atomic<size_t> blockersRunning{0};
    std::atomic<uint64_t> ran{0};
    WorkStealingThreadPool pool(2);

    // Occupy both workers so the background flood below stays queued.
    GateGuard gateGuard{gate};
    for (int i = 0; i < 2; ++i) {
        pool.EnqueueWork([&gate, &blockersRunning] {
            blockersRunning.fetch_add(1, std::memory_order_acq_rel);
            while (!gate.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
        });
    }
    ASSERT_TRUE(WaitUntil([&] { return blockersRunning.load() >= 2; }, std::chrono::seconds(10)));

    constexpr uint64_t kFlood = 4096;
    std::vector<CountingFn> flood(kFlood, CountingFn{&ran});
    pool.EnqueueWorkBatch(flood.data(), flood.size(), JobPriority::Background);
    ASSERT_EQ(pool.GetBackgroundQueuedForTests(), kFlood);

    EXPECT_EQ(pool.GetApproximateQueueSize(), 0u)
        << "background backlog leaked into the queue-size backpressure signal";
    EXPECT_EQ(pool.GetPendingTasksApprox(), 2u)
        << "background backlog leaked into the pending-tasks backpressure signal "
           "(expected only the two in-flight blockers)";

    gate.store(true, std::memory_order_release);
    EXPECT_TRUE(WaitUntil(
        [&] {
            return ran.load() == kFlood && pool.GetBackgroundQueuedForTests() == 0 &&
                   pool.GetPendingTasksApprox() == 0;
        },
        std::chrono::seconds(20)));
    pool.Shutdown();
}

/**
 * @brief Class-lane lost-wakeup stress (Background and Awaited) with no backstop
 * rescue: if a wake decision or a spinner-retire path does not cover a publish to
 * that lane alone, the task stays queued and its round ends at the hang guard.
 * Pins the A1/A2 audit surfaces (the shared protocol covers background on every
 * arm) empirically, in both spin configs, with 0-200us gaps straddling spin expiry.
 */
TEST(JobPriorityTest, ClassLaneLostWakeupStressRescueDisabled)
{
    for (const JobPriority lane : {JobPriority::Background, JobPriority::Awaited})
    for (const bool spinOn : {true, false}) {
        SCOPED_TRACE(lane == JobPriority::Awaited ? "Awaited lane" : "Background lane");
        // Declared before the pool: a task that a lost wake left queued runs in the pool's shutdown.
        std::atomic<int> ran{0};
        WorkStealingThreadPool pool(4);
        pool.SetSpinConfigForTest(spinOn ? 100 : 0, spinOn ? 2 : 0);
        pool.SetSleepBackstopForTest(kBackstopPastHangGuardUs);
        const LatencyBudget budget = ReadLatencyBudget();

        constexpr int kRounds = 2000;
        std::mt19937 rng(spinOn ? 0xA11CEu : 0xB0Bu);
        std::uniform_int_distribution<int> gapUs(0, 200);

        double worstUs = 0.0;
        for (int i = 0; i < kRounds; ++i) {
            const auto t0 = SteadyClock::now();
            pool.EnqueueWork([&ran] { ran.fetch_add(1, std::memory_order_release); }, lane);
            ASSERT_TRUE(HoldsBeforeHangGuard([&ran, i] { return ran.load(std::memory_order_acquire) == i + 1; }))
                << "the wake protocol did not cover the publish of round " << i << " (spin=" << spinOn << ")";
            worstUs = std::max(worstUs, ElapsedUs(t0, SteadyClock::now()));
            BusyWaitUs(gapUs(rng));
        }
        std::printf("[ClassLaneLostWakeup] lane=%d spin=%d rounds=%d worst=%.1fus\n", static_cast<int>(lane),
                    spinOn ? 1 : 0, kRounds, worstUs);
        ExpectWithinBudget(worstUs, kStressLatencyLineUs, budget, "ClassLaneLostWakeup worst round");
        pool.Shutdown();
    }
}

/**
 * @brief An Awaited job published behind a queued Normal and Background flood
 * is the next job a worker takes: on a one-worker pool it starts before any
 * job of the flood.
 */
TEST(JobPriorityTest, AwaitedJobStartsBeforeAQueuedFlood)
{
    constexpr uint64_t kFlood = 256;
    // Declared before the pool: its jobs read them until the pool has drained.
    std::atomic<bool> gate{false};
    std::atomic<bool> holding{false};
    std::atomic<uint64_t> floodRan{0};
    std::atomic<int64_t> floodRanBeforeAwaited{-1};
    std::vector<CountingFn> normalFlood(kFlood, CountingFn{&floodRan});
    WorkStealingThreadPool pool(1);
    GateGuard gateGuard{gate};

    pool.EnqueueWork([&gate, &holding] {
        holding.store(true, std::memory_order_release);
        while (!gate.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    });
    ASSERT_TRUE(WaitUntil([&] { return holding.load(std::memory_order_acquire); }, std::chrono::seconds(10)));

    pool.EnqueueWorkBatch(std::span<CountingFn>(normalFlood), JobPriority::Normal);
    for (uint64_t i = 0; i < kFlood; ++i) {
        pool.EnqueueWork(CountingFn{&floodRan}, JobPriority::Background);
    }
    pool.EnqueueWork([&floodRan, &floodRanBeforeAwaited] { floodRanBeforeAwaited.store(floodRan.load()); },
                     JobPriority::Awaited);
    gate.store(true, std::memory_order_release);

    ASSERT_TRUE(WaitUntil([&] { return floodRanBeforeAwaited.load() >= 0 && floodRan.load() == 2 * kFlood; },
                          std::chrono::seconds(10)));
    EXPECT_EQ(floodRanBeforeAwaited.load(), 0) << "flood jobs ran before the Awaited job";
    const JobSystemStatistics stats = pool.GetStatistics();
    EXPECT_EQ(stats.AwaitedPushes, 1u);
    EXPECT_EQ(stats.AwaitedPops, 1u);
    EXPECT_EQ(stats.Awaited.Queued, 0u);
    pool.Shutdown();
}

/**
 * @brief A Normal job published behind a queued Background flood is the next
 * job a worker takes: on a one-worker pool it starts before any job of the
 * flood. The worker is held while both are queued, so the count does not
 * depend on the machine's load.
 */
TEST(JobPriorityTest, NormalJobStartsBeforeAQueuedBackgroundFlood)
{
    constexpr uint64_t kFlood = 256;
    // Declared before the pool: its jobs read them until the pool has drained.
    std::atomic<bool> gate{false};
    std::atomic<bool> holding{false};
    std::atomic<uint64_t> floodRan{0};
    std::atomic<int64_t> floodRanBeforeNormal{-1};
    std::vector<CountingFn> backgroundFlood(kFlood, CountingFn{&floodRan});
    WorkStealingThreadPool pool(1);
    GateGuard gateGuard{gate};

    pool.EnqueueWork([&gate, &holding] {
        holding.store(true, std::memory_order_release);
        while (!gate.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    });
    ASSERT_TRUE(WaitUntil([&] { return holding.load(std::memory_order_acquire); }, std::chrono::seconds(10)));

    pool.EnqueueWorkBatch(std::span<CountingFn>(backgroundFlood), JobPriority::Background);
    pool.EnqueueWork([&floodRan, &floodRanBeforeNormal] { floodRanBeforeNormal.store(floodRan.load()); },
                     JobPriority::Normal);
    gate.store(true, std::memory_order_release);

    ASSERT_TRUE(WaitUntil([&] { return floodRanBeforeNormal.load() >= 0 && floodRan.load() == kFlood; },
                          std::chrono::seconds(10)))
        << "flood ran " << floodRan.load() << " of " << kFlood << ", before the Normal job "
        << floodRanBeforeNormal.load();
    EXPECT_EQ(floodRanBeforeNormal.load(), 0) << "background jobs ran before the Normal job";
    pool.Shutdown();
}

/**
 * @brief The Awaited lane comes before the worker's own local queue: graph
 * tasks published on the worker, then an Awaited job, and the worker takes the
 * Awaited job first.
 */
TEST(JobPriorityTest, AwaitedJobStartsBeforeTheWorkersLocalQueue)
{
    constexpr uint64_t kLocalTasks = 64;
    std::atomic<uint64_t> localRan{0};
    std::atomic<int64_t> localRanBeforeAwaited{-1};
    WorkStealingThreadPool pool(1);

    pool.EnqueueWork([&pool, &localRan, &localRanBeforeAwaited] {
        for (uint64_t i = 0; i < kLocalTasks; ++i) {
            pool.Submit(CountingFn{&localRan}, std::span<const TaskHandle>());
        }
        pool.EnqueueWork([&localRan, &localRanBeforeAwaited] { localRanBeforeAwaited.store(localRan.load()); },
                         JobPriority::Awaited);
    });

    ASSERT_TRUE(WaitUntil([&] { return localRanBeforeAwaited.load() >= 0 && localRan.load() == kLocalTasks; },
                          std::chrono::seconds(10)));
    EXPECT_EQ(localRanBeforeAwaited.load(), 0) << "the worker ran its local graph tasks before the Awaited job";
    EXPECT_EQ(pool.GetStatistics().LocalPushes, kLocalTasks) << "the graph tasks did not reach the local queue";
    pool.Shutdown();
}

#if GE_DEBUG_INSTRUMENTATION
namespace
{

std::atomic<bool> g_HoldNextSpinner{false};
std::atomic<bool> g_SpinnerHeld{false};
std::atomic<bool> g_SpinnerReleased{false};

// Once g_HoldNextSpinner is set, holds the next worker that arms its spin token until ReleaseSpinner, before its
// first poll.
void HoldSpinner(WorkStealingThreadPool::WakePoint point, size_t)
{
    if (point != WorkStealingThreadPool::WakePoint::BeforeSpinPoll || !g_HoldNextSpinner.exchange(false))
        return;
    g_SpinnerHeld.store(true);
    while (!g_SpinnerReleased.load())
        std::this_thread::yield();
}

void ReleaseSpinner()
{
    g_SpinnerReleased.store(true);
}

} // namespace

/**
 * @brief A spinning worker polls the Awaited lane before the Global queue: a
 * Normal job and then an Awaited job are queued before the first poll of the
 * sole worker, and the Awaited job starts first.
 */
TEST(JobPriorityTest, ASpinningWorkerPollsTheAwaitedLaneFirst)
{
    g_SpinnerHeld.store(false);
    g_SpinnerReleased.store(false);
    std::atomic<int> started{0};
    std::atomic<int> awaitedStartIndex{-1};
    WorkStealingThreadPool pool(1);
    ScopedWakeHook hook(&HoldSpinner, &ReleaseSpinner);
    pool.SetSpinConfigForTest(kBackstopPastHangGuardUs, 1);
    // The worker spins after this job, because no other job is queued.
    pool.EnqueueWork([] { g_HoldNextSpinner.store(true); });
    ASSERT_TRUE(HoldsBeforeHangGuard([] { return g_SpinnerHeld.load(); })) << "the worker never spun";

    pool.EnqueueWork([&started] { started.fetch_add(1); });
    pool.EnqueueWork([&started, &awaitedStartIndex] { awaitedStartIndex.store(started.fetch_add(1)); },
                     JobPriority::Awaited);
    ReleaseSpinner();
    EXPECT_TRUE(HoldsBeforeHangGuard([&started] { return started.load() == 2; }));
    EXPECT_EQ(awaitedStartIndex.load(), 0) << "the spinning worker started the Normal job first";
    pool.Shutdown();
}
#endif

/**
 * @brief A fork inside an Awaited body stays on the Awaited lane: the
 * ParallelFor units that helpers run report the Awaited class.
 */
TEST(JobPriorityTest, AwaitedBodyForksStayAwaited)
{
    constexpr size_t kUnits = 8;
    std::atomic<size_t> helperUnits{0};
    std::atomic<size_t> helperUnitsNotAwaited{0};
    std::atomic<bool> done{false};
    WorkStealingThreadPool pool(4);

    pool.EnqueueWork(
        [&pool, &helperUnits, &helperUnitsNotAwaited, &done] {
            const std::thread::id caller = std::this_thread::get_id();
            ParallelFor(&pool, kUnits, [&](size_t) {
                if (std::this_thread::get_id() == caller) {
                    // Hold the caller's units until a helper has run one.
                    WaitUntil([&] { return helperUnits.load() > 0; }, std::chrono::seconds(10));
                    return;
                }
                if (std::string_view(WorkStealingThreadPool::GetCurrentJobForTests()) != "Awaited") {
                    helperUnitsNotAwaited.fetch_add(1);
                }
                helperUnits.fetch_add(1);
            });
            done.store(true, std::memory_order_release);
        },
        JobPriority::Awaited);

    ASSERT_TRUE(WaitUntil([&] { return done.load(std::memory_order_acquire); }, std::chrono::seconds(30)));
    EXPECT_GT(helperUnits.load(), 0u);
    EXPECT_EQ(helperUnitsNotAwaited.load(), 0u) << "a helper of an Awaited body ran in another class";
    pool.Shutdown();
}

/**
 * @brief The shutdown-contract decision, pinned for a class lane (design doc
 * §3): priority changes scheduling, never lifetime.
 *  - Queued BARE tasks on the lane EXECUTE in the F13 post-join drain (a
 *    silent drop of a handle-less task is the B7 hang class).
 *  - Queued SUBMIT tasks on the lane are CANCELLED — body never runs, blocked
 *    waiters wake with Cancelled.
 *  - After Shutdown() returns, EnqueueWork(lane) runs synchronously.
 */
TEST_P(JobPriorityLaneTest, DrainExecutesBareJobsAndCancelsHandles)
{
    const JobPriority lane = GetParam();
    // Declared before the pool: the drain can still run a job that uses them when an ASSERT returns early.
    std::atomic<size_t> blockersRunning{0};
    std::atomic<uint64_t> bareRan{0};
    std::atomic<bool> barrierReleased{false};
    std::atomic<bool> victimRan{false};
    WorkStealingThreadPool pool(2);

    // Pin both workers until shutdown so every victim below deterministically
    // reaches the post-join drain.
    for (int i = 0; i < 2; ++i) {
        pool.EnqueueWork([&pool, &blockersRunning] {
            blockersRunning.fetch_add(1, std::memory_order_acq_rel);
            while (!pool.IsShuttingDown()) {
                std::this_thread::yield();
            }
        });
    }
    ASSERT_TRUE(WaitUntil([&] { return blockersRunning.load() >= 2; }, std::chrono::seconds(10)));

    // Bare jobs on the lane: singles + a bulk batch. All must EXECUTE in the drain.
    for (int i = 0; i < 8; ++i) {
        pool.EnqueueWork(CountingFn{&bareRan}, lane);
    }
    CountingFn batch[16];
    for (auto& fn : batch) {
        fn = CountingFn{&bareRan};
    }
    pool.EnqueueWorkBatch(batch, 16, lane);

    // The barrier shape (why bare tasks may never be dropped): a hand-rolled
    // completion flag another thread waits on.
    pool.EnqueueWork([&barrierReleased] { barrierReleased.store(true, std::memory_order_release); },
                     lane);

    // Submit on the lane: must be CANCELLED, not executed; its waiter must wake.
    TaskHandle victimHandle =
        pool.Submit([&victimRan] { victimRan.store(true); }, lane);
    ASSERT_TRUE(victimHandle.IsValid());
    std::atomic<bool> waiterReturned{false};
    std::thread waiter([handle = victimHandle, &waiterReturned]() mutable {
        handle.Wait();
        waiterReturned.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50)); // let the waiter park

    // A drain that skips the lane never sees its queues empty: abort, do not hang the suite.
    std::atomic<bool> shutdownReturned{false};
    std::thread drainWatchdog([&shutdownReturned] {
        if (!WaitUntil([&] { return shutdownReturned.load(); }, std::chrono::seconds(60))) {
            std::fprintf(stderr, "Shutdown did not return in 60 s: its drain left the lane's jobs queued\n");
            std::abort();
        }
    });
    pool.Shutdown(); // drain runs on this thread
    shutdownReturned.store(true);
    drainWatchdog.join();

    EXPECT_EQ(bareRan.load(), 8u + 16u)
        << "queued bare tasks on the lane were dropped by the shutdown drain";
    EXPECT_TRUE(barrierReleased.load(std::memory_order_acquire))
        << "a caller-barrier on the lane was dropped across Shutdown (B7 shape)";
    EXPECT_TRUE(WaitUntil([&] { return waiterReturned.load(std::memory_order_acquire); },
                          std::chrono::seconds(10)))
        << "the Submit waiter is still blocked after Shutdown";
    waiter.join();
    EXPECT_FALSE(victimRan.load()) << "a Submit task on the lane executed during shutdown";
    EXPECT_TRUE(victimHandle.IsDone());
    EXPECT_TRUE(victimHandle.IsCancelled());
    EXPECT_FALSE(victimHandle.IsCompleted());

    // Post-shutdown: fire-and-forget on the lane runs synchronously on the
    // caller (same terminal behavior as Normal).
    std::atomic<bool> postRan{false};
    pool.EnqueueWork([&postRan] { postRan.store(true, std::memory_order_release); },
                     lane);
    EXPECT_TRUE(postRan.load(std::memory_order_acquire))
        << "post-Shutdown EnqueueWork(lane) did not run synchronously";
}

/**
 * @brief Background batches racing Shutdown() strand nothing (F13c is
 * priority-blind): every callable runs exactly once — on a worker, in
 * Shutdown()'s drain, in the publisher's self-drain, or inline via the
 * up-front gate. Mirrors BatchEnqueueTest.BatchVsShutdownNothingStranded.
 */
TEST(JobPriorityShutdownTest, BackgroundBatchVsShutdownNothingDropped)
{
    constexpr int kCycles = 25;
    constexpr int kStormThreads = 2;
    std::mt19937 rng(0xB6C);
    std::uniform_int_distribution<int> stormUs(0, 2000);

    for (int cycle = 0; cycle < kCycles; ++cycle) {
        auto pool = std::make_unique<WorkStealingThreadPool>(4);
        std::atomic<bool> stop{false};
        std::atomic<uint64_t> submitted{0};
        std::atomic<uint64_t> executed{0};
        std::atomic<int> postShutdownRounds{0};
        std::atomic<int> threadsDone{0};

        std::vector<std::thread> storms;
        storms.reserve(kStormThreads);
        for (int t = 0; t < kStormThreads; ++t) {
            storms.emplace_back([&] {
                constexpr size_t kSizes[] = {1, 17, 64, 200};
                CountingFn batch[200];
                size_t sizeIndex = 0;
                while (!stop.load(std::memory_order_acquire)) {
                    const size_t n = kSizes[sizeIndex++ % 4];
                    for (size_t i = 0; i < n; ++i) {
                        batch[i] = CountingFn{&executed};
                    }
                    const bool afterShutdown = pool->IsShuttingDown();
                    submitted.fetch_add(n, std::memory_order_relaxed);
                    pool->EnqueueWorkBatch(batch, n, JobPriority::Background);
                    if (afterShutdown) {
                        postShutdownRounds.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                threadsDone.fetch_add(1, std::memory_order_acq_rel);
            });
        }

        BusyWaitUs(stormUs(rng));
        pool->Shutdown();

        EXPECT_TRUE(WaitUntil([&] { return postShutdownRounds.load() >= 2; },
                              std::chrono::seconds(10)))
            << "storm threads never reached the post-shutdown inline path, cycle " << cycle;
        stop.store(true, std::memory_order_release);

        EXPECT_TRUE(WaitUntil([&] { return threadsDone.load() == kStormThreads; },
                              std::chrono::seconds(20)))
            << "a background batch caller stranded across Shutdown, cycle " << cycle;
        for (auto& t : storms) {
            t.join();
        }

        EXPECT_EQ(executed.load(), submitted.load())
            << "background work dropped or double-executed across Shutdown, cycle " << cycle;
        pool.reset();
    }
}

/**
 * @brief The cost a background flood adds to a Normal fork: the median of the forks that ran with background tasks
 * queued over the whole fork stays within 3x the same run's warm-storm basis (9x off Windows). The fork's caller runs
 * each unit no helper took, so this cannot see the scan order: NormalJobStartsBeforeAQueuedBackgroundFlood pins it.
 */
TEST(JobSystemBench, BENCHMARK_NormalForkUnderBackgroundFlood)
{
    constexpr int kWarmup = 100;
    constexpr int kIterations = 1000;
    constexpr uint32_t kFanout = 8;
    constexpr uint32_t kWorkers = 8;
    constexpr uint32_t kFloodFloor = 10000; // the tasking's "10k queued" regime
    constexpr size_t kTopUpBatch = 4096;
    // A sample is flooded when the background queue read right after its fork is at or above this. Nothing adds
    // background work between the top-up and that read, so the queue held it over the whole fork. One task for each
    // worker can be taken and not yet counted; the floor doubles that as a margin.
    constexpr uint64_t kFloodedSampleFloor = 2 * kWorkers;
    // The flooded samples the gate needs. Fewer is a failure (the flood was not held) unless the machine is full.
    constexpr size_t kRequiredFloodedSamples = 500;
    constexpr double kBudgetFactor = 3.0;
    // Guards the ratio against a freak-fast basis sample; only engages when
    // the basis median dips below ~6.7us (typical warm-storm is ~8-13us).
    constexpr double kBudgetFloorUs = 20.0;
    const LatencyBudget loadBudget = ReadLatencyBudget();

    WorkStealingThreadPool pool(kWorkers);
    pool.SetSpinConfigForTest(100, 2); // shipping spin config, deterministic vs env

    std::vector<std::function<void()>> tasks(kFanout, [] {});
    std::mt19937 rng(0xF10D);
    std::uniform_int_distribution<int> gapUs(20, 50);

    // One timed fork and the background queue read right after it.
    struct ForkSample
    {
        double Us = 0.0;
        uint64_t QueuedAfter = 0;
    };
    auto measureForks = [&](int iterations, const std::function<void()>& betweenSamples) {
        std::vector<ForkSample> samples;
        samples.reserve(static_cast<size_t>(iterations));
        for (int i = 0; i < kWarmup; ++i) {
            if (betweenSamples) {
                betweenSamples();
            }
            JobSystem::ParallelFor(&pool, kFanout, [&](size_t task) { tasks[task](); });
        }
        for (int i = 0; i < iterations; ++i) {
            if (betweenSamples) {
                betweenSamples();
            }
            BusyWaitUs(gapUs(rng));
            const auto t0 = SteadyClock::now();
            JobSystem::ParallelFor(&pool, kFanout, [&](size_t task) { tasks[task](); });
            const double us = ElapsedUs(t0, SteadyClock::now());
            samples.push_back({us, pool.GetBackgroundQueuedForTests()});
        }
        return samples;
    };
    // The sorted times of the samples whose queue read is at or above queuedFloor.
    auto sortedTimes = [](const std::vector<ForkSample>& samples, uint64_t queuedFloor) {
        std::vector<double> times;
        for (const ForkSample& sample : samples) {
            if (sample.QueuedAfter >= queuedFloor) {
                times.push_back(sample.Us);
            }
        }
        std::sort(times.begin(), times.end());
        return times;
    };

    // Basis: the plain warm-storm shape, measured first in this same run.
    const std::vector<double> basis = sortedTimes(measureForks(kIterations, nullptr), 0);
    const double basisMedian = Percentile(basis, 0.5);

    // Flood: top the background queue up to kFloodFloor before every fork, outside the timed region. Trivial bodies
    // keep all 8 workers on the background lane.
    std::atomic<uint64_t> backgroundRan{0};
    uint64_t backgroundSubmitted = 0;
    std::vector<CountingFn> topUp(kTopUpBatch, CountingFn{&backgroundRan});
    auto keepFlooded = [&] {
        while (pool.GetBackgroundQueuedForTests() < kFloodFloor) {
            for (auto& fn : topUp) {
                fn = CountingFn{&backgroundRan};
            }
            pool.EnqueueWorkBatch(topUp.data(), topUp.size(), JobPriority::Background);
            backgroundSubmitted += kTopUpBatch;
        }
    };
    // Only the flooded samples are judged: a fork on a drained queue measures a dry regime.
    const std::vector<double> flooded =
        sortedTimes(measureForks(kIterations, keepFlooded), kFloodedSampleFloor);
    std::printf("[bench] fork-under-flood basis:   median=%8.2fus p99=%8.2fus worst=%8.2fus\n",
                basisMedian, Percentile(basis, 0.99), basis.back());
    std::printf("[bench] fork-under-flood flooded %zu of %d samples (bg queued floor %u; a sample counts with %llu "
                "or more queued after its fork; required %zu)\n",
                flooded.size(), kIterations, kFloodFloor, static_cast<unsigned long long>(kFloodedSampleFloor),
                kRequiredFloodedSamples);

    if (flooded.size() < kRequiredFloodedSamples) {
        // Other processes can hold this thread off its core while the workers drain the queue: on a full machine
        // (Skip) the count is not judged. Else the flood was not held. Widen scales a time, not a count, so it fails.
        const LatencyBudget judged = JudgeLatencyBudgetNow(loadBudget);
        const std::string record = std::to_string(flooded.size()) + " of " + std::to_string(kIterations) +
                                   " samples flooded, required " + std::to_string(kRequiredFloodedSamples) + ": " +
                                   judged.Describe();
        if (judged.Verdict == LatencyBudgetVerdict::Skip) {
            std::printf("[bench] fork-under-flood not judged: %s\n", record.c_str());
            ::testing::Test::RecordProperty("flooded samples", record);
        } else {
            ADD_FAILURE() << "the flood was not held: " << record;
        }
    } else {
        const double floodedMedian = Percentile(flooded, 0.5);
        const double budget = std::max(kBudgetFactor * basisMedian, kBudgetFloorUs);
        std::printf("[bench] fork-under-flood flooded: median=%8.2fus p99=%8.2fus worst=%8.2fus\n", floodedMedian,
                    Percentile(flooded, 0.99), flooded.back());
        std::printf("[bench] fork-under-flood gate: flooded %.2fus vs budget %.2fus (%.1fx basis) => %s\n",
                    floodedMedian, budget, floodedMedian / basisMedian, floodedMedian <= budget ? "PASS" : "MISS");

        // The budget factor is calibrated on the Windows bench box. Elsewhere the budget is three times wider: a real
        // starvation is orders of magnitude out, not a few percent over the budget.
#if defined(_WIN32)
        ExpectWithinBudget(floodedMedian, budget, loadBudget, "background flood starved normal forks (flooded median)");
#else
        ExpectWithinBudget(floodedMedian, budget * 3.0, loadBudget,
                           "background flood starved normal forks far beyond box noise (flooded median)");
#endif
    }

    // Conservation epilogue: Shutdown's drain executes the remaining bare
    // background backlog on this thread (the contract), so every submitted
    // background task is accounted for.
    pool.Shutdown();
    EXPECT_EQ(backgroundRan.load(), backgroundSubmitted);
}

} // namespace GameEngine::Tests
