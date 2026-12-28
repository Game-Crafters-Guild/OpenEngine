#include "PhysicsTestWorld.h"

#include "Components/Hierarchy.h"
#include "Components/StandsOn.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SimulationClock.h"
#include "ECS/SystemScheduling.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "Mathematics/Angle.h"
#include "Physics/PhysicsWorld.h"
#include "PhysicsECS/Components/BoxColliderShape.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "PhysicsECS/PhysicsScriptApi.h"
#include "PhysicsECS/Systems/PhysicsWorldHooks.h"
#include "PhysicsECS/Systems/RegisterPhysicsSystems.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <string>
#include <utility>

namespace GameEngine
{
namespace
{

using Components::CharacterController;
using Components::PhysicsBody;
using Components::StandsOn;
using Components::Transform;
using Mathematics::Quaternion;
using Mathematics::Vector3;
using Mathematics::WorldPosition;
using Physics::CharacterMotor;
using Physics::MotionType;

constexpr int kStepsPerSecond = 60;
constexpr float32 kStepSeconds = 1.0f / static_cast<float32>(kStepsPerSecond);
constexpr float32 kGroundHalfHeight = 0.2f;
// Where the feet of a character that stands are, with the skin of the motor.
constexpr float64 kFeet = kGroundHalfHeight + 0.02;
constexpr float64 kDropHeight = 0.5;

struct MovingGroundCase
{
    CharacterMotor Motor = CharacterMotor::Kinematic;
    /// At 60, a script moves the ground in the step, before the physics. At another rate a script moves it once before
    /// the frame, as OnUpdate does, and the physics spreads the way over the steps of the frame.
    int FramesPerSecond = kStepsPerSecond;
};

/// A character on a flat box that the game moves through its Transform.
class CharacterOnMovingGroundTest : public ::testing::TestWithParam<MovingGroundCase>
{
protected:
    void SetUp() override
    {
        PhysicsECS::RegisterPhysicsWorldHooks(m_World);
        ECS::SystemScheduleBuilder builder;
        Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
        builder.Add<TestUtils::StepScript>("StepScript", ECS::SystemPhase::Early, 0, {"TransformHierarchy"},
                                           [this]
                                           {
                                               if (MovesGroundInStep())
                                                   MoveGround(kStepSeconds);
                                           });
        PhysicsECS::AddPhysicsSystemsToSchedule(builder);
        builder.BuildAndRegisterWithWaves(m_Manager);

        m_Ground = AddBox({}, MotionType::Kinematic, Vector3(6.0f, kGroundHalfHeight, 6.0f));
    }

    ECS::EntityHandle AddEntity(const WorldPosition& at)
    {
        const ECS::EntityHandle entity = m_World.CreateEntity();
        Transform transform{};
        transform.Position = at;
        m_World.AddComponentImmediate(entity, transform);
        m_World.AddComponentImmediate(entity, Components::WorldTransform{});
        return entity;
    }

    ECS::EntityHandle AddBox(const WorldPosition& at, MotionType motionType, const Vector3& halfExtents,
                             float32 friction = 0.5f)
    {
        PhysicsBody body{};
        body.motionType = motionType;
        body.mass = 200.0f;
        body.material.friction = friction;
        const ECS::EntityHandle box = AddEntity(at);
        m_World.AddComponentImmediate(box, body);
        m_World.AddComponentImmediate(box, Components::PhysicsCollider{});
        m_World.AddComponentImmediate(box, Components::BoxColliderShape{halfExtents.x, halfExtents.y, halfExtents.z});
        return box;
    }

    /// Puts the character on the ground, and waits until it stands.
    void AddRider(const WorldPosition& at, float32 maxStepHeight = CharacterController{}.maxStepHeight)
    {
        CharacterController controller{};
        controller.motor = GetParam().Motor;
        controller.maxStepHeight = maxStepHeight;
        m_Rider = AddEntity(at);
        m_World.AddComponentImmediate(m_Rider, controller);
        Run(1.0);
        ASSERT_TRUE(PhysicsECS::Script::IsGrounded(m_World, m_Rider));
    }

    void Run(float64 seconds)
    {
        for (int frame = 0; frame < static_cast<int>(std::lround(seconds / GetFrameSeconds())); ++frame)
            RunFrame(GetFrameSeconds());
    }

    void RunFrame(float64 seconds)
    {
        if (!MovesGroundInStep())
            MoveGround(seconds);
        TestUtils::RunScheduledFrame(m_World, m_Manager, static_cast<float32>(seconds));
        m_OnFrame();
    }

    static float64 GetStepsInFrame() { return static_cast<float64>(kStepsPerSecond) / GetParam().FramesPerSecond; }
    static float64 GetFrameSeconds() { return GetStepsInFrame() * static_cast<float64>(kStepSeconds); }

    /// Lets the character fall, and stops after the frame in which it lands.
    void DropRider()
    {
        const WorldPosition place = PlaceInWorld();
        ASSERT_TRUE(PhysicsECS::Script::SetCharacterPosition(m_World, m_Rider,
                                                             WorldPosition{place.X, place.Y + kDropHeight, place.Z}));
        ASSERT_FALSE(PhysicsECS::Script::IsGrounded(m_World, m_Rider));
        m_FramesToLand = 0;
        for (; m_FramesToLand < 60 && !PhysicsECS::Script::IsGrounded(m_World, m_Rider); ++m_FramesToLand)
            RunFrame(GetFrameSeconds());
        ASSERT_TRUE(PhysicsECS::Script::IsGrounded(m_World, m_Rider));
    }

    /// Starts to move the ground. `place` gets the seconds since this call.
    void StartGround(std::function<Transform(float64 seconds)> place)
    {
        m_GroundSeconds = 0.0;
        m_PlaceOfGround = std::move(place);
    }

    /// The place of the character in the space of the ground.
    WorldPosition PlaceOnGround() const
    {
        const Physics::PhysicsWorld& physics = PhysicsECS::PhysicsWorldService::Get();
        const Physics::Transform ground = physics.GetBodyTransform(m_World.GetComponent<PhysicsBody>(m_Ground)->body);
        const Physics::Transform rider =
            physics.GetCharacterTransform(m_World.GetComponent<CharacterController>(m_Rider)->character);
        const Mathematics::Vector3F64 offset = rider.position.ExactOffsetFrom(ground.position);
        const Vector3 onGround = ground.rotation.Conjugated().Rotate(
            Vector3(static_cast<float32>(offset.X), static_cast<float32>(offset.Y), static_cast<float32>(offset.Z)));
        return WorldPosition::FromVector3(onGround);
    }

    WorldPosition PlaceInWorld() const
    {
        const auto character = m_World.GetComponent<CharacterController>(m_Rider)->character;
        return PhysicsECS::PhysicsWorldService::Get().GetCharacterTransform(character).position;
    }

    /// Goes up with each write of the character's StandsOn.
    uint64 StandsOnVersion() const
    {
        return m_World.GetEntityColumnVersion(m_Rider, ECS::GetComponentTypeId<StandsOn>());
    }

    static float64 HorizontalDistance(const WorldPosition& a, const WorldPosition& b)
    {
        return std::hypot(a.X - b.X, a.Z - b.Z);
    }

    TestUtils::ScopedPhysicsWorldService m_Service{TestUtils::SmallDeterministicSettings()};
    ECS::World m_World;
    ECS::EntityHandle m_Ground;
    ECS::EntityHandle m_Rider;
    std::function<void()> m_OnFrame = [] {};
    int m_FramesToLand = 0;

private:
    static bool MovesGroundInStep() { return GetParam().FramesPerSecond == kStepsPerSecond; }

