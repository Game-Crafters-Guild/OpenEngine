// Each ECS system's update has a CPU profiler row named after the system: the scheduler (ECS::SystemManager)
// runs every update through its update runner, and the engine's runner (Profiling::RunSystemInCpuProfileScope)
// opens the scope. This executable is its own image, like the boundary tests beside it, so a row seen here
// was recorded into the Engine.dll profiler that the debug server and the CPU Profiler panel read.

#include <gtest/gtest.h>

#include "Core/CpuProfiler.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{

using namespace GameEngine;
using Profiling::CpuProfiler;
using FlatSamples = std::vector<std::pair<std::string_view, CpuProfiler::Sample>>;

bool FindRow(const FlatSamples& flat, std::string_view name, CpuProfiler::Sample& out)
{
    const auto it = std::find_if(flat.begin(), flat.end(), [name](const auto& row) { return row.first == name; });
    if (it == flat.end())
        return false;
    out = it->second;
    return true;
}

// Closes the frame the systems ran in and returns its flat rows, as get_cpu_profiler reads them.
FlatSamples CloseFrame()
{
    CpuProfiler::Get().BeginFrame();
    FlatSamples flat;
    CpuProfiler::Get().CopyFrameSamples(flat);
    return flat;
}

class NamedSystem : public ECS::ISystem
{
  public:
    explicit NamedSystem(const char* name) : m_Name(name) {}
    void Update(ECS::World&, float32) override {}
    const char* GetName() const override { return m_Name; }

  private:
    const char* m_Name;
};

class PlayOnlySystem : public NamedSystem
{
  public:
    static constexpr ECS::SystemRunsIn RunsIn = ECS::SystemRunsIn::PlayOnly;
    using NamedSystem::NamedSystem;
};

class SimulationSystem : public NamedSystem
{
  public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    using NamedSystem::NamedSystem;
};

// A frame of two steps of the simulation clock's default fixed step (1/60 s).
constexpr float32 kTwoStepFrameSeconds = 2.0f / 60.0f;

// Two of these in one wave hold each other until both run, so they run at the same time on two threads.
class OverlappingSystem : public ECS::ISystem
{
  public:
    static constexpr auto kHold = std::chrono::milliseconds(20);
    static constexpr auto kMeetTimeout = std::chrono::seconds(10);

    explicit OverlappingSystem(std::atomic<int>& arrived, const char* name = "OverlappingSystem")
        : m_Arrived(arrived)
        , m_Name(name)
    {
    }
    void Update(ECS::World&, float32) override
    {
        m_Arrived.fetch_add(1, std::memory_order_acq_rel);
        const auto deadline = std::chrono::steady_clock::now() + kMeetTimeout;
        while (m_Arrived.load(std::memory_order_acquire) < 2 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        std::this_thread::sleep_for(kHold);
    }
    const char* GetName() const override { return m_Name; }

  private:
    std::atomic<int>& m_Arrived;
    const char* m_Name;
};

// Gives the name that the test owns, as a scheduled system gives the name that it owns.
class OwnedNameSystem : public ECS::ISystem
{
  public:
    explicit OwnedNameSystem(const std::string& name) : m_Name(name) {}
    void Update(ECS::World&, float32) override {}
    const char* GetName() const override { return m_Name.c_str(); }

  private:
    const std::string& m_Name;
};

// One wave of the given slots, run on the job pool when the manager has one.
void SetOneWave(ECS::SystemManager& manager, std::vector<size_t> slots)
{
    ECS::SystemExecutionPlan plan;
    plan.Waves.push_back({std::move(slots)});
    manager.SetExecutionPlan(std::move(plan));
}

class SystemCpuProfileScopeFixture : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        CpuProfiler& profiler = CpuProfiler::Get();
        profiler.SetEnabled(true);
        profiler.ClearFrameHistory();
        // The first frame boundary anchors the main thread; the second leaves no row of an earlier test readable.
        profiler.BeginFrame();
        profiler.BeginFrame();
    }

    void TearDown() override
    {
        CpuProfiler& profiler = CpuProfiler::Get();
        profiler.SetEnabled(false);
        profiler.ClearFrameHistory();
    }

    ECS::World m_World{nullptr};
};

