#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Physics/PhysicsWorld.h"
#include "PhysicsECS/Components/BoxColliderShape.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "PhysicsECS/Systems/PhysicsInitSystem.h"
#include "PhysicsECS/Systems/PhysicsWorldHooks.h"
#include "PhysicsTestWorld.h"

#include <gtest/gtest.h>

#include <vector>

// The physics library lets a sleeping body stay in the air when the body under it goes. The physics world wakes it.
namespace
{
using namespace GameEngine;
using namespace GameEngine::Physics;

constexpr float32 kStep = 1.0f / 60.0f;
constexpr CollisionLayer kLayerThatMissesDynamic = Layers::UserStart;
const Vector3 kGroundHalf(3.0f, 0.5f, 3.0f);
const Vector3 kBoxHalf(0.25f, 0.25f, 0.25f);

PhysicsWorldSettings OneThreadSettings()
{
    PhysicsWorldSettings settings{};
    settings.gravity = Vector3(0.0f, -9.81f, 0.0f);
    settings.numThreads = 1;
    settings.layerCollisionMatrix.SetPair(kLayerThatMissesDynamic, Layers::Dynamic, false);
    return settings;
}

struct BodyPlace
{
    MotionType Motion = MotionType::Dynamic;
    WorldPosition Position{};
    Vector3 HalfExtents = kBoxHalf;
    CollisionLayer Layer = Layers::Dynamic;
    Quaternion Rotation = Quaternion::Identity();
    bool IsTrigger = false;
    bool StartsAwake = true;
};

BodyHandle AddBody(PhysicsWorld& world, ShapeHandle shape, const BodyPlace& place)
{
    BodySettings body{};
    body.shape = shape;
    body.motionType = place.Motion;
    body.position = place.Position;
    body.rotation = place.Rotation;
    body.layer = place.Motion == MotionType::Static && place.Layer == Layers::Dynamic ? Layers::Static : place.Layer;
    body.isSensor = place.IsTrigger;
    body.startAwake = place.StartsAwake;
    return world.CreateBody(body);
}

ShapeHandle BoxShape(PhysicsWorld& world, const Vector3& halfExtents)
{
    BoxShapeDef shape{};
    shape.halfExtents = halfExtents;
    return world.CreateShape(shape);
}

BodyHandle AddBox(PhysicsWorld& world, const BodyPlace& place)
{
    return AddBody(world, BoxShape(world, place.HalfExtents), place);
}

// Shapes of 6 m x 6 m with their flat top at the height 0.
ShapeHandle FlatHeightField(PhysicsWorld& world)
{
    HeightFieldShapeDef shape{};
    shape.SampleCount = 4u;
    shape.Samples.assign(16u, 0.0f);
    shape.Offset = Vector3(-3.0f, 0.0f, -3.0f);
    shape.Scale = Vector3(2.0f, 1.0f, 2.0f);
    return world.CreateShape(shape);
}

ShapeHandle FlatMesh(PhysicsWorld& world)
{
    MeshShapeDef shape{};
    shape.vertices = {{-3.0f, 0.0f, -3.0f}, {-3.0f, 0.0f, 3.0f}, {3.0f, 0.0f, 3.0f}, {3.0f, 0.0f, -3.0f}};
    shape.indices = {0u, 1u, 2u, 0u, 2u, 3u};
    return world.CreateShape(shape);
}

ShapeHandle TwoBoxes(PhysicsWorld& world)
{
    CompoundShapeDef shape{};
    for (const float32 side : {-1.5f, 1.5f})
        shape.children.push_back({.shape = BoxShape(world, Vector3(1.5f, 0.5f, 3.0f)), .position = Vector3(side, -0.5f, 0.0f)});
    return world.CreateShape(shape);
}

void RunSteps(PhysicsWorld& world, int steps)
{
    for (int step = 0; step < steps; ++step)
        world.Step(kStep);
}

uint32 CountAwake(PhysicsWorld& world)
{
    std::vector<BodyPose> poses;
    return world.GetMovingBodyPoses(poses, MovedBodyRecord::Keep);
}

double HeightOf(const PhysicsWorld& world, BodyHandle body)
{
    return world.GetBodyTransform(body).position.Y;
}
} // namespace

