#include "ChangedRowsSince.h"
#include "PhysicsTestWorld.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SimulationClock.h"
#include "ECS/SystemScheduling.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "Mathematics/Quaternion.h"
#include "Memory/AllocationCountScope.h"
#include "Physics/PhysicsWorld.h"
#include "PhysicsECS/Components/BoxColliderShape.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "PhysicsECS/PhysicsScriptApi.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "PhysicsECS/Systems/PhysicsWorldHooks.h"
#include "PhysicsECS/Systems/RegisterPhysicsSystems.h"

#include <gtest/gtest.h>

#include <cmath>
#include <functional>
#include <numbers>
#include <optional>
#include <string>
#include <vector>

// Which pose of a character and of a loose body a system of the fixed step reads. The picture of a frame shows them between
// two steps, and a step must not see that: the result of a game would change with the frame rate.
namespace GameEngine
{
namespace
{

using Components::CharacterController;
using Components::PhysicsBody;
using Components::Transform;
using Components::WorldTransform;
using Mathematics::Quaternion;
using Mathematics::Vector3;
using Mathematics::WorldPosition;
using Physics::MotionType;
using PhysicsECS::PhysicsWorldService;

constexpr int kStepsPerSecond = 60;
constexpr float64 kStepSeconds = 1.0 / kStepsPerSecond;
constexpr float32 kWalkSpeed = 5.0f;
constexpr float32 kCrateHalf = 0.25f;
constexpr int kStepsUntilRest = 2 * kStepsPerSecond;

void ExpectNear(const WorldPosition& place, const WorldPosition& expected, const char* what)
{
    constexpr float64 kMicrometer = 1.0e-6;
    EXPECT_NEAR(place.X, expected.X, kMicrometer) << what;
    EXPECT_NEAR(place.Y, expected.Y, kMicrometer) << what;
    EXPECT_NEAR(place.Z, expected.Z, kMicrometer) << what;
}

class PoseInAStepTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        PhysicsECS::RegisterPhysicsWorldHooks(m_World);
        ECS::SystemScheduleBuilder builder;
        Engine::Renderer::AddEnableStateToSchedule(builder);
        Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
        builder.Add<TestUtils::StepScript>("StepScript", ECS::SystemPhase::Early, 0, {}, [this] { ++m_Steps; m_OnStep(); });
        PhysicsECS::AddPhysicsSystemsToSchedule(builder);
        builder.BuildAndRegisterWithWaves(m_Manager);
        AddGround();
    }

    void AddGround() { (void)AddBox({0.0, -0.5, 0.0}, MotionType::Static, Vector3(200.0f, 0.5f, 200.0f)); }
    ECS::EntityHandle AddEntity(const WorldPosition& at, ECS::EntityHandle parent = {})
    {
        const ECS::EntityHandle entity = m_World.CreateEntity();
        Transform transform{};
        transform.Position = at;
        m_World.AddComponentImmediate(entity, transform);
        m_World.AddComponentImmediate(entity, WorldTransform{});
        if (parent.IsValid())
            m_World.AddComponentImmediate(entity, Components::Parent{parent});
        return entity;
    }

    ECS::EntityHandle AddBox(const WorldPosition& at, MotionType motionType, const Vector3& halfExtents,
                             ECS::EntityHandle parent = {})
    {
        const ECS::EntityHandle box = AddEntity(at, parent);
        PhysicsBody body{};
        body.motionType = motionType;
        m_World.AddComponentImmediate(box, body);
        m_World.AddComponentImmediate(box, Components::PhysicsCollider{});
        m_World.AddComponentImmediate(box, Components::BoxColliderShape{halfExtents.x, halfExtents.y, halfExtents.z});
        return box;
    }
    ECS::EntityHandle AddCrate(const WorldPosition& at, ECS::EntityHandle parent = {})
    {
        return AddBox(at, MotionType::Dynamic, Vector3(kCrateHalf, kCrateHalf, kCrateHalf), parent);
    }

    ECS::EntityHandle AddWalker(const WorldPosition& at, float32 speed = kWalkSpeed)
    {
        const ECS::EntityHandle walker = AddEntity(at);
        CharacterController controller{};
        controller.desiredVelocityX = speed;
        m_World.AddComponentImmediate(walker, controller);
        return walker;
    }

    void RunFrame(float64 steps)
    {
        TestUtils::RunScheduledFrame(m_World, m_Manager, static_cast<float32>(steps * kStepSeconds));
    }

