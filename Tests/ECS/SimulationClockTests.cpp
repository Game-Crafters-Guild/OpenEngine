// The world's SimulationClock turns frame deltas into whole fixed steps, and
// SystemManager runs a Simulation system once per step and a Frame system once
// per frame with the delta of its SystemTime.

#include <gtest/gtest.h>

#include "ECS/ECSTemplates.h"
#include "ECS/SimulationClock.h"
#include "ECS/SystemScheduling.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "LogCapture.h"
#include "TestComponents.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::ECS;

namespace
{
constexpr float64 kStep = SimulationClock::kDefaultFixedDeltaSeconds;

struct RunRecord
{
    std::string Id;
    float32 DeltaTime = 0.0f;
    uint64 Tick = 0;
    // For a step hook: the entities with Temporary when it ran.
    size_t Temporaries = 0;
};

class FrameRecordingSystem : public ISystem
{
public:
    FrameRecordingSystem(std::vector<RunRecord>* log, const char* id) : m_Log(log), m_Id(id) {}
    void Update(World& world, float32 deltaTime) override
    {
        m_Log->push_back({m_Id, deltaTime, world.GetSimulationClock().GetTick()});
    }
    const char* GetName() const override { return m_Id.c_str(); }

private:
    std::vector<RunRecord>* m_Log;
    std::string m_Id;
};

class SimulationRecordingSystem : public FrameRecordingSystem
{
public:
    static constexpr SystemCadence Cadence = SystemCadence::Simulation;
    using FrameRecordingSystem::FrameRecordingSystem;
};

class RealRecordingSystem : public FrameRecordingSystem
{
public:
    static constexpr SystemTime Time = SystemTime::Real;
    using FrameRecordingSystem::FrameRecordingSystem;
};

int64_t Count(const std::vector<RunRecord>& log, const std::string& id)
{
    return std::count_if(log.begin(), log.end(), [&id](const RunRecord& record) { return record.Id == id; });
}

size_t FirstIndexOf(const std::vector<RunRecord>& log, const std::string& id)
{
    for (size_t i = 0; i < log.size(); ++i)
        if (log[i].Id == id)
            return i;
    return log.size();
}

size_t LastIndexOf(const std::vector<RunRecord>& log, const std::string& id)
{
    for (size_t i = log.size(); i > 0; --i)
        if (log[i - 1].Id == id)
            return i - 1;
    return log.size();
}

// Counts its visits to each entity with Temporary and asks to destroy the entity.
class DestroyTemporarySystem : public ISystem
{
public:
    static constexpr SystemCadence Cadence = SystemCadence::Simulation;
    explicit DestroyTemporarySystem(int* visits) : m_Visits(visits) {}
    void Update(World& world, float32) override
    {
        world.Query<Read<test::Temporary>>().Each([this, &world](EntityHandle entity, const test::Temporary&) {
            ++*m_Visits;
            world.DestroyEntity(entity);
        });
    }
    const char* GetName() const override { return "DestroyTemporary"; }

private:
    int* m_Visits;
};

// Counts its visits to each entity with Temporary and asks to remove the Temporary.
class RemoveTemporarySystem : public ISystem
{
public:
    static constexpr SystemCadence Cadence = SystemCadence::Simulation;
    explicit RemoveTemporarySystem(int* visits) : m_Visits(visits) {}
    void Update(World& world, float32) override
    {
        world.Query<Read<test::Temporary>>().Each([this, &world](EntityHandle entity, const test::Temporary&) {
            ++*m_Visits;
            world.RemoveComponent<test::Temporary>(entity);
        });
    }
    const char* GetName() const override { return "RemoveTemporary"; }

private:
    int* m_Visits;
};

// Records how many entities with Temporary each step sees, then spawns one more.
class SpawnTemporarySystem : public ISystem
{
public:
    static constexpr SystemCadence Cadence = SystemCadence::Simulation;
    explicit SpawnTemporarySystem(std::vector<size_t>* seen) : m_Seen(seen) {}
    void Update(World& world, float32) override
    {
        m_Seen->push_back(world.Query<Read<test::Temporary>>().Count());
        world.AddComponent(world.CreateEntity(), test::Temporary{});
    }
    const char* GetName() const override { return "SpawnTemporary"; }

private:
    std::vector<size_t>* m_Seen;
};

// Records how many entities with Temporary each step sees.
class CountTemporarySystem : public ISystem
{
public:
    static constexpr SystemCadence Cadence = SystemCadence::Simulation;
    explicit CountTemporarySystem(std::vector<size_t>* seen) : m_Seen(seen) {}
    void Update(World& world, float32) override { m_Seen->push_back(world.Query<Read<test::Temporary>>().Count()); }
    const char* GetName() const override { return "CountTemporary"; }

private:
    std::vector<size_t>* m_Seen;
};

// A Frame system that asks to destroy each entity with Temporary.
class FrameDestroyTemporarySystem : public ISystem
{
public:
    void Update(World& world, float32) override
    {
        world.Query<Read<test::Temporary>>().Each(
            [&world](EntityHandle entity, const test::Temporary&) { world.DestroyEntity(entity); });
    }
    const char* GetName() const override { return "FrameDestroyTemporary"; }
};

// Adds the Simulation system T to `manager`: through a plan, or on the flat path with no plan.
template <typename T, typename Arg>
void AddSimulationSystem(SystemManager& manager, bool planned, Arg arg)
{
    if (!planned)
    {
        manager.AddSystem<T>(arg);
        return;
    }
    SystemScheduleBuilder builder;
    builder.Add<T>("Step", SystemPhase::Early, 0, {}, arg);
    builder.BuildAndRegisterWithWaves(manager);
}

constexpr float32 kThreeStepFrame = 3.0f / 60.0f;
} // namespace

TEST(SimulationClock, StepsAreTheWholeStepsTheFrameDeltasHold)
{
    SimulationClock clock;
    clock.Advance(kStep);
    EXPECT_EQ(clock.GetStepsThisFrame(), 1u);
    clock.Advance(kStep * 0.5);
    EXPECT_EQ(clock.GetStepsThisFrame(), 0u);
    EXPECT_NEAR(clock.GetAlpha(), 0.5f, 1.0e-6f);
    clock.Advance(kStep * 0.5);
    EXPECT_EQ(clock.GetStepsThisFrame(), 1u);
    EXPECT_NEAR(clock.GetAlpha(), 0.0f, 1.0e-6f);
    clock.Advance(kStep * 2.5);
    EXPECT_EQ(clock.GetStepsThisFrame(), 2u);
    EXPECT_NEAR(clock.GetAlpha(), 0.5f, 1.0e-6f);
}

TEST(SimulationClock, FloatFrameDeltaJustUnderWholeStepsRunsTheWholeSteps)
{
    // A scene stores the step as the float 1.0f / 60.0f. Three such steps are a
    // little more than the float frame delta 3.0f / 60.0f.
    SimulationClock clock;
    clock.SetFixedDeltaSeconds(1.0f / 60.0f);
    clock.Advance(static_cast<float64>(3.0f / 60.0f));
    EXPECT_EQ(clock.GetStepsThisFrame(), 3u);
    EXPECT_EQ(clock.GetAlpha(), 0.0f);
}

TEST(SimulationClock, LongFrameAddsAtMostAQuarterSecond)
{
    SimulationClock clock;
    clock.SetMaxStepsPerFrame(100);
    clock.Advance(1.0);
    EXPECT_EQ(clock.GetStepsThisFrame(), 15u); // 0.25 s at 60 steps per second
}

TEST(SimulationClock, HitchRunsAtMostTheStepCapAndLeavesNoBacklog)
{
    SimulationClock clock;
    clock.Advance(SimulationClock::kMaxFrameDeltaSeconds);
    std::vector<uint32> steps{clock.GetStepsThisFrame()};
    for (int frame = 0; frame < 3; ++frame)
    {
        clock.Advance(kStep);
        steps.push_back(clock.GetStepsThisFrame());
    }
    EXPECT_EQ(steps, (std::vector<uint32>{4u, 1u, 1u, 1u}));
}

TEST(SimulationClock, SustainedSlowFramesKeepNoBacklog)
{
    SimulationClock clock;
    for (int frame = 0; frame < 600; ++frame) // 60 s at 10 fps
        clock.Advance(0.1);
    for (int frame = 0; frame < 10; ++frame)
    {
        clock.Advance(kStep);
        EXPECT_EQ(clock.GetStepsThisFrame(), 1u) << "frame " << frame << " at 60 fps";
    }
}

