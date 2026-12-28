// The particle update that ends at its first reader: the emitters simulate while other systems run, a busy pool leaves
// them to the end of the update, and a world, an entity or a state that goes before the end takes nothing with it.

#include "Components/Rendering/Particles.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SystemScheduling.h"
#include "ECS/Systems.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "HangGuard.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Jobs/HeldWorkers.h"
#include "ParticleSimulationTestSupport.h"
#include "Particles/ParticleProcessor/ParticleProcessorRegistry.h"
#include "Particles/Processors/ParticleDragProcessor.h"
#include "Particles/Systems/ParticleSimulationSystem.h"
#include "PathfindingECS/Systems/RegisterPathfindingSystems.h"
#include "PhysicsECS/Systems/RegisterPhysicsSystems.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Components;
using namespace GameEngine::Testing;
using GameEngine::Tests::HeldWorkers;
using GameEngine::Tests::HoldsBeforeHangGuard;
using Particles::ParticleSimulationSystem;
using Particles::ParticleUpdateEnd;

// An assignment to a state with a pending update would free emitters that the workers write.
static_assert(!std::is_move_assignable_v<Particles::ParticleWorldState>);

namespace
{
constexpr float kFrame = 1.0f / 30.0f;
constexpr size_t kWorkers = 3;
constexpr uint32 kEmitters = 6;
constexpr uint32 kParticles = 256;
// The longest time that one side of a hold waits for the other one. It ends the wait of a test that fails.
constexpr std::chrono::seconds kLongestWait{10};

// Where the emitters that run the processor "test.hold" wait until the test lets them go on.
class Hold
{
  public:
    void Close()
    {
        const std::lock_guard lock(m_Mutex);
        m_Closed = true;
        m_Inside = 0;
        m_Left = 0;
    }

    void Open()
    {
        {
            const std::lock_guard lock(m_Mutex);
            m_Closed = false;
        }
        m_Changed.notify_all();
    }

    // The emitter's side.
    void Enter()
    {
        std::unique_lock lock(m_Mutex);
        if (!m_Closed)
            return;
        ++m_Inside;
        m_Changed.notify_all();
        if (!m_Changed.wait_for(lock, kLongestWait, [this] { return !m_Closed; }))
            m_Closed = false;
        ++m_Left;
    }

    // Whether an emitter is inside a closed hold now or comes in time.
    bool HoldsAnEmitter()
    {
        std::unique_lock lock(m_Mutex);
        return m_Changed.wait_for(lock, kLongestWait, [this] { return m_Inside > 0 || !m_Closed; }) && m_Closed;
    }

    // Whether every emitter that came in went on.
    bool IsEmpty()
    {
        const std::lock_guard lock(m_Mutex);
        return m_Left == m_Inside;
    }

  private:
    std::mutex m_Mutex;
    std::condition_variable m_Changed;
    bool m_Closed = false;
    uint32 m_Inside = 0;
    uint32 m_Left = 0;
};
Hold g_Hold;

// The JSON of the update processor "test.hold", registered at the first call.
std::string HoldProcessor()
{
    static const bool registered = []
    {
        auto hold = Particles::ParticleDragProcessor();
        hold.Id = "test.hold";
        hold.Execute = [](Particles::ParticleProcessorContext&) { g_Hold.Enter(); };
        return Particles::ParticleProcessorRegistry::Register(hold);
    }();
    EXPECT_TRUE(registered);
    return R"(,{"type":"test.hold","id":3,"stage":"update"})";
}

// The engine's schedule with no render services, as in a world that nothing draws. Only the systems in kUnderTest run:
// the other ones need an engine.
class EngineSchedule
{
  public:
    static constexpr std::array<std::string_view, 2> kUnderTest{"ParticleSimulation", "RenderExtraction"};

