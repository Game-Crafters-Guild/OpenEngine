// The particle simulation system over an ECS world: budgets, playback controls, seeks, stack assets
// and sub-emitters, with no camera or graphics device. Stack assets come from an asset manager of
// the test's own.

#include "Assets/AssetManager.h"
#include "Assets/BinaryAsset.h"
#include "Components/Transform.h"
#include "Components/TransformHistoryCut.h"
#include "ECS/ECSTemplates.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/SystemScheduling.h"
#include "ECS/Systems.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "Particles/Assets/ParticleStackAsset.h"
#include "Particles/ParticleStack/ParticleStackAuthoring.h"
#include "Particles/ParticleProcessor/ParticleProcessorRegistry.h"
#include "Particles/ParticleStack/ParticleStackDocument.h"
#include "Particles/Processors/ParticleDragProcessor.h"
#include "Particles/Systems/ParticleSimulationSystem.h"
#include "ParticleSimulationTestSupport.h"
#include "PathfindingECS/Systems/RegisterPathfindingSystems.h"
#include "PhysicsECS/Systems/RegisterPhysicsSystems.h"
#include "Types/StringId.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Components;
using namespace GameEngine::Testing;
using GameEngine::Particles::ParticleSimulationSystem;

namespace
{
constexpr float kFrame = 1.0f / 30.0f;
// Seven ticks at 30 per second: long enough for the default stack to emit.
constexpr float kLongFrame = 0.25f;

// A stack that bursts `count` particles of size `size` once, which live 10 s.
std::string SizedBurst(uint32 count, float size)
{
    return StackJson(10.0f, Burst(count) + R"(,{"type":"property","id":3,"stage":"birth","parameters":{"target":"size",)"
                                           R"("operation":"set","value":[{"mode":"constant","value":)" +
                                               std::to_string(size) + "}]}}");
}

void WriteText(const std::filesystem::path& file, const std::string& text)
{
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << text;
}

// A stack processor of a type a module registers: a copy of drag under `id`.
std::string LateProcessor(const std::string& id)
{
    return R"(,{"type":")" + id + R"(","id":3,"stage":"update"})";
}

void RegisterLateProcessor(const std::string& id)
{
    auto late = Particles::ParticleDragProcessor();
    late.Id = id;
    ASSERT_TRUE(Particles::ParticleProcessorRegistry::Register(late));
}

// One stack file in a folder of its own, loaded the way the editor and the player load it: through
// an asset manager over that folder, with no job system, so a load completes inside the request.
// The root is canonical: the registry keys a file by its root's spelling, and temp can be a symlink.
class StackFolder
{
  public:
    StackFolder(const std::string& name, const std::string& json)
        : m_Root(std::filesystem::canonical(std::filesystem::temp_directory_path()) / name)
    {
        std::filesystem::remove_all(m_Root);
        std::filesystem::create_directories(m_Root);
        m_File = m_Root / "Stack.particlestack";
        WriteText(m_File, json);
        EXPECT_TRUE(Assets.Initialize(m_Root));
        Assets.WaitForStartupScan();
        AssetMetadata metadata;
        EXPECT_TRUE(Assets.GetRegistry().TryGetAssetMetadata(m_File, metadata));
        Guid = metadata.Guid;
    }
    ~StackFolder()
    {
        Assets.Shutdown();
        std::filesystem::remove_all(m_Root);
    }

    // Writes the file without telling the asset manager, which watches no files here.
    void Rewrite(const std::string& json) const { WriteText(m_File, json); }

    AssetManager Assets;
    GUID Guid;

  private:
    std::filesystem::path m_Root, m_File;
};

// 300 km from the world origin a 32-bit world position has a step of 31.25 mm.
constexpr double kFarFromOrigin = 300000.0;

// Particle `index` relative to its emitter, both in the frame the simulation keeps them in.
Mathematics::Vector3 OffsetFromEmitter(const Particles::ParticleEmitterState& entry, uint32 index)
{
    const auto& transform = entry.Transform;
    return entry.Simulation.Channels().Positions()[index] -
           Mathematics::Vector3{transform[3][0], transform[3][1], transform[3][2]};
}

// The exact world position of particle `index`: the corner of the emitter's sector plus its offset.
Mathematics::WorldPosition ParticleWorldPosition(const Particles::ParticleEmitterState& entry, uint32 index)
{
    return Mathematics::WorldPosition::FromSector(entry.Sector, entry.Simulation.Channels().Positions()[index]);
}

// The exact world position of particle `index` of an emitter that simulates in its local space.
Mathematics::WorldPosition LocalParticleWorldPosition(const Particles::ParticleEmitterState& entry, uint32 index)
{
    return Mathematics::WorldPosition::FromSector(
        entry.Sector, entry.Transform.TransformPoint(entry.Simulation.Channels().Positions()[index]));
}

// A birth Property processor with id `id` that combines Position with a constant per axis.
std::string PositionProperty(uint32 id, const std::string& operation, const std::string& space, const std::string& x,
                             const std::string& y, const std::string& z)
{
    return R"(,{"type":"property","id":)" + std::to_string(id) + R"(,"stage":"birth","parameters":{"target":"position",)" +
           R"("operation":")" + operation + R"(","basis":"current","space":")" + space + R"(","value":[)" +
           R"({"mode":"constant","value":)" + x + R"(},{"mode":"constant","value":)" + y +
           R"(},{"mode":"constant","value":)" + z + "}]}}";
}

// An update Noise processor with id 3 that pushes particles with the field `algorithm` at `wavelength` meters.
std::string NoiseField(const std::string& algorithm, const std::string& wavelength)
{
    return R"(,{"type":"noise","id":3,"stage":"update","parameters":{"algorithm":")" + algorithm +
           R"(","wavelength":{"mode":"constant","value":)" + wavelength + "}}}";
}

constexpr const char* kNoiseFields[] = {"analytic", "gradient"};

} // namespace

TEST_F(ParticleSimulationSystemTest, SimulatesWithoutCameraOrGraphicsDevice)
{
    ECS::World world;
    const auto emitter = AddEmitter(world);
    ParticleSimulationSystem system(NewState());
    system.Update(world, kFrame);
    EXPECT_EQ(system.State()->LiveParticles, 12u);
    EXPECT_EQ(world.GetComponent<ParticlePlayback>(emitter)->SimulatedSteps, 1u);
    world.AddComponentImmediate(emitter, ECS::Disabled{});
    system.Update(world, kFrame);
    EXPECT_TRUE(system.State()->Emitters.Empty());
}

// An emitter whose particles are gone and whose emission has nothing due runs no tick, and it is left out of the
// emitters that render extraction reads. Its clock still moves.
TEST_F(ParticleSimulationSystemTest, AnEmitterWithNothingToDoRunsNoTickAndIsNotShown)
{
    ECS::World world;
    const auto spent = AddEmitter(world, 12, 0.1f);
    const auto live = AddEmitter(world, 12, 10.0f);
    ParticleSimulationSystem system(NewState());
    for (int frame = 0; frame < 10; ++frame)
        system.Update(world, kFrame);
    ASSERT_EQ(Emitter(system, spent).Simulation.Count(), 0u) << "positive control: the spent emitter's particles died";
    const double before = world.GetComponent<ParticlePlayback>(spent)->SimulatedTime;

    system.Update(world, kFrame);
    const auto& state = *system.State();
    EXPECT_EQ(world.GetComponent<ParticlePlayback>(spent)->SimulatedSteps, 0u);
    EXPECT_EQ(world.GetComponent<ParticlePlayback>(live)->SimulatedSteps, 1u) << "positive control";
    EXPECT_EQ(state.EmittersTicked, 1u);
    ASSERT_EQ(state.Showing.size(), 1u);
    EXPECT_EQ(state.Showing.front()->Entity, live);
    EXPECT_NEAR(world.GetComponent<ParticlePlayback>(spent)->SimulatedTime, before + kFrame, 1e-6);
}

// An emitter that emits all the time moves 2 m in the frame its entity carries TransformHistoryCut: the frame's
// particles are born where it arrived, not along the move. The next frame, without the tag, is motion again.
TEST_F(ParticleSimulationSystemTest, AnEmitterUnderAHistoryCutStartsTheFramesParticlesWhereItArrived)
{
    constexpr double kDestination = 2.0;
    constexpr double kTolerance = 0.01;
    ECS::World world;
    const auto emitter = world.CreateEntity();
    ParticleEmitter3D settings;
    settings.Stack.Set(AddStack(StackJson(
        5.0f, R"({"type":"emitRate","id":2,"stage":"emission","parameters":{"rate":{"mode":"constant","value":600}}})")));
    settings.Amount = 256;
    settings.Seed = 17;
    world.AddComponentImmediate(emitter, settings);
    world.AddComponentImmediate(emitter, WorldTransform{});
    ParticleSimulationSystem system(NewState());
    system.Update(world, kFrame);
    EXPECT_FALSE(Emitter(system, emitter).MotionCut);
    const uint32 before = Emitter(system, emitter).Simulation.Count();

    world.GetComponentForWrite<WorldTransform>(emitter)->Position.X = kDestination;
    world.AddComponentImmediate(emitter, TransformHistoryCut{});
    system.Update(world, kFrame);
    const auto& entry = Emitter(system, emitter);
    EXPECT_TRUE(entry.MotionCut) << "the simulation did not read the cut";
    ASSERT_GT(entry.Simulation.Count(), before) << "positive control: the frame emits";
    // The stack sets no velocity, so a particle of the frame sits where it was born.
    uint32 awayFromTheDestination = 0;
    for (uint32 index = before; index < entry.Simulation.Count(); ++index)
    {
        const Mathematics::WorldPosition position = ParticleWorldPosition(entry, index);
        const bool atTheDestination = std::abs(position.X - kDestination) <= kTolerance &&
                                      std::abs(position.Y) <= kTolerance && std::abs(position.Z) <= kTolerance;
        awayFromTheDestination += atTheDestination ? 0u : 1u;
    }
    EXPECT_EQ(awayFromTheDestination, 0u) << "a particle of the cut frame was born away from where the emitter arrived";

    world.RemoveComponentImmediate<TransformHistoryCut>(emitter);
    system.Update(world, kFrame);
    EXPECT_FALSE(Emitter(system, emitter).MotionCut) << "the cut outlived its tag";
}

