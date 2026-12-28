#include <gtest/gtest.h>

#include "Animation/AnimationClip.h"
#include "Animation/AnimationGraph/AnimationGraphPlayer.h"
#include "Animation/AnimationGraph/AnimationGraphStore.h"
#include "Animation/Nodes/ClipPlayerNode.h"
#include "ChangedRowsSince.h"
#include "CharacterTestWorld.h"
#include "Components/Animation/Animator.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SystemScheduling.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/AnimationGraphSystem.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "Mathematics/Angle.h"
#include "Memory/AllocationCountScope.h"
#include "Physics/PhysicsWorld.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/PhysicsEntityEventCallbacks.h"
#include "PhysicsECS/PhysicsScriptApi.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "PhysicsECS/Systems/CharacterControllerSystem.h"
#include "PhysicsECS/Systems/CharacterControllerWritebackSystem.h"
#include "PhysicsECS/Systems/PhysicsInitSystem.h"
#include "PhysicsECS/Systems/PhysicsStepSystem.h"
#include "PhysicsECS/Systems/PhysicsWorldHooks.h"
#include "PhysicsECS/Systems/RegisterPhysicsSystems.h"
#include "PhysicsTestWorld.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <memory>
#include <vector>

namespace
{
using namespace GameEngine::Physics;
using GameEngine::TestUtils::AddSlopePlane;
using GameEngine::TestUtils::RunScheduledFrame;
using GameEngine::TestUtils::ScopedPhysicsWorldService;
using GameEngine::TestUtils::SmallDeterministicSettings;
using GameEngine::TestUtils::StandingCapsule;
using GameEngine::TestUtils::StepWalking;

static BodyHandle AddGroundPlane(PhysicsWorld& world)
{
    PlaneShapeDef plane{};
    plane.normal = Vector3(0.0f, 1.0f, 0.0f);
    plane.d = 0.0f;
    plane.halfExtent = 2000.0f;
    const ShapeHandle shape = world.CreateShape(plane);
    EXPECT_TRUE(shape.IsValid());
    BodySettings ground{};
    ground.shape = shape;
    ground.motionType = MotionType::Static;
    ground.layer = Layers::Static;
    return world.CreateBody(ground);
}

// The schedule of a frame with physics: the transform hierarchy, then the physics systems.
static void AddPhysicsFrame(GameEngine::ECS::SystemManager& manager)
{
    GameEngine::ECS::SystemScheduleBuilder builder;
    GameEngine::Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
    GameEngine::PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    builder.BuildAndRegisterWithWaves(manager);
}

// An entity at `position` with an unturned Transform, its WorldTransform and `controller`.
static GameEngine::ECS::EntityHandle AddCharacterEntity(GameEngine::ECS::World& world, const WorldPosition& position,
                                                        const GameEngine::Components::CharacterController& controller)
{
    const auto pose = GameEngine::Components::Transform::FromTRS(position, GameEngine::Mathematics::Quaternion::Identity(),
                                                                 GameEngine::Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    GameEngine::Components::WorldTransform worldPose{};
    worldPose.Position = pose.Position;
    worldPose.Basis = pose.Basis;
    const auto entity = world.CreateEntity();
    world.AddComponentImmediate(entity, pose);
    world.AddComponentImmediate(entity, worldPose);
    world.AddComponentImmediate(entity, controller);
    return entity;
}

// The entity's place: its Transform's position, or its WorldTransform's when it has no Transform.
static WorldPosition PlaceOf(const GameEngine::ECS::World& world, GameEngine::ECS::EntityHandle entity)
{
    if (const auto* transform = world.GetComponent<GameEngine::Components::Transform>(entity))
        return transform->Position;
    return world.GetComponent<GameEngine::Components::WorldTransform>(entity)->Position;
}

static void StepSeconds(PhysicsWorld& world, float32 seconds)
{
    constexpr float32 dt = 1.0f / 60.0f;
    const int steps = static_cast<int>(seconds / dt);
    for (int i = 0; i < steps; ++i)
        world.Step(dt, 1);
}

} // namespace

TEST(CharacterController, KinematicLandsOnPlaneAndReportsGrounded)
{
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    ASSERT_TRUE(AddGroundPlane(world).IsValid());

    const CharacterHandle ch = world.CreateCharacter(StandingCapsule(Vector3(0.0f, 3.0f, 0.0f)));
    ASSERT_TRUE(ch.IsValid());

    StepSeconds(world, 2.0f);

    const Transform t = world.GetCharacterTransform(ch);
    EXPECT_LT(t.position.Y, 0.2f);
    EXPECT_GT(t.position.Y, -0.05f);
    EXPECT_TRUE(world.IsCharacterGrounded(ch));
}

TEST(CharacterController, KinematicLandsOnHeightField)
{
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);

    const uint32 N = 8;
    std::vector<float> samples(N * N, 10.0f);
    HeightFieldShapeDef hfDef;
    hfDef.Samples = samples;
    hfDef.SampleCount = N;
    hfDef.Offset = Vector3(-50.0f, 0.0f, -50.0f);
    hfDef.Scale = Vector3(100.0f / (N - 1), 1.0f, 100.0f / (N - 1));
    const ShapeHandle hfShape = world.CreateShape(hfDef);
    ASSERT_TRUE(hfShape.IsValid());

    BodySettings ground{};
    ground.shape = hfShape;
    ground.motionType = MotionType::Static;
    ground.layer = Layers::Static;
    ASSERT_TRUE(world.CreateBody(ground).IsValid());
    world.OptimizeBroadphase();

    const CharacterHandle ch = world.CreateCharacter(StandingCapsule(Vector3(0.0f, 20.0f, 0.0f)));
    ASSERT_TRUE(ch.IsValid());
    StepSeconds(world, 3.0f);

    const Transform t = world.GetCharacterTransform(ch);
    EXPECT_GT(t.position.Y, 9.5f) << "y=" << t.position.Y;
    EXPECT_LT(t.position.Y, 11.0f) << "y=" << t.position.Y;
    EXPECT_TRUE(world.IsCharacterGrounded(ch));
}

TEST(CharacterController, SteepSlopeIsNotGrounded)
{
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);

    const uint32 N = 8;
    std::vector<float> samples(N * N);
    const float tan60 = 1.7320508f;
    for (uint32 z = 0; z < N; ++z)
        for (uint32 x = 0; x < N; ++x)
            samples[z * N + x] = static_cast<float>(x) * tan60;

    HeightFieldShapeDef hfDef;
    hfDef.Samples = samples;
    hfDef.SampleCount = N;
    hfDef.Offset = Vector3(0.0f, 0.0f, 0.0f);
    hfDef.Scale = Vector3(1.0f, 1.0f, 1.0f);
    const ShapeHandle hfShape = world.CreateShape(hfDef);
    ASSERT_TRUE(hfShape.IsValid());
    BodySettings ground{};
    ground.shape = hfShape;
    ground.motionType = MotionType::Static;
    ground.layer = Layers::Static;
    ASSERT_TRUE(world.CreateBody(ground).IsValid());
    world.OptimizeBroadphase();

    // Surface at x=3 is y ≈ 5.2. Drop onto the ramp with a 45° walk limit.
    const CharacterHandle ch = world.CreateCharacter(StandingCapsule(Vector3(3.0f, 8.0f, 3.0f)));
    ASSERT_TRUE(ch.IsValid());
    StepSeconds(world, 2.0f);

    EXPECT_FALSE(world.IsCharacterGrounded(ch));
}

TEST(CharacterController, StepsUpOntoBox)
{
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    ASSERT_TRUE(AddGroundPlane(world).IsValid());

    BoxShapeDef box{};
    box.halfExtents = Vector3(10.0f, 0.1f, 2.0f);
    const ShapeHandle boxShape = world.CreateShape(box);
    ASSERT_TRUE(boxShape.IsValid());
    BodySettings step{};
    step.shape = boxShape;
    step.motionType = MotionType::Static;
    step.layer = Layers::Static;
    // Platform x in [0.8, 20.8], top at y = 0.2 so a 3 s walk stays on it.
    step.position = WorldPosition{10.8f, 0.1f, 0.0};
    ASSERT_TRUE(world.CreateBody(step).IsValid());

    CharacterSettings desc = StandingCapsule(Vector3(0.0f, 0.05f, 0.0f));
    desc.radius = 0.3f;
    desc.height = 1.2f;
    desc.maxStepHeight = 0.4f;
    const CharacterHandle ch = world.CreateCharacter(desc);
    ASSERT_TRUE(ch.IsValid());

    constexpr float32 dt = 1.0f / 60.0f;
    for (int i = 0; i < 180; ++i)
    {
        Vector3 v = world.GetCharacterLinearVelocity(ch);
        v.x = 2.0f;
        v.z = 0.0f;
        world.SetCharacterLinearVelocity(ch, v);
        world.Step(dt, 1);
    }

    const Transform t = world.GetCharacterTransform(ch);
    EXPECT_GT(t.position.X, 1.0f) << "x=" << t.position.X;
    EXPECT_GT(t.position.Y, 0.15f) << "y=" << t.position.Y << " x=" << t.position.X;
}

TEST(CharacterController, KinematicJumpsFromAGentleSlope)
{
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    ASSERT_TRUE(AddSlopePlane(world, 3.0f).IsValid());
    const CharacterHandle ch = world.CreateCharacter(StandingCapsule(Vector3(0.0f, 0.1f, 0.0f)));
    ASSERT_TRUE(ch.IsValid());
    StepWalking(world, ch, 0.0f, 1.0f);
    ASSERT_TRUE(world.IsCharacterGrounded(ch));
    const Transform start = world.GetCharacterTransform(ch);

    world.SetCharacterLinearVelocity(ch, Vector3(0.0f, 5.0f, 0.0f));
    StepWalking(world, ch, 0.0f, 0.3f);

    const Transform end = world.GetCharacterTransform(ch);
    EXPECT_GT(end.position.Y - start.position.Y, 0.8) << "y=" << end.position.Y;
}

TEST(CharacterController, KinematicInTheAirFallsWithGravity)
{
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    ASSERT_TRUE(AddSlopePlane(world, 3.0f).IsValid());
    const CharacterHandle ch = world.CreateCharacter(StandingCapsule(Vector3(0.0f, 10.0f, 0.0f)));
    ASSERT_TRUE(ch.IsValid());

    StepWalking(world, ch, 0.0f, 0.5f);

    const Transform t = world.GetCharacterTransform(ch);
    EXPECT_FALSE(world.IsCharacterGrounded(ch));
    EXPECT_NEAR(10.0 - t.position.Y, 0.5 * 9.81 * 0.5 * 0.5, 0.1) << "y=" << t.position.Y;
}

TEST(CharacterController, KinematicWalksUpAGentleSlope)
{
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    ASSERT_TRUE(AddSlopePlane(world, 3.0f).IsValid());
    const CharacterHandle ch = world.CreateCharacter(StandingCapsule(Vector3(0.0f, 0.1f, 0.0f)));
    ASSERT_TRUE(ch.IsValid());
    StepWalking(world, ch, 0.0f, 1.0f);
    const Transform start = world.GetCharacterTransform(ch);

    StepWalking(world, ch, 2.0f, 3.0f);

    const Transform end = world.GetCharacterTransform(ch);
    const double climbed = end.position.Y - start.position.Y;
    const double walked = end.position.X - start.position.X;
    EXPECT_GT(walked, 5.5) << "x=" << end.position.X;
    EXPECT_NEAR(climbed, walked * std::tan(GameEngine::Mathematics::ToRadians(3.0f)), 0.05) << "y=" << end.position.Y;
    EXPECT_TRUE(world.IsCharacterGrounded(ch));
}

TEST(CharacterController, KinematicWalksDownASlopeWithoutStepHeight)
{
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    ASSERT_TRUE(AddSlopePlane(world, 20.0f).IsValid());
    CharacterSettings desc = StandingCapsule(Vector3(0.0f, 0.1f, 0.0f));
    desc.maxStepHeight = 0.0f;
    const CharacterHandle ch = world.CreateCharacter(desc);
    ASSERT_TRUE(ch.IsValid());
    StepWalking(world, ch, 0.0f, 1.0f);
    ASSERT_TRUE(world.IsCharacterGrounded(ch));

    int groundedSteps = 0;
    for (int i = 0; i < 120; ++i)
    {
        StepWalking(world, ch, -2.0f, 1.0f / 60.0f);
        groundedSteps += world.IsCharacterGrounded(ch) ? 1 : 0;
    }

    EXPECT_GE(groundedSteps, 118);
}

