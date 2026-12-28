#pragma once

#include "AssetCore/GUID.h"
#include "Components/Rendering/Particles.h"
#include "ECS/Systems.h"
#include "JobSystem/SplitParallelFor.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3Int.h"
#include "Particles/CompiledParticleStack.h"
#include "Particles/ParticleRuntime.h"
#include "Types/FlatMap.h"

#include <array>
#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine
{
class AssetManager;
}

namespace GameEngine::Particles
{
class ParticleEmitterJobs;

/// The target slots that `stack` names and that `emitter` has no entity to follow in, bit n for slot n: the slot is
/// empty, or its entity is gone, switched off (itself or through a parent) or has no placed world transform. The
/// processors anchored to such a slot do nothing.
uint32 MissingParticleTargets(ECS::World& world, const Components::ParticleEmitter3D& emitter,
                              const CompiledParticleStack& stack);

/// How far one emitter's particles and trails reach in this frame. Render extraction makes a sphere around
/// the emitter from it and tests the sphere against each view before it reads a particle. Distance, Size
/// and Scale cover the previous and the current tick, so they hold at every interpolation between them.
struct ParticleEmitterReach
{
    /// The largest distance of a particle from the origin of the simulation space: the emitter's position
    /// for a world-space emitter, the local origin for a local-space emitter.
    float Distance = 0.0f;
    /// The largest absolute particle size.
    float Size = 0.0f;
    /// The largest absolute component of a particle's scale.
    float Scale = 0.0f;
    /// The largest particle speed, in simulation-space units per second.
    float Speed = 0.0f;
    /// The largest distance that a particle moved in the last tick, in simulation-space units.
    float Step = 0.0f;
    /// The largest distance from the emitter's position to a point of a trail segment's bounding sphere,
    /// without the trail's width. Trails record their points relative to the corner of the emitter's sector.
    float TrailDistance = 0.0f;
    /// The largest size of a trail point.
    float TrailSize = 0.0f;
    /// The revision of the simulation (ParticleRuntime::Revision), the sector and the emitter position that the
    /// reach was measured at, 0 for a reach not measured. The simulation measures again only when one of them
    /// differs: a paused emitter is not measured again.
    uint64 MeasuredRevision = 0;
    Mathematics::Vector3Int MeasuredSector{};
    Mathematics::Vector3 MeasuredPosition{};
};

/// What the simulation keeps for one emitter entity between frames.
struct ParticleEmitterState
{
    ECS::EntityHandle Entity{};
    ParticleRuntime Simulation;
    PreviewSeek PreviewSeek;
    Components::ParticleEmitter3D Emitter{};
    /// The world sector of the emitter (WorldPosition::ToSector). Its corner is the exact origin that
    /// Transform and every simulated position are relative to.
    Mathematics::Vector3Int Sector{};
    /// The emitter's world transform, relative to the corner of Sector.
    Mathematics::Matrix4x4 Transform;
    /// ParticleSimulationInput::TickPhase of the emitter, kept from its first update on.
    float64 TickPhase = 0.0;
    /// The emitter entity carries Components::TransformHistoryCut this frame: its move is a jump, not a path.
    bool MotionCut = false;
    /// The entities of the target slots that the stack names, relative to the corner of Sector.
    std::array<ParticleTargetInput, Components::ParticleMaxTargets> Targets{};
    /// The entity that each of Targets is the place of.
    std::array<ECS::EntityHandle, Components::ParticleMaxTargets> TargetEntities{};
    /// How far the particles reach at the end of the frame's update.
    ParticleEmitterReach Reach;
    /// The compiled stack the simulation runs, and the reason it runs none when it cannot.
    std::shared_ptr<const CompiledParticleStack> Stack;
    std::string StackError;
    uint64 Seen = 0;
    uint32 Restart = 0, SingleStep = 0, Seek = 0;
    /// A seek the runtime was restarted under (a structural stack edit, a change of simulation
    /// space) starts again on the new runtime.
    bool ResumeSeek = false;
};

/// Shared by the simulation and render extraction, owned by their SystemManager. No global
/// singleton or graphics-device lifetime participates in simulation ownership.
///
/// While an update is pending, the job workers write the states in Emitters. In the engine's schedule, a system that
/// depends on ParticleSimulation runs when the update has ended.
struct ParticleWorldState
{
    ParticleWorldState();
    ~ParticleWorldState();

    /// Whether a ParticleSimulationSystem started an update that has not ended.
    bool IsUpdatePending() const;

