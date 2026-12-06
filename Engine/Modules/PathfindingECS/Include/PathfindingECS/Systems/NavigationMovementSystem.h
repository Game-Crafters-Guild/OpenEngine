#pragma once
#include "ECS/Systems.h"

namespace GameEngine::PathfindingECS
{

class NavigationMovementSystem : public ECS::ISystem
{
public:
    // Agents move once per simulation step, so the same ticks give the same places at any frame rate.
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    static constexpr ECS::SystemRunsIn RunsIn = ECS::SystemRunsIn::PlayOnly;

    const char* GetName() const override { return "NavigationMovementSystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;

private:
    float32 m_AccumulatedTime = 0.0f;
    // Set by a refused step or an agent that makes way: the step ends with ResolveRefusals.
    bool m_Contended = false;
};

} // namespace GameEngine::PathfindingECS
