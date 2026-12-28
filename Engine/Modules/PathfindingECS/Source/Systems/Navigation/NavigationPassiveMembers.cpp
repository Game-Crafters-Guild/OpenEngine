#include "Systems/Navigation/NavigationPassiveMembers.h"

#include "Components/Navigation/NavigationAgent.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Pathfinding/NavigationWorld.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PathfindingECS/Components/NavigationObstacle.h"
#include "PathfindingECS/NavigationSurfaceRuntime.h"

#include <algorithm>

namespace GameEngine::PathfindingECS
{

namespace
{
// Seconds. A member that no read found moved for this long stands: longer than the steps of one
// frame at 10 frames per second, in which every step after the first reads the same place.
constexpr float32 kStandSeconds = 0.1f;
} // namespace

void NavigationPassiveMembers::Update(ECS::World& world, Pathfinding::NavigationWorld& navWorld, float32 deltaTime)
{
    // Another world, or another navigation world, holds none of these members.
    if (m_WorldId != world.GetWorldId() || m_NavWorld != &navWorld)
    {
        if (m_NavWorld == &navWorld)
            m_Members.ForEach(
                [this, &navWorld](const ECS::EntityHandle&, const Member& member) { RemoveFromCrowds(navWorld, member); });
        m_Members.Clear();
        m_WorldId = world.GetWorldId();
        m_NavWorld = &navWorld;
    }

    // With no started crowd, no body has a place: a crowd that shut down took its members with it.
    GatherStartedCrowds(world, navWorld);
    if (m_Crowds.empty())
    {
        m_Members.Clear();
        return;
    }

    ++m_UpdateIndex;
    // An agent's own obstacle: the agent's body is placed as a standing agent, with its own radius.
    auto obstacles = world.Query<ECS::Read<Components::NavigationObstacle>, ECS::Read<Components::WorldTransform>>();
    obstacles.Without<Components::NavigationAgentState>();
    obstacles.Each([this, deltaTime](ECS::EntityHandle entity, const Components::NavigationObstacle& obstacle,
                                     const Components::WorldTransform& transform) {
        PlaceObstacle(entity, obstacle, transform.GetPosition(), deltaTime);
    });

    // An obstacle that this update did not place was removed, disabled or given Carve. An agent that
    // the last step did not place as a standing agent was disabled, destroyed or ordered.
    m_Members.EraseIf([this, &world, &navWorld](const ECS::EntityHandle& entity, const Member& member) {
        const bool placed = member.IsAgent ? member.LastUpdate + 1 == m_UpdateIndex && IsStandingAgent(world, entity)
                                           : member.LastUpdate == m_UpdateIndex;
        if (!placed)
            RemoveFromCrowds(navWorld, member);
        return !placed;
    });
}

void NavigationPassiveMembers::PlaceStandingAgent(ECS::EntityHandle entity, const Components::NavigationAgent& agent,
                                                  const Mathematics::WorldPosition& position, float32 deltaTime)
{
    if (!m_Crowds.empty())
        PlaceBody(entity, true, position, agent.Radius, agent.Height, deltaTime);
}

void NavigationPassiveMembers::Leave(ECS::EntityHandle entity, Pathfinding::NavigationWorld& navWorld)
{
    if (const Member* member = m_Members.Find(entity))
    {
        RemoveFromCrowds(navWorld, *member);
        m_Members.Erase(entity);
    }
}

void NavigationPassiveMembers::GatherStartedCrowds(ECS::World& world, Pathfinding::NavigationWorld& navWorld)
{
    m_Crowds.clear();
    world.Query<ECS::Read<Components::NavigationSurface>>().Each(
        [this, &world, &navWorld](ECS::EntityHandle, const Components::NavigationSurface& surface) {
            const Pathfinding::NavMapHandle map = ResolveNavigationSurfaceMap(world, surface);
            if (Pathfinding::CrowdManager* crowd = navWorld.GetCrowd(map))
                m_Crowds.push_back({map, crowd});
        });
}

// An obstacle with Carve cuts the surface instead.
void NavigationPassiveMembers::PlaceObstacle(ECS::EntityHandle entity, const Components::NavigationObstacle& obstacle,
                                             const Mathematics::WorldPosition& position, float32 deltaTime)
{
    if (!obstacle.Carve && obstacle.Radius > 0.0f)
        PlaceBody(entity, false, position, obstacle.Radius, obstacle.Height, deltaTime);
}

void NavigationPassiveMembers::PlaceBody(ECS::EntityHandle entity, bool isAgent, const Mathematics::WorldPosition& position,
                                         float32 radius, float32 height, float32 deltaTime)
{
    const bool joins = !m_Members.Contains(entity);
    Member& member = m_Members.GetOrInsert(entity);
    if (joins)
        member.Position = position;
    member.IsAgent = isAgent;
    TakeMove(member, position, deltaTime);
    member.LastUpdate = m_UpdateIndex;
    PlaceInEveryCrowd(member, radius, height);
}

bool NavigationPassiveMembers::IsStandingAgent(const ECS::World& world, ECS::EntityHandle entity) const
{
    const auto* state = world.GetComponent<Components::NavigationAgentState>(entity);
    return state && state->CrowdAgentHandle < 0;
}

// A slot whose crowd shut down or started again, or whose index a walking agent or a later body took,
// names no body of this record.
bool NavigationPassiveMembers::IsSlotInAStartedCrowd(const CrowdSlot& slot) const
{
    for (const StartedCrowd& started : m_Crowds)
        if (started.Map == slot.Map)
            return started.Crowd->GetGeneration() == slot.Generation &&
                   started.Crowd->GetPassiveMemberSerial(slot.Handle) == slot.Serial;
    return false;
}

void NavigationPassiveMembers::TakeMove(Member& member, const Mathematics::WorldPosition& position, float32 deltaTime)
{
    member.SecondsSinceMove += deltaTime;
    const Mathematics::Vector3 move = position - member.Position;
    if (move.LengthSquared() > 0.0f)
    {
        member.Velocity = move * (1.0f / member.SecondsSinceMove);
        member.Position = position;
        member.SecondsSinceMove = 0.0f;
    }
    else if (member.SecondsSinceMove > kStandSeconds)
    {
        member.Velocity = {};
    }
}

// A body without a slot asks for one at every step; a full crowd refuses it at once, so it joins
// when a walking agent leaves or a body goes. It never takes another body's place.
void NavigationPassiveMembers::PlaceInEveryCrowd(Member& member, float32 radius, float32 height)
{
    const Pathfinding::CrowdPassiveMember placed{member.Position, member.Velocity, radius, height};
    const CrowdSlot* kept = std::remove_if(member.Slots.begin(), member.Slots.end(),
                                           [this](const CrowdSlot& slot) { return !IsSlotInAStartedCrowd(slot); });
    member.Slots.Resize(static_cast<std::size_t>(kept - member.Slots.begin()), {});
    for (const StartedCrowd& started : m_Crowds)
    {
        CrowdSlot* slot = std::find_if(member.Slots.begin(), member.Slots.end(),
                                       [&started](const CrowdSlot& held) { return held.Map == started.Map; });
        if (slot != member.Slots.end())
        {
            // A body that left the mesh frees its slot at once, so no later body shares that index.
            if (!started.Crowd->PlacePassiveMember(slot->Handle, placed))
            {
                std::copy(slot + 1, member.Slots.end(), slot);
                member.Slots.Resize(member.Slots.Size() - 1, {});
            }
            continue;
        }
        const Pathfinding::CrowdAgentHandle handle = started.Crowd->AddPassiveMember(placed);
        if (handle != Pathfinding::kInvalidCrowdAgent)
            member.Slots.PushBack(
                {started.Map, started.Crowd->GetGeneration(), handle, started.Crowd->GetPassiveMemberSerial(handle)});
    }
}

void NavigationPassiveMembers::RemoveFromCrowds(Pathfinding::NavigationWorld& navWorld, const Member& member)
{
    for (const CrowdSlot& slot : member.Slots)
    {
        Pathfinding::CrowdManager* crowd = navWorld.GetCrowd(slot.Map);
        if (crowd && crowd->GetGeneration() == slot.Generation && crowd->GetPassiveMemberSerial(slot.Handle) == slot.Serial)
            crowd->RemoveAgent(slot.Handle);
    }
}

} // namespace GameEngine::PathfindingECS