    /// Runs frames of one step, and then one of a half. So the picture is half a step behind, and each later frame of half a
    /// step has no step or one.
    void RunUntilThePictureIsBetweenTwoSteps(int steps)
    {
        for (int step = 0; step < steps; ++step)
            RunFrame(1.0);
        RunFrame(0.5);
    }

    /// A frame writes a place and a turn. The place stays for its first step, and the turn for each one.
    void WriteThemInAFrameOfThreeSteps(const std::vector<ECS::EntityHandle>& entities);

    bool IsFirstStepOfFrame() const { return m_World.GetSimulationClock().GetStepInFrame() == 1u; }
    bool HasPhysicsPose(ECS::EntityHandle entity) const
    {
        const auto* body = m_World.GetComponent<PhysicsBody>(entity);
        const auto* controller = m_World.GetComponent<CharacterController>(entity);
        return body ? body->initialized : controller && controller->initialized;
    }
    /// After the last step.
    Physics::Transform PhysicsPoseOf(ECS::EntityHandle entity) const
    {
        const Physics::PhysicsWorld& physics = PhysicsWorldService::Get();
        const auto* body = m_World.GetComponent<PhysicsBody>(entity);
        return body ? physics.GetBodyTransform(body->body)
                    : physics.GetCharacterTransform(m_World.GetComponent<CharacterController>(entity)->character);
    }
    /// As a script does it that reads a Transform, changes it and sets it back.
    void Turn(ECS::EntityHandle entity, float32 radians)
    {
        Transform& transform = *m_World.GetComponentForWrite<Transform>(entity);
        transform = Transform::FromTRS(transform.Position, Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), radians), transform.GetScale());
    }
    /// About the up axis, in radians.
    static float64 TurnOf(const Quaternion& rotation)
    {
        const Vector3 ahead = rotation.Rotate(Vector3(0.0f, 0.0f, 1.0f));
        return std::atan2(static_cast<float64>(ahead.x), static_cast<float64>(ahead.z));
    }
    const Transform& TransformOf(ECS::EntityHandle entity) const { return *m_World.GetComponent<Transform>(entity); }
    const WorldTransform& WorldTransformOf(ECS::EntityHandle entity) const
    {
        return *m_World.GetComponent<WorldTransform>(entity);
    }

    TestUtils::ScopedPhysicsWorldService m_Physics{TestUtils::SmallDeterministicSettings()};
    ECS::World m_World;
    int m_Steps = 0;
    /// What a script does in each step, before the physics.
    std::function<void()> m_OnStep = [] {};

private:
    ECS::SystemManager m_Manager;
};

/// A machine that draws so many frames in a second, or a server without a picture.
struct Machine
{
    int FramesPerSecond = kStepsPerSecond;
    bool IsHeadless = false;
};

class PoseAtAFrameRateTest : public PoseInAStepTest, public ::testing::WithParamInterface<Machine>
{
protected:
    /// `onFrame` is a frame system: it writes after the last picture and before the steps.
    void RunSteps(int steps, const std::function<void()>& onFrame = [] {})
    {
        m_World.SetHeadless(GetParam().IsHeadless);
        while (m_Steps < steps)
        {
            onFrame();
            RunFrame(static_cast<float64>(kStepsPerSecond) / GetParam().FramesPerSecond);
        }
    }

    /// In each step from now on, both are read at their places after the last step, and the line and the height come in the step in
    /// which they are there. `inStep` runs after that.
    void WatchBothOnTheirWay(const std::function<void()>& inStep = [] {})
    {
        m_Walker = AddWalker({});
        m_Crate = AddCrate({0.0, 20.0, 50.0});
        m_OnStep = [this, inStep]
        {
            if (m_StepOfTheLine == 0 && TransformOf(m_Walker).Position.X > kLine)
                m_StepOfTheLine = m_Steps;
            if (m_StepOfTheHeight == 0 && TransformOf(m_Crate).Position.Y < kHeight)
                m_StepOfTheHeight = m_Steps;
            if (HasPhysicsPose(m_Walker) && HasPhysicsPose(m_Crate) && !HasFailure())
            {
                SCOPED_TRACE("step " + std::to_string(m_Steps));
                for (const ECS::EntityHandle entity : {m_Walker, m_Crate})
                {
                    const WorldPosition place = PhysicsPoseOf(entity).position;
                    const float64 z = IsFirstStepOfFrame() ? m_ZOfTheFrame.value_or(place.Z) : place.Z;
                    ExpectNear(TransformOf(entity).Position, {place.X, place.Y, z},
                               entity == m_Walker ? "the character" : "the crate");
                }
                if (m_StepOfTheCrate == 0 && PhysicsPoseOf(m_Crate).position.Y < kHeight)
                    m_StepOfTheCrate = m_Steps;
            }
            inStep();
        };
    }
    void ExpectTheSameSteps() const
    {
        EXPECT_EQ(m_StepOfTheLine, 25);
        EXPECT_GT(m_StepOfTheCrate, 0);
        EXPECT_EQ(m_StepOfTheHeight, m_StepOfTheCrate);
    }

