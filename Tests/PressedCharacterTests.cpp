#include "PhysicsTestWorld.h"

#include "Components/Transform.h"
#include "Mathematics/Angle.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SystemScheduling.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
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
#include <ostream>

namespace GameEngine
{
namespace
{

using Components::CharacterController;
using Components::Transform;
using Mathematics::Quaternion;
using Mathematics::Vector3;
using Mathematics::WorldPosition;
using Physics::MotionType;

constexpr int kStepsPerSecond = 60;
constexpr float32 kStepSeconds = 1.0f / static_cast<float32>(kStepsPerSecond);
constexpr float32 kWalkSpeed = 1.0f;
constexpr int kStepsAtEachPlace = 10;
constexpr float32 kDeckHalfWidth = 1.5f;
constexpr float64 kPlateThickness = 0.3;
/// Higher than the character.
constexpr float64 kBlockHeight = 3.0;
constexpr float64 kSameHeight = 0.05;

Quaternion TurnAbout(const Vector3& axis, float32 degrees) { return Quaternion::FromAxisAngle(axis, Mathematics::ToRadians(degrees)); }
const Vector3 kUp(0.0f, 1.0f, 0.0f);

/// A character on level ground, and a box that a script moves toward him until it is at its end.
class PressedCharacterTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        PhysicsECS::RegisterPhysicsWorldHooks(m_World);
        ECS::SystemScheduleBuilder builder;
        Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
        builder.Add<TestUtils::StepScript>("StepScript", ECS::SystemPhase::Early, 0, {"TransformHierarchy"}, [this] { MoveBoxes(); });
        PhysicsECS::AddPhysicsSystemsToSchedule(builder);
        builder.BuildAndRegisterWithWaves(m_Manager);
        m_Ground = AddBox({0.0, -0.5, 0.0}, Vector3(20.0f, 0.5f, 20.0f), MotionType::Kinematic);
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

    ECS::EntityHandle AddBox(const WorldPosition& at, const Vector3& halfExtents, MotionType motionType,
                             const Quaternion& rotation = Quaternion::Identity())
    {
        Components::PhysicsBody body{};
        body.motionType = motionType;
        const ECS::EntityHandle box = AddEntity(at);
        *m_World.GetComponentForWrite<Transform>(box) = Transform::FromTRS(at, rotation, Vector3(1.0f, 1.0f, 1.0f));
        m_World.AddComponentImmediate(box, body);
        m_World.AddComponentImmediate(box, Components::PhysicsCollider{});
        m_World.AddComponentImmediate(box, Components::BoxColliderShape{halfExtents.x, halfExtents.y, halfExtents.z});
        return box;
    }

    void AddCharacter(float64 x, float64 y = 0.02, float32 maxStepHeight = CharacterController{}.maxStepHeight)
    {
        m_Character = AddEntity({x, y, 0.0});
        CharacterController controller{};
        controller.maxStepHeight = maxStepHeight;
        m_World.AddComponentImmediate(m_Character, controller);
        RunSteps(kStepsPerSecond);
        ASSERT_TRUE(PhysicsECS::Script::IsGrounded(m_World, m_Character));
    }

    /// The deck of a lift, with its middle over x = 0. Its lower side is at 2.5 m and goes down to `stopsAt`.
    void AddDeck(float64 thickness, float64 metersPerSecond, float64 stopsAt)
    {
        const Vector3 halfExtents(kDeckHalfWidth, static_cast<float32>(0.5 * thickness), kDeckHalfWidth);
        AddMovingBox({0.0, 2.5 + 0.5 * thickness, 0.0}, halfExtents, Vector3(0.0f, -static_cast<float32>(metersPerSecond), 0.0f),
                     2.5 - stopsAt);
    }

    void AddMovingBox(const WorldPosition& at, const Vector3& halfExtents, const Vector3& velocity, float64 way,
                      const Quaternion& rotation = Quaternion::Identity())
    {
        m_Box = AddBox(at, halfExtents, MotionType::Kinematic, rotation);
        m_BoxVelocity = velocity;
        m_WayLeft = way;
    }

