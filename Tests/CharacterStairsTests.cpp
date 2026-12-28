#include <gtest/gtest.h>

#include "CharacterTestWorld.h"
#include "Mathematics/Angle.h"
#include "Physics/PhysicsWorld.h"

#include <algorithm>
#include <cmath>

using namespace GameEngine;
using namespace GameEngine::Physics;
using Mathematics::ToRadians;
using TestUtils::SmallDeterministicSettings;
using TestUtils::StandingCapsule;
using TestUtils::StepWalking;

namespace
{
constexpr double kFirstStairX = 2.0; // m, the character starts at 0
constexpr int kStairCount = 10;
constexpr float32 kHalfWidth = 20.0f; // m, of all ground
const Vector3 kWalk(3.5f, 0.0f, 0.0f); // m/s

void AddStaticBox(PhysicsWorld& world, const WorldPosition& centre, const Vector3& halfExtents,
                  const Quaternion& rotation = Quaternion{})
{
    BoxShapeDef box{};
    box.halfExtents = halfExtents;
    BodySettings body{};
    body.shape = world.CreateShape(box);
    body.motionType = MotionType::Static;
    body.layer = Layers::Static;
    body.position = centre;
    body.rotation = rotation;
    ASSERT_TRUE(world.CreateBody(body).IsValid());
}

void AddGround(PhysicsWorld& world)
{
    AddStaticBox(world, WorldPosition{0.0, -0.5, 0.0}, Vector3(60.0f, 0.5f, kHalfWidth));
}

// Level ground whose front face is at `x`, and whose top is at `height`.
void AddLanding(PhysicsWorld& world, double x, double height)
{
    AddStaticBox(world, WorldPosition{x + 20.0, height - 2.0, 0.0}, Vector3(20.0f, 2.0f, kHalfWidth));
}

// A slab whose upper face rises from (x, y) toward +X.
void AddSlope(PhysicsWorld& world, double x, double y, float32 degrees, double length)
{
    const double radians = ToRadians(degrees);
    const WorldPosition centre{x + 0.5 * length * std::cos(radians) + std::sin(radians),
                               y + 0.5 * length * std::sin(radians) - std::cos(radians), 0.0};
    AddStaticBox(world, centre, Vector3(static_cast<float32>(0.5 * length), 1.0f, kHalfWidth),
                 Quaternion::FromAxisAngle(Vector3(0.0f, 0.0f, 1.0f), ToRadians(degrees)));
}

// The character walks until its X is past `end`, at the height `top`. No step takes it farther than it asks for.
void ExpectWalksUp(PhysicsWorld& world, CharacterMotor motor, int stepsPerSecond, double end, double top,
                   const Vector3& walk = kWalk)
{
    // The contact with an edge pushes the character a few millimeters to the side.
    constexpr double kPushOfEdge = 0.01; // m
    // The slowest one is the dynamic motor on the highest stairs, with a quarter of its speed.
    constexpr float32 kLeastPace = 0.2f;
    const float32 stepSeconds = 1.0f / static_cast<float32>(stepsPerSecond);
    const CharacterHandle character = world.CreateCharacter(StandingCapsule(Vector3(0.0f, 0.02f, 0.0f), motor));
    const int mostSteps = static_cast<int>(end / (kLeastPace * walk.x * stepSeconds));
    double longestWay = 0.0;
    WorldPosition place = world.GetCharacterTransform(character).position;
    for (int i = 0; i < mostSteps && place.X < end; ++i)
    {
        const Vector3 velocity = world.GetCharacterLinearVelocity(character);
        world.SetCharacterLinearVelocity(character, Vector3(walk.x, velocity.y, walk.z));
        world.Step(stepSeconds, 1);
        const WorldPosition next = world.GetCharacterTransform(character).position;
        longestWay = std::max(longestWay, std::hypot(next.X - place.X, next.Z - place.Z));
        place = next;
    }
    EXPECT_GE(place.X, end);
    EXPECT_LT(longestWay, walk.Length() * stepSeconds + kPushOfEdge);
    // The dynamic motor leaves the last stair with a speed up, and lands on the top.
    StepWalking(world, character, 0.0f, 1.0f);
    EXPECT_NEAR(world.GetCharacterTransform(character).position.Y, top, 0.03);
}

void AddFlight(PhysicsWorld& world, double rise, double depth)
{
    AddGround(world);
    for (int stair = 0; stair < kStairCount; ++stair)
        AddLanding(world, kFirstStairX + depth * stair, rise * (stair + 1));
}

template <typename Check>
void ForEachMotorAndStepRate(const Check& check)
{
    for (const CharacterMotor motor : {CharacterMotor::Kinematic, CharacterMotor::Dynamic})
    {
        for (const int stepsPerSecond : {30, 60, 120})
        {
            SCOPED_TRACE(testing::Message() << (motor == CharacterMotor::Kinematic ? "kinematic, " : "dynamic, ")
                                            << stepsPerSecond << " steps in a second");
            check(motor, stepsPerSecond);
        }
    }
}
} // namespace