    /// Between the places of the walker after 23 and after 24 steps.
    static constexpr float64 kLine = 1.96;
    static constexpr float64 kHeight = 10.0;

    ECS::EntityHandle m_Walker;
    ECS::EntityHandle m_Crate;
    /// A script of the frame writes it into the places of both.
    std::optional<float64> m_ZOfTheFrame;

private:
    int m_StepOfTheLine = 0;
    int m_StepOfTheHeight = 0;
    int m_StepOfTheCrate = 0; ///< In which the physics has it below the height.
};

INSTANTIATE_TEST_SUITE_P(Machines, PoseAtAFrameRateTest,
                         ::testing::Values(Machine{20}, Machine{30}, Machine{60}, Machine{144}, Machine{20, true}, Machine{60, true}),
                         [](const ::testing::TestParamInfo<Machine>& info)
                         {
                             return "At" + std::to_string(info.param.FramesPerSecond) + "Frames" +
                                    (info.param.IsHeadless ? "WithoutAPicture" : "");
                         });

// A game slows him down behind the line, as in mud. The step in which it sees the line must not change with the machine.
TEST_P(PoseAtAFrameRateTest, AStepSeesTheLineInTheSameStep)
{
    ASSERT_NO_FATAL_FAILURE(WatchBothOnTheirWay());
    RunSteps(120);
    ExpectTheSameSteps();
}

TEST_P(PoseAtAFrameRateTest, AStepReadsThePosesAfterTheLastStep)
{
    m_World.SetHeadless(GetParam().IsHeadless);
    const ECS::EntityHandle walker = AddWalker({});
    const ECS::EntityHandle crate = AddCrate({0.0, 20.0, 50.0});
    int stepsRead = 0;
    m_OnStep = [&]
    {
        if (!HasPhysicsPose(walker) || !HasPhysicsPose(crate) || HasFailure())
            return;
        ++stepsRead;
        SCOPED_TRACE("step " + std::to_string(m_Steps));
        ExpectNear(TransformOf(walker).Position, PhysicsPoseOf(walker).position, "the Transform of the character");
        ExpectNear(WorldTransformOf(walker).Position, PhysicsPoseOf(walker).position, "the WorldTransform of the character");
        ExpectNear(TransformOf(crate).Position, PhysicsPoseOf(crate).position, "the Transform of the crate");
        ExpectNear(WorldTransformOf(crate).Position, PhysicsPoseOf(crate).position, "the WorldTransform of the crate");
    };
    while (m_Steps < 60)
        RunFrame(static_cast<float64>(kStepsPerSecond) / GetParam().FramesPerSecond);
    EXPECT_GT(stepsRead, 50);
}

// A game with a mouse: in each frame a script turns the character to where the player looks, and the step moves it.
TEST_P(PoseAtAFrameRateTest, AGameThatTurnsThemInAFrameSeesTheirPlacesInTheStep)
{
    float32 turn = 0.0f;
    ASSERT_NO_FATAL_FAILURE(WatchBothOnTheirWay(
        [&]
        {
            for (const ECS::EntityHandle entity : {m_Walker, m_Crate})
                EXPECT_NEAR(TurnOf(TransformOf(entity).GetRotation()), turn, 1.0e-4) << "the turn of the frame";
        }));
    RunSteps(120,
             [&]
             {
                 turn = 0.5f + 0.01f * static_cast<float32>(m_Steps);
                 Turn(m_Walker, turn);
                 Turn(m_Crate, turn);
             });
    ExpectTheSameSteps();
}

