#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Audio/AudioSystem.h"
#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/SystemScheduling.h"
#include "ECSModules/Rendering/Systems/ReflectionProbeSystem.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "ECSModules/Rendering/Systems/TransformHierarchyLateSystem.h"
#include "GameSDK/System.h"
#include "NativeScripting/NativeScriptingABI.h"
#include "PathfindingECS/Systems/RegisterPathfindingSystems.h"
#include "PhysicsECS/Components/BoxColliderShape.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsColliderOwner.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "PhysicsECS/Systems/PhysicsWorldHooks.h"
#include "PhysicsECS/Systems/RegisterPhysicsSystems.h"
#include "Scripting/ManagedSystemBridge.h"
#include "Scripting/NativePostSimulationSystem.h"
#include "Scripting/NativeSimulationSystem.h"
#include "TestUserSystem.h"
#include "../../Engine/Source/Scripting/ManagedRunnerLink.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace GameEngine;
namespace ns = GameEngine::NativeScripting;

namespace GameEngine
{
// Reaches the module list that EngineCore::EnableRenderingLoop adds, with no render services.
struct EngineCoreScheduleTestAccess
{
    static void AddModuleSystemsToSchedule(ECS::SystemScheduleBuilder& schedule, Audio::AudioSystem* audio)
    {
        EngineCore::AddModuleSystemsToSchedule(schedule, nullptr, audio, nullptr, nullptr);
    }
};
} // namespace GameEngine

namespace
{
struct Probe : ns::IUserSystem
{
    int Starts = 0, Updates = 0, Posts = 0, Stops = 0;
    float LastUpdateDelta = 0.0f;
    float LastDelta = 0.0f;
    bool ThrowPost = false, ClearDuringUpdate = false, StopDuringUpdate = false;
    bool ReenterPost = false;
    void OnStart(ECS::World&) override { ++Starts; }
    void OnUpdate(ECS::World& world, float dt) override
    {
        ++Updates;
        LastUpdateDelta = dt;
        if (ClearDuringUpdate)
            world.Clear();
        if (StopDuringUpdate)
            ns::StopUserSystems(world);
    }
    void OnDestroy(ECS::World&) override { ++Stops; }
    void OnPostSimulation(ECS::World& world, float dt) override
    {
        ++Posts;
        LastDelta = dt;
        if (ReenterPost)
        {
            EXPECT_FALSE(ns::PostSimulateUserSystems(world));
        }
        if (ThrowPost)
            throw std::runtime_error("late callback test");
    }
};
constexpr ns::UserSystemType kProbeType{.Name = "PostProbe", .HasPostSimulation = true};

class NativePostSimulation : public ::testing::Test
{
  protected:
    void SetUp() override { ns::ClearUserSystems(); }
    void TearDown() override { ns::ClearUserSystems(); }
};

struct AdapterProbe : ECS::SystemBase
{
    static inline int Posts = 0;
    void OnPostSimulation(ECS::World&, float) { ++Posts; }
};
struct OldStyleSystem : ECS::SystemBase
{
    void OnUpdate(ECS::World&, float) {}
};
struct DeferredProbe : ECS::SystemBase
{
    static inline ECS::EntityHandle Target;
    void OnPostSimulation(ECS::World& world, float)
    {
        Components::Transform value;
        value.Position.X = 9.0;
        ECS::Entity(&world, Target).Set(value);
    }
};

TEST_F(NativePostSimulation, AdapterOptsInAndLegacySystemsRemainNoOp)
{
    ECS::World world;
    const ns::UserSystemType late = ECS::DescribeUserSystem<AdapterProbe>("AdapterProbe");
    const ns::UserSystemType old = ECS::DescribeUserSystem<OldStyleSystem>("OldStyleSystem");
    EXPECT_TRUE(late.HasPostSimulation);
    EXPECT_FALSE(old.HasPostSimulation);
    AdapterProbe::Posts = 0;
    ASSERT_TRUE(ns::RegisterUserSystemType(late));
    ASSERT_TRUE(ns::RegisterUserSystemType(old));
    ns::StartUserSystems(world);
    EXPECT_FALSE(ns::PostSimulateUserSystems(world));
    ns::TickUserSystems(world, .125f);
    EXPECT_EQ(AdapterProbe::Posts, 0);
    EXPECT_TRUE(ns::PostSimulateUserSystems(world));
    EXPECT_EQ(AdapterProbe::Posts, 1);
    EXPECT_FALSE(ns::PostSimulateUserSystems(world));
}

TEST_F(NativePostSimulation, OncePerCompletedTickUsesTheTickDeltaAndExactWorld)
{
    ECS::World world, preview;
    Probe probe;
    probe.ReenterPost = true;
    const ns::ScopedUserSystem registration(probe, kProbeType);
    ns::TickUserSystems(world, .1f); // no play lifecycle
    EXPECT_FALSE(ns::PostSimulateUserSystems(world));
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, .25f);
    EXPECT_FALSE(ns::PostSimulateUserSystems(preview));
    NativePostSimulationSystem bridge(nullptr);
    bridge.Update(world, 99.f);
    EXPECT_EQ(probe.Posts, 1);
    EXPECT_FLOAT_EQ(probe.LastDelta, .25f);
    bridge.Update(world, 99.f); // redraw / another view / paused frame
    EXPECT_EQ(probe.Posts, 1);
    ns::TickUserSystems(world, .125f);
    bridge.Update(world, 99.f);
    EXPECT_EQ(probe.Posts, 2);
    EXPECT_FLOAT_EQ(probe.LastDelta, .125f);
    ns::TickUserSystems(world, .125f);
    ns::StopUserSystems(world);
    EXPECT_FALSE(ns::PostSimulateUserSystems(world));
}

