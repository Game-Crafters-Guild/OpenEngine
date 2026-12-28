#include "PathfindingECS/Systems/Navigation/NavigationPoseBlendSystem.h"
#include "Systems/Navigation/NavigationStepPosition.h"

#include "PathfindingECS/Components/NavigationAgentState.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Transform.h"
#include "Components/TransformDirtyFeed.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/SimulationClock.h"
#include "ECS/World.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Quaternion.h"

namespace GameEngine::PathfindingECS
{

namespace
{

// The rotation of a world pose, without its scale.
Mathematics::Quaternion WorldRotation(const Components::WorldTransform& pose)
{
    Components::Transform rotation;
    rotation.Basis = pose.Basis;
    return rotation.GetRotation();
}

// Turns the agent to world `yaw` about +Y, with its scale kept. A child's Transform takes the turn in
// its parent's space, and its WorldTransform takes the basis that TransformHierarchySystem composes.
void TurnAgent(const Components::WorldTransform* parentWorld, Mathematics::Radians yaw, Components::Transform& transform,
               Components::WorldTransform& worldTransform)
{
    const Mathematics::Quaternion facing = Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3{0.0f, 1.0f, 0.0f}, yaw);
    const glm::quat turn = (parentWorld ? WorldRotation(*parentWorld).Conjugated() * facing : facing).GetGLM();
    transform.Rotate(turn.x, turn.y, turn.z, turn.w);
    if (!parentWorld)
    {
        worldTransform.Basis = transform.Basis;
        return;
    }
    Components::WorldTransform composed;
    Components::ComposeWorldPose(*parentWorld, transform, composed);
    worldTransform.Basis = composed.Basis;
}

} // namespace

// The visit reads, and only an agent whose drawn pose changes is written after it: a visit with
// write access stamps each visited chunk's column, so an agent at rest would look moved to each
// Changed<WorldTransform> consumer.
void NavigationPoseBlendSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    const float32 alpha = world.IsHeadless() ? 1.0f : world.GetSimulationClock().GetAlpha();
    m_Poses.clear();
    world.Query<ECS::Read<Components::NavigationAgentState>, ECS::Optional<Components::Transform>,
                ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle entity, const Components::NavigationAgentState& state,
                  const Components::Transform* transform, const Components::WorldTransform& worldTransform)
        {
            if (!state.HasStepPosition || FindOutsideMove(world, entity, state, transform, worldTransform))
                return;
            const Mathematics::WorldPosition pose =
                (alpha >= 1.0f)
                    ? state.StepPosition
                    : Mathematics::WorldPosition::Lerp(state.PreviousStepPosition, state.StepPosition, alpha);
            const Mathematics::Radians yaw =
                (alpha >= 1.0f)
                    ? state.StepYaw
                    : Mathematics::LerpAngle(state.PreviousStepYaw, state.StepYaw, alpha);
            const bool turns = yaw != state.DrawnYaw && !FindOutsideTurn(world, entity, state, transform, worldTransform);
            if (turns || pose != worldTransform.Position)
                m_Poses.push_back({entity, pose, yaw, turns});
        });

    // Local Transform and WorldTransform are written together: TransformHierarchySystem rebuilds world
    // from local, so a world-only write would snap the agent back. A child's Transform takes the place in
    // its parent's space, so a hierarchy pass after the blend composes it back to the place.
    for (const AgentPose& pose : m_Poses)
    {
        auto* transform = world.GetComponentForWrite<Components::Transform>(pose.Entity);
        auto* worldTransform = world.GetComponentForWrite<Components::WorldTransform>(pose.Entity);
        auto* state = world.GetComponentForWrite<Components::NavigationAgentState>(pose.Entity);
        if (!transform || !worldTransform || !state)
            continue;
        // From the Transforms up the chain: a writer can move an ancestor after the hierarchy composed the
        // parent's WorldTransform.
        const auto* parent = world.GetComponent<Components::Parent>(pose.Entity);
        const Components::WorldTransform parentPose =
            parent ? Components::ComputeWorldPose(world, parent->Entity) : Components::WorldTransform{};
        const Components::WorldTransform* parentWorld = parent ? &parentPose : nullptr;
        transform->Position = parentWorld ? Components::LocalPositionUnder(*parentWorld, pose.Position) : pose.Position;
        worldTransform->Position = pose.Position;
        state->DrawnPosition = pose.Position;
        if (pose.Turns)
        {
            TurnAgent(parentWorld, pose.Yaw, *transform, *worldTransform);
            state->DrawnYaw = pose.Yaw;
            state->DrawnFacing = Mathematics::Vector2{worldTransform->Basis[2].x, worldTransform->Basis[2].z};
        }
        Components::BumpWorldTransform(world, pose.Entity, *worldTransform);
    }
}

} // namespace GameEngine::PathfindingECS