TEST_P(PoseAtAFrameRateTest, AGameThatScalesThemInAFrameSeesTheirPlacesInTheStep)
{
    float32 scale = 1.0f;
    ASSERT_NO_FATAL_FAILURE(WatchBothOnTheirWay(
        [&]
        {
            for (const ECS::EntityHandle entity : {m_Walker, m_Crate})
                EXPECT_NEAR(TransformOf(entity).GetScale().y, scale, 1.0e-4f);
        }));
    RunSteps(120,
             [&]
             {
                 scale = 1.0f + 0.01f * static_cast<float32>(m_Steps);
                 for (const ECS::EntityHandle entity : {m_Walker, m_Crate})
                 {
                     Transform& transform = *m_World.GetComponentForWrite<Transform>(entity);
                     transform = Transform::FromTRS(transform.Position, transform.GetRotation(), Vector3(scale, scale, scale));
                 }
             });
    ExpectTheSameSteps();
}

// It holds them on a plane: it writes one axis of the place, for the first step. The others are those of the last step in each one.
TEST_P(PoseAtAFrameRateTest, AGameThatHoldsThemOnAPlaneInAFrameSeesTheirWayInTheStep)
{
    m_ZOfTheFrame = 0.25;
    ASSERT_NO_FATAL_FAILURE(WatchBothOnTheirWay());
    RunSteps(120,
             [&]
             {
                 // The physics makes it at the place that it has then.
                 for (const ECS::EntityHandle entity : {m_Walker, m_Crate})
                     if (HasPhysicsPose(entity))
                         m_World.GetComponentForWrite<Transform>(entity)->Position.Z = *m_ZOfTheFrame;
             });
    ExpectTheSameSteps();
}

// What a step writes there is gone in the next step, also in a frame of several steps.
TEST_P(PoseAtAFrameRateTest, AGameThatTurnsThemInAStepSeesTheirPlacesInTheNextOne)
{
    ASSERT_NO_FATAL_FAILURE(WatchBothOnTheirWay(
        [&]
        {
            for (const ECS::EntityHandle entity : {m_Walker, m_Crate})
            {
                // The physics makes it in the turn that it has then.
                if (!HasPhysicsPose(entity))
                    continue;
                EXPECT_NEAR(TurnOf(TransformOf(entity).GetRotation()), 0.0, 1.0e-4) << "the physics did not turn it";
                Turn(entity, 1.0f);
            }
        }));
    RunSteps(120);
    ExpectTheSameSteps();
}

// The other way round: a script of the frame writes only the place, and the physics turns both.
TEST_P(PoseAtAFrameRateTest, AGameThatPlacesThemInAFrameSeesTheirTurnsInTheStep)
{
    const ECS::EntityHandle walker = AddWalker({}, 0.0f);
    const ECS::EntityHandle crate = AddCrate({0.0, 20.0, 50.0});
    m_World.GetComponentForWrite<PhysicsBody>(crate)->angularVelocityY = 3.0f;
    const WorldPosition place{7.0, 8.0, 9.0};
    int stepsRead = 0;
    m_OnStep = [&]
    {
        if (HasPhysicsPose(walker) && HasPhysicsPose(crate) && !HasFailure())
        {
            ++stepsRead;
            SCOPED_TRACE("step " + std::to_string(m_Steps));
            for (const ECS::EntityHandle entity : {walker, crate})
            {
                ExpectNear(TransformOf(entity).Position, IsFirstStepOfFrame() ? place : PhysicsPoseOf(entity).position, "the place");
                EXPECT_NEAR(TurnOf(TransformOf(entity).GetRotation()), TurnOf(PhysicsPoseOf(entity).rotation), 1.0e-4);
            }
        }
        m_World.GetComponentForWrite<CharacterController>(walker)->animationTurn = 0.05f;
    };
    RunSteps(40,
             [&]
             {
                 for (const ECS::EntityHandle entity : {walker, crate})
                     m_World.GetComponentForWrite<Transform>(entity)->Position = place;
             });
    EXPECT_GT(stepsRead, 30);
    EXPECT_GT(std::abs(TurnOf(PhysicsPoseOf(walker).rotation)), 0.5);
    EXPECT_GT(std::abs(TurnOf(PhysicsPoseOf(crate).rotation)), 0.5);
}

