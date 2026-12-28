// ManagedSystemBridge passes the C# systems the gameplay delta. Its link starts and stops the C# runner, and tries a
// NativeAOT library, only when the bridge owns the runner. Fake resolves stand in for the NativeAOT library and the
// CoreCLR host, and fake runner calls for GameSystemRunner's exports.
#include <gtest/gtest.h>

#include "../Source/Scripting/ManagedRunnerLink.h"
#include "ECS/SimulationClock.h"
#include "ECS/SystemScheduling.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Scripting/ManagedSystemBridge.h"

#include <cstdint>
#include <memory>
#include <thread>

using namespace GameEngine;

namespace
{
struct FakeRunnerCalls
{
    bool NativeAOTFound = false;
    bool CoreClrReady = true;
    int CoreClrResolves = 0;
    int InitializeResult = 0;
    int Initializes = 0;
    int Ticks = 0;
    int SimTicks = 0;
    int NativeAOTTicks = 0;
    int Shutdowns = 0;
    float LastDelta = -1.0f;
    float LastRealDelta = -1.0f;
    uint64_t LastSimTick = 0;
    double LastSimDelta = -1.0;
    bool TickedInAJob = false;
    std::thread::id TickThread;
};

FakeRunnerCalls s_Calls;

int FakeInitialize(uint64_t /*worldHandle*/)
{
    ++s_Calls.Initializes;
    return s_Calls.InitializeResult;
}

int FakeTickFrame(float gameplayDeltaTime, float realDeltaTime)
{
    ++s_Calls.Ticks;
    s_Calls.LastDelta = gameplayDeltaTime;
    s_Calls.LastRealDelta = realDeltaTime;
    s_Calls.TickedInAJob = JobSystem::WorkStealingThreadPool::IsExecutingJob();
    s_Calls.TickThread = std::this_thread::get_id();
    return 0;
}

int FakeSimTick(uint64_t tick, double fixedDeltaSeconds)
{
    ++s_Calls.SimTicks;
    s_Calls.LastSimTick = tick;
    s_Calls.LastSimDelta = fixedDeltaSeconds;
    return 0;
}

int FakeNativeAOTTickFrame(float /*gameplayDeltaTime*/, float /*realDeltaTime*/)
{
    ++s_Calls.NativeAOTTicks;
    return 0;
}

int FakeShutdown()
{
    ++s_Calls.Shutdowns;
    return 0;
}

bool FakeLoadNativeAOT(ManagedRunnerLink::InitializeFn& initialize,
                       ManagedRunnerLink::TickFrameFn& tickFrame,
                       ManagedRunnerLink::TickSimulationFn& tickSimulation,
                       ManagedRunnerLink::ShutdownFn& shutdown)
{
    if (!s_Calls.NativeAOTFound)
        return false;
    initialize = &FakeInitialize;
    tickFrame = &FakeNativeAOTTickFrame;
    tickSimulation = &FakeSimTick;
    shutdown = &FakeShutdown;
    return true;
}

bool FakeResolveCoreClr(ManagedRunnerLink::InitializeFn& initialize,
                        ManagedRunnerLink::TickFrameFn& tickFrame,
                        ManagedRunnerLink::TickSimulationFn& tickSimulation,
                        ManagedRunnerLink::ShutdownFn& shutdown)
{
    ++s_Calls.CoreClrResolves;
    if (!s_Calls.CoreClrReady)
        return false;
    initialize = &FakeInitialize;
    tickFrame = &FakeTickFrame;
    tickSimulation = &FakeSimTick;
    shutdown = &FakeShutdown;
    return true;
}

// No NativeAOT library, and a CoreCLR host that resolves.
std::shared_ptr<ManagedRunnerLink> MakeFakeLink(ManagedRunnerOwner owner)
{
    s_Calls = FakeRunnerCalls{};
    return std::make_shared<ManagedRunnerLink>(owner, &FakeLoadNativeAOT, &FakeResolveCoreClr);
}

class IdleSystem : public ECS::ISystem
{
public:
    void Update(ECS::World& /*world*/, float32 /*deltaTime*/) override {}
    const char* GetName() const override { return "Idle"; }
};

struct BarrierProbeState
{
    ECS::World* World = nullptr;
    ECS::EntityHandle NativeCollider{};
    ECS::EntityHandle ManagedTarget{};
    bool QueuedNativeDestroy = false;
    bool NativeValidBeforeBarrier = false;
    bool ManagedValidBeforeBarrier = false;
    int32_t DeferObservedInsideTickSim = -1;
};

BarrierProbeState s_Barrier;

// A script that destroys an entity in a fixed step. As GameSystemRunner.TickSimulation, it leaves the command to
// its caller.
int FakeDestroyingSimTick(uint64_t /*tick*/, double /*fixedDeltaSeconds*/)
{
    s_Barrier.DeferObservedInsideTickSim = s_Barrier.World->GetDeferStructuralChanges() ? 1 : 0;
    s_Barrier.World->DestroyEntity(s_Barrier.ManagedTarget);
    return 0;
}

bool FakeResolveDestroyingRunner(ManagedRunnerLink::InitializeFn& initialize,
                                 ManagedRunnerLink::TickFrameFn& tickFrame,
                                 ManagedRunnerLink::TickSimulationFn& tickSimulation,
                                 ManagedRunnerLink::ShutdownFn& shutdown)
{
    initialize = &FakeInitialize;
    tickFrame = &FakeTickFrame;
    tickSimulation = &FakeDestroyingSimTick;
    shutdown = &FakeShutdown;
    return true;
}

class PrePhysicsDestroySystem : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    explicit PrePhysicsDestroySystem(BarrierProbeState* state) : m_State(state) {}
    void Update(ECS::World& world, float32 /*deltaTime*/) override
    {
        if (!m_State->QueuedNativeDestroy)
        {
            m_State->QueuedNativeDestroy = true;
            world.DestroyEntity(m_State->NativeCollider);
        }
    }
    const char* GetName() const override { return "PrePhysicsDeferredDestroy"; }

private:
    BarrierProbeState* m_State;
};