TEST_F(NativePostSimulation, TickAndPostSimulationUseWorldGameplayDelta)
{
    constexpr float kFrameSeconds = 0.016f;
    constexpr float kHitchSeconds = 1.0f;
    constexpr float kMaxFrameDelta = static_cast<float>(ECS::SimulationClock::kMaxFrameDeltaSeconds);

    ECS::World world;
    Probe probe;
    const ns::ScopedUserSystem registration(probe, kProbeType);
    ns::StartUserSystems(world);

    ECS::SimulationClock& clock = world.GetSimulationClock();

    // Default clock (time scale 1, unpaused): frame delta passes through unchanged.
    ns::TickUserSystems(world, kFrameSeconds);
    EXPECT_FLOAT_EQ(probe.LastUpdateDelta, kFrameSeconds);
    ASSERT_TRUE(ns::PostSimulateUserSystems(world));
    EXPECT_FLOAT_EQ(probe.LastDelta, kFrameSeconds);

    // Slow motion: both hooks receive the scaled delta.
    ASSERT_TRUE(clock.SetTimeScale(0.5));
    ns::TickUserSystems(world, kFrameSeconds);
    EXPECT_FLOAT_EQ(probe.LastUpdateDelta, kFrameSeconds * 0.5f);
    ASSERT_TRUE(ns::PostSimulateUserSystems(world));
    EXPECT_FLOAT_EQ(probe.LastDelta, kFrameSeconds * 0.5f);

    // Time scale 0: both hooks receive 0.
    ASSERT_TRUE(clock.SetTimeScale(0.0));
    ns::TickUserSystems(world, kFrameSeconds);
    EXPECT_FLOAT_EQ(probe.LastUpdateDelta, 0.0f);
    ASSERT_TRUE(ns::PostSimulateUserSystems(world));
    EXPECT_FLOAT_EQ(probe.LastDelta, 0.0f);

    // Paused clock keeps the time scale and passes 0 until resumed.
    ASSERT_TRUE(clock.SetTimeScale(1.0));
    clock.Pause(ECS::SimulationClock::PauseSource::Game);
    ns::TickUserSystems(world, kFrameSeconds);
    EXPECT_FLOAT_EQ(probe.LastUpdateDelta, 0.0f);
    ASSERT_TRUE(ns::PostSimulateUserSystems(world));
    EXPECT_FLOAT_EQ(probe.LastDelta, 0.0f);

    clock.Resume(ECS::SimulationClock::PauseSource::Game);
    ns::TickUserSystems(world, kFrameSeconds);
    EXPECT_FLOAT_EQ(probe.LastUpdateDelta, kFrameSeconds);
    ASSERT_TRUE(ns::PostSimulateUserSystems(world));
    EXPECT_FLOAT_EQ(probe.LastDelta, kFrameSeconds);

    // Hitch clamp: frame delta is clamped to SimulationClock::kMaxFrameDeltaSeconds before scaling.
    ns::TickUserSystems(world, kHitchSeconds);
    EXPECT_FLOAT_EQ(probe.LastUpdateDelta, kMaxFrameDelta);
    ASSERT_TRUE(ns::PostSimulateUserSystems(world));
    EXPECT_FLOAT_EQ(probe.LastDelta, kMaxFrameDelta);

    ASSERT_TRUE(clock.SetTimeScale(2.0));
    ns::TickUserSystems(world, kHitchSeconds);
    EXPECT_FLOAT_EQ(probe.LastUpdateDelta, kMaxFrameDelta * 2.0f);
    ASSERT_TRUE(ns::PostSimulateUserSystems(world));
    EXPECT_FLOAT_EQ(probe.LastDelta, kMaxFrameDelta * 2.0f);

    // Negative frame delta clamps to 0.
    ASSERT_TRUE(clock.SetTimeScale(1.0));
    ns::TickUserSystems(world, -0.05f);
    EXPECT_FLOAT_EQ(probe.LastUpdateDelta, 0.0f);
    ASSERT_TRUE(ns::PostSimulateUserSystems(world));
    EXPECT_FLOAT_EQ(probe.LastDelta, 0.0f);

    ns::StopUserSystems(world);
}

TEST_F(NativePostSimulation, ResetBeforeOrDuringUpdateRevokesTheOldScene)
{
    ECS::World world;
    Probe probe;
    const ns::ScopedUserSystem registration(probe, kProbeType);
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, .1f);
    world.Clear();
    EXPECT_FALSE(ns::PostSimulateUserSystems(world));
    probe.ClearDuringUpdate = true;
    ns::TickUserSystems(world, .1f);
    EXPECT_FALSE(ns::PostSimulateUserSystems(world));
    probe.ClearDuringUpdate = false;
    ns::TickUserSystems(world, .1f);
    EXPECT_TRUE(ns::PostSimulateUserSystems(world));
    EXPECT_EQ(probe.Posts, 1);
    probe.StopDuringUpdate = true;
    ns::TickUserSystems(world, .1f);
    EXPECT_FALSE(ns::PostSimulateUserSystems(world));
}

TEST_F(NativePostSimulation, ModuleReplacementRevokesOldDeliveryAndRetainsOtherOwners)
{
    ECS::World world;
    Probe project, package, replacement;
    const ns::ScopedUserSystem ofTheProject(project, kProbeType, "Project");
    const ns::ScopedUserSystem ofThePackage(package, kProbeType, "Package");
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, .1f);
    ns::ClearUserSystems("Package");
    EXPECT_EQ(package.Stops, 1);
    const ns::ScopedUserSystem ofTheNewPackage(replacement, kProbeType, "Package");
    EXPECT_FALSE(ns::PostSimulateUserSystems(world));
    ns::TickUserSystems(world, .1f);
    EXPECT_TRUE(ns::PostSimulateUserSystems(world));
    EXPECT_EQ(project.Posts, 1);
    EXPECT_EQ(package.Posts, 0);
    EXPECT_EQ(replacement.Posts, 0) << "the new build runs from the next start";
    ns::StopUserSystems(world);
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, .1f);
    EXPECT_TRUE(ns::PostSimulateUserSystems(world));
    EXPECT_EQ(project.Posts, 2);
    EXPECT_EQ(replacement.Posts, 1);
}

TEST_F(NativePostSimulation, ThrowingLateHookKeepsTheGuardAndDoesNotReplay)
{
    ECS::World world;
    Probe throwing, healthy;
    throwing.ThrowPost = true;
    const ns::ScopedUserSystem ofThrowing(throwing, kProbeType), ofHealthy(healthy, kProbeType);
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, .1f);
    EXPECT_TRUE(ns::PostSimulateUserSystems(world));
    EXPECT_EQ(throwing.Posts, 1);
    EXPECT_EQ(healthy.Posts, 1);
    EXPECT_FALSE(ns::PostSimulateUserSystems(world));
}

TEST_F(NativePostSimulation, LateHookKeepsOrdinaryDeferredCommandSemantics)
{
    ECS::World world;
    const auto entity = world.Create();
    DeferredProbe::Target = entity.GetHandle();
    Components::Transform initial;
    initial.Position.X = 2.0;
    world.AddComponentImmediate(DeferredProbe::Target, initial);
    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<DeferredProbe>("DeferredProbe")));
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, .1f);
    NativePostSimulationSystem{nullptr}.Update(world, .1f);
    EXPECT_DOUBLE_EQ(world.GetComponent<Components::Transform>(DeferredProbe::Target)->Position.X, 2.0);
    world.ProcessCommands();
    EXPECT_DOUBLE_EQ(world.GetComponent<Components::Transform>(DeferredProbe::Target)->Position.X, 9.0);
}

TEST_F(NativePostSimulation, LegacyOnlyRegistrationDoesNotDispatchOrRequestALateDrain)
{
    ECS::World world;
    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<OldStyleSystem>("OldStyleSystem")));
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, .1f);
    EXPECT_FALSE(ns::PostSimulateUserSystems(world));
    EXPECT_FALSE(ns::PostSimulateUserSystems(world));
}

// One frame as the engine runs it: the deferred commands, the lifecycle swap, then the schedule.
void RunFrame(ECS::World& world, ECS::SystemManager& manager, float32 frameDelta)
{
    world.ProcessCommands();
    world.SwapLifecycleEvents();
    manager.Update(world, frameDelta);
}

constexpr float64 kMoverStepMeters = 0.1;

// Puts each of its entities at X = tick * kMoverStepMeters in each step.
struct FixedStepMover : ECS::SystemBase
{
    static inline std::array<ECS::EntityHandle, 2> Entities;
    void OnFixedUpdate(ECS::World& world, float)
    {
        const float64 x = static_cast<float64>(world.GetSimulationClock().GetTick()) * kMoverStepMeters;
        for (const ECS::EntityHandle entity : Entities)
            world.GetComponentForWrite<Components::Transform>(entity)->Position.X = x;
    }
};