TEST(PhysicsBodyGone, ABoxFallsWhenTheBodyUnderItIsDestroyed)
{
    for (const MotionType motion : {MotionType::Static, MotionType::Kinematic, MotionType::Dynamic})
    {
        SCOPED_TRACE(static_cast<int>(motion));
        PhysicsWorld world(OneThreadSettings(), nullptr);
        AddBox(world, {.Motion = MotionType::Static, .Position = {0.0, -10.5, 0.0}, .HalfExtents = kGroundHalf});
        const BodyHandle ground = AddBox(world, {.Motion = motion, .Position = {0.0, -9.5, 0.0}, .HalfExtents = kGroundHalf});
        const BodyHandle lower = AddBox(world, {.Position = {0.0, -8.75, 0.0}});
        const BodyHandle upper = AddBox(world, {.Position = {0.0, -8.25, 0.0}});
        RunSteps(world, 240);
        ASSERT_EQ(CountAwake(world), 0u) << "the boxes must sleep before their ground goes";

        world.DestroyBody(ground);
        RunSteps(world, 60);

        EXPECT_NEAR(HeightOf(world, lower), -9.75, 0.05);
        EXPECT_NEAR(HeightOf(world, upper), -9.25, 0.05);
    }
}

TEST(PhysicsBodyGone, ABoxFallsWhenGroundOfAnyShapeIsDestroyed)
{
    for (ShapeHandle (*const makeShape)(PhysicsWorld&) : {&FlatHeightField, &FlatMesh, &TwoBoxes})
    {
        PhysicsWorld world(OneThreadSettings(), nullptr);
        const BodyHandle ground = AddBody(world, makeShape(world), {.Motion = MotionType::Static});
        const BodyHandle box = AddBox(world, {.Position = {0.2, 0.25, 0.1}});
        RunSteps(world, 240);
        ASSERT_EQ(CountAwake(world), 0u);
        ASSERT_NEAR(HeightOf(world, box), 0.25, 0.03) << "the box must stand on the ground";

        world.DestroyBody(ground);
        RunSteps(world, 60);
        EXPECT_LT(HeightOf(world, box), -4.0);
    }
}

TEST(PhysicsBodyGone, ABoxFallsWhenTheEntityUnderItGoes)
{
    using Components::PhysicsBody;
    using World = ECS::World;
    using Entity = ECS::EntityHandle;
    const auto destroy = [](World& world, Entity entity) { world.DestroyEntity(entity); };
    const auto disable = [](World& world, Entity entity) { world.SetEntityEnabledImmediate(entity, false); };
    const auto removeBody = [](World& world, Entity entity) { world.RemoveComponent<PhysicsBody>(entity); };
    for (void (*const go)(World&, Entity) : {+destroy, +disable, +removeBody})
    {
        TestUtils::ScopedPhysicsWorldService service(OneThreadSettings());
        PhysicsWorld& physics = PhysicsECS::PhysicsWorldService::Get();
        World world;
        PhysicsECS::RegisterPhysicsWorldHooks(world);
        const Entity ground = world.CreateEntity();
        world.AddComponentImmediate(ground, Components::Transform{});
        world.AddComponentImmediate(ground, Components::WorldTransform{});
        PhysicsBody body{};
        body.motionType = MotionType::Static;
        world.AddComponentImmediate(ground, body);
        world.AddComponentImmediate(ground, Components::PhysicsCollider{});
        world.AddComponentImmediate(ground, Components::BoxColliderShape{});
        PhysicsECS::PhysicsInitSystem init;
        init.Update(world, kStep);
        const BodyHandle box = AddBox(physics, {.Position = {0.0, 0.75, 0.0}});
        RunSteps(physics, 240);
        ASSERT_EQ(CountAwake(physics), 0u);
        ASSERT_NEAR(HeightOf(physics, box), 0.75, 0.03) << "the box must stand on the entity";

        go(world, ground);
        world.ProcessCommands();
        world.SwapLifecycleEvents();
        init.Update(world, kStep);
        RunSteps(physics, 60);
        EXPECT_LT(HeightOf(physics, box), -4.0);
    }
}

TEST(PhysicsBodyGone, ADynamicCharacterAndABoxOnACharacterFall)
{
    PhysicsWorld world(OneThreadSettings(), nullptr);
    const BodyHandle ground =
        AddBox(world, {.Motion = MotionType::Static, .Position = {0.0, -0.5, 0.0}, .HalfExtents = kGroundHalf});
    CharacterSettings settings{};
    settings.motor = CharacterMotor::Dynamic;
    const CharacterHandle character = world.CreateCharacter(settings);
    settings.position = {2.0, 0.0, 0.0};
    const CharacterHandle underABox = world.CreateCharacter(settings);
    const double top = settings.height;
    const BodyHandle box = AddBox(world, {.Position = {2.0, top + 0.1, 0.0}, .HalfExtents = Vector3(0.6f, 0.1f, 0.6f)});
    RunSteps(world, 240);
    ASSERT_EQ(CountAwake(world), 0u) << "all must sleep before something goes";

    world.DestroyCharacter(underABox);
    RunSteps(world, 60);
    EXPECT_NEAR(HeightOf(world, box), 0.1, 0.05);

    world.DestroyBody(ground);
    RunSteps(world, 60);
    EXPECT_LT(world.GetCharacterTransform(character).position.Y, -4.0);
}

