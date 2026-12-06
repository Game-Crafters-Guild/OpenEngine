#pragma once

#include "ECS/Systems.h"
#include "Ocean/OceanCollisionProvider.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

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

    explicit OceanBuoyancySystem(Engine::Renderer::RenderServices* renderServices);

    const char* GetName() const override { return "OceanBuoyancy"; }
    void Update(ECS::World& world, float32 deltaTime) override;

private:
    // Samples the water at the four probes of one body at its current pose, and adds the lift and the drag.
    void ApplyBuoyancy(ECS::EntityHandle entity, const Components::OceanBuoyancy& buoyancy,
                       const Components::PhysicsBody& body, OceanRenderFeature& feature,
                       IOceanCollisionProvider& collision, Physics::PhysicsWorld& physics);
    // Cancels and forgets the query of every body that this step did not visit.
    void CancelUnseenQueries(IOceanCollisionProvider& collision);

    Engine::Renderer::RenderServices* m_RenderServices = nullptr;
    struct QueryState
    {
        OceanCollisionQueryHandle Handle = 0u;
        uint64 LastSeenStep = 0u;
    };
    // Keyed by entity handle. A reference into it is valid only until the next insert or erase.
    FlatMap<ECS::EntityHandle, QueryState> m_Queries;
    uint64 m_Step = 0u;
};

} // namespace GameEngine::Ocean