    void MoveGround(float64 seconds)
    {
        if (!m_PlaceOfGround)
            return;
        m_GroundSeconds += seconds;
        *m_World.GetComponentForWrite<Transform>(m_Ground) = m_PlaceOfGround(m_GroundSeconds);
    }

    ECS::SystemManager m_Manager;
    std::function<Transform(float64)> m_PlaceOfGround;
    float64 m_GroundSeconds = 0.0;
};

Transform PlaceAt(const WorldPosition& position, float32 yawDegrees = 0.0f)
{
    return Transform::FromTRS(position,
                              Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), Mathematics::ToRadians(yawDegrees)),
                              Vector3(1.0f, 1.0f, 1.0f));
}

constexpr float64 kFerrySpeed = 3.0;
Transform FerryAt(float64 seconds) { return PlaceAt({kFerrySpeed * seconds, 0.0, 0.0}); }

/// 10 m/s in a curve, half a radian in a second.
Transform TruckAt(float64 seconds)
{
    constexpr float64 kRadius = 20.0;
    const float32 yaw = 0.5f * static_cast<float32>(seconds);
    return Transform::FromTRS({kRadius * (1.0 - std::cos(yaw)), 0.0, kRadius * std::sin(yaw)},
                              Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), yaw), Vector3(1.0f, 1.0f, 1.0f));
}

constexpr float64 kLiftSpeed = 5.0;
constexpr float64 kCharacterHeight = 1.8;

// No place is right for the character while the lift is up. It must not go through the ceiling, and it must stand on the
// lift again when the lift is down.
TEST_P(CharacterOnMovingGroundTest, ACharacterBetweenALiftAndALowCeilingStandsOnTheLiftAgain)
{
    static constexpr float64 kRise = 2.0;
    constexpr float64 kCeiling = kGroundHalfHeight + kRise + kCharacterHeight - 1.0;
    constexpr float32 kCeilingHalfHeight = 0.5f;
    (void)AddBox({0.0, kCeiling + kCeilingHalfHeight, 0.0}, MotionType::Static, Vector3(6.0f, kCeilingHalfHeight, 6.0f));
    ASSERT_NO_FATAL_FAILURE(AddRider({1.0, kFeet, 0.0}));
    const WorldPosition start = PlaceOnGround();
    float64 highest = 0.0;
    float64 farthest = 0.0;
    m_OnFrame = [&]
    {
        highest = std::max(highest, PlaceInWorld().Y);
        farthest = std::max(farthest, HorizontalDistance(PlaceOnGround(), start));
    };
    StartGround([](float64 seconds) { return PlaceAt({0.0, std::min(seconds * kLiftSpeed, kRise), 0.0}); });
    Run(2.0);
    RecordProperty("HeightOnTheLiftThatIsUp", std::to_string(PlaceOnGround().Y));
    StartGround([](float64 seconds) { return PlaceAt({0.0, std::max(kRise - seconds, 0.0), 0.0}); });
    Run(4.0);
    RecordProperty("HighestInTheWorld", std::to_string(highest));
    RecordProperty("FarthestToTheSide", std::to_string(farthest));
    RecordProperty("HeightOnTheLiftThatIsDown", std::to_string(PlaceOnGround().Y));
    EXPECT_LT(highest, kCeiling) << "it went through the ceiling";
    EXPECT_NEAR(PlaceOnGround().Y, start.Y, 0.03) << "it does not stand on the lift";
    EXPECT_TRUE(PhysicsECS::Script::IsGrounded(m_World, m_Rider));
}

// A long deck that goes along its own slope, as a wagon on a track that climbs. At a fixed place its surface stays at
// its height, so there is always room for the character, and the deck goes on under it.
struct ClimbingDeck
{
    static constexpr float32 kDegrees = 10.0f;
    // It is far over the other ground of the test.
    static constexpr float64 kHeight = 50.0;

    float64 Speed; // m/s, along the slope

    Transform operator()(float64 seconds) const
    {
        const float64 way = Speed * seconds;
        const float32 slope = Mathematics::ToRadians(kDegrees);
        return Transform::FromTRS({way * std::cos(slope), kHeight + way * std::sin(slope), 0.0},
                                  Quaternion::FromAxisAngle(Vector3(0.0f, 0.0f, 1.0f), slope), Vector3(1.0f, 1.0f, 1.0f));
    }
};
TEST_P(CharacterOnMovingGroundTest, ACharacterStopsAtACeilingWhileItsDeckClimbsOn)
{
    constexpr ClimbingDeck kDeck{10.0};
    constexpr float32 kCeilingHalfHeight = 0.15f;
    constexpr float64 kRoom = 0.5; // over the head at the start
    m_Ground = AddBox({0.0, kDeck.kHeight, 0.0}, MotionType::Kinematic, Vector3(60.0f, kGroundHalfHeight, 4.0f));
    *m_World.GetComponentForWrite<Transform>(m_Ground) = kDeck(0.0);
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kDeck.kHeight + kFeet + 0.02, 0.0}));
    const float64 ceiling = PlaceInWorld().Y + kCharacterHeight + kRoom;
    (void)AddBox({0.0, ceiling + kCeilingHalfHeight, 0.0}, MotionType::Static, Vector3(60.0f, kCeilingHalfHeight, 4.0f));
    float64 highestHead = 0.0;
    m_OnFrame = [&] { highestHead = std::max(highestHead, PlaceInWorld().Y + kCharacterHeight); };
    StartGround(kDeck);
    Run(2.0);
    RecordProperty("HeadInTheCeiling", std::to_string(highestHead - ceiling));
    EXPECT_GT(highestHead, ceiling - 0.05) << "it does not come to the ceiling";
    EXPECT_LT(highestHead, ceiling + 0.02) << "the deck pushes it into the ceiling";
    EXPECT_TRUE(PhysicsECS::Script::IsGrounded(m_World, m_Rider));
}

// Without a step height nothing takes the character down to the deck again when it was lifted.
TEST_P(CharacterOnMovingGroundTest, ACharacterStaysOnItsClimbingDeckAtAWall)
{
    constexpr ClimbingDeck kDeck{10.0};
    constexpr float64 kWallFace = 1.0;
    m_Ground = AddBox({0.0, kDeck.kHeight, 0.0}, MotionType::Kinematic, Vector3(60.0f, kGroundHalfHeight, 4.0f));
    *m_World.GetComponentForWrite<Transform>(m_Ground) = kDeck(0.0);
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kDeck.kHeight + kFeet + 0.02, 0.0}, /*maxStepHeight=*/0.0f));
    (void)AddBox({kWallFace + 0.5, kDeck.kHeight, 0.0}, MotionType::Static, Vector3(0.5f, 20.0f, 4.0f));
    const float64 start = PlaceOnGround().Y;
    StartGround(kDeck);
    Run(0.5);
    float64 farthest = 0.0;
    float64 deepest = 0.0;
    m_OnFrame = [&]
    {
        deepest = std::max(deepest, PlaceInWorld().X + CharacterController{}.radius - kWallFace);
        farthest = std::max(farthest, std::abs(PlaceOnGround().Y - start));
    };
    Run(1.5);
    RecordProperty("FarthestFromTheDeck", std::to_string(farthest));
    RecordProperty("DeepestInTheWall", std::to_string(deepest));
    EXPECT_LT(farthest, 0.02) << "it goes up and down over the deck";
    EXPECT_LT(deepest, 0.02) << "the deck drives it into the wall";
    EXPECT_NEAR(PlaceInWorld().X, kWallFace - 0.4, 0.05);
    const Vector3 ofDeck =
        PhysicsECS::PhysicsWorldService::Get().GetLinearVelocity(m_World.GetComponent<PhysicsBody>(m_Ground)->body);
    EXPECT_GT(ofDeck.x, 5.0f);
    EXPECT_NEAR(PhysicsECS::Script::GetGroundVelocity(m_World, m_Rider).x, ofDeck.x, 0.05f) << "the deck goes on";
}