    void MoveBoxes()
    {
        // A box that stops softly goes a tenth of the rest in each step.
        const float64 mostWay = m_StopsSoftly ? 0.1 * m_WayLeft + 1.0e-5 : m_WayLeft;
        const float64 wayLeft = std::min(m_WayLeft, mostWay);
        const float64 metersPerSecond = static_cast<float64>(m_BoxVelocity.Length());
        const float64 secondsLeft = std::min(static_cast<float64>(kStepSeconds), wayLeft / metersPerSecond);
        const float32 seconds = m_BoxGoes ? static_cast<float32>(secondsLeft) : 0.0f;
        m_WayLeft -= static_cast<float64>(m_BoxVelocity.Length() * seconds);
        m_Sail = std::min(m_Sail + kSailUpInAStep, m_SailSpeed);
        const Vector3 sail(m_Sail * kStepSeconds, 0.0f, 0.0f);
        Move(m_Ground, sail);
        if (m_Box.IsValid())
            Move(m_Box, sail + m_BoxVelocity * seconds);
    }

    void Move(ECS::EntityHandle box, const Vector3& way)
    {
        if (way.Length() == 0.0f)
            return;
        Transform& transform = *m_World.GetComponentForWrite<Transform>(box);
        transform.Position = transform.Position + way;
    }

    void RunSteps(int steps)
    {
        for (int step = 0; step < steps; ++step)
            TestUtils::RunScheduledFrame(m_World, m_Manager, kStepSeconds);
    }

    struct Way
    {
        float64 LongestStep = 0.0;
        float64 Highest = 0.0;
        float64 Lowest = 0.0;
    };

    /// Runs until the box is at its end, and one second more.
    Way RunUntilTheBoxIsThere()
    {
        m_BoxGoes = true;
        Way way;
        Vector3 before = PlaceOnGround();
        for (int stepsAfter = 0; stepsAfter < kStepsPerSecond;)
        {
            RunSteps(1);
            stepsAfter += m_WayLeft < 1.0e-6 ? 1 : 0;
            const Vector3 now = PlaceOnGround();
            way.LongestStep = std::max(way.LongestStep, static_cast<float64>((now - before).Length()));
            way.Highest = std::max(way.Highest, static_cast<float64>(now.y));
            way.Lowest = std::min(way.Lowest, static_cast<float64>(now.y));
            before = now;
        }
        return way;
    }

    void Walk(const Vector3& velocity)
    {
        CharacterController& controller = *m_World.GetComponentForWrite<CharacterController>(m_Character);
        controller.desiredVelocityX = velocity.x;
        controller.desiredVelocityZ = velocity.z;
    }

    /// He walks 3 m, and after each step of it he stands for `stepsAtEachPlace`. Near the edge of a thing that he is in, this
    /// thing pushes him the rest of the way out: once, to the side to which he walks, and by at most his radius.
    void ExpectHeWalksOut(const Vector3& direction, int stepsAtEachPlace = 0)
    {
        constexpr float32 kWay = 3.0f;
        constexpr float32 kWalkInAStep = kWalkSpeed * kStepSeconds;
        // The solver moves him by less when he comes to rest.
        constexpr float32 kLeastPush = 0.002f;
        constexpr int kStepsOfOnePush = 5;
        const Vector3 start = PlaceOnGround();
        Vector3 before = start;
        int firstPush = -1;
        int lastPush = -1;
        const int steps = static_cast<int>(kWay / kWalkInAStep + 0.5f) * (1 + stepsAtEachPlace);
        for (int step = 0; step < steps; ++step)
        {
            const bool walks = step % (1 + stepsAtEachPlace) == 0;
            Walk(walks ? direction * kWalkSpeed : Vector3(0.0f, 0.0f, 0.0f));
            RunSteps(1);
            const Vector3 now = PlaceOnGround();
            const Vector3 way = now - before;
            if (way.Length() > (walks ? kWalkInAStep : 0.0f) + kLeastPush)
            {
                firstPush = firstPush < 0 ? step : firstPush;
                lastPush = step;
            }
            before = now;
            ASSERT_GT(Vector3::Dot(way, direction), -kLeastPush) << "it pushes him back, step " << step;
            ASSERT_NEAR(now.y, 0.0, kSameHeight) << "step " << step;
        }
        const Vector3 way = before - start;
        const float32 wayOut = Vector3::Dot(way, direction);
        EXPECT_GT(wayOut, kWay - static_cast<float32>(kSameHeight)) << "it holds him";
        EXPECT_LT(wayOut, kWay + CharacterController{}.radius + static_cast<float32>(kSameHeight)) << "it throws him out";
        EXPECT_LT((way - direction * wayOut).Length(), CharacterController{}.radius) << "it pushes him to another side";
        EXPECT_LT(lastPush - firstPush, kStepsOfOnePush) << "it pushes him again and again";
    }

