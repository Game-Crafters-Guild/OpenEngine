// SystemManager's wave trace (SystemWaveTrace) under a known plan: what each
// traced frame records about its waves, forks, joins and system bodies, and
// when the trace records nothing.
//
// The plan, on a 2-worker pool (on 1 worker when its joins are held):
//   wave 0: A, B, Nester    forked (3 forks, one join); Nester runs 3 nested jobs
//   wave 1: Solo            inline on the caller
//   wave 2: Exclusive, C, D Exclusive inline first, then C and D forked (2 forks, one join)

#include <gtest/gtest.h>

#include "ECS/SystemWaveTrace.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "JobSystem/JobCounter.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::ECS;

namespace
{
class NamedSystem : public ISystem
{
public:
    explicit NamedSystem(const char* name, bool exclusive = false) : m_Name(name), m_Exclusive(exclusive) {}
    void Update(World&, float32) override { m_Updates.fetch_add(1, std::memory_order_relaxed); }
    const char* GetName() const override { return m_Name; }
    bool RequiresExclusiveUpdate() const override { return m_Exclusive; }

private:
    const char* m_Name;
    bool m_Exclusive;
    std::atomic<int> m_Updates{0};
};

// Forks kNestedJobs jobs of its own from inside its update and joins them.
class NesterSystem : public ISystem
{
public:
    static constexpr uint32 kNestedJobs = 3;
    explicit NesterSystem(JobSystem::WorkStealingThreadPool& pool) : m_Pool(pool) {}
    void Update(World&, float32) override
    {
        JobSystem::JobCounter counter;
        for (uint32 i = 0; i < kNestedJobs; ++i)
            m_Pool.Run([this] { m_Ran.fetch_add(1, std::memory_order_relaxed); }, counter);
        m_Pool.Wait(counter);
    }
    const char* GetName() const override { return "Nester"; }

private:
    JobSystem::WorkStealingThreadPool& m_Pool;
    std::atomic<uint32> m_Ran{0};
};

// Holds the forked bodies of one wave that run on a worker until a body of the
// wave runs on the calling thread. That thread runs a forked body only inside
// the wave's join, and the body stays there until the steady clock moves.
class JoinHold
{
public:
    // Call between frames, on the calling thread.
    void Reset() { m_CallerInJoin.store(false, std::memory_order_relaxed); }

    void Hold(const JobSystem::WorkStealingThreadPool& pool)
    {
        if (pool.GetCurrentWorkerId() != SIZE_MAX)
        {
            while (!m_CallerInJoin.load(std::memory_order_acquire))
                std::this_thread::yield();
            return;
        }
        const uint64 first = SystemWaveTrace::NowNs();
        while (SystemWaveTrace::NowNs() == first)
        {
        }
        m_CallerInJoin.store(true, std::memory_order_release);
    }

private:
    std::atomic<bool> m_CallerInJoin{false};
};

// A forked system whose body takes its wave's JoinHold.
class HeldSystem : public ISystem
{
public:
    HeldSystem(const char* name, const JobSystem::WorkStealingThreadPool& pool, JoinHold& hold)
        : m_Name(name), m_Pool(pool), m_Hold(hold)
    {
    }
    void Update(World&, float32) override { m_Hold.Hold(m_Pool); }
    const char* GetName() const override { return m_Name; }

private:
    const char* m_Name;
    const JobSystem::WorkStealingThreadPool& m_Pool;
    JoinHold& m_Hold;
};

constexpr size_t kWorkers = 2;
constexpr int kFrames = 6;

// Free: every body ends at once, so a join can find its fork finished and
// record a wait of 0. Held: A, B, C and D take their wave's JoinHold on one
// worker, which holds at most one of them, so the calling thread runs a body
// inside every forked join and each join records a wait greater than 0.
enum class Joins
{
    Free,
    Held
};

struct KnownPlan
{
    // Before the pool: a held body can use them until the pool stops.
    JoinHold Wave0Hold;
    JoinHold Wave2Hold;
    const Joins JoinMode;
    JobSystem::WorkStealingThreadPool Pool;
    World TheWorld{nullptr};
    SystemManager Manager{&Pool};