    // `addSystems` adds the test's own systems to the builder; they run too.
    template <typename AddSystems>
    EngineSchedule(AssetManager& assets, const AddSystems& addSystems)
    {
        ECS::SystemScheduleBuilder builder;
        Engine::Renderer::AddRenderingSystemsToSchedule(builder, nullptr);
        PhysicsECS::AddPhysicsSystemsToSchedule(builder);
        PathfindingECS::AddPathfindingSystemsToSchedule(builder);
        builder.BuildAndRegisterWithWaves(Manager);
        for (size_t slot = 0; slot < Manager.GetSequentialSystemCount(); ++slot)
            if (const std::string_view name = Manager.GetSequentialSystemName(slot);
                std::ranges::find(kUnderTest, name) == kUnderTest.end())
                Manager.SetSystemEnabledByName(std::string(name), false);
        addSystems(builder);
        builder.BuildAndRegisterWithWaves(Manager);
        State = Manager.GetSystem<ParticleSimulationSystem>()->State();
        State->Assets = &assets;
    }
    explicit EngineSchedule(AssetManager& assets) : EngineSchedule(assets, [](ECS::SystemScheduleBuilder&) {}) {}

    // Runs one frame, which must end each update that it starts. Returns the count of the updates that it started.
    uint64 Step()
    {
        const uint64 before = State->Frame;
        Manager.Update(World, kFrame);
        EXPECT_FALSE(State->IsUpdatePending()) << "the frame left its update open";
        return State->Frame - before;
    }

    uint64 Step(uint32 frames)
    {
        uint64 updates = 0;
        for (uint32 frame = 0; frame < frames; ++frame)
            updates += Step();
        return updates;
    }

    JobSystem::WorkStealingThreadPool Pool{kWorkers};
    ECS::SystemManager Manager{&Pool};
    ECS::World World{&Pool};
    std::shared_ptr<Particles::ParticleWorldState> State;
};

// Records whether an update of the particle simulation is pending when it runs.
class PendingUpdateProbe : public ECS::ISystem
{
  public:
    explicit PendingUpdateProbe(std::atomic<bool>* sawOne) : m_SawOne(sawOne) {}
    const char* GetName() const override { return "PendingUpdateProbe"; }
    void Update(ECS::World&, float32) override
    {
        if (State->IsUpdatePending())
            *m_SawOne = true;
    }

    static inline std::shared_ptr<Particles::ParticleWorldState> State;

  private:
    std::atomic<bool>* m_SawOne;
};

class ParticleUpdateEndTest : public ParticleSimulationSystemTest
{
  protected:
    // kEmitters emitters with kParticles particles each, alive after the first update.
    std::vector<ECS::EntityHandle> FillWorld(ECS::World& world, const std::string& processors = {})
    {
        std::vector<ECS::EntityHandle> emitters;
        for (uint32 index = 0; index < kEmitters; ++index)
            emitters.push_back(AddEmitter(world, kParticles, 10.0f, processors));
        return emitters;
    }
};
} // namespace

// The engine's schedule: an emitter is inside its simulation while another system of the frame runs on the thread of
// the ECS update. The results are in the world when the systems have run, also when nothing draws.
TEST_F(ParticleUpdateEndTest, TheEmittersSimulateWhileOtherSystemsRun)
{
    EngineSchedule schedule(Assets);
    const auto emitters = FillWorld(schedule.World, HoldProcessor());
    schedule.Step();
    ASSERT_EQ(schedule.State->LiveParticles, kEmitters * kParticles);

    static bool sawAnEmitter;
    sawAnEmitter = false;
    schedule.Manager.SetUpdateRunner(
        [](const char* name, ECS::ISystem& system, ECS::World& world, float32 deltaTime)
        {
            if (std::string_view(name) == "RenderExtraction")
            {
                sawAnEmitter = g_Hold.HoldsAnEmitter();
                g_Hold.Open();
            }
            system.Update(world, deltaTime);
        });
    g_Hold.Close();
    schedule.Step();
    EXPECT_TRUE(sawAnEmitter) << "the simulation ended before the next system started";
    for (const ECS::EntityHandle emitter : emitters)
        EXPECT_EQ(schedule.World.GetComponent<ParticlePlayback>(emitter)->SimulatedSteps, 1u);
}