TEST_F(ParticleSimulationSystemTest, UnifiedScheduleSharesStateWithExtraction)
{
    ECS::SystemManager manager;
    {
        ECS::SystemScheduleBuilder builder;
        Engine::Renderer::AddRenderingSystemsToSchedule(builder, nullptr);
        PhysicsECS::AddPhysicsSystemsToSchedule(builder);
        PathfindingECS::AddPathfindingSystemsToSchedule(builder);
        builder.BuildAndRegisterWithWaves(manager);
    }
    // Destroy the builder first: factory captures must not count as consumers.
    auto* simulation = manager.GetSystem<ParticleSimulationSystem>();
    ASSERT_NE(simulation, nullptr);
    ASSERT_NE(simulation->State(), nullptr);
    EXPECT_EQ(simulation->State().use_count(), 2) << "Simulation and extraction must own the same particle state";
    simulation->State()->Assets = &Assets;
    ECS::World world;
    AddEmitter(world);
    simulation->Update(world, kFrame);
    simulation->EndUpdate(world);
    EXPECT_EQ(simulation->State()->LiveParticles, 12u);
}

TEST_F(ParticleSimulationSystemTest, WorldClearRestartsSeekForAReusedEntityHandle)
{
    ECS::World world;
    const auto previous = AddEmitter(world, 12, 10.0f);
    const auto emitter = *world.GetComponent<ParticleEmitter3D>(previous);
    ParticleSimulationSystem system(NewState());
    auto* playback = world.GetComponentForWrite<ParticlePlayback>(previous);
    playback->Paused = true;
    playback->SeekTime = 0.5;
    playback->Seek = 1;
    system.Update(world, 0);
    ASSERT_NEAR(world.GetComponent<ParticlePlayback>(previous)->SimulatedTime, 0.5, 1e-6);

    // The counter still owns requests within one scene: changing only the target does not seek.
    world.GetComponentForWrite<ParticlePlayback>(previous)->SeekTime = 1.0;
    system.Update(world, 0);
    ASSERT_NEAR(world.GetComponent<ParticlePlayback>(previous)->SimulatedTime, 0.5, 1e-6);

    const auto worldId = world.GetWorldId();
    world.Clear();
    ASSERT_EQ(world.GetWorldId(), worldId);
    const ECS::EntityHandle reloaded = world.CreateEntity();
    ASSERT_EQ(reloaded, previous) << "The new scene must reuse the complete handle";
    world.AddComponentImmediate(reloaded, emitter);
    world.AddComponentImmediate(reloaded, WorldTransform{});
    ParticlePlayback newPlayback;
    newPlayback.Paused = true;
    newPlayback.SeekTime = 1.0;
    newPlayback.Seek = 1;
    world.AddComponentImmediate(reloaded, newPlayback);

    system.Update(world, 0);
    EXPECT_NEAR(world.GetComponent<ParticlePlayback>(reloaded)->SimulatedTime, 1.0, 1e-6);
    EXPECT_EQ(system.State()->LiveParticles, 12u);
    EXPECT_EQ(system.State()->Assets, &Assets);
}

TEST_F(ParticleSimulationSystemTest, PauseStepRestartAndShrinkingWorldBudget)
{
    ECS::World world;
    const auto first = AddEmitter(world, 12, 10.0f);
    const auto second = AddEmitter(world, 12, 10.0f);
    world.AddComponentImmediate(first, ParticleWorldSettings{15});
    ParticleSimulationSystem system(NewState());
    system.Update(world, kFrame);
    EXPECT_EQ(system.State()->LiveParticles, 15u);
    auto* playback = world.GetComponentForWrite<ParticlePlayback>(first);
    playback->Paused = true;
    const auto time = playback->SimulatedTime;
    system.Update(world, 0.1f);
    EXPECT_EQ(world.GetComponent<ParticlePlayback>(first)->SimulatedTime, time);
    world.GetComponentForWrite<ParticlePlayback>(first)->SingleStep++;
    world.GetComponentForWrite<ParticleWorldSettings>(first)->MaxParticles = 2;
    system.Update(world, 0.1f);
    EXPECT_EQ(system.State()->LiveParticles, 2u);
    EXPECT_EQ(Emitter(system, second).Simulation.Count(), 0u);
    playback = world.GetComponentForWrite<ParticlePlayback>(first);
    EXPECT_GT(playback->SimulatedTime, time);
    ++playback->Restart;
    system.Update(world, 0.0f);
    EXPECT_EQ(system.State()->LiveParticles, 0u);
    EXPECT_EQ(world.GetComponent<ParticlePlayback>(first)->SimulatedTime, 0.0);
}

TEST_F(ParticleSimulationSystemTest, PausedClockHoldsTheParticlesAndResumes)
{
    ECS::World world;
    const auto emitter = AddEmitter(world, 12, 10.0f);
    ECS::SystemManager systems;
    systems.AddSystem<ParticleSimulationSystem>(NewState());
    systems.Update(world, 0.1f);
    const auto time = world.GetComponent<ParticlePlayback>(emitter)->SimulatedTime;
    world.GetSimulationClock().SetTimeScale(0.0);
    for (int frame = 0; frame < 10; ++frame)
        systems.Update(world, 0.1f);
    EXPECT_EQ(world.GetComponent<ParticlePlayback>(emitter)->SimulatedTime, time)
        << "a paused clock stops the particles";
    world.GetSimulationClock().SetTimeScale(1.0);
    systems.Update(world, 0.1f);
    EXPECT_GT(world.GetComponent<ParticlePlayback>(emitter)->SimulatedTime, time);
}

TEST_F(ParticleSimulationSystemTest, PendingSeekCannotOverdrawShrinkingWorldBudget)
{
    ECS::World world;
    const auto first = AddEmitter(world, 12, 120.0f);
    const auto second = AddEmitter(world, 12, 120.0f);
    world.AddComponentImmediate(first, ParticleWorldSettings{15});
    auto* playback = world.GetComponentForWrite<ParticlePlayback>(first);
    playback->Paused = true;
    playback->SeekTime = 60;
    ++playback->Seek;

    ParticleSimulationSystem system(NewState());
    system.Update(world, kFrame);
    ASSERT_TRUE(Emitter(system, first).PreviewSeek.Pending);
    ASSERT_EQ(system.State()->LiveParticles, 15u);

    world.GetComponentForWrite<ParticleWorldSettings>(first)->MaxParticles = 5;
    system.Update(world, kFrame);
    EXPECT_TRUE(Emitter(system, first).PreviewSeek.Pending);
    EXPECT_EQ(Emitter(system, first).Simulation.Count(), 5u);
    EXPECT_EQ(Emitter(system, second).Simulation.Count(), 0u);
    EXPECT_EQ(system.State()->LiveParticles, 5u);
}

TEST_F(ParticleSimulationSystemTest, PreviewSeekYieldsAndLatestRequestWins)
{
    ECS::World world;
    const auto entity = AddEmitter(world, 12, 1.0f, SpawnInChild(1));
    ParticleSimulationSystem system(NewState());
    auto* playback = world.GetComponentForWrite<ParticlePlayback>(entity);
    playback->Paused = true;
    playback->SeekTime = 60;
    ++playback->Seek;
    system.Update(world, 0);
    const auto& entry = Emitter(system, entity);
    EXPECT_TRUE(entry.PreviewSeek.Pending);
    EXPECT_LE(entry.Simulation.StepsLastFrame(), 64u);
    EXPECT_LT(entry.Simulation.Elapsed(), 60);

    playback = world.GetComponentForWrite<ParticlePlayback>(entity);
    playback->SeekTime = 0.217;
    ++playback->Seek;
    for (int frame = 0; frame < 100 && Emitter(system, entity).PreviewSeek.Pending; ++frame)
        system.Update(world, 0);
    EXPECT_FALSE(entry.PreviewSeek.Pending);
    EXPECT_NEAR(entry.Simulation.Elapsed(), 0.2, 1e-6);
    EXPECT_TRUE(entry.Simulation.SpawnEvents().empty());

    playback = world.GetComponentForWrite<ParticlePlayback>(entity);
    playback->SeekTime = 60;
    ++playback->Seek;
    system.Update(world, 0);
    ++world.GetComponentForWrite<ParticlePlayback>(entity)->Restart;
    system.Update(world, 0);
    EXPECT_FALSE(entry.PreviewSeek.Pending);
    EXPECT_DOUBLE_EQ(entry.Simulation.Elapsed(), 0);

    ++world.GetComponentForWrite<ParticlePlayback>(entity)->Seek;
    system.Update(world, 0);
    const auto beforeStep = entry.Simulation.Elapsed();
    ++world.GetComponentForWrite<ParticlePlayback>(entity)->SingleStep;
    system.Update(world, 0);
    EXPECT_FALSE(entry.PreviewSeek.Pending);
    EXPECT_NEAR(entry.Simulation.Elapsed(), beforeStep + 1.0 / 30.0, 1e-6);
}

