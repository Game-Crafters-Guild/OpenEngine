#pragma once

#include <Jolt/Jolt.h>
#include <Jolt/Physics/Body/Body.h>
#include <Jolt/Physics/Character/CharacterVirtual.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Collision/ShapeCast.h>
#include <Jolt/Physics/PhysicsSystem.h>

#include <algorithm>
#include <ranges>

namespace GameEngine::Physics
{
// Between a solid thing and its ground, a character goes aside at most this many times as fast as the one comes to the
// other. This is enough for a lift under a roof that rises by 15 degrees. A flatter one crushes the character.
inline constexpr float kMostSpeedUp = 4.0f;

// What a kinematic character does to its ground in one step, and what the ground and the other bodies do to it. It holds the
// ground of one character, so set it on the character only for the step of this character.
class CharacterGroundListener final : public JPH::CharacterContactListener
{
public:
    // What the ground does with the character in one step.
    struct GroundInStep
    {
        // In the air, the one that the character left.
        JPH::BodyID Ground;
        // The part of the character's velocity that the ground still gives in this step.
        JPH::Vec3 VelocityLeft = JPH::Vec3::sZero();
        // The velocity of the way that the character already went with its ground in this step, and the turn of the
        // ground about the up axis in radians for each second.
        JPH::Vec3 VelocityOfWay = JPH::Vec3::sZero();
        JPH::Vec3 TurnSpeed = JPH::Vec3::sZero();
        // Nothing of the way of the ground is left.
        bool WentWholeWay = false;
        // The character has no velocity of its own: walkable ground then ends the fall that gravity gives it. Without
        // this the solver turns a part of the fall into a slide where the contact normal is not vertical.
        bool StandsStill = false;
        // Something over the character holds it, and the ground goes on up into its feet.
        bool GoesIntoCharacter = false;
        // The first step after the spawn or a teleport.
        bool IsNewPlace = false;
        // The time of the step.
        float Seconds = 0.0f;
        // Of the character, in meters.
        float MaxStepHeight = 0.0f;
        float Radius = 0.0f;
    };

    // In meters, as CharacterVirtualSettings::mCollisionTolerance: a character goes this deep into a thing that stops it.
    static constexpr float kLeastDepth = 0.001f;

    explicit CharacterGroundListener(const JPH::PhysicsSystem& physicsSystem) : m_PhysicsSystem(physicsSystem) {}

    void SetGround(const GroundInStep& ground) { m_Ground = ground; }

    // The library asks this for each contact, also when it looks for a floor or a stair.
    bool OnContactValidate(const JPH::CharacterVirtual* inCharacter, const JPH::CharacterContact& inContact) override
    {
        return !IsPressedBy(*inCharacter, inContact);
    }

    // The bodies step before the character, so each kinematic body is already at its new place, and the library pushes the
    // character out of it by the whole way of this step. With a velocity too, the body would move the character twice.
    // After the whole way with its ground, the character gets a velocity only from a loose body that goes away over this
    // ground: the library pushes such a body by the difference of the two velocities, and would else push it in each step.
    // Its spin stays out, because a light crate that tumbles would lift the character off its deck and carry it.
    void OnAdjustBodyVelocity(const JPH::CharacterVirtual* inCharacter, const JPH::Body& inBody2,
                              JPH::Vec3& ioLinearVelocity, JPH::Vec3& ioAngularVelocity) override
    {
        if (m_Ground.WentWholeWay && inBody2.IsDynamic())
        {
            const JPH::Vec3 velocityOnGround =
                ioLinearVelocity - GetVelocityOfGroundAt(inBody2.GetCenterOfMassPosition(), *inCharacter);
            const bool goesAway = velocityOnGround.Dot(FindDirectionToBody(inBody2, *inCharacter)) > 0.0f;
            ioLinearVelocity = goesAway ? velocityOnGround : JPH::Vec3::sZero();
            ioAngularVelocity = JPH::Vec3::sZero();
            return;
        }
        if (!inBody2.IsKinematic())
            return;
        ioLinearVelocity = JPH::Vec3::sZero();
        ioAngularVelocity = JPH::Vec3::sZero();
    }

