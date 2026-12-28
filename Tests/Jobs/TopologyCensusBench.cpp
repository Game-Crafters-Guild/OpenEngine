// Slice-7 topology decision benches.
//
// Slice 7 is MEASURE-FIRST: per-worker deques (enkiTS-shaped) are
// built ONLY if the post-slice-1/4/5/6 pool still shows global-queue
// contention; otherwise the slice is naming/docs/cleanup. These benches are
// the decision input:
//
//  1. BENCHMARK_MpmcContentionProfile — N submitters x M workers saturating
//     with ~1-10us tasks: does the single global MPMC scale, and does the
//     per-publish caller cost degrade with producer count?
//  2. BENCHMARK_FeedCensus_* — what fraction of production traffic actually
//     lands in the worker-local queues vs the global lanes, per workload
//     shape (ECS parallel wave, graph chains, JobCounter waves)?
//  3. BENCHMARK_StealReality_LocalHeavyFanout — when local queues DO fill,
//     do steals succeed, and how much pred-true busy-poll does the steal
//     half-ring visibility gap cost (EmptyLoopsWithBacklog, backstop rate)?
//
// These are census probes, not gates: assertions pin only sanity (all tasks
// executed, census conservation). The decision numbers go to stdout.

#include "JobSystem/JobCounter.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Types/FormatNumber.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "LatencyBudget.h"
#include "TestPlatform.h"

namespace GameEngine::Tests {

namespace {

using JobSystem::WorkStealingThreadPool;
using SteadyClock = std::chrono::steady_clock;
using Census = JobSystem::JobSystemStatistics;

double ElapsedUs(SteadyClock::time_point t0, SteadyClock::time_point t1)
{
    return std::chrono::duration<double, std::micro>(t1 - t0).count();
}

double ElapsedSeconds(SteadyClock::time_point t0, SteadyClock::time_point t1)
{
    return std::chrono::duration<double>(t1 - t0).count();
}

// Precise microsecond-scale task body; sleep_for cannot hit us gaps on
// Windows.
void BusyWaitUs(int us)
{
    if (us <= 0)
        return;
    const auto deadline = SteadyClock::now() + std::chrono::microseconds(us);
    while (SteadyClock::now() < deadline)
    {
        YieldProcessor();
    }
}

double Percentile(const std::vector<double>& sorted, double p)
{
    if (sorted.empty())
        return 0.0;
    const double idx = p * static_cast<double>(sorted.size() - 1);
    return sorted[static_cast<size_t>(idx + 0.5)];
}

// The longest a wait for a task count lets the count stay still. A loaded machine slows the count's rise; a lost task
// stops it for good. Each test prints its longest still count against this line.
constexpr double kStallSeconds = 10.0;

// The longest a wait for a task count lasts at any load verdict, as a multiple of its quiet bound.
constexpr double kWaitCapFactor = 10.0;

// A failed wait's count, its seconds to the millisecond and the bound it broke (boundSeconds 0: the stall bound).
std::string DescribeFailedWait(const char* what, uint32_t ran, uint32_t expected, double waitedSeconds,
                               double stillSeconds, double boundSeconds)
{
    std::string text = std::string(what) + ": " + std::to_string(ran) + " of " + std::to_string(expected) +
                       " tasks ran in " + FormatFixedPlaces(waitedSeconds, 3) + " s; ";
    if (boundSeconds > 0.0)
    {
        text += "over its bound of " + FormatFixedPlaces(boundSeconds, 3) + " s at this load";
    }
    else
    {
        text += "stuck: the count stayed still for the stall bound of " + FormatFixed(kStallSeconds, 0) + " s";
    }
    return text + "; the count last moved " + FormatFixedPlaces(stillSeconds, 3) + " s ago";
}

// A test's wait margins and the load verdict of its longest wait (empty: that wait stayed under its quiet bound).
std::string DescribeWaitMargins(const char* test, double longestWaitSeconds, const std::string& longestWaitVerdict,
                                double longestStillSeconds)
{
    const std::string verdict = longestWaitVerdict.empty() ? std::string("under its quiet bound, no load verdict read")
                                                           : "judged under: " + longestWaitVerdict;
    return std::string("[waits] ") + test + ": longest wait " + FormatFixedPlaces(longestWaitSeconds, 3) + " s, " +
           verdict + "; longest still " + FormatFixedPlaces(longestStillSeconds, 3) + " s of the " +
           FormatFixed(kStallSeconds, 0) + " s stall bound";
}

// A test's waits for a count of its tasks. A wait fails when the count stays still for kStallSeconds, passes
// kWaitCapFactor times its quiet bound, or passes its verdict's bound (Strict or Widen) on a read with a still count.
// A failure names the count, the pool's pending tasks (0: the lost tasks are in no queue) and the load.
class TaskCountWaits
{
  public:
    // Starts the load judge's run: construct it before the test submits work.
    TaskCountWaits() : m_Budget(ReadLatencyBudget()) {}