// The wall takes only the part of the deck's speed that goes into it.
TEST_P(CharacterOnMovingGroundTest, ACharacterRidesAlongAWallAndOutOfACorner)
{
    constexpr float64 kSpeed = 5.0; // m/s, along X and along Z
    constexpr float64 kWallFaceX = 1.0;
    constexpr float64 kWallFaceZ = 8.0;
    constexpr float64 kRadius = 0.4;
    constexpr float64 kHeight = 50.0; // far over the other ground of the test
    m_Ground = AddBox({0.0, kHeight, 0.0}, MotionType::Kinematic, Vector3(30.0f, kGroundHalfHeight, 30.0f));
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kHeight + kFeet, 0.0}));
    (void)AddBox({kWallFaceX + 0.5, kHeight, 0.0}, MotionType::Static, Vector3(0.5f, 10.0f, 30.0f));
    (void)AddBox({0.0, kHeight, kWallFaceZ + 0.5}, MotionType::Static, Vector3(30.0f, 10.0f, 0.5f));
    const auto goAcross = [](float64 way) { return PlaceAt({way, kHeight, way}); };

    const WorldPosition start = PlaceOnGround();
    StartGround([&](float64 seconds) { return goAcross(kSpeed * seconds); });
    Run(1.0);
    EXPECT_NEAR(PlaceInWorld().X, kWallFaceX - kRadius, 0.03);
    EXPECT_NEAR(PlaceOnGround().Z, start.Z, 0.03) << "it does not ride along the wall";
    Run(1.0);
    EXPECT_NEAR(PlaceInWorld().X, kWallFaceX - kRadius, 0.03);
    EXPECT_NEAR(PlaceInWorld().Z, kWallFaceZ - kRadius, 0.03);

    const WorldPosition corner = PlaceOnGround();
    StartGround([&](float64 seconds) { return goAcross(kSpeed * (2.0 - seconds)); });
    Run(1.0);
    EXPECT_LT(HorizontalDistance(PlaceOnGround(), corner), 0.03) << "it does not ride out of the corner";
}

// The lift stops inside a step, as each lift does that goes to a place and not for a time.
constexpr float64 kLiftSeconds = 2.0 + 0.4 * kStepSeconds;

// A ship that goes in one direction and turns, as one that drifts.
constexpr float32 kDegreesPerSecond = 30.0f;
Transform TurningShipAt(float64 seconds)
{
    return PlaceAt({kFerrySpeed * seconds, 0.0, 0.0}, kDegreesPerSecond * static_cast<float32>(seconds));
}

TEST_P(CharacterOnMovingGroundTest, ACharacterStaysAtItsPlaceOnAFerry)
{
    ASSERT_NO_FATAL_FAILURE(AddRider({1.0, kFeet, 2.0}));
    const WorldPosition start = PlaceOnGround();
    StartGround(&FerryAt);
    float64 most = 0.0;
    m_OnFrame = [&] { most = std::max(most, HorizontalDistance(PlaceOnGround(), start)); };
    Run(10.0);
    EXPECT_LT(most, 0.01);
    EXPECT_TRUE(PhysicsECS::Script::IsGrounded(m_World, m_Rider));
}

// The height of the ground decides how the rounding of a float puts the character on it.
TEST_P(CharacterOnMovingGroundTest, ACharacterStaysAtItsPlaceOnGroundOfAnyHeightOverAFloor)
{
    (void)AddBox({0.0, -0.5, 0.0}, MotionType::Static, Vector3(50.0f, 0.5f, 50.0f));
    for (const float64 top : {0.05, 0.1, 0.2, 0.3, 0.38, 0.45, 0.6})
    {
        const float64 height = top - kGroundHalfHeight;
        StartGround([height](float64) { return PlaceAt({0.0, height, 0.0}); });
        Run(0.2);
        ASSERT_NO_FATAL_FAILURE(AddRider({1.0, height + kFeet, 0.0}));
        const WorldPosition start = PlaceOnGround();
        StartGround([height](float64 seconds) { return PlaceAt({kFerrySpeed * seconds, height, 0.0}); });
        Run(2.0);
        EXPECT_LT(HorizontalDistance(PlaceOnGround(), start), 0.02) << "the top is at " << top << " m";
        EXPECT_EQ(m_World.GetComponent<StandsOn>(m_Rider)->Ground, m_Ground) << "the top is at " << top << " m";
        m_World.DestroyEntityImmediate(m_Rider);
    }
}

// In the jump, the floor and the ferry are both in the reach of the character's feet.
TEST_P(CharacterOnMovingGroundTest, AJumpOnALowFerryOverAFloorLandsWhereItStarted)
{
    (void)AddBox({0.0, -0.5, 0.0}, MotionType::Static, Vector3(50.0f, 0.5f, 50.0f));
    ASSERT_NO_FATAL_FAILURE(AddRider({1.0, kFeet, 0.0}));
    StartGround(&FerryAt);
    Run(0.5);
    const WorldPosition start = PlaceOnGround();
    PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, Vector3(0.0f, 4.0f, 0.0f));
    Run(1.5);
    EXPECT_TRUE(PhysicsECS::Script::IsGrounded(m_World, m_Rider));
    EXPECT_LT(HorizontalDistance(PlaceOnGround(), start), 0.05);
}

TEST_P(CharacterOnMovingGroundTest, ACharacterWalksOnAFerryAsOnFixedGround)
{
    ASSERT_NO_FATAL_FAILURE(AddRider({-1.0, kFeet, -3.0}));
    const auto walk = [this](float32 speedX, float32 speedZ)
    {
        const WorldPosition start = PlaceOnGround();
        PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, Vector3(speedX, 0.0f, speedZ));
        Run(4.0);
        PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, Vector3(0.0f, 0.0f, 0.0f));
        Run(0.1);
        return PlaceOnGround().ExactOffsetFrom(start);
    };
    const Mathematics::Vector3F64 onFixedGround = walk(0.5f, 1.5f);
    EXPECT_NEAR(onFixedGround.Z, 6.0, 0.25);
    (void)walk(-0.5f, -1.5f);
    StartGround(&FerryAt);
    Run(1.0);
    const Mathematics::Vector3F64 onTheFerry = walk(0.5f, 1.5f);
    EXPECT_NEAR(onTheFerry.X, onFixedGround.X, 0.02);
    EXPECT_NEAR(onTheFerry.Z, onFixedGround.Z, 0.02);
}