TEST(CharacterController, ModeSwitchRecreates)
{
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    ASSERT_TRUE(AddGroundPlane(world).IsValid());

    CharacterHandle ch = world.CreateCharacter(StandingCapsule(Vector3(0.0f, 2.0f, 0.0f), CharacterMotor::Kinematic));
    ASSERT_TRUE(ch.IsValid());
    StepSeconds(world, 0.5f);
    ASSERT_TRUE(world.IsCharacterValid(ch));

    world.DestroyCharacter(ch);
    EXPECT_FALSE(world.IsCharacterValid(ch));

    ch = world.CreateCharacter(StandingCapsule(Vector3(0.0f, 2.0f, 0.0f), CharacterMotor::Dynamic));
    ASSERT_TRUE(ch.IsValid());
    StepSeconds(world, 1.5f);
    EXPECT_TRUE(world.IsCharacterValid(ch));
    const Transform t = world.GetCharacterTransform(ch);
    EXPECT_LT(t.position.Y, 2.0f);
}

TEST(CharacterController, InvalidCapsuleRejected)
{
    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    ASSERT_TRUE(world.CreateCharacter(StandingCapsule(Vector3(0.0f, 1.0f, 0.0f))).IsValid())
        << "a legal capsule must create, or this test cannot distinguish reject from a stub";

    CharacterSettings s = StandingCapsule(Vector3(0.0f, 1.0f, 0.0f));
    s.height = 0.5f;
    s.radius = 0.4f;
    EXPECT_FALSE(world.CreateCharacter(s).IsValid());
}

