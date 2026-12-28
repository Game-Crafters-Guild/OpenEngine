#include "GroundHold.h"

#include "PendingGroundList.h"
#include "PhysicsPoseWriteback.h"

#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/PhysicsWorldService.h"

#include "ECS/ECSTemplates.h"
#include "Physics/PhysicsWorld.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <span>

namespace GameEngine::PhysicsECS
{
namespace
{

// The part of its weight that carries a body: a body that slides down a slope of up to 60 degrees is carried.
constexpr float32 kCarriedShare = 0.25f;
// How far something may fall onto another body in the steps before it lands: a lift that starts at 2 m/s leaves a crate
// so far behind. A floor so far under the coming ground does no harm: the ground lifts what is in it by that much.
constexpr float32 kNearMeters = 0.2f;
// The ray of a character begins so far under its feet: its capsule is a body too when its motor is Dynamic.
constexpr float32 kUnderFeetMeters = 0.001f;

// Whether a body is at most `reach` under `origin`. `under` is that body, or no body for the capsule of a character.
bool FindBodyUnder(const Physics::PhysicsWorld& physics, const Mathematics::WorldPosition& origin,
                   const Mathematics::Vector3& up, float32 reach, Physics::BodyHandle faller,
                   Physics::BodyHandle& under)
{
    Physics::RayCastQuery query;
    query.origin = origin;
    query.direction = up * -1.0f;
    query.maxDistance = reach;
    query.filter.ignoreSensors = true;
    query.filter.ignoredBody = faller;
    Physics::RayCastResult hit;
    if (!physics.RayCast(query, hit))
        return false;
    under = hit.body;
    return true;
}

// Half the size of `box` along `up`.
float32 HalfHeightOf(const Physics::WorldBox& box, const Mathematics::Vector3& up)
{
    const Physics::Vector3& half = box.HalfExtents;
    return std::abs(up.x) * half.x + std::abs(up.y) * half.y + std::abs(up.z) * half.z;
}

} // namespace

void TakeBackFall(const ECS::World& world, Physics::PhysicsWorld& physics,
                  const Components::CharacterController& controller, const Mathematics::WorldPosition& before,
                  float32 seconds, const GroundHold& hold)
{
    // With no gravity it is not a fall: a flyer goes where its script sends it.
    if (controller.gravityScale == 0.0f || !physics.IsCharacterValid(controller.character))
        return;
    const Mathematics::WorldPosition after = physics.GetCharacterTransform(controller.character).position;
    const PendingGroundArea* area = FindPendingGround(world, after);
    if (area == nullptr)
        return;
    // Half of the way that gravity gives in its first step.
    const float32 gravity = PhysicsWorldService::GetSettings().gravity.Length() * std::abs(controller.gravityScale);
    if (Mathematics::Vector3::Dot(before - after, area->Up) <= 0.5f * gravity * seconds * seconds)
        return;
    // The body that it stands on or that is close under it. No body stands for the capsule of another character.
    const auto* ground = world.GetComponent<Components::PhysicsBody>(FindCharacterGround(physics, controller));
    Physics::BodyHandle under = ground != nullptr ? ground->body : Physics::BodyHandle{};
    const Mathematics::WorldPosition feet = after + area->Up * -kUnderFeetMeters;
    const bool isOverBody = physics.IsCharacterGrounded(controller.character) ||
                            FindBodyUnder(physics, feet, area->Up, kNearMeters, {}, under);
    // A held body carries nothing: a heavy character with the Dynamic motor goes down through a light crate.
    if (isOverBody && !hold.Holds(under))
        return;
    // Its fall speed adds up from step to step, and its controller gives it the wish of each step again.
    physics.SetCharacterPosition(controller.character, before);
    physics.SetCharacterLinearVelocity(controller.character, Physics::Vector3(0.0f, 0.0f, 0.0f));
}

void GroundHold::KeepBodies(const ECS::World& world, Physics::PhysicsWorld& physics)
{
    m_Bodies.clear();
    if (GetPendingGround(world).empty())
        return;
    // A body that sleeps does not fall, and one that the step wakes gets no gravity in it.
    const uint32 awake = physics.GetMovingBodyPoses(m_Awake, Physics::MovedBodyRecord::Keep);
    for (const Physics::BodyPose& moving : std::span(m_Awake).first(awake))
    {
        const auto* body = world.GetComponent<Components::PhysicsBody>(ECS::EntityHandle::FromBits(moving.userData));
        if (body == nullptr || body->motionType != Physics::MotionType::Dynamic || body->gravityScale == 0.0f)
            continue;
        m_Bodies.push_back(KeptBody{body->body, moving.pose, physics.GetLinearVelocity(body->body),
                                    physics.GetAngularVelocity(body->body), body->gravityScale, body->linearDamping});
    }
    std::sort(m_Bodies.begin(), m_Bodies.end(),
              [](const KeptBody& a, const KeptBody& b) { return a.Body.Value() < b.Body.Value(); });
}

bool GroundHold::IsMovedByGravityAlone(const KeptBody& kept, const Physics::Vector3& velocity,
                                       const Physics::Vector3& gravity, float32 seconds)
{
    const Physics::Vector3 fall = gravity * (kept.GravityScale * seconds);
    // The solver adds gravity and then damps.
    const Physics::Vector3 free =
        (kept.LinearVelocity + fall) * std::max(0.0f, 1.0f - kept.LinearDamping * seconds);
    return Physics::Vector3::Dot(free - velocity, fall) < kCarriedShare * Physics::Vector3::Dot(fall, fall);
}

uint32 GroundHold::FindWhatItFollows(const ECS::World& world, const Physics::PhysicsWorld& physics,
                                     const KeptBody& kept, const Physics::Vector3& gravity, float32 seconds) const
{
    // A contact handler of the step can destroy a body.
    if (!physics.IsBodyValid(kept.Body))
        return kGoesOn;
    const Physics::Vector3 velocity = physics.GetLinearVelocity(kept.Body);
    if (!IsMovedByGravityAlone(kept, velocity, gravity, seconds))
        return kGoesOn;
    const Physics::WorldBox box = physics.GetBodyBounds(kept.Body);
    for (const PendingGroundArea& area : GetPendingGround(world))
    {
        const float32 halfHeight = HalfHeightOf(box, area.Up);
        if (Physics::Vector3::Dot(velocity, area.Up) >= 0.0f || !area.Contains(box.Center + area.Up * -halfHeight))
            continue;
        Physics::BodyHandle under;
        if (!FindBodyUnder(physics, box.Center, area.Up, halfHeight + kNearMeters, kept.Body, under))
            return kIsHeld;
        // A static, kinematic or sleeping body is not kept: it carries what comes down on it.
        const std::size_t place = FindKept(under);
        return place != m_Bodies.size() ? static_cast<uint32>(place) : kGoesOn;
    }
    return kGoesOn;
}

std::size_t GroundHold::FindKept(Physics::BodyHandle body) const
{
    const auto found = std::lower_bound(m_Bodies.begin(), m_Bodies.end(), body,
                                        [](const KeptBody& kept, Physics::BodyHandle handle)
                                        { return kept.Body.Value() < handle.Value(); });
    return found != m_Bodies.end() && found->Body == body ? static_cast<std::size_t>(found - m_Bodies.begin())
                                                          : m_Bodies.size();
}

bool GroundHold::Holds(Physics::BodyHandle body) const
{
    const std::size_t place = FindKept(body);
    return place != m_Bodies.size() && m_Bodies[place].Follows == kIsHeld;
}

// Whether the last body of the row under `kept` is held. A row that is a ring has nothing under it, so it is held.
bool GroundHold::IsHeld(const KeptBody& kept) const
{
    uint32 follows = kept.Follows;
    for (std::size_t count = 0; count < m_Bodies.size() && follows < m_Bodies.size(); ++count)
        follows = m_Bodies[follows].Follows;
    return follows != kGoesOn;
}

void GroundHold::TakeBackFalls(ECS::World& world, Physics::PhysicsWorld& physics, float32 seconds)
{
    if (GetPendingGround(world).empty())
        return;
    const Physics::Vector3 gravity = PhysicsWorldService::GetSettings().gravity;
    // All questions come before the first body goes back, so the order of the bodies has no part in the answer.
    for (KeptBody& kept : m_Bodies)
        kept.Follows = FindWhatItFollows(world, physics, kept, gravity, seconds);
    for (KeptBody& kept : m_Bodies)
    {
        const bool isHeld = IsHeld(kept);
        // The rows of the bodies over it end here.
        kept.Follows = isHeld ? kIsHeld : kGoesOn;
        if (!isHeld)
            continue;
        // It keeps both velocities: a thrown stone goes on when its ground is there.
        physics.SetBodyTransform(kept.Body, kept.Pose, Physics::ActivationMode::Activate);
        physics.SetLinearVelocity(kept.Body, kept.LinearVelocity);
        physics.SetAngularVelocity(kept.Body, kept.AngularVelocity);
    }
    world.Query<ECS::Read<Components::CharacterController>>().Each(
        [this, &world, &physics, seconds](const Components::CharacterController& controller)
        {
            if (controller.HasPreviousPhysicsTransform)
                TakeBackFall(world, physics, controller, controller.PreviousPhysicsTransform.position, seconds, *this);
        });
}

} // namespace GameEngine::PhysicsECS