TEST_P(CharacterOnMovingGroundTest, ACharacterWalksOnARampThatMovesAsOnAFixedRamp)
{
    const auto rampAt = [](float64 seconds)
    {
        return Transform::FromTRS({kFerrySpeed * seconds, 0.0, 0.0},
                                  Quaternion::FromAxisAngle(Vector3(0.0f, 0.0f, 1.0f), Mathematics::ToRadians(15.0f)),
                                  Vector3(1.0f, 1.0f, 1.0f));
    };
    StartGround([rampAt](float64) { return rampAt(0.0); });
    ASSERT_NO_FATAL_FAILURE(AddRider({-1.0, kFeet, -3.0}));
    const auto walk = [this](float32 speedX, float32 speedZ)
    {
        const WorldPosition start = PlaceOnGround();
        PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, Vector3(speedX, 0.0f, speedZ));
        Run(2.0);
        PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, Vector3(0.0f, 0.0f, 0.0f));
        Run(0.2);
        return PlaceOnGround().ExactOffsetFrom(start);
    };
    const Mathematics::Vector3F64 onFixedRamp = walk(1.5f, 1.5f);
    EXPECT_NEAR(onFixedRamp.Z, 3.0, 0.15);
    (void)walk(-1.5f, -1.5f);
    StartGround(rampAt);
    Run(1.0);
    const Mathematics::Vector3F64 onMovingRamp = walk(1.5f, 1.5f);
    EXPECT_NEAR(onMovingRamp.X, onFixedRamp.X, 0.03);
    EXPECT_NEAR(onMovingRamp.Y, onFixedRamp.Y, 0.01);
    EXPECT_NEAR(onMovingRamp.Z, onFixedRamp.Z, 0.03);
}

TEST_P(CharacterOnMovingGroundTest, ACharacterStaysAtItsPlaceOnATurningShipAndTurnsWithIt)
{
    ASSERT_NO_FATAL_FAILURE(AddRider({4.0, kFeet, 0.0}));
    const WorldPosition start = PlaceOnGround();
    StartGround(&TurningShipAt);
    float64 most = 0.0;
    m_OnFrame = [&] { most = std::max(most, HorizontalDistance(PlaceOnGround(), start)); };
    Run(3.0);
    const Vector3 forward = m_World.GetComponent<Transform>(m_Rider)->GetRotation().Rotate(Vector3(0.0f, 0.0f, 1.0f));
    const Vector3 expected =
        m_World.GetComponent<Transform>(m_Ground)->GetRotation().Rotate(Vector3(0.0f, 0.0f, 1.0f));
    EXPECT_NEAR(forward.x, expected.x, 0.01f);
    EXPECT_NEAR(forward.z, expected.z, 0.01f);
    Run(9.0);
    // The friction of the dynamic motor moves it along a straight line in each step, so it goes outward a little.
    EXPECT_LT(most, GetParam().Motor == CharacterMotor::Dynamic ? 0.15 : 0.02) << "after one whole turn";
}

// In the air it keeps the speed that the ground gave it, so it comes down at the same place.
TEST_P(CharacterOnMovingGroundTest, AJumpOnAFerryLandsWhereItStarted)
{
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kFeet, 0.0}));
    StartGround(&FerryAt);
    Run(1.0);
    const WorldPosition start = PlaceOnGround();
    PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, Vector3(0.0f, 4.0f, 0.0f));
    float64 highest = 0.0;
    float64 most = 0.0;
    m_OnFrame = [&]
    {
        highest = std::max(highest, PlaceOnGround().Y - start.Y);
        most = std::max(most, HorizontalDistance(PlaceOnGround(), start));
    };
    Run(2.0);
    EXPECT_GT(highest, 0.5) << "it does not jump";
    EXPECT_TRUE(PhysicsECS::Script::IsGrounded(m_World, m_Rider));
    EXPECT_LT(most, 0.05);
}

// A character that leaves the ferry in a jump flies on with the speed of the ferry.
TEST_P(CharacterOnMovingGroundTest, AJumpOffAFerryKeepsTheSpeedOfTheFerry)
{
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kFeet, 5.0}));
    StartGround(&FerryAt);
    Run(1.0);
    const WorldPosition start = PlaceInWorld();
    PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, Vector3(0.0f, 4.0f, 4.0f));
    EXPECT_NEAR(PhysicsECS::Script::GetGroundVelocity(m_World, m_Rider).x, kFerrySpeed, 0.01);
    Run(0.6);
    EXPECT_FALSE(PhysicsECS::Script::IsGrounded(m_World, m_Rider));
    EXPECT_NEAR((PlaceInWorld().X - start.X) / 0.6, kFerrySpeed, 0.05);
    EXPECT_NEAR((PlaceInWorld().Z - start.Z) / 0.6, 4.0, 0.05);
    EXPECT_NEAR(PhysicsECS::Script::GetGroundVelocity(m_World, m_Rider).x, kFerrySpeed, 0.01) << "in the air";
}

TEST_P(CharacterOnMovingGroundTest, ACharacterStaysOnALiftThatStopsAtOnce)
{
    ASSERT_NO_FATAL_FAILURE(AddRider({1.0, kFeet, 0.0}));
    const WorldPosition start = PlaceOnGround();
    const uint64 written = StandsOnVersion();
    float64 highest = 0.0;
    float64 lowest = 0.0;
    m_OnFrame = [&]
    {
        highest = std::max(highest, PlaceOnGround().Y - start.Y);
        lowest = std::min(lowest, PlaceOnGround().Y - start.Y);
    };
    StartGround([](float64 seconds) { return PlaceAt({0.0, kLiftSpeed * std::min(seconds, kLiftSeconds), 0.0}); });
    Run(4.0);
    RecordProperty("HighestAboveTheLiftThatWentUp", std::to_string(highest));
    constexpr float64 mostAbove = 0.02;
    EXPECT_LT(highest, mostAbove) << "the lift that went up throws it";
    highest = 0.0;
    StartGround([](float64 seconds)
                { return PlaceAt({0.0, kLiftSpeed * (kLiftSeconds - std::min(seconds, kLiftSeconds)), 0.0}); });
    Run(4.0);
    RecordProperty("HighestAboveTheLiftThatWentDown", std::to_string(highest));
    RecordProperty("LowestInTheLift", std::to_string(lowest));
    EXPECT_LT(highest, mostAbove) << "the lift goes down without it";
    EXPECT_GT(lowest, -0.03);
    EXPECT_EQ(StandsOnVersion(), written) << "it left the lift for a moment";
}

// The ship goes up while the deck under the character goes down, and the other way.
TEST_P(CharacterOnMovingGroundTest, ACharacterStaysOnTheDeckOfAShipInWaves)
{
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kFeet, 4.0}));
    const WorldPosition start = PlaceOnGround();
    const uint64 written = StandsOnVersion();
    StartGround(
        [](float64 seconds)
        {
            constexpr float64 kHeave = 0.25; // m
            constexpr float32 kRollDegrees = 10.0f;
            const float64 wave = std::sin(2.0 * seconds);
            return Transform::FromTRS(
                WorldPosition{0.0, kHeave * wave, 0.0},
                Quaternion::FromAxisAngle(Vector3(1.0f, 0.0f, 0.0f),
                                          Mathematics::ToRadians(kRollDegrees * static_cast<float32>(wave))),
                Vector3(1.0f, 1.0f, 1.0f));
        });
    float64 most = 0.0;
    m_OnFrame = [&] { most = std::max(most, HorizontalDistance(PlaceOnGround(), start)); };
    Run(20.0);
    RecordProperty("MostFromItsPlace", std::to_string(most));
    EXPECT_EQ(StandsOnVersion(), written) << "it left the deck for a moment";
    EXPECT_LT(most, 0.15) << "an upright character on a deck of 10 degrees touches it 0.07 m from its middle";
}