// A structural stack edit restarts the runtime. A preview seek still under way when it lands starts
// again on the new stack, so the preview reaches the scrubbed time with the edit in it.
TEST_F(ParticleSimulationSystemTest, AStructuralStackEditDuringASeekSeeksAgainOnTheNewStack)
{
    ECS::World world;
    const auto asset = AddStackAsset(StackJson(10.0f, Burst(12)));
    const auto entity = world.CreateEntity();
    ParticleEmitter3D emitter;
    emitter.Stack.Set(asset->GetGUID());
    emitter.Amount = 64;
    emitter.Seed = 17;
    world.AddComponentImmediate(entity, emitter);
    world.AddComponentImmediate(entity, WorldTransform{});
    world.AddComponentImmediate(entity, ParticlePlayback{});
    ParticleSimulationSystem system(NewState());
    system.Update(world, kFrame);

    auto* playback = world.GetComponentForWrite<ParticlePlayback>(entity);
    playback->Paused = true;
    playback->SeekTime = 60;
    ++playback->Seek;
    system.Update(world, 0);
    ASSERT_TRUE(Emitter(system, entity).PreviewSeek.Pending);

    auto document = *asset->Document();
    uint32 added = 0;
    std::string error;
    ASSERT_TRUE(Particles::AddProcessor(document, document.Phases[0].Id,
                                        Particles::MakeProcessorInstance(Particles::ParticleDragProcessor()), added,
                                        error))
        << error;
    ASSERT_TRUE(asset->SetDocument(document));
    for (int frame = 0; frame < 1000 && (frame == 0 || Emitter(system, entity).PreviewSeek.Pending); ++frame)
        system.Update(world, 0);
    const auto& entry = Emitter(system, entity);
    EXPECT_EQ(entry.Stack, asset->Compiled());
    EXPECT_FALSE(entry.PreviewSeek.Pending);
    // Within half a tick of the scrubbed time.
    EXPECT_NEAR(entry.Simulation.Elapsed(), 60.0, 0.5 * kFrame);
}

TEST_F(ParticleSimulationSystemTest, SubEmitterUsesWorldPositionAndWaitsForNextUpdate)
{
    ECS::World world;
    const auto parent = AddEmitter(world, 1, 1.0f, SpawnInChild(3));
    world.GetComponentForWrite<WorldTransform>(parent)->Position.X = 7.0;
    const auto child = AddChild(world, parent);
    ParticleSimulationSystem system(NewState());
    system.Update(world, kFrame);
    EXPECT_EQ(Emitter(system, child).Simulation.Count(), 0u);
    system.Update(world, kFrame);
    const auto& simulation = Emitter(system, child).Simulation;
    ASSERT_EQ(simulation.Count(), 3u);
    for (uint32 index = 0; index < simulation.Count(); ++index)
        EXPECT_FLOAT_EQ(simulation.Channels().Positions()[index].x, 7.0f);
}

TEST_F(ParticleSimulationSystemTest, ReusingSystemWithAnotherWorldDropsPriorState)
{
    ECS::World first;
    ECS::World second;
    AddEmitter(first, 12);
    AddEmitter(second, 3);
    ParticleSimulationSystem system(NewState());
    system.Update(first, kFrame);
    EXPECT_EQ(system.State()->LiveParticles, 12u);
    system.Update(second, kFrame);
    EXPECT_EQ(system.State()->LiveParticles, 3u);
    EXPECT_EQ(system.State()->WorldId, second.GetWorldId());
}

TEST_F(ParticleSimulationSystemTest, SpawnRulesSpawnInTheEntityTheirSlotNames)
{
    ECS::World world;
    const auto parent = AddEmitter(world, 1, 1.0f, SpawnInChild(2));
    const auto child = AddChild(world, parent);
    ParticleSimulationSystem system(NewState());
    const auto spawnedInChild = [&]
    {
        ++world.GetComponentForWrite<ParticlePlayback>(parent)->Restart;
        ++world.GetComponentForWrite<ParticlePlayback>(child)->Restart;
        system.Update(world, kFrame);
        system.Update(world, kFrame);
        const auto* found = system.State()->Emitters.Find(child);
        return found ? (*found)->Simulation.Count() : 0u;
    };
    EXPECT_EQ(spawnedInChild(), 2u);
    world.GetComponentForWrite<ParticleEmitter3D>(parent)->SubEmitters[0].Emitter = {};
    EXPECT_EQ(spawnedInChild(), 0u);
    world.GetComponentForWrite<ParticleEmitter3D>(parent)->SubEmitters[0].Emitter = child;
    EXPECT_EQ(spawnedInChild(), 2u);
    world.AddComponentImmediate(child, ECS::Disabled{});
    EXPECT_EQ(spawnedInChild(), 0u);
    EXPECT_FALSE(system.State()->Emitters.Contains(child));
}

TEST_F(ParticleSimulationSystemTest, AGameEventSentThroughPlaybackRunsTheStacksGameEventRules)
{
    ECS::World world;
    const std::string popRule =
        R"(,{"type":"event","id":3,"stage":"event","parameters":{"trigger":"external","action":"kill","eventName":"Pop"}})";
    const auto entity = AddEmitter(world, 6, 5.0f, popRule);
    ParticleSimulationSystem system(NewState());
    system.Update(world, kFrame);
    ASSERT_EQ(Emitter(system, entity).Simulation.Count(), 6u);

    auto* playback = world.GetComponentForWrite<ParticlePlayback>(entity);
    ASSERT_TRUE(playback->SendEvent("Other"_sid));
    system.Update(world, kFrame);
    EXPECT_EQ(Emitter(system, entity).Simulation.Count(), 6u);
    EXPECT_EQ(world.GetComponent<ParticlePlayback>(entity)->PendingEventCount, 0u);

    ASSERT_TRUE(world.GetComponentForWrite<ParticlePlayback>(entity)->SendEvent("Pop"_sid));
    system.Update(world, kFrame);
    system.Update(world, kFrame);
    EXPECT_EQ(Emitter(system, entity).Simulation.Count(), 0u);

    playback = world.GetComponentForWrite<ParticlePlayback>(entity);
    for (uint32 index = 0; index < ParticleMaxPendingEvents; ++index)
        EXPECT_TRUE(playback->SendEvent("Pop"_sid));
    EXPECT_FALSE(playback->SendEvent("Pop"_sid));
}

TEST_F(ParticleSimulationSystemTest, ChangingSimulationSpaceRestartsInsteadOfReinterpretingPositions)
{
    ECS::World world;
    const auto entity = AddEmitter(world, 1);
    world.GetComponentForWrite<WorldTransform>(entity)->Position.X = 100.0;
    ParticleSimulationSystem system(NewState());
    system.Update(world, kFrame);
    ASSERT_EQ(Emitter(system, entity).Simulation.Count(), 1u);
    EXPECT_FLOAT_EQ(Emitter(system, entity).Simulation.Channels().Positions()[0].x, 100);
    world.GetComponentForWrite<ParticleEmitter3D>(entity)->LocalSpace = true;
    system.Update(world, kFrame);
    ASSERT_EQ(Emitter(system, entity).Simulation.Count(), 1u);
    EXPECT_FLOAT_EQ(Emitter(system, entity).Simulation.Channels().Positions()[0].x, 0);
}

TEST_F(ParticleSimulationSystemTest, EmittersRunTheStackTheyReferenceAndFailClosedWithout)
{
    ECS::World world;
    const auto emitter = AddEmitter(world);
    auto& stack = world.GetComponentForWrite<ParticleEmitter3D>(emitter)->Stack;
    const GUID burst = stack.ToGuid();
    // No reference runs the default stack.
    stack.Clear();
    ParticleSimulationSystem system(NewState());
    system.Update(world, kLongFrame);
    EXPECT_GT(system.State()->LiveParticles, 0u);
    EXPECT_TRUE(Emitter(system, emitter).StackError.empty());
    // A reference no asset carries runs nothing, and says the asset is missing.
    world.GetComponentForWrite<ParticleEmitter3D>(emitter)->Stack.Set(GUID::Generate());
    system.Update(world, kFrame);
    EXPECT_EQ(system.State()->LiveParticles, 0u);
    EXPECT_EQ(Emitter(system, emitter).StackError, "its stack asset is missing");
    // A loaded asset that holds no valid stack runs nothing, and says why.
    const GUID broken = GUID::Generate();
    auto unusable = std::make_shared<Particles::ParticleStackAsset>(broken, "broken.particlestack");
    EXPECT_FALSE(unusable->LoadFromData(Bytes("{broken}")));
    Assets.RegisterLoadedAsset(broken, unusable);
    world.GetComponentForWrite<ParticleEmitter3D>(emitter)->Stack.Set(broken);
    system.Update(world, kFrame);
    EXPECT_EQ(system.State()->LiveParticles, 0u);
    EXPECT_FALSE(Emitter(system, emitter).StackError.empty());
    world.GetComponentForWrite<ParticleEmitter3D>(emitter)->Stack.Set(burst);
    system.Update(world, kFrame);
    EXPECT_EQ(system.State()->LiveParticles, 12u);
    EXPECT_TRUE(Emitter(system, emitter).StackError.empty());
}