    /// In entity handle order. Each state is on the heap: a ParticleRuntime can be neither copied
    /// nor moved.
    FlatMap<ECS::EntityHandle, std::unique_ptr<ParticleEmitterState>> Emitters;
    /// The emitters with particles or trails to show after the last update, in entity handle order: render
    /// extraction reads only these. A prewarming emitter is not in it. The pointers stay valid until the next update,
    /// which empties the list until it is finished.
    std::vector<const ParticleEmitterState*> Showing;
    /// Steps each time an emitter enters or leaves Emitters, and never goes back, also when the world resets.
    uint64 MembershipRevision = 0;
    /// The emitters that entered Emitters since the state was reset for its world. An emitter takes its tick phase
    /// from this count.
    uint64 EmittersEntered = 0;
    /// Where emitters' stack assets and their renderers' Particle Sheets are resolved; without one only the
    /// default stack runs, and a Lit particle is lit the same from every side.
    AssetManager* Assets = nullptr;
    /// A stack asset the simulation asked the asset manager to load.
    struct StackLoad
    {
        /// The frame the load may next be requested.
        uint64 RetryFrame = 0;
        /// The registry's processor revision when the load was last requested. 0 before the first
        /// request. The registry's revision is never 0, so the first request always asks.
        uint64 ProcessorRevision = 0;
        /// Whether the last load failed; written by the loader thread.
        std::shared_ptr<std::atomic<bool>> Failed = std::make_shared<std::atomic<bool>>(false);
        /// Set by a load that failed after the processor revision moved while it ran; written by the
        /// loader thread, cleared by the next request.
        std::shared_ptr<std::atomic<bool>> RevisedDuringLoad = std::make_shared<std::atomic<bool>>(false);
    };
    FlatMap<GUID, StackLoad> StackLoads;
    uint64 WorldId = 0, Frame = 0;
    /// Clearing a world recycles entity handles without changing its identity.
    uint64 LifecycleResetGeneration = 0;
    uint32 LiveParticles = 0, Budget = 65536u;
    /// Emitters whose simulation ran at least one tick in the last update.
    uint32 EmittersTicked = 0;
    /// The time that the last update took on the thread of the ECS update, in milliseconds: its start and its end,
    /// without the work of other systems between them.
    float SimulationMs = 0.0f;
    /// How the last update ended: the units of work that no worker took, and whether it waited for one in progress. A
    /// unit is an emitter, or all of them when they do not fit into the budget together.
    JobSystem::SplitParallelFor::JoinReport LastJoin;

  private:
    friend class ParticleSimulationSystem; // starts and ends the update, and empties the state for another world
    friend class ParticleExtraction;       // the first reader: it ends the update before it reads
    // Ends the update that a ParticleSimulationSystem started in `world`, and publishes its results: Showing and the
    // counts here, the reports and the collision events in `world`, and the spawns into child emitters. It simulates
    // the emitters that no worker took and waits for the ones in progress. Drops the results when `world` was cleared
    // or is another one. Does nothing when no update is pending. Two calls never overlap.
    void FinishUpdate(ECS::World& world);
    // Only with no update pending: it frees the emitters before the jobs that write them.
    ParticleWorldState& operator=(ParticleWorldState&&) noexcept;

    // The simulation of the pending update. The last member: it goes first, before the states that it writes.
    std::unique_ptr<ParticleEmitterJobs> m_Jobs;
};

/// Where the update of a ParticleSimulationSystem ends.
enum class ParticleUpdateEnd : uint8
{
    /// In Update, before it returns.
    InUpdate,
    /// When the render extraction reads the results, or in EndUpdate. Until then the emitters simulate on the job
    /// workers, which cast rays against the physics world. The systems that run at that time must not step that world,
    /// change a height field, or make or destroy a body, as the destruction of an entity with a PhysicsBody does.
    /// SystemScheduleBuilder::EndUpdateAfter gives a schedule this rule.
    AtFirstReader,
};

/// Advances every ParticleEmitter3D within the world's particle budget, which they take in entity order. While the
/// budget has room for the Amount of every emitter, they simulate on the world's job workers, several at the same time,
/// with the bits that one after another gives. Without that room, one worker simulates them one after another.
class ParticleSimulationSystem : public ECS::ISystem
{
  public:
    explicit ParticleSimulationSystem(std::shared_ptr<ParticleWorldState> state = std::make_shared<ParticleWorldState>(),
                                      ParticleUpdateEnd end = ParticleUpdateEnd::InUpdate)
        : m_State(std::move(state)), m_End(end)
    {
    }
    const char* GetName() const override { return "ParticleSimulationSystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;
    /// Ends the update when no reader did, as in a world that nothing draws.
    void EndUpdate(ECS::World& world) override { m_State->FinishUpdate(world); }
    const std::shared_ptr<ParticleWorldState>& State() const { return m_State; }

  private:
    void StartUpdate(ECS::World& world, float32 deltaTime);

    std::shared_ptr<ParticleWorldState> m_State;
    ParticleUpdateEnd m_End;
};

} // namespace GameEngine::Particles
