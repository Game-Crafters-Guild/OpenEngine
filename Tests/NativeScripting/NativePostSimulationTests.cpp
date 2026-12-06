#include <gtest/gtest.h>

#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/SystemScheduling.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "ECSModules/Rendering/Systems/TransformHierarchyLateSystem.h"
#include "GameSDK/System.h"
#include "NativeScripting/NativeScriptingABI.h"
#include "PathfindingECS/Systems/RegisterPathfindingSystems.h"
#include "PhysicsECS/Systems/RegisterPhysicsSystems.h"
#include "Scripting/NativePostSimulationSystem.h"

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

using namespace GameEngine;
namespace ns = GameEngine::NativeScripting;

namespace GameEngine
{
// Reaches the module list that EngineCore::EnableRenderingLoop adds, with no render services and no audio.
struct EngineCoreScheduleTestAccess
{
    static void AddModuleSystemsToSchedule(ECS::SystemScheduleBuilder& schedule)
    {
        EngineCore::AddModuleSystemsToSchedule(schedule, nullptr, nullptr);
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
    const char* Name() const override { return "PostProbe"; }
    bool HasPostSimulation() const override { return true; }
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

class NativePostSimulation : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        ns::ClearUserSystems();
        ns::SetActiveRegistrationModule({});
    }
    void TearDown() override
    {
        ns::ClearUserSystems();
        ns::SetActiveRegistrationModule({});
    }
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
    ECS::UserSystemAdapter<AdapterProbe> late("AdapterProbe");
    ECS::UserSystemAdapter<OldStyleSystem> old("OldStyleSystem");
    EXPECT_TRUE(late.HasPostSimulation());
    EXPECT_FALSE(old.HasPostSimulation());
    EXPECT_EQ(GE_USERMODULE_ABI_VERSION, 3u);
    AdapterProbe::Posts = 0;
    ns::RegisterUserSystem(&late);
    ns::RegisterUserSystem(&old);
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
    ns::RegisterUserSystem(&probe);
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
    ns::RegisterUserSystem(&probe);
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
    ns::RegisterUserSystem(&probe);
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
    ns::SetActiveRegistrationModule("Project");
    ns::RegisterUserSystem(&project);
    ns::SetActiveRegistrationModule("Package");
    ns::RegisterUserSystem(&package);
    ns::SetActiveRegistrationModule({});
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, .1f);
    ns::ClearUserSystems("Package");
    ns::SetActiveRegistrationModule("Package");
    ns::RegisterUserSystem(&replacement);
    ns::SetActiveRegistrationModule({});
    EXPECT_FALSE(ns::PostSimulateUserSystems(world));
    ns::TickUserSystems(world, .1f);
    EXPECT_TRUE(ns::PostSimulateUserSystems(world));
    EXPECT_EQ(project.Posts, 1);
    EXPECT_EQ(package.Posts, 0);
    EXPECT_EQ(replacement.Posts, 1);
}

TEST_F(NativePostSimulation, ThrowingLateHookKeepsTheGuardAndDoesNotReplay)
{
    ECS::World world;
    Probe throwing, healthy;
    throwing.ThrowPost = true;
    ns::RegisterUserSystem(&throwing);
    ns::RegisterUserSystem(&healthy);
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
    ECS::UserSystemAdapter<DeferredProbe> adapter("DeferredProbe");
    ns::RegisterUserSystem(&adapter);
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
    ECS::UserSystemAdapter<OldStyleSystem> old("OldStyleSystem");
    ns::RegisterUserSystem(&old);
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, .1f);
    EXPECT_FALSE(ns::PostSimulateUserSystems(world));
    EXPECT_FALSE(ns::PostSimulateUserSystems(world));
}

TEST_F(NativePostSimulation, ThrowingCapabilityQueryKeepsTheCrashGuard)
{
    struct ThrowingCapability : Probe
    {
        bool HasPostSimulation() const override { throw std::runtime_error("capability test"); }
    } bad;
    ECS::World world;
    Probe healthy;
    ns::RegisterUserSystem(&bad);
    ns::RegisterUserSystem(&healthy);
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, .1f);
    bool dispatched = false;
    EXPECT_NO_THROW(dispatched = ns::PostSimulateUserSystems(world));
    EXPECT_TRUE(dispatched);
    EXPECT_EQ(bad.Posts, 0);
    EXPECT_EQ(healthy.Posts, 1);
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
    EXPECT_LT(waveFor("TransformHierarchyLate"), waveFor("ParticleSimulation"));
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

// The schedule of the engine's rendering loop with no render services and no audio: the rendering module's
// systems, then the list that EngineCore::EnableRenderingLoop adds. Plugins add none here.
void AddEngineModuleSystems(ECS::SystemScheduleBuilder& builder)
{
    Engine::Renderer::AddRenderingSystemsToSchedule(builder, nullptr);
    EngineCoreScheduleTestAccess::AddModuleSystemsToSchedule(builder);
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

// The systems that read WorldTransform for the drawn frame run after the late pass, so a child of a root that a
// writer moved is drawn where its root is. OceanExtraction and TerrainExtraction cannot: the physics step that
// the writebacks follow runs after them.
TEST(TransformHierarchyLateSchedule, TheDrawnFrameReadersRunAfterTheLatePass)
{
    ECS::SystemScheduleBuilder builder;
    AddEngineModuleSystems(builder);
    ECS::SystemManager manager;
    builder.BuildAndRegisterWithWaves(manager);
    const size_t late = WaveOfSystem(manager, "TransformHierarchyLate");
    ASSERT_NE(late, kNoWave);
    for (const char* reader : {"LensFlareExtraction", "NativePostSimulation", "ParticleSimulation", "RenderExtraction",
                               "NavigationDebugSystem"})
    {
        const size_t wave = WaveOfSystem(manager, reader);
        ASSERT_NE(wave, kNoWave) << reader;
        EXPECT_GT(wave, late) << reader << " reads WorldTransform before the late pass writes it";
    }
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
} // namespace