TEST_F(ParticleSimulationSystemTest, EditingAStackAssetUpdatesEveryEmitterRunningIt)
{
    ECS::World world;
    const auto asset = AddStackAsset(StackJson(10.0f, Burst(12)));
    ParticleEmitter3D emitter;
    emitter.Stack.Set(asset->GetGUID());
    emitter.Amount = 64;
    const auto first = world.CreateEntity();
    const auto second = world.CreateEntity();
    for (const auto entity : {first, second})
    {
        world.AddComponentImmediate(entity, emitter);
        world.AddComponentImmediate(entity, WorldTransform{});
    }
    ParticleSimulationSystem system(NewState());
    system.Update(world, kFrame);
    ASSERT_EQ(system.State()->LiveParticles, 24u);
    EXPECT_EQ(Emitter(system, first).Stack, Emitter(system, second).Stack);

    // A parameter edit keeps the live particles; the next burst would be the edited one.
    auto document = *asset->Document();
    document.Lifetime = 20.0f;
    ASSERT_TRUE(asset->SetDocument(document));
    system.Update(world, kFrame);
    EXPECT_EQ(system.State()->LiveParticles, 24u);
    EXPECT_EQ(Emitter(system, first).Stack, asset->Compiled());
    EXPECT_FLOAT_EQ(Emitter(system, second).Stack->Lifetime, 20.0f);
}

// A parameter edit rebinds the running simulation instead of restarting it: the particles already
// alive keep their clock.
TEST_F(ParticleSimulationSystemTest, AParameterEditKeepsTheParticlesAliveOnTheirClock)
{
    ECS::World world;
    const auto asset = AddStackAsset(StackJson(10.0f, Burst(12)));
    ParticleEmitter3D emitter;
    emitter.Stack.Set(asset->GetGUID());
    emitter.Amount = 64;
    const auto entity = world.CreateEntity();
    world.AddComponentImmediate(entity, emitter);
    world.AddComponentImmediate(entity, WorldTransform{});
    ParticleSimulationSystem system(NewState());
    system.Update(world, kFrame);
    system.Update(world, kFrame);
    const double elapsed = Emitter(system, entity).Simulation.Elapsed();
    ASSERT_GT(elapsed, 0.0);
    ASSERT_EQ(system.State()->LiveParticles, 12u);

    auto document = *asset->Document();
    document.Lifetime = 20.0f;
    ASSERT_TRUE(asset->SetDocument(document));
    system.Update(world, kFrame);
    const auto& running = Emitter(system, entity).Simulation;
    EXPECT_EQ(running.Stack(), asset->Compiled().get());
    EXPECT_GT(running.Elapsed(), elapsed) << "a restart would put the clock back to its first tick";
    EXPECT_EQ(system.State()->LiveParticles, 12u);
}

// A stack reference that names a loaded asset of another type is an error the emitter reports, not a
// stack it waits for.
TEST_F(ParticleSimulationSystemTest, AReferenceToAnAssetThatIsNotAStackIsReported)
{
    const GUID other = GUID::Generate();
    Assets.RegisterLoadedAsset(other, std::make_shared<BinaryAsset>(other, "other.bin", AssetType::Unknown));
    ECS::World world;
    const auto entity = world.CreateEntity();
    ParticleEmitter3D emitter;
    emitter.Stack.Set(other);
    world.AddComponentImmediate(entity, emitter);
    world.AddComponentImmediate(entity, WorldTransform{});
    ParticleSimulationSystem system(NewState());
    system.Update(world, kFrame);
    EXPECT_EQ(system.State()->LiveParticles, 0u);
    EXPECT_NE(Emitter(system, entity).StackError.find("not a particle stack"), std::string::npos)
        << Emitter(system, entity).StackError;
}

TEST_F(ParticleSimulationSystemTest, AReloadTheAssetRefusesKeepsTheLastValidStackRunning)
{
    const auto file = std::filesystem::temp_directory_path() / "ge_particle_reload.particlestack";
    WriteText(file, StackJson(10.0f, Burst(12)));
    const GUID guid = GUID::Generate();
    auto asset = std::make_shared<Particles::ParticleStackAsset>(guid, file);
    ASSERT_TRUE(asset->Load());
    Assets.RegisterLoadedAsset(guid, asset);
    ECS::World world;
    const auto entity = world.CreateEntity();
    ParticleEmitter3D emitter;
    emitter.Stack.Set(guid);
    emitter.Amount = 64;
    world.AddComponentImmediate(entity, emitter);
    world.AddComponentImmediate(entity, WorldTransform{});
    ParticleSimulationSystem system(NewState());
    system.Update(world, kFrame);
    ASSERT_EQ(system.State()->LiveParticles, 12u);
    const auto running = asset->Compiled();

    WriteText(file, "{broken}");
    EXPECT_EQ(asset->Reload(), ReloadOutcome::Failed);
    EXPECT_EQ(asset->Compiled(), running);
    EXPECT_FALSE(asset->Diagnostics().empty());
    system.Update(world, kFrame);
    EXPECT_EQ(system.State()->LiveParticles, 12u);
    EXPECT_EQ(Emitter(system, entity).Stack, running);
    std::filesystem::remove(file);
}

// A stack can load before the module that registers its processors, as when the editor opens a
// scene while the game's module is still building: the load fails, and the asset manager refuses
// the asset until its file changes. Once the module registers the processors, the emitters load
// the stack and run it without waiting out their retry interval.
TEST_F(ParticleSimulationSystemTest, AStackLoadedBeforeAModuleRegistersItsProcessorRunsOnceItDoes)
{
    const std::string lateId = "test.late.drag";
    StackFolder folder("ge_particle_late_processor", StackJson(10.0f, Burst(12) + LateProcessor(lateId)));
    ECS::World world;
    const auto entity = AddEmitterOf(world, folder.Guid);
    ParticleSimulationSystem system(StateOver(folder.Assets));
    system.Update(world, kFrame);
    EXPECT_EQ(system.State()->LiveParticles, 0u);
    EXPECT_EQ(Emitter(system, entity).StackError, "its stack asset did not load");
    ASSERT_TRUE(folder.Assets.IsLoadSuppressed(folder.Guid));

    RegisterLateProcessor(lateId);
    system.Update(world, kFrame); // asks for the stack again
    system.Update(world, kFrame); // runs it
    EXPECT_EQ(system.State()->LiveParticles, 12u);
    EXPECT_TRUE(Emitter(system, entity).StackError.empty()) << Emitter(system, entity).StackError;
}

// The editor's worlds each ask for a stack themselves: one that first asks after the processors
// registered runs the stack, though another world's request saw it fail and the asset manager still
// refuses it.
TEST_F(ParticleSimulationSystemTest, AWorldThatFirstAsksAfterTheProcessorsRegisterRunsTheStackAnotherWorldSawFail)
{
    const std::string lateId = "test.late.drag.other.world";
    StackFolder folder("ge_particle_late_processor_worlds", StackJson(10.0f, Burst(12) + LateProcessor(lateId)));
    ECS::World editWorld;
    AddEmitterOf(editWorld, folder.Guid);
    ParticleSimulationSystem editSystem(StateOver(folder.Assets));
    editSystem.Update(editWorld, kFrame);
    ASSERT_TRUE(folder.Assets.IsLoadSuppressed(folder.Guid));

    RegisterLateProcessor(lateId);
    ECS::World playWorld;
    const auto entity = AddEmitterOf(playWorld, folder.Guid);
    ParticleSimulationSystem playSystem(StateOver(folder.Assets));
    playSystem.Update(playWorld, kFrame); // asks for the stack
    playSystem.Update(playWorld, kFrame); // runs it
    EXPECT_EQ(playSystem.State()->LiveParticles, 12u);
    EXPECT_TRUE(Emitter(playSystem, entity).StackError.empty()) << Emitter(playSystem, entity).StackError;
}

// A module load that registers the processor and then aborts drops it again, and the stack fails
// once more. The next good load of the module registers it again, and the emitters run the stack.
TEST_F(ParticleSimulationSystemTest, AStackRunsOnceAModuleLoadsAfterAnAbortedLoadOfIt)
{
    const std::string lateId = "test.late.drag.aborted";
    StackFolder folder("ge_particle_late_aborted", StackJson(10.0f, Burst(12) + LateProcessor(lateId)));
    ECS::World world;
    const auto entity = AddEmitterOf(world, folder.Guid);
    ParticleSimulationSystem system(StateOver(folder.Assets));
    system.Update(world, kFrame);
    ECS::SetActiveRegistrationModule("particles.aborted-module", 1);
    RegisterLateProcessor(lateId);
    ECS::ClearActiveRegistrationModule();
    ASSERT_EQ(Particles::ParticleProcessorRegistry::PurgeModuleProcessors("particles.aborted-module", 1), 1u);
    system.Update(world, kFrame); // asks again; the id is dropped, so the load fails
    ECS::SetActiveRegistrationModule("particles.aborted-module", 2);
    RegisterLateProcessor(lateId);
    ECS::ClearActiveRegistrationModule();
    system.Update(world, kFrame); // asks for the stack again
    system.Update(world, kFrame); // runs it
    EXPECT_EQ(system.State()->LiveParticles, 12u);
    EXPECT_TRUE(Emitter(system, entity).StackError.empty()) << Emitter(system, entity).StackError;
}

