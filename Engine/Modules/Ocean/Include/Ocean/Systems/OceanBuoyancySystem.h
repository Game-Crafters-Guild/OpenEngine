#pragma once

#include "ECS/Systems.h"
#include "Ocean/OceanCollisionProvider.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "Components/Rendering/Ocean.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <memory>
#include <vector>

namespace GameEngine::Engine::Renderer
{
class RenderServices;
} // namespace GameEngine::Engine::Renderer

namespace GameEngine::Components
{
struct OceanBuoyancy;
struct PhysicsBody;
} // namespace GameEngine::Components

namespace GameEngine::Physics
{
class PhysicsWorld;
} // namespace GameEngine::Physics

namespace GameEngine::Ocean
{

class OceanRenderFeature;

// Lifts each OceanBuoyancy + PhysicsBody entity at its submerged probes of four, and adds water drag.
// The physics backend clears the forces after each step, so this system runs before each step.
// The water heights come from a persistent ocean query; a missing result uses the fallback chain.
class OceanBuoyancySystem : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;

    explicit OceanBuoyancySystem(Engine::Renderer::RenderServices* renderServices,
                                 OceanRenderFeature* headlessFeature = nullptr);

    const char* GetName() const override { return "OceanBuoyancy"; }
    void Update(ECS::World& world, float32 deltaTime) override;

private:
    // Deterministic fixed-step buoyancy path: synchronizes ocean time to the current tick,
    // submits all bodies, evaluates CPU queries once, and applies step-count-independent forces within the same build.
    void UpdateDeterministicCpu(ECS::World& world, OceanRenderFeature& feature,
                                IOceanCollisionProvider& collision, Physics::PhysicsWorld& physics);
    void QueueDeterministicBody(ECS::EntityHandle entity, const Components::OceanBuoyancy& buoyancy,
                                const Components::PhysicsBody& body, IOceanCollisionProvider& collision,
                                const Physics::PhysicsWorld& physics);
    // Samples the water at the four probes of one body at its current pose, and adds the lift and the drag.
    void ApplyBuoyancy(ECS::EntityHandle entity, const Components::OceanBuoyancy& buoyancy,
                       const Components::PhysicsBody& body, OceanRenderFeature& feature,
                       IOceanCollisionProvider& collision, Physics::PhysicsWorld& physics);
    // Applies lift and drag to one body from pre-evaluated four-probe water/current samples.
    static void ApplyBuoyancyForces(const Components::OceanBuoyancy& buoyancy,
                                    const Components::PhysicsBody& body,
                                    const Mathematics::WorldPosition (&probes)[4],
                                    const OceanSurfaceSample (&water)[4],
                                    const OceanCurrentSample (&current)[4],
                                    Physics::PhysicsWorld& physics);
    // Cancels and forgets the query of every body that this step did not visit.
    void CancelUnseenQueries(IOceanCollisionProvider& collision);

    Engine::Renderer::RenderServices* m_RenderServices = nullptr;
    OceanRenderFeature* m_HeadlessFeature = nullptr;
    struct PendingDeterministicBody
    {
        ECS::EntityHandle Entity;
        Components::OceanBuoyancy Buoyancy;
        Components::PhysicsBody Body;
        Mathematics::WorldPosition Probes[4]{};
        OceanCollisionQueryHandle Handle = 0u;
    };
    // Reused across steps so deterministic fixed-step buoyancy never heap-allocates in steady state.
    std::vector<PendingDeterministicBody> m_PendingDeterministicBodies;
    struct QueryState
    {
        OceanCollisionQueryHandle Handle = 0u;
        uint64 LastSeenStep = 0u;
    };
    // Keyed by entity handle. A reference into it is valid only until the next insert or erase.
    FlatMap<ECS::EntityHandle, QueryState> m_Queries;
    uint64 m_TrackedWorldId = 0u;
    uint64 m_TrackedResetGeneration = 0u;
    uint64 m_Step = 0u;
};

} // namespace GameEngine::Ocean