// It writes the pose of the physics itself, so the next step goes on from there.
TEST_F(PoseInAStepTest, ACharacterThatAStepMovedGoesOnFromItsNewPlace)
{
    const ECS::EntityHandle walker = AddWalker({});
    RunUntilThePictureIsBetweenTwoSteps(10);

    const WorldPosition place{30.0, 0.0, 9.0};
    const int moveIn = m_Steps + 1;
    m_OnStep = [&]
    {
        if (m_Steps == moveIn)
            ASSERT_TRUE(PhysicsECS::Script::SetCharacterPosition(m_World, walker, place));
        else
            EXPECT_NEAR(TransformOf(walker).Position.X, place.X + (m_Steps - moveIn) * static_cast<float64>(kWalkSpeed) * kStepSeconds, 1.0e-3);
    };
    RunFrame(3.0);
    EXPECT_EQ(m_Steps, moveIn + 2);
}

void PoseInAStepTest::WriteThemInAFrameOfThreeSteps(const std::vector<ECS::EntityHandle>& entities)
{
    const WorldPosition place{7.0, 8.0, 9.0};
    for (const ECS::EntityHandle entity : entities)
    {
        Turn(entity, 1.0f);
        m_World.GetComponentForWrite<Transform>(entity)->Position = place;
    }
    const int stepsBefore = m_Steps;
    m_OnStep = [&]
    {
        for (const ECS::EntityHandle entity : entities)
        {
            ExpectNear(TransformOf(entity).Position, IsFirstStepOfFrame() ? place : PhysicsPoseOf(entity).position, "the place");
            EXPECT_NEAR(TurnOf(TransformOf(entity).GetRotation()), 1.0, 1.0e-4);
        }
    };
    RunFrame(3.0);
    EXPECT_EQ(m_Steps, stepsBefore + 3);
}

TEST_F(PoseInAStepTest, APlaceOfTheFrameStaysForTheFirstStepAndATurnForEachOne)
{
    const std::vector<ECS::EntityHandle> moving{AddWalker({}), AddCrate({0.0, 20.0, 50.0})};
    RunUntilThePictureIsBetweenTwoSteps(10);
    WriteThemInAFrameOfThreeSteps(moving);
}

// No other thing moves, because a mark is for all rows of a chunk. So the second step finds them only by the mark of the first one.
TEST_F(PoseInAStepTest, APlaceAndATurnOfTheFrameStayAsLongForThingsAtRest)
{
    const std::vector<ECS::EntityHandle> atRest{AddWalker({}, 0.0f), AddCrate({0.0, kCrateHalf, 5.0})};
    RunUntilThePictureIsBetweenTwoSteps(kStepsUntilRest);
    WriteThemInAFrameOfThreeSteps(atRest);
}

// The step writes just what the physics holds, so the writeback has nothing to write. The look is there again, and marked.
TEST_F(PoseInAStepTest, ALookComesBackAfterAStepWroteTheTurnOfThePhysics)
{
    const std::vector<ECS::EntityHandle> entities{AddWalker({}, 0.0f), AddCrate({0.0, kCrateHalf, 5.0})};
    RunUntilThePictureIsBetweenTwoSteps(kStepsUntilRest);
    constexpr float64 kLook = 1.0;
    std::vector<Transform> atRest;
    for (const ECS::EntityHandle entity : entities)
    {
        atRest.push_back(TransformOf(entity));
        Turn(entity, static_cast<float32>(kLook));
    }
    const int firstStep = m_Steps + 1;
    uint64 versionOfWrites = 0u;
    m_OnStep = [&]
    {
        for (size_t index = 0u; index < entities.size(); ++index)
        {
            SCOPED_TRACE(index == 0u ? "the character" : "the crate");
            EXPECT_NEAR(TurnOf(TransformOf(entities[index]).GetRotation()), kLook, 1.0e-4);
            if (m_Steps != firstStep)
                EXPECT_GT(m_World.GetEntityColumnVersion(entities[index], ECS::GetComponentTypeId<Transform>()), versionOfWrites)
                    << "no reader of the changes sees it";
            *m_World.GetComponentForWrite<Transform>(entities[index]) = atRest[index];
        }
        versionOfWrites = m_World.GetGlobalSystemVersion();
    };
    RunFrame(3.0);
    EXPECT_EQ(m_Steps, firstStep + 2);
}

