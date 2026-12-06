// ManagedSystemBridge passes the C# systems the gameplay delta. Its link starts and stops the C# runner, and tries a
// NativeAOT library, only when the bridge owns the runner. Fake resolves stand in for the NativeAOT library and the
// CoreCLR host, and fake runner calls for GameSystemRunner's exports.
#include <gtest/gtest.h>

#include "../Source/Scripting/ManagedRunnerLink.h"
#include "ECS/SimulationClock.h"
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
    int NativeAOTTicks = 0;
    int Shutdowns = 0;
    float LastDelta = -1.0f;
    bool TickedInAJob = false;
    std::thread::id TickThread;
};

FakeRunnerCalls s_Calls;

int FakeInitialize(uint64_t /*worldHandle*/)
{
    ++s_Calls.Initializes;
    return s_Calls.InitializeResult;
}

int FakeTick(float deltaTime)
{
    ++s_Calls.Ticks;
    s_Calls.LastDelta = deltaTime;
    s_Calls.TickedInAJob = JobSystem::WorkStealingThreadPool::IsExecutingJob();
    s_Calls.TickThread = std::this_thread::get_id();
    return 0;
}

int FakeNativeAOTTick(float /*deltaTime*/)
{
    ++s_Calls.NativeAOTTicks;
    return 0;
}

int FakeShutdown()
{
    ++s_Calls.Shutdowns;
    return 0;
}

bool FakeLoadNativeAOT(ManagedRunnerLink::InitializeFn& initialize, ManagedRunnerLink::TickFn& tick,
                       ManagedRunnerLink::ShutdownFn& shutdown)
{
    if (!s_Calls.NativeAOTFound)
        return false;
    initialize = &FakeInitialize;
    tick = &FakeNativeAOTTick;
    shutdown = &FakeShutdown;
    return true;
}

bool FakeResolveCoreClr(ManagedRunnerLink::InitializeFn& initialize, ManagedRunnerLink::TickFn& tick,
                        ManagedRunnerLink::ShutdownFn& shutdown)
{
    ++s_Calls.CoreClrResolves;
    if (!s_Calls.CoreClrReady)
        return false;
    initialize = &FakeInitialize;
    tick = &FakeTick;
    shutdown = &FakeShutdown;
    return true;
}

// No NativeAOT library, and a CoreCLR host that resolves.
std::unique_ptr<ManagedRunnerLink> MakeFakeLink(ManagedRunnerOwner owner)
{
    s_Calls = FakeRunnerCalls{};
    return std::make_unique<ManagedRunnerLink>(owner, &FakeLoadNativeAOT, &FakeResolveCoreClr);
}

class IdleSystem : public ECS::ISystem
{
public:
    void Update(ECS::World& /*world*/, float32 /*deltaTime*/) override {}
    const char* GetName() const override { return "Idle"; }
};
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

    clock.Pause(ECS::SimulationClock::PauseSource::Game);
    systems.Update(world, 0.1f);
    EXPECT_EQ(s_Calls.LastDelta, 0.0f) << "the game's pause stops the time of the C# systems";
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
