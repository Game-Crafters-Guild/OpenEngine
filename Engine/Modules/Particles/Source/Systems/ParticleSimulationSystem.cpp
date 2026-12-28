#include "Particles/Systems/ParticleSimulationSystem.h"

#include "ParticleEmitterJobs.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Name.h"
#include "Components/Transform.h"
#include "Components/TransformHistoryCut.h"
#include "Core/DebugMetrics.h"
#include "ECS/ECSTemplates.h"
#include "Logger/Logger.h"
#include "ParticleProcessor/ParticleProcessorRevision.h"
#include "Particles/Assets/ParticleStackAsset.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "Types/Fnv1a.h"

#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <chrono>

namespace GameEngine::Particles
{
namespace
{
using namespace Components;
using Clock = std::chrono::steady_clock;

std::shared_ptr<const CompiledParticleStack> DefaultStack()
{
    static const std::shared_ptr<const CompiledParticleStack> stack = []
    {
        std::vector<StackDiagnostic> diagnostics;
        return CompileParticleStack(std::make_shared<const StackDocument>(MakeDefaultStack()), diagnostics);
    }();
    return stack;
}

uint32 Capacity(const ParticleEmitter3D& emitter)
{
    return std::min(emitter.Amount, kMaxParticlesPerEmitter);
}

std::string EntityLabel(const ECS::World& world, ECS::EntityHandle entity)
{
    if (const auto* name = world.GetComponent<Name>(entity); name && name->value[0] != '\0')
        return name->value;
    return "entity " + entity.ToString();
}

// The seed of an emitter whose Seed is 0, mixed with its entity handle.
constexpr uint32 kEntitySeed = 0xC0FFEEu;

// Hands the events a game queued on the emitter's ParticlePlayback to its simulation, which runs the
// stack's game-event rules for them on its next tick.
void DeliverGameEvents(ParticlePlayback& playback, ParticleRuntime& simulation)
{
    const uint32 count = std::min(playback.PendingEventCount, ParticleMaxPendingEvents);
    for (uint32 index = 0; index < count; ++index)
        simulation.SendEvent(playback.PendingEvents[index]);
    playback.PendingEventCount = 0;
}

// A missing stack asset is asked for again at most this often, in frames.
constexpr uint64 kStackLoadRetryFrames = 60;

// Records a stack load's outcome on the loader thread. `requestedRevision` is the processor
// revision the request read.
void RecordStackLoad(bool succeeded, uint64 requestedRevision, std::atomic<bool>& failed,
                     std::atomic<bool>& revisedDuringLoad)
{
    failed.store(!succeeded);
    if (!succeeded && ParticleProcessorRevision() != requestedRevision)
        revisedDuringLoad.store(true, std::memory_order_release);
}

// A stack is asked for at once, past the retry interval, when processors have been registered since
// this world last asked for it: it may name one a module registers as it loads. The asset manager
// refuses an asset whose load failed until its file changes, and that failure may predate the
// registration (another world's request, or this one's), so the refusal is lifted for that request.
// A load that fails after the revision moved while it ran counts as a new revision too: a request
// made after a registration can join a decode that looked the id up before it, and that decode
// refuses the asset after the request recorded the new revision.
const ParticleWorldState::StackLoad& RequestStackLoad(ParticleWorldState& state, const GUID& guid)
{
    auto& load = state.StackLoads.GetOrInsert(guid);
    const uint64 revision = ParticleProcessorRevision();
    const bool revisedDuringLoad = load.RevisedDuringLoad->exchange(false, std::memory_order_acq_rel);
    const bool processorsAdded = revision != load.ProcessorRevision || revisedDuringLoad;
    if (state.Frame < load.RetryFrame && !processorsAdded)
        return load;
    if (processorsAdded)
        state.Assets->ClearLoadSuppressed(guid);
    load.RetryFrame = state.Frame + kStackLoadRetryFrames;
    load.ProcessorRevision = revision;
    state.Assets->LoadAsset(
        guid,
        [failed = load.Failed, revisedDuringLoad = load.RevisedDuringLoad,
         revision](Result<SharedPtr<Asset>, AssetError> result)
        { RecordStackLoad(result.IsOk(), revision, *failed, *revisedDuringLoad); },
        AssetLoadPriority::High);
    return load;
}

// The compiled stack the emitter's reference resolves to now, and why there is none when there is
// not: the default stack for no reference, the asset's stack once it is loaded. A stack still
// loading leaves `error` empty: there is nothing wrong to report yet.
std::shared_ptr<const CompiledParticleStack> ResolveStack(ParticleWorldState& state, const GUID& guid, std::string& error)
{
    if (guid.IsNull())
        return DefaultStack();
    if (!state.Assets)
    {
        error = "no asset manager resolves its stack";
        return nullptr;
    }
    const auto loaded = state.Assets->GetAsset(guid);
    const auto asset = std::dynamic_pointer_cast<ParticleStackAsset>(loaded);
    if (loaded && !asset)
    {
        error = "its stack reference names an asset that is not a particle stack";
        return nullptr;
    }
    if (!asset)
    {
        const auto& load = RequestStackLoad(state, guid);
        if (!state.Assets->GetRegistry().IsAssetRegistered(guid))
            error = "its stack asset is missing";
        else if (load.Failed->load())
            error = "its stack asset did not load";
        return nullptr;
    }
    auto compiled = asset->Compiled();
    if (!compiled)
        error = asset->Diagnostics().empty() ? "its stack asset holds no valid stack"
                                             : asset->Diagnostics().front().Path + ": " + asset->Diagnostics().front().Message;
    return compiled;
}

// Binds the stack the emitter references when it changed, keeping live particles when only
// parameters did. Logs once per change when the emitter cannot run a stack.
void UpdateStack(const ECS::World& world, ParticleWorldState& state, ParticleEmitterState& entry)
{
    std::string error;
    auto compiled = ResolveStack(state, entry.Emitter.Stack.ToGuid(), error);
    // Reported before the unchanged check: an emitter whose stack never resolved holds no stack
    // either, and must still say why.
    if (!compiled && !error.empty() && error != entry.StackError)
        Logger::Log::Warning("Particle emitter '{}' emits nothing: {}", EntityLabel(world, entry.Entity), error);
    entry.StackError = compiled ? std::string() : std::move(error);
    const auto capacity = Capacity(entry.Emitter);
    if (compiled == entry.Stack && entry.Simulation.Capacity() == (compiled ? capacity : 0u))
        return;
    // Parameter-only edits keep live particles; anything that changes the layout restarts.
    const bool keep = compiled && entry.Stack && entry.Simulation.Capacity() == capacity &&
                      HaveSameStructure(*entry.Stack->Document, *compiled->Document) &&
                      entry.Simulation.Rebind(compiled);
    if (!keep)
    {
        entry.Simulation.Bind(compiled, capacity);
        entry.ResumeSeek = entry.PreviewSeek.Pending;
        entry.PreviewSeek = {};
    }
    entry.Stack = std::move(compiled);
}

// The tick phase of the emitter that enters as number `index`: the fraction of the index times the golden ratio. Any
// run of indices spreads evenly over a tick. The first emitter has phase 0.
float64 TickPhaseOf(uint64 index)
{
    constexpr int kDiscardedBits = 32;
    constexpr float64 kUnit = 1.0 / (uint64{1} << kDiscardedBits);
    return static_cast<float64>((index * Hashing::kGoldenRatio64) >> kDiscardedBits) * kUnit;
}

void GatherEmitter(ECS::World& world, ParticleWorldState& state, ECS::EntityHandle entity,
                   const WorldTransform& transform, const ParticleEmitter3D& emitter, bool motionCut)
{
    auto& slot = state.Emitters.GetOrInsert(entity);
    if (!slot)
    {
        slot = std::make_unique<ParticleEmitterState>();
        slot->TickPhase = TickPhaseOf(state.EmittersEntered++);
        ++state.MembershipRevision;
    }
    auto& entry = *slot;
    const bool restart = entry.Seen != 0 &&
                         (entry.Emitter.LocalSpace != emitter.LocalSpace || entry.Emitter.Dimension != emitter.Dimension);
    entry.Entity = entity;
    entry.Seen = state.Frame;
    entry.Emitter = emitter;
    Mathematics::Vector3 local;
    transform.GetPosition().ToSector(entry.Sector, local);
    entry.Transform = transform.ToMatrix4x4(local);
    entry.MotionCut = motionCut;
    UpdateStack(world, state, entry);
    if (restart)
    {
        entry.Simulation.Reset(0);
        entry.ResumeSeek = entry.ResumeSeek || entry.PreviewSeek.Pending;
        entry.PreviewSeek = {};
    }
}

Mathematics::WorldPosition SectorOrigin(const Mathematics::Vector3Int& sector)
{
    return Mathematics::WorldPosition::FromSector(sector, Mathematics::Vector3{});
}

void PublishCollisions(ECS::World& world, const ParticleEmitterState& entry,
                       ParticleCollisionEventsBuffer* fallbackEvents)
{
    const auto collisions = entry.Simulation.Collisions();
    if (collisions.empty())
        return;
    // A switched-off buffer on the emitter reads as absent, as the fallback query skips it.
    ParticleCollisionEventsBuffer* events = nullptr;
    if (ECS::Entity(&world, entry.Entity).IsEnabled<ParticleCollisionEventsBuffer>())
        events = world.GetComponentForWrite<ParticleCollisionEventsBuffer>(entry.Entity);
    if (!events)
        events = fallbackEvents;
    if (!events)
        return;
    for (const auto& collision : collisions)
    {
        ParticleCollisionEvent event{};
        event.Emitter = entry.Entity;
        event.ParticleId = collision.ParticleId;
        event.KilledParticle = collision.Killed;
        event.Position = SectorOrigin(entry.Sector) + collision.Hit.Position;
        event.Normal = collision.Hit.Normal;
        event.Velocity = collision.Velocity;
        event.Speed = collision.Velocity.Length();
        if (!events->Push(event))
            break;
    }
}

ParticleSimulationInput MakeSimulationInput(const ParticleEmitterState& entry)
{
    // The default seed: each entity has a stream of its own, also an entity in a slot that the world uses again.
    const uint32 entitySeed = kEntitySeed ^ static_cast<uint32>(Hashing::SplitMix64(entry.Entity.Bits()));
    ParticleSimulationInput input;
    input.SimulationOrigin = SectorOrigin(entry.Sector);
    input.Transform = &entry.Transform;
    input.Seed = entry.Emitter.Seed != 0 ? entry.Emitter.Seed : entitySeed;
    input.Budget = Capacity(entry.Emitter);
    input.FixedFps = entry.Emitter.TicksPerSecond;
    input.SpeedScale = entry.Emitter.SimulationSpeed;
    input.Interpolate = entry.Emitter.Interpolate;
    input.LocalSpace = entry.Emitter.LocalSpace;
    input.Planar = entry.Emitter.Dimension == ParticleEmitterDimension::World2D;
    input.Emitting = entry.Emitter.Emitting;
    input.PrewarmSeconds = entry.Emitter.PrewarmSeconds;
    input.TickPhase = entry.TickPhase;
    input.MotionCut = entry.MotionCut;
    input.Targets = entry.Targets;
    return input;
}

// The world transform of `entity`, null for one that a target slot cannot follow (see MissingParticleTargets).
const WorldTransform* FindTarget(ECS::World& world, ECS::EntityHandle entity)
{
    if (!world.IsValid(entity) || !ECS::Entity(&world, entity).IsEnabledInHierarchy())
        return nullptr;
    const auto* transform = world.GetComponent<WorldTransform>(entity);
    return transform && transform->HoldsPose(world.HasComponent<Transform>(entity)) ? transform : nullptr;
}

// Takes the place of each entity that the stack follows, on the thread that may read the world.
void GatherTargets(ECS::World& world, ParticleEmitterState& entry)
{
    const uint32 slots = entry.Stack ? entry.Stack->TargetSlots : 0u;
    if (slots == 0)
        return;
    const Mathematics::WorldPosition origin = SectorOrigin(entry.Sector);
    for (uint32 slot = 0; slot < ParticleMaxTargets; ++slot)
    {
        ParticleTargetInput& target = entry.Targets[slot];
        const ECS::EntityHandle entity = entry.Emitter.Targets[slot].Entity;
        const WorldTransform* transform = (slots >> slot & 1u) != 0 ? FindTarget(world, entity) : nullptr;
        target.IsSet = transform != nullptr;
        if (!transform)
            continue;
        target.Transform = transform->ToMatrix4x4(transform->GetPosition() - origin);
        // Another entity in the slot is somewhere else at once, as an entity that jumps is.
        target.MotionCut = entry.TargetEntities[slot] != entity || world.HasComponent<TransformHistoryCut>(entity);
        entry.TargetEntities[slot] = entity;
    }
}

EmitterUpdate PrepareUpdate(ECS::World& world, ParticleEmitterState& entry)
{
    GatherTargets(world, entry);
    EmitterUpdate update;
    update.Entry = &entry;
    update.Input = MakeSimulationInput(entry);
    if (const auto* playback = world.GetComponent<ParticlePlayback>(entry.Entity))
    {
        update.Commands = EmitterCommands{.Paused = playback->Paused,
                                          .Restart = playback->Restart,
                                          .SingleStep = playback->SingleStep,
                                          .Seek = playback->Seek,
                                          .SeekTime = playback->SeekTime};
        if (playback->PendingEventCount > 0)
            DeliverGameEvents(*world.GetComponentForWrite<ParticlePlayback>(entry.Entity), entry.Simulation);
    }
    return update;
}

// Adds the simulated emitter to the frame's counts and to the emitters that render extraction reads, and writes its
// collision events and its report.
void PublishUpdate(ECS::World& world, ParticleWorldState& state, const EmitterUpdate& update,
                   ParticleCollisionEventsBuffer* fallbackEvents)
{
    const ParticleEmitterState& entry = *update.Entry;
    const ParticleRuntime& simulation = entry.Simulation;
    if (simulation.StepsLastFrame() > 0)
        ++state.EmittersTicked;
    // Another system can have destroyed the entity since the start of the update.
    if (!world.IsValid(entry.Entity))
        return;
    if (!simulation.IsPrewarming() && (simulation.Count() > 0 || simulation.Trails().ActiveCount() > 0))
        state.Showing.push_back(&entry);
    PublishCollisions(world, entry, fallbackEvents);
    // Found again: another system can have moved or removed the component since the start of the update.
    ParticlePlayback* const playback =
        update.Commands ? world.GetComponentForWrite<ParticlePlayback>(entry.Entity) : nullptr;
    if (playback)
    {
        playback->LiveCount = simulation.Count();
        playback->SimulatedSteps = simulation.StepsLastFrame();
        playback->SimulatedTime = simulation.Elapsed();
        playback->DroppedTime = simulation.DroppedTime();
        playback->SimulationMs = update.SimulationMs;
    }
}

// Queues the spawns that the emitter's rules raised on its child emitters.
void RouteSpawnEvents(const ECS::World& world, ParticleWorldState& state, const ParticleEmitterState& source)
{
    for (const auto& event : source.Simulation.SpawnEvents())
    {
        // Validation keeps a spawn rule's slot in range; the check keeps the index in bounds anyway.
        if (event.SubEmitter >= ParticleMaxSubEmitters)
            continue;
        const ECS::EntityHandle child = source.Emitter.SubEmitters[event.SubEmitter].Emitter;
        const auto* target = state.Emitters.Find(child);
        if (!target || !world.IsValid(child))
            continue;
        ParticleSpawnRequest request;
        request.Count = event.Count;
        request.Inherit = event.Inherit;
        request.Size = event.Size;
        request.Rotation = event.Rotation;
        request.Lifetime = event.Lifetime;
        request.AlignToNormal = event.AlignToNormal;
        request.Normal = event.Normal;
        request.Color = event.Color;
        // The child simulates relative to its own sector's corner.
        request.Position = Mathematics::WorldPosition::FromSector(source.Sector, event.Position) -
                           SectorOrigin((*target)->Sector);
        request.Velocity = event.Velocity;
        (*target)->Simulation.QueueSpawn(request);
    }
}

// Empties every collision event buffer of the world. Returns the first one: it takes the events of the emitters that have
// no buffer of their own.
ParticleCollisionEventsBuffer* ClearCollisionEvents(ECS::World& world)
{
    ParticleCollisionEventsBuffer* first = nullptr;
    world.Query<ECS::Write<ParticleCollisionEventsBuffer>>().Each(
        [&first](ECS::EntityHandle, ParticleCollisionEventsBuffer& events)
        {
            events.Clear();
            if (!first)
                first = &events;
        });
    return first;
}

float32 MillisecondsSince(Clock::time_point begin)
{
    return std::chrono::duration<float32, std::milli>(Clock::now() - begin).count();
}
} // namespace

uint32 MissingParticleTargets(ECS::World& world, const ParticleEmitter3D& emitter, const CompiledParticleStack& stack)
{
    uint32 missing = stack.TargetSlots;
    for (uint32 slot = 0; slot < ParticleMaxTargets; ++slot)
        if (FindTarget(world, emitter.Targets[slot].Entity))
            missing &= ~(1u << slot);
    return missing;
}

ParticleWorldState::ParticleWorldState() : m_Jobs(std::make_unique<ParticleEmitterJobs>()) {}
ParticleWorldState& ParticleWorldState::operator=(ParticleWorldState&&) noexcept = default;
ParticleWorldState::~ParticleWorldState() = default;

bool ParticleWorldState::IsUpdatePending() const
{
    return m_Jobs->IsPending();
}

void ParticleWorldState::FinishUpdate(ECS::World& world)
{
    if (!IsUpdatePending())
        return;
    const auto begin = Clock::now();
    if (WorldId != world.GetWorldId() || LifecycleResetGeneration != world.GetLifecycleResetGeneration())
    {
        m_Jobs->Cancel();
        LiveParticles = 0;
        return;
    }
    LastJoin = m_Jobs->Join();
    ParticleCollisionEventsBuffer* const fallbackEvents = ClearCollisionEvents(world);
    uint32 remaining = Budget;
    for (const EmitterUpdate& update : m_Jobs->Updates())
    {
        remaining -= std::min(remaining, update.Entry->Simulation.Count());
        PublishUpdate(world, *this, update, fallbackEvents);
    }
    // Children receive their requests on their next update; cycles cannot recurse within a frame,
    // and both the event count and the world's particle budget bound the work.
    for (const EmitterUpdate& update : m_Jobs->Updates())
        RouteSpawnEvents(world, *this, *update.Entry);
    LiveParticles = Budget - remaining;
    SimulationMs += MillisecondsSince(begin);
    auto& metrics = Debug::DebugMetrics::Get();
    metrics.PushSample("Particles/JoinUnits", static_cast<float>(LastJoin.UnitsOnCaller));
    metrics.PushSample("Particles/JoinWaits", LastJoin.Waited ? 1.0f : 0.0f);
}

void ParticleSimulationSystem::Update(ECS::World& world, float32 deltaTime)
{
    // A second update in one frame, at a rate with several, ends the first one.
    m_State->FinishUpdate(world);
    StartUpdate(world, deltaTime);
    if (m_End == ParticleUpdateEnd::InUpdate)
        m_State->FinishUpdate(world);
}

void ParticleSimulationSystem::StartUpdate(ECS::World& world, float32 deltaTime)
{
    const auto begin = Clock::now();
    auto& state = *m_State;
    if (state.WorldId != world.GetWorldId() ||
        state.LifecycleResetGeneration != world.GetLifecycleResetGeneration())
    {
        auto* assets = state.Assets;
        const uint64 membership = state.MembershipRevision + 1;
        state = ParticleWorldState{};
        state.Assets = assets;
        state.MembershipRevision = membership;
        state.WorldId = world.GetWorldId();
        state.LifecycleResetGeneration = world.GetLifecycleResetGeneration();
    }
    ++state.Frame;
    state.Budget = 65536u;
    world.Query<ECS::Read<ParticleWorldSettings>>().Each(
        [&state](ECS::EntityHandle, const ParticleWorldSettings& settings)
        { state.Budget = std::min(state.Budget, settings.MaxParticles); });

    // A switched-off emitter is not visited, so its entry is erased below.
    world.Query<ECS::Read<WorldTransform>, ECS::Read<ParticleEmitter3D>, ECS::Optional<TransformHistoryCut>>().Each(
        [&world, &state](ECS::EntityHandle entity, const WorldTransform& transform, const ParticleEmitter3D& emitter,
                         const TransformHistoryCut* cut)
        { GatherEmitter(world, state, entity, transform, emitter, cut != nullptr); });
    if (state.Emitters.EraseIf([&state](ECS::EntityHandle, const std::unique_ptr<ParticleEmitterState>& entry)
                               { return entry->Seen != state.Frame; }) > 0)
        ++state.MembershipRevision;
    state.EmittersTicked = 0;
    state.Showing.clear();
    state.Showing.reserve(state.Emitters.Size());

    ParticleEmitterJobs& jobs = *state.m_Jobs;
    jobs.Clear(state.Emitters.Size());
    // Entity handle order: a stable global-budget and sub-emitter order.
    for (const auto& [entity, slot] : state.Emitters)
        jobs.Add(PrepareUpdate(world, *slot));
    jobs.Fork(world.GetJobSystem(), {.Physics = PhysicsECS::PhysicsWorldService::TryGet(),
                                     .DeltaTime = deltaTime,
                                     .Budget = state.Budget});
    state.SimulationMs = MillisecondsSince(begin);
}
} // namespace GameEngine::Particles