TEST(SimulationClock, StoppedClockAfterAHitchRunsNoStep)
{
    SimulationClock clock;
    clock.Advance(SimulationClock::kMaxFrameDeltaSeconds);
    clock.SetTimeScale(0.0);
    clock.Advance(kStep);
    EXPECT_EQ(clock.GetStepsThisFrame(), 0u);
}

TEST(SimulationClock, BeginStepCountsTheTickAndTheStepInFrame)
{
    SimulationClock clock;
    clock.Advance(kStep * 2.0);
    EXPECT_EQ(clock.GetStepInFrame(), 0u);
    ASSERT_TRUE(clock.BeginStep());
    EXPECT_EQ(clock.GetStepInFrame(), 1u);
    EXPECT_EQ(clock.GetTick(), 1u);
    ASSERT_TRUE(clock.BeginStep());
    EXPECT_EQ(clock.GetStepInFrame(), 2u);
    EXPECT_EQ(clock.GetTick(), 2u);
    EXPECT_FALSE(clock.BeginStep());
    EXPECT_EQ(clock.GetTick(), 2u);
}

TEST(SimulationClock, RestoreSetsTheTickAndEndsTheStepsOfTheFrame)
{
    SimulationClock clock;
    clock.Advance(kStep * 2.0);
    ASSERT_TRUE(clock.BeginStep());
    clock.Restore(5000);
    EXPECT_EQ(clock.GetTick(), 5000u);
    EXPECT_FALSE(clock.BeginStep());
    clock.Advance(kStep);
    ASSERT_TRUE(clock.BeginStep());
    EXPECT_EQ(clock.GetTick(), 5001u);
}

TEST(SimulationClock, TimeScaleZeroRunsNoStepAndKeepsTheAlpha)
{
    SimulationClock clock;
    clock.Advance(kStep * 1.5);
    clock.SetTimeScale(0.0);
    clock.Advance(kStep * 3.0);
    EXPECT_EQ(clock.GetStepsThisFrame(), 0u);
    EXPECT_NEAR(clock.GetAlpha(), 0.5f, 1.0e-6f);
    clock.SetTimeScale(1.0);
    clock.Advance(kStep * 0.5);
    EXPECT_EQ(clock.GetStepsThisFrame(), 1u);
}

TEST(SimulationClock, TimeScaleMultipliesTheFrameDelta)
{
    SimulationClock clock;
    clock.SetTimeScale(2.0);
    clock.Advance(kStep);
    EXPECT_EQ(clock.GetStepsThisFrame(), 2u);
}

TEST(SimulationClock, InfiniteOrNaNScaleOrStepIsRefusedAndTheClockStepsOn)
{
    SimulationClock clock;
    for (const float64 value : {std::numeric_limits<float64>::infinity(), std::numeric_limits<float64>::quiet_NaN()})
    {
        EXPECT_FALSE(clock.SetTimeScale(value)) << value;
        EXPECT_EQ(clock.GetTimeScale(), 1.0) << value;
        EXPECT_FALSE(clock.SetFixedDeltaSeconds(value)) << value;
        EXPECT_EQ(clock.GetFixedDeltaSeconds(), kStep) << value;
    }
    clock.Advance(kStep * 2.5);
    EXPECT_EQ(clock.GetStepsThisFrame(), 2u);
    EXPECT_NEAR(clock.GetAlpha(), 0.5f, 1.0e-6f);
    clock.Advance(kStep * 0.5);
    EXPECT_EQ(clock.GetStepsThisFrame(), 1u);
}

TEST(SimulationClock, PausedClockRunsNoStepAndKeepsTheTickTheAlphaAndTheTimeScale)
{
    SimulationClock clock;
    clock.SetTimeScale(2.0);
    clock.Advance(kStep * 0.75);
    ASSERT_TRUE(clock.BeginStep());
    ASSERT_FALSE(clock.BeginStep());
    clock.Pause(SimulationClock::PauseSource::Game);
    EXPECT_TRUE(clock.IsPaused());
    EXPECT_EQ(clock.GetTimeScale(), 2.0);
    clock.Advance(kStep * 3.0);
    EXPECT_EQ(clock.GetStepsThisFrame(), 0u);
    EXPECT_FALSE(clock.BeginStep());
    EXPECT_EQ(clock.GetTick(), 1u);
    EXPECT_NEAR(clock.GetAlpha(), 0.5f, 1.0e-6f);
}

TEST(SimulationClock, ResumedClockRunsAtTheTimeScaleFromBeforeThePause)
{
    SimulationClock clock;
    clock.SetTimeScale(2.0);
    clock.Pause(SimulationClock::PauseSource::Game);
    clock.Advance(kStep);
    EXPECT_EQ(clock.GetStepsThisFrame(), 0u);
    clock.Resume(SimulationClock::PauseSource::Game);
    EXPECT_FALSE(clock.IsPaused());
    clock.Advance(kStep);
    EXPECT_EQ(clock.GetStepsThisFrame(), 2u);

    // The pause is not counted: one Resume ends it after two Pause calls.
    clock.Pause(SimulationClock::PauseSource::Game);
    clock.Pause(SimulationClock::PauseSource::Game);
    clock.Resume(SimulationClock::PauseSource::Game);
    EXPECT_FALSE(clock.IsPaused());
}

// The game and the editor pause the clock each with its own request: one cannot resume the other's.
TEST(SimulationClock, ClockStaysPausedUntilEverySourceResumes)
{
    for (const auto [first, second] : {std::pair{SimulationClock::PauseSource::Game, SimulationClock::PauseSource::Editor},
                                       std::pair{SimulationClock::PauseSource::Editor, SimulationClock::PauseSource::Game}})
    {
        SimulationClock clock;
        clock.Pause(first);
        clock.Pause(second);
        clock.Resume(first);
        EXPECT_TRUE(clock.IsPaused());
        clock.Advance(kStep);
        EXPECT_EQ(clock.GetStepsThisFrame(), 0u);
        clock.Resume(second);
        EXPECT_FALSE(clock.IsPaused());
        clock.Advance(kStep);
        EXPECT_EQ(clock.GetStepsThisFrame(), 1u);
    }
}

TEST(SimulationClock, SameFrameDeltasGiveTheSameTicks)
{
    const std::vector<float64> deltas{0.016, 0.0331, 0.0072, 0.3, 0.0, 0.0169, 0.05, 0.001};
    SimulationClock a;
    SimulationClock b;
    for (const float64 delta : deltas)
    {
        a.Advance(delta);
        b.Advance(delta);
        while (a.BeginStep())
            ASSERT_TRUE(b.BeginStep());
        EXPECT_FALSE(b.BeginStep());
        EXPECT_EQ(a.GetTick(), b.GetTick());
        EXPECT_EQ(a.GetAlpha(), b.GetAlpha());
    }
    EXPECT_GT(a.GetTick(), 0u);
}

// The simulation block runs once per clock step with the fixed delta, between
// the Frame system it depends on and the Frame system that depends on it.
TEST(SimulationCadence, PlannedSimulationSystemRunsOncePerStep)
{
    World world(nullptr);
    SystemManager manager; // no job system: waves run inline, so the order is observable
    std::vector<RunRecord> log;
    SystemScheduleBuilder builder;
    builder.Add<FrameRecordingSystem>("Input", SystemPhase::Early, 0, {}, &log, "Input");
    builder.Add<SimulationRecordingSystem>("Step", SystemPhase::Early, 0, {"Input"}, &log, "Step");
    builder.Add<FrameRecordingSystem>("Writeback", SystemPhase::Early, 0, {"Step"}, &log, "Writeback");
    builder.BuildAndRegisterWithWaves(manager);

    manager.Update(world, 3.0f / 60.0f);
    EXPECT_EQ(Count(log, "Step"), 3);
    EXPECT_EQ(Count(log, "Input"), 1);
    EXPECT_EQ(Count(log, "Writeback"), 1);
    EXPECT_LT(FirstIndexOf(log, "Input"), FirstIndexOf(log, "Step"));
    EXPECT_LT(LastIndexOf(log, "Step"), FirstIndexOf(log, "Writeback"));
    for (const RunRecord& run : log)
        EXPECT_FLOAT_EQ(run.DeltaTime, run.Id == "Step" ? static_cast<float32>(kStep) : 3.0f / 60.0f);

    log.clear();
    manager.Update(world, 1.0f / 120.0f);
    EXPECT_EQ(Count(log, "Step"), 0);
    EXPECT_EQ(Count(log, "Input"), 1);
    EXPECT_EQ(Count(log, "Writeback"), 1);
}