// Far from the axis, the deck goes down with 1.6 m/s, and the ship goes ahead.
TEST_P(CharacterOnMovingGroundTest, ACharacterFarFromTheAxisOfARollingShipIsNotLeftBehind)
{
    constexpr float32 kHalfWidth = 12.0f;
    m_World.GetComponentForWrite<Components::BoxColliderShape>(m_Ground)->halfExtentsX = kHalfWidth;
    ASSERT_NO_FATAL_FAILURE(AddRider({10.0, kFeet, 0.0}));
    const WorldPosition start = PlaceOnGround();
    StartGround(
        [](float64 seconds)
        {
            constexpr float32 kRollDegrees = 6.0f;
            const float64 wave = std::sin(0.8 * seconds);
            return Transform::FromTRS(
                WorldPosition{0.0, wave, kFerrySpeed * seconds},
                Quaternion::FromAxisAngle(Vector3(0.0f, 0.0f, 1.0f),
                                          Mathematics::ToRadians(kRollDegrees * static_cast<float32>(wave))),
                Vector3(1.0f, 1.0f, 1.0f));
        });
    float64 most = 0.0;
    m_OnFrame = [&] { most = std::max(most, HorizontalDistance(PlaceOnGround(), start)); };
    Run(40.0);
    RecordProperty("MostFromItsPlace", std::to_string(most));
    EXPECT_LT(most, 0.15);
}

TEST_P(CharacterOnMovingGroundTest, AJumpIsAsHighOnALiftThatGoesUpAsOnFixedGround)
{
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kFeet, 0.0}));
    const auto jump = [this]
    {
        const float64 start = PlaceOnGround().Y;
        float64 highest = 0.0;
        m_OnFrame = [&] { highest = std::max(highest, PlaceOnGround().Y - start); };
        PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, Vector3(0.0f, 4.0f, 0.0f));
        Run(1.2);
        m_OnFrame = [] {};
        return highest;
    };
    const float64 onFixedGround = jump();
    EXPECT_GT(onFixedGround, 0.5);
    StartGround([](float64 seconds) { return PlaceAt({0.0, kLiftSpeed * seconds, 0.0}); });
    Run(0.5);
    EXPECT_NEAR(jump(), onFixedGround, 0.03);
}

// The ceiling ends the way up, and the character falls back at once.
TEST_P(CharacterOnMovingGroundTest, ACharacterFallsWhenItsHeadMeetsACeiling)
{
    constexpr float64 kRoom = 0.3;
    constexpr float32 kJumpSpeed = 6.0f;
    // The way up takes 0.05 s, and the fall over the same way 0.25 s. The rest is for a frame of 1/15 s at each end.
    constexpr float64 kLongestJump = 0.45;
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kFeet, 0.0}));
    (void)AddBox({0.0, kFeet + kCharacterHeight + kRoom + 0.5, 0.0}, MotionType::Static, Vector3(6.0f, 0.5f, 6.0f));
    Run(0.1);
    PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, Vector3(0.0f, kJumpSpeed, 0.0f));
    RunFrame(GetFrameSeconds());
    float64 seconds = GetFrameSeconds();
    for (; seconds < 2.0 && PlaceOnGround().Y > kFeet + 0.02; seconds += GetFrameSeconds())
        RunFrame(GetFrameSeconds());
    RecordProperty("SecondsInTheAir", std::to_string(seconds));
    EXPECT_LT(seconds, kLongestJump) << "it hangs at the ceiling";
}

// A cabin goes up with the character, so its ceiling takes only the speed of the jump.
TEST_P(CharacterOnMovingGroundTest, AJumpInTheCabinOfALiftKeepsTheSpeedOfTheLift)
{
    constexpr float64 kRoom = 0.3;
    const ECS::EntityHandle ceiling =
        AddBox({0.0, kFeet + kCharacterHeight + kRoom + 0.5, 0.0}, MotionType::Kinematic, Vector3(6.0f, 0.5f, 6.0f));
    m_World.AddComponentImmediate(ceiling, Components::Parent{m_Ground});
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kFeet, 0.0}));
    StartGround([](float64 seconds) { return PlaceAt({0.0, kLiftSpeed * seconds, 0.0}); });
    Run(0.5);
    const WorldPosition start = PlaceOnGround();
    float64 lowest = start.Y;
    m_OnFrame = [&] { lowest = std::min(lowest, PlaceOnGround().Y); };
    PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, Vector3(0.0f, 6.0f, 0.0f));
    Run(0.6);
    EXPECT_GT(lowest, start.Y - 0.03) << "the lift goes through it";
    EXPECT_NEAR(PlaceOnGround().Y, start.Y, 0.03);
    EXPECT_TRUE(PhysicsECS::Script::IsGrounded(m_World, m_Rider));
}

// A game asks for IsGrounded before each jump. The ground under a character that jumped is no ground until it lands.
TEST_P(CharacterOnMovingGroundTest, ACharacterThatJumpedIsOnGroundOnlyWhenItLands)
{
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kFeet, 0.0}));
    float64 highestOnGround = 0.0;
    float64 highest = 0.0;
    m_OnFrame = [&]
    {
        highest = std::max(highest, PlaceOnGround().Y - kFeet);
        if (PhysicsECS::Script::IsGrounded(m_World, m_Rider))
            highestOnGround = std::max(highestOnGround, PlaceOnGround().Y - kFeet);
    };
    PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, Vector3(0.0f, 4.0f, 0.0f));
    Run(1.2);
    RecordProperty("HighestPlaceOnGround", std::to_string(highestOnGround));
    EXPECT_GT(highest, 0.5);
    EXPECT_LT(highestOnGround, 0.05) << "it can jump again in the air";
    EXPECT_TRUE(PhysicsECS::Script::IsGrounded(m_World, m_Rider));
}

// A game that removes the ferry leaves the character in the air, as after a jump.
TEST_P(CharacterOnMovingGroundTest, ACharacterKeepsTheSpeedOfAFerryThatIsGone)
{
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kFeet, 0.0}));
    StartGround(&FerryAt);
    Run(1.0);
    const WorldPosition start = PlaceInWorld();
    StartGround({});
    m_World.DestroyEntity(m_Ground);
    Run(0.8);
    EXPECT_NEAR(PlaceInWorld().X - start.X, kFerrySpeed * 0.8, 0.05);
    EXPECT_LT(PlaceInWorld().Y, start.Y - 2.0);
}

// SetCharacterPosition takes the speed of the old ground away.
TEST_P(CharacterOnMovingGroundTest, ACharacterThatIsMovedOffAFerryFallsStraightDown)
{
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kFeet, 0.0}));
    StartGround(&FerryAt);
    Run(1.0);
    ASSERT_TRUE(PhysicsECS::Script::SetCharacterPosition(m_World, m_Rider, WorldPosition{0.0, 20.0, 50.0}));
    Run(1.0);
    EXPECT_NEAR(PlaceInWorld().X, 0.0, 0.01);
    EXPECT_LT(PlaceInWorld().Y, 17.0);
}

// A script that puts a ferry elsewhere does not throw the one who stands on it. He falls straight down, or he stands on
// another place of the ferry.
TEST_P(CharacterOnMovingGroundTest, ACharacterStaysWhereItIsWhenItsGroundIsPutElsewhere)
{
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kFeet, 0.0}));
    float64 ferryStart = 0.0;
    for (const float64 jump : {5.0, -5.0, 40.0})
    {
        SCOPED_TRACE(jump);
        StartGround(
            [jump, ferryStart](float64 seconds)
            {
                const float64 jumped = seconds > 1.01 ? jump : 0.0;
                return PlaceAt({ferryStart + kFerrySpeed * std::min(seconds, 1.0) + jumped, 0.0, 0.0});
            });
        const WorldPosition start = PlaceInWorld();
        Run(1.0);
        const WorldPosition place = PlaceInWorld();
        ASSERT_NEAR(place.X - start.X, kFerrySpeed, 0.1);
        Run(0.5);
        EXPECT_LT(HorizontalDistance(PlaceInWorld(), place), 0.1);
        ferryStart += kFerrySpeed + jump;
    }
}