class PostBridgePhysicsProbeSystem : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    explicit PostBridgePhysicsProbeSystem(BarrierProbeState* state) : m_State(state) {}
    void Update(ECS::World& world, float32 /*deltaTime*/) override
    {
        m_State->NativeValidBeforeBarrier = world.IsValid(m_State->NativeCollider);
        if (m_State->ManagedTarget.IsValid())
            m_State->ManagedValidBeforeBarrier = world.IsValid(m_State->ManagedTarget);
    }
    const char* GetName() const override { return "PostBridgePhysicsProbe"; }

private:
    BarrierProbeState* m_State;
};

void RunDeferredBarrierCase(bool withManagedBridge, BarrierProbeState& outState)
{
    ECS::World world{nullptr};
    outState = BarrierProbeState{};
    outState.World = &world;
    outState.NativeCollider = world.CreateEntity();
    if (withManagedBridge)
        outState.ManagedTarget = world.CreateEntity();
    s_Barrier = outState;

    // Verify initial deferral state before scheduler step.
    EXPECT_FALSE(world.GetDeferStructuralChanges());

    ECS::SystemManager systems;
    ECS::SystemScheduleBuilder builder;
    builder.Add<PrePhysicsDestroySystem>("PrePhysicsDeferredDestroy", ECS::SystemPhase::Early, 1, {}, &s_Barrier);
    if (withManagedBridge)
    {
        const auto link =
            std::make_shared<ManagedRunnerLink>(ManagedRunnerOwner::Bridge, nullptr, &FakeResolveDestroyingRunner);
        builder.Add<ManagedSimulationBridge>("ManagedSimulation", ECS::SystemPhase::Early, 2,
                                             {"PrePhysicsDeferredDestroy"}, link);
        builder.Add<PostBridgePhysicsProbeSystem>("PostBridgePhysicsProbe", ECS::SystemPhase::Early, 3,
                                                  {"ManagedSimulation"}, &s_Barrier);
    }
    else
    {
        builder.Add<PostBridgePhysicsProbeSystem>("PostBridgePhysicsProbe", ECS::SystemPhase::Early, 3,
                                                  {"PrePhysicsDeferredDestroy"}, &s_Barrier);
    }
    builder.BuildAndRegisterWithWaves(systems);

    const float32 fixedStep = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
    systems.Update(world, fixedStep);

    outState = s_Barrier;
    EXPECT_FALSE(world.GetDeferStructuralChanges());
    EXPECT_FALSE(world.IsValid(outState.NativeCollider))
        << "native deferred destroy must be flushed at the scheduler post-step barrier";
    if (withManagedBridge)
    {
        EXPECT_FALSE(world.IsValid(outState.ManagedTarget))
            << "managed deferred destroy must also be flushed at the scheduler post-step barrier";
    }
}
} // namespace

