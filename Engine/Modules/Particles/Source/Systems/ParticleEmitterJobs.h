#pragma once

#include "JobSystem/SplitParallelFor.h"
#include "Particles/ParticleRuntime.h"
#include "Types/Types.h"

#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace GameEngine::Physics
{
class PhysicsWorld;
}

namespace GameEngine::Particles
{
struct ParticleEmitterState;

// The commands of an emitter's ParticlePlayback at the start of the update.
struct EmitterCommands
{
    bool Paused = false;
    uint32 Restart = 0, SingleStep = 0, Seek = 0;
    float64 SeekTime = 0.0;
};

// One emitter's update: prepared and published on the thread of the ECS update, simulated on any thread in between.
struct EmitterUpdate
{
    ParticleEmitterState* Entry = nullptr;
    // Empty for an emitter without a ParticlePlayback.
    std::optional<EmitterCommands> Commands;
    ParticleSimulationInput Input;
    // The most particle steps that the simulation runs, the measure of its share of the work.
    uint64 Steps = 0;
    float32 SimulationMs = 0.0f;
};

// The simulation of the emitters in one update, from its fork to its join, and the only owner of that work. The work
// uses this object, the emitters' own states and the physics world. It has no pointer into the ECS world, so a system
// between the fork and the join can add and remove entities and components.
class ParticleEmitterJobs
{
  public:
    // What the emitters of one update share.
    struct Shared
    {
        Physics::PhysicsWorld* Physics = nullptr;
        float32 DeltaTime = 0.0f;
        // The most live particles that all emitters together hold.
        uint32 Budget = 0;
    };

    ParticleEmitterJobs() = default;
    ParticleEmitterJobs(const ParticleEmitterJobs&) = delete;
    ParticleEmitterJobs& operator=(const ParticleEmitterJobs&) = delete;

    // Empties the list of the emitters and makes room for `count` of them.
    void Clear(size_t count);
    // Adds an emitter. The emitters take the budget in the order of the calls. Only before Fork.
    void Add(EmitterUpdate update) { m_Updates.push_back(std::move(update)); }
    // The emitters, simulated after the join.
    std::span<const EmitterUpdate> Updates() const { return m_Updates; }

    // Starts the simulation on as many workers of `pool` as the work is worth: none when little falls due. The emitters
    // with the most work start first, so the last ones to finish are small.
    void Fork(JobSystem::WorkStealingThreadPool* pool, const Shared& shared);
    // Simulates the emitters that no worker took on the calling thread and waits for the ones in progress.
    JobSystem::SplitParallelFor::JoinReport Join() { return m_Run.Join(); }
    // Waits for the emitters in progress and leaves the others as they are.
    void Cancel() { m_Run.Cancel(); }
    bool IsPending() const { return m_Run.IsPending(); }

  private:
    // The unit body that the run keeps a reference to.
    struct SimulateUnit
    {
        ParticleEmitterJobs* Jobs;
        void operator()(size_t unit) const { Jobs->Simulate(unit); }
    };

    void Simulate(size_t unit);
    void SimulateInTurn();

    Shared m_Shared;
    std::vector<EmitterUpdate> m_Updates;
    // The emitters in the order that the threads take them.
    std::vector<uint32> m_Order;
    // The emitters do not all fit into the budget at their capacity: one unit simulates them one after another.
    bool m_InTurn = false;
    SimulateUnit m_Unit{this};
    // The last member: its destructor ends the work that reads the ones above.
    JobSystem::SplitParallelFor m_Run;
};

} // namespace GameEngine::Particles