// A ground that goes down in several steps would pass through a character that is already at the new place.
TEST_P(CharacterOnMovingGroundTest, ACharacterThatIsPutLowerWithItsGroundArrivesWithIt)
{
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kFeet, 0.0}));
    constexpr float64 kLower = -3.0;
    StartGround([](float64) { return PlaceAt({0.0, kLower, 0.0}); });
    RunFrame(GetFrameSeconds());
    ASSERT_TRUE(PhysicsECS::Script::SetCharacterPosition(m_World, m_Rider, WorldPosition{0.0, kLower + kFeet, 0.0}));
    Run(0.5);
    EXPECT_NEAR(PlaceInWorld().Y, kLower + kFeet, 0.03);
    EXPECT_TRUE(PhysicsECS::Script::IsGrounded(m_World, m_Rider));
}

TEST_P(CharacterOnMovingGroundTest, ACharacterThatIsPutElsewhereWithItsGroundArrivesWithIt)
{
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kFeet, 0.0}));
    WorldPosition ground{};
    // With the first two, the new place is also over the old place of the ground.
    for (const WorldPosition& jump : {WorldPosition{0.2, 0.0, 0.0}, WorldPosition{5.0, 0.0, 0.0},
                                      WorldPosition{40.0, 0.0, 0.0}, WorldPosition{0.0, 3.0, 0.0}})
    {
        SCOPED_TRACE(::testing::Message() << jump.X << ", " << jump.Y);
        ground = WorldPosition{ground.X + jump.X, ground.Y + jump.Y, 0.0};
        ASSERT_TRUE(PhysicsECS::Script::SetCharacterPosition(m_World, m_Rider,
                                                             WorldPosition{ground.X, ground.Y + kFeet, 0.0}));
        StartGround([ground](float64) { return PlaceAt(ground); });
        float64 highest = 0.0;
        m_OnFrame = [&] { highest = std::max(highest, PlaceInWorld().Y - ground.Y); };
        Run(0.5);
        EXPECT_NEAR(PlaceInWorld().X, ground.X, 0.02);
        EXPECT_LT(highest, kFeet + 0.02) << "the ground throws it";
        EXPECT_TRUE(PhysicsECS::Script::IsGrounded(m_World, m_Rider));
    }
}

// A game that did this before its characters went with their ground still gets the same.
TEST_P(CharacterOnMovingGroundTest, ACharacterThatAScriptPlacesOnATruckInEachFrameIsAtThisPlace)
{
    ASSERT_NO_FATAL_FAILURE(AddRider({-2.0, kFeet, 0.0}));
    const float64 height = PlaceInWorld().Y;
    StartGround(&TruckAt);
    for (float64 seconds = GetFrameSeconds(); seconds < 4.0; seconds += GetFrameSeconds())
    {
        const Transform truck = TruckAt(seconds);
        const Vector3 onTruck = truck.GetRotation().Rotate(Vector3(static_cast<float32>(seconds) - 2.0f, 0.0f, 0.0f));
        const WorldPosition place{truck.Position.X + onTruck.x, height, truck.Position.Z + onTruck.z};
        ASSERT_TRUE(PhysicsECS::Script::SetCharacterPosition(m_World, m_Rider, place));
        RunFrame(GetFrameSeconds());
        ASSERT_LT(HorizontalDistance(PlaceInWorld(), place), 0.005) << "after " << seconds << " s";
        ASSERT_TRUE(PhysicsECS::Script::IsGrounded(m_World, m_Rider)) << "after " << seconds << " s";
    }
}

TEST_P(CharacterOnMovingGroundTest, ACharacterWalksAcrossATruckInACurve)
{
    ASSERT_NO_FATAL_FAILURE(AddRider({-2.0, kFeet, 0.0}));
    StartGround(&TruckAt);
    float64 seconds = 0.0;
    for (; seconds < 4.0; seconds += GetFrameSeconds())
    {
        const Quaternion inTheMiddleOfTheFrame = TruckAt(seconds + 0.5 * GetFrameSeconds()).GetRotation();
        PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, inTheMiddleOfTheFrame.Rotate(Vector3(1.0f, 0.0f, 0.0f)));
        RunFrame(GetFrameSeconds());
    }
    // Friction takes a part of the speed of a dynamic character, on fixed ground too.
    const float64 tolerance = GetParam().Motor == CharacterMotor::Kinematic ? 0.05 : 0.25;
    RecordProperty("DistanceFromItsPlace", std::to_string(HorizontalDistance(PlaceOnGround(), {seconds - 2.0, 0.0, 0.0})));
    EXPECT_LT(HorizontalDistance(PlaceOnGround(), {seconds - 2.0, 0.0, 0.0}), tolerance);
}

// The first move after the jump is the usual one again, and takes the character along at once.
TEST_P(CharacterOnMovingGroundTest, ACharacterThatIsPutElsewhereWithAMovingFerryGoesOnWithIt)
{
    constexpr float64 kJump = 40.0;
    ASSERT_NO_FATAL_FAILURE(AddRider({1.0, kFeet, 2.0}));
    StartGround(&FerryAt);
    Run(1.0);
    const WorldPosition start = PlaceOnGround();
    const WorldPosition place = PlaceInWorld();
    StartGround([](float64 seconds) { return PlaceAt({kJump + kFerrySpeed * (1.0 + seconds), 0.0, 0.0}); });
    ASSERT_TRUE(PhysicsECS::Script::SetCharacterPosition(
        m_World, m_Rider, WorldPosition{place.X + kJump + kFerrySpeed * GetFrameSeconds(), place.Y, place.Z}));
    Run(1.0);
    EXPECT_LT(HorizontalDistance(PlaceOnGround(), start), 0.02);
}

// A frame that takes long has more time than its steps, so the ferry is faster for these steps.
TEST_P(CharacterOnMovingGroundTest, ACharacterStaysOnAFastFerryInALongFrame)
{
    constexpr float64 kFastFerrySpeed = 10.0;
    ASSERT_NO_FATAL_FAILURE(AddRider({1.0, kFeet, 2.0}));
    const WorldPosition start = PlaceOnGround();
    StartGround([](float64 seconds) { return PlaceAt({kFastFerrySpeed * seconds, 0.0, 0.0}); });
    Run(1.0);
    RunFrame(ECS::SimulationClock::kMaxFrameDeltaSeconds);
    Run(1.0);
    EXPECT_LT(HorizontalDistance(PlaceOnGround(), start), 0.05);
}

TEST_P(CharacterOnMovingGroundTest, ACharacterThatLandsOnAFastTrainStaysWhereItLanded)
{
    constexpr float64 kTrainSpeed = 30.0;
    constexpr float64 kFallSeconds = 0.32; // for kDropHeight
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kFeet, 0.0}));
    StartGround([](float64 seconds) { return PlaceAt({kTrainSpeed * (seconds - kFallSeconds), 0.0, 0.0}); });
    ASSERT_NO_FATAL_FAILURE(DropRider());
    const WorldPosition landed = PlaceOnGround();
    Run(1.0);
    EXPECT_LT(HorizontalDistance(PlaceOnGround(), landed), 0.05);
}