// OnFixedUpdate moves a platform with a kinematic body and an entity with no body, in frames of no, one and three
// steps. The body stands at the pose of the last step, and the other entity is drawn between its last two steps.
TEST_F(NativePostSimulation, AFixedUpdateMoveReachesItsBodyInEachStepAndIsDrawnBetweenSteps)
{
    struct PhysicsWorldGuard
    {
        PhysicsWorldGuard() { PhysicsECS::PhysicsWorldService::Shutdown(); }
        ~PhysicsWorldGuard() { PhysicsECS::PhysicsWorldService::Shutdown(); }
    } physicsWorldGuard;

    ECS::World world;
    for (ECS::EntityHandle& entity : FixedStepMover::Entities)
    {
        entity = world.CreateEntity();
        world.AddComponentImmediate(entity, Components::Transform{});
        world.AddComponentImmediate(entity, Components::WorldTransform{});
    }
    const auto [platform, walker] = FixedStepMover::Entities;
    Components::PhysicsBody kinematic{};
    kinematic.motionType = Physics::MotionType::Kinematic;
    world.AddComponentImmediate(platform, kinematic);
    world.AddComponentImmediate(platform, Components::BoxColliderShape{});

    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<FixedStepMover>("FixedStepMover")));
    ns::StartUserSystems(world);
    ECS::SystemScheduleBuilder builder;
    builder.Add<NativeSimulationSystem>("NativeSimulation", ECS::SystemPhase::Early, 20, {});
    Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    ECS::SystemManager manager;
    builder.BuildAndRegisterWithWaves(manager);

    // The physics world and the body are built in frames with no step.
    RunFrame(world, manager, 0.0f);
    RunFrame(world, manager, 0.0f);
    const Physics::BodyHandle body = world.GetComponent<Components::PhysicsBody>(platform)->body;
    ASSERT_TRUE(PhysicsECS::PhysicsWorldService::Get().IsBodyValid(body));

    struct Frame
    {
        float64 LengthInSteps;
        uint32 Steps;
    };
    const ECS::SimulationClock& clock = world.GetSimulationClock();
    for (const Frame frame : {Frame{1.0, 1u}, Frame{0.5, 0u}, Frame{0.5, 1u}, Frame{3.25, 3u}, Frame{0.5, 0u}})
    {
        RunFrame(world, manager, static_cast<float32>(frame.LengthInSteps * clock.GetFixedDeltaSeconds()));
        ASSERT_EQ(clock.GetStepsThisFrame(), frame.Steps);
        const float64 tick = static_cast<float64>(clock.GetTick());
        const float64 drawnSteps = tick - 1.0 + static_cast<float64>(clock.GetAlpha());
        EXPECT_NEAR(PhysicsECS::PhysicsWorldService::Get().GetBodyTransform(body).position.X, tick * kMoverStepMeters, 1.0e-4)
            << "tick " << tick;
        EXPECT_NEAR(world.GetComponent<Components::WorldTransform>(walker)->Position.X, drawnSteps * kMoverStepMeters, 1.0e-4)
            << "tick " << tick;
    }
    ns::StopUserSystems(world);
}

struct WaveState
{
    std::atomic<int> Active{0}, BeforeFinished{0}, AfterFinished{0}, ExclusiveCalls{0};
    std::thread::id Caller = std::this_thread::get_id();
};
class PeerSystem : public ECS::ISystem
{
  public:
    PeerSystem(WaveState* state, bool after) : State(state), After(after) {}
    const char* GetName() const override { return "Peer"; }
    void Update(ECS::World&, float32) override
    {
        ++State->Active;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (After)
        {
            EXPECT_GT(State->ExclusiveCalls.load(), 0);
            ++State->AfterFinished;
        }
        else
            ++State->BeforeFinished;
        --State->Active;
    }
    WaveState* State;
    bool After;
};
class ExclusiveSystem : public ECS::ISystem
{
  public:
    explicit ExclusiveSystem(WaveState* state) : State(state) {}
    const char* GetName() const override { return "Exclusive"; }
    bool RequiresExclusiveUpdate() const override { return true; }
    void Update(ECS::World&, float32) override
    {
        EXPECT_EQ(std::this_thread::get_id(), State->Caller);
        EXPECT_EQ(State->Active.load(), 0);
        EXPECT_GE(State->BeforeFinished.load(), 2);
        ++State->ExclusiveCalls;
    }
    WaveState* State;
};

TEST(ExclusiveSystemExecution, MixedWaveJoinsBothSidesAndHonorsEnabledFrequency)
{
    JobSystem::WorkStealingThreadPool pool(2);
    ECS::SystemManager manager(&pool);
    ECS::World world;
    WaveState state;
    manager.AddSystem<PeerSystem>(&state, false);
    manager.AddSystem<PeerSystem>(&state, false);
    auto* exclusive = manager.AddSystem<ExclusiveSystem>(&state);
    manager.AddSystem<PeerSystem>(&state, true);
    manager.AddSystem<PeerSystem>(&state, true);
    ECS::SystemExecutionPlan plan;
    plan.Waves.push_back({{0, 1, 2, 3, 4}});
    manager.SetExecutionPlan(std::move(plan));
    manager.SetEveryNFrames<ExclusiveSystem>(2);
    for (int i = 0; i < 3; ++i)
        manager.Update(world, .01f);
    EXPECT_EQ(state.ExclusiveCalls, 2);
    EXPECT_EQ(state.BeforeFinished, 6);
    EXPECT_EQ(state.AfterFinished, 6);
    exclusive->SetEnabled(false);
    manager.Update(world, .01f);
    EXPECT_EQ(state.ExclusiveCalls, 2);
    exclusive->SetEnabled(true);
    manager.SetParallelWavesEnabled(false);
    manager.Update(world, .01f);
    manager.Update(world, .01f);
    EXPECT_EQ(state.ExclusiveCalls, 3);
}

TEST(ExclusiveSystemExecution, LegacyParallelPathHonorsTheSameExclusiveRequirement)
{
    JobSystem::WorkStealingThreadPool pool(2);
    ECS::SystemManager manager(&pool);
    ECS::World world;
    WaveState state;
    manager.AddParallelSystem<PeerSystem>(&state, false);
    manager.AddParallelSystem<PeerSystem>(&state, false);
    manager.AddParallelSystem<ExclusiveSystem>(&state);
    manager.AddParallelSystem<PeerSystem>(&state, true);
    manager.AddParallelSystem<PeerSystem>(&state, true);
    manager.Update(world, .01f);
    EXPECT_EQ(state.ExclusiveCalls, 1);
    EXPECT_EQ(state.AfterFinished, 2);
}

TEST(NativePostSimulationSchedule, RealModuleSchedulePlacesHookAfterMovementBeforeExtraction)
{
    ECS::SystemScheduleBuilder builder;
    Engine::Renderer::AddRenderingSystemsToSchedule(builder, nullptr);
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    PathfindingECS::AddPathfindingSystemsToSchedule(builder);
    ECS::SystemManager manager;
    builder.BuildAndRegisterWithWaves(manager);
    auto waveFor = [&](const char* name)
    {
        for (size_t w = 0; w < manager.GetExecutionPlan().Waves.size(); ++w)
            for (size_t index : manager.GetExecutionPlan().Waves[w].SystemIndices)
                if (std::string_view(manager.GetSequentialSystemName(index)) == name)
                    return w;
        return size_t(-1);
    };
    const auto late = waveFor("NativePostSimulation");
    ASSERT_NE(late, size_t(-1));
    EXPECT_LT(waveFor("TransformHierarchy"), late);
    EXPECT_LT(waveFor("NavigationMovementSystem"), late);
    EXPECT_LT(waveFor("NavigationPoseBlendSystem"), late);
    EXPECT_LT(waveFor("PhysicsWriteback"), late);
    EXPECT_LT(waveFor("CharacterControllerWriteback"), late);
    // The late hierarchy pass composes the children of what the writers moved before the hook reads them.
    ASSERT_NE(waveFor("TransformHierarchyLate"), size_t(-1));
    EXPECT_LT(waveFor("CharacterControllerWriteback"), waveFor("TransformHierarchyLate"));
    EXPECT_LT(waveFor("PhysicsWriteback"), waveFor("TransformHierarchyLate"));
    EXPECT_LT(waveFor("NavigationPoseBlendSystem"), waveFor("TransformHierarchyLate"));
    EXPECT_LT(waveFor("TransformHierarchyLate"), late);
    // The emitters start from what the hook moved.
    ASSERT_NE(waveFor("ParticleSimulation"), size_t(-1));
    EXPECT_LT(late, waveFor("ParticleSimulation"));
    EXPECT_GT(waveFor("RenderExtraction"), late);
    EXPECT_GT(waveFor("RenderGraphBuild"), late);
    ASSERT_NE(manager.GetSystem<NativePostSimulationSystem>(), nullptr);
    EXPECT_TRUE(manager.GetSystem<NativePostSimulationSystem>()->RequiresExclusiveUpdate());
}