// A Frame system between two Simulation systems splits them into two runs. Each run
// steps the clock's steps of the frame, so the second run sees the same ticks.
TEST(SimulationCadence, SimulationFrameSimulationChainRunsInDependencyOrder)
{
    World world(nullptr);
    SystemManager manager;
    std::vector<RunRecord> log;
    SystemScheduleBuilder builder;
    builder.Add<SimulationRecordingSystem>("Step", SystemPhase::Early, 0, {}, &log, "Step");
    builder.Add<FrameRecordingSystem>("Writeback", SystemPhase::Early, 0, {"Step"}, &log, "Writeback");
    builder.Add<SimulationRecordingSystem>("Think", SystemPhase::Early, 0, {"Writeback"}, &log, "Think");
    builder.BuildAndRegisterWithWaves(manager);

    manager.Update(world, 2.0f / 60.0f);
    ASSERT_EQ(Count(log, "Step"), 2);
    ASSERT_EQ(Count(log, "Writeback"), 1);
    ASSERT_EQ(Count(log, "Think"), 2);
    EXPECT_LT(LastIndexOf(log, "Step"), FirstIndexOf(log, "Writeback"));
    EXPECT_LT(FirstIndexOf(log, "Writeback"), FirstIndexOf(log, "Think"));
    std::vector<uint64> stepTicks;
    std::vector<uint64> thinkTicks;
    for (const RunRecord& run : log)
    {
        if (run.Id == "Step")
            stepTicks.push_back(run.Tick);
        if (run.Id == "Think")
            thinkTicks.push_back(run.Tick);
    }
    EXPECT_EQ(stepTicks, (std::vector<uint64>{1u, 2u}));
    EXPECT_EQ(thinkTicks, stepTicks);
    EXPECT_EQ(world.GetSimulationClock().GetTick(), 2u);
}

// A wave inserted into a built plan, as the bench scene inserts one at the front, runs once per
// frame, and the Simulation waves after it still run once per step.
TEST(SimulationCadence, WaveInsertedIntoAPlanRunsOncePerFrame)
{
    World world(nullptr);
    SystemManager manager;
    std::vector<RunRecord> log;
    manager.AddSystem<SimulationRecordingSystem>(&log, "Step");
    manager.AddSystem<FrameRecordingSystem>(&log, "Writeback");
    manager.AddSystem<FrameRecordingSystem>(&log, "Inserted");
    SystemExecutionPlan plan;
    plan.Waves.push_back({{0}, SystemCadence::Simulation});
    plan.Waves.push_back({{1}});
    SystemExecutionPlan::Wave inserted;
    inserted.SystemIndices.push_back(2);
    plan.Waves.insert(plan.Waves.begin(), inserted);
    manager.SetExecutionPlan(std::move(plan));

    manager.Update(world, 2.0f / 60.0f);
    EXPECT_EQ(Count(log, "Inserted"), 1);
    EXPECT_EQ(Count(log, "Step"), 2);
    EXPECT_EQ(Count(log, "Writeback"), 1);
    EXPECT_EQ(FirstIndexOf(log, "Inserted"), 0u);
}

TEST(SimulationCadence, UnplannedSimulationSystemRunsOncePerStep)
{
    World world(nullptr);
    SystemManager manager;
    std::vector<RunRecord> log;
    manager.AddSystem<SimulationRecordingSystem>(&log, "Step");
    manager.AddSystem<FrameRecordingSystem>(&log, "Frame");

    manager.Update(world, 2.0f / 60.0f);
    EXPECT_EQ(Count(log, "Step"), 2);
    EXPECT_EQ(Count(log, "Frame"), 1);
}

// A destroy that a step asks for takes effect before the next step: the system visits the
// entity once in a frame of 3 steps, and the entity is gone at the end of the frame.
TEST(SimulationCadence, DestroyInAStepTakesEffectBeforeTheNextStep)
{
    for (const bool planned : {true, false})
    {
        SCOPED_TRACE(planned ? "planned" : "flat");
        World world(nullptr);
        SystemManager manager;
        int visits = 0;
        AddSimulationSystem<DestroyTemporarySystem>(manager, planned, &visits);
        const EntityHandle entity = world.CreateHandle(test::Temporary{});

        manager.Update(world, kThreeStepFrame);
        EXPECT_EQ(world.GetSimulationClock().GetStepsThisFrame(), 3u);
        EXPECT_EQ(visits, 1);
        EXPECT_FALSE(world.IsValid(entity));
    }
}

// A component remove that a step asks for takes effect before the next step.
TEST(SimulationCadence, RemoveInAStepTakesEffectBeforeTheNextStep)
{
    for (const bool planned : {true, false})
    {
        SCOPED_TRACE(planned ? "planned" : "flat");
        World world(nullptr);
        SystemManager manager;
        int visits = 0;
        AddSimulationSystem<RemoveTemporarySystem>(manager, planned, &visits);
        const EntityHandle entity = world.CreateHandle(test::Temporary{});

        manager.Update(world, kThreeStepFrame);
        EXPECT_EQ(visits, 1);
        EXPECT_TRUE(world.IsValid(entity));
        EXPECT_FALSE(world.HasComponent<test::Temporary>(entity));
    }
}

// A component add that a step asks for takes effect before the next step: each step sees the
// entities of the steps before it, and the frame ends with one entity per step.
TEST(SimulationCadence, SpawnInAStepIsSeenByTheNextStep)
{
    for (const bool planned : {true, false})
    {
        SCOPED_TRACE(planned ? "planned" : "flat");
        World world(nullptr);
        SystemManager manager;
        std::vector<size_t> seen;
        AddSimulationSystem<SpawnTemporarySystem>(manager, planned, &seen);

        manager.Update(world, kThreeStepFrame);
        EXPECT_EQ(seen, (std::vector<size_t>{0u, 1u, 2u}));
        EXPECT_EQ(world.Query<Read<test::Temporary>>().Count(), 3u);
    }
}

namespace
{
// Step hooks that log each call with the clock's tick and the count of entities with Temporary
// into the log that the hooks' context holds.
void LogHook(World& world, void* context, const char* id)
{
    static_cast<std::vector<RunRecord>*>(context)->push_back(
        {id, 0.0f, world.GetSimulationClock().GetTick(), world.Query<Read<test::Temporary>>().Count()});
}
void LogBeginRun(World& world, void* context) { LogHook(world, context, "BeginRun"); }
void LogBeginStep(World& world, void* context) { LogHook(world, context, "BeginStep"); }
void LogEndStep(World& world, void* context) { LogHook(world, context, "EndStep"); }

std::shared_ptr<std::vector<RunRecord>> InstallLoggingStepHooks(World& world)
{
    auto log = std::make_shared<std::vector<RunRecord>>();
    world.SetStepHooks({log, &LogBeginRun, &LogBeginStep, &LogEndStep});
    return log;
}

std::vector<std::string> IdsOf(const std::vector<RunRecord>& log)
{
    std::vector<std::string> ids;
    for (const RunRecord& record : log)
        ids.push_back(record.Id + "@" + std::to_string(record.Tick));
    return ids;
}
} // namespace

// The step driver calls the world's step hooks around each run and each step: BeginRun before a run
// restarts the frame's ticks, BeginStep and EndStep around each step. A frame with no step calls none.
TEST(SimulationCadence, StepHooksRunAroundEachRunAndEachStep)
{
    World world(nullptr);
    SystemManager manager;
    const auto log = InstallLoggingStepHooks(world);
    SystemScheduleBuilder builder;
    builder.Add<SimulationRecordingSystem>("Step", SystemPhase::Early, 0, {}, log.get(), "Step");
    builder.Add<FrameRecordingSystem>("Writeback", SystemPhase::Early, 0, {"Step"}, log.get(), "Writeback");
    builder.Add<SimulationRecordingSystem>("Think", SystemPhase::Early, 0, {"Writeback"}, log.get(), "Think");
    builder.BuildAndRegisterWithWaves(manager);

    manager.Update(world, 2.0f / 60.0f);
    EXPECT_EQ(IdsOf(*log), (std::vector<std::string>{
                               "BeginRun@0", "BeginStep@1", "Step@1", "EndStep@1", "BeginStep@2", "Step@2",
                               "EndStep@2", "Writeback@2", "BeginRun@2", "BeginStep@1", "Think@1", "EndStep@1",
                               "BeginStep@2", "Think@2", "EndStep@2"}));

    log->clear();
    manager.Update(world, 1.0f / 120.0f);
    EXPECT_EQ(IdsOf(*log), (std::vector<std::string>{"Writeback@2"}));
}