    ::testing::AssertionResult WaitFor(const WorkStealingThreadPool& pool, const std::atomic<uint32_t>& ran,
                                       uint32_t expected, std::chrono::milliseconds quietBound, const char* what)
    {
        const double quietSeconds = std::chrono::duration<double>(quietBound).count();
        const auto start = SteadyClock::now();
        uint32_t count = ran.load(std::memory_order_relaxed);
        // Clock before the count, and after it on a move: a preemption can only shorten the still time and the wait.
        auto lastMove = SteadyClock::now();
        // The judge is read only once the wait passes a bound: the quiet one, then the one its verdict scales.
        double judgeAtSeconds = quietSeconds;
        std::string verdict;
        while (count != expected)
        {
            std::this_thread::yield();
            const auto t = SteadyClock::now();
            const uint32_t latest = ran.load(std::memory_order_relaxed);
            const double stillSeconds = ElapsedSeconds(lastMove, t);
            const double waitedSeconds = ElapsedSeconds(start, t);
            // Before the move test: a count that moves at each read skips the bounds below.
            if (latest != expected && waitedSeconds >= quietSeconds * kWaitCapFactor)
            {
                return Failure(pool, latest, expected, what, waitedSeconds, stillSeconds,
                               quietSeconds * kWaitCapFactor);
            }
            if (latest != count)
            {
                m_LongestStillSeconds = std::max(m_LongestStillSeconds, stillSeconds);
                count = latest;
                lastMove = SteadyClock::now();
                continue;
            }
            if (stillSeconds >= kStallSeconds)
            {
                return Failure(pool, count, expected, what, waitedSeconds, stillSeconds, 0.0);
            }
            if (waitedSeconds >= judgeAtSeconds)
            {
                const LatencyBudget judged = JudgeLatencyBudgetNow(m_Budget);
                verdict = judged.Describe();
                if (judged.Verdict == LatencyBudgetVerdict::Skip)
                {
                    judgeAtSeconds = waitedSeconds + quietSeconds;
                }
                else if (waitedSeconds >= judged.Scale(quietSeconds))
                {
                    return Failure(pool, count, expected, what, waitedSeconds, stillSeconds,
                                   judged.Scale(quietSeconds));
                }
                else
                {
                    judgeAtSeconds = judged.Scale(quietSeconds);
                }
            }
        }
        const double waitedSeconds = ElapsedSeconds(start, SteadyClock::now());
        if (waitedSeconds > m_LongestWaitSeconds)
        {
            m_LongestWaitSeconds = waitedSeconds;
            m_LongestWaitVerdict = verdict;
        }
        return ::testing::AssertionSuccess();
    }

    // The stall bound's margin in this run, and the load verdict its longest wait read.
    void PrintMargins(const char* test) const
    {
        const std::string line =
            DescribeWaitMargins(test, m_LongestWaitSeconds, m_LongestWaitVerdict, m_LongestStillSeconds);
        std::printf("%s\n", line.c_str());
    }

  private:
    // boundSeconds 0: the count stayed still for the stall bound.
    ::testing::AssertionResult Failure(const WorkStealingThreadPool& pool, uint32_t ran, uint32_t expected,
                                       const char* what, double waitedSeconds, double stillSeconds,
                                       double boundSeconds) const
    {
        return ::testing::AssertionFailure()
               << DescribeFailedWait(what, ran, expected, waitedSeconds, stillSeconds, boundSeconds) << "; "
               << pool.GetPendingTasksApprox() << " tasks pending in the pool (0: the missing tasks are in no queue); "
               << JudgeLatencyBudgetNow(m_Budget).Describe();
    }

    LatencyBudget m_Budget;
    double m_LongestWaitSeconds = 0.0;
    std::string m_LongestWaitVerdict;
    double m_LongestStillSeconds = 0.0;
};

// Bounds a storm whose waves join with the participating pool.Wait(counter). A thread outside the pool reads the
// storm's count every 20 ms; when the count of a joined wave stays still for kStallSeconds, it fails the storm and
// releases the wave's units that did not run, so the Wait returns and the test fails with the count, not a hang.
class StormWatch
{
  public:
    StormWatch(const WorkStealingThreadPool& pool, const std::atomic<uint32_t>& ran, const char* what)
        : m_Pool(pool), m_Ran(ran), m_What(what), m_Start(SteadyClock::now()), m_Thread([this] { Watch(); })
    {
    }

