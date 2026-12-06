#pragma once

#include "ECS/SwapGenerationGuard.h"
#include "ECS/Systems.h"
#include "Types/Types.h"

#include <memory>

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
    // Destroys the backend body of every PhysicsBody that went off since the
    // last swap (GetDisabled<PhysicsBody>), or of every body that is off when
    // a window was missed.
    void ReleaseDisabledBodies(ECS::World& world);

    ECS::SwapGenerationGuard m_SwapGuard;

    // The frame containers, the queries, the bodies it found no collider for and the heightfield builds in flight,
    // keyed by the ECS world, the physics world and the lifecycle reset generation (defined in the .cpp).
    struct WorldScratch;
    std::unique_ptr<WorldScratch> m_Scratch;
};

} // namespace GameEngine::PhysicsECS

