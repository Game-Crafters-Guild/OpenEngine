#include "ParticleEmitterJobs.h"

#include "ParticleWorkSplit.h"
#include "Particles/Systems/ParticleSimulationSystem.h"
#include "Physics/PhysicsWorld.h"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace GameEngine::Particles
{
namespace
{
using Clock = std::chrono::steady_clock;

// What the collision sweeps of one emitter read.
struct CollisionContext
{
    Physics::PhysicsWorld* Physics = nullptr;
    Mathematics::WorldPosition SimulationOrigin{};
};

bool SweepPhysics(const void* context, const Mathematics::Vector3& from, const Mathematics::Vector3& to, float radius,
                  uint32 layerMask, CollisionHit& hit)
{
    const auto& collision = *static_cast<const CollisionContext*>(context);
    auto* physics = collision.Physics;
    if (!physics)
        return false;
    const auto delta = to - from;
    const float distance = delta.Length();
    constexpr float kMinimumSweepDistance = 1e-6f;
    if (distance < kMinimumSweepDistance)
        return false;
    Physics::RayCastQuery query;
    query.origin = collision.SimulationOrigin + from;
    query.direction = delta / distance;
    // Extend the ray by the particle radius; the collision processor places the center off the normal.
    query.maxDistance = distance + radius;
    query.filter.layerMask = layerMask;
    query.filter.ignoreSensors = true;
    Physics::RayCastResult result;
    if (!physics->RayCast(query, result))
        return false;
    // Particles hold 32-bit offsets from their origin: the subtraction rounds the exact hit point once.
    hit.Position = result.hitPoint - collision.SimulationOrigin;
    hit.Normal = {result.hitNormal.x, result.hitNormal.y, result.hitNormal.z};
    return true;
}

float LargestAbsComponent(const Mathematics::Vector3& vector)
{
    return std::max({std::abs(vector.x), std::abs(vector.y), std::abs(vector.z)});
}

// Whether the reach of `entry` still holds: its simulation revision, sector and position are the ones it was
// measured at. A paused emitter keeps them, and its particles and trails do not move.
bool ReachIsCurrent(const ParticleEmitterState& entry)
{
    const ParticleEmitterReach& reach = entry.Reach;
    return reach.MeasuredRevision == entry.Simulation.Revision() && reach.MeasuredSector == entry.Sector &&
           reach.MeasuredPosition.x == entry.Transform[3][0] && reach.MeasuredPosition.y == entry.Transform[3][1] &&
           reach.MeasuredPosition.z == entry.Transform[3][2];
}

// How far the particles and trails of `entry` reach after its update. One pass over the live particles
// and the points of the active trails.
ParticleEmitterReach MeasureReach(const ParticleEmitterState& entry)
{
    ParticleEmitterReach reach;
    reach.MeasuredRevision = entry.Simulation.Revision();
    reach.MeasuredSector = entry.Sector;
    const ParticleRuntime& simulation = entry.Simulation;
    const Mathematics::Vector3 emitterPosition{entry.Transform[3][0], entry.Transform[3][1], entry.Transform[3][2]};
    reach.MeasuredPosition = emitterPosition;
    const Mathematics::Vector3 origin = entry.Emitter.LocalSpace ? Mathematics::Vector3{} : emitterPosition;
    const auto& channels = simulation.Channels();
    const auto positions = channels.Positions();
    const auto previousPositions = channels.Get<Mathematics::Vector3>(ParticleChannel::PreviousPosition);
    const auto sizes = channels.Sizes();
    const auto previousSizes = channels.Get<float>(ParticleChannel::PreviousSize);
    const auto scales = channels.Scales();
    const auto previousScales = channels.Get<Mathematics::Vector3>(ParticleChannel::PreviousScale);
    const auto velocities = channels.Velocities();
    float distanceSquared = 0.0f;
    float speedSquared = 0.0f;
    float stepSquared = 0.0f;
    for (uint32 index = 0; index < channels.Count(); ++index)
    {
        distanceSquared = std::max({distanceSquared, (positions[index] - origin).LengthSquared(),
                                    (previousPositions[index] - origin).LengthSquared()});
        speedSquared = std::max(speedSquared, velocities[index].LengthSquared());
        stepSquared = std::max(stepSquared, (positions[index] - previousPositions[index]).LengthSquared());
        reach.Size = std::max({reach.Size, std::abs(sizes[index]), std::abs(previousSizes[index])});
        reach.Scale = std::max({reach.Scale, LargestAbsComponent(scales[index]), LargestAbsComponent(previousScales[index])});
    }
    reach.Distance = std::sqrt(distanceSquared);
    reach.Speed = std::sqrt(speedSquared);
    reach.Step = std::sqrt(stepSquared);
    const auto& trails = simulation.Trails();
    if (trails.ActiveCount() == 0)
        return reach;
    // A segment draws as a sphere around its middle that reaches half its length out.
    for (uint32 slot = 0; slot < trails.SlotCount(); ++slot)
    {
        if (!trails.IsActive(slot))
            continue;
        const uint32 count = trails.PointCount(slot);
        for (uint32 index = 0; index < count; ++index)
        {
            const auto& point = trails.Point(slot, index);
            reach.TrailSize = std::max(reach.TrailSize, point.Size);
            if (index == 0)
                continue;
            const auto& before = trails.Point(slot, index - 1);
            const Mathematics::Vector3 middle = (before.Position + point.Position) * 0.5f;
            const float halfLength = (point.Position - before.Position).Length() * 0.5f;
            reach.TrailDistance = std::max(reach.TrailDistance, (middle - emitterPosition).Length() + halfLength);
        }
    }
    return reach;
}

// One worker joins the simulation for each of this many particle steps: less work than this is done before a worker is
// awake.
constexpr uint64 kParticleStepsPerHelper = 256;

// The most particle steps that `update` runs. A restart, a seek and a single step count as one tick of a full emitter.
uint64 ParticleStepsDue(const EmitterUpdate& update, float32 deltaTime)
{
    const ParticleEmitterState& entry = *update.Entry;
    const auto& commands = update.Commands;
    const bool commanded = commands && (commands->Restart != entry.Restart || commands->Seek != entry.Seek ||
                                        commands->SingleStep != entry.SingleStep || entry.PreviewSeek.Pending ||
                                        entry.ResumeSeek);
    if (commanded)
        return entry.Simulation.Capacity();
    return entry.Simulation.ParticleStepsDue(update.Input, commands && commands->Paused ? 0.0 : deltaTime);
}

// Runs the emitter's commands and ticks and measures its reach. It writes only the emitter's own state, so several
// emitters simulate at the same time.
void SimulateEmitter(EmitterUpdate& update, Physics::PhysicsWorld* physics, float32 deltaTime)
{
    const auto begin = Clock::now();
    ParticleEmitterState& entry = *update.Entry;
    const auto& commands = update.Commands;
    const CollisionContext collisionContext{physics, update.Input.SimulationOrigin};
    const ParticleCollisionWorld collisionWorld{SweepPhysics, &collisionContext};
    ParticleSimulationInput input = update.Input;
    input.Collision = &collisionWorld;
    if (commands && commands->Restart != entry.Restart)
    {
        entry.Simulation.Reset(input.Seed);
        entry.PreviewSeek = {};
        entry.ResumeSeek = false;
        entry.Restart = commands->Restart;
    }
    if (commands && (commands->Seek != entry.Seek || entry.ResumeSeek))
    {
        // Replace unfinished work immediately when the slider moves again.
        entry.Simulation.BeginSeek(input, commands->SeekTime, entry.PreviewSeek);
        entry.Seek = commands->Seek;
        entry.ResumeSeek = false;
        entry.Simulation.ContinueSeek(input, entry.PreviewSeek);
    }
    else if (commands && commands->SingleStep != entry.SingleStep)
    {
        entry.PreviewSeek = {};
        entry.Simulation.Step(input);
        entry.SingleStep = commands->SingleStep;
    }
    else if (commands && entry.PreviewSeek.Pending)
        entry.Simulation.ContinueSeek(input, entry.PreviewSeek);
    else
    {
        entry.PreviewSeek = {};
        entry.Simulation.Advance(input, commands && commands->Paused ? 0.0 : deltaTime);
    }
    if (!ReachIsCurrent(entry))
        entry.Reach = MeasureReach(entry);
    update.SimulationMs = std::chrono::duration<float, std::milli>(Clock::now() - begin).count();
}
} // namespace

void ParticleEmitterJobs::Clear(size_t count)
{
    m_Updates.clear();
    m_Updates.reserve(count);
}

void ParticleEmitterJobs::Fork(JobSystem::WorkStealingThreadPool* pool, const Shared& shared)
{
    m_Shared = shared;
    uint64 steps = 0;
    uint64 capacities = 0;
    for (EmitterUpdate& update : m_Updates)
    {
        update.Steps = ParticleStepsDue(update, shared.DeltaTime);
        steps += update.Steps;
        capacities += update.Entry->Simulation.Capacity();
    }
    // With room for every emitter at its capacity, no emitter's share of the budget depends on another one, and they
    // simulate together. Without it, each one gets what the ones before it left.
    m_InTurn = capacities > shared.Budget;
    m_Order.resize(m_InTurn ? 1 : m_Updates.size());
    OrderByFallingWork(m_Order, [this](uint32 update) { return m_Updates[update].Steps; });
    // The forking thread takes no emitter before the join, so a rest of at least half a helper's work wakes one more.
    m_Run.Start(pool, m_Order.size(), m_Unit,
                HelpersFor(pool, steps + kParticleStepsPerHelper / 2, kParticleStepsPerHelper));
}

void ParticleEmitterJobs::Simulate(size_t unit)
{
    if (m_InTurn)
        SimulateInTurn();
    else
        SimulateEmitter(m_Updates[m_Order[unit]], m_Shared.Physics, m_Shared.DeltaTime);
}

void ParticleEmitterJobs::SimulateInTurn()
{
    uint32 remaining = m_Shared.Budget;
    for (EmitterUpdate& update : m_Updates)
    {
        update.Input.Budget = std::min(remaining, update.Input.Budget);
        SimulateEmitter(update, m_Shared.Physics, m_Shared.DeltaTime);
        remaining -= std::min(remaining, update.Entry->Simulation.Count());
    }
}
} // namespace GameEngine::Particles