// A Frame system ordered after every Simulation system runs after the frame's last run, also after a
// Simulation system registered after the first build, with no edge of its own to any of them.
TEST(SimulationCadence, RunAfterAllSimulationRunsAfterTheLastRun)
{
    World world(nullptr);
    SystemManager manager;
    std::vector<RunRecord> log;
    SystemScheduleBuilder builder;
    builder.Add<FrameRecordingSystem>("Blend", SystemPhase::Early, 0, {}, &log, "Blend");
    builder.RunAfterAllSimulation("Blend");
    builder.Add<SimulationRecordingSystem>("Step", SystemPhase::Early, 0, {}, &log, "Step");
    builder.Add<FrameRecordingSystem>("Writeback", SystemPhase::Early, 0, {"Step"}, &log, "Writeback");
    builder.Add<SimulationRecordingSystem>("Think", SystemPhase::Early, 0, {"Writeback"}, &log, "Think");
    builder.BuildAndRegisterWithWaves(manager);
    builder.Add<SimulationRecordingSystem>("Late", SystemPhase::Early, 0, {"Think"}, &log, "Late");
    builder.BuildAndRegisterWithWaves(manager);

    manager.Update(world, 2.0f / 60.0f);
    ASSERT_EQ(Count(log, "Blend"), 1);
    EXPECT_EQ(Count(log, "Late"), 2);
    EXPECT_GT(FirstIndexOf(log, "Blend"), LastIndexOf(log, "Think"));
    EXPECT_GT(FirstIndexOf(log, "Blend"), LastIndexOf(log, "Late"));
}

// A Simulation system that depends on a system after the one that runs after every Simulation system would
// close a cycle. That dependency is dropped: the Simulation system runs before it, and every system keeps its
// place in the plan.
TEST(SimulationCadence, ASimulationDependencyOnWhatRunsAfterAllSimulationIsDropped)
{
    World world(nullptr);
    SystemManager manager;
    std::vector<RunRecord> log;
    SystemScheduleBuilder builder;
    builder.Add<SimulationRecordingSystem>("Step", SystemPhase::Early, 0, {}, &log, "Step");
    builder.Add<FrameRecordingSystem>("Blend", SystemPhase::Early, 0, {}, &log, "Blend");
    builder.RunAfterAllSimulation("Blend");
    builder.Add<FrameRecordingSystem>("Late", SystemPhase::Early, 0, {"Blend"}, &log, "Late");
    builder.Add<SimulationRecordingSystem>("AfterLate", SystemPhase::Early, 0, {"Late"}, &log, "AfterLate");
    builder.Add<FrameRecordingSystem>("Extract", SystemPhase::Early, 0, {"Late"}, &log, "Extract");
    builder.Add<SimulationRecordingSystem>("AfterExtract", SystemPhase::Early, 0, {"Extract"}, &log, "AfterExtract");
    builder.BuildAndRegisterWithWaves(manager);

    manager.Update(world, 2.0f / 60.0f);
    ASSERT_EQ(Count(log, "Blend"), 1);
    EXPECT_EQ(Count(log, "AfterLate"), 2);
    EXPECT_EQ(Count(log, "AfterExtract"), 2);
    EXPECT_GT(FirstIndexOf(log, "Blend"), LastIndexOf(log, "AfterLate"));
    EXPECT_GT(FirstIndexOf(log, "Blend"), LastIndexOf(log, "AfterExtract"));
    EXPECT_GT(FirstIndexOf(log, "Late"), FirstIndexOf(log, "Blend"));
    EXPECT_GT(FirstIndexOf(log, "Extract"), FirstIndexOf(log, "Late"));
}

// A world's step hooks have one owner: a second owner's set is refused and the first set stays, and an empty
// set clears them, after which another owner may install its own.
TEST(SimulationCadence, AStepHookSetOverAnotherOwnersHooksIsRefused)
{
    World world(nullptr);
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Error);
    World::StepHooks first;
    first.Context = std::make_shared<std::vector<RunRecord>>();
    first.EndStep = &LogEndStep;
    World::StepHooks second;
    second.Context = std::make_shared<std::vector<RunRecord>>();
    second.BeginStep = &LogBeginStep;
    world.SetStepHooks(first);
    world.SetStepHooks(second);
    Logger::Log::Flush();
    EXPECT_EQ(world.GetStepHooks().Context, first.Context);
    EXPECT_EQ(world.GetStepHooks().EndStep, &LogEndStep);
    EXPECT_EQ(world.GetStepHooks().BeginStep, nullptr);
    EXPECT_EQ(lines.size(), 1u);

    world.SetStepHooks({});
    EXPECT_TRUE(world.GetStepHooks().Context == nullptr);
    world.SetStepHooks(second);
    EXPECT_EQ(world.GetStepHooks().Context, second.Context);
    EXPECT_EQ(world.GetStepHooks().BeginStep, &LogBeginStep);
}

// The Context is the owner's token: a set that has hooks and no Context is refused, so two owners with no
// Context cannot replace each other.
TEST(SimulationCadence, AStepHookSetWithNoContextIsRefused)
{
    World world(nullptr);
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Error);
    World::StepHooks hooks;
    hooks.EndStep = &LogEndStep;
    hooks.Owner = "Recorder";
    EXPECT_FALSE(world.SetStepHooks(hooks));
    EXPECT_TRUE(world.GetStepHooks().IsEmpty());
    Logger::Log::Flush();
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find("'Recorder' gives no Context"), std::string::npos) << lines[0];
}

// EndStep runs after the step's deferred commands apply, on the planned and the flat path.
TEST(SimulationCadence, EndStepHookSeesTheCommandsOfItsStep)
{
    for (const bool planned : {true, false})
    {
        SCOPED_TRACE(planned ? "planned" : "flat");
        World world(nullptr);
        SystemManager manager;
        const auto log = InstallLoggingStepHooks(world);
        std::vector<size_t> seen;
        AddSimulationSystem<SpawnTemporarySystem>(manager, planned, &seen);

        manager.Update(world, kThreeStepFrame);
        std::vector<size_t> temporariesAtEndStep;
        for (const RunRecord& record : *log)
            if (record.Id == "EndStep")
                temporariesAtEndStep.push_back(record.Temporaries);
        EXPECT_EQ(temporariesAtEndStep, (std::vector<size_t>{1u, 2u, 3u}));
        EXPECT_EQ(Count(*log, "BeginRun"), 1);
        EXPECT_EQ(Count(*log, "BeginStep"), 3);
    }
}

// A Frame system after the simulation block keeps the frame boundary: its deferred destroy
// waits for the next flush of the world.
TEST(SimulationCadence, FrameSystemChangeAfterTheStepsWaitsForTheNextFlush)
{
    for (const bool planned : {true, false})
    {
        SCOPED_TRACE(planned ? "planned" : "flat");
        World world(nullptr);
        SystemManager manager;
        std::vector<RunRecord> log;
        if (planned)
        {
            SystemScheduleBuilder builder;
            builder.Add<SimulationRecordingSystem>("Step", SystemPhase::Early, 0, {}, &log, "Step");
            builder.Add<FrameDestroyTemporarySystem>("Destroy", SystemPhase::Early, 0, {"Step"});
            builder.BuildAndRegisterWithWaves(manager);
        }
        else
        {
            manager.AddSystem<SimulationRecordingSystem>(&log, "Step");
            manager.AddSystem<FrameDestroyTemporarySystem>();
        }
        const EntityHandle entity = world.CreateHandle(test::Temporary{});

        manager.Update(world, kThreeStepFrame);
        EXPECT_EQ(Count(log, "Step"), 3);
        EXPECT_TRUE(world.IsValid(entity));

        world.ProcessCommands();
        EXPECT_FALSE(world.IsValid(entity));
    }
}

// A Frame system before the simulation block: its deferred destroy takes effect at the end of
// the first step, so the later steps do not see the entity.
TEST(SimulationCadence, FrameSystemChangeBeforeTheStepsTakesEffectAfterTheFirstStep)
{
    World world(nullptr);
    SystemManager manager;
    std::vector<size_t> seen;
    SystemScheduleBuilder builder;
    builder.Add<FrameDestroyTemporarySystem>("Destroy", SystemPhase::Early, 0, {});
    builder.Add<CountTemporarySystem>("Count", SystemPhase::Early, 0, {"Destroy"}, &seen);
    builder.BuildAndRegisterWithWaves(manager);
    world.CreateHandle(test::Temporary{});

    manager.Update(world, kThreeStepFrame);
    EXPECT_EQ(seen, (std::vector<size_t>{1u, 0u, 0u}));
}