constexpr size_t kNoWave = size_t(-1);

// The wave of the named system in the manager's plan, or kNoWave.
size_t WaveOfSystem(const ECS::SystemManager& manager, std::string_view name)
{
    const auto& waves = manager.GetExecutionPlan().Waves;
    for (size_t wave = 0; wave < waves.size(); ++wave)
        for (size_t index : waves[wave].SystemIndices)
            if (const char* systemName = manager.GetSequentialSystemName(index); systemName && name == systemName)
                return wave;
    return kNoWave;
}

// The schedule of the engine's rendering loop with no render services: the rendering module's systems, then the
// list that EngineCore::EnableRenderingLoop adds, with the audio systems when `audio` is set. Plugins add none here.
void AddEngineModuleSystems(ECS::SystemScheduleBuilder& builder, Audio::AudioSystem* audio = nullptr)
{
    Engine::Renderer::AddRenderingSystemsToSchedule(builder, nullptr);
    EngineCoreScheduleTestAccess::AddModuleSystemsToSchedule(builder, audio);
}

// The emitters cast rays against the physics world on the job workers. In the whole engine's schedule, only the far
// placement and the extraction run between their start and their end, and neither makes or destroys a body.
TEST(ParticleSimulationSchedule, OnlyTheFarPlacementAndTheExtractionRunBesideTheEmitters)
{
    AssetManager assets;
    Audio::AudioSystem audio(assets);
    ECS::SystemScheduleBuilder builder;
    AddEngineModuleSystems(builder, &audio);
    ECS::SystemManager manager;
    builder.BuildAndRegisterWithWaves(manager);
    const auto& waves = manager.GetExecutionPlan().Waves;
    const size_t start = WaveOfSystem(manager, "ParticleSimulation");
    const size_t reader = WaveOfSystem(manager, "RenderExtraction");
    ASSERT_NE(start, kNoWave);
    ASSERT_NE(reader, kNoWave);

    std::vector<std::string> names;
    for (size_t wave = start; wave <= reader; ++wave)
        for (const size_t index : waves[wave].SystemIndices)
            names.emplace_back(manager.GetSequentialSystemName(index));
    EXPECT_EQ(names, (std::vector<std::string>{"ParticleSimulation", "FarPlacement", "RenderExtraction"}));
    ASSERT_EQ(waves[reader].UpdateEnds.size(), 1u);
    EXPECT_STREQ(manager.GetSequentialSystemName(waves[reader].UpdateEnds.front()), "ParticleSimulation");
}

// The late pass writes the WorldTransform of the children of moved roots, and the schedule orders systems by
// declared edges only: it has no record of what a system reads. So the wave runner runs the late pass with no
// other system at the same time, also a system of a game module or a plug-in.
TEST(TransformHierarchyLateSchedule, TheLatePassRunsAlone)
{
    ECS::SystemScheduleBuilder builder;
    AddEngineModuleSystems(builder);
    ECS::SystemManager manager;
    builder.BuildAndRegisterWithWaves(manager);
    const size_t late = WaveOfSystem(manager, "TransformHierarchyLate");
    ASSERT_NE(late, kNoWave);

    const auto* system = manager.GetSystem<Engine::Renderer::TransformHierarchyLateSystem>();
    ASSERT_NE(system, nullptr);
    EXPECT_TRUE(system->RequiresExclusiveUpdate()) << "another system of the late pass's wave can run at the same time";
}

// The place of the named system in the manager's plan: its wave, then its place in the wave.
std::pair<size_t, size_t> PlaceOfSystem(const ECS::SystemManager& manager, std::string_view name)
{
    const size_t wave = WaveOfSystem(manager, name);
    if (wave == kNoWave)
        return {kNoWave, kNoWave};
    const std::vector<size_t>& slots = manager.GetExecutionPlan().Waves[wave].SystemIndices;
    const auto slot = std::find_if(slots.begin(), slots.end(), [&manager, name](size_t index) {
        return name == manager.GetSequentialSystemName(index);
    });
    return {wave, static_cast<size_t>(slot - slots.begin())};
}

// The systems that read WorldTransform for the drawn frame run after the late pass, so a child of a root that a
// writer moved is drawn, heard and lit where its root is. OceanExtraction and TerrainExtraction cannot: the physics
// step that the writebacks follow runs after them.
TEST(TransformHierarchyLateSchedule, TheDrawnFrameReadersRunAfterTheLatePass)
{
    AssetManager assets;
    Audio::AudioSystem audio(assets);
    ECS::SystemScheduleBuilder builder;
    AddEngineModuleSystems(builder, &audio);
    ECS::SystemManager manager;
    builder.BuildAndRegisterWithWaves(manager);
    const size_t late = WaveOfSystem(manager, "TransformHierarchyLate");
    ASSERT_NE(late, kNoWave);
    for (const char* reader : {"LensFlareExtraction", "NativePostSimulation", "ParticleSimulation", "RenderExtraction",
                               "NavigationDebugSystem", "AudioListener", "AudioEmitter", "DDGIVolume", "ReflectionProbe"})
    {
        const size_t wave = WaveOfSystem(manager, reader);
        ASSERT_NE(wave, kNoWave) << reader;
        EXPECT_GT(wave, late) << reader << " reads WorldTransform before the late pass writes it";
    }
}

// A game's OnPostSimulation can write the camera's WorldTransform for the drawn frame. The ears, the probe that the
// camera selects and the volume read it in the same frame: they run behind the hook, which runs with no other system.
TEST(TransformHierarchyLateSchedule, AudioAndLightReadThePosesThatThePostSimulationHookWrites)
{
    AssetManager assets;
    Audio::AudioSystem audio(assets);
    ECS::SystemScheduleBuilder builder;
    AddEngineModuleSystems(builder, &audio);
    ECS::SystemManager manager;
    builder.BuildAndRegisterWithWaves(manager);
    const auto hook = PlaceOfSystem(manager, "NativePostSimulation");
    ASSERT_NE(hook.first, kNoWave);
    for (const char* reader : {"AudioListener", "AudioEmitter", "DDGIVolume", "ReflectionProbe"})
    {
        ASSERT_NE(WaveOfSystem(manager, reader), kNoWave) << reader;
        EXPECT_GT(PlaceOfSystem(manager, reader), hook) << reader << " reads the pose of the last frame";
    }
}

// The sky, the probe and the ambient floor write one light feature, in this order. The probe adds and releases a view
// in the view registry, which takes no lock and which the volume, the extractions and package systems read: it runs with
// no other system, and before the extraction that feeds the view.
TEST(TransformHierarchyLateSchedule, TheProbeRunsAloneAfterTheSkyAndBeforeTheAmbientFloorAndExtraction)
{
    ECS::SystemScheduleBuilder builder;
    AddEngineModuleSystems(builder);
    ECS::SystemManager manager;
    builder.BuildAndRegisterWithWaves(manager);
    const size_t probe = WaveOfSystem(manager, "ReflectionProbe");
    ASSERT_NE(probe, kNoWave);
    EXPECT_LT(WaveOfSystem(manager, "SkyEnvironment"), probe);
    EXPECT_LT(probe, WaveOfSystem(manager, "AmbientLight"));
    EXPECT_LT(probe, WaveOfSystem(manager, "RenderExtraction"));
    const auto* system = manager.GetSystem<Engine::Renderer::ReflectionProbeSystem>();
    ASSERT_NE(system, nullptr);
    EXPECT_TRUE(system->RequiresExclusiveUpdate()) << "a system that reads the view list can run at the same time";
}