TEST(CharacterStairs, WalksUpAFlightAtTheSpeedThatItAsksFor)
{
    struct Flight
    {
        double Rise;
        double Depth;
    };
    for (const Flight& flight : {Flight{0.18, 0.28}, Flight{0.19, 0.4}, Flight{0.2, 0.4}, Flight{0.3, 0.3}})
    {
        SCOPED_TRACE(testing::Message() << "stairs of " << flight.Rise << " by " << flight.Depth << " m");
        ForEachMotorAndStepRate(
            [&](CharacterMotor motor, int stepsPerSecond)
            {
                PhysicsWorld world(SmallDeterministicSettings(), nullptr);
                AddFlight(world, flight.Rise, flight.Depth);
                const double end = kFirstStairX + flight.Depth * kStairCount + 0.5;
                ExpectWalksUp(world, motor, stepsPerSecond, end, flight.Rise * kStairCount);
            });
    }
}

// In one step the character wants to go farther than a stair is deep, so its way ends at the edge of the next stair.
TEST(CharacterStairs, RunsUpAFlightWithAWayOfOneStairInEachStep)
{
    constexpr float32 kRunSpeed = 9.0f; // m/s
    constexpr double kRise = 0.18;      // m
    constexpr double kDepth = 0.28;     // m
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    AddFlight(world, kRise, kDepth);
    ExpectWalksUp(world, CharacterMotor::Kinematic, 30, kFirstStairX + kDepth * kStairCount + 0.5, kRise * kStairCount,
                  Vector3(kRunSpeed, 0.0f, 0.0f));
}

TEST(CharacterStairs, WalksUpAFlightAtASlant)
{
    constexpr double kRise = 0.18;  // m
    constexpr double kDepth = 0.28; // m
    const float32 slant = ToRadians(60.0f);
    for (const int stepsPerSecond : {30, 60, 120})
    {
        SCOPED_TRACE(testing::Message() << stepsPerSecond << " steps in a second");
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        AddFlight(world, kRise, kDepth);
        ExpectWalksUp(world, CharacterMotor::Kinematic, stepsPerSecond, kFirstStairX + kDepth * kStairCount + 0.5,
                      kRise * kStairCount, kWalk.x * Vector3(std::cos(slant), 0.0f, std::sin(slant)));
    }
}

TEST(CharacterStairs, WalksUpSlopesWithALipBetweenThem)
{
    constexpr float32 kDegrees = 17.0f;
    constexpr double kLip = 0.06;   // m
    constexpr double kLength = 1.5; // m, of one slope
    ForEachMotorAndStepRate(
        [&](CharacterMotor motor, int stepsPerSecond)
        {
            PhysicsWorld world(SmallDeterministicSettings(), nullptr);
            AddGround(world);
            double x = kFirstStairX;
            double y = 0.0;
            for (int slope = 0; slope < kStairCount; ++slope)
            {
                y += kLip;
                AddSlope(world, x, y, kDegrees, kLength);
                x += kLength * std::cos(ToRadians(kDegrees));
                y += kLength * std::sin(ToRadians(kDegrees));
            }
            AddLanding(world, x, y);
            ExpectWalksUp(world, motor, stepsPerSecond, x + 0.5, y);
        });
}

TEST(CharacterStairs, WalksUpARampJustBelowItsSlopeLimit)
{
    constexpr float32 kDegrees = 43.0f; // the limit is 45
    constexpr double kHeight = 1.6;     // m
    ForEachMotorAndStepRate(
        [&](CharacterMotor motor, int stepsPerSecond)
        {
            PhysicsWorld world(SmallDeterministicSettings(), nullptr);
            AddGround(world);
            AddSlope(world, kFirstStairX, 0.0, kDegrees, kHeight / std::sin(ToRadians(kDegrees)));
            const double top = kFirstStairX + kHeight / std::tan(ToRadians(kDegrees));
            AddLanding(world, top, kHeight);
            ExpectWalksUp(world, motor, stepsPerSecond, top + 0.5, kHeight);
        });
}