// A Gameplay Frame system gets the clock's frame seconds: 0 while paused, at most a quarter second
// after a hitch. A Real Frame system gets the frame delta.
TEST(SystemTime, GameplaySystemGetsTheClockFrameSecondsAndRealSystemTheFrameDelta)
{
    World world(nullptr);
    SystemManager manager;
    std::vector<RunRecord> log;
    SystemScheduleBuilder builder;
    builder.Add<FrameRecordingSystem>("Gameplay", SystemPhase::Early, 0, {}, &log, "Gameplay");
    builder.Add<RealRecordingSystem>("Real", SystemPhase::Early, 0, {}, &log, "Real");
    builder.BuildAndRegisterWithWaves(manager);

    world.GetSimulationClock().SetTimeScale(0.0);
    manager.Update(world, 0.1f);
    ASSERT_EQ(log.size(), 2u);
    for (const RunRecord& run : log)
        EXPECT_FLOAT_EQ(run.DeltaTime, run.Id == "Gameplay" ? 0.0f : 0.1f) << run.Id << " while paused";

    log.clear();
    world.GetSimulationClock().SetTimeScale(1.0);
    manager.Update(world, 1.0f);
    ASSERT_EQ(log.size(), 2u);
    for (const RunRecord& run : log)
        EXPECT_FLOAT_EQ(run.DeltaTime, run.Id == "Gameplay" ? 0.25f : 1.0f) << run.Id << " after a hitch";

    log.clear();
    world.GetSimulationClock().Pause(SimulationClock::PauseSource::Game);
    manager.Update(world, 0.1f);
    ASSERT_EQ(log.size(), 2u);
    for (const RunRecord& run : log)
        EXPECT_FLOAT_EQ(run.DeltaTime, run.Id == "Gameplay" ? 0.0f : 0.1f) << run.Id << " while the game pauses";
}

TEST(SimulationClock, TheRateIsTheScaleTimesTheDilationAndZeroWhilePaused)
{
    SimulationClock clock;
    EXPECT_DOUBLE_EQ(clock.GetRate(), 1.0);
    ASSERT_TRUE(clock.SetTimeScale(0.5));
    ASSERT_TRUE(clock.SetDriftDilation(1.5));
    EXPECT_DOUBLE_EQ(clock.GetRate(), 0.75);
    clock.Advance(kStep);
    EXPECT_DOUBLE_EQ(clock.GetFrameSeconds(), kStep * clock.GetRate());
    clock.Pause(SimulationClock::PauseSource::Editor);
    EXPECT_DOUBLE_EQ(clock.GetRate(), 0.0);
}

TEST(SimulationClock, DriftDilationScalesAdvanceSeparatelyFromTimeScaleAndCapsAccumulatorOverflow)
{
    SimulationClock clock;
    EXPECT_DOUBLE_EQ(clock.GetDriftDilation(), 1.0);
    EXPECT_FALSE(clock.SetDriftDilation(0.0));
    EXPECT_FALSE(clock.SetDriftDilation(0.49));
    EXPECT_FALSE(clock.SetDriftDilation(2.01));
    EXPECT_FALSE(clock.SetDriftDilation(std::numeric_limits<float64>::quiet_NaN()));
    EXPECT_FALSE(clock.SetDriftDilation(std::numeric_limits<float64>::infinity()));
    EXPECT_DOUBLE_EQ(clock.GetDriftDilation(), 1.0);

    // 1.05x drift dilation over 20 nominal frames adds 1 extra fixed step without touching TimeScale.
    ASSERT_TRUE(clock.SetDriftDilation(1.05));
    EXPECT_DOUBLE_EQ(clock.GetTimeScale(), 1.0);
    uint32 steps = 0u;
    for (int i = 0; i < 20; ++i)
    {
        clock.Advance(kStep);
        steps += clock.GetStepsThisFrame();
    }
    EXPECT_EQ(steps, 21u);

    // ComputeGameplayDeltaSeconds applies drift dilation identically to Advance.
    ASSERT_TRUE(clock.SetDriftDilation(1.25));
    EXPECT_NEAR(clock.ComputeGameplayDeltaSeconds(0.02), 0.025, 1e-9);

    // Pause still freezes Advance and ComputeGameplayDeltaSeconds even with non-unit drift dilation.
    clock.Pause(SimulationClock::PauseSource::Game);
    EXPECT_DOUBLE_EQ(clock.ComputeGameplayDeltaSeconds(0.02), 0.0);
    clock.Advance(kStep * 3.0);
    EXPECT_EQ(clock.GetStepsThisFrame(), 0u);
    clock.Resume(SimulationClock::PauseSource::Game);

    // Hitch exceeding MaxStepsPerFrame (4) at 0.25s = 15 steps -> runs 4 and drops the rest.
    ASSERT_TRUE(clock.SetDriftDilation(1.0));
    clock.Reset();
    clock.Advance(0.25);
    EXPECT_EQ(clock.GetStepsThisFrame(), 4u);

    // Tolerance-matched normal frame must never underflow floor() or leave negative alpha.
    const float64 almostOneStep = kStep * (1.0 - 0.5e-5);
    clock.Advance(almostOneStep);
    EXPECT_EQ(clock.GetStepsThisFrame(), 1u);
    EXPECT_GE(clock.GetAlpha(), 0.0f);
    EXPECT_LE(clock.GetAlpha(), 1.0f);

    // Shared AdvanceFixedStepAccumulator helper caps steps and preserves the fractional remainder.
    float64 accumulator = 0.25;
    EXPECT_EQ(AdvanceFixedStepAccumulator(accumulator, kStep, 4u), 4u);
    EXPECT_NEAR(accumulator, 0.0, 1e-9);

    accumulator = 0.25 + 0.5 * kStep;
    EXPECT_EQ(AdvanceFixedStepAccumulator(accumulator, kStep, 4u), 4u);
    EXPECT_NEAR(accumulator, 0.5 * kStep, 1e-9);

    accumulator = almostOneStep;
    EXPECT_EQ(AdvanceFixedStepAccumulator(accumulator, kStep, 4u), 1u);
    EXPECT_NEAR(accumulator, 0.0, 1e-9);

    // Non-finite frame delta must never poison the accumulator or subsequent steps.
    clock.Advance(std::numeric_limits<float64>::quiet_NaN());
    EXPECT_EQ(clock.GetStepsThisFrame(), 0u);
    clock.Advance(kStep);
    EXPECT_EQ(clock.GetStepsThisFrame(), 1u);
    EXPECT_GE(clock.GetAlpha(), 0.0f);
    EXPECT_LE(clock.GetAlpha(), 1.0f);
}

namespace
{
class Every3TicksSimSystem : public FrameRecordingSystem
{
public:
    static constexpr SystemCadence Cadence = SystemCadence::Simulation;
    static constexpr SystemRate Rate = SystemRate::EveryNRuns(3u);
    using FrameRecordingSystem::FrameRecordingSystem;
};

class Gameplay10HzFrameSystem : public FrameRecordingSystem
{
public:
    static constexpr SystemCadence Cadence = SystemCadence::Frame;
    static constexpr SystemRate Rate = SystemRate::Hz(10.0, SystemTime::Gameplay, 2u);
    using FrameRecordingSystem::FrameRecordingSystem;
};

class Real10HzFrameSystem : public FrameRecordingSystem
{
public:
    static constexpr SystemCadence Cadence = SystemCadence::Frame;
    static constexpr SystemRate Rate = SystemRate::Hz(10.0, SystemTime::Real, 2u);
    using FrameRecordingSystem::FrameRecordingSystem;
};
size_t CountSimulationRuns(const SystemExecutionPlan& plan)
{
    size_t runs = 0u;
    bool inSimulation = false;
    for (const SystemExecutionPlan::Wave& wave : plan.Waves)
    {
        const bool isSim = (wave.Cadence == SystemCadence::Simulation);
        if (isSim && !inSimulation)
            ++runs;
        inSimulation = isSim;
    }
    return runs;
}
} // namespace

