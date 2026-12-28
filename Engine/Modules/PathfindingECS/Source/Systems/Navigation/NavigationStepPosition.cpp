#include "Systems/Navigation/NavigationStepPosition.h"

#include "Components/Navigation/NavigationAgent.h"
#include "PathfindingECS/Components/NavigationAgentState.h"

#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Transcendental.h"

namespace GameEngine::PathfindingECS
{

namespace
{

// Meters per second. Below this horizontal speed an agent keeps its facing, so an agent that is held
// off or arrives does not spin on the noise of a small velocity.
constexpr float32 kTurnMinimumSpeed = 0.1f;

// The basis's +Z column is the one navigation last drew.
bool FacesDrawn(const Mathematics::Matrix3x3& basis, const Components::NavigationAgentState& state)
{
    return basis[2].x == state.DrawnFacing.x && basis[2].z == state.DrawnFacing.y;
}

} // namespace

const Mathematics::WorldPosition* FindOutsideMove(ECS::World& world, ECS::EntityHandle entity,
                                                  const Components::NavigationAgentState& state,
                                                  const Components::Transform* transform,
                                                  const Components::WorldTransform& worldTransform)
{
    if (worldTransform.Position == state.DrawnPosition && (!transform || transform->Position == state.DrawnPosition))
        return nullptr;
    const bool transformDecides = transform && !world.GetComponent<Components::Parent>(entity);
    const Mathematics::WorldPosition& placed = transformDecides ? transform->Position : worldTransform.Position;
    return placed != state.DrawnPosition ? &placed : nullptr;
}

const Mathematics::WorldPosition& FindStepPosition(ECS::World& world, ECS::EntityHandle entity,
                                                   const Components::NavigationAgentState& state,
                                                   const Components::Transform* transform,
                                                   const Components::WorldTransform& worldTransform)
{
    if (!state.HasStepPosition)
        return worldTransform.Position;
    const Mathematics::WorldPosition* placed = FindOutsideMove(world, entity, state, transform, worldTransform);
    return placed ? *placed : state.StepPosition;
}

const Mathematics::WorldPosition& TakeStepPosition(ECS::World& world, ECS::EntityHandle entity,
                                                   Components::NavigationAgentState& state,
                                                   const Components::Transform* transform,
                                                   const Components::WorldTransform& worldTransform)
{
    const Mathematics::WorldPosition& placed = FindStepPosition(world, entity, state, transform, worldTransform);
    // Only an outside move or a first step gives a place that is not the StepPosition itself.
    if (&placed != &state.StepPosition)
    {
        const Mathematics::WorldPosition place = placed;
        state.PreviousStepPosition = place;
        state.StepPosition = place;
        state.DrawnPosition = place;
        state.HasStepPosition = true;
    }
    return state.StepPosition;
}

const Mathematics::Matrix3x3* FindOutsideTurn(ECS::World& world, ECS::EntityHandle entity,
                                              const Components::NavigationAgentState& state,
                                              const Components::Transform* transform,
                                              const Components::WorldTransform& worldTransform)
{
    if (FacesDrawn(worldTransform.Basis, state) && (!transform || FacesDrawn(transform->Basis, state)))
        return nullptr;
    const bool transformDecides = transform && !world.GetComponent<Components::Parent>(entity);
    const Mathematics::Matrix3x3& turned = transformDecides ? transform->Basis : worldTransform.Basis;
    return FacesDrawn(turned, state) ? nullptr : &turned;
}

void TakeStepYaw(ECS::World& world, ECS::EntityHandle entity, Components::NavigationAgentState& state,
                 const Components::Transform* transform, const Components::WorldTransform& worldTransform)
{
    const Mathematics::Matrix3x3* turned = FindOutsideTurn(world, entity, state, transform, worldTransform);
    if (!turned)
        return;
    const Mathematics::Vector3 forward{(*turned)[2]};
    const Mathematics::Radians yaw = Math::Atan2(forward.x, forward.z);
    state.StepYaw = yaw;
    state.PreviousStepYaw = yaw;
    state.DrawnYaw = yaw;
    state.DrawnFacing = Mathematics::Vector2{forward.x, forward.z};
}

void TurnTowardVelocity(const Components::NavigationAgent& agent, Components::NavigationAgentState& state,
                        float32 deltaTime)
{
    state.PreviousStepYaw = state.StepYaw;
    const float32 speedSquared = state.Velocity.x * state.Velocity.x + state.Velocity.z * state.Velocity.z;
    if (speedSquared < kTurnMinimumSpeed * kTurnMinimumSpeed)
        return;
    TurnTowardYaw(agent, state, Math::Atan2(state.Velocity.x, state.Velocity.z), deltaTime);
}

bool TurnTowardYaw(const Components::NavigationAgent& agent, Components::NavigationAgentState& state, float32 yaw,
                   float32 deltaTime)
{
    state.PreviousStepYaw = state.StepYaw;
    if (!(agent.TurnSpeed > 0.0f))
        return true;
    const Mathematics::Radians difference = Mathematics::SignedAngleDifference(state.StepYaw, yaw);
    const Mathematics::Radians turn =
        Math::MoveTowards(0.0f, difference, Mathematics::ToRadians(agent.TurnSpeed) * deltaTime);
    state.StepYaw = Mathematics::WrapAngle(state.StepYaw + turn);
    return turn == difference;
}

} // namespace GameEngine::PathfindingECS