// A stack that fails again once processors have been registered is not asked for again until its
// retry interval has passed, and the asset manager refuses it until then: registrations do not turn
// a broken stack into a load every frame.
TEST_F(ParticleSimulationSystemTest, AStackThatStillFailsAfterProcessorsRegisterWaitsOutItsRetryInterval)
{
    StackFolder folder("ge_particle_unknown_processor",
                       StackJson(10.0f, Burst(12) + LateProcessor("test.never.registered")));
    ECS::World world;
    const auto entity = AddEmitterOf(world, folder.Guid);
    ParticleSimulationSystem system(StateOver(folder.Assets));
    system.Update(world, kFrame);
    ASSERT_EQ(Emitter(system, entity).StackError, "its stack asset did not load");

    RegisterLateProcessor("test.late.unrelated");
    system.Update(world, kFrame); // asks again, and fails again
    folder.Rewrite(StackJson(10.0f, Burst(12)));
    for (int frame = 0; frame < 10; ++frame)
        system.Update(world, kFrame);
    EXPECT_EQ(system.State()->LiveParticles, 0u) << "the stack was loaded again before its retry interval";
    EXPECT_TRUE(folder.Assets.IsLoadSuppressed(folder.Guid));
}

TEST_F(ParticleSimulationSystemTest, AGeneralStackMakesRisingSmokeThatGrowsFadesAndReplaysUnderSeek)
{
    ECS::World world;
    const auto entity = AddEmitter(world, 400, 5.0f);
    auto* emitter = world.GetComponentForWrite<ParticleEmitter3D>(entity);
    emitter->TicksPerSecond = 60;
    const std::string processors =
        R"({"type":"emitRate","id":2,"stage":"emission","parameters":{"rate":{"mode":"constant","value":80}}},)"
        R"({"type":"shape","id":3,"stage":"birth","parameters":{"shape":"circle","radius":0.55}},)"
        R"({"type":"property","id":4,"stage":"birth","parameters":{"target":"velocity","operation":"set","value":[)"
        R"({"mode":"range","minimum":-0.1,"maximum":0.3},{"mode":"range","minimum":0.525,"maximum":0.875},)"
        R"({"mode":"range","minimum":-0.16,"maximum":0.24}]}},)"
        R"({"type":"property","id":5,"stage":"birth","parameters":{"target":"color","operation":"set","value":[)"
        R"({"mode":"constant","value":0.92},{"mode":"constant","value":0.9},{"mode":"constant","value":0.86},)"
        R"({"mode":"constant","value":1}]}},)"
        R"({"type":"property","id":6,"stage":"birth","parameters":{"target":"lifetime","operation":"set","value":[)"
        R"({"mode":"range","minimum":3.75,"maximum":6.25}]}},)"
        R"({"type":"property","id":7,"stage":"update","parameters":{"target":"size","operation":"set","value":[)"
        R"({"mode":"curve","curve":[{"time":0,"value":1.1},{"time":1,"value":3.2}]}]}},)"
        R"({"type":"property","id":8,"stage":"update","parameters":{"target":"alpha","operation":"set","value":[)"
        R"({"mode":"curve","curve":[{"time":0,"value":0},{"time":0.04,"value":1},{"time":0.83,"value":1},)"
        R"({"time":1,"value":0}]}]}},)"
        R"({"type":"noise","id":9,"stage":"update","parameters":{"strength":{"mode":"constant","value":0.2},)"
        R"("wavelength":{"mode":"constant","value":4},"scroll":{"mode":"constant","value":0.25}}})";
    world.GetComponentForWrite<ParticleEmitter3D>(entity)->Stack.Set(AddStack(StackJson(5.0f, processors)));
    ParticleSimulationSystem system(NewState());
    for (int tick = 0; tick < 240; ++tick)
        system.Update(world, 1.0f / 60.0f);
    const auto& simulation = Emitter(system, entity).Simulation;
    ASSERT_GT(simulation.Count(), 200u);
    EXPECT_LE(simulation.Count(), 400u);
    float maxSize = 0.0f;
    float maxHeight = 0.0f;
    float minAlpha = 1.0f;
    float maxAlpha = 0.0f;
    const auto& channels = simulation.Channels();
    for (uint32 index = 0; index < simulation.Count(); ++index)
    {
        EXPECT_FLOAT_EQ(channels.Colors()[index].x, 0.92f);
        EXPECT_FLOAT_EQ(channels.Colors()[index].y, 0.9f);
        EXPECT_FLOAT_EQ(channels.Colors()[index].z, 0.86f);
        maxSize = std::max(maxSize, channels.Sizes()[index]);
        maxHeight = std::max(maxHeight, channels.Positions()[index].y);
        minAlpha = std::min(minAlpha, channels.Colors()[index].w);
        maxAlpha = std::max(maxAlpha, channels.Colors()[index].w);
    }
    EXPECT_GT(maxSize, 2.0f);
    EXPECT_GT(maxHeight, 1.0f);
    EXPECT_LT(minAlpha, 0.5f);
    EXPECT_GT(maxAlpha, 0.9f);

    std::vector<std::pair<uint32, float>> expected;
    for (uint32 index = 0; index < simulation.Count(); ++index)
        expected.emplace_back(channels.SpawnIndices()[index], channels.Sizes()[index]);
    auto* playback = world.GetComponentForWrite<ParticlePlayback>(entity);
    playback->Paused = true;
    playback->SeekTime = 4;
    ++playback->Seek;
    for (int frame = 0; frame < 1000 && (frame == 0 || Emitter(system, entity).PreviewSeek.Pending); ++frame)
        system.Update(world, 0);
    const auto& preview = Emitter(system, entity);
    EXPECT_FALSE(preview.PreviewSeek.Pending);
    ASSERT_EQ(preview.Simulation.Count(), expected.size());
    for (uint32 index = 0; index < preview.Simulation.Count(); ++index)
    {
        EXPECT_EQ(preview.Simulation.Channels().SpawnIndices()[index], expected[index].first);
        EXPECT_FLOAT_EQ(preview.Simulation.Channels().Sizes()[index], expected[index].second);
    }
    world.GetComponentForWrite<ParticlePlayback>(entity)->Paused = false;
    world.GetComponentForWrite<ParticleEmitter3D>(entity)->Emitting = false;
    for (int tick = 0; tick < 420; ++tick)
        system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(system.State()->LiveParticles, 0u);
}

// A collision events buffer switched off through its ECS::ComponentDisabled tag reads as absent:
// the emitter's collisions are not written into it, and switching it back on collects them again.
TEST_F(ParticleSimulationSystemTest, SwitchedOffCollisionEventsBufferCollectsNothing)
{
    ECS::World world;
    // The plane sits above the emitter, so every particle touches it.
    const auto entity = AddEmitter(
        world, 12, 1.0f, R"(,{"type":"collision","id":3,"stage":"update","parameters":{"planeOffset":5}})");
    world.AddComponentImmediate(entity, ParticleCollisionEventsBuffer{});
    const auto bufferId = ECS::GetComponentTypeId<ParticleCollisionEventsBuffer>();
    ASSERT_TRUE(world.SetComponentEnabledImmediate(entity, bufferId, false));
    ParticleSimulationSystem system(NewState());
    for (int tick = 0; tick < 30; ++tick)
        system.Update(world, kFrame);
    EXPECT_EQ(world.GetComponent<ParticleCollisionEventsBuffer>(entity)->Count, 0u);

    ASSERT_TRUE(world.SetComponentEnabledImmediate(entity, bufferId, true));
    ++world.GetComponentForWrite<ParticlePlayback>(entity)->Restart;
    uint32 collected = 0;
    for (int tick = 0; tick < 30 && collected == 0; ++tick)
    {
        system.Update(world, kFrame);
        collected = world.GetComponent<ParticleCollisionEventsBuffer>(entity)->Count;
    }
    EXPECT_GT(collected, 0u);
}

// Two emitters with one seed and one stack, one near the origin and one 300 km out on X and Z. The
// particles spread from a small circle and drift slower than 0.47 m/s, which 32-bit world positions
// 300 km out cannot hold: there a tick moves a particle by less than half a step. Each particle keeps
// the same offset from its emitter at both places, within 1 mm.
TEST_F(ParticleSimulationSystemTest, AWorldSpaceEmitter300KilometersOutMovesItsParticlesAsAtTheOrigin)
{
    ECS::World world;
    const std::string drift =
        R"(,{"type":"shape","id":3,"stage":"birth","parameters":{"shape":"circle","radius":0.05}},)"
        R"({"type":"property","id":4,"stage":"birth","parameters":{"target":"velocity","operation":"set","value":[)"
        R"({"mode":"range","minimum":-0.3,"maximum":0.3},{"mode":"range","minimum":0.1,"maximum":0.4},)"
        R"({"mode":"range","minimum":-0.3,"maximum":0.3}]}})";
    const auto nearEmitter = AddEmitter(world, 12, 5.0f, drift);
    const auto farEmitter = AddEmitter(world, 12, 5.0f, drift);
    world.GetComponentForWrite<WorldTransform>(nearEmitter)->Position = Mathematics::WorldPosition{0.0125, 2.0, 0.02};
    world.GetComponentForWrite<WorldTransform>(farEmitter)->Position =
        Mathematics::WorldPosition{kFarFromOrigin + 0.0125, 2.0, kFarFromOrigin + 0.02};
    ParticleSimulationSystem system(NewState());
    for (int frame = 0; frame < 30; ++frame)
        system.Update(world, kFrame);

    const auto& nearEntry = Emitter(system, nearEmitter);
    const auto& farEntry = Emitter(system, farEmitter);
    ASSERT_EQ(nearEntry.Simulation.Count(), 12u);
    ASSERT_EQ(farEntry.Simulation.Count(), 12u);
    for (uint32 index = 0; index < nearEntry.Simulation.Count(); ++index)
    {
        const Mathematics::Vector3 nearOffset = OffsetFromEmitter(nearEntry, index);
        const Mathematics::Vector3 farOffset = OffsetFromEmitter(farEntry, index);
        EXPECT_NEAR(farOffset.x, nearOffset.x, 1.0e-3) << "particle " << index;
        EXPECT_NEAR(farOffset.y, nearOffset.y, 1.0e-3) << "particle " << index;
        EXPECT_NEAR(farOffset.z, nearOffset.z, 1.0e-3) << "particle " << index;
    }
}