    explicit KnownPlan(Joins joins = Joins::Free) : JoinMode(joins), Pool(joins == Joins::Held ? 1 : kWorkers)
    {
        AddForked("A", Wave0Hold);
        AddForked("B", Wave0Hold);
        Manager.AddSystem<NesterSystem>(Pool);
        Manager.AddSystem<NamedSystem>("Solo");
        Manager.AddSystem<NamedSystem>("Exclusive", true);
        AddForked("C", Wave2Hold);
        AddForked("D", Wave2Hold);
        SystemExecutionPlan plan;
        plan.Waves.push_back({{0, 1, 2}});
        plan.Waves.push_back({{3}});
        plan.Waves.push_back({{4, 5, 6}});
        Manager.SetExecutionPlan(std::move(plan));
    }

    void AddForked(const char* name, JoinHold& hold)
    {
        if (JoinMode == Joins::Held)
            Manager.AddSystem<HeldSystem>(name, Pool, hold);
        else
            Manager.AddSystem<NamedSystem>(name);
    }

    void Run(int frames)
    {
        for (int i = 0; i < frames; ++i)
        {
            Wave0Hold.Reset();
            Wave2Hold.Reset();
            Manager.Update(TheWorld, 0.016f);
        }
    }

    std::vector<SystemWaveTrace::Frame> Frames()
    {
        std::vector<SystemWaveTrace::Frame> frames;
        Manager.GetWaveTrace().CopyFrames(frames, SystemWaveTrace::kFrameCapacity);
        return frames;
    }

    std::string NameOf(const SystemWaveTrace::SystemSample& sample) const
    {
        const char* name = Manager.GetSequentialSystemName(sample.Slot);
        return name ? name : "";
    }
};
} // namespace

