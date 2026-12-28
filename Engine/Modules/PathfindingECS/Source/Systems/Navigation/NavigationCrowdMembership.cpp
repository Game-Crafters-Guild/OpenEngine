#include "Systems/Navigation/NavigationCrowdMembership.h"

#include "Components/Navigation/NavigationAgent.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "NavigationAgentRequests.h"
#include "Pathfinding/NavigationWorld.h"
#include "Pathfinding/ObstacleAvoidance.h"
#include "Pathfinding/PathBuffer.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "Systems/Navigation/NavigationAgentReservations.h"
#include "Systems/Navigation/NavigationMeshMakeWay.h"
#include "Systems/Navigation/NavigationPassiveMembers.h"

namespace GameEngine::PathfindingECS
{

namespace
{

// Agents one crowd steers. Each mesh surface has its own crowd.
constexpr uint32 kMaxCrowdAgents = 128;

// The crowd agent's goal: the last point of a Partial path, the destination on a Complete path, else
// `unsolved`. Detour picks a Partial path's end from where its search starts, so the crowd's own search
// can end at another point than the agent's path: the crowd steers to the end of the agent's path.
Mathematics::WorldPosition CrowdGoalOf(const Components::NavigationAgentState& state,
                                       const Pathfinding::PathBuffer& pathBuffer,
                                       const Mathematics::WorldPosition& unsolved)
{
    if (state.Status == Pathfinding::PathStatus::Complete)
        return state.Destination;
    if (state.Status != Pathfinding::PathStatus::Partial)
        return unsolved;
    const Pathfinding::PathHandle path{state.PathIndex, state.PathGeneration};
    const uint32 pointCount = pathBuffer.GetPointCount(path);
    return pointCount > 0 ? pathBuffer.GetPoint(path, pointCount - 1) : unsolved;
}

// Sets the crowd agent's target and the agent's CrowdGoal to `goal`, for the agent's current order.
void TargetCrowdGoal(Pathfinding::CrowdManager& crowd, Components::NavigationAgentState& state,
                     const Mathematics::WorldPosition& goal)
{
    crowd.SetAgentTarget(state.CrowdAgentHandle, goal);
    state.CrowdGoal = goal;
    state.CrowdOrder = state.Order;
}

// The crowd parameters of the agent's configuration. The query ranges stay 0: the crowd derives
// them from the radius. An agent with no order that makes way keeps no separation: it walks to one
// place, and the agents near it would hold it off that place.
Pathfinding::CrowdAgentParams CrowdParamsOf(const Components::NavigationAgent& agent,
                                            const Components::NavigationAgentState& state)
{
    Pathfinding::CrowdAgentParams params;
    params.Radius = agent.Radius;
    params.Height = agent.Height;
    params.MaxSpeed = agent.Speed;
    params.MaxAcceleration = agent.Acceleration;
    params.AvoidanceQuality = static_cast<Pathfinding::ObstacleAvoidanceQuality>(agent.AvoidanceQuality);
    params.SeparationWeight = MakesWayInCrowd(state) ? 0.0f : agent.SeparationWeight;
    return params;
}

// True when the crowd agent steers with the configuration's values. The derived query ranges are
// not compared.
bool SteersWith(const Pathfinding::CrowdAgentParams& held, const Pathfinding::CrowdAgentParams& wanted)
{
    return held.Radius == wanted.Radius && held.Height == wanted.Height && held.MaxSpeed == wanted.MaxSpeed &&
           held.MaxAcceleration == wanted.MaxAcceleration && held.AvoidanceQuality == wanted.AvoidanceQuality &&
           held.SeparationWeight == wanted.SeparationWeight;
}

// Removes the agent's crowd agent from the crowd that holds it; the last agent to leave shuts that
// crowd down. No body of that crowd holds the agent any more (WaitFor).
void LeaveCrowd(Pathfinding::NavigationWorld& navWorld, Components::NavigationAgentState& state)
{
    navWorld.RemoveCrowdAgent(state.CrowdMap, state.CrowdGeneration, state.CrowdAgentHandle);
    state.CrowdAgentHandle = -1;
    state.WaitFor = 0;
}

// Adds the agent at `position` to the crowd of its map; its body leaves the crowds first. A walking agent, or one
// that makes way (to its CrowdGoal), starts the crowd unless a new-layout bake holds its order back; an arrived
// agent joins a started crowd only, marked arrived. Without a crowd to join, the state stays as it is.
void JoinCrowd(Pathfinding::NavigationWorld& navWorld, NavigationPassiveMembers& passiveMembers, ECS::EntityHandle entity,
               const Components::NavigationAgent& agent, Components::NavigationAgentState& state,
               const Mathematics::WorldPosition& position, bool arrived)
{
    const Pathfinding::NavMapHandle map{state.NavMapIndex, state.NavMapGeneration};
    Pathfinding::CrowdManager* crowd = nullptr;
    if (arrived)
        crowd = navWorld.GetCrowd(map);
    else if (!HoldsRequestBack(state.Reason))
        crowd = navWorld.StartCrowd(map, kMaxCrowdAgents);
    if (!crowd)
        return;
    passiveMembers.Leave(entity, navWorld);
    state.CrowdAgentHandle = crowd->AddAgent(position, CrowdParamsOf(agent, state));
    state.CrowdMap = map;
    state.CrowdGeneration = crowd->GetGeneration();
    if (state.CrowdAgentHandle < 0)
        return;
    if (MakesWayInCrowd(state))
        return crowd->SetAgentTarget(state.CrowdAgentHandle, state.CrowdGoal);
    TargetCrowdGoal(*crowd, state, CrowdGoalOf(state, navWorld.GetPathBuffer(), state.Destination));
    if (arrived)
        crowd->MarkAgentArrived(state.CrowdAgentHandle);
}

// Keeps the agent's crowd agent in step with its configuration and its order. An arrived agent, and one whose order
// waits at the end of its path, stays as a stationary member. With no order, a failed one or one that waits for its
// ground, the agent leaves the crowd and stands as a passive member, unless it makes way (MakesWayInCrowd).
void SteerCrowdAgent(Pathfinding::NavigationWorld& navWorld, const Components::NavigationAgent& agent,
                     Components::NavigationAgentState& state, Pathfinding::CrowdManager& crowd)
{
    const bool waitsForGround = state.DestinationUnchecked && HoldsRequestBack(state.Reason);
    if (waitsForGround || (!state.HasDestination && !ReachedPathEnd(state) && !MakesWayInCrowd(state)))
        return LeaveCrowd(navWorld, state);

    // The configuration is the source of truth: a change of it reaches the crowd agent here. The
    // crowd update of the step ran first, so the crowd steers with it from the next step.
    const Pathfinding::CrowdAgentParams params = CrowdParamsOf(agent, state);
    if (!SteersWith(crowd.GetAgentParams(state.CrowdAgentHandle), params))
        crowd.SetAgentParams(state.CrowdAgentHandle, params);

    // An order that is held back gives no goal.
    if (!state.HasDestination || state.DestinationUnchecked || HoldsRequestBack(state.Reason))
        return;
    // A new order, or a solve that moves the goal: the crowd agent takes the goal. The order number, not
    // PathDirty, tells a new order: the path solve clears PathDirty earlier in the step. A path that
    // waits for its solve keeps the goal of the order's path before it.
    const bool newOrder = state.CrowdOrder != state.Order;
    const Mathematics::WorldPosition goal =
        CrowdGoalOf(state, navWorld.GetPathBuffer(), newOrder ? state.Destination : state.CrowdGoal);
    if (newOrder || goal != state.CrowdGoal)
        TargetCrowdGoal(crowd, state, goal);
}

using AgentStates = ECS::Query<ECS::Read<Components::NavigationAgentState>>;

// NavigationPoseBlendSystem draws an agent between the last two steps, also one that has no step any more.
bool StandsStill(const Components::NavigationAgentState& state)
{
    return state.PreviousStepPosition == state.StepPosition && state.PreviousStepYaw == state.StepYaw &&
           state.Velocity.LengthSquared() == 0.0f;
}

// `agents` filters by archetype, so the walk meets no agent that takes part. An agent that holds nothing and stands still
// costs some comparisons and is not marked changed.
void ReleaseAgents(ECS::World& world, Pathfinding::NavigationWorld& navWorld, AgentStates& agents)
{
    agents.Each(
        [&world, &navWorld](ECS::EntityHandle entity, const Components::NavigationAgentState& held)
        {
            if (held.CrowdAgentHandle < 0 && held.CellReservationOwner == 0u && StandsStill(held))
                return;
            auto& state = *world.GetComponentForWrite<Components::NavigationAgentState>(entity);
            if (state.CrowdAgentHandle >= 0)
                LeaveCrowd(navWorld, state);
            ClearOwnNavigationAgentReservations(entity, state);
            state.PreviousStepPosition = state.StepPosition;
            state.PreviousStepYaw = state.StepYaw;
            state.Velocity = {};
        });
}

} // namespace

void ReleaseAgentsThatTakeNoPart(ECS::World& world, Pathfinding::NavigationWorld& navWorld)
{
    using Agent = Components::NavigationAgent;
    // SetEnabled gives an entity this tag together with Disabled. An entity that got Disabled from a scene schema has it
    // after the next pass of DisabledInHierarchySystem.
    AgentStates inactive = world.Query<ECS::Read<Components::NavigationAgentState>>();
    ReleaseAgents(world, navWorld, inactive.With<ECS::DisabledInHierarchy>().IncludeDisabled());
    AgentStates switchedOff = world.Query<ECS::Read<Components::NavigationAgentState>>();
    ReleaseAgents(world, navWorld, switchedOff.With<ECS::ComponentDisabled<Agent>>().IncludeDisabled());
    // The state stays when the NavigationAgent is removed.
    AgentStates removed = world.Query<ECS::Read<Components::NavigationAgentState>>();
    ReleaseAgents(world, navWorld, removed.Without<Agent>().IncludeDisabled());
}

Pathfinding::CrowdManager* HeldCrowd(Pathfinding::NavigationWorld& navWorld,
                                     const Components::NavigationAgentState& state)
{
    if (state.CrowdAgentHandle < 0)
        return nullptr;
    Pathfinding::CrowdManager* crowd = navWorld.GetCrowd(state.CrowdMap);
    return crowd && crowd->GetGeneration() == state.CrowdGeneration ? crowd : nullptr;
}

bool ReachedPathEnd(const Components::NavigationAgentState& state)
{
    return state.Status == Pathfinding::PathStatus::Complete || state.Status == Pathfinding::PathStatus::Partial;
}

bool CrowdTakesAgent(const Pathfinding::CrowdManager& crowd)
{
    return crowd.GetAgentCount() < kMaxCrowdAgents;
}

void UpdateCrowdMembership(Pathfinding::NavigationWorld& navWorld, NavigationPassiveMembers& passiveMembers,
                           ECS::EntityHandle entity, const Components::NavigationAgent& agent,
                           Components::NavigationAgentState& state, const Mathematics::WorldPosition& position)
{
    const Pathfinding::NavMapHandle map{state.NavMapIndex, state.NavMapGeneration};
    if (state.CrowdAgentHandle >= 0 && state.CrowdMap != map)
        LeaveCrowd(navWorld, state);
    if (Pathfinding::CrowdManager* crowd = HeldCrowd(navWorld, state))
        return SteerCrowdAgent(navWorld, agent, state, *crowd);

    // A crowd shut down or started again holds none of the old agents: a walking agent, or one that makes way,
    // joins again and steers; an arrived one joins again at its place. PathDirty stays set: it is the request that
    // NavigationPathfindingSystem serves, also one the solve budget deferred.
    const bool makesWay = MakesWayInCrowd(state);
    const bool steers = (state.HasDestination && !state.DestinationUnchecked) || makesWay;
    const bool rejoinsArrived =
        !makesWay && state.CrowdAgentHandle >= 0 && !state.HasDestination && ReachedPathEnd(state);
    if (steers || rejoinsArrived)
        JoinCrowd(navWorld, passiveMembers, entity, agent, state, position, rejoinsArrived);
    else
        state.CrowdAgentHandle = -1;
}

} // namespace GameEngine::PathfindingECS