// Stands in for a system of another module under the name the schedule knows it by. Not final: the builder
// wraps it in a class that derives from it.
class ScheduleStandIn : public ECS::ISystem
{
public:
    const char* GetName() const override { return "ScheduleStandIn"; }
    void Update(ECS::World&, float32) override {}
};

// The wave of TransformHierarchyLate and the wave of `writer` when the writer is the only one in the schedule
// and sits behind two systems after the hierarchy: only the late pass's own edge orders it after the writer.
std::pair<size_t, size_t> LatePassAndWriterWaves(const char* writer)
{
    ECS::SystemScheduleBuilder builder;
    Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
    builder.Add<ScheduleStandIn>("FirstAfterHierarchy", ECS::SystemPhase::Extraction, 2, {"TransformHierarchy"});
    builder.Add<ScheduleStandIn>("SecondAfterHierarchy", ECS::SystemPhase::Extraction, 3, {"FirstAfterHierarchy"});
    builder.Add<ScheduleStandIn>(writer, ECS::SystemPhase::Extraction, 4, {"SecondAfterHierarchy"});
    ECS::SystemManager manager;
    builder.BuildAndRegisterWithWaves(manager);
    return {WaveOfSystem(manager, "TransformHierarchyLate"), WaveOfSystem(manager, writer)};
}

TEST(TransformHierarchyLateSchedule, RunsAfterThePhysicsWriteback)
{
    const auto [late, writer] = LatePassAndWriterWaves("PhysicsWriteback");
    ASSERT_NE(writer, kNoWave);
    EXPECT_GT(late, writer);
}

TEST(TransformHierarchyLateSchedule, RunsAfterTheCharacterControllerWriteback)
{
    const auto [late, writer] = LatePassAndWriterWaves("CharacterControllerWriteback");
    ASSERT_NE(writer, kNoWave);
    EXPECT_GT(late, writer);
}

TEST(TransformHierarchyLateSchedule, RunsAfterTheNavigationPoseBlend)
{
    const auto [late, writer] = LatePassAndWriterWaves("NavigationPoseBlendSystem");
    ASSERT_NE(writer, kNoWave);
    EXPECT_GT(late, writer);
}

size_t CountSimulationRuns(const ECS::SystemExecutionPlan& plan)
{
    size_t runs = 0u;
    bool inSimulation = false;
    for (const ECS::SystemExecutionPlan::Wave& wave : plan.Waves)
    {
        const bool isSimulation = (wave.Cadence == ECS::SystemCadence::Simulation);
        if (isSimulation && !inSimulation)
            ++runs;
        inSimulation = isSimulation;
    }
    return runs;
}

class FrameDeltaProbeSystem final : public ECS::ISystem
{
public:
    explicit FrameDeltaProbeSystem(float32* outDelta)
        : m_OutDelta(outDelta)
    {
    }
    const char* GetName() const override { return "FrameDeltaProbe"; }
    void Update(ECS::World&, float32 deltaTime) override
    {
        if (m_OutDelta)
            *m_OutDelta = deltaTime;
    }

private:
    float32* m_OutDelta = nullptr;
};

struct DilationProbeCalls
{
    float GameplayDelta = -1.0f;
    float RealDelta = -1.0f;
};
DilationProbeCalls s_DilationCalls;

int DilationFakeInitialize(uint64_t) { return 0; }
int DilationFakeTickFrame(float gameplayDelta, float realDelta)
{
    s_DilationCalls.GameplayDelta = gameplayDelta;
    s_DilationCalls.RealDelta = realDelta;
    return 0;
}
int DilationFakeTickSim(uint64_t, double) { return 0; }
int DilationFakeShutdown() { return 0; }

bool DilationFakeResolve(ManagedRunnerLink::InitializeFn& initialize,
                         ManagedRunnerLink::TickFrameFn& tickFrame,
                         ManagedRunnerLink::TickSimulationFn& tickSimulation,
                         ManagedRunnerLink::ShutdownFn& shutdown)
{
    initialize = &DilationFakeInitialize;
    tickFrame = &DilationFakeTickFrame;
    tickSimulation = &DilationFakeTickSim;
    shutdown = &DilationFakeShutdown;
    return true;
}

// Full default engine schedule (including navigation) has two simulation blocks:
// Block 1 steps spatial/AI/scripts/character/physics; PhysicsWriteback and NavigationSurfaceSystem
// bridge at Frame cadence; Block 2 steps navigation path solving and agent movement.
TEST(DefaultScheduleSimulationBlocks, FullEngineScheduleHasTwoSimulationBlocksWithExpectedOrder)
{
    ECS::SystemScheduleBuilder builder;
    AddEngineModuleSystems(builder);
    ECS::SystemManager manager;
    builder.BuildAndRegisterWithWaves(manager);

    const ECS::SystemExecutionPlan& plan = manager.GetExecutionPlan();
    ASSERT_TRUE(plan.IsValid());
    EXPECT_EQ(CountSimulationRuns(plan), 2u);

    const size_t spatialWave = WaveOfSystem(manager, "SpatialGridBuildSystem");
    const size_t nativeSimWave = WaveOfSystem(manager, "NativeSimulation");
    const size_t managedSimWave = WaveOfSystem(manager, "ManagedSimulation");
    const size_t enableStateWave = WaveOfSystem(manager, "DisabledInHierarchyStep");
    const size_t charCtrlWave = WaveOfSystem(manager, "CharacterController");
    const size_t eventsWave = WaveOfSystem(manager, "PhysicsEvents");
    const size_t physicsStepWave = WaveOfSystem(manager, "PhysicsStep");
    const size_t physicsWritebackWave = WaveOfSystem(manager, "PhysicsWriteback");
    const size_t navSurfaceWave = WaveOfSystem(manager, "NavigationSurfaceSystem");
    const size_t navPathWave = WaveOfSystem(manager, "NavigationPathfindingSystem");
    const size_t navMoveWave = WaveOfSystem(manager, "NavigationMovementSystem");

    ASSERT_NE(spatialWave, kNoWave);
    ASSERT_NE(nativeSimWave, kNoWave);
    ASSERT_NE(managedSimWave, kNoWave);
    ASSERT_NE(enableStateWave, kNoWave);
    ASSERT_NE(charCtrlWave, kNoWave);
    ASSERT_NE(eventsWave, kNoWave);
    ASSERT_NE(physicsStepWave, kNoWave);
    ASSERT_NE(physicsWritebackWave, kNoWave);
    ASSERT_NE(navSurfaceWave, kNoWave);
    ASSERT_NE(navPathWave, kNoWave);
    ASSERT_NE(navMoveWave, kNoWave);

    // It gives the poses that every other system of the step reads.
    const auto firstOfStep = std::ranges::find(plan.Waves, ECS::SystemCadence::Simulation, &ECS::SystemExecutionPlan::Wave::Cadence);
    ASSERT_NE(firstOfStep, plan.Waves.end());
    EXPECT_STREQ(manager.GetSequentialSystemName(firstOfStep->SystemIndices.front()), "StepPoseWriteback");

    EXPECT_LT(spatialWave, nativeSimWave);
    EXPECT_LT(nativeSimWave, managedSimWave);
    EXPECT_LT(managedSimWave, enableStateWave);
    EXPECT_LT(enableStateWave, charCtrlWave);
    EXPECT_LT(managedSimWave, eventsWave);
    EXPECT_LT(charCtrlWave, physicsStepWave);
    EXPECT_LT(eventsWave, physicsStepWave);
    EXPECT_LT(physicsStepWave, physicsWritebackWave);
    EXPECT_LT(physicsWritebackWave, navSurfaceWave);
    EXPECT_LT(navSurfaceWave, navPathWave);
    EXPECT_LT(navPathWave, navMoveWave);

    EXPECT_EQ(plan.Waves[physicsStepWave].Cadence, ECS::SystemCadence::Simulation);
    EXPECT_EQ(plan.Waves[physicsWritebackWave].Cadence, ECS::SystemCadence::Frame);
    EXPECT_EQ(plan.Waves[navSurfaceWave].Cadence, ECS::SystemCadence::Frame);
    EXPECT_EQ(plan.Waves[navPathWave].Cadence, ECS::SystemCadence::Simulation);
    EXPECT_EQ(plan.Waves[navMoveWave].Cadence, ECS::SystemCadence::Simulation);
}