TEST(ManagedSystemBridgeTests, BridgeGetsTheGameplayDelta)
{
    ECS::World world{nullptr};
    ECS::SystemManager systems;
    systems.AddSystem<ManagedSystemBridge>(MakeFakeLink(ManagedRunnerOwner::Bridge));
    ECS::SimulationClock& clock = world.GetSimulationClock();
    ASSERT_TRUE(clock.SetTimeScale(0.5));

    systems.Update(world, 0.1f);
    EXPECT_FLOAT_EQ(s_Calls.LastDelta, 0.05f) << "a time scale of 0.5 gives half the frame delta";
    EXPECT_FLOAT_EQ(s_Calls.LastRealDelta, 0.1f) << "real delta stays unscaled for SystemTime::Real";

    clock.Pause(ECS::SimulationClock::PauseSource::Game);
    systems.Update(world, 0.1f);
    EXPECT_EQ(s_Calls.LastDelta, 0.0f) << "the game's pause stops the time of the C# systems";
    EXPECT_FLOAT_EQ(s_Calls.LastRealDelta, 0.1f) << "real delta keeps advancing while gameplay is paused";
    EXPECT_EQ(s_Calls.Ticks, 2);
}

TEST(ManagedSystemBridgeTests, CallerOwnedLinkNeverStartsOrStopsTheRunner)
{
    ECS::World world{nullptr};
    {
        ECS::SystemManager systems;
        systems.AddSystem<ManagedSystemBridge>(MakeFakeLink(ManagedRunnerOwner::Caller));
        systems.Update(world, 0.1f);
        systems.Update(world, 0.1f);
        EXPECT_EQ(s_Calls.Ticks, 2);
    }
    EXPECT_EQ(s_Calls.Initializes, 0) << "the editor's PlayModeDriver starts the runner at Play";
    EXPECT_EQ(s_Calls.Shutdowns, 0) << "the editor's PlayModeDriver stops the runner at Stop";
}

TEST(ManagedSystemBridgeTests, CallerOwnedLinkTicksTheRunnerInTheCoreClrHost)
{
    ECS::World world{nullptr};
    ECS::SystemManager systems;
    systems.AddSystem<ManagedSystemBridge>(MakeFakeLink(ManagedRunnerOwner::Caller));
    s_Calls.NativeAOTFound = true;

    systems.Update(world, 0.1f);
    EXPECT_EQ(s_Calls.Ticks, 1) << "the editor's PlayModeDriver starts the runner in the CoreCLR host";
    EXPECT_EQ(s_Calls.NativeAOTTicks, 0) << "a NativeAOT library next to the editor holds a runner that nobody started";
}

TEST(ManagedSystemBridgeTests, BridgeOwnedLinkTicksTheNativeAOTRunnerWhenTheLibraryIsFound)
{
    ECS::World world{nullptr};
    ECS::SystemManager systems;
    systems.AddSystem<ManagedSystemBridge>(MakeFakeLink(ManagedRunnerOwner::Bridge));
    s_Calls.NativeAOTFound = true;

    systems.Update(world, 0.1f);
    EXPECT_EQ(s_Calls.NativeAOTTicks, 1) << "a built game ticks the scripts of its NativeAOT library";
    EXPECT_EQ(s_Calls.Ticks, 0);
    EXPECT_EQ(s_Calls.CoreClrResolves, 0);
}

TEST(ManagedSystemBridgeTests, BridgeOwnedLinkStartsTheRunnerOnceAndStopsItWhenDestroyed)
{
    ECS::World world{nullptr};
    {
        ECS::SystemManager systems;
        systems.AddSystem<ManagedSystemBridge>(MakeFakeLink(ManagedRunnerOwner::Bridge));
        systems.Update(world, 0.1f);
        systems.Update(world, 0.1f);
        EXPECT_EQ(s_Calls.Initializes, 1) << "the Player's bridge starts the runner on its first tick";
        EXPECT_EQ(s_Calls.Shutdowns, 0);
    }
    EXPECT_EQ(s_Calls.Shutdowns, 1) << "the Player's bridge stops the runner when the system manager goes";
}

// A plan can put the bridge in a wave beside another system, and a wave forks its systems onto jobs.
TEST(ManagedSystemBridgeTests, BridgeRunsOnTheCallingThreadOutsideAJob)
{
    JobSystem::WorkStealingThreadPool pool{2};
    ECS::World world{nullptr};
    ECS::SystemManager systems{&pool};
    systems.AddSystem<IdleSystem>();
    systems.AddSystem<ManagedSystemBridge>(MakeFakeLink(ManagedRunnerOwner::Caller));
    ECS::SystemExecutionPlan plan;
    plan.Waves.push_back({{0, 1}});
    systems.SetExecutionPlan(std::move(plan));

    systems.Update(world, 0.1f);
    ASSERT_EQ(s_Calls.Ticks, 1);
    EXPECT_FALSE(s_Calls.TickedInAJob) << "a clock setter called from a C# system throws inside a job";
    EXPECT_EQ(s_Calls.TickThread, std::this_thread::get_id());
}

