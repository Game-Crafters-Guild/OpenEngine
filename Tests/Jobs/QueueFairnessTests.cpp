// Pins of issue #360: a task from a low-rate producer runs before the pool starts more flood tasks than the consumer
// tokens' rotation allows (kFairReach). Every worker is held while a finite flood is published around one probe, so the
// count does not depend on load.

#include "HeldWorkers.h"
#include "JobSystem/JobCounter.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

#include "TestPlatform.h"

using namespace JobSystem;

namespace GameEngine::Tests {

namespace {

using SteadyClock = std::chrono::steady_clock;

constexpr size_t kWorkers = 8;
constexpr int kFloodBodyUs = 20;
constexpr size_t kFloodThreads = 2;
// Producers of one lane's queue that the consumer tokens rotate over: one per
// worker (made with the pool), the flood threads, this thread (it publishes
// the Normal hold tasks) and the probe thread.
constexpr int64_t kLaneProducers = static_cast<int64_t>(kWorkers + kFloodThreads) + 2;
// The default rotation quota bounds both tests. Background consumers rotate sooner.
constexpr int64_t kRotationQuota = QueueAllocationTraits::EXPLICIT_CONSUMER_CONSUMPTION_QUOTA_BEFORE_ROTATE;
// The most flood tasks a fair pool starts before the probe: each rotation lets
// each worker take about kRotationQuota items, and kLaneProducers rotations
// move every token's place once around the ring, over the probe's producer.
constexpr int64_t kFairReach = kLaneProducers * static_cast<int64_t>(kWorkers) * kRotationQuota;
// Flood tasks each flood thread publishes before and after the probe. The part
// after it is several times kFairReach, so a probe that waits for the whole
// flood is far over the bound.
constexpr int64_t kFloodBeforeProbe = static_cast<int64_t>(kWorkers) * kRotationQuota;
constexpr int64_t kFloodAfterProbe = 2 * kFairReach;
constexpr int64_t kFloodTotal = static_cast<int64_t>(kFloodThreads) * (kFloodBeforeProbe + kFloodAfterProbe);
// Guards against a hang only: a starved probe still runs once the flood drains.
constexpr std::chrono::seconds kRunDeadline{30};

void BusyWaitUs(int us)
{
    const auto deadline = SteadyClock::now() + std::chrono::microseconds(us);
    while (SteadyClock::now() < deadline)
    {
        YieldProcessor();
    }
}

const char* LaneName(JobPriority lane)
{
    return lane == JobPriority::Background ? "background" : "normal";
}

void RunFloodTask(std::atomic<int64_t>& started)
{
    started.fetch_add(1);
    BusyWaitUs(kFloodBodyUs);
}

// What one run of the rig saw. The counts are the flood tasks of each part
// that had started when the probe's body began.
struct ProbeRun
{
    bool PublishedInOrder = false;
    int64_t StartedWhileHeld = 0;
    bool ProbeRan = false;
    bool FloodFinished = false;
    int64_t BeforeProbe = 0;
    int64_t AfterProbe = 0;
};

// A finite flood published around one probe while every worker is held. The
// probe thread publishes a seed task first, so its producer is older than the
// flood's and a fair pool reaches it by the rotation, not by the ring walk.
class HeldFloodRig
{
  public:
    explicit HeldFloodRig(JobPriority lane) : m_Lane(lane) {}

    ProbeRun Run();

  private:
    void PublishSeedAndProbe();
    void PublishFlood();
    void PublishFloodPart(std::atomic<int64_t>& started, int64_t count);
    void RunProbe();
    int64_t FloodStarted() const { return m_StartedBeforeProbe.load() + m_StartedAfterProbe.load(); }