TEST_F(SystemCpuProfileScopeFixture, AnEditModeFrameHasARowForEachSystemThatRan)
{
    ECS::SystemManager manager;
    manager.SetUpdateRunner(&Profiling::RunSystemInCpuProfileScope);
    manager.SetRunPlayOnlySystems(false);
    manager.AddSystem<NamedSystem>("EditModeTool");
    manager.AddSystem<PlayOnlySystem>("GameplayRule");
    SetOneWave(manager, {0, 1});

    manager.Update(m_World, 0.016f);
    const FlatSamples flat = CloseFrame();

    CpuProfiler::Sample tool{};
    ASSERT_TRUE(FindRow(flat, "EditModeTool", tool)) << "the system that ran in edit mode has no row";
    EXPECT_EQ(tool.count, 1u);
    EXPECT_EQ(tool.offMainCount, 0u) << "a manager with no job pool runs its systems on the calling thread";
    CpuProfiler::Sample skipped{};
    EXPECT_FALSE(FindRow(flat, "GameplayRule", skipped)) << "a Play-only system that edit mode skips has a row";

    std::vector<CpuProfiler::TreeRow> tree;
    CpuProfiler::Get().CopyFrameTree(tree);
    EXPECT_TRUE(std::any_of(tree.begin(), tree.end(), [](const auto& row) { return row.name == "EditModeTool"; }))
        << "a system that ran on the main thread is missing from the call tree that the panel shows";
}

TEST_F(SystemCpuProfileScopeFixture, APlayModeFrameHasARowForAPlayOnlySystem)
{
    ECS::SystemManager manager;
    manager.SetUpdateRunner(&Profiling::RunSystemInCpuProfileScope);
    manager.SetRunPlayOnlySystems(true);
    manager.AddSystem<PlayOnlySystem>("GameplayRule");
    SetOneWave(manager, {0});

    manager.Update(m_World, 0.016f);
    const FlatSamples flat = CloseFrame();

    CpuProfiler::Sample rule{};
    ASSERT_TRUE(FindRow(flat, "GameplayRule", rule)) << "the Play-only system has no row in a play frame";
    EXPECT_EQ(rule.count, 1u);
}

TEST_F(SystemCpuProfileScopeFixture, ASystemNameThatRunsOnTwoThreadsAtOnceHasOneRowWithTheSumOfBoth)
{
    JobSystem::WorkStealingThreadPool pool(2);
    ECS::SystemManager manager(&pool);
    manager.SetUpdateRunner(&Profiling::RunSystemInCpuProfileScope);
    std::atomic<int> arrived{0};
    manager.AddSystem<OverlappingSystem>(arrived);
    manager.AddSystem<OverlappingSystem>(arrived);
    SetOneWave(manager, {0, 1});

    const auto start = std::chrono::steady_clock::now();
    manager.Update(m_World, 0.016f);
    const double wallMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    const FlatSamples flat = CloseFrame();

    ASSERT_EQ(arrived.load(), 2);
    CpuProfiler::Sample row{};
    ASSERT_TRUE(FindRow(flat, "OverlappingSystem", row));
    EXPECT_EQ(row.count, 2u) << "the two updates are not one row";
    EXPECT_GE(row.offMainCount, 1u) << "two updates at the same time ran on one thread, or the worker's went unmarked";
    const double holdMs = std::chrono::duration<double, std::milli>(OverlappingSystem::kHold).count();
    EXPECT_GE(row.totalMs, 2.0 * holdMs) << "the row is not the sum of the two updates";
    EXPECT_GT(row.totalMs, wallMs) << "the row holds the wave's wall time, not the time of each update";
}