TEST(SystemWaveTraceTest, RecordsEveryWaveForkJoinAndBodyOfAKnownPlan)
{
    KnownPlan known(Joins::Held);
    known.Manager.GetWaveTrace().SetEnabled(true);
    known.Run(kFrames);

    const std::vector<SystemWaveTrace::Frame> frames = known.Frames();
    ASSERT_EQ(frames.size(), static_cast<size_t>(kFrames));
    EXPECT_EQ(known.Manager.GetWaveTrace().GetFramesRecorded(), static_cast<uint64>(kFrames));

    for (size_t f = 0; f < frames.size(); ++f)
    {
        SCOPED_TRACE("frame " + std::to_string(f));
        const SystemWaveTrace::Frame& frame = frames[f];
        EXPECT_EQ(frame.Index, f);
        ASSERT_EQ(frame.WaveCount, 3u);
        ASSERT_EQ(frame.SystemCount, 7u);
        EXPECT_EQ(frame.DroppedWaves, 0u);
        EXPECT_EQ(frame.DroppedSystems, 0u);

        // Forks per wave and joins per forked range.
        const uint16 expectedForks[3] = {3, 0, 2};
        const uint16 expectedJoins[3] = {1, 0, 1};
        const uint16 expectedSystems[3] = {3, 1, 3};
        for (uint16 w = 0; w < 3; ++w)
        {
            const SystemWaveTrace::WaveSample& wave = frame.Waves[w];
            EXPECT_EQ(wave.PlanWave, w);
            EXPECT_EQ(wave.SystemCount, expectedSystems[w]);
            EXPECT_EQ(wave.Forks, expectedForks[w]);
            EXPECT_EQ(wave.Joins, expectedJoins[w]);
            EXPECT_LE(wave.BeginNs, wave.EndNs);
            if (wave.Joins > 0)
            {
                // The held join ran a body on the calling thread that lasts past one clock tick.
                EXPECT_GT(wave.JoinWaitNs, 0u);
                EXPECT_LE(wave.JoinWaitNs, wave.EndNs - wave.BeginNs);
            }
            else
            {
                EXPECT_EQ(wave.JoinWaitNs, 0u);
            }
        }
        // The publish loops publish at most one pool task per fork: a Run the
        // fork-task budget refuses publishes none while a visit to its
        // counter's queue is pending.
        EXPECT_LE(frame.WaveForkPublishes, 5u);

        // Waves run in order and inside the frame.
        EXPECT_LE(frame.BeginNs, frame.Waves[0].BeginNs);
        EXPECT_LE(frame.Waves[0].EndNs, frame.Waves[1].BeginNs);
        EXPECT_LE(frame.Waves[1].EndNs, frame.Waves[2].BeginNs);
        EXPECT_LE(frame.Waves[2].EndNs, frame.EndNs);

        // The systems in recording order: wave 0's forks, Solo, Exclusive, then wave 2's forks.
        const char* expectedNames[7] = {"A", "B", "Nester", "Solo", "Exclusive", "C", "D"};
        const bool expectedForked[7] = {true, true, true, false, false, true, true};
        uint64 systemPublishes = 0;
        for (uint16 s = 0; s < 7; ++s)
        {
            const SystemWaveTrace::SystemSample& sample = frame.Systems[s];
            SCOPED_TRACE(expectedNames[s]);
            EXPECT_EQ(known.NameOf(sample), expectedNames[s]);
            const SystemWaveTrace::WaveSample& wave = frame.Waves[sample.Wave];
            EXPECT_GE(s, wave.FirstSystem);
            EXPECT_LT(s, wave.FirstSystem + wave.SystemCount);
            EXPECT_LE(wave.BeginNs, sample.BeginNs);
            EXPECT_LE(sample.BeginNs, sample.EndNs);
            EXPECT_LE(sample.EndNs, wave.EndNs);
            // Only Nester publishes, at most one pool task per nested job.
            if (s == 2)
                EXPECT_LE(sample.Publishes, NesterSystem::kNestedJobs);
            else
                EXPECT_EQ(sample.Publishes, 0u);
            systemPublishes += sample.Publishes;
            if (expectedForked[s])
            {
                // A forked body runs on a worker, or on the caller, which
                // runs its own fork's jobs while it waits.
                EXPECT_NE(sample.PublishNs, 0u);
                EXPECT_LE(wave.BeginNs, sample.PublishNs);
                EXPECT_LE(sample.PublishNs, sample.BeginNs);
                EXPECT_TRUE(sample.Worker < known.Pool.GetWorkerCount() ||
                            sample.Worker == SystemWaveTrace::kCallerThread)
                    << sample.Worker;
            }
            else
            {
                EXPECT_EQ(sample.PublishNs, 0u);
                EXPECT_EQ(sample.Worker, SystemWaveTrace::kCallerThread);
            }
        }
        // Every pool task published during the frame is attributed: the
        // publish loops' and the system bodies'.
        EXPECT_EQ(frame.PublishedAtEnd - frame.PublishedAtBegin, frame.WaveForkPublishes + systemPublishes);
    }
}

TEST(SystemWaveTraceTest, RecordsNothingWhileDisabledAndClearsWhenEnabledAgain)
{
    KnownPlan known;
    SystemWaveTrace& trace = known.Manager.GetWaveTrace();
    known.Run(3);
    EXPECT_FALSE(trace.IsEnabled());
    EXPECT_EQ(trace.GetFramesRecorded(), 0u);
    EXPECT_TRUE(known.Frames().empty());

    trace.SetEnabled(true);
    known.Run(4);
    trace.SetEnabled(false);
    known.Run(3);
    // Disabling keeps what was recorded and records nothing more.
    EXPECT_EQ(trace.GetFramesRecorded(), 4u);
    EXPECT_EQ(known.Frames().size(), 4u);

    trace.SetEnabled(true);
    EXPECT_EQ(trace.GetFramesRecorded(), 0u);
    known.Run(2);
    const std::vector<SystemWaveTrace::Frame> frames = known.Frames();
    ASSERT_EQ(frames.size(), 2u);
    EXPECT_EQ(frames[0].Index, 0u);
}