// An emitter that moves from x = 511 m to x = 513 m crosses into the next 1,024 m sector, the corner
// its particles are kept relative to. Particles it emitted before stay at their world place.
TEST_F(ParticleSimulationSystemTest, AnEmitterThatCrossesASectorEdgeLeavesItsParticlesInPlace)
{
    ECS::World world;
    const auto entity =
        AddEmitter(world, 6, 5.0f, R"(,{"type":"trail","id":3,"stage":"update","parameters":{"lifetime":5,"points":8}})");
    world.GetComponentForWrite<WorldTransform>(entity)->Position = Mathematics::WorldPosition{511.0, 2.0, -3.0};
    ParticleSimulationSystem system(NewState());
    system.Update(world, kFrame);
    ASSERT_EQ(Emitter(system, entity).Simulation.Count(), 6u);
    ASSERT_EQ(Emitter(system, entity).Sector.x, 0);
    // A trail records its first points on the tick after its particle's birth.
    system.Update(world, kFrame);
    ASSERT_GT(Emitter(system, entity).Simulation.Trails().ActiveCount(), 0u);

    world.GetComponentForWrite<WorldTransform>(entity)->Position.X = 513.0;
    system.Update(world, kFrame);
    const auto& entry = Emitter(system, entity);
    ASSERT_EQ(entry.Sector.x, 1);
    ASSERT_EQ(entry.Simulation.Count(), 6u);
    for (uint32 index = 0; index < entry.Simulation.Count(); ++index)
    {
        const Mathematics::WorldPosition position = ParticleWorldPosition(entry, index);
        EXPECT_NEAR(position.X, 511.0, 1.0e-4) << "particle " << index;
        EXPECT_NEAR(position.Y, 2.0, 1.0e-4) << "particle " << index;
        EXPECT_NEAR(position.Z, -3.0, 1.0e-4) << "particle " << index;
        const Mathematics::WorldPosition drawn =
            Mathematics::WorldPosition::FromSector(entry.Sector, entry.Simulation.InterpolatedPosition(index));
        EXPECT_NEAR(drawn.X, 511.0, 1.0e-4) << "the previous tick's position moved with it, particle " << index;
    }
    const auto& trails = entry.Simulation.Trails();
    ASSERT_GT(trails.ActiveCount(), 0u);
    for (uint32 slot = 0; slot < trails.SlotCount(); ++slot)
    {
        if (!trails.IsActive(slot))
            continue;
        for (uint32 point = 0; point < trails.PointCount(slot); ++point)
        {
            const auto position = Mathematics::WorldPosition::FromSector(entry.Sector, trails.Point(slot, point).Position);
            EXPECT_NEAR(position.X, 511.0, 1.0e-4) << "trail " << slot << " point " << point;
            EXPECT_NEAR(position.Z, -3.0, 1.0e-4) << "trail " << slot << " point " << point;
        }
    }
}

// A parent at x = 511 m and its sub-emitter at x = 513 m, in the next sector: the child's particles
// start at the parent's event point.
TEST_F(ParticleSimulationSystemTest, ASubEmitterInTheNextSectorStartsItsParticlesAtTheParentsEventPoint)
{
    ECS::World world;
    const auto parent = AddEmitter(world, 1, 1.0f, SpawnInChild(3));
    const auto child = AddChild(world, parent);
    world.GetComponentForWrite<WorldTransform>(parent)->Position = Mathematics::WorldPosition{511.0, 2.0, -3.0};
    world.GetComponentForWrite<WorldTransform>(child)->Position = Mathematics::WorldPosition{513.0, 2.0, -3.0};
    ParticleSimulationSystem system(NewState());
    system.Update(world, kFrame);
    system.Update(world, kFrame);
    const auto& entry = Emitter(system, child);
    ASSERT_EQ(entry.Sector.x, 1);
    ASSERT_EQ(entry.Simulation.Count(), 3u);
    for (uint32 index = 0; index < entry.Simulation.Count(); ++index)
    {
        const Mathematics::WorldPosition position = ParticleWorldPosition(entry, index);
        EXPECT_NEAR(position.X, 511.0, 1.0e-4) << "particle " << index;
        EXPECT_NEAR(position.Z, -3.0, 1.0e-4) << "particle " << index;
    }
}

// A sub-emitter crosses into the next sector while the parent's spawn requests wait for its next tick.
// The requests move with its origin, so its particles start at the parent's event point.
TEST_F(ParticleSimulationSystemTest, SpawnRequestsThatWaitWhileTheirEmitterCrossesASectorEdgeKeepTheirPoint)
{
    ECS::World world;
    const auto parent = AddEmitter(world, 1, 1.0f, SpawnInChild(3));
    const auto child = AddChild(world, parent);
    world.GetComponentForWrite<WorldTransform>(parent)->Position = Mathematics::WorldPosition{511.0, 2.0, -3.0};
    world.GetComponentForWrite<WorldTransform>(child)->Position = Mathematics::WorldPosition{511.0, 2.0, -3.0};
    ParticleSimulationSystem system(NewState());
    system.Update(world, kFrame);
    ASSERT_EQ(Emitter(system, child).Simulation.Count(), 0u);
    world.GetComponentForWrite<WorldTransform>(child)->Position.X = 513.0;
    system.Update(world, kFrame);
    const auto& entry = Emitter(system, child);
    ASSERT_EQ(entry.Sector.x, 1);
    ASSERT_EQ(entry.Simulation.Count(), 3u);
    for (uint32 index = 0; index < entry.Simulation.Count(); ++index)
        EXPECT_NEAR(ParticleWorldPosition(entry, index).X, 511.0, 1.0e-4) << "particle " << index;
}

// An emitter that emits all the time moves from x = 511 m to x = 513 m in one frame, across the sector
// edge. The frame's particles spread along its path, as they do within one sector: the previous
// transform and the last tick's origin moved with the simulation's origin.
TEST_F(ParticleSimulationSystemTest, AnEmitterThatCrossesASectorEdgeSpreadsTheFramesParticlesAlongItsPath)
{
    ECS::World world;
    const auto entity = world.CreateEntity();
    ParticleEmitter3D emitter;
    emitter.Stack.Set(AddStack(StackJson(
        5.0f, R"({"type":"emitRate","id":2,"stage":"emission","parameters":{"rate":{"mode":"constant","value":600}}})")));
    emitter.Amount = 256;
    emitter.Seed = 17;
    world.AddComponentImmediate(entity, emitter);
    WorldTransform transform;
    transform.Position = Mathematics::WorldPosition{511.0, 2.0, -3.0};
    world.AddComponentImmediate(entity, transform);
    world.AddComponentImmediate(entity, ParticlePlayback{});
    ParticleSimulationSystem system(NewState());
    system.Update(world, kFrame);
    world.GetComponentForWrite<WorldTransform>(entity)->Position.X = 513.0;
    system.Update(world, kFrame);

    const auto& entry = Emitter(system, entity);
    ASSERT_EQ(entry.Sector.x, 1);
    ASSERT_GT(entry.Simulation.Count(), 0u);
    uint32 onThePath = 0;
    for (uint32 index = 0; index < entry.Simulation.Count(); ++index)
    {
        const double x = ParticleWorldPosition(entry, index).X;
        EXPECT_GE(x, 511.0 - 1.0e-3) << "particle " << index;
        EXPECT_LE(x, 513.0 + 1.0e-3) << "particle " << index;
        onThePath += x > 511.25 && x < 512.75 ? 1u : 0u;
    }
    EXPECT_GT(onThePath, 0u) << "the frame's particles lie between the two places";
}