TEST(SystemRate, EveryNRunsDeliversDriftFreeDivisorStepsAndHzCarriesRemainderWithCatchUpCap)
{
    World world(nullptr);
    SystemManager manager;
    std::vector<RunRecord> log;
    SystemScheduleBuilder builder;
    builder.Add<Every3TicksSimSystem>("NetSend20Hz", SystemPhase::Early, 0, {}, &log, "NetSend20Hz");
    builder.Add<Gameplay10HzFrameSystem>("Ai10Hz", SystemPhase::Early, 1, {}, &log, "Ai10Hz");
    builder.Add<Real10HzFrameSystem>("Heartbeat10Hz", SystemPhase::Early, 2, {}, &log, "Heartbeat10Hz");
    builder.BuildAndRegisterWithWaves(manager);

    EXPECT_EQ(CountSimulationRuns(manager.GetExecutionPlan()), 1u);

    // Run 60 nominal 1/60s frames (1.0 second):
    // - NetSend20Hz (EveryNRuns(3) in 60Hz sim): ticks 3, 6, 9, ..., 60 -> exactly 20 runs with dt = 3/60s.
    // - Ai10Hz (10 Hz Gameplay): exactly 10 runs with dt = 0.1s.
    // - Heartbeat10Hz (10 Hz Real): exactly 10 runs with dt = 0.1s.
    for (int f = 0; f < 60; ++f)
        manager.Update(world, static_cast<float32>(kStep));

    EXPECT_EQ(Count(log, "NetSend20Hz"), 20);
    EXPECT_EQ(Count(log, "Ai10Hz"), 10);
    EXPECT_EQ(Count(log, "Heartbeat10Hz"), 10);
    for (const RunRecord& r : log)
    {
        if (r.Id == "NetSend20Hz")
            EXPECT_NEAR(r.DeltaTime, static_cast<float32>(3.0 * kStep), 1e-6f);
        else
            EXPECT_NEAR(r.DeltaTime, 0.1f, 1e-6f);
    }

    // While paused, Gameplay Hz stops while Real Hz keeps firing.
    log.clear();
    world.GetSimulationClock().Pause(SimulationClock::PauseSource::Game);
    manager.Update(world, 0.2f);
    EXPECT_EQ(Count(log, "NetSend20Hz"), 0);
    EXPECT_EQ(Count(log, "Ai10Hz"), 0);
    EXPECT_EQ(Count(log, "Heartbeat10Hz"), 2);

    // Hitch of 1.0s with MaxCatchUp = 2: capped at 2 invocations, no burst on following tiny frame.
    log.clear();
    world.GetSimulationClock().Resume(SimulationClock::PauseSource::Game);
    manager.Update(world, 1.0f);
    EXPECT_EQ(Count(log, "Ai10Hz"), 2);
    EXPECT_EQ(Count(log, "Heartbeat10Hz"), 2);

    log.clear();
    manager.Update(world, 0.01f);
    EXPECT_EQ(Count(log, "Ai10Hz"), 0);
    EXPECT_EQ(Count(log, "Heartbeat10Hz"), 0);

    // Invalid rates must be rejected rather than silently stalling a system.
    EXPECT_FALSE(manager.SetSystemRateByName("Ai10Hz", SystemRate::Hz(0.0)));
    EXPECT_FALSE(manager.SetSystemRateByName("Ai10Hz", SystemRate::Hz(-5.0)));
    EXPECT_FALSE(manager.SetSystemRateByName("Ai10Hz", SystemRate::Hz(std::numeric_limits<float64>::quiet_NaN())));
    EXPECT_FALSE(manager.SetSystemRateByName("Ai10Hz", SystemRate::Hz(std::numeric_limits<float64>::infinity())));

    // NaN frame delta must not poison Hz accumulators.
    log.clear();
    manager.Update(world, std::numeric_limits<float32>::quiet_NaN());
    EXPECT_EQ(Count(log, "Heartbeat10Hz"), 0);
    manager.Update(world, 0.1f);
    EXPECT_EQ(Count(log, "Heartbeat10Hz"), 1);
}

namespace
{
// The ticks on which a simulation system with `rate` runs, from the step after `startTick` to `endTick`. The system,
// its manager and the world are new, and the world's tick is restored, as after the load of a saved world.
std::vector<uint64> TicksRunAtRate(const SystemRate& rate, uint64 startTick, uint64 endTick)
{
    World world(nullptr);
    world.GetSimulationClock().Restore(startTick);
    SystemManager manager;
    std::vector<RunRecord> log;
    manager.InstallSystem(std::make_unique<SimulationRecordingSystem>(&log, "Rated"), SystemManager::kAppendSystem,
                          SystemCadence::Simulation, SystemTime::Gameplay, rate);
    while (world.GetSimulationClock().GetTick() < endTick)
        manager.Update(world, static_cast<float32>(kStep));

    std::vector<uint64> ticks;
    for (const RunRecord& run : log)
        ticks.push_back(run.Tick);
    return ticks;
}
} // namespace

// The rate of a simulation system counts from the tick of its world, so a world with a restored tick runs the system
// on the ticks on which the uninterrupted world runs it.
TEST(SystemRate, ARateOfASimulationSystemContinuesFromARestoredTick)
{
    EXPECT_EQ(TicksRunAtRate(SystemRate::EveryNRuns(3u), 0u, 12u), (std::vector<uint64>{3u, 6u, 9u, 12u}));
    EXPECT_EQ(TicksRunAtRate(SystemRate::Hz(10.0), 0u, 24u), (std::vector<uint64>{6u, 12u, 18u, 24u}));
    // At 150 Hz a step has two or three runs.
    for (const SystemRate& rate : {SystemRate::EveryNRuns(3u), SystemRate::Hz(25.0), SystemRate::Hz(150.0)})
    {
        const std::vector<uint64> uninterrupted = TicksRunAtRate(rate, 0u, 120u);
        for (const uint64 restoredTick : {16u, 17u, 18u})
        {
            const auto firstAfter = std::upper_bound(uninterrupted.begin(), uninterrupted.end(), restoredTick);
            EXPECT_EQ(TicksRunAtRate(rate, restoredTick, 120u), std::vector<uint64>(firstAfter, uninterrupted.end()))
                << "divisor " << rate.Divisor << ", " << rate.RateHz << " Hz, restored tick " << restoredTick;
        }
    }
    // One second of a world that has run for half a year.
    constexpr uint64 kLateTick = 1'000'000'000u;
    EXPECT_EQ(TicksRunAtRate(SystemRate::Hz(25.0), kLateTick, kLateTick + 60u).size(), 25u);
}

// SetEveryNFrames(n) on a simulation system is EveryNRuns(n): the system runs in the steps that n divides, also when
// a frame has several steps, and each run gets the time of n steps.
TEST(SystemRate, SetEveryNFramesOnASimulationSystemCountsTicks)
{
    World world(nullptr);
    SystemManager manager;
    std::vector<RunRecord> log;
    manager.AddSystem<SimulationRecordingSystem>(&log, "Rated");
    ASSERT_TRUE(manager.SetEveryNFrames<SimulationRecordingSystem>(3u));

    manager.Update(world, static_cast<float32>(4.0 * kStep));
    for (int frame = 0; frame < 6; ++frame)
        manager.Update(world, static_cast<float32>(kStep));

    ASSERT_EQ(world.GetSimulationClock().GetTick(), 10u);
    ASSERT_EQ(log.size(), 3u);
    for (size_t run = 0; run < log.size(); ++run)
    {
        EXPECT_EQ(log[run].Tick, 3u * (run + 1u));
        EXPECT_FLOAT_EQ(log[run].DeltaTime, static_cast<float32>(3.0 * kStep));
    }
}

// A frame system at each third frame runs in its first frame, and each run gets the time of all frames since the run
// before it. A frame delta that is not a number adds no time.
TEST(SystemRate, AFrameSystemAtEachThirdFrameGetsTheTimeSinceItsLastRun)
{
    World world(nullptr);
    SystemManager manager;
    std::vector<RunRecord> gameplay;
    std::vector<RunRecord> real;
    manager.AddSystem<RealRecordingSystem>(&real, "Real");
    manager.AddSystem<FrameRecordingSystem>(&gameplay, "Gameplay");
    ASSERT_TRUE(manager.SetSystemRateByName("Real", SystemRate::EveryNRuns(3u)));
    ASSERT_TRUE(manager.SetSystemEveryNFramesByName("Gameplay", 3u));

    for (const float32 frameSeconds : {0.01f, 0.02f, 0.03f, 0.04f, 0.05f, std::numeric_limits<float32>::quiet_NaN(), 0.07f})
        manager.Update(world, frameSeconds);

    for (const std::vector<RunRecord>& runs : {gameplay, real})
    {
        ASSERT_EQ(runs.size(), 3u);
        EXPECT_NEAR(runs[0].DeltaTime, 0.01f, 1.0e-6f);
        EXPECT_NEAR(runs[1].DeltaTime, 0.09f, 1.0e-6f);
        EXPECT_NEAR(runs[2].DeltaTime, 0.12f, 1.0e-6f);
    }
}

// A parallel system at each third frame gets the time since its last run, as a sequential one, with and without a pool.
TEST(SystemRate, AParallelSystemAtEachThirdFrameGetsTheTimeSinceItsLastRun)
{
    JobSystem::WorkStealingThreadPool pool(2);
    for (JobSystem::WorkStealingThreadPool* const jobs : {static_cast<JobSystem::WorkStealingThreadPool*>(nullptr), &pool})
    {
        World world(jobs);
        SystemManager manager(jobs);
        std::vector<RunRecord> log;
        manager.AddParallelSystem<FrameRecordingSystem>(&log, "Parallel");
        ASSERT_TRUE(manager.SetEveryNFrames<FrameRecordingSystem>(3u));
        for (const float32 frameSeconds : {0.01f, 0.02f, 0.03f, 0.04f, 0.05f})
            manager.Update(world, frameSeconds);

        ASSERT_EQ(log.size(), 2u) << (jobs ? "with a pool" : "without a pool");
        EXPECT_NEAR(log[0].DeltaTime, 0.01f, 1.0e-6f);
        EXPECT_NEAR(log[1].DeltaTime, 0.09f, 1.0e-6f);
    }
}