    void OnContactAdded(const JPH::CharacterVirtual* inCharacter, const JPH::CharacterContact& inContact,
                        JPH::CharacterContactSettings& ioSettings) override
    {
        KeepFromDrivingGround(*inCharacter, inContact, ioSettings);
    }

    void OnContactPersisted(const JPH::CharacterVirtual* inCharacter, const JPH::CharacterContact& inContact,
                            JPH::CharacterContactSettings& ioSettings) override
    {
        KeepFromDrivingGround(*inCharacter, inContact, ioSettings);
    }

    void OnContactSolve(const JPH::CharacterVirtual* inCharacter, const JPH::BodyID& inBodyID2,
                        const JPH::SubShapeID& /*inSubShapeID2*/, JPH::RVec3Arg inContactPosition,
                        JPH::Vec3Arg inContactNormal, JPH::Vec3Arg /*inContactVelocity*/,
                        const JPH::PhysicsMaterial* /*inContactMaterial*/, JPH::Vec3Arg inCharacterVelocity,
                        JPH::Vec3& ioNewCharacterVelocity) override
    {
        const JPH::Vec3 up = inCharacter->GetUp();
        if (inCharacter->IsSlopeTooSteep(inContactNormal))
        {
            // In the air the push stays along the normal, or a character that falls on a steep face would not slow down.
            if (inCharacter->GetGroundState() == JPH::CharacterBase::EGroundState::OnGround &&
                inBodyID2 != m_Ground.Ground && IsKinematic(inBodyID2))
                ioNewCharacterVelocity =
                    PushAlongFloor(inContactNormal, inCharacterVelocity, ioNewCharacterVelocity, up);
            return;
        }
        if (!m_Ground.StandsStill || !GoesWithGround(inBodyID2, inContactPosition))
            return;

        const float vertical = (inCharacterVelocity - m_Ground.VelocityLeft).Dot(up);
        // Only the fall ends. A horizontal velocity is the push of a body, and it stays.
        if (vertical < 0.0f)
            ioNewCharacterVelocity = inCharacterVelocity - vertical * up;
        // Nothing else moves the character, so its new velocity is the push out of the ground.
        else if (IsVelocityOfGround(inCharacterVelocity) &&
                 (ioNewCharacterVelocity - m_Ground.VelocityLeft).Length() < kHeldPushOutSpeed)
            ioNewCharacterVelocity =
                HoldOnGround(inContactNormal, inCharacterVelocity, ioNewCharacterVelocity, up);
    }

private:
    // A kinematic body does not stop, so it can leave a character no room before its ground or a wall. It then goes through
    // the character, and the character can walk out of it on each side. The library would take the shortest way out, and that
    // is up through a lift that comes down on the character. So a body moves a character by at most kMostSpeedUp times its own
    // way in a step, except a step up and the last part of a way out beside another thing. Only the places and the speeds of
    // this step count.
    bool IsPressedBy(const JPH::CharacterVirtual& character, const JPH::CharacterContact& contact) const
    {
        const float depth = -contact.mDistance;
        // A script can put a character into a body. A roof is solid for a character that its own ground takes up to it.
        if (contact.mMotionTypeB != JPH::EMotionType::Kinematic || depth <= kLeastDepth || m_Ground.IsNewPlace ||
            m_Ground.GoesIntoCharacter)
            return false;
        const JPH::Vec3 push = contact.mContactNormal;
        if (!character.IsSlopeTooSteep(push))
        {
            // Its own floor carries it also when a roof stops it, and it can step up onto another one.
            const bool isOwnFloor = contact.mBodyB == m_Ground.Ground &&
                                    character.GetGroundState() == JPH::CharacterBase::EGroundState::OnGround;
            if (isOwnFloor || depth <= m_Ground.MaxStepHeight * push.Dot(character.GetUp()))
                return false;
        }

        // With nothing in the way of the push, the character was out of the body after each step, but for kMostDepthAtRest. A
        // deeper contact is of a body that came from another side, such as a block that came down.
        if (IsFree(character, contact.mBodyB, push, kLeastCosineInTheWay))
        {
            const JPH::Vec3 way =
                m_Ground.Seconds *
                (m_PhysicsSystem.GetBodyInterfaceNoLock().GetPointVelocity(contact.mBodyB, contact.mPosition) -
                 GetVelocityOfGroundAt(contact.mPosition, character));
            return depth > kMostSpeedUp * way.Length() + kMostDepthAtRest;
        }
        if (!HasWayAside(character, contact.mBodyB, push))
            return true;
        // Along a wall or a slope, the solver leaves the body in the character, the deeper, the faster the character has to go. It
        // comes out after the body stopped. A body that is deeper in it than its whole width came from another side.
        return depth > 2.0f * m_Ground.Radius;
    }