TEST_P(CharacterOnMovingGroundTest, AGroundThatIsPutElsewhereRightAfterALandingDoesNotTakeTheCharacter)
{
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kFeet, 0.0}));
    ASSERT_NO_FATAL_FAILURE(DropRider());
    StartGround([](float64) { return PlaceAt({5.0, 0.0, 0.0}); });
    Run(0.5);
    EXPECT_LT(HorizontalDistance(PlaceInWorld(), WorldPosition{}), 0.1);
}

// A short jump in the frame in which the character lands. In a frame of several steps the ground moves on after the
// landing, and this part takes the character along.
TEST_P(CharacterOnMovingGroundTest, ACharacterThatLandsWhileItsGroundIsPutElsewhereIsNotTakenAlong)
{
    static constexpr float64 kShortJump = 0.2;
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kFeet, 0.0}));
    const WorldPosition place = PlaceInWorld();
    ASSERT_NO_FATAL_FAILURE(DropRider());
    Run(0.5);
    ASSERT_TRUE(PhysicsECS::Script::SetCharacterPosition(m_World, m_Rider,
                                                         WorldPosition{place.X, place.Y + kDropHeight, place.Z}));
    for (int frame = 1; frame < m_FramesToLand; ++frame)
        RunFrame(GetFrameSeconds());
    ASSERT_FALSE(PhysicsECS::Script::IsGrounded(m_World, m_Rider));
    StartGround([](float64) { return PlaceAt({kShortJump, 0.0, 0.0}); });
    RunFrame(GetFrameSeconds());
    ASSERT_TRUE(PhysicsECS::Script::IsGrounded(m_World, m_Rider));
    Run(0.5);
    const float64 afterLanding = kShortJump * (1.0 - 1.0 / GetStepsInFrame());
    EXPECT_LT(HorizontalDistance(PlaceInWorld(), place), afterLanding + 0.05);
}

// Its body pushes a rail, a wall or a cabin of its own ground, and the ground takes it along.
TEST_P(CharacterOnMovingGroundTest, AWalkAgainstTheRailOfALooseCartDoesNotDriveTheCart)
{
    (void)AddBox({0.0, -1.0, 0.0}, MotionType::Static, Vector3(50.0f, 0.5f, 50.0f), /*friction=*/0.0f);
    Physics::PhysicsWorld& physics = PhysicsECS::PhysicsWorldService::Get();
    Physics::BoxShapeDef deck{};
    deck.halfExtents = Vector3(2.0f, kGroundHalfHeight, 2.0f);
    Physics::BoxShapeDef rail{};
    rail.halfExtents = Vector3(0.1f, 0.6f, 2.0f);
    Physics::CompoundShapeDef cart{};
    cart.children.resize(2u);
    cart.children[0].shape = physics.CreateShape(deck);
    cart.children[1].shape = physics.CreateShape(rail);
    cart.children[1].position = Vector3(1.9f, 0.8f, 0.0f);
    Physics::BodySettings settings{};
    settings.shape = physics.CreateShape(cart);
    settings.motionType = MotionType::Dynamic;
    settings.layer = Physics::Layers::Dynamic;
    settings.position = WorldPosition{0.0, -0.3, 20.0};
    settings.mass = 200.0f;
    const Physics::BodyHandle body = physics.CreateBody(settings);
    ASSERT_TRUE(body.IsValid());
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, -0.3 + kFeet, 20.0}));
    PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, Vector3(2.0f, 0.0f, 0.0f));
    Run(5.0);
    EXPECT_LT(std::abs(physics.GetLinearVelocity(body).x), 0.1f);
    constexpr float64 kPlaceAtRail = 1.4; // the rail less the radius of the character
    EXPECT_NEAR(PlaceInWorld().X - physics.GetBodyTransform(body).position.X, kPlaceAtRail, 0.05);

    for (int hop = 0; hop < 3; ++hop)
    {
        PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, Vector3(2.0f, 4.0f, 0.0f));
        Run(1.2);
    }
    EXPECT_LT(std::abs(physics.GetLinearVelocity(body).x), 0.1f) << "it drives the cart from the air";
}

// The speed of the ferry does not hold it on the wall, and does not come back when the wall ends.
TEST_P(CharacterOnMovingGroundTest, ACharacterThatJumpsOffAFerryAgainstAWallFallsDown)
{
    constexpr float64 kWallFace = 4.4;
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kFeet, 5.0}));
    // It begins beside the character. An end in its way would turn it aside.
    (void)AddBox({kWallFace + 0.5, 0.0, 8.5}, MotionType::Static, Vector3(0.5f, 40.0f, 4.0f));
    StartGround(&FerryAt);
    Run(1.0);
    PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, Vector3(0.0f, 4.0f, 4.0f));
    Run(2.4);
    EXPECT_GT(PlaceInWorld().Z, 13.0) << "it is not past the wall";
    EXPECT_NEAR(PlaceInWorld().X, kWallFace - 0.4, 0.1);
    EXPECT_LT(PlaceInWorld().Y, -15.0);
}

// The wall takes the part of the speed that goes into it, and the character slides on along the wall.
TEST_P(CharacterOnMovingGroundTest, ACharacterThatGrazesAWallInTheAirKeepsItsSpeedAlongTheWall)
{
    constexpr float32 kWallDegrees = 30.0f; // to the way of the ferry
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kFeet, 5.0}));
    const float32 turn = Mathematics::ToRadians(kWallDegrees);
    const Vector3 along(std::cos(turn), 0.0f, std::sin(turn));
    const Vector3 toCharacter(-std::sin(turn), 0.0f, std::cos(turn));
    // The face goes through a point on the way that the character flies, and starts 1 m before it.
    const WorldPosition center = WorldPosition{5.5, 0.0, 6.6} + (along * 9.0f - toCharacter * 0.5f);
    const ECS::EntityHandle wall = AddBox(center, MotionType::Static, Vector3(10.0f, 40.0f, 0.5f));
    *m_World.GetComponentForWrite<Transform>(wall) = PlaceAt(center, -kWallDegrees);
    StartGround(&FerryAt);
    Run(1.0);
    PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, Vector3(0.0f, 4.0f, 4.0f));
    Run(0.4);
    PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, Vector3(0.0f, 0.0f, 0.0f));
    Run(0.8);
    const WorldPosition before = PlaceInWorld();
    Run(1.0);
    const float64 speedAlongWall = kFerrySpeed * std::cos(turn);
    EXPECT_NEAR(HorizontalDistance(PlaceInWorld(), before), speedAlongWall, 0.2);
}

// The wall of the cabin moves with the train, so it stops only the character's own walk.
TEST_P(CharacterOnMovingGroundTest, ACharacterThatJumpsAgainstTheFrontWallOfATrainKeepsItsPlace)
{
    constexpr float64 kTrainSpeed = 10.0;
    constexpr float64 kWallFace = 3.0;
    const ECS::EntityHandle wall =
        AddBox({kWallFace + 0.5, 2.2, 0.0}, MotionType::Kinematic, Vector3(0.5f, 2.0f, 6.0f));
    m_World.AddComponentImmediate(wall, Components::Parent{m_Ground});
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kFeet, 0.0}));
    StartGround([](float64 seconds) { return PlaceAt({kTrainSpeed * seconds, 0.0, 0.0}); });
    PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, Vector3(2.0f, 0.0f, 0.0f));
    Run(2.0);
    const float64 atWall = PlaceOnGround().X;
    RecordProperty("PlaceAtTheFrontWall", std::to_string(atWall));
    EXPECT_NEAR(atWall, kWallFace - 0.4, 0.05) << "the wall does not stop it at its face";

    PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, Vector3(2.0f, 4.0f, 0.0f));
    float64 least = atWall;
    m_OnFrame = [&] { least = std::min(least, PlaceOnGround().X); };
    Run(1.2);
    EXPECT_GT(least, atWall - 0.05) << "the jump takes the speed of the train away";
}