// The call tree is the main thread's, but a system that ran on a job worker still has a row in it: under
// ECS.Systems, marked as a worker row, with the time of the flat sample. The parent's self time does not
// subtract it, because the worker ran beside the main thread.
TEST_F(SystemCpuProfileScopeFixture, ASystemThatRanOnAJobWorkerIsAWorkerRowUnderTheSystemsRow)
{
    JobSystem::WorkStealingThreadPool pool(2);
    ECS::SystemManager manager(&pool);
    manager.SetUpdateRunner(&Profiling::RunSystemInCpuProfileScope);
    std::atomic<int> arrived{0};
    manager.AddSystem<OverlappingSystem>(arrived, "FirstOfTheWave");
    manager.AddSystem<OverlappingSystem>(arrived, "SecondOfTheWave");
    SetOneWave(manager, {0, 1});

    {
        const Profiling::ScopedCpuProfile systemsScope(Profiling::kEcsSystemsScopeName);
        manager.Update(m_World, 0.016f);
    }
    const FlatSamples flat = CloseFrame();
    std::vector<CpuProfiler::TreeRow> tree;
    CpuProfiler::Get().CopyFrameTree(tree);

    ASSERT_EQ(arrived.load(), 2);
    const auto systemsRow = std::find_if(tree.begin(), tree.end(),
                                         [](const auto& row) { return row.name == Profiling::kEcsSystemsScopeName; });
    ASSERT_NE(systemsRow, tree.end()) << "the frame has no ECS.Systems row";
    double mainChildrenMs = 0.0;
    int workerRows = 0;
    for (auto row = systemsRow + 1; row != tree.end() && row->depth > systemsRow->depth; ++row)
    {
        ASSERT_EQ(row->depth, systemsRow->depth + 1) << row->name << " is not a child of ECS.Systems";
        if (!row->onWorker)
        {
            mainChildrenMs += row->totalMs;
            continue;
        }
        ++workerRows;
        CpuProfiler::Sample sample{};
        ASSERT_TRUE(FindRow(flat, row->name, sample)) << row->name;
        EXPECT_EQ(row->callCount, sample.offMainCount) << row->name << ": the worker row does not count its runs";
        EXPECT_DOUBLE_EQ(row->totalMs, sample.totalMs) << row->name << ": the worker row is not the flat sum";
    }
    EXPECT_GE(workerRows, 1) << "two systems ran at once, so at least one ran on a worker and has no worker row";
    EXPECT_NEAR(systemsRow->selfMs, systemsRow->totalMs - mainChildrenMs, 1e-9)
        << "ECS.Systems' self time subtracts a worker row";

    const std::vector<CpuProfiler::FrameHistoryEntry> history = CpuProfiler::Get().SnapshotReading().frames;
    ASSERT_FALSE(history.empty());
    const std::vector<CpuProfiler::TreeRow>& paused = history.back().rows;
    EXPECT_EQ(std::count_if(paused.begin(), paused.end(), [](const auto& row) { return row.onWorker; }), workerRows)
        << "a paused panel reads the history, which lacks the worker rows of the frame";
}

// The wave trace times each traced system on a path of its own; that path also runs the system in its scope.
TEST_F(SystemCpuProfileScopeFixture, ASystemThatTheWaveTraceTimesHasARow)
{
    ECS::SystemManager manager;
    manager.SetUpdateRunner(&Profiling::RunSystemInCpuProfileScope);
    manager.AddSystem<NamedSystem>("TracedSystem");
    SetOneWave(manager, {0});
    manager.GetWaveTrace().SetEnabled(true);

    manager.Update(m_World, 0.016f);
    const FlatSamples flat = CloseFrame();

    CpuProfiler::Sample row{};
    ASSERT_TRUE(FindRow(flat, "TracedSystem", row)) << "a system that the wave trace timed has no row";
    EXPECT_EQ(row.count, 1u);
}