// A step ends the scene and begins another one. The first character of it has the handle of the old one.
TEST_F(PoseInAStepTest, ANewCharacterDoesNotGetTheLookOfAnOldOne)
{
    const ECS::EntityHandle old = AddWalker({}, 0.0f);
    RunUntilThePictureIsBetweenTwoSteps(10);
    Turn(old, 1.0f);
    const int firstStep = m_Steps + 1;
    m_OnStep = [&]
    {
        if (m_Steps == firstStep)
        {
            m_World.Clear();
            AddGround();
            ASSERT_EQ(AddWalker({}, 0.0f), old) << "it has another handle";
            return;
        }
        EXPECT_NEAR(TurnOf(TransformOf(old).GetRotation()), 0.0, 1.0e-4);
    };
    RunFrame(3.0);
    EXPECT_EQ(m_Steps, firstStep + 2);
}

// He stands, so nothing else marks him. The scale of the first step stays, and so does the look.
TEST_F(PoseInAStepTest, ALookOfTheFrameStaysForACharacterThatStands)
{
    const ECS::EntityHandle walker = AddWalker({}, 0.0f);
    for (int frame = 0; frame < 60; ++frame)
        RunFrame(1.0);

    constexpr float64 kLook = 1.0;
    constexpr float32 kScale = 2.0f;
    Turn(walker, static_cast<float32>(kLook));
    const int firstStep = m_Steps + 1;
    m_OnStep = [&]
    {
        EXPECT_NEAR(TurnOf(TransformOf(walker).GetRotation()), kLook, 1.0e-4);
        EXPECT_NEAR(TransformOf(walker).GetScale().x, m_Steps == firstStep ? 1.0f : kScale, 1.0e-4f);
        if (m_Steps != firstStep)
            return;
        Transform& transform = *m_World.GetComponentForWrite<Transform>(walker);
        transform = Transform::FromTRS(transform.Position, transform.GetRotation(), Vector3(kScale, kScale, kScale));
    };
    RunFrame(3.0);
    EXPECT_EQ(m_Steps, firstStep + 2);
}

// The physics turns him with the table in each step. He still walks where the player looks.
TEST_F(PoseInAStepTest, ALookOfTheFrameStaysForItsStepsOnATurntable)
{
    constexpr float32 kTurnInAStep = 0.02f;
    const ECS::EntityHandle table = AddBox({50.0, 0.2, 0.0}, MotionType::Kinematic, Vector3(4.0f, 0.2f, 4.0f));
    const ECS::EntityHandle rider = AddEntity({50.0, 0.4, 0.0});
    m_World.AddComponentImmediate(rider, CharacterController{});
    const auto turnTheTable = [&] { Turn(table, kTurnInAStep * static_cast<float32>(m_Steps)); };
    m_OnStep = turnTheTable;
    RunUntilThePictureIsBetweenTwoSteps(30);
    ASSERT_GT(TurnOf(PhysicsPoseOf(rider).rotation), 0.1) << "the table does not turn him";

    constexpr float64 kLook = -1.0;
    Turn(rider, static_cast<float32>(kLook));
    m_OnStep = [&]
    {
        EXPECT_NEAR(TurnOf(TransformOf(rider).GetRotation()), kLook, 1.0e-4);
        turnTheTable();
    };
    const int stepsBefore = m_Steps;
    RunFrame(3.0);
    EXPECT_EQ(m_Steps, stepsBefore + 3);
}

TEST_F(PoseInAStepTest, ACharacterThatAFrameMovedIsAtItsNewPlaceInTheStep)
{
    const ECS::EntityHandle walker = AddWalker({});
    RunUntilThePictureIsBetweenTwoSteps(10);

    const WorldPosition place{30.0, 0.0, 9.0};
    ASSERT_TRUE(PhysicsECS::Script::SetCharacterPosition(m_World, walker, place));
    const int stepsBefore = m_Steps;
    m_OnStep = [&] { EXPECT_EQ(TransformOf(walker).Position, place); };
    RunFrame(0.5);
    EXPECT_EQ(m_Steps, stepsBefore + 1);
}

// It stood until now, and a script of the frame gives it a speed. No writeback runs between its first step and the next one.
TEST_F(PoseInAStepTest, AStepReadsACharacterThatStartsInALongFrame)
{
    const ECS::EntityHandle walker = AddWalker({}, 0.0f);
    for (int frame = 0; frame < 60; ++frame)
        RunFrame(1.0);

    m_World.GetComponentForWrite<CharacterController>(walker)->desiredVelocityX = kWalkSpeed;
    int stepsOnItsWay = 0;
    m_OnStep = [&]
    {
        stepsOnItsWay += PhysicsPoseOf(walker).position.X > 0.05 ? 1 : 0;
        ExpectNear(TransformOf(walker).Position, PhysicsPoseOf(walker).position, "the walker");
    };
    RunFrame(3.0);
    EXPECT_EQ(stepsOnItsWay, 2);
}