// The steps of a character do not drive a loose raft, else each step makes the raft and the character faster.
TEST_P(CharacterOnMovingGroundTest, AWalkOnALooseRaftDoesNotDriveTheRaft)
{
    (void)AddBox({0.0, -1.0, 0.0}, MotionType::Static, Vector3(50.0f, 0.5f, 50.0f), /*friction=*/0.0f);
    m_Ground = AddBox({0.0, -0.3, 20.0}, MotionType::Dynamic, Vector3(6.0f, kGroundHalfHeight, 6.0f));
    ASSERT_NO_FATAL_FAILURE(AddRider({-4.0, -0.3 + kFeet, 20.0}));

    Physics::PhysicsWorld& physics = PhysicsECS::PhysicsWorldService::Get();
    const auto body = m_World.GetComponent<PhysicsBody>(m_Ground)->body;
    physics.SetLinearVelocity(body, Vector3(0.0f, 0.0f, 1.0f));
    Run(1.0);
    const Vector3 before = physics.GetLinearVelocity(body);
    EXPECT_GT(before.z, 0.5f) << "the raft does not glide";
    const WorldPosition start = PlaceOnGround();
    PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, Vector3(2.0f, 0.0f, 0.0f));
    Run(4.0);
    const Vector3 after = physics.GetLinearVelocity(body);
    RecordProperty("SpeedOfTheRaftAlongTheWalk", std::to_string(after.x));
    EXPECT_LT(std::abs(after.x), 0.1f);
    EXPECT_NEAR(after.z, before.z, 0.3f);
    EXPECT_NEAR(PlaceOnGround().X - start.X, 8.0, 0.25);
}

// Its ground is the crate, and the motion of the crate has the motion of the ferry in it.
TEST_P(CharacterOnMovingGroundTest, ACharacterOnACrateOnAFerryGoesWithBoth)
{
    constexpr float32 kCrateHalfHeight = 0.25f;
    const ECS::EntityHandle crate = AddBox({1.0, kGroundHalfHeight + kCrateHalfHeight, 0.0}, MotionType::Dynamic,
                                           Vector3(1.0f, kCrateHalfHeight, 1.0f));
    ASSERT_NO_FATAL_FAILURE(AddRider({1.0, kFeet + 2.0 * kCrateHalfHeight, 0.0}));
    const WorldPosition start = PlaceOnGround();
    StartGround(
        [](float64 seconds)
        {
            const float64 speedingUp = std::min(seconds, kFerrySpeed); // with 1 m/s2, so the crate does not slide
            return PlaceAt({0.5 * speedingUp * speedingUp + kFerrySpeed * (seconds - speedingUp), 0.0, 0.0});
        });
    Run(10.0);
    EXPECT_EQ(m_World.GetComponent<StandsOn>(m_Rider)->Ground, crate);
    EXPECT_LT(HorizontalDistance(PlaceOnGround(), start), 0.1);
}

TEST_P(CharacterOnMovingGroundTest, StandsOnIsWrittenOnlyWhenTheGroundIsAnotherOne)
{
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kFeet, 0.0}));
    const auto ground = [this] { return m_World.GetComponent<StandsOn>(m_Rider)->Ground; };
    EXPECT_EQ(ground(), m_Ground);
    const uint64 written = StandsOnVersion();
    StartGround(&FerryAt);
    Run(100 * kStepSeconds);
    EXPECT_EQ(StandsOnVersion(), written);

    PhysicsECS::Script::SetDesiredVelocity(m_World, m_Rider, Vector3(0.0f, 4.0f, 0.0f));
    Run(0.3);
    EXPECT_FALSE(ground().IsValid()) << "in the air";
    Run(1.0);
    EXPECT_EQ(ground(), m_Ground);
    ASSERT_TRUE(PhysicsECS::Script::SetCharacterPosition(m_World, m_Rider, WorldPosition{0.0, 20.0, 50.0}));
    EXPECT_FALSE(ground().IsValid()) << "at the new place, before the next step";
}

// An entity that has a PhysicsBody has no character motor.
TEST_P(CharacterOnMovingGroundTest, ACharacterThatLosesItsMotorStandsOnNothing)
{
    ASSERT_NO_FATAL_FAILURE(AddRider({0.0, kFeet, 0.0}));
    ASSERT_EQ(m_World.GetComponent<StandsOn>(m_Rider)->Ground, m_Ground);
    m_World.AddComponentImmediate(m_Rider, PhysicsBody{});
    Run(4.0 * kStepSeconds);
    EXPECT_FALSE(PhysicsECS::Script::IsGrounded(m_World, m_Rider));
    EXPECT_FALSE(m_World.GetComponent<StandsOn>(m_Rider)->Ground.IsValid());
}

/// With frames of no whole number of steps, a ground that a script moves before each frame gets the way of one frame in
/// one step, and in the next step that of two.
class CharacterOnTrainTest : public CharacterOnMovingGroundTest
{
};

TEST_P(CharacterOnTrainTest, ACharacterStaysAtItsPlace)
{
    static constexpr float64 kAcceleration = 20.0;
    static constexpr float64 kSecondsToFullSpeed = 2.0;
    ASSERT_NO_FATAL_FAILURE(AddRider({1.0, kFeet, 2.0}));
    const WorldPosition start = PlaceOnGround();
    StartGround(
        [](float64 seconds)
        {
            const float64 faster = std::min(seconds, kSecondsToFullSpeed);
            return PlaceAt({kAcceleration * faster * (seconds - 0.5 * faster), 0.0, 0.0});
        });
    Run(4.0);
    EXPECT_LT(HorizontalDistance(PlaceOnGround(), start), 0.05);
}

std::string NameOf(const ::testing::TestParamInfo<MovingGroundCase>& info)
{
    const char* motor = info.param.Motor == CharacterMotor::Kinematic ? "Kinematic" : "Dynamic";
    return std::string(motor) + "At" + std::to_string(info.param.FramesPerSecond) + "FramesPerSecond";
}

INSTANTIATE_TEST_SUITE_P(Motor, CharacterOnMovingGroundTest,
                         ::testing::Values(MovingGroundCase{CharacterMotor::Kinematic, 60},
                                           MovingGroundCase{CharacterMotor::Kinematic, 30},
                                           MovingGroundCase{CharacterMotor::Kinematic, 15},
                                           MovingGroundCase{CharacterMotor::Dynamic, 60},
                                           MovingGroundCase{CharacterMotor::Dynamic, 30},
                                           MovingGroundCase{CharacterMotor::Dynamic, 15}),
                         &NameOf);

INSTANTIATE_TEST_SUITE_P(Motor, CharacterOnTrainTest,
                         ::testing::Values(MovingGroundCase{CharacterMotor::Kinematic, 90},
                                           MovingGroundCase{CharacterMotor::Kinematic, 45},
                                           MovingGroundCase{CharacterMotor::Dynamic, 90},
                                           MovingGroundCase{CharacterMotor::Dynamic, 45}),
                         &NameOf);

} // namespace
} // namespace GameEngine
