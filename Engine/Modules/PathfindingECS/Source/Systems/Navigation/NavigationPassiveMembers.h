#pragma once

#include "ECS/Entity.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Pathfinding/ObstacleAvoidance.h"
#include "Pathfinding/PathfindingTypes.h"
#include "Types/FlatMap.h"
#include "Types/InlineVector.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine::ECS
{
class World;
} // namespace GameEngine::ECS

namespace GameEngine::Components
{
struct NavigationAgent;
struct NavigationAgentState;
struct NavigationObstacle;
} // namespace GameEngine::Components

namespace GameEngine::Pathfinding
{
class NavigationWorld;
} // namespace GameEngine::Pathfinding

namespace GameEngine::PathfindingECS
{

// The bodies that the agents of each started mesh crowd steer round and never move: every
// NavigationObstacle without Carve, and every agent that holds no crowd agent, with its own radius.
// A body's velocity is its last move over the steps that the move took.
class NavigationPassiveMembers
{
public:
    // Places the obstacles of `world`, and removes the bodies that are gone, for the next crowd update.
    void Update(ECS::World& world, Pathfinding::NavigationWorld& navWorld, float32 deltaTime);
    // Places an agent that holds no crowd agent at `position`, for the next crowd update.
    void PlaceStandingAgent(ECS::EntityHandle entity, const Components::NavigationAgent& agent,
                            const Mathematics::WorldPosition& position, float32 deltaTime);
    // Removes the body of `entity` from every crowd: an agent's body leaves before the agent walks.
    void Leave(ECS::EntityHandle entity, Pathfinding::NavigationWorld& navWorld);

private:
    // The body's place in the crowd of one map's start.
    struct CrowdSlot
    {
        Pathfinding::NavMapHandle Map;
        uint32 Generation = 0;
        Pathfinding::CrowdAgentHandle Handle = Pathfinding::kInvalidCrowdAgent;
        // The crowd's serial for this body in that slot: a slot that a later body took reads another.
        uint32 Serial = 0;
    };

    struct Member
    {
        // The place that the last read found, and the seconds of steps since it changed.
        Mathematics::WorldPosition Position;
        float32 SecondsSinceMove = 0.0f;
        Mathematics::Vector3 Velocity;
        uint64 LastUpdate = 0;
        bool IsAgent = false;
        // One slot for each started crowd near the body: two hold a body on the seam of two surfaces with no heap
        // block, so a body that leaves and joins again allocates nothing.
        InlineVector<CrowdSlot, 2> Slots;
    };

    struct StartedCrowd
    {
        Pathfinding::NavMapHandle Map;
        Pathfinding::CrowdManager* Crowd = nullptr;
    };

    void GatherStartedCrowds(ECS::World& world, Pathfinding::NavigationWorld& navWorld);
    void PlaceObstacle(ECS::EntityHandle entity, const Components::NavigationObstacle& obstacle,
                       const Mathematics::WorldPosition& position, float32 deltaTime);
    void PlaceBody(ECS::EntityHandle entity, bool isAgent, const Mathematics::WorldPosition& position, float32 radius,
                   float32 height, float32 deltaTime);
    bool IsStandingAgent(const ECS::World& world, ECS::EntityHandle entity) const;
    bool IsSlotInAStartedCrowd(const CrowdSlot& slot) const;
    void TakeMove(Member& member, const Mathematics::WorldPosition& position, float32 deltaTime);
    void PlaceInEveryCrowd(Member& member, float32 radius, float32 height);
    void RemoveFromCrowds(Pathfinding::NavigationWorld& navWorld, const Member& member);

    FlatMap<ECS::EntityHandle, Member> m_Members;
    std::vector<StartedCrowd> m_Crowds;
    uint64 m_WorldId = 0;
    const Pathfinding::NavigationWorld* m_NavWorld = nullptr;
    uint64 m_UpdateIndex = 0;
};

} // namespace GameEngine::PathfindingECS