constexpr uint64 kSpawnTick = 2u;

ECS::EntityHandle PlaceEntity(ECS::World& world, float64 x)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    Components::Transform pose{};
    pose.Position.X = x;
    world.AddComponentImmediate(entity, pose);
    world.AddComponentImmediate(entity, Components::WorldTransform{});
    return entity;
}

// A box in free fall that the calling step adds at `x`.
ECS::EntityHandle SpawnFallingBox(ECS::World& world, float64 x)
{
    const ECS::EntityHandle entity = PlaceEntity(world, x);
    world.AddComponentImmediate(entity, Components::PhysicsBody{});
    world.AddComponentImmediate(entity, Components::BoxColliderShape{});
    return entity;
}

struct FixedStepSpawner : ECS::SystemBase
{
    static inline ECS::EntityHandle Box;
    void OnFixedUpdate(ECS::World& world, float)
    {
        if (world.GetSimulationClock().GetTick() == kSpawnTick)
            Box = SpawnFallingBox(world, 0.0);
    }
};

// A simulation system after the physics writeback, so it runs in the second block of simulation systems.
class SecondBlockSpawner : public ECS::ISystem
{
  public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    const char* GetName() const override { return "SecondBlockSpawner"; }
    void Update(ECS::World& world, float32) override
    {
        if (world.GetSimulationClock().GetTick() == kSpawnTick)
            Box = SpawnFallingBox(world, 10.0);
    }
    ECS::EntityHandle Box;
};

// OnFixedUpdate runs before the physics step, so the body that it spawns moves in the same step. The second block of
// simulation systems runs after the physics steps of the frame, so its body moves from the next step.
TEST_F(NativePostSimulation, ABodyFromAFixedUpdateMovesInTheStepThatSpawnsIt)
{
    struct PhysicsWorldGuard
    {
        PhysicsWorldGuard() { PhysicsECS::PhysicsWorldService::Shutdown(); }
        ~PhysicsWorldGuard() { PhysicsECS::PhysicsWorldService::Shutdown(); }
    } physicsWorldGuard;

    ECS::World world;
    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<FixedStepSpawner>("FixedStepSpawner")));
    ns::StartUserSystems(world);
    ECS::SystemScheduleBuilder builder;
    builder.Add<NativeSimulationSystem>("NativeSimulation", ECS::SystemPhase::Early, 20, {});
    Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    builder.Add<SecondBlockSpawner>("SecondBlockSpawner", ECS::SystemPhase::Extraction, 8, {"PhysicsWriteback"});
    ECS::SystemManager manager;
    builder.BuildAndRegisterWithWaves(manager);
    ASSERT_EQ(CountSimulationRuns(manager.GetExecutionPlan()), 2u);
    RunFrame(world, manager, 0.0f);

    const float32 fixedStep = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
    const float32 stepGain = PhysicsECS::PhysicsWorldService::GetSettings().gravity.y * fixedStep;
    const auto fallenSteps = [&world, stepGain](ECS::EntityHandle box) {
        const Components::PhysicsBody& body = *world.GetComponent<Components::PhysicsBody>(box);
        return body.initialized
                   ? PhysicsECS::PhysicsWorldService::Get().GetLinearVelocity(body.body).y / stepGain
                   : 0.0f;
    };
    RunFrame(world, manager, 3.25f * fixedStep);
    ASSERT_EQ(world.GetSimulationClock().GetTick(), 3u);
    const ECS::EntityHandle secondBlockBox = manager.GetSystem<SecondBlockSpawner>()->Box;
    EXPECT_NEAR(fallenSteps(FixedStepSpawner::Box), 2.0f, 0.02f) << "the steps 2 and 3";
    EXPECT_EQ(fallenSteps(secondBlockBox), 0.0f) << "the physics steps of the frame ran before it";

    RunFrame(world, manager, fixedStep);
    ASSERT_EQ(world.GetSimulationClock().GetTick(), 4u);
    EXPECT_NEAR(fallenSteps(FixedStepSpawner::Box), 3.0f, 0.02f);
    EXPECT_NEAR(fallenSteps(secondBlockBox), 1.0f, 0.02f);
    ns::StopUserSystems(world);
}

// Calls a function after the physics step of each fixed step.
class AfterSolveSystem : public ECS::ISystem
{
  public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    using Function = void (*)();
    explicit AfterSolveSystem(Function function) : m_Function(function) {}
    const char* GetName() const override { return "AfterSolve"; }
    void Update(ECS::World&, float32) override
    {
        if (m_Function)
            m_Function();
    }

  private:
    Function m_Function;
};

// Runs a native user system on the engine's order of the passes that turn children off, the scripts and the physics.
template <typename TScript>
struct FixedStepRig
{
    explicit FixedStepRig(ManagedRunnerLink::TickSimulationFn managedStep = &DilationFakeTickSim,
                          AfterSolveSystem::Function afterSolve = nullptr)
    {
        s_ManagedStep = managedStep;
        PhysicsECS::PhysicsWorldService::Shutdown();
        PhysicsECS::RegisterPhysicsWorldHooks(World);
        EXPECT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<TScript>("FixedStepRigScript")));
        ns::StartUserSystems(World);
        ECS::SystemScheduleBuilder builder;
        Engine::Renderer::AddEnableStateToSchedule(builder);
        builder.Add<NativeSimulationSystem>("NativeSimulation", ECS::SystemPhase::Early, 20, {});
        builder.Add<ManagedSimulationBridge>(
            "ManagedSimulation", ECS::SystemPhase::Early, 21, {"NativeSimulation"},
            std::make_shared<ManagedRunnerLink>(ManagedRunnerOwner::Caller, nullptr, &Resolve));
        Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
        PhysicsECS::AddPhysicsSystemsToSchedule(builder);
        builder.Add<AfterSolveSystem>("AfterSolve", ECS::SystemPhase::Extraction, 6, {"PhysicsStep"}, afterSolve);
        builder.BuildAndRegisterWithWaves(Manager);
    }
    ~FixedStepRig()
    {
        ns::StopUserSystems(World);
        ns::ClearUserSystems();
        PhysicsECS::PhysicsWorldService::Shutdown();
    }

    void Frame(uint32 steps)
    {
        const float32 step = static_cast<float32>(World.GetSimulationClock().GetFixedDeltaSeconds());
        RunFrame(World, Manager, static_cast<float32>(steps) * step);
        ASSERT_EQ(World.GetSimulationClock().GetStepsThisFrame(), steps);
    }

    static bool Resolve(ManagedRunnerLink::InitializeFn& initialize, ManagedRunnerLink::TickFrameFn& tickFrame,
                        ManagedRunnerLink::TickSimulationFn& tickSimulation, ManagedRunnerLink::ShutdownFn& shutdown)
    {
        const bool resolved = DilationFakeResolve(initialize, tickFrame, tickSimulation, shutdown);
        tickSimulation = s_ManagedStep;
        return resolved;
    }

    static inline ManagedRunnerLink::TickSimulationFn s_ManagedStep = nullptr;
    ECS::World World;
    ECS::SystemManager Manager;
};

