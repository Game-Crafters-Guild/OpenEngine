// The particle simulation on the job workers: several emitters at the same time, with the bits that one emitter
// after another gives, no allocation in a steady frame, and the ticks of prewarmed emitters spread over the frames.

#include "Components/Name.h"
#include "Components/Rendering/Particles.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/AllocationCountScope.h"
#include "ParticleSimulationTestSupport.h"
#include "Particles/ParticleProcessor/ParticleProcessorRegistry.h"
#include "Particles/Processors/ParticleDragProcessor.h"
#include "Particles/Systems/ParticleSimulationSystem.h"
#include "Physics/PhysicsWorld.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "Types/StringId.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Components;
using namespace GameEngine::Testing;
using Particles::ParticleChannel;
using Particles::ParticleChannels;
using Particles::ParticleEmitterState;
using Particles::ParticleSimulationSystem;
using Particles::ParticleUpdateEnd;

namespace
{
constexpr float kFrame = 1.0f / 30.0f;
constexpr size_t kWorkers = 3;
// The emitter of the comparison's scene that CommandEmitters moves.
constexpr size_t kMovedEmitter = 8;

// Where the emitters that run the processor "test.meet" wait for each other.
struct Meeting
{
    std::mutex Mutex;
    std::condition_variable Arrived;
    bool Open = false;
    uint32 Inside = 0;
    uint32 MostInside = 0;
};
Meeting g_Meeting;

// Holds the emitter until a second one is inside. When nobody comes, the meeting closes and holds no other emitter.
void ExecuteMeet(Particles::ParticleProcessorContext&)
{
    constexpr std::chrono::seconds kLongestWait{10};
    std::unique_lock lock(g_Meeting.Mutex);
    if (!g_Meeting.Open)
        return;
    g_Meeting.MostInside = std::max(g_Meeting.MostInside, ++g_Meeting.Inside);
    g_Meeting.Arrived.notify_all();
    if (!g_Meeting.Arrived.wait_for(lock, kLongestWait, [] { return g_Meeting.MostInside > 1; }))
        g_Meeting.Open = false;
    --g_Meeting.Inside;
}

// The JSON of the update processor "test.meet", registered at the first call.
std::string MeetProcessor()
{
    static const bool registered = []
    {
        auto meet = Particles::ParticleDragProcessor();
        meet.Id = "test.meet";
        meet.Execute = ExecuteMeet;
        return Particles::ParticleProcessorRegistry::Register(meet);
    }();
    EXPECT_TRUE(registered);
    return R"(,{"type":"test.meet","id":3,"stage":"update"})";
}

// Particles born all the time in a sphere, which drift in gradient noise and leave trails.
const std::string kDrift =
    R"({"type":"emitRate","id":2,"stage":"emission","parameters":{"rate":{"mode":"constant","value":240}}})"
    R"(,{"type":"shape","id":3,"stage":"birth","parameters":{"shape":"sphere","radius":2}})"
    R"(,{"type":"noise","id":4,"stage":"update","parameters":{"algorithm":"gradient","octaves":2}})"
    R"(,{"type":"trail","id":5,"stage":"update"})";

// A burst that repeats and touches a plane above it in its first tick. The id 3 is free for SpawnInChild.
const std::string kContact =
    R"({"type":"emitBurst","id":2,"stage":"emission","parameters":{"count":96,"repeatInterval":0.3}})"
    R"(,{"type":"shape","id":4,"stage":"birth","parameters":{"shape":"sphere","radius":1}})"
    R"(,{"type":"collision","id":5,"stage":"update","parameters":{"planeOffset":5,"bounce":0.5}})";

// A burst that repeats and falls on the bodies of the physics world.
const std::string kFall =
    R"({"type":"emitBurst","id":2,"stage":"emission","parameters":{"count":64,"repeatInterval":0.6}})"
    R"(,{"type":"shape","id":3,"stage":"birth","parameters":{"shape":"sphere","radius":0.4}})"
    R"(,{"type":"acceleration","id":4,"stage":"update"})"
    R"(,{"type":"collision","id":5,"stage":"update","parameters":{"source":"physics","bounce":0.5}})";

// Particles that are pulled to the entity in target slot 1, turn around it, and end at it.
const std::string kFollow =
    R"({"type":"emitRate","id":2,"stage":"emission","parameters":{"rate":{"mode":"constant","value":120}}})"
    R"(,{"type":"shape","id":3,"stage":"birth","parameters":{"shape":"sphere","radius":2}})"
    R"(,{"type":"attract","id":4,"stage":"update","parameters":{"anchor":"target1","falloff":"inverse"}})"
    R"(,{"type":"orbit","id":5,"stage":"update","parameters":{"anchor":"target1"}})"
    R"(,{"type":"collision","id":6,"stage":"update","parameters":{"source":"sphere","anchor":"target1",)"
    R"("killOnContact":true}})";

// Two emitters 24 m apart that have the edge between two world sectors at x = 512 m between them, so each simulates
// around an origin of its own.
constexpr double kSectorEdge = 512.0;
constexpr double kFromSectorEdge = 12.0;

// A physics world with one static box: the ground with its top at y = 0 under the falling emitters.
class ScopedGround
{
  public:
    ScopedGround()
    {
        PhysicsECS::PhysicsWorldService::Initialize({}, nullptr);
        auto& physics = PhysicsECS::PhysicsWorldService::Get();
        Physics::BoxShapeDef box{};
        box.halfExtents = {50.0f, 1.0f, 50.0f};
        Physics::BodySettings ground{};
        ground.position = {kSectorEdge, -1.0, 0.0};
        ground.shape = physics.CreateShape(box);
        ground.motionType = Physics::MotionType::Static;
        ground.layer = Physics::Layers::Static;
        physics.CreateBody(ground);
    }
    ~ScopedGround() { PhysicsECS::PhysicsWorldService::Shutdown(); }
    ScopedGround(const ScopedGround&) = delete;
    ScopedGround& operator=(const ScopedGround&) = delete;
};

template <typename T>
bool SameBits(const T& a, const T& b)
{
    return std::memcmp(&a, &b, sizeof(T)) == 0;
}

template <typename T>
bool SameElements(const ParticleChannels& a, const ParticleChannels& b, ParticleChannel channel)
{
    return std::memcmp(a.Get<T>(channel).data(), b.Get<T>(channel).data(), a.Count() * sizeof(T)) == 0;
}

bool SameChannel(const ParticleChannels& a, const ParticleChannels& b, ParticleChannel channel)
{
    switch (Particles::ChannelElementSize(channel))
    {
    case sizeof(Mathematics::Vector4):
        return SameElements<Mathematics::Vector4>(a, b, channel);
    case sizeof(Mathematics::Vector3):
        return SameElements<Mathematics::Vector3>(a, b, channel);
    case sizeof(uint64):
        return SameElements<uint64>(a, b, channel);
    default:
        return SameElements<uint32>(a, b, channel);
    }
}

bool SameTrails(const Particles::ParticleTrailStore& a, const Particles::ParticleTrailStore& b)
{
    if (a.ActiveCount() != b.ActiveCount() || a.SlotCount() != b.SlotCount())
        return false;
    for (uint32 slot = 0; slot < a.SlotCount(); ++slot)
    {
        if (a.IsActive(slot) != b.IsActive(slot) || a.ParticleId(slot) != b.ParticleId(slot) ||
            a.PointCount(slot) != b.PointCount(slot))
            return false;
        for (uint32 index = 0; index < a.PointCount(slot); ++index)
        {
            const auto& pointA = a.Point(slot, index);
            const auto& pointB = b.Point(slot, index);
            if (!SameBits(pointA.Position, pointB.Position) || !SameBits(pointA.Size, pointB.Size) ||
                !SameBits(pointA.Color, pointB.Color) || !SameBits(pointA.Time, pointB.Time) ||
                !SameBits(pointA.Distance, pointB.Distance))
                return false;
        }
    }
    return true;
}

bool SameReach(const Particles::ParticleEmitterReach& a, const Particles::ParticleEmitterReach& b)
{
    return SameBits(a.Distance, b.Distance) && SameBits(a.Size, b.Size) && SameBits(a.Scale, b.Scale) &&
           SameBits(a.Speed, b.Speed) && SameBits(a.Step, b.Step) && SameBits(a.TrailDistance, b.TrailDistance) &&
           SameBits(a.TrailSize, b.TrailSize) && a.MeasuredRevision == b.MeasuredRevision;
}

bool SameEvents(const ParticleCollisionEventsBuffer& a, const ParticleCollisionEventsBuffer& b)
{
    if (a.Count != b.Count)
        return false;
    for (uint32 index = 0; index < a.Count; ++index)
    {
        const auto& eventA = a.Events[index];
        const auto& eventB = b.Events[index];
        if (eventA.Emitter != eventB.Emitter || eventA.ParticleId != eventB.ParticleId ||
            eventA.KilledParticle != eventB.KilledParticle || !SameBits(eventA.Position, eventB.Position) ||
            !SameBits(eventA.Normal, eventB.Normal) || !SameBits(eventA.Velocity, eventB.Velocity) ||
            !SameBits(eventA.Speed, eventB.Speed))
            return false;
    }
    return true;
}

// The first part of their state in which the two emitters differ, or nothing when they are the same bit for bit.
std::string FirstDifference(const ParticleEmitterState& a, const ParticleEmitterState& b)
{
    const auto& left = a.Simulation;
    const auto& right = b.Simulation;
    if (left.Count() != right.Count())
        return "the particle count";
    if (!SameBits(left.Elapsed(), right.Elapsed()) || !SameBits(left.DroppedTime(), right.DroppedTime()) ||
        !SameBits(left.Interpolation(), right.Interpolation()) || left.StepsLastFrame() != right.StepsLastFrame() ||
        left.Revision() != right.Revision())
        return "the clock";
    if (left.Channels().Mask() != right.Channels().Mask())
        return "the channel mask";
    for (uint32 index = 0; index < Particles::kParticleChannelCount; ++index)
    {
        const auto channel = static_cast<ParticleChannel>(index);
        if (left.Channels().Has(channel) && !SameChannel(left.Channels(), right.Channels(), channel))
            return std::string(Particles::ParticleChannelName(channel));
    }
    if (!SameTrails(left.Trails(), right.Trails()))
        return "the trails";
    if (left.SpawnEvents().size() != right.SpawnEvents().size())
        return "the spawn events";
    return SameReach(a.Reach, b.Reach) ? "" : "the reach";
}

// One world of the comparison, its simulation and the entities that the comparison reads.
struct Side
{
    ECS::World World;
    ParticleSimulationSystem System;
    std::vector<ECS::EntityHandle> Emitters;
    std::vector<ECS::EntityHandle> EventBuffers;