    // The direction in which a contact stops the character. The library lets no character go up on a steep one, so that one stops
    // it to the side.
    static JPH::Vec3 FindStop(const JPH::CharacterVirtual& character, const JPH::CharacterContact& contact)
    {
        const JPH::Vec3 normal = contact.mContactNormal;
        const float normalUp = normal.Dot(character.GetUp());
        const JPH::Vec3 side = normal - normalUp * character.GetUp();
        return normalUp > kLeastCosine && character.IsSlopeTooSteep(contact.mSurfaceNormal) ? side.Normalized() : normal;
    }

    // Calls `visit` with the stop of each thing at the character that does not give way, but for `pusher`, until it says true.
    template <typename Visitor>
    static bool VisitStops(const JPH::CharacterVirtual& character, const JPH::BodyID& pusher, const Visitor& visit)
    {
        return std::ranges::any_of(character.GetActiveContacts(),
                                   [&](const JPH::CharacterContact& contact)
                                   {
                                       return contact.mHadCollision && !contact.mWasDiscarded && !contact.mIsSensorB &&
                                              contact.mMotionTypeB != JPH::EMotionType::Dynamic && contact.mBodyB != pusher &&
                                              visit(FindStop(character, contact));
                                   });
    }

    static bool IsFree(const JPH::CharacterVirtual& character, const JPH::BodyID& pusher, JPH::Vec3Arg direction,
                       float leastCosine)
    {
        return !VisitStops(character, pusher, [&](JPH::Vec3Arg stop) { return direction.Dot(stop) < -leastCosine; });
    }

    // True when the character can go out of the way of `push` beside the things that stop it, and has to go at most kMostSpeedUp
    // times as far as the push. Such a way goes along one of the things, or along the edge between two of them.
    static bool HasWayAside(const JPH::CharacterVirtual& character, const JPH::BodyID& pusher, JPH::Vec3Arg push)
    {
        const auto isWay = [&](JPH::Vec3Arg along)
        {
            const float length = along.Length();
            return length > kLeastCosine && kMostSpeedUp * along.Dot(push) >= length &&
                   IsFree(character, pusher, along / length, kLeastCosine);
        };
        return VisitStops(character, pusher,
                          [&](JPH::Vec3Arg stop)
                          {
                              return isWay(push - push.Dot(stop) * stop) ||
                                     VisitStops(character, pusher,
                                                [&](JPH::Vec3Arg other)
                                                {
                                                    const JPH::Vec3 edge = stop.Cross(other);
                                                    return isWay(edge) || isWay(-edge);
                                                });
                          });
    }

    JPH::Vec3 GetVelocityOfGroundAt(JPH::RVec3Arg point, const JPH::CharacterVirtual& character) const
    {
        return m_Ground.VelocityOfWay + m_Ground.TurnSpeed.Cross(JPH::Vec3(point - character.GetPosition()));
    }