// A Property processor that sets a Position in simulation or world space, on an emitter that simulates
// in world or local space, places the particle at that world point in every sector. Near the origin the
// stored value is the authored float, bit for bit.
TEST_F(ParticleSimulationSystemTest, APropertyThatSetsAPositionPlacesTheParticleAtThatWorldPointInEverySector)
{
    ECS::World world;
    const auto nearEmitter = AddEmitter(world, 1, 5.0f, PositionProperty(3, "set", "simulation", "10.1", "3.3", "-0.7"));
    const auto farEmitter = AddEmitter(world, 1, 5.0f, PositionProperty(3, "set", "simulation", "10.1", "3.3", "-0.7"));
    const auto farWorldEmitter = AddEmitter(world, 1, 5.0f, PositionProperty(3, "set", "world", "10.1", "3.3", "-0.7"));
    const auto farLocalEmitter = AddEmitter(world, 1, 5.0f, PositionProperty(3, "set", "world", "10.1", "3.3", "-0.7"));
    world.GetComponentForWrite<WorldTransform>(nearEmitter)->Position = Mathematics::WorldPosition{0.0125, 2.0, 0.02};
    world.GetComponentForWrite<WorldTransform>(farEmitter)->Position = Mathematics::WorldPosition{600.0, 2.0, 0.0};
    world.GetComponentForWrite<WorldTransform>(farWorldEmitter)->Position = Mathematics::WorldPosition{600.0, 2.0, 0.0};
    world.GetComponentForWrite<WorldTransform>(farLocalEmitter)->Position = Mathematics::WorldPosition{600.0, 2.0, 0.0};
    world.GetComponentForWrite<ParticleEmitter3D>(farLocalEmitter)->LocalSpace = true;
    ParticleSimulationSystem system(NewState());
    system.Update(world, kFrame);

    const auto& nearEntry = Emitter(system, nearEmitter);
    ASSERT_EQ(nearEntry.Simulation.Count(), 1u);
    const Mathematics::Vector3 nearPosition = nearEntry.Simulation.Channels().Positions()[0];
    EXPECT_EQ(nearPosition.x, 10.1f);
    EXPECT_EQ(nearPosition.y, 3.3f);
    EXPECT_EQ(nearPosition.z, -0.7f);
    const auto& farEntry = Emitter(system, farEmitter);
    const auto& farWorldEntry = Emitter(system, farWorldEmitter);
    const auto& farLocalEntry = Emitter(system, farLocalEmitter);
    ASSERT_EQ(farEntry.Sector.x, 1);
    ASSERT_EQ(farEntry.Simulation.Count(), 1u);
    ASSERT_EQ(farWorldEntry.Simulation.Count(), 1u);
    ASSERT_EQ(farLocalEntry.Simulation.Count(), 1u);
    for (const Mathematics::WorldPosition& position :
         {ParticleWorldPosition(farEntry, 0), ParticleWorldPosition(farWorldEntry, 0),
          LocalParticleWorldPosition(farLocalEntry, 0)})
    {
        EXPECT_NEAR(position.X, 10.1, 1.0e-3);
        EXPECT_NEAR(position.Y, 3.3, 1.0e-3);
        EXPECT_NEAR(position.Z, -0.7, 1.0e-3);
    }
}

// A Property processor that multiplies a Position in simulation space scales it about the world
// origin in every sector. Near the origin the result is the float product, bit for bit.
TEST_F(ParticleSimulationSystemTest, APropertyThatMultipliesAPositionScalesItAboutTheWorldOriginInEverySector)
{
    ECS::World world;
    const auto nearEmitter = AddEmitter(world, 1, 5.0f,
                                        PositionProperty(3, "set", "simulation", "1.1", "2.3", "-0.7") +
                                            PositionProperty(4, "multiply", "simulation", "3.7", "0.3", "1.9"));
    const auto farEmitter = AddEmitter(world, 1, 5.0f, PositionProperty(3, "multiply", "simulation", "2", "1", "1"));
    world.GetComponentForWrite<WorldTransform>(farEmitter)->Position = Mathematics::WorldPosition{600.0, 2.0, 0.0};
    ParticleSimulationSystem system(NewState());
    system.Update(world, kFrame);

    const auto& nearEntry = Emitter(system, nearEmitter);
    ASSERT_EQ(nearEntry.Simulation.Count(), 1u);
    const Mathematics::Vector3 nearPosition = nearEntry.Simulation.Channels().Positions()[0];
    EXPECT_EQ(nearPosition.x, 1.1f * 3.7f);
    EXPECT_EQ(nearPosition.y, 2.3f * 0.3f);
    EXPECT_EQ(nearPosition.z, -0.7f * 1.9f);
    const auto& farEntry = Emitter(system, farEmitter);
    ASSERT_EQ(farEntry.Sector.x, 1);
    ASSERT_EQ(farEntry.Simulation.Count(), 1u);
    const Mathematics::WorldPosition farPosition = ParticleWorldPosition(farEntry, 0);
    EXPECT_NEAR(farPosition.X, 1200.0, 1.0e-3);
    EXPECT_NEAR(farPosition.Y, 2.0, 1.0e-3);
}

// Two emitters 1 m apart on either side of the sector edge at x = 512 m, with one seed and one Noise
// field of 1,000 m wavelength. Both sample one continuous field, so their particles move alike.
TEST_F(ParticleSimulationSystemTest, TwoEmittersOnEitherSideOfASectorEdgeSampleOneNoiseField)
{
    for (const char* algorithm : kNoiseFields)
    {
        ECS::World world;
        const auto west = AddEmitter(world, 1, 5.0f, NoiseField(algorithm, "1000"));
        const auto east = AddEmitter(world, 1, 5.0f, NoiseField(algorithm, "1000"));
        world.GetComponentForWrite<WorldTransform>(west)->Position = Mathematics::WorldPosition{511.5, 2.0, 0.0};
        world.GetComponentForWrite<WorldTransform>(east)->Position = Mathematics::WorldPosition{512.5, 2.0, 0.0};
        ParticleSimulationSystem system(NewState());
        for (int frame = 0; frame < 30; ++frame)
            system.Update(world, kFrame);
        const auto& westEntry = Emitter(system, west);
        const auto& eastEntry = Emitter(system, east);
        ASSERT_EQ(westEntry.Sector.x, 0);
        ASSERT_EQ(eastEntry.Sector.x, 1);
        ASSERT_EQ(westEntry.Simulation.Count(), 1u);
        ASSERT_EQ(eastEntry.Simulation.Count(), 1u);
        const Mathematics::Vector3 westOffset = OffsetFromEmitter(westEntry, 0);
        const Mathematics::Vector3 eastOffset = OffsetFromEmitter(eastEntry, 0);
        EXPECT_GT(westOffset.Length(), 0.05f) << algorithm << ": the field moved the particle";
        EXPECT_NEAR(eastOffset.x, westOffset.x, 1.0e-2) << algorithm;
        EXPECT_NEAR(eastOffset.y, westOffset.y, 1.0e-2) << algorithm;
        EXPECT_NEAR(eastOffset.z, westOffset.z, 1.0e-2) << algorithm;
    }
}

// Two emitters at x = 511 m with one seed and one Noise field; after their burst one moves across the
// sector edge to x = 513 m. The particles of both stay together: the field did not jump at the crossing.
TEST_F(ParticleSimulationSystemTest, ANoiseFieldDoesNotJumpWhenItsEmitterCrossesASectorEdge)
{
    const std::string spread = R"(,{"type":"shape","id":4,"stage":"birth","parameters":{"shape":"circle","radius":0.5}})";
    for (const char* algorithm : kNoiseFields)
    {
        ECS::World world;
        const auto moving = AddEmitter(world, 6, 5.0f, NoiseField(algorithm, "20") + spread);
        const auto still = AddEmitter(world, 6, 5.0f, NoiseField(algorithm, "20") + spread);
        world.GetComponentForWrite<WorldTransform>(moving)->Position = Mathematics::WorldPosition{511.0, 2.0, -3.0};
        world.GetComponentForWrite<WorldTransform>(still)->Position = Mathematics::WorldPosition{511.0, 2.0, -3.0};
        ParticleSimulationSystem system(NewState());
        system.Update(world, kFrame);
        world.GetComponentForWrite<WorldTransform>(moving)->Position.X = 513.0;
        for (int frame = 0; frame < 29; ++frame)
            system.Update(world, kFrame);
        const auto& movingEntry = Emitter(system, moving);
        const auto& stillEntry = Emitter(system, still);
        ASSERT_EQ(movingEntry.Sector.x, 1);
        ASSERT_EQ(stillEntry.Sector.x, 0);
        ASSERT_EQ(movingEntry.Simulation.Count(), 6u);
        ASSERT_EQ(stillEntry.Simulation.Count(), 6u);
        for (uint32 index = 0; index < stillEntry.Simulation.Count(); ++index)
        {
            const Mathematics::WorldPosition movingPosition = ParticleWorldPosition(movingEntry, index);
            const Mathematics::WorldPosition stillPosition = ParticleWorldPosition(stillEntry, index);
            EXPECT_NEAR(movingPosition.X, stillPosition.X, 1.0e-3) << algorithm << ", particle " << index;
            EXPECT_NEAR(movingPosition.Y, stillPosition.Y, 1.0e-3) << algorithm << ", particle " << index;
            EXPECT_NEAR(movingPosition.Z, stillPosition.Z, 1.0e-3) << algorithm << ", particle " << index;
        }
    }
}

// A plane collider at y = 605 m under an emitter 300 km out and 600 m up: the emitter's sector
// corner is 1,024 m up, and the plane stays at its world height. Each collision event reports the
// exact world contact, within 1 mm.
TEST_F(ParticleSimulationSystemTest, ACollisionEvent300KilometersOutReportsTheExactWorldContact)
{
    ECS::World world;
    const auto entity = AddEmitter(
        world, 4, 1.0f, R"(,{"type":"collision","id":3,"stage":"update","parameters":{"planeOffset":605}})");
    world.GetComponentForWrite<WorldTransform>(entity)->Position =
        Mathematics::WorldPosition{kFarFromOrigin + 0.0125, 600.0, kFarFromOrigin + 0.02};
    world.AddComponentImmediate(entity, ParticleCollisionEventsBuffer{});
    ParticleSimulationSystem system(NewState());
    system.Update(world, kFrame);
    system.Update(world, kFrame);

    const auto& events = *world.GetComponent<ParticleCollisionEventsBuffer>(entity);
    ASSERT_GT(events.Count, 0u) << "every particle starts under the plane";
    for (uint32 index = 0; index < events.Count; ++index)
    {
        EXPECT_NEAR(events.Events[index].Position.X, kFarFromOrigin + 0.0125, 1.0e-3) << "event " << index;
        EXPECT_NEAR(events.Events[index].Position.Y, 605.0, 1.0e-3) << "event " << index;
        EXPECT_NEAR(events.Events[index].Position.Z, kFarFromOrigin + 0.02, 1.0e-3) << "event " << index;
    }
}