    explicit Side(std::shared_ptr<Particles::ParticleWorldState> state, ParticleUpdateEnd end = ParticleUpdateEnd::InUpdate)
        : System(std::move(state), end)
    {
    }

    // One update with a system after it that moves components of the emitters in memory. When the update ends at its
    // first reader, that system runs while the emitters simulate.
    void Step(int frame, float deltaTime)
    {
        System.Update(World, deltaTime);
        const ECS::EntityHandle emitter = Emitters[frame % 2 == 0 ? 0 : 9];
        if (World.GetComponent<Name>(emitter))
            World.RemoveComponentImmediate<Name>(emitter);
        else
            World.AddComponentImmediate(emitter, Name{});
        System.EndUpdate(World);
    }

    // The particles that the emitters hold, counted at the emitters.
    uint32 HeldParticles() const
    {
        uint32 held = 0;
        for (const ECS::EntityHandle entity : Emitters)
            held += Emitter(System, entity).Simulation.Count();
        return held;
    }

    bool IsSeeking() const
    {
        return std::ranges::any_of(Emitters, [this](ECS::EntityHandle entity)
                                   { return Emitter(System, entity).PreviewSeek.Pending; });
    }
};

void ExpectSameBits(const Side& serial, const Side& workers, int frame)
{
    const auto& expected = *serial.System.State();
    const auto& actual = *workers.System.State();
    ASSERT_EQ(actual.LiveParticles, expected.LiveParticles) << "frame " << frame;
    ASSERT_EQ(actual.EmittersTicked, expected.EmittersTicked) << "frame " << frame;
    ASSERT_EQ(actual.Showing.size(), expected.Showing.size()) << "frame " << frame;
    for (size_t index = 0; index < expected.Showing.size(); ++index)
        ASSERT_EQ(actual.Showing[index]->Entity, expected.Showing[index]->Entity) << "frame " << frame;
    for (const ECS::EntityHandle entity : serial.Emitters)
    {
        ASSERT_EQ(FirstDifference(Emitter(serial.System, entity), Emitter(workers.System, entity)), "")
            << "frame " << frame << ", emitter " << entity.ToString();
        const auto* expectedReport = serial.World.GetComponent<ParticlePlayback>(entity);
        const auto* report = workers.World.GetComponent<ParticlePlayback>(entity);
        ASSERT_EQ(report->LiveCount, expectedReport->LiveCount) << "frame " << frame;
        ASSERT_EQ(report->SimulatedSteps, expectedReport->SimulatedSteps) << "frame " << frame;
        ASSERT_EQ(report->SimulatedTime, expectedReport->SimulatedTime) << "frame " << frame;
        ASSERT_EQ(report->PendingEventCount, 0u) << "frame " << frame;
    }
    for (const ECS::EntityHandle entity : serial.EventBuffers)
        ASSERT_TRUE(SameEvents(*serial.World.GetComponent<ParticleCollisionEventsBuffer>(entity),
                               *workers.World.GetComponent<ParticleCollisionEventsBuffer>(entity)))
            << "frame " << frame << ", collision events of " << entity.ToString();
}

// The jobs that threads outside the pool published, helpers of a fork among them.
uint64 PublishedJobs(const JobSystem::WorkStealingThreadPool& pool)
{
    return pool.GetStatistics().GlobalPushes;
}

class ParticleSimulationJobsTest : public ParticleSimulationSystemTest
{
  protected:
    // An emitter of `amount` particles that runs `processors` and takes commands.
    ECS::EntityHandle AddCommandedEmitter(ECS::World& world, uint32 amount, float lifetime, const std::string& processors)
    {
        const auto entity = AddEmitterOf(world, AddStack(StackJson(lifetime, processors)));
        world.GetComponentForWrite<ParticleEmitter3D>(entity)->Amount = amount;
        world.AddComponentImmediate(entity, ParticlePlayback{});
        return entity;
    }

