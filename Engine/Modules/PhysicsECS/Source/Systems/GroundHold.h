#pragma once

#include "Physics/PhysicsTypes.h"
#include "Types/Types.h"

#include <cstddef>
#include <vector>

namespace GameEngine::Components
{
struct CharacterController;
}

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Physics
{
class PhysicsWorld;
}

namespace GameEngine::PhysicsECS
{

class GroundHold;

/// Puts the character of `controller` back to `before`, its place before the step, when the step of `seconds` let it
/// fall towards pending ground (PendingGroundArea). GroundHold calls it for each character. A step of one character
/// alone must call it before it reads the ground of the character. `hold` knows the bodies held in the step.
void TakeBackFall(const ECS::World& world, Physics::PhysicsWorld& physics,
                  const Components::CharacterController& controller, const Mathematics::WorldPosition& before,
                  float32 seconds, const GroundHold& hold);

/// Holds what falls towards pending ground in a step of the whole world. A dynamic body falls when gravity alone
/// changed its speed: what a floor, a spring or a force carries goes on. What falls close over another body does what
/// that body does. It decides from the world of the step alone and keeps nothing between two steps, so a step that runs
/// again gives the same answer. With no pending ground it is one test.
class GroundHold
{
public:
    /// Before the solve: keeps the motion of the awake dynamic bodies while ground of `world` is pending.
    void KeepBodies(const ECS::World& world, Physics::PhysicsWorld& physics);

    /// After the solve and before the characters' ground is read: puts back what the step of `seconds` let fall.
    void TakeBackFalls(ECS::World& world, Physics::PhysicsWorld& physics, float32 seconds);

    /// Whether the last TakeBackFalls put `body` back.
    bool Holds(Physics::BodyHandle body) const;

private:
    // What a kept body does after the step, when it does not do what another one does (KeptBody::Follows).
    static constexpr uint32 kGoesOn = 0xFFFFFFFFu;
    static constexpr uint32 kIsHeld = 0xFFFFFFFEu;

    struct KeptBody
    {
        Physics::BodyHandle Body;
        Physics::Transform Pose;
        Physics::Vector3 LinearVelocity;
        Physics::Vector3 AngularVelocity;
        float32 GravityScale = 1.0f;
        float32 LinearDamping = 0.0f;
        // The place in m_Bodies of the body close under it, whose answer is also the answer for this one, or kGoesOn or
        // kIsHeld.
        uint32 Follows = kGoesOn;
    };

    static bool IsMovedByGravityAlone(const KeptBody& kept, const Physics::Vector3& velocity,
                                      const Physics::Vector3& gravity, float32 seconds);
    uint32 FindWhatItFollows(const ECS::World& world, const Physics::PhysicsWorld& physics, const KeptBody& kept,
                             const Physics::Vector3& gravity, float32 seconds) const;
    bool IsHeld(const KeptBody& kept) const;
    // The place of `body` in m_Bodies, or its size when it is not there.
    std::size_t FindKept(Physics::BodyHandle body) const;

    std::vector<Physics::BodyPose> m_Awake;
    // In the order of their handles.
    std::vector<KeptBody> m_Bodies;
};

} // namespace GameEngine::PhysicsECS