// The reach that the simulation publishes holds each particle at its previous and current tick, its size, scale,
// speed and step, and each trail segment's sphere, for a world-space and a local-space emitter away from the
// origin. Render extraction culls an emitter by it before it reads a particle.
TEST_F(ParticleSimulationSystemTest, ThePublishedReachHoldsEveryParticleAndTrailSegment)
{
    const std::string spreadAndTrail =
        R"(,{"type":"property","id":3,"stage":"birth","parameters":{"target":"velocity","operation":"set","value":[)"
        R"({"mode":"range","minimum":-2,"maximum":2},{"mode":"constant","value":3},{"mode":"range","minimum":-1,"maximum":1}]}})"
        R"(,{"type":"property","id":4,"stage":"birth","parameters":{"target":"size","operation":"set","value":[)"
        R"({"mode":"range","minimum":0.2,"maximum":0.7}]}})"
        R"(,{"type":"trail","id":5,"stage":"update","parameters":{"lifetime":5,"points":8}})";
    ECS::World world;
    const auto worldSpace = AddEmitter(world, 6, 5.0f, spreadAndTrail);
    const auto localSpace = AddEmitter(world, 6, 5.0f, spreadAndTrail);
    world.GetComponentForWrite<WorldTransform>(worldSpace)->Position = Mathematics::WorldPosition{5.0, 2.0, 1.0};
    world.GetComponentForWrite<WorldTransform>(localSpace)->Position = Mathematics::WorldPosition{-3.0, 1.0, 4.0};
    world.GetComponentForWrite<ParticleEmitter3D>(localSpace)->LocalSpace = true;
    ParticleSimulationSystem system(NewState());
    for (int frame = 0; frame < 6; ++frame)
        system.Update(world, kFrame);

    for (const auto entity : {worldSpace, localSpace})
    {
        const auto& entry = Emitter(system, entity);
        const auto& reach = entry.Reach;
        const auto& channels = entry.Simulation.Channels();
        ASSERT_EQ(channels.Count(), 6u) << "positive control: the burst is alive";
        const Mathematics::Vector3 emitterPosition{entry.Transform[3][0], entry.Transform[3][1], entry.Transform[3][2]};
        const Mathematics::Vector3 origin = entry.Emitter.LocalSpace ? Mathematics::Vector3{} : emitterPosition;
        const auto positions = channels.Positions();
        const auto previousPositions = channels.Get<Mathematics::Vector3>(Particles::ParticleChannel::PreviousPosition);
        float farthest = 0.0f;
        for (uint32 index = 0; index < channels.Count(); ++index)
        {
            farthest = std::max({farthest, (positions[index] - origin).Length(), (previousPositions[index] - origin).Length()});
            EXPECT_LE(std::abs(channels.Sizes()[index]), reach.Size);
            EXPECT_LE(channels.Velocities()[index].Length(), reach.Speed * (1.0f + 1.0e-6f));
            EXPECT_LE((positions[index] - previousPositions[index]).Length(), reach.Step * (1.0f + 1.0e-6f));
        }
        EXPECT_NEAR(reach.Distance, farthest, farthest * 1.0e-6f) << "the reach is the farthest particle";
        EXPECT_GT(reach.Speed, 3.0f) << "positive control: the particles move";
        EXPECT_GE(reach.Scale, 1.0f);
        const auto& trails = entry.Simulation.Trails();
        ASSERT_GT(trails.ActiveCount(), 0u) << "positive control: the particles record trails";
        for (uint32 slot = 0; slot < trails.SlotCount(); ++slot)
        {
            if (!trails.IsActive(slot))
                continue;
            for (uint32 index = 1; index < trails.PointCount(slot); ++index)
            {
                const auto& before = trails.Point(slot, index - 1);
                const auto& point = trails.Point(slot, index);
                const Mathematics::Vector3 middle = (before.Position + point.Position) * 0.5f;
                EXPECT_LE((middle - emitterPosition).Length() + (point.Position - before.Position).Length() * 0.5f,
                          reach.TrailDistance * (1.0f + 1.0e-6f));
                EXPECT_LE(point.Size, reach.TrailSize);
            }
        }
    }
    // A paused world-space emitter that moves leaves its particles where they are; its reach follows its position.
    world.GetComponentForWrite<ParticleEmitter3D>(worldSpace)->SimulationSpeed = 0.0f;
    world.GetComponentForWrite<WorldTransform>(worldSpace)->Position = Mathematics::WorldPosition{9.0, 2.0, 1.0};
    system.Update(world, kFrame);
    const auto& paused = Emitter(system, worldSpace);
    const Mathematics::Vector3 movedTo{paused.Transform[3][0], paused.Transform[3][1], paused.Transform[3][2]};
    const auto pausedPositions = paused.Simulation.Channels().Positions();
    const auto pausedPrevious = paused.Simulation.Channels().Get<Mathematics::Vector3>(Particles::ParticleChannel::PreviousPosition);
    float farthestFromMove = 0.0f;
    for (uint32 index = 0; index < paused.Simulation.Count(); ++index)
        farthestFromMove = std::max({farthestFromMove, (pausedPositions[index] - movedTo).Length(),
                                     (pausedPrevious[index] - movedTo).Length()});
    EXPECT_NEAR(paused.Reach.Distance, farthestFromMove, farthestFromMove * 1.0e-6f);
}

// A paused preview that seeks back to the same time after a parameter edit shows the edited particles, and the
// reach holds them. The seek ends in one frame at the same clock and count, at the same place.
TEST_F(ParticleSimulationSystemTest, ASeekToTheSameTimeAfterAParameterEditMeasuresTheReachAgain)
{
    ECS::World world;
    const auto asset = AddStackAsset(SizedBurst(6, 0.5f));
    const auto entity = AddEmitterOf(world, asset->GetGUID());
    world.AddComponentImmediate(entity, ParticlePlayback{});
    ParticleSimulationSystem system(NewState());
    auto* playback = world.GetComponentForWrite<ParticlePlayback>(entity);
    playback->Paused = true;
    playback->SeekTime = 0.1;
    ++playback->Seek;
    system.Update(world, kFrame);
    ASSERT_FALSE(Emitter(system, entity).PreviewSeek.Pending) << "positive control: the seek ends in one frame";
    ASSERT_EQ(Emitter(system, entity).Simulation.Count(), 6u);
    ASSERT_FLOAT_EQ(Emitter(system, entity).Reach.Size, 0.5f);

    ASSERT_TRUE(asset->LoadFromData(Bytes(SizedBurst(6, 2.0f))));
    system.Update(world, kFrame);
    ++world.GetComponentForWrite<ParticlePlayback>(entity)->Seek;
    system.Update(world, kFrame);
    const auto& entry = Emitter(system, entity);
    ASSERT_FALSE(entry.PreviewSeek.Pending);
    ASSERT_FLOAT_EQ(entry.Simulation.Channels().Sizes()[0], 2.0f) << "positive control: the seek runs the edited stack";
    EXPECT_FLOAT_EQ(entry.Reach.Size, 2.0f);
}

// A paused emitter and an emitter at simulation speed 0 take no tick. Their simulation revision stays the same,
// so the system keeps their reach and does not measure it again in the frames that follow.
TEST_F(ParticleSimulationSystemTest, APausedEmitterKeepsItsReachWithoutANewMeasure)
{
    constexpr float kMarker = -1.0f;
    const std::string rise =
        R"(,{"type":"property","id":3,"stage":"birth","parameters":{"target":"velocity","operation":"set","value":[)"
        R"({"mode":"constant","value":0},{"mode":"constant","value":3},{"mode":"constant","value":0}]}})";
    ECS::World world;
    const auto paused = AddEmitter(world, 6, 5.0f, rise);
    const auto stopped = AddEmitter(world, 6, 5.0f, rise);
    ParticleSimulationSystem system(NewState());
    for (int frame = 0; frame < 4; ++frame)
        system.Update(world, kFrame);
    world.GetComponentForWrite<ParticlePlayback>(paused)->Paused = true;
    world.GetComponentForWrite<ParticleEmitter3D>(stopped)->SimulationSpeed = 0.0f;
    system.Update(world, kFrame);

    uint64 revisions[2] = {};
    const ECS::EntityHandle entities[2] = {paused, stopped};
    for (int index = 0; index < 2; ++index)
    {
        auto& entry = **system.State()->Emitters.Find(entities[index]);
        ASSERT_EQ(entry.Simulation.Count(), 6u) << "positive control: the burst is alive";
        ASSERT_GT(entry.Reach.Distance, 0.0f) << "positive control: the reach was measured";
        entry.Reach.Distance = kMarker;
        revisions[index] = entry.Simulation.Revision();
    }
    for (int frame = 0; frame < 3; ++frame)
        system.Update(world, kFrame);
    for (int index = 0; index < 2; ++index)
    {
        const auto& entry = Emitter(system, entities[index]);
        EXPECT_EQ(entry.Simulation.Revision(), revisions[index]) << "emitter " << index;
        EXPECT_EQ(entry.Reach.Distance, kMarker) << "emitter " << index << ": the reach was measured again";
    }
}