    // Emitters of every kind that touches something shared: contacts that more than fill the event buffer that the
    // emitters share, a parent that spawns into its child, noise, trails, two that follow one entity that moves, and
    // falls on the ground of the physics world.
    // Every world that this fills gets the same entities.
    void FillScene(Side& side, uint32 maxParticles)
    {
        for (int set = 0; set < 3; ++set)
        {
            side.Emitters.push_back(AddCommandedEmitter(side.World, 256, 0.8f, kDrift));
            side.Emitters.push_back(AddCommandedEmitter(side.World, 128, 0.2f, kContact));
            const auto parent = AddCommandedEmitter(side.World, 96, 0.2f, kContact + SpawnInChild(2));
            side.Emitters.push_back(parent);
            side.Emitters.push_back(AddChild(side.World, parent));
        }
        for (int follower = 0; follower < 2; ++follower)
        {
            const auto entity = AddCommandedEmitter(side.World, 128, 0.9f, kFollow);
            side.World.GetComponentForWrite<ParticleEmitter3D>(entity)->Targets[0].Entity = side.Emitters[kMovedEmitter];
            side.Emitters.push_back(entity);
        }
        for (int fall = 0; fall < 4; ++fall)
        {
            const auto entity = AddCommandedEmitter(side.World, 128, 0.9f, kFall);
            side.World.GetComponentForWrite<WorldTransform>(entity)->Position = Mathematics::WorldPosition{
                kSectorEdge + (fall % 2 == 0 ? -kFromSectorEdge : kFromSectorEdge), 0.5, 2.0 * fall};
            side.Emitters.push_back(entity);
        }
        side.World.AddComponentImmediate(side.Emitters[1], ParticleCollisionEventsBuffer{});
        const auto shared = side.World.CreateEntity();
        side.World.AddComponentImmediate(shared, ParticleCollisionEventsBuffer{});
        side.World.AddComponentImmediate(shared, ParticleWorldSettings{maxParticles});
        side.EventBuffers = {side.Emitters[1], shared};
    }
};

// The commands of the comparison: a restart, a pause with a single step, a game event, a move and a switched-off
// emitter, each on another emitter.
void CommandEmitters(Side& side, int frame)
{
    const auto playback = [&side](size_t index)
    { return side.World.GetComponentForWrite<ParticlePlayback>(side.Emitters[index]); };
    if (frame == 10)
        ++playback(0)->Restart;
    if (frame == 12)
        playback(4)->Paused = true;
    if (frame == 14)
        ++playback(4)->SingleStep;
    if (frame == 16)
        playback(4)->Paused = false;
    if (frame == 18)
        EXPECT_TRUE(playback(5)->SendEvent("Flash"_sid));
    if (frame == 20)
        side.World.GetComponentForWrite<ParticleEmitter3D>(side.Emitters[9])->Emitting = false;
    side.World.GetComponentForWrite<WorldTransform>(side.Emitters[kMovedEmitter])->Position.X = 0.05 * frame;
}
} // namespace