// SetRate keeps the count and the time that no run has had yet, so a rate that is set in each frame runs the system.
TEST(SystemRate, ARateThatChangesKeepsTheCountAndTheTimeOfTheFrames)
{
    // The deltas of the runs in one second of 60 frames, with the rate of each frame.
    const auto runSecond = [](SystemRate (*rateOfFrame)(int)) {
        World world(nullptr);
        SystemManager manager;
        std::vector<RunRecord> log;
        manager.AddSystem<FrameRecordingSystem>(&log, "Rated");
        for (int frame = 0; frame < 60; ++frame)
        {
            EXPECT_TRUE(manager.SetRate<FrameRecordingSystem>(rateOfFrame(frame)));
            manager.Update(world, static_cast<float32>(kStep));
        }
        return log;
    };
    const auto seconds = [](const std::vector<RunRecord>& log) {
        return std::accumulate(log.begin(), log.end(), 0.0f,
                               [](float32 sum, const RunRecord& run) { return sum + run.DeltaTime; });
    };

    EXPECT_EQ(runSecond([](int) { return SystemRate::Hz(10.0); }).size(), 10u);
    const std::vector<RunRecord> eachThird = runSecond([](int) { return SystemRate::EveryNRuns(3u); });
    EXPECT_EQ(eachThird.size(), 20u);
    EXPECT_NEAR(seconds(eachThird), 58.0f / 60.0f, 1.0e-4f) << "the frames 59 and 60 wait for the next run";
    const std::vector<RunRecord> toEachFrame =
        runSecond([](int frame) { return frame < 30 ? SystemRate::EveryNRuns(40u) : SystemRate::EveryRun(); });
    EXPECT_EQ(toEachFrame.size(), 31u);
    EXPECT_NEAR(seconds(toEachFrame), 1.0f, 1.0e-4f);
}

// The time of one clock is not the time of the other: a rate that changes from real to gameplay time starts at zero.
TEST(SystemRate, ARateThatChangesItsClockStartsTheTimeAgain)
{
    World world(nullptr);
    SystemManager manager;
    std::vector<RunRecord> log;
    manager.AddSystem<FrameRecordingSystem>(&log, "Rated");
    ASSERT_TRUE(manager.SetRate<FrameRecordingSystem>(SystemRate::Hz(1.0, SystemTime::Real)));
    world.GetSimulationClock().Pause(SimulationClock::PauseSource::Editor);
    for (int frame = 0; frame < 59; ++frame)
        manager.Update(world, static_cast<float32>(kStep));
    EXPECT_TRUE(log.empty());

    ASSERT_TRUE(manager.SetRate<FrameRecordingSystem>(SystemRate::EveryRun()));
    world.GetSimulationClock().Resume(SimulationClock::PauseSource::Editor);
    manager.Update(world, static_cast<float32>(kStep));
    ASSERT_EQ(log.size(), 1u);
    EXPECT_FLOAT_EQ(log[0].DeltaTime, static_cast<float32>(kStep));
}

// The factories keep a wrong value, so IsValid sees it, and a refused rate leaves the rate that the system had.
TEST(SystemRate, AWrongRateIsRefusedWithAMessage)
{
    EXPECT_FALSE(SystemRate::EveryNRuns(0u).IsValid());
    EXPECT_FALSE(SystemRate::Hz(10.0, 0u).IsValid());
    EXPECT_FALSE(SystemRate::Hz(10.0, SystemTime::Real, 0u).IsValid());
    EXPECT_EQ(SystemRate::EveryNRuns(1u), SystemRate::EveryRun());

    World world(nullptr);
    SystemManager manager;
    std::vector<RunRecord> log;
    std::vector<std::string> lines;
    {
        TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Error);
        manager.AddSystem<SimulationRecordingSystem>(&log, "Step");
        manager.AddSystem<FrameRecordingSystem>(&log, "Frame");
        manager.InstallSystem(std::make_unique<SimulationRecordingSystem>(&log, "RealStep"),
                              SystemManager::kAppendSystem, SystemCadence::Simulation, SystemTime::Gameplay,
                              SystemRate::Hz(20.0, SystemTime::Real));
        EXPECT_FALSE(manager.SetSystemRateByName("Step", SystemRate::Hz(20.0, SystemTime::Real)));
        EXPECT_FALSE(manager.SetRate<SimulationRecordingSystem>(SystemRate::Hz(20.0, SystemTime::Real)));
        EXPECT_FALSE(manager.SetSystemRateByName("Frame", SystemRate::EveryNRuns(0u)));
        EXPECT_FALSE(manager.SetSystemRateByName("Frame", SystemRate::Hz(10.0, 0u)));
    }
    ASSERT_EQ(lines.size(), 5u);
    for (const size_t realOnAStep : {0u, 1u, 2u})
        EXPECT_NE(lines[realOnAStep].find("remove SystemTime::Real"), std::string::npos) << lines[realOnAStep];

    // A count of 0 frames means each frame.
    EXPECT_TRUE(manager.SetSystemEveryNFramesByName("Step", 0u));
    EXPECT_TRUE(manager.SetSystemEveryNFramesByName("Frame", 0u));
    for (int frame = 0; frame < 3; ++frame)
        manager.Update(world, static_cast<float32>(kStep));
    EXPECT_EQ(Count(log, "Step"), 3);
    EXPECT_EQ(Count(log, "RealStep"), 3);
    EXPECT_EQ(Count(log, "Frame"), 3);
}

// A fixed step has nothing to catch up: runs over MaxCatchUp in one step are lost, and the log says so once.
TEST(SystemRate, AFixedStepRateOverItsCatchUpLogsTheLostTimeOnce)
{
    World world(nullptr);
    SystemManager manager;
    std::vector<RunRecord> log;
    std::vector<std::string> lines;
    for (const auto& [name, rateHz] : {std::pair{"FourRuns", 240.0}, std::pair{"EightRuns", 480.0}})
    {
        manager.InstallSystem(std::make_unique<SimulationRecordingSystem>(&log, name), SystemManager::kAppendSystem,
                              SystemCadence::Simulation, SystemTime::Gameplay, SystemRate::Hz(rateHz));
    }
    {
        TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
        for (int frame = 0; frame < 3; ++frame)
            manager.Update(world, static_cast<float32>(kStep));
    }
    EXPECT_EQ(Count(log, "FourRuns"), 12);
    EXPECT_EQ(Count(log, "EightRuns"), 12);
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find("EightRuns"), std::string::npos) << lines[0];
}

namespace
{
class RealTimeInheritedHzSystem : public FrameRecordingSystem
{
public:
    static constexpr SystemCadence Cadence = SystemCadence::Frame;
    static constexpr SystemTime Time = SystemTime::Real;
    static constexpr SystemRate Rate = SystemRate::Hz(10.0); // inherits T::Time == SystemTime::Real
    using FrameRecordingSystem::FrameRecordingSystem;
};
} // namespace

TEST(SystemRate, HzWithoutExplicitTimeInheritsSystemTimeAndHotReloadResetsAccumulator)
{
    World world(nullptr);
    SystemManager manager;
    std::vector<RunRecord> log;
    const size_t slot = manager.InstallSystem(
        std::make_unique<RealTimeInheritedHzSystem>(&log, "RealHz"),
        SystemManager::kAppendSystem,
        CadenceOf<RealTimeInheritedHzSystem>(),
        TimeOf<RealTimeInheritedHzSystem>(),
        RateOf<RealTimeInheritedHzSystem>());

    // Pause gameplay: system declaring Time=Real + Rate=Hz(10) must keep firing on real time.
    world.GetSimulationClock().Pause(SimulationClock::PauseSource::Game);
    manager.Update(world, 0.1f);
    EXPECT_EQ(Count(log, "RealHz"), 1);

    // Build up 0.09s accumulator, then replace in place with a different rate (Hz(60)) —
    // stale remainder must reset instead of triggering an immediate catch-up burst.
    log.clear();
    manager.Update(world, 0.09f);
    EXPECT_EQ(Count(log, "RealHz"), 0);
    manager.InstallSystem(
        std::make_unique<RealTimeInheritedHzSystem>(&log, "RealHzReloaded"),
        slot, SystemCadence::Frame, SystemTime::Real, SystemRate::Hz(60.0));
    manager.Update(world, 0.005f);
    EXPECT_EQ(Count(log, "RealHzReloaded"), 0);
}