TEST(SystemWaveTraceTest, ChangingTheSystemSetDropsRecordedFrames)
{
    KnownPlan known;
    SystemWaveTrace& trace = known.Manager.GetWaveTrace();
    trace.SetEnabled(true);
    known.Run(3);
    ASSERT_EQ(trace.GetFramesRecorded(), 3u);

    known.Manager.AddSystem<NamedSystem>("Late");
    EXPECT_EQ(trace.GetFramesRecorded(), 0u);
    EXPECT_TRUE(known.Frames().empty());

    // The late system ran as its own trailing wave in the frames after the change.
    known.Run(2);
    const std::vector<SystemWaveTrace::Frame> frames = known.Frames();
    ASSERT_EQ(frames.size(), 2u);
    ASSERT_EQ(frames[1].WaveCount, 4u);
    EXPECT_EQ(known.NameOf(frames[1].Systems[frames[1].SystemCount - 1]), "Late");

    known.Manager.RetireSystem(7);
    EXPECT_EQ(trace.GetFramesRecorded(), 0u);
}

TEST(SystemWaveTraceTest, DisabledSystemsAreNotRecorded)
{
    KnownPlan known;
    known.Manager.SetSystemEnabledByName("B", false);
    known.Manager.GetWaveTrace().SetEnabled(true);
    known.Run(1);
    const std::vector<SystemWaveTrace::Frame> frames = known.Frames();
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(frames[0].SystemCount, 6u);
    EXPECT_EQ(frames[0].Waves[0].Forks, 2u);
    EXPECT_LE(frames[0].WaveForkPublishes, 4u);
}

TEST(SystemWaveTraceTest, WavesPastTheFixedTableAreCountedAsDropped)
{
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    World world(nullptr);
    SystemManager manager(&pool);
    constexpr size_t kWaves = SystemWaveTrace::kMaxWavesPerFrame + 6;
    SystemExecutionPlan plan;
    for (size_t i = 0; i < kWaves; ++i)
    {
        manager.AddSystem<NamedSystem>("Single");
        plan.Waves.push_back({{i}});
    }
    manager.SetExecutionPlan(std::move(plan));
    manager.GetWaveTrace().SetEnabled(true);
    manager.Update(world, 0.016f);

    std::vector<SystemWaveTrace::Frame> frames;
    manager.GetWaveTrace().CopyFrames(frames, 1);
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(frames[0].WaveCount, SystemWaveTrace::kMaxWavesPerFrame);
    EXPECT_EQ(frames[0].DroppedWaves, 6u);
    EXPECT_EQ(frames[0].SystemCount, SystemWaveTrace::kMaxWavesPerFrame);
}

TEST(SystemWaveTraceTest, TheRingKeepsTheNewestFrames)
{
    KnownPlan known;
    known.Manager.GetWaveTrace().SetEnabled(true);
    constexpr int kRun = static_cast<int>(SystemWaveTrace::kFrameCapacity) + 10;
    known.Run(kRun);
    const std::vector<SystemWaveTrace::Frame> frames = known.Frames();
    ASSERT_EQ(frames.size(), SystemWaveTrace::kFrameCapacity);
    EXPECT_EQ(frames.front().Index, 10u);
    EXPECT_EQ(frames.back().Index, static_cast<uint64>(kRun - 1));
    // A slot reused after the ring wraps starts from a clean sample, so a
    // wrapped frame's counts are its own.
    EXPECT_EQ(known.NameOf(frames.back().Systems[2]), "Nester");
    EXPECT_LE(frames.back().Systems[2].Publishes, NesterSystem::kNestedJobs);
}

TEST(SystemWaveTraceTest, TracedFramesStillFeedPerformanceTracking)
{
    KnownPlan known;
    known.Manager.SetPerformanceTracking(true);
    known.Manager.GetWaveTrace().SetEnabled(true);
    known.Run(kFrames);
    const auto& performance = known.Manager.GetPerformanceData();
    ASSERT_EQ(performance.size(), 7u);
    for (const auto& system : performance)
        EXPECT_EQ(system.UpdateCount, static_cast<uint32>(kFrames)) << system.Name;
}