// A Simulation system runs once for each clock step of the frame: one row, with one call for each step.
TEST_F(SystemCpuProfileScopeFixture, ASimulationSystemHasOneRowWithOneCallForEachStepOfTheFrame)
{
    ECS::SystemManager manager;
    manager.SetUpdateRunner(&Profiling::RunSystemInCpuProfileScope);
    manager.AddSystem<SimulationSystem>("SteppedRule");
    ECS::SystemExecutionPlan plan;
    plan.Waves.push_back({{0}, ECS::SystemCadence::Simulation});
    manager.SetExecutionPlan(std::move(plan));

    manager.Update(m_World, kTwoStepFrameSeconds);
    const FlatSamples flat = CloseFrame();

    ASSERT_EQ(m_World.GetSimulationClock().GetStepsThisFrame(), 2u) << "the frame did not take two steps";
    CpuProfiler::Sample row{};
    ASSERT_TRUE(FindRow(flat, "SteppedRule", row));
    EXPECT_EQ(row.count, 2u) << "the row does not have one call for each step";
    std::vector<CpuProfiler::TreeRow> tree;
    CpuProfiler::Get().CopyFrameTree(tree);
    EXPECT_EQ(std::count_if(tree.begin(), tree.end(), [](const auto& treeRow) { return treeRow.name == "SteppedRule"; }),
              1)
        << "the steps of one frame are more than one row";
}

TEST_F(SystemCpuProfileScopeFixture, ARowKeepsTheSystemsNameAfterTheSystemsOwnNameChanges)
{
    std::string ownedName = "MoverSystem";
    ECS::SystemManager manager;
    manager.SetUpdateRunner(&Profiling::RunSystemInCpuProfileScope);
    manager.AddSystem<OwnedNameSystem>(ownedName);
    SetOneWave(manager, {0});

    manager.Update(m_World, 0.016f);
    // A module reload frees a scheduled system's name while the profiler still holds the frame it ran in.
    ownedName.assign("XXXXXXXXXXX");
    const FlatSamples first = CloseFrame();
    manager.Update(m_World, 0.016f);
    const FlatSamples second = CloseFrame();

    for (const FlatSamples* frame : {&first, &second})
    {
        CpuProfiler::Sample row{};
        ASSERT_TRUE(FindRow(*frame, "MoverSystem", row)) << "the row lost the name the system had when it was added";
        EXPECT_EQ(row.count, 1u);
    }
}

// Not a gate: run it by name with --gtest_also_run_disabled_tests. The cost of one system update through the
// runner against a direct update: profiler off (each frame of a session that does not read the profiler) and
// profiler on. Only a Release build gives numbers to compare; a DebugFast build gives an upper bound.
TEST_F(SystemCpuProfileScopeFixture, DISABLED_CostOfTheScopeForEachSystemUpdate)
{
    constexpr size_t kSystems = 64;
    constexpr int kFrames = 20000;
    struct Arm
    {
        const char* Name;
        bool Runner;
        bool Collecting;
    };
    constexpr Arm kArms[] = {{"direct", false, false}, {"runner, profiler off", true, false},
                             {"runner, profiler on", true, true}};
    double directNs = 0.0;
    for (const Arm& arm : kArms)
    {
        ECS::SystemManager manager;
        if (arm.Runner)
            manager.SetUpdateRunner(&Profiling::RunSystemInCpuProfileScope);
        std::vector<size_t> slots;
        for (size_t slot = 0; slot < kSystems; ++slot)
        {
            manager.AddSystem<NamedSystem>("CostProbe");
            slots.push_back(slot);
        }
        // One system for each wave: each runs inline on this thread, as a wave of one does in the engine.
        ECS::SystemExecutionPlan plan;
        for (size_t slot : slots)
            plan.Waves.push_back({{slot}});
        manager.SetExecutionPlan(std::move(plan));
        CpuProfiler::Get().SetEnabled(arm.Collecting);

        // Only the updates are timed: the frame boundary's own cost does not grow with the count of systems.
        std::chrono::steady_clock::duration updates{};
        for (int frame = 0; frame < kFrames; ++frame)
        {
            const auto start = std::chrono::steady_clock::now();
            manager.Update(m_World, 0.016f);
            updates += std::chrono::steady_clock::now() - start;
            CpuProfiler::Get().BeginFrame();
        }
        const double totalNs = std::chrono::duration<double, std::nano>(updates).count();
        const double perUpdateNs = totalNs / (static_cast<double>(kFrames) * kSystems);
        if (!arm.Runner)
            directNs = perUpdateNs;
        std::printf("[SystemCpuScopeCost] %-22s %8.1f ns per system update, %+8.1f ns against direct\n", arm.Name,
                    perUpdateNs, perUpdateNs - directNs);
    }
}

} // namespace
