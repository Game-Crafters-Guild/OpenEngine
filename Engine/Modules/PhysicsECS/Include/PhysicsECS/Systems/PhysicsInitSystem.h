#pragma once

#include "ECS/SwapGenerationGuard.h"
#include "ECS/Systems.h"
#include "Types/Types.h"

#include <memory>
#include <span>
#include <vector>

namespace GameEngine::PhysicsECS
{
// Creates physics bodies/shapes for entities that have PhysicsBody + PhysicsCollider.
class PhysicsInitSystem : public ECS::ISystem
{
public:
    static constexpr ECS::SystemRunsIn RunsIn = ECS::SystemRunsIn::PlayOnly;

    PhysicsInitSystem();
    ~PhysicsInitSystem() override;

    const char* GetName() const override { return "PhysicsInitSystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;

private:
    friend class PhysicsStepSystem;

    // Builds the bodies that a step spawned, and releases the bodies and characters that went off since the last step.
    // The frame's update owns the event buffers of the frame and the heightfield jobs, so a step does none of them.
    // Returns the kinematic bodies that it built where their Transforms put them, valid until the next call.
    std::span<const ECS::EntityHandle> InitializePendingStepBodies(ECS::World& world);
    void InitializeBodies(ECS::World& world, bool isStepPass);
    // Destroys backend objects for every PhysicsBody and CharacterController that went off
    // since the last swap, or all disabled objects when a swap window was missed.
    void ReleaseDisabledBodies(ECS::World& world);

    ECS::SwapGenerationGuard m_SwapGuard;

    // The frame containers, the queries, the bodies it found no collider for and the heightfield builds in flight,
    // keyed by the ECS world, the physics world and the lifecycle reset generation (defined in the .cpp).
    struct WorldScratch;
    std::unique_ptr<WorldScratch> m_Scratch;

    // The kinematic bodies that the last pass built where their Transforms put them.
    std::vector<ECS::EntityHandle> m_KinematicBodiesAtTransforms;
};

} // namespace GameEngine::PhysicsECS