// Two emitters are inside their processors at the same time: the simulation does not run one emitter after another.
TEST_F(ParticleSimulationJobsTest, SeveralEmittersSimulateAtTheSameTime)
{
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    ECS::World world;
    world.SetJobSystem(&pool);
    for (int emitter = 0; emitter < 4; ++emitter)
        AddEmitter(world, 512, 10.0f, MeetProcessor());
    ParticleSimulationSystem system(NewState());
    system.Update(world, kFrame);
    ASSERT_EQ(system.State()->LiveParticles, 4u * 512u);

    g_Meeting.Open = true;
    system.Update(world, kFrame);
    g_Meeting.Open = false;
    EXPECT_GT(g_Meeting.MostInside, 1u);
}

// The workers give the bits of the serial loop: every channel, trail, reach, collision event buffer, report and spawn
// into a child, with room for every emitter in the world's particle budget and with a budget that cuts them short, and
// with the end of the update in its own system and at its first reader.
TEST_F(ParticleSimulationJobsTest, TheWorkersGiveTheBitsOfOneEmitterAfterAnother)
{
    constexpr uint32 kRoomForAll = 65536;
    constexpr uint32 kShort = 500;
    struct Case
    {
        uint32 MaxParticles;
        ParticleUpdateEnd End;
    };
    const ScopedGround ground;
    for (const auto [maxParticles, end] : {Case{kRoomForAll, ParticleUpdateEnd::InUpdate},
                                           Case{kRoomForAll, ParticleUpdateEnd::AtFirstReader},
                                           Case{kShort, ParticleUpdateEnd::AtFirstReader}})
    {
        SCOPED_TRACE("a budget of " + std::to_string(maxParticles) + " particles, the end " +
                     (end == ParticleUpdateEnd::InUpdate ? "in the update" : "at the first reader"));
        JobSystem::WorkStealingThreadPool pool(kWorkers);
        Side serial(NewState());
        Side workers(NewState(), end);
        workers.World.SetJobSystem(&pool);
        FillScene(serial, maxParticles);
        FillScene(workers, maxParticles);
        ASSERT_EQ(workers.Emitters, serial.Emitters);

        uint32 mostEvents = 0;
        uint32 mostLive = 0;
        uint32 mostInChild = 0;
        size_t groundContacts = 0;
        const uint64 publishedBefore = PublishedJobs(pool);
        for (int frame = 0; frame < 60; ++frame)
        {
            for (Side* side : {&serial, &workers})
            {
                CommandEmitters(*side, frame);
                side->Step(frame, kFrame);
            }
            ASSERT_NO_FATAL_FAILURE(ExpectSameBits(serial, workers, frame));
            for (const ECS::EntityHandle buffer : workers.EventBuffers)
                mostEvents = std::max(mostEvents, workers.World.GetComponent<ParticleCollisionEventsBuffer>(buffer)->Count);
            mostLive = std::max(mostLive, workers.HeldParticles());
            mostInChild = std::max(mostInChild, Emitter(workers.System, workers.Emitters[3]).Simulation.Count());
            groundContacts += Emitter(workers.System, workers.Emitters.back()).Simulation.Collisions().size();
        }
        EXPECT_EQ(mostEvents, ParticleCollisionEventsBuffer::kMaxEvents) << "positive control: the contacts fill the buffer";
        EXPECT_GT(mostInChild, 0u) << "positive control: the parent spawns into its child";
        if (maxParticles == kShort)
        {
            EXPECT_EQ(mostLive, kShort) << "the emitters fill the budget and never hold more";
            continue;
        }
        EXPECT_GT(mostLive, kShort) << "positive control: the short budget cuts this scene";
        EXPECT_GT(groundContacts, 0u) << "positive control: the particles of the last emitter fall on the ground";
        EXPECT_GT(PublishedJobs(pool), publishedBefore) << "positive control: the simulation asked for workers";

        // A seek runs in chunks of wall-clock time, so the two worlds are compared when both have finished it.
        for (Side* side : {&serial, &workers})
        {
            auto* playback = side->World.GetComponentForWrite<ParticlePlayback>(side->Emitters[6]);
            playback->Paused = true;
            playback->SeekTime = 0.45;
            ++playback->Seek;
        }
        do
        {
            serial.Step(0, 0.0f);
            workers.Step(0, 0.0f);
        } while (serial.IsSeeking() || workers.IsSeeking());
        serial.Step(0, 0.0f);
        workers.Step(0, 0.0f);
        EXPECT_NEAR(Emitter(workers.System, workers.Emitters[6]).Simulation.Elapsed(), 0.43, 0.02)
            << "positive control: the emitter was sought";
        ASSERT_NO_FATAL_FAILURE(ExpectSameBits(serial, workers, 60));
    }
}