    ~StormWatch()
    {
        {
            std::lock_guard<std::mutex> lock(m_Mutex);
            m_Stop = true;
        }
        m_Wake.notify_one();
        m_Thread.join();
    }

    StormWatch(const StormWatch&) = delete;
    StormWatch& operator=(const StormWatch&) = delete;

    // Joins one wave; ranOnceDone is the storm's count once the wave's units ran. False: the watch failed the storm,
    // and the counter is never destroyed, since a released unit a worker still holds decrements it when it runs.
    bool Join(WorkStealingThreadPool& pool, JobSystem::UniquePtr<JobSystem::JobCounter>& counter, uint32_t ranOnceDone)
    {
        {
            std::lock_guard<std::mutex> lock(m_Mutex);
            m_Joined = counter.get();
            m_RanOnceDone = ranOnceDone;
        }
        pool.Wait(*counter);
        // The watch touches the counter only under the lock, so it never touches it after the wave ends.
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_Joined = nullptr;
        if (m_Failure.empty())
        {
            return true;
        }
        (void)counter.release();
        return false;
    }

    ::testing::AssertionResult Result() const
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (m_Failure.empty())
        {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure() << m_Failure;
    }

  private:
    // The still time counts only while a wave is joined and short of its count: a test thread held off the CPU
    // between waves is not a stall. The bodies of these storms never block, and the waiter runs each queued unit of
    // its counter itself, so a still count of a joined wave means units in no queue, or units a worker holds off
    // the CPU for the whole bound: Join keeps the counter alive for those.
    void Watch()
    {
        uint32_t count = m_Ran.load(std::memory_order_relaxed);
        auto lastMove = SteadyClock::now();
        std::unique_lock<std::mutex> lock(m_Mutex);
        while (!m_Wake.wait_for(lock, std::chrono::milliseconds(20), [this] { return m_Stop; }))
        {
            const auto t = SteadyClock::now();
            const uint32_t latest = m_Ran.load(std::memory_order_relaxed);
            if (latest != count || m_Joined == nullptr || latest >= m_RanOnceDone)
            {
                count = latest;
                lastMove = t;
                continue;
            }
            const double stillSeconds = ElapsedSeconds(lastMove, t);
            if (stillSeconds < kStallSeconds)
            {
                continue;
            }
            m_Failure = DescribeFailedWait(m_What, latest, m_RanOnceDone, ElapsedSeconds(m_Start, t), stillSeconds,
                                           0.0) +
                        "; " + std::to_string(m_Pool.GetPendingTasksApprox()) +
                        " tasks pending in the pool (0: the missing tasks are in no queue)";
            for (uint32_t missing = m_RanOnceDone - latest; missing > 0; --missing)
            {
                m_Joined->Decrement();
            }
            return;
        }
    }