    /// From the middle of the upper side of the ground.
    Vector3 PlaceOnGround() const
    {
        const Physics::PhysicsWorld& physics = PhysicsECS::PhysicsWorldService::Get();
        const auto character = m_World.GetComponent<CharacterController>(m_Character)->character;
        const auto ground = m_World.GetComponent<Components::PhysicsBody>(m_Ground)->body;
        const Vector3 fromTheMiddle = physics.GetCharacterTransform(character).position - physics.GetBodyTransform(ground).position;
        return fromTheMiddle - Vector3(0.0f, 0.5f, 0.0f);
    }

    const float64 m_StepUp = static_cast<float64>(CharacterController{}.maxStepHeight);

    TestUtils::ScopedPhysicsWorldService m_Service{TestUtils::SmallDeterministicSettings()};
    ECS::World m_World;
    ECS::EntityHandle m_Character;
    ECS::EntityHandle m_Ground;
    ECS::EntityHandle m_Box;
    /// The ground and the box reach it in less than a second, so slowly that they take him along.
    float32 m_SailSpeed = 0.0f;
    bool m_StopsSoftly = false;

private:
    static constexpr float32 kSailUpInAStep = 0.5f;

    float32 m_Sail = 0.0f;
    Vector3 m_BoxVelocity{0.0f, 0.0f, 0.0f};
    float64 m_WayLeft = 0.0;
    bool m_BoxGoes = false;
    ECS::SystemManager m_Manager;
};

struct DeckCase
{
    float64 MetersPerSecond = 2.0;
    float64 StartsAt = 0.0;
    float32 WalkSpeed = 0.0f;
    /// The ground and the deck sail together this fast.
    float32 SailSpeed = 0.0f;
    /// Of the ground, in degrees: it rises to the side of the nearest edge of the deck.
    float32 Slope = 0.0f;
};

std::ostream& operator<<(std::ostream& out, const DeckCase& deck)
{
    return out << deck.MetersPerSecond << " m/s down, starts at " << deck.StartsAt << " m, walks " << deck.WalkSpeed << " m/s, sails "
               << deck.SailSpeed << " m/s, slope " << deck.Slope << " degrees";
}

class DeckFromAboveTest : public PressedCharacterTest, public ::testing::WithParamInterface<DeckCase>
{
};

// At -1.3 m the edge of the deck is 0.2 m beside his middle.
INSTANTIATE_TEST_SUITE_P(Decks, DeckFromAboveTest,
                         ::testing::Values(DeckCase{0.5}, DeckCase{2.0}, DeckCase{6.0}, DeckCase{0.5, -1.4, kWalkSpeed},
                                           DeckCase{2.0, -1.4, kWalkSpeed}, DeckCase{6.0, -1.4, kWalkSpeed}, DeckCase{2.0, -1.3},
                                           DeckCase{2.0, 0.0, 0.0f, 27.0f}, DeckCase{2.0, -1.3, 0.0f, 0.0f, 1.0f},
                                           DeckCase{2.0, -1.3, 0.0f, 0.0f, 5.0f}));

// He has no room below it, so it goes through him. When it is down, he stands on it, which is a step up.
TEST_P(DeckFromAboveTest, ItNeitherLiftsHimNorPutsHimElsewhere)
{
    Transform& ground = *m_World.GetComponentForWrite<Transform>(m_Ground);
    ground = Transform::FromTRS(ground.Position, TurnAbout(Vector3(0.0f, 0.0f, 1.0f), -GetParam().Slope), ground.GetScale());
    const float64 heightOfGround = -GetParam().StartsAt * std::tan(static_cast<float64>(Mathematics::ToRadians(GetParam().Slope)));
    AddDeck(kPlateThickness, GetParam().MetersPerSecond, 0.0);
    ASSERT_NO_FATAL_FAILURE(AddCharacter(GetParam().StartsAt, heightOfGround + 0.05));
    m_SailSpeed = GetParam().SailSpeed;
    RunSteps(kStepsPerSecond);
    ASSERT_NEAR(PlaceOnGround().x, GetParam().StartsAt, kSameHeight);
    Walk(Vector3(GetParam().WalkSpeed, 0.0f, 0.0f));
    const Way way = RunUntilTheBoxIsThere();
    const float64 wayOfDeck = GetParam().MetersPerSecond * static_cast<float64>(kStepSeconds);
    EXPECT_LT(way.LongestStep, wayOfDeck + static_cast<float64>(GetParam().WalkSpeed * kStepSeconds) + m_StepUp + kSameHeight)
        << "it put him elsewhere in one step";
    EXPECT_LT(way.Highest, heightOfGround + m_StepUp + kSameHeight) << "it lifted him";
    EXPECT_GT(way.Lowest, -kSameHeight) << "it pressed him into the ground";
}

TEST_F(PressedCharacterTest, OnAThinDeckThatIsDownHeStands)
{
    AddDeck(kPlateThickness, 2.0, 0.0);
    ASSERT_NO_FATAL_FAILURE(AddCharacter(0.0));
    (void)RunUntilTheBoxIsThere();
    EXPECT_NEAR(PlaceOnGround().x, 0.0, kSameHeight);
    EXPECT_NEAR(PlaceOnGround().y, kPlateThickness, kSameHeight);
    EXPECT_TRUE(PhysicsECS::Script::IsGrounded(m_World, m_Character));
}

class BlockOverHimTest : public PressedCharacterTest, public ::testing::WithParamInterface<Vector3>
{
};

INSTANTIATE_TEST_SUITE_P(EachSide, BlockOverHimTest,
                         ::testing::Values(Vector3(1.0f, 0.0f, 0.0f), Vector3(-1.0f, 0.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f),
                                           Vector3(0.0f, 0.0f, -1.0f)));

TEST_P(BlockOverHimTest, HeStandsInItAndWalksOut)
{
    AddDeck(kBlockHeight, 2.0, 0.0);
    ASSERT_NO_FATAL_FAILURE(AddCharacter(0.0));
    const Way way = RunUntilTheBoxIsThere();
    EXPECT_LT(way.LongestStep, kSameHeight);
    EXPECT_LT(PlaceOnGround().Length(), kSameHeight) << "it moved him";
    EXPECT_TRUE(PhysicsECS::Script::IsGrounded(m_World, m_Character));
    ExpectHeWalksOut(GetParam());
}

// He is nearer to the side of the block than to its lower side, and he only goes with the ground, as the block does.
TEST_F(PressedCharacterTest, OnAFastTrainABlockThatCameDownStaysInHim)
{
    constexpr float64 kStartsAt = 0.6;
    AddDeck(kBlockHeight, 2.0, 0.0);
    ASSERT_NO_FATAL_FAILURE(AddCharacter(kStartsAt));
    m_SailSpeed = 27.0f;
    (void)RunUntilTheBoxIsThere();
    EXPECT_NEAR(PlaceOnGround().x, kStartsAt, kSameHeight) << "it moved him";
    EXPECT_NEAR(PlaceOnGround().y, 0.0, kSameHeight);
}

// The nearest side of the block is 1.3 m away, and a wall is there. Along this wall he has a way out, but the block came from above.
TEST_F(PressedCharacterTest, BesideASlantedWallABlockThatCameDownStaysInHim)
{
    constexpr float64 kStartsAt = 0.6;
    (void)AddBox({1.388, 1.5, -0.455}, Vector3(0.5f, 1.5f, 6.0f), MotionType::Static, TurnAbout(kUp, 30.0f));
    AddDeck(kBlockHeight, 2.0, 0.0);
    ASSERT_NO_FATAL_FAILURE(AddCharacter(kStartsAt));
    (void)RunUntilTheBoxIsThere();
    EXPECT_NEAR(PlaceOnGround().x, kStartsAt, kSameHeight) << "it moved him";
    EXPECT_NEAR(PlaceOnGround().z, 0.0, kSameHeight) << "it moved him along the wall";
}

class StoppedDeckTest : public PressedCharacterTest, public ::testing::WithParamInterface<float64>
{
};

// He is 1.8 m high and keeps 2 cm to his ground and to the deck. At 1.85 m he has room. At 1.8395 m he is in reach of both, and
// at 1.82 m the deck touches him, as when a game stops its lift at the first contact.
INSTANTIATE_TEST_SUITE_P(Heights, StoppedDeckTest, ::testing::Values(1.85, 1.8395, 1.838, 1.82, 1.5));

TEST_P(StoppedDeckTest, HeWalksOutFromUnderIt)
{
    AddDeck(kPlateThickness, 2.0, GetParam());
    ASSERT_NO_FATAL_FAILURE(AddCharacter(0.0));
    (void)RunUntilTheBoxIsThere();
    ExpectHeWalksOut(Vector3(1.0f, 0.0f, 0.0f));
}

TEST_P(StoppedDeckTest, AtItsEdgeItPushesHimOutOnce)
{
    AddDeck(kPlateThickness, 2.0, GetParam());
    ASSERT_NO_FATAL_FAILURE(AddCharacter(0.0));
    (void)RunUntilTheBoxIsThere();
    ExpectHeWalksOut(Vector3(1.0f, 0.0f, 0.0f), kStepsAtEachPlace);
}

// He came to it from the side, so he has room beside it.
TEST_F(PressedCharacterTest, ADeckAtTheHeightOfHisHeadStopsHim)
{
    AddDeck(kPlateThickness, 2.0, 1.7);
    ASSERT_NO_FATAL_FAILURE(AddCharacter(-4.0));
    (void)RunUntilTheBoxIsThere();
    Walk(Vector3(5.0f, 0.0f, 0.0f));
    RunSteps(3 * kStepsPerSecond);
    EXPECT_LT(PlaceOnGround().x, -static_cast<float32>(kDeckHalfWidth));
    EXPECT_NEAR(PlaceOnGround().y, 0.0, kSameHeight);
}

// The lift goes on up when his head is at the roof, and then down again. A step onto its floor is no way out for him, because his
// step height is 0.
TEST_F(PressedCharacterTest, UnderARoofHeDoesNotFallThroughTheLiftThatGoesOnUp)
{
    constexpr float32 kRise = 0.1f;
    // He is 1.8 m high and keeps 2 cm to the floor and to the roof.
    for (const float64 room : {1.84, 1.8395, 1.83, 1.82})
    {
        for (const int steps : {1, 2, 6, 30})
        {
            SCOPED_TRACE(::testing::Message() << room << " m, " << steps << " steps");
            const ECS::EntityHandle roof = AddBox({0.0, room + 0.1, 0.0}, Vector3(3.0f, 0.1f, 3.0f), MotionType::Static);
            ASSERT_NO_FATAL_FAILURE(AddCharacter(0.0, 0.02, 0.0f));
            for (const float32 way : {kRise, -kRise})
            {
                for (int step = 0; step < steps; ++step)
                {
                    Move(m_Ground, Vector3(0.0f, way / static_cast<float32>(steps), 0.0f));
                    RunSteps(1);
                }
                RunSteps(kStepsPerSecond);
            }
            EXPECT_NEAR(PlaceOnGround().y, 0.0, kSameHeight) << "he fell through his lift";
            EXPECT_TRUE(PhysicsECS::Script::IsGrounded(m_World, m_Character));
            m_World.DestroyEntityImmediate(m_Character);
            m_World.DestroyEntityImmediate(roof);
            RunSteps(1);
        }
    }
}

struct TwoWallsCase
{
    float32 MetersPerSecond = 2.0f;
    /// Of the other wall, in meters. He cannot go up on the lower one, because a push is no walk.
    float32 Height = 3.0f;
};

std::ostream& operator<<(std::ostream& out, const TwoWallsCase& walls)
{
    return out << walls.MetersPerSecond << " m/s, the other wall is " << walls.Height << " m high";
}

class TwoWallsTest : public PressedCharacterTest, public ::testing::WithParamInterface<TwoWallsCase>
{
protected:
    /// The other wall is at rest. The first one stops 0.5 m before it, and he is 0.8 m wide.
    void AddWallsAndCharacter()
    {
        const float32 halfHeight = 0.5f * GetParam().Height;
        (void)AddBox({1.0, halfHeight, 0.0}, Vector3(0.5f, halfHeight, 1.5f), MotionType::Static);
        AddMovingBox({-2.0, 1.5, 0.0}, Vector3(0.5f, 1.5f, 1.5f), Vector3(GetParam().MetersPerSecond, 0.0f, 0.0f), 1.5);
        ASSERT_NO_FATAL_FAILURE(AddCharacter(-0.5));
    }
};

INSTANTIATE_TEST_SUITE_P(Speeds, TwoWallsTest,
                         ::testing::Values(TwoWallsCase{0.5f}, TwoWallsCase{2.0f}, TwoWallsCase{6.0f}, TwoWallsCase{2.0f, 0.2f}));

TEST_P(TwoWallsTest, HeStaysBetweenThemAndWalksOut)
{
    ASSERT_NO_FATAL_FAILURE(AddWallsAndCharacter());
    const Way way = RunUntilTheBoxIsThere();
    EXPECT_LT(way.LongestStep, static_cast<float64>(GetParam().MetersPerSecond * kStepSeconds) + kSameHeight)
        << "it put him elsewhere in one step";
    EXPECT_LT(way.Highest, kSameHeight) << "it lifted him";
    EXPECT_LT(PlaceOnGround().x, 0.3f) << "it pushed him into the other wall";
    EXPECT_NEAR(PlaceOnGround().z, 0.0, kSameHeight);
    ExpectHeWalksOut(Vector3(0.0f, 0.0f, 1.0f));
}

TEST_P(TwoWallsTest, AtTheirEdgeTheyPushHimOutOnce)
{
    ASSERT_NO_FATAL_FAILURE(AddWallsAndCharacter());
    (void)RunUntilTheBoxIsThere();
    ExpectHeWalksOut(Vector3(0.0f, 0.0f, 1.0f), kStepsAtEachPlace);
}

// Two walls at rest meet in a corner, and the only way out of it is the one through the wall that came.
TEST_F(PressedCharacterTest, InACornerAWallGoesThroughHimAndHeWalksOut)
{
    const Vector3 wall(0.5f, 1.5f, 4.0f);
    (void)AddBox({-1.475, 1.5, -3.182}, wall, MotionType::Static, TurnAbout(kUp, 45.0f));
    (void)AddBox({-1.475, 1.5, 3.182}, wall, MotionType::Static, TurnAbout(kUp, -45.0f));
    AddMovingBox({-3.0, 1.5, 0.0}, Vector3(0.5f, 1.5f, 1.5f), Vector3(2.0f, 0.0f, 0.0f), 2.8);
    ASSERT_NO_FATAL_FAILURE(AddCharacter(-1.0));
    const Way way = RunUntilTheBoxIsThere();
    EXPECT_LT(way.LongestStep, kSameHeight + 2.0 * static_cast<float64>(kStepSeconds));
    EXPECT_NEAR(PlaceOnGround().x, 0.4, kSameHeight);
    ExpectHeWalksOut(Vector3(-1.0f, 0.0f, 0.0f));
}

struct SlantCase
{
    /// Between the other wall and the way of the first one, in degrees.
    float32 Angle = 60.0f;
    float32 MetersPerSecond = 1.0f;
    bool StopsSoftly = false;
    /// The first wall leans over him, in degrees.
    float32 LeansBy = 0.0f;
    /// Half the length of the other wall, in meters. He goes around the end of a short one.
    float32 HalfLength = 12.0f;
};

std::ostream& operator<<(std::ostream& out, const SlantCase& slant)
{
    return out << slant.Angle << " degrees, " << slant.MetersPerSecond << " m/s, stops " << (slant.StopsSoftly ? "softly" : "at once")
               << ", leans by " << slant.LeansBy << " degrees, half length " << slant.HalfLength << " m";
}

class SlantedWallTest : public PressedCharacterTest, public ::testing::WithParamInterface<SlantCase>
{
};

INSTANTIATE_TEST_SUITE_P(Slants, SlantedWallTest,
                         ::testing::Values(SlantCase{30.0f}, SlantCase{60.0f}, SlantCase{75.0f}, SlantCase{60.0f, 3.0f},
                                           SlantCase{75.0f, 3.0f}, SlantCase{75.0f, 8.0f}, SlantCase{30.0f, 1.0f, true},
                                           SlantCase{60.0f, 1.0f, true}, SlantCase{75.0f, 1.0f, true}, SlantCase{60.0f, 1.0f, false, 10.0f},
                                           SlantCase{60.0f, 1.0f, false, 0.0f, 1.0f}, SlantCase{75.0f, 1.0f, false, 0.0f, 1.0f}));

// The other wall is at rest, and he goes along it. The solver leaves the first wall in him while it goes. After its stop he
// comes out on the side to which it pushed him.
TEST_P(SlantedWallTest, AWallPushesHimAlongItAndNotThroughItself)
{
    constexpr float32 kFaceAtTheEnd = 0.5f;
    (void)AddBox({1.0, 1.5, 0.0}, Vector3(0.5f, 1.5f, GetParam().HalfLength), MotionType::Static,
                 TurnAbout(kUp, 90.0f - GetParam().Angle));
    m_StopsSoftly = GetParam().StopsSoftly;
    // The upper edge of a wall that leans comes first, so its middle stays back.
    const float64 back = 1.5 * std::sin(static_cast<float64>(Mathematics::ToRadians(GetParam().LeansBy)));
    AddMovingBox({-3.0 - back, 1.5, 0.0}, Vector3(0.5f, 1.5f, 12.0f), Vector3(GetParam().MetersPerSecond, 0.0f, 0.0f), 3.0,
                 TurnAbout(Vector3(0.0f, 0.0f, 1.0f), -GetParam().LeansBy));
    ASSERT_NO_FATAL_FAILURE(AddCharacter(-1.5));
    (void)RunUntilTheBoxIsThere();
    const float32 least = GetParam().LeansBy == 0.0f ? kFaceAtTheEnd + CharacterController{}.radius : kFaceAtTheEnd;
    EXPECT_GT(PlaceOnGround().x, least) << "he is still in the wall";
    EXPECT_NEAR(PlaceOnGround().y, 0.0, kSameHeight);

    Walk(Vector3(-kWalkSpeed, 0.0f, 0.0f));
    RunSteps(kStepsPerSecond);
    EXPECT_GT(PlaceOnGround().x, least) << "he walks through the wall";
}

// A script put him with his feet on the floor, so his skin is in it.
TEST_F(PressedCharacterTest, WithoutAStepHeightHeStandsOnAKinematicFloor)
{
    ASSERT_NO_FATAL_FAILURE(AddCharacter(0.0, 0.0, 0.0f));
    EXPECT_NEAR(PlaceOnGround().y, 0.0, kSameHeight);
}

TEST_F(PressedCharacterTest, AScriptThatPutsHimIntoAWallGetsHimBesideIt)
{
    (void)AddBox({0.0, 1.5, 0.0}, Vector3(0.5f, 1.5f, 1.5f), MotionType::Kinematic);
    ASSERT_NO_FATAL_FAILURE(AddCharacter(-3.0));
    ASSERT_TRUE(PhysicsECS::Script::SetCharacterPosition(m_World, m_Character, {-0.7, 0.02, 0.0}));
    RunSteps(2);
    EXPECT_NEAR(PlaceOnGround().x, -0.92, 0.01);
}

} // namespace
} // namespace GameEngine