    // The horizontal direction to the nearest point of the bounds, because the center of a long body can lie to the side.
    static JPH::Vec3 FindDirectionToBody(const JPH::Body& body, const JPH::CharacterVirtual& character)
    {
        const JPH::RVec3 center = character.GetCenterOfMassTransform().GetTranslation();
        const JPH::Vec3 local(body.GetInverseCenterOfMassTransform() * center);
        const JPH::Vec3 direction =
            body.GetRotation() * (body.GetShape()->GetLocalBounds().GetClosestPoint(local) - local);
        return direction - direction.Dot(character.GetUp()) * character.GetUp();
    }

    // A side of its own ground, a rail or a cabin, stops the character but gets no push. Else the ground gets faster,
    // it takes the character along, and the character pushes it again.
    void KeepFromDrivingGround(const JPH::CharacterVirtual& character, const JPH::CharacterContact& contact,
                               JPH::CharacterContactSettings& settings) const
    {
        if (contact.mBodyB == m_Ground.Ground && character.IsSlopeTooSteep(contact.mContactNormal))
            settings.mCanReceiveImpulses = false;
    }

    // On still ground the character does not move at all. The solver gives no way to a character that a contact still
    // pushes, so on ground that moves the push stays. It goes straight up, because a tilted contact would push the
    // character to the side in each step.
    JPH::Vec3 HoldOnGround(JPH::Vec3Arg contactNormal, JPH::Vec3Arg velocity, JPH::Vec3Arg pushedVelocity,
                           JPH::Vec3Arg up) const
    {
        if (m_Ground.VelocityLeft == JPH::Vec3::sZero())
            return JPH::Vec3::sZero();
        const float normalUp = contactNormal.Dot(up);
        if (normalUp < kLeastNormalUp)
            return pushedVelocity;
        const float push = (pushedVelocity - velocity).Dot(contactNormal);
        return velocity + push / normalUp * up;
    }

    // A face that leans back pushes the character to the side and up, off its floor. The same way out of the face along the
    // floor is longer.
    static JPH::Vec3 PushAlongFloor(JPH::Vec3Arg contactNormal, JPH::Vec3Arg velocity, JPH::Vec3Arg pushedVelocity,
                                    JPH::Vec3Arg up)
    {
        const float push = (pushedVelocity - velocity).Dot(contactNormal);
        const float normalUp = contactNormal.Dot(up);
        if (push <= 0.0f || normalUp <= 0.0f)
            return pushedVelocity;
        const JPH::Vec3 alongFloor = contactNormal - normalUp * up;
        return velocity + push / alongFloor.LengthSq() * alongFloor;
    }

    bool IsKinematic(const JPH::BodyID& body) const
    {
        return m_PhysicsSystem.GetBodyInterfaceNoLock().GetMotionType(body) == JPH::EMotionType::Kinematic;
    }

    // The contact has no velocity of a kinematic body, so this asks the bodies. A ramp that comes toward the character
    // must not end its fall, or it lifts the character off the floor.
    bool GoesWithGround(const JPH::BodyID& body, JPH::RVec3Arg point) const
    {
        if (body == m_Ground.Ground)
            return true;
        const JPH::BodyInterface& bodies = m_PhysicsSystem.GetBodyInterfaceNoLock();
        const JPH::Vec3 difference =
            bodies.GetPointVelocity(body, point) - bodies.GetPointVelocity(m_Ground.Ground, point);
        return difference.Length() <= kVelocityRounding;
    }

    bool IsVelocityOfGround(JPH::Vec3Arg velocity) const
    {
        return (velocity - m_Ground.VelocityLeft).Length() <= kVelocityRounding;
    }