    JobPriority m_Lane;
    std::atomic<int64_t> m_StartedBeforeProbe{0};
    std::atomic<int64_t> m_StartedAfterProbe{0};
    std::atomic<int64_t> m_BeforeAtProbe{0};
    std::atomic<int64_t> m_AfterAtProbe{0};
    std::atomic<bool> m_SeedPublished{false};
    std::atomic<size_t> m_FloodThreadsAtProbe{0};
    std::atomic<bool> m_ProbePublished{false};
    std::atomic<bool> m_InOrder{true};
    TaskHandle m_Probe;
    // Declared last, so it shuts down first: queued tasks write the members above.
    WorkStealingThreadPool m_Pool{kWorkers};
};

ProbeRun HeldFloodRig::Run()
{
    ProbeRun run;
    {
        HeldWorkers held(m_Pool);
        std::thread probeThread(&HeldFloodRig::PublishSeedAndProbe, this);
        if (!WaitUntil([this] { return m_SeedPublished.load(); }, kRunDeadline))
            m_InOrder.store(false);
        std::vector<std::thread> floodThreads;
        for (size_t i = 0; i < kFloodThreads; ++i)
            floodThreads.emplace_back(&HeldFloodRig::PublishFlood, this);
        for (std::thread& thread : floodThreads)
            thread.join();
        probeThread.join();
        run.PublishedInOrder = m_InOrder.load();
        run.StartedWhileHeld = FloodStarted();
    }
    run.ProbeRan = WaitUntil([this] { return m_Probe.IsDone(); }, kRunDeadline);
    run.FloodFinished = WaitUntil([this] { return FloodStarted() == kFloodTotal; }, kRunDeadline);
    run.BeforeProbe = m_BeforeAtProbe.load();
    run.AfterProbe = m_AfterAtProbe.load();
    m_Pool.Shutdown();
    return run;
}

void HeldFloodRig::PublishSeedAndProbe()
{
    m_Pool.EnqueueWork([] {}, m_Lane);
    m_SeedPublished.store(true);
    if (!WaitUntil([this] { return m_FloodThreadsAtProbe.load() == kFloodThreads; }, kRunDeadline))
        m_InOrder.store(false);
    m_Probe = m_Pool.Submit([this] { RunProbe(); }, m_Lane);
    m_ProbePublished.store(true);
}

void HeldFloodRig::PublishFlood()
{
    PublishFloodPart(m_StartedBeforeProbe, kFloodBeforeProbe);
    m_FloodThreadsAtProbe.fetch_add(1);
    if (!WaitUntil([this] { return m_ProbePublished.load(); }, kRunDeadline))
        m_InOrder.store(false);
    PublishFloodPart(m_StartedAfterProbe, kFloodAfterProbe);
}

void HeldFloodRig::PublishFloodPart(std::atomic<int64_t>& started, int64_t count)
{
    for (int64_t i = 0; i < count; ++i)
        m_Pool.EnqueueWork([&started] { RunFloodTask(started); }, m_Lane);
}

void HeldFloodRig::RunProbe()
{
    m_BeforeAtProbe.store(m_StartedBeforeProbe.load());
    m_AfterAtProbe.store(m_StartedAfterProbe.load());
}

// Runs the rig at `lane` and pins how far into the flood the probe ran.
void ExpectProbeWithinFairReach(JobPriority lane)
{
    HeldFloodRig rig(lane);
    const ProbeRun run = rig.Run();
    ASSERT_TRUE(run.PublishedInOrder) << "the flood and the probe were not published in order within "
                                      << kRunDeadline.count() << " s — rig problem, not a fairness result";
    ASSERT_EQ(run.StartedWhileHeld, 0) << "flood tasks ran while every worker was held — rig problem, not a "
                                          "fairness result";
    ASSERT_TRUE(run.ProbeRan) << "the " << LaneName(lane) << " probe did not run within " << kRunDeadline.count()
                              << " s after the release: a hang";
    const int64_t overtaken = run.BeforeProbe + run.AfterProbe;
    std::printf("[fairness] %s probe ran after %lld flood tasks (%lld of %lld before it, %lld of %lld after it), "
                "fair reach %lld\n",
                LaneName(lane), static_cast<long long>(overtaken), static_cast<long long>(run.BeforeProbe),
                static_cast<long long>(kFloodThreads * kFloodBeforeProbe), static_cast<long long>(run.AfterProbe),
                static_cast<long long>(kFloodThreads * kFloodAfterProbe), static_cast<long long>(kFairReach));
    EXPECT_LE(overtaken, kFairReach) << "the " << LaneName(lane) << " probe starved under a flood (#360): it ran after "
                                     << overtaken << " of " << kFloodTotal
                                     << " flood tasks; a worker's consumer token no longer reaches every producer of the "
                                        "lane (TryGetGlobalTask / TryGetBackgroundTask)";
    EXPECT_TRUE(run.FloodFinished) << "the flood did not finish within " << kRunDeadline.count() << " s: a hang";
}

} // namespace

// #360 pin, Normal lane: a task from a low-rate producer (one Query::Parallel
// stub, say) runs during a deep flood from other producers, not at its drain.
TEST(QueueFairnessTest, NormalTaskCompletesDuringNormalFlood)
{
    ExpectProbeWithinFairReach(JobPriority::Normal);
}

// A background worker posts a continuation while draining tiles from another producer.
// Model a texture read handing off to its decoder. The continuation should get a turn
// while tiles still wait, even when the entire batch fits in the default rotation quota.
TEST(QueueFairnessTest, ABackgroundContinuationRunsBeforeAQueueOfTilesDrains)
{
    constexpr int kTiles = 128;
    std::atomic<int> built{0};
    std::atomic<int> builtAtContinuation{-1};
    WorkStealingThreadPool pool(1);
    {
        HeldWorkers held(pool);
        pool.EnqueueWork([&] {
            pool.EnqueueWork([&] { builtAtContinuation.store(built.load()); }, JobPriority::Background);
        }, JobPriority::Background);
        for (int i = 0; i < kTiles; ++i)
            pool.EnqueueWork([&] { ++built; }, JobPriority::Background);
    }
    ASSERT_TRUE(WaitUntil([&] { return builtAtContinuation.load() >= 0 && built.load() == kTiles; }, kRunDeadline));
    EXPECT_LT(builtAtContinuation.load(), kTiles);
    pool.Shutdown();
}

// #360 pin, Background lane: the hole is producer-count-driven, not
// priority-driven — a deep background flood (streaming is this lane's
// steady-state consumer) must not starve another producer's occasional
// background task. Normal lane stays empty so every worker scan falls
// through to the background arm.
TEST(QueueFairnessTest, BackgroundTaskCompletesDuringBackgroundFlood)
{
    ExpectProbeWithinFairReach(JobPriority::Background);
}

// #360 conservation pin: switching the workers' consumption path from the
// tokenless heuristic to per-worker ConsumerTokens must not change WHAT is
// consumed, only the ORDER — every published task still executes exactly
// once. Finite flood (so the test is a strict count, not a latency bound):
// four Normal-lane producer threads, a background producer, and JobCounter
// waves from this thread all interleave; every task owns a distinct slot and
// flags double-execution via exchange.
TEST(QueueFairnessTest, FloodPlusWavesConserveEveryTaskExactlyOnce)
{
    constexpr size_t kFloodProducers = 4;
    constexpr size_t kFloodPerProducer = 25000;
    constexpr size_t kFloodTasks = kFloodProducers * kFloodPerProducer;
    constexpr size_t kWaveCount = 32;
    constexpr size_t kWaveWidth = 16;
    constexpr size_t kWaveTasks = kWaveCount * kWaveWidth;
    constexpr size_t kBackgroundTasks = 4096;
    constexpr size_t kTotal = kFloodTasks + kWaveTasks + kBackgroundTasks;

    // Declared before the pool: a job can still use them when an ASSERT returns early.
    std::vector<std::atomic<uint8_t>> executed(kTotal);
    std::atomic<size_t> doubleRuns{0};
    std::atomic<size_t> ran{0};
    WorkStealingThreadPool pool(kWorkers);

    auto body = [&executed, &doubleRuns, &ran](size_t slot) {
        if (executed[slot].exchange(1, std::memory_order_acq_rel) != 0)
        {
            doubleRuns.fetch_add(1, std::memory_order_relaxed);
        }
        ran.fetch_add(1, std::memory_order_release);
    };

    std::vector<std::thread> producers;
    for (size_t p = 0; p < kFloodProducers; ++p)
    {
        producers.emplace_back([&pool, &body, p] {
            const size_t base = p * kFloodPerProducer;
            for (size_t i = 0; i < kFloodPerProducer; ++i)
            {
                pool.EnqueueWork([&body, slot = base + i] { body(slot); });
            }
        });
    }
    std::thread backgroundProducer([&pool, &body] {
        const size_t base = kFloodTasks + kWaveTasks;
        for (size_t i = 0; i < kBackgroundTasks; ++i)
        {
            pool.EnqueueWork([&body, slot = base + i] { body(slot); },
                             JobPriority::Background);
        }
    });

    // Waves from this thread while the producers publish: the caller runs the
    // wave's tagged jobs it can claim and the workers run the rest from stubs
    // in a lane the flood is actively deepening; each task still runs once.
    for (size_t w = 0; w < kWaveCount; ++w)
    {
        JobCounter counter;
        const size_t base = kFloodTasks + w * kWaveWidth;
        for (size_t i = 0; i < kWaveWidth; ++i)
        {
            pool.Run([&body, slot = base + i] { body(slot); }, counter);
        }
        pool.Wait(counter);
    }

    for (auto& t : producers)
    {
        t.join();
    }
    backgroundProducer.join();

    ASSERT_TRUE(WaitUntil([&ran] { return ran.load(std::memory_order_acquire) >= kTotal; },
                          std::chrono::milliseconds(60000)))
        << "conservation: only " << ran.load() << "/" << kTotal << " tasks ran";

    EXPECT_EQ(ran.load(std::memory_order_acquire), kTotal);
    EXPECT_EQ(doubleRuns.load(std::memory_order_relaxed), size_t{0});
    size_t setCount = 0;
    for (auto& flag : executed)
    {
        setCount += flag.load(std::memory_order_relaxed);
    }
    EXPECT_EQ(setCount, kTotal);

    pool.Shutdown();
}

} // namespace GameEngine::Tests