TEST(CharacterController, EcsWritebackAndPhysicsBodyRefusal)
{
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = GameEngine::PhysicsECS::PhysicsWorldService::Get();
    ASSERT_TRUE(AddGroundPlane(pw).IsValid());

    GameEngine::ECS::World world;
    GameEngine::PhysicsECS::RegisterPhysicsWorldHooks(world);
    world.EnableComponentDirtyFeed(GameEngine::ECS::GetComponentTypeId<WorldTransform>());

    Transform pose = Transform::FromTRS(
        GameEngine::Mathematics::WorldPosition{0.0, 3.0, 0.0},
        GameEngine::Mathematics::Quaternion::Identity(),
        GameEngine::Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    WorldTransform wt{};
    wt.Position = pose.Position;
    wt.Basis = pose.Basis;

    auto e = world.CreateEntity();
    world.AddComponentImmediate<Transform>(e, pose);
    world.AddComponentImmediate<WorldTransform>(e, wt);
    world.AddComponentImmediate<CharacterController>(e, CharacterController{});

    GameEngine::PhysicsECS::CharacterControllerSystem init;
    GameEngine::PhysicsECS::PhysicsStepSystem step;
    GameEngine::PhysicsECS::CharacterControllerWritebackSystem writeback;

    constexpr float32 dt = 1.0f / 60.0f;
    for (int i = 0; i < 120; ++i)
    {
        init.Update(world, dt);
        step.Update(world, dt);
        writeback.Update(world, dt);
    }

    const auto* cc = world.GetComponent<CharacterController>(e);
    ASSERT_NE(cc, nullptr);
    EXPECT_TRUE(cc->initialized);
    EXPECT_TRUE(pw.IsCharacterValid(cc->character));
    EXPECT_TRUE(cc->grounded);
    const auto* t = world.GetComponent<Transform>(e);
    ASSERT_NE(t, nullptr);
    EXPECT_LT(t->GetPosition().Y, 0.2);

    auto blocked = world.CreateEntity();
    world.AddComponentImmediate<Transform>(blocked, pose);
    world.AddComponentImmediate<WorldTransform>(blocked, wt);
    world.AddComponentImmediate<PhysicsBody>(blocked, PhysicsBody{});
    world.AddComponentImmediate<CharacterController>(blocked, CharacterController{});
    init.Update(world, dt);
    const auto* blockedCc = world.GetComponent<CharacterController>(blocked);
    ASSERT_NE(blockedCc, nullptr);
    EXPECT_FALSE(blockedCc->initialized);
    EXPECT_TRUE(blockedCc->refusedBecausePhysicsBody);
    EXPECT_FALSE(pw.IsCharacterValid(blockedCc->character));
}

// A character 300 km from the origin walks at 1 m/s for 600 steps of 1/60 s.
// Its double position ends exactly 10 m from where it started.
TEST(CharacterController, CharacterFarFromTheOriginWalksAnExactDistance)
{
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;
    constexpr double kStartX = 300000.0;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = GameEngine::PhysicsECS::PhysicsWorldService::Get();
    BoxShapeDef groundBox{};
    groundBox.halfExtents = Vector3(100.0f, 0.5f, 100.0f);
    BodySettings ground{};
    ground.shape = pw.CreateShape(groundBox);
    ground.motionType = MotionType::Static;
    ground.layer = Layers::Static;
    ground.position = WorldPosition{kStartX, -0.5, 0.0};
    ASSERT_TRUE(pw.CreateBody(ground).IsValid());

    GameEngine::ECS::World world;
    GameEngine::PhysicsECS::RegisterPhysicsWorldHooks(world);
    const Transform pose = Transform::FromTRS(WorldPosition{kStartX, 0.05, 0.0},
                                              GameEngine::Mathematics::Quaternion::Identity(),
                                              GameEngine::Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    WorldTransform wt{};
    wt.Position = pose.Position;
    wt.Basis = pose.Basis;
    CharacterController cc{};
    cc.desiredVelocityX = 1.0f;
    auto e = world.CreateEntity();
    world.AddComponentImmediate<Transform>(e, pose);
    world.AddComponentImmediate<WorldTransform>(e, wt);
    world.AddComponentImmediate<CharacterController>(e, cc);

    GameEngine::PhysicsECS::CharacterControllerSystem motor;
    GameEngine::PhysicsECS::PhysicsStepSystem step;
    GameEngine::PhysicsECS::CharacterControllerWritebackSystem writeback;
    constexpr float32 dt = 1.0f / 60.0f;
    for (int i = 0; i < 600; ++i)
    {
        motor.Update(world, dt);
        step.Update(world, dt);
        writeback.Update(world, dt);
    }

    const CharacterController* walker = world.GetComponent<CharacterController>(e);
    ASSERT_TRUE(walker->grounded) << "the character is not on the ground";
    const WorldPosition stepped = pw.GetCharacterTransform(walker->character).position;
    EXPECT_NEAR(stepped.X, kStartX + 10.0, 1.0e-4) << "the character did not walk exactly 10 m";
    EXPECT_NEAR(stepped.Z, 0.0, 1.0e-4);
    // The clock holds no part of a step (alpha 0), so the Transform holds the pose before the last step.
    const WorldPosition drawn = world.GetComponent<Transform>(e)->Position;
    EXPECT_NEAR(drawn.X, kStartX + 10.0 - static_cast<double>(dt), 1.0e-4);
    EXPECT_NEAR(drawn.Z, 0.0, 1.0e-4);
}

// A teleport 300 km from the origin puts the character at the exact position it was given.
TEST(CharacterController, SetCharacterPositionPutsTheCharacterAtTheExactPosition)
{
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = GameEngine::PhysicsECS::PhysicsWorldService::Get();
    const CharacterHandle character = pw.CreateCharacter(StandingCapsule(Vector3(0.0f, 1.0f, 0.0f)));
    ASSERT_TRUE(pw.IsCharacterValid(character));

    const WorldPosition target{300000.0001, 1.0, -2.0};
    pw.SetCharacterPosition(character, target);
    EXPECT_EQ(pw.GetCharacterTransform(character).position, target);
}

// A teleport finds the ground at the new place before the next step, for both motors: a standing character
// moved into the air is not grounded, and moved back onto the ground it is grounded again.
TEST(CharacterController, ATeleportFindsTheGroundAtTheNewPlaceBeforeTheNextStep)
{
    for (const CharacterMotor motor : {CharacterMotor::Kinematic, CharacterMotor::Dynamic})
    {
        SCOPED_TRACE(motor == CharacterMotor::Kinematic ? "Kinematic" : "Dynamic");
        PhysicsWorld world(SmallDeterministicSettings(), nullptr);
        ASSERT_TRUE(AddGroundPlane(world).IsValid());
        const CharacterHandle character = world.CreateCharacter(StandingCapsule(Vector3(0.0f, 0.05f, 0.0f), motor));
        ASSERT_TRUE(world.IsCharacterValid(character));
        StepSeconds(world, 1.0f);
        ASSERT_TRUE(world.IsCharacterGrounded(character)) << "the character does not stand on the ground";
        const double standingY = world.GetCharacterTransform(character).position.Y;

        world.SetCharacterPosition(character, WorldPosition{20.0, 10.0, 0.0});
        EXPECT_FALSE(world.IsCharacterGrounded(character)) << "the character moved into the air kept its ground";

        world.SetCharacterPosition(character, WorldPosition{-20.0, standingY, 5.0});
        EXPECT_TRUE(world.IsCharacterGrounded(character)) << "the character moved onto the ground did not find it";
    }
}

// A falling character that a script moves onto the ground elsewhere holds the place in its Transform when the call
// returns, has no fall speed and stands on its new ground, and stays there on the same character, for both motors.
TEST(CharacterController, AMovedFallingCharacterStandsAtItsNewPlaceWithNoFallSpeed)
{
    namespace Script = GameEngine::PhysicsECS::Script;
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;
    constexpr float32 kFrame = 1.0f / 60.0f;

    for (const CharacterMotor motor : {CharacterMotor::Kinematic, CharacterMotor::Dynamic})
    {
        SCOPED_TRACE(motor == CharacterMotor::Kinematic ? "Kinematic" : "Dynamic");
        ScopedPhysicsWorldService service(SmallDeterministicSettings());
        auto& physics = GameEngine::PhysicsECS::PhysicsWorldService::Get();
        ASSERT_TRUE(AddGroundPlane(physics).IsValid());

        GameEngine::ECS::World world;
        GameEngine::PhysicsECS::RegisterPhysicsWorldHooks(world);
        CharacterController controller{};
        controller.motor = motor;
        const auto entity = AddCharacterEntity(world, WorldPosition{0.0, 50.0, 0.0}, controller);
        GameEngine::ECS::SystemManager manager;
        AddPhysicsFrame(manager);
        for (int frame = 0; frame < 60; ++frame)
            RunScheduledFrame(world, manager, kFrame);
        const CharacterHandle character = world.GetComponent<CharacterController>(entity)->character;
        ASSERT_LT(physics.GetCharacterLinearVelocity(character).y, -5.0f) << "the character does not fall";

        const WorldPosition target{30.0, 0.0, -4.0};
        ASSERT_TRUE(Script::SetCharacterPosition(world, entity, target));
        EXPECT_EQ(world.GetComponent<Transform>(entity)->Position, target);
        EXPECT_EQ(world.GetComponent<WorldTransform>(entity)->Position, target);
        EXPECT_NEAR(physics.GetCharacterLinearVelocity(character).y, 0.0f, 1.0e-6f) << "the fall speed stayed";
        EXPECT_TRUE(Script::IsGrounded(world, entity)) << "the controller does not report its new ground";

        for (int frame = 0; frame < 30; ++frame)
            RunScheduledFrame(world, manager, kFrame);
        const CharacterController* after = world.GetComponent<CharacterController>(entity);
        EXPECT_EQ(after->character.Value(), character.Value()) << "the character was made again";
        EXPECT_TRUE(after->grounded);
        const WorldPosition stood = world.GetComponent<Transform>(entity)->Position;
        EXPECT_NEAR(stood.X, target.X, 0.05);
        EXPECT_NEAR(stood.Y, target.Y, 0.2);
        EXPECT_NEAR(stood.Z, target.Z, 0.05);
    }
}

// A move on the frame the controller is added, before its character exists, makes the character at the new place.
TEST(CharacterController, AMoveBeforeTheCharacterExistsMakesItAtTheNewPlace)
{
    namespace Script = GameEngine::PhysicsECS::Script;
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::Transform;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physics = GameEngine::PhysicsECS::PhysicsWorldService::Get();
    ASSERT_TRUE(AddGroundPlane(physics).IsValid());
    GameEngine::ECS::World world;
    GameEngine::PhysicsECS::RegisterPhysicsWorldHooks(world);
    const auto entity = AddCharacterEntity(world, WorldPosition{0.0, 0.0, 0.0}, CharacterController{});

    const WorldPosition target{12.0, 3.0, 7.0};
    ASSERT_TRUE(Script::SetCharacterPosition(world, entity, target));
    EXPECT_EQ(world.GetComponent<Transform>(entity)->Position, target);

    GameEngine::ECS::SystemManager manager;
    AddPhysicsFrame(manager);
    RunScheduledFrame(world, manager, 1.0f / 60.0f);
    const CharacterController* controller = world.GetComponent<CharacterController>(entity);
    ASSERT_TRUE(controller->initialized);
    const WorldPosition made = physics.GetCharacterTransform(controller->character).position;
    EXPECT_NEAR(made.X, target.X, 1.0e-9) << "the character was not made at the new place";
    EXPECT_NEAR(made.Z, target.Z, 1.0e-9);
    EXPECT_NEAR(made.Y, target.Y, 0.1);
}

// A move that cannot run returns false and leaves the Transform alone: an entity with no CharacterController, one
// that also has a PhysicsBody, one with a Parent, a controller with a WorldTransform and no Transform, a NaN position,
// a position past the sector range, and no physics world (edit mode). A Transform always brings its WorldTransform.
TEST(CharacterController, AMoveThatCannotRunChangesNothing)
{
    namespace Script = GameEngine::PhysicsECS::Script;
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::Transform;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    GameEngine::ECS::World world;
    const WorldPosition start{1.0, 2.0, 3.0};
    const auto character = AddCharacterEntity(world, start, CharacterController{});
    const auto withBody = AddCharacterEntity(world, start, CharacterController{});
    world.AddComponentImmediate(withBody, GameEngine::Components::PhysicsBody{});
    const auto parent = world.CreateEntity();
    const auto withParent = AddCharacterEntity(world, start, CharacterController{});
    world.AddComponentImmediate(withParent, GameEngine::Components::Parent{parent});
    const auto plain = world.CreateEntity();
    world.AddComponentImmediate(plain, Transform::FromTRS(start, GameEngine::Mathematics::Quaternion::Identity(),
                                                          GameEngine::Mathematics::Vector3(1.0f, 1.0f, 1.0f)));
    world.AddComponentImmediate(plain, GameEngine::Components::WorldTransform{});
    const auto noTransform = world.CreateEntity();
    GameEngine::Components::WorldTransform startWorld{};
    startWorld.Position = start;
    world.AddComponentImmediate(noTransform, startWorld);
    world.AddComponentImmediate(noTransform, CharacterController{});

    struct Refused
    {
        GameEngine::ECS::EntityHandle Entity;
        WorldPosition Position;
        const char* What;
    };
    const WorldPosition elsewhere{5.0, 0.0, 0.0};
    const Refused cases[] = {
        {plain, elsewhere, "an entity with no CharacterController"},
        {withBody, elsewhere, "an entity that also has a PhysicsBody"},
        {withParent, elsewhere, "an entity with a Parent"},
        {noTransform, elsewhere, "a controller with a WorldTransform and no Transform"},
        {character, WorldPosition{std::numeric_limits<double>::quiet_NaN(), 0.0, 0.0}, "a NaN position"},
        {character, WorldPosition{1.0e13, 0.0, 0.0}, "a position past the sector range"},
    };
    for (const Refused& refused : cases)
    {
        EXPECT_FALSE(Script::SetCharacterPosition(world, refused.Entity, refused.Position)) << refused.What;
        EXPECT_EQ(PlaceOf(world, refused.Entity), start) << refused.What;
    }

    GameEngine::PhysicsECS::PhysicsWorldService::Shutdown();
    EXPECT_FALSE(Script::SetCharacterPosition(world, character, elsewhere)) << "no physics world";
    EXPECT_EQ(world.GetComponent<Transform>(character)->Position, start) << "no physics world";
}

// The character writeback follows the body writeback's rule: a character at rest is not re-composed
// once its pose is written, and an edited Transform still snaps back to the character.
TEST(CharacterController, WritebackSkipsARestingCharacterAndSnapsAnEditedTransformBack)
{
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;
    using GameEngine::PhysicsECS::PhysicsWorldService;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    // No step runs, so the character's backend pose never changes.
    CharacterController cc{};
    cc.character = pw.CreateCharacter(StandingCapsule(Vector3(2.0f, 3.0f, -1.0f)));
    ASSERT_TRUE(pw.IsCharacterValid(cc.character));
    cc.initialized = true;

    GameEngine::ECS::World world;
    auto e = world.CreateEntity();
    world.AddComponentImmediate<Transform>(e, Transform::FromTRS(GameEngine::Mathematics::WorldPosition{2.0, 3.0, -1.0},
                                                                 GameEngine::Mathematics::Quaternion::Identity(),
                                                                 GameEngine::Mathematics::Vector3(1.5f, 2.5f, 0.75f)));
    world.AddComponentImmediate<WorldTransform>(e, WorldTransform{});
    world.AddComponentImmediate<CharacterController>(e, cc);

    GameEngine::PhysicsECS::CharacterControllerWritebackSystem writeback;
    constexpr float32 dt = 1.0f / 60.0f;
    writeback.Update(world, dt);
    EXPECT_EQ(PhysicsWorldService::GetLastCharactersComposed(), 1u);
    for (int frame = 0; frame < 8; ++frame)
    {
        writeback.Update(world, dt);
        EXPECT_EQ(PhysicsWorldService::GetLastCharactersComposed(), 0u)
            << "frame " << frame << ": the resting character was re-composed";
    }

    const double characterX = pw.GetCharacterTransform(cc.character).position.X;
    world.GetComponentForWrite<Transform>(e)->Position.X += 3.0;
    writeback.Update(world, dt);
    EXPECT_EQ(PhysicsWorldService::GetLastCharactersComposed(), 1u);
    EXPECT_EQ(world.GetComponent<Transform>(e)->Position.X, characterX) << "the edited Transform kept its edit";
    writeback.Update(world, dt);
    EXPECT_EQ(PhysicsWorldService::GetLastCharactersComposed(), 0u);
}

// The controller system writes a CharacterController only to build its character and to take a one-shot input. A
// frame leaves built characters with no new input unmarked and asks for no memory; a jump marks only the jumper's
// row in the frame that takes it, and a Changed<CharacterController> reader sees it after that frame.
TEST(CharacterController, OnlyATakenInputMarksTheController)
{
    using GameEngine::Components::CharacterController;
    using GameEngine::TestUtils::RowsChangedSince;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    GameEngine::ECS::World world;
    GameEngine::PhysicsECS::RegisterPhysicsWorldHooks(world);
    AddCharacterEntity(world, WorldPosition{0.0, 1.0, 0.0}, CharacterController{});
    const auto jumper = AddCharacterEntity(world, WorldPosition{4.0, 1.0, 0.0}, CharacterController{});
    world.AddComponentImmediate(jumper, GameEngine::Components::MakeName("jumper")); // a chunk of its own
    GameEngine::PhysicsECS::CharacterControllerSystem motor;
    constexpr float32 dt = 1.0f / 60.0f;
    motor.Update(world, dt);
    motor.Update(world, dt);

    uint64 gate = world.GetGlobalSystemVersion();
    GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
    motor.Update(world, dt);
    const std::uint64_t requests = scope.Count();
    EXPECT_TRUE(RowsChangedSince<CharacterController>(world, gate).empty()) << "built characters with no new input";
    EXPECT_EQ(requests, 0u);

    world.GetComponentForWrite<CharacterController>(jumper)->desiredVelocityY = 5.0f;
    gate = world.GetGlobalSystemVersion();
    motor.Update(world, dt);
    EXPECT_EQ(RowsChangedSince<CharacterController>(world, gate), std::vector<GameEngine::ECS::EntityHandle>{jumper})
        << "the frame of the jump";
}

// An item that a walking character holds is a child with an offset in the character's space. After a frame of
// the physics schedule with the transform hierarchy, the item is at the character's world pose of that frame
// times its offset: extraction reads both poses after the writeback.
TEST(CharacterController, AHeldItemIsAtTheCharactersPoseOfTheSameFrame)
{
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = GameEngine::PhysicsECS::PhysicsWorldService::Get();
    ASSERT_TRUE(AddGroundPlane(pw).IsValid());

    GameEngine::ECS::World world;
    GameEngine::PhysicsECS::RegisterPhysicsWorldHooks(world);
    const Transform pose = Transform::FromTRS(WorldPosition{0.0, 0.05, 0.0}, GameEngine::Mathematics::Quaternion::Identity(),
                                              GameEngine::Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    WorldTransform wt{};
    wt.Position = pose.Position;
    wt.Basis = pose.Basis;
    // 5 m/s along +X moves the character 1/12 m in each frame of 1/60 s.
    constexpr float32 kSpeed = 5.0f;
    CharacterController cc{};
    cc.desiredVelocityX = kSpeed;
    auto character = world.CreateEntity();
    world.AddComponentImmediate<Transform>(character, pose);
    world.AddComponentImmediate<WorldTransform>(character, wt);
    world.AddComponentImmediate<CharacterController>(character, cc);
    const Transform offset = Transform::FromTRS(WorldPosition{0.3, 1.2, 0.4}, GameEngine::Mathematics::Quaternion::Identity(),
                                                GameEngine::Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    auto item = world.CreateEntity();
    world.AddComponentImmediate<Transform>(item, offset);
    world.AddComponentImmediate<WorldTransform>(item, WorldTransform{});
    world.AddComponentImmediate(item, GameEngine::Components::Parent{character});

    GameEngine::ECS::SystemManager manager;
    AddPhysicsFrame(manager);
    constexpr float32 kFrame = 1.0f / 60.0f;
    for (int frame = 0; frame < 30; ++frame)
        RunScheduledFrame(world, manager, kFrame);
    ASSERT_TRUE(world.GetComponent<CharacterController>(character)->grounded) << "the character is not on the ground";

    const WorldPosition before = world.GetComponent<WorldTransform>(character)->Position;
    RunScheduledFrame(world, manager, kFrame);
    const WorldTransform* characterWorld = world.GetComponent<WorldTransform>(character);
    ASSERT_NEAR(characterWorld->Position.X - before.X, kSpeed * kFrame, 1.0e-2)
        << "the character did not walk in the frame";

    WorldTransform expected;
    GameEngine::Components::ComposeWorldPose(*characterWorld, offset, expected);
    const WorldPosition held = world.GetComponent<WorldTransform>(item)->Position;
    constexpr double kMicrometer = 1.0e-6;
    EXPECT_NEAR(held.X, expected.Position.X, kMicrometer)
        << "the item is " << expected.Position.X - held.X << " m behind the character along X";
    EXPECT_NEAR(held.Y, expected.Position.Y, kMicrometer);
    EXPECT_NEAR(held.Z, expected.Position.Z, kMicrometer);
}

// A character that walks at a steady speed on flat ground. Its frames are shorter than a step, so most frames
// end with part of a step left (alpha between 0 and 1), and one frame runs several steps.
namespace
{
struct WalkingCharacterScene
{
    static constexpr float32 kSpeed = 5.0f;

    explicit WalkingCharacterScene(GameEngine::ECS::World& world)
    {
        auto& physics = GameEngine::PhysicsECS::PhysicsWorldService::Get();
        EXPECT_TRUE(AddGroundPlane(physics).IsValid());
        GameEngine::PhysicsECS::RegisterPhysicsWorldHooks(world);
        GameEngine::Components::CharacterController controller{};
        controller.desiredVelocityX = kSpeed;
        Entity = AddCharacterEntity(world, WorldPosition{0.0, 0.05, 0.0}, controller);
        AddPhysicsFrame(Manager);
        const float32 step = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
        for (int frame = 0; frame < 30; ++frame)
            RunScheduledFrame(world, Manager, step);
    }

    GameEngine::ECS::EntityHandle Entity;
    GameEngine::ECS::SystemManager Manager;
};
} // namespace

// The drawn pose of a walking character lies between its poses before and after the last step, by the clock's
// alpha, as for a rigid body: on a frame with no step, with one step and with several steps. So the character
// moves the same distance in each frame of the same length, and not only on the frames that run a step.
TEST(CharacterController, AWalkingCharacterIsDrawnBetweenItsLastTwoStepPoses)
{
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::Transform;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& physics = GameEngine::PhysicsECS::PhysicsWorldService::Get();
    GameEngine::ECS::World world;
    WalkingCharacterScene scene(world);
    const auto& clock = world.GetSimulationClock();
    const double step = clock.GetFixedDeltaSeconds();
    ASSERT_TRUE(world.GetComponent<CharacterController>(scene.Entity)->grounded) << "the character is not on the ground";

    // Frames of a half and a third of a step, and one frame of two and a half steps.
    const float32 frames[] = {0.5f, 0.5f, 0.5f, 0.5f, 1.0f / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f, 2.5f, 0.5f, 0.5f};
    int partFrames = 0;
    for (const float32 stepsOfFrame : frames)
    {
        RunScheduledFrame(world, scene.Manager, static_cast<float32>(stepsOfFrame * step));
        const CharacterHandle character = world.GetComponent<CharacterController>(scene.Entity)->character;
        const double current = physics.GetCharacterTransform(character).position.X;
        const double alpha = clock.GetAlpha();
        if (alpha > 0.1 && alpha < 0.9)
            ++partFrames;
        // On flat ground the pose before the last step is one step of walking behind the current pose.
        const double expected = current - (1.0 - alpha) * WalkingCharacterScene::kSpeed * step;
        EXPECT_NEAR(world.GetComponent<Transform>(scene.Entity)->Position.X, expected, 1.0e-4)
            << "a frame of " << stepsOfFrame << " steps ran " << clock.GetStepsThisFrame() << " steps, alpha "
            << alpha << ": the character is drawn " << current - world.GetComponent<Transform>(scene.Entity)->Position.X
            << " m behind its step pose";
    }
    EXPECT_GE(partFrames, 5) << "too few frames end with part of a step left";
}

// SetCharacterPosition is a jump, not a walk: a frame with no step draws the character at the new place, and the
// next step blends from there, never from the old place.
TEST(CharacterController, ACharacterMovedToAPlaceIsDrawnThereWithNoSweepFromTheOldPlace)
{
    namespace Script = GameEngine::PhysicsECS::Script;
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::Transform;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    GameEngine::ECS::World world;
    WalkingCharacterScene scene(world);
    const auto& clock = world.GetSimulationClock();
    const double step = clock.GetFixedDeltaSeconds();
    const float32 halfStep = static_cast<float32>(step * 0.5);

    const WorldPosition target{40.0, world.GetComponent<Transform>(scene.Entity)->Position.Y, -6.0};
    ASSERT_TRUE(Script::SetCharacterPosition(world, scene.Entity, target));
    RunScheduledFrame(world, scene.Manager, halfStep);
    ASSERT_EQ(clock.GetStepsThisFrame(), 0u) << "the frame after the move ran a step";
    ASSERT_GT(clock.GetAlpha(), 0.1f);
    const WorldPosition still = world.GetComponent<Transform>(scene.Entity)->Position;
    EXPECT_EQ(still.X, target.X) << "with no step, the character is drawn " << target.X - still.X
                                 << " m short of its new place, on the way from its old place";
    EXPECT_EQ(still.Z, target.Z);

    RunScheduledFrame(world, scene.Manager, halfStep);
    ASSERT_EQ(clock.GetStepsThisFrame(), 1u);
    const WorldPosition walked = world.GetComponent<Transform>(scene.Entity)->Position;
    EXPECT_GE(walked.X, target.X) << "the step after the move blends from the old place";
    EXPECT_LE(walked.X, target.X + WalkingCharacterScene::kSpeed * step + 1.0e-6);
    EXPECT_NEAR(walked.Z, target.Z, 1.0e-6);
}

// A motor change during play makes the character again at its physics pose, not at its drawn pose, which trails
// by up to one step. The new character has no step yet, so a frame with no step draws it at its own pose.
TEST(CharacterController, ACharacterMadeAgainForANewMotorKeepsItsPhysicsPose)
{
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;
    using GameEngine::Mathematics::Vector3;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& physics = GameEngine::PhysicsECS::PhysicsWorldService::Get();
    GameEngine::ECS::World world;
    WalkingCharacterScene scene(world);
    const auto& clock = world.GetSimulationClock();
    const CharacterHandle oldCharacter = world.GetComponent<CharacterController>(scene.Entity)->character;
    const WorldPosition oldPlace = physics.GetCharacterTransform(oldCharacter).position;
    ASSERT_GT(oldPlace.X - world.GetComponent<Transform>(scene.Entity)->Position.X, 0.05)
        << "the drawn pose does not trail the physics pose, so the test cannot tell them apart";

    // Turn only the drawn pose, so the drawn rotation and the physics rotation differ.
    const Vector3 forward(0.0f, 0.0f, 1.0f);
    const Vector3 oldForward = physics.GetCharacterTransform(oldCharacter).rotation.Rotate(forward);
    const auto turned = GameEngine::Mathematics::Quaternion::FromAxisAngle(
        Vector3(0.0f, 1.0f, 0.0f), GameEngine::Mathematics::ToRadians(90.0f));
    Transform& drawn = *world.GetComponentForWrite<Transform>(scene.Entity);
    drawn = Transform::FromTRS(drawn.Position, turned, Vector3(1.0f, 1.0f, 1.0f));
    world.GetComponentForWrite<WorldTransform>(scene.Entity)->Basis = drawn.Basis;

    world.GetComponentForWrite<CharacterController>(scene.Entity)->motor = CharacterMotor::Dynamic;
    RunScheduledFrame(world, scene.Manager, static_cast<float32>(clock.GetFixedDeltaSeconds() * 0.5));
    ASSERT_EQ(clock.GetStepsThisFrame(), 0u) << "the frame of the motor change ran a step";

    const CharacterController* controller = world.GetComponent<CharacterController>(scene.Entity);
    ASSERT_EQ(controller->createdMotor, CharacterMotor::Dynamic) << "the character was not made again";
    const WorldPosition newPlace = physics.GetCharacterTransform(controller->character).position;
    EXPECT_NEAR(newPlace.X, oldPlace.X, 1.0e-4) << "the new character is " << oldPlace.X - newPlace.X
                                                << " m behind the old character's physics pose";
    EXPECT_NEAR(newPlace.Z, oldPlace.Z, 1.0e-4);
    const Vector3 newForward = physics.GetCharacterTransform(controller->character).rotation.Rotate(forward);
    EXPECT_NEAR(newForward.x, oldForward.x, 1.0e-5) << "the new character took the drawn rotation";
    EXPECT_NEAR(newForward.z, oldForward.z, 1.0e-5);
    EXPECT_NEAR(world.GetComponent<Transform>(scene.Entity)->Position.X, newPlace.X, 1.0e-6)
        << "with no step, the new character is drawn blended from the old character's last step";
}

// During play, an Inspector edit of the controller marks it to be made again and keeps its live character. A move
// in that frame moves the live character, so the character made again starts at the new place.
TEST(CharacterController, ACharacterMovedWhileItWaitsToBeMadeAgainIsMadeAtTheNewPlace)
{
    namespace Script = GameEngine::PhysicsECS::Script;
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::Transform;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& physics = GameEngine::PhysicsECS::PhysicsWorldService::Get();
    GameEngine::ECS::World world;
    WalkingCharacterScene scene(world);
    const auto& clock = world.GetSimulationClock();

    world.GetComponentForWrite<CharacterController>(scene.Entity)->initialized = false;
    const WorldPosition target{40.0, world.GetComponent<Transform>(scene.Entity)->Position.Y, -6.0};
    ASSERT_TRUE(Script::SetCharacterPosition(world, scene.Entity, target));
    RunScheduledFrame(world, scene.Manager, static_cast<float32>(clock.GetFixedDeltaSeconds() * 0.5));
    ASSERT_EQ(clock.GetStepsThisFrame(), 0u) << "the frame after the move ran a step";

    const CharacterController* controller = world.GetComponent<CharacterController>(scene.Entity);
    ASSERT_TRUE(controller->initialized) << "the character was not made again";
    const WorldPosition made = physics.GetCharacterTransform(controller->character).position;
    EXPECT_NEAR(made.X, target.X, 1.0e-4) << "the character was made " << target.X - made.X
                                          << " m from its new place, at its old place";
    EXPECT_NEAR(made.Z, target.Z, 1.0e-4);
    const WorldPosition drawn = world.GetComponent<Transform>(scene.Entity)->Position;
    EXPECT_NEAR(drawn.X, target.X, 1.0e-4) << "the character is drawn at its old place";
    EXPECT_NEAR(drawn.Z, target.Z, 1.0e-4);
}

// A character controller switched off — its own tag or its entity — destroys its backend character
// on the next frame (GetDisabled<CharacterController>); switched back on, it is created again like a
// new one.
TEST(CharacterController, SwitchedOffControllerDestroysItsCharacterAndIsRecreatedWhenBackOn)
{
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = GameEngine::PhysicsECS::PhysicsWorldService::Get();
    ASSERT_TRUE(AddGroundPlane(pw).IsValid());

    GameEngine::ECS::World world;
    GameEngine::PhysicsECS::RegisterPhysicsWorldHooks(world);
    auto e = world.CreateEntity();
    world.AddComponentImmediate<Transform>(e, Transform{});
    world.AddComponentImmediate<WorldTransform>(e, WorldTransform{});
    world.AddComponentImmediate<CharacterController>(e, CharacterController{});

    GameEngine::PhysicsECS::PhysicsInitSystem physicsInit;
    GameEngine::PhysicsECS::CharacterControllerSystem system;
    constexpr float32 dt = 1.0f / 60.0f;
    world.SwapLifecycleEvents();
    physicsInit.Update(world, dt);
    system.Update(world, dt);
    const auto created = world.GetComponent<CharacterController>(e)->character;
    ASSERT_TRUE(pw.IsCharacterValid(created));

    GameEngine::ECS::Entity(&world, e).SetEnabled<CharacterController>(false);
    world.SwapLifecycleEvents();
    physicsInit.Update(world, dt);
    system.Update(world, dt);
    EXPECT_FALSE(pw.IsCharacterValid(created)) << "a switched-off controller must leave the simulation";
    EXPECT_FALSE(world.GetComponent<CharacterController>(e)->initialized);

    GameEngine::ECS::Entity(&world, e).SetEnabled<CharacterController>(true);
    world.SwapLifecycleEvents();
    physicsInit.Update(world, dt);
    system.Update(world, dt);
    const auto recreated = world.GetComponent<CharacterController>(e)->character;
    EXPECT_TRUE(pw.IsCharacterValid(recreated));

    world.SetEntityEnabledImmediate(e, false);
    world.SwapLifecycleEvents();
    physicsInit.Update(world, dt);
    system.Update(world, dt);
    EXPECT_FALSE(pw.IsCharacterValid(recreated)) << "an inactive entity's character must leave the simulation";
}

// The character's body carries its entity's handle as user data, so a script ray cast names the entity.
TEST(CharacterController, ARayCastThatHitsACharacterNamesItsEntity)
{
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = GameEngine::PhysicsECS::PhysicsWorldService::Get();
    ASSERT_TRUE(AddGroundPlane(pw).IsValid());

    GameEngine::ECS::World world;
    GameEngine::PhysicsECS::RegisterPhysicsWorldHooks(world);
    world.DestroyEntityImmediate(world.CreateEntity());
    const Transform pose = Transform::FromTRS(GameEngine::Mathematics::WorldPosition{2.0, 1.0, 0.0},
                                              GameEngine::Mathematics::Quaternion::Identity(),
                                              GameEngine::Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    WorldTransform wt{};
    wt.Position = pose.Position;
    wt.Basis = pose.Basis;
    CharacterController controller{};
    controller.motor = CharacterMotor::Dynamic;
    auto e = world.CreateEntity();
    world.AddComponentImmediate<Transform>(e, pose);
    world.AddComponentImmediate<WorldTransform>(e, wt);
    world.AddComponentImmediate<CharacterController>(e, controller);

    GameEngine::PhysicsECS::CharacterControllerSystem system;
    world.SwapLifecycleEvents();
    system.Update(world, 1.0f / 60.0f);
    ASSERT_TRUE(world.GetComponent<CharacterController>(e)->initialized);

    GameEngine::PhysicsECS::Script::RayHit hit;
    ASSERT_TRUE(GameEngine::PhysicsECS::Script::RayCast(pw, GameEngine::Mathematics::WorldPosition{2.0, 10.0, 0.0},
                                                        GameEngine::Mathematics::Vector3(0.0f, -1.0f, 0.0f), hit));
    EXPECT_EQ(hit.entity, e);
    EXPECT_GT(hit.point.Y, 0.5) << "the ray stopped at the ground, not at the character";
}

// A script ray cast refuses a direction too short to normalize, a NaN origin and an infinite reach: false
// with the hit at its defaults, and RayCastAll gives 0. The same ray with valid inputs hits the ground.
TEST(CharacterController, AScriptRayCastRefusesATinyDirectionANanOriginAndAnInfiniteReach)
{
    namespace Script = GameEngine::PhysicsECS::Script;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = GameEngine::PhysicsECS::PhysicsWorldService::Get();
    ASSERT_TRUE(AddGroundPlane(pw).IsValid());
    const WorldPosition above{2.0, 10.0, 0.0};
    const Vector3 down(0.0f, -1.0f, 0.0f);
    Script::RayHit hit;
    ASSERT_TRUE(Script::RayCast(pw, above, down, hit)) << "the valid ray";

    struct Refused
    {
        WorldPosition Origin;
        Vector3 Direction;
        float MaxDistance;
        const char* What;
    };
    const Refused cases[] = {
        {above, Vector3(0.0f, -1.0e-20f, 0.0f), 1000.0f, "a direction of length 1e-20"},
        {WorldPosition{2.0, std::numeric_limits<double>::quiet_NaN(), 0.0}, down, 1000.0f, "a NaN origin"},
        {above, down, std::numeric_limits<float>::infinity(), "an infinite reach"},
    };
    for (const Refused& refused : cases)
    {
        Script::RayHit refusedHit = hit;
        refusedHit.entity = GameEngine::ECS::EntityHandle::FromBits(0x0000000700000003ull);
        EXPECT_FALSE(Script::RayCast(pw, refused.Origin, refused.Direction, refusedHit, refused.MaxDistance)) << refused.What;
        EXPECT_EQ(refusedHit.entity, GameEngine::ECS::EntityHandle{}) << refused.What;
        EXPECT_EQ(refusedHit.distance, 0.0f) << refused.What;
        Script::RayHit hits[2];
        EXPECT_EQ(Script::RayCastAll(pw, refused.Origin, refused.Direction, hits, refused.MaxDistance), 0) << refused.What;
    }
}

TEST(CharacterController, AnimationDisplacementOverridesWishVelocity)
{
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = GameEngine::PhysicsECS::PhysicsWorldService::Get();
    ASSERT_TRUE(AddGroundPlane(pw).IsValid());

    GameEngine::ECS::World world;
    GameEngine::PhysicsECS::RegisterPhysicsWorldHooks(world);
    world.EnableComponentDirtyFeed(GameEngine::ECS::GetComponentTypeId<WorldTransform>());

    Transform pose = Transform::FromTRS(
        GameEngine::Mathematics::WorldPosition{0.0, 1.0, 0.0},
        GameEngine::Mathematics::Quaternion::Identity(),
        GameEngine::Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    WorldTransform wt{};
    wt.Position = pose.Position;
    wt.Basis = pose.Basis;

    CharacterController cc{};
    cc.desiredVelocityX = 99.0f;
    cc.desiredVelocityZ = 0.0f;
    cc.hasAnimationDisplacement = true;
    cc.animationDisplacementX = 0.10f;
    cc.animationDisplacementZ = 0.0f;
    cc.animationDisplacementSeconds = 0.05f;

    auto e = world.CreateEntity();
    world.AddComponentImmediate<Transform>(e, pose);
    world.AddComponentImmediate<WorldTransform>(e, wt);
    world.AddComponentImmediate<CharacterController>(e, cc);

    GameEngine::PhysicsECS::CharacterControllerSystem motor;
    constexpr float32 dt = 0.05f;
    motor.Update(world, dt);

    const auto* after = world.GetComponent<CharacterController>(e);
    ASSERT_NE(after, nullptr);
    ASSERT_TRUE(after->initialized);
    EXPECT_FALSE(after->hasAnimationDisplacement);
    const auto vel = pw.GetCharacterLinearVelocity(after->character);
    EXPECT_NEAR(vel.x, 2.0f, 1e-3f);
    EXPECT_NEAR(vel.z, 0.0f, 1e-3f);
}

TEST(CharacterController, NonFiniteDisplacementDoesNotPoisonVelocity)
{
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = GameEngine::PhysicsECS::PhysicsWorldService::Get();
    ASSERT_TRUE(AddGroundPlane(pw).IsValid());

    GameEngine::ECS::World world;
    GameEngine::PhysicsECS::RegisterPhysicsWorldHooks(world);
    world.EnableComponentDirtyFeed(GameEngine::ECS::GetComponentTypeId<WorldTransform>());

    Transform pose = Transform::FromTRS(
        GameEngine::Mathematics::WorldPosition{0.0, 1.0, 0.0},
        GameEngine::Mathematics::Quaternion::Identity(),
        GameEngine::Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    WorldTransform wt{};
    wt.Position = pose.Position;
    wt.Basis = pose.Basis;

    CharacterController cc{};
    cc.desiredVelocityX = 3.0f;
    cc.hasAnimationDisplacement = true;
    cc.animationDisplacementX = std::numeric_limits<float>::quiet_NaN();
    cc.animationDisplacementZ = 0.0f;
    cc.animationDisplacementSeconds = 0.05f;

    auto e = world.CreateEntity();
    world.AddComponentImmediate<Transform>(e, pose);
    world.AddComponentImmediate<WorldTransform>(e, wt);
    world.AddComponentImmediate<CharacterController>(e, cc);

    GameEngine::PhysicsECS::CharacterControllerSystem motor;
    motor.Update(world, 0.05f);

    const auto* after = world.GetComponent<CharacterController>(e);
    ASSERT_NE(after, nullptr);
    ASSERT_TRUE(after->initialized);
    const auto vel = pw.GetCharacterLinearVelocity(after->character);
    EXPECT_TRUE(std::isfinite(vel.x));
    EXPECT_NEAR(vel.x, 0.0f, 1e-3f);
}

namespace
{
using GameEngine::TestUtils::RowsChangedSince;

// An entity with a live character at `position` that has no gravity, so no step moves it by itself.
GameEngine::ECS::EntityHandle AddLiveCharacter(GameEngine::ECS::World& world, PhysicsWorld& physics, const Vector3& position)
{
    CharacterSettings settings = StandingCapsule(position);
    settings.gravityScale = 0.0f;
    GameEngine::Components::CharacterController controller{};
    controller.character = physics.CreateCharacter(settings);
    controller.initialized = physics.IsCharacterValid(controller.character);
    EXPECT_TRUE(controller.initialized);
    return AddCharacterEntity(world, WorldPosition::FromVector3(position), controller);
}
} // namespace

// The character writeback writes a controller, its Transform and its WorldTransform only where a value changes. Once
// a still character's pose is written, an update marks none of the three and asks for no memory; a character that
// moved is marked in all three, and only it.
TEST(CharacterController, TheWritebackMarksOnlyACharacterThatMoved)
{
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& physics = GameEngine::PhysicsECS::PhysicsWorldService::Get();
    GameEngine::ECS::World world;
    AddLiveCharacter(world, physics, Vector3(0.0f, 3.0f, 0.0f));
    const auto mover = AddLiveCharacter(world, physics, Vector3(4.0f, 3.0f, 0.0f));
    world.AddComponentImmediate(mover, GameEngine::Components::MakeName("mover")); // a chunk of its own
    GameEngine::PhysicsECS::CharacterControllerWritebackSystem writeback;
    constexpr float32 dt = 1.0f / 60.0f;
    writeback.Update(world, dt);
    writeback.Update(world, dt);

    uint64 gate = world.GetGlobalSystemVersion();
    GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
    writeback.Update(world, dt);
    const std::uint64_t requests = scope.Count();
    EXPECT_TRUE(RowsChangedSince<CharacterController>(world, gate).empty()) << "still characters";
    EXPECT_TRUE(RowsChangedSince<Transform>(world, gate).empty()) << "still characters";
    EXPECT_TRUE(RowsChangedSince<WorldTransform>(world, gate).empty()) << "still characters";
    EXPECT_EQ(requests, 0u);

    physics.SetCharacterPosition(world.GetComponent<CharacterController>(mover)->character,
                                 WorldPosition{4.0, 5.0, 0.0});
    gate = world.GetGlobalSystemVersion();
    writeback.Update(world, dt);
    const std::vector<GameEngine::ECS::EntityHandle> moved{mover};
    EXPECT_EQ(RowsChangedSince<CharacterController>(world, gate), moved);
    EXPECT_EQ(RowsChangedSince<Transform>(world, gate), moved);
    EXPECT_EQ(RowsChangedSince<WorldTransform>(world, gate), moved);
    EXPECT_EQ(world.GetComponent<Transform>(mover)->Position.Y, 5.0) << "the move was not written";
}

// The step keeps each character's pose before it steps, and writes the controller only when that pose changed. A step
// that leaves a character in place does not mark it; the characters that the steps move are marked, each in its own
// chunk, and only they.
TEST(CharacterController, TheStepMarksOnlyACharacterThatMoves)
{
    using GameEngine::Components::CharacterController;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& physics = GameEngine::PhysicsECS::PhysicsWorldService::Get();
    GameEngine::ECS::World world;
    const auto still = AddLiveCharacter(world, physics, Vector3(0.0f, 3.0f, 0.0f));
    const auto walker = AddLiveCharacter(world, physics, Vector3(4.0f, 3.0f, 0.0f));
    world.AddComponentImmediate(walker, GameEngine::Components::MakeName("walker")); // a chunk of its own
    const auto runner = AddLiveCharacter(world, physics, Vector3(-4.0f, 3.0f, 0.0f));
    world.AddComponentImmediate(runner, GameEngine::Components::HierarchyOrder{}); // another chunk of its own
    physics.SetCharacterLinearVelocity(world.GetComponent<CharacterController>(walker)->character,
                                       Vector3(1.0f, 0.0f, 0.0f));
    physics.SetCharacterLinearVelocity(world.GetComponent<CharacterController>(runner)->character,
                                       Vector3(-1.0f, 0.0f, 0.0f));
    GameEngine::PhysicsECS::PhysicsStepSystem step;
    constexpr float32 dt = 1.0f / 60.0f;
    step.Update(world, dt);
    step.Update(world, dt);

    const auto& stillController = *world.GetComponent<CharacterController>(still);
    ASSERT_TRUE(stillController.HasPreviousPhysicsTransform);
    const double stillX = stillController.PreviousPhysicsTransform.position.X;
    const uint64 gate = world.GetGlobalSystemVersion();
    step.Update(world, dt);
    std::vector<GameEngine::ECS::EntityHandle> marked = RowsChangedSince<CharacterController>(world, gate);
    std::sort(marked.begin(), marked.end());
    std::vector<GameEngine::ECS::EntityHandle> moved{walker, runner};
    std::sort(moved.begin(), moved.end());
    EXPECT_EQ(marked, moved);
    EXPECT_EQ(world.GetComponent<CharacterController>(still)->PreviousPhysicsTransform.position.X, stillX);
    EXPECT_GT(world.GetComponent<CharacterController>(walker)->PreviousPhysicsTransform.position.X, 4.0)
        << "the walker's pose before the step was not stored";
    EXPECT_LT(world.GetComponent<CharacterController>(runner)->PreviousPhysicsTransform.position.X, -4.0)
        << "the runner's pose before the step was not stored";
}

// The rule of the three tests above holds for the schedule of a frame with several steps: a character that rests on
// the ground marks no column, and a character that walks is marked by the steps of the same frame.
TEST(CharacterController, AFrameOfThreeStepsMarksOnlyACharacterThatMoves)
{
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    ASSERT_TRUE(AddGroundPlane(GameEngine::PhysicsECS::PhysicsWorldService::Get()).IsValid());
    GameEngine::ECS::World world;
    GameEngine::PhysicsECS::RegisterPhysicsWorldHooks(world);
    const auto resting = AddCharacterEntity(world, WorldPosition{0.0, 0.05, 0.0}, CharacterController{});
    const auto walker = AddCharacterEntity(world, WorldPosition{4.0, 0.05, 0.0}, CharacterController{});
    world.AddComponentImmediate(walker, GameEngine::Components::MakeName("walker")); // a chunk of its own
    GameEngine::ECS::SystemManager manager;
    AddPhysicsFrame(manager);
    const float32 stepSeconds = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
    for (int frame = 0; frame < 60; ++frame)
        RunScheduledFrame(world, manager, 3.0f * stepSeconds);
    // From here the drawn pose is between two steps, and rounding cannot change the number of steps.
    RunScheduledFrame(world, manager, 0.25f * stepSeconds);
    ASSERT_TRUE(world.GetComponent<CharacterController>(resting)->grounded);

    uint64 gate = world.GetGlobalSystemVersion();
    RunScheduledFrame(world, manager, 3.0f * stepSeconds);
    ASSERT_EQ(world.GetSimulationClock().GetStepsThisFrame(), 3u);
    EXPECT_TRUE(RowsChangedSince<CharacterController>(world, gate).empty()) << "both characters rest";
    EXPECT_TRUE(RowsChangedSince<Transform>(world, gate).empty()) << "both characters rest";
    EXPECT_TRUE(RowsChangedSince<WorldTransform>(world, gate).empty()) << "both characters rest";

    world.GetComponentForWrite<CharacterController>(walker)->desiredVelocityX = 1.0f;
    gate = world.GetGlobalSystemVersion();
    RunScheduledFrame(world, manager, 3.0f * stepSeconds);
    ASSERT_EQ(world.GetSimulationClock().GetStepsThisFrame(), 3u);
    const std::vector<GameEngine::ECS::EntityHandle> moved{walker};
    EXPECT_EQ(RowsChangedSince<CharacterController>(world, gate), moved);
    EXPECT_EQ(RowsChangedSince<Transform>(world, gate), moved);
    EXPECT_EQ(RowsChangedSince<WorldTransform>(world, gate), moved);
}

namespace
{
struct LateSpawnState
{
    bool Spawned = false;
    GameEngine::ECS::EntityHandle RootEntity{};
    GameEngine::ECS::EntityHandle ParentEntity{};
    GameEngine::ECS::EntityHandle ChildEntity{};
    GameEngine::ECS::EntityHandle ScaledParentEntity{};
    GameEngine::ECS::EntityHandle ScaledChildEntity{};
    GameEngine::ECS::EntityHandle WorldOnlyEntity{};
    GameEngine::Mathematics::Quaternion ParentRot{};
    GameEngine::Mathematics::Quaternion ChildLocalRot{};
    GameEngine::Components::WorldTransform ExpectedChildPose{};
    GameEngine::Components::WorldTransform ExpectedScaledChildPose{};
};

class SpawnCharactersSystem : public GameEngine::ECS::ISystem
{
public:
    static constexpr GameEngine::ECS::SystemCadence Cadence = GameEngine::ECS::SystemCadence::Simulation;
    explicit SpawnCharactersSystem(LateSpawnState* s) : m_State(s) {}
    const char* GetName() const override { return "NativeSimulation"; }
    void Update(GameEngine::ECS::World& w, float32 /*dt*/) override
    {
        using GameEngine::Components::CharacterController;
        using GameEngine::Components::Parent;
        using GameEngine::Components::Transform;
        using GameEngine::Components::WorldTransform;
        using GameEngine::Mathematics::Quaternion;
        using GameEngine::Mathematics::Vector3;

        if (m_State->Spawned)
            return;
        m_State->Spawned = true;

        CharacterController cc{};
        cc.gravityScale = 0.0f;

        m_State->RootEntity = w.CreateEntity();
        w.AddComponentImmediate<Transform>(
            m_State->RootEntity,
            Transform::FromTRS(WorldPosition{27.0, 1.0, -3.0}, Quaternion::Identity(), Vector3(1.0f, 1.0f, 1.0f)));
        w.AddComponentImmediate<CharacterController>(m_State->RootEntity, cc);

        m_State->ParentEntity = w.CreateEntity();
        w.AddComponentImmediate<Transform>(
            m_State->ParentEntity,
            Transform::FromTRS(WorldPosition{10.0, 2.0, 0.0}, m_State->ParentRot, Vector3(1.0f, 1.0f, 1.0f)));

        m_State->ChildEntity = w.CreateEntity();
        w.AddComponentImmediate<Parent>(m_State->ChildEntity, Parent{m_State->ParentEntity});
        w.AddComponentImmediate<Transform>(
            m_State->ChildEntity,
            Transform::FromTRS(WorldPosition{5.0, 0.0, 0.0}, m_State->ChildLocalRot, Vector3(1.0f, 1.0f, 1.0f)));
        w.AddComponentImmediate<CharacterController>(m_State->ChildEntity, cc);
        m_State->ExpectedChildPose = GameEngine::Components::ComputeWorldPose(w, m_State->ChildEntity);

        // Non-uniformly scaled ancestor + rotated child: ComputeWorldPose produces a sheared basis,
        // so creation must use ComputeChainRotation().Normalized() instead of decomposing the sheared basis.
        m_State->ScaledParentEntity = w.CreateEntity();
        w.AddComponentImmediate<Transform>(
            m_State->ScaledParentEntity,
            Transform::FromTRS(WorldPosition{100.0, 1.0, 0.0}, m_State->ParentRot, Vector3(2.0f, 1.0f, 1.0f)));

        m_State->ScaledChildEntity = w.CreateEntity();
        w.AddComponentImmediate<Parent>(m_State->ScaledChildEntity, Parent{m_State->ScaledParentEntity});
        w.AddComponentImmediate<Transform>(
            m_State->ScaledChildEntity,
            Transform::FromTRS(WorldPosition{3.0, 0.0, 0.0}, m_State->ChildLocalRot, Vector3(1.0f, 1.0f, 1.0f)));
        w.AddComponentImmediate<CharacterController>(m_State->ScaledChildEntity, cc);
        m_State->ExpectedScaledChildPose = GameEngine::Components::ComputeWorldPose(w, m_State->ScaledChildEntity);

        // World-only entity lacking Transform falls back to WorldTransform.
        const Transform worldOnlyPose =
            Transform::FromTRS(WorldPosition{-4.0, 1.5, 6.0}, m_State->ParentRot, Vector3(1.0f, 1.0f, 1.0f));
        WorldTransform worldOnlyWt{};
        worldOnlyWt.Position = worldOnlyPose.Position;
        worldOnlyWt.Basis = worldOnlyPose.Basis;
        m_State->WorldOnlyEntity = w.CreateEntity();
        w.AddComponentImmediate<WorldTransform>(m_State->WorldOnlyEntity, worldOnlyWt);
        w.AddComponentImmediate<CharacterController>(m_State->WorldOnlyEntity, cc);
    }

private:
    LateSpawnState* m_State;
};
} // namespace

TEST(CharacterController, CharacterCreatedAfterHierarchyUsesTransformAndParentChain)
{
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;
    using GameEngine::Mathematics::Quaternion;
    using GameEngine::Mathematics::ToRadians;
    using GameEngine::Mathematics::Vector3;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = GameEngine::PhysicsECS::PhysicsWorldService::Get();
    ASSERT_TRUE(AddGroundPlane(pw).IsValid());

    GameEngine::ECS::World world;
    GameEngine::PhysicsECS::RegisterPhysicsWorldHooks(world);

    LateSpawnState state;
    state.ParentRot = Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), ToRadians(90.0f));
    state.ChildLocalRot = Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), ToRadians(45.0f));

    GameEngine::ECS::SystemManager manager;
    {
        GameEngine::ECS::SystemScheduleBuilder builder;
        GameEngine::Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
        builder.Add<SpawnCharactersSystem>("NativeSimulation", GameEngine::ECS::SystemPhase::Extraction, 3,
                                           {"TransformHierarchy"}, &state);
        GameEngine::PhysicsECS::AddPhysicsSystemsToSchedule(builder);
        builder.BuildAndRegisterWithWaves(manager);
    }

    const float32 fixedStep = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
    RunScheduledFrame(world, manager, fixedStep);
    ASSERT_TRUE(state.Spawned);

    using PhysicsTransform = GameEngine::Physics::Transform;
    const CharacterController* rootCc = world.GetComponent<CharacterController>(state.RootEntity);
    ASSERT_NE(rootCc, nullptr);
    ASSERT_TRUE(rootCc->initialized);
    const PhysicsTransform rootBackend = pw.GetCharacterTransform(rootCc->character);
    EXPECT_NEAR(rootBackend.position.X, 27.0, 1e-4);
    EXPECT_NEAR(rootBackend.position.Y, 1.0, 1e-4);
    EXPECT_NEAR(rootBackend.position.Z, -3.0, 1e-4);

    const CharacterController* childCc = world.GetComponent<CharacterController>(state.ChildEntity);
    ASSERT_NE(childCc, nullptr);
    ASSERT_TRUE(childCc->initialized);
    const PhysicsTransform childBackend = pw.GetCharacterTransform(childCc->character);
    EXPECT_NEAR(childBackend.position.X, state.ExpectedChildPose.Position.X, 1e-4);
    EXPECT_NEAR(childBackend.position.Y, state.ExpectedChildPose.Position.Y, 1e-4);
    EXPECT_NEAR(childBackend.position.Z, state.ExpectedChildPose.Position.Z, 1e-4);
    const Vector3 forward(0.0f, 0.0f, 1.0f);
    const Vector3 expectedChildForward = (state.ParentRot * state.ChildLocalRot).Rotate(forward);
    const Vector3 actualChildForward = childBackend.rotation.Rotate(forward);
    EXPECT_NEAR(actualChildForward.x, expectedChildForward.x, 1e-4f);
    EXPECT_NEAR(actualChildForward.y, expectedChildForward.y, 1e-4f);
    EXPECT_NEAR(actualChildForward.z, expectedChildForward.z, 1e-4f);

    const CharacterController* scaledChildCc = world.GetComponent<CharacterController>(state.ScaledChildEntity);
    ASSERT_NE(scaledChildCc, nullptr);
    ASSERT_TRUE(scaledChildCc->initialized);
    const PhysicsTransform scaledChildBackend = pw.GetCharacterTransform(scaledChildCc->character);
    EXPECT_NEAR(scaledChildBackend.position.X, state.ExpectedScaledChildPose.Position.X, 1e-4);
    EXPECT_NEAR(scaledChildBackend.position.Y, state.ExpectedScaledChildPose.Position.Y, 1e-4);
    EXPECT_NEAR(scaledChildBackend.position.Z, state.ExpectedScaledChildPose.Position.Z, 1e-4);
    const auto& scaledQuat = scaledChildBackend.rotation.GetGLM();
    const float scaledQuatLenSq =
        scaledQuat.w * scaledQuat.w + scaledQuat.x * scaledQuat.x + scaledQuat.y * scaledQuat.y + scaledQuat.z * scaledQuat.z;
    EXPECT_NEAR(scaledQuatLenSq, 1.0f, 1e-5f);
    const Vector3 actualScaledChildForward = scaledChildBackend.rotation.Rotate(forward);
    EXPECT_NEAR(actualScaledChildForward.x, expectedChildForward.x, 1e-4f);
    EXPECT_NEAR(actualScaledChildForward.y, expectedChildForward.y, 1e-4f);
    EXPECT_NEAR(actualScaledChildForward.z, expectedChildForward.z, 1e-4f);

    const CharacterController* worldOnlyCc = world.GetComponent<CharacterController>(state.WorldOnlyEntity);
    ASSERT_NE(worldOnlyCc, nullptr);
    ASSERT_TRUE(worldOnlyCc->initialized);
    const PhysicsTransform worldOnlyBackend = pw.GetCharacterTransform(worldOnlyCc->character);
    EXPECT_NEAR(worldOnlyBackend.position.X, -4.0, 1e-4);
    EXPECT_NEAR(worldOnlyBackend.position.Y, 1.5, 1e-4);
    EXPECT_NEAR(worldOnlyBackend.position.Z, 6.0, 1e-4);
    const Vector3 expectedWorldOnlyForward = state.ParentRot.Rotate(forward);
    const Vector3 actualWorldOnlyForward = worldOnlyBackend.rotation.Rotate(forward);
    EXPECT_NEAR(actualWorldOnlyForward.x, expectedWorldOnlyForward.x, 1e-4f);
    EXPECT_NEAR(actualWorldOnlyForward.y, expectedWorldOnlyForward.y, 1e-4f);
    EXPECT_NEAR(actualWorldOnlyForward.z, expectedWorldOnlyForward.z, 1e-4f);
}

TEST(CharacterController, CharacterRecreationPreservesBackendPose)
{
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;
    using GameEngine::Mathematics::Quaternion;
    using GameEngine::Mathematics::ToRadians;
    using GameEngine::Mathematics::Vector3;
    using PhysicsTransform = GameEngine::Physics::Transform;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& physics = GameEngine::PhysicsECS::PhysicsWorldService::Get();
    GameEngine::ECS::World world;
    WalkingCharacterScene scene(world);
    const auto& clock = world.GetSimulationClock();

    const CharacterHandle initialCharacter = world.GetComponent<CharacterController>(scene.Entity)->character;
    const PhysicsTransform initialPose = physics.GetCharacterTransform(initialCharacter);
    ASSERT_GT(initialPose.position.X, 1.0);

    // Overwrite both Transform and WorldTransform with a different stale pose; live recreation must
    // preserve the backend pose rather than resetting to ECS transforms.
    const Quaternion staleRot = Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), ToRadians(90.0f));
    const Transform staleTransform =
        Transform::FromTRS(WorldPosition{-99.0, initialPose.position.Y, 42.0}, staleRot, Vector3(1.0f, 1.0f, 1.0f));
    *world.GetComponentForWrite<Transform>(scene.Entity) = staleTransform;
    auto* wt = world.GetComponentForWrite<WorldTransform>(scene.Entity);
    wt->Position = staleTransform.Position;
    wt->Basis = staleTransform.Basis;

    world.GetComponentForWrite<CharacterController>(scene.Entity)->motor = CharacterMotor::Dynamic;
    RunScheduledFrame(world, scene.Manager, static_cast<float32>(clock.GetFixedDeltaSeconds() * 0.5));
    ASSERT_EQ(clock.GetStepsThisFrame(), 0u);

    const CharacterController* recreated = world.GetComponent<CharacterController>(scene.Entity);
    ASSERT_EQ(recreated->createdMotor, CharacterMotor::Dynamic);
    const PhysicsTransform recreatedPose = physics.GetCharacterTransform(recreated->character);
    EXPECT_NEAR(recreatedPose.position.X, initialPose.position.X, 1e-4);
    EXPECT_NEAR(recreatedPose.position.Y, initialPose.position.Y, 1e-4);
    EXPECT_NEAR(recreatedPose.position.Z, initialPose.position.Z, 1e-4);
    const Vector3 forward(0.0f, 0.0f, 1.0f);
    const Vector3 initialForward = initialPose.rotation.Rotate(forward);
    const Vector3 recreatedForward = recreatedPose.rotation.Rotate(forward);
    EXPECT_NEAR(recreatedForward.x, initialForward.x, 1e-4f);
    EXPECT_NEAR(recreatedForward.y, initialForward.y, 1e-4f);
    EXPECT_NEAR(recreatedForward.z, initialForward.z, 1e-4f);
}

namespace
{
constexpr float32 kClipSpeed = 3.0f;
constexpr float32 kWishSpeed = 5.0f;

// A clip that moves the root bone along +X at kClipSpeed and does not loop.
GameEngine::SharedPtr<GameEngine::Animation::AnimationClip> MakeRootWalkClip(float32 seconds)
{
    using namespace GameEngine::Animation;
    AnimKeyframe start{};
    start.rotation[3] = 1.0f;
    start.scale[0] = start.scale[1] = start.scale[2] = 1.0f;
    AnimKeyframe end = start;
    end.time = seconds;
    end.translation[0] = kClipSpeed * seconds;
    AnimChannel channel{};
    channel.path = AnimPath::Translation;
    channel.keys = {start, end};
    auto clip = GameEngine::MakeShared<AnimationClip>(GameEngine::GUID::Generate(),
                                                      std::filesystem::path("Synthetic://RootWalk"));
    clip->SetChannelsAndDurationForTest({channel}, seconds);
    return clip;
}

// A clip that turns the root bone a quarter turn about up on the spot at an even rate and does not loop.
GameEngine::SharedPtr<GameEngine::Animation::AnimationClip> MakeRootQuarterTurnClip(float32 seconds)
{
    using namespace GameEngine::Animation;
    AnimKeyframe start{};
    start.rotation[3] = 1.0f;
    start.scale[0] = start.scale[1] = start.scale[2] = 1.0f;
    AnimKeyframe end = start;
    end.time = seconds;
    end.rotation[1] = std::sqrt(0.5f);
    end.rotation[3] = std::sqrt(0.5f);
    AnimChannel channel{};
    channel.path = AnimPath::Rotation;
    channel.keys = {start, end};
    auto clip = GameEngine::MakeShared<AnimationClip>(GameEngine::GUID::Generate(),
                                                      std::filesystem::path("Synthetic://RootQuarterTurn"));
    clip->SetChannelsAndDurationForTest({channel}, seconds);
    return clip;
}

// The angle about up from +Z to the way that `rotation` turns +Z.
double FacingOf(const GameEngine::Mathematics::Quaternion& rotation)
{
    const GameEngine::Mathematics::Vector3 forward = rotation.Rotate(GameEngine::Mathematics::Vector3(0.0f, 0.0f, 1.0f));
    return std::atan2(static_cast<double>(forward.x), static_cast<double>(forward.z));
}

// The scripts' place in a step, before the character controller. Adds the character in its first step, as
// OnFixedUpdate can, and then logs the character's X at the start of each step.
class RootWalkProbeSystem : public GameEngine::ECS::ISystem
{
public:
    static constexpr GameEngine::ECS::SystemCadence Cadence = GameEngine::ECS::SystemCadence::Simulation;

    explicit RootWalkProbeSystem(float32 clipSeconds, bool turns = false)
    {
        auto node = std::make_unique<GameEngine::Animation::ClipPlayerNode>();
        node->SetClip(turns ? MakeRootQuarterTurnClip(clipSeconds) : MakeRootWalkClip(clipSeconds));
        node->SetLooping(false);
        auto player = std::make_unique<GameEngine::Animation::AnimationGraphPlayer>();
        player->RootNode = std::move(node);
        m_GraphId = GameEngine::Animation::AnimationGraphStore::Instance().Create(std::move(player));
        StepX.reserve(4096);
        StepFacing.reserve(4096);
    }

    const char* GetName() const override { return "NativeSimulation"; }

    void Update(GameEngine::ECS::World& world, float32) override
    {
        if (!world.IsValid(Entity))
            AddWalker(world);
        StepX.push_back(CharacterX(world));
        const auto& physics = GameEngine::PhysicsECS::PhysicsWorldService::Get();
        const auto* controller = world.GetComponent<GameEngine::Components::CharacterController>(Entity);
        if (physics.IsCharacterValid(controller->character))
            StepFacing.push_back(FacingOf(physics.GetCharacterTransform(controller->character).rotation));
    }

    double CharacterX(const GameEngine::ECS::World& world) const
    {
        const auto& physics = GameEngine::PhysicsECS::PhysicsWorldService::Get();
        const auto* controller = world.GetComponent<GameEngine::Components::CharacterController>(Entity);
        return physics.IsCharacterValid(controller->character)
                   ? physics.GetCharacterTransform(controller->character).position.X
                   : PlaceOf(world, Entity).X;
    }

    GameEngine::ECS::EntityHandle Entity{};
    std::vector<double> StepX;
    // The physics character's facing at the start of each step that has a character.
    std::vector<double> StepFacing;

private:
    void AddWalker(GameEngine::ECS::World& world)
    {
        GameEngine::Components::CharacterController controller{};
        controller.desiredVelocityX = kWishSpeed;
        Entity = AddCharacterEntity(world, WorldPosition{0.0, 0.05, 0.0}, controller);
        GameEngine::Components::Animator animator{};
        animator.source = GameEngine::Components::AnimatorPlaybackSource::Graph;
        animator.graphRuntimeId = m_GraphId;
        animator.rootMotionLocal = true;
        world.AddComponentImmediate(Entity, animator);
    }

    GameEngine::uint64 m_GraphId = 0;
};

// A character on flat ground that a root-motion clip walks, on the schedule of a frame: the graph, the transform
// hierarchy, the scripts of a step and physics. Its desired velocity differs from the clip's speed.
struct RootWalkScene
{
    explicit RootWalkScene(float32 clipSeconds, bool turns = false)
    {
        using namespace GameEngine;
        EXPECT_TRUE(AddGroundPlane(PhysicsECS::PhysicsWorldService::Get()).IsValid());
        PhysicsECS::RegisterPhysicsWorldHooks(World);
        ECS::SystemScheduleBuilder builder;
        builder.Add<Engine::Renderer::AnimationGraphSystem>("AnimationGraph", ECS::SystemPhase::Animation, 1, {});
        Engine::Renderer::AddTransformHierarchyToSchedule(builder, {"AnimationGraph"});
        builder.Add<RootWalkProbeSystem>("NativeSimulation", ECS::SystemPhase::Early, 20, {"TransformHierarchy"},
                                         clipSeconds, turns);
        PhysicsECS::AddPhysicsSystemsToSchedule(builder);
        builder.BuildAndRegisterWithWaves(m_Manager);
        Probe = m_Manager.GetSystem<RootWalkProbeSystem>();
    }

    ~RootWalkScene() { GameEngine::Animation::AnimationGraphStore::Instance().ClearForTest(); }

    void RunFrames(int frames, float32 frameDelta)
    {
        for (int frame = 0; frame < frames; ++frame)
            RunScheduledFrame(World, m_Manager, frameDelta);
    }

    // Runs until the graph moves the character: its first pose gives no travel.
    void StartWalk(float32 frameDelta)
    {
        RunFrames(static_cast<int>(std::ceil(0.2f / frameDelta)), frameDelta);
        Probe->StepX.clear();
        Probe->StepFacing.clear();
    }

    // The speed of each logged step but the last, which has no later X.
    std::vector<double> StepSpeeds() const
    {
        std::vector<double> speeds;
        for (size_t i = 1; i < Probe->StepX.size(); ++i)
            speeds.push_back((Probe->StepX[i] - Probe->StepX[i - 1]) / World.GetSimulationClock().GetFixedDeltaSeconds());
        return speeds;
    }

    // Checks that each logged step moved the character at `speed`, within 1 %.
    void ExpectEachStepAt(double speed) const
    {
        const std::vector<double> speeds = StepSpeeds();
        ASSERT_FALSE(speeds.empty());
        const auto [slowest, fastest] = std::minmax_element(speeds.begin(), speeds.end());
        EXPECT_NEAR(*slowest, speed, speed * 0.01) << "the slowest of " << speeds.size() << " steps";
        EXPECT_NEAR(*fastest, speed, speed * 0.01) << "the fastest of " << speeds.size() << " steps";
    }

    double X() const { return Probe->CharacterX(World); }

    GameEngine::ECS::World World;
    RootWalkProbeSystem* Probe = nullptr;

private:
    GameEngine::ECS::SystemManager m_Manager;
};
} // namespace

// A step takes the travel of the frames since the last step: two or three of them at 144 frames per second, and a
// third of one at 20. The character still moves at the clip's speed in each step, and as far as the clip.
TEST(CharacterController, RootMotionMovesAtTheSpeedOfItsClipInEachStepAtEachFrameRate)
{
    for (const int framesPerSecond : {144, 90, 60, 50, 20})
    {
        SCOPED_TRACE(::testing::Message() << framesPerSecond << " frames per second");
        ScopedPhysicsWorldService service(SmallDeterministicSettings());
        RootWalkScene scene(12.0f);
        const float32 frameDelta = 1.0f / static_cast<float32>(framesPerSecond);
        scene.StartWalk(frameDelta);

        const double startX = scene.X();
        scene.RunFrames(10 * framesPerSecond, frameDelta);
        scene.ExpectEachStepAt(kClipSpeed);
        EXPECT_NEAR(scene.X() - startX, 10.0 * kClipSpeed, 0.06) << "ten seconds, give or take one step";
    }
}

// The travel is divided by game time, so a pause, a slower game and a faster clip keep the speed right. A pause holds
// the travel of the frames before it for the first step after it.
TEST(CharacterController, RootMotionSpeedFollowsThePauseTheTimeScaleAndTheSpeedScale)
{
    using GameEngine::Components::Animator;
    using GameEngine::Components::CharacterController;
    using GameEngine::ECS::SimulationClock;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    RootWalkScene scene(12.0f);
    SimulationClock& clock = scene.World.GetSimulationClock();
    constexpr float32 frameDelta = 1.0f / 144.0f;
    scene.StartWalk(frameDelta);

    while (!scene.World.GetComponent<CharacterController>(scene.Probe->Entity)->hasAnimationDisplacement)
        scene.RunFrames(1, frameDelta);
    clock.Pause(SimulationClock::PauseSource::Game);
    const double pausedX = scene.X();
    scene.RunFrames(100, frameDelta);
    EXPECT_EQ(scene.X(), pausedX) << "the character moves while the game is paused";
    clock.Resume(SimulationClock::PauseSource::Game);
    scene.RunFrames(144, frameDelta);
    scene.ExpectEachStepAt(kClipSpeed);

    ASSERT_TRUE(clock.SetTimeScale(0.5));
    const double slowStartX = scene.X();
    scene.RunFrames(2 * 144, frameDelta);
    scene.ExpectEachStepAt(kClipSpeed);
    EXPECT_NEAR(scene.X() - slowStartX, kClipSpeed, 0.06) << "two seconds at half speed";
    ASSERT_TRUE(clock.SetTimeScale(1.0));

    scene.World.GetComponentForWrite<Animator>(scene.Probe->Entity)->speedScale = 2.0f;
    scene.StartWalk(frameDelta);
    scene.RunFrames(144, frameDelta);
    scene.ExpectEachStepAt(2.0 * kClipSpeed);
}

// The clip ends between two frames. The character stops where the clip stops, and no later step moves it.
TEST(CharacterController, RootMotionStopsWithItsClip)
{
    constexpr float32 clipSeconds = 1.01f;
    for (const int framesPerSecond : {144, 50, 20})
    {
        SCOPED_TRACE(::testing::Message() << framesPerSecond << " frames per second");
        ScopedPhysicsWorldService service(SmallDeterministicSettings());
        RootWalkScene scene(clipSeconds);
        const float32 frameDelta = 1.0f / static_cast<float32>(framesPerSecond);
        scene.StartWalk(frameDelta);
        const double startX = scene.X();
        const auto* player = GameEngine::Animation::AnimationGraphStore::Instance().Get(
            scene.World.GetComponent<GameEngine::Components::Animator>(scene.Probe->Entity)->graphRuntimeId);
        const float32 clipTime =
            static_cast<const GameEngine::Animation::ClipPlayerNode*>(player->RootNode.get())->GetTime();

        scene.RunFrames(framesPerSecond, frameDelta);
        const std::vector<double> speeds = scene.StepSpeeds();
        EXPECT_LE(*std::max_element(speeds.begin(), speeds.end()), kClipSpeed * 1.01) << "a step is faster than the clip";
        EXPECT_NEAR(scene.X() - startX, kClipSpeed * (clipSeconds - clipTime), 0.06);

        scene.Probe->StepX.clear();
        scene.RunFrames(framesPerSecond, frameDelta);
        const std::vector<double> restSpeeds = scene.StepSpeeds();
        ASSERT_FALSE(restSpeeds.empty());
        EXPECT_NEAR(*std::max_element(restSpeeds.begin(), restSpeeds.end()), 0.0, 1.0e-3) << "a step after the clip's end";
    }
}

// A clip that turns on the spot turns the physics character and its drawn Transform by the turn of the clip after the
// walk starts, at each frame rate.
TEST(CharacterController, RootMotionTurnsTheCharacterAndItsTransform)
{
    constexpr float32 clipSeconds = 1.0f;
    constexpr double kQuarterTurn = 1.5707963267948966;
    for (const int framesPerSecond : {144, 50})
    {
        SCOPED_TRACE(::testing::Message() << framesPerSecond << " frames per second");
        ScopedPhysicsWorldService service(SmallDeterministicSettings());
        RootWalkScene scene(clipSeconds, true);
        const float32 frameDelta = 1.0f / static_cast<float32>(framesPerSecond);
        scene.StartWalk(frameDelta);
        const auto& physics = GameEngine::PhysicsECS::PhysicsWorldService::Get();
        const auto* controller =
            scene.World.GetComponent<GameEngine::Components::CharacterController>(scene.Probe->Entity);
        // The character's facing counts the turn that waits for the next step: at 144 frames per second a frame can
        // end without a step.
        const double startFacing = FacingOf(physics.GetCharacterTransform(controller->character).rotation) +
                                   static_cast<double>(controller->animationTurn);
        const auto* player = GameEngine::Animation::AnimationGraphStore::Instance().Get(
            scene.World.GetComponent<GameEngine::Components::Animator>(scene.Probe->Entity)->graphRuntimeId);
        const float32 clipTime =
            static_cast<const GameEngine::Animation::ClipPlayerNode*>(player->RootNode.get())->GetTime();

        scene.RunFrames(framesPerSecond, frameDelta);
        // Each step while the clip turns turns at the clip's rate over the step, whatever frames it takes. The window
        // ends well before the clip, whose last frame is short.
        const double stepTurn =
            kQuarterTurn * scene.World.GetSimulationClock().GetFixedDeltaSeconds() / static_cast<double>(clipSeconds);
        const std::vector<double>& stepFacing = scene.Probe->StepFacing;
        ASSERT_GT(stepFacing.size(), 31u);
        for (size_t step = 1; step <= 30u; ++step)
            EXPECT_NEAR(stepFacing[step] - stepFacing[step - 1], stepTurn, 1.0e-4) << "step " << step;
        EXPECT_EQ(controller->animationTurn, 0.0f) << "the clip stopped turning frames ago, so no turn waits";
        EXPECT_EQ(controller->animationTurnSeconds, 0.0f) << "the last piece of the turn takes its seconds";
        const double facing = FacingOf(physics.GetCharacterTransform(controller->character).rotation);
        // Within one frame's turn: the clip time read at the start and the facing differ by up to a frame.
        const double frameTurn = kQuarterTurn * static_cast<double>(frameDelta / clipSeconds);
        EXPECT_NEAR(facing - startFacing, kQuarterTurn * (clipSeconds - clipTime) / clipSeconds, frameTurn + 1.0e-3);
        const auto* transform = scene.World.GetComponent<GameEngine::Components::Transform>(scene.Probe->Entity);
        EXPECT_NEAR(FacingOf(transform->GetRotation()), facing, 1.0e-4) << "the drawn Transform does not face the turn";
    }
}

// A frame past the clock's step cap drops the turn of the time that the clock drops, as the travel drops its rest, so
// the character does not keep turning after its clip has stopped.
TEST(CharacterController, AFramePastTheStepCapDropsTheTurnOfTheDroppedTime)
{
    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    RootWalkScene scene(1.0f, true);
    scene.StartWalk(1.0f / 60.0f);
    scene.RunFrames(1, 1.0f);
    const auto* controller =
        scene.World.GetComponent<GameEngine::Components::CharacterController>(scene.Probe->Entity);
    EXPECT_LT(controller->animationTurnSeconds, scene.World.GetSimulationClock().GetFixedDeltaSeconds());
    EXPECT_LE(std::abs(controller->animationTurn), 1.5707963267948966 / 60.0 + 1.0e-6) << "the stall's turn waits";
}

// The step keeps the pose that the writeback blends from before it turns the character by the pending animation turn,
// so the drawn facing moves over the step and does not jump at its start.
TEST(CharacterController, TheStepKeepsThePoseBeforeItTurnsTheCharacter)
{
    using GameEngine::Components::CharacterController;
    constexpr double kQuarterTurn = 1.5707963267948966;
    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physics = GameEngine::PhysicsECS::PhysicsWorldService::Get();
    ASSERT_TRUE(AddGroundPlane(physics).IsValid());
    GameEngine::ECS::World world;
    GameEngine::PhysicsECS::RegisterPhysicsWorldHooks(world);
    const auto entity = AddCharacterEntity(world, WorldPosition{0.0, 1.0, 0.0}, CharacterController{});
    GameEngine::PhysicsECS::CharacterControllerSystem controllers;
    GameEngine::PhysicsECS::PhysicsStepSystem step;
    constexpr float32 dt = 1.0f / 60.0f;
    controllers.Update(world, dt);
    step.Update(world, dt);
    const auto* controller = world.GetComponent<CharacterController>(entity);
    ASSERT_TRUE(physics.IsCharacterValid(controller->character));

    world.GetComponentForWrite<CharacterController>(entity)->animationTurn = static_cast<float32>(kQuarterTurn);
    controllers.Update(world, dt);
    step.Update(world, dt);

    controller = world.GetComponent<CharacterController>(entity);
    ASSERT_TRUE(controller->HasPreviousPhysicsTransform);
    EXPECT_NEAR(FacingOf(controller->PreviousPhysicsTransform.rotation), 0.0, 1.0e-6) << "the blend starts turned";
    EXPECT_NEAR(FacingOf(physics.GetCharacterTransform(controller->character).rotation), kQuarterTurn, 1.0e-5);
    EXPECT_EQ(controller->animationTurn, 0.0f) << "a turn with no pending seconds is taken whole";
}

// A character made in a step has no animation update yet, and the first pose of its graph gives no travel. Until the
// graph gives travel, the desired velocity moves the character.
TEST(CharacterController, ACharacterMadeInAStepMovesAtItsDesiredVelocityUntilItsGraphGivesTravel)
{
    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    RootWalkScene scene(12.0f);
    constexpr float32 frameDelta = 1.0f / 20.0f;
    scene.RunFrames(5, frameDelta);

    const std::vector<double> speeds = scene.StepSpeeds();
    ASSERT_EQ(speeds.size(), 14u) << "five frames of three steps";
    for (size_t step = 0; step < speeds.size(); ++step)
        EXPECT_NEAR(speeds[step], step < 6u ? kWishSpeed : kClipSpeed, 0.03) << "step " << step + 1;
}

// A warm frame of a character that root motion walks asks no memory, with a step or without one.
TEST(CharacterController, AWarmRootMotionFrameAsksNoMemory)
{
    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    RootWalkScene scene(12.0f);
    constexpr float32 frameDelta = 1.0f / 144.0f;
    scene.StartWalk(frameDelta);
    scene.RunFrames(144, frameDelta);

    const GameEngine::Memory::AllocationCountScope allocations(GameEngine::Memory::CountWindow::Process);
    scene.RunFrames(12, frameDelta);
    EXPECT_EQ(allocations.Count(), 0u);
}

// A controller switched off before its character is made drops the travel and the turn that its graph gave meanwhile.
// Switched on ten frames later, its new character stands where it is made and keeps its facing.
TEST(CharacterController, AControllerSwitchedOffBeforeItsCharacterIsMadeDropsItsRootMotion)
{
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = GameEngine::PhysicsECS::PhysicsWorldService::Get();
    ASSERT_TRUE(AddGroundPlane(pw).IsValid());

    GameEngine::ECS::World world;
    GameEngine::PhysicsECS::RegisterPhysicsWorldHooks(world);
    // The travel and the turn that a graph gives before the first step makes the character: 2 m/s and 10 rad/s.
    CharacterController pending{};
    pending.hasAnimationDisplacement = true;
    pending.animationDisplacementX = 0.10f;
    pending.animationDisplacementSeconds = 0.05f;
    pending.animationTurn = 0.5f;
    pending.animationTurnSeconds = 0.05f;
    auto e = world.CreateEntity();
    world.AddComponentImmediate<Transform>(e, Transform{});
    world.AddComponentImmediate<WorldTransform>(e, WorldTransform{});
    world.AddComponentImmediate<CharacterController>(e, pending);

    GameEngine::PhysicsECS::PhysicsInitSystem physicsInit;
    GameEngine::PhysicsECS::CharacterControllerSystem system;
    constexpr float32 dt = 1.0f / 60.0f;
    // A frame start makes no character: only the controller system makes one.
    world.SwapLifecycleEvents();
    physicsInit.Update(world, dt);
    ASSERT_FALSE(world.GetComponent<CharacterController>(e)->character.IsValid());
    ASSERT_TRUE(world.GetComponent<CharacterController>(e)->hasAnimationDisplacement);

    GameEngine::ECS::Entity(&world, e).SetEnabled<CharacterController>(false);
    for (int frame = 0; frame < 10; ++frame)
    {
        world.SwapLifecycleEvents();
        physicsInit.Update(world, dt);
        system.Update(world, dt);
    }
    EXPECT_FALSE(world.GetComponent<CharacterController>(e)->hasAnimationDisplacement);
    EXPECT_EQ(world.GetComponent<CharacterController>(e)->animationTurn, 0.0f);

    GameEngine::ECS::Entity(&world, e).SetEnabled<CharacterController>(true);
    world.SwapLifecycleEvents();
    physicsInit.Update(world, dt);
    system.Update(world, dt);
    const auto character = world.GetComponent<CharacterController>(e)->character;
    ASSERT_TRUE(pw.IsCharacterValid(character));
    const auto made = pw.GetCharacterTransform(character);
    for (int step = 0; step < 3; ++step)
    {
        GameEngine::PhysicsECS::CharacterControllerSystem::TurnCharactersForStep(world, pw);
        pw.Step(dt, 1);
        system.Update(world, dt);
    }
    const auto after = pw.GetCharacterTransform(character);
    EXPECT_NEAR(after.position.X, made.position.X, 1e-4) << "the dropped travel moves the character 2 m/s";
    EXPECT_NEAR(after.position.Z, made.position.Z, 1e-4);
    EXPECT_NEAR(FacingOf(after.rotation), FacingOf(made.rotation), 1e-5) << "the dropped turn turns the character";
}