// The name of the simulation switches it off and on.
TEST_F(ParticleUpdateEndTest, TheNameSwitchesTheSimulation)
{
    EngineSchedule schedule(Assets);
    FillWorld(schedule.World);
    EXPECT_EQ(schedule.Step(3), 3u);
    ASSERT_TRUE(schedule.Manager.SetSystemEnabledByName("ParticleSimulation", false));
    EXPECT_EQ(schedule.Step(4), 0u);
    ASSERT_TRUE(schedule.Manager.SetSystemEnabledByName("ParticleSimulation", true));
    EXPECT_EQ(schedule.Step(2), 2u);
}

// The name of the simulation sets its rate. Each update ends in its own frame, also when the extraction, its first
// reader, runs at another rate or not at all.
TEST_F(ParticleUpdateEndTest, TheNameSetsTheRateAndEachUpdateEndsInItsFrame)
{
    EngineSchedule schedule(Assets);
    FillWorld(schedule.World);
    EXPECT_EQ(schedule.Step(6), 6u);
    ASSERT_TRUE(schedule.Manager.SetSystemEveryNFramesByName("ParticleSimulation", 3));
    EXPECT_EQ(schedule.Step(12), 4u);
    ASSERT_TRUE(schedule.Manager.SetSystemEveryNFramesByName("RenderExtraction", 2));
    EXPECT_EQ(schedule.Step(12), 4u);
    ASSERT_TRUE(schedule.Manager.SetSystemEnabledByName("RenderExtraction", false));
    EXPECT_EQ(schedule.Step(12), 4u);
    ASSERT_TRUE(schedule.Manager.SetSystemEveryNFramesByName("ParticleSimulation", 1));
    EXPECT_EQ(schedule.Step(6), 6u);
}

// The workers cast rays against the physics world, so no system that could make or destroy a body runs while an update
// is pending: one with its own place in the schedule runs before the start, one that depends on the simulation runs
// after the end.
TEST_F(ParticleUpdateEndTest, AnotherSystemRunsBeforeTheStartOrAfterTheEnd)
{
    std::atomic<bool> sawOne = false;
    EngineSchedule schedule(Assets,
                            [&sawOne](ECS::SystemScheduleBuilder& builder)
                            {
                                for (const char* earlier : {"NativePostSimulation", "FarPlacement", "ParticleSimulation"})
                                    builder.Add<PendingUpdateProbe>(std::string("After") + earlier,
                                                                    ECS::SystemPhase::Extraction, 6,
                                                                    {earlier}, &sawOne);
                            });
    PendingUpdateProbe::State = schedule.State;
    FillWorld(schedule.World);
    EXPECT_EQ(schedule.Step(4), 4u);
    PendingUpdateProbe::State.reset();
    EXPECT_FALSE(sawOne) << "a system ran between the start and the end of an update";
}

// Workers that are busy all the time leave each emitter to the end of the update, which then waits for nobody. Workers
// that are free leave it none. A budget below the Amounts makes one unit of all emitters.
TEST_F(ParticleUpdateEndTest, TheEndSimulatesOnlyWhatNoWorkerTook)
{
    // The short budget feeds the first four emitters. The others rest.
    struct Case
    {
        uint32 MaxParticles;
        uint32 Units;
        uint32 Ticking;
    };
    for (const auto [maxParticles, units, ticking] : {Case{65536u, kEmitters, kEmitters}, Case{1000u, 1u, 4u}})
    {
        SCOPED_TRACE("a budget of " + std::to_string(maxParticles) + " particles");
        const uint32 live = std::min(maxParticles, kEmitters * kParticles);
        JobSystem::WorkStealingThreadPool pool(kWorkers);
        ECS::World world(&pool);
        const auto emitters = FillWorld(world);
        world.AddComponentImmediate(emitters[0], ParticleWorldSettings{maxParticles});
        ParticleSimulationSystem system(NewState(), ParticleUpdateEnd::AtFirstReader);
        auto& state = *system.State();
        system.Update(world, kFrame);
        system.EndUpdate(world);
        ASSERT_EQ(state.LiveParticles, live);

        {
            HeldWorkers held(pool);
            system.Update(world, kFrame);
            EXPECT_TRUE(state.IsUpdatePending());
            system.EndUpdate(world);
        }
        EXPECT_EQ(state.LastJoin.UnitsOnCaller, units);
        EXPECT_FALSE(state.LastJoin.Waited);
        EXPECT_EQ(state.EmittersTicked, ticking);

        ASSERT_TRUE(HoldsBeforeHangGuard([&pool] { return pool.GetPendingTasksApprox() == 0; }));
        system.Update(world, kFrame);
        ASSERT_TRUE(HoldsBeforeHangGuard([&pool] { return pool.GetPendingTasksApprox() == 0; }));
        system.EndUpdate(world);
        EXPECT_EQ(state.LastJoin.UnitsOnCaller, 0u);
        EXPECT_FALSE(state.LastJoin.Waited);
        EXPECT_EQ(state.EmittersTicked, ticking);
        EXPECT_EQ(state.LiveParticles, live);
    }
}

