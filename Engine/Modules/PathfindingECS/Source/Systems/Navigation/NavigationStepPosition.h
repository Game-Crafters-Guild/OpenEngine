#pragma once

// The agent's place and facing for a simulation step and the tests for an outside move or turn,
// shared by the step systems and the pose blend. Private to PathfindingECS.

#include "ECS/Entity.h"
#include "Mathematics/Matrix3x3.h"
#include "Mathematics/WorldPosition.h"
#include "Types/Types.h"

namespace GameEngine::ECS
{
class World;
} // namespace GameEngine::ECS

namespace GameEngine::Components
{
struct NavigationAgent;
struct NavigationAgentState;
struct Transform;
struct WorldTransform;
} // namespace GameEngine::Components

namespace GameEngine::PathfindingECS
{

// Where something other than navigation put the agent since the last draw, or null. For an agent
// with a Transform and no Parent, only the Transform decides: the hierarchy copies it to a stale
// WorldTransform at its next pass. For any other agent, only the WorldTransform decides.
const Mathematics::WorldPosition* FindOutsideMove(ECS::World& world, ECS::EntityHandle entity,
                                                  const Components::NavigationAgentState& state,
                                                  const Components::Transform* transform,
                                                  const Components::WorldTransform& worldTransform);

// Where the agent stands for its next step, with no write: the place of an outside move (FindOutsideMove),
// its WorldTransform position when it has no step position, else a reference to its StepPosition.
const Mathematics::WorldPosition& FindStepPosition(ECS::World& world, ECS::EntityHandle entity,
                                                   const Components::NavigationAgentState& state,
                                                   const Components::Transform* transform,
                                                   const Components::WorldTransform& worldTransform);

// The place that FindStepPosition gives. A place that does not come from the StepPosition becomes both step
// positions and the drawn one, so no blend comes from the old place.
const Mathematics::WorldPosition& TakeStepPosition(ECS::World& world, ECS::EntityHandle entity,
                                                   Components::NavigationAgentState& state,
                                                   const Components::Transform* transform,
                                                   const Components::WorldTransform& worldTransform);

// The basis whose +Z column something other than navigation changed since the last draw, or null.
// The Transform or the WorldTransform decides as in FindOutsideMove. A new agent's basis counts as
// changed, so its first step takes its authored facing.
const Mathematics::Matrix3x3* FindOutsideTurn(ECS::World& world, ECS::EntityHandle entity,
                                              const Components::NavigationAgentState& state,
                                              const Components::Transform* transform,
                                              const Components::WorldTransform& worldTransform);

// Takes the facing of an outside turn (FindOutsideTurn) as both step yaws and the drawn one, so no
// blend comes from the old facing.
void TakeStepYaw(ECS::World& world, ECS::EntityHandle entity, Components::NavigationAgentState& state,
                 const Components::Transform* transform, const Components::WorldTransform& worldTransform);

// Turns StepYaw toward the agent's horizontal velocity by at most its TurnSpeed for one step of
// `deltaTime` seconds. Below kTurnMinimumSpeed the agent keeps its facing. The step before is kept
// in PreviousStepYaw.
void TurnTowardVelocity(const Components::NavigationAgent& agent, Components::NavigationAgentState& state,
                        float32 deltaTime);

// Turns StepYaw toward `yaw` (radians about +Y) by at most the agent's TurnSpeed for one step of `deltaTime`
// seconds. True once the agent faces `yaw`, and at once when TurnSpeed is 0: navigation does not turn it. The
// step before is kept in PreviousStepYaw.
bool TurnTowardYaw(const Components::NavigationAgent& agent, Components::NavigationAgentState& state, float32 yaw,
                   float32 deltaTime);

} // namespace GameEngine::PathfindingECS
