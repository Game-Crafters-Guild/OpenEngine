#pragma once
#include "ECS/Systems.h"

#include <memory>

namespace GameEngine::PathfindingECS
{

class NavigationPassiveMembers;

class NavigationMovementSystem : public ECS::ISystem
{
public:
    // Agents move once per simulation step, so the same ticks give the same places at any frame rate.
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    static constexpr ECS::SystemRunsIn RunsIn = ECS::SystemRunsIn::PlayOnly;

    NavigationMovementSystem();
    ~NavigationMovementSystem() override;

    const char* GetName() const override { return "NavigationMovementSystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;

private:
    float32 m_AccumulatedTime = 0.0f;
    // Set by a refused step or an agent that makes way: the step ends with ResolveRefusals.
    bool m_Contended = false;
    // Set by a crowd agent that stands or an agent that makes way in a crowd: the step ends with ResolveMeshMakeWay.
    bool m_MeshContended = false;
    // The obstacles without Carve that the crowds steer the agents round.
    std::unique_ptr<NavigationPassiveMembers> m_PassiveMembers;
};

} // namespace GameEngine::PathfindingECS
