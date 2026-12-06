#pragma once
#include "ECS/Entity.h"
#include "ECS/Systems.h"
#include "Mathematics/WorldPosition.h"

#include <vector>

namespace GameEngine::PathfindingECS
{

// Once per frame, draws each agent into its Transform and WorldTransform between its places and
// facings at the last two simulation steps, by the clock's alpha. An agent that something else moved
// or turned since the last draw keeps that place or facing, and the next step starts there.
class NavigationPoseBlendSystem : public ECS::ISystem
{
public:
    const char* GetName() const override { return "NavigationPoseBlendSystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;

private:
    // An agent's drawn position and yaw this frame, written after the agents are visited. The basis
    // is written only when Turns is set.
    struct AgentPose
    {
        ECS::EntityHandle Entity;
        Mathematics::WorldPosition Position;
        float32 Yaw = 0.0f;
        bool Turns = false;
    };

    std::vector<AgentPose> m_Poses;
};

} // namespace GameEngine::PathfindingECS