// The ways that a step turns a wall and a character off.
enum class SwitchWay : uint8
{
    Component, // the component of each
    Entity,    // each entity
    Parent,    // the door that is the parent of both
    Command,   // the door, through the command that Commands.SetEnabled of a C# OnFixedUpdate queues
};

// Turns the wall and the character off in step 1. Step 3 moves the door, their parent, and turns them on again.
struct FixedStepSwitch : ECS::SystemBase
{
    static constexpr uint32 kSteps = 6;
    static constexpr float64 kNewDoorX = 50.0;
    static constexpr float64 kHeroX = 5.0;

    static void Place(ECS::World& world)
    {
        Scene = &world;
        Door = PlaceEntity(world, 0.0);
        Wall = PlaceEntity(world, 0.0);
        Hero = PlaceEntity(world, kHeroX);
        Components::PhysicsBody wall{};
        wall.motionType = Physics::MotionType::Static;
        world.AddComponentImmediate(Wall, wall);
        world.AddComponentImmediate(Wall, Components::BoxColliderShape{});
        world.AddComponentImmediate(Hero, Components::CharacterController{});
        world.AddComponentImmediate(Wall, Components::Parent{Door});
        world.AddComponentImmediate(Hero, Components::Parent{Door});
        Step = kSteps;
        InSolve = {};
    }
    // What the physics world holds, in bits: 1 the wall, 2 the character.
    static uint32 InPhysics()
    {
        const Physics::PhysicsWorld& physics = PhysicsECS::PhysicsWorldService::Get();
        const Physics::BodyHandle wall = WallBody();
        const Physics::CharacterHandle hero = HeroCharacter();
        return (wall.IsValid() && physics.IsBodyValid(wall) ? 1u : 0u) |
               (hero.IsValid() && physics.IsCharacterValid(hero) ? 2u : 0u);
    }
    static Physics::BodyHandle WallBody() { return Scene->GetComponent<Components::PhysicsBody>(Wall)->body; }
    static Physics::CharacterHandle HeroCharacter()
    {
        return Scene->GetComponent<Components::CharacterController>(Hero)->character;
    }

    void OnFixedUpdate(ECS::World& world, float)
    {
        ++Step;
        if (Step == 3u)
            world.GetComponentForWrite<Components::Transform>(Door)->Position.X = kNewDoorX;
        if (Way != SwitchWay::Command && (Step == 1u || Step == 3u))
            SetOn(world, Step == 3u);
    }
    static void SetOn(ECS::World& world, bool isOn)
    {
        if (Way == SwitchWay::Component)
        {
            ECS::Entity(&world, Wall).SetEnabled<Components::PhysicsBody>(isOn);
            ECS::Entity(&world, Hero).SetEnabled<Components::CharacterController>(isOn);
        }
        else if (Way == SwitchWay::Entity)
        {
            world.SetEntityEnabledImmediate(Wall, isOn);
            world.SetEntityEnabledImmediate(Hero, isOn);
        }
        else
        {
            world.SetEntityEnabledImmediate(Door, isOn);
        }
    }
    // The C# simulation systems of the step, which run after OnFixedUpdate of the native ones.
    static int ManagedStep(uint64_t, double)
    {
        if (Way == SwitchWay::Command && (Step == 1u || Step == 3u))
        {
            ECS::Command command;
            command.type = ECS::Command::SET_ENTITY_ENABLED;
            command.entity = Door;
            command.entityEnabled = Step == 3u;
            EXPECT_TRUE(Scene->TryPushCommand(std::move(command)));
        }
        return 0;
    }

    static void AfterSolve()
    {
        if (Step >= 1u && Step <= kSteps)
            InSolve[Step - 1u] = InPhysics();
    }

    static inline ECS::World* Scene = nullptr;
    static inline ECS::EntityHandle Door;
    static inline ECS::EntityHandle Wall;
    static inline ECS::EntityHandle Hero;
    static inline SwitchWay Way = SwitchWay::Component;
    static inline uint32 Step = kSteps; // the last step that ran; the test sets it to 0 to start the switches
    static inline std::array<uint32, kSteps> InSolve{}; // InPhysics in the solve of each step
};

// What a step turns off is not in the solve of that step or of a later one, also a child of what it turned off, and a
// later step can place it and turn it on again. A command applies at the end of its step, so it does the same one step
// later. The number of steps in a frame changes nothing.
TEST_F(NativePostSimulation, WhatAStepTurnsOffLeavesThePhysicsWorldBeforeTheNextSolve)
{
    using Held = std::array<uint32, FixedStepSwitch::kSteps>;
    for (const SwitchWay way : {SwitchWay::Component, SwitchWay::Entity, SwitchWay::Parent, SwitchWay::Command})
        for (const uint32 stepsPerFrame : {1u, 3u})
        {
            SCOPED_TRACE(::testing::Message()
                         << "way " << static_cast<int>(way) << ", steps in a frame " << stepsPerFrame);
            FixedStepSwitch::Way = way;
            FixedStepRig<FixedStepSwitch> rig(&FixedStepSwitch::ManagedStep, &FixedStepSwitch::AfterSolve);
            FixedStepSwitch::Place(rig.World);
            for (const uint32 steps : {0u, 0u, 1u, 1u})
                rig.Frame(steps);
            ASSERT_EQ(FixedStepSwitch::InPhysics(), 3u);

            FixedStepSwitch::Step = 0u;
            Physics::BodyHandle rebuilt{};
            while (FixedStepSwitch::Step <= FixedStepSwitch::kSteps)
            {
                rig.Frame(stepsPerFrame);
                if (FixedStepSwitch::Step >= 3u && !rebuilt.IsValid() && FixedStepSwitch::InPhysics() == 3u)
                    rebuilt = FixedStepSwitch::WallBody();
            }
            EXPECT_EQ(FixedStepSwitch::InSolve,
                      (way == SwitchWay::Command ? Held{3u, 0u, 0u, 3u, 3u, 3u} : Held{0u, 0u, 3u, 3u, 3u, 3u}));
            EXPECT_EQ(FixedStepSwitch::InPhysics(), 3u);
            EXPECT_EQ(FixedStepSwitch::WallBody(), rebuilt) << "the frames after the switch keep what the step built";
            const Physics::PhysicsWorld& physics = PhysicsECS::PhysicsWorldService::Get();
            EXPECT_NEAR(physics.GetBodyTransform(FixedStepSwitch::WallBody()).position.X, FixedStepSwitch::kNewDoorX,
                        1.0e-4);
            EXPECT_NEAR(physics.GetCharacterTransform(FixedStepSwitch::HeroCharacter()).position.X,
                        FixedStepSwitch::kNewDoorX + FixedStepSwitch::kHeroX, 1.0e-4);
        }
}

// Puts a new box and a box of the world under a door that is off.
struct FixedStepFiller : ECS::SystemBase
{
    void OnFixedUpdate(ECS::World& world, float)
    {
        if (!Door.IsValid() || Spawned.IsValid())
            return;
        Spawned = SpawnFallingBox(world, 10.0);
        world.AddComponentImmediate(Spawned, Components::Parent{Door});
        *world.GetComponentForWrite<Components::Parent>(Moved) = Components::Parent{Door};
    }
    static inline ECS::EntityHandle Door;
    static inline ECS::EntityHandle Moved;
    static inline ECS::EntityHandle Spawned;
};

