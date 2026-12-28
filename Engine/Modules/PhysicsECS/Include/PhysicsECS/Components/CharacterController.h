#pragma once

#include "PhysicsECS/Components/PhysicsWritebackRecord.h"

#include "Components/StandsOn.h"
#include "ECS/RequiredComponents.h"
#include "Physics/PhysicsTypes.h"
#include "Types/Types.h"

namespace GameEngine::Components
{
// Capsule motor for a character. The capsule lives on this component — do not
// pair it with PhysicsBody (the systems refuse that combination).
//
// Motor selects the backend object: Kinematic depenetrates and slides;
// Dynamic is a rigid body with mass that other bodies can push.
struct CharacterController
{
    Physics::CharacterMotor motor = Physics::CharacterMotor::Kinematic;

    // Capsule: total height including hemispherical caps. Must be > 2 * radius.
    float32 radius = 0.4f;
    float32 height = 1.8f;

    float32 maxSlopeAngleDegrees = 45.0f;
    float32 maxStepHeight = 0.4f;
    float32 skinWidth = 0.02f;

    // Used by Dynamic motor. Kinematic still stores them for a mode switch.
    float32 mass = 80.0f;
    float32 gravityScale = 1.0f;

    // Gameplay wish, relative to the ground: XZ replaced every tick; Y > 0 is consumed as a jump.
    // Used as Speed for Graph params, and as motor velocity while no animation
    // displacement is pending.
    float32 desiredVelocityX = 0.0f;
    float32 desiredVelocityY = 0.0f;
    float32 desiredVelocityZ = 0.0f;

    // Runtime (physics world). Not serialized.
    Physics::CharacterHandle character{};
    bool initialized = false;
    Physics::CharacterMotor createdMotor = Physics::CharacterMotor::Kinematic;
    bool grounded = false;
    float32 groundNormalX = 0.0f;
    float32 groundNormalY = 1.0f;
    float32 groundNormalZ = 0.0f;
    bool refusedBecausePhysicsBody = false;

    // Pending animation root motion: the sum of the frames since the last step, already scaled by the entity's
    // world scale and rotated by the character's facing in each frame, and the gameplay seconds of the same frames.
    // The steps of a frame move the character at XZ velocity = displacement / seconds, and the last of them clears it.
    float32 animationDisplacementX = 0.0f;
    float32 animationDisplacementY = 0.0f;
    float32 animationDisplacementZ = 0.0f;
    float32 animationDisplacementSeconds = 0.0f;
    bool hasAnimationDisplacement = false;
    // The pending turn about up, in radians, on the character's right side, and the gameplay seconds of the frames that
    // gave it. A step of dt turns the character by turn * dt / seconds, or by all of it when seconds <= dt, and keeps
    // the rest of both. It turns after the step keeps the pose that the writeback blends from.
    float32 animationTurn = 0.0f;
    float32 animationTurnSeconds = 0.0f;

    // The character's pose before the last step, which PhysicsStepSystem stores. The writeback
    // blends from it to the current pose by the clock's alpha. Runtime, not serialized.
    Physics::Transform PreviousPhysicsTransform{};
    bool HasPreviousPhysicsTransform = false;

    // What CharacterControllerWritebackSystem last wrote, so a character whose pose has not changed
    // is skipped. Runtime, not serialized.
    PhysicsWritebackRecord WritebackRecord{};
};

inline void ClearAnimationDisplacement(CharacterController& c)
{
    c.animationDisplacementX = 0.0f;
    c.animationDisplacementY = 0.0f;
    c.animationDisplacementZ = 0.0f;
    c.animationDisplacementSeconds = 0.0f;
    c.hasAnimationDisplacement = false;
}

inline void ClearCharacterControllerRuntimeState(CharacterController& c)
{
    c.character = {};
    c.initialized = false;
    c.grounded = false;
    c.groundNormalX = 0.0f;
    c.groundNormalY = 1.0f;
    c.groundNormalZ = 0.0f;
    c.refusedBecausePhysicsBody = false;
    ClearAnimationDisplacement(c);
    c.animationTurn = 0.0f;
    c.animationTurnSeconds = 0.0f;
    c.HasPreviousPhysicsTransform = false;
    c.WritebackRecord = {};
}

} // namespace GameEngine::Components

// A character holds its StandsOn from creation, so the physics step writes the ground in place.
template <>
struct GameEngine::ECS::Detail::RequiredComponents<GameEngine::Components::CharacterController>
{
    using type = TypeList<GameEngine::Components::StandsOn>;
};