// A steady frame allocates nothing on any thread.
TEST_F(ParticleSimulationJobsTest, ASteadyFrameOnTheWorkersAllocatesNothing)
{
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    ECS::World world;
    world.SetJobSystem(&pool);
    for (int emitter = 0; emitter < 12; ++emitter)
        AddCommandedEmitter(world, 256, 0.8f, emitter % 2 == 0 ? kDrift : kContact);
    const auto follower = AddCommandedEmitter(world, 256, 0.8f, kFollow);
    world.GetComponentForWrite<ParticleEmitter3D>(follower)->Targets[0].Entity = AddCommandedEmitter(world, 0, 1.0f, "");
    ParticleSimulationSystem system(NewState(), ParticleUpdateEnd::AtFirstReader);
    const auto step = [&system, &world]
    {
        system.Update(world, kFrame);
        system.EndUpdate(world);
    };
    for (int frame = 0; frame < 240; ++frame)
        step();
    ASSERT_GT(system.State()->LiveParticles, 1000u);

    const uint64 publishedBefore = PublishedJobs(pool);
    const Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
    for (int frame = 0; frame < 60; ++frame)
        step();
    const uint64 allocated = allocations.Count();
    EXPECT_EQ(allocated, 0u);
    EXPECT_GT(PublishedJobs(pool), publishedBefore) << "positive control: the frames ran on the workers";
}

