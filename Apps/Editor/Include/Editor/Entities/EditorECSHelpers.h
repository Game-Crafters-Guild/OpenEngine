#pragma once

#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "EditorChangeNotifications.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Mathematics/Matrix3x3.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/WorldPosition.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/PhysicsWorldService.h"

namespace GameEngine::Editor
{

/// Write an updated component to the world and fire a commit notification.
/// Template parameter T is deduced from `updated` — callers never spell it out.
template<typename T>
void CommitComponentUpdate(ECS::World* world,
                                   ECS::EntityHandle entity,
                                   EditorChangeNotifications* notifications,
                                   const T& updated)
{
    if (!world || !entity.IsValid() || !world->IsValid(entity))
        return;
    world->AddComponentImmediate(entity, updated);
    if (notifications)
        notifications->NotifyComponentCommit<T>(world, entity);
}

/// Same world write as CommitComponentUpdate, but notifies subscribers with
/// ChangeKind::Preview (live drag / in-progress edit) instead of Commit.
template<typename T>
void PreviewComponentUpdate(ECS::World* world,
                            ECS::EntityHandle entity,
                            EditorChangeNotifications* notifications,
                            const T& updated)
{
    if (!world || !entity.IsValid() || !world->IsValid(entity))
        return;
    world->AddComponentImmediate(entity, updated);
    if (notifications)
        notifications->NotifyComponentChange<T>(world, entity, EditorChangeNotifications::ChangeKind::Preview);
}

/// The peer moves by the primary's move. Each axis subtracts and adds in double, so a far move keeps the peer exact.
inline Mathematics::WorldPosition MoveWithPrimary(const Mathematics::WorldPosition& peer,
                                                  const Mathematics::WorldPosition& primaryFrom,
                                                  const Mathematics::WorldPosition& primaryTo)
{
    return Mathematics::WorldPosition{peer.X + (primaryTo.X - primaryFrom.X), peer.Y + (primaryTo.Y - primaryFrom.Y),
                                      peer.Z + (primaryTo.Z - primaryFrom.Z)};
}

/// The basis of a scale edit: each column of `startBasis` times `scale` divided by its start length, in double and
/// rounded once to float, as FromTRS rounds. The columns keep their directions, so a shear or a mirror stays. A start
/// column of length 0 has no direction: the basis is then the start rotation (GetRotation) times `scale`.
inline Mathematics::Matrix3x3 BasisWithScale(const Mathematics::Matrix3x3& startBasis,
                                             const Mathematics::Vector3& scale)
{
    Components::Transform start;
    start.Basis = startBasis;
    const Mathematics::Vector3 startScale = start.GetScale();
    if (startScale.x == 0.0f || startScale.y == 0.0f || startScale.z == 0.0f)
        return Components::Transform::FromTRS(Mathematics::WorldPosition{}, start.GetRotation(), scale).Basis;

    constexpr int kColumnCount = 3;
    Mathematics::Matrix3x3 basis = startBasis;
    for (int column = 0; column < kColumnCount; ++column)
    {
        const float64 ratio = static_cast<float64>(scale[column]) / static_cast<float64>(startScale[column]);
        const Mathematics::Vector3F64 startColumn{Mathematics::Vector3(startBasis[column])};
        basis[column] = glm::vec3(static_cast<Mathematics::Vector3>(startColumn * ratio));
    }
    return basis;
}

/// Moves the live physics body of `entity` to an edited pose and stops it: the velocities become zero and the
/// previous pose is the new one, so the body does not blend from the old pose. Returns false when the entity has
/// no live body.
inline bool TeleportPhysicsBody(ECS::World* world, ECS::EntityHandle entity,
                                const Mathematics::WorldPosition& position, const Mathematics::Quaternion& rotation)
{
    if (!world || !entity.IsValid() || !world->IsValid(entity))
    {
        return false;
    }

    Physics::PhysicsWorld* physics = PhysicsECS::PhysicsWorldService::TryGet();
    if (!physics)
    {
        return false;
    }

    auto* body = world->GetComponentForWrite<Components::PhysicsBody>(entity);
    if (!body || !body->initialized || !physics->IsBodyValid(body->body))
    {
        return false;
    }

    Physics::Transform pose{};
    pose.position = position;
    pose.rotation = rotation;
    physics->SetBodyTransform(body->body, pose, Physics::ActivationMode::Activate);
    physics->SetLinearVelocity(body->body, Physics::Vector3(0.0f, 0.0f, 0.0f));
    physics->SetAngularVelocity(body->body, Physics::Vector3(0.0f, 0.0f, 0.0f));

    body->prevPhysicsTransform = pose;
    body->hasPrevPhysicsTransform = true;
    return true;
}

} // namespace GameEngine::Editor