TEST(ManagedSystemBridgeTests, TurningTheBridgeOnRetriesAFailedStart)
{
    ECS::World world{nullptr};
    ECS::SystemManager systems;
    ManagedSystemBridge* bridge = systems.AddSystem<ManagedSystemBridge>(MakeFakeLink(ManagedRunnerOwner::Bridge));
    s_Calls.InitializeResult = 1;
    systems.Update(world, 0.1f);
    systems.Update(world, 0.1f);
    EXPECT_EQ(s_Calls.Initializes, 1) << "a failed start is not tried again every frame";
    EXPECT_EQ(s_Calls.Ticks, 0);

    s_Calls.InitializeResult = 0;
    bridge->SetEnabled(false);
    bridge->SetEnabled(true);
    systems.Update(world, 0.1f);
    EXPECT_EQ(s_Calls.Initializes, 2) << "turning the bridge on tries the start again";
    EXPECT_EQ(s_Calls.Ticks, 1);
}

TEST(ManagedSystemBridgeTests, TurningTheBridgeOnRetriesAFailedResolve)
{
    ECS::World world{nullptr};
    ECS::SystemManager systems;
    ManagedSystemBridge* bridge = systems.AddSystem<ManagedSystemBridge>(MakeFakeLink(ManagedRunnerOwner::Caller));
    s_Calls.CoreClrReady = false;
    systems.Update(world, 0.1f);
    systems.Update(world, 0.1f);
    EXPECT_EQ(s_Calls.CoreClrResolves, 1) << "a failed resolve is not tried again every frame";
    EXPECT_EQ(s_Calls.Ticks, 0);

    s_Calls.CoreClrReady = true;
    bridge->SetEnabled(false);
    bridge->SetEnabled(true);
    systems.Update(world, 0.1f);
    EXPECT_EQ(s_Calls.CoreClrResolves, 2) << "the editor's next Play tries the resolve again";
    EXPECT_EQ(s_Calls.Ticks, 1);
}

TEST(ManagedSystemBridgeTests, SimulationBridgeSharesRunnerLinkAndTicksOncePerFixedStep)
{
    s_Calls = FakeRunnerCalls{};
    ECS::World world{nullptr};
    {
        ECS::SystemManager systems;
        auto link = MakeFakeLink(ManagedRunnerOwner::Bridge);
        systems.AddSystem<ManagedSimulationBridge>(link);
        systems.AddSystem<ManagedSystemBridge>(link);

        // Frame 1 with 2 fixed steps: ManagedSimulationBridge runs BEFORE ManagedSystemBridge
        // and lazily initializes the shared runner link exactly once.
        systems.Update(world, 2.0f / 60.0f);
        EXPECT_EQ(s_Calls.Initializes, 1);
        EXPECT_EQ(s_Calls.SimTicks, 2);
        EXPECT_EQ(s_Calls.LastSimTick, 2u) << "the runner gets the number of the step";
        EXPECT_DOUBLE_EQ(s_Calls.LastSimDelta, world.GetSimulationClock().GetFixedDeltaSeconds());
        EXPECT_EQ(s_Calls.Ticks, 1);

        // 0-step frame: Simulation Tick runs 0 times, Frame Tick runs once.
        systems.Update(world, 0.005f);
        EXPECT_EQ(s_Calls.Initializes, 1);
        EXPECT_EQ(s_Calls.SimTicks, 2);
        EXPECT_EQ(s_Calls.Ticks, 2);

        // 3-step frame (0.05s at 60 Hz): Simulation Tick runs 3 more times, Frame Tick once.
        systems.Update(world, 3.0f / 60.0f);
        EXPECT_EQ(s_Calls.Initializes, 1);
        EXPECT_EQ(s_Calls.SimTicks, 5);
        EXPECT_EQ(s_Calls.LastSimTick, 5u);
        EXPECT_EQ(s_Calls.Ticks, 3);
    }
    EXPECT_EQ(s_Calls.Shutdowns, 1);
}

TEST(ManagedSystemBridgeTests, TickSimulationPreservesSchedulerDeferredStructuralBarrier)
{
    BarrierProbeState withoutManaged;
    RunDeferredBarrierCase(/*withManagedBridge=*/false, withoutManaged);
    EXPECT_TRUE(withoutManaged.NativeValidBeforeBarrier);

    BarrierProbeState withManaged;
    RunDeferredBarrierCase(/*withManagedBridge=*/true, withManaged);
    EXPECT_EQ(withManaged.DeferObservedInsideTickSim, 1)
        << "ManagedSimulationBridge must hold structural-change deferral active during TickSimulation";
    EXPECT_TRUE(withManaged.NativeValidBeforeBarrier)
        << "TickSimulation must not flush native deferred commands prematurely before the scheduler barrier";
    EXPECT_TRUE(withManaged.ManagedValidBeforeBarrier)
        << "managed deferred commands must wait for the scheduler post-step barrier alongside native commands";
}