    // In meters. A character that walks against a wall at rest is less deep in it, also with the rounding of a float at 10 km.
    static constexpr float kMostDepthAtRest = 0.005f;
    // Of 10 degrees. A floor that rises so little stops no push to the side: the solver then leaves 3 percent of the way of the
    // body in the character, which is less than kMostDepthAtRest up to 10 m/s.
    static constexpr float kLeastCosineInTheWay = 0.17f;
    // Of two directions that are at a right angle but for their rounding.
    static constexpr float kLeastCosine = 0.001f;
    // In m/s; 0.5 mm in a step of 1/60 s. The distance to a contact far from its shape's origin has the rounding of
    // a float there (0.24 mm at 3 km). A push out of such a depth lifts the character, and it falls back.
    static constexpr float kHeldPushOutSpeed = 0.03f;
    // A steeper contact, of 60 degrees or more, would need a fast way up for a small push.
    static constexpr float kLeastNormalUp = 0.5f;
    // In m/s. Two bodies that a game moves together have velocities that differ by the rounding of their places.
    static constexpr float kVelocityRounding = 0.001f;

    const JPH::PhysicsSystem& m_PhysicsSystem;
    GroundInStep m_Ground;
};

// True for a body that goes with `velocity`, or faster, at the place of the character.
inline bool KeepsPace(const JPH::Body& body, JPH::RVec3Arg character, JPH::Vec3Arg velocity)
{
    constexpr float kLeastShare = 0.9f;
    return body.GetPointVelocity(character).Dot(velocity) > kLeastShare * velocity.LengthSq();
}

// The bodies that can stop a character while it goes with its ground: all but this ground, the triggers, and what keeps
// pace with it. The bodies step before the character. So the rear wall of a fast cabin is already at its new place, ahead
// of the character at its old one.
class WallsBesideGround final : public JPH::BodyFilter
{
public:
    WallsBesideGround(const JPH::BodyID& ground, JPH::RVec3Arg character, JPH::Vec3Arg velocityOfWay,
                      const JPH::BodyID& bodyOfCharacter)
        : m_Ground(ground), m_BodyOfCharacter(bodyOfCharacter), m_Character(character), m_VelocityOfWay(velocityOfWay)
    {
    }

    bool ShouldCollide(const JPH::BodyID& inBodyID) const override
    {
        return inBodyID != m_Ground && inBodyID != m_BodyOfCharacter;
    }
    bool ShouldCollideLocked(const JPH::Body& inBody) const override
    {
        // The character meets a slower body ahead, so this one is a wall.
        return !inBody.IsSensor() && !KeepsPace(inBody, m_Character, m_VelocityOfWay);
    }

private:
    JPH::BodyID m_Ground;
    JPH::BodyID m_BodyOfCharacter;
    JPH::RVec3 m_Character;
    JPH::Vec3 m_VelocityOfWay;
};

// The ground of a character and all that goes with it: the other tiles of a lift, its curbs and its rails.
class PartsOfGround final : public JPH::BodyFilter
{
public:
    PartsOfGround(const JPH::BodyID& ground, JPH::RVec3Arg character, JPH::Vec3Arg carry)
        : m_Ground(ground), m_Character(character), m_Carry(carry)
    {
    }

    bool ShouldCollideLocked(const JPH::Body& inBody) const override
    {
        return !inBody.IsSensor() &&
               (inBody.GetID() == m_Ground || (inBody.IsKinematic() && KeepsPace(inBody, m_Character, m_Carry)));
    }

private:
    JPH::BodyID m_Ground;
    JPH::RVec3 m_Character;
    JPH::Vec3 m_Carry;
};

/// The first thing that a way goes into. A wall along the way can touch the character, but it does not stop it.
class FirstThingInWay final : public JPH::ClosestHitCollisionCollector<JPH::CastShapeCollector>
{
public:
    explicit FirstThingInWay(JPH::Vec3Arg direction) : m_Direction(direction) {}

    void AddHit(const JPH::ShapeCastResult& hit) override
    {
        // At 27 m/s this is 4.5 mm of the way of one step, less than the padding of the character.
        constexpr float kLeastPartIntoThing = 0.01f;
        if (hit.mPenetrationAxis.NormalizedOr(m_Direction).Dot(m_Direction) > kLeastPartIntoThing)
            JPH::ClosestHitCollisionCollector<JPH::CastShapeCollector>::AddHit(hit);
    }

private:
    JPH::Vec3 m_Direction;
};
} // namespace GameEngine::Physics