// A frame makes the body before its first step, so no picture has written the crate yet. The turn that it was spawned with is no
// look that a script gave it.
TEST_F(PoseInAStepTest, AStepReadsTheTurnOfANewCrateThatSpins)
{
    RunUntilThePictureIsBetweenTwoSteps(10);
    constexpr float64 kSpawnTurn = 1.0;
    const ECS::EntityHandle crate = AddCrate({0.0, 20.0, 50.0});
    Turn(crate, static_cast<float32>(kSpawnTurn));
    m_World.GetComponentForWrite<PhysicsBody>(crate)->angularVelocityY = 3.0f;
    int laterSteps = 0;
    m_OnStep = [&]
    {
        if (IsFirstStepOfFrame())
            return;
        ++laterSteps;
        const float64 turn = TurnOf(PhysicsPoseOf(crate).rotation);
        EXPECT_GT(std::abs(turn - kSpawnTurn), 0.02) << "it does not spin";
        EXPECT_NEAR(TurnOf(TransformOf(crate).GetRotation()), turn, 1.0e-4);
    };
    RunFrame(3.0);
    EXPECT_EQ(laterSteps, 2);
}

// No picture has shown it yet.
TEST_F(PoseInAStepTest, AStepReadsACrateThatTheLastStepOfTheFrameMade)
{
    ECS::EntityHandle crate;
    int stepsWithIt = 0;
    m_OnStep = [&]
    {
        if (!crate.IsValid())
        {
            crate = AddCrate({0.0, 20.0, 50.0});
            return;
        }
        ++stepsWithIt;
        EXPECT_LT(TransformOf(crate).Position.Y, 20.0);
        ExpectNear(TransformOf(crate).Position, PhysicsPoseOf(crate).position, "the crate");
    };
    RunFrame(3.0);
    EXPECT_EQ(stepsWithIt, 2);
}

/// A crate that falls is switched off in a step, and comes back some steps later.
class SwitchedOffBodyTest : public PoseInAStepTest
{
protected:
    void SwitchOffInAStep()
    {
        m_Crate = AddCrate({0.0, 20.0, 50.0});
        RunUntilThePictureIsBetweenTwoSteps(30);
        m_PoseAfterLastStep = PhysicsPoseOf(m_Crate).position;
        m_OnStep = [this] { m_World.SetEntityEnabledImmediate(m_Crate, false); };
        RunFrame(0.5);
        m_OnStep = [] {};
        RunFrame(3.0);
    }
    /// In a step, before the physics.
    void SwitchOnInAStep()
    {
        m_OnStep = [this] { m_World.SetEntityEnabledImmediate(m_Crate, true); };
        RunFrame(1.0);
        ASSERT_TRUE(HasPhysicsPose(m_Crate));
    }
    /// It starts at rest, so its first step is so short.
    static constexpr float64 kFirstStepMeters = 0.01;

    ECS::EntityHandle m_Crate;
    WorldPosition m_PoseAfterLastStep;
};

TEST_F(SwitchedOffBodyTest, ItComesBackWhereItsLastStepLeftIt)
{
    ASSERT_NO_FATAL_FAILURE(SwitchOffInAStep());
    ASSERT_NO_FATAL_FAILURE(SwitchOnInAStep());
    EXPECT_NEAR(PhysicsPoseOf(m_Crate).position.Y, m_PoseAfterLastStep.Y, kFirstStepMeters);
}

TEST_F(SwitchedOffBodyTest, ItComesBackWhereAScriptPutItMeanwhile)
{
    ASSERT_NO_FATAL_FAILURE(SwitchOffInAStep());
    const WorldPosition place{3.0, 30.0, 40.0};
    m_World.GetComponentForWrite<Transform>(m_Crate)->Position = place;
    RunFrame(3.0);
    ASSERT_NO_FATAL_FAILURE(SwitchOnInAStep());
    EXPECT_NEAR(PhysicsPoseOf(m_Crate).position.X, place.X, 1.0e-6);
    EXPECT_NEAR(PhysicsPoseOf(m_Crate).position.Y, place.Y, kFirstStepMeters);
}