// A clear of the world gives its handles to new entities. An update that was pending reports nothing to them.
TEST_F(ParticleUpdateEndTest, AClearedWorldGetsNoResultOfThePendingUpdate)
{
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    ECS::World world(&pool);
    const auto before = FillWorld(world);
    ParticleSimulationSystem system(NewState(), ParticleUpdateEnd::AtFirstReader);
    auto& state = *system.State();
    system.Update(world, kFrame);
    system.EndUpdate(world);
    system.Update(world, kFrame);
    world.Clear();
    const auto after = FillWorld(world);
    ASSERT_EQ(after, before) << "the new entities must take the handles again";

    system.EndUpdate(world);
    EXPECT_FALSE(state.IsUpdatePending());
    EXPECT_TRUE(state.Showing.empty());
    EXPECT_EQ(state.LiveParticles, 0u);
    for (const ECS::EntityHandle emitter : after)
        EXPECT_EQ(world.GetComponent<ParticlePlayback>(emitter)->LiveCount, 0u);

    system.Update(world, kFrame);
    system.EndUpdate(world);
    EXPECT_EQ(state.LiveParticles, kEmitters * kParticles);
    EXPECT_EQ(state.Showing.size(), kEmitters);
}

// A system between the start and the end destroys one emitter and takes the ParticlePlayback of another one. The first
// one is not drawn, neither gets a report, and the others get theirs.
TEST_F(ParticleUpdateEndTest, AnEmitterThatGoesBeforeTheEndGetsNoReport)
{
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    ECS::World world(&pool);
    const auto emitters = FillWorld(world);
    ParticleSimulationSystem system(NewState(), ParticleUpdateEnd::AtFirstReader);
    auto& state = *system.State();
    system.Update(world, kFrame);
    world.DestroyEntityImmediate(emitters[0]);
    world.RemoveComponentImmediate<ParticlePlayback>(emitters[1]);
    system.EndUpdate(world);

    ASSERT_EQ(state.Showing.size(), kEmitters - 1);
    EXPECT_EQ(state.Showing.front()->Entity, emitters[1]);
    EXPECT_EQ(world.GetComponent<ParticlePlayback>(emitters[1]), nullptr);
    for (uint32 index = 2; index < kEmitters; ++index)
        EXPECT_EQ(world.GetComponent<ParticlePlayback>(emitters[index])->LiveCount, kParticles) << "emitter " << index;
}

// The systems of a frame that never reached its end are destroyed while a worker is inside an emitter: the state waits
// for that emitter before it frees it.
TEST_F(ParticleUpdateEndTest, AStateThatGoesWaitsForTheEmittersInProgress)
{
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    ECS::World world(&pool);
    FillWorld(world, HoldProcessor());
    auto system = std::make_unique<ParticleSimulationSystem>(NewState(), ParticleUpdateEnd::AtFirstReader);
    system->Update(world, kFrame);
    system->EndUpdate(world);
    g_Hold.Close();
    system->Update(world, kFrame);
    ASSERT_TRUE(g_Hold.HoldsAnEmitter());
    std::jthread opener(
        []
        {
            // Long enough that a destructor that does not wait returns first.
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            g_Hold.Open();
        });
    system.reset();
    EXPECT_TRUE(g_Hold.IsEmpty()) << "the state was freed while a worker was inside one of its emitters";
}