TEST_F(NativePostSimulation, WhatAStepPutsUnderAParentThatIsOffIsOffInThatStep)
{
    for (const uint32 stepsPerFrame : {1u, 3u})
    {
        SCOPED_TRACE(stepsPerFrame);
        FixedStepFiller::Door = {};
        FixedStepFiller::Spawned = {};
        FixedStepRig<FixedStepFiller> rig;
        const ECS::EntityHandle door = PlaceEntity(rig.World, 0.0);
        const ECS::EntityHandle room = PlaceEntity(rig.World, 0.0);
        FixedStepFiller::Moved = SpawnFallingBox(rig.World, 5.0);
        rig.World.AddComponentImmediate(FixedStepFiller::Moved, Components::Parent{room});
        rig.World.SetEntityEnabledImmediate(door, false);
        for (const uint32 steps : {0u, 0u, 1u})
            rig.Frame(steps);
        ASSERT_TRUE(rig.World.GetComponent<Components::PhysicsBody>(FixedStepFiller::Moved)->initialized);

        FixedStepFiller::Door = door;
        rig.Frame(stepsPerFrame);
        for (const ECS::EntityHandle box : {FixedStepFiller::Spawned, FixedStepFiller::Moved})
        {
            EXPECT_FALSE(ECS::Entity(&rig.World, box).IsEnabledInHierarchy());
            EXPECT_FALSE(rig.World.GetComponent<Components::PhysicsBody>(box)->initialized);
        }
    }
}

// Puts its target at X and turns it on in the next step.
struct FixedStepTurnOn : ECS::SystemBase
{
    void OnFixedUpdate(ECS::World& world, float)
    {
        if (!Target.IsValid())
            return;
        world.GetComponentForWrite<Components::Transform>(Target)->Position.X = X;
        world.SetEntityEnabledImmediate(std::exchange(Target, {}), true);
    }
    static inline ECS::EntityHandle Target;
    static inline float64 X = 0.0;
};

// A child that gives its collider to the body of its parent is on again in the step that turns the parent on, so the
// body is built with that collider.
TEST_F(NativePostSimulation, ABodyThatAStepTurnsOnHasTheColliderOfItsChild)
{
    for (const uint32 stepsPerFrame : {1u, 3u})
    {
        SCOPED_TRACE(stepsPerFrame);
        FixedStepRig<FixedStepTurnOn> rig;
        const ECS::EntityHandle body = SpawnFallingBox(rig.World, 0.0);
        rig.World.GetComponentForWrite<Components::PhysicsBody>(body)->motionType = Physics::MotionType::Static;
        const ECS::EntityHandle part = PlaceEntity(rig.World, 10.0);
        rig.World.AddComponentImmediate(part, Components::BoxColliderShape{});
        rig.World.AddComponentImmediate(part, Components::PhysicsColliderOwner{body});
        rig.World.AddComponentImmediate(part, Components::Parent{body});
        const auto isPartHit = [] {
            Physics::BoxOverlapQuery query;
            query.center = {10.0, 0.0, 0.0};
            std::vector<Physics::OverlapResult> hits;
            return PhysicsECS::PhysicsWorldService::Get().BoxOverlap(query, hits);
        };
        for (const uint32 steps : {0u, 0u, 1u})
            rig.Frame(steps);
        ASSERT_TRUE(isPartHit());
        rig.World.SetEntityEnabledImmediate(body, false);
        rig.Frame(1u);
        ASSERT_FALSE(isPartHit());

        FixedStepTurnOn::Target = body;
        FixedStepTurnOn::X = 0.0;
        rig.Frame(stepsPerFrame);
        EXPECT_TRUE(isPartHit());
    }
}

// The child of a root that a step places and turns on is on in that step, and its body starts at the new place.
TEST_F(NativePostSimulation, AChildOfARootThatAStepPlacesAndTurnsOnStartsAtItsNewPlace)
{
    for (const Physics::MotionType motion :
         {Physics::MotionType::Dynamic, Physics::MotionType::Static, Physics::MotionType::Kinematic})
        for (const uint32 stepsPerFrame : {1u, 3u})
        {
            SCOPED_TRACE(::testing::Message()
                         << "motion type " << static_cast<int>(motion) << ", steps in a frame " << stepsPerFrame);
            FixedStepRig<FixedStepTurnOn> rig;
            const ECS::EntityHandle root = PlaceEntity(rig.World, 0.0);
            const ECS::EntityHandle child = SpawnFallingBox(rig.World, 2.0);
            auto* settings = rig.World.GetComponentForWrite<Components::PhysicsBody>(child);
            settings->motionType = motion;
            settings->gravityScale = 0.0f;
            rig.World.AddComponentImmediate(child, Components::Parent{root});
            for (const uint32 steps : {0u, 0u, 1u})
                rig.Frame(steps);
            rig.World.SetEntityEnabledImmediate(root, false);
            rig.Frame(1u);
            ASSERT_FALSE(rig.World.GetComponent<Components::PhysicsBody>(child)->initialized);

            FixedStepTurnOn::Target = root;
            FixedStepTurnOn::X = 50.0;
            rig.Frame(stepsPerFrame);
            const auto& physics = PhysicsECS::PhysicsWorldService::Get();
            const Components::PhysicsBody& body = *rig.World.GetComponent<Components::PhysicsBody>(child);
            ASSERT_TRUE(body.initialized);
            EXPECT_NEAR(physics.GetBodyTransform(body.body).position.X, 52.0, 1.0e-4);
            EXPECT_NEAR(physics.GetLinearVelocity(body.body).Length(), 0.0f, 1.0e-3f) << "the body was swept";
            EXPECT_NEAR(rig.World.GetComponent<Components::Transform>(child)->Position.X, 2.0, 1.0e-4);
        }
}

// Drift dilation scales gameplay frame time identically for native OnUpdate, C# frame systems,
// and engine Frame-cadence Gameplay systems.
TEST(DriftDilationParity, NativeOnUpdateManagedFrameAndEngineFrameShareDilatedDelta)
{
    ns::ClearUserSystems();
    Probe nativeProbe;
    const ns::ScopedUserSystem registration(nativeProbe, kProbeType);

    ECS::World world;
    ASSERT_TRUE(world.GetSimulationClock().SetDriftDilation(1.25));

    float32 engineFrameDelta = -1.0f;
    s_DilationCalls = {};
    ECS::SystemManager systems;
    systems.AddSystem<FrameDeltaProbeSystem>(&engineFrameDelta);
    auto link = std::make_shared<ManagedRunnerLink>(ManagedRunnerOwner::Caller, nullptr, &DilationFakeResolve);
    systems.AddSystem<ManagedSystemBridge>(link);

    constexpr float32 kRawFrameDelta = 0.02f;
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, kRawFrameDelta);
    systems.Update(world, kRawFrameDelta);
    ns::StopUserSystems(world);

    constexpr float32 kExpectedDilated = kRawFrameDelta * 1.25f;
    EXPECT_NEAR(nativeProbe.LastUpdateDelta, kExpectedDilated, 1e-6f);
    EXPECT_NEAR(engineFrameDelta, kExpectedDilated, 1e-6f);
    EXPECT_NEAR(s_DilationCalls.GameplayDelta, kExpectedDilated, 1e-6f);
    EXPECT_NEAR(s_DilationCalls.RealDelta, kRawFrameDelta, 1e-6f);
}
} // namespace