// A step reads the pose of a child with ComputeWorldPose, which goes up the Transforms.
TEST_F(PoseInAStepTest, AStepReadsAWeaponInTheHandAtTheStepOfItsCharacter)
{
    const ECS::EntityHandle walker = AddWalker({});
    const WorldPosition grip{0.3, 1.2, 0.4};
    const ECS::EntityHandle hand = AddEntity(grip, walker);
    const ECS::EntityHandle blade = AddEntity({0.0, 0.0, 1.0}, hand);
    RunUntilThePictureIsBetweenTwoSteps(10);

    const int stepsBefore = m_Steps;
    m_OnStep = [&]
    {
        const WorldPosition feet = PhysicsPoseOf(walker).position;
        ExpectNear(Components::ComputeWorldPose(m_World, blade).Position,
                   {feet.X + grip.X, feet.Y + grip.Y, feet.Z + grip.Z + 1.0}, "the blade");
    };
    RunFrame(0.5);
    RunFrame(3.0);
    EXPECT_EQ(m_Steps, stepsBefore + 4);
}

// Its Transform is below the parent, which stands turned.
TEST_F(PoseInAStepTest, AStepReadsALooseBodyUnderAParent)
{
    const ECS::EntityHandle cart = AddEntity({});
    *m_World.GetComponentForWrite<Transform>(cart) = Transform::FromTRS(
        WorldPosition{5.0, 0.0, 5.0}, Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), 0.5f * std::numbers::pi_v<float32>),
        Vector3(1.0f, 1.0f, 1.0f));
    const ECS::EntityHandle crate = AddCrate({2.0, 20.0, 0.0}, cart);
    RunUntilThePictureIsBetweenTwoSteps(10);

    m_OnStep = [&]
    {
        const WorldPosition place = PhysicsPoseOf(crate).position;
        constexpr float64 kRounding = 1.0e-5;
        EXPECT_NEAR(Components::ComputeWorldPose(m_World, crate).Position.Y, place.Y, kRounding);
        EXPECT_NEAR(TransformOf(crate).Position.X, 2.0, kRounding) << "it falls straight down";
        EXPECT_NEAR(WorldTransformOf(crate).Position.Y, place.Y, kRounding);
    };
    RunFrame(0.5);
    RunFrame(3.0);
}

TEST_F(PoseInAStepTest, ThingsAtRestGetNoWrite)
{
    for (int index = 0; index < 4; ++index)
    {
        (void)AddWalker({3.0 * index, 0.0, 0.0}, 0.0f);
        (void)AddCrate({3.0 * index, kCrateHalf, 5.0});
    }
    for (int frame = 0; frame < 120; ++frame)
        RunFrame(1.0);
    RunFrame(0.5);

    for (const float64 steps : {0.5, 1.0, 3.0})
    {
        SCOPED_TRACE(steps);
        const uint64 gate = m_World.GetGlobalSystemVersion();
        const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
        RunFrame(steps);
        EXPECT_EQ(allocations.Count(), 0u);
        EXPECT_TRUE(TestUtils::RowsChangedSince<Transform>(m_World, gate).empty());
        EXPECT_TRUE(TestUtils::RowsChangedSince<WorldTransform>(m_World, gate).empty());
    }
}

// The step puts the Transform back, and the picture of the same frame is between the last two steps again.
TEST_F(PoseInAStepTest, ThePictureStaysBetweenTheLastTwoSteps)
{
    const ECS::EntityHandle walker = AddWalker({});
    RunUntilThePictureIsBetweenTwoSteps(30);
    constexpr float64 kHalfAStep = 0.5 * static_cast<float64>(kWalkSpeed) * kStepSeconds;
    for (const float64 steps : {1.0, 3.0, 1.0})
    {
        const float64 drawnBefore = WorldTransformOf(walker).Position.X;
        RunFrame(steps);
        const float64 drawn = WorldTransformOf(walker).Position.X;
        EXPECT_NEAR(PhysicsPoseOf(walker).position.X - drawn, kHalfAStep, 1.0e-4);
        EXPECT_NEAR(drawn - drawnBefore, 2.0 * kHalfAStep * steps, 1.0e-4);
    }
}

} // namespace
} // namespace GameEngine
