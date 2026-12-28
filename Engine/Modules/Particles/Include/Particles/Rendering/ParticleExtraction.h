#pragma once

#include "Types/Types.h"
#include <memory>

namespace GameEngine::ECS { class World; }
namespace GameEngine::Particles { struct ParticleWorldState; }
namespace GameEngine::Engine::Renderer
{
class RenderServices;
struct ForwardEmitContext;
}

namespace GameEngine::Particles
{
/// What the last extraction drew and what the simulation it drew from cost.
struct ParticleExtractionStats
{
    /// Emitters with particles or trails in the frame.
    uint32 EmitterCount = 0;
    /// Particles alive across every emitter after the simulation's tick.
    uint32 LiveParticles = 0;
    /// The time that the last particle update took on the thread of the ECS update, in milliseconds: its start and
    /// its end, without the work of the job workers. ParticlePlayback::SimulationMs has the time of one emitter.
    float32 SimulationMs = 0.0f;
    /// Emitters whose simulation ran at least one tick in the simulation's last update.
    uint32 EmittersTicked = 0;
    /// Emitters that the last Extract read: the ones with particles or trails to show.
    uint32 EmittersVisited = 0;
    /// Views that the last Extract tested particle records against.
    uint32 ViewsCulled = 0;
    /// Emitters whose particle records the last Extract built or copied.
    uint32 EmittersBuilt = 0;
    /// Emitters with at least one record that a view drew.
    uint32 EmittersDrawn = 0;
    /// Particle records built from the simulation and uploaded.
    uint32 RecordsBuilt = 0;
    /// Particle records copied from what an emitter built in an earlier frame with the same inputs, and uploaded.
    uint32 RecordsKept = 0;
    /// Records that passed a view's layer, frustum and thinning tests, summed over the views. Each one is sorted.
    uint32 RecordsDrawn = 0;
    /// Comparisons made by the sorts of the views. Records at different depths take none.
    uint32 SortCompares = 0;
    /// Asset, material registry and mesh registry lookups made to resolve what the emitters draw with.
    uint32 ResolveLookups = 0;
    /// Key map lookups and screen rectangles that grouping the sorted records into draws took, summed over the views.
    uint32 RegroupLookups = 0;
    /// Particle point lights submitted.
    uint32 LightsSubmitted = 0;
};

/// Extracts compact particle snapshots and sorts draw runs separately for each view, on the calling thread and the
/// workers of the world's job system. The scheduled simulation owns particle state independently of cameras.
class ParticleExtraction
{
  public:
    ParticleExtraction();
    ~ParticleExtraction();
    ParticleExtraction(const ParticleExtraction&) = delete;
    ParticleExtraction& operator=(const ParticleExtraction&) = delete;

    /// Uploads the particles of every emitter the simulation state holds and queues their draws
    /// for each view of the frame. Call it on the main thread. The draws do not depend on the number of workers.
    void Extract(ECS::World& world, uint64 worldId, Engine::Renderer::RenderServices* services, float32 deltaTime);
    /// The simulation state to draw from. Without one, extraction runs a simulation of its own.
    void SetSimulationState(std::shared_ptr<ParticleWorldState> state);
    /// What the last Extract drew and what the simulation it drew from cost. Extract also publishes the
    /// counts as the "Particles/" monitors.
    ParticleExtractionStats Stats() const;

  private:
    void EmitForwardCommands(Engine::Renderer::ForwardEmitContext& context);
    struct Impl;
    std::unique_ptr<Impl> m_Impl;
};
} // namespace GameEngine::Particles
