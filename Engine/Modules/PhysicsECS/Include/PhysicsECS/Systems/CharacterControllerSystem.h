#pragma once

#include "ECS/Systems.h"
#include "Types/Types.h"

namespace GameEngine::Physics
{
class PhysicsWorld;
}

namespace GameEngine::PhysicsECS
{
// Creates backend characters and pushes desired velocity before each simulation step.
// Disabled characters are released on the frame cadence by PhysicsInitSystem.
class CharacterControllerSystem : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    static constexpr ECS::SystemRunsIn RunsIn = ECS::SystemRunsIn::PlayOnly;

    const char* GetName() const override { return "CharacterControllerSystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;

    // Turns each character by the pending animation turn at its own rate over the clock's fixed step, as the travel
    // moves. PhysicsStepSystem calls it after it keeps the poses before the step, so the writeback blends the turn
    // over the same step as the travel.
    static void TurnCharactersForStep(ECS::World& world, Physics::PhysicsWorld& physics);
};

} // namespace GameEngine::PhysicsECS