// A frame in which no emitter owes a tick wakes no worker; the frames between two ticks of slow emitters are such.
TEST_F(ParticleSimulationJobsTest, AFrameWithNoTickDueWakesNoWorker)
{
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    ECS::World world;
    world.SetJobSystem(&pool);
    for (int emitter = 0; emitter < 4; ++emitter)
        world.GetComponentForWrite<ParticleEmitter3D>(AddEmitter(world, 512, 10.0f))->TicksPerSecond = 12;
    ParticleSimulationSystem system(NewState());
    system.Update(world, 0.1f);
    ASSERT_EQ(system.State()->LiveParticles, 4u * 512u);

    uint32 restingFrames = 0;
    uint64 publishedInRestingFrames = 0;
    uint64 publishedInTickingFrames = 0;
    for (int frame = 0; frame < 60; ++frame)
    {
        const uint64 before = PublishedJobs(pool);
        system.Update(world, 1.0f / 120.0f);
        const bool ticked = system.State()->EmittersTicked > 0;
        (ticked ? publishedInTickingFrames : publishedInRestingFrames) += PublishedJobs(pool) - before;
        restingFrames += ticked ? 0u : 1u;
    }
    EXPECT_GE(restingFrames, 50u);
    EXPECT_EQ(publishedInRestingFrames, 0u);
    EXPECT_GT(publishedInTickingFrames, 0u) << "positive control: the frames with a tick ask for workers";
}

