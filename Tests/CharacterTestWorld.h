#pragma once

#include "PhysicsTestWorld.h"

#include "Mathematics/Angle.h"
#include "Physics/PhysicsWorld.h"

#include <cmath>

// The capsule, the slope and the steps that the character suites share.
namespace GameEngine::TestUtils
{
inline Physics::CharacterSettings StandingCapsule(const Physics::Vector3& position,
                                                  Physics::CharacterMotor motor = Physics::CharacterMotor::Kinematic)
{
    Physics::CharacterSettings s{};
    s.motor = motor;
    s.position = Physics::WorldPosition::FromVector3(position);
    s.radius = 0.4f;
    s.height = 1.8f;
    s.maxSlopeAngleDegrees = 45.0f;
    s.maxStepHeight = 0.4f;
    s.layer = (motor == Physics::CharacterMotor::Dynamic) ? Physics::Layers::Dynamic : Physics::Layers::Kinematic;
    return s;
}

// A plane through the origin that rises toward +X at the given angle.
inline Physics::BodyHandle AddSlopePlane(Physics::PhysicsWorld& world, float32 degrees)
{
    const float32 radians = Mathematics::ToRadians(degrees);
    Physics::PlaneShapeDef plane{};
    plane.normal = Physics::Vector3(-std::sin(radians), std::cos(radians), 0.0f);
    plane.halfExtent = 2000.0f;
    Physics::BodySettings ground{};
    ground.shape = world.CreateShape(plane);
    ground.motionType = Physics::MotionType::Static;
    ground.layer = Physics::Layers::Static;
    return world.CreateBody(ground);
}

// Sets the horizontal velocity and keeps the vertical velocity, as the character controller system does.
inline void StepWalking(Physics::PhysicsWorld& world, Physics::CharacterHandle character, float32 velocityX, float32 seconds)
{
    constexpr float32 dt = 1.0f / 60.0f;
    const int steps = static_cast<int>(seconds / dt);
    for (int i = 0; i < steps; ++i)
    {
        Physics::Vector3 v = world.GetCharacterLinearVelocity(character);
        v.x = velocityX;
        v.z = 0.0f;
        world.SetCharacterLinearVelocity(character, v);
        world.Step(dt, 1);
    }
}
} // namespace GameEngine::TestUtils