TEST(PhysicsBodyGone, BodiesThatGoTogetherWakeNothing)
{
    constexpr int kPairs = 200;
    PhysicsWorld world(OneThreadSettings(), nullptr);
    std::vector<BodyHandle> floors;
    std::vector<BodyHandle> boxes;
    for (int i = 0; i < kPairs; ++i)
    {
        floors.push_back(AddBox(world, {.Motion = MotionType::Static,
                                        .Position = {i * 1.0, -0.5, 0.0},
                                        .HalfExtents = Vector3(0.6f, 0.5f, 0.6f)}));
        boxes.push_back(AddBox(world, {.Position = {i * 1.0, 0.25, 0.0}}));
    }
    RunSteps(world, 240);
    ASSERT_EQ(CountAwake(world), 0u);

    // The next scene has a sleeping box at each place of the old one.
    for (const BodyHandle floor : floors)
        world.DestroyBody(floor);
    for (const BodyHandle box : boxes)
        world.DestroyBody(box);
    for (int i = 0; i < kPairs; ++i)
        AddBox(world, {.Position = {i * 1.0, 0.25, 0.0}, .StartsAwake = false});
    EXPECT_EQ(CountAwake(world), 0u);
    RunSteps(world, 1);
    EXPECT_EQ(CountAwake(world), 0u);
}

TEST(PhysicsBodyGone, ABodyThatHeldNothingUpWakesNothing)
{
    PhysicsWorld world(OneThreadSettings(), nullptr);
    AddBox(world, {.Motion = MotionType::Static, .Position = {0.0, -0.5, 0.0}, .HalfExtents = Vector3(10.0f, 0.5f, 10.0f)});
    AddBox(world, {.Position = {0.0, 0.25, 0.0}});
    const BodyHandle trigger = AddBox(world, {.Motion = MotionType::Static, .IsTrigger = true});
    const BodyHandle onAnotherLayer = AddBox(world, {.Motion = MotionType::Static, .Layer = kLayerThatMissesDynamic});
    // It stands turned by 45 degrees, so the sleeping box is inside its bounding box and does not touch it.
    const BodyHandle turned = AddBox(world, {.Motion = MotionType::Static,
                                             .Position = {1.2, 1.0, 1.2},
                                             .HalfExtents = Vector3(1.0f, 1.0f, 1.0f),
                                             .Rotation = Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), 0.7853982f)});
    RunSteps(world, 240);
    ASSERT_EQ(CountAwake(world), 0u);

    for (const BodyHandle body : {trigger, onAnotherLayer, turned})
        world.DestroyBody(body);
    RunSteps(world, 1);
    EXPECT_EQ(CountAwake(world), 0u);
}

TEST(PhysicsBodyGone, AWarmWorldWakesTheSleepersWithoutMemory)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;

    PhysicsWorld world(OneThreadSettings(), nullptr);
    AddBox(world, {.Motion = MotionType::Static, .Position = {0.0, -10.5, 0.0}, .HalfExtents = Vector3(20.0f, 0.5f, 20.0f)});
    for (int i = 0; i < 20; ++i)
        AddBox(world, {.Position = {i - 10.0, -8.75, 0.0}});
    uint64 allocations = 1u;
    for (int round = 0; round < 2; ++round)
    {
        const BodyHandle ground = AddBox(world, {.Motion = MotionType::Kinematic,
                                                 .Position = {0.0, -9.5, 0.0},
                                                 .HalfExtents = Vector3(15.0f, 0.5f, 3.0f)});
        RunSteps(world, 240);
        ASSERT_EQ(CountAwake(world), 0u);
        const Memory::AllocationCountScope probe(Memory::CountWindow::ThisThread);
        world.DestroyBody(ground);
        world.Step(kStep);
        allocations = probe.Count();
        EXPECT_EQ(CountAwake(world), 20u);
    }
    EXPECT_EQ(allocations, 0u);
}