TEST(SimulationClock, GameplayDeltaClampsHitchesScalesAndZeroesWhilePaused)
{
    SimulationClock clock;
    EXPECT_DOUBLE_EQ(clock.ComputeGameplayDeltaSeconds(0.016), 0.016);
    EXPECT_DOUBLE_EQ(clock.ComputeGameplayDeltaSeconds(-0.05), 0.0);
    EXPECT_DOUBLE_EQ(clock.ComputeGameplayDeltaSeconds(1.0), SimulationClock::kMaxFrameDeltaSeconds);

    ASSERT_TRUE(clock.SetTimeScale(0.5));
    EXPECT_DOUBLE_EQ(clock.ComputeGameplayDeltaSeconds(0.016), 0.008);
    EXPECT_DOUBLE_EQ(clock.ComputeGameplayDeltaSeconds(1.0), SimulationClock::kMaxFrameDeltaSeconds * 0.5);

    ASSERT_TRUE(clock.SetTimeScale(0.0));
    EXPECT_DOUBLE_EQ(clock.ComputeGameplayDeltaSeconds(0.016), 0.0);

    ASSERT_TRUE(clock.SetTimeScale(2.0));
    clock.Pause(SimulationClock::PauseSource::Game);
    EXPECT_DOUBLE_EQ(clock.ComputeGameplayDeltaSeconds(0.016), 0.0);
    clock.Resume(SimulationClock::PauseSource::Game);
    EXPECT_DOUBLE_EQ(clock.ComputeGameplayDeltaSeconds(0.016), 0.032);
    EXPECT_DOUBLE_EQ(clock.ComputeGameplayDeltaSeconds(1.0), SimulationClock::kMaxFrameDeltaSeconds * 2.0);
}

TEST(SimulationClock, StepAtTheToleranceEdgeLeavesNoStepForThePausedFrames)
{
    // Matches file-local kStepTolerance in SimulationClock.cpp (not part of the public header).
    constexpr float64 kClockStepTolerance = 1.0e-5;
    for (const float64 fixedStep : {0.05, 0.1, 0.2})
    {
        SimulationClock clock;
        ASSERT_TRUE(clock.SetFixedDeltaSeconds(fixedStep));
        const float64 edgeDelta = fixedStep * (1.0 - kClockStepTolerance);
        clock.Advance(edgeDelta);
        EXPECT_EQ(clock.GetStepsThisFrame(), 1u) << "fixedStep=" << fixedStep;
        EXPECT_FLOAT_EQ(clock.GetAlpha(), 0.0f) << "fixedStep=" << fixedStep;

        clock.Advance(0.0);
        EXPECT_EQ(clock.GetStepsThisFrame(), 0u) << "fixedStep=" << fixedStep;
        EXPECT_FLOAT_EQ(clock.GetAlpha(), 0.0f) << "fixedStep=" << fixedStep;
    }
}

TEST(SimulationClock, NonFiniteFrameDeltaAddsNoTimeAndKeepsTheStoredTime)
{
    const float64 quietNan = std::numeric_limits<float64>::quiet_NaN();
    const float64 positiveInf = std::numeric_limits<float64>::infinity();
    const float64 negativeInf = -positiveInf;

    SimulationClock scaleClock;
    ASSERT_TRUE(scaleClock.SetTimeScale(-0.0));
    EXPECT_DOUBLE_EQ(scaleClock.GetTimeScale(), 0.0);
    EXPECT_FALSE(std::signbit(scaleClock.GetTimeScale()));
    const float64 zeroDelta = scaleClock.ComputeGameplayDeltaSeconds(0.016);
    EXPECT_DOUBLE_EQ(zeroDelta, 0.0);
    EXPECT_FALSE(std::signbit(zeroDelta));

    for (const float64 badDelta : {quietNan, positiveInf, negativeInf})
    {
        SimulationClock clock;
        EXPECT_DOUBLE_EQ(clock.ComputeGameplayDeltaSeconds(badDelta), 0.0);

        // Preserve an existing half-step across a non-finite frame delta.
        clock.Advance(kStep * 0.5);
        ASSERT_EQ(clock.GetStepsThisFrame(), 0u);
        ASSERT_NEAR(clock.GetAlpha(), 0.5f, 1.0e-6f);

        clock.Advance(badDelta);
        EXPECT_EQ(clock.GetStepsThisFrame(), 0u);
        EXPECT_TRUE(std::isfinite(clock.GetAlpha()));
        EXPECT_NEAR(clock.GetAlpha(), 0.5f, 1.0e-6f);

        clock.Advance(kStep * 0.5);
        EXPECT_EQ(clock.GetStepsThisFrame(), 1u);

        clock.Advance(badDelta);
        clock.Reset();
        EXPECT_EQ(clock.GetStepsThisFrame(), 0u);
        EXPECT_FLOAT_EQ(clock.GetAlpha(), 0.0f);
    }
}

TEST(SimulationClock, ExtremeStepLengthsKeepTheAlphaFiniteAndLeaveNoBacklog)
{
    // Five frames of 0.24 * DBL_MAX exceed the finite double range on frame index 4.
    SimulationClock clock;
    ASSERT_TRUE(clock.SetFixedDeltaSeconds(std::numeric_limits<float64>::max()));
    ASSERT_TRUE(clock.SetTimeScale(std::numeric_limits<float64>::max()));
    for (int frameIndex = 0; frameIndex < 5; ++frameIndex)
    {
        clock.Advance(0.24);
        EXPECT_EQ(clock.GetStepsThisFrame(), 0u) << "frameIndex=" << frameIndex;
        EXPECT_TRUE(std::isfinite(clock.GetAlpha())) << "frameIndex=" << frameIndex;
        EXPECT_GE(clock.GetAlpha(), 0.0f) << "frameIndex=" << frameIndex;
        EXPECT_LE(clock.GetAlpha(), 1.0f) << "frameIndex=" << frameIndex;
    }
    EXPECT_FLOAT_EQ(clock.GetAlpha(), 0.0f);

    ASSERT_TRUE(clock.SetFixedDeltaSeconds(kStep));
    ASSERT_TRUE(clock.SetTimeScale(1.0));
    clock.Advance(kStep);
    EXPECT_EQ(clock.GetStepsThisFrame(), 1u);

    clock.Reset();
    EXPECT_EQ(clock.GetStepsThisFrame(), 1u);
    EXPECT_FLOAT_EQ(clock.GetAlpha(), 0.0f);

    // Very small fixed step leaves a large step count above the cap whose product loses precision; drop backlog.
    SimulationClock tinyStepClock;
    ASSERT_TRUE(tinyStepClock.SetFixedDeltaSeconds(1.0e-300));
    tinyStepClock.Advance(SimulationClock::kMaxFrameDeltaSeconds);
    EXPECT_EQ(tinyStepClock.GetStepsThisFrame(), SimulationClock::kDefaultMaxStepsPerFrame);
    EXPECT_FLOAT_EQ(tinyStepClock.GetAlpha(), 0.0f);
    tinyStepClock.Advance(0.0);
    EXPECT_EQ(tinyStepClock.GetStepsThisFrame(), 0u);
    EXPECT_FLOAT_EQ(tinyStepClock.GetAlpha(), 0.0f);
}

TEST(SystemRateScheduling, ExtremeRatesRejectNonRepresentableFloatPeriodsAndLeaveNoBacklog)
{
    EXPECT_FALSE(SystemRate::Hz(1.0e-40).IsValid());
    EXPECT_FALSE(SystemRate::Hz(1.0e50).IsValid());

    const SystemRate highHz = SystemRate::Hz(1.0e18, 2u);
    ASSERT_TRUE(highHz.IsValid());
    SystemRateState state{};
    const SystemRateStep first = state.Advance(highHz, SystemTime::Gameplay, 0.25, 0.25f);
    EXPECT_EQ(first.Steps, 2u);
    const SystemRateStep second = state.Advance(highHz, SystemTime::Gameplay, 0.0, 0.0f);
    EXPECT_EQ(second.Steps, 0u);

    // A simulation system has the same cap in each step, also at the last ticks.
    for (const uint64 tick : {uint64{1u}, std::numeric_limits<uint64>::max()})
        EXPECT_LE(SimulationRateStep(highHz, tick, kStep).Steps, 2u) << "tick " << tick;
    EXPECT_EQ(SimulationRateStep(highHz, 1u, kStep).Steps, 2u);
}