    const WorkStealingThreadPool& m_Pool;
    const std::atomic<uint32_t>& m_Ran;
    const char* m_What;
    const SteadyClock::time_point m_Start;
    mutable std::mutex m_Mutex;
    std::condition_variable m_Wake;
    bool m_Stop = false;                         // guarded by m_Mutex
    JobSystem::JobCounter* m_Joined = nullptr;   // guarded by m_Mutex
    uint32_t m_RanOnceDone = 0;                  // guarded by m_Mutex
    std::string m_Failure;                       // guarded by m_Mutex
    std::thread m_Thread;                        // last: it starts after every member above
};

Census Delta(const Census& after, const Census& before)
{
    Census d;
    d.GlobalPushes = after.GlobalPushes - before.GlobalPushes;
    d.LocalPushes = after.LocalPushes - before.LocalPushes;
    d.GlobalPops = after.GlobalPops - before.GlobalPops;
    d.LocalPops = after.LocalPops - before.LocalPops;
    d.StealPops = after.StealPops - before.StealPops;
    d.StealMisses = after.StealMisses - before.StealMisses;
    d.EmptyLoopsWithBacklog = after.EmptyLoopsWithBacklog - before.EmptyLoopsWithBacklog;
    d.BackstopTimeouts = after.BackstopTimeouts - before.BackstopTimeouts;
    return d;
}

void PrintCensus(const char* label, const Census& d, double wallMs)
{
    const uint64_t pushes = d.GlobalPushes + d.LocalPushes;
    std::printf("[census] %s (wall %.2fms)\n", label, wallMs);
    std::printf("[census]   pushes: global=%llu (%.1f%%) local=%llu (%.1f%%)\n",
                static_cast<unsigned long long>(d.GlobalPushes),
                pushes ? 100.0 * d.GlobalPushes / pushes : 0.0,
                static_cast<unsigned long long>(d.LocalPushes),
                pushes ? 100.0 * d.LocalPushes / pushes : 0.0);
    std::printf("[census]   pops:   global=%llu local=%llu steal=%llu stealMisses=%llu\n",
                static_cast<unsigned long long>(d.GlobalPops),
                static_cast<unsigned long long>(d.LocalPops),
                static_cast<unsigned long long>(d.StealPops),
                static_cast<unsigned long long>(d.StealMisses));
    std::printf("[census]   idle:   emptyLoopsWithBacklog=%llu backstopTimeouts=%llu "
                "(%.0f timeouts/s)\n",
                static_cast<unsigned long long>(d.EmptyLoopsWithBacklog),
                static_cast<unsigned long long>(d.BackstopTimeouts),
                wallMs > 0.0 ? d.BackstopTimeouts * 1000.0 / wallMs : 0.0);
}

// Push/pop conservation: once every task has executed, also after Shutdown (its drain counts the pops it makes),
// each queue's pushes must equal its pops (steals count against the local queues). Pins the instrumentation itself.
void ExpectCensusConserved(const Census& d)
{
    EXPECT_EQ(d.GlobalPushes, d.GlobalPops);
    EXPECT_EQ(d.LocalPushes, d.LocalPops + d.StealPops);
}

void LogTimerResolution()
{
#if GE_TEST_HAS_WIN_TIMERS
    using NtQueryTimerResolutionFn = LONG(NTAPI*)(PULONG, PULONG, PULONG);
    if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"))
    {
        if (auto fn = reinterpret_cast<NtQueryTimerResolutionFn>(
                GetProcAddress(ntdll, "NtQueryTimerResolution")))
        {
            ULONG minRes = 0, maxRes = 0, curRes = 0;
            if (fn(&minRes, &maxRes, &curRes) == 0)
            {
                std::printf("[timer] NtQueryTimerResolution (100ns units -> ms): "
                            "min=%.3f max=%.3f CURRENT=%.3f\n",
                            minRes / 10000.0, maxRes / 10000.0, curRes / 10000.0);
            }
        }
    }
#else
    std::printf("[timer] host timer-resolution diagnostics unavailable on this platform\n");
#endif
}

/** Submits `body` as a graph task that runs after `dependencies` (none: a graph root). */
JobSystem::TaskHandle SubmitInGraph(WorkStealingThreadPool& pool, std::function<void()> body,
                                    std::initializer_list<JobSystem::TaskHandle> dependencies = {})
{
    return pool.Submit(std::move(body),
                       std::span<const JobSystem::TaskHandle>(dependencies.begin(), dependencies.size()));
}

// Warm the slab pool / queue blocks so census runs measure steady state.
::testing::AssertionResult Warmup(WorkStealingThreadPool& pool, TaskCountWaits& waits)
{
    // The jobs share ownership of the count: none writes this frame after Warmup returns.
    const auto executed = std::make_shared<std::atomic<uint32_t>>(0);
    constexpr uint32_t kWarmupTasks = 2048;
    for (uint32_t i = 0; i < kWarmupTasks; ++i)
    {
        pool.EnqueueWork([executed] { executed->fetch_add(1, std::memory_order_relaxed); });
    }
    return waits.WaitFor(pool, *executed, kWarmupTasks, std::chrono::milliseconds(5000), "warm-up");
}

} // namespace

// ---------------------------------------------------------------------------
// 1. Global-queue contention profile.
//
// N submitter threads publish `kTotalTasks / N` fire-and-forget tasks each
// (EnqueueWork -> the single global MPMC lane), with a ~1us busy body so the
// workers are genuinely saturated. Reported per cell:
//   - caller-side per-publish latency (median / p99 across every call), and
//   - end-to-end throughput (first publish -> last task executed).
// If per-publish cost stays flat as producers rise, and throughput rises
// until it hits worker capacity, the single MPMC is NOT contended in any way
// per-worker deques would fix.
// ---------------------------------------------------------------------------
TEST(TopologyBench, BENCHMARK_MpmcContentionProfile)
{
    LogTimerResolution();
    TaskCountWaits waits;

    const uint32_t hwc = std::max(2u, std::thread::hardware_concurrency());
    std::printf("[mpmc] hardware_concurrency=%u\n", hwc);

    struct Cell
    {
        uint32_t Workers;
        uint32_t Producers;
        uint32_t BodyUs;
        uint32_t TotalTasks;
    };
    std::vector<Cell> cells;
    for (uint32_t workers : {8u, 16u, hwc})
    {
        for (uint32_t producers : {1u, 4u, 8u})
        {
            cells.push_back({workers, producers, 1, 240000});
        }
    }
    // Consumer-bound row: 10us bodies keep every worker busy regardless of
    // producer count; publish cost under a persistent deep backlog.
    cells.push_back({hwc, 1, 10, 96000});
    cells.push_back({hwc, 8, 10, 96000});

    for (const Cell& cell : cells)
    {
        // Declared before the pool: its jobs can still write it after an ASSERT returns.
        std::atomic<uint32_t> executed{0};
        WorkStealingThreadPool pool(cell.Workers);
        ASSERT_TRUE(Warmup(pool, waits));
        const Census before = pool.GetStatistics();

        const uint32_t bodyUs = cell.BodyUs;
        const uint32_t perProducer = cell.TotalTasks / cell.Producers;
        const uint32_t total = perProducer * cell.Producers;

        std::vector<std::vector<double>> latencies(cell.Producers);
        std::atomic<bool> start{false};
        std::vector<std::thread> producers;
        producers.reserve(cell.Producers);
        for (uint32_t p = 0; p < cell.Producers; ++p)
        {
            latencies[p].reserve(perProducer);
            producers.emplace_back([&, p] {
                while (!start.load(std::memory_order_acquire))
                {
                    YieldProcessor();
                }
                auto& lat = latencies[p];
                for (uint32_t i = 0; i < perProducer; ++i)
                {
                    const auto t0 = SteadyClock::now();
                    pool.EnqueueWork([&executed, bodyUs] {
                        BusyWaitUs(static_cast<int>(bodyUs));
                        executed.fetch_add(1, std::memory_order_relaxed);
                    });
                    lat.push_back(ElapsedUs(t0, SteadyClock::now()));
                }
            });
        }

        const auto t0 = SteadyClock::now();
        start.store(true, std::memory_order_release);
        for (auto& t : producers)
        {
            t.join();
        }
        const auto tPublished = SteadyClock::now();
        ASSERT_TRUE(waits.WaitFor(pool, executed, total, std::chrono::milliseconds(30000), "the cell's drain"));
        const auto t1 = SteadyClock::now();

        std::vector<double> all;
        all.reserve(total);
        for (auto& lat : latencies)
        {
            all.insert(all.end(), lat.begin(), lat.end());
        }
        std::sort(all.begin(), all.end());

        const double publishWallUs = ElapsedUs(t0, tPublished);
        const double totalWallUs = ElapsedUs(t0, t1);
        std::printf("[mpmc] workers=%2u producers=%u body=%2uus tasks=%u | "
                    "publish/op median=%.3fus p99=%.3fus | aggregate publish %.2fM/s | "
                    "end-to-end %.2fM tasks/s\n",
                    cell.Workers, cell.Producers, cell.BodyUs, total, Percentile(all, 0.5),
                    Percentile(all, 0.99), total / publishWallUs, total / totalWallUs);

        // Idle-machinery attribution for the cell: when pool width exceeds
        // the offered load, the throughput loss should show up here (steal
        // scans, pred-true relaps, backstop wakes) — NOT as queue growth.
        const Census d = Delta(pool.GetStatistics(), before);
        std::printf("[mpmc]   idle-side: stealMisses=%llu emptyLoopsWithBacklog=%llu "
                    "backstopTimeouts=%llu\n",
                    static_cast<unsigned long long>(d.StealMisses),
                    static_cast<unsigned long long>(d.EmptyLoopsWithBacklog),
                    static_cast<unsigned long long>(d.BackstopTimeouts));
        ExpectCensusConserved(d);
    }
    waits.PrintMargins("mpmc contention profile");
}

// ---------------------------------------------------------------------------
// 2a. Feed census: ECS parallel storm.
//
// The exact Query::Parallel / BatchEach shape post-slice-5: per wave, one
// JobCounter, Run(batch, counter) per batch, participating Wait. Everything
// ECS publishes should ride the global MPMC lane (Run stubs via EnqueueWork);
// the local queues should see ~zero production traffic.
// ---------------------------------------------------------------------------
TEST(TopologyBench, BENCHMARK_FeedCensus_EcsParallelStorm)
{
    TaskCountWaits waits;
    // Declared before the pool: its jobs can still write it after an ASSERT returns.
    std::atomic<uint32_t> executed{0};
    WorkStealingThreadPool pool(std::max(2u, std::thread::hardware_concurrency()));
    ASSERT_TRUE(Warmup(pool, waits));

    constexpr uint32_t kWaves = 2000;
    constexpr uint32_t kBatchesPerWave = 64;
    StormWatch watch(pool, executed, "the ECS storm's batches");

    const Census before = pool.GetStatistics();
    const auto t0 = SteadyClock::now();
    for (uint32_t wave = 0; wave < kWaves; ++wave)
    {
        auto counter = JobSystem::MakeUnique<JobSystem::JobCounter>();
        for (uint32_t b = 0; b < kBatchesPerWave; ++b)
        {
            pool.Run(
                [&executed] {
                    BusyWaitUs(1);
                    executed.fetch_add(1, std::memory_order_relaxed);
                },
                *counter);
        }
        if (!watch.Join(pool, counter, (wave + 1) * kBatchesPerWave))
        {
            break;
        }
    }
    const double wallMs = ElapsedUs(t0, SteadyClock::now()) / 1000.0;

    ASSERT_TRUE(watch.Result());
    EXPECT_EQ(executed.load(), kWaves * kBatchesPerWave);
    const Census d = Delta(pool.GetStatistics(), before);
    PrintCensus("ECS parallel storm (2000 waves x 64 batches, 1us bodies)", d, wallMs);
    ExpectCensusConserved(d);
    waits.PrintMargins("ECS parallel storm");
}

// ---------------------------------------------------------------------------
// 2b. Feed census: graph chain storm.
//
// 10k dependent pairs. Parents are submitted from this (external) thread and
// publish into the global queue; each child parks in the graph (the 5us parent
// body guarantees the parent is still live at child registration) and is
// extracted by the WORKER that completes its parent — the extraction lands
// in that worker's LOCAL queue via PushTask's s_CurrentWorker route. This is
// the workload that actually exercises the local queues in production
// (asset-load chains, hot-reload pipelines).
// ---------------------------------------------------------------------------
TEST(TopologyBench, BENCHMARK_FeedCensus_GraphChainStorm)
{
    using JobSystem::MakeUnique;

    TaskCountWaits waits;
    // Declared before the pool: its jobs can still write them after an ASSERT returns.
    std::atomic<uint32_t> parentsRan{0};
    std::atomic<uint32_t> childrenRan{0};
    WorkStealingThreadPool pool(std::max(2u, std::thread::hardware_concurrency()));
    ASSERT_TRUE(Warmup(pool, waits));

    constexpr uint32_t kPairs = 10000;

    const Census before = pool.GetStatistics();
    const auto t0 = SteadyClock::now();
    for (uint32_t i = 0; i < kPairs; ++i)
    {
        const JobSystem::TaskHandle parent = SubmitInGraph(pool, [&parentsRan] {
            BusyWaitUs(5);
            parentsRan.fetch_add(1, std::memory_order_relaxed);
        });
        SubmitInGraph(pool, [&childrenRan] {
            BusyWaitUs(1);
            childrenRan.fetch_add(1, std::memory_order_relaxed);
        }, {parent});
    }
    ASSERT_TRUE(waits.WaitFor(pool, childrenRan, kPairs, std::chrono::milliseconds(30000), "the graph children"));
    const double wallMs = ElapsedUs(t0, SteadyClock::now()) / 1000.0;

    EXPECT_EQ(parentsRan.load(), kPairs);
    const Census d = Delta(pool.GetStatistics(), before);
    PrintCensus("graph chain storm (10k dependent pairs)", d, wallMs);
    ExpectCensusConserved(d);
    std::printf("[census]   graph: children extracted on workers -> local = %.1f%% of pairs\n",
                100.0 * d.LocalPushes / kPairs);
    waits.PrintMargins("graph chain storm");
}

// ---------------------------------------------------------------------------
// 2c. Feed census: JobCounter wave storm (the warm fork-join shape:
// Run x8 + Wait, repeated). All stub traffic -> global MPMC lane.
// ---------------------------------------------------------------------------
TEST(TopologyBench, BENCHMARK_FeedCensus_JobCounterWaveStorm)
{
    TaskCountWaits waits;
    // Declared before the pool: its jobs can still write it after an ASSERT returns.
    std::atomic<uint32_t> executed{0};
    WorkStealingThreadPool pool(std::max(2u, std::thread::hardware_concurrency()));
    ASSERT_TRUE(Warmup(pool, waits));

    constexpr uint32_t kWaves = 10000;
    constexpr uint32_t kTasksPerWave = 8;
    StormWatch watch(pool, executed, "the wave storm's tasks");

    const Census before = pool.GetStatistics();
    const auto t0 = SteadyClock::now();
    for (uint32_t wave = 0; wave < kWaves; ++wave)
    {
        auto counter = JobSystem::MakeUnique<JobSystem::JobCounter>();
        for (uint32_t i = 0; i < kTasksPerWave; ++i)
        {
            pool.Run([&executed] { executed.fetch_add(1, std::memory_order_relaxed); }, *counter);
        }
        if (!watch.Join(pool, counter, (wave + 1) * kTasksPerWave))
        {
            break;
        }
    }
    const double wallMs = ElapsedUs(t0, SteadyClock::now()) / 1000.0;

    ASSERT_TRUE(watch.Result());
    EXPECT_EQ(executed.load(), kWaves * kTasksPerWave);
    // The waiter runs its own jobs, so a Run's queue visit can still be queued
    // when Wait returns. Shutdown runs every queued visit and counts its pop,
    // so the census is complete when it returns, at any machine load.
    pool.Shutdown();
    const Census d = Delta(pool.GetStatistics(), before);
    PrintCensus("JobCounter wave storm (10k waves x Run(8)+Wait)", d, wallMs);
    ExpectCensusConserved(d);
    waits.PrintMargins("JobCounter wave storm");
}

// ---------------------------------------------------------------------------
// 3. Steal-path reality under a deliberately local-queue-heavy load.
//
// Per wave: 8 parents (each the sole dependency of 32 children) all depend on
// ONE gate task whose body BLOCKS on an atomic released by this thread only
// after the entire wave is submitted. Dependencies cannot express a held
// gate — TaskDependencyGraph::Register treats an ABSENT dependency as already
// terminal (F8) — so the gate must be submitted FIRST (present + non-terminal
// in the graph while the wave registers against it) and released LAST. That
// parks the whole wave in the graph by construction: the gate's worker
// extracts all 8 parents into its OWN local queue; each parent's completing
// worker extracts 32 children into ITS local queue (20us bodies). At most 8
// workers hold the wave's 256 children; the rest can reach them only through
// the steal half-ring. Reported:
//   - LocalPops vs StealPops: does local work spread, or do the owners drain
//     their queues alone?
//   - drain time (gate release -> wave done) vs the perfectly-balanced
//     ideal: the load-balance / starvation check.
//   - EmptyLoopsWithBacklog + backstop rate: the pred-true busy-poll cost of
//     tasks that are queued but invisible to a half-ring scan.
// The census tripwire at the bottom pins the regime itself: the original run
// of this bench submitted the gate LAST, F8 made the parents ready-at-submit
// (external publish -> global lane), and only ~17% of the wave ever parked —
// it measured the wrong regime (spec §8.3 erratum).
// ---------------------------------------------------------------------------
TEST(TopologyBench, BENCHMARK_StealReality_LocalHeavyFanout)
{
    using JobSystem::MakeUnique;

    LogTimerResolution();
    TaskCountWaits waits;

    const uint32_t hwc = std::max(2u, std::thread::hardware_concurrency());
    // Declared before the pool: a wave's gate and children can still use them after an ASSERT returns.
    std::atomic<uint32_t> childrenRan{0};
    std::atomic<bool> release{false};
    WorkStealingThreadPool pool(hwc);
    ASSERT_TRUE(Warmup(pool, waits));

    constexpr uint32_t kWaves = 100;
    constexpr uint32_t kParentsPerWave = 8;
    constexpr uint32_t kChildrenPerParent = 32;
    constexpr uint32_t kChildBodyUs = 20;
    constexpr uint32_t kChildrenPerWave = kParentsPerWave * kChildrenPerParent;

    const Census before = pool.GetStatistics();
    double drainMs = 0.0; // sum of (gate release -> wave drained) windows
    const auto t0 = SteadyClock::now();
    for (uint32_t wave = 0; wave < kWaves; ++wave)
    {
        childrenRan.store(0, std::memory_order_relaxed);

        // Held gate: submitted FIRST (see the header comment — F8 means a
        // gate submitted after its dependents never gates anything), released
        // by this thread after the wave is fully submitted. The gate pins one
        // worker in a yield loop for the submission phase; that is the price
        // of a genuinely parked wave. The last wave's gate is done: its children all ran.
        release.store(false, std::memory_order_relaxed);
        const JobSystem::TaskHandle gate = SubmitInGraph(pool, [&release] {
            while (!release.load(std::memory_order_acquire))
            {
                std::this_thread::yield();
            }
        });

        for (uint32_t p = 0; p < kParentsPerWave; ++p)
        {
            // Parks until the gate completes.
            const JobSystem::TaskHandle parent = SubmitInGraph(pool, [] { BusyWaitUs(20); }, {gate});
            for (uint32_t c = 0; c < kChildrenPerParent; ++c)
            {
                // Parks until its parent completes.
                SubmitInGraph(pool, [&childrenRan] {
                    BusyWaitUs(static_cast<int>(kChildBodyUs));
                    childrenRan.fetch_add(1, std::memory_order_relaxed);
                }, {parent});
            }
        }

        const auto tRelease = SteadyClock::now();
        release.store(true, std::memory_order_release); // the whole wave is parked; open the gate
        ASSERT_TRUE(waits.WaitFor(pool, childrenRan, kChildrenPerWave, std::chrono::milliseconds(10000),
                                  "the wave's children"));
        drainMs += ElapsedUs(tRelease, SteadyClock::now()) / 1000.0;
    }
    const double wallMs = ElapsedUs(t0, SteadyClock::now()) / 1000.0;

    const Census d = Delta(pool.GetStatistics(), before);
    PrintCensus("steal reality (100 waves x 8 parents x 32 local children, 20us bodies, held gate)",
                d, wallMs);
    ExpectCensusConserved(d);

    // Regime tripwire: with the gate held across submission, every parent and
    // child parks in the graph and is later extracted by a WORKER — exactly
    // kParentsPerWave + kChildrenPerWave local pushes per wave (the gates
    // themselves are the only external publishes). If the local-push census
    // strays from that constructed expectation, this bench is no longer
    // measuring the local-heavy regime and its numbers are invalid — fail
    // loud instead of silently re-measuring the F8 failure shape.
    const uint64_t expectedLocal = uint64_t{kWaves} * (kParentsPerWave + kChildrenPerWave);
    EXPECT_GE(d.LocalPushes, expectedLocal - expectedLocal / 10);
    EXPECT_LE(d.LocalPushes, expectedLocal + expectedLocal / 10);

    const double totalChildWorkMs = double{kWaves} * kChildrenPerWave * kChildBodyUs / 1000.0;
    const double idealBalancedMs = totalChildWorkMs / hwc;
    const double ownersOnlyMs = totalChildWorkMs / kParentsPerWave;
    std::printf("[steal] child work total=%.1fms | drain=%.1fms (wall %.1fms incl. submission) | "
                "ideal(%u workers)=%.1fms | owners-only(%u workers)=%.1fms\n",
                totalChildWorkMs, drainMs, wallMs, hwc, idealBalancedMs, kParentsPerWave,
                ownersOnlyMs);
    std::printf("[steal] local tasks (parents+children): stolen=%.1f%% owner-consumed=%.1f%%\n",
                100.0 * d.StealPops / (d.LocalPops + d.StealPops),
                100.0 * d.LocalPops / (d.LocalPops + d.StealPops));
    waits.PrintMargins("steal reality");
}

// A failed wait names its count and prints its seconds to the millisecond; the margins line names its load verdict.
TEST(TopologyBench, WaitTextsNameTheCountTheMillisecondsAndTheLoadVerdict)
{
    const std::string skipVerdict = LatencyBudget{LatencyBudgetVerdict::Skip, 2.68}.Describe();
    EXPECT_EQ(DescribeWaitMargins("steal reality", 64.8940004, skipVerdict, 0.0429996),
              "[waits] steal reality: longest wait 64.894 s, judged under: " + skipVerdict +
                  "; longest still 0.043 s of the 10 s stall bound");
    EXPECT_EQ(DescribeWaitMargins("graph chain storm", 0.408, "", 0.015),
              "[waits] graph chain storm: longest wait 0.408 s, under its quiet bound, no load verdict read; longest "
              "still 0.015 s of the 10 s stall bound");
    EXPECT_EQ(DescribeFailedWait("the cell's drain", 239768, 240000, 10.000021332999999, 10.000000041, 0.0),
              "the cell's drain: 239768 of 240000 tasks ran in 10.000 s; stuck: the count stayed still for the "
              "stall bound of 10 s; the count last moved 10.000 s ago");
    EXPECT_EQ(DescribeFailedWait("the cell's drain", 111619, 240000, 0.0020002919999999999, 1.2499999999999999e-07,
                                 0.002),
              "the cell's drain: 111619 of 240000 tasks ran in 0.002 s; over its bound of 0.002 s at this load; the "
              "count last moved 0.000 s ago");
}

} // namespace GameEngine::Tests