// 120 emitters that prewarm together and tick 12 times a second at 120 frames a second: each frame gets about its
// even share of the ticks, 12, and no frame gets them all.
TEST_F(ParticleSimulationJobsTest, PrewarmedEmittersTickInDifferentFrames)
{
    constexpr uint32 kEmitters = 120;
    constexpr uint32 kFramesPerTick = 10;
    constexpr float kDisplayFrame = 1.0f / 120.0f;
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    ECS::World world;
    world.SetJobSystem(&pool);
    const GUID stack = AddStack(StackJson(1.0e6f, Burst(4)));
    for (uint32 index = 0; index < kEmitters; ++index)
    {
        auto* emitter = world.GetComponentForWrite<ParticleEmitter3D>(AddEmitterOf(world, stack));
        emitter->TicksPerSecond = 12;
        emitter->PrewarmSeconds = 1.0f;
    }
    ParticleSimulationSystem system(NewState());
    const auto& state = *system.State();
    const uint64 publishedBefore = PublishedJobs(pool);
    system.Update(world, kDisplayFrame);
    EXPECT_GT(PublishedJobs(pool), publishedBefore) << "the prewarm runs on the workers from its first frame";
    while (state.Showing.size() < kEmitters)
        system.Update(world, kDisplayFrame);

    uint32 mostTicked = 0;
    uint32 ticked = 0;
    for (uint32 frame = 0; frame < 4 * kFramesPerTick; ++frame)
    {
        system.Update(world, kDisplayFrame);
        mostTicked = std::max(mostTicked, state.EmittersTicked);
        ticked += state.EmittersTicked;
    }
    EXPECT_GE(ticked, 3 * kEmitters) << "positive control: every emitter ticks at its rate";
    EXPECT_LE(mostTicked, 2 * kEmitters / kFramesPerTick);
}

// Emitters that do not prewarm keep the timing that the game started them with: they tick together.
TEST_F(ParticleSimulationJobsTest, EmittersWithoutAPrewarmKeepTheirTiming)
{
    constexpr uint32 kEmitters = 16;
    ECS::World world;
    const GUID stack = AddStack(StackJson(10.0f, Burst(4)));
    for (uint32 index = 0; index < kEmitters; ++index)
        world.GetComponentForWrite<ParticleEmitter3D>(AddEmitterOf(world, stack))->TicksPerSecond = 12;
    ParticleSimulationSystem system(NewState());
    uint32 tickingFrames = 0;
    for (int frame = 0; frame < 45; ++frame)
    {
        system.Update(world, 1.0f / 120.0f);
        const uint32 ticked = system.State()->EmittersTicked;
        EXPECT_TRUE(ticked == 0 || ticked == kEmitters) << "frame " << frame << ": " << ticked << " emitters ticked";
        tickingFrames += ticked > 0 ? 1u : 0u;
    }
    EXPECT_EQ(tickingFrames, 4u);
}
