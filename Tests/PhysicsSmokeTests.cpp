#include <gtest/gtest.h>

#include "ChangedRowsSince.h"
#include "EngineLogCapture.h"
#include "PagedTiledTerrain.h"
#include "PhysicsTestWorld.h"
#include "TerrainTestService.h"
#include "TestTempDir.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "FileSystem/FileReadQueue.h"
#include "PageStreaming/GeneratedHeightPageProvider.h"
#include "PageStreaming/Height/HeightLayerStore.h"
#include "PageStreaming/Height/HeightPageLayer.h"
#include "PageStreaming/Height/HeightStoreCache.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "PageStreaming/PageStore/PageStoreReader.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Mathematics/RectInt.h"
#include "Physics/PhysicsWorld.h"
#include "PhysicsECS/HeightFieldDataProvider.h"
#include "PhysicsECS/ProceduralMeshColliders.h"
#include "PendingGroundList.h"
#include "ProceduralMeshCollidersInternal.h"
#include "PhysicsECS/PhysicsEntityEventCallbacks.h"
#include "PhysicsECS/PhysicsScriptApi.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "PhysicsECS/Components/BoxColliderShape.h"
#include "PhysicsECS/Components/CapsuleColliderShape.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/HeightFieldColliderShape.h"
#include "PhysicsECS/Components/KinematicBody.h"
#include "PhysicsECS/Components/MeshColliderShape.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "PhysicsECS/Components/PhysicsColliderOwner.h"
#include "PhysicsECS/Components/PhysicsEventBuffers.h"
#include "PhysicsECS/Components/PhysicsWorldSettingsComponent.h"
#include "PhysicsECS/Components/PlaneColliderShape.h"
#include "PhysicsECS/Components/SphereColliderShape.h"
#include "PhysicsECS/PhysicsWorldSettingsHelpers.h"
#include "PhysicsECS/Systems/CharacterControllerSystem.h"
#include "PhysicsECS/Systems/CharacterControllerWritebackSystem.h"
#include "PhysicsECS/Systems/PhysicsInitSystem.h"
#include "PhysicsECS/Systems/PhysicsStepSystem.h"
#include "PhysicsECS/Systems/PhysicsWorldBootstrapSystem.h"
#include "PhysicsECS/Systems/PhysicsWorldHooks.h"
#include "PhysicsECS/Systems/PhysicsWritebackSystem.h"
#include "PhysicsECS/Systems/RegisterPhysicsSystems.h"
#include "Systems/PhysicsPoseWriteback.h"

#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/HeightPageStoreLoader.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/Systems/RegisterTerrainSystems.h"
#include "TerrainECS/Systems/TerrainExtractionSystem.h"
#include "TerrainECS/Systems/TerrainPhysicsSystem.h"
#include "TerrainECS/Systems/TerrainWorldHooks.h"
#include "Ground/GroundPoints.h"
#include "Components/Terrain/GroundStreamingSource.h"
#include "TerrainECS/Components/TerrainPageCollider.h"
#include "TerrainECS/Components/TerrainPlanetPageCollider.h"
#include "TerrainECS/Planet/PlanetChart.h"
#include "TerrainECS/Planet/PlanetPageRequester.h"
#include "TerrainECS/TerrainHeightFunction/ITerrainHeightFunction.h"
#include "TerrainECS/TerrainHeightPageDriver.h"
#include "TerrainECS/TerrainPages.h"
#include "TerrainECS/TerrainSizingPlan.h"
#include "Rendering/Core/Device.h"
#include "Scripting/ScriptsConfig.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "Components/RuntimeOnlyEntity.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/Transform.h"
#include "Components/TransformDirtyFeed.h"
#include "Core/CpuProfiler.h"
#include "ECS/DisabledInHierarchySystem.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SystemScheduling.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "ECSModules/Rendering/Systems/TransformHierarchyLateSystem.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "Assets/AnimationClip.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/SkeletonRef.h"
#include "Scene/RuntimeState.h"
#include "Scene/SceneIO.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{
using GameEngine::TestUtils::RunScheduledFrame;
using GameEngine::TestUtils::ScopedPhysicsWorldService;
using GameEngine::TestUtils::ScopedTerrainService;
using GameEngine::TestUtils::SmallDeterministicSettings;
using GameEngine::TestUtils::StepScript;

// The engine over a temporary workspace with no scripts, for a test that loads an asset by GUID. Declare it
// before the scoped services: its shutdown runs after theirs.
struct ScopedEngineCore
{
    ScopedEngineCore() : Workspace(GameEngine::TestUtils::MakeUniqueTempDirectory("GameEngine_PhysicsSmokeTests"))
    {
        using namespace GameEngine;
        EngineCore& engine = EngineCore::GetInstance();
        ScriptsConfig scripts;
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        engine.SetScriptsConfig(scripts);
        std::filesystem::create_directories(Workspace.Path() / "Assets");
        ApplicationConfig config;
        config.WorkspaceDirectory = Workspace.Path().string();
        config.EnableEditor = false;
        Initialized = engine.Initialize(config);
    }

    ~ScopedEngineCore() { GameEngine::EngineCore::GetInstance().Shutdown(); }

    GameEngine::TestUtils::ScopedTempDir Workspace;
    bool Initialized = false;
};

TEST(Physics, FallingSphereHitsPlane)
{
    using namespace GameEngine::Physics;

    PhysicsWorldSettings settings = SmallDeterministicSettings();

    PhysicsWorld world(settings, nullptr);

    // Verify contact callbacks fire (high-level event plumbing test).
    int contactBeginCount = 0;
    world.SetContactCallback([&](const ContactEvent& e)
                             {
                                 if (e.state == ContactState::Begin)
                                     ++contactBeginCount;
                             });

    // Static plane at y=0 with normal +Y.
    PlaneShapeDef plane{};
    plane.normal = Vector3(0.0f, 1.0f, 0.0f);
    plane.d = 0.0f;
    plane.halfExtent = 2000.0f;
    const ShapeHandle planeShape = world.CreateShape(plane);
    ASSERT_TRUE(planeShape.IsValid());

    BodySettings ground{};
    ground.shape = planeShape;
    ground.motionType = MotionType::Static;
    ground.layer = Layers::Static;
    ground.userData = 111;
    const BodyHandle groundBody = world.CreateBody(ground);
    ASSERT_TRUE(groundBody.IsValid());

    // Dynamic sphere above the plane.
    const float32 radius = 0.5f;
    SphereShapeDef sphere{};
    sphere.radius = radius;
    const ShapeHandle sphereShape = world.CreateShape(sphere);
    ASSERT_TRUE(sphereShape.IsValid());

    BodySettings ball{};
    ball.shape = sphereShape;
    ball.motionType = MotionType::Dynamic;
    ball.layer = Layers::Dynamic;
    ball.mass = 1.0f;
    ball.position = WorldPosition{0.0, 5.0, 0.0};
    ball.startAwake = true;
    ball.userData = 222;
    const BodyHandle ballBody = world.CreateBody(ball);
    ASSERT_TRUE(ballBody.IsValid());

    // Step for a few seconds.
    constexpr float32 dt = 1.0f / 60.0f;
    for (int i = 0; i < 240; ++i)
    {
        world.Step(dt, 1);
    }

    EXPECT_GT(contactBeginCount, 0);

    const Transform t = world.GetBodyTransform(ballBody);
    EXPECT_LT(t.position.Y, 5.0f);
    // Should not tunnel through the plane.
    EXPECT_GT(t.position.Y, radius * 0.5f);
}

// 300 km from the origin a float holds a position to 31 mm. An impulse 10 mm off the center
// of a body there spins it: the point is exact.
TEST(Physics, ImpulseAtAPointFarFromTheOriginSpinsTheBody)
{
    using namespace GameEngine::Physics;

    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    SphereShapeDef sphere{};
    sphere.radius = 0.5f;
    BodySettings ball{};
    ball.shape = world.CreateShape(sphere);
    ball.motionType = MotionType::Dynamic;
    ball.layer = Layers::Dynamic;
    ball.mass = 1.0f;
    ball.position = WorldPosition{300000.0, 0.0, 0.0};
    ball.startAwake = true;
    const BodyHandle body = world.CreateBody(ball);
    ASSERT_TRUE(body.IsValid());

    // A unit impulse along +Y at 10 mm along +X: the angular impulse is 0.01 about +Z, and a
    // solid sphere of 1 kg and radius 0.5 m has an inertia of 0.1.
    world.AddImpulseAtPosition(body, Vector3(0.0f, 1.0f, 0.0f), WorldPosition{300000.01, 0.0, 0.0});
    EXPECT_NEAR(world.GetAngularVelocity(body).z, 0.1f, 1e-3f);
    EXPECT_NEAR(world.GetLinearVelocity(body).y, 1.0f, 1e-4f);
}

// The batched velocity read gives each body what GetLinearVelocity gives it, in the order asked, and zero
// for a static body, for a handle that names no body and for a removed body.
TEST(Physics, GetLinearVelocitiesReadsEachBodyInOrder)
{
    using namespace GameEngine::Physics;

    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    SphereShapeDef sphere{};
    sphere.radius = 0.5f;
    BodySettings settings{};
    settings.shape = world.CreateShape(sphere);
    settings.motionType = MotionType::Dynamic;
    settings.layer = Layers::Dynamic;
    settings.startAwake = true;
    settings.position = WorldPosition{0.0, 0.0, 0.0};
    const BodyHandle slow = world.CreateBody(settings);
    settings.position = WorldPosition{10.0, 0.0, 0.0};
    const BodyHandle fast = world.CreateBody(settings);
    settings.position = WorldPosition{30.0, 0.0, 0.0};
    const BodyHandle removed = world.CreateBody(settings);
    world.SetLinearVelocity(removed, Vector3(5.0f, 0.0f, 0.0f));
    world.DestroyBody(removed);
    settings.motionType = MotionType::Static;
    settings.layer = Layers::Static;
    settings.position = WorldPosition{20.0, 0.0, 0.0};
    const BodyHandle wall = world.CreateBody(settings);
    world.SetLinearVelocity(slow, Vector3(1.0f, 0.0f, 0.0f));
    world.SetLinearVelocity(fast, Vector3(0.0f, -2.0f, 300.0f));

    const std::array<BodyHandle, 5> bodies{fast, BodyHandle{}, wall, slow, removed};
    std::array<Vector3, 5> velocities{};
    world.GetLinearVelocities(bodies, velocities);
    const std::array<Vector3, 5> expected{world.GetLinearVelocity(fast), Vector3(), Vector3(),
                                          world.GetLinearVelocity(slow), Vector3()};
    for (std::size_t i = 0; i < bodies.size(); ++i)
    {
        EXPECT_EQ(velocities[i].x, expected[i].x) << "body " << i;
        EXPECT_EQ(velocities[i].y, expected[i].y) << "body " << i;
        EXPECT_EQ(velocities[i].z, expected[i].z) << "body " << i;
    }
    EXPECT_EQ(velocities[0].z, 300.0f) << "the fast body's velocity was not read";
    EXPECT_EQ(velocities[3].x, 1.0f) << "the slow body's velocity was not read";
}

// A ball that lands on a box 300 km from the origin reports the contact point under its center,
// to the millimeter: a float would put it on the 31 mm grid.
TEST(Physics, ContactPointFarFromTheOriginIsExact)
{
    using namespace GameEngine::Physics;

    PhysicsWorld world(SmallDeterministicSettings(), nullptr);
    WorldPosition contact{};
    bool touched = false;
    world.SetContactCallback([&](const ContactEvent& e)
                             {
                                 if (e.state != ContactState::Begin || touched)
                                     return;
                                 touched = true;
                                 contact = e.point;
                             });

    constexpr double kFar = 300000.0;
    BoxShapeDef box{};
    box.halfExtents = Vector3(5.0f, 0.5f, 5.0f);
    BodySettings ground{};
    ground.shape = world.CreateShape(box);
    ground.motionType = MotionType::Static;
    ground.layer = Layers::Static;
    ground.position = WorldPosition{kFar, 0.0, 0.0};
    ASSERT_TRUE(world.CreateBody(ground).IsValid());

    SphereShapeDef sphere{};
    sphere.radius = 0.5f;
    BodySettings ball{};
    ball.shape = world.CreateShape(sphere);
    ball.motionType = MotionType::Dynamic;
    ball.layer = Layers::Dynamic;
    ball.mass = 1.0f;
    ball.position = WorldPosition{kFar + 0.012, 1.1, 0.0};
    ball.startAwake = true;
    ASSERT_TRUE(world.CreateBody(ball).IsValid());

    for (int i = 0; i < 60 && !touched; ++i)
        world.Step(1.0f / 60.0f, 1);

    ASSERT_TRUE(touched);
    EXPECT_NEAR(contact.X, kFar + 0.012, 1e-3);
    EXPECT_NEAR(contact.Z, 0.0, 1e-3);
}

TEST(Physics, EntityCallbacks_ContactBeginEnd)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;

    PhysicsWorldSettings settings = SmallDeterministicSettings();
    ScopedPhysicsWorldService svc(settings);
    auto& world = PhysicsWorldService::Get();

    const uint64 groundEid = ECS::EntityHandle(1001u, 1u).Bits();
    const uint64 ballEid = ECS::EntityHandle(1002u, 1u).Bits();

    int beginCount = 0;
    int endCount = 0;
    bool sawOtherGroundOnBegin = false;

    const auto beginId = PhysicsEntityEventCallbacks::SubscribeContactBegin(
        ECS::EntityHandle::FromBits(ballEid),
        [&](const EntityContactEvent& e)
        {
            ++beginCount;
            if (e.other == ECS::EntityHandle::FromBits(groundEid))
                sawOtherGroundOnBegin = true;
        });

    const auto endId = PhysicsEntityEventCallbacks::SubscribeContactEnd(
        ECS::EntityHandle::FromBits(ballEid),
        [&](const EntityContactEvent& /*e*/)
        {
            ++endCount;
        });

    // Static plane at y=0 with normal +Y.
    PlaneShapeDef plane{};
    plane.normal = Vector3(0.0f, 1.0f, 0.0f);
    plane.d = 0.0f;
    plane.halfExtent = 2000.0f;
    const ShapeHandle planeShape = world.CreateShape(plane);
    ASSERT_TRUE(planeShape.IsValid());

    BodySettings ground{};
    ground.shape = planeShape;
    ground.motionType = MotionType::Static;
    ground.layer = Layers::Static;
    ground.restitution = 0.9f;
    ground.userData = groundEid; // PhysicsECS convention: ECS entity id
    const BodyHandle groundBody = world.CreateBody(ground);
    ASSERT_TRUE(groundBody.IsValid());

    // Dynamic sphere above the plane with high restitution so it bounces (generates End events).
    SphereShapeDef sphere{};
    sphere.radius = 0.5f;
    const ShapeHandle sphereShape = world.CreateShape(sphere);
    ASSERT_TRUE(sphereShape.IsValid());

    BodySettings ball{};
    ball.shape = sphereShape;
    ball.motionType = MotionType::Dynamic;
    ball.layer = Layers::Dynamic;
    ball.mass = 1.0f;
    ball.position = WorldPosition{0.0, 5.0, 0.0};
    ball.startAwake = true;
    ball.restitution = 0.9f;
    ball.userData = ballEid; // PhysicsECS convention: ECS entity id
    const BodyHandle ballBody = world.CreateBody(ball);
    ASSERT_TRUE(ballBody.IsValid());

    constexpr float32 dt = 1.0f / 60.0f;
    for (int i = 0; i < 600; ++i)
        world.Step(dt, 1);

    EXPECT_GT(beginCount, 0);
    EXPECT_TRUE(sawOtherGroundOnBegin);
    EXPECT_GT(endCount, 0);

    PhysicsEntityEventCallbacks::Unsubscribe(beginId);
    PhysicsEntityEventCallbacks::Unsubscribe(endId);
}

TEST(Physics, EntityCallbacks_TriggerEnterExit)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;

    PhysicsWorldSettings settings = SmallDeterministicSettings();
    ScopedPhysicsWorldService svc(settings);
    auto& world = PhysicsWorldService::Get();

    const uint64 triggerEid = ECS::EntityHandle(2001u, 1u).Bits();
    const uint64 ballEid = ECS::EntityHandle(2002u, 1u).Bits();

    int triggerEnterFromTrigger = 0;
    int triggerExitFromTrigger = 0;
    int triggerEnterFromOther = 0;
    int triggerExitFromOther = 0;

    PhysicsEntityEventCallbacks::SubscribeTriggerEnter(
        ECS::EntityHandle::FromBits(triggerEid),
        [&](const EntityTriggerEvent& e)
        {
            if (e.selfIsTrigger)
                ++triggerEnterFromTrigger;
        });
    PhysicsEntityEventCallbacks::SubscribeTriggerExit(
        ECS::EntityHandle::FromBits(triggerEid),
        [&](const EntityTriggerEvent& e)
        {
            if (e.selfIsTrigger)
                ++triggerExitFromTrigger;
        });

    PhysicsEntityEventCallbacks::SubscribeTriggerEnter(
        ECS::EntityHandle::FromBits(ballEid),
        [&](const EntityTriggerEvent& e)
        {
            if (!e.selfIsTrigger)
                ++triggerEnterFromOther;
        });
    PhysicsEntityEventCallbacks::SubscribeTriggerExit(
        ECS::EntityHandle::FromBits(ballEid),
        [&](const EntityTriggerEvent& e)
        {
            if (!e.selfIsTrigger)
                ++triggerExitFromOther;
        });

    // Sensor box centered at origin, top face at y=0.
    BoxShapeDef box{};
    box.halfExtents = Vector3(10.0f, 0.5f, 10.0f);
    const ShapeHandle boxShape = world.CreateShape(box);
    ASSERT_TRUE(boxShape.IsValid());

    BodySettings sensor{};
    sensor.shape = boxShape;
    sensor.motionType = MotionType::Static;
    sensor.layer = Layers::Static;
    sensor.isSensor = true;
    sensor.position = WorldPosition{0.0, -0.5, 0.0};
    sensor.userData = triggerEid;
    const BodyHandle sensorBody = world.CreateBody(sensor);
    ASSERT_TRUE(sensorBody.IsValid());

    // Dynamic sphere above the sensor.
    SphereShapeDef sphere{};
    sphere.radius = 0.5f;
    const ShapeHandle sphereShape = world.CreateShape(sphere);
    ASSERT_TRUE(sphereShape.IsValid());

    BodySettings ball{};
    ball.shape = sphereShape;
    ball.motionType = MotionType::Dynamic;
    ball.layer = Layers::Dynamic;
    ball.mass = 1.0f;
    ball.position = WorldPosition{0.0, 5.0, 0.0};
    ball.startAwake = true;
    ball.userData = ballEid;
    const BodyHandle ballBody = world.CreateBody(ball);
    ASSERT_TRUE(ballBody.IsValid());

    constexpr float32 dt = 1.0f / 60.0f;
    for (int i = 0; i < 240; ++i)
        world.Step(dt, 1);

    EXPECT_GT(triggerEnterFromTrigger, 0);
    EXPECT_GT(triggerExitFromTrigger, 0);
    EXPECT_GT(triggerEnterFromOther, 0);
    EXPECT_GT(triggerExitFromOther, 0);
}

TEST(Physics, EntityCallbacks_UnsubscribeStopsCallbacks)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;

    PhysicsWorldSettings settings = SmallDeterministicSettings();
    ScopedPhysicsWorldService svc(settings);
    auto& world = PhysicsWorldService::Get();

    const uint64 groundEid = ECS::EntityHandle(3001u, 1u).Bits();
    const uint64 ballEid = ECS::EntityHandle(3002u, 1u).Bits();

    int beginCount = 0;
    const auto id = PhysicsEntityEventCallbacks::SubscribeContactBegin(
        ECS::EntityHandle::FromBits(ballEid),
        [&](const EntityContactEvent& /*e*/)
        {
            ++beginCount;
        });
    PhysicsEntityEventCallbacks::Unsubscribe(id);

    // Static plane at y=0 with normal +Y.
    PlaneShapeDef plane{};
    plane.normal = Vector3(0.0f, 1.0f, 0.0f);
    plane.d = 0.0f;
    plane.halfExtent = 2000.0f;
    const ShapeHandle planeShape = world.CreateShape(plane);
    ASSERT_TRUE(planeShape.IsValid());

    BodySettings ground{};
    ground.shape = planeShape;
    ground.motionType = MotionType::Static;
    ground.layer = Layers::Static;
    ground.userData = groundEid;
    const BodyHandle groundBody = world.CreateBody(ground);
    ASSERT_TRUE(groundBody.IsValid());

    // Dynamic sphere above the plane.
    SphereShapeDef sphere{};
    sphere.radius = 0.5f;
    const ShapeHandle sphereShape = world.CreateShape(sphere);
    ASSERT_TRUE(sphereShape.IsValid());

    BodySettings ball{};
    ball.shape = sphereShape;
    ball.motionType = MotionType::Dynamic;
    ball.layer = Layers::Dynamic;
    ball.mass = 1.0f;
    ball.position = WorldPosition{0.0, 5.0, 0.0};
    ball.startAwake = true;
    ball.userData = ballEid;
    const BodyHandle ballBody = world.CreateBody(ball);
    ASSERT_TRUE(ballBody.IsValid());

    constexpr float32 dt = 1.0f / 60.0f;
    for (int i = 0; i < 240; ++i)
        world.Step(dt, 1);

    EXPECT_EQ(beginCount, 0);
}

namespace
{
// A static plane at y=0 and a bouncing sphere dropped from y=5, with the ECS entity ids as user data.
void DropBallOnPlane(GameEngine::Physics::PhysicsWorld& world, GameEngine::uint64 groundEid, GameEngine::uint64 ballEid)
{
    using namespace GameEngine::Physics;
    PlaneShapeDef plane{};
    plane.normal = Vector3(0.0f, 1.0f, 0.0f);
    plane.halfExtent = 2000.0f;
    BodySettings ground{};
    ground.shape = world.CreateShape(plane);
    ground.motionType = MotionType::Static;
    ground.layer = Layers::Static;
    ground.restitution = 0.9f;
    ground.userData = groundEid;
    ASSERT_TRUE(world.CreateBody(ground).IsValid());

    SphereShapeDef sphere{};
    sphere.radius = 0.5f;
    BodySettings ball{};
    ball.shape = world.CreateShape(sphere);
    ball.motionType = MotionType::Dynamic;
    ball.layer = Layers::Dynamic;
    ball.position = WorldPosition{0.0, 5.0, 0.0};
    ball.restitution = 0.9f;
    ball.userData = ballEid;
    ASSERT_TRUE(world.CreateBody(ball).IsValid());
}
} // namespace

TEST(Physics, EntityCallbacks_HandlerThatUnsubscribesItselfLeavesTheOthersCalled)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    const uint64 groundEid = ECS::EntityHandle(3101u, 1u).Bits();
    const uint64 ballEid = ECS::EntityHandle(3102u, 1u).Bits();
    const ECS::EntityHandle ballEntity = ECS::EntityHandle::FromBits(ballEid);

    // The first contact reaches both handlers; the first one ends its own subscription while the
    // delivery runs, and the second must still be called for that contact.
    int step = 0;
    int onceCount = 0;
    int onceStep = -1;
    bool otherCalledWithOnce = false;
    PhysicsEntityEventCallbacks::SubscriptionId onceId = 0;
    onceId = PhysicsEntityEventCallbacks::SubscribeContactBegin(ballEntity, [&](const EntityContactEvent&)
                                                                {
                                                                    ++onceCount;
                                                                    onceStep = step;
                                                                    PhysicsEntityEventCallbacks::Unsubscribe(onceId);
                                                                });
    PhysicsEntityEventCallbacks::SubscribeContactBegin(ballEntity, [&](const EntityContactEvent&)
                                                       { otherCalledWithOnce = otherCalledWithOnce || step == onceStep; });

    DropBallOnPlane(PhysicsWorldService::Get(), groundEid, ballEid);
    for (step = 0; step < 600; ++step)
        PhysicsWorldService::Get().Step(1.0f / 60.0f, 1);

    EXPECT_EQ(onceCount, 1);
    EXPECT_TRUE(otherCalledWithOnce);
}

TEST(Physics, EntityCallbacks_ASubscribeDuringADeliveryLeavesThatContactDeliveredWhole)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    const ECS::EntityHandle groundEntity(3111u, 1u);
    const ECS::EntityHandle ballEntity(3112u, 1u);

    // At the first contact, the ball's first handler subscribes entities that the map does not hold yet,
    // which grows the map while the delivery runs. The ball's second handler and the ground's handler
    // must still be called for that contact.
    constexpr uint32 kAddedEntities = 64;
    int step = 0;
    int firstStep = -1;
    int secondFirstStep = -1;
    int groundFirstStep = -1;
    PhysicsEntityEventCallbacks::SubscribeContactBegin(ballEntity,
                                                       [&](const EntityContactEvent&)
                                                       {
                                                           if (firstStep >= 0)
                                                               return;
                                                           firstStep = step;
                                                           for (uint32 i = 0; i < kAddedEntities; ++i)
                                                               PhysicsEntityEventCallbacks::SubscribeContactBegin(
                                                                   ECS::EntityHandle(3000u + i, 1u), [](const EntityContactEvent&) {});
                                                       });
    PhysicsEntityEventCallbacks::SubscribeContactBegin(
        ballEntity, [&](const EntityContactEvent&) { secondFirstStep = secondFirstStep < 0 ? step : secondFirstStep; });
    PhysicsEntityEventCallbacks::SubscribeContactBegin(
        groundEntity, [&](const EntityContactEvent&) { groundFirstStep = groundFirstStep < 0 ? step : groundFirstStep; });

    DropBallOnPlane(PhysicsWorldService::Get(), groundEntity.Bits(), ballEntity.Bits());
    for (step = 0; step < 600 && firstStep < 0; ++step)
        PhysicsWorldService::Get().Step(1.0f / 60.0f, 1);

    ASSERT_GE(firstStep, 0);
    EXPECT_EQ(secondFirstStep, firstStep);
    EXPECT_EQ(groundFirstStep, firstStep);
}

TEST(Physics, EntityCallbacks_EndedRunsOnceWhenTheSubscriptionEnds)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    const ECS::EntityHandle entity(3201u, 1u);
    int unsubscribedEnded = 0;
    int clearedEnded = 0;
    const auto unsubscribed = PhysicsEntityEventCallbacks::SubscribeContactBegin(
        entity, [](const EntityContactEvent&) {}, [&] { ++unsubscribedEnded; });
    PhysicsEntityEventCallbacks::SubscribeTriggerEnter(entity, [](const EntityTriggerEvent&) {}, [&] { ++clearedEnded; });

    PhysicsEntityEventCallbacks::Unsubscribe(unsubscribed);
    PhysicsEntityEventCallbacks::Unsubscribe(unsubscribed);
    EXPECT_EQ(unsubscribedEnded, 1);
    EXPECT_EQ(clearedEnded, 0);

    PhysicsEntityEventCallbacks::ClearAll();
    EXPECT_EQ(unsubscribedEnded, 1);
    EXPECT_EQ(clearedEnded, 1);
}

TEST(Physics, EntityCallbacks_WorldShutdownEndsEverySubscription)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    int ended = 0;
    PhysicsEntityEventCallbacks::SubscribeContactBegin(ECS::EntityHandle(3301u, 1u),
                                                       [](const EntityContactEvent&) {}, [&] { ++ended; });

    PhysicsWorldService::Shutdown();

    EXPECT_EQ(ended, 1);
}

// The last subscription ends inside its own handler while another world contact listener exists:
// the router's world listeners stay in place for the rest of that delivery, so the other listener
// still sees the contact.
TEST(Physics, EntityCallbacks_LastSubscriptionEndingInItsHandlerKeepsLaterWorldListeners)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    const uint64 groundEid = ECS::EntityHandle(3401u, 1u).Bits();
    const uint64 ballEid = ECS::EntityHandle(3402u, 1u).Bits();
    int step = 0;
    int oursStep = -1;
    int ours = 0;
    bool laterSawIt = false;
    PhysicsEntityEventCallbacks::SubscriptionId id = 0;
    id = PhysicsEntityEventCallbacks::SubscribeContactBegin(ECS::EntityHandle::FromBits(ballEid),
                                                            [&](const EntityContactEvent&)
                                                            {
                                                                ++ours;
                                                                oursStep = step;
                                                                PhysicsEntityEventCallbacks::Unsubscribe(id);
                                                            });
    const auto later = PhysicsWorldService::Get().AddContactListener(
        [&](const Physics::ContactEvent& e)
        {
            if (e.state == Physics::ContactState::Begin && step == oursStep)
                laterSawIt = true;
        });
    DropBallOnPlane(PhysicsWorldService::Get(), groundEid, ballEid);
    for (step = 0; step < 600; ++step)
        PhysicsWorldService::Get().Step(1.0f / 60.0f, 1);
    PhysicsWorldService::Get().RemoveContactListener(later);

    EXPECT_EQ(ours, 1);
    EXPECT_TRUE(laterSawIt);
}

namespace
{
// A Simulation system with no access that shares the physics step's wave.
class StepWavePeerSystem : public GameEngine::ECS::ISystem
{
  public:
    static constexpr GameEngine::ECS::SystemCadence Cadence = GameEngine::ECS::SystemCadence::Simulation;
    const char* GetName() const override { return "StepWavePeer"; }
    void Update(GameEngine::ECS::World&, GameEngine::float32) override {}
};
} // namespace

// Event handlers run inside the physics step and call the script API, whose functions are for the
// main thread outside a job. Scheduled in one wave with other systems, the step still runs on the
// thread that updates the systems, outside any job, so a handler that sets a velocity and ends its
// own subscription runs where those calls are allowed.
TEST(Physics, PhysicsStepRunsOnTheCallerOutsideAJobInASharedWave)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    JobSystem::WorkStealingThreadPool pool(2);
    ECS::SystemManager manager(&pool);
    ECS::World world;
    manager.AddSystem<StepWavePeerSystem>();
    manager.AddSystem<PhysicsStepSystem>();
    manager.AddSystem<StepWavePeerSystem>();
    ECS::SystemExecutionPlan plan;
    plan.Waves.push_back({{0, 1, 2}, ECS::SystemCadence::Simulation});
    manager.SetExecutionPlan(std::move(plan));

    const uint64 groundEid = ECS::EntityHandle(3701u, 1u).Bits();
    const uint64 ballEid = ECS::EntityHandle(3702u, 1u).Bits();
    const std::thread::id caller = std::this_thread::get_id();
    int calls = 0;
    bool onCaller = false;
    bool inJob = true;
    PhysicsEntityEventCallbacks::SubscriptionId id = 0;
    id = PhysicsEntityEventCallbacks::SubscribeContactBegin(
        ECS::EntityHandle::FromBits(ballEid),
        [&](const EntityContactEvent&)
        {
            ++calls;
            onCaller = std::this_thread::get_id() == caller;
            inJob = JobSystem::WorkStealingThreadPool::IsExecutingJob();
            PhysicsEntityEventCallbacks::Unsubscribe(id);
        });
    DropBallOnPlane(PhysicsWorldService::Get(), groundEid, ballEid);
    const float32 fixed = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
    for (int frame = 0; frame < 600 && calls == 0; ++frame)
        manager.Update(world, fixed);

    ASSERT_EQ(calls, 1);
    EXPECT_TRUE(onCaller);
    EXPECT_FALSE(inJob);
}

// The contact normal points from other into self, for each of the two entities.
TEST(Physics, EntityCallbacks_ContactNormalPointsFromOtherIntoSelf)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    const uint64 groundEid = ECS::EntityHandle(3501u, 1u).Bits();
    const uint64 ballEid = ECS::EntityHandle(3502u, 1u).Bits();
    float ballNormalY = 0.0f;
    float groundNormalY = 0.0f;
    PhysicsEntityEventCallbacks::SubscribeContactBegin(ECS::EntityHandle::FromBits(ballEid),
                                                       [&](const EntityContactEvent& e)
                                                       {
                                                           if (ballNormalY == 0.0f)
                                                               ballNormalY = e.normal.y;
                                                       });
    PhysicsEntityEventCallbacks::SubscribeContactBegin(ECS::EntityHandle::FromBits(groundEid),
                                                       [&](const EntityContactEvent& e)
                                                       {
                                                           if (groundNormalY == 0.0f)
                                                               groundNormalY = e.normal.y;
                                                       });
    DropBallOnPlane(PhysicsWorldService::Get(), groundEid, ballEid);
    for (int i = 0; i < 600; ++i)
        PhysicsWorldService::Get().Step(1.0f / 60.0f, 1);

    EXPECT_GT(ballNormalY, 0.5f) << "self is the ball: from the ground up into the ball";
    EXPECT_LT(groundNormalY, -0.5f) << "self is the ground: from the ball down into the ground";
}

TEST(Physics, TriggerDoesNotBlockFallingSphere)
{
    using namespace GameEngine::Physics;

    PhysicsWorldSettings settings = SmallDeterministicSettings();
    PhysicsWorld world(settings, nullptr);

    int triggerEnterCount = 0;
    int triggerExitCount = 0;
    world.SetTriggerCallback([&](const TriggerEvent& e)
                             {
                                 if (e.isEntering)
                                     ++triggerEnterCount;
                                 else
                                     ++triggerExitCount;
                             });

    // Sensor box centered at origin, top face at y=0.
    BoxShapeDef box{};
    box.halfExtents = Vector3(10.0f, 0.5f, 10.0f);
    const ShapeHandle boxShape = world.CreateShape(box);
    ASSERT_TRUE(boxShape.IsValid());

    BodySettings sensor{};
    sensor.shape = boxShape;
    sensor.motionType = MotionType::Static;
    sensor.layer = Layers::Static;
    sensor.isSensor = true;
    sensor.position = WorldPosition{0.0, -0.5, 0.0};
    sensor.userData = 333;
    const BodyHandle sensorBody = world.CreateBody(sensor);
    ASSERT_TRUE(sensorBody.IsValid());

    // Dynamic sphere above the sensor.
    SphereShapeDef sphere{};
    sphere.radius = 0.5f;
    const ShapeHandle sphereShape = world.CreateShape(sphere);
    ASSERT_TRUE(sphereShape.IsValid());

    BodySettings ball{};
    ball.shape = sphereShape;
    ball.motionType = MotionType::Dynamic;
    ball.layer = Layers::Dynamic;
    ball.mass = 1.0f;
    ball.position = WorldPosition{0.0, 5.0, 0.0};
    ball.startAwake = true;
    ball.userData = 444;
    const BodyHandle ballBody = world.CreateBody(ball);
    ASSERT_TRUE(ballBody.IsValid());

    constexpr float32 dt = 1.0f / 60.0f;
    for (int i = 0; i < 240; ++i)
        world.Step(dt, 1);

    EXPECT_GT(triggerEnterCount, 0);
    EXPECT_GT(triggerExitCount, 0);

    const Transform t = world.GetBodyTransform(ballBody);
    // Should have fallen through the sensor box (below y = -0.5).
    EXPECT_LT(t.position.Y, -1.0f);
}

TEST(Physics, LayerMatrixCanDisableDynamicVsStatic)
{
    using namespace GameEngine::Physics;

    PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.layerCollisionMatrix.SetPair(Layers::Dynamic, Layers::Static, false);
    PhysicsWorld world(settings, nullptr);

    PlaneShapeDef plane{};
    plane.normal = Vector3(0.0f, 1.0f, 0.0f);
    plane.d = 0.0f;
    plane.halfExtent = 2000.0f;
    const ShapeHandle planeShape = world.CreateShape(plane);
    ASSERT_TRUE(planeShape.IsValid());

    BodySettings ground{};
    ground.shape = planeShape;
    ground.motionType = MotionType::Static;
    ground.layer = Layers::Static;
    const BodyHandle groundBody = world.CreateBody(ground);
    ASSERT_TRUE(groundBody.IsValid());

    SphereShapeDef sphere{};
    sphere.radius = 0.5f;
    const ShapeHandle sphereShape = world.CreateShape(sphere);
    ASSERT_TRUE(sphereShape.IsValid());

    BodySettings ball{};
    ball.shape = sphereShape;
    ball.motionType = MotionType::Dynamic;
    ball.layer = Layers::Dynamic;
    ball.mass = 1.0f;
    ball.position = WorldPosition{0.0, 5.0, 0.0};
    ball.startAwake = true;
    const BodyHandle ballBody = world.CreateBody(ball);
    ASSERT_TRUE(ballBody.IsValid());

    constexpr float32 dt = 1.0f / 60.0f;
    for (int i = 0; i < 240; ++i)
        world.Step(dt, 1);

    const Transform t = world.GetBodyTransform(ballBody);
    // With filtering disabled, it should fall through y=0 plane.
    EXPECT_LT(t.position.Y, -1.0f);
}
TEST(Physics, HeightFieldShapeBlocksSphere)
{
    using namespace GameEngine::Physics;

    PhysicsWorld world(SmallDeterministicSettings(), nullptr);

    // Create a simple 8x8 heightfield at height 10.0 (raw values)
    const uint32 N = 8;
    std::vector<float> samples(N * N, 10.0f);

    HeightFieldShapeDef hfDef;
    hfDef.Samples = samples;
    hfDef.SampleCount = N;
    hfDef.Offset = Vector3(-50.0f, 0.0f, -50.0f);
    hfDef.Scale = Vector3(100.0f / (N - 1), 1.0f, 100.0f / (N - 1));
    // Surface at Y = offset.y + scale.y * 10 = 0 + 1 * 10 = 10

    const ShapeHandle hfShape = world.CreateShape(hfDef);
    ASSERT_TRUE(hfShape.IsValid()) << "HeightField shape creation failed";

    BodySettings ground{};
    ground.shape = hfShape;
    ground.motionType = MotionType::Static;
    ground.layer = Layers::Static;
    ground.position = WorldPosition{};
    const BodyHandle groundBody = world.CreateBody(ground);
    ASSERT_TRUE(groundBody.IsValid());

    world.OptimizeBroadphase();

    // Sphere starting above the heightfield
    SphereShapeDef sphere{};
    sphere.radius = 0.5f;
    const ShapeHandle sphereShape = world.CreateShape(sphere);
    ASSERT_TRUE(sphereShape.IsValid());

    BodySettings ball{};
    ball.shape = sphereShape;
    ball.motionType = MotionType::Dynamic;
    ball.layer = Layers::Dynamic;
    ball.mass = 1.0f;
    ball.position = WorldPosition{0.0, 20.0, 0.0}; // above surface at Y=10
    ball.startAwake = true;
    const BodyHandle ballBody = world.CreateBody(ball);
    ASSERT_TRUE(ballBody.IsValid());

    // Raycast to verify surface position
    RayCastQuery q{};
    q.origin = {0, 100, 0};
    q.direction = Vector3(0, -1, 0);
    q.maxDistance = 200.0f;
    RayCastResult hit{};
    (void)world.RayCast(q, hit);

    // Step physics
    constexpr float dt = 1.0f / 60.0f;
    for (int i = 0; i < 240; ++i)
        world.Step(dt, 1);

    const Transform t = world.GetBodyTransform(ballBody);

    // The sphere should have landed on the heightfield, NOT fallen through
    EXPECT_GT(t.position.Y, 5.0f)
        << "Sphere at Y=" << t.position.Y << " fell through heightfield (expected Y~10.5)";
}

TEST(Physics, HeightFieldVaryingHeightsRaycast)
{
    // Replicates the editor terrain scenario: 128x128 heightfield with varying
    // heights, large offset, and body at origin.
    using namespace GameEngine::Physics;

    PhysicsWorld world(SmallDeterministicSettings(), nullptr);

    const uint32 N = 128;
    std::vector<float> samples(N * N);
    for (uint32 z = 0; z < N; ++z)
        for (uint32 x = 0; x < N; ++x)
        {
            // Generate varying heights between ~9 and ~53 (matching editor terrain)
            float fx = static_cast<float>(x) / static_cast<float>(N - 1);
            float fz = static_cast<float>(z) / static_cast<float>(N - 1);
            samples[z * N + x] = 10.0f + 40.0f * (0.5f + 0.5f * std::sin(fx * 6.28f) * std::cos(fz * 6.28f));
        }

    const float32 sizeX = 256.0f;
    const float32 sizeZ = 256.0f;
    const float32 scaleX = sizeX / static_cast<float>(N - 1);
    const float32 scaleZ = sizeZ / static_cast<float>(N - 1);

    HeightFieldShapeDef hfDef;
    hfDef.Samples = samples;
    hfDef.SampleCount = N;
    hfDef.Offset = Vector3(-sizeX * 0.5f, 0.0f, -sizeZ * 0.5f);
    hfDef.Scale = Vector3(scaleX, 1.0f, scaleZ);

    const ShapeHandle hfShape = world.CreateShape(hfDef);
    ASSERT_TRUE(hfShape.IsValid());

    BodySettings ground{};
    ground.shape = hfShape;
    ground.motionType = MotionType::Static;
    ground.layer = Layers::Static;
    ground.position = WorldPosition{};
    const BodyHandle groundBody = world.CreateBody(ground);
    ASSERT_TRUE(groundBody.IsValid());

    world.OptimizeBroadphase();

    // Raycast down from well above the terrain
    RayCastQuery q{};
    q.origin = {50, 200, 50};
    q.direction = Vector3(0, -1, 0);
    q.maxDistance = 500.0f;
    RayCastResult hit{};
    bool didHit = world.RayCast(q, hit);

    ASSERT_TRUE(didHit) << "Raycast should hit the heightfield";
    // The surface at (50, ?, 50) should be between 9 and 53
    EXPECT_GT(hit.hitPoint.Y, 5.0f)
        << "Surface hit Y=" << hit.hitPoint.Y << " is too low (expected 9-53 range)";
    EXPECT_LT(hit.hitPoint.Y, 60.0f)
        << "Surface hit Y=" << hit.hitPoint.Y << " is too high (expected 9-53 range)";

    // Also test sphere collision
    SphereShapeDef sphere{};
    sphere.radius = 0.5f;
    const ShapeHandle sphereShape = world.CreateShape(sphere);
    ASSERT_TRUE(sphereShape.IsValid());

    BodySettings ball{};
    ball.shape = sphereShape;
    ball.motionType = MotionType::Dynamic;
    ball.layer = Layers::Dynamic;
    ball.mass = 1.0f;
    ball.position = WorldPosition{0.0, 80.0, 0.0};
    ball.startAwake = true;
    const BodyHandle ballBody = world.CreateBody(ball);
    ASSERT_TRUE(ballBody.IsValid());

    constexpr float dt = 1.0f / 60.0f;
    for (int i = 0; i < 300; ++i)
        world.Step(dt, 1);

    const Transform t = world.GetBodyTransform(ballBody);
    EXPECT_GT(t.position.Y, 5.0f)
        << "Sphere at Y=" << t.position.Y << " fell through heightfield";
}

} // namespace



// ---- M8: PhysicsWriteback memcmp gate (change-signaling §5 P2) -----------
// PhysicsSleepersStayClean, unit shape: an unmoving body produces zero
// WorldTransform Version bumps and zero dirty-feed entries after the first
// converged writeback; a moving body produces exactly its own.

TEST(Physics, WritebackMemcmpGateSkipsUnchangedPose)
{
    using namespace GameEngine::Physics;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    PhysicsWorldSettings settings = SmallDeterministicSettings();
    ScopedPhysicsWorldService svc(settings);
    auto& pw = GameEngine::PhysicsECS::PhysicsWorldService::Get();

    SphereShapeDef sphereDef{};
    sphereDef.radius = 0.5f;
    const ShapeHandle shape = pw.CreateShape(sphereDef);
    ASSERT_TRUE(shape.IsValid());

    BodySettings bs{};
    bs.shape      = shape;
    bs.motionType = MotionType::Dynamic;
    bs.layer      = Layers::Dynamic;
    bs.mass       = 1.0f;
    bs.position   = WorldPosition{0.0, 5.0, 0.0};
    bs.startAwake = true;

    GameEngine::ECS::World world;
    world.EnableComponentDirtyFeed(
        GameEngine::ECS::GetComponentTypeId<WorldTransform>());

    auto e = world.CreateEntity();
    // The body names its entity, as PhysicsInitSystem builds it: the writeback finds awake bodies by it.
    bs.userData = e.Bits();
    const BodyHandle body = pw.CreateBody(bs);
    ASSERT_TRUE(body.IsValid());
    world.AddComponentImmediate<Transform>(e, Transform{});
    world.AddComponentImmediate<WorldTransform>(e, WorldTransform{});
    PhysicsBody pb{};
    pb.body        = body;
    pb.initialized = true;
    world.AddComponentImmediate<PhysicsBody>(e, pb);

    GameEngine::PhysicsECS::PhysicsWritebackSystem writeback;
    world.GetComponentDirtyFeed().Reset();  // drop the structural-add entries

    auto feedEntryCount = [&] {
        std::vector<GameEngine::ECS::EntityHandle> out;
        world.GetComponentDirtyFeed().Snapshot(out);
        return out.size();
    };
    auto wtVersion = [&] {
        const auto* wt = world.GetComponent<WorldTransform>(e);
        return wt ? wt->Version : 0u;
    };

    // First writeback: body pose (y=5) differs from the identity
    // WorldTransform → write + bump + emit.
    writeback.Update(world, 1.0f / 60.0f);
    const auto v1 = wtVersion();
    EXPECT_GT(v1, 0u);
    EXPECT_EQ(feedEntryCount(), 1u);

    // No physics step → byte-identical pose → the memcmp gate skips the
    // write, the bump, AND the emission. This is what un-dirties sleeping
    // bodies every frame.
    writeback.Update(world, 1.0f / 60.0f);
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(wtVersion(), v1);
    EXPECT_EQ(feedEntryCount(), 1u);

    // Step → the falling body's pose changed → exactly one new bump + entry.
    pw.Step(1.0f / 60.0f, 1);
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_GT(wtVersion(), v1);
    EXPECT_EQ(feedEntryCount(), 2u);
}

// A resting body keeps its authored non-uniform scale and its stored bytes: after the first write the
// writeback skips the body on its unchanged inputs, so neither Transform nor WorldTransform is written
// again, whatever a GetScale and FromTRS cycle would round to.
TEST(Physics, WritebackLeavesARestingScaledRotatedBodyUnwritten)
{
    using namespace GameEngine::Physics;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    struct Pose
    {
        GameEngine::Mathematics::Vector3 scale;
        GameEngine::Mathematics::Quaternion rotation; // (w, x, y, z), a yaw about +Y
    };
    const Pose poses[] = {
        {{1.69371068f, 2.75987411f, 0.786742866f}, {0.687741101f, 0.0f, 0.725956082f, 0.0f}},
        {{1.96740484f, 1.36932528f, 1.10475266f}, {0.130486533f, 0.0f, 0.991450071f, 0.0f}},
    };

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = GameEngine::PhysicsECS::PhysicsWorldService::Get();

    SphereShapeDef sphereDef{};
    sphereDef.radius = 0.5f;
    const ShapeHandle shape = pw.CreateShape(sphereDef);
    ASSERT_TRUE(shape.IsValid());

    GameEngine::ECS::World world;
    std::vector<GameEngine::ECS::EntityHandle> entities;
    for (const Pose& pose : poses)
    {
        BodySettings bs{};
        bs.shape = shape;
        bs.motionType = MotionType::Dynamic;
        bs.layer = Layers::Dynamic;
        bs.mass = 1.0f;
        bs.position = WorldPosition{0.0, 5.0, 0.0};
        bs.rotation = pose.rotation;
        PhysicsBody pb{};
        pb.body = pw.CreateBody(bs);
        ASSERT_TRUE(pb.body.IsValid());
        pb.initialized = true;

        auto e = world.CreateEntity();
        world.AddComponentImmediate<Transform>(e, Transform::FromTRS(bs.position, pose.rotation, pose.scale));
        world.AddComponentImmediate<WorldTransform>(e, WorldTransform{});
        world.AddComponentImmediate<PhysicsBody>(e, pb);
        entities.push_back(e);
    }

    // No physics step: every body rests at its creation pose for the whole test.
    GameEngine::PhysicsECS::PhysicsWritebackSystem writeback;
    writeback.Update(world, 1.0f / 60.0f);

    std::vector<Transform> matrices;
    std::vector<GameEngine::uint32> versions;
    for (auto e : entities)
    {
        matrices.push_back(*world.GetComponent<Transform>(e));
        versions.push_back(world.GetComponent<WorldTransform>(e)->Version);
    }

    for (int frame = 0; frame < 64; ++frame)
    {
        writeback.Update(world, 1.0f / 60.0f);
    }

    for (size_t i = 0; i < entities.size(); ++i)
    {
        EXPECT_EQ(std::memcmp(&matrices[i], world.GetComponent<Transform>(entities[i]),
                              GameEngine::Components::kTransformPoseBytes),
                  0)
            << "pose " << i << ": the stored Transform was re-written";
        EXPECT_EQ(world.GetComponent<WorldTransform>(entities[i])->Version, versions[i])
            << "pose " << i << ": WorldTransform was re-written";
    }
}

// A body the writeback tests hold still: no physics step runs, so its backend pose changes only when a
// test moves it. Dynamic, because the writeback skips kinematic bodies. Scaled and yawed so the Transform
// is not a plain translation. The caller checks the body handle.
static GameEngine::ECS::EntityHandle AddStillBody(GameEngine::ECS::World& world,
                                                  GameEngine::Physics::PhysicsWorld& pw,
                                                  GameEngine::Physics::MotionType motionType =
                                                      GameEngine::Physics::MotionType::Dynamic)
{
    using namespace GameEngine::Physics;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    SphereShapeDef sphereDef{};
    sphereDef.radius = 0.5f;
    BodySettings bs{};
    bs.shape = pw.CreateShape(sphereDef);
    bs.motionType = motionType;
    bs.layer = motionType == MotionType::Kinematic ? Layers::Kinematic : Layers::Dynamic;
    bs.mass = 1.0f;
    bs.position = WorldPosition{1.0, 5.0, -2.0};
    bs.rotation = Quaternion(0.687741101f, 0.0f, 0.725956082f, 0.0f);
    auto e = world.CreateEntity();
    // The body names its entity, as PhysicsInitSystem builds it: the writeback finds awake bodies by it.
    bs.userData = e.Bits();
    PhysicsBody pb{};
    pb.motionType = motionType;
    pb.body = pw.CreateBody(bs);
    pb.initialized = true;

    world.AddComponentImmediate<Transform>(
        e, Transform::FromTRS(bs.position, bs.rotation, GameEngine::Mathematics::Vector3(1.5f, 2.5f, 0.75f)));
    world.AddComponentImmediate<WorldTransform>(e, WorldTransform{});
    world.AddComponentImmediate<PhysicsBody>(e, pb);
    if (motionType == MotionType::Kinematic)
        world.AddComponentImmediate(e, GameEngine::Components::KinematicBody{});
    return e;
}

// The writeback decides "unchanged" on its inputs: once a resting body's pose is written, later frames
// skip it before reading the scale back or composing a matrix. A body that moves is composed again.
TEST(Physics, WritebackDoesNotRecomposeARestingBody)
{
    using GameEngine::Components::PhysicsBody;
    using GameEngine::PhysicsECS::PhysicsWorldService;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();
    GameEngine::ECS::World world;
    const auto e = AddStillBody(world, pw);
    const GameEngine::Physics::BodyHandle body = world.GetComponent<PhysicsBody>(e)->body;
    ASSERT_TRUE(pw.IsBodyValid(body));

    GameEngine::PhysicsECS::PhysicsWritebackSystem writeback;
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(PhysicsWorldService::GetLastBodiesComposed(), 1u);

    for (int frame = 0; frame < 8; ++frame)
    {
        writeback.Update(world, 1.0f / 60.0f);
        EXPECT_EQ(PhysicsWorldService::GetLastBodiesComposed(), 0u)
            << "frame " << frame << ": the resting body was re-composed";
    }

    GameEngine::Physics::Transform moved = pw.GetBodyTransform(body);
    moved.position.Y += 1.0;
    pw.SetBodyTransform(body, moved);
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(PhysicsWorldService::GetLastBodiesComposed(), 1u) << "the moved body was skipped";
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(PhysicsWorldService::GetLastBodiesComposed(), 0u);
}

// An edit to a resting body's Transform or WorldTransform does not survive the writeback: the body
// pose wins, as it did before the skip.
TEST(Physics, WritebackSnapsAnEditedTransformBackToTheBody)
{
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;
    using GameEngine::PhysicsECS::PhysicsWorldService;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();
    GameEngine::ECS::World world;
    const auto e = AddStillBody(world, pw);
    ASSERT_TRUE(pw.IsBodyValid(world.GetComponent<PhysicsBody>(e)->body));

    // The translation column is the backend position exactly, whatever the scale read-back does.
    const GameEngine::Physics::Transform pose = pw.GetBodyTransform(world.GetComponent<PhysicsBody>(e)->body);

    GameEngine::PhysicsECS::PhysicsWritebackSystem writeback;
    writeback.Update(world, 1.0f / 60.0f);

    world.GetComponentForWrite<Transform>(e)->Position.X += 3.0;
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(PhysicsWorldService::GetLastBodiesComposed(), 1u);
    EXPECT_EQ(world.GetComponent<Transform>(e)->Position.X, pose.position.X) << "the edited Transform kept its edit";

    world.GetComponentForWrite<WorldTransform>(e)->Position.Y += 3.0;
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(PhysicsWorldService::GetLastBodiesComposed(), 1u);
    EXPECT_EQ(world.GetComponent<WorldTransform>(e)->Position.Y, pose.position.Y)
        << "the edited WorldTransform kept its edit";

    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(PhysicsWorldService::GetLastBodiesComposed(), 0u);
}

// Stands in for PhysicsStepSystem's snapshot: the pose the body had before the last step.
static void SetPreviousPhysicsPose(GameEngine::ECS::World& world,
                                   GameEngine::ECS::EntityHandle entity,
                                   const GameEngine::Physics::Transform& previous)
{
    auto* body = world.GetComponentForWrite<GameEngine::Components::PhysicsBody>(entity);
    body->prevPhysicsTransform = previous;
    body->hasPrevPhysicsTransform = true;
}

// With render interpolation the composed pose depends on alpha, so the skip holds only when the
// previous and the current backend poses both equal the pose last applied. A blend between two
// different poses is never recorded as settled: the next frame composes again and lands on the pose.
TEST(Physics, InterpolatedWritebackSkipsOnlyWhenBothPosesEqualTheLastApplied)
{
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::Transform;
    using GameEngine::PhysicsECS::PhysicsWorldService;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();
    GameEngine::ECS::World world;
    const auto e = AddStillBody(world, pw);
    ASSERT_TRUE(pw.IsBodyValid(world.GetComponent<PhysicsBody>(e)->body));
    auto& clock = world.GetSimulationClock();
    clock.Advance(clock.GetFixedDeltaSeconds() * 0.5);
    ASSERT_FLOAT_EQ(clock.GetAlpha(), 0.5f);

    const GameEngine::Physics::Transform rest = pw.GetBodyTransform(world.GetComponent<PhysicsBody>(e)->body);
    GameEngine::Physics::Transform away = rest;
    away.position.X += 2.0;

    GameEngine::PhysicsECS::PhysicsWritebackSystem writeback;
    SetPreviousPhysicsPose(world, e, rest);
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(PhysicsWorldService::GetLastBodiesComposed(), 1u);
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(PhysicsWorldService::GetLastBodiesComposed(), 0u)
        << "previous and current both at rest: alpha cannot move it";

    SetPreviousPhysicsPose(world, e, away);
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(PhysicsWorldService::GetLastBodiesComposed(), 1u)
        << "the previous pose moved; the current pose alone is not the key";
    EXPECT_DOUBLE_EQ(world.GetComponent<Transform>(e)->GetPosition().X, rest.position.X + 1.0);

    SetPreviousPhysicsPose(world, e, rest);
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(PhysicsWorldService::GetLastBodiesComposed(), 1u)
        << "the last write was a blend; it must not count as settled";
    EXPECT_EQ(world.GetComponent<Transform>(e)->GetPosition().X, rest.position.X);
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(PhysicsWorldService::GetLastBodiesComposed(), 0u);
}

// Copies the entity's Transform pose into its WorldTransform, as the transform hierarchy does for a root.
static void CopyTransformPoseToWorld(GameEngine::ECS::World& world, GameEngine::ECS::EntityHandle entity)
{
    const auto* transform = world.GetComponent<GameEngine::Components::Transform>(entity);
    auto* worldTransform = world.GetComponentForWrite<GameEngine::Components::WorldTransform>(entity);
    worldTransform->Position = transform->Position;
    worldTransform->Basis = transform->Basis;
}

// A kinematic body follows its entity: the step moves the body to the WorldTransform and the writeback
// leaves the Transform where the game put it. A dynamic body keeps the body's pose.
TEST(Physics, KinematicBodyFollowsItsTransformAndADynamicBodyKeepsTheBodyPose)
{
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;
    using GameEngine::Physics::MotionType;
    using GameEngine::PhysicsECS::PhysicsWorldService;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();
    GameEngine::ECS::World world;
    const auto kinematic = AddStillBody(world, pw, MotionType::Kinematic);
    const auto dynamic = AddStillBody(world, pw, MotionType::Dynamic);
    ASSERT_TRUE(pw.IsBodyValid(world.GetComponent<PhysicsBody>(kinematic)->body));
    ASSERT_TRUE(pw.IsBodyValid(world.GetComponent<PhysicsBody>(dynamic)->body));
    // The kinematic body moves through the start pose they share, so the dynamic body starts away from it.
    GameEngine::Physics::Transform dynamicStart = pw.GetBodyTransform(world.GetComponent<PhysicsBody>(dynamic)->body);
    dynamicStart.position.X -= 10.0;
    pw.SetBodyTransform(world.GetComponent<PhysicsBody>(dynamic)->body, dynamicStart);

    const GameEngine::Mathematics::Vector3 moved{4.0f, 2.0f, 7.0f};
    for (const auto e : {kinematic, dynamic})
    {
        auto* transform = world.GetComponentForWrite<Transform>(e);
        transform->Position = GameEngine::Mathematics::WorldPosition::FromVector3(moved);
        CopyTransformPoseToWorld(world, e);
    }

    GameEngine::PhysicsECS::PhysicsStepSystem step;
    GameEngine::PhysicsECS::PhysicsWritebackSystem writeback;
    for (int frame = 0; frame < 3; ++frame)
    {
        step.Update(world, 1.0f / 60.0f);
        writeback.Update(world, 1.0f / 60.0f);
    }

    const GameEngine::Physics::Transform kinematicPose =
        pw.GetBodyTransform(world.GetComponent<PhysicsBody>(kinematic)->body);
    const GameEngine::Mathematics::Vector3 kinematicAt = kinematicPose.position - GameEngine::Mathematics::WorldPosition{};
    EXPECT_FLOAT_EQ(kinematicAt.x, moved.x) << "the kinematic body did not follow its Transform";
    EXPECT_FLOAT_EQ(kinematicAt.y, moved.y);
    EXPECT_FLOAT_EQ(kinematicAt.z, moved.z);
    const auto kinematicPosition = world.GetComponent<Transform>(kinematic)->GetPosition();
    EXPECT_DOUBLE_EQ(kinematicPosition.X, moved.x) << "the writeback snapped the kinematic Transform back";
    EXPECT_DOUBLE_EQ(kinematicPosition.Y, moved.y);
    EXPECT_DOUBLE_EQ(kinematicPosition.Z, moved.z);

    const GameEngine::Physics::Transform dynamicPose =
        pw.GetBodyTransform(world.GetComponent<PhysicsBody>(dynamic)->body);
    const auto dynamicPosition = world.GetComponent<Transform>(dynamic)->GetPosition();
    // The writeback blends the last two steps, so the Transform is near the body pose, not on it.
    constexpr GameEngine::float32 kInterpolationTolerance = 0.25f;
    EXPECT_NEAR(dynamicPosition.X, dynamicPose.position.X, kInterpolationTolerance)
        << "the dynamic Transform left its body";
    EXPECT_NEAR(dynamicPosition.Y, dynamicPose.position.Y, kInterpolationTolerance);
    EXPECT_NEAR(dynamicPosition.Z, dynamicPose.position.Z, kInterpolationTolerance);
    EXPECT_GT(std::abs(dynamicPose.position.Z - moved.z), 1.0) << "the dynamic body followed its Transform";
}

// An item on a moving dynamic body is a child with an offset in the body's space. After a frame of the
// physics schedule with the transform hierarchy, the item is at the body's world pose of that frame times
// its offset: extraction reads both poses after the writeback.
TEST(Physics, AChildOfAMovingBodyIsAtTheBodysPoseOfTheSameFrame)
{
    using namespace GameEngine;
    using GameEngine::Components::BoxColliderShape;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::PhysicsCollider;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Physics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService svc(settings);
    auto& pw = PhysicsECS::PhysicsWorldService::Get();

    ECS::World world;
    PhysicsECS::RegisterPhysicsWorldHooks(world);
    const ECS::EntityHandle body = world.CreateEntity();
    const Transform pose = Transform::FromTRS(Mathematics::WorldPosition{0.0, 2.0, 0.0}, Mathematics::Quaternion::Identity(),
                                              Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    world.AddComponentImmediate(body, pose);
    world.AddComponentImmediate(body, WorldTransform{});
    PhysicsBody authored{};
    authored.motionType = Physics::MotionType::Dynamic;
    world.AddComponentImmediate(body, authored);
    world.AddComponentImmediate(body, PhysicsCollider{});
    world.AddComponentImmediate(body, BoxColliderShape{});
    const ECS::EntityHandle item = world.CreateEntity();
    const Transform offset = Transform::FromTRS(Mathematics::WorldPosition{0.3, 1.2, 0.4}, Mathematics::Quaternion::Identity(),
                                                Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    world.AddComponentImmediate(item, offset);
    world.AddComponentImmediate(item, WorldTransform{});
    world.AddComponentImmediate(item, Components::Parent{body});

    ECS::SystemScheduleBuilder builder;
    Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    ECS::SystemManager manager;
    builder.BuildAndRegisterWithWaves(manager);
    constexpr float32 kFrame = 1.0f / 60.0f;
    RunScheduledFrame(world, manager, kFrame);
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(body)->initialized) << "the first frame did not build the body";
    // 5 m/s along +X moves the body 1/12 m in each frame of 1/60 s.
    constexpr float32 kSpeed = 5.0f;
    pw.SetLinearVelocity(world.GetComponent<PhysicsBody>(body)->body, Physics::Vector3(kSpeed, 0.0f, 0.0f));
    for (int frame = 0; frame < 4; ++frame)
        RunScheduledFrame(world, manager, kFrame);

    const Mathematics::WorldPosition before = world.GetComponent<WorldTransform>(body)->Position;
    RunScheduledFrame(world, manager, kFrame);
    const WorldTransform* bodyWorld = world.GetComponent<WorldTransform>(body);
    ASSERT_NEAR(bodyWorld->Position.X - before.X, kSpeed * kFrame, 1.0e-3) << "the body did not move in the frame";

    WorldTransform expected;
    Components::ComposeWorldPose(*bodyWorld, offset, expected);
    const Mathematics::WorldPosition held = world.GetComponent<WorldTransform>(item)->Position;
    constexpr float64 kMicrometer = 1.0e-6;
    EXPECT_NEAR(held.X, expected.Position.X, kMicrometer)
        << "the item is " << expected.Position.X - held.X << " m behind the body along X";
    EXPECT_NEAR(held.Y, expected.Position.Y, kMicrometer);
    EXPECT_NEAR(held.Z, expected.Position.Z, kMicrometer);
}

// A box body with its Transform and WorldTransform at `position`, for the kinematic tests below.
static GameEngine::ECS::EntityHandle AddBoxBody(GameEngine::ECS::World& world,
                                                GameEngine::Physics::PhysicsWorld& pw,
                                                GameEngine::Physics::MotionType motionType,
                                                const GameEngine::Physics::Vector3& halfExtents,
                                                const GameEngine::Physics::Vector3& position)
{
    using namespace GameEngine::Physics;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    BoxShapeDef boxDef{};
    boxDef.halfExtents = halfExtents;
    BodySettings bs{};
    bs.shape = pw.CreateShape(boxDef);
    bs.motionType = motionType;
    bs.layer = motionType == MotionType::Kinematic ? Layers::Kinematic : Layers::Dynamic;
    bs.mass = 1.0f;
    bs.position = WorldPosition::FromVector3(position);
    PhysicsBody pb{};
    pb.motionType = motionType;
    pb.body = pw.CreateBody(bs);
    pb.initialized = true;

    const auto e = world.CreateEntity();
    world.AddComponentImmediate<Transform>(
        e, Transform::FromTRS(GameEngine::Mathematics::WorldPosition::FromVector3(position), Quaternion::Identity(),
                              Vector3(1.0f, 1.0f, 1.0f)));
    WorldTransform wt{};
    wt.Position = world.GetComponent<Transform>(e)->Position;
    wt.Basis = world.GetComponent<Transform>(e)->Basis;
    world.AddComponentImmediate<WorldTransform>(e, wt);
    world.AddComponentImmediate<PhysicsBody>(e, pb);
    if (motionType == MotionType::Kinematic)
        world.AddComponentImmediate(e, GameEngine::Components::KinematicBody{});
    return e;
}

static void SetTransformHeight(GameEngine::ECS::World& world, GameEngine::ECS::EntityHandle e, GameEngine::float32 y)
{
    auto* transform = world.GetComponentForWrite<GameEngine::Components::Transform>(e);
    transform->Position.Y = y;
    CopyTransformPoseToWorld(world, e);
}

// A Simulation system that moves one entity 3.8 cm along +X through its Transform at each step.
class StepCarrier : public GameEngine::ECS::ISystem
{
public:
    static constexpr GameEngine::ECS::SystemCadence Cadence = GameEngine::ECS::SystemCadence::Simulation;
    explicit StepCarrier(const GameEngine::ECS::EntityHandle* carrier) : m_Carrier(carrier) {}
    const char* GetName() const override { return "StepCarrier"; }
    void Update(GameEngine::ECS::World& world, GameEngine::float32) override
    {
        world.GetComponentForWrite<GameEngine::Components::Transform>(*m_Carrier)->Position.X += 0.038;
    }

private:
    const GameEngine::ECS::EntityHandle* m_Carrier;
};

// The X of the physics pose of a kinematic body, a child of an entity that a step moves, after each of the
// first `ticks` steps at `framesPerSecond`; empty for a tick whose frame ran more than one step.
static std::vector<std::optional<GameEngine::float64>> KinematicChildXAtEachTick(GameEngine::float32 framesPerSecond,
                                                                                GameEngine::uint64 ticks)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsECS::PhysicsWorldService::Get();
    ECS::World world;
    PhysicsECS::RegisterPhysicsWorldHooks(world);
    ECS::EntityHandle carrier = world.CreateEntity();
    world.AddComponentImmediate(carrier, Components::Transform{});
    world.AddComponentImmediate(carrier, Components::WorldTransform{});
    const ECS::EntityHandle body =
        AddBoxBody(world, pw, Physics::MotionType::Kinematic, Physics::Vector3(0.5f, 0.5f, 0.5f),
                   Physics::Vector3(0.0f, 1.0f, 0.0f));
    world.AddComponentImmediate(body, Components::Parent{carrier});

    ECS::SystemScheduleBuilder builder;
    Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    builder.Add<StepCarrier>("StepCarrier", ECS::SystemPhase::Early, 0, {"TransformHierarchy"}, &carrier);
    ECS::SystemManager manager;
    builder.BuildAndRegisterWithWaves(manager);
    std::vector<std::optional<float64>> poses(ticks);
    const ECS::SimulationClock& clock = world.GetSimulationClock();
    while (clock.GetTick() < ticks)
    {
        RunScheduledFrame(world, manager, 1.0f / framesPerSecond);
        if (clock.GetStepsThisFrame() == 1 && clock.GetTick() <= ticks)
            poses[clock.GetTick() - 1] =
                pw.GetBodyTransform(world.GetComponent<Components::PhysicsBody>(body)->body).position.X;
    }
    return poses;
}

// A kinematic body that is a child of an entity that a step moves gets the pose that the steps give it from
// the physics sync: the same at 60 and at 240 frames a second. A step never reads a pose drawn between two
// steps.
TEST(Physics, AKinematicChildOfAStepMoverGetsTheSamePoseAtEveryFrameRate)
{
    constexpr GameEngine::uint64 kTicks = 24;
    const auto at60 = KinematicChildXAtEachTick(60.0f, kTicks);
    const auto at240 = KinematicChildXAtEachTick(240.0f, kTicks);
    size_t compared = 0;
    for (size_t tick = 0; tick < kTicks; ++tick)
    {
        if (!at60[tick] || !at240[tick])
            continue;
        EXPECT_NEAR(*at240[tick], *at60[tick], 1.0e-5) << "tick " << tick + 1;
        ++compared;
    }
    EXPECT_GE(compared, kTicks - 4) << "too few ticks ran one step a frame at both rates";
    ASSERT_TRUE(at60[kTicks - 2].has_value());
    EXPECT_GT(*at60[kTicks - 2], 0.5) << "the body did not follow its parent";
}

namespace
{
// The body of the box and its parent's body at the start of one step, and the pose that the Transforms give the box
// after the script of that step.
struct KinematicChildTick
{
    GameEngine::Physics::Transform Body{};
    GameEngine::Physics::Transform ParentBody{};
    GameEngine::Physics::Vector3 Velocity{};
    GameEngine::Components::WorldTransform Authored{};
};

struct KinematicChildBox
{
    GameEngine::Physics::MotionType Motion = GameEngine::Physics::MotionType::Kinematic;
    bool HasParent = true;
};

// A box, kinematic by default, under a chain of two parents, with the hierarchy, the step pose blend and the physics
// systems on their real schedule. A script runs in each step.
class KinematicChildScene
{
public:
    // The tick in which the scripts below make their single changes.
    static constexpr GameEngine::uint64 kFirstTick = 5;
    static constexpr GameEngine::uint64 kLastTick = 18;
    static constexpr GameEngine::Mathematics::WorldPosition kBoxLocalPosition{3.0, 0.5, 0.0};
    using Script = void (*)(KinematicChildScene& scene, GameEngine::uint64 tick);

    // `parentMotion` gives the parent a body of its own.
    explicit KinematicChildScene(std::optional<GameEngine::Physics::MotionType> parentMotion = std::nullopt,
                                 KinematicChildBox box = {})
        : Service(SmallDeterministicSettings())
    {
        using namespace GameEngine;
        PhysicsECS::RegisterPhysicsWorldHooks(World);
        Grandparent = Place(Mathematics::WorldPosition(20.0, 0.0, 0.0), {});
        Parent = Place(Mathematics::WorldPosition(0.0, 1.0, 5.0), Grandparent);
        OtherParent = Place(Mathematics::WorldPosition(-40.0, 3.0, 2.0), {});
        Box = Place(kBoxLocalPosition, box.HasParent ? Parent : ECS::EntityHandle{});
        AddBody(Box, box.Motion);
        World.GetComponentForWrite<Components::PhysicsBody>(Box)->gravityScale = 0.0f;
        if (parentMotion)
            AddBody(Parent, *parentMotion);
    }

    // Runs frames of `stepsPerFrame` steps to kLastTick. `onFrame` is frame code that runs before the hierarchy.
    std::vector<KinematicChildTick> Run(GameEngine::float32 stepsPerFrame, bool drawBetweenSteps, Script onStep,
                                        Script onFrame = nullptr)
    {
        using namespace GameEngine;
        World.GetSimulationClock().SetDrawBetweenSteps(drawBetweenSteps);
        ECS::SystemScheduleBuilder builder;
        builder.Add<StepScript>("StepScript", ECS::SystemPhase::Early, 0, {}, [this, onStep] { RunStep(onStep); });
        Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
        PhysicsECS::AddPhysicsSystemsToSchedule(builder);
        ECS::SystemManager manager;
        builder.BuildAndRegisterWithWaves(manager);
        m_Ticks.assign(kLastTick + 1u, {});
        // The first frame resolves the hierarchy and builds the bodies, the second one tags the kinematic bodies.
        RunScheduledFrame(World, manager, 0.0f);
        RunScheduledFrame(World, manager, 0.0f);
        const ECS::SimulationClock& clock = World.GetSimulationClock();
        const float32 frameDelta = stepsPerFrame * static_cast<float32>(clock.GetFixedDeltaSeconds());
        while (clock.GetTick() < kLastTick)
        {
            if (onFrame)
                onFrame(*this, clock.GetTick() + 1u);
            RunScheduledFrame(World, manager, frameDelta);
        }
        return std::move(m_Ticks);
    }

    void Move(GameEngine::ECS::EntityHandle entity, const GameEngine::Mathematics::WorldPosition& position,
              GameEngine::float32 yaw = 0.0f, GameEngine::float32 scale = 1.0f)
    {
        using namespace GameEngine;
        *World.GetComponentForWrite<Components::Transform>(entity) = Components::Transform::FromTRS(
            position, Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3(0.0f, 1.0f, 0.0f), yaw),
            Mathematics::Vector3(scale, scale, scale));
    }

    GameEngine::Physics::BodyHandle BodyOf(GameEngine::ECS::EntityHandle entity) const
    {
        const auto* body = World.GetComponent<GameEngine::Components::PhysicsBody>(entity);
        return body ? body->body : GameEngine::Physics::BodyHandle{};
    }

    GameEngine::ECS::EntityHandle Place(const GameEngine::Mathematics::WorldPosition& position,
                                        GameEngine::ECS::EntityHandle parent)
    {
        using namespace GameEngine;
        const ECS::EntityHandle entity = World.CreateEntity();
        World.AddComponentImmediate(entity,
                                    Components::Transform::FromTRS(position, Mathematics::Quaternion::Identity(),
                                                                   Mathematics::Vector3(1.0f, 1.0f, 1.0f)));
        World.AddComponentImmediate(entity, Components::WorldTransform{});
        if (parent.IsValid())
            World.AddComponentImmediate(entity, Components::Parent{parent});
        return entity;
    }

    void AddBody(GameEngine::ECS::EntityHandle entity, GameEngine::Physics::MotionType motionType)
    {
        using namespace GameEngine;
        Components::PhysicsBody body{};
        body.motionType = motionType;
        World.AddComponentImmediate(entity, body);
        World.AddComponentImmediate(entity, Components::PhysicsCollider{});
        World.AddComponentImmediate(entity, Components::BoxColliderShape{});
    }

    ScopedPhysicsWorldService Service;
    GameEngine::ECS::World World;
    GameEngine::ECS::EntityHandle Grandparent, Parent, OtherParent, Box;

private:
    void RunStep(Script onStep)
    {
        using namespace GameEngine;
        const uint64 tick = World.GetSimulationClock().GetTick();
        if (tick > kLastTick)
            return;
        const auto& physics = PhysicsECS::PhysicsWorldService::Get();
        KinematicChildTick& record = m_Ticks[tick];
        record.Body = physics.GetBodyTransform(BodyOf(Box));
        record.ParentBody = physics.GetBodyTransform(BodyOf(Parent));
        record.Velocity = physics.GetLinearVelocity(BodyOf(Box));
        onStep(*this, tick);
        record.Authored = Components::ComputeWorldPose(World, Box);
    }

    std::vector<KinematicChildTick> m_Ticks;
};

struct KinematicChildMotion
{
    const char* Name;
    KinematicChildScene::Script OnStep;
};

using GameEngine::Mathematics::WorldPosition;

// The motions of an ancestor with no body of its own.
const KinematicChildMotion kAncestorMotions[] = {
    {"the parent moves once",
     [](KinematicChildScene& scene, GameEngine::uint64 tick)
     {
         if (tick == KinematicChildScene::kFirstTick)
             scene.Move(scene.Parent, WorldPosition(0.0, 3.0, 5.0));
     }},
    {"the parent moves, turns and grows in each step",
     [](KinematicChildScene& scene, GameEngine::uint64 tick)
     {
         const float step = static_cast<float>(tick);
         scene.Move(scene.Parent, WorldPosition(0.1 * step, 1.0, 5.0), 0.05f * step, 1.0f + 0.02f * step);
     }},
    {"the grandparent and the parent turn in each step",
     [](KinematicChildScene& scene, GameEngine::uint64 tick)
     {
         const float step = static_cast<float>(tick);
         scene.Move(scene.Grandparent, WorldPosition(20.0 - 0.2 * step, 0.0, 0.0), -0.04f * step, 1.5f);
         scene.Move(scene.Parent, WorldPosition(0.0, 1.0, 5.0), 0.07f * step);
     }},
    {"only the grandparent moves, in every third step",
     [](KinematicChildScene& scene, GameEngine::uint64 tick)
     {
         if (tick % 3u == 0u)
             scene.Move(scene.Grandparent, WorldPosition(20.0, 0.25 * static_cast<double>(tick), 0.0));
     }},
    {"the box gets another parent",
     [](KinematicChildScene& scene, GameEngine::uint64 tick)
     {
         if (tick == KinematicChildScene::kFirstTick)
             scene.World.GetComponentForWrite<GameEngine::Components::Parent>(scene.Box)->Entity = scene.OtherParent;
     }},
    {"the parent gets another parent",
     [](KinematicChildScene& scene, GameEngine::uint64 tick)
     {
         if (tick == KinematicChildScene::kFirstTick)
             scene.World.GetComponentForWrite<GameEngine::Components::Parent>(scene.Parent)->Entity = scene.OtherParent;
     }},
    {"the box leaves its parent",
     [](KinematicChildScene& scene, GameEngine::uint64 tick)
     {
         if (tick == KinematicChildScene::kFirstTick)
             scene.World.RemoveComponentImmediate<GameEngine::Components::Parent>(scene.Box);
     }},
    {"the grandparent is destroyed",
     [](KinematicChildScene& scene, GameEngine::uint64 tick)
     {
         if (tick == KinematicChildScene::kFirstTick)
             scene.World.DestroyEntityImmediate(scene.Grandparent);
     }},
    {"the grandparent loses its Transform",
     [](KinematicChildScene& scene, GameEngine::uint64 tick)
     {
         if (tick == KinematicChildScene::kFirstTick)
             scene.World.RemoveComponentImmediate<GameEngine::Components::Transform>(scene.Grandparent);
     }},
    {"the parent is destroyed, then the box moves and gets another dead parent in the same step",
     [](KinematicChildScene& scene, GameEngine::uint64 tick)
     {
         if (tick == KinematicChildScene::kFirstTick)
             scene.World.DestroyEntityImmediate(scene.Parent);
         if (tick == KinematicChildScene::kFirstTick + 1u)
         {
             scene.World.DestroyEntityImmediate(scene.OtherParent);
             scene.World.GetComponentForWrite<GameEngine::Components::Parent>(scene.Box)->Entity = scene.OtherParent;
         }
         if (tick > KinematicChildScene::kFirstTick)
             scene.Move(scene.Box, WorldPosition(1.0, 0.2 * static_cast<double>(tick), 3.0), 0.4f);
     }},
    {"the box and its parent move in each step",
     [](KinematicChildScene& scene, GameEngine::uint64 tick)
     {
         const float step = static_cast<float>(tick);
         scene.Move(scene.Parent, WorldPosition(0.1 * step, 1.0, 5.0), 0.05f * step);
         scene.Move(scene.Box, WorldPosition(3.0, 0.5 + 0.03 * step, 0.0));
     }},
};

constexpr GameEngine::float32 kStepsPerFrame[] = {1.0f, 0.4f, 3.0f};

void ExpectBodyAt(const GameEngine::Physics::Transform& body, const GameEngine::Components::WorldTransform& expected)
{
    using namespace GameEngine;
    EXPECT_NEAR(body.position.X, expected.Position.X, 1.0e-4);
    EXPECT_NEAR(body.position.Y, expected.Position.Y, 1.0e-4);
    EXPECT_NEAR(body.position.Z, expected.Position.Z, 1.0e-4);
    Components::Transform pose{};
    pose.Basis = expected.Basis;
    EXPECT_NEAR(std::abs(glm::dot(glm::quat(body.rotation.GetGLM()), pose.GetRotation().GetGLM())), 1.0f, 1.0e-5f);
}

// Runs `onStep` at each frame rate, with and without the drawing between steps, and calls `check` with the ticks.
template <typename Check>
void RunAtEachFrameRate(std::optional<GameEngine::Physics::MotionType> parentMotion, KinematicChildScene::Script onStep,
                        Check&& check, KinematicChildBox box = {})
{
    for (const bool drawBetweenSteps : {true, false})
    {
        for (const GameEngine::float32 stepsPerFrame : kStepsPerFrame)
        {
            SCOPED_TRACE(testing::Message() << stepsPerFrame << " steps per frame, draw between steps "
                                            << drawBetweenSteps);
            check(KinematicChildScene(parentMotion, box).Run(stepsPerFrame, drawBetweenSteps, onStep));
        }
    }
}

// The body stands, at the start of each step, where the Transforms put it in the step before, at each frame rate.
void ExpectBodyFollowsItsTransforms(std::optional<GameEngine::Physics::MotionType> parentMotion,
                                    KinematicChildScene::Script onStep, KinematicChildBox box = {})
{
    std::vector<KinematicChildTick> first;
    RunAtEachFrameRate(parentMotion, onStep,
                       [&first](std::vector<KinematicChildTick> ticks)
                       {
                           if (first.empty())
                               first = ticks;
                           for (GameEngine::uint64 tick = 2u; tick <= KinematicChildScene::kLastTick; ++tick)
                           {
                               SCOPED_TRACE(testing::Message() << "tick " << tick);
                               ExpectBodyAt(ticks[tick].Body, ticks[tick - 1u].Authored);
                               EXPECT_EQ(std::memcmp(&ticks[tick].Body, &first[tick].Body, sizeof(first[tick].Body)), 0)
                                   << "another frame rate gives another pose";
                           }
                       },
                       box);
}
} // namespace

TEST(Physics, AKinematicBodyIsWhereItsAncestorsPutItAfterEachStepAtEveryFrameRate)
{
    for (const KinematicChildMotion& motion : kAncestorMotions)
    {
        SCOPED_TRACE(motion.Name);
        ExpectBodyFollowsItsTransforms(std::nullopt, motion.OnStep);
    }
}

// Frame code moves the box before its first step, so its body is not at its WorldTransform yet when the first step
// takes the parent away.
TEST(Physics, AKinematicBodyThatLosesItsParentInItsFirstStepFollowsItsTransform)
{
    using namespace GameEngine;
    for (const float32 stepsPerFrame : kStepsPerFrame)
    {
        SCOPED_TRACE(testing::Message() << stepsPerFrame << " steps per frame");
        const auto ticks = KinematicChildScene().Run(
            stepsPerFrame, /*drawBetweenSteps=*/true,
            [](KinematicChildScene& scene, uint64 tick)
            {
                if (tick == 1u)
                    scene.World.DestroyEntityImmediate(scene.Parent);
            },
            [](KinematicChildScene& scene, uint64 nextTick)
            {
                if (nextTick == 1u)
                    scene.Move(scene.Box, WorldPosition(3.0, 2.5, 0.0));
            });
        for (uint64 tick = 2u; tick <= KinematicChildScene::kLastTick; ++tick)
        {
            SCOPED_TRACE(testing::Message() << "tick " << tick);
            ExpectBodyAt(ticks[tick].Body, ticks[tick - 1u].Authored);
        }
    }
}

// The step moves the kinematic bodies without a parent first, then the bodies under them.
TEST(Physics, AKinematicBodyUnderAKinematicBodyMovesInTheSameStep)
{
    const KinematicChildScene::Script moveBothParents = [](KinematicChildScene& scene, GameEngine::uint64 tick)
    {
        const float step = static_cast<float>(tick);
        scene.Move(scene.Grandparent, WorldPosition(20.0, 0.1 * step, 0.0), 0.03f * step);
        if (tick % 2u == 0u)
            scene.Move(scene.Parent, WorldPosition(0.05 * step, 1.0, 5.0), 0.05f * step);
    };
    ExpectBodyFollowsItsTransforms(GameEngine::Physics::MotionType::Kinematic, moveBothParents);

    // The grandparent gets its body in a step.
    ExpectBodyFollowsItsTransforms(std::nullopt,
                                   [](KinematicChildScene& scene, GameEngine::uint64 tick)
                                   {
                                       if (tick == KinematicChildScene::kFirstTick)
                                           scene.AddBody(scene.Grandparent, GameEngine::Physics::MotionType::Kinematic);
                                       if (tick > KinematicChildScene::kFirstTick)
                                           scene.Move(scene.Grandparent,
                                                      WorldPosition(20.0, 0.1 * static_cast<double>(tick), 0.0));
                                   });

    // The parent becomes a root at the pose that its parent gave it one step before, so its WorldTransform is old.
    ExpectBodyFollowsItsTransforms(
        GameEngine::Physics::MotionType::Kinematic,
        [](KinematicChildScene& scene, GameEngine::uint64 tick)
        {
            if (tick == KinematicChildScene::kFirstTick - 1u)
                scene.Move(scene.Grandparent, WorldPosition(0.0, 0.0, 0.0));
            if (tick == KinematicChildScene::kFirstTick)
                scene.World.RemoveComponentImmediate<GameEngine::Components::Parent>(scene.Parent);
        });

    // The parent keeps a Parent component that holds no entity. The step syncs such a root after the ancestors.
    ExpectBodyFollowsItsTransforms(
        GameEngine::Physics::MotionType::Kinematic,
        [](KinematicChildScene& scene, GameEngine::uint64 tick)
        {
            if (tick == KinematicChildScene::kFirstTick)
                scene.World.GetComponentForWrite<GameEngine::Components::Parent>(scene.Parent)->Entity = {};
            if (tick >= KinematicChildScene::kFirstTick)
                scene.Move(scene.Parent, WorldPosition(0.5 * static_cast<double>(tick), 1.0, 5.0));
        });
}

// A kinematic body without a parent can be moved through its WorldTransform; it then places the bodies under it.
TEST(Physics, AKinematicBodyFollowsAKinematicRootThatAStepMovesThroughItsWorldTransform)
{
    using namespace GameEngine;
    const KinematicChildScene::Script raiseRoot = [](KinematicChildScene& scene, uint64 tick)
    {
        if (tick == 1u)
            scene.AddBody(scene.Grandparent, Physics::MotionType::Kinematic);
        if (tick < KinematicChildScene::kFirstTick)
            return;
        auto* pose = scene.World.GetComponentForWrite<Components::WorldTransform>(scene.Grandparent);
        pose->Position.Y = 0.1 * static_cast<float64>(tick);
        Components::BumpWorldTransform(scene.World, scene.Grandparent, *pose);
    };
    RunAtEachFrameRate(std::nullopt, raiseRoot,
                       [](const std::vector<KinematicChildTick>& ticks)
                       {
                           for (uint64 tick = KinematicChildScene::kFirstTick + 1u; tick <= KinematicChildScene::kLastTick;
                                ++tick)
                           {
                               EXPECT_NEAR(ticks[tick].Body.position.Y, 1.5 + 0.1 * static_cast<float64>(tick - 1u), 1.0e-4)
                                   << "tick " << tick;
                           }
                       });
}

// The physics step skips a root that is off, so the Transform of the root places the bodies under it.
TEST(Physics, AKinematicBodyFollowsAKinematicRootThatAStepMovesAndTurnsOff)
{
    using namespace GameEngine;
    const KinematicChildMotion motions[] = {
        {"the entity of the root goes off",
         [](KinematicChildScene& scene, uint64 tick)
         {
             if (tick == 1u)
                 scene.AddBody(scene.Grandparent, Physics::MotionType::Kinematic);
             if (tick != KinematicChildScene::kFirstTick)
                 return;
             scene.Move(scene.Grandparent, WorldPosition(30.0, 0.0, 0.0));
             scene.World.SetEntityEnabledImmediate(scene.Grandparent, false);
         }},
        {"the PhysicsBody of the root goes off",
         [](KinematicChildScene& scene, uint64 tick)
         {
             if (tick == 1u)
                 scene.AddBody(scene.Grandparent, Physics::MotionType::Kinematic);
             if (tick != KinematicChildScene::kFirstTick)
                 return;
             scene.Move(scene.Grandparent, WorldPosition(30.0, 0.0, 0.0));
             ECS::Entity(&scene.World, scene.Grandparent).SetEnabled<Components::PhysicsBody>(false);
         }},
    };
    for (const KinematicChildMotion& motion : motions)
    {
        SCOPED_TRACE(motion.Name);
        ExpectBodyFollowsItsTransforms(std::nullopt, motion.OnStep);
    }
}

// An edit of the motion type leaves the entity in its row, so only the new source of its pose shows the change.
TEST(Physics, AKinematicBodyFollowsAParentThatAStepMakesKinematicInPlace)
{
    using namespace GameEngine;
    const KinematicChildScene::Script makeKinematic = [](KinematicChildScene& scene, uint64 tick)
    {
        if (tick != KinematicChildScene::kFirstTick)
            return;
        auto* parentBody = scene.World.GetComponentForWrite<Components::PhysicsBody>(scene.Parent);
        parentBody->motionType = Physics::MotionType::Kinematic;
        parentBody->initialized = false;
        scene.Move(scene.Parent, WorldPosition(10.0, 1.0, 5.0));
    };
    RunAtEachFrameRate(Physics::MotionType::Dynamic, makeKinematic,
                       [](const std::vector<KinematicChildTick>& ticks)
                       {
                           for (uint64 tick = KinematicChildScene::kFirstTick + 1u; tick <= KinematicChildScene::kLastTick;
                                ++tick)
                           {
                               SCOPED_TRACE(testing::Message() << "tick " << tick);
                               ExpectBodyAt(ticks[tick].Body, ticks[tick - 1u].Authored);
                           }
                       });
}

// The physics world moves a dynamic parent inside the step, so a step moves the kinematic body under it to the pose
// that the parent has at the start of the step.
TEST(Physics, AKinematicBodyUnderADynamicBodyIsOneStepBehindItAtEveryFrameRate)
{
    using namespace GameEngine;
    static constexpr Mathematics::Vector3F64 kMiddlePosition{0.0, 0.5, 0.5};
    const KinematicChildScene::Script throwParent = [](KinematicChildScene& scene, uint64 tick)
    {
        auto& physics = PhysicsECS::PhysicsWorldService::Get();
        if (tick == 1u && scene.BodyOf(scene.Parent).IsValid())
        {
            // An entity with no body between the dynamic parent and the box.
            const ECS::EntityHandle middle = scene.Place(WorldPosition{} + kMiddlePosition, scene.Parent);
            scene.World.GetComponentForWrite<Components::Parent>(scene.Box)->Entity = middle;
        }
        if (tick == KinematicChildScene::kFirstTick && !scene.BodyOf(scene.Parent).IsValid())
            scene.AddBody(scene.Parent, Physics::MotionType::Dynamic);
        if (tick == KinematicChildScene::kFirstTick + 5u)
        {
            physics.SetLinearVelocity(scene.BodyOf(scene.Parent), Physics::Vector3(4.0f, 2.0f, 0.0f));
            physics.SetAngularVelocity(scene.BodyOf(scene.Parent), Physics::Vector3(0.0f, 3.0f, 0.0f));
        }
    };
    struct Case
    {
        const char* Name;
        std::optional<Physics::MotionType> ParentMotion;
        WorldPosition BoxInParent;
        // The first tick whose step finds the body of the parent at each frame rate.
        uint64 FirstTick;
    };
    const Case cases[] = {
        {"an entity with no body between them", Physics::MotionType::Dynamic,
         KinematicChildScene::kBoxLocalPosition + kMiddlePosition, 2u},
        {"the parent gets its body in a step", std::nullopt, KinematicChildScene::kBoxLocalPosition,
         KinematicChildScene::kFirstTick + 1u},
    };
    for (const Case& dynamicCase : cases)
    {
        SCOPED_TRACE(dynamicCase.Name);
        RunAtEachFrameRate(
            dynamicCase.ParentMotion, throwParent,
            [&dynamicCase](const std::vector<KinematicChildTick>& ticks)
            {
                for (uint64 tick = dynamicCase.FirstTick + 1u; tick <= KinematicChildScene::kLastTick; ++tick)
                {
                    SCOPED_TRACE(testing::Message() << "tick " << tick);
                    const Physics::Transform& parent = ticks[tick - 1u].ParentBody;
                    const auto& rotation = parent.rotation.GetGLM();
                    const Components::Transform parentPose = Components::Transform::FromTRS(
                        parent.position, Mathematics::Quaternion(rotation.w, rotation.x, rotation.y, rotation.z),
                        Mathematics::Vector3(1.0f, 1.0f, 1.0f));
                    Components::Transform local{};
                    local.Position = dynamicCase.BoxInParent;
                    Components::WorldTransform expected{};
                    Components::ComposeWorldPose({parentPose.Position, parentPose.Basis}, local, expected);
                    ExpectBodyAt(ticks[tick].Body, expected);
                }
                const Physics::Transform& end = ticks[KinematicChildScene::kLastTick].ParentBody;
                EXPECT_GT(end.position.X, 20.3) << "the parent did not move";
            });
    }
}

// The WorldTransform of a body under a dynamic or a static body does not tell where the body is. Its Transform moves
// it, also before its first step, and it leaves its parent in the step that takes the parent away.
TEST(Physics, AKinematicBodyUnderASimulatedBodyFollowsItsOwnTransform)
{
    using namespace GameEngine;
    constexpr float64 kRaise = 2.0;
    const KinematicChildScene::Script raiseBeforeTheFirstStep = [](KinematicChildScene& scene, uint64 nextTick)
    {
        if (nextTick == 1u)
            scene.Move(scene.Box, WorldPosition(3.0, 0.5 + kRaise, 0.0), 0.3f);
    };
    const KinematicChildScene::Script raiseAndLeaveParent = [](KinematicChildScene& scene, uint64 tick)
    {
        scene.Move(scene.Grandparent, WorldPosition(20.0 + 0.5 * static_cast<float64>(tick), 0.0, 0.0), 0.7f);
        if (tick == 2u)
            scene.Move(scene.Box, WorldPosition(3.0, 0.5 + 2.0 * kRaise, 0.0), 0.3f);
        if (tick == KinematicChildScene::kFirstTick)
            scene.World.RemoveComponentImmediate<Components::Parent>(scene.Box);
    };
    for (const Physics::MotionType parentMotion : {Physics::MotionType::Dynamic, Physics::MotionType::Static})
    {
        for (const float32 stepsPerFrame : kStepsPerFrame)
        {
            SCOPED_TRACE(testing::Message() << stepsPerFrame << " steps per frame, motion type "
                                            << static_cast<int>(parentMotion));
            KinematicChildScene scene(parentMotion);
            const auto ticks = scene.Run(stepsPerFrame, /*drawBetweenSteps=*/true, raiseAndLeaveParent,
                                         raiseBeforeTheFirstStep);
            EXPECT_NEAR(ticks[2].Body.position.Y, ticks[1].ParentBody.position.Y + 0.5 + kRaise, 1.0e-4);
            EXPECT_NEAR(ticks[3].Body.position.Y, ticks[2].ParentBody.position.Y + 0.5 + 2.0 * kRaise, 1.0e-4);
            for (uint64 tick = KinematicChildScene::kFirstTick + 1u; tick <= KinematicChildScene::kLastTick; ++tick)
            {
                SCOPED_TRACE(testing::Message() << "tick " << tick);
                ExpectBodyAt(ticks[tick].Body, ticks[tick - 1u].Authored);
            }
        }
    }
}

// The writeback resolves the scale of a dynamic body once per frame. A step that takes the parent of the body away
// changes the scale in that step.
TEST(Physics, AKinematicBodyUnderADynamicBodyTakesTheScaleThatAStepGivesItsParent)
{
    using namespace GameEngine;
    constexpr float32 kGrandparentScale = 2.0f;
    const KinematicChildScene::Script destroyGrandparent = [](KinematicChildScene& scene, uint64 tick)
    {
        if (tick == KinematicChildScene::kFirstTick)
            scene.World.DestroyEntityImmediate(scene.Grandparent);
    };
    for (const float32 stepsPerFrame : kStepsPerFrame)
    {
        SCOPED_TRACE(testing::Message() << stepsPerFrame << " steps per frame");
        KinematicChildScene scene(Physics::MotionType::Dynamic);
        scene.Move(scene.Grandparent, WorldPosition(20.0, 0.0, 0.0), 0.0f, kGrandparentScale);
        const auto ticks = scene.Run(stepsPerFrame, /*drawBetweenSteps=*/true, destroyGrandparent);
        for (uint64 tick = 3u; tick <= KinematicChildScene::kLastTick; ++tick)
        {
            const float64 scale = tick > KinematicChildScene::kFirstTick ? 1.0 : kGrandparentScale;
            EXPECT_NEAR(ticks[tick].Body.position.X - ticks[tick].ParentBody.position.X,
                        KinematicChildScene::kBoxLocalPosition.X * scale, 1.0e-4)
                << "tick " << tick;
        }
    }
}

// A static parent stays where the physics world holds it when a step moves the entity above it.
TEST(Physics, AKinematicBodyUnderAStaticBodyStaysWithIt)
{
    RunAtEachFrameRate(GameEngine::Physics::MotionType::Static,
                       [](KinematicChildScene& scene, GameEngine::uint64 tick)
                       { scene.Move(scene.Grandparent, WorldPosition(20.0 + 0.5 * static_cast<double>(tick), 0.0, 0.0)); },
                       [](const std::vector<KinematicChildTick>& ticks)
                       {
                           for (GameEngine::uint64 tick = 2u; tick <= KinematicChildScene::kLastTick; ++tick)
                           {
                               SCOPED_TRACE(testing::Message() << "tick " << tick);
                               EXPECT_NEAR(ticks[tick].Body.position.X, 23.0, 1.0e-4);
                               EXPECT_NEAR(ticks[tick].Body.position.Y, 1.5, 1.0e-4);
                           }
                       });
}

// A parent that frame code moves carries the body over all steps of the frame. A parent that a step moves carries it
// in that step, with the velocity of one step, and the body stands still in the next step.
TEST(Physics, AKinematicBodyTakesTheDurationOfTheCodeThatMovesItsParent)
{
    using namespace GameEngine;
    constexpr float32 kThreeSteps = 3.0f;
    constexpr uint64 kFrameStart = 7u;
    const KinematicChildScene::Script none = [](KinematicChildScene&, uint64) {};
    const KinematicChildScene::Script raiseByThree = [](KinematicChildScene& scene, uint64 tick)
    {
        if (tick == kFrameStart)
            scene.Move(scene.Parent, WorldPosition(0.0, 4.0, 5.0));
    };
    const KinematicChildScene::Script raiseByFour = [](KinematicChildScene& scene, uint64 tick)
    {
        if (tick == kFrameStart)
            scene.Move(scene.Parent, WorldPosition(0.0, 5.0, 5.0));
    };
    struct Expectation
    {
        const char* Name;
        KinematicChildScene::Script OnFrame;
        KinematicChildScene::Script OnStep;
        // The height of the box above its start after the steps 7, 8 and 9 of one frame.
        std::array<float64, 3> Heights;
    };
    const Expectation expectations[] = {
        {"frame code", raiseByThree, none, {1.0, 2.0, 3.0}},
        {"a step", nullptr, raiseByThree, {3.0, 3.0, 3.0}},
        {"frame code, then the first step", raiseByThree, raiseByFour, {4.0, 4.0, 4.0}},
    };
    const float32 stepsPerSecond = 60.0f;
    for (const Expectation& expectation : expectations)
    {
        SCOPED_TRACE(expectation.Name);
        const auto ticks =
            KinematicChildScene().Run(kThreeSteps, /*drawBetweenSteps=*/true, expectation.OnStep, expectation.OnFrame);
        const float64 start = ticks[kFrameStart].Body.position.Y;
        float64 before = 0.0;
        for (uint64 step = 0u; step < 3u; ++step)
        {
            const KinematicChildTick& after = ticks[kFrameStart + step + 1u];
            const float64 height = expectation.Heights[step];
            EXPECT_NEAR(after.Body.position.Y - start, height, 1.0e-4) << "after step " << kFrameStart + step;
            EXPECT_NEAR(after.Velocity.y, static_cast<float32>(height - before) * stepsPerSecond, 1.0e-2f)
                << "in step " << kFrameStart + step;
            before = height;
        }
        EXPECT_EQ(ticks[kFrameStart + 4u].Velocity.y, 0.0f) << "the body did not stop";
    }
}

// A step looks at the ancestors only when a Transform outside the bodies changed, and sends a body only when an
// ancestor of its own moved. A warm step makes no heap request in each case.
TEST(Physics, KinematicBodiesUnderAncestorsAtRestAreNotVisited)
{
    using namespace GameEngine;
    constexpr uint32 kRestingPairs = 32u;
    // The grandparent and the parent of the box, and one parent for each resting pair.
    constexpr uint32 kAncestors = kRestingPairs + 2u;

    KinematicChildScene scene;
    ECS::World& world = scene.World;
    std::vector<ECS::EntityHandle> boxes{scene.Box};
    for (uint32 pair = 0u; pair < kRestingPairs; ++pair)
    {
        const ECS::EntityHandle parent = scene.Place(WorldPosition(0.0, 0.0, 10.0 + 4.0 * pair), {});
        boxes.push_back(scene.Place(KinematicChildScene::kBoxLocalPosition, parent));
        scene.AddBody(boxes.back(), Physics::MotionType::Kinematic);
    }
    const ECS::EntityHandle bystander = scene.Place(WorldPosition(-60.0, 0.0, 0.0), {});

    Engine::Renderer::TransformHierarchySystem hierarchy;
    PhysicsECS::PhysicsInitSystem init;
    PhysicsECS::PhysicsStepSystem step;
    const float32 fixedDelta = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
    const auto runFrame = [&](ECS::EntityHandle movedInTheStep)
    {
        world.ProcessCommands();
        world.GetSimulationClock().Advance(fixedDelta);
        world.NextGlobalSystemVersion();
        hierarchy.Update(world, fixedDelta);
        world.NextGlobalSystemVersion();
        init.Update(world, fixedDelta);
        world.NextGlobalSystemVersion();
        EXPECT_TRUE(world.GetSimulationClock().BeginStep());
        if (movedInTheStep.IsValid())
            world.GetComponentForWrite<Components::Transform>(movedInTheStep)->Position.Y += 0.01;
        const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
        step.Update(world, fixedDelta);
        return allocations.Count();
    };
    for (int warmFrame = 0; warmFrame < 8; ++warmFrame)
        runFrame(scene.Parent);
    ASSERT_NEAR(PhysicsECS::PhysicsWorldService::Get().GetBodyTransform(scene.BodyOf(scene.Box)).position.Y, 1.58, 1e-4);

    struct Case
    {
        const char* Name;
        ECS::EntityHandle Moved;
        uint32 Checks;
    };
    const Case cases[] = {
        {"nothing moves", {}, 0u},
        {"the body moves in its parent", scene.Box, 0u},
        {"an entity that is no ancestor moves", bystander, kAncestors},
        {"the grandparent of one body moves", scene.Grandparent, kAncestors + 1u},
    };
    for (const Case& moved : cases)
    {
        SCOPED_TRACE(moved.Name);
        runFrame(moved.Moved);
        EXPECT_EQ(runFrame(moved.Moved), 0u);
        EXPECT_EQ(step.GetKinematicParentChecksForTests(), moved.Checks);
        if (moved.Moved.Bits() == scene.Box.Bits())
            continue;
        // The hierarchy stays the writer of the WorldTransform, so the body is drawn with its parent.
        Components::WorldTransform drawn{};
        Components::ComposeWorldPose(*world.GetComponent<Components::WorldTransform>(scene.Parent),
                                     *world.GetComponent<Components::Transform>(scene.Box), drawn);
        EXPECT_EQ(std::memcmp(world.GetComponent<Components::WorldTransform>(scene.Box), &drawn,
                              Components::kTransformPoseBytes), 0);
    }

    // A spawn stamps the Parent column of the world, and the chains stay as they are.
    scene.Place(WorldPosition(1.0, 0.0, 0.0), bystander);
    runFrame({});
    EXPECT_EQ(step.GetKinematicParentChecksForTests(), kAncestors);

    // With no parented kinematic body left, a step looks at no ancestor.
    for (const ECS::EntityHandle box : boxes)
        world.DestroyEntityImmediate(box);
    runFrame(bystander);
    EXPECT_EQ(step.GetKinematicParentChecksForTests(), 0u);
}

// The hierarchy gives a WorldTransform its first pose once per frame, so a kinematic body that a step spawns is placed
// by its Transform until then.
TEST(Physics, AKinematicBodyThatAStepSpawnsFollowsItsTransformInTheStepsOfTheFrame)
{
    using namespace GameEngine;
    // The box is spawned in the first step of a frame of three steps.
    constexpr uint64 kSpawnTick = 7u;
    const KinematicChildScene::Script spawnAndMove = [](KinematicChildScene& scene, uint64 tick)
    {
        if (tick == kSpawnTick)
        {
            scene.Box = scene.Place(KinematicChildScene::kBoxLocalPosition, scene.Parent);
            scene.AddBody(scene.Box, Physics::MotionType::Kinematic);
        }
        if (tick > kSpawnTick + 1u)
            scene.Move(scene.Box, WorldPosition(3.0, 0.5 + 0.1 * static_cast<double>(tick), 0.0));
    };
    RunAtEachFrameRate(std::nullopt, spawnAndMove,
                       [](const std::vector<KinematicChildTick>& ticks)
                       {
                           for (uint64 tick = kSpawnTick + 1u; tick <= KinematicChildScene::kLastTick; ++tick)
                           {
                               SCOPED_TRACE(testing::Message() << "tick " << tick);
                               ExpectBodyAt(ticks[tick].Body, ticks[tick - 1u].Authored);
                           }
                       });
}

// A step that takes an object from a pool writes its Transform and turns it on. The hierarchy has not run since then,
// so the WorldTransform still holds the old place.
TEST(Physics, ABodyThatAStepPlacesAndTurnsOnStartsAtItsNewPlace)
{
    using namespace GameEngine;
    const KinematicChildScene::Script placeBox = [](KinematicChildScene& scene, uint64 tick)
    {
        if (tick == 1u)
            scene.World.SetEntityEnabledImmediate(scene.Box, false);
        if (tick != KinematicChildScene::kFirstTick)
            return;
        scene.Move(scene.Box, WorldPosition(50.0, 4.0, 1.0), 0.6f);
        scene.World.SetEntityEnabledImmediate(scene.Box, true);
    };
    const KinematicChildScene::Script placeBoxBefore = [](KinematicChildScene& scene, uint64 tick)
    {
        if (tick == 1u)
            scene.World.SetEntityEnabledImmediate(scene.Box, false);
        if (tick == KinematicChildScene::kFirstTick - 1u)
            scene.Move(scene.Box, WorldPosition(50.0, 4.0, 1.0), 0.6f);
        if (tick == KinematicChildScene::kFirstTick)
            scene.World.SetEntityEnabledImmediate(scene.Box, true);
    };
    // Ticks 4 to 6 are one frame of three steps.
    const KinematicChildScene::Script offAndOnInOneFrame = [](KinematicChildScene& scene, uint64 tick)
    {
        if (tick == KinematicChildScene::kFirstTick - 1u)
            scene.World.SetEntityEnabledImmediate(scene.Box, false);
        if (tick != KinematicChildScene::kFirstTick)
            return;
        scene.Move(scene.Box, WorldPosition(50.0, 4.0, 1.0), 0.6f);
        scene.World.SetEntityEnabledImmediate(scene.Box, true);
    };
    const KinematicChildScene::Script placeParent = [](KinematicChildScene& scene, uint64 tick)
    {
        if (tick != 1u && tick != KinematicChildScene::kFirstTick)
            return;
        const bool isOn = tick != 1u;
        if (isOn)
            scene.Move(scene.Parent, WorldPosition(50.0, 4.0, 1.0), 0.6f);
        scene.World.SetEntityEnabledImmediate(scene.Parent, isOn);
        scene.World.SetEntityEnabledImmediate(scene.Box, isOn);
    };
    // The body is built in tick 4 and has no writeback in that frame. An empty record must not look like the origin.
    const KinematicChildScene::Script buildTwice = [](KinematicChildScene& scene, uint64 tick)
    {
        if (tick != KinematicChildScene::kFirstTick - 1u && tick != KinematicChildScene::kFirstTick)
            return;
        if (tick == KinematicChildScene::kFirstTick)
            scene.Move(scene.Box, WorldPosition(0.0, 0.0, 0.0));
        scene.World.GetComponentForWrite<Components::PhysicsBody>(scene.Box)->initialized = false;
    };
    struct Case
    {
        const char* Name;
        KinematicChildBox Box;
        KinematicChildScene::Script OnStep;
    };
    const Case cases[] = {
        {"a live dynamic body that is placed at the origin", {Physics::MotionType::Dynamic, false}, buildTwice},
        {"a dynamic body", {Physics::MotionType::Dynamic, false}, placeBox},
        {"a dynamic body that the step before placed", {Physics::MotionType::Dynamic, false}, placeBoxBefore},
        {"a static body", {Physics::MotionType::Static, false}, placeBox},
        {"a kinematic body", {Physics::MotionType::Kinematic, false}, placeBox},
        {"a kinematic child", {Physics::MotionType::Kinematic, true}, placeBox},
        {"a dynamic body, off and on in one frame", {Physics::MotionType::Dynamic, false}, offAndOnInOneFrame},
        {"a static body, off and on in one frame", {Physics::MotionType::Static, false}, offAndOnInOneFrame},
        {"a kinematic body, off and on in one frame", {Physics::MotionType::Kinematic, false}, offAndOnInOneFrame},
        {"a dynamic child that is placed through its parent", {Physics::MotionType::Dynamic, true}, placeParent},
        {"a static child that is placed through its parent", {Physics::MotionType::Static, true}, placeParent},
        {"a kinematic child that is placed through its parent", {Physics::MotionType::Kinematic, true}, placeParent},
    };
    for (const Case& placed : cases)
    {
        SCOPED_TRACE(placed.Name);
        RunAtEachFrameRate(std::nullopt, placed.OnStep,
                           [](const std::vector<KinematicChildTick>& ticks)
                           {
                               const Components::WorldTransform& place =
                                   ticks[KinematicChildScene::kFirstTick].Authored;
                               for (uint64 tick = KinematicChildScene::kFirstTick + 1u;
                                    tick <= KinematicChildScene::kLastTick; ++tick)
                               {
                                   SCOPED_TRACE(testing::Message() << "tick " << tick);
                                   ExpectBodyAt(ticks[tick].Body, place);
                                   EXPECT_NEAR(ticks[tick].Velocity.Length(), 0.0f, 1.0e-3f) << "the body was swept";
                                   EXPECT_NEAR(ticks[tick].Authored.Position.X, place.Position.X, 1.0e-4)
                                       << "the Transforms lost the new place";
                               }
                           },
                           placed.Box);
    }
}

// The KinematicBody tag of a body comes at the end of the step that builds it, so the sync visits the body first in the
// next step, when its Transform has moved again.
TEST(Physics, AKinematicBodyThatAStepBuildsFollowsItsTransformInTheNextSteps)
{
    using namespace GameEngine;
    // A dynamic body becomes kinematic.
    ExpectBodyFollowsItsTransforms(
        std::nullopt,
        [](KinematicChildScene& scene, uint64 tick)
        {
            if (tick == KinematicChildScene::kFirstTick)
            {
                auto* body = scene.World.GetComponentForWrite<Components::PhysicsBody>(scene.Box);
                body->motionType = Physics::MotionType::Kinematic;
                body->initialized = false;
            }
            if (tick >= KinematicChildScene::kFirstTick)
                scene.Move(scene.Box, WorldPosition(30.0 + static_cast<float64>(tick), 0.5, 0.0));
        },
        {Physics::MotionType::Dynamic, /*HasParent=*/false});

    // An entity that was off since its spawn comes on; the hierarchy has given it a WorldTransform in the meantime.
    RunAtEachFrameRate(
        std::nullopt,
        [](KinematicChildScene& scene, uint64 tick)
        {
            if (tick == 1u)
            {
                scene.Box = scene.Place(KinematicChildScene::kBoxLocalPosition, scene.Parent);
                scene.AddBody(scene.Box, Physics::MotionType::Kinematic);
                scene.World.SetEntityEnabledImmediate(scene.Box, false);
            }
            if (tick >= KinematicChildScene::kFirstTick)
                scene.Move(scene.Parent, WorldPosition(50.0 + static_cast<float64>(tick), 1.0, 5.0));
            if (tick == KinematicChildScene::kFirstTick)
                scene.World.SetEntityEnabledImmediate(scene.Box, true);
        },
        [](const std::vector<KinematicChildTick>& ticks)
        {
            for (uint64 tick = KinematicChildScene::kFirstTick + 1u; tick <= KinematicChildScene::kLastTick; ++tick)
            {
                SCOPED_TRACE(testing::Message() << "tick " << tick);
                ExpectBodyAt(ticks[tick].Body, ticks[tick - 1u].Authored);
            }
        });
}

// The physics world places a dynamic parent. The Transform of the parent holds its pose of the last frame, under a
// grandparent that a step can move after that.
TEST(Physics, AKinematicBodyThatAStepTurnsOnUnderADynamicBodyStartsAtItsPlaceInThatBody)
{
    using namespace GameEngine;
    static constexpr float32 kParentSpeed = 60.0f;
    static constexpr uint64 kOnTick = KinematicChildScene::kFirstTick + 1u;
    RunAtEachFrameRate(
        Physics::MotionType::Dynamic,
        [](KinematicChildScene& scene, uint64 tick)
        {
            if (tick == 1u)
                scene.World.SetEntityEnabledImmediate(scene.Box, false);
            // The body of the box leaves the physics world at the end of a frame, and the parent must not hit it.
            if (tick == kOnTick - 2u)
                PhysicsECS::PhysicsWorldService::Get().SetLinearVelocity(scene.BodyOf(scene.Parent),
                                                                         Physics::Vector3(kParentSpeed, 0.0f, 0.0f));
            if (tick != kOnTick)
                return;
            scene.Move(scene.Grandparent, WorldPosition(20.0, 30.0, 0.0));
            scene.World.SetEntityEnabledImmediate(scene.Box, true);
        },
        [](const std::vector<KinematicChildTick>& ticks)
        {
            for (uint64 tick = kOnTick + 1u; tick <= KinematicChildScene::kLastTick; ++tick)
            {
                SCOPED_TRACE(testing::Message() << "tick " << tick);
                const WorldPosition expected = ticks[tick - 1u].ParentBody.position +
                                               (KinematicChildScene::kBoxLocalPosition - WorldPosition{});
                EXPECT_NEAR(ticks[tick].Body.position.X, expected.X, 1.0e-3);
                EXPECT_NEAR(ticks[tick].Body.position.Y, expected.Y, 1.0e-3);
                EXPECT_LT(ticks[tick].Velocity.Length(), kParentSpeed + 5.0f) << "the body was swept";
            }
        });

    // The hierarchy takes the child of an entity with no Transform as a root, so the body of that parent has no effect.
    RunAtEachFrameRate(
        Physics::MotionType::Dynamic,
        [](KinematicChildScene& scene, uint64 tick)
        {
            if (tick == 1u)
            {
                // A collider requires a Transform; the body stays in the physics world without both.
                scene.World.RemoveComponentImmediate<Components::BoxColliderShape>(scene.Parent);
                scene.World.RemoveComponentImmediate<Components::PhysicsCollider>(scene.Parent);
                scene.World.RemoveComponentImmediate<Components::Transform>(scene.Parent);
            }
            if (tick == 1u || tick == kOnTick)
                scene.World.SetEntityEnabledImmediate(scene.Box, tick == kOnTick);
        },
        [](const std::vector<KinematicChildTick>& ticks)
        {
            for (uint64 tick = kOnTick + 1u; tick <= KinematicChildScene::kLastTick; ++tick)
            {
                SCOPED_TRACE(testing::Message() << "tick " << tick);
                ExpectBodyAt(ticks[tick].Body, ticks[kOnTick].Authored);
                EXPECT_NEAR(ticks[tick].Velocity.Length(), 0.0f, 1.0e-3f) << "the body was swept";
            }
        });
}

// The newer of its Transform and its WorldTransform places a kinematic root and a body that a step builds under it.
TEST(Physics, ABodyThatAStepTurnsOnUnderAKinematicRootStartsAtItsPlaceInThatRoot)
{
    using namespace GameEngine;
    using Physics::MotionType;
    static constexpr uint64 kOnTick = 11u;
    // The root moves 1 m in each step.
    const KinematicChildMotion rootMotions[] = {
        {"the WorldTransform moves the root",
         [](KinematicChildScene& scene, uint64 tick)
         {
             if (tick == 1u)
                 scene.AddBody(scene.Grandparent, MotionType::Kinematic);
             if (tick == 1u || tick == kOnTick)
                 scene.World.SetEntityEnabledImmediate(scene.Box, tick == kOnTick);
             auto* pose = scene.World.GetComponentForWrite<Components::WorldTransform>(scene.Grandparent);
             pose->Position.X = 20.0 + static_cast<float64>(tick);
             Components::BumpWorldTransform(scene.World, scene.Grandparent, *pose);
         }},
        {"the Transform moves the root",
         [](KinematicChildScene& scene, uint64 tick)
         {
             if (tick == 1u)
                 scene.AddBody(scene.Grandparent, MotionType::Kinematic);
             if (tick == 1u || tick == kOnTick)
                 scene.World.SetEntityEnabledImmediate(scene.Box, tick == kOnTick);
             scene.Move(scene.Grandparent, WorldPosition(20.0 + static_cast<float64>(tick), 0.0, 0.0));
         }},
    };
    // Ticks 4 to 6 are one frame of three steps, so the hierarchy has not placed the new root in tick 6. The other root
    // has its row in the same chunk, and the step writes the WorldTransform of that root in tick 5.
    const KinematicChildScene::Script spawnRoot = [](KinematicChildScene& scene, uint64 tick)
    {
        if (tick == 1u)
            scene.AddBody(scene.Grandparent, MotionType::Kinematic);
        if (tick == 1u || tick == 6u)
            scene.World.SetEntityEnabledImmediate(scene.Box, tick == 6u);
        if (tick == 4u)
        {
            scene.Parent = scene.Place(WorldPosition(50.0, 1.0, 5.0), {});
            scene.AddBody(scene.Parent, MotionType::Kinematic);
            scene.World.GetComponentForWrite<Components::Parent>(scene.Box)->Entity = scene.Parent;
        }
        if (tick == 5u)
            scene.Move(scene.Grandparent, WorldPosition(20.0, 5.0, 0.0));
    };
    for (const MotionType motion : {MotionType::Dynamic, MotionType::Static, MotionType::Kinematic})
    {
        SCOPED_TRACE(testing::Message() << "motion type of the child " << static_cast<int>(motion));
        const bool isKinematic = motion == MotionType::Kinematic;
        for (const KinematicChildMotion& rootMotion : rootMotions)
        {
            SCOPED_TRACE(rootMotion.Name);
            RunAtEachFrameRate(std::nullopt, rootMotion.OnStep,
                               [isKinematic](const std::vector<KinematicChildTick>& ticks)
                               {
                                   for (uint64 tick = kOnTick + 1u; tick <= KinematicChildScene::kLastTick; ++tick)
                                   {
                                       SCOPED_TRACE(testing::Message() << "tick " << tick);
                                       const uint64 placedTick = isKinematic ? tick - 1u : kOnTick;
                                       EXPECT_NEAR(ticks[tick].Body.position.X, 23.0 + static_cast<float64>(placedTick),
                                                   1.0e-4);
                                       EXPECT_LT(ticks[tick].Velocity.Length(), 61.0f) << "the body was swept";
                                   }
                               },
                               {motion, /*HasParent=*/true});
        }
        SCOPED_TRACE("the hierarchy has not placed the root");
        RunAtEachFrameRate(std::nullopt, spawnRoot,
                           [](const std::vector<KinematicChildTick>& ticks)
                           {
                               for (uint64 tick = 7u; tick <= KinematicChildScene::kLastTick; ++tick)
                               {
                                   SCOPED_TRACE(testing::Message() << "tick " << tick);
                                   ExpectBodyAt(ticks[tick].Body, ticks[6].Authored);
                                   EXPECT_NEAR(ticks[tick].Velocity.Length(), 0.0f, 1.0e-3f) << "the body was swept";
                               }
                           },
                           {motion, /*HasParent=*/true});
    }
}

// An entity that comes on gives its Transform and its WorldTransform the same version. The Transform then places a
// kinematic root and its child.
TEST(Physics, AKinematicPairThatAStepPlacesAndTurnsOnStartsAtItsNewPlace)
{
    using namespace GameEngine;
    using Physics::MotionType;
    static constexpr uint64 kOnTick = 11u;
    const KinematicChildScene::Script pool = [](KinematicChildScene& scene, uint64 tick)
    {
        if (tick == 1u)
        {
            scene.World.RemoveComponentImmediate<Components::BoxColliderShape>(scene.Box);
            scene.AddBody(scene.Grandparent, MotionType::Kinematic);
        }
        // The archetype of the child is now the newer one, so the step builds the root first.
        if (tick == 2u)
            scene.World.AddComponentImmediate(scene.Box, Components::SphereColliderShape{});
        if (tick == 2u || tick == kOnTick)
        {
            if (tick == kOnTick)
                scene.Move(scene.Grandparent, WorldPosition(50.0, 0.0, 0.0));
            scene.World.SetEntityEnabledImmediate(scene.Grandparent, tick == kOnTick);
            scene.World.SetEntityEnabledImmediate(scene.Box, tick == kOnTick);
        }
    };
    RunAtEachFrameRate(std::nullopt, pool,
                       [](const std::vector<KinematicChildTick>& ticks)
                       {
                           for (uint64 tick = kOnTick + 1u; tick <= KinematicChildScene::kLastTick; ++tick)
                           {
                               SCOPED_TRACE(testing::Message() << "tick " << tick);
                               ExpectBodyAt(ticks[tick].Body, ticks[kOnTick].Authored);
                               EXPECT_NEAR(ticks[tick].Velocity.Length(), 0.0f, 1.0e-3f) << "the body was swept";
                           }
                       },
                       {MotionType::Kinematic, /*HasParent=*/true});
}

// A step moves the parent, and a later step of the same frame builds the body again.
TEST(Physics, AKinematicBodyThatALaterStepBuildsAgainStaysAtItsTransforms)
{
    using namespace GameEngine;
    ExpectBodyFollowsItsTransforms(
        std::nullopt,
        [](KinematicChildScene& scene, uint64 tick)
        {
            // Ticks 4 to 6 are one frame of three steps. After the move in tick 1 the hierarchy writes the WorldTransform
            // of the box, which is then newer than its Transform.
            if (tick == 1u)
                scene.Move(scene.Parent, WorldPosition(-10.0, 1.0, 5.0));
            if (tick == 4u)
                scene.Move(scene.Parent, WorldPosition(10.0, 1.0, 5.0), 0.3f);
            if (tick == 5u)
                scene.World.GetComponentForWrite<Components::PhysicsBody>(scene.Box)->initialized = false;
        });
}

// The Transforms own a kinematic body, also in the step that makes it kinematic and in the step that makes it dynamic.
// The writeback of an earlier frame does not change that.
TEST(Physics, ABodyThatAStepGivesAnotherMotionTypeStartsAtItsTransforms)
{
    using namespace GameEngine;
    using Physics::MotionType;
    for (const MotionType before : {MotionType::Dynamic, MotionType::Kinematic})
    {
        SCOPED_TRACE(before == MotionType::Dynamic ? "a dynamic child becomes kinematic"
                                                   : "a kinematic child becomes dynamic");
        RunAtEachFrameRate(
            std::nullopt,
            [](KinematicChildScene& scene, uint64 tick)
            {
                if (tick == 4u)
                    scene.Move(scene.Parent, WorldPosition(10.0, 1.0, 5.0));
                if (tick != 5u)
                    return;
                auto* body = scene.World.GetComponentForWrite<Components::PhysicsBody>(scene.Box);
                body->motionType =
                    body->motionType == MotionType::Dynamic ? MotionType::Kinematic : MotionType::Dynamic;
                body->initialized = false;
            },
            [](const std::vector<KinematicChildTick>& ticks)
            {
                for (uint64 tick = 6u; tick <= KinematicChildScene::kLastTick; ++tick)
                {
                    SCOPED_TRACE(testing::Message() << "tick " << tick);
                    ExpectBodyAt(ticks[tick].Body, ticks[5].Authored);
                    EXPECT_NEAR(ticks[tick].Velocity.Length(), 0.0f, 1.0e-3f) << "the body was swept";
                }
            },
            {before, /*HasParent=*/true});
    }
}

// The Transforms of a live body do not always show its place: a dynamic body stays when its parent moves, and a write
// to the WorldTransform of a kinematic root moves it. Such a body stays where it is when a step builds it again.
TEST(Physics, ALiveBodyThatItsTransformsDoNotPlaceStaysWhenAStepBuildsItAgain)
{
    using namespace GameEngine;
    const KinematicChildScene::Script moveParent = [](KinematicChildScene& scene, uint64 tick)
    {
        if (tick == 4u)
            scene.Move(scene.Parent, WorldPosition(10.0, 1.0, 5.0));
        if (tick == 5u)
            scene.World.GetComponentForWrite<Components::PhysicsBody>(scene.Box)->initialized = false;
    };
    RunAtEachFrameRate(std::nullopt, moveParent,
                       [](const std::vector<KinematicChildTick>& ticks)
                       {
                           for (uint64 tick = 5u; tick <= KinematicChildScene::kLastTick; ++tick)
                               EXPECT_NEAR(ticks[tick].Body.position.X, 23.0, 1.0e-4) << "tick " << tick;
                       },
                       {Physics::MotionType::Dynamic, /*HasParent=*/true});

    const KinematicChildScene::Script moveWorldTransform = [](KinematicChildScene& scene, uint64 tick)
    {
        if (tick == 4u)
        {
            auto* pose = scene.World.GetComponentForWrite<Components::WorldTransform>(scene.Box);
            pose->Position.X = 10.0;
            Components::BumpWorldTransform(scene.World, scene.Box, *pose);
        }
        if (tick == 5u)
            scene.World.GetComponentForWrite<Components::PhysicsBody>(scene.Box)->initialized = false;
        // From this write on the Transform places the entity, so the body must go there with it.
        if (tick == 10u)
            scene.Move(scene.Box, KinematicChildScene::kBoxLocalPosition);
    };
    RunAtEachFrameRate(std::nullopt, moveWorldTransform,
                       [](const std::vector<KinematicChildTick>& ticks)
                       {
                           for (uint64 tick = 7u; tick <= 10u; ++tick)
                               EXPECT_NEAR(ticks[tick].Body.position.X, 10.0, 1.0e-4) << "tick " << tick;
                           for (uint64 tick = 14u; tick <= KinematicChildScene::kLastTick; ++tick)
                               EXPECT_NEAR(ticks[tick].Body.position.X, 3.0, 1.0e-4) << "tick " << tick;
                       },
                       {Physics::MotionType::Kinematic, /*HasParent=*/false});
}

// An entity with no Transform ends the chain of parents, so its live body does not place the bodies under it: a write
// to the WorldTransform of a kinematic body there still moves it.
TEST(Physics, ALiveBodyWithNoTransformDoesNotPlaceTheBodiesUnderIt)
{
    using namespace GameEngine;
    static constexpr uint64 kWriteTick = 10u;
    const KinematicChildScene::Script writeWorldTransform = [](KinematicChildScene& scene, uint64 tick)
    {
        if (tick == 1u)
        {
            scene.AddBody(scene.Grandparent, Physics::MotionType::Dynamic);
            scene.World.GetComponentForWrite<Components::PhysicsBody>(scene.Grandparent)->gravityScale = 0.0f;
        }
        if (tick == 3u)
        {
            // A collider requires a Transform; the body stays in the physics world without both.
            scene.World.RemoveComponentImmediate<Components::BoxColliderShape>(scene.Grandparent);
            scene.World.RemoveComponentImmediate<Components::PhysicsCollider>(scene.Grandparent);
            scene.World.RemoveComponentImmediate<Components::Transform>(scene.Grandparent);
        }
        if (tick == kWriteTick)
        {
            auto* pose = scene.World.GetComponentForWrite<Components::WorldTransform>(scene.Box);
            pose->Position.X = 10.0;
            Components::BumpWorldTransform(scene.World, scene.Box, *pose);
        }
    };
    RunAtEachFrameRate(std::nullopt, writeWorldTransform,
                       [](const std::vector<KinematicChildTick>& ticks)
                       {
                           for (uint64 tick = kWriteTick + 5u; tick <= KinematicChildScene::kLastTick; ++tick)
                               EXPECT_NEAR(ticks[tick].Body.position.X, 10.0, 1.0e-4) << "tick " << tick;
                       });
}

// A kinematic platform that the game raises through its Transform moves with a velocity, so a dynamic box
// resting on it is carried at the platform's speed and stays on top. When the Transform stops, the platform
// stops on it.
TEST(Physics, KinematicPlatformMovedThroughItsTransformCarriesADynamicBoxAndStops)
{
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Physics::MotionType;
    using GameEngine::Physics::Vector3;
    using GameEngine::PhysicsECS::PhysicsWorldService;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();
    GameEngine::ECS::World world;
    constexpr GameEngine::float32 kPlatformHalfHeight = 0.1f;
    constexpr GameEngine::float32 kBoxHalfSize = 0.25f;
    const auto platform =
        AddBoxBody(world, pw, MotionType::Kinematic, Vector3(1.0f, kPlatformHalfHeight, 1.0f), Vector3(0.0f, 0.0f, 0.0f));
    const auto box = AddBoxBody(world, pw, MotionType::Dynamic, Vector3(kBoxHalfSize, kBoxHalfSize, kBoxHalfSize),
                                Vector3(0.0f, kPlatformHalfHeight + kBoxHalfSize, 0.0f));
    const auto platformBody = world.GetComponent<PhysicsBody>(platform)->body;
    const auto boxBody = world.GetComponent<PhysicsBody>(box)->body;
    ASSERT_TRUE(pw.IsBodyValid(platformBody));
    ASSERT_TRUE(pw.IsBodyValid(boxBody));

    GameEngine::PhysicsECS::PhysicsStepSystem step;
    GameEngine::PhysicsECS::PhysicsWritebackSystem writeback;
    constexpr GameEngine::float32 kFrame = 1.0f / 60.0f;
    for (int frame = 0; frame < 60; ++frame)
    {
        step.Update(world, kFrame);
        writeback.Update(world, kFrame);
    }

    constexpr GameEngine::float32 kSpeed = 6.0f;
    GameEngine::float32 height = 0.0f;
    for (int frame = 0; frame < 60; ++frame)
    {
        height += kSpeed * kFrame;
        SetTransformHeight(world, platform, height);
        step.Update(world, kFrame);
        writeback.Update(world, kFrame);
    }

    const double platformTop = pw.GetBodyTransform(platformBody).position.Y + kPlatformHalfHeight;
    const double boxBottom = pw.GetBodyTransform(boxBody).position.Y - kBoxHalfSize;
    constexpr GameEngine::float32 kContactSlop = 0.02f;
    EXPECT_NEAR(boxBottom, platformTop, kContactSlop) << "the box left the top of the platform";
    EXPECT_NEAR(pw.GetLinearVelocity(boxBody).y, kSpeed, 0.1f * kSpeed) << "the platform did not carry the box";

    for (int frame = 0; frame < 30; ++frame)
    {
        step.Update(world, kFrame);
        writeback.Update(world, kFrame);
    }
    EXPECT_FLOAT_EQ(static_cast<GameEngine::float32>(pw.GetBodyTransform(platformBody).position.Y), height) << "the platform drifted off its Transform";
    EXPECT_EQ(pw.GetLinearVelocity(platformBody).y, 0.0f) << "the platform kept moving";
}

// Runs one frame the way SystemManager::Update does: the world's clock runs the step once per fixed step,
// then the writeback runs once.
static void RunPhysicsFrame(GameEngine::ECS::World& world,
                            GameEngine::PhysicsECS::PhysicsStepSystem& step,
                            GameEngine::PhysicsECS::PhysicsWritebackSystem& writeback,
                            GameEngine::float32 frameDelta)
{
    auto& clock = world.GetSimulationClock();
    clock.Advance(frameDelta);
    const auto fixedDelta = static_cast<GameEngine::float32>(clock.GetFixedDeltaSeconds());
    while (clock.BeginStep())
        step.Update(world, fixedDelta);
    writeback.Update(world, frameDelta);
}

struct FallResult
{
    GameEngine::float32 VelocityY = 0.0f;
    GameEngine::float32 Alpha = 0.0f;
    GameEngine::uint64 Steps = 0;
};

// Drops a box through frames of a SystemManager that holds the physics step, with the clock at the
// scene's float step as the physics bootstrap sets it.
static FallResult FallThroughFrames(const std::vector<GameEngine::float32>& frameDeltas)
{
    using GameEngine::Physics::MotionType;
    using GameEngine::Physics::Vector3;
    using GameEngine::PhysicsECS::PhysicsWorldService;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();
    GameEngine::ECS::World world;
    auto& clock = world.GetSimulationClock();
    clock.SetFixedDeltaSeconds(PhysicsWorldService::GetSettings().fixedTimeStep);
    const auto e = AddBoxBody(world, pw, MotionType::Dynamic, Vector3(0.5f, 0.5f, 0.5f), Vector3(0.0f, 50.0f, 0.0f));
    GameEngine::ECS::SystemManager manager;
    manager.AddSystem<GameEngine::PhysicsECS::PhysicsStepSystem>();
    for (const GameEngine::float32 frameDelta : frameDeltas)
        manager.Update(world, frameDelta);
    const auto body = world.GetComponent<GameEngine::Components::PhysicsBody>(e)->body;
    return {pw.GetLinearVelocity(body).y, clock.GetAlpha(), clock.GetTick()};
}

// A frame of three fixed steps runs three steps, also when the float frame delta is a little short of three
// of the scene's float steps, and leaves no part of a step for the render blend.
TEST(Physics, FrameOfThreeFixedStepsRunsThreeSteps)
{
    const FallResult threeFrames = FallThroughFrames({1.0f / 60.0f, 1.0f / 60.0f, 1.0f / 60.0f});
    const FallResult oneFrame = FallThroughFrames({3.0f / 60.0f});
    EXPECT_EQ(oneFrame.Steps, 3u);
    EXPECT_EQ(oneFrame.Alpha, 0.0f);
    EXPECT_EQ(oneFrame.VelocityY, threeFrames.VelocityY) << "the frame did not run the same three steps";

    const FallResult halfFrame = FallThroughFrames({1.0f / 120.0f});
    EXPECT_EQ(halfFrame.Steps, 0u);
    EXPECT_FLOAT_EQ(halfFrame.Alpha, 0.5f);
    EXPECT_EQ(halfFrame.VelocityY, 0.0f);
}

// A scene whose Fixed Time Step is 0 gets an error in the log that names the fix, and the clock keeps
// its step.
TEST(Physics, BootstrapLogsAFixedTimeStepOfZero)
{
    using namespace GameEngine;
    using PhysicsECS::PhysicsWorldService;

    if (PhysicsWorldService::IsInitialized())
        PhysicsWorldService::Shutdown();
    ECS::World world;
    Components::PhysicsWorldSettingsComponent settings{};
    settings.settings.fixedTimeStep = 0.0f;
    world.AddComponentImmediate(world.CreateEntity(), settings);
    PhysicsECS::PhysicsWorldBootstrapSystem bootstrap;

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines);
        bootstrap.Update(world, 0.0f);
        Logger::Log::Flush();
    }
    PhysicsWorldService::Shutdown();
    const bool refused = std::any_of(lines.begin(), lines.end(), [](const std::string& line)
                                     { return line.find("fixed delta 0 s refused; give a finite value above 0") != std::string::npos; });
    EXPECT_TRUE(refused);
    EXPECT_EQ(world.GetSimulationClock().GetFixedDeltaSeconds(), ECS::SimulationClock::kDefaultFixedDeltaSeconds);
}

// Of two settings entities, the physics world starts with the one that the Hierarchy lists first, and a change of the
// settings goes to the same one. The second entity comes first in the storage in one of the two passes.
TEST(Physics, TheSettingsAreTheFirstInTheHierarchy)
{
    using namespace GameEngine;
    using Components::PhysicsWorldSettingsComponent;
    using PhysicsECS::PhysicsWorldService;
    constexpr float kFirstStep = 0.01f;
    constexpr float kSecondStep = 0.02f;
    constexpr float kChangedStep = 0.04f;
    const auto add = [](ECS::World& world, const char* name, std::int32_t place, float step)
    {
        const ECS::EntityHandle entity = world.CreateEntity();
        PhysicsWorldSettingsComponent component{};
        component.settings.fixedTimeStep = step;
        world.AddComponentImmediate(entity, Components::HierarchyOrder{place});
        if (*name != '\0')
            world.AddComponentImmediate(entity, Components::MakeName(name));
        world.AddComponentImmediate(entity, component);
        return entity;
    };

    for (const bool secondIsStoredFirst : {false, true})
    {
        SCOPED_TRACE(secondIsStoredFirst);
        if (PhysicsWorldService::IsInitialized())
            PhysicsWorldService::Shutdown();
        ECS::World world;
        ECS::EntityHandle second{};
        if (secondIsStoredFirst)
            second = add(world, "", 10, kSecondStep);
        const ECS::EntityHandle first = add(world, "Listed first", 0, kFirstStep);
        if (!secondIsStoredFirst)
            second = add(world, "", 10, kSecondStep);

        PhysicsECS::PhysicsWorldBootstrapSystem bootstrap;
        bootstrap.Update(world, 0.0f);
        PhysicsWorldService::Shutdown();
        EXPECT_FLOAT_EQ(static_cast<float>(world.GetSimulationClock().GetFixedDeltaSeconds()), kFirstStep);

        Physics::PhysicsWorldSettings changed{};
        changed.fixedTimeStep = kChangedStep;
        const auto result = PhysicsECS::UpsertPhysicsWorldSettingsComponent(world, changed);
        EXPECT_EQ(result.entity, first);
        EXPECT_EQ(result.foundCount, 2);
        EXPECT_FLOAT_EQ(world.GetComponent<PhysicsWorldSettingsComponent>(first)->settings.fixedTimeStep, kChangedStep);
        EXPECT_FLOAT_EQ(world.GetComponent<PhysicsWorldSettingsComponent>(second)->settings.fixedTimeStep, kSecondStep);
    }
}

// The Monitors series Time/Physics charts the cost of the physics steps of each frame, so a frame
// with no step reports 0.
TEST(Physics, FrameWithNoStepReportsNoStepCost)
{
    using namespace GameEngine;
    using Physics::MotionType;
    using Physics::Vector3;
    using PhysicsECS::PhysicsWorldService;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ECS::World world;
    AddBoxBody(world, PhysicsWorldService::Get(), MotionType::Dynamic, Vector3(0.5f, 0.5f, 0.5f),
               Vector3(0.0f, 50.0f, 0.0f));
    ECS::SystemManager manager;
    manager.AddSystem<PhysicsECS::PhysicsStepSystem>();

    manager.Update(world, 1.0f / 60.0f);
    ASSERT_EQ(world.GetSimulationClock().GetStepsThisFrame(), 1u);
    EXPECT_GT(PhysicsWorldService::TakeStepMs(), 0.0f);
    manager.Update(world, 1.0f / 120.0f);
    ASSERT_EQ(world.GetSimulationClock().GetStepsThisFrame(), 0u);
    EXPECT_EQ(PhysicsWorldService::TakeStepMs(), 0.0f);
}

namespace
{
// A Simulation system that records the clock's tick at each step.
class TickRecordingSystem : public GameEngine::ECS::ISystem
{
  public:
    static constexpr GameEngine::ECS::SystemCadence Cadence = GameEngine::ECS::SystemCadence::Simulation;
    explicit TickRecordingSystem(std::vector<GameEngine::uint64>* ticks) : m_Ticks(ticks) {}
    const char* GetName() const override { return "TickRecording"; }
    void Update(GameEngine::ECS::World& world, GameEngine::float32) override
    {
        m_Ticks->push_back(world.GetSimulationClock().GetTick());
    }

  private:
    std::vector<GameEngine::uint64>* m_Ticks;
};
} // namespace

// The physics bootstrap starts each play session of one world at tick 0 with no stored time, so the
// time the world spent between two sessions does not move the steps of the second session.
TEST(Physics, EveryPlaySessionOfOneWorldStepsTheSameTicks)
{
    using namespace GameEngine;
    using PhysicsECS::PhysicsWorldService;

    if (PhysicsWorldService::IsInitialized())
        PhysicsWorldService::Shutdown();
    ECS::World world;
    ECS::SystemManager manager;
    std::vector<uint64> ticks;
    ECS::SystemScheduleBuilder builder;
    builder.Add<PhysicsECS::PhysicsWorldBootstrapSystem>("PhysicsWorldBootstrap", ECS::SystemPhase::Extraction, 1, {});
    builder.Add<TickRecordingSystem>("TickRecording", ECS::SystemPhase::Extraction, 2, {"PhysicsWorldBootstrap"},
                                     &ticks);
    builder.BuildAndRegisterWithWaves(manager);
    const std::vector<float32> sessionFrames{0.01f, 0.02f, 0.01f, 0.03f, 0.0125f};

    for (const float32 frameDelta : sessionFrames)
        manager.Update(world, frameDelta);
    const std::vector<uint64> firstSession = ticks;
    PhysicsWorldService::Shutdown();

    // Between the sessions the world's frames go on and the clock counts.
    ECS::SimulationClock& clock = world.GetSimulationClock();
    for (int frame = 0; frame < 3; ++frame)
    {
        clock.Advance(0.007);
        while (clock.BeginStep())
        {
        }
    }

    ticks.clear();
    for (const float32 frameDelta : sessionFrames)
        manager.Update(world, frameDelta);
    PhysicsWorldService::Shutdown();
    ASSERT_FALSE(firstSession.empty());
    EXPECT_EQ(firstSession.front(), 1u);
    EXPECT_EQ(ticks, firstSession);
}

// A frame shorter than the fixed step runs no step, and the writeback still blends the last two steps.
// A kinematic Transform the game moved on that frame stays where the game put it.
TEST(Physics, KinematicTransformHoldsOnAFrameWithNoStep)
{
    using GameEngine::Components::Transform;
    using GameEngine::Physics::MotionType;
    using GameEngine::Physics::Vector3;
    using GameEngine::PhysicsECS::PhysicsWorldService;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();
    GameEngine::ECS::World world;
    const auto e = AddBoxBody(world, pw, MotionType::Kinematic, Vector3(0.5f, 0.5f, 0.5f), Vector3(1.0f, 5.0f, -2.0f));
    ASSERT_TRUE(pw.IsBodyValid(world.GetComponent<GameEngine::Components::PhysicsBody>(e)->body));

    GameEngine::PhysicsECS::PhysicsStepSystem step;
    GameEngine::PhysicsECS::PhysicsWritebackSystem writeback;
    RunPhysicsFrame(world, step, writeback, 1.0f / 60.0f);
    SetTransformHeight(world, e, 9.0f);
    RunPhysicsFrame(world, step, writeback, 1.0f / 120.0f);
    ASSERT_EQ(world.GetSimulationClock().GetStepsThisFrame(), 0u);

    EXPECT_DOUBLE_EQ(world.GetComponent<Transform>(e)->GetPosition().Y, 9.0)
        << "the writeback moved the kinematic Transform";
}

// A kinematic body that stops is placed on its exact pose with no velocity. On the frames after that the
// step does not move it and the writeback does not stamp its chunk, so a resting body costs nothing.
TEST(Physics, KinematicBodyThatStopsIsPlacedOnItsPoseAndLeftAlone)
{
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;
    using GameEngine::Physics::MotionType;
    using GameEngine::Physics::Quaternion;
    using GameEngine::Physics::Vector3;
    using GameEngine::PhysicsECS::PhysicsWorldService;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();
    GameEngine::ECS::World world;
    const Vector3 start(1.0f, 5.0f, -2.0f);
    const auto e = AddBoxBody(world, pw, MotionType::Kinematic, Vector3(0.5f, 0.5f, 0.5f), start);
    const auto body = world.GetComponent<PhysicsBody>(e)->body;
    ASSERT_TRUE(pw.IsBodyValid(body));

    GameEngine::PhysicsECS::PhysicsStepSystem step;
    GameEngine::PhysicsECS::PhysicsWritebackSystem writeback;
    constexpr GameEngine::float32 kFrame = 1.0f / 60.0f;
    const auto runFrame = [&]
    {
        step.Update(world, kFrame);
        writeback.Update(world, kFrame);
    };
    for (int frame = 1; frame <= 10; ++frame)
    {
        auto* transform = world.GetComponentForWrite<Transform>(e);
        *transform = Transform::FromTRS(
            GameEngine::Mathematics::WorldPosition::FromVector3(start + Vector3(0.1f * frame, 0.0f, 0.0f)),
            Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), 0.05f * frame), Vector3(1.0f, 1.0f, 1.0f));
        CopyTransformPoseToWorld(world, e);
        runFrame();
    }
    EXPECT_EQ(PhysicsWorldService::GetLastKinematicBodiesMoving(), 1u);
    runFrame();

    const Transform* transform = world.GetComponent<Transform>(e);
    const auto position = transform->GetPosition();
    const auto rotation = transform->GetRotation().GetGLM();
    const GameEngine::Physics::Transform pose = pw.GetBodyTransform(body);
    EXPECT_EQ(pose.position.X, position.X) << "the stopped body is not on its pose";
    EXPECT_EQ(pose.position.Y, position.Y);
    EXPECT_EQ(pose.position.Z, position.Z);
    EXPECT_EQ(pose.rotation.GetGLM().w, rotation.w) << "the stopped body is not on its rotation";
    EXPECT_EQ(pose.rotation.GetGLM().x, rotation.x);
    EXPECT_EQ(pose.rotation.GetGLM().y, rotation.y);
    EXPECT_EQ(pose.rotation.GetGLM().z, rotation.z);
    const Vector3 linear = pw.GetLinearVelocity(body);
    const Vector3 angular = pw.GetAngularVelocity(body);
    EXPECT_EQ(linear.x, 0.0f) << "the stopped body kept a velocity";
    EXPECT_EQ(linear.y, 0.0f);
    EXPECT_EQ(linear.z, 0.0f);
    EXPECT_EQ(angular.x, 0.0f) << "the stopped body kept a spin";
    EXPECT_EQ(angular.y, 0.0f);
    EXPECT_EQ(angular.z, 0.0f);
    EXPECT_EQ(PhysicsWorldService::GetLastKinematicBodiesMoving(), 0u) << "the stopped body is still moving";

    GameEngine::ECS::ChangeGate gate{};
    gate.LastRunVersion = world.GetGlobalSystemVersion();
    runFrame();
    int stampedChunks = 0;
    auto stamped = world.Query<GameEngine::ECS::Read<WorldTransform>>();
    stamped.Changed<WorldTransform>(gate);
    stamped.Each([&](const WorldTransform&) { ++stampedChunks; });
    EXPECT_EQ(stampedChunks, 0) << "an idle frame stamped the resting kinematic body's WorldTransform";
    EXPECT_EQ(PhysicsWorldService::GetLastKinematicBodiesMoving(), 0u);
}

// The step keeps the kinematic bodies it moved on the last step frame. A new physics world reuses body
// handles, so that list is dropped when the world changes: a dynamic body in the new world that takes an
// old moving body's handle is not placed on the old body's target.
TEST(Physics, KinematicMovedListIsDroppedWhenThePhysicsWorldChanges)
{
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Physics::MotionType;
    using GameEngine::Physics::Vector3;
    using GameEngine::PhysicsECS::PhysicsWorldService;

    GameEngine::PhysicsECS::PhysicsStepSystem step;
    constexpr GameEngine::float32 kFrame = 1.0f / 60.0f;
    const Vector3 halfExtents(0.5f, 0.5f, 0.5f);
    GameEngine::Physics::BodyHandle oldBody;
    {
        ScopedPhysicsWorldService svc(SmallDeterministicSettings());
        auto& pw = PhysicsWorldService::Get();
        GameEngine::ECS::World world;
        const auto e = AddBoxBody(world, pw, MotionType::Kinematic, halfExtents, Vector3(0.0f, 0.0f, 0.0f));
        oldBody = world.GetComponent<PhysicsBody>(e)->body;
        step.Update(world, kFrame);
        for (int frame = 1; frame <= 3; ++frame)
        {
            SetTransformHeight(world, e, 5.0f * static_cast<GameEngine::float32>(frame));
            step.Update(world, kFrame);
        }
        ASSERT_EQ(PhysicsWorldService::GetLastKinematicBodiesMoving(), 1u);
    }

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();
    GameEngine::ECS::World world;
    const Vector3 start(0.0f, 50.0f, 0.0f);
    const auto e = AddBoxBody(world, pw, MotionType::Dynamic, halfExtents, start);
    const auto body = world.GetComponent<PhysicsBody>(e)->body;
    ASSERT_EQ(body.Value(), oldBody.Value()) << "the new world did not reuse the handle, so the test proves nothing";
    step.Update(world, kFrame);
    step.Update(world, kFrame);

    EXPECT_NEAR(pw.GetBodyTransform(body).position.Y, start.y, 0.1f) << "the old world's target moved a body in the new world";
}

// The lines that warn a script velocity on a kinematic body was ignored.
static std::ptrdiff_t CountKinematicVelocityWarnings(const std::vector<std::string>& lines)
{
    return std::count_if(lines.begin(), lines.end(), [](const std::string& line)
                         { return line.find("has a kinematic body, which follows its Transform") != std::string::npos; });
}

// A kinematic body follows its Transform, so the script velocity setters leave it alone and warn once with
// the fix. The body stays on its Transform.
TEST(Physics, ScriptVelocityOnAKinematicBodyIsIgnoredWithOneWarning)
{
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Physics::MotionType;
    using GameEngine::Physics::Vector3;
    using GameEngine::PhysicsECS::PhysicsWorldService;
    namespace Script = GameEngine::PhysicsECS::Script;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();
    GameEngine::ECS::World world;
    const Vector3 start(0.0f, 2.0f, 0.0f);
    const auto e = AddBoxBody(world, pw, MotionType::Kinematic, Vector3(0.5f, 0.5f, 0.5f), start);
    const auto body = world.GetComponent<PhysicsBody>(e)->body;
    ASSERT_TRUE(pw.IsBodyValid(body));

    GameEngine::PhysicsECS::PhysicsStepSystem step;
    GameEngine::PhysicsECS::PhysicsWritebackSystem writeback;
    constexpr GameEngine::float32 kFrame = 1.0f / 60.0f;
    const auto runFrame = [&]
    {
        step.Update(world, kFrame);
        writeback.Update(world, kFrame);
    };
    for (int frame = 0; frame < 5; ++frame)
        runFrame();

    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines);
        Script::SetLinearVelocity(world, e, Vector3(1.0f, 0.0f, 0.0f));
        Script::SetAngularVelocity(world, e, Vector3(0.0f, 2.0f, 0.0f));
        Script::SetLinearVelocity(world, e, Vector3(1.0f, 0.0f, 0.0f));
        Logger::Log::Flush();
    }
    for (int frame = 0; frame < 30; ++frame)
        runFrame();

    const GameEngine::Physics::Transform pose = pw.GetBodyTransform(body);
    EXPECT_EQ(pose.position.X, start.x) << "a script velocity moved the kinematic body off its Transform";
    EXPECT_EQ(pose.position.Y, start.y);
    EXPECT_EQ(pose.position.Z, start.z);
    EXPECT_EQ(pose.rotation.GetGLM().w, 1.0f) << "a script spin turned the kinematic body";
    EXPECT_EQ(CountKinematicVelocityWarnings(lines), 1) << "the warning is logged once per entity";
}

// The once-per-entity warning starts over in a new physics world, so a second play session warns again for an
// entity that reuses the same id.
TEST(Physics, ScriptVelocityWarningOnAKinematicBodyRepeatsInANewPhysicsWorld)
{
    using GameEngine::Physics::MotionType;
    using GameEngine::Physics::Vector3;
    using GameEngine::PhysicsECS::PhysicsWorldService;

    GameEngine::ECS::EntityHandle entities[2] = {};
    for (int session = 0; session < 2; ++session)
    {
        ScopedPhysicsWorldService svc(SmallDeterministicSettings());
        GameEngine::ECS::World world;
        const auto e = AddBoxBody(world, PhysicsWorldService::Get(), MotionType::Kinematic, Vector3(0.5f, 0.5f, 0.5f),
                                  Vector3(0.0f, 2.0f, 0.0f));
        entities[session] = e;
        std::vector<std::string> lines;
        {
            GameEngine::TestLog::ScopedEngineLogCapture capture(&lines);
            GameEngine::PhysicsECS::Script::SetLinearVelocity(world, e, Vector3(1.0f, 0.0f, 0.0f));
            GameEngine::PhysicsECS::Script::SetLinearVelocity(world, e, Vector3(1.0f, 0.0f, 0.0f));
            Logger::Log::Flush();
        }
        EXPECT_EQ(CountKinematicVelocityWarnings(lines), 1) << "physics world " << session;
    }
    ASSERT_EQ(entities[0], entities[1]) << "the entity handles differ, so the test proves nothing";
}

// A character move on an entity with no CharacterController is refused with one warning that names the fix: a second
// call in the same physics world logs nothing more, and a call outside play mode logs nothing.
TEST(Physics, ACharacterMoveOnAnEntityWithNoControllerWarnsOnceWithTheFix)
{
    namespace Script = GameEngine::PhysicsECS::Script;
    constexpr const char* kWarning = "has no CharacterController. Add a CharacterController";

    GameEngine::ECS::World world;
    const auto entity = world.CreateEntity();
    world.AddComponentImmediate(entity, GameEngine::Components::Transform{});
    const GameEngine::Mathematics::WorldPosition place{1.0, 2.0, 3.0};

    std::vector<std::string> inPlay;
    {
        ScopedPhysicsWorldService service(SmallDeterministicSettings());
        GameEngine::TestLog::ScopedEngineLogCapture capture(&inPlay);
        EXPECT_FALSE(Script::SetCharacterPosition(world, entity, place));
        EXPECT_FALSE(Script::SetCharacterPosition(world, entity, place));
        Logger::Log::Flush();
    }
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(inPlay, kWarning), 1u) << "one warning per entity and physics world";

    std::vector<std::string> outsidePlay;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&outsidePlay);
        EXPECT_FALSE(Script::SetCharacterPosition(world, entity, place));
        Logger::Log::Flush();
    }
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(outsidePlay, kWarning), 0u) << "a warning outside play mode";
}

// ---- Heightfield collider version gate (terrain live-edit propagation) ----
// A mid-sim terrain edit bumps the provider's data version; PhysicsInitSystem
// must rebuild the collider from fresh samples. Regression test for the gate
// advancing lastBuiltVersion without a rebuild (samples gathered once,
// discarded, never retried — edits never reached a live collider).

namespace
{
std::vector<GameEngine::float32> s_HeightFieldTestSamples;
GameEngine::uint32 s_HeightFieldTestSampleCount = 0;
GameEngine::uint64 s_HeightFieldTestVersion = 0;

// Dirty region reported to consumers whose cursor is behind the current
// version (mirrors TerrainService's DirtyRegionLog-backed provider).
bool s_HeightFieldTestHasRegion = false;
// The changed samples: X and Width on the x axis, Y and Height on the z axis.
GameEngine::Mathematics::RectInt s_HeightFieldTestRegion;

GameEngine::PhysicsECS::HeightFieldData HeightFieldTestProvider(GameEngine::uint32 /*handle*/,
                                                                GameEngine::uint32 /*generation*/,
                                                                GameEngine::uint64 sinceVersion)
{
    GameEngine::PhysicsECS::HeightFieldData data;
    data.samples = s_HeightFieldTestSamples.data();
    data.sampleCount = s_HeightFieldTestSampleCount;
    data.version = s_HeightFieldTestVersion;
    if (s_HeightFieldTestHasRegion && sinceVersion < s_HeightFieldTestVersion)
    {
        data.hasRegion = true;
        data.regionMinX = s_HeightFieldTestRegion.X;
        data.regionMinZ = s_HeightFieldTestRegion.Y;
        data.regionMaxX = s_HeightFieldTestRegion.Right();
        data.regionMaxZ = s_HeightFieldTestRegion.Bottom();
    }
    return data;
}

// Unregisters the provider even when an ASSERT bails out of the test body —
// a dangling provider would point at this file's statics from later tests.
struct ScopedHeightFieldProvider
{
    explicit ScopedHeightFieldProvider(GameEngine::PhysicsECS::HeightFieldDataProvider provider)
    {
        s_HeightFieldTestHasRegion = false;
        GameEngine::PhysicsECS::SetHeightFieldDataProvider(provider);
    }
    ~ScopedHeightFieldProvider()
    {
        GameEngine::PhysicsECS::SetHeightFieldDataProvider(nullptr);
    }
};

// Terrain entity with a heightfield collider sourced from the test provider.
GameEngine::ECS::EntityHandle CreateHeightFieldTerrainEntity(GameEngine::ECS::World& world,
                                                             GameEngine::float32 sizeX,
                                                             GameEngine::float32 sizeZ)
{
    using namespace GameEngine;
    auto e = world.CreateEntity();
    world.AddComponentImmediate<Components::Transform>(e, Components::Transform{});
    world.AddComponentImmediate<Components::WorldTransform>(e, Components::WorldTransform{});
    Components::PhysicsCollider collider{};
    collider.layer = Physics::Layers::Static;
    world.AddComponentImmediate<Components::PhysicsCollider>(e, collider);
    Components::HeightFieldColliderShape hf{};
    hf.sizeX = sizeX;
    hf.sizeZ = sizeZ;
    hf.heightScale = 1.0f;
    world.AddComponentImmediate<Components::HeightFieldColliderShape>(e, hf);
    Components::PhysicsBody body{};
    body.motionType = Physics::MotionType::Static;
    world.AddComponentImmediate<Components::PhysicsBody>(e, body);
    return e;
}

// Gives the test provider an n x n grid at version 1 that rises from 10 m at x = 0 to 40 m at x = n - 1.
void AssignTestGradient(GameEngine::uint32 sampleCount)
{
    s_HeightFieldTestSamples.resize(static_cast<size_t>(sampleCount) * sampleCount);
    for (GameEngine::uint32 z = 0; z < sampleCount; ++z)
        for (GameEngine::uint32 x = 0; x < sampleCount; ++x)
            s_HeightFieldTestSamples[static_cast<size_t>(z) * sampleCount + x] =
                10.0f + 30.0f * static_cast<GameEngine::float32>(x) / static_cast<GameEngine::float32>(sampleCount - 1);
    s_HeightFieldTestSampleCount = sampleCount;
    s_HeightFieldTestVersion = 1;
}

// Sets the samples [first, end) on both axes of the test provider's grid to `height` as one edit: the
// version moves, and the provider reports that square as the changed region.
void SetTestRegionHeight(GameEngine::float32 height, GameEngine::int32 first, GameEngine::int32 end)
{
    const auto rowLength = static_cast<size_t>(s_HeightFieldTestSampleCount);
    for (GameEngine::int32 z = first; z < end; ++z)
        for (GameEngine::int32 x = first; x < end; ++x)
            s_HeightFieldTestSamples[static_cast<size_t>(z) * rowLength + static_cast<size_t>(x)] = height;
    ++s_HeightFieldTestVersion;
    s_HeightFieldTestHasRegion = true;
    s_HeightFieldTestRegion = GameEngine::Mathematics::RectInt{first, first, end - first, end - first};
}

// The height of the first physics surface under (x, z), cast down from 200 m; -1 when the ray hits nothing.
GameEngine::float32 SurfaceHeightAt(GameEngine::Physics::PhysicsWorld& pw, GameEngine::float32 x, GameEngine::float32 z)
{
    using namespace GameEngine::Physics;
    RayCastQuery q{};
    q.origin = {x, 200.0, z};
    q.direction = Vector3(0.0f, -1.0f, 0.0f);
    q.maxDistance = 500.0f;
    RayCastResult hit{};
    if (!pw.RayCast(q, hit))
        return -1.0f;
    return static_cast<GameEngine::float32>(hit.hitPoint.Y);
}

// A dynamic 1 m box asleep with its bottom at `bottomY` over (x, z).
GameEngine::Physics::BodyHandle CreateRestingBox(GameEngine::Physics::PhysicsWorld& pw, GameEngine::float32 x,
                                                 GameEngine::float32 bottomY, GameEngine::float32 z)
{
    using namespace GameEngine::Physics;
    BoxShapeDef boxDef{};
    boxDef.halfExtents = Vector3(0.5f, 0.5f, 0.5f);
    BodySettings boxSettings{};
    boxSettings.shape = pw.CreateShape(boxDef);
    boxSettings.motionType = MotionType::Dynamic;
    boxSettings.layer = Layers::Dynamic;
    boxSettings.mass = 1.0f;
    boxSettings.position = WorldPosition{x, bottomY + 0.5, z};
    boxSettings.startAwake = false;
    return pw.CreateBody(boxSettings);
}
} // namespace

TEST(Physics, HeightFieldColliderRebuildsOnProviderVersionBump)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::PhysicsCollider;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    constexpr uint32 kSampleCount = 8;
    constexpr float32 kInitialHeight = 10.0f;
    constexpr float32 kEditedHeight = 30.0f;
    constexpr float32 kDt = 1.0f / 60.0f;

    s_HeightFieldTestSamples.assign(kSampleCount * kSampleCount, kInitialHeight);
    s_HeightFieldTestSampleCount = kSampleCount;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);
    ECS::World world;
    auto e = CreateHeightFieldTerrainEntity(world, 100.0f, 100.0f);

    // The world has no job pool, so a rebuild builds and lands in the update that sees the version.
    PhysicsInitSystem init;

    // Initial build.
    init.Update(world, kDt);
    pw.OptimizeBroadphase();
    const auto* pb = world.GetComponent<PhysicsBody>(e);
    ASSERT_NE(pb, nullptr);
    ASSERT_TRUE(pb->initialized);
    const BodyHandle initialBody = pb->body;
    EXPECT_NEAR(SurfaceHeightAt(pw, 0.0f, 0.0f), kInitialHeight, 0.5f);

    // Steady state: step, then re-run init with an unchanged version.
    // The body must be left untouched (early-out, no rebuild).
    pw.Step(kDt, 1);
    init.Update(world, kDt);
    pb = world.GetComponent<PhysicsBody>(e);
    EXPECT_TRUE(pb->body == initialBody);

    // Mid-sim terrain edit: mutate provider samples, bump version.
    std::fill(s_HeightFieldTestSamples.begin(), s_HeightFieldTestSamples.end(), kEditedHeight);
    ++s_HeightFieldTestVersion;

    init.Update(world, kDt);
    pw.OptimizeBroadphase();
    pw.Step(kDt, 1);

    pb = world.GetComponent<PhysicsBody>(e);
    ASSERT_TRUE(pb->initialized);
    // The collider must observe a height that only exists post-edit.
    EXPECT_NEAR(SurfaceHeightAt(pw, 0.0f, 0.0f), kEditedHeight, 0.5f);

    // The version gate must be quiescent again after consuming the edit.
    const BodyHandle rebuiltBody = pb->body;
    init.Update(world, kDt);
    pb = world.GetComponent<PhysicsBody>(e);
    EXPECT_TRUE(pb->body == rebuiltBody);
}

// A new heightfield body builds its shape on the job pool, not in the update that finds it: a
// 1025^2 tile collider is about 28 ms, too long for the frame thread at each terrain tile
// arrival (#3409). The body is created on a later update from that build. The pool's only
// worker is held busy until the first update returns, so the build cannot land inside it.
TEST(Physics, NewHeightFieldBodyBuildsItsShapeOnTheJobPool)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    constexpr uint32 kSampleCount = 8;
    constexpr float32 kHeight = 12.0f;
    s_HeightFieldTestSamples.assign(kSampleCount * kSampleCount, kHeight);
    s_HeightFieldTestSampleCount = kSampleCount;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);

    // Declared before the pool: the job can still be inside set_value() after the wait returns.
    std::promise<void> busy;
    JobSystem::WorkStealingThreadPool pool(1);
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    pool.Submit([released, &busy]() {
        busy.set_value();
        released.wait();
    });
    busy.get_future().wait();

    ECS::World world;
    world.SetJobSystem(&pool);
    auto e = CreateHeightFieldTerrainEntity(world, 100.0f, 100.0f);
    PhysicsInitSystem init;
    init.Update(world, 1.0f / 60.0f);
    EXPECT_FALSE(world.GetComponent<PhysicsBody>(e)->initialized)
        << "the update that found the collider built its shape on the frame thread";

    release.set_value();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!world.GetComponent<PhysicsBody>(e)->initialized && std::chrono::steady_clock::now() < deadline)
    {
        init.Update(world, 1.0f / 60.0f);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(e)->initialized) << "the pool's build never became a body";

    pw.OptimizeBroadphase();
    RayCastQuery q{};
    q.origin = {0.0, 100.0, 0.0};
    q.direction = Vector3(0.0f, -1.0f, 0.0f);
    q.maxDistance = 500.0f;
    RayCastResult hit{};
    ASSERT_TRUE(pw.RayCast(q, hit));
    EXPECT_NEAR(hit.hitPoint.Y, kHeight, 0.5f);
}

namespace
{
// Two heightfield sources at the same version: source 1 is flat at 12 m, source 2 at 30 m.
GameEngine::PhysicsECS::HeightFieldData TwoSourceHeightFieldProvider(GameEngine::uint32 handle,
                                                                     GameEngine::uint32 /*generation*/,
                                                                     GameEngine::uint64 /*sinceVersion*/)
{
    static std::vector<GameEngine::float32> s_Low(8u * 8u, 12.0f);
    static std::vector<GameEngine::float32> s_High(8u * 8u, 30.0f);
    GameEngine::PhysicsECS::HeightFieldData data;
    data.samples = handle == 2u ? s_High.data() : s_Low.data();
    data.sampleCount = 8u;
    data.version = 1u;
    return data;
}
} // namespace

// A collider pointed at other heightfield data while its first shape still builds on the pool gets
// a body from the new data: the build started for the old data is dropped, even when both report
// the same version.
TEST(Physics, APendingHeightFieldBuildRestartsWhenItsColliderChangesData)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();
    ScopedHeightFieldProvider providerGuard(&TwoSourceHeightFieldProvider);

    // Declared before the pool: the job can still be inside set_value() after the wait returns.
    std::promise<void> busy;
    JobSystem::WorkStealingThreadPool pool(1);
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    pool.Submit([released, &busy]() {
        busy.set_value();
        released.wait();
    });
    busy.get_future().wait();

    ECS::World world;
    world.SetJobSystem(&pool);
    auto e = CreateHeightFieldTerrainEntity(world, 100.0f, 100.0f);
    world.GetComponentForWrite<HeightFieldColliderShape>(e)->dataHandle = 1u;
    PhysicsInitSystem init;
    init.Update(world, 1.0f / 60.0f);
    ASSERT_FALSE(world.GetComponent<PhysicsBody>(e)->initialized) << "the first build did not wait on the pool";

    world.GetComponentForWrite<HeightFieldColliderShape>(e)->dataHandle = 2u;
    init.Update(world, 1.0f / 60.0f);
    release.set_value();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!world.GetComponent<PhysicsBody>(e)->initialized && std::chrono::steady_clock::now() < deadline)
    {
        init.Update(world, 1.0f / 60.0f);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(e)->initialized) << "no build became a body";

    pw.OptimizeBroadphase();
    RayCastQuery q{};
    q.origin = {0.0, 100.0, 0.0};
    q.direction = Vector3(0.0f, -1.0f, 0.0f);
    q.maxDistance = 500.0f;
    RayCastResult hit{};
    ASSERT_TRUE(pw.RayCast(q, hit));
    EXPECT_NEAR(hit.hitPoint.Y, 30.0f, 0.5f) << "the body was built from the data the collider left";
}

// A world hands out a heightfield builder a job can call without a check, even a moved-from world,
// which has no backend: its builder fails every build (returns null) instead of being null itself.
TEST(Physics, AWorldWithoutABackendHandsOutABuilderThatFailsEveryBuild)
{
    using namespace GameEngine::Physics;
    PhysicsWorld source({}, nullptr);
    const PhysicsWorld moved(std::move(source));
    const HeightFieldShapeBuilder builder = source.GetHeightFieldShapeBuilder(); // NOLINT(bugprone-use-after-move)
    ASSERT_NE(builder, nullptr) << "a moved-from world handed out a null builder";
    HeightFieldShapeDef def;
    def.SampleCount = 2;
    def.Samples = {0.0f, 0.0f, 0.0f, 0.0f};
    EXPECT_EQ(builder(def), nullptr);
    EXPECT_NE(moved.GetHeightFieldShapeBuilder(), nullptr);
}

// One engine frame for the body switch: the lifecycle windows swap (which is where
// GetDisabled<PhysicsBody> is built), then the init system runs.
static void RunPhysicsInitFrame(GameEngine::ECS::World& world, GameEngine::PhysicsECS::PhysicsInitSystem& init)
{
    world.SwapLifecycleEvents();
    init.Update(world, 1.0f / 60.0f);
}

// A body switched off — its own tag or its whole entity — gives its backend body back on the next
// frame (GetDisabled<PhysicsBody>) and keeps its authoring data; switched back on, it is built again
// like any new body.
TEST(Physics, SwitchedOffBodyReleasesItsBackendBodyAndIsRebuiltWhenBackOn)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::PhysicsCollider;
    using GameEngine::Components::SphereColliderShape;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    ECS::World world;
    RegisterPhysicsWorldHooks(world);
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, Transform{});
    world.AddComponentImmediate(e, WorldTransform{});
    PhysicsBody authored{};
    authored.mass = 3.0f;
    world.AddComponentImmediate(e, authored);
    world.AddComponentImmediate(e, PhysicsCollider{});
    world.AddComponentImmediate(e, SphereColliderShape{});

    PhysicsInitSystem init;
    RunPhysicsInitFrame(world, init);
    const Physics::BodyHandle built = world.GetComponent<PhysicsBody>(e)->body;
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(e)->initialized);
    ASSERT_TRUE(pw.IsBodyValid(built));

    ECS::Entity(&world, e).SetEnabled<PhysicsBody>(false);
    RunPhysicsInitFrame(world, init);
    EXPECT_FALSE(world.GetComponent<PhysicsBody>(e)->initialized);
    EXPECT_FALSE(pw.IsBodyValid(built)) << "a switched-off body must leave the simulation";
    EXPECT_FLOAT_EQ(world.GetComponent<PhysicsBody>(e)->mass, 3.0f) << "switching off keeps the data";

    ECS::Entity(&world, e).SetEnabled<PhysicsBody>(true);
    RunPhysicsInitFrame(world, init);
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(e)->initialized);
    const Physics::BodyHandle rebuilt = world.GetComponent<PhysicsBody>(e)->body;
    EXPECT_TRUE(pw.IsBodyValid(rebuilt));

    world.SetEntityEnabledImmediate(e, false);
    RunPhysicsInitFrame(world, init);
    EXPECT_FALSE(world.GetComponent<PhysicsBody>(e)->initialized);
    EXPECT_FALSE(pw.IsBodyValid(rebuilt)) << "an inactive entity's body must leave the simulation";
}

// PhysicsInit tags a body it builds as kinematic with KinematicBody, and takes the tag off when it rebuilds
// the body with another motion type.
TEST(Physics, PhysicsInitTagsAKinematicBodyAndUntagsItWhenItsMotionTypeChanges)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::KinematicBody;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::PhysicsCollider;
    using GameEngine::Components::SphereColliderShape;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ECS::World world;
    RegisterPhysicsWorldHooks(world);
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, Transform{});
    world.AddComponentImmediate(e, WorldTransform{});
    PhysicsBody authored{};
    authored.motionType = Physics::MotionType::Kinematic;
    world.AddComponentImmediate(e, authored);
    world.AddComponentImmediate(e, PhysicsCollider{});
    world.AddComponentImmediate(e, SphereColliderShape{});

    PhysicsInitSystem init;
    RunPhysicsInitFrame(world, init);
    world.ProcessCommands();
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(e)->initialized);
    EXPECT_TRUE(world.HasComponent<KinematicBody>(e)) << "a kinematic body was built without the tag";

    auto* body = world.GetComponentForWrite<PhysicsBody>(e);
    body->motionType = Physics::MotionType::Dynamic;
    body->initialized = false;
    RunPhysicsInitFrame(world, init);
    world.ProcessCommands();
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(e)->initialized);
    EXPECT_FALSE(world.HasComponent<KinematicBody>(e)) << "a dynamic body kept the kinematic tag";
}

// An inspector or debug-server edit asks for a rebuild by clearing initialized and leaves the old
// body alive until the rebuild destroys it. Switched off in that window, the body is still given
// back: the release keys on the backend objects the component holds, not on initialized.
TEST(Physics, BodySwitchedOffWhileAwaitingARebuildIsReleased)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::PhysicsCollider;
    using GameEngine::Components::SphereColliderShape;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    ECS::World world;
    RegisterPhysicsWorldHooks(world);
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, Transform{});
    world.AddComponentImmediate(e, WorldTransform{});
    world.AddComponentImmediate(e, PhysicsBody{});
    world.AddComponentImmediate(e, PhysicsCollider{});
    world.AddComponentImmediate(e, SphereColliderShape{});

    PhysicsInitSystem init;
    RunPhysicsInitFrame(world, init);
    const Physics::BodyHandle built = world.GetComponent<PhysicsBody>(e)->body;
    ASSERT_TRUE(pw.IsBodyValid(built));

    world.GetComponentForWrite<PhysicsBody>(e)->initialized = false;
    ECS::Entity(&world, e).SetEnabled<PhysicsBody>(false);
    RunPhysicsInitFrame(world, init);
    EXPECT_FALSE(pw.IsBodyValid(built)) << "the body awaiting its rebuild must leave the simulation";
    EXPECT_FALSE(world.GetComponent<PhysicsBody>(e)->body.IsValid());
}

// Switched off while the init system was paused, the transition's window is gone; the swap
// generation gap makes the next run sweep every body that is off.
// It also marks no other body as changed.
TEST(Physics, BodySwitchedOffDuringAPauseIsReleasedOnResume)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::PhysicsCollider;
    using GameEngine::Components::SphereColliderShape;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    ECS::World world;
    RegisterPhysicsWorldHooks(world);
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, Transform{});
    world.AddComponentImmediate(e, WorldTransform{});
    world.AddComponentImmediate(e, PhysicsBody{});
    world.AddComponentImmediate(e, PhysicsCollider{});
    world.AddComponentImmediate(e, SphereColliderShape{});
    const ECS::EntityHandle other = world.CreateEntity();
    world.AddComponentImmediate(other, Transform{});
    world.AddComponentImmediate(other, PhysicsBody{});
    world.AddComponentImmediate(other, PhysicsCollider{});
    world.AddComponentImmediate(other, SphereColliderShape{});

    PhysicsInitSystem init;
    RunPhysicsInitFrame(world, init);
    const Physics::BodyHandle built = world.GetComponent<PhysicsBody>(e)->body;
    ASSERT_TRUE(pw.IsBodyValid(built));

    ECS::Entity(&world, e).SetEnabled<PhysicsBody>(false);
    world.SwapLifecycleEvents();
    world.SwapLifecycleEvents();
    ASSERT_TRUE(world.GetDisabled<PhysicsBody>().empty()) << "the transition's window is gone";

    const uint64 otherVersion = world.GetEntityColumnVersion(other, ECS::GetComponentTypeId<PhysicsBody>());
    init.Update(world, 1.0f / 60.0f);
    EXPECT_FALSE(pw.IsBodyValid(built));
    EXPECT_TRUE(world.GetComponent<PhysicsBody>(other)->initialized);
    EXPECT_EQ(world.GetEntityColumnVersion(other, ECS::GetComponentTypeId<PhysicsBody>()), otherVersion)
        << "the release marked a body that it did not release";
}

// The x offset of the 300 km tests.
static constexpr double kFarMeters = 300032.0;

// A body 300 km out is built at its entity's exact world position, so a ray cast there hits its collider.
TEST(Physics, BodyFarFromTheOriginIsBuiltAtItsExactWorldPosition)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::BoxColliderShape;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::PhysicsCollider;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    ECS::World world;
    RegisterPhysicsWorldHooks(world);
    const ECS::EntityHandle e = world.CreateEntity();
    const Transform pose = Transform::FromTRS(Mathematics::WorldPosition{kFarMeters + 1.25, 0.0, -1026.0},
                                              Mathematics::Quaternion::Identity(),
                                              Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    WorldTransform poseWorld{};
    poseWorld.Position = pose.Position;
    poseWorld.Basis = pose.Basis;
    world.AddComponentImmediate(e, pose);
    world.AddComponentImmediate(e, poseWorld);
    PhysicsBody authored{};
    authored.motionType = Physics::MotionType::Static;
    world.AddComponentImmediate(e, authored);
    world.AddComponentImmediate(e, PhysicsCollider{});
    world.AddComponentImmediate(e, BoxColliderShape{});

    PhysicsInitSystem init;
    RunPhysicsInitFrame(world, init);
    const PhysicsBody* built = world.GetComponent<PhysicsBody>(e);
    ASSERT_TRUE(built->initialized);

    // Straight down onto the top face of the half-meter box, at y = 0.5.
    Physics::RayCastQuery query{};
    query.origin = Physics::WorldPosition{kFarMeters + 1.25, 10.0, -1026.0};
    query.direction = Physics::Vector3(0.0f, -1.0f, 0.0f);
    query.maxDistance = 20.0f;
    Physics::RayCastResult hit{};
    ASSERT_TRUE(pw.RayCast(query, hit)) << "the ray at the entity's world position missed its body";
    EXPECT_EQ(hit.body.Value(), built->body.Value());
    EXPECT_EQ(hit.hitPoint.X, query.origin.X);
    EXPECT_NEAR(hit.hitPoint.Y, 0.5, 1.0e-4);
    EXPECT_EQ(hit.hitPoint.Z, query.origin.Z);
}

// The writeback writes the body position in double: 300 km out, a tenth of a millimeter is kept.
TEST(Physics, WritebackOfABodyFarFromTheOriginWritesTheExactPosition)
{
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::Transform;
    using GameEngine::PhysicsECS::PhysicsWorldService;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();
    GameEngine::ECS::World world;
    const auto e = AddStillBody(world, pw);

    constexpr double kFarX = kFarMeters + 100.0001;
    const GameEngine::Physics::BodyHandle body = world.GetComponent<PhysicsBody>(e)->body;
    GameEngine::Physics::Transform moved = pw.GetBodyTransform(body);
    moved.position.X = kFarX;
    pw.SetBodyTransform(body, moved);
    GameEngine::PhysicsECS::PhysicsWritebackSystem writeback;
    writeback.Update(world, 1.0f / 60.0f);

    EXPECT_EQ(world.GetComponent<Transform>(e)->Position.X, kFarX);
}

// A kinematic body follows the double position of its Transform: 300 km out, a tenth of a millimeter is kept.
TEST(Physics, KinematicBodyFarFromTheOriginFollowsTheExactPosition)
{
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;
    using GameEngine::PhysicsECS::PhysicsWorldService;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();
    GameEngine::ECS::World world;
    const auto e = AddStillBody(world, pw, GameEngine::Physics::MotionType::Kinematic);
    const GameEngine::Mathematics::WorldPosition target{kFarMeters + 4.0001, 2.0, 7.0};
    world.GetComponentForWrite<Transform>(e)->Position = target;
    world.GetComponentForWrite<WorldTransform>(e)->Position = target;

    GameEngine::PhysicsECS::PhysicsStepSystem step;
    for (int frame = 0; frame < 3; ++frame)
        step.Update(world, 1.0f / 60.0f);

    EXPECT_EQ(pw.GetBodyTransform(world.GetComponent<PhysicsBody>(e)->body).position.X, target.X);
}

// Frames the init-system tests run before they look at a body: enough for every body to build.
static constexpr int kInitSettleFrames = 3;
// Frames an init-system allocation test measures once every body has settled.
static constexpr int kInitMeasuredFrames = 20;

// A body with a collider and no shape yet; the caller adds the shape.
static GameEngine::ECS::EntityHandle CreateBodyWithCollider(GameEngine::ECS::World& world,
                                                            GameEngine::Physics::MotionType motionType)
{
    const GameEngine::ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, GameEngine::Components::Transform{});
    world.AddComponentImmediate(e, GameEngine::Components::WorldTransform{});
    GameEngine::Components::PhysicsBody body{};
    body.motionType = motionType;
    world.AddComponentImmediate(e, body);
    world.AddComponentImmediate(e, GameEngine::Components::PhysicsCollider{});
    return e;
}

// Allocations the init system makes over kInitMeasuredFrames frames on this thread.
static std::uint64_t CountInitFrameAllocations(GameEngine::ECS::World& world,
                                               GameEngine::PhysicsECS::PhysicsInitSystem& init)
{
    const GameEngine::Memory::AllocationCountScope probe(GameEngine::Memory::CountWindow::ThisThread);
    for (int frame = 0; frame < kInitMeasuredFrames; ++frame)
        init.Update(world, 1.0f / 60.0f);
    return probe.Count();
}

// One body per collider gather: a body that already exists gives the init system nothing to
// build, so its frame allocates nothing; a body added later is still built on its first frame.
TEST(Physics, InitSystemSteadyStateAllocatesNothingAndStillBuildsNewBodies)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::BoxColliderShape;
    using GameEngine::Components::CapsuleColliderShape;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::PlaneColliderShape;
    using GameEngine::Components::SphereColliderShape;

    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedHeightFieldProvider noTerrain(nullptr);
    auto& pw = PhysicsWorldService::Get();

    ECS::World world;
    RegisterPhysicsWorldHooks(world);
    std::vector<ECS::EntityHandle> bodies;
    bodies.push_back(CreateBodyWithCollider(world, Physics::MotionType::Dynamic));
    world.AddComponentImmediate(bodies.back(), SphereColliderShape{});
    bodies.push_back(CreateBodyWithCollider(world, Physics::MotionType::Dynamic));
    world.AddComponentImmediate(bodies.back(), BoxColliderShape{});
    bodies.push_back(CreateBodyWithCollider(world, Physics::MotionType::Dynamic));
    world.AddComponentImmediate(bodies.back(), CapsuleColliderShape{});
    bodies.push_back(CreateBodyWithCollider(world, Physics::MotionType::Static));
    world.AddComponentImmediate(bodies.back(), PlaneColliderShape{});

    PhysicsInitSystem init;
    for (int frame = 0; frame < kInitSettleFrames; ++frame)
        RunPhysicsInitFrame(world, init);
    for (const ECS::EntityHandle e : bodies)
        ASSERT_TRUE(world.GetComponent<PhysicsBody>(e)->initialized);

    const std::uint64_t allocations = CountInitFrameAllocations(world, init);
    Logger::Log::Info("[Alloc] PhysicsInitSystem steady state, {} bodies, {} frames: {} allocations", bodies.size(),
                      kInitMeasuredFrames, allocations);
    EXPECT_EQ(allocations, 0u) << "every body is built, so a frame has nothing to gather";

    const ECS::EntityHandle added = CreateBodyWithCollider(world, Physics::MotionType::Dynamic);
    world.AddComponentImmediate(added, SphereColliderShape{});
    std::uint64_t buildAllocations = 0;
    {
        const Memory::AllocationCountScope probe(Memory::CountWindow::ThisThread);
        RunPhysicsInitFrame(world, init);
        buildAllocations = probe.Count();
    }
    EXPECT_GT(buildAllocations, 0u) << "the probe must see the frame that builds a body";
    EXPECT_TRUE(world.GetComponent<PhysicsBody>(added)->initialized);
    EXPECT_TRUE(pw.IsBodyValid(world.GetComponent<PhysicsBody>(added)->body));
}

// A body that still says it is built but whose backend body is gone is built again on the
// next frame, even when every other body is built and the frame would otherwise do nothing.
TEST(Physics, InitSystemRebuildsABuiltBodyWhoseBackendBodyIsGone)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::SphereColliderShape;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedHeightFieldProvider noTerrain(nullptr);
    auto& pw = PhysicsWorldService::Get();

    ECS::World world;
    RegisterPhysicsWorldHooks(world);
    const ECS::EntityHandle a = CreateBodyWithCollider(world, Physics::MotionType::Dynamic);
    world.AddComponentImmediate(a, SphereColliderShape{});
    const ECS::EntityHandle b = CreateBodyWithCollider(world, Physics::MotionType::Dynamic);
    world.AddComponentImmediate(b, SphereColliderShape{});

    PhysicsInitSystem init;
    for (int frame = 0; frame < kInitSettleFrames; ++frame)
        RunPhysicsInitFrame(world, init);
    const Physics::BodyHandle dead = world.GetComponent<PhysicsBody>(a)->body;
    ASSERT_TRUE(pw.IsBodyValid(dead));
    pw.DestroyBody(dead);
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(a)->initialized);

    RunPhysicsInitFrame(world, init);
    EXPECT_TRUE(pw.IsBodyValid(world.GetComponent<PhysicsBody>(a)->body));
    EXPECT_EQ(pw.GetBodyCount(), 2u);
}

// ---- The step and the writeback follow the bodies that move -------------------------------------------

// A box body at `position` built by PhysicsInitSystem: a static or dynamic body with a 0.5 m box collider.
static GameEngine::ECS::EntityHandle CreateBoxBodyAt(GameEngine::ECS::World& world,
                                                     GameEngine::Physics::MotionType motionType,
                                                     const GameEngine::Mathematics::WorldPosition& position,
                                                     bool startAwake)
{
    const GameEngine::ECS::EntityHandle e = CreateBodyWithCollider(world, motionType);
    world.GetComponentForWrite<GameEngine::Components::Transform>(e)->Position = position;
    world.GetComponentForWrite<GameEngine::Components::WorldTransform>(e)->Position = position;
    world.GetComponentForWrite<GameEngine::Components::PhysicsBody>(e)->startAwake = startAwake;
    world.AddComponentImmediate(e, GameEngine::Components::BoxColliderShape{});
    return e;
}

// The count of bodies awake in `physics`.
static std::size_t AwakeBodyCount(GameEngine::Physics::PhysicsWorld& physics)
{
    std::vector<GameEngine::Physics::BodyPose> moving;
    return physics.GetMovingBodyPoses(moving, GameEngine::Physics::MovedBodyRecord::Keep);
}

// One engine frame of the physics systems: the init system, the clock's steps, then the writeback.
static void RunBuiltPhysicsFrame(GameEngine::ECS::World& world, GameEngine::PhysicsECS::PhysicsInitSystem& init,
                                 GameEngine::PhysicsECS::PhysicsStepSystem& step,
                                 GameEngine::PhysicsECS::PhysicsWritebackSystem& writeback,
                                 GameEngine::float32 frameDelta)
{
    RunPhysicsInitFrame(world, init);
    RunPhysicsFrame(world, step, writeback, frameDelta);
}

// The write grants of the three columns the physics systems write, for each entity.
static std::vector<GameEngine::uint64> PhysicsColumnVersions(GameEngine::ECS::World& world,
                                                             const std::vector<GameEngine::ECS::EntityHandle>& entities)
{
    using namespace GameEngine;
    std::vector<uint64> versions;
    for (const ECS::EntityHandle e : entities)
    {
        versions.push_back(world.GetEntityColumnVersion(e, ECS::GetComponentTypeId<Components::Transform>()));
        versions.push_back(world.GetEntityColumnVersion(e, ECS::GetComponentTypeId<Components::WorldTransform>()));
        versions.push_back(world.GetEntityColumnVersion(e, ECS::GetComponentTypeId<Components::PhysicsBody>()));
    }
    return versions;
}

// N static bodies, M dynamic bodies of which K are awake: before each step only the K awake bodies are read,
// and the writeback reads and writes only them.
TEST(Physics, TheStepAndTheWritebackReadOnlyTheAwakeBodies)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using Mathematics::WorldPosition;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedHeightFieldProvider noTerrain(nullptr);

    ECS::World world;
    RegisterPhysicsWorldHooks(world);
    constexpr int kStatic = 48;
    constexpr int kAsleep = 6;
    constexpr int kAwake = 3;
    for (int i = 0; i < kStatic; ++i)
        CreateBoxBodyAt(world, Physics::MotionType::Static, WorldPosition{4.0 * i, 0.0, 40.0}, true);
    for (int i = 0; i < kAsleep; ++i)
        CreateBoxBodyAt(world, Physics::MotionType::Dynamic, WorldPosition{4.0 * i, 10.0, 80.0}, false);
    // Nothing is under the awake bodies: they fall for the whole test and never sleep.
    for (int i = 0; i < kAwake; ++i)
        CreateBoxBodyAt(world, Physics::MotionType::Dynamic, WorldPosition{4.0 * i, 10.0, -80.0}, true);

    PhysicsInitSystem init;
    PhysicsStepSystem step;
    PhysicsWritebackSystem writeback;
    for (int frame = 0; frame < kInitSettleFrames; ++frame)
        RunBuiltPhysicsFrame(world, init, step, writeback, 1.0f / 30.0f);

    for (int frame = 0; frame < 8; ++frame)
    {
        RunBuiltPhysicsFrame(world, init, step, writeback, 1.0f / 30.0f);
        EXPECT_EQ(PhysicsWorldService::GetLastReadCounts().AwakeBodies, static_cast<uint32>(kAwake)) << "frame " << frame;
        EXPECT_EQ(PhysicsWorldService::GetLastReadCounts().StepPosesRead, static_cast<uint32>(kAwake))
            << "frame " << frame << ": the step read a body that cannot move";
        EXPECT_EQ(PhysicsWorldService::GetLastReadCounts().WritebackBodiesRead, static_cast<uint32>(kAwake))
            << "frame " << frame << ": the writeback read a body that cannot move";
        EXPECT_EQ(PhysicsWorldService::GetLastBodiesComposed(), static_cast<uint32>(kAwake)) << "frame " << frame;
    }
}

// Static bodies and sleeping dynamic bodies: after the first frames, no frame of the physics systems grants
// a write to the Transform, WorldTransform or PhysicsBody column of any of their chunks, so the Changed<>
// gates downstream (the transform hierarchy, the scene TLAS) stay closed, and no system reads a body.
static void ExpectNoChangeMarkAtRest(GameEngine::float32 frameDelta, int settleFrames, int frames)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using Mathematics::WorldPosition;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedHeightFieldProvider noTerrain(nullptr);

    ECS::World world;
    RegisterPhysicsWorldHooks(world);
    std::vector<ECS::EntityHandle> entities;
    for (int i = 0; i < 40; ++i)
        entities.push_back(CreateBoxBodyAt(world, Physics::MotionType::Static, WorldPosition{4.0 * i, 0.0, 0.0}, true));
    for (int i = 0; i < 8; ++i)
        entities.push_back(
            CreateBoxBodyAt(world, Physics::MotionType::Dynamic, WorldPosition{4.0 * i, 10.0, 30.0}, false));

    PhysicsInitSystem init;
    PhysicsStepSystem step;
    PhysicsWritebackSystem writeback;
    for (int frame = 0; frame < settleFrames; ++frame)
        RunBuiltPhysicsFrame(world, init, step, writeback, frameDelta);

    const std::vector<uint64> before = PhysicsColumnVersions(world, entities);
    uint32 bodiesRead = 0;
    uint32 bodiesChecked = 0;
    for (int frame = 0; frame < frames; ++frame)
    {
        RunBuiltPhysicsFrame(world, init, step, writeback, frameDelta);
        const PhysicsReadCounts reads = PhysicsWorldService::GetLastReadCounts();
        bodiesRead += reads.StepPosesRead + reads.WritebackBodiesRead;
        bodiesChecked += reads.InitBodiesChecked;
    }
    EXPECT_EQ(PhysicsColumnVersions(world, entities), before) << "a physics system marked a row at rest as changed";
    EXPECT_EQ(bodiesRead, 0u);
    EXPECT_EQ(bodiesChecked, 0u) << "a body was checked on a frame with nothing to build";
}

TEST(Physics, ASceneAtRestGetsNoChangeMarkFromThePhysicsSystems)
{
    ExpectNoChangeMarkAtRest(1.0f / 30.0f, kInitSettleFrames, 8);
}

// Above the step rate, two or three lifecycle swaps pass between two steps; a step reads no swap as a missed one.
TEST(Physics, ASceneAtRestAboveTheStepRateGetsNoChangeMarkFromThePhysicsSystems)
{
    ExpectNoChangeMarkAtRest(1.0f / 144.0f, 4 * kInitSettleFrames, 144);
}

// Moves the body of `entity` to x = `x` with SetBodyTransform, without waking it, as native game code can.
static void MoveBodyWithoutWaking(GameEngine::ECS::World& world, GameEngine::Physics::PhysicsWorld& physics,
                                  GameEngine::ECS::EntityHandle entity, int x)
{
    GameEngine::Physics::Transform pose{};
    pose.position = GameEngine::Mathematics::WorldPosition{static_cast<double>(x), 0.0, 80.0};
    physics.SetBodyTransform(world.GetComponent<GameEngine::Components::PhysicsBody>(entity)->body, pose,
                             GameEngine::Physics::ActivationMode::DontActivate);
}

// A warm frame of the physics systems with awake bodies and a body moved without waking allocates nothing on the
// stepping thread.
TEST(Physics, AWarmFrameOfThePhysicsSystemsAllocatesNothing)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using Mathematics::WorldPosition;

    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedHeightFieldProvider noTerrain(nullptr);

    ECS::World world;
    RegisterPhysicsWorldHooks(world);
    for (int i = 0; i < 16; ++i)
        CreateBoxBodyAt(world, Physics::MotionType::Static, WorldPosition{4.0 * i, 0.0, 40.0}, true);
    for (int i = 0; i < 4; ++i)
        CreateBoxBodyAt(world, Physics::MotionType::Dynamic, WorldPosition{4.0 * i, 10.0, -80.0}, true);
    // A static body that native code moves on every frame without waking it fills the record of moves.
    const ECS::EntityHandle moved = CreateBoxBodyAt(world, Physics::MotionType::Static, WorldPosition{0.0, 0.0, 80.0}, true);
    auto& pw = PhysicsWorldService::Get();

    PhysicsInitSystem init;
    PhysicsStepSystem step;
    PhysicsWritebackSystem writeback;
    for (int frame = 0; frame < kInitSettleFrames + 2; ++frame)
    {
        MoveBodyWithoutWaking(world, pw, moved, frame);
        RunBuiltPhysicsFrame(world, init, step, writeback, 1.0f / 30.0f);
    }

    std::uint64_t allocations = 0;
    {
        const Memory::AllocationCountScope probe(Memory::CountWindow::ThisThread);
        for (int frame = 0; frame < kInitMeasuredFrames; ++frame)
        {
            MoveBodyWithoutWaking(world, pw, moved, frame);
            RunBuiltPhysicsFrame(world, init, step, writeback, 1.0f / 30.0f);
        }
        allocations = probe.Count();
    }
    EXPECT_EQ(PhysicsWorldService::GetLastBodiesComposed(), 5u) << "the measured frames must move bodies";
    EXPECT_EQ(allocations, 0u);
}

// A static body and a sleeping dynamic body that SetBodyTransform moved once leave the record of moves at the next
// step: in the later frames no system reads them and no physics system marks their rows as changed.
TEST(Physics, ABodyMovedOnceLeavesTheRecordAtTheNextStep)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using Mathematics::WorldPosition;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedHeightFieldProvider noTerrain(nullptr);
    auto& pw = PhysicsWorldService::Get();

    ECS::World world;
    RegisterPhysicsWorldHooks(world);
    std::vector<ECS::EntityHandle> entities;
    entities.push_back(CreateBoxBodyAt(world, Physics::MotionType::Static, WorldPosition{0.0, 0.0, 80.0}, true));
    entities.push_back(CreateBoxBodyAt(world, Physics::MotionType::Dynamic, WorldPosition{8.0, 10.0, 80.0}, false));

    PhysicsInitSystem init;
    PhysicsStepSystem step;
    PhysicsWritebackSystem writeback;
    for (int frame = 0; frame < kInitSettleFrames; ++frame)
        RunBuiltPhysicsFrame(world, init, step, writeback, 1.0f / 30.0f);

    MoveBodyWithoutWaking(world, pw, entities[0], 3);
    MoveBodyWithoutWaking(world, pw, entities[1], 12);
    for (int frame = 0; frame < 3; ++frame)
        RunBuiltPhysicsFrame(world, init, step, writeback, 1.0f / 30.0f);
    EXPECT_EQ(world.GetComponent<Components::Transform>(entities[0])->GetPosition().X, 3.0);
    EXPECT_EQ(world.GetComponent<Components::Transform>(entities[1])->GetPosition().X, 12.0);

    const std::vector<uint64> before = PhysicsColumnVersions(world, entities);
    for (int frame = 0; frame < 8; ++frame)
        RunBuiltPhysicsFrame(world, init, step, writeback, 1.0f / 30.0f);
    EXPECT_EQ(PhysicsColumnVersions(world, entities), before)
        << "a moved body at rest is marked changed on every frame";
    EXPECT_EQ(PhysicsWorldService::GetLastReadCounts().StepPosesRead, 0u) << "the step still reads a moved body";
    EXPECT_EQ(PhysicsWorldService::GetLastReadCounts().WritebackBodiesRead, 0u)
        << "the writeback still reads a moved body";
    EXPECT_EQ(PhysicsWorldService::GetLastReadCounts().InitBodiesChecked, 0u)
        << "the init system still checks a moved body";
}

// The rule the step and the writeback had before they followed the awake bodies: the pose of every body is
// kept before each step, and every body is written after the frame's steps. The reference for the test below.
struct ReadEveryBodyReference
{
    explicit ReadEveryBodyReference(const GameEngine::Physics::PhysicsWorldSettings& settings)
        : Physics(settings, nullptr)
    {
    }

    void RunFrame(GameEngine::float32 frameDelta)
    {
        RunSteps(frameDelta);
        RunWriteback();
    }

    // The clock's steps of one frame of `frameDelta` seconds.
    void RunSteps(GameEngine::float32 frameDelta)
    {
        using namespace GameEngine;
        auto& clock = World.GetSimulationClock();
        clock.Advance(frameDelta);
        const auto fixedDelta = static_cast<float32>(clock.GetFixedDeltaSeconds());
        while (clock.BeginStep())
        {
            for (const ECS::EntityHandle e : Entities)
            {
                auto* body = World.GetComponentForWrite<Components::PhysicsBody>(e);
                body->prevPhysicsTransform = Physics.GetBodyTransform(body->body);
                body->hasPrevPhysicsTransform = true;
            }
            Physics.Step(fixedDelta, 1);
        }
    }

    // The writeback after the frame's steps.
    void RunWriteback()
    {
        using namespace GameEngine;
        const float32 alpha = World.GetSimulationClock().GetAlpha();
        for (const ECS::EntityHandle e : Entities)
        {
            auto* body = World.GetComponentForWrite<Components::PhysicsBody>(e);
            const Physics::Transform* interpolateFrom =
                (body->hasPrevPhysicsTransform && alpha < 1.0f) ? &body->prevPhysicsTransform : nullptr;
            PhysicsECS::WritePhysicsPose(World, e, Physics.GetBodyTransform(body->body), interpolateFrom, alpha,
                                         *World.GetComponentForWrite<Components::Transform>(e),
                                         *World.GetComponentForWrite<Components::WorldTransform>(e),
                                         body->WritebackRecord);
        }
    }

    GameEngine::ECS::World World;
    GameEngine::Physics::PhysicsWorld Physics;
    std::vector<GameEngine::ECS::EntityHandle> Entities;
};

// The body of one entity of the equality test, made the same way in both worlds.
struct EqualityBody
{
    GameEngine::Mathematics::WorldPosition Position;
    GameEngine::Physics::MotionType Motion = GameEngine::Physics::MotionType::Dynamic;
    GameEngine::Physics::Vector3 HalfExtents{0.5f, 0.5f, 0.5f};
    bool StartAwake = true;
};

// Creates the body in `physics` with the entity as its user data, and the entity's components in `world`.
static GameEngine::ECS::EntityHandle AddEqualityBody(GameEngine::ECS::World& world,
                                                     GameEngine::Physics::PhysicsWorld& physics,
                                                     const EqualityBody& made)
{
    using namespace GameEngine;
    const ECS::EntityHandle e = world.CreateEntity();
    Physics::BoxShapeDef box{};
    box.halfExtents = made.HalfExtents;
    Physics::BodySettings settings{};
    settings.shape = physics.CreateShape(box);
    settings.position = made.Position;
    settings.motionType = made.Motion;
    settings.layer = made.Motion == Physics::MotionType::Static ? Physics::Layers::Static : Physics::Layers::Dynamic;
    settings.startAwake = made.StartAwake;
    settings.userData = e.Bits();
    Components::PhysicsBody body{};
    body.motionType = made.Motion;
    body.shape = settings.shape;
    body.body = physics.CreateBody(settings);
    body.initialized = true;
    world.AddComponentImmediate(e, Components::Transform::FromTRS(made.Position, Mathematics::Quaternion::Identity(),
                                                                  Mathematics::Vector3(1.0f, 1.0f, 1.0f)));
    world.AddComponentImmediate(e, Components::WorldTransform{});
    world.AddComponentImmediate(e, body);
    return e;
}

// A contact event as the test compares it: the two entities and the state.
static std::string DescribeContact(const GameEngine::Physics::ContactEvent& contact)
{
    return std::to_string(contact.userDataA) + "/" + std::to_string(contact.userDataB) + "/" +
           std::to_string(static_cast<int>(contact.state));
}

// Over 600 fixed steps at frame lengths that give 0 to 3 steps a frame, the systems that read only the awake
// bodies give the same backend poses, the same Transform and WorldTransform bytes and Versions, and the same
// contact events as the rule that reads every body. The scene has a body that a contact wakes inside a step,
// and bodies that go to sleep.
TEST(Physics, TheStepAndTheWritebackGiveTheSameResultAsReadingEveryBody)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using Mathematics::WorldPosition;

    const Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    ScopedPhysicsWorldService svc(settings);
    auto& pw = PhysicsWorldService::Get();
    ReadEveryBodyReference reference(settings);
    ECS::World world;

    std::vector<EqualityBody> made;
    made.push_back({WorldPosition{0.0, -0.5, 0.0}, Physics::MotionType::Static, {20.0f, 0.5f, 20.0f}, true});
    // A sleeper on the ground that the first falling box lands on and wakes.
    made.push_back({WorldPosition{0.0, 0.5, 0.0}, Physics::MotionType::Dynamic, {0.5f, 0.5f, 0.5f}, false});
    made.push_back({WorldPosition{0.2, 4.0, 0.1}, Physics::MotionType::Dynamic, {0.5f, 0.5f, 0.5f}, true});
    for (int i = 0; i < 4; ++i)
        made.push_back({WorldPosition{3.0 + 0.1 * i, 1.0 + 1.5 * i, -2.0}, Physics::MotionType::Dynamic,
                        {0.5f, 0.5f, 0.5f}, true});
    for (int i = 0; i < 6; ++i)
        made.push_back({WorldPosition{-6.0 + 2.0 * i, 0.5, 8.0}, Physics::MotionType::Static, {0.5f, 0.5f, 0.5f}, true});

    std::vector<ECS::EntityHandle> entities;
    for (const EqualityBody& body : made)
    {
        entities.push_back(AddEqualityBody(world, pw, body));
        reference.Entities.push_back(AddEqualityBody(reference.World, reference.Physics, body));
        ASSERT_EQ(entities.back(), reference.Entities.back()) << "both worlds must give the same user data";
    }

    std::vector<std::string> contacts;
    std::vector<std::string> referenceContacts;
    pw.AddContactListener([&contacts](const Physics::ContactEvent& c) { contacts.push_back(DescribeContact(c)); });
    reference.Physics.AddContactListener(
        [&referenceContacts](const Physics::ContactEvent& c) { referenceContacts.push_back(DescribeContact(c)); });

    PhysicsStepSystem step;
    PhysicsWritebackSystem writeback;
    const float32 frameDeltas[] = {1.0f / 30.0f, 1.0f / 144.0f, 1.0f / 45.0f, 1.0f / 20.0f, 1.0f / 60.0f, 1.0f / 90.0f};
    std::size_t frame = 0;
    bool sleeperWoke = false;
    while (world.GetSimulationClock().GetTick() < 600u)
    {
        const float32 frameDelta = frameDeltas[frame % std::size(frameDeltas)];
        RunPhysicsFrame(world, step, writeback, frameDelta);
        reference.RunFrame(frameDelta);
        ++frame;
        ASSERT_EQ(world.GetSimulationClock().GetTick(), reference.World.GetSimulationClock().GetTick());
        for (std::size_t i = 0; i < entities.size(); ++i)
        {
            const auto* body = world.GetComponent<Components::PhysicsBody>(entities[i]);
            const auto* referenceBody = reference.World.GetComponent<Components::PhysicsBody>(reference.Entities[i]);
            const Physics::Transform pose = pw.GetBodyTransform(body->body);
            const Physics::Transform referencePose = reference.Physics.GetBodyTransform(referenceBody->body);
            ASSERT_EQ(std::memcmp(&pose.position, &referencePose.position, sizeof(pose.position)), 0)
                << "frame " << frame << " body " << i;
            ASSERT_EQ(std::memcmp(&pose.rotation, &referencePose.rotation, sizeof(pose.rotation)), 0)
                << "frame " << frame << " body " << i;
            ASSERT_EQ(std::memcmp(world.GetComponent<Components::Transform>(entities[i]),
                                  reference.World.GetComponent<Components::Transform>(reference.Entities[i]),
                                  Components::kTransformPoseBytes),
                      0)
                << "frame " << frame << " body " << i << ": Transform";
            const auto* worldTransform = world.GetComponent<Components::WorldTransform>(entities[i]);
            const auto* referenceWorldTransform =
                reference.World.GetComponent<Components::WorldTransform>(reference.Entities[i]);
            ASSERT_EQ(std::memcmp(worldTransform, referenceWorldTransform, Components::kTransformPoseBytes), 0)
                << "frame " << frame << " body " << i << ": WorldTransform";
            ASSERT_EQ(worldTransform->Version, referenceWorldTransform->Version)
                << "frame " << frame << " body " << i << ": WorldTransform writes";
        }
        sleeperWoke = sleeperWoke || pw.GetBodyTransform(world.GetComponent<Components::PhysicsBody>(entities[1])->body)
                                             .position.Y != made[1].Position.Y;
    }
    EXPECT_EQ(contacts, referenceContacts);
    EXPECT_FALSE(contacts.empty());
    EXPECT_TRUE(sleeperWoke) << "the falling box must wake the sleeper inside a step";
    EXPECT_LT(AwakeBodyCount(pw), made.size() - 7u) << "some dynamic bodies must have gone to sleep";
}

// The Transform and WorldTransform bytes and the WorldTransform Version of each entity equal those of the
// read-every-body reference. `label` names the moment in a failure.
static void ExpectSamePosesAsReference(GameEngine::ECS::World& world,
                                       const std::vector<GameEngine::ECS::EntityHandle>& entities,
                                       ReadEveryBodyReference& reference, const std::string& label)
{
    using namespace GameEngine;
    for (std::size_t i = 0; i < entities.size(); ++i)
    {
        const ECS::EntityHandle referenceEntity = reference.Entities[i];
        EXPECT_EQ(std::memcmp(world.GetComponent<Components::Transform>(entities[i]),
                              reference.World.GetComponent<Components::Transform>(referenceEntity),
                              Components::kTransformPoseBytes),
                  0)
            << label << ", body " << i << ": Transform";
        const auto* worldTransform = world.GetComponent<Components::WorldTransform>(entities[i]);
        const auto* referenceWorldTransform = reference.World.GetComponent<Components::WorldTransform>(referenceEntity);
        EXPECT_EQ(std::memcmp(worldTransform, referenceWorldTransform, Components::kTransformPoseBytes), 0)
            << label << ", body " << i << ": WorldTransform";
        EXPECT_EQ(worldTransform->Version, referenceWorldTransform->Version)
            << label << ", body " << i << ": WorldTransform writes";
    }
}

// Moves each body of `entities` and its twin in `reference` to x = `x` with SetBodyTransform, without waking it.
static void MoveBodiesWithoutWaking(GameEngine::ECS::World& world, GameEngine::Physics::PhysicsWorld& physics,
                                    const std::vector<GameEngine::ECS::EntityHandle>& entities,
                                    ReadEveryBodyReference& reference, double x)
{
    using namespace GameEngine;
    for (std::size_t i = 0; i < entities.size(); ++i)
    {
        Physics::Transform moved{};
        moved.position = Mathematics::WorldPosition{x, 2.0 + static_cast<double>(i), 7.0};
        physics.SetBodyTransform(world.GetComponent<Components::PhysicsBody>(entities[i])->body, moved,
                                 Physics::ActivationMode::DontActivate);
        reference.Physics.SetBodyTransform(
            reference.World.GetComponent<Components::PhysicsBody>(reference.Entities[i])->body, moved,
            Physics::ActivationMode::DontActivate);
    }
}

// Native game code moves a static body and a sleeping dynamic body with PhysicsWorld::SetBodyTransform and does
// not wake them: once before a frame's steps, and once between the steps and the writeback. Each frame draws
// them as the read-every-body rule does, so the frame of each move draws the new pose.
TEST(Physics, ABodyMovedWithoutWakingIsDrawnAtItsNewPoseInTheFrameOfTheMove)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using Mathematics::WorldPosition;

    const Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    ScopedPhysicsWorldService svc(settings);
    auto& pw = PhysicsWorldService::Get();
    ReadEveryBodyReference reference(settings);
    ECS::World world;
    std::vector<EqualityBody> made;
    made.push_back({WorldPosition{0.0, 0.0, 0.0}, Physics::MotionType::Static, {0.5f, 0.5f, 0.5f}, true});
    made.push_back({WorldPosition{5.0, 5.0, 0.0}, Physics::MotionType::Dynamic, {0.5f, 0.5f, 0.5f}, false});
    std::vector<ECS::EntityHandle> entities;
    for (const EqualityBody& body : made)
    {
        entities.push_back(AddEqualityBody(world, pw, body));
        reference.Entities.push_back(AddEqualityBody(reference.World, reference.Physics, body));
    }
    PhysicsStepSystem step;
    PhysicsWritebackSystem writeback;
    constexpr float32 kFrameDelta = 1.0f / 45.0f;
    for (int frame = 0; frame < 6; ++frame)
    {
        RunPhysicsFrame(world, step, writeback, kFrameDelta);
        reference.RunFrame(kFrameDelta);
    }

    MoveBodiesWithoutWaking(world, pw, entities, reference, -3.0);
    RunPhysicsFrame(world, step, writeback, kFrameDelta);
    reference.RunFrame(kFrameDelta);
    for (std::size_t i = 0; i < entities.size(); ++i)
        EXPECT_EQ(world.GetComponent<Components::Transform>(entities[i])->GetPosition().X, -3.0)
            << "body " << i << ": the frame of the move must draw the new pose";
    ExpectSamePosesAsReference(world, entities, reference, "the frame of a move before the steps");

    // The second move falls between the frame's steps and its writeback.
    auto& clock = world.GetSimulationClock();
    clock.Advance(kFrameDelta);
    while (clock.BeginStep())
        step.Update(world, static_cast<float32>(clock.GetFixedDeltaSeconds()));
    reference.RunSteps(kFrameDelta);
    MoveBodiesWithoutWaking(world, pw, entities, reference, 9.0);
    writeback.Update(world, kFrameDelta);
    reference.RunWriteback();
    ExpectSamePosesAsReference(world, entities, reference, "the frame of a move after the steps");
    for (int frame = 0; frame < 4; ++frame)
    {
        RunPhysicsFrame(world, step, writeback, kFrameDelta);
        reference.RunFrame(kFrameDelta);
        ExpectSamePosesAsReference(world, entities, reference, "frame " + std::to_string(frame) + " after the moves");
    }
    for (std::size_t i = 0; i < entities.size(); ++i)
        EXPECT_EQ(world.GetComponent<Components::Transform>(entities[i])->GetPosition().X, 9.0) << "body " << i;
}

// A body that is awake and still, then moves in the one step that puts it to sleep, is written in that frame.
// The move frame is swept over Jolt's sleep timer, so one of the frames puts the body to sleep in the step that
// moves it.
TEST(Physics, ABodyThatMovesInTheStepThatPutsItToSleepIsWritten)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using Mathematics::WorldPosition;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Physics::Vector3(0.0f, 0.0f, 0.0f);
    int framesThatSleptInTheMovingStep = 0;
    for (int moveFrame = 20; moveFrame <= 45; ++moveFrame)
    {
        ScopedPhysicsWorldService svc(settings);
        auto& pw = PhysicsWorldService::Get();
        ReadEveryBodyReference reference(settings);
        ECS::World world;
        const EqualityBody made{WorldPosition{0.0, 5.0, 0.0}, Physics::MotionType::Dynamic, {0.5f, 0.5f, 0.5f}, true};
        const ECS::EntityHandle e = AddEqualityBody(world, pw, made);
        reference.Entities.push_back(AddEqualityBody(reference.World, reference.Physics, made));
        PhysicsStepSystem step;
        PhysicsWritebackSystem writeback;
        const float32 fixed = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
        // Half a step first, so that every later frame of one step blends at alpha 0.5.
        RunPhysicsFrame(world, step, writeback, 0.5f * fixed);
        reference.RunFrame(0.5f * fixed);
        bool same = true;
        for (int frame = 1; frame <= moveFrame + 4 && same; ++frame)
        {
            if (frame == moveFrame)
            {
                const Physics::Vector3 creep(0.01f, 0.0f, 0.0f);
                pw.SetLinearVelocity(world.GetComponent<Components::PhysicsBody>(e)->body, creep);
                reference.Physics.SetLinearVelocity(
                    reference.World.GetComponent<Components::PhysicsBody>(reference.Entities[0])->body, creep);
            }
            RunPhysicsFrame(world, step, writeback, fixed);
            reference.RunFrame(fixed);
            if (frame == moveFrame && AwakeBodyCount(pw) == 0)
                ++framesThatSleptInTheMovingStep;
            same = std::memcmp(world.GetComponent<Components::Transform>(e),
                               reference.World.GetComponent<Components::Transform>(reference.Entities[0]),
                               Components::kTransformPoseBytes) == 0;
            EXPECT_TRUE(same) << "move frame " << moveFrame << ", frame " << frame;
        }
    }
    EXPECT_GE(framesThatSleptInTheMovingStep, 1) << "no frame put the body to sleep in the step that moved it";
}

// A body that starts asleep is switched off, moved and switched on, as a pool of objects does. It is built
// asleep at its new place, and its Transform holds that place, not a blend of the old place and the new one.
TEST(Physics, ASleepingBodyBuiltAgainAtANewPlaceIsDrawnThere)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using Mathematics::WorldPosition;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedHeightFieldProvider noTerrain(nullptr);
    auto& pw = PhysicsWorldService::Get();
    ECS::World world;
    RegisterPhysicsWorldHooks(world);
    const ECS::EntityHandle e = CreateBoxBodyAt(world, Physics::MotionType::Dynamic, WorldPosition{0.0, 10.0, 0.0}, false);
    PhysicsInitSystem init;
    PhysicsStepSystem step;
    PhysicsWritebackSystem writeback;
    for (int frame = 0; frame < kInitSettleFrames; ++frame)
        RunBuiltPhysicsFrame(world, init, step, writeback, 1.0f / 45.0f);
    ASSERT_TRUE(world.GetComponent<Components::PhysicsBody>(e)->initialized);

    world.SetEntityEnabledImmediate(e, false);
    for (int frame = 0; frame < 2; ++frame)
        RunBuiltPhysicsFrame(world, init, step, writeback, 1.0f / 45.0f);
    const WorldPosition place{20.0, 10.0, 5.0};
    world.GetComponentForWrite<Components::Transform>(e)->Position = place;
    world.GetComponentForWrite<Components::WorldTransform>(e)->Position = place;
    world.SetEntityEnabledImmediate(e, true);
    for (int frame = 0; frame < 6; ++frame)
        RunBuiltPhysicsFrame(world, init, step, writeback, 1.0f / 45.0f);

    const auto* body = world.GetComponent<Components::PhysicsBody>(e);
    ASSERT_TRUE(body->initialized) << "the body was not built again";
    EXPECT_EQ(AwakeBodyCount(pw), 0u) << "the body must be built asleep";
    const Physics::Transform pose = pw.GetBodyTransform(body->body);
    EXPECT_EQ(pose.position.X, place.X) << "the body is not at its new place";
    EXPECT_EQ(world.GetComponent<Components::Transform>(e)->GetPosition().X, pose.position.X)
        << "the Transform blends the old place with the new one";
}

// A body with no collider is not work again until a collider is added: the frames beside it allocate nothing, and the frame after the collider
// arrives builds it.
TEST(Physics, InitSystemSkipsABodyWithNoColliderUntilOneIsAdded)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::SphereColliderShape;

    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedHeightFieldProvider noTerrain(nullptr);
    auto& pw = PhysicsWorldService::Get();

    ECS::World world;
    RegisterPhysicsWorldHooks(world);
    for (int i = 0; i < 2; ++i)
        world.AddComponentImmediate(CreateBodyWithCollider(world, Physics::MotionType::Dynamic),
                                    SphereColliderShape{});
    const ECS::EntityHandle bare = world.CreateEntity();
    world.AddComponentImmediate(bare, GameEngine::Components::Transform{});
    world.AddComponentImmediate(bare, GameEngine::Components::WorldTransform{});
    world.AddComponentImmediate(bare, PhysicsBody{});

    PhysicsInitSystem init;
    for (int frame = 0; frame < kInitSettleFrames; ++frame)
        RunPhysicsInitFrame(world, init);
    ASSERT_EQ(pw.GetBodyCount(), 2u);
    ASSERT_FALSE(world.GetComponent<PhysicsBody>(bare)->initialized);

    const std::uint64_t allocations = CountInitFrameAllocations(world, init);
    Logger::Log::Info("[Alloc] PhysicsInitSystem beside a body with no collider, {} frames: {} allocations",
                      kInitMeasuredFrames, allocations);
    EXPECT_EQ(allocations, 0u) << "a body with no collider gives the frame nothing to build";

    world.AddComponentImmediate(bare, GameEngine::Components::PhysicsCollider{});
    world.AddComponentImmediate(bare, SphereColliderShape{});
    std::uint64_t buildAllocations = 0;
    {
        const Memory::AllocationCountScope probe(Memory::CountWindow::ThisThread);
        RunPhysicsInitFrame(world, init);
        buildAllocations = probe.Count();
    }
    EXPECT_GT(buildAllocations, 0u) << "the probe must see the frame that builds a body";
    EXPECT_TRUE(world.GetComponent<PhysicsBody>(bare)->initialized);
    EXPECT_TRUE(pw.IsBodyValid(world.GetComponent<PhysicsBody>(bare)->body));
}

// A body whose shape the backend refuses (a sphere of radius 0) is built on the frame after
// the shape is edited to a valid one, with no structural change to wake it.
TEST(Physics, InitSystemBuildsABodyOnTheFrameAfterItsRefusedShapeIsFixed)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::BoxColliderShape;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::SphereColliderShape;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedHeightFieldProvider noTerrain(nullptr);
    auto& pw = PhysicsWorldService::Get();

    ECS::World world;
    RegisterPhysicsWorldHooks(world);
    // A box, so that the built body and the refused one are not in one chunk.
    world.AddComponentImmediate(CreateBodyWithCollider(world, Physics::MotionType::Dynamic), BoxColliderShape{});
    const ECS::EntityHandle refused = CreateBodyWithCollider(world, Physics::MotionType::Dynamic);
    world.AddComponentImmediate(refused, SphereColliderShape{0.0f});

    PhysicsInitSystem init;
    for (int frame = 0; frame < kInitSettleFrames; ++frame)
        RunPhysicsInitFrame(world, init);
    ASSERT_EQ(pw.GetBodyCount(), 1u);
    ASSERT_FALSE(world.GetComponent<PhysicsBody>(refused)->initialized);
    EXPECT_EQ(PhysicsWorldService::GetLastReadCounts().InitBodiesChecked, 1u)
        << "a frame that tries the refused body again reads its chunk only";

    world.GetComponentForWrite<SphereColliderShape>(refused)->radius = 0.5f;
    RunPhysicsInitFrame(world, init);
    EXPECT_TRUE(world.GetComponent<PhysicsBody>(refused)->initialized);
    EXPECT_TRUE(pw.IsBodyValid(world.GetComponent<PhysicsBody>(refused)->body));
}

// Writes a uniform scale into the body's world matrix and marks the pose resolved, as the transform system would.
static void SetUniformWorldScale(GameEngine::ECS::World& world, GameEngine::ECS::EntityHandle e, GameEngine::float32 scale)
{
    GameEngine::Components::WorldTransform* wt = world.GetComponentForWrite<GameEngine::Components::WorldTransform>(e);
    wt->Basis[0][0] = scale;
    wt->Basis[1][1] = scale;
    wt->Basis[2][2] = scale;
    ++wt->Version;
}

// A body the backend refuses for its scale (0) is built on the frame after the scale is fixed
// and a rebuild is asked for through PhysicsBody, as the editor's transform and inspector edits
// do, with no structural change to wake it.
TEST(Physics, InitSystemBuildsABodyOnTheFrameAfterItsRefusedScaleIsFixed)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::SphereColliderShape;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedHeightFieldProvider noTerrain(nullptr);
    auto& pw = PhysicsWorldService::Get();

    ECS::World world;
    RegisterPhysicsWorldHooks(world);
    world.AddComponentImmediate(CreateBodyWithCollider(world, Physics::MotionType::Dynamic),
                                SphereColliderShape{});
    const ECS::EntityHandle flat = CreateBodyWithCollider(world, Physics::MotionType::Dynamic);
    world.AddComponentImmediate(flat, SphereColliderShape{});
    SetUniformWorldScale(world, flat, 0.0f);

    PhysicsInitSystem init;
    for (int frame = 0; frame < kInitSettleFrames; ++frame)
        RunPhysicsInitFrame(world, init);
    ASSERT_EQ(pw.GetBodyCount(), 1u);
    ASSERT_FALSE(world.GetComponent<PhysicsBody>(flat)->initialized);

    SetUniformWorldScale(world, flat, 1.0f);
    world.GetComponentForWrite<PhysicsBody>(flat)->initialized = false;
    RunPhysicsInitFrame(world, init);
    EXPECT_TRUE(world.GetComponent<PhysicsBody>(flat)->initialized);
    EXPECT_TRUE(pw.IsBodyValid(world.GetComponent<PhysicsBody>(flat)->body));
}

// A WorldTransform of version 0 beside a Transform has no pose yet. With no Transform, the WorldTransform is the pose.
TEST(Physics, InitSystemPlacesABodyByTheComponentThatHoldsItsPose)
{
    using namespace GameEngine;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedHeightFieldProvider noTerrain(nullptr);
    ECS::World world;
    const ECS::EntityHandle unresolved = CreateBodyWithCollider(world, Physics::MotionType::Static);
    world.AddComponentImmediate(unresolved, Components::SphereColliderShape{});
    world.GetComponentForWrite<Components::Transform>(unresolved)->Position.X = 5.0;
    *world.GetComponentForWrite<Components::WorldTransform>(unresolved) = {};

    const ECS::EntityHandle withoutTransform = world.CreateEntity();
    Components::WorldTransform pose{};
    pose.Position.X = 7.0;
    world.AddComponentImmediate(withoutTransform, pose);
    PhysicsBody body{};
    body.motionType = Physics::MotionType::Static;
    world.AddComponentImmediate(withoutTransform, body);
    const ECS::EntityHandle collider = world.CreateEntity();
    world.AddComponentImmediate(collider, Components::PhysicsCollider{});
    world.AddComponentImmediate(collider, Components::SphereColliderShape{});
    world.AddComponentImmediate(collider, Components::PhysicsColliderOwner{withoutTransform});
    ASSERT_FALSE(world.HasComponent<Components::Transform>(withoutTransform));

    PhysicsECS::PhysicsInitSystem init;
    RunPhysicsInitFrame(world, init);
    const auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const auto positionOf = [&](ECS::EntityHandle entity)
    { return physics.GetBodyTransform(world.GetComponent<PhysicsBody>(entity)->body).position.X; };
    EXPECT_NEAR(positionOf(unresolved), 5.0, 1.0e-4);
    EXPECT_NEAR(positionOf(withoutTransform), 7.0, 1.0e-4);
}

// A body with no collider is built on the frame after an existing collider's owner is pointed
// at it, with no structural change to wake it.
TEST(Physics, InitSystemBuildsABodyOnTheFrameAfterAColliderIsRetargetedToIt)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::PhysicsColliderOwner;
    using GameEngine::Components::SphereColliderShape;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedHeightFieldProvider noTerrain(nullptr);
    auto& pw = PhysicsWorldService::Get();

    ECS::World world;
    RegisterPhysicsWorldHooks(world);
    const ECS::EntityHandle bare = world.CreateEntity();
    world.AddComponentImmediate(bare, GameEngine::Components::Transform{});
    world.AddComponentImmediate(bare, GameEngine::Components::WorldTransform{});
    world.AddComponentImmediate(bare, PhysicsBody{});
    // Its owner names no body, so it belongs to its own entity, which has no PhysicsBody.
    const ECS::EntityHandle collider = world.CreateEntity();
    world.AddComponentImmediate(collider, GameEngine::Components::Transform{});
    world.AddComponentImmediate(collider, GameEngine::Components::PhysicsCollider{});
    world.AddComponentImmediate(collider, SphereColliderShape{});
    world.AddComponentImmediate(collider, PhysicsColliderOwner{});

    PhysicsInitSystem init;
    for (int frame = 0; frame < kInitSettleFrames; ++frame)
        RunPhysicsInitFrame(world, init);
    ASSERT_EQ(pw.GetBodyCount(), 0u);
    ASSERT_FALSE(world.GetComponent<PhysicsBody>(bare)->initialized);

    world.GetComponentForWrite<PhysicsColliderOwner>(collider)->body = bare;
    RunPhysicsInitFrame(world, init);
    EXPECT_TRUE(world.GetComponent<PhysicsBody>(bare)->initialized);
    EXPECT_TRUE(pw.IsBodyValid(world.GetComponent<PhysicsBody>(bare)->body));
}

// The chunks, and their rows, that a Changed<PhysicsBody> reader visits with the gate `version`.
struct ChangedBodyChunks
{
    GameEngine::uint32 Chunks = 0;
    GameEngine::uint32 Rows = 0;
};

static ChangedBodyChunks CountChangedBodyChunks(GameEngine::ECS::World& world, GameEngine::uint64 version)
{
    using GameEngine::Components::PhysicsBody;

    ChangedBodyChunks changed;
    auto bodies = world.Query<GameEngine::ECS::Read<PhysicsBody>>();
    bodies.Changed<PhysicsBody>(GameEngine::ECS::ChangeGate{version});
    bodies.BatchEach([&changed](const PhysicsBody*, std::size_t count) {
        ++changed.Chunks;
        changed.Rows += static_cast<GameEngine::uint32>(count);
    });
    return changed;
}

// A static body at `position` with the simple collider shape `kind`: 0 sphere, 1 box, 2 capsule, 3 plane.
static void CreateStaticBodyOfShape(GameEngine::ECS::World& world, const GameEngine::Mathematics::WorldPosition& position,
                                    int kind)
{
    using namespace GameEngine::Components;

    const GameEngine::ECS::EntityHandle e = CreateBodyWithCollider(world, GameEngine::Physics::MotionType::Static);
    world.GetComponentForWrite<GameEngine::Components::Transform>(e)->Position = position;
    world.GetComponentForWrite<WorldTransform>(e)->Position = position;
    switch (kind)
    {
    case 0: world.AddComponentImmediate(e, SphereColliderShape{}); break;
    case 1: world.AddComponentImmediate(e, BoxColliderShape{}); break;
    case 2: world.AddComponentImmediate(e, CapsuleColliderShape{}); break;
    default:
        PlaneColliderShape plane{};
        plane.halfExtent = 1.0f;
        world.AddComponentImmediate(e, plane);
        break;
    }
}

// One new body beside 10,000 built ones of every simple shape. The pass that builds it, in a frame or in a step, copies
// its collider only, reads and marks its chunk only, and makes a bounded count of heap requests.
TEST(Physics, ANewBodyBesideManyBuiltOnesCostsTheInitSystemOnlyItsOwnColliders)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::PhysicsBody;
    using Mathematics::WorldPosition;

    constexpr int kBuilt = 10000;
    constexpr int kRowLength = 100;
    // The vectors of one gather and the backend's own requests for one shape and one body.
    constexpr std::uint64_t kMaxBuildAllocations = 16;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.maxBodies = kBuilt + 8;
    ScopedPhysicsWorldService svc(settings);
    ScopedHeightFieldProvider noTerrain(nullptr);
    auto& pw = PhysicsWorldService::Get();

    ECS::World world;
    RegisterPhysicsWorldHooks(world);
    for (int i = 0; i < kBuilt; ++i)
        CreateStaticBodyOfShape(world, WorldPosition{4.0 * (i % kRowLength), 0.0, 4.0 * (i / kRowLength)}, i % 4);

    PhysicsInitSystem init;
    PhysicsStepSystem step;
    PhysicsWritebackSystem writeback;
    for (const bool inStep : {false, true})
    {
        SCOPED_TRACE(inStep ? "built in a step" : "built in a frame");
        for (int frame = 0; frame < kInitSettleFrames; ++frame)
            RunBuiltPhysicsFrame(world, init, step, writeback, 1.0f / 30.0f);
        ASSERT_EQ(PhysicsWorldService::GetLastReadCounts().InitBodiesChecked, 0u);

        const ECS::EntityHandle added =
            CreateBoxBodyAt(world, Physics::MotionType::Static, WorldPosition{inStep ? -8.0 : -4.0, 0.0, 0.0}, true);
        const uint64 gate = world.GetGlobalSystemVersion();
        std::uint64_t allocations = 0;
        {
            const Memory::AllocationCountScope probe(Memory::CountWindow::ThisThread);
            if (inStep)
                step.Update(world, 1.0f / 60.0f);
            else
                init.Update(world, 1.0f / 60.0f);
            allocations = probe.Count();
        }

        EXPECT_TRUE(pw.IsBodyValid(world.GetComponent<PhysicsBody>(added)->body));
        const PhysicsReadCounts reads = PhysicsWorldService::GetLastReadCounts();
        const ChangedBodyChunks changed = CountChangedBodyChunks(world, gate);
        Logger::Log::Info("[Alloc] One new body beside {} built ones, {}: {} heap requests", kBuilt,
                          inStep ? "in a step" : "in a frame", allocations);
        EXPECT_EQ(reads.InitCollidersGathered, 1u) << "a collider of a built body was copied";
        EXPECT_EQ(changed.Chunks, 1u) << "a chunk with no new body was marked changed";
        EXPECT_EQ(reads.InitBodiesChecked, changed.Rows) << "a body outside the new body's chunk was read";
        if (Memory::Testing::kEngineAllocationsCounted)
            EXPECT_LE(allocations, kMaxBuildAllocations);
    }
}

// A body with no collider is not marked changed when the init system builds other bodies, and it stays known while a
// body beside it is rebuilt with no structural change: a collider that an owner edit then gives it builds it.
TEST(Physics, InitSystemKeepsABodyWithNoColliderWhileItBuildsOthers)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::PhysicsColliderOwner;
    using GameEngine::Components::SphereColliderShape;
    using GameEngine::TestUtils::RowsChangedSince;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedHeightFieldProvider noTerrain(nullptr);
    auto& pw = PhysicsWorldService::Get();

    ECS::World world;
    RegisterPhysicsWorldHooks(world);
    const ECS::EntityHandle bare = world.CreateEntity();
    world.AddComponentImmediate(bare, GameEngine::Components::Transform{});
    world.AddComponentImmediate(bare, GameEngine::Components::WorldTransform{});
    world.AddComponentImmediate(bare, PhysicsBody{});
    // Its owner names no body, so it belongs to its own entity, which has no PhysicsBody.
    const ECS::EntityHandle collider = world.CreateEntity();
    world.AddComponentImmediate(collider, GameEngine::Components::Transform{});
    world.AddComponentImmediate(collider, GameEngine::Components::PhysicsCollider{});
    world.AddComponentImmediate(collider, SphereColliderShape{});
    world.AddComponentImmediate(collider, PhysicsColliderOwner{});
    const ECS::EntityHandle first = CreateBodyWithCollider(world, Physics::MotionType::Dynamic);
    world.AddComponentImmediate(first, SphereColliderShape{});

    PhysicsInitSystem init;
    for (int frame = 0; frame < kInitSettleFrames; ++frame)
        RunPhysicsInitFrame(world, init);
    ASSERT_EQ(pw.GetBodyCount(), 1u);

    const ECS::EntityHandle second = CreateBodyWithCollider(world, Physics::MotionType::Dynamic);
    world.AddComponentImmediate(second, SphereColliderShape{});
    const uint64 gate = world.GetGlobalSystemVersion();
    RunPhysicsInitFrame(world, init);
    ASSERT_EQ(pw.GetBodyCount(), 2u);
    EXPECT_EQ(RowsChangedSince<PhysicsBody>(world, gate), (std::vector<ECS::EntityHandle>{first, second}))
        << "the body with no collider was marked changed";

    world.GetComponentForWrite<PhysicsBody>(first)->initialized = false;
    RunPhysicsInitFrame(world, init);
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(first)->initialized);

    world.GetComponentForWrite<PhysicsColliderOwner>(collider)->body = bare;
    RunPhysicsInitFrame(world, init);
    EXPECT_TRUE(pw.IsBodyValid(world.GetComponent<PhysicsBody>(bare)->body)) << "the init system lost the body";
}

// True when a ray down at (x, z) meets a body on the collision layer `layer`.
static bool RayDownHitsLayer(double x, double z, GameEngine::Physics::CollisionLayer layer)
{
    GameEngine::Physics::RayCastQuery query{};
    query.origin = {x, 10.0, z};
    query.direction = GameEngine::Physics::Vector3(0.0f, -1.0f, 0.0f);
    query.filter.layerMask = 1u << layer;
    GameEngine::Physics::RayCastResult hit{};
    return GameEngine::PhysicsECS::PhysicsWorldService::Get().RayCast(query, hit);
}

// A compound takes its colliders in gather order, spheres before boxes and each kind in row order, also when it is
// built with another compound and beside bodies that keep theirs: the first collider gives the layer, and those past
// kMaxChildShapes are left out.
TEST(Physics, ACompoundBesideBuiltBodiesTakesItsCollidersInGatherOrder)
{
    using namespace GameEngine;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::BoxColliderShape;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::PhysicsCollider;
    using GameEngine::Components::PhysicsColliderOwner;
    using GameEngine::Components::SphereColliderShape;
    using GameEngine::Components::Transform;
    using Mathematics::WorldPosition;

    // The colliders of the two compounds alternate, and there are more than a short insertion sort takes, so a sort
    // that is not stable moves them.
    constexpr int kCompounds = 2;
    constexpr int kBoxes = 40;
    constexpr int kBoxesKept = PhysicsBody::kMaxChildShapes - 1;
    constexpr double kSpacing = 2.0;
    constexpr double kCompoundSpacing = 20.0;
    constexpr Physics::CollisionLayer kSphereLayer = Physics::Layers::UserStart;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedHeightFieldProvider noTerrain(nullptr);

    ECS::World world;
    RegisterPhysicsWorldHooks(world);
    for (int i = 0; i < 4; ++i)
        CreateBoxBodyAt(world, Physics::MotionType::Static, WorldPosition{kSpacing * i, 0.0, -kCompoundSpacing}, true);
    PhysicsInitSystem init;
    for (int frame = 0; frame < kInitSettleFrames; ++frame)
        RunPhysicsInitFrame(world, init);

    std::vector<ECS::EntityHandle> compounds;
    for (int c = 0; c < kCompounds; ++c)
    {
        compounds.push_back(world.CreateEntity());
        world.AddComponentImmediate(compounds[c], Transform{});
        world.AddComponentImmediate(compounds[c], GameEngine::Components::WorldTransform{});
        PhysicsBody body{};
        body.motionType = Physics::MotionType::Static;
        world.AddComponentImmediate(compounds[c], body);
    }
    for (int i = 0; i < (kBoxes + 1) * kCompounds; ++i)
    {
        // The boxes come first in the world, so the order of the entities is not the order of the gather.
        const int compound = i % kCompounds;
        const int box = i / kCompounds;
        const bool isSphere = box == kBoxes;
        Transform local{};
        local.Position = WorldPosition{isSphere ? -kSpacing : kSpacing * box, 0.0, kCompoundSpacing * compound};
        PhysicsCollider settings{};
        settings.layer = isSphere ? kSphereLayer : Physics::Layers::Static;
        const ECS::EntityHandle collider = world.CreateEntity();
        world.AddComponentImmediate(collider, local);
        world.AddComponentImmediate(collider, settings);
        world.AddComponentImmediate(collider, PhysicsColliderOwner{compounds[compound]});
        if (isSphere)
            world.AddComponentImmediate(collider, SphereColliderShape{});
        else
            world.AddComponentImmediate(collider, BoxColliderShape{});
    }
    RunPhysicsInitFrame(world, init);

    EXPECT_EQ(PhysicsWorldService::GetLastReadCounts().InitCollidersGathered,
              static_cast<uint32>((kBoxes + 1) * kCompounds));
    for (int c = 0; c < kCompounds; ++c)
    {
        SCOPED_TRACE(c);
        const double z = kCompoundSpacing * c;
        ASSERT_EQ(world.GetComponent<PhysicsBody>(compounds[c])->childShapeCount, PhysicsBody::kMaxChildShapes);
        EXPECT_TRUE(RayDownHitsLayer(-kSpacing, z, kSphereLayer)) << "the sphere must be a child and give the layer";
        for (int i = 0; i < kBoxes; ++i)
            EXPECT_EQ(RayDownHitsLayer(kSpacing * i, z, kSphereLayer), i < kBoxesKept) << "box " << i;
    }
}

// A terrain edit made while the collider is disabled reaches the body when the collider is enabled
// again. The gather skips a disabled collider, so its lastBuiltVersion keeps the version before the edit.
TEST(Physics, HeightFieldColliderDisabledDuringEditRebuildsOnReenable)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::PhysicsCollider;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    constexpr uint32 kSampleCount = 8;
    constexpr float32 kInitialHeight = 10.0f;
    constexpr float32 kEditedHeight = 30.0f;
    constexpr float32 kDt = 1.0f / 60.0f;

    s_HeightFieldTestSamples.assign(kSampleCount * kSampleCount, kInitialHeight);
    s_HeightFieldTestSampleCount = kSampleCount;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);
    ECS::World world;
    auto e = CreateHeightFieldTerrainEntity(world, 100.0f, 100.0f);

    PhysicsInitSystem init;

    // Initial build.
    init.Update(world, kDt);
    pw.OptimizeBroadphase();
    EXPECT_NEAR(SurfaceHeightAt(pw, 0.0f, 0.0f), kInitialHeight, 0.5f);

    // Disable the collider, then edit the terrain while it is off.
    GameEngine::ECS::Entity(&world, e).SetEnabled<PhysicsCollider>(false);
    std::fill(s_HeightFieldTestSamples.begin(), s_HeightFieldTestSamples.end(), kEditedHeight);
    ++s_HeightFieldTestVersion;
    init.Update(world, kDt);
    pw.Step(kDt, 1);

    // Re-enable: the version gate must still see the edit and rebuild.
    GameEngine::ECS::Entity(&world, e).SetEnabled<PhysicsCollider>(true);
    init.Update(world, kDt);
    pw.OptimizeBroadphase();
    pw.Step(kDt, 1);

    const auto* pb = world.GetComponent<PhysicsBody>(e);
    ASSERT_NE(pb, nullptr);
    ASSERT_TRUE(pb->initialized);
    EXPECT_NEAR(SurfaceHeightAt(pw, 0.0f, 0.0f), kEditedHeight, 0.5f);
}

// ---- Terrain E1: in-place heightfield region updates (design doc §7) ------

namespace
{
// World-space X/Z of a sample index for a heightfield of kTerrainSize
// centered on the origin (same Offset/Scale mapping PhysicsInitSystem uses).
GameEngine::float32 SampleToWorld(GameEngine::uint32 sampleIndex,
                                  GameEngine::uint32 sampleCount,
                                  GameEngine::float32 size)
{
    return -size * 0.5f + static_cast<GameEngine::float32>(sampleIndex) * (size / static_cast<GameEngine::float32>(sampleCount - 1));
}
} // namespace

// A raise in place above the old maximum height keeps the body and grows its
// broadphase bounds. SetHeights changes only the shape's local bounds; without
// NotifyShapeChanged, a ray above the old maximum misses the raised block.
TEST(Physics, HeightFieldBroadphaseRefreshAfterInPlaceRaise)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    constexpr uint32 kN = 64;
    constexpr float32 kSize = 100.0f;
    constexpr float32 kDt = 1.0f / 60.0f;
    constexpr float32 kRaisedHeight = 45.0f; // old max 40 + 5, within the 25% (7.5) encode headroom

    // Gradient along X in [10, 40] — a real span so shape creation pads a
    // usable encode range for in-place raises.
    s_HeightFieldTestSamples.resize(kN * kN);
    for (uint32 z = 0; z < kN; ++z)
        for (uint32 x = 0; x < kN; ++x)
            s_HeightFieldTestSamples[z * kN + x] = 10.0f + 30.0f * static_cast<float32>(x) / static_cast<float32>(kN - 1);
    s_HeightFieldTestSampleCount = kN;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);

    ECS::World world;
    auto e = CreateHeightFieldTerrainEntity(world, kSize, kSize);

    PhysicsInitSystem init;
    init.Update(world, kDt);
    pw.OptimizeBroadphase();

    const auto* pb = world.GetComponent<PhysicsBody>(e);
    ASSERT_NE(pb, nullptr);
    ASSERT_TRUE(pb->initialized);
    const BodyHandle initialBody = pb->body;

    // Raise a 16x16 block (6.25% of samples → tier 1) well above the
    // original max height.
    constexpr int32 kR0 = 40;
    constexpr int32 kR1 = 56; // exclusive
    for (int32 z = kR0; z < kR1; ++z)
        for (int32 x = kR0; x < kR1; ++x)
            s_HeightFieldTestSamples[static_cast<size_t>(z) * kN + x] = kRaisedHeight;
    ++s_HeightFieldTestVersion;
    s_HeightFieldTestHasRegion = true;
    s_HeightFieldTestRegion = Mathematics::RectInt{kR0, kR0, kR1 - kR0, kR1 - kR0};

    init.Update(world, kDt);

    // In-place: same body, version consumed, no rebuild.
    pb = world.GetComponent<PhysicsBody>(e);
    EXPECT_TRUE(pb->body == initialBody);
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(e)->lastBuiltVersion, s_HeightFieldTestVersion);

    // Horizontal ray ABOVE the old terrain max (40) aimed through the raised
    // block — only hits if the body's broadphase AABB grew to the new height.
    const float32 wx = SampleToWorld((kR0 + kR1) / 2, kN, kSize);
    RayCastQuery horizontal{};
    horizontal.origin = {wx, 43.0f, -60.0f};
    horizontal.direction = Vector3(0.0f, 0.0f, 1.0f);
    horizontal.maxDistance = 200.0f;
    RayCastResult hit{};
    ASSERT_TRUE(pw.RayCast(horizontal, hit))
        << "Raised terrain is invisible to collision — broadphase AABB was not refreshed (NotifyShapeChanged missing?)";
    const float32 regionStartZ = SampleToWorld(kR0, kN, kSize);
    EXPECT_NEAR(hit.hitPoint.Z, regionStartZ, 3.0f);

    // And the surface itself reads back at the raised height.
    RayCastQuery down{};
    down.origin = {wx, 100.0f, wx};
    down.direction = Vector3(0.0f, -1.0f, 0.0f);
    down.maxDistance = 500.0f;
    RayCastResult downHit{};
    ASSERT_TRUE(pw.RayCast(down, downHit));
    EXPECT_NEAR(downHit.hitPoint.Y, kRaisedHeight, 0.5f);
}

// The in-place path must convert raw provider samples into the shape's local
// height space with the exact creation mapping (local = offset.y + scale.y *
// raw). Every other test uses heightScale=1 where raw == local, so a
// forward-vs-inverse mapping error or a dropped scale passes them all —
// this test makes the mapping load-bearing.
TEST(Physics, HeightFieldInPlaceUpdateRespectsHeightScale)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    constexpr uint32 kN = 64;
    constexpr float32 kSize = 100.0f;
    constexpr float32 kDt = 1.0f / 60.0f;
    constexpr float32 kHeightScale = 2.5f;
    constexpr float32 kRaisedRaw = 17.0f; // world 42.5, inside the padded encode range

    // Raw gradient in [4, 16] → world heights [10, 40] under the 2.5 scale.
    s_HeightFieldTestSamples.resize(kN * kN);
    for (uint32 z = 0; z < kN; ++z)
        for (uint32 x = 0; x < kN; ++x)
            s_HeightFieldTestSamples[z * kN + x] = 4.0f + 12.0f * static_cast<float32>(x) / static_cast<float32>(kN - 1);
    s_HeightFieldTestSampleCount = kN;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);

    ECS::World world;
    auto e = CreateHeightFieldTerrainEntity(world, kSize, kSize);
    world.GetComponentForWrite<HeightFieldColliderShape>(e)->heightScale = kHeightScale;

    PhysicsInitSystem init;
    init.Update(world, kDt);
    pw.OptimizeBroadphase();

    const auto* pb = world.GetComponent<PhysicsBody>(e);
    ASSERT_NE(pb, nullptr);
    ASSERT_TRUE(pb->initialized);
    const BodyHandle initialBody = pb->body;

    // Sanity: the built surface already reflects the scale.
    const float32 wx = SampleToWorld(48, kN, kSize);
    auto surfaceAt = [&](float32 worldX, float32 worldZ) -> float32 {
        RayCastQuery down{};
        down.origin = {worldX, 200.0f, worldZ};
        down.direction = Vector3(0.0f, -1.0f, 0.0f);
        down.maxDistance = 500.0f;
        RayCastResult hit{};
        if (!pw.RayCast(down, hit))
            return -1000.0f;
        return static_cast<float>(hit.hitPoint.Y);
    };
    const float32 rawAt48 = 4.0f + 12.0f * 48.0f / static_cast<float32>(kN - 1);
    ASSERT_NEAR(surfaceAt(wx, wx), rawAt48 * kHeightScale, 1.0f);

    // Raise a 16x16 block (tier 1) in RAW units.
    constexpr int32 kR0 = 40;
    constexpr int32 kR1 = 56; // exclusive
    for (int32 z = kR0; z < kR1; ++z)
        for (int32 x = kR0; x < kR1; ++x)
            s_HeightFieldTestSamples[static_cast<size_t>(z) * kN + x] = kRaisedRaw;
    ++s_HeightFieldTestVersion;
    s_HeightFieldTestHasRegion = true;
    s_HeightFieldTestRegion = Mathematics::RectInt{kR0, kR0, kR1 - kR0, kR1 - kR0};

    init.Update(world, kDt);

    // In-place (no rebuild) and the surface reads back at raw × scale —
    // a mapping error would read kRaisedRaw/kHeightScale (6.8) or raw (17).
    pb = world.GetComponent<PhysicsBody>(e);
    EXPECT_TRUE(pb->body == initialBody);
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(e)->lastBuiltVersion, s_HeightFieldTestVersion);
    EXPECT_NEAR(surfaceAt(wx, wx), kRaisedRaw * kHeightScale, 0.5f);
}

// F3: lowering terrain under a sleeping body must wake it. Statics are not
// island members, so without the explicit ActivateBodiesInAABB sweep the
// sleeper hovers over the lowered ground forever.
TEST(Physics, HeightFieldInPlaceLowerWakesSleepingBody)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    constexpr uint32 kN = 64;
    constexpr float32 kSize = 100.0f;
    constexpr float32 kDt = 1.0f / 60.0f;
    constexpr float32 kSurface = 30.0f;
    constexpr float32 kLowered = 12.0f;

    // Mostly flat at 30 with one low row so shape creation has a real span
    // (encode range [5, 35] after headroom) that admits the lowered height.
    s_HeightFieldTestSamples.assign(kN * kN, kSurface);
    for (uint32 x = 0; x < kN; ++x)
        s_HeightFieldTestSamples[x] = 10.0f;
    s_HeightFieldTestSampleCount = kN;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);

    ECS::World world;
    auto e = CreateHeightFieldTerrainEntity(world, kSize, kSize);

    PhysicsInitSystem init;
    init.Update(world, kDt);
    pw.OptimizeBroadphase();
    const auto* pb = world.GetComponent<PhysicsBody>(e);
    ASSERT_TRUE(pb->initialized);
    const BodyHandle terrainBody = pb->body;

    // A box created asleep on the surface: it never simulates until
    // something activates it.
    BoxShapeDef boxDef{};
    boxDef.halfExtents = Vector3(0.5f, 0.5f, 0.5f);
    const ShapeHandle boxShape = pw.CreateShape(boxDef);
    ASSERT_TRUE(boxShape.IsValid());
    BodySettings boxSettings{};
    boxSettings.shape = boxShape;
    boxSettings.motionType = MotionType::Dynamic;
    boxSettings.layer = Layers::Dynamic;
    boxSettings.mass = 1.0f;
    boxSettings.position = WorldPosition{0.0, kSurface + 0.5f, 0.0};
    boxSettings.startAwake = false;
    const BodyHandle box = pw.CreateBody(boxSettings);
    ASSERT_TRUE(box.IsValid());

    for (int i = 0; i < 30; ++i)
        pw.Step(kDt, 1);
    EXPECT_NEAR(pw.GetBodyTransform(box).position.Y, kSurface + 0.5f, 0.01f)
        << "Sanity: an asleep body must not move on its own";

    // Lower the ground under the box in place (box at origin = sample ~31.5,
    // inside the [24, 40) region).
    constexpr int32 kR0 = 24;
    constexpr int32 kR1 = 40;
    for (int32 z = kR0; z < kR1; ++z)
        for (int32 x = kR0; x < kR1; ++x)
            s_HeightFieldTestSamples[static_cast<size_t>(z) * kN + x] = kLowered;
    ++s_HeightFieldTestVersion;
    s_HeightFieldTestHasRegion = true;
    s_HeightFieldTestRegion = Mathematics::RectInt{kR0, kR0, kR1 - kR0, kR1 - kR0};

    init.Update(world, kDt);
    pb = world.GetComponent<PhysicsBody>(e);
    EXPECT_TRUE(pb->body == terrainBody) << "Expected the in-place path, not a rebuild";

    // The wake sweep must have activated the box; it now falls to the
    // lowered ground.
    for (int i = 0; i < 180; ++i)
        pw.Step(kDt, 1);
    const double finalY = pw.GetBodyTransform(box).position.Y;
    EXPECT_LT(finalY, kSurface - 5.0f)
        << "Sleeping body never woke after the ground was lowered (ActivateBodiesInAABB missing?)";
    EXPECT_NEAR(finalY, kLowered + 0.5f, 1.0f);
}

// A rebuild that raises the ground by more than half a resting body's height puts the body's center under
// the new surface. The body must end on top of the new surface, not under it.
TEST(Physics, HeightFieldRebuildThatRaisesTheGroundByMoreThanHalfABodyLeavesItOnTop)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    constexpr uint32 kN = 64;
    constexpr float32 kSize = 100.0f;
    constexpr float32 kDt = 1.0f / 60.0f;
    constexpr float32 kHalfExtent = 0.5f;
    constexpr float32 kSurface = 30.0f;
    constexpr float32 kRaised = 30.8f;

    s_HeightFieldTestSamples.assign(kN * kN, kSurface);
    s_HeightFieldTestSampleCount = kN;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);

    ECS::World world;
    auto e = CreateHeightFieldTerrainEntity(world, kSize, kSize);
    PhysicsInitSystem init;
    init.Update(world, kDt);
    pw.OptimizeBroadphase();
    const auto* pb = world.GetComponent<PhysicsBody>(e);
    ASSERT_TRUE(pb->initialized);
    const BodyHandle terrainBody = pb->body;

    BoxShapeDef boxDef{};
    boxDef.halfExtents = Vector3(kHalfExtent, kHalfExtent, kHalfExtent);
    BodySettings boxSettings{};
    boxSettings.shape = pw.CreateShape(boxDef);
    boxSettings.motionType = MotionType::Dynamic;
    boxSettings.layer = Layers::Dynamic;
    boxSettings.mass = 1.0f;
    boxSettings.position = WorldPosition{0.0, kSurface + kHalfExtent, 0.0};
    boxSettings.startAwake = false;
    const BodyHandle box = pw.CreateBody(boxSettings);
    ASSERT_TRUE(box.IsValid());

    s_HeightFieldTestSamples.assign(kN * kN, kRaised);
    ++s_HeightFieldTestVersion;
    init.Update(world, kDt);
    pb = world.GetComponent<PhysicsBody>(e);
    ASSERT_TRUE(pb->initialized);
    EXPECT_FALSE(pb->body == terrainBody) << "Expected the rebuild path, not the in-place one";

    for (int step = 0; step < 120; ++step)
        pw.Step(kDt, 1);
    EXPECT_NEAR(pw.GetBodyTransform(box).position.Y, kRaised + kHalfExtent, 0.02f)
        << "the body did not end on top of the raised ground after the rebuild";
}

namespace
{
// A collider position 300 km from the world origin on each axis, off the 31.25 mm step of a 32-bit float there.
constexpr GameEngine::Mathematics::WorldPosition kFarColliderPosition{300000.02, 300000.01, -300000.02};

// Puts the entity's local and world position at `position`.
void PlaceEntityAt(GameEngine::ECS::World& world, GameEngine::ECS::EntityHandle entity,
                   const GameEngine::Mathematics::WorldPosition& position)
{
    world.GetComponentForWrite<GameEngine::Components::Transform>(entity)->Position = position;
    world.GetComponentForWrite<GameEngine::Components::WorldTransform>(entity)->Position = position;
}

// Builds a flat heightfield collider at `origin` with a 1 m box asleep on it, then rebuilds the ground 0.8 m
// higher. Gives the gap in meters between the raised surface and the box's bottom right after that update,
// and the contact distance that the settle puts a buried body at.
void RaiseTheGroundUnderARestingBox(const GameEngine::Mathematics::WorldPosition& origin, double& outGapOverSurface,
                                    double& outContactDistance)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    constexpr uint32 kN = 64;
    constexpr float32 kSize = 100.0f;
    constexpr float32 kDt = 1.0f / 60.0f;
    constexpr double kHalfExtent = 0.5;
    constexpr float32 kSurface = 30.0f;
    constexpr float32 kRaised = 30.8f;

    s_HeightFieldTestSamples.assign(kN * kN, kSurface);
    s_HeightFieldTestSampleCount = kN;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);

    ECS::World world;
    const ECS::EntityHandle e = CreateHeightFieldTerrainEntity(world, kSize, kSize);
    PlaceEntityAt(world, e, origin);
    PhysicsInitSystem init;
    init.Update(world, kDt);
    pw.OptimizeBroadphase();
    const auto* pb = world.GetComponent<PhysicsBody>(e);
    ASSERT_TRUE(pb->initialized);
    const BodyHandle terrainBody = pb->body;

    BoxShapeDef boxDef{};
    boxDef.halfExtents = Vector3(0.5f, 0.5f, 0.5f);
    BodySettings boxSettings{};
    boxSettings.shape = pw.CreateShape(boxDef);
    boxSettings.motionType = MotionType::Dynamic;
    boxSettings.layer = Layers::Dynamic;
    boxSettings.mass = 1.0f;
    boxSettings.position = WorldPosition{origin.X, origin.Y + kSurface + kHalfExtent, origin.Z};
    boxSettings.startAwake = false;
    const BodyHandle box = pw.CreateBody(boxSettings);
    ASSERT_TRUE(box.IsValid());

    s_HeightFieldTestSamples.assign(kN * kN, kRaised);
    ++s_HeightFieldTestVersion;
    init.Update(world, kDt);
    pb = world.GetComponent<PhysicsBody>(e);
    ASSERT_TRUE(pb->initialized);
    ASSERT_FALSE(pb->body == terrainBody) << "Expected the rebuild path, not the in-place one";

    outGapOverSurface = pw.GetBodyTransform(box).position.Y - origin.Y - kHalfExtent - static_cast<double>(kRaised);
    outContactDistance = pw.GetContactDistance();
}

// Builds a heightfield collider at `origin` with two 1 m boxes asleep in the air beside a region that an
// in-place edit then lowers. The near face of one box is 5 mm outside the region's wake box, and that of the
// other is 5 mm inside. Gives how far each box fell in the second after the edit.
void LowerTheGroundBesideTwoSleepingBoxes(const GameEngine::Mathematics::WorldPosition& origin, double& outOutsideFall,
                                          double& outInsideFall)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    constexpr uint32 kN = 64;
    constexpr float32 kSize = 126.0f; // 63 cells of 2 m
    constexpr float32 kDt = 1.0f / 60.0f;
    constexpr float32 kSurface = 30.0f;
    constexpr float32 kLowered = 12.0f;
    constexpr int32 kRegionFirst = 24;
    constexpr int32 kRegionEnd = 40;
    // The +X face of the wake box in collider-local meters: sample 40 at -63 + 40 * 2, plus the 2 m padding.
    constexpr double kWakeBoxFaceX = 19.0;
    constexpr double kFaceMargin = 0.005;
    constexpr double kHalfExtent = 0.5;
    // The boxes hang 1 m over the ground that stays, inside the height range of the wake box.
    constexpr double kBoxCenterHeight = 31.5;

    // Flat, with one low row so that the built height range holds the lowered height.
    s_HeightFieldTestSamples.assign(kN * kN, kSurface);
    for (uint32 x = 0; x < kN; ++x)
        s_HeightFieldTestSamples[x] = 10.0f;
    s_HeightFieldTestSampleCount = kN;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);

    ECS::World world;
    const ECS::EntityHandle e = CreateHeightFieldTerrainEntity(world, kSize, kSize);
    PlaceEntityAt(world, e, origin);
    PhysicsInitSystem init;
    init.Update(world, kDt);
    pw.OptimizeBroadphase();
    const auto* pb = world.GetComponent<PhysicsBody>(e);
    ASSERT_TRUE(pb->initialized);
    const BodyHandle terrainBody = pb->body;

    BoxShapeDef boxDef{};
    boxDef.halfExtents = Vector3(0.5f, 0.5f, 0.5f);
    BodySettings boxSettings{};
    boxSettings.shape = pw.CreateShape(boxDef);
    boxSettings.motionType = MotionType::Dynamic;
    boxSettings.layer = Layers::Dynamic;
    boxSettings.mass = 1.0f;
    boxSettings.startAwake = false;
    boxSettings.position = WorldPosition{origin.X + kWakeBoxFaceX + kFaceMargin + kHalfExtent,
                                         origin.Y + kBoxCenterHeight, origin.Z - 5.0};
    const BodyHandle outside = pw.CreateBody(boxSettings);
    boxSettings.position = WorldPosition{origin.X + kWakeBoxFaceX - kFaceMargin + kHalfExtent,
                                         origin.Y + kBoxCenterHeight, origin.Z + 5.0};
    const BodyHandle inside = pw.CreateBody(boxSettings);
    ASSERT_TRUE(outside.IsValid());
    ASSERT_TRUE(inside.IsValid());

    SetTestRegionHeight(kLowered, kRegionFirst, kRegionEnd);
    init.Update(world, kDt);
    pb = world.GetComponent<PhysicsBody>(e);
    ASSERT_TRUE(pb->body == terrainBody) << "Expected the in-place path, not a rebuild";

    for (int step = 0; step < 60; ++step)
        pw.Step(kDt, 1);
    outOutsideFall = origin.Y + kBoxCenterHeight - pw.GetBodyTransform(outside).position.Y;
    outInsideFall = origin.Y + kBoxCenterHeight - pw.GetBodyTransform(inside).position.Y;
}

// A 1 m box asleep with its center at `center`. A kinematic box has a velocity of 1 m/s up, so it moves only
// after it wakes.
GameEngine::Physics::BodyHandle CreateSleepingBoxAt(GameEngine::Physics::PhysicsWorld& pw,
                                                    const GameEngine::Physics::WorldPosition& center,
                                                    GameEngine::Physics::MotionType motionType)
{
    using namespace GameEngine::Physics;
    BoxShapeDef boxDef{};
    boxDef.halfExtents = Vector3(0.5f, 0.5f, 0.5f);
    BodySettings boxSettings{};
    boxSettings.shape = pw.CreateShape(boxDef);
    boxSettings.motionType = motionType;
    boxSettings.layer = Layers::Dynamic;
    boxSettings.mass = 1.0f;
    boxSettings.position = center;
    boxSettings.startAwake = false;
    if (motionType == MotionType::Kinematic)
        boxSettings.linearVelocity = Vector3(0.0f, 1.0f, 0.0f);
    return pw.CreateBody(boxSettings);
}

// True when `bodies` holds `body`.
bool HoldsBody(const std::vector<GameEngine::Physics::BodyBounds>& bodies, GameEngine::Physics::BodyHandle body)
{
    return std::any_of(bodies.begin(), bodies.end(),
                       [body](const GameEngine::Physics::BodyBounds& entry) { return entry.body == body; });
}
} // namespace

// A rebuild that buries a resting body lifts it to the contact distance over the new surface. 300 km from the
// world origin on each axis the lift is the same as at the origin, within 1 mm.
TEST(Physics, AHeightFieldRebuildFarFromTheOriginLiftsABuriedBodyOntoTheSurfaceWithinAMillimeter)
{
    constexpr double kMillimeter = 1.0e-3;
    double nearGap = 0.0;
    double farGap = 0.0;
    double contactDistance = 0.0;
    ASSERT_NO_FATAL_FAILURE(
        RaiseTheGroundUnderARestingBox(GameEngine::Mathematics::WorldPosition{}, nearGap, contactDistance));
    ASSERT_NO_FATAL_FAILURE(RaiseTheGroundUnderARestingBox(kFarColliderPosition, farGap, contactDistance));
    EXPECT_NEAR(nearGap, contactDistance, kMillimeter) << "at the origin";
    EXPECT_NEAR(farGap, contactDistance, kMillimeter) << "300 km out";
    EXPECT_NEAR(farGap, nearGap, kMillimeter) << "the lift 300 km out differs from the lift at the origin";
}

// The wake after an in-place edit reaches the bodies that its box reaches, and no others. 300 km from the
// world origin a body whose face is 5 mm outside the box stays asleep, as it does at the origin.
TEST(Physics, AHeightFieldWakeBoxFarFromTheOriginWakesOnlyTheBodiesItReaches)
{
    const GameEngine::Mathematics::WorldPosition origins[] = {GameEngine::Mathematics::WorldPosition{},
                                                              kFarColliderPosition};
    for (const GameEngine::Mathematics::WorldPosition& origin : origins)
    {
        SCOPED_TRACE(testing::Message() << "collider at x = " << origin.X);
        double outsideFall = 0.0;
        double insideFall = 0.0;
        ASSERT_NO_FATAL_FAILURE(LowerTheGroundBesideTwoSleepingBoxes(origin, outsideFall, insideFall));
        EXPECT_EQ(outsideFall, 0.0) << "the wake reached a body 5 mm outside its box";
        EXPECT_GT(insideFall, 0.5) << "the wake did not reach a body 5 mm inside its box";
    }
}

// 300 km from the world origin, on a positive and on a negative axis, a box holds the dynamic bodies whose
// bounds touch one of its faces and wakes them. A body 5 mm off a face stays out and asleep. A kinematic
// body in the box wakes, and it is not one of the dynamic bodies that the box gives.
TEST(Physics, ABoxFarFromTheOriginHoldsAndWakesTheBodiesThatTouchItsFaces)
{
    using namespace GameEngine::Physics;

    PhysicsWorld pw(SmallDeterministicSettings(), nullptr);
    constexpr float32 kDt = 1.0f / 60.0f;
    // The center of a body whose face touches a face of the box: the two half sizes, 4 m and 0.5 m.
    constexpr double kTouch = 4.5;
    constexpr double kOffTheFace = 0.005;

    // The +X face (300,004.01 m) and the -Z face (-300,004.01 m) lie between two 32-bit values, 31.25 mm
    // apart, and the nearer one is inside the box.
    WorldBox box;
    box.Center = WorldPosition{300000.01, 100.0, -300000.01};
    box.HalfExtents = Vector3(4.0f, 4.0f, 4.0f);
    const WorldPosition& center = box.Center;

    const BodyHandle touchesPositiveX =
        CreateSleepingBoxAt(pw, WorldPosition{center.X + kTouch, center.Y, center.Z + 2.0}, MotionType::Dynamic);
    const BodyHandle offPositiveX = CreateSleepingBoxAt(
        pw, WorldPosition{center.X + kTouch + kOffTheFace, center.Y, center.Z - 2.0}, MotionType::Dynamic);
    const BodyHandle touchesNegativeZ =
        CreateSleepingBoxAt(pw, WorldPosition{center.X + 2.0, center.Y, center.Z - kTouch}, MotionType::Dynamic);
    const BodyHandle offNegativeZ = CreateSleepingBoxAt(
        pw, WorldPosition{center.X - 2.0, center.Y, center.Z - kTouch - kOffTheFace}, MotionType::Dynamic);
    const BodyHandle kinematic = CreateSleepingBoxAt(pw, center, MotionType::Kinematic);
    for (const BodyHandle body : {touchesPositiveX, offPositiveX, touchesNegativeZ, offNegativeZ, kinematic})
        ASSERT_TRUE(body.IsValid());

    std::vector<BodyBounds> found;
    pw.GetDynamicBodiesInAABB(box, found);
    EXPECT_EQ(found.size(), 2u);
    EXPECT_TRUE(HoldsBody(found, touchesPositiveX)) << "a body that touches the +X face is not in the box";
    EXPECT_TRUE(HoldsBody(found, touchesNegativeZ)) << "a body that touches the -Z face is not in the box";
    EXPECT_FALSE(HoldsBody(found, offPositiveX)) << "a body 5 mm off the +X face is in the box";
    EXPECT_FALSE(HoldsBody(found, offNegativeZ)) << "a body 5 mm off the -Z face is in the box";
    EXPECT_FALSE(HoldsBody(found, kinematic)) << "a kinematic body is one of the dynamic bodies";
    for (const BodyBounds& body : found)
    {
        EXPECT_TRUE(body.bounds.Center == pw.GetBodyTransform(body.body).position);
        EXPECT_EQ(body.bounds.HalfExtents.x, 0.5f);
    }

    for (int step = 0; step < 10; ++step)
        pw.Step(kDt, 1);
    for (const BodyHandle body : {touchesPositiveX, offPositiveX, touchesNegativeZ, offNegativeZ, kinematic})
        ASSERT_EQ(pw.GetBodyTransform(body).position.Y, center.Y) << "Sanity: an asleep body must not move";

    pw.ActivateBodiesInAABB(box);
    for (int step = 0; step < 30; ++step)
        pw.Step(kDt, 1);
    EXPECT_LT(pw.GetBodyTransform(touchesPositiveX).position.Y, center.Y - 0.5)
        << "the body that touches the +X face did not wake";
    EXPECT_LT(pw.GetBodyTransform(touchesNegativeZ).position.Y, center.Y - 0.5)
        << "the body that touches the -Z face did not wake";
    EXPECT_EQ(pw.GetBodyTransform(offPositiveX).position.Y, center.Y) << "the body 5 mm off the +X face woke";
    EXPECT_EQ(pw.GetBodyTransform(offNegativeZ).position.Y, center.Y) << "the body 5 mm off the -Z face woke";
    EXPECT_GT(pw.GetBodyTransform(kinematic).position.Y, center.Y + 0.25) << "the kinematic body did not wake";
}

// The region's corners are put in order before the transform, so a negative height scale gives a box that
// spans both heights, with the padding of 2 m on each side.
TEST(Physics, ARegionBoxFarFromTheOriginWithANegativeHeightScaleSpansBothHeights)
{
    using namespace GameEngine;
    Components::WorldTransform wt{};
    wt.Position = kFarColliderPosition;
    Components::HeightFieldColliderShape shape{};
    shape.sizeX = 10.0f;
    shape.sizeZ = 10.0f;
    shape.heightScale = -2.0f;

    // Raw heights 1 and 3 are local heights -2 and -6.
    const Physics::WorldBox box = PhysicsECS::HeightFieldRegionWorldBox(wt, shape, 6u, 0, 0, 5, 5, 1.0f, 3.0f);
    EXPECT_NEAR(box.Center.Y, kFarColliderPosition.Y - 4.0, 1e-3);
    EXPECT_EQ(box.HalfExtents.y, 4.0f);
    EXPECT_EQ(box.HalfExtents.x, 7.0f);
}

// Raising beyond the padded encode range must reject the in-place path
// (SetHeights would clamp silently) and fall back to a full rebuild, which
// re-pads the range around the new heights — after which in-place works again.
TEST(Physics, HeightFieldRangeExceededFallsBackToRebuild)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    constexpr uint32 kN = 64;
    constexpr float32 kSize = 100.0f;
    constexpr float32 kDt = 1.0f / 60.0f;
    // Gradient [10, 40] → headroom pads the encode range to [2.5, 47.5];
    // 60 exceeds it, forcing the rebuild fallback.
    constexpr float32 kBeyondRange = 60.0f;

    s_HeightFieldTestSamples.resize(kN * kN);
    for (uint32 z = 0; z < kN; ++z)
        for (uint32 x = 0; x < kN; ++x)
            s_HeightFieldTestSamples[z * kN + x] = 10.0f + 30.0f * static_cast<float32>(x) / static_cast<float32>(kN - 1);
    s_HeightFieldTestSampleCount = kN;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);
    ECS::World world;
    auto e = CreateHeightFieldTerrainEntity(world, kSize, kSize);

    // The world has no job pool, so the fallback rebuild lands in the update that sees the edit.
    PhysicsInitSystem init;
    init.Update(world, kDt);
    pw.OptimizeBroadphase();
    const auto* pb = world.GetComponent<PhysicsBody>(e);
    ASSERT_TRUE(pb->initialized);
    const BodyHandle initialBody = pb->body;

    constexpr int32 kR0 = 40;
    constexpr int32 kR1 = 56;
    const float32 wc = SampleToWorld((kR0 + kR1) / 2, kN, kSize);

    SetTestRegionHeight(kBeyondRange, kR0, kR1);
    init.Update(world, kDt);
    pw.OptimizeBroadphase();
    pw.Step(kDt, 1);

    // Fallback consumed the edit via a full rebuild: new body, new geometry.
    pb = world.GetComponent<PhysicsBody>(e);
    ASSERT_TRUE(pb->initialized);
    EXPECT_FALSE(pb->body == initialBody) << "Out-of-range edit must take the rebuild path";
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(e)->lastBuiltVersion, s_HeightFieldTestVersion);
    EXPECT_NEAR(SurfaceHeightAt(pw, wc, wc), kBeyondRange, 0.5f);

    // The rebuild re-padded the range around [10, 60]; a further raise to 64
    // now fits and takes the in-place path (same body).
    const BodyHandle rebuiltBody = pb->body;
    SetTestRegionHeight(64.0f, kR0, kR1);
    init.Update(world, kDt);
    pb = world.GetComponent<PhysicsBody>(e);
    EXPECT_TRUE(pb->body == rebuiltBody) << "Post-rebuild raise within the re-padded range should be in-place";
    EXPECT_NEAR(SurfaceHeightAt(pw, wc, wc), 64.0f, 0.5f);
}

namespace
{
// A job pool of one worker. While it is held, a blocker task occupies the worker, so a build submitted
// meanwhile waits in the queue until Release.
class HeldJobPool
{
public:
    HeldJobPool() { Hold(); }
    ~HeldJobPool() { Release(); }
    HeldJobPool(const HeldJobPool&) = delete;
    HeldJobPool& operator=(const HeldJobPool&) = delete;

    void Hold()
    {
        auto started = std::make_shared<std::promise<void>>();
        std::future<void> blockerStarted = started->get_future();
        m_Release = std::promise<void>();
        Pool.Submit([started, released = m_Release.get_future().share()]() {
            started->set_value();
            released.wait();
        });
        blockerStarted.wait();
        m_Held = true;
    }

    void Release()
    {
        if (!m_Held)
            return;
        m_Release.set_value();
        m_Held = false;
    }

    // Waits until every task of the pool has run. False when that takes more than ten seconds.
    bool Drain() const
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (Pool.GetPendingTasksApprox() > 0)
        {
            if (std::chrono::steady_clock::now() > deadline)
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    JobSystem::WorkStealingThreadPool Pool{1};

private:
    std::promise<void> m_Release;
    bool m_Held = false;
};
} // namespace

// A whole-grid change to a built heightfield builds the new shape on the job pool: the frame thread builds
// nothing, the old body stays in the world until the update after the build lands, and that update swaps
// the new body in. The pool's only worker is held busy, so the build cannot land early.
TEST(Physics, ALargeHeightFieldChangeBuildsOnTheJobPoolAndTheOldBodyStaysUntilTheSwap)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    constexpr uint32 kN = 32;
    constexpr float32 kDt = 1.0f / 60.0f;
    s_HeightFieldTestSamples.assign(kN * kN, 10.0f);
    s_HeightFieldTestSampleCount = kN;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);

    HeldJobPool held;
    ECS::World world;
    auto e = CreateHeightFieldTerrainEntity(world, 100.0f, 100.0f);
    PhysicsInitSystem init;
    init.Update(world, kDt); // no pool yet: the first body builds in this update
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(e)->initialized);
    const BodyHandle oldBody = world.GetComponent<PhysicsBody>(e)->body;

    world.SetJobSystem(&held.Pool);
    s_HeightFieldTestSamples.assign(kN * kN, 30.0f);
    ++s_HeightFieldTestVersion;
    // Half a second of updates while the build waits on the pool.
    for (int frame = 0; frame < 30; ++frame)
        init.Update(world, kDt);
    pw.OptimizeBroadphase();
    EXPECT_TRUE(world.GetComponent<PhysicsBody>(e)->body == oldBody) << "the frame thread rebuilt the body";
    EXPECT_TRUE(pw.IsBodyValid(oldBody)) << "the old body left the world before the new one was ready";
    EXPECT_NEAR(SurfaceHeightAt(pw, 0.0f, 0.0f), 10.0f, 0.5f);
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(e)->lastBuiltVersion, 1u);

    held.Release();
    ASSERT_TRUE(held.Drain());
    EXPECT_TRUE(world.GetComponent<PhysicsBody>(e)->body == oldBody && pw.IsBodyValid(oldBody))
        << "the body was swapped outside the update";

    init.Update(world, kDt);
    pw.OptimizeBroadphase();
    EXPECT_FALSE(world.GetComponent<PhysicsBody>(e)->body == oldBody) << "the landed build was not swapped in";
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(e)->lastBuiltVersion, 2u);
    EXPECT_NEAR(SurfaceHeightAt(pw, 0.0f, 0.0f), 30.0f, 0.5f);
}

// A storm of whole-grid changes, one per update, keeps one build in flight: a version change does not
// start a second build. The landed build is used for the version it read, and the update it lands in
// starts the build for the newest version, which ends the storm at the last version.
TEST(Physics, AStormOfLargeHeightFieldChangesKeepsOneBuildInFlightAndEndsAtTheLastVersion)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    constexpr uint32 kN = 32;
    constexpr float32 kDt = 1.0f / 60.0f;
    s_HeightFieldTestSamples.assign(kN * kN, 20.0f);
    s_HeightFieldTestSampleCount = kN;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);

    HeldJobPool held;
    ECS::World world;
    auto e = CreateHeightFieldTerrainEntity(world, 100.0f, 100.0f);
    PhysicsInitSystem init;
    init.Update(world, kDt); // no pool yet: the first body builds in this update
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(e)->initialized);
    const BodyHandle initialBody = world.GetComponent<PhysicsBody>(e)->body;

    world.SetJobSystem(&held.Pool);
    for (int change = 1; change <= 5; ++change)
    {
        s_HeightFieldTestSamples.assign(kN * kN, 20.0f + static_cast<float32>(change));
        ++s_HeightFieldTestVersion;
        init.Update(world, kDt);
        EXPECT_EQ(held.Pool.GetApproximateQueueSize(), 1u) << "builds queued after change " << change;
        EXPECT_TRUE(world.GetComponent<PhysicsBody>(e)->body == initialBody) << "a body was swapped at change " << change;
    }

    held.Release();
    ASSERT_TRUE(held.Drain());
    // The pool is held again, so the update below can only land the build that ran and queue the next one.
    held.Hold();
    init.Update(world, kDt);
    const BodyHandle firstRebuild = world.GetComponent<PhysicsBody>(e)->body;
    EXPECT_FALSE(firstRebuild == initialBody) << "the build of the first change did not land";
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(e)->lastBuiltVersion, 2u)
        << "the landed build is not used for the version it read";
    EXPECT_EQ(held.Pool.GetApproximateQueueSize(), 1u)
        << "the build for the newest version did not start in the update the first build landed";

    held.Release();
    ASSERT_TRUE(held.Drain());
    init.Update(world, kDt);
    EXPECT_FALSE(world.GetComponent<PhysicsBody>(e)->body == firstRebuild);
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(e)->lastBuiltVersion, 6u);
    pw.OptimizeBroadphase();
    EXPECT_NEAR(SurfaceHeightAt(pw, 0.0f, 0.0f), 25.0f, 0.5f);
}

// A new heightfield body whose data changes in every update is still built: a version change does not
// restart its build, so the build that lands becomes the body, and later updates catch it up.
TEST(Physics, ANewHeightFieldBodyIsBuiltWhileItsDataChangesEveryUpdate)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    constexpr uint32 kN = 32;
    constexpr float32 kDt = 1.0f / 60.0f;
    s_HeightFieldTestSamples.assign(kN * kN, 10.0f);
    s_HeightFieldTestSampleCount = kN;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);

    HeldJobPool held;
    ECS::World world;
    world.SetJobSystem(&held.Pool);
    auto e = CreateHeightFieldTerrainEntity(world, 100.0f, 100.0f);
    PhysicsInitSystem init;
    init.Update(world, kDt);
    s_HeightFieldTestSamples.assign(kN * kN, 11.0f);
    ++s_HeightFieldTestVersion;
    init.Update(world, kDt);
    held.Release();
    ASSERT_TRUE(held.Drain());

    // The pool is held again, so only a build that already ran can become the body in this update.
    held.Hold();
    s_HeightFieldTestSamples.assign(kN * kN, 12.0f);
    ++s_HeightFieldTestVersion;
    init.Update(world, kDt);
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(e)->initialized)
        << "a version change restarted the build, so the body waits for an update with no change";
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(e)->lastBuiltVersion, 1u);

    held.Release();
    for (int update = 0; update < 10 && world.GetComponent<HeightFieldColliderShape>(e)->lastBuiltVersion != 3u;
         ++update)
    {
        ASSERT_TRUE(held.Drain());
        init.Update(world, kDt);
    }
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(e)->lastBuiltVersion, 3u);
    pw.OptimizeBroadphase();
    EXPECT_NEAR(SurfaceHeightAt(pw, 0.0f, 0.0f), 12.0f, 0.5f);
}

// A small change made while a build for its collider is in flight does not go in place: it joins the next
// build. An in-place update would take the body past the build's version, and the landed build would then
// put the older ground back.
TEST(Physics, ASmallHeightFieldChangeWaitsForTheBuildInFlight)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    constexpr uint32 kN = 64;
    constexpr float32 kSize = 100.0f;
    constexpr float32 kDt = 1.0f / 60.0f;
    // Gradient [10, 40]: the encode range is padded to [2.5, 47.5], so 60 cannot go in place and 35 can.
    constexpr float32 kBeyondRange = 60.0f;
    constexpr float32 kInRange = 35.0f;
    constexpr int32 kR0 = 40;
    constexpr int32 kR1 = 56;
    AssignTestGradient(kN);
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);

    HeldJobPool held;
    ECS::World world;
    auto e = CreateHeightFieldTerrainEntity(world, kSize, kSize);
    PhysicsInitSystem init;
    init.Update(world, kDt); // no pool yet: the first body builds in this update
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(e)->initialized);
    const BodyHandle body = world.GetComponent<PhysicsBody>(e)->body;
    world.SetJobSystem(&held.Pool);
    const float32 wc = SampleToWorld((kR0 + kR1) / 2, kN, kSize);
    pw.OptimizeBroadphase();
    const float32 groundBefore = SurfaceHeightAt(pw, wc, wc);

    SetTestRegionHeight(kBeyondRange, kR0, kR1);
    init.Update(world, kDt);
    SetTestRegionHeight(kInRange, kR0, kR1);
    init.Update(world, kDt);
    pw.OptimizeBroadphase();
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(e)->lastBuiltVersion, 1u)
        << "the small change went in place while a build was in flight";
    EXPECT_TRUE(world.GetComponent<PhysicsBody>(e)->body == body);
    EXPECT_NEAR(SurfaceHeightAt(pw, wc, wc), groundBefore, 0.5f);

    held.Release();
    ASSERT_TRUE(held.Drain());
    held.Hold();
    init.Update(world, kDt);
    pw.OptimizeBroadphase();
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(e)->lastBuiltVersion, 2u);
    EXPECT_NEAR(SurfaceHeightAt(pw, wc, wc), kBeyondRange, 0.5f);

    held.Release();
    ASSERT_TRUE(held.Drain());
    init.Update(world, kDt);
    pw.OptimizeBroadphase();
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(e)->lastBuiltVersion, 3u)
        << "the small change did not join the next build";
    EXPECT_NEAR(SurfaceHeightAt(pw, wc, wc), kInRange, 0.5f);
}

// Small and large changes that alternate, one per update, do not starve the large ones: each build lands,
// and the changes made while it ran join the next build. A box resting over the changes stays on the
// ground of each landed build.
TEST(Physics, AlternatingSmallAndLargeHeightFieldChangesLandEveryLargeOne)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    constexpr uint32 kN = 64;
    constexpr float32 kSize = 100.0f;
    constexpr float32 kDt = 1.0f / 60.0f;
    // Gradient [10, 40]: the encode range is padded to [2.5, 47.5], so 60 and more cannot go in place and 35 can.
    constexpr float32 kBeyondRange = 60.0f;
    constexpr float32 kInRange = 35.0f;
    constexpr int32 kR0 = 40;
    constexpr int32 kR1 = 56;
    constexpr int kCycles = 4;
    AssignTestGradient(kN);
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);

    HeldJobPool held;
    ECS::World world;
    auto e = CreateHeightFieldTerrainEntity(world, kSize, kSize);
    PhysicsInitSystem init;
    init.Update(world, kDt); // no pool yet: the first body builds in this update
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(e)->initialized);
    world.SetJobSystem(&held.Pool);
    held.Release();
    const float32 wc = SampleToWorld((kR0 + kR1) / 2, kN, kSize);
    pw.OptimizeBroadphase();
    const BodyHandle box = CreateRestingBox(pw, wc, SurfaceHeightAt(pw, wc, wc), wc);
    ASSERT_TRUE(box.IsValid());
    // The surface rays pass beside the box, inside the changed region.
    const float32 probe = wc + 3.0f;

    for (int cycle = 0; cycle < kCycles; ++cycle)
    {
        // The large change's build waits on the held pool, so it cannot land in the update that starts it.
        const float32 large = kBeyondRange + 2.0f * static_cast<float32>(cycle);
        ASSERT_TRUE(held.Drain());
        held.Hold();
        SetTestRegionHeight(large, kR0, kR1);
        init.Update(world, kDt);
        held.Release();
        ASSERT_TRUE(held.Drain());
        SetTestRegionHeight(kInRange, kR0, kR1);
        init.Update(world, kDt);
        pw.OptimizeBroadphase();
        EXPECT_NEAR(SurfaceHeightAt(pw, probe, probe), large, 0.5f) << "the large change of cycle " << cycle << " never collided";
        for (int step = 0; step < 60; ++step)
            pw.Step(kDt, 1);
        EXPECT_NEAR(pw.GetBodyTransform(box).position.Y, large + 0.5f, 0.1f)
            << "the box is not on the ground of the build that landed in cycle " << cycle;
    }

    for (int update = 0;
         update < 10 && world.GetComponent<HeightFieldColliderShape>(e)->lastBuiltVersion != s_HeightFieldTestVersion;
         ++update)
    {
        ASSERT_TRUE(held.Drain());
        init.Update(world, kDt);
    }
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(e)->lastBuiltVersion, s_HeightFieldTestVersion);
    pw.OptimizeBroadphase();
    EXPECT_NEAR(SurfaceHeightAt(pw, probe, probe), kInRange, 0.5f);
    for (int step = 0; step < 240; ++step)
        pw.Step(kDt, 1);
    EXPECT_NEAR(pw.GetBodyTransform(box).position.Y, kInRange + 0.5f, 0.1f) << "the box did not come down to the last ground";
}

// A raise builds on the pool and the ground goes back down while it runs. When the raise lands, a box
// resting on the old ground settles on the landed collider, not on the newer, lower samples, so it stays on
// top instead of falling through.
TEST(Physics, ALandingSettlesTheBodiesOnTheGroundOfTheLandedBuild)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();
    constexpr uint32 kN = 64;
    constexpr float32 kDt = 1.0f / 60.0f;
    s_HeightFieldTestSamples.assign(kN * kN, 10.0f);
    s_HeightFieldTestSampleCount = kN;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);

    HeldJobPool held;
    ECS::World world;
    auto e = CreateHeightFieldTerrainEntity(world, 100.0f, 100.0f);
    PhysicsInitSystem init;
    init.Update(world, kDt); // no pool yet: the first body builds in this update
    pw.OptimizeBroadphase();
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(e)->initialized);
    const BodyHandle box = CreateRestingBox(pw, 0.0f, 10.0f, 0.0f);
    ASSERT_TRUE(box.IsValid());

    world.SetJobSystem(&held.Pool);
    s_HeightFieldTestSamples.assign(kN * kN, 20.0f); // version 2: a large raise, its build waits
    ++s_HeightFieldTestVersion;
    init.Update(world, kDt);
    s_HeightFieldTestSamples.assign(kN * kN, 10.0f); // version 3: back down while the build runs
    ++s_HeightFieldTestVersion;
    init.Update(world, kDt);

    held.Release();
    ASSERT_TRUE(held.Drain());
    held.Hold();
    init.Update(world, kDt); // version 2 lands; version 3 starts
    pw.OptimizeBroadphase();
    ASSERT_EQ(world.GetComponent<HeightFieldColliderShape>(e)->lastBuiltVersion, 2u);
    EXPECT_NEAR(SurfaceHeightAt(pw, 3.0f, 3.0f), 20.0f, 0.5f);
    for (int step = 0; step < 60; ++step)
        pw.Step(kDt, 1);
    EXPECT_GT(pw.GetBodyTransform(box).position.Y, 19.0)
        << "the body was not settled on the collider that was swapped in";
    held.Release();
    ASSERT_TRUE(held.Drain());
}

// A build that runs while the physics world restarts (Play exit, then the next Play) is never used in the
// new world: the new world's body is built from the data as it is then.
TEST(Physics, AHeightFieldBuildFromAnEarlierPhysicsWorldIsNotUsed)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());

    constexpr uint32 kN = 32;
    constexpr float32 kDt = 1.0f / 60.0f;
    s_HeightFieldTestSamples.assign(kN * kN, 10.0f);
    s_HeightFieldTestSampleCount = kN;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);

    HeldJobPool held;
    ECS::World world;
    world.SetJobSystem(&held.Pool);
    auto e = CreateHeightFieldTerrainEntity(world, 100.0f, 100.0f);
    PhysicsInitSystem init;
    init.Update(world, kDt);

    PhysicsWorldService::Shutdown();
    PhysicsWorldService::Initialize(SmallDeterministicSettings(), nullptr);
    s_HeightFieldTestSamples.assign(kN * kN, 30.0f);
    ++s_HeightFieldTestVersion;
    held.Release();
    for (int update = 0; update < 10 && !world.GetComponent<PhysicsBody>(e)->initialized; ++update)
    {
        ASSERT_TRUE(held.Drain());
        init.Update(world, kDt);
    }
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(e)->initialized);
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(e)->lastBuiltVersion, 2u)
        << "the body was built from a build of the earlier physics world";
    PhysicsWorldService::Get().OptimizeBroadphase();
    EXPECT_NEAR(SurfaceHeightAt(PhysicsWorldService::Get(), 0.0f, 0.0f), 30.0f, 0.5f);
}

// A new heightfield collider whose build the pool refused (stopped pool) frees its key on the next
// update, so a subsequent update on a live pool builds and lands the body.
TEST(Physics, ARefusedNewHeightFieldBuildFreesItsCollider)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physicsWorld = PhysicsWorldService::Get();

    constexpr uint32 kSampleCount = 32;
    constexpr float32 kDeltaTime = 1.0f / 60.0f;
    constexpr float32 kHeight = 14.0f;
    s_HeightFieldTestSamples.assign(kSampleCount * kSampleCount, kHeight);
    s_HeightFieldTestSampleCount = kSampleCount;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);

    JobSystem::WorkStealingThreadPool closedPool(1);
    closedPool.Shutdown();
    HeldJobPool livePool;
    livePool.Release();

    ECS::World world;
    world.SetJobSystem(&closedPool);
    const ECS::EntityHandle terrainEntity = CreateHeightFieldTerrainEntity(world, 100.0f, 100.0f);
    PhysicsInitSystem init;
    init.Update(world, kDeltaTime);
    ASSERT_FALSE(world.GetComponent<PhysicsBody>(terrainEntity)->initialized)
        << "a stopped pool cannot build the heightfield";

    world.SetJobSystem(&livePool.Pool);
    init.Update(world, kDeltaTime);
    ASSERT_TRUE(livePool.Drain());
    init.Update(world, kDeltaTime);

    ASSERT_TRUE(world.GetComponent<PhysicsBody>(terrainEntity)->initialized)
        << "the refused build kept the collider stuck pending";
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(terrainEntity)->lastBuiltVersion, 1u);
    physicsWorld.OptimizeBroadphase();
    EXPECT_NEAR(SurfaceHeightAt(physicsWorld, 0.0f, 0.0f), kHeight, 0.5f);
}

// A rebuild the pool refused (stopped pool) frees its collider on the next update: the collider
// accepts both an in-place update and a subsequent rebuild on a live pool.
TEST(Physics, ARefusedHeightFieldRebuildFreesItsColliderForInPlaceAndRebuild)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physicsWorld = PhysicsWorldService::Get();

    constexpr uint32 kSampleCount = 64;
    constexpr float32 kTerrainSize = 100.0f;
    constexpr float32 kDeltaTime = 1.0f / 60.0f;
    // Gradient [10, 40]: encode range pads to [2.5, 47.5], so 60 forces a rebuild and 35 fits in place.
    constexpr float32 kBeyondRange = 60.0f;
    constexpr float32 kInRange = 35.0f;
    constexpr int32 kRegionStart = 40;
    constexpr int32 kRegionEnd = 56;
    AssignTestGradient(kSampleCount);
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);

    JobSystem::WorkStealingThreadPool closedPool(1);
    closedPool.Shutdown();
    HeldJobPool livePool;
    livePool.Release();

    ECS::World world;
    const ECS::EntityHandle terrainEntity = CreateHeightFieldTerrainEntity(world, kTerrainSize, kTerrainSize);
    PhysicsInitSystem init;
    init.Update(world, kDeltaTime); // No pool yet: the initial body builds synchronously.
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(terrainEntity)->initialized);
    const BodyHandle initialBody = world.GetComponent<PhysicsBody>(terrainEntity)->body;
    const float32 probeCoord = SampleToWorld((kRegionStart + kRegionEnd) / 2, kSampleCount, kTerrainSize);

    // Out-of-range edit triggers a rebuild that the stopped pool refuses.
    world.SetJobSystem(&closedPool);
    SetTestRegionHeight(kBeyondRange, kRegionStart, kRegionEnd);
    init.Update(world, kDeltaTime);
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(terrainEntity)->lastBuiltVersion, 1u);

    // The next update frees the collider, so an in-range edit updates the body in place.
    world.SetJobSystem(&livePool.Pool);
    SetTestRegionHeight(kInRange, kRegionStart, kRegionEnd);
    init.Update(world, kDeltaTime);
    physicsWorld.OptimizeBroadphase();
    EXPECT_TRUE(world.GetComponent<PhysicsBody>(terrainEntity)->body == initialBody)
        << "the in-range edit should update in place after the refused build frees its key";
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(terrainEntity)->lastBuiltVersion, 3u)
        << "the refused rebuild blocked subsequent in-place updates";
    EXPECT_NEAR(SurfaceHeightAt(physicsWorld, probeCoord, probeCoord), kInRange, 0.5f);

    // Refuse another out-of-range rebuild on the stopped pool, then switch to the live pool and rebuild.
    world.SetJobSystem(&closedPool);
    SetTestRegionHeight(kBeyondRange, kRegionStart, kRegionEnd);
    init.Update(world, kDeltaTime);
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(terrainEntity)->lastBuiltVersion, 3u);

    world.SetJobSystem(&livePool.Pool);
    init.Update(world, kDeltaTime);
    ASSERT_TRUE(livePool.Drain());
    init.Update(world, kDeltaTime);
    physicsWorld.OptimizeBroadphase();
    EXPECT_FALSE(world.GetComponent<PhysicsBody>(terrainEntity)->body == initialBody)
        << "the collider never rebuilt after the refused rebuild";
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(terrainEntity)->lastBuiltVersion, 4u);
    EXPECT_NEAR(SurfaceHeightAt(physicsWorld, probeCoord, probeCoord), kBeyondRange, 0.5f);
}

// Disabling a collider while its build is in flight aborts that build so re-enabling it later
// builds from the current provider data instead of landing the stale shape.
TEST(Physics, AnUnvisitedHeightFieldColliderAbortsItsInFlightBuild)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::PhysicsCollider;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physicsWorld = PhysicsWorldService::Get();

    constexpr uint32 kSampleCount = 32;
    constexpr float32 kDeltaTime = 1.0f / 60.0f;
    constexpr float32 kInitialHeight = 10.0f;
    constexpr float32 kUpdatedHeight = 30.0f;
    s_HeightFieldTestSamples.assign(kSampleCount * kSampleCount, kInitialHeight);
    s_HeightFieldTestSampleCount = kSampleCount;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);

    HeldJobPool heldPool;
    ECS::World world;
    world.SetJobSystem(&heldPool.Pool);
    const ECS::EntityHandle terrainEntity = CreateHeightFieldTerrainEntity(world, 100.0f, 100.0f);
    PhysicsInitSystem init;
    init.Update(world, kDeltaTime);
    ASSERT_FALSE(world.GetComponent<PhysicsBody>(terrainEntity)->initialized);

    // Disable the collider for one update so the gather skips it and aborts its in-flight build.
    ECS::Entity(&world, terrainEntity).SetEnabled<PhysicsCollider>(false);
    init.Update(world, kDeltaTime);

    s_HeightFieldTestSamples.assign(kSampleCount * kSampleCount, kUpdatedHeight);
    ++s_HeightFieldTestVersion;
    heldPool.Release();
    ASSERT_TRUE(heldPool.Drain());

    // Hold the pool again before re-enabling so only an un-aborted first build could land here.
    heldPool.Hold();
    ECS::Entity(&world, terrainEntity).SetEnabled<PhysicsCollider>(true);
    init.Update(world, kDeltaTime);
    EXPECT_FALSE(world.GetComponent<PhysicsBody>(terrainEntity)->initialized)
        << "the aborted build landed after the collider was re-enabled";

    heldPool.Release();
    ASSERT_TRUE(heldPool.Drain());
    init.Update(world, kDeltaTime);
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(terrainEntity)->initialized);
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(terrainEntity)->lastBuiltVersion, 2u);
    physicsWorld.OptimizeBroadphase();
    EXPECT_NEAR(SurfaceHeightAt(physicsWorld, 0.0f, 0.0f), kUpdatedHeight, 0.5f);
}

// Clearing the ECS world moves its lifecycle reset generation while a heightfield build is in flight;
// the system discards that build even when the reset world reuses the same entity handle.
TEST(Physics, AWorldResetAbortsAnInFlightHeightFieldBuild)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physicsWorld = PhysicsWorldService::Get();

    constexpr uint32 kSampleCount = 32;
    constexpr float32 kDeltaTime = 1.0f / 60.0f;
    constexpr float32 kInitialHeight = 10.0f;
    constexpr float32 kUpdatedHeight = 30.0f;
    s_HeightFieldTestSamples.assign(kSampleCount * kSampleCount, kInitialHeight);
    s_HeightFieldTestSampleCount = kSampleCount;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);

    HeldJobPool heldPool;
    ECS::World world;
    world.SetJobSystem(&heldPool.Pool);
    const ECS::EntityHandle initialEntity = CreateHeightFieldTerrainEntity(world, 100.0f, 100.0f);
    PhysicsInitSystem init;
    init.Update(world, kDeltaTime);
    ASSERT_FALSE(world.GetComponent<PhysicsBody>(initialEntity)->initialized);

    const uint64 resetGenerationBefore = world.GetLifecycleResetGeneration();
    world.Clear();
    ASSERT_NE(world.GetLifecycleResetGeneration(), resetGenerationBefore);

    const ECS::EntityHandle resetEntity = CreateHeightFieldTerrainEntity(world, 100.0f, 100.0f);
    ASSERT_EQ(resetEntity, initialEntity);

    s_HeightFieldTestSamples.assign(kSampleCount * kSampleCount, kUpdatedHeight);
    ++s_HeightFieldTestVersion;
    heldPool.Release();
    ASSERT_TRUE(heldPool.Drain());

    // Hold the pool again before updating so only the pre-reset build could land here.
    heldPool.Hold();
    init.Update(world, kDeltaTime);
    EXPECT_FALSE(world.GetComponent<PhysicsBody>(resetEntity)->initialized)
        << "the build from before the world reset landed on the reset world";

    heldPool.Release();
    ASSERT_TRUE(heldPool.Drain());
    init.Update(world, kDeltaTime);
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(resetEntity)->initialized);
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(resetEntity)->lastBuiltVersion, 2u);
    physicsWorld.OptimizeBroadphase();
    EXPECT_NEAR(SurfaceHeightAt(physicsWorld, 0.0f, 0.0f), kUpdatedHeight, 0.5f);
}

// Updating while no physics world exists drops the scratch and aborts in-flight heightfield builds,
// so restarting the physics world service does not land the old build.
TEST(Physics, AShutDownPhysicsWorldAbortsAnInFlightHeightFieldBuild)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());

    constexpr uint32 kSampleCount = 32;
    constexpr float32 kDeltaTime = 1.0f / 60.0f;
    constexpr float32 kInitialHeight = 10.0f;
    constexpr float32 kUpdatedHeight = 30.0f;
    s_HeightFieldTestSamples.assign(kSampleCount * kSampleCount, kInitialHeight);
    s_HeightFieldTestSampleCount = kSampleCount;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);

    HeldJobPool heldPool;
    ECS::World world;
    world.SetJobSystem(&heldPool.Pool);
    const ECS::EntityHandle terrainEntity = CreateHeightFieldTerrainEntity(world, 100.0f, 100.0f);
    PhysicsInitSystem init;
    init.Update(world, kDeltaTime);
    ASSERT_FALSE(world.GetComponent<PhysicsBody>(terrainEntity)->initialized);

    // Shut the physics world service down and tick with no physics world to drop the scratch.
    PhysicsWorldService::Shutdown();
    init.Update(world, kDeltaTime);

    s_HeightFieldTestSamples.assign(kSampleCount * kSampleCount, kUpdatedHeight);
    ++s_HeightFieldTestVersion;
    heldPool.Release();
    ASSERT_TRUE(heldPool.Drain());

    PhysicsWorldService::Initialize(SmallDeterministicSettings(), nullptr);
    // Hold the pool again before updating so only an un-aborted pre-shutdown build could land here.
    heldPool.Hold();
    init.Update(world, kDeltaTime);
    EXPECT_FALSE(world.GetComponent<PhysicsBody>(terrainEntity)->initialized)
        << "the build from before physics world shutdown landed";

    heldPool.Release();
    ASSERT_TRUE(heldPool.Drain());
    init.Update(world, kDeltaTime);
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(terrainEntity)->initialized);
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(terrainEntity)->lastBuiltVersion, 2u);
    PhysicsWorldService::Get().OptimizeBroadphase();
    EXPECT_NEAR(SurfaceHeightAt(PhysicsWorldService::Get(), 0.0f, 0.0f), kUpdatedHeight, 0.5f);
}

// ============================================================================
// E6: per-tile terrain colliders
// ============================================================================

namespace
{
// Two independent "tiles" backed by file statics, addressed by dataHandle
// (1 -> tile 0, 2 -> tile 1), as the terrain's page bodies are: each tile is
// one collider entity + one body, and an edit bumps only its own version +
// region so PhysicsInit updates only that tile's body.
struct TileProbe
{
    std::vector<GameEngine::float32> Samples;
    GameEngine::uint32 Count = 0;
    GameEngine::uint64 Version = 0;
    bool HasRegion = false;
    GameEngine::Mathematics::RectInt Region; // X and Width on the x axis, Y and Height on the z axis
};
TileProbe s_TileProbes[2];

GameEngine::PhysicsECS::HeightFieldData PerTileTestProvider(GameEngine::uint32 handle,
                                                            GameEngine::uint32 /*generation*/,
                                                            GameEngine::uint64 sinceVersion)
{
    if (handle < 1 || handle > 2)
        return {};
    const TileProbe& t = s_TileProbes[handle - 1];
    GameEngine::PhysicsECS::HeightFieldData d;
    d.samples = t.Samples.data();
    d.sampleCount = t.Count;
    d.version = t.Version;
    if (t.HasRegion && sinceVersion < t.Version)
    {
        d.hasRegion = true;
        d.regionMinX = t.Region.X;
        d.regionMinZ = t.Region.Y;
        d.regionMaxX = t.Region.Right();
        d.regionMaxZ = t.Region.Bottom();
    }
    return d;
}

GameEngine::ECS::EntityHandle CreateTileColliderEntity(GameEngine::ECS::World& world,
                                                       GameEngine::uint32 dataHandle,
                                                       GameEngine::float32 sizeXZ,
                                                       GameEngine::float32 heightScale,
                                                       GameEngine::float32 cx,
                                                       GameEngine::float32 cy,
                                                       GameEngine::float32 cz)
{
    using namespace GameEngine;
    auto e = world.CreateEntity();
    Components::Transform t{};
    t.Position = Mathematics::WorldPosition{cx, cy, cz};
    Components::WorldTransform wt{};
    wt.Position = t.Position;
    world.AddComponentImmediate<Components::Transform>(e, t);
    world.AddComponentImmediate<Components::WorldTransform>(e, wt);
    Components::PhysicsCollider collider{};
    collider.layer = Physics::Layers::Static;
    world.AddComponentImmediate<Components::PhysicsCollider>(e, collider);
    Components::HeightFieldColliderShape hf{};
    hf.dataHandle = dataHandle;
    hf.sizeX = sizeXZ;
    hf.sizeZ = sizeXZ;
    hf.heightScale = heightScale;
    world.AddComponentImmediate<Components::HeightFieldColliderShape>(e, hf);
    Components::PhysicsBody body{};
    body.motionType = Physics::MotionType::Static;
    world.AddComponentImmediate<Components::PhysicsBody>(e, body);
    return e;
}
} // namespace

// Mutation-verified per-body collider updates: two tiles = two bodies. Lowering the
// ground under a sleeping body over tile 1 must wake that body and update ONLY
// tile 1's collider in place — tile 0's body is untouched. heightScale != 1
// (scale = 1 hides the offset.y + scale.y*raw mapping).
TEST(Physics, TiledColliderEditUpdatesAndWakesOnlyEditedTile)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    constexpr uint32 kN = 64;
    constexpr float32 kSize = 100.0f;
    constexpr float32 kScale = 2.0f;        // heightScale != 1
    constexpr float32 kDt = 1.0f / 60.0f;
    constexpr float32 kSurfaceRaw = 15.0f;  // world surface = 15 * 2 = 30
    constexpr float32 kLoweredRaw = 6.0f;   // world 12

    for (TileProbe& t : s_TileProbes)
    {
        t.Samples.assign(kN * kN, kSurfaceRaw);
        for (uint32 x = 0; x < kN; ++x)
            t.Samples[x] = 5.0f; // one low row so the encode range has a real span
        t.Count = kN;
        t.Version = 1;
        t.HasRegion = false;
    }
    ScopedHeightFieldProvider providerGuard(&PerTileTestProvider);

    ECS::World world;
    // Tile 0 at x=-50 (spans [-100,0]), tile 1 at x=+50 (spans [0,100]) — disjoint.
    const auto tile0 = CreateTileColliderEntity(world, /*handle*/ 1, kSize, kScale, -50.0f, 0.0f, 0.0f);
    const auto tile1 = CreateTileColliderEntity(world, /*handle*/ 2, kSize, kScale, 50.0f, 0.0f, 0.0f);

    PhysicsInitSystem init;
    init.Update(world, kDt);
    pw.OptimizeBroadphase();

    const auto* pb0 = world.GetComponent<PhysicsBody>(tile0);
    const auto* pb1 = world.GetComponent<PhysicsBody>(tile1);
    ASSERT_TRUE(pb0->initialized);
    ASSERT_TRUE(pb1->initialized);
    const BodyHandle body0 = pb0->body;
    const BodyHandle body1 = pb1->body;
    EXPECT_FALSE(body0 == body1) << "each tile must get its own body";

    // A box asleep on tile 1's surface (world x=50).
    BoxShapeDef boxDef{};
    boxDef.halfExtents = Vector3(0.5f, 0.5f, 0.5f);
    const ShapeHandle boxShape = pw.CreateShape(boxDef);
    BodySettings boxSettings{};
    boxSettings.shape = boxShape;
    boxSettings.motionType = MotionType::Dynamic;
    boxSettings.layer = Layers::Dynamic;
    boxSettings.mass = 1.0f;
    boxSettings.position = WorldPosition{50.0, kSurfaceRaw * kScale + 0.5f, 0.0};
    boxSettings.startAwake = false;
    const BodyHandle box = pw.CreateBody(boxSettings);
    ASSERT_TRUE(box.IsValid());

    for (int i = 0; i < 30; ++i)
        pw.Step(kDt, 1);
    ASSERT_NEAR(pw.GetBodyTransform(box).position.Y, kSurfaceRaw * kScale + 0.5f, 0.01f)
        << "Sanity: the asleep box must not move on its own";

    const uint64 tile0VersionBefore =
        world.GetComponent<HeightFieldColliderShape>(tile0)->lastBuiltVersion;

    // Lower a region of tile 1 only (box at x=50 -> tile-local sample ~31.5).
    constexpr int32 kR0 = 24, kR1 = 40;
    for (int32 z = kR0; z < kR1; ++z)
        for (int32 x = kR0; x < kR1; ++x)
            s_TileProbes[1].Samples[static_cast<size_t>(z) * kN + x] = kLoweredRaw;
    ++s_TileProbes[1].Version;
    s_TileProbes[1].HasRegion = true;
    s_TileProbes[1].Region = Mathematics::RectInt{kR0, kR0, kR1 - kR0, kR1 - kR0};

    init.Update(world, kDt);

    // Tile 1 updated in place (same body, version advanced); tile 0 untouched.
    EXPECT_TRUE(world.GetComponent<PhysicsBody>(tile1)->body == body1)
        << "tile 1 must update in place, not rebuild";
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(tile1)->lastBuiltVersion,
              s_TileProbes[1].Version);
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(tile0)->lastBuiltVersion,
              tile0VersionBefore) << "an edit over tile 1 must not touch tile 0's collider";
    EXPECT_TRUE(world.GetComponent<PhysicsBody>(tile0)->body == body0);

    // The sleeping box woke and falls to the lowered ground.
    for (int i = 0; i < 180; ++i)
        pw.Step(kDt, 1);
    const double finalY = pw.GetBodyTransform(box).position.Y;
    EXPECT_LT(finalY, kSurfaceRaw * kScale - 5.0f)
        << "the box never woke after tile 1 was lowered (ActivateBodiesInAABB missing?)";
    EXPECT_NEAR(finalY, kLoweredRaw * kScale + 0.5f, 1.5f);
}

namespace
{
struct InPlaceDigUnderABox
{
    bool InPlace = false;
    double RestedAboveGround = 0.0;
    double AfterDigAboveGround = 0.0;
};

// Rests a 1 m box on flat ground of sampleCount samples a side, digs a 16 x 16 sample block under it
// 1 m deep, and steps 3 s. The heights are of the box center over the sampled surface, before and
// after the dig. A box on the ground is 0.5 m over it.
InPlaceDigUnderABox RestABoxThenDigUnderItInPlace(GameEngine::uint32 sampleCount)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    using namespace GameEngine::PhysicsECS;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;

    constexpr float32 kSize = 100.0f;
    constexpr float32 kDt = 1.0f / 60.0f;
    constexpr float32 kSurface = 30.0f;
    constexpr float32 kDug = 29.0f;
    constexpr int32 kHalfDig = 8;
    constexpr int kSettleSteps = 120;
    constexpr int kAfterDigSteps = 180;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    auto& pw = PhysicsWorldService::Get();

    // One low row gives the shape an encode range of [5, 35], which admits the dug height.
    s_HeightFieldTestSamples.assign(static_cast<size_t>(sampleCount) * sampleCount, kSurface);
    for (uint32 x = 0; x < sampleCount; ++x)
        s_HeightFieldTestSamples[x] = 10.0f;
    s_HeightFieldTestSampleCount = sampleCount;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);

    ECS::World world;
    const ECS::EntityHandle e = CreateHeightFieldTerrainEntity(world, kSize, kSize);
    PhysicsInitSystem init;
    init.Update(world, kDt);
    const BodyHandle terrainBody = world.GetComponent<PhysicsBody>(e)->body;

    const int32 center = static_cast<int32>(sampleCount / 2);
    const float32 boxXZ = SampleToWorld(static_cast<uint32>(center), sampleCount, kSize);
    BoxShapeDef boxDef{};
    boxDef.halfExtents = Vector3(0.5f, 0.5f, 0.5f);
    BodySettings boxSettings{};
    boxSettings.shape = pw.CreateShape(boxDef);
    boxSettings.motionType = MotionType::Dynamic;
    boxSettings.layer = Layers::Dynamic;
    boxSettings.mass = 1.0f;
    boxSettings.position = WorldPosition{boxXZ, kSurface + 0.6f, boxXZ};
    const BodyHandle box = pw.CreateBody(boxSettings);
    for (int i = 0; i < kSettleSteps; ++i)
        pw.Step(kDt, 1);

    InPlaceDigUnderABox result;
    result.RestedAboveGround = pw.GetBodyTransform(box).position.Y - kSurface;

    const int32 r0 = center - kHalfDig;
    const int32 r1 = center + kHalfDig;
    for (int32 z = r0; z < r1; ++z)
        for (int32 x = r0; x < r1; ++x)
            s_HeightFieldTestSamples[static_cast<size_t>(z) * sampleCount + x] = kDug;
    ++s_HeightFieldTestVersion;
    s_HeightFieldTestHasRegion = true;
    s_HeightFieldTestRegion = Mathematics::RectInt{r0, r0, r1 - r0, r1 - r0};
    init.Update(world, kDt);
    result.InPlace = world.GetComponent<PhysicsBody>(e)->body == terrainBody &&
                     world.GetComponent<HeightFieldColliderShape>(e)->lastBuiltVersion == s_HeightFieldTestVersion;

    for (int i = 0; i < kAfterDigSteps; ++i)
        pw.Step(kDt, 1);
    result.AfterDigAboveGround = pw.GetBodyTransform(box).position.Y - kDug;
    return result;
}
} // namespace

// A page collider has 129 samples a side: 65 blocks, a count that is not a power of two. After an
// in-place dig the box must fall onto the dug ground and stay on it, not fall through.
TEST(Physics, ABoxAtRestStaysOnTheGroundAfterAnInPlaceDigUnderItOn129Samples)
{
    const InPlaceDigUnderABox dig = RestABoxThenDigUnderItInPlace(129);
    ASSERT_NEAR(dig.RestedAboveGround, 0.5, 0.05) << "the box must rest on the ground before the dig";
    ASSERT_TRUE(dig.InPlace) << "the dig must update the collider in place, not rebuild it";
    EXPECT_NEAR(dig.AfterDigAboveGround, 0.5, 0.05) << "the box fell through the ground after the in-place dig";
}

// 128 samples a side make 64 blocks, a power of two. This is the control: it passes on both library
// versions, so a failure at 129 samples comes from the block count.
TEST(Physics, ABoxAtRestStaysOnTheGroundAfterAnInPlaceDigUnderItOn128Samples)
{
    const InPlaceDigUnderABox dig = RestABoxThenDigUnderItInPlace(128);
    ASSERT_NEAR(dig.RestedAboveGround, 0.5, 0.05) << "the box must rest on the ground before the dig";
    ASSERT_TRUE(dig.InPlace) << "the dig must update the collider in place, not rebuild it";
    EXPECT_NEAR(dig.AfterDigAboveGround, 0.5, 0.05) << "the box fell through the ground after the in-place dig";
}

namespace
{
// A single (untiled) terrain of 64 x 64 m, flat at the height 0.
GameEngine::ECS::EntityHandle CreateFlatPlanarTerrain(GameEngine::ECS::World& world)
{
    using namespace GameEngine;
    namespace TE = GameEngine::TerrainECS;

    Terrain::TerrainConfig config{};
    config.HeightmapWidth = config.HeightmapHeight = 33;
    config.WorldSizeX = config.WorldSizeZ = 64.0f;
    config.HeightScale = 16.0f;
    config.LODLevels = 2;
    const TE::TerrainHandle data = TE::TerrainService::Get().CreateTerrain(config);
    TE::TerrainData* terrainData = TE::TerrainService::Get().GetTerrainData(data);
    EXPECT_NE(terrainData, nullptr);
    if (terrainData)
        terrainData->MarkFullDirty();

    const ECS::EntityHandle entity = world.CreateEntity();
    Components::Terrain tc{};
    tc.SizeX = tc.SizeZ = 64.0f;
    tc.HeightScale = 16.0f;
    tc.TerrainDataHandle = data.Index;
    tc.TerrainDataGeneration = data.Generation;
    world.AddComponentImmediate<Components::Terrain>(entity, tc);
    world.AddComponentImmediate<Components::WorldTransform>(entity, Components::WorldTransform{});
    return entity;
}
} // namespace

// A single (untiled) terrain's collider is queued with its shape in one flush; the shape's
// required PhysicsCollider default must not replace the provisioned one.
TEST(Physics, PlanarTerrainColliderKeepsTheStaticLayer)
{
    using namespace GameEngine;
    using GameEngine::Components::PhysicsCollider;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    const ECS::EntityHandle entity = CreateFlatPlanarTerrain(world);

    TerrainECS::TerrainPhysicsSystem terrainPhysics;
    terrainPhysics.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();

    const auto* collider = world.GetComponent<PhysicsCollider>(entity);
    ASSERT_NE(collider, nullptr);
    EXPECT_EQ(collider->layer, Physics::Layers::Static);
}

TEST(Physics, ABoxAsleepOnATerrainFallsWhenTheTerrainLosesItsData)
{
    using namespace GameEngine;
    constexpr float32 kDt = 1.0f / 60.0f;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    const ECS::EntityHandle entity = CreateFlatPlanarTerrain(world);
    Physics::PhysicsWorld& pw = PhysicsECS::PhysicsWorldService::Get();
    TerrainECS::TerrainPhysicsSystem terrainPhysics;
    PhysicsECS::PhysicsInitSystem init;
    const auto frame = [&]
    {
        terrainPhysics.Update(world, kDt);
        world.ProcessCommands();
        init.Update(world, kDt);
        pw.Step(kDt);
    };
    frame();
    const auto* body = world.GetComponent<Components::PhysicsBody>(entity);
    ASSERT_TRUE(body && body->initialized) << "the terrain must have its body";
    const Physics::BodyHandle box = CreateRestingBox(pw, 3.0f, 0.0f, 5.0f);
    frame();
    ASSERT_NEAR(pw.GetBodyTransform(box).position.Y, 0.5, 0.01) << "the box must sleep on the ground";

    auto* terrain = world.GetComponentForWrite<Components::Terrain>(entity);
    terrain->TerrainDataHandle = 0;
    terrain->TerrainDataGeneration = 0;
    for (int i = 0; i < 60; ++i)
        frame();
    EXPECT_LT(pw.GetBodyTransform(box).position.Y, -3.0) << "the box stayed in the air where the ground was";
}

// ---- Paged terrain colliders: one body per finest page inside a CPU window (design page-streaming D3) ----

namespace
{
namespace PagedTE = GameEngine::TerrainECS;

// Hands `world`'s ground points to `pages`, as the extraction does before its page requests.
void SetGroundPointsOf(GameEngine::ECS::World& world, PagedTE::TerrainPages& pages)
{
    PagedTE::GroundPoints points;
    points.Gather(world);
    pages.SetGroundPoints(points.List());
}

// A paged terrain at 1 m on an entity, by default 2048 x 1024 m (16 x 8 level-0 pages, more than one
// tile's pages: colliders only in the windows), its two tiles loaded at Full as well: the oracle's
// heights, which the page bodies do not read. Frame drives the terrain's height pages as the
// extraction does (the ground points' windows, the request, the update), then TerrainPhysicsSystem
// and the flush.
class PagedColliderTerrain
{
public:
    explicit PagedColliderTerrain(GameEngine::ECS::World& world, GameEngine::float32 sizeX = 2048.0f,
                                  GameEngine::float32 sizeZ = 1024.0f)
        : Paged(PagedTE::Test::CreatePagedTiledTerrain(PagedTE::TerrainService::Get(), sizeX, sizeZ, 64.0f))
    {
        using namespace GameEngine;
        PagedTE::TerrainService& service = PagedTE::TerrainService::Get();
        for (int32 x = 0; x < 2; ++x)
        {
            PagedTE::TerrainTileData* tile = service.LoadTile(Paged.Tiled, PagedTE::TileCoord{x, 0});
            tile->LodState = PagedTE::TileLodState::Full;
            tile->MarkFullDirty();
        }
        Entity = world.CreateEntity();
        world.AddComponentImmediate<Components::Terrain>(Entity, Paged.Component);
        world.AddComponentImmediate<Components::WorldTransform>(Entity, Components::WorldTransform{});
    }

    // The world point of terrain-local meters (x, z) from the footprint's minimum corner.
    GameEngine::Mathematics::Vector3 At(GameEngine::float32 x, GameEngine::float32 z) const
    {
        return {Paged.Request.Shape.Corner.Float32X() + x, 10.0f, Paged.Request.Shape.Corner.Float32Z() + z};
    }

    // Frames with one camera at `camera` until `pages` page colliders exist (the window pages land
    // on jobs). False when they never do.
    bool ProvisionUntil(GameEngine::ECS::World& world, PagedTE::TerrainPhysicsSystem& system,
                        const GameEngine::Mathematics::Vector3& camera, int pages)
    {
        for (int attempt = 0; attempt < 2000; ++attempt)
        {
            Frame(world, system, camera);
            if (CountPageColliders(world) == pages)
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }

    void Frame(GameEngine::ECS::World& world, PagedTE::TerrainPhysicsSystem& system,
               const GameEngine::Mathematics::Vector3& camera, GameEngine::float32 seconds = 1.0f / 60.0f)
    {
        StreamPages(world, camera);
        system.Update(world, seconds);
        world.ProcessCommands();
    }

    // One frame of the height pages alone: the windows the next TerrainPhysicsSystem update reads.
    void StreamPages(GameEngine::ECS::World& world, const GameEngine::Mathematics::Vector3& camera)
    {
        PagedTE::TerrainPages& pages = PagedTE::TerrainService::Get().GetTerrainPages();
        SetGroundPointsOf(world, pages);
        const GameEngine::Mathematics::WorldPosition eye = GameEngine::Mathematics::WorldPosition::FromVector3(camera);
        pages.Request(Paged.Request, {&eye, 1}, View());
        pages.Update(m_Frame++, 1.0f / 60.0f, false, 2);
    }

    // Frames of the height pages alone with one camera at `camera` until every page of the CPU window
    // is on the CPU at level 0. The window pages land on jobs, not all in one frame. False when they
    // never do.
    bool StreamPagesUntilTheWindowLands(GameEngine::ECS::World& world, const GameEngine::Mathematics::Vector3& camera)
    {
        for (int attempt = 0; attempt < 2000; ++attempt)
        {
            StreamPages(world, camera);
            if (WindowIsOnTheCpu())
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }

    // True when the CPU window has pages and the level-0 heights of each are on the CPU.
    bool WindowIsOnTheCpu() const
    {
        return PagedTE::Test::CpuWindowIsFinest(PagedTE::TerrainService::Get(), Paged);
    }

    static PagedTE::PageLevelView View()
    {
        return PagedTE::MakePageLevelView(PagedTE::kPageLevelReferenceRows, 1.0f, 11.0f);
    }

    static int CountPageColliders(GameEngine::ECS::World& world)
    {
        int count = 0;
        world.Query<GameEngine::ECS::Read<GameEngine::Components::TerrainPageCollider>>().Each(
            [&count](const GameEngine::Components::TerrainPageCollider&) { ++count; });
        return count;
    }

    static GameEngine::ECS::EntityHandle FindPageCollider(GameEngine::ECS::World& world, GameEngine::uint32 pageX,
                                                         GameEngine::uint32 pageZ)
    {
        GameEngine::ECS::EntityHandle found{};
        world.Query<GameEngine::ECS::Read<GameEngine::Components::TerrainPageCollider>>().Each(
            [&](GameEngine::ECS::EntityHandle entity, const GameEngine::Components::TerrainPageCollider& tag) {
                if (tag.PageX == pageX && tag.PageZ == pageZ)
                    found = entity;
            });
        return found;
    }

    PagedTE::Test::PagedTiledTerrain Paged;
    GameEngine::ECS::EntityHandle Entity{};

private:
    GameEngine::uint64 m_Frame = 1;
};

// A dynamic body entity at world (x, 0, z): a ground point, so it opens a CPU window.
GameEngine::ECS::EntityHandle AddDynamicBody(GameEngine::ECS::World& world, const GameEngine::Mathematics::Vector3& at)
{
    using namespace GameEngine;
    Components::PhysicsBody body{};
    body.motionType = Physics::MotionType::Dynamic;
    Components::WorldTransform transform{};
    transform.Position.X = at.x;
    transform.Position.Z = at.z;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, body);
    world.AddComponentImmediate(entity, transform);
    return entity;
}

// A downward ray at world (x, z): the height it meets, or false.
bool GroundUnder(GameEngine::float32 x, GameEngine::float32 z, GameEngine::float32& outY)
{
    using namespace GameEngine::Physics;
    RayCastQuery q{};
    q.origin = {x, 10000.0f, z};
    q.direction = Vector3(0.0f, -1.0f, 0.0f);
    q.maxDistance = 20000.0f;
    RayCastResult hit{};
    if (!GameEngine::PhysicsECS::PhysicsWorldService::Get().RayCast(q, hit) || !hit.HasHit())
        return false;
    outY = static_cast<GameEngine::float32>(hit.hitPoint.Y);
    return true;
}

// Every page collider stands at its page's centre, and a downward ray inside a window page meets the
// height the terrain's query answers there (the ground the renderer draws from the same pages).
void ExpectPageCollidersUnderTheirPages(GameEngine::ECS::World& world, const PagedColliderTerrain& terrain)
{
    using namespace GameEngine;
    using GameEngine::Components::TerrainPageCollider;
    using GameEngine::Components::WorldTransform;

    int colliders = 0;
    world.Query<ECS::Read<TerrainPageCollider>, ECS::Read<WorldTransform>>().Each(
        [&](const TerrainPageCollider& tag, const WorldTransform& transform) {
            ++colliders;
            const Mathematics::Vector3 centre = terrain.At((static_cast<float32>(tag.PageX) + 0.5f) * 128.0f,
                                                           (static_cast<float32>(tag.PageZ) + 0.5f) * 128.0f);
            EXPECT_DOUBLE_EQ(transform.Position.X, centre.x) << "page " << tag.PageX;
            EXPECT_DOUBLE_EQ(transform.Position.Z, centre.z) << "page " << tag.PageZ;
        });
    EXPECT_EQ(colliders, 4);

    const Mathematics::Vector3 point = terrain.At(330.5f, 270.25f);
    PagedTE::SurfaceHeightSample drawn;
    ASSERT_TRUE(PagedTE::TerrainService::Get()
                    .SurfaceQuery(terrain.Paged.Component, Components::WorldTransform{})
                    .SampleHeight(Mathematics::WorldPosition::FromVector3(point), PagedTE::SurfaceHeightPolicy::RequireFinest, drawn));
    float32 y = 0.0f;
    ASSERT_TRUE(GroundUnder(point.x, point.z, y)) << "no collider under (" << point.x << ", " << point.z << ")";
    EXPECT_NEAR(y, drawn.Height, 0.5f) << "the collider there is not the page's ground";
}
} // namespace

// The camera at local (300, 300) keeps pages 1..2 x 1..2 on the CPU (its window): each gets one
// built body and no other page does.
TEST(Physics, PagedTerrainGetsABodyPerWindowPageAndNoneOutside)
{
    using namespace GameEngine;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::TerrainPageCollider;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    ASSERT_TRUE(terrain.ProvisionUntil(world, terrainPhysics, terrain.At(300.0f, 300.0f), 4));
    PhysicsECS::PhysicsInitSystem init;
    init.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();

    world.Query<ECS::Read<TerrainPageCollider>, ECS::Read<PhysicsBody>>().Each(
        [](const TerrainPageCollider& tag, const PhysicsBody& body) {
            EXPECT_TRUE(tag.PageX == 1u || tag.PageX == 2u) << tag.PageX;
            EXPECT_TRUE(tag.PageZ == 1u || tag.PageZ == 2u) << tag.PageZ;
            EXPECT_TRUE(body.initialized) << "page " << tag.PageX << ", " << tag.PageZ;
        });
    EXPECT_EQ(PagedColliderTerrain::CountPageColliders(world), 4);

    float32 y = 0.0f;
    const Mathematics::Vector3 inside = terrain.At(300.0f, 300.0f);
    EXPECT_TRUE(GroundUnder(inside.x, inside.z, y)) << "no ground under a window page";
    const Mathematics::Vector3 outside = terrain.At(1500.0f, 700.0f);
    EXPECT_FALSE(GroundUnder(outside.x, outside.z, y)) << "a page outside every window has a body";
}

// The oracle: a page body and the tile over the same ground, both filled from the same source in the
// test, hold the same samples. Page (7, 3) spans lattice 896..1024 x 384..512 of tile (0, 0); its
// far column, the page's apron, is the tile's last (the seam with tile (1, 0)).
TEST(Physics, APageBodyHoldsTheTileSamplesInsideAndOnTheApron)
{
    using namespace GameEngine;
    using GameEngine::Components::HeightFieldColliderShape;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    ASSERT_TRUE(terrain.ProvisionUntil(world, terrainPhysics, terrain.At(1000.0f, 500.0f), 4));

    const ECS::EntityHandle page = PagedColliderTerrain::FindPageCollider(world, 7, 3);
    ASSERT_TRUE(page.IsValid());
    const auto* shape = world.GetComponent<HeightFieldColliderShape>(page);
    ASSERT_NE(shape, nullptr);
    EXPECT_FLOAT_EQ(shape->sizeX, 128.0f);
    EXPECT_FLOAT_EQ(shape->heightScale, 64.0f);
    const PhysicsECS::HeightFieldData pageData =
        PhysicsECS::GetHeightFieldDataProvider()(shape->dataHandle, shape->dataGeneration, 0);
    ASSERT_EQ(pageData.sampleCount, PagedTE::kFinestPageGridSamples);

    // What tile (0, 0) holds there: the same source, read through no page.
    const PagedTE::TiledTerrainData* tiled = PagedTE::TerrainService::Get().GetTiledTerrainData(terrain.Paged.Tiled);
    const Terrain::HeightfieldData& tile = tiled->Tiles.at(PagedTE::TileCoord{0, 0})->Heightfield();
    constexpr uint32 kFirstX = 7u * 128u;
    constexpr uint32 kFirstZ = 3u * 128u;
    const auto pageSample = [&pageData](uint32 x, uint32 z) {
        return pageData.samples[static_cast<std::size_t>(z) * PagedTE::kFinestPageGridSamples + x];
    };
    EXPECT_EQ(pageSample(64, 64), tile.GetSample(kFirstX + 64, kFirstZ + 64)) << "an interior sample";
    EXPECT_EQ(pageSample(128, 64), tile.GetSample(kFirstX + 128, kFirstZ + 64)) << "an apron sample on the seam";
    EXPECT_EQ(pageSample(128, 128), tile.GetSample(kFirstX + 128, kFirstZ + 128)) << "the apron corner";
    uint32 different = 0;
    for (uint32 z = 0; z < PagedTE::kFinestPageGridSamples; ++z)
        for (uint32 x = 0; x < PagedTE::kFinestPageGridSamples; ++x)
            different += pageSample(x, z) == tile.GetSample(kFirstX + x, kFirstZ + z) ? 0u : 1u;
    EXPECT_EQ(different, 0u) << "samples differ of " << PagedTE::kFinestPageGridSamples * PagedTE::kFinestPageGridSamples;
}

namespace
{
// A flat height function (GeneratedHeightLattice::FunctionRow): every sample is 0.
bool FlatHeights(float, std::span<const float>, float, std::span<float> outNormalized)
{
    std::fill(outNormalized.begin(), outNormalized.end(), 0.0f);
    return true;
}

// A modifier edit over four by four samples of page (1, 1) reaches its body as a region of a new
// version: the body is updated in place (the same body, rebuilt from no whole grid) and a ray there
// meets the ground the terrain's query answers, 16 m higher.
void ExpectAPageRaiseUpdatesItsBodyInPlace(GameEngine::ECS::World& world, PagedColliderTerrain& terrain)
{
    using namespace GameEngine;
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::PhysicsBody;

    PagedTE::TerrainPhysicsSystem terrainPhysics;
    PhysicsECS::PhysicsInitSystem init;
    const Mathematics::Vector3 camera = terrain.At(300.0f, 300.0f);
    ASSERT_TRUE(terrain.ProvisionUntil(world, terrainPhysics, camera, 4));
    init.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();
    const ECS::EntityHandle page = PagedColliderTerrain::FindPageCollider(world, 1, 1);
    ASSERT_TRUE(page.IsValid());
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(page)->initialized);
    const Physics::BodyHandle bodyBefore = world.GetComponent<PhysicsBody>(page)->body;
    const Mathematics::Vector3 point = terrain.At(201.0f, 201.0f);
    float32 groundBefore = 0.0f;
    ASSERT_TRUE(GroundUnder(point.x, point.z, groundBefore));

    // Lattice samples 200..203 on both axes: page (1, 1)'s grid samples 72..75.
    const PageStreaming::PageSampleRect rect{200, 200, 203, 203};
    constexpr float32 kRaise = 0.25f; // normalized: 16 m at a height scale of 64
    PagedTE::PagedTerrainRequest& request = terrain.Paged.Request;
    auto layer = std::make_shared<PageStreaming::HeightPageLayer>(
        1u, PageStreaming::BuildPageStoreLevels(request.Shape.SamplesX, request.Shape.SamplesZ));
    layer->WriteLevel0(0, rect, std::vector<float32>(static_cast<std::size_t>(rect.Width()) * rect.Height(), kRaise));
    request.Overlay = layer;
    request.OverlayVersion = 1;
    request.OverlayChanged = rect;
    request.OverlayChangedSince = 0;
    terrain.Frame(world, terrainPhysics, camera);

    const auto* shape = world.GetComponent<HeightFieldColliderShape>(page);
    ASSERT_NE(shape, nullptr);
    const PhysicsECS::HeightFieldData data =
        PhysicsECS::GetHeightFieldDataProvider()(shape->dataHandle, shape->dataGeneration, shape->lastBuiltVersion);
    EXPECT_EQ(data.version, shape->lastBuiltVersion + 1u) << "the edit made no new version of the body";
    ASSERT_TRUE(data.hasRegion);
    EXPECT_EQ(data.regionMinX, 72);
    EXPECT_EQ(data.regionMinZ, 72);
    EXPECT_EQ(data.regionMaxX, 76);
    EXPECT_EQ(data.regionMaxZ, 76);

    init.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(page)->lastBuiltVersion, data.version);
    EXPECT_EQ(world.GetComponent<PhysicsBody>(page)->body, bodyBefore) << "the body was rebuilt, not updated";
    PagedTE::SurfaceHeightSample drawn;
    ASSERT_TRUE(PagedTE::TerrainService::Get()
                    .SurfaceQuery(terrain.Paged.Component, Components::WorldTransform{})
                    .SampleHeight(Mathematics::WorldPosition::FromVector3(point), PagedTE::SurfaceHeightPolicy::RequireFinest, drawn));
    float32 groundAfter = 0.0f;
    ASSERT_TRUE(GroundUnder(point.x, point.z, groundAfter));
    EXPECT_NEAR(groundAfter, drawn.Height, 0.5f) << "the body is not the edited ground";
    EXPECT_NEAR(groundAfter - groundBefore, kRaise * 64.0f, 0.5f);
}
} // namespace

TEST(Physics, APageEditUpdatesItsBodyInPlace)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    ExpectAPageRaiseUpdatesItsBodyInPlace(world, terrain);
}

// A page body built over flat ground takes the terrain's declared height band (a Flat base: 0 to its
// height scale) as its encode range, so the first raise updates it in place (#6668).
TEST(Physics, AFirstRaiseOfAPageBuiltOverFlatGroundUpdatesItsBodyInPlace)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    PagedTE::PagedTerrainRequest& request = terrain.Paged.Request;
    PageStreaming::GeneratedHeightLattice lattice = request.Source.Generated->Lattice();
    lattice.Source = PageStreaming::GeneratedHeightSource::Function;
    lattice.FunctionRow = FlatHeights;
    lattice.FunctionIdentity = 1;
    request.Source.Generated = std::make_shared<const PageStreaming::GeneratedHeightPageProvider>(lattice);
    request.Shape.MinHeight = 0.0f;
    request.Shape.MaxHeight = request.HeightScale;
    ExpectAPageRaiseUpdatesItsBodyInPlace(world, terrain);
}

// A dynamic body far from the camera keeps the finest body under it (design D3: the body windows are
// independent of the view; "physics might need some accuracy even if not in the field of view").
TEST(Physics, ADynamicBodyFarFromTheCameraKeepsTheFinestPageBodyUnderIt)
{
    using namespace GameEngine;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    // Local (1800, 700): page (14, 5), its window 13..14 x 4..5.
    AddDynamicBody(world, terrain.At(1800.0f, 700.0f));
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    ASSERT_TRUE(terrain.ProvisionUntil(world, terrainPhysics, terrain.At(300.0f, 300.0f), 8));
    EXPECT_TRUE(PagedColliderTerrain::FindPageCollider(world, 14, 5).IsValid()) << "no body under the far body";
    EXPECT_TRUE(PagedColliderTerrain::FindPageCollider(world, 13, 4).IsValid());
    EXPECT_TRUE(PagedColliderTerrain::FindPageCollider(world, 2, 2).IsValid()) << "and the camera keeps its own";
}

namespace
{
// A character controller of `motor` far from the camera stands on the streamed ground: the finest
// pages under it get their bodies, the character lands on them and a ray down at its place meets the
// same ground.
void ExpectACharacterFarFromTheCameraStandsOnTheStreamedGround(GameEngine::Physics::CharacterMotor motor)
{
    using namespace GameEngine;
    using GameEngine::Components::CharacterController;
    using GameEngine::Components::Transform;
    using GameEngine::Components::WorldTransform;

    ScopedPhysicsWorldService physicsService(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PhysicsECS::RegisterPhysicsWorldHooks(world);
    world.EnableComponentDirtyFeed(ECS::GetComponentTypeId<WorldTransform>());
    PagedColliderTerrain terrain(world);
    // Local (1800, 700): page (14, 5), its window 13..14 x 4..5; the camera's window is 1..2 x 1..2.
    const Mathematics::Vector3 place = terrain.At(1800.0f, 700.0f);
    const ECS::EntityHandle character = world.CreateEntity();
    world.AddComponentImmediate<Transform>(character, Transform{});
    world.AddComponentImmediate<WorldTransform>(character, WorldTransform{});
    CharacterController controller{};
    controller.motor = motor;
    world.AddComponentImmediate<CharacterController>(character, controller);
    world.GetComponentForWrite<Transform>(character)->Position = Mathematics::WorldPosition{place.x, 0.0, place.z};
    world.GetComponentForWrite<WorldTransform>(character)->Position = Mathematics::WorldPosition{place.x, 0.0, place.z};

    PagedTE::TerrainPhysicsSystem terrainPhysics;
    EXPECT_TRUE(terrain.ProvisionUntil(world, terrainPhysics, terrain.At(300.0f, 300.0f), 8))
        << PagedColliderTerrain::CountPageColliders(world) << " page colliders: the camera's, and none for the character";
    PhysicsECS::PhysicsInitSystem init;
    init.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();
    // The next frame of the terrain finds the bodies, so no ground is pending under the fall.
    terrain.Frame(world, terrainPhysics, terrain.At(300.0f, 300.0f));

    // The character starts 3 m above the ground the terrain's query answers there; the pinned levels
    // answer where no finest page is on the CPU.
    PagedTE::SurfaceHeightSample drawn;
    ASSERT_TRUE(PagedTE::TerrainService::Get()
                    .SurfaceQuery(terrain.Paged.Component, WorldTransform{})
                    .SampleHeight(Mathematics::WorldPosition::FromVector3(place),
                                  PagedTE::SurfaceHeightPolicy::AcceptCoarse, drawn));
    constexpr float64 kDrop = 3.0;
    const float64 start = static_cast<float64>(drawn.Height) + kDrop;
    world.GetComponentForWrite<Transform>(character)->Position.Y = start;
    world.GetComponentForWrite<WorldTransform>(character)->Position.Y = start;

    PhysicsECS::CharacterControllerSystem characterSystem;
    PhysicsECS::PhysicsStepSystem step;
    PhysicsECS::CharacterControllerWritebackSystem writeback;
    constexpr float32 kStep = 1.0f / 60.0f;
    constexpr uint32 kFallSteps = 180; // three seconds: the fall of kDrop and the time to settle
    for (uint32 fallStep = 0; fallStep < kFallSteps; ++fallStep)
    {
        characterSystem.Update(world, kStep);
        step.Update(world, kStep);
        writeback.Update(world, kStep);
    }

    const float64 feet = world.GetComponent<Transform>(character)->GetPosition().Y;
    EXPECT_TRUE(world.GetComponent<CharacterController>(character)->grounded)
        << "the character is not on the ground: it started at y = " << start << " and is at y = " << feet;
    float32 ground = 0.0f;
    ASSERT_TRUE(GroundUnder(place.x, place.z, ground)) << "a ray down at the character meets no ground";
    constexpr float64 kStandTolerance = 0.25; // meters between the character's feet and the ray's hit
    EXPECT_NEAR(feet, ground, kStandTolerance) << "the character does not stand on the page's ground";
}
} // namespace

TEST(Physics, ACharacterFarFromTheCameraStandsOnTheStreamedGround)
{
    ExpectACharacterFarFromTheCameraStandsOnTheStreamedGround(GameEngine::Physics::CharacterMotor::Kinematic);
}

TEST(Physics, ADynamicMotorCharacterFarFromTheCameraStandsOnTheStreamedGround)
{
    ExpectACharacterFarFromTheCameraStandsOnTheStreamedGround(GameEngine::Physics::CharacterMotor::Dynamic);
}

namespace
{
// A height function that gives no heights for the finest pages, whose rows resolve every wavelength.
bool NoFinestHeights(float, std::span<const float>, float minResolvedWavelength, std::span<float> outNormalized)
{
    std::fill(outNormalized.begin(), outNormalized.end(), 0.0f);
    return minResolvedWavelength > 0.0f;
}

// A paged terrain, looked at from over its first page, with frames that take the time that the caller names.
class FirstPageWait
{
public:
    explicit FirstPageWait(GameEngine::ECS::World& world)
        : Terrain(world, 512.0f, 256.0f), m_World(world), m_Camera(Terrain.At(60.0f, 60.0f))
    {
    }

    // One frame of `seconds`. True when the ground of the page is pending after it.
    bool RunFrame(GameEngine::float32 seconds)
    {
        Terrain.Frame(m_World, m_TerrainPhysics, m_Camera, seconds);
        return GameEngine::PhysicsECS::FindPendingGround(
                   m_World, GameEngine::Mathematics::WorldPosition::FromVector3(m_Camera)) != nullptr;
    }

    // Frames that take no time while the ground is pending and `isDone` is false.
    template <class IsDone>
    void RunWhilePending(const IsDone& isDone)
    {
        for (int frame = 0; frame < 5000 && RunFrame(0.0f) && !isDone(); ++frame)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    GameEngine::PageStreaming::PageLoadProgress Load() const
    {
        return PagedTE::TerrainService::Get().FinestPageLoadProgress(Terrain.Paged.Tiled,
                                                                     GameEngine::PageStreaming::PageAddress{0, 0, 0, 0});
    }

    PagedColliderTerrain Terrain;

private:
    GameEngine::ECS::World& m_World;
    GameEngine::Mathematics::Vector3 m_Camera;
    PagedTE::TerrainPhysicsSystem m_TerrainPhysics;
};

// Flat height pages in a file, cooked for a terrain and then cut so that each read of them fails.
class CutPageFile
{
public:
    explicit CutPageFile(PagedColliderTerrain& terrain)
        : m_Folder(GameEngine::TestUtils::MakeUniqueTempDirectory("cut-pages"))
    {
        using namespace GameEngine;
        const PagedTE::PageRequestTerrain& shape = terrain.Paged.Request.Shape;
        const std::filesystem::path heights = m_Folder.Path() / "flat.r32";
        const std::vector<float32> flat(static_cast<size_t>(shape.SamplesX) * shape.SamplesZ, 0.0f);
        std::ofstream(heights, std::ios::binary)
            .write(reinterpret_cast<const char*>(flat.data()),
                   static_cast<std::streamsize>(flat.size() * sizeof(float32)));
        const PageStreaming::HeightStoreCache cache(m_Folder.Path() / "TerrainPages");
        const PageStreaming::HeightStoreCache::Result store =
            cache.Ensure(GUID::Generate(), heights, shape.SamplesX, shape.SamplesZ, nullptr, nullptr);
        EXPECT_EQ(store.Error, "");
        m_File = store.Store;
        auto reader = std::make_shared<PageStreaming::PageStoreReader>();
        EXPECT_EQ(reader->Open(m_File, PageStreaming::PageFieldKind::Height), "");
        terrain.Paged.Request.Source = PageStreaming::PageSource{reader, nullptr};
        std::ifstream in(m_File, std::ios::binary);
        m_Bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        in.close();
        std::filesystem::resize_file(m_File, 64);
    }

    void MakeWhole() const
    {
        std::ofstream(m_File, std::ios::binary | std::ios::trunc)
            .write(m_Bytes.data(), static_cast<std::streamsize>(m_Bytes.size()));
    }

private:
    GameEngine::TestUtils::ScopedTempDir m_Folder;
    std::filesystem::path m_File;
    std::vector<char> m_Bytes;
};
} // namespace

// A page that its source does not have ends the wait: nothing tries it again.
TEST(Physics, AnAbsentPageIsNoPendingGround)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    FirstPageWait wait(world);
    PageStreaming::PageSource& source = wait.Terrain.Paged.Request.Source;
    PageStreaming::GeneratedHeightLattice lattice = source.Generated->Lattice();
    lattice.Source = PageStreaming::GeneratedHeightSource::Function;
    lattice.FunctionRow = NoFinestHeights;
    lattice.FunctionIdentity = 1;
    source.Generated = std::make_shared<const PageStreaming::GeneratedHeightPageProvider>(lattice);
    ASSERT_TRUE(wait.RunFrame(0.0f)) << "the premise: the page is waited for";
    wait.RunWhilePending([] { return false; });
    EXPECT_FALSE(wait.RunFrame(0.0f));
    EXPECT_EQ(wait.Load().State, PageStreaming::PageLoadState::Absent);
}

// A file that cannot be read for a moment, as one that is written again: the ground is pending until its collider.
TEST(Physics, APageWhoseReadsFailIsPendingGroundUntilItsFileIsWhole)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    FirstPageWait wait(world);
    const CutPageFile file(wait.Terrain);
    ASSERT_TRUE(wait.RunFrame(0.0f));
    wait.RunWhilePending([&] { return wait.Load().FailedLoads >= 5u; });
    EXPECT_GE(wait.Load().FailedLoads, 5u) << "the wait ended before";

    file.MakeWhole();
    wait.RunWhilePending([&] { return PagedColliderTerrain::CountPageColliders(world) != 0; });
    EXPECT_NE(PagedColliderTerrain::CountPageColliders(world), 0) << "the wait ended before";
}

// The stream tries the page for ever. What waits for it does not: 10 s after the first failed read it goes on.
TEST(Physics, APageWhoseReadsFailIsNoPendingGroundAfterTenSeconds)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    FirstPageWait wait(world);
    const CutPageFile file(wait.Terrain);
    ASSERT_TRUE(wait.RunFrame(0.0f));
    wait.RunWhilePending([&] { return wait.Load().FailedLoads != 0u; });
    ASSERT_NE(wait.Load().FailedLoads, 0u);

    constexpr float32 kFrameSeconds = 0.1f;
    for (int frame = 0; frame < 95; ++frame)
        ASSERT_TRUE(wait.RunFrame(kFrameSeconds)) << "frame " << frame;
    for (int frame = 0; frame < 10; ++frame)
        wait.RunFrame(kFrameSeconds);
    EXPECT_FALSE(wait.RunFrame(kFrameSeconds));
    EXPECT_EQ(wait.Load().State, PageStreaming::PageLoadState::UnderWay);
}

// A new height source restarts the terrain's page stream: every physics step of the restart has ground
// under a probe in the camera's window, the probe meets the new surface once its pages arrive, and no
// collider of the old stream outlives the hand-over. Each frame runs in the engine's order: the terrain
// physics update, the physics step (the probe), the next frame's flush, then PhysicsInit.
TEST(Physics, AFlatSourceRestartKeepsGroundUnderAProbeAtEveryPhysicsStep)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    PhysicsECS::PhysicsInitSystem init;
    const Mathematics::Vector3 camera = terrain.At(300.0f, 300.0f);
    ASSERT_TRUE(terrain.ProvisionUntil(world, terrainPhysics, camera, 4));
    init.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();
    float32 before = 0.0f;
    ASSERT_TRUE(GroundUnder(camera.x, camera.z, before));
    ASSERT_GT(std::abs(before), 0.5f) << "the premise: the noise ground differs from the new flat ground";

    PagedTE::PagedTerrainRequest& request = terrain.Paged.Request;
    PageStreaming::GeneratedHeightLattice lattice = request.Source.Generated->Lattice();
    lattice.Source = PageStreaming::GeneratedHeightSource::Function;
    lattice.FunctionRow = FlatHeights;
    lattice.FunctionIdentity = 1;
    request.Source.Generated = std::make_shared<const PageStreaming::GeneratedHeightPageProvider>(lattice);
    request.SourceIdentity = 2;
    int stepsWithoutGround = 0;
    int stepsWithPendingGround = 0;
    bool onNewSurface = false;
    for (int frame = 0; frame < 2000 && !onNewSurface; ++frame)
    {
        terrain.StreamPages(world, camera);
        terrainPhysics.Update(world, 1.0f / 60.0f);
        float32 y = 0.0f;
        const bool met = GroundUnder(camera.x, camera.z, y);
        stepsWithoutGround += met ? 0 : 1;
        stepsWithPendingGround +=
            PhysicsECS::FindPendingGround(world, Mathematics::WorldPosition::FromVector3(camera)) != nullptr ? 1 : 0;
        onNewSurface = met && std::abs(y) < 0.05f;
        world.ProcessCommands();
        init.Update(world, 1.0f / 60.0f);
        world.ProcessCommands();
        if (!onNewSurface)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(onNewSurface) << "the probe never met the new source's surface";
    EXPECT_EQ(stepsWithoutGround, 0) << "physics steps of the restart with no ground under the probe";
    EXPECT_EQ(stepsWithPendingGround, 0) << "the collider of the old source is ground until the new one is built";
    terrain.Frame(world, terrainPhysics, camera);
    EXPECT_EQ(PagedColliderTerrain::CountPageColliders(world), 4) << "a collider of the old stream outlived its hand-over";
}

namespace
{
// Restarts the page stream of `terrain` as stream `identity`: flat ground at `height` meters, `texel` meters
// between level-0 samples (a new sample count when it differs from the last one).
void RestartOnFlatGround(PagedColliderTerrain& terrain, GameEngine::float32 height, GameEngine::float32 texel,
                         GameEngine::uint64 identity)
{
    using namespace GameEngine;
    PagedTE::PagedTerrainRequest& request = terrain.Paged.Request;
    PageStreaming::GeneratedHeightLattice lattice = request.Source.Generated->Lattice();
    const float32 normalized = height / request.HeightScale;
    lattice.Source = PageStreaming::GeneratedHeightSource::Function;
    lattice.FunctionRow = [normalized](float32, std::span<const float32>, float32, std::span<float32> outNormalized) {
        std::fill(outNormalized.begin(), outNormalized.end(), normalized);
        return true;
    };
    lattice.FunctionIdentity = identity;
    lattice.TileSamples = static_cast<uint32>(std::lround(lattice.TileWorldSize / texel)) + 1u;
    request.Source.Generated = std::make_shared<const PageStreaming::GeneratedHeightPageProvider>(lattice);
    request.SourceIdentity = identity;
    // The lattice keeps its size; the new sample count gives it the new texel.
    const float32 sizeX = request.Shape.LatticeSizeX;
    const float32 sizeZ = request.Shape.LatticeSizeZ;
    request.Shape.SamplesX = static_cast<uint32>(std::lround(sizeX / texel)) + 1u;
    request.Shape.SamplesZ = static_cast<uint32>(std::lround(sizeZ / texel)) + 1u;
}

bool HasBuiltBody(GameEngine::ECS::World& world, GameEngine::ECS::EntityHandle entity)
{
    const auto* body = entity.IsValid() ? world.GetComponent<GameEngine::Components::PhysicsBody>(entity) : nullptr;
    return body && body->body.IsValid();
}
} // namespace

// A restart to a new sample count (1 m to 0.5 m between samples) puts four new pages under one old page
// collider. The old collider stays while one of them has no built body. Then it goes, and a box at rest over
// the last of the four settles on that page's raised ground, as a box over the first one does.
TEST(Physics, ANewSampleCountKeepsAnOldColliderUntilEveryPageUnderItIsBuiltThenSettlesTheBoxesOnEach)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    PhysicsECS::PhysicsInitSystem init;
    constexpr float32 kStep = 1.0f / 60.0f;
    // The old ground: flat at 0 m, pages of 128 m. The camera at local (300, 300) keeps old pages 1..2 x 1..2.
    RestartOnFlatGround(terrain, 0.0f, 1.0f, 2);
    const Mathematics::Vector3 camera = terrain.At(300.0f, 300.0f);
    ASSERT_TRUE(terrain.ProvisionUntil(world, terrainPhysics, camera, 4));
    init.Update(world, kStep);
    world.ProcessCommands();

    // A box at rest at local (350, 350): on old page (2, 2), and on new page (5, 5) after the restart.
    auto& pw = PhysicsECS::PhysicsWorldService::Get();
    Physics::BoxShapeDef boxDef{};
    boxDef.halfExtents = Physics::Vector3(0.5f, 0.5f, 0.5f);
    Physics::BodySettings settings{};
    settings.shape = pw.CreateShape(boxDef);
    settings.motionType = Physics::MotionType::Dynamic;
    settings.layer = Physics::Layers::Dynamic;
    const Mathematics::Vector3 place = terrain.At(350.0f, 350.0f);
    settings.position = Mathematics::WorldPosition{place.x, 0.5 + pw.GetContactDistance(), place.z};
    const Physics::BodyHandle box = pw.CreateBody(settings);
    for (int step = 0; step < 60; ++step)
        pw.Step(kStep, 1);
    ASSERT_NEAR(pw.GetBodyTransform(box).position.Y, 0.5, 0.05) << "the box does not rest on the old ground";

    // The new ground: flat at 3 m, pages of 64 m. Old page (2, 2) is new pages 4..5 x 4..5, the camera's
    // window, with (4, 4) first. New page (5, 5) is switched off until the other three are built.
    RestartOnFlatGround(terrain, 3.0f, 0.5f, 3);
    // A ray beside the box, on new page (5, 5): a ray at the box would meet the box.
    const Mathematics::Vector3 probe = terrain.At(370.0f, 370.0f);
    constexpr int kHeldFrames = 10;
    ECS::EntityHandle last{};
    int framesWithThreeBuilt = 0;
    int stepsWithoutGround = 0;
    bool switchedOn = false;
    bool handedOver = false;
    for (int frame = 0; frame < 2000 && !handedOver; ++frame)
    {
        terrain.StreamPages(world, camera);
        terrainPhysics.Update(world, kStep);
        world.ProcessCommands();
        // The search finds only a switched-on collider: before the switch, one it finds is a new one.
        const ECS::EntityHandle found = PagedColliderTerrain::FindPageCollider(world, 5, 5);
        if (!switchedOn && found.IsValid())
        {
            last = found;
            world.SetEntityEnabledImmediate(last, false);
        }
        init.Update(world, kStep);
        world.ProcessCommands();
        pw.Step(kStep, 1);
        float32 y = 0.0f;
        stepsWithoutGround += GroundUnder(probe.x, probe.z, y) ? 0 : 1;
        const bool threeBuilt = HasBuiltBody(world, PagedColliderTerrain::FindPageCollider(world, 4, 4)) &&
                                HasBuiltBody(world, PagedColliderTerrain::FindPageCollider(world, 4, 5)) &&
                                HasBuiltBody(world, PagedColliderTerrain::FindPageCollider(world, 5, 4));
        framesWithThreeBuilt += threeBuilt && !switchedOn ? 1 : 0;
        if (!switchedOn && framesWithThreeBuilt == kHeldFrames)
        {
            EXPECT_TRUE(PagedColliderTerrain::FindPageCollider(world, 2, 2).IsValid())
                << "the old collider went while the new page under the box had no built body";
            world.SetEntityEnabledImmediate(last, true);
            switchedOn = true;
        }
        handedOver = HasBuiltBody(world, last) && !PagedColliderTerrain::FindPageCollider(world, 2, 2).IsValid();
        if (!handedOver)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(switchedOn) << "the three other new pages never had their bodies";
    ASSERT_TRUE(handedOver) << "the old collider never handed over";
    EXPECT_EQ(stepsWithoutGround, 0) << "physics steps of the restart with no ground under the box";

    PagedTE::SurfaceHeightSample drawn;
    ASSERT_TRUE(PagedTE::TerrainService::Get()
                    .SurfaceQuery(terrain.Paged.Component, Components::WorldTransform{})
                    .SampleHeight(Mathematics::WorldPosition::FromVector3(place), PagedTE::SurfaceHeightPolicy::RequireFinest,
                                  drawn));
    ASSERT_GT(drawn.Height, 2.5f) << "the premise: the new ground is above the box's old rest";
    for (int step = 0; step < 60; ++step)
        pw.Step(kStep, 1);
    EXPECT_NEAR(pw.GetBodyTransform(box).position.Y - 0.5, drawn.Height, 0.1)
        << "the box over the last new page did not settle on its ground";
}

// Two restarts close together: the colliders of the first one, whose bodies were never built, go at the
// second, so the colliders are never more than the newest stream's window and the built old ones.
TEST(Physics, RestartsCloseTogetherHoldOnlyTheOldCollidersThatHaveABuiltBody)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    const Mathematics::Vector3 camera = terrain.At(300.0f, 300.0f);
    ASSERT_TRUE(terrain.ProvisionUntil(world, terrainPhysics, camera, 4));
    PhysicsECS::PhysicsInitSystem init;
    init.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();

    RestartOnFlatGround(terrain, 0.0f, 1.0f, 2);
    bool firstWindow = false;
    for (int frame = 0; frame < 2000 && !firstWindow; ++frame)
    {
        terrain.Frame(world, terrainPhysics, camera);
        firstWindow = PagedColliderTerrain::CountPageColliders(world) == 8;
        if (!firstWindow)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(firstWindow) << "the first restart's colliders never came beside the old built ones";

    RestartOnFlatGround(terrain, 1.0f, 1.0f, 3);
    int most = 0;
    for (int frame = 0; frame < 200; ++frame)
    {
        terrain.Frame(world, terrainPhysics, camera);
        most = std::max(most, PagedColliderTerrain::CountPageColliders(world));
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(most, 8) << "the unbuilt colliders of the first restart were held beside the second's";
}

namespace
{
// A box body entity at world (x, 20, z) with `motion`, built by PhysicsInit with the initial velocity
// `velocityX` along +X and no gravity.
GameEngine::ECS::EntityHandle AddBuiltBox(GameEngine::ECS::World& world, const GameEngine::Mathematics::Vector3& at,
                                          GameEngine::Physics::MotionType motion, GameEngine::float32 velocityX)
{
    using namespace GameEngine;
    const ECS::EntityHandle box = CreateBodyWithCollider(world, motion);
    world.AddComponentImmediate(box, Components::BoxColliderShape{});
    auto* body = world.GetComponentForWrite<Components::PhysicsBody>(box);
    body->linearVelocityX = velocityX;
    body->gravityScale = 0.0f;
    const Mathematics::WorldPosition position{at.x, 20.0, at.z};
    world.GetComponentForWrite<Components::Transform>(box)->Position = position;
    world.GetComponentForWrite<Components::WorldTransform>(box)->Position = position;
    PhysicsECS::PhysicsInitSystem init;
    init.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();
    return box;
}

// Whether the CPU window of `terrain` holds level-0 page (pageX, pageZ).
bool CpuWindowHolds(const PagedColliderTerrain& terrain, GameEngine::uint32 pageX, GameEngine::uint32 pageZ)
{
    for (const GameEngine::PageStreaming::PageAddress& page :
         PagedTE::TerrainService::Get().FinestWindowPages(terrain.Paged.Component))
        if (page.X == pageX && page.Z == pageZ)
            return true;
    return false;
}

// Whether a dynamic box at local (1086, 700) with velocity `velocityX` along +X has page (9, 5) in the
// CPU window after two frames. The box is on page (8, 5) at 0.48 of its width, so its own window is
// pages 7..8 on X, to local x = 1152: page (9, 5) is the one it reaches next. A ground streaming source at
// rest on page (14, 2) comes before the box in the ground points, so the box must keep its own velocity.
bool APageAheadOfABoxIsInTheCpuWindow(GameEngine::float32 velocityX)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    AddBuiltBox(world, terrain.At(1086.0f, 700.0f), Physics::MotionType::Dynamic, velocityX);
    const Mathematics::Vector3 sourceAt = terrain.At(1800.0f, 300.0f);
    Components::WorldTransform sourcePlace{};
    sourcePlace.Position = Mathematics::WorldPosition{sourceAt.x, 0.0, sourceAt.z};
    const ECS::EntityHandle source = world.CreateEntity();
    world.AddComponentImmediate(source, sourcePlace);
    world.AddComponentImmediate(source, Components::GroundStreamingSource{});
    const Mathematics::Vector3 camera = terrain.At(300.0f, 300.0f);
    terrain.StreamPages(world, camera); // the first update configures the page cache
    terrain.StreamPages(world, camera);
    EXPECT_TRUE(CpuWindowHolds(terrain, 8, 5)) << "the box's own page is not in the window";
    return CpuWindowHolds(terrain, 9, 5);
}

// A ground streaming source at local (x, z), on an entity with a world transform only.
void AddGroundStreamingSource(GameEngine::ECS::World& world, const GameEngine::Mathematics::Vector3& at)
{
    using namespace GameEngine;
    Components::WorldTransform transform{};
    transform.Position = Mathematics::WorldPosition{at.x, 0.0, at.z};
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, transform);
    world.AddComponentImmediate(entity, Components::GroundStreamingSource{});
}

// Frames with the camera at local (300, 300) until page (14, 5) has a collider, then builds the bodies:
// whether a ray down at `place` (on that page) meets the height the terrain's query answers there.
void ExpectARayFarFromTheCameraMeetsTheDrawnGround(GameEngine::ECS::World& world, PagedColliderTerrain& terrain,
                                                   const GameEngine::Mathematics::Vector3& place)
{
    using namespace GameEngine;
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    for (int attempt = 0; attempt < 2000 && !PagedColliderTerrain::FindPageCollider(world, 14, 5).IsValid(); ++attempt)
    {
        terrain.Frame(world, terrainPhysics, terrain.At(300.0f, 300.0f));
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(PagedColliderTerrain::FindPageCollider(world, 14, 5).IsValid()) << "page (14, 5) never got a collider";
    PhysicsECS::PhysicsInitSystem init;
    init.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();
    PagedTE::SurfaceHeightSample drawn;
    ASSERT_TRUE(PagedTE::TerrainService::Get()
                    .SurfaceQuery(terrain.Paged.Component, Components::WorldTransform{})
                    .SampleHeight(Mathematics::WorldPosition::FromVector3(place), PagedTE::SurfaceHeightPolicy::RequireFinest,
                                  drawn));
    float32 y = 0.0f;
    ASSERT_TRUE(GroundUnder(place.x, place.z, y)) << "a ray down at (" << place.x << ", " << place.z << ") meets nothing";
    EXPECT_NEAR(y, drawn.Height, 0.5f) << "the collider there is not the page's ground";
}
} // namespace

// A body at 300 m/s reaches the page past its window in about 0.22 s, sooner than a new page gets a
// built collider: its look-ahead puts that page in the CPU window in the frame it asks. At rest it does not.
TEST(Physics, AFastBodyHasThePageItReachesNextInTheCpuWindow)
{
    EXPECT_TRUE(APageAheadOfABoxIsInTheCpuWindow(300.0f)) << "the page ahead of the fast box is not in the window";
    EXPECT_FALSE(APageAheadOfABoxIsInTheCpuWindow(0.0f)) << "the box at rest has the page ahead in its window";
}

// A kinematic body makes no contact with static ground, so it asks for none by itself. With a ground
// streaming source on it, a ray down from it far from the camera meets the drawn ground.
TEST(Physics, AKinematicBodyWithAGroundStreamingSourceHasGroundUnderItFarFromTheCamera)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    // Local (1800, 700): page (14, 5), its window 13..14 x 4..5; the camera's window is 1..2 x 1..2.
    const Mathematics::Vector3 place = terrain.At(1800.0f, 700.0f);
    const ECS::EntityHandle body = AddBuiltBox(world, place, Physics::MotionType::Kinematic, 0.0f);
    world.AddComponentImmediate(body, Components::GroundStreamingSource{});
    ExpectARayFarFromTheCameraMeetsTheDrawnGround(world, terrain, terrain.At(1790.0f, 690.0f));
}

// A ray far from every camera and body meets the drawn ground where a ground streaming source stands.
TEST(Physics, ARayFarFromEveryCameraMeetsTheDrawnGroundAtAGroundStreamingSource)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    const Mathematics::Vector3 place = terrain.At(1800.0f, 700.0f);
    AddGroundStreamingSource(world, place);
    ExpectARayFarFromTheCameraMeetsTheDrawnGround(world, terrain, place);
}

// A box dropped far from the camera on a terrain moved 125 km along the diagonal and 25 m up comes to
// rest on the height the terrain's query answers under it, as on a terrain at the origin.
TEST(Physics, ABoxRestsOnTheDrawnGroundOfATerrainMovedFarFromTheOrigin)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    constexpr float32 kMoveXZ = 88388.0f;
    constexpr float32 kMoveY = 25.0f;
    PagedTE::TiledTerrainData* tiled = PagedTE::TerrainService::Get().GetTiledTerrainData(terrain.Paged.Tiled);
    ASSERT_NE(tiled, nullptr);
    Components::WorldTransform& placement = *world.GetComponentForWrite<Components::WorldTransform>(terrain.Entity);
    placement.Position = Mathematics::WorldPosition{kMoveXZ, kMoveY, kMoveXZ};
    tiled->SetCorner(terrain.Paged.Component, placement);
    PagedTE::PagedTerrainRequest& request = terrain.Paged.Request;
    request.Shape.Corner = tiled->Corner();
    request.Shape.MinHeight += kMoveY;
    request.Shape.MaxHeight += kMoveY;
    request.OriginY = kMoveY;

    // Local (1800, 700): page (14, 5), held by the dynamic body's window away from the camera's.
    const Mathematics::Vector3 place = terrain.At(1800.0f, 700.0f);
    AddDynamicBody(world, place);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    ASSERT_TRUE(terrain.ProvisionUntil(world, terrainPhysics, terrain.At(300.0f, 300.0f), 8));
    PhysicsECS::PhysicsInitSystem init;
    init.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();
    const PagedTE::SurfaceHeightQuery query = PagedTE::TerrainService::Get().SurfaceQuery(
        terrain.Paged.Component, *world.GetComponent<Components::WorldTransform>(terrain.Entity));
    PagedTE::SurfaceHeightSample drawn;
    ASSERT_TRUE(query.SampleHeight(Mathematics::WorldPosition::FromVector3(place),
                                   PagedTE::SurfaceHeightPolicy::RequireFinest, drawn));

    auto& pw = PhysicsECS::PhysicsWorldService::Get();
    Physics::BoxShapeDef boxDef{};
    boxDef.halfExtents = Physics::Vector3(0.5f, 0.5f, 0.5f);
    Physics::BodySettings settings{};
    settings.shape = pw.CreateShape(boxDef);
    settings.motionType = Physics::MotionType::Dynamic;
    settings.layer = Physics::Layers::Dynamic;
    settings.position = Mathematics::WorldPosition{place.x, drawn.Height + 3.0, place.z};
    const Physics::BodyHandle box = pw.CreateBody(settings);
    constexpr int kRestSteps = 300; // five seconds: the drop, the tumble on the slope and the rest
    for (int step = 0; step < kRestSteps; ++step)
        pw.Step(1.0f / 60.0f, 1);

    const Mathematics::WorldPosition rest = pw.GetBodyTransform(box).position;
    const Mathematics::WorldPosition restPoint{rest.X, 0.0, rest.Z};
    PagedTE::SurfaceHeightSample under;
    ASSERT_TRUE(query.SampleHeight(restPoint, PagedTE::SurfaceHeightPolicy::RequireFinest, under));
    constexpr float64 kHalfBox = 0.5;
    constexpr float64 kRestTolerance = 0.1; // meters: the box's tilt on the slope under it
    EXPECT_NEAR(rest.Y - kHalfBox, under.Height, kRestTolerance) << "the box does not rest on the drawn ground";
}

// A terrain with at most one tile's level-0 pages (1024 x 512 m: 9 x 5 pages) has a body on every
// page that owns a cell wherever the camera is, so a ray at the corner farthest from the camera
// meets the ground. The last page column and row own only the shared edge sample: 8 x 4 bodies.
TEST(Physics, ATerrainOfOneTileOrLessHasABodyOnEveryPageWhereverTheCameraIs)
{
    using namespace GameEngine;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world, 1024.0f, 512.0f);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    ASSERT_TRUE(terrain.ProvisionUntil(world, terrainPhysics, terrain.At(10.0f, 10.0f), 8 * 4))
        << PagedColliderTerrain::CountPageColliders(world) << " page colliders";
    PhysicsECS::PhysicsInitSystem init;
    init.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();

    const Mathematics::Vector3 farCorner = terrain.At(1020.0f, 508.0f);
    PagedTE::SurfaceHeightSample drawn;
    ASSERT_TRUE(PagedTE::TerrainService::Get()
                    .SurfaceQuery(terrain.Paged.Component, Components::WorldTransform{})
                    .SampleHeight(Mathematics::WorldPosition::FromVector3(farCorner), PagedTE::SurfaceHeightPolicy::RequireFinest, drawn));
    float32 y = 0.0f;
    ASSERT_TRUE(GroundUnder(farCorner.x, farCorner.z, y)) << "no ground at the far corner";
    EXPECT_NEAR(y, drawn.Height, 0.5f) << "the collider there is not the page's ground";
}

// A 512 m terrain at 2 samples a meter on a decoded heightmap base with no cooked store, paged by the
// extraction's driver (RequestTiledTerrainPages): its query answers the heightmap's height, its whole
// level 0 (9 x 9 pages) stays in the CPU window, and a body stands on each of the 8 x 8 pages that own a cell.
TEST(Physics, AHeightmapTerrainWithoutACookedStoreSamplesItsHeightmapAndHasABodyOnEveryPage)
{
    using namespace GameEngine;

    Rendering::DeviceDesc desc{};
    desc.preferredAPI = Rendering::GraphicsAPI::Vulkan;
    desc.enableDynamicRendering = true;
    std::unique_ptr<Rendering::IDevice> device = Rendering::DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        GTEST_SKIP() << "no Vulkan device: the driver reads the CBT arm from it";

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    PagedTE::TerrainService& service = PagedTE::TerrainService::Get();

    // A ramp: normalized height 0.5 u + 0.25 v over the footprint, which a bilinear sample keeps exact.
    constexpr uint32 kRampSamples = 65;
    constexpr float32 kHeightScale = 64.0f;
    constexpr float32 kSize = 512.0f;
    Terrain::HeightfieldData ramp(kRampSamples, kRampSamples);
    for (uint32 z = 0; z < kRampSamples; ++z)
        for (uint32 x = 0; x < kRampSamples; ++x)
            ramp.SetSample(x, z, (0.5f * static_cast<float32>(x) + 0.25f * static_cast<float32>(z)) /
                                     static_cast<float32>(kRampSamples - 1));
    const GUID heightmap = GUID::Generate();
    service.SeedDecodedHeightmapForTests(heightmap, ramp);

    Components::Terrain component;
    component.SizeX = kSize;
    component.SizeZ = kSize;
    component.HeightScale = kHeightScale;
    component.SamplesPerMeter = 2.0f;
    component.Domain = Components::TerrainDomain::Planar;
    component.BaseSource = Components::TerrainBaseSource::HeightmapAsset;
    component.TerrainAssetGuid.Set(heightmap);
    const PagedTE::TiledTerrainHandle tiledHandle = service.CreateTiledTerrain(service.BuildTiledTerrainConfig(component, "", std::nullopt));
    PagedTE::TiledTerrainData* tiled = service.GetTiledTerrainData(tiledHandle);
    ASSERT_NE(tiled, nullptr);
    Terrain::TerrainConfig renderConfig{};
    renderConfig.HeightmapWidth = 3;
    renderConfig.HeightmapHeight = 3;
    renderConfig.WorldSizeX = kSize;
    renderConfig.WorldSizeZ = kSize;
    const PagedTE::TerrainHandle render = service.CreateTerrain(renderConfig);
    tiled->GlobalGpuHandleIndex = render.Index;
    tiled->GlobalGpuHandleGeneration = render.Generation;
    component.TiledTerrainHandle = tiledHandle.Index;
    component.TiledTerrainGeneration = tiledHandle.Generation;
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate<Components::Terrain>(entity, component);
    world.AddComponentImmediate<Components::WorldTransform>(entity, Components::WorldTransform{});

    const float32 originX = tiled->Corner().Float32X();
    const float32 originZ = tiled->Corner().Float32Z();
    const PagedTE::TiledRenderExtent extent = PagedTE::ComputeTiledRenderExtent(tiled->Config);
    const Mathematics::Vector3 camera{originX + 10.0f, 10.0f, originZ + 10.0f};
    const Mathematics::WorldPosition eye = Mathematics::WorldPosition::FromVector3(camera);
    const Mathematics::Vector3 farPoint{originX + 500.0f, 10.0f, originZ + 380.0f};
    PagedTE::TerrainPages& pages = service.GetTerrainPages();
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    for (uint64 frame = 1; frame < 2000 && PagedColliderTerrain::CountPageColliders(world) != 8 * 8; ++frame)
    {
        SetGroundPointsOf(world, pages);
        PagedTE::RequestTiledTerrainPages(service, device.get(), *tiled, extent, render, "Heightmap512", 0.0f, kHeightScale,
                                          component.TargetPixelError, {&eye, 1}, {}, 0.0f);
        pages.Update(frame, 1.0f / 60.0f, false, 2);
        terrainPhysics.Update(world, 1.0f / 60.0f);
        world.ProcessCommands();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    const PagedTE::SurfaceHeightQuery query = service.SurfaceQuery(component, Components::WorldTransform{});
    EXPECT_NE(query.Edits().Source, 0u) << "the heightmap terrain's pages have no source";
    for (const Mathematics::Vector3& point : {camera, farPoint})
    {
        const float32 u = (point.x - originX) / kSize;
        const float32 v = (point.z - originZ) / kSize;
        PagedTE::SurfaceHeightSample sample;
        ASSERT_TRUE(query.SampleHeight(Mathematics::WorldPosition::FromVector3(point), PagedTE::SurfaceHeightPolicy::RequireFinest, sample))
            << "no finest height at (" << point.x << ", " << point.z << ")";
        EXPECT_NEAR(sample.Height, kHeightScale * (0.5f * u + 0.25f * v), 0.01f);
    }

    ASSERT_EQ(PagedColliderTerrain::CountPageColliders(world), 8 * 8);
    PhysicsECS::PhysicsInitSystem init;
    init.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();
    float32 y = 0.0f;
    ASSERT_TRUE(GroundUnder(farPoint.x, farPoint.z, y)) << "no ground away from the camera";
    EXPECT_NEAR(y, kHeightScale * (0.5f * 500.0f / kSize + 0.25f * 380.0f / kSize), 0.5f);
}

namespace
{
// A tilted plane plus a paraboloid in terrain-local meters whose lowest point, (250, 250), lies
// inside a 512 m footprint: a capsule stands there without a slope to roll on.
class BowlOnAPlane final : public GameEngine::TerrainECS::ITerrainHeightFunction
{
public:
    explicit BowlOnAPlane(const GameEngine::TerrainECS::TerrainHeightFunctionContext&) {}

    static GameEngine::float32 Height(GameEngine::float32 x, GameEngine::float32 z)
    {
        const GameEngine::float32 dx = x - 500.0f;
        const GameEngine::float32 dz = z - 400.0f;
        return 20.0f + 0.05f * x + 0.03f * z + 1.0e-4f * (dx * dx + dz * dz);
    }

    void HeightRow(GameEngine::float32 z, std::span<const GameEngine::float32> x, GameEngine::float32,
                   std::span<GameEngine::float32> outMeters) const override
    {
        for (std::size_t i = 0; i < x.size(); ++i)
            outMeters[i] = Height(x[i], z);
    }

    GameEngine::TerrainECS::TerrainHeightRange HeightRange(GameEngine::float32, GameEngine::float32,
                                                           GameEngine::float32, GameEngine::float32,
                                                           GameEngine::float32) const override
    {
        return {0.0f, 128.0f};
    }
};
} // namespace

// A terrain whose base is a registered height function: the CPU query answers the function's height
// in meters, and a capsule dropped on its page colliders comes to rest on that height.
TEST(Physics, ACapsuleOnAFunctionTerrainStandsOnTheFunctionsHeight)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;

    Rendering::DeviceDesc desc{};
    desc.preferredAPI = Rendering::GraphicsAPI::Vulkan;
    desc.enableDynamicRendering = true;
    std::unique_ptr<Rendering::IDevice> device = Rendering::DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        GTEST_SKIP() << "no Vulkan device: the driver reads the CBT arm from it";

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    PagedTE::TerrainService& service = PagedTE::TerrainService::Get();
    constexpr const char* kFunctionName = "PhysicsSmokeTests.BowlOnAPlane";
    ASSERT_TRUE(PagedTE::RegisterTerrainHeightFunction(
        kFunctionName, &PagedTE::MakeTerrainHeightFunction<BowlOnAPlane>));

    constexpr float32 kHeightScale = 128.0f;
    constexpr float32 kSize = 512.0f;
    Components::Terrain component;
    component.SizeX = kSize;
    component.SizeZ = kSize;
    component.HeightScale = kHeightScale;
    component.SamplesPerMeter = 2.0f;
    component.Domain = Components::TerrainDomain::Planar;
    component.BaseSource = Components::TerrainBaseSource::Function;
    std::strncpy(component.HeightFunction, kFunctionName, sizeof(component.HeightFunction) - 1u);
    component.BaseSeed = 3u;
    ASSERT_TRUE(service.IsTiledTerrainBaseReady(component));
    const PagedTE::TiledTerrainConfig config = service.BuildTiledTerrainConfig(component, "", std::nullopt);
    ASSERT_NE(config.Base.HeightFunction, nullptr) << "the registered function was not built";
    const PagedTE::TiledTerrainHandle tiledHandle = service.CreateTiledTerrain(config);
    PagedTE::TiledTerrainData* tiled = service.GetTiledTerrainData(tiledHandle);
    ASSERT_NE(tiled, nullptr);
    Terrain::TerrainConfig renderConfig{};
    renderConfig.HeightmapWidth = 3;
    renderConfig.HeightmapHeight = 3;
    renderConfig.WorldSizeX = kSize;
    renderConfig.WorldSizeZ = kSize;
    const PagedTE::TerrainHandle render = service.CreateTerrain(renderConfig);
    tiled->GlobalGpuHandleIndex = render.Index;
    tiled->GlobalGpuHandleGeneration = render.Generation;
    component.TiledTerrainHandle = tiledHandle.Index;
    component.TiledTerrainGeneration = tiledHandle.Generation;
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate<Components::Terrain>(entity, component);
    world.AddComponentImmediate<Components::WorldTransform>(entity, Components::WorldTransform{});

    const float32 originX = tiled->Corner().Float32X();
    const float32 originZ = tiled->Corner().Float32Z();
    const PagedTE::TiledRenderExtent extent = PagedTE::ComputeTiledRenderExtent(tiled->Config);
    const Mathematics::Vector3 camera{originX + 10.0f, 10.0f, originZ + 10.0f};
    const Mathematics::WorldPosition eye = Mathematics::WorldPosition::FromVector3(camera);
    PagedTE::TerrainPages& pages = service.GetTerrainPages();
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    for (uint64 frame = 1; frame < 2000 && PagedColliderTerrain::CountPageColliders(world) != 8 * 8; ++frame)
    {
        SetGroundPointsOf(world, pages);
        PagedTE::RequestTiledTerrainPages(service, device.get(), *tiled, extent, render, "Function512", 0.0f, kHeightScale,
                                          component.TargetPixelError, {&eye, 1}, {}, 0.0f);
        pages.Update(frame, 1.0f / 60.0f, false, 2);
        terrainPhysics.Update(world, 1.0f / 60.0f);
        world.ProcessCommands();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    const PagedTE::SurfaceHeightQuery query = service.SurfaceQuery(component, Components::WorldTransform{});
    const Mathematics::Vector3 points[] = {camera, {originX + 470.3f, 10.0f, originZ + 81.7f}};
    for (const Mathematics::Vector3& point : points)
    {
        PagedTE::SurfaceHeightSample sample;
        ASSERT_TRUE(query.SampleHeight(Mathematics::WorldPosition::FromVector3(point), PagedTE::SurfaceHeightPolicy::RequireFinest, sample))
            << "no finest height at (" << point.x << ", " << point.z << ")";
        EXPECT_NEAR(sample.Height, BowlOnAPlane::Height(point.x - originX, point.z - originZ), 1.0e-3f);
    }

    ASSERT_EQ(PagedColliderTerrain::CountPageColliders(world), 8 * 8);
    PhysicsECS::PhysicsInitSystem init;
    init.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();

    constexpr float32 kLowestX = 250.0f;
    constexpr float32 kLowestZ = 250.0f;
    const float32 ground = BowlOnAPlane::Height(kLowestX, kLowestZ);
    PhysicsWorld& pw = PhysicsECS::PhysicsWorldService::Get();
    CapsuleShapeDef capsuleDef{};
    BodySettings capsuleSettings{};
    capsuleSettings.shape = pw.CreateShape(capsuleDef);
    capsuleSettings.motionType = MotionType::Dynamic;
    capsuleSettings.layer = Layers::Dynamic;
    capsuleSettings.mass = 1.0f;
    const float32 standing = capsuleDef.halfHeight + capsuleDef.radius;
    capsuleSettings.position = WorldPosition{originX + kLowestX, ground + standing + 0.25f, originZ + kLowestZ};
    const BodyHandle capsule = pw.CreateBody(capsuleSettings);
    ASSERT_TRUE(capsule.IsValid());
    for (int step = 0; step < 120; ++step)
        pw.Step(1.0f / 60.0f, 1);
    EXPECT_NEAR(pw.GetBodyTransform(capsule).position.Y, ground + standing, 0.02)
        << "the capsule did not come to rest on the function's height";
}

// A 576 x 300 m terrain paged on its tile lattice, which reaches past x = 576 m: the page that
// crosses the authored edge has ground up to the edge and none past it.
TEST(Physics, ThePageColliderOverTheAuthoredEdgeHasNoGroundPastIt)
{
    using namespace GameEngine;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world, 576.0f, 300.0f);
    const PagedTE::TiledTerrainData* tiled = PagedTE::TerrainService::Get().GetTiledTerrainData(terrain.Paged.Tiled);
    ASSERT_NE(tiled, nullptr);
    const PagedTE::TiledRenderExtent extent = PagedTE::ComputeTiledRenderExtent(tiled->Config);
    ASSERT_GE(extent.WorldSizeX, 588.0f) << "the premise: the tile lattice reaches past the authored edge";
    PagedTE::PageRequestTerrain& shape = terrain.Paged.Request.Shape;
    shape.SamplesX = extent.UnifiedWidth;
    shape.SamplesZ = extent.UnifiedHeight;
    shape.LatticeSizeX = extent.WorldSizeX;
    shape.LatticeSizeZ = extent.WorldSizeZ;

    // Page 4 on X (lattice samples 512 to 640) crosses the edge at 576.
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    const Mathematics::Vector3 camera = terrain.At(560.0f, 150.0f);
    for (int attempt = 0; attempt < 2000 && !PagedColliderTerrain::FindPageCollider(world, 4, 1).IsValid(); ++attempt)
    {
        terrain.Frame(world, terrainPhysics, camera);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(PagedColliderTerrain::FindPageCollider(world, 4, 1).IsValid()) << "page (4, 1) never got a collider";
    PhysicsECS::PhysicsInitSystem init;
    init.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();

    float32 y = 0.0f;
    const Mathematics::Vector3 inside = terrain.At(575.5f, 150.0f);
    const Mathematics::Vector3 nextCell = terrain.At(576.5f, 150.0f);
    const Mathematics::Vector3 past = terrain.At(588.0f, 150.0f);
    EXPECT_TRUE(GroundUnder(inside.x, inside.z, y)) << "no ground inside the authored edge";
    EXPECT_FALSE(GroundUnder(nextCell.x, nextCell.z, y)) << "ground in the cell past the authored edge, at y = " << y;
    EXPECT_FALSE(GroundUnder(past.x, past.z, y)) << "ground 12 m past the authored edge, at y = " << y;
}

// When the camera moves on, the pages it left lose their colliders and their page slots, and the
// pages it reached get theirs.
TEST(Physics, APageColliderIsTornDownWhenItsPageLeavesEveryWindow)
{
    using namespace GameEngine;
    using GameEngine::Components::TerrainPageCollider;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    ASSERT_TRUE(terrain.ProvisionUntil(world, terrainPhysics, terrain.At(300.0f, 300.0f), 4));
    const ECS::EntityHandle left = PagedColliderTerrain::FindPageCollider(world, 2, 2);
    ASSERT_TRUE(left.IsValid());
    const TerrainPageCollider tag = *world.GetComponent<TerrainPageCollider>(left);

    // Local (1500, 700): pages 11..12 x 5..6.
    ASSERT_TRUE(terrain.ProvisionUntil(world, terrainPhysics, terrain.At(1500.0f, 700.0f), 4));
    terrain.Frame(world, terrainPhysics, terrain.At(1500.0f, 700.0f));
    EXPECT_EQ(PagedColliderTerrain::CountPageColliders(world), 4);
    EXPECT_FALSE(world.IsValid(left)) << "the page the camera left kept its collider";
    EXPECT_EQ(PagedTE::TerrainService::Get().ResolvePageCollider(tag.PhysicsHandleIndex, tag.PhysicsHandleGeneration),
              nullptr)
        << "the page slot was not released";
    EXPECT_TRUE(PagedColliderTerrain::FindPageCollider(world, 11, 5).IsValid());
}

// A page slot release checks the generation: a handle kept past its release frees nothing, even
// when a new slot took its index. ReleaseAllPagePhysicsHandles (Play exit) frees every slot.
TEST(Physics, AStalePageSlotReleaseFreesNothingAndReleaseAllFreesEverySlot)
{
    using namespace GameEngine;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    PagedTE::TerrainService& service = PagedTE::TerrainService::Get();
    // The camera at local (300, 300) brings pages 1..2 x 1..2 to the CPU.
    PagedTE::TerrainService::PagePhysicsHandle stale{};
    for (int attempt = 0; attempt < 2000 && stale.Index == 0; ++attempt)
    {
        terrain.StreamPages(world, terrain.At(300.0f, 300.0f));
        stale = service.AcquirePagePhysicsHandle(
            service.SurfaceQuery(terrain.Paged.Component, Components::WorldTransform{}), 1, 1);
        if (stale.Index == 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_NE(stale.Index, 0u) << "page (1, 1) never reached the CPU";
    service.ReleasePagePhysicsHandle(stale.Index, stale.Generation);

    const PagedTE::SurfaceHeightQuery query = service.SurfaceQuery(terrain.Paged.Component, Components::WorldTransform{});
    const PagedTE::TerrainService::PagePhysicsHandle reused = service.AcquirePagePhysicsHandle(query, 1, 1);
    const PagedTE::TerrainService::PagePhysicsHandle other = service.AcquirePagePhysicsHandle(query, 2, 2);
    ASSERT_EQ(reused.Index, stale.Index) << "the new slot did not take the released index";
    ASSERT_NE(reused.Generation, stale.Generation);
    ASSERT_NE(other.Index, 0u);

    service.ReleasePagePhysicsHandle(stale.Index, stale.Generation);
    EXPECT_NE(service.ResolvePageCollider(reused.Index, reused.Generation), nullptr)
        << "a stale release freed the slot that took its index";
    EXPECT_NE(service.ResolvePageCollider(other.Index, other.Generation), nullptr);

    service.ReleaseAllPagePhysicsHandles();
    EXPECT_EQ(service.ResolvePageCollider(reused.Index, reused.Generation), nullptr);
    EXPECT_EQ(service.ResolvePageCollider(other.Index, other.Generation), nullptr);
}

// Page collider entities are engine-created runtime state: they carry RuntimeOnlyEntity, and a saved
// scene holds the terrain and none of them.
TEST(Physics, PageColliderEntitiesAreRuntimeOnlyAndExcludedFromSave)
{
    using namespace GameEngine;
    using GameEngine::Components::RuntimeOnlyEntity;
    using GameEngine::Components::TerrainPageCollider;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    ASSERT_TRUE(terrain.ProvisionUntil(world, terrainPhysics, terrain.At(300.0f, 300.0f), 4));

    int tagged = 0;
    world.Query<ECS::Read<TerrainPageCollider>>().Each([&](ECS::EntityHandle entity, const TerrainPageCollider&) {
        tagged += world.HasComponent<RuntimeOnlyEntity>(entity) ? 1 : 0;
    });
    EXPECT_EQ(tagged, 4);

    const auto scenePath = std::filesystem::temp_directory_path() / "ge_page_collider_runtime_only.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));
    ECS::World reloaded;
    ASSERT_TRUE(Scene::ReadSceneInto(reloaded, scenePath, Scene::SceneReadOptions{}));
    int reloadedTotal = 0;
    int reloadedColliders = 0;
    for (auto* arch : reloaded.GetAllArchetypes())
    {
        if (!arch)
            continue;
        for (const auto& h : arch->CollectEntities())
        {
            if (!h.IsValid() || !reloaded.IsValid(h))
                continue;
            ++reloadedTotal;
            reloadedColliders += reloaded.HasComponent<TerrainPageCollider>(h) ? 1 : 0;
        }
    }
    EXPECT_GE(reloadedTotal, 1) << "the authored terrain entity must survive the round-trip";
    EXPECT_EQ(reloadedColliders, 0);
    std::error_code ec;
    std::filesystem::remove(scenePath, ec);
}

// Provisioning, the deferred flush and PhysicsInit called directly: each page collider lands with
// the transform and the static layer the provisioning queued, under its page.
TEST(Physics, PageCollidersStandUnderTheirPages)
{
    using namespace GameEngine;
    using GameEngine::Components::PhysicsCollider;
    using GameEngine::Components::TerrainPageCollider;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    ASSERT_TRUE(terrain.ProvisionUntil(world, terrainPhysics, terrain.At(300.0f, 300.0f), 4));
    world.Query<ECS::Read<TerrainPageCollider>, ECS::Read<PhysicsCollider>>().Each(
        [](const TerrainPageCollider& tag, const PhysicsCollider& collider) {
            EXPECT_EQ(collider.layer, Physics::Layers::Static) << "page " << tag.PageX << ", " << tag.PageZ;
        });
    PhysicsECS::PhysicsInitSystem init;
    init.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();
    ExpectPageCollidersUnderTheirPages(world, terrain);
}

// Through the modules' own schedule (TerrainPhysics, TransformHierarchy, PhysicsInit, the flush
// before each frame), with the whole CPU window streamed first (the schedule streams no pages): the
// page colliders a frame provisions are built under their pages on the next.
TEST(Physics, PageCollidersStandUnderTheirPagesThroughTheFrameSchedule)
{
    using namespace GameEngine;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    ASSERT_TRUE(terrain.StreamPagesUntilTheWindowLands(world, terrain.At(300.0f, 300.0f)));

    ECS::SystemScheduleBuilder builder;
    builder.Add<Engine::Renderer::TransformHierarchySystem>("TransformHierarchy", ECS::SystemPhase::Extraction, 1);
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    PagedTE::AddTerrainSystemsToSchedule(builder, nullptr);
    ECS::SystemManager manager;
    // Partial: the rendering, spline and CBT systems the terrain systems also name are absent.
    builder.BuildAndRegisterWithWaves(manager, ECS::ScheduleCompleteness::Partial);
    ASSERT_TRUE(manager.GetExecutionPlan().IsValid());
    for (int frame = 0; frame < 2; ++frame)
    {
        world.ProcessCommands();
        manager.Update(world, 1.0f / 60.0f);
    }
    ExpectPageCollidersUnderTheirPages(world, terrain);
}

namespace
{
// The wave of the named system in the manager's execution plan, or the wave count when it is absent.
std::size_t WaveOfSystem(const GameEngine::ECS::SystemManager& manager, std::string_view name)
{
    const auto& waves = manager.GetExecutionPlan().Waves;
    for (std::size_t wave = 0; wave < waves.size(); ++wave)
        for (const std::size_t system : waves[wave].SystemIndices)
            if (const char* systemName = manager.GetSequentialSystemName(system); systemName && name == systemName)
                return wave;
    return waves.size();
}

// Stands in for a system of another module under the name it is scheduled by. Not final: the builder
// wraps it in a class that derives from it.
class ScheduleStubSystem : public GameEngine::ECS::ISystem
{
public:
    const char* GetName() const override { return "ScheduleStub"; }
    void Update(GameEngine::ECS::World&, GameEngine::float32) override {}
};
} // namespace

// The terrain extraction reads the physics world (the ground points' body velocities), so it runs in a
// wave after PhysicsWorldBootstrap, which makes that world. The stub bootstrap follows TerrainModifiers,
// as the extraction does, so only the extraction's edge to it puts the extraction one wave later.
TEST(Physics, TheTerrainExtractionRunsAfterThePhysicsWorldBootstrap)
{
    using namespace GameEngine;
    ECS::SystemScheduleBuilder builder;
    PagedTE::AddTerrainSystemsToSchedule(builder, nullptr);
    builder.Add<ScheduleStubSystem>("PhysicsWorldBootstrap", ECS::SystemPhase::Extraction, 1, {"TerrainModifiers"});
    ECS::SystemManager manager;
    // Partial: the rendering, spline, CBT and hierarchy systems the terrain systems also name are absent.
    builder.BuildAndRegisterWithWaves(manager, ECS::ScheduleCompleteness::Partial);
    const std::size_t bootstrap = WaveOfSystem(manager, "PhysicsWorldBootstrap");
    const std::size_t extraction = WaveOfSystem(manager, "TerrainExtraction");
    ASSERT_LT(bootstrap, manager.GetExecutionPlan().Waves.size());
    ASSERT_LT(extraction, manager.GetExecutionPlan().Waves.size());
    EXPECT_GT(extraction, bootstrap);
}

// When a page leaves every window its body is freed at once and its entity destroyed at the next
// flush; until then the entity's body state is cleared, so nothing touches the freed Jolt handle.
TEST(Physics, APageColliderLeftByItsWindowClearsItsBodyStateBeforeTheDeferredDestroy)
{
    using namespace GameEngine;
    using GameEngine::Components::PhysicsBody;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    ASSERT_TRUE(terrain.ProvisionUntil(world, terrainPhysics, terrain.At(300.0f, 300.0f), 4));
    PhysicsECS::PhysicsInitSystem init;
    init.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();
    const ECS::EntityHandle orphan = PagedColliderTerrain::FindPageCollider(world, 2, 2);
    ASSERT_TRUE(orphan.IsValid());
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(orphan)->initialized);

    // The window moves away; the sweep runs, the flush does not.
    terrain.StreamPages(world, terrain.At(1500.0f, 700.0f));
    terrainPhysics.Update(world, 1.0f / 60.0f);

    ASSERT_TRUE(world.IsValid(orphan)) << "DestroyEntity should still be pending (deferred)";
    const auto* body = world.GetComponent<PhysicsBody>(orphan);
    ASSERT_NE(body, nullptr);
    EXPECT_FALSE(body->initialized);
    EXPECT_FALSE(body->body.IsValid());
    EXPECT_FALSE(body->shape.IsValid());
    world.ProcessCommands();
    EXPECT_FALSE(world.IsValid(orphan));
}

// Two terrain entities sharing one tiled handle (an editor duplicate before re-provisioning) get one
// collider per window page, not two.
TEST(Physics, DuplicatedPagedTerrainEntitiesProvisionPageCollidersOnce)
{
    using namespace GameEngine;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    const ECS::EntityHandle duplicate = world.CreateEntity();
    world.AddComponentImmediate<Components::Terrain>(duplicate, terrain.Paged.Component);
    world.AddComponentImmediate<Components::WorldTransform>(duplicate, Components::WorldTransform{});
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    ASSERT_TRUE(terrain.ProvisionUntil(world, terrainPhysics, terrain.At(300.0f, 300.0f), 4));
    terrain.Frame(world, terrainPhysics, terrain.At(300.0f, 300.0f));
    EXPECT_EQ(PagedColliderTerrain::CountPageColliders(world), 4);
}

namespace
{
// A page collider: the index of its tiled terrain and its page, ordered by terrain, then by page.
struct PageColliderPage
{
    GameEngine::uint32 TerrainIndex = 0;
    GameEngine::uint32 PageX = 0;
    GameEngine::uint32 PageZ = 0;

    auto operator<=>(const PageColliderPage&) const = default;
};

// Every page collider of `world`, switched off or not, sorted.
std::vector<PageColliderPage> PageColliderPages(GameEngine::ECS::World& world)
{
    std::vector<PageColliderPage> pages;
    world.Query<GameEngine::ECS::Read<GameEngine::Components::TerrainPageCollider>>().IncludeDisabled().Each(
        [&pages](const GameEngine::Components::TerrainPageCollider& tag) {
            pages.push_back(PageColliderPage{tag.TiledIndex, tag.PageX, tag.PageZ});
        });
    std::sort(pages.begin(), pages.end());
    return pages;
}

// A new TerrainPhysicsSystem has no earlier update. Its update of `world` must keep the page colliders as
// they are: the system that ran before it left none that a new one tears down or adds.
void ExpectANewSystemKeepsThePageColliders(GameEngine::ECS::World& world)
{
    const std::vector<PageColliderPage> before = PageColliderPages(world);
    PagedTE::TerrainPhysicsSystem fresh;
    fresh.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();
    EXPECT_EQ(PageColliderPages(world), before) << "a new system changes the page colliders";
}

// One frame of the paged terrains `terrains` with one camera at `camera`: their height pages in one pages
// update (an update forgets a terrain that no request named), then the system's update and the flush.
void FrameOfTerrains(GameEngine::ECS::World& world, PagedTE::TerrainPhysicsSystem& system,
                     std::initializer_list<const PagedColliderTerrain*> terrains,
                     const GameEngine::Mathematics::Vector3& camera, GameEngine::uint64 frame)
{
    PagedTE::TerrainPages& pages = PagedTE::TerrainService::Get().GetTerrainPages();
    SetGroundPointsOf(world, pages);
    const GameEngine::Mathematics::WorldPosition eye = GameEngine::Mathematics::WorldPosition::FromVector3(camera);
    for (const PagedColliderTerrain* terrain : terrains)
        pages.Request(terrain->Paged.Request, {&eye, 1}, PagedColliderTerrain::View());
    pages.Update(frame, 1.0f / 60.0f, false, 2);
    system.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();
}
} // namespace

// A steady update of a paged terrain's colliders asks for no memory: the system keeps its list of paged
// terrains and their window pages from update to update. The camera and four dynamic bodies open five
// windows of 2 x 2 pages: 20 window pages.
TEST(Physics, ASteadyUpdateOfThePageCollidersAsksForNoMemory)
{
    using namespace GameEngine;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    // Local (1000, 300): window 7..8 x 1..2; (1800, 300): 13..14 x 1..2; (300, 900): 1..2 x 6..7;
    // (1000, 900): 7..8 x 6..7. The camera's window is 1..2 x 1..2.
    for (const Mathematics::Vector3& body : {terrain.At(1000.0f, 300.0f), terrain.At(1800.0f, 300.0f),
                                             terrain.At(300.0f, 900.0f), terrain.At(1000.0f, 900.0f)})
        AddDynamicBody(world, body);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    const Mathematics::Vector3 camera = terrain.At(300.0f, 300.0f);
    ASSERT_TRUE(terrain.ProvisionUntil(world, terrainPhysics, camera, 20));
    terrain.Frame(world, terrainPhysics, camera);

    std::uint64_t allocations = 0;
    {
        const Memory::AllocationCountScope probe(Memory::CountWindow::ThisThread);
        terrainPhysics.Update(world, 1.0f / 60.0f);
        allocations = probe.Count();
    }
    EXPECT_EQ(PagedColliderTerrain::CountPageColliders(world), 20);

    // Local (1800, 900): a fifth body opens window 13..14 x 6..7. The update after its pages land
    // provisions their colliders and asks for memory: the probe sees the system's requests.
    AddDynamicBody(world, terrain.At(1800.0f, 900.0f));
    ASSERT_TRUE(terrain.StreamPagesUntilTheWindowLands(world, camera));
    std::uint64_t provisionAllocations = 0;
    {
        const Memory::AllocationCountScope probe(Memory::CountWindow::ThisThread);
        terrainPhysics.Update(world, 1.0f / 60.0f);
        provisionAllocations = probe.Count();
    }
    world.ProcessCommands();
    EXPECT_EQ(PagedColliderTerrain::CountPageColliders(world), 24);

    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(allocations, 0u) << "a steady update asked for memory";
    EXPECT_GT(provisionAllocations, 0u) << "the probe must see the update that provisions page colliders";
}

// The update after a window shrinks tears down the colliders of the pages that left it, as a new system
// does. The body's pages get their colliders last, so their keys stay in the system's window set after
// that update: a set that the next update does not clear keeps those colliders.
TEST(Physics, TheUpdateAfterAWindowShrinksKeepsNoColliderOfThePagesThatLeftIt)
{
    using namespace GameEngine;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain terrain(world);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    // Local (300, 700): the camera's window is 1..2 x 4..5.
    const Mathematics::Vector3 camera = terrain.At(300.0f, 700.0f);
    ASSERT_TRUE(terrain.ProvisionUntil(world, terrainPhysics, camera, 4));
    // Local (1800, 300): the body's window is 13..14 x 1..2.
    const ECS::EntityHandle body = AddDynamicBody(world, terrain.At(1800.0f, 300.0f));
    ASSERT_TRUE(terrain.ProvisionUntil(world, terrainPhysics, camera, 8));
    ExpectANewSystemKeepsThePageColliders(world);

    world.DestroyEntity(body);
    world.ProcessCommands();
    terrain.Frame(world, terrainPhysics, camera);
    EXPECT_EQ(PagedColliderTerrain::CountPageColliders(world), 4) << "a page that left the window kept its collider";
    ExpectANewSystemKeepsThePageColliders(world);
}

// Two paged terrains, then one: the update after the first terrain goes tears down its colliders and keeps
// the second terrain's, as a new system does. The second terrain takes the first place in the system's list.
TEST(Physics, TheUpdateAfterAPagedTerrainGoesKeepsOnlyTheCollidersOfTheOther)
{
    using namespace GameEngine;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    PagedColliderTerrain first(world);
    PagedColliderTerrain second(world);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    const Mathematics::Vector3 camera = first.At(300.0f, 300.0f);
    uint64 frame = 1;
    for (; frame < 2000 && PagedColliderTerrain::CountPageColliders(world) != 8; ++frame)
    {
        FrameOfTerrains(world, terrainPhysics, {&first, &second}, camera, frame);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(PagedColliderTerrain::CountPageColliders(world), 8) << "the two camera windows never got colliders";
    ExpectANewSystemKeepsThePageColliders(world);

    world.DestroyEntity(first.Entity);
    world.ProcessCommands();
    FrameOfTerrains(world, terrainPhysics, {&second}, camera, frame);
    const std::vector<PageColliderPage> pages = PageColliderPages(world);
    EXPECT_EQ(pages.size(), 4u);
    EXPECT_TRUE(std::ranges::all_of(pages, [&second](const PageColliderPage& page) {
        return page.TerrainIndex == second.Paged.Tiled.Index;
    })) << "the terrain that went kept a collider";
    ExpectANewSystemKeepsThePageColliders(world);
}

// ---- Streamed planet page bodies (design page-streaming-planets-r4-colliders 5) ----

namespace
{
using GameEngine::Components::TerrainPlanetPageCollider;

// A streamed 2 km planet centered on `center`, its pages generated at a constant height with
// `level0Texel` meters between level-0 samples. The test streams its pages each frame as the
// extraction does, with one camera relative to the center.
class StreamedColliderPlanet
{
public:
    static constexpr GameEngine::float64 kRadius = 2000.0;

    StreamedColliderPlanet(GameEngine::ECS::World& world, GameEngine::float32 height,
                           const GameEngine::Mathematics::WorldPosition& center = {},
                           GameEngine::float32 level0Texel = 2.0f)
    {
        using namespace GameEngine;
        Entity = world.CreateEntity();
        Components::Terrain terrain{};
        terrain.Domain = Components::TerrainDomain::Spherical;
        terrain.PlanetRadius = static_cast<float32>(kRadius);
        world.AddComponentImmediate<Components::Terrain>(Entity, terrain);
        Components::WorldTransform transform{};
        transform.Position = center;
        world.AddComponentImmediate<Components::WorldTransform>(Entity, transform);
        Request.Center = center;
        Request.Planet = Entity;
        Request.GpuPages = false;
        Request.Name = "planet";
        Request.Shape.ReferenceRadius = kRadius;
        Request.Shape.FaceSamples = PagedTE::PlanetFaceSamples(kRadius, level0Texel);
        Level0Texel = level0Texel;
        SetHeight(height, 1);
    }

    // Generates the pages at `height` meters above the reference radius; a new `identity` restarts the
    // stream, as a relief or radius edit does.
    void SetHeight(GameEngine::float32 height, GameEngine::uint64 identity)
    {
        using namespace GameEngine;
        PageStreaming::GeneratedPlanetLattice lattice;
        lattice.ReferenceRadius = kRadius;
        lattice.FaceSamples = Request.Shape.FaceSamples;
        lattice.HeightRow = [height](std::span<const Mathematics::Vector3>, float32, std::span<float32> outHeights) {
            std::fill(outHeights.begin(), outHeights.end(), height);
        };
        lattice.HeightRange = [height](const Mathematics::Vector3&, float32, float32) {
            return PageStreaming::PageHeightRange{height, height};
        };
        Request.SourceIdentity = identity;
        Request.Source.Generated = std::make_shared<const PageStreaming::GeneratedHeightPageProvider>(lattice);
    }

    void Frame(GameEngine::ECS::World& world, PagedTE::TerrainPhysicsSystem& system,
               const GameEngine::Mathematics::Vector3& camera)
    {
        StreamPages(world, {&camera, 1});
        system.Update(world, 1.0f / 60.0f);
        world.ProcessCommands();
    }

    // A frame that renders no view: the extraction requests the planet with no camera.
    void FrameWithNoView(GameEngine::ECS::World& world, PagedTE::TerrainPhysicsSystem& system)
    {
        StreamPages(world, {});
        system.Update(world, 1.0f / 60.0f);
        world.ProcessCommands();
    }

    void StreamPages(GameEngine::ECS::World& world, std::span<const GameEngine::Mathematics::Vector3> cameras)
    {
        PagedTE::TerrainPages& pages = PagedTE::TerrainService::Get().GetTerrainPages();
        SetGroundPointsOf(world, pages);
        pages.RequestPlanet(Request, cameras, PagedColliderTerrain::View());
        pages.Update(m_Frame++, 1.0f / 60.0f, false, 2);
    }

    // The pages that get a body in the planet's CPU windows now.
    size_t BodyPageCount() const { return BodyPages().size(); }

    std::vector<GameEngine::PageStreaming::PageAddress> BodyPages() const
    {
        PagedTE::PlanetCpuView view;
        const PagedTE::TerrainPages* pages = PagedTE::TerrainService::Get().FindTerrainPages();
        if (!pages || !pages->FindPlanetCpuView(Request.Planet, view))
            return {};
        return {view.BodyPages.begin(), view.BodyPages.end()};
    }

    // Frames until every body page has a body on the current stream. False when that never happens.
    bool ProvisionUntil(GameEngine::ECS::World& world, PagedTE::TerrainPhysicsSystem& system,
                        const GameEngine::Mathematics::Vector3& camera)
    {
        for (int attempt = 0; attempt < 2000; ++attempt)
        {
            Frame(world, system, camera);
            const size_t wanted = BodyPageCount();
            if (wanted != 0 && CountBodies(world, Request.SourceIdentity) == static_cast<int>(wanted))
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }

    // The planet page bodies whose samples came from stream `identity`; 0 counts every body.
    static int CountBodies(GameEngine::ECS::World& world, GameEngine::uint64 identity = 0)
    {
        int count = 0;
        world.Query<GameEngine::ECS::Read<TerrainPlanetPageCollider>>().Each(
            [&count, identity](const TerrainPlanetPageCollider& tag) {
                if (identity == 0 || tag.Epoch == identity)
                    ++count;
            });
        return count;
    }

    static std::vector<TerrainPlanetPageCollider> Bodies(GameEngine::ECS::World& world)
    {
        std::vector<TerrainPlanetPageCollider> tags;
        world.Query<GameEngine::ECS::Read<TerrainPlanetPageCollider>>().Each(
            [&tags](const TerrainPlanetPageCollider& tag) { tags.push_back(tag); });
        return tags;
    }

    GameEngine::ECS::EntityHandle Entity{};
    PagedTE::PlanetPagedRequest Request;
    GameEngine::float32 Level0Texel = 0.0f; ///< meters between level-0 samples

private:
    GameEngine::uint64 m_Frame = 1;
};

// A camera 5 m above the +Y pole of the planet.
const GameEngine::Mathematics::Vector3 kPoleCamera{0.0f, 2015.0f, 0.0f};

// The center of a planet whose +Y pole stands about 300 km from the origin.
constexpr GameEngine::float64 kFarPlanetCenterY = 297990.0;
const GameEngine::Mathematics::WorldPosition kFarPlanetCenter{0.0, kFarPlanetCenterY, 0.0};
// A center there that is not a 32-bit value: the nearest 32-bit value is 297,990.3125, 12.5 mm away.
constexpr GameEngine::float64 kOffGridPlanetCenterY = 297990.3;

// Builds the backend bodies of the collider entities and flushes their components.
void BuildBodies(GameEngine::ECS::World& world)
{
    GameEngine::PhysicsECS::PhysicsInitSystem init;
    init.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();
}
} // namespace

// The camera above the pole brings its window pages to the CPU: each gets one body, placed in its
// chart frame, and a ray down near the pole meets the drawn surface.
TEST(Physics, APlanetWindowPageGetsABodyAndARayDownMeetsTheDrawnSurface)
{
    using namespace GameEngine;
    constexpr float32 kHeight = 10.0f;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    StreamedColliderPlanet planet(world, kHeight);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    ASSERT_TRUE(planet.ProvisionUntil(world, terrainPhysics, kPoleCamera));
    BuildBodies(world);

    for (const TerrainPlanetPageCollider& tag : StreamedColliderPlanet::Bodies(world))
        EXPECT_EQ(tag.Face, 2u) << "a window page near the +Y pole lies on another face";
    for (const float32 offset : {0.0f, 3.25f, -11.5f})
    {
        float32 y = 0.0f;
        ASSERT_TRUE(GroundUnder(offset, -offset * 0.5f, y)) << "no planet body under offset " << offset;
        const float64 expected =
            std::sqrt(std::pow(StreamedColliderPlanet::kRadius + kHeight, 2.0) - 1.25 * offset * offset);
        EXPECT_NEAR(y, expected, 0.02) << "the planet body at offset " << offset << " is not the drawn surface";
    }
}

// The ground of a planet is pending until the body of its page is built, and only under the camera.
TEST(Physics, APlanetPageWithNoBuiltBodyIsPendingGround)
{
    using namespace GameEngine;
    constexpr float32 kHeight = 10.0f;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    StreamedColliderPlanet planet(world, kHeight);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    const Mathematics::WorldPosition overThePole{0.0, StreamedColliderPlanet::kRadius + kHeight + 1.0, 0.0};
    const Mathematics::WorldPosition overTheOtherPole{0.0, -overThePole.Y, 0.0};

    ASSERT_TRUE(planet.ProvisionUntil(world, terrainPhysics, kPoleCamera));
    planet.Frame(world, terrainPhysics, kPoleCamera);
    EXPECT_NE(PhysicsECS::FindPendingGround(world, overThePole), nullptr) << "its collider has no body yet";
    EXPECT_EQ(PhysicsECS::FindPendingGround(world, overTheOtherPole), nullptr);

    BuildBodies(world);
    planet.Frame(world, terrainPhysics, kPoleCamera);
    EXPECT_EQ(PhysicsECS::FindPendingGround(world, overThePole), nullptr);
    EXPECT_TRUE(PhysicsECS::GetPendingGround(world).empty());
}

namespace
{
// The pole's page bodies of a planet centered at (0, centerY, 0) are built at their exact positions: a
// ray down meets the drawn surface about that center within a millimeter.
void ExpectPoleBodiesMeetTheDrawnSurfaceWithinAMillimeter(GameEngine::float64 centerY)
{
    using namespace GameEngine;
    constexpr float32 kHeight = 10.0f;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    StreamedColliderPlanet planet(world, kHeight, Mathematics::WorldPosition{0.0, centerY, 0.0});
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    ASSERT_TRUE(planet.ProvisionUntil(world, terrainPhysics, kPoleCamera));
    BuildBodies(world);

    for (const float64 offset : {0.0, 3.25, -11.5, 7.125, 19.75})
    {
        Physics::RayCastQuery query{};
        query.origin = Physics::WorldPosition{offset, centerY + 2100.0, -offset * 0.5};
        query.direction = Physics::Vector3(0.0f, -1.0f, 0.0f);
        query.maxDistance = 200.0f;
        Physics::RayCastResult hit{};
        ASSERT_TRUE(PhysicsECS::PhysicsWorldService::Get().RayCast(query, hit) && hit.HasHit())
            << "no planet body under offset " << offset;
        const float64 expected =
            centerY + std::sqrt(std::pow(StreamedColliderPlanet::kRadius + kHeight, 2.0) - 1.25 * offset * offset);
        EXPECT_NEAR(hit.hitPoint.Y, expected, 0.001) << "the planet body at offset " << offset << " is not the drawn surface";
    }
}
} // namespace

// The pole's page bodies of a planet 300 km from the origin meet the drawn surface within a millimeter.
TEST(Physics, APlanetPageBodyFarFromTheOriginMeetsTheDrawnSurfaceWithinAMillimeter)
{
    ExpectPoleBodiesMeetTheDrawnSurfaceWithinAMillimeter(kFarPlanetCenterY);
}

// A planet whose center is not a 32-bit value: its page bodies stand about the exact center, not about
// the center rounded to 32 bits, so a ray down meets the drawn surface within a millimeter.
TEST(Physics, APlanetPageBodyAboutACenterThatIsNotA32BitValueMeetsTheDrawnSurfaceWithinAMillimeter)
{
    ExpectPoleBodiesMeetTheDrawnSurfaceWithinAMillimeter(kOffGridPlanetCenterY);
}

// A camera that leaves the pole for the other side of the planet takes the pole's pages out of every
// window: their bodies are torn down and their slots released.
TEST(Physics, APlanetPageBodyIsReleasedWhenItsPageLeavesEveryWindow)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    StreamedColliderPlanet planet(world, 10.0f);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    ASSERT_TRUE(planet.ProvisionUntil(world, terrainPhysics, kPoleCamera));
    const std::vector<TerrainPlanetPageCollider> poleBodies = StreamedColliderPlanet::Bodies(world);
    ASSERT_FALSE(poleBodies.empty());

    const Mathematics::Vector3 southCamera{0.0f, -2015.0f, 0.0f};
    ASSERT_TRUE(planet.ProvisionUntil(world, terrainPhysics, southCamera));
    planet.Frame(world, terrainPhysics, southCamera);
    for (const TerrainPlanetPageCollider& tag : StreamedColliderPlanet::Bodies(world))
        EXPECT_EQ(tag.Face, 3u) << "a body of a page outside every window is still alive";
    const PagedTE::TerrainService& service = PagedTE::TerrainService::Get();
    for (const TerrainPlanetPageCollider& tag : poleBodies)
        EXPECT_EQ(service.ResolvePageCollider(tag.PhysicsHandleIndex, tag.PhysicsHandleGeneration), nullptr)
            << "the slot of pole page (" << tag.PageX << ", " << tag.PageZ << ") was not released";
}

namespace
{
// One frame of `planet` through the extraction's driver (RequestPlanetHeightPages) with the exact eyes
// `cameras`, none for a frame that renders no view, then its page bodies.
void DriverFrame(GameEngine::ECS::World& world, PagedTE::TerrainPhysicsSystem& system,
                 const GameEngine::Rendering::IDevice& device, const StreamedColliderPlanet& planet,
                 const GameEngine::Components::Terrain& terrain, const GameEngine::Components::TerrainPlanetRelief& relief,
                 std::span<const GameEngine::Mathematics::WorldPosition> cameras, GameEngine::uint64 frame)
{
    PagedTE::TerrainService& service = PagedTE::TerrainService::Get();
    PagedTE::TerrainPages& pages = service.GetTerrainPages();
    SetGroundPointsOf(world, pages);
    // TerrainRenderedViews::PageFocalScale: 1 / tan(vfov / 2) of the views, 0 when there is none.
    const GameEngine::float32 focalScale = cameras.empty() ? 0.0f : 1.0f;
    PagedTE::RequestPlanetHeightPages(service, &device, planet.Request.Planet, planet.Request.Center,
                                      PagedTE::kNoRenderTerrain, "planet", terrain, relief, cameras, {}, focalScale);
    pages.Update(frame, 1.0f / 60.0f, false, 2);
    system.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();
}

// The entities of the planet page bodies, sorted, and whether each has its backend body.
std::vector<GameEngine::ECS::EntityHandle> BuiltPlanetBodies(GameEngine::ECS::World& world, bool& allBuilt)
{
    std::vector<GameEngine::ECS::EntityHandle> entities;
    allBuilt = true;
    world.Query<GameEngine::ECS::Read<TerrainPlanetPageCollider>, GameEngine::ECS::Read<GameEngine::Components::PhysicsBody>>()
        .Each([&entities, &allBuilt](GameEngine::ECS::EntityHandle entity, const TerrainPlanetPageCollider&,
                                     const GameEngine::Components::PhysicsBody& body) {
            entities.push_back(entity);
            allBuilt = allBuilt && body.body.IsValid();
        });
    std::sort(entities.begin(), entities.end());
    return entities;
}
} // namespace

// A frame that renders no view keeps the planet requested (issue 7663): every page body stays built,
// and the next frame with a view makes no body for ground that was already built.
TEST(Physics, APlanetKeepsItsPageBodiesThroughAFrameThatRendersNoView)
{
    using namespace GameEngine;
    Rendering::DeviceDesc desc{};
    desc.preferredAPI = Rendering::GraphicsAPI::Vulkan;
    desc.enableDynamicRendering = true;
    std::unique_ptr<Rendering::IDevice> device = Rendering::DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        GTEST_SKIP() << "no Vulkan device: the driver reads the CBT arm from it";

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    const StreamedColliderPlanet planet(world, 0.0f);
    Components::Terrain terrain = *world.GetComponent<Components::Terrain>(planet.Entity);
    terrain.SamplesPerMeter = 0.5f; // the fixture's 2 m between level-0 samples
    Components::TerrainPlanetRelief flat{};
    flat.Amplitude = 0.0f;
    const Mathematics::WorldPosition poleEye = Mathematics::WorldPosition::FromVector3(kPoleCamera);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    uint64 frame = 1;
    for (; frame < 2000; ++frame)
    {
        DriverFrame(world, terrainPhysics, *device, planet, terrain, flat, {&poleEye, 1}, frame);
        const size_t wanted = planet.BodyPageCount();
        if (wanted != 0 && StreamedColliderPlanet::CountBodies(world) == static_cast<int>(wanted))
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    BuildBodies(world);
    bool allBuilt = false;
    const std::vector<GameEngine::ECS::EntityHandle> built = BuiltPlanetBodies(world, allBuilt);
    ASSERT_FALSE(built.empty()) << "the pole camera's pages never got their bodies";
    ASSERT_TRUE(allBuilt);

    DriverFrame(world, terrainPhysics, *device, planet, terrain, flat, {}, ++frame);
    EXPECT_EQ(BuiltPlanetBodies(world, allBuilt), built) << "a frame with no view changed the planet's page bodies";
    EXPECT_TRUE(allBuilt) << "a frame with no view freed a page body";

    DriverFrame(world, terrainPhysics, *device, planet, terrain, flat, {&poleEye, 1}, ++frame);
    BuildBodies(world);
    EXPECT_EQ(BuiltPlanetBodies(world, allBuilt), built) << "the view came back and its ground was built again";
    EXPECT_TRUE(allBuilt);
}

// A planet 300 km out on +X with a world camera 15 m above its +Y pole: the driver gives the pages the camera
// from the planet's center, so the pole's pages get bodies, and every body lies on the +Y face. On +X, the world
// camera taken from the origin points at another face.
TEST(Physics, APlanetAwayFromTheOriginGetsItsPageBodiesUnderTheCameraThroughTheDriver)
{
    using namespace GameEngine;
    Rendering::DeviceDesc desc{};
    desc.preferredAPI = Rendering::GraphicsAPI::Vulkan;
    desc.enableDynamicRendering = true;
    std::unique_ptr<Rendering::IDevice> device = Rendering::DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        GTEST_SKIP() << "no Vulkan device: the driver reads the CBT arm from it";

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    const Mathematics::WorldPosition center{kFarPlanetCenterY, 0.0, 0.0};
    const StreamedColliderPlanet planet(world, 0.0f, center);
    Components::Terrain terrain = *world.GetComponent<Components::Terrain>(planet.Entity);
    terrain.SamplesPerMeter = 0.5f; // the fixture's 2 m between level-0 samples
    Components::TerrainPlanetRelief flat{};
    flat.Amplitude = 0.0f;
    const Mathematics::WorldPosition camera = center + kPoleCamera;
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    for (uint64 frame = 1; frame < 2000; ++frame)
    {
        DriverFrame(world, terrainPhysics, *device, planet, terrain, flat, {&camera, 1}, frame);
        const size_t wanted = planet.BodyPageCount();
        if (wanted != 0 && StreamedColliderPlanet::CountBodies(world) == static_cast<int>(wanted))
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const std::vector<TerrainPlanetPageCollider> bodies = StreamedColliderPlanet::Bodies(world);
    ASSERT_FALSE(bodies.empty()) << "the pole camera's pages never got their bodies";
    for (const TerrainPlanetPageCollider& tag : bodies)
        EXPECT_EQ(tag.Face, 2u) << "a body under the camera lies on another face than the +Y pole's";
}

// A camera 15 m above the ground of a planet 1e9 m out on +X, 25 m from its +Y pole along X: the page under
// the camera is in the CPU window. There the eye's 32-bit value is 25 m off (half its step is 32 m), and a
// window of 8 m pages reaches at most 12 m from the point it is built around.
TEST(Physics, ACameraOnTheGroundOfAPlanetFarFromTheOriginHasThePageUnderItInTheCpuWindow)
{
    using namespace GameEngine;
    Rendering::DeviceDesc desc{};
    desc.preferredAPI = Rendering::GraphicsAPI::Vulkan;
    desc.enableDynamicRendering = true;
    std::unique_ptr<Rendering::IDevice> device = Rendering::DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        GTEST_SKIP() << "no Vulkan device: the driver reads the CBT arm from it";

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    constexpr float32 kTexel = 1.0f / 16.0f;
    const Mathematics::WorldPosition center{1.0e9, 0.0, 0.0};
    const StreamedColliderPlanet planet(world, 0.0f, center, kTexel);
    Components::Terrain terrain = *world.GetComponent<Components::Terrain>(planet.Entity);
    terrain.SamplesPerMeter = 1.0f / kTexel;
    Components::TerrainPlanetRelief flat{};
    flat.Amplitude = 0.0f;
    const Mathematics::Vector3 planetLocalEye{25.0f, 2015.0f, 0.0f};
    const Mathematics::WorldPosition camera = center + planetLocalEye;
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    for (uint64 frame = 1; frame < 10 && planet.BodyPageCount() == 0; ++frame)
        DriverFrame(world, terrainPhysics, *device, planet, terrain, flat, {&camera, 1}, frame);

    PagedTE::PlanetCpuView view;
    ASSERT_TRUE(PagedTE::TerrainService::Get().GetTerrainPages().FindPlanetCpuView(planet.Request.Planet, view));
    std::vector<PageStreaming::PageAddress> underCamera;
    PagedTE::AppendPlanetWindowPages(view.Layout, planetLocalEye, underCamera);
    ASSERT_FALSE(underCamera.empty());
    const PageStreaming::PageAddress& page = underCamera.front();
    EXPECT_NE(std::find(view.BodyPages.begin(), view.BodyPages.end(), page), view.BodyPages.end())
        << "the page under the camera, (" << page.X << ", " << page.Z << ") on face " << uint32(page.Face)
        << ", is not in the planet's CPU window";
}

// With no view, a planet keeps the CPU windows of its last view's cameras, and a dynamic body that moves
// takes its window along: the pole camera's pages keep their bodies, and the body's new pages get theirs.
TEST(Physics, APlanetWithNoViewKeepsItsLastCamerasWindowsAndFollowsAMovingBody)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    StreamedColliderPlanet planet(world, 10.0f);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    const ECS::EntityHandle body = world.CreateEntity();
    Components::PhysicsBody physicsBody{};
    physicsBody.motionType = Physics::MotionType::Dynamic;
    world.AddComponentImmediate<Components::PhysicsBody>(body, physicsBody);
    Components::WorldTransform atThePole{};
    atThePole.Position.Y = 2010.5;
    world.AddComponentImmediate<Components::WorldTransform>(body, atThePole);
    ASSERT_TRUE(planet.ProvisionUntil(world, terrainPhysics, kPoleCamera));
    const std::vector<PageStreaming::PageAddress> poleWindow = planet.BodyPages();

    // The body moves to the +X side of the planet while no view renders it.
    Components::WorldTransform onTheSide{};
    onTheSide.Position.X = 2010.5;
    world.AddComponentImmediate<Components::WorldTransform>(body, onTheSide);
    bool provisioned = false;
    for (int attempt = 0; attempt < 2000 && !provisioned; ++attempt)
    {
        planet.FrameWithNoView(world, terrainPhysics);
        const size_t wanted = planet.BodyPageCount();
        provisioned = wanted > poleWindow.size() && StreamedColliderPlanet::CountBodies(world) == static_cast<int>(wanted);
        if (!provisioned)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const std::vector<PageStreaming::PageAddress> window = planet.BodyPages();
    for (const PageStreaming::PageAddress& page : poleWindow)
        EXPECT_NE(std::ranges::find(window, page), window.end())
            << "pole page (" << page.X << ", " << page.Z << ") left the window with the view";
    EXPECT_TRUE(provisioned) << "the moved body's pages never got their bodies with no view";
}

namespace
{
// A ray toward the planet's center that starts 100 m above the planet at unit direction `direction`: the
// distance from the center at which it meets a body, or false.
bool PlanetGroundAlong(const GameEngine::Mathematics::Vector3& direction, GameEngine::float64& outRadius)
{
    using namespace GameEngine;
    constexpr float64 kAbove = StreamedColliderPlanet::kRadius + 100.0;
    Physics::RayCastQuery query{};
    query.origin = Physics::WorldPosition{direction.x * kAbove, direction.y * kAbove, direction.z * kAbove};
    query.direction = Physics::Vector3(-direction.x, -direction.y, -direction.z);
    query.maxDistance = 200.0f;
    Physics::RayCastResult hit{};
    if (!PhysicsECS::PhysicsWorldService::Get().RayCast(query, hit) || !hit.HasHit())
        return false;
    outRadius = std::sqrt(hit.hitPoint.X * hit.hitPoint.X + hit.hitPoint.Y * hit.hitPoint.Y +
                          hit.hitPoint.Z * hit.hitPoint.Z);
    return true;
}

// A planet with the pole camera and one ground streaming source of `radius` meters on its +X side, its
// page bodies built, `level0Texel` meters between its level-0 samples. Returns how many pages get a body.
std::size_t ProvisionAPlanetWithASourceOnItsSide(GameEngine::ECS::World& world, GameEngine::float32 radius,
                                                 GameEngine::float32 level0Texel = 2.0f)
{
    using namespace GameEngine;
    StreamedColliderPlanet planet(world, 10.0f, {}, level0Texel);
    Components::WorldTransform onTheSide{};
    onTheSide.Position.X = StreamedColliderPlanet::kRadius + 10.0;
    const ECS::EntityHandle source = world.CreateEntity();
    world.AddComponentImmediate(source, onTheSide);
    world.AddComponentImmediate(source, Components::GroundStreamingSource{radius});
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    EXPECT_TRUE(planet.ProvisionUntil(world, terrainPhysics, kPoleCamera));
    BuildBodies(world);
    return planet.BodyPageCount();
}
} // namespace

// A ground streaming source far from the camera on a planet gets its page bodies: a ray down at the source
// meets the drawn surface.
TEST(Physics, AGroundStreamingSourceOnAPlanetHasGroundUnderItFarFromTheCamera)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    ProvisionAPlanetWithASourceOnItsSide(world, 0.0f);
    float64 ground = 0.0;
    ASSERT_TRUE(PlanetGroundAlong({1.0f, 0.0f, 0.0f}, ground)) << "no planet body under the source";
    EXPECT_NEAR(ground, StreamedColliderPlanet::kRadius + 10.0, 0.05) << "the body under the source is not the drawn surface";
}

// On a planet, a source's Radius reaches along the surface: 230 m from the source, past the 128 m that one
// window of 256 m pages is sure to reach, a source with a radius of 250 m has ground, and it keeps more
// pages than one with no radius.
TEST(Physics, AGroundStreamingSourceRadiusReachesAlongAPlanetsSurface)
{
    using namespace GameEngine;
    std::size_t onePlace = 0;
    {
        ScopedPhysicsWorldService svc(SmallDeterministicSettings());
        ScopedTerrainService terrainService;
        ECS::World world;
        onePlace = ProvisionAPlanetWithASourceOnItsSide(world, 0.0f);
    }
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    const std::size_t wide = ProvisionAPlanetWithASourceOnItsSide(world, 250.0f);
    EXPECT_GT(wide, onePlace) << "the radius kept no more pages";
    const float64 angle = 230.0 / (StreamedColliderPlanet::kRadius + 10.0);
    const Mathematics::Vector3 along{static_cast<float32>(std::cos(angle)), 0.0f, static_cast<float32>(std::sin(angle))};
    float64 ground = 0.0;
    ASSERT_TRUE(PlanetGroundAlong(along, ground)) << "no planet body 230 m from the source";
    EXPECT_NEAR(ground, StreamedColliderPlanet::kRadius + 10.0, 0.05);
}

// On a planet of 64 m pages (0.5 m between samples), a radius of 256 m needs more pages than the sources'
// share: the source keeps the ground at its place, has none 200 m away, past its own window, and the log
// says once that its radius was cut.
TEST(Physics, APlanetSourceWhoseRadiusDoesNotFitTheShareKeepsTheGroundAroundItsPlace)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines);
        ProvisionAPlanetWithASourceOnItsSide(world, 256.0f, 0.5f);
        Logger::Log::Flush();
    }
    float64 ground = 0.0;
    ASSERT_TRUE(PlanetGroundAlong({1.0f, 0.0f, 0.0f}, ground)) << "the source with a cut radius has no ground at its place";
    EXPECT_NEAR(ground, StreamedColliderPlanet::kRadius + 10.0, 0.05);
    const float64 angle = 200.0 / (StreamedColliderPlanet::kRadius + 10.0);
    const Mathematics::Vector3 along{static_cast<float32>(std::cos(angle)), 0.0f, static_cast<float32>(std::sin(angle))};
    EXPECT_FALSE(PlanetGroundAlong(along, ground)) << "the source with a cut radius keeps pages past its own window";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "1 of its ground streaming sources have a Radius that needs more of"), 1u)
        << "the cut radius is not said once";
}

// A stream restart (a new relief) keeps a body under a probe at every frame: the old body stays until
// the new stream's body for its page is built, then the probe meets the new surface.
TEST(Physics, APlanetStreamRestartKeepsABodyUnderAProbeAtEveryFrame)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    StreamedColliderPlanet planet(world, 10.0f);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    ASSERT_TRUE(planet.ProvisionUntil(world, terrainPhysics, kPoleCamera));
    BuildBodies(world);

    planet.SetHeight(20.0f, 2);
    bool onNewSurface = false;
    for (int frame = 0; frame < 2000 && !onNewSurface; ++frame)
    {
        planet.Frame(world, terrainPhysics, kPoleCamera);
        BuildBodies(world);
        float32 y = 0.0f;
        ASSERT_TRUE(GroundUnder(0.5f, 0.25f, y)) << "no body under the probe at frame " << frame << " of the restart";
        onNewSurface = std::abs(y - 2020.0f) < 0.05f;
        if (!onNewSurface)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(onNewSurface) << "the probe never met the restarted stream's surface";
    planet.Frame(world, terrainPhysics, kPoleCamera);
    BuildBodies(world);
    planet.Frame(world, terrainPhysics, kPoleCamera);
    EXPECT_EQ(StreamedColliderPlanet::CountBodies(world, 1), 0) << "a body of the old stream outlived its hand-over";
}

namespace
{
// The calls of profiler scope `name` in the last whole frame.
GameEngine::uint32 ScopeCalls(std::string_view name)
{
    std::vector<std::pair<std::string_view, GameEngine::Profiling::CpuProfiler::Sample>> samples;
    GameEngine::Profiling::CpuProfiler::Get().CopyFrameSamples(samples);
    for (const auto& [scope, sample] : samples)
        if (scope == name)
            return sample.count;
    return 0;
}

// A planet page body as one physics update left it: its backend body and the version of its slot.
struct PlanetBodyState
{
    GameEngine::ECS::EntityHandle Entity;
    GameEngine::uint32 Face = 0;
    GameEngine::Physics::BodyHandle Body;
    GameEngine::uint64 SlotVersion = 0;
    GameEngine::uint64 BuiltVersion = 0;
};

std::vector<PlanetBodyState> PlanetBodyStates(GameEngine::ECS::World& world)
{
    using namespace GameEngine;
    std::vector<PlanetBodyState> states;
    world.Query<ECS::Read<TerrainPlanetPageCollider>, ECS::Read<Components::PhysicsBody>,
                ECS::Read<Components::HeightFieldColliderShape>>()
        .Each([&states](ECS::EntityHandle entity, const TerrainPlanetPageCollider& tag,
                        const Components::PhysicsBody& body, const Components::HeightFieldColliderShape& shape) {
            const PhysicsECS::HeightFieldData data =
                PhysicsECS::GetHeightFieldDataProvider()(shape.dataHandle, shape.dataGeneration, shape.lastBuiltVersion);
            states.push_back({entity, tag.Face, body.body, data.version, shape.lastBuiltVersion});
        });
    return states;
}

// A point 10.5 m over the +X face center of a planet at the origin.
const GameEngine::Mathematics::Vector3 kPlanetSidePoint{2010.5f, 0.0f, 0.0f};

// Adds a dynamic body at `at` over a planet. The body windows follow the camera's in window order, the
// nearest to the camera first.
void AddPlanetProbe(GameEngine::ECS::World& world, const GameEngine::Mathematics::Vector3& at)
{
    using namespace GameEngine;
    const ECS::EntityHandle probe = world.CreateEntity();
    Components::PhysicsBody probeBody{};
    probeBody.motionType = Physics::MotionType::Dynamic;
    world.AddComponentImmediate<Components::PhysicsBody>(probe, probeBody);
    Components::WorldTransform transform{};
    transform.Position = Mathematics::WorldPosition::FromVector3(at);
    world.AddComponentImmediate<Components::WorldTransform>(probe, transform);
}

// The level-0 face point under the +Y pole of `planet`, on face 2.
GameEngine::PageStreaming::PageFacePoint PlanetPolePoint(const StreamedColliderPlanet& planet)
{
    return GameEngine::PageStreaming::EqualAngleFacePointOf(GameEngine::Mathematics::Vector3F64{0.0, 1.0, 0.0},
                                                            planet.Request.Shape.FaceSamples);
}

// Gives the request of `planet` the planet layers of the terrain service and their change record, as the
// extraction does.
void RequestPlanetLayers(StreamedColliderPlanet& planet)
{
    const PagedTE::TerrainService::PlanetPageOverlay* overlay =
        PagedTE::TerrainService::Get().FindPlanetPageOverlay(planet.Request.Planet);
    ASSERT_NE(overlay, nullptr);
    planet.Request.Overlay = overlay->Layer;
    planet.Request.Modifiers = overlay->Modifiers;
    planet.Request.OverlayVersion = overlay->Version;
    planet.Request.OverlayChanged = overlay->Changed;
    planet.Request.OverlayChangedSince = overlay->ChangedSince;
}
} // namespace

// One small dig on a planet whose window has the pole camera's pages and a dynamic body's pages on the
// +X face: only the body whose samples the dig changes takes a new version, and that body is updated in
// place. No other body refills and no body is rebuilt in full (#7664).
TEST(Physics, OneSmallDigOnAPlanetUpdatesOnlyTheBodyUnderItInPlace)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    StreamedColliderPlanet planet(world, 10.0f);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    PhysicsECS::PhysicsInitSystem init;
    AddPlanetProbe(world, kPlanetSidePoint);
    ASSERT_TRUE(planet.ProvisionUntil(world, terrainPhysics, kPoleCamera));
    init.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();
    const std::vector<PlanetBodyState> before = PlanetBodyStates(world);
    ASSERT_GE(before.size(), 6u) << "the window holds too few bodies to tell one refill from all";

    // A 4 x 4 sample dig of 0.5 m at the center of the page under the +Y pole (face 2).
    const uint32 faceSamples = planet.Request.Shape.FaceSamples;
    const PageStreaming::PageFacePoint pole = PlanetPolePoint(planet);
    ASSERT_EQ(pole.Face, 2u);
    constexpr uint32 kOwned = PageStreaming::kPageOwnedSamples;
    const uint32 centerX = static_cast<uint32>(pole.X) / kOwned * kOwned + kOwned / 2u;
    const uint32 centerZ = static_cast<uint32>(pole.Z) / kOwned * kOwned + kOwned / 2u;
    const PageStreaming::PageSampleRect dig{centerX - 2u, centerZ - 2u, centerX + 1u, centerZ + 1u};
    PagedTE::TerrainService& service = PagedTE::TerrainService::Get();
    service.WritePlanetPageLayer(planet.Request.Planet, PageStreaming::BuildPageStoreLevels(faceSamples, faceSamples),
                                 2u, dig, std::vector<float32>(static_cast<size_t>(dig.Width()) * dig.Height(), -0.5f));
    ASSERT_NO_FATAL_FAILURE(RequestPlanetLayers(planet));

    // Frames for every refill the window could start, a few each frame, to land. With no job pool a fill
    // runs in the frame that starts it.
    Profiling::CpuProfiler& profiler = Profiling::CpuProfiler::Get();
    const bool wasEnabled = profiler.IsEnabled();
    profiler.SetEnabled(true);
    profiler.BeginFrame();
    constexpr int kFramesForEveryRefill = 16;
    uint32 fills = 0;
    for (int frame = 0; frame < kFramesForEveryRefill; ++frame)
    {
        planet.Frame(world, terrainPhysics, kPoleCamera);
        profiler.BeginFrame();
        fills += ScopeCalls("Terrain.PlanetBodyFill");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    profiler.SetEnabled(wasEnabled);
    init.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();

    int refilled = 0;
    int rebuilt = 0;
    int inPlace = 0;
    for (const PlanetBodyState& after : PlanetBodyStates(world))
    {
        const auto old = std::ranges::find(before, after.Entity, &PlanetBodyState::Entity);
        ASSERT_NE(old, before.end()) << "the window gained a body";
        if (after.SlotVersion == old->SlotVersion)
            continue;
        ++refilled;
        if (after.Body != old->Body)
            ++rebuilt;
        else if (after.BuiltVersion == after.SlotVersion)
            ++inPlace;
    }
    EXPECT_EQ(refilled, 1) << "of " << before.size() << " bodies";
    EXPECT_EQ(rebuilt, 0) << "of " << before.size() << " bodies";
    EXPECT_EQ(inPlace, 1) << "of " << before.size() << " bodies";
#if GE_ENABLE_CPU_PROFILING
    // A fill reads the pages around its own: only bodies on the dig's face can read the dug page.
    const auto poleBodies = std::ranges::count(before, 2u, &PlanetBodyState::Face);
    ASSERT_LT(poleBodies, static_cast<std::ptrdiff_t>(before.size())) << "the dynamic body's window is not on +X";
    EXPECT_GE(fills, 1u);
    EXPECT_LE(fills, static_cast<uint32>(poleBodies)) << "a body the dig does not reach was filled again";
#endif
}

// A dig that reaches more bodies than one frame starts fills for (the bodies of two windows on face 2): the
// fill cap skips the bodies past it and the frame goes on, so after that frame every +X body holds the new
// layer version (the dig does not reach the +X bodies, and their window comes last).
TEST(Physics, ADigPastTheFillCapOfAFrameMovesEveryUnreachedBodyToTheNewVersion)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    StreamedColliderPlanet planet(world, 10.0f);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    AddPlanetProbe(world, Mathematics::Vector3(0.35f, 1.0f, 0.0f).Normalize() * 2010.5f);
    AddPlanetProbe(world, kPlanetSidePoint);
    ASSERT_TRUE(planet.ProvisionUntil(world, terrainPhysics, kPoleCamera));
    const std::vector<TerrainPlanetPageCollider> before = StreamedColliderPlanet::Bodies(world);
    const auto face2Bodies = std::ranges::count(before, 2u, &TerrainPlanetPageCollider::Face);
    ASSERT_GT(face2Bodies, 0);
    ASSERT_LT(face2Bodies, static_cast<std::ptrdiff_t>(before.size())) << "no window is on +X";

    // A dig of 0.5 m over 1280 x 1280 samples of face 2 around the pole: it reaches every body of face 2
    // and stays clear of the face's sides.
    const uint32 faceSamples = planet.Request.Shape.FaceSamples;
    const PageStreaming::PageFacePoint pole = PlanetPolePoint(planet);
    ASSERT_EQ(pole.Face, 2u);
    constexpr uint32 kHalf = 5u * PageStreaming::kPageOwnedSamples;
    const uint32 x = static_cast<uint32>(pole.X);
    const uint32 z = static_cast<uint32>(pole.Z);
    ASSERT_GT(std::min(x, z), kHalf + PageStreaming::kPageApronSamples);
    ASSERT_LT(std::max(x, z) + kHalf + PageStreaming::kPageApronSamples, faceSamples);
    const PageStreaming::PageSampleRect dig{x - kHalf, z - kHalf, x + kHalf - 1u, z + kHalf - 1u};
    PagedTE::TerrainService::Get().WritePlanetPageLayer(
        planet.Request.Planet, PageStreaming::BuildPageStoreLevels(faceSamples, faceSamples), 2u, dig,
        std::vector<float32>(static_cast<size_t>(dig.Width()) * dig.Height(), -0.5f));
    ASSERT_NO_FATAL_FAILURE(RequestPlanetLayers(planet));

    Profiling::CpuProfiler& profiler = Profiling::CpuProfiler::Get();
    const bool wasEnabled = profiler.IsEnabled();
    profiler.SetEnabled(true);
    profiler.BeginFrame();
    planet.Frame(world, terrainPhysics, kPoleCamera);
    profiler.BeginFrame();
    const uint32 fills = ScopeCalls("Terrain.PlanetBodyFill");
    profiler.SetEnabled(wasEnabled);

    PagedTE::PlanetCpuView view;
    ASSERT_TRUE(PagedTE::TerrainService::Get().GetTerrainPages().FindPlanetCpuView(planet.Request.Planet, view));
    ASSERT_EQ(view.LayerVersion, planet.Request.OverlayVersion);
    // A started fill lands in a later frame: after this frame, each body that the dig reaches has a version
    // other than the view's.
    std::ptrdiff_t oldFace2Bodies = 0;
    for (const TerrainPlanetPageCollider& tag : StreamedColliderPlanet::Bodies(world))
    {
        if (tag.Face == 2u)
            oldFace2Bodies += tag.LayerVersion != view.LayerVersion ? 1 : 0;
        else
            EXPECT_EQ(tag.LayerVersion, view.LayerVersion)
                << "body (" << tag.Face << ", " << tag.PageX << ", " << tag.PageZ << ") was left on the old version";
    }
#if GE_ENABLE_CPU_PROFILING
    EXPECT_LT(static_cast<std::ptrdiff_t>(fills), oldFace2Bodies) << "the frame filled every reached body: no cap";
#else
    static_cast<void>(fills);
#endif
}

// A body that lands in the frame of a dig, while the add of its tag is still deferred, starts its refill in
// that frame: one frame later every body holds the dig's layer version.
TEST(Physics, ABodyThatLandsInTheFrameOfADigStartsItsRefillInThatFrame)
{
#if GE_ENABLE_CPU_PROFILING
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    StreamedColliderPlanet planet(world, 10.0f);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    Profiling::CpuProfiler& profiler = Profiling::CpuProfiler::Get();
    const bool wasEnabled = profiler.IsEnabled();
    profiler.SetEnabled(true);
    // Frames until the first fills (the pole window's) start. With no job pool they land in the next frame.
    uint32 fills = 0;
    for (int frame = 0; frame < 2000 && fills == 0u; ++frame)
    {
        profiler.BeginFrame();
        planet.Frame(world, terrainPhysics, kPoleCamera);
        profiler.BeginFrame();
        fills = ScopeCalls("Terrain.PlanetBodyFill");
        if (fills == 0u)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    profiler.SetEnabled(wasEnabled);
    ASSERT_GT(fills, 0u);
    ASSERT_EQ(StreamedColliderPlanet::CountBodies(world), 0) << "a fill landed in the frame that started it";

    // The 4 x 4 sample dig of OneSmallDigOnAPlanetUpdatesOnlyTheBodyUnderItInPlace, at the pole page.
    const uint32 faceSamples = planet.Request.Shape.FaceSamples;
    const PageStreaming::PageFacePoint pole = PlanetPolePoint(planet);
    ASSERT_EQ(pole.Face, 2u);
    constexpr uint32 kOwned = PageStreaming::kPageOwnedSamples;
    const uint32 centerX = static_cast<uint32>(pole.X) / kOwned * kOwned + kOwned / 2u;
    const uint32 centerZ = static_cast<uint32>(pole.Z) / kOwned * kOwned + kOwned / 2u;
    const PageStreaming::PageSampleRect dig{centerX - 2u, centerZ - 2u, centerX + 1u, centerZ + 1u};
    PagedTE::TerrainService::Get().WritePlanetPageLayer(
        planet.Request.Planet, PageStreaming::BuildPageStoreLevels(faceSamples, faceSamples), pole.Face, dig,
        std::vector<float32>(static_cast<size_t>(dig.Width()) * dig.Height(), -0.5f));
    ASSERT_NO_FATAL_FAILURE(RequestPlanetLayers(planet));
    planet.Frame(world, terrainPhysics, kPoleCamera); // the fills land at layer version 0; the tags are deferred
    planet.Frame(world, terrainPhysics, kPoleCamera); // the refills started in the landing frame land

    PagedTE::PlanetCpuView view;
    ASSERT_TRUE(PagedTE::TerrainService::Get().GetTerrainPages().FindPlanetCpuView(planet.Request.Planet, view));
    ASSERT_EQ(view.LayerVersion, planet.Request.OverlayVersion);
    const std::vector<TerrainPlanetPageCollider> bodies = StreamedColliderPlanet::Bodies(world);
    ASSERT_FALSE(bodies.empty());
    for (const TerrainPlanetPageCollider& tag : bodies)
        EXPECT_EQ(tag.LayerVersion, view.LayerVersion)
            << "body (" << tag.Face << ", " << tag.PageX << ", " << tag.PageZ << ") refilled one frame late";
#else
    GTEST_SKIP() << "needs GE_ENABLE_CPU_PROFILING to find the frame that starts the first fills";
#endif
}

// A sculpt that loads while the planet's page bodies stand on the ground without it, as a scene open or a
// new asset reference loads it: the body under the sculpt takes its heights.
TEST(Physics, APlanetSculptThatLoadsUnderStandingBodiesReachesTheBodyUnderIt)
{
    using namespace GameEngine;
    ScopedEngineCore engine;
    ASSERT_TRUE(engine.Initialized);
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    StreamedColliderPlanet planet(world, 10.0f);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    PhysicsECS::PhysicsInitSystem init;
    ASSERT_TRUE(planet.ProvisionUntil(world, terrainPhysics, kPoleCamera));
    init.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();
    for (const TerrainPlanetPageCollider& tag : StreamedColliderPlanet::Bodies(world))
        ASSERT_EQ(tag.LayerVersion, 0u) << "a body holds a layer before the load";

    // A sculpt file with a 7 x 7 sample dig of 0.5 m around the pole.
    const uint32 faceSamples = planet.Request.Shape.FaceSamples;
    const PageStreaming::PageFacePoint pole = PlanetPolePoint(planet);
    const uint32 x = static_cast<uint32>(pole.X);
    const uint32 z = static_cast<uint32>(pole.Z);
    const PageStreaming::PageSampleRect dig{x - 3u, z - 3u, x + 3u, z + 3u};
    PageStreaming::HeightPageLayer sculpt(PageStreaming::kPageStoreMaxFaces,
                                          PageStreaming::BuildPageStoreLevels(faceSamples, faceSamples));
    sculpt.WriteLevel0(pole.Face, dig, std::vector<float32>(static_cast<size_t>(dig.Width()) * dig.Height(), -0.5f));
    const std::filesystem::path file = engine.Workspace.Path() / "Assets" / "PlanetSculpt.gepage";
    ASSERT_EQ(PageStreaming::SaveHeightLayer(sculpt, file), "");
    const auto registered = EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetByPath(file);
    ASSERT_TRUE(registered.IsOk());
    PagedTE::TerrainService::Get().EnsurePlanetHeightLayerLoaded(planet.Request.Planet, "Pole planet", faceSamples,
                                                                 planet.Level0Texel, registered.Value());
    ASSERT_NO_FATAL_FAILURE(RequestPlanetLayers(planet));
    ASSERT_NE(planet.Request.Overlay, nullptr) << "the sculpt did not load";

    constexpr int kFramesForEveryRefill = 16;
    for (int frame = 0; frame < kFramesForEveryRefill; ++frame)
    {
        planet.Frame(world, terrainPhysics, kPoleCamera);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    init.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();

    float32 y = 0.0f;
    ASSERT_TRUE(GroundUnder(0.0f, 0.0f, y)) << "no planet body under the pole";
    EXPECT_NEAR(y, StreamedColliderPlanet::kRadius + 10.0 - 0.5, 0.02)
        << "the body under the sculpt stands on the ground without it";
}

// A body asleep on the old surface wakes when the hand-over tears the old body down, and comes to rest
// on the restarted stream's lower surface.
TEST(Physics, APlanetHandOverWakesABodyAsleepOnTheOldSurface)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    constexpr float32 kDt = 1.0f / 60.0f;
    constexpr float32 kHalfExtent = 0.5f;
    constexpr float32 kOldSurface = 2010.0f;
    constexpr float32 kNewSurface = 2009.7f;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    StreamedColliderPlanet planet(world, kOldSurface - 2000.0f);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    ASSERT_TRUE(planet.ProvisionUntil(world, terrainPhysics, kPoleCamera));
    BuildBodies(world);

    PhysicsWorld& pw = PhysicsECS::PhysicsWorldService::Get();
    BoxShapeDef boxDef{};
    boxDef.halfExtents = Vector3(kHalfExtent, kHalfExtent, kHalfExtent);
    BodySettings boxSettings{};
    boxSettings.shape = pw.CreateShape(boxDef);
    boxSettings.motionType = MotionType::Dynamic;
    boxSettings.layer = Layers::Dynamic;
    boxSettings.mass = 1.0f;
    boxSettings.position = WorldPosition{0.0, kOldSurface + kHalfExtent, 0.0};
    boxSettings.startAwake = false;
    const BodyHandle box = pw.CreateBody(boxSettings);
    ASSERT_TRUE(box.IsValid());

    planet.SetHeight(kNewSurface - 2000.0f, 2);
    for (int frame = 0; frame < 2000 && StreamedColliderPlanet::CountBodies(world, 1) > 0; ++frame)
    {
        planet.Frame(world, terrainPhysics, kPoleCamera);
        BuildBodies(world);
        pw.Step(kDt, 1);
        if (StreamedColliderPlanet::CountBodies(world, 1) > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(StreamedColliderPlanet::CountBodies(world, 1), 0) << "the old stream's bodies were never handed over";
    for (int step = 0; step < 60; ++step)
        pw.Step(kDt, 1);
    EXPECT_NEAR(pw.GetBodyTransform(box).position.Y, kNewSurface + kHalfExtent, 0.02f)
        << "the body stayed asleep above the new surface after the hand-over";
}

namespace
{
// A hand-over raises the surface under a body asleep on the pole of a planet centered on `center`, by
// more than half the body's height. The body must end on top of the new surface.
void ExpectARaisingHandOverLeavesTheBodyOnTop(const GameEngine::Mathematics::WorldPosition& center)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    constexpr float32 kDt = 1.0f / 60.0f;
    constexpr float32 kHalfExtent = 0.5f;
    constexpr float32 kOldSurface = 2010.0f;
    constexpr float32 kNewSurface = 2010.8f;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    StreamedColliderPlanet planet(world, kOldSurface - 2000.0f, center);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    ASSERT_TRUE(planet.ProvisionUntil(world, terrainPhysics, kPoleCamera));
    BuildBodies(world);

    PhysicsWorld& pw = PhysicsECS::PhysicsWorldService::Get();
    BoxShapeDef boxDef{};
    boxDef.halfExtents = Vector3(kHalfExtent, kHalfExtent, kHalfExtent);
    BodySettings boxSettings{};
    boxSettings.shape = pw.CreateShape(boxDef);
    boxSettings.motionType = MotionType::Dynamic;
    boxSettings.layer = Layers::Dynamic;
    boxSettings.mass = 1.0f;
    boxSettings.position = center + Vector3(0.0f, kOldSurface + kHalfExtent, 0.0f);
    boxSettings.startAwake = false;
    const BodyHandle box = pw.CreateBody(boxSettings);
    ASSERT_TRUE(box.IsValid());

    planet.SetHeight(kNewSurface - 2000.0f, 2);
    for (int frame = 0; frame < 2000 && StreamedColliderPlanet::CountBodies(world, 1) > 0; ++frame)
    {
        planet.Frame(world, terrainPhysics, kPoleCamera);
        BuildBodies(world);
        pw.Step(kDt, 1);
        if (StreamedColliderPlanet::CountBodies(world, 1) > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(StreamedColliderPlanet::CountBodies(world, 1), 0) << "the old stream's bodies were never handed over";
    for (int step = 0; step < 120; ++step)
        pw.Step(kDt, 1);
    EXPECT_NEAR(pw.GetBodyTransform(box).position.Y - center.Y, kNewSurface + kHalfExtent, 0.02)
        << "the body did not end on top of the raised surface after the hand-over";
}
} // namespace

TEST(Physics, APlanetHandOverThatRaisesTheSurfaceByMoreThanHalfABodyLeavesItOnTop)
{
    ExpectARaisingHandOverLeavesTheBodyOnTop({});
}

// The settle reads the page bodies' sectors: the same hand-over on a planet 300 km from the origin.
TEST(Physics, APlanetHandOverFarFromTheOriginLeavesTheBodyOnTop)
{
    ExpectARaisingHandOverLeavesTheBodyOnTop(kFarPlanetCenter);
}

namespace
{
// A level-0 texel that gives the 2 km planet charts two pages wide, so a page seam inside a chart exists.
constexpr GameEngine::float32 kTwoPageChartTexel = 1.0f;

// The seams on the +Y face past the pole along the face's X axis, in level-0 samples: the first page
// seam that is not a chart seam, and the first chart seam.
struct PoleFaceSeams
{
    GameEngine::uint8 Face = 0;
    GameEngine::uint32 PoleZ = 0;
    GameEngine::uint32 PageSeam = 0;
    GameEngine::uint32 ChartSeam = 0;
};

PoleFaceSeams FindPoleFaceSeams(const StreamedColliderPlanet& planet)
{
    using namespace GameEngine;
    const uint32 faceSamples = planet.Request.Shape.FaceSamples;
    const PageStreaming::PageFacePoint pole =
        PageStreaming::EqualAngleFacePointOf(Mathematics::Vector3F64(0.0, 1.0, 0.0), faceSamples);
    const PagedTE::PlanetChartLayout layout =
        PagedTE::ComputePlanetChartLayout(StreamedColliderPlanet::kRadius, faceSamples);
    const uint32 chartSamples = (1u << layout.Shift) * PageStreaming::kPageOwnedSamples;
    const uint32 poleX = static_cast<uint32>(pole.X);
    PoleFaceSeams seams;
    seams.Face = pole.Face;
    seams.PoleZ = static_cast<uint32>(pole.Z);
    seams.PageSeam = (poleX / PageStreaming::kPageOwnedSamples + 1u) * PageStreaming::kPageOwnedSamples;
    if (seams.PageSeam % chartSamples == 0u)
        seams.PageSeam += PageStreaming::kPageOwnedSamples;
    seams.ChartSeam = (poleX / chartSamples + 1u) * chartSamples;
    return seams;
}

// The world point `height` meters above the planet's center at level-0 sample (x, z) of `face`.
GameEngine::Mathematics::Vector3 PlanetSamplePoint(const StreamedColliderPlanet& planet, GameEngine::uint8 face,
                                                   GameEngine::uint32 x, GameEngine::uint32 z,
                                                   GameEngine::float32 height)
{
    return GameEngine::PageStreaming::EqualAngleSampleDirection(face, x, z, planet.Request.Shape.FaceSamples) * height;
}

// The level-0 sample coordinate along the face's X axis of the direction of `point`.
GameEngine::float64 FaceXOf(const StreamedColliderPlanet& planet, const GameEngine::Mathematics::Vector3& point)
{
    return GameEngine::PageStreaming::EqualAngleFacePointOf(GameEngine::Mathematics::Vector3F64(point.Normalize()),
                                                            planet.Request.Shape.FaceSamples)
        .X;
}

// The offset of the body position `position` from the planet's center.
GameEngine::Mathematics::Vector3 FromPlanetCenter(const StreamedColliderPlanet& planet,
                                                  const GameEngine::Mathematics::WorldPosition& position)
{
    return position - planet.Request.Center;
}

constexpr std::size_t kSeamBandCount = 5;

// Minimum signed contact height error against the sampled surface in one band of the rolling path.
struct SeamContactBand
{
    GameEngine::uint32 ContactCount = 0;
    GameEngine::float64 MinHeightErrorMeters = 0.0;

    void Record(GameEngine::float64 heightErrorMeters)
    {
        if (ContactCount == 0u || heightErrorMeters < MinHeightErrorMeters)
            MinHeightErrorMeters = heightErrorMeters;
        ++ContactCount;
    }
};

// Maps a face-X coordinate into before/after page seam, before/after chart seam, or elsewhere.
std::size_t SeamContactBandIndex(GameEngine::float64 faceX, const PoleFaceSeams& seams, GameEngine::float64 reachSamples)
{
    const GameEngine::float64 pageSeam = static_cast<GameEngine::float64>(seams.PageSeam);
    const GameEngine::float64 chartSeam = static_cast<GameEngine::float64>(seams.ChartSeam);
    if (faceX >= pageSeam - reachSamples && faceX < pageSeam)
        return 0;
    if (faceX >= pageSeam && faceX <= pageSeam + reachSamples)
        return 1;
    if (faceX >= chartSeam - reachSamples && faceX < chartSeam)
        return 2;
    if (faceX >= chartSeam && faceX <= chartSeam + reachSamples)
        return 3;
    return 4;
}

// Collects rolling-sphere contact heights relative to the sampled planet surface across all five bands.
struct SeamContactRecorder
{
    const StreamedColliderPlanet& Planet;
    const PoleFaceSeams& Seams;
    GameEngine::Physics::BodyHandle Sphere{};
    GameEngine::float64 SeamReachSamples = 0.0;
    const PagedTE::SurfaceHeightQuery* SurfaceQuery = nullptr;
    std::array<SeamContactBand, kSeamBandCount> Bands{};
    GameEngine::uint32 UnsampledContacts = 0;

    void OnContact(const GameEngine::Physics::ContactEvent& event)
    {
        using namespace GameEngine;
        if (event.bodyA != Sphere && event.bodyB != Sphere)
            return;
        if (event.state == Physics::ContactState::End || SurfaceQuery == nullptr)
            return;
        const float64 contactRadius = event.point.ExactOffsetFrom(Planet.Request.Center).Length();
        const Mathematics::Vector3 offsetFromCenter = FromPlanetCenter(Planet, event.point);
        PagedTE::SurfaceHeightSample surfaceSample{};
        if (!SurfaceQuery->SampleHeight(event.point, PagedTE::SurfaceHeightPolicy::RequireFinest, surfaceSample))
        {
            ++UnsampledContacts;
            return;
        }
        const float64 surfaceRadius = StreamedColliderPlanet::kRadius + static_cast<float64>(surfaceSample.Height);
        const std::size_t band = SeamContactBandIndex(FaceXOf(Planet, offsetFromCenter), Seams, SeamReachSamples);
        Bands[band].Record(contactRadius - surfaceRadius);
    }
};
} // namespace

// A capsule walks across a chart seam near the +Y pole: the two pages' bodies stand in different chart
// frames, and the capsule stays grounded on the drawn surface with no step at the seam.
TEST(Physics, ACapsuleWalksAcrossAChartSeamNearThePoleWithoutAStep)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    constexpr float32 kDt = 1.0f / 60.0f;
    constexpr float32 kSurface = 2010.0f;
    constexpr uint32 kReach = 16; // level-0 samples on each side of the seam, about 16 m
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    StreamedColliderPlanet planet(world, kSurface - 2000.0f, {}, kTwoPageChartTexel);
    const PoleFaceSeams seams = FindPoleFaceSeams(planet);
    const Mathematics::Vector3 start = PlanetSamplePoint(planet, seams.Face, seams.ChartSeam - kReach, seams.PoleZ, kSurface);
    const Mathematics::Vector3 target =
        PlanetSamplePoint(planet, seams.Face, seams.ChartSeam + kReach, seams.PoleZ, kSurface);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    ASSERT_TRUE(planet.ProvisionUntil(world, terrainPhysics, start.Normalize() * (kSurface + 5.0f)));
    BuildBodies(world);

    PhysicsWorld& pw = PhysicsECS::PhysicsWorldService::Get();
    CharacterSettings capsule{};
    capsule.motor = CharacterMotor::Kinematic;
    capsule.position = WorldPosition::FromVector3(start.Normalize() * (kSurface + 0.2f));
    capsule.radius = 0.4f;
    capsule.height = 1.8f;
    capsule.maxSlopeAngleDegrees = 45.0f;
    capsule.maxStepHeight = 0.4f;
    capsule.layer = Layers::Kinematic;
    const CharacterHandle character = pw.CreateCharacter(capsule);
    ASSERT_TRUE(character.IsValid());
    for (int step = 0; step < 60; ++step)
        pw.Step(kDt, 1);
    ASSERT_TRUE(pw.IsCharacterGrounded(character)) << "the capsule never landed on the planet";

    float32 previous = FromPlanetCenter(planet, pw.GetCharacterTransform(character).position).Length();
    for (int frame = 0;
         frame < 1200 && FaceXOf(planet, FromPlanetCenter(planet, pw.GetCharacterTransform(character).position)) <
                             static_cast<float64>(seams.ChartSeam + kReach / 2u);
         ++frame)
    {
        const Mathematics::Vector3 position = FromPlanetCenter(planet, pw.GetCharacterTransform(character).position);
        planet.Frame(world, terrainPhysics, position.Normalize() * (kSurface + 5.0f));
        BuildBodies(world);
        const Mathematics::Vector3 toTarget = target - position;
        Mathematics::Vector3 velocity = pw.GetCharacterLinearVelocity(character);
        const float32 across = std::sqrt(toTarget.x * toTarget.x + toTarget.z * toTarget.z);
        velocity.x = 2.0f * toTarget.x / across;
        velocity.z = 2.0f * toTarget.z / across;
        pw.SetCharacterLinearVelocity(character, velocity);
        pw.Step(kDt, 1);

        const Mathematics::Vector3 moved = FromPlanetCenter(planet, pw.GetCharacterTransform(character).position);
        const float32 radial = moved.Length();
        const float64 faceX = FaceXOf(planet, moved);
        ASSERT_TRUE(pw.IsCharacterGrounded(character)) << "the capsule left the ground at face X " << faceX;
        ASSERT_NEAR(radial, kSurface, 0.05f) << "the capsule is off the surface at face X " << faceX;
        ASSERT_NEAR(radial, previous, 0.02f) << "the capsule stepped at face X " << faceX << ", the seam at "
                                             << seams.ChartSeam;
        previous = radial;
    }
    EXPECT_GE(FaceXOf(planet, FromPlanetCenter(planet, pw.GetCharacterTransform(character).position)),
              static_cast<float64>(seams.ChartSeam + kReach / 2u))
        << "the capsule did not cross the chart seam";
}

// A sphere rolling across a page seam and a chart seam near the +Y pole touches the sampled surface
// within 1.5 mm in each 8-sample band (0.45 mm solver baseline, 0.36 mm bounce-phase spread,
// >= 2.5 mm on a 3 mm page offset); narrow seam ridges and hops wait on ContactEvent::impulse and #6342.
TEST(Physics, ASphereRollingAcrossAPageSeamAndAChartSeamTouchesTheSampledSurface)
{
    using namespace GameEngine;
    using namespace GameEngine::Physics;
    constexpr float32 kDt = 1.0f / 60.0f;
    constexpr float32 kSurfaceMeters = 2010.0f;
    constexpr float32 kBallRadiusMeters = 0.5f;
    constexpr float32 kCameraAltitudeMeters = 5.0f;
    constexpr float32 kRollSpeedMetersPerSecond = 6.0f;
    constexpr uint32 kApproachSamples = 16u;
    constexpr uint32 kSeamReachSamples = 8u;
    constexpr int kMaxRollFrames = 3600;
    constexpr float64 kMaxContactHeightErrorMeters = 0.0015;
    ScopedPhysicsWorldService physicsService(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    StreamedColliderPlanet planet(
        world, static_cast<float32>(kSurfaceMeters - StreamedColliderPlanet::kRadius), {}, kTwoPageChartTexel);
    const PoleFaceSeams seams = FindPoleFaceSeams(planet);
    const Mathematics::Vector3 start =
        PlanetSamplePoint(planet, seams.Face, seams.PageSeam - kApproachSamples, seams.PoleZ, kSurfaceMeters);
    const Mathematics::Vector3 target =
        PlanetSamplePoint(planet, seams.Face, seams.ChartSeam + kApproachSamples, seams.PoleZ, kSurfaceMeters);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    ASSERT_TRUE(planet.ProvisionUntil(world, terrainPhysics, start.Normalize() * (kSurfaceMeters + kCameraAltitudeMeters)));
    BuildBodies(world);

    PhysicsWorld& physicsWorld = PhysicsECS::PhysicsWorldService::Get();
    BodySettings ball{};
    ball.shape = physicsWorld.CreateShape(SphereShapeDef{kBallRadiusMeters});
    ball.motionType = MotionType::Dynamic;
    ball.layer = Layers::Dynamic;
    ball.position = WorldPosition::FromVector3(start.Normalize() * (kSurfaceMeters + kBallRadiusMeters));
    ball.allowSleep = false;
    const Mathematics::Vector3 toTarget = target - start;
    const float32 across = std::sqrt(toTarget.x * toTarget.x + toTarget.z * toTarget.z);
    ball.linearVelocity =
        Vector3(kRollSpeedMetersPerSecond * toTarget.x / across, 0.0f, kRollSpeedMetersPerSecond * toTarget.z / across);
    const BodyHandle body = physicsWorld.CreateBody(ball);
    ASSERT_TRUE(body.IsValid());

    SeamContactRecorder recorder{planet, seams, body, static_cast<float64>(kSeamReachSamples)};
    const PhysicsWorld::ListenerId listenerId = physicsWorld.AddContactListener(
        [&recorder](const ContactEvent& event) { recorder.OnContact(event); });
    const WorldPosition planetCenter = planet.Request.Center;
    const float64 endFaceX = static_cast<float64>(seams.ChartSeam + kSeamReachSamples);

    for (int frame = 0;
         frame < kMaxRollFrames &&
         FaceXOf(planet, FromPlanetCenter(planet, physicsWorld.GetBodyTransform(body).position)) < endFaceX;
         ++frame)
    {
        const Mathematics::Vector3 position = FromPlanetCenter(planet, physicsWorld.GetBodyTransform(body).position);
        planet.Frame(world, terrainPhysics, position.Normalize() * (kSurfaceMeters + kCameraAltitudeMeters));
        BuildBodies(world);
        const PagedTE::SurfaceHeightQuery surfaceQuery =
            PagedTE::ResolveSurfaceHeightQuery(world, planet.Request.Center + position);
        recorder.SurfaceQuery = &surfaceQuery;
        physicsWorld.Step(kDt, 1);
        recorder.SurfaceQuery = nullptr;
        const float64 radialDistance = physicsWorld.GetBodyTransform(body).position.ExactOffsetFrom(planetCenter).Length();
        EXPECT_GT(radialDistance, static_cast<float64>(kSurfaceMeters))
            << "the sphere fell through the surface at frame " << frame;
    }
    physicsWorld.RemoveContactListener(listenerId);

    ASSERT_GE(FaceXOf(planet, FromPlanetCenter(planet, physicsWorld.GetBodyTransform(body).position)), endFaceX)
        << "the sphere did not roll across both seams";
    ASSERT_EQ(recorder.UnsampledContacts, 0u) << "one or more sphere contacts missed a finest surface page";

    constexpr std::array<const char*, kSeamBandCount> kBandLabels = {
        "before page seam", "after page seam", "before chart seam", "after chart seam", "elsewhere"};
    for (std::size_t band = 0; band < recorder.Bands.size(); ++band)
    {
        ASSERT_GT(recorder.Bands[band].ContactCount, 0u) << "no contact recorded " << kBandLabels[band];
        EXPECT_LE(std::abs(recorder.Bands[band].MinHeightErrorMeters), kMaxContactHeightErrorMeters)
            << "contact height error " << kBandLabels[band] << ": " << recorder.Bands[band].MinHeightErrorMeters
            << " m (bound " << kMaxContactHeightErrorMeters << " m)";
    }
}

// A resting body over a settled stream asks for no window page: the CPU windows pass only hands the
// residency its window again. A body or the camera moving one meter builds the window once.
TEST(Physics, ARestingBodyOverASettledPlanetStreamBuildsNoWindowPages)
{
#if !GE_ENABLE_CPU_PROFILING
    GTEST_SKIP() << "the test reads the CPU profiler's scope counts; ENABLE_CPU_PROFILING is OFF";
#else
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    StreamedColliderPlanet planet(world, 10.0f);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    const ECS::EntityHandle body = world.CreateEntity();
    Components::PhysicsBody physicsBody{};
    physicsBody.motionType = Physics::MotionType::Dynamic;
    world.AddComponentImmediate<Components::PhysicsBody>(body, physicsBody);
    Components::WorldTransform resting{};
    resting.Position.X = 3.0;
    resting.Position.Y = 2010.5;
    world.AddComponentImmediate<Components::WorldTransform>(body, resting);
    ASSERT_TRUE(planet.ProvisionUntil(world, terrainPhysics, kPoleCamera));

    Profiling::CpuProfiler& profiler = Profiling::CpuProfiler::Get();
    const bool wasEnabled = profiler.IsEnabled();
    profiler.SetEnabled(true);
    constexpr int kRestingFrames = 30;
    uint32 windowPasses = 0;
    uint32 windowBuilds = 0;
    profiler.BeginFrame();
    for (int frame = 0; frame < kRestingFrames; ++frame)
    {
        planet.Frame(world, terrainPhysics, kPoleCamera);
        profiler.BeginFrame();
        windowPasses += ScopeCalls("Terrain.PlanetCpuWindows");
        windowBuilds += ScopeCalls("Terrain.PlanetCpuWindowPages");
    }
    Components::WorldTransform moved = resting;
    moved.Position.X = 4.0;
    world.AddComponentImmediate<Components::WorldTransform>(body, moved);
    planet.Frame(world, terrainPhysics, kPoleCamera);
    profiler.BeginFrame();
    const uint32 movedBuilds = ScopeCalls("Terrain.PlanetCpuWindowPages");
    planet.Frame(world, terrainPhysics, kPoleCamera + Mathematics::Vector3(1.0f, 0.0f, 0.0f));
    profiler.BeginFrame();
    const uint32 cameraBuilds = ScopeCalls("Terrain.PlanetCpuWindowPages");
    profiler.SetEnabled(wasEnabled);

    EXPECT_EQ(windowPasses, static_cast<uint32>(kRestingFrames)) << "the CPU windows pass did not run every frame";
    EXPECT_EQ(windowBuilds, 0u) << "the CPU windows pass built window pages while nothing moved";
    EXPECT_EQ(movedBuilds, 1u) << "the body moved one meter and its window was not built again";
    EXPECT_EQ(cameraBuilds, 1u) << "the camera moved one meter and its window was not built again";
#endif
}

// Play exit releases every planet page slot (ReleaseAllPagePhysicsHandles), as it does the planar ones.
TEST(Physics, ReleasingEveryPageSlotReleasesThePlanetPageSlots)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    StreamedColliderPlanet planet(world, 10.0f);
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    ASSERT_TRUE(planet.ProvisionUntil(world, terrainPhysics, kPoleCamera));
    PagedTE::TerrainService& service = PagedTE::TerrainService::Get();
    service.ReleaseAllPagePhysicsHandles();
    for (const TerrainPlanetPageCollider& tag : StreamedColliderPlanet::Bodies(world))
        EXPECT_EQ(service.ResolvePageCollider(tag.PhysicsHandleIndex, tag.PhysicsHandleGeneration), nullptr);
}

// A terrain switched from Planar to Spherical sheds the planar collider it kept on itself.
TEST(Physics, APlanetShedsThePlanarColliderOfItsPlanarPast)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    ECS::World world;
    StreamedColliderPlanet planet(world, 10.0f);
    world.AddComponentImmediate(planet.Entity, Components::HeightFieldColliderShape{});
    world.AddComponentImmediate(planet.Entity, Components::PhysicsBody{});
    world.AddComponentImmediate(planet.Entity, Components::PhysicsCollider{});
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    planet.Frame(world, terrainPhysics, kPoleCamera);
    EXPECT_FALSE(world.HasComponent<Components::HeightFieldColliderShape>(planet.Entity));
    EXPECT_FALSE(world.HasComponent<Components::PhysicsBody>(planet.Entity));
    EXPECT_FALSE(world.HasComponent<Components::PhysicsCollider>(planet.Entity));
}

// ---------------------------------------------------------------------------
// Scene close releases Jolt bodies (design §4.3, commit 5).
//
// Every DestroyBody site in production is reached by querying LIVE entities, so
// World::Clear erased the entities and the orphan reapers never saw them — the
// bodies leaked for the process lifetime. The OnRemove<PhysicsBody> hook closes
// that, and these pin it on the real deviceless physics world.
//
// The constraint that shapes the hook is not Jolt's. Removal hooks run with the
// world's mutex held EXCLUSIVELY, and it is a non-recursive std::shared_mutex
// that World::GetComponent takes a shared lock on. A hook that resolved a
// sibling component off the dying entity would therefore self-deadlock on the
// first call, unconditionally — which is why each hook is registered against
// the plain `void(*)(T&)` overload and is self-sufficient from its own
// component. HooksNeverResolveASiblingComponent below pins that, because the
// failure mode is a hung editor rather than a red assertion.
// ---------------------------------------------------------------------------

namespace
{
using GameEngine::Components::PhysicsBody;

// A PhysicsBody as PhysicsInitSystem leaves it: a live Jolt body plus its shape.
PhysicsBody MakeLiveBody(GameEngine::Physics::PhysicsWorld& pw)
{
    using namespace GameEngine::Physics;
    SphereShapeDef sphere{};
    sphere.radius = 0.5f;

    PhysicsBody body{};
    body.shape = pw.CreateShape(sphere);

    BodySettings settings{};
    settings.shape = body.shape;
    settings.motionType = MotionType::Dynamic;
    settings.layer = Layers::Dynamic;
    settings.mass = 1.0f;
    settings.position = WorldPosition{0.0, 5.0, 0.0};
    body.body = pw.CreateBody(settings);
    body.initialized = true;
    return body;
}

// The World calls that a hook body may make. Each one takes no worldMutex and makes no reentry check.
constexpr std::array<std::string_view, 1> kHookSafeWorldCalls = {
    "GetWorldId", // Entity.h:405 returns m_WorldId.
};

// The functions that a hook body may pass the world to, each read to its end.
constexpr std::array<std::string_view, 1> kHookSafeWorldCallees = {
    "ResetNavigationSurfaceMap", // NavigationSurfaceRuntime.cpp:83 reads only world.GetWorldId() (:24).
};

bool IsIdentifierCharacter(char character)
{
    return std::isalnum(static_cast<unsigned char>(character)) != 0 || character == '_';
}

// `source` with each comment replaced by spaces, so that a brace or a word in a comment is not read as code.
std::string StripComments(std::string_view source)
{
    std::string code(source);
    for (std::size_t at = 0; at + 1 < code.size(); ++at)
    {
        if (code[at] == '/' && code[at + 1] == '/')
        {
            const std::size_t end = std::min(code.find('\n', at), code.size());
            std::fill(code.begin() + at, code.begin() + end, ' ');
            at = end;
        }
        else if (code[at] == '/' && code[at + 1] == '*')
        {
            const std::size_t close = code.find("*/", at + 2);
            const std::size_t end = close == std::string::npos ? code.size() : close + 2;
            std::fill(code.begin() + at, code.begin() + end, ' ');
            at = end - 1;
        }
    }
    return code;
}

// The index of the bracket that closes the one at `open`, or npos when nothing closes it.
std::size_t FindClosingBracket(std::string_view code, std::size_t open, char opening, char closing)
{
    int depth = 0;
    for (std::size_t at = open; at < code.size(); ++at)
    {
        if (code[at] == opening)
            ++depth;
        else if (code[at] == closing && --depth == 0)
            return at;
    }
    return std::string_view::npos;
}

std::string_view ReadIdentifier(std::string_view code, std::size_t first)
{
    std::size_t last = first;
    while (last < code.size() && IsIdentifierCharacter(code[last]))
        ++last;
    return code.substr(first, last - first);
}

// The functions that `code` registers as hooks: the `&Name` passed to each RegisterOnRemove or
// RegisterOnSet. A registration that passes no `&Name` gives an empty name.
std::vector<std::string> FindRegisteredHooks(std::string_view code)
{
    std::vector<std::string> hooks;
    for (const std::string_view registrar : {std::string_view("RegisterOnRemove<"), std::string_view("RegisterOnSet<")})
    {
        for (std::size_t at = code.find(registrar); at != std::string_view::npos; at = code.find(registrar, at + 1))
        {
            const std::size_t open = code.find("(&", at);
            const std::size_t statementEnd = code.find(';', at);
            if (open == std::string_view::npos || open > statementEnd)
                hooks.emplace_back();
            else
                hooks.emplace_back(ReadIdentifier(code, open + 2));
        }
    }
    return hooks;
}

// The text between the braces of the definition of `name` in `code`, or nothing when `code` holds no definition.
std::optional<std::string_view> FindFunctionBody(std::string_view code, std::string_view name)
{
    for (std::size_t at = code.find(name); at != std::string_view::npos; at = code.find(name, at + 1))
    {
        const std::size_t parameters = at + name.size();
        if ((at > 0 && IsIdentifierCharacter(code[at - 1])) || parameters >= code.size() || code[parameters] != '(')
            continue;
        const std::size_t parametersEnd = FindClosingBracket(code, parameters, '(', ')');
        if (parametersEnd == std::string_view::npos)
            continue;
        const std::size_t open = code.find_first_not_of(" \t\r\n", parametersEnd + 1);
        if (open == std::string_view::npos || code[open] != '{')
            continue;
        const std::size_t close = FindClosingBracket(code, open, '{', '}');
        if (close == std::string_view::npos)
            return std::nullopt;
        return code.substr(open + 1, close - open - 1);
    }
    return std::nullopt;
}

// The name of the function whose argument list holds `at`, or an empty view when `at` is in no call.
std::string_view FindEnclosingCallee(std::string_view code, std::size_t at)
{
    int depth = 0;
    for (std::size_t index = at; index-- > 0;)
    {
        const char character = code[index];
        if (character == ')')
            ++depth;
        else if (character == '(' && depth > 0)
            --depth;
        else if (character == '(')
        {
            std::size_t nameEnd = index;
            while (nameEnd > 0 && std::isspace(static_cast<unsigned char>(code[nameEnd - 1])) != 0)
                --nameEnd;
            std::size_t nameStart = nameEnd;
            while (nameStart > 0 && IsIdentifierCharacter(code[nameStart - 1]))
                --nameStart;
            return code.substr(nameStart, nameEnd - nameStart);
        }
        else if (depth == 0 && (character == ';' || character == '{' || character == '}'))
            return {};
    }
    return {};
}

// The first use of `world` in a hook body that is not on an allow list, or an empty string when there is none.
std::string FindUnsafeWorldUse(std::string_view body)
{
    static constexpr std::string_view kWorld = "world";
    for (std::size_t at = body.find(kWorld); at != std::string_view::npos; at = body.find(kWorld, at + 1))
    {
        const std::size_t after = at + kWorld.size();
        if ((at > 0 && IsIdentifierCharacter(body[at - 1])) || (after < body.size() && IsIdentifierCharacter(body[after])))
            continue;
        const std::size_t member = body.substr(after, 1) == "." ? after + 1 : body.substr(after, 2) == "->" ? after + 2 : 0;
        if (member != 0)
        {
            const std::string_view call = ReadIdentifier(body, member);
            if (std::find(kHookSafeWorldCalls.begin(), kHookSafeWorldCalls.end(), call) == kHookSafeWorldCalls.end())
                return "calls world." + std::string(call);
            continue;
        }
        const std::string_view callee = FindEnclosingCallee(body, at);
        if (callee.empty() ||
            std::find(kHookSafeWorldCallees.begin(), kHookSafeWorldCallees.end(), callee) == kHookSafeWorldCallees.end())
            return "passes the world to " + (callee.empty() ? std::string("an expression") : std::string(callee));
    }
    return {};
}

// What a scan of one hook source found: the hooks it registers, and the first use of the world that
// one of their bodies may not make (empty when there is none).
struct HookSourceScan
{
    std::vector<std::string> Hooks;
    std::string Refusal;
};

HookSourceScan ScanHookSource(std::string_view source)
{
    const std::string code = StripComments(source);
    HookSourceScan scan;
    scan.Hooks = FindRegisteredHooks(code);
    for (const std::string& hook : scan.Hooks)
    {
        const std::optional<std::string_view> body =
            hook.empty() ? std::nullopt : FindFunctionBody(code, hook);
        if (!body)
        {
            scan.Refusal = hook.empty() ? "a registration passes no &Function"
                                        : hook + " has no definition in this file, so its body cannot be read";
            return scan;
        }
        const std::string use = FindUnsafeWorldUse(*body);
        if (!use.empty())
        {
            scan.Refusal = hook + " " + use;
            return scan;
        }
    }
    return scan;
}

// The refusal for a hook source that registers one hook, `Hook`, with `hookBody` as its body.
std::string ScanFixtureHook(std::string_view hookBody)
{
    const std::string source = "void Hook(const ECS::World& world, ECS::EntityHandle entity, Foo& foo)\n{\n" +
                               std::string(hookBody) +
                               "\n}\nvoid Register(ECS::World& world)\n{\n    world.RegisterOnRemove<Foo>(&Hook);\n}\n";
    return ScanHookSource(source).Refusal;
}
} // namespace

TEST(PhysicsWorldHooks, WorldClearDestroysBodies)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService scoped(SmallDeterministicSettings());
    auto& pw = PhysicsECS::PhysicsWorldService::Get();

    ECS::World world;
    PhysicsECS::RegisterPhysicsWorldHooks(world);

    const PhysicsBody body = MakeLiveBody(pw);
    ASSERT_TRUE(body.body.IsValid());
    ASSERT_TRUE(pw.IsBodyValid(body.body));
    const uint32 bodiesBefore = pw.GetBodyCount();

    const auto entity = world.CreateEntity();
    world.AddComponentImmediate(entity, body);

    world.Clear();

    EXPECT_FALSE(pw.IsBodyValid(body.body)) << "scene close must destroy the Jolt body";
    EXPECT_LT(pw.GetBodyCount(), bodiesBefore);
}

TEST(PhysicsWorldHooks, DestroyEntityDestroysBodies)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService scoped(SmallDeterministicSettings());
    auto& pw = PhysicsECS::PhysicsWorldService::Get();

    ECS::World world;
    PhysicsECS::RegisterPhysicsWorldHooks(world);

    const PhysicsBody body = MakeLiveBody(pw);
    const auto entity = world.CreateEntity();
    world.AddComponentImmediate(entity, body);

    world.DestroyEntityImmediate(entity);

    EXPECT_FALSE(pw.IsBodyValid(body.body));
}

TEST(PhysicsWorldHooks, RemoveComponentDestroysBodies)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService scoped(SmallDeterministicSettings());
    auto& pw = PhysicsECS::PhysicsWorldService::Get();

    ECS::World world;
    PhysicsECS::RegisterPhysicsWorldHooks(world);

    const PhysicsBody body = MakeLiveBody(pw);
    const auto entity = world.CreateEntity();
    world.AddComponentImmediate(entity, body);

    world.RemoveComponentImmediate<PhysicsBody>(entity);

    EXPECT_FALSE(pw.IsBodyValid(body.body));
}

// Duplicating an entity copies the handles, so two components can name one body.
// The first release frees it; the second must not free whatever now owns the id.
TEST(PhysicsWorldHooks, DoubleReleaseIsANoOp)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService scoped(SmallDeterministicSettings());
    auto& pw = PhysicsECS::PhysicsWorldService::Get();

    PhysicsBody body = MakeLiveBody(pw);
    PhysicsECS::ReleasePhysicsBody(body);

    EXPECT_FALSE(body.body.IsValid()) << "the release must clear the handles it freed";
    EXPECT_FALSE(body.shape.IsValid());
    EXPECT_FALSE(body.initialized);

    PhysicsECS::ReleasePhysicsBody(body); // must not fault or free anything
    EXPECT_FALSE(body.body.IsValid());
}

// The hook also fires from ~World at process shutdown, when the physics world
// may already be gone.
TEST(PhysicsWorldHooks, ReleaseWithWorldTornDownDoesNotCrash)
{
    using namespace GameEngine;
    if (PhysicsECS::PhysicsWorldService::IsInitialized())
        PhysicsECS::PhysicsWorldService::Shutdown();

    PhysicsBody body{};
    body.initialized = true;
    body.childShapeCount = 2;
    PhysicsECS::ReleasePhysicsBody(body);

    EXPECT_FALSE(body.initialized);
    EXPECT_EQ(body.childShapeCount, 0u);
}

// Undo of a delete can release handles that their owning system already freed; such a release must leave alive the body or shape that now holds a recycled slot.
TEST(PhysicsWorldHooks, ReleaseDestroysChildShapesAndIgnoresStaleHandles)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService scoped(SmallDeterministicSettings());
    auto& physicsWorld = PhysicsECS::PhysicsWorldService::Get();

    PhysicsBody body = MakeLiveBody(physicsWorld);
    const Physics::ShapeHandle childA = physicsWorld.CreateShape(Physics::SphereShapeDef{0.25f});
    const Physics::ShapeHandle childB =
        physicsWorld.CreateShape(Physics::BoxShapeDef{Physics::Vector3{0.25f, 0.25f, 0.25f}});
    ASSERT_TRUE(physicsWorld.IsShapeValid(childA));
    ASSERT_TRUE(physicsWorld.IsShapeValid(childB));
    body.childShapes[0] = childA;
    body.childShapes[1] = childB;
    body.childShapeCount = 2;

    const PhysicsBody staleCopy = body;
    PhysicsECS::ReleasePhysicsBody(body);

    EXPECT_FALSE(physicsWorld.IsBodyValid(staleCopy.body));
    EXPECT_FALSE(physicsWorld.IsShapeValid(staleCopy.shape));
    EXPECT_FALSE(physicsWorld.IsShapeValid(childA));
    EXPECT_FALSE(physicsWorld.IsShapeValid(childB));
    EXPECT_EQ(physicsWorld.GetBodyCount(), 0u);
    EXPECT_FALSE(body.body.IsValid());
    EXPECT_FALSE(body.shape.IsValid());
    EXPECT_FALSE(body.childShapes[0].IsValid());
    EXPECT_FALSE(body.childShapes[1].IsValid());
    EXPECT_EQ(body.childShapeCount, 0u);
    EXPECT_FALSE(body.initialized);

    PhysicsBody replacement = MakeLiveBody(physicsWorld);
    const Physics::ShapeHandle replacementChild = physicsWorld.CreateShape(Physics::SphereShapeDef{0.3f});
    ASSERT_TRUE(physicsWorld.IsShapeValid(replacementChild));
    replacement.childShapes[0] = replacementChild;
    replacement.childShapeCount = 1;

    PhysicsBody stale = staleCopy;
    PhysicsECS::ReleasePhysicsBody(stale);

    EXPECT_TRUE(physicsWorld.IsBodyValid(replacement.body));
    EXPECT_TRUE(physicsWorld.IsShapeValid(replacement.shape));
    EXPECT_TRUE(physicsWorld.IsShapeValid(replacementChild));
    EXPECT_EQ(physicsWorld.GetBodyCount(), 1u);
    EXPECT_FALSE(stale.body.IsValid());
    EXPECT_FALSE(stale.shape.IsValid());
    EXPECT_FALSE(stale.childShapes[0].IsValid());
    EXPECT_FALSE(stale.childShapes[1].IsValid());
    EXPECT_EQ(stale.childShapeCount, 0u);
    EXPECT_FALSE(stale.initialized);

    PhysicsECS::ReleasePhysicsBody(replacement);
}

// Terrain collider handles are released by their own per-type hooks, and an
// entity carrying a collider AND a PhysicsBody fires both — which is the whole
// reason neither hook needs to resolve the other's component.
TEST(PhysicsWorldHooks, ColliderAndBodyHooksBothFireForOneEntity)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService scoped(SmallDeterministicSettings());
    auto& pw = PhysicsECS::PhysicsWorldService::Get();

    ECS::World world;
    PhysicsECS::RegisterPhysicsWorldHooks(world);
    TerrainECS::RegisterTerrainWorldHooks(world);

    const PhysicsBody body = MakeLiveBody(pw);
    Components::TerrainPageCollider collider{};
    collider.PhysicsHandleIndex = 7;
    collider.PhysicsHandleGeneration = 1;

    const auto entity = world.CreateEntity();
    world.AddComponentImmediate(entity, body);
    world.AddComponentImmediate(entity, collider);

    world.Clear();

    EXPECT_FALSE(pw.IsBodyValid(body.body)) << "the PhysicsBody hook did not fire";
}

// The sharp constraint, pinned as source. A sibling lookup inside a hook body
// self-deadlocks instantly — the hook already holds worldMutex exclusively and
// GetComponent takes a shared lock on the same non-recursive mutex. It would
// present as a hung editor on every scene close, which no assertion can catch,
// so the shape is enforced here instead: the hooks take only their component.
TEST(PhysicsWorldHooks, HooksNeverResolveASiblingComponent)
{
    // Discovered, not listed: a NEW module's *WorldHooks.cpp is exactly the case
    // this guards, and a hard-coded roster lets that one through silently.
    //
    // Implementation files only. The constraint binds hook BODIES, which live in
    // the .cpp; the matching headers document the rule in prose and name
    // GetComponent while doing so, which a raw substring scan cannot tell from a
    // call.
    const std::filesystem::path repoRoot(GE_REPO_SOURCE_DIR);
    static constexpr std::string_view kSuffix = "WorldHooks.cpp";
    std::vector<std::filesystem::path> hookSources;
    for (const char* area : {"Engine", "Apps"})
    {
        const std::filesystem::path root = repoRoot / area;
        if (!std::filesystem::exists(root))
            continue;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(root))
        {
            if (!entry.is_regular_file())
                continue;
            const std::string name = entry.path().filename().string();
            if (name.size() >= kSuffix.size() &&
                std::string_view(name).substr(name.size() - kSuffix.size()) == kSuffix)
                hookSources.push_back(entry.path());
        }
    }
    std::sort(hookSources.begin(), hookSources.end());

    // The scan reads only the bodies of registered hooks, and refuses every use of the world that is
    // not on an allow list. It cannot see a read through ECS::Entity or inside an unlisted callee.
    EXPECT_EQ(ScanFixtureHook("foo.Value = 0;"), "");
    EXPECT_EQ(ScanFixtureHook("(void)world.GetComponent<Bar>(entity);"), "Hook calls world.GetComponent");
    EXPECT_EQ(ScanFixtureHook("(void)world.HasComponent<Bar>(entity);"), "Hook calls world.HasComponent");
    EXPECT_EQ(ScanFixtureHook("(void)world.GetArchetypeCount();"), "Hook calls world.GetArchetypeCount");
    EXPECT_EQ(ScanFixtureHook("(void)world.GetAliveEntitiesSnapshot();"), "Hook calls world.GetAliveEntitiesSnapshot");
    EXPECT_EQ(ScanFixtureHook("world.Query<Bar>().Each(Visit);"), "Hook calls world.Query");
    EXPECT_EQ(ScanFixtureHook("Release(world.GetWorldId(), entity);"), "");
    EXPECT_EQ(ScanFixtureHook("ReleaseFromWorld(foo, world);"), "Hook passes the world to ReleaseFromWorld");
    EXPECT_EQ(ScanFixtureHook("ResetNavigationSurfaceMap(world, foo);"), "");

    // A scan that matched nothing is a staging failure wearing a green tick. The
    // floor is what exists today; it only ever moves up.
    ASSERT_GE(hookSources.size(), 5u)
        << "found " << hookSources.size()
        << " *WorldHooks.cpp under Engine/ and Apps/ — the scan is broken or the sources "
           "moved, so this test proved nothing";

    for (const auto& path : hookSources)
    {
        std::ifstream in(path, std::ios::binary);
        ASSERT_TRUE(in.is_open()) << path.string();
        std::stringstream ss;
        ss << in.rdbuf();
        const std::string src = ss.str();

        const HookSourceScan scan = ScanHookSource(src);
        EXPECT_FALSE(scan.Hooks.empty())
            << path.filename().string() << ": the scan found no RegisterOnRemove or RegisterOnSet "
               "of a &Function, so it proved nothing for this file";
        EXPECT_TRUE(scan.Refusal.empty())
            << path.filename().string() << ": " << scan.Refusal
            << " — a removal hook runs under worldMutex held EXCLUSIVELY, and a World call that "
               "locks that same non-recursive mutex self-deadlocks the editor on every scene close "
               "(one that checks reentry throws). A call joins kHookSafeWorldCalls or "
               "kHookSafeWorldCallees only when it is read to take no worldMutex and make no reentry check.";
    }
}

TEST(Physics, ProceduralMeshReaderSurvivesReleaseAndRejectsStaleHandle)
{
    GameEngine::Physics::MeshShapeDef mesh;
    mesh.vertices = {{-1, 0, -1}, {1, 0, -1}, {0, 0, 1}};
    mesh.indices = {0, 2, 1};
    const auto handle = GameEngine::PhysicsECS::ProceduralMeshColliders::Register(mesh);
    const auto reader = GameEngine::PhysicsECS::ProceduralMeshColliders::Read(handle);
    ASSERT_NE(reader, nullptr);
    GameEngine::PhysicsECS::ProceduralMeshColliders::Release(handle);
    EXPECT_EQ(reader->indices.size(), 3u);
    EXPECT_EQ(GameEngine::PhysicsECS::ProceduralMeshColliders::Read(handle), nullptr);
    const auto replacement = GameEngine::PhysicsECS::ProceduralMeshColliders::Register(mesh);
    EXPECT_NE(replacement, handle);
    EXPECT_EQ(GameEngine::PhysicsECS::ProceduralMeshColliders::Read(handle), nullptr);
    GameEngine::PhysicsECS::ProceduralMeshColliders::Release(replacement);
    mesh.indices = {0, 2, 99};
    EXPECT_FALSE(GameEngine::PhysicsECS::ProceduralMeshColliders::Register(mesh).IsValid());
}

// The height where a ray straight down at (x, z) hits the physics world; -100 for a miss.
static float MeshSurfaceHeightAt(float x, float z)
{
    GameEngine::Physics::RayCastQuery query{};
    query.origin = {x, 10.0f, z};
    query.direction = GameEngine::Mathematics::Vector3(0.0f, -1.0f, 0.0f);
    GameEngine::Physics::RayCastResult hit{};
    return GameEngine::PhysicsECS::PhysicsWorldService::Get().RayCast(query, hit) ? static_cast<float>(hit.hitPoint.Y)
                                                                                   : -100.0f;
}

TEST(Physics, ProceduralMeshColliderBuildsAndRebuildsWithoutARenderer)
{
    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    GameEngine::ECS::World world;
    GameEngine::PhysicsECS::RegisterPhysicsWorldHooks(world);
    const auto entity = world.CreateEntity();
    world.AddComponentImmediate(entity, GameEngine::Components::Transform{});
    world.AddComponentImmediate(entity, GameEngine::Components::WorldTransform{});
    GameEngine::Components::PhysicsBody body;
    body.motionType = GameEngine::Physics::MotionType::Static;
    world.AddComponentImmediate(entity, body);
    GameEngine::Physics::MeshShapeDef mesh;
    mesh.vertices = {{-1, 0, -1}, {1, 0, -1}, {0, 0, 1}};
    mesh.indices = {0, 2, 1};
    const auto first = GameEngine::PhysicsECS::ProceduralMeshColliders::Register(mesh);
    GameEngine::Components::MeshColliderShape collider;
    collider.Mesh = first;
    world.AddComponentImmediate(entity, collider);
    GameEngine::PhysicsECS::PhysicsInitSystem init;
    RunPhysicsInitFrame(world, init);
    ASSERT_TRUE(world.GetComponent<GameEngine::Components::PhysicsBody>(entity)->initialized);
    EXPECT_EQ(world.GetComponent<GameEngine::Components::MeshColliderShape>(entity)->BuiltMesh, first);
    EXPECT_NEAR(MeshSurfaceHeightAt(-0.5f, -0.9f), 0.0f, 1e-3f);
    // The new mesh takes the released slot, so only the handle generation tells the two apart.
    auto* written = world.GetComponentForWrite<GameEngine::Components::MeshColliderShape>(entity);
    written->Mesh = {};
    GameEngine::PhysicsECS::ProceduralMeshColliders::Release(first);
    mesh.vertices[0].y = 1;
    const auto replacement = GameEngine::PhysicsECS::ProceduralMeshColliders::Register(mesh);
    ASSERT_EQ(replacement.Index(), first.Index());
    written->Mesh = replacement;
    RunPhysicsInitFrame(world, init);
    EXPECT_TRUE(world.GetComponent<GameEngine::Components::PhysicsBody>(entity)->initialized);
    EXPECT_EQ(world.GetComponent<GameEngine::Components::MeshColliderShape>(entity)->BuiltMesh, replacement);
    // The rebuilt body has the raised triangle: its plane is at height 0.725 above that point.
    EXPECT_NEAR(MeshSurfaceHeightAt(-0.5f, -0.9f), 0.725f, 1e-3f);
    world.DestroyEntityImmediate(entity);
    GameEngine::PhysicsECS::ProceduralMeshColliders::Release(replacement);
}

// The init system writes a heightfield or a mesh collider's shape only to build or update it. Once both bodies are
// built, an update marks neither shape column; an edit of the heightfield's data marks its shape, and only it.
TEST(Physics, InitSystemMarksAColliderShapeOnlyWhenItChangesIt)
{
    using GameEngine::Components::HeightFieldColliderShape;
    using GameEngine::Components::MeshColliderShape;
    using GameEngine::Components::PhysicsBody;
    using GameEngine::TestUtils::RowsChangedSince;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    s_HeightFieldTestSamples.assign(8 * 8, 10.0f);
    s_HeightFieldTestSampleCount = 8;
    s_HeightFieldTestVersion = 1;
    ScopedHeightFieldProvider providerGuard(&HeightFieldTestProvider);
    // The world has no job pool, so a heightfield build lands in the update that starts it.
    GameEngine::ECS::World world;
    GameEngine::PhysicsECS::RegisterPhysicsWorldHooks(world);
    const auto ground = CreateHeightFieldTerrainEntity(world, 100.0f, 100.0f);
    const auto meshEntity = world.CreateEntity();
    world.AddComponentImmediate(meshEntity, GameEngine::Components::Transform{});
    world.AddComponentImmediate(meshEntity, GameEngine::Components::WorldTransform{});
    PhysicsBody meshBody;
    meshBody.motionType = GameEngine::Physics::MotionType::Static;
    world.AddComponentImmediate(meshEntity, meshBody);
    GameEngine::Physics::MeshShapeDef mesh;
    mesh.vertices = {{-1, 0, -1}, {1, 0, -1}, {0, 0, 1}};
    mesh.indices = {0, 2, 1};
    const auto meshHandle = GameEngine::PhysicsECS::ProceduralMeshColliders::Register(mesh);
    MeshColliderShape meshShape;
    meshShape.Mesh = meshHandle;
    world.AddComponentImmediate(meshEntity, meshShape);
    GameEngine::PhysicsECS::PhysicsInitSystem init;
    RunPhysicsInitFrame(world, init);
    RunPhysicsInitFrame(world, init);
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(ground)->initialized);
    ASSERT_TRUE(world.GetComponent<PhysicsBody>(meshEntity)->initialized);

    GameEngine::uint64 gate = world.GetGlobalSystemVersion();
    RunPhysicsInitFrame(world, init);
    EXPECT_TRUE(RowsChangedSince<HeightFieldColliderShape>(world, gate).empty()) << "built heightfield";
    EXPECT_TRUE(RowsChangedSince<MeshColliderShape>(world, gate).empty()) << "built mesh collider";

    std::fill(s_HeightFieldTestSamples.begin(), s_HeightFieldTestSamples.end(), 20.0f);
    ++s_HeightFieldTestVersion;
    gate = world.GetGlobalSystemVersion();
    RunPhysicsInitFrame(world, init);
    EXPECT_EQ(RowsChangedSince<HeightFieldColliderShape>(world, gate), std::vector<GameEngine::ECS::EntityHandle>{ground});
    EXPECT_EQ(world.GetComponent<HeightFieldColliderShape>(ground)->lastBuiltVersion, s_HeightFieldTestVersion);
    EXPECT_TRUE(RowsChangedSince<MeshColliderShape>(world, gate).empty()) << "the heightfield edit";

    world.DestroyEntityImmediate(meshEntity);
    GameEngine::PhysicsECS::ProceduralMeshColliders::Release(meshHandle);
}

namespace
{

// A side x side .r16 ramp with no import settings in the workspace's assets, registered: its GUID, or a
// null GUID when the registry refuses it.
GameEngine::GUID RegisterRawHeightmap(const ScopedEngineCore& engine, GameEngine::uint32 side)
{
    const std::filesystem::path file = engine.Workspace.Path() / "Assets" / "Ramp.r16";
    std::vector<GameEngine::uint16> samples(static_cast<size_t>(side) * side);
    for (size_t i = 0; i < samples.size(); ++i)
        samples[i] = static_cast<GameEngine::uint16>(i * 7u);
    std::ofstream(file, std::ios::binary)
        .write(reinterpret_cast<const char*>(samples.data()),
               static_cast<std::streamsize>(samples.size() * sizeof(GameEngine::uint16)));
    const auto registered = GameEngine::EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetByPath(file);
    return registered.IsOk() ? registered.Value() : GameEngine::GUID{};
}

// The name of the loader's cook channel (HeightPageStoreLoader::StartCook).
constexpr std::string_view kHeightCookChannelName = "Terrain height cook";

// The terrain height cook channel's counts of jobs that run and wait; zeros before its first cook.
JobSystem::JobSystemStatistics::Channel HeightCookChannel()
{
    const JobSystem::JobSystemStatistics stats = GameEngine::EngineCore::GetInstance().GetJobSystem().GetStatistics();
    for (const JobSystem::JobSystemStatistics::Channel& channel : stats.Channels)
        if (channel.Name && std::string_view(channel.Name) == kHeightCookChannelName)
            return channel;
    return {};
}

// True while a thread of the engine pool runs the body of a terrain height cook job. The body ends before the
// job's Wait returns. The channel takes the job's slot before the body starts and releases it after the job's
// completion events.
bool IsHeightCookRunning()
{
    const JobSystem::JobSystemStatistics stats = GameEngine::EngineCore::GetInstance().GetJobSystem().GetStatistics();
    for (const JobSystem::JobSystemStatistics::Occupancy& thread : stats.Threads)
        if (thread.Running && std::string_view(thread.Running) == kHeightCookChannelName)
            return true;
    return false;
}

} // namespace

// A raw heightmap with no store is cooked by a job of the engine pool, and the loader opens the store.
TEST(TerrainHeightStoreLoader, ARawHeightmapWithNoStoreCooksAndOpensItsStore)
{
    using namespace GameEngine;
    ScopedEngineCore engine;
    ASSERT_TRUE(engine.Initialized);
    ScopedTerrainService terrainService;
    const GUID asset = RegisterRawHeightmap(engine, 65u);
    ASSERT_FALSE(asset.IsNull()) << "the raw heightmap did not register";
    PagedTE::TerrainService::Get().SetHeightPageStoreLocation({.CacheDirectory = engine.Workspace.Path() / ".Cache"});
    PagedTE::HeightPageStoreLoader& loader = PagedTE::TerrainService::Get().GetHeightPageStores();

    std::shared_ptr<const PageStreaming::PageStoreReader> store;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while ((!store || HeightCookChannel().Running + HeightCookChannel().Queued != 0u) &&
           std::chrono::steady_clock::now() < deadline)
    {
        store = loader.Store(asset, 1u, "Ramp");
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_NE(store, nullptr) << "no cook handed a store over within 30 s";
    EXPECT_EQ(store->Layout().Header.SamplesX, 65u);
    EXPECT_EQ(store->Layout().Header.SamplesZ, 65u);
    std::vector<PagedTE::HeightPageStoreLoader::CookStatus> cooks;
    loader.CookStatuses(cooks);
    EXPECT_TRUE(cooks.empty()) << "a finished cook is still listed";
    EXPECT_FALSE(loader.NeverOpensStore(asset));
}

// A store that cannot be written never opens, so nothing waits for it: the terrain pages its decoded heightmap.
TEST(TerrainHeightStoreLoader, AFailedCookEndsTheWaitForItsStore)
{
    using namespace GameEngine;
    ScopedEngineCore engine;
    ASSERT_TRUE(engine.Initialized);
    ScopedTerrainService terrainService;
    const GUID asset = RegisterRawHeightmap(engine, 65u);
    ASSERT_FALSE(asset.IsNull()) << "the raw heightmap did not register";
    const std::filesystem::path file = engine.Workspace.Path() / "NoDirectory";
    std::ofstream(file) << "a file where the stores should go";
    PagedTE::TerrainService::Get().SetHeightPageStoreLocation({.CacheDirectory = file});
    PagedTE::HeightPageStoreLoader& loader = PagedTE::TerrainService::Get().GetHeightPageStores();
    EXPECT_EQ(loader.Store(asset, 1u, "Ramp"), nullptr);
    EXPECT_FALSE(loader.NeverOpensStore(asset)) << "the cook has only started";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    // The cook ends a moment after it hands over its result.
    while ((!loader.NeverOpensStore(asset) || loader.IsCooking(asset)) && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        ASSERT_EQ(loader.Store(asset, 1u, "Ramp"), nullptr) << "the cook did not fail: the case is void";
    }
    EXPECT_TRUE(loader.NeverOpensStore(asset));
    EXPECT_FALSE(loader.IsCooking(asset));
}

// A running cook stopped by a change of location has ended when the call returns, and its store is not adopted.
TEST(TerrainHeightStoreLoader, AStoppedCookEndsBeforeTheLocationChangesAndLeavesNoStore)
{
    using namespace GameEngine;
    ScopedEngineCore engine;
    ASSERT_TRUE(engine.Initialized);
    ScopedTerrainService terrainService;
    const GUID asset = RegisterRawHeightmap(engine, 4097u);
    ASSERT_FALSE(asset.IsNull()) << "the raw heightmap did not register";
    PagedTE::TerrainService& service = PagedTE::TerrainService::Get();
    service.SetHeightPageStoreLocation({.CacheDirectory = engine.Workspace.Path() / ".Cache"});
    ASSERT_EQ(service.GetHeightPageStores().Store(asset, 1u, "Ramp"), nullptr) << "a store opened before its cook ran";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!IsHeightCookRunning() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    ASSERT_TRUE(IsHeightCookRunning()) << "the cook did not start within 10 s";

    service.SetHeightPageStoreLocation({});
    EXPECT_FALSE(IsHeightCookRunning()) << "the cook still runs after the location changed";
    // The channel releases the slot after the completion events, so the slot can stay taken after the stop returns.
    const auto slotDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (HeightCookChannel().Running + HeightCookChannel().Queued != 0u &&
           std::chrono::steady_clock::now() < slotDeadline)
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    const JobSystem::JobSystemStatistics::Channel channel = HeightCookChannel();
    EXPECT_EQ(channel.Running + channel.Queued, 0u) << "the stopped cook still holds its channel slot after 10 s";
    EXPECT_EQ(service.GetHeightPageStores().Store(asset, 1u, "Ramp"), nullptr) << "the stopped cook's store was adopted";
    EXPECT_TRUE(service.GetHeightPageStores().NeverOpensStore(asset));
}

namespace
{
// Counts the reads of the engine's file queue, and holds each of them until Release, for at most 10 s.
class HeldFileReads
{
public:
    HeldFileReads()
    {
        Queue().SetAfterReadHookForTests(
            [state = m_State, released = m_Release.get_future().share()](const GameEngine::FileSystem::FileRead&,
                                                                         const GameEngine::FileSystem::FileReadResult&)
            {
                ++*state;
                released.wait_for(std::chrono::seconds(10));
            });
    }

    ~HeldFileReads()
    {
        Release();
        Queue().SetAfterReadHookForTests({});
    }

    void Release()
    {
        if (!std::exchange(m_IsReleased, true))
            m_Release.set_value();
    }

    int Count() const { return *m_State; }

private:
    static GameEngine::FileSystem::FileReadQueue& Queue()
    {
        return *GameEngine::EngineCore::GetInstance().GetFileReadQueue();
    }

    // Shared with a hook that still runs when this object goes.
    std::shared_ptr<std::atomic<int>> m_State = std::make_shared<std::atomic<int>>(0);
    std::promise<void> m_Release;
    bool m_IsReleased = false;
};

GameEngine::Components::Terrain MakeHeightmapTerrain(const GameEngine::GUID& heightmap, GameEngine::float32 size)
{
    using namespace GameEngine;
    Components::Terrain terrain;
    terrain.SizeX = size;
    terrain.SizeZ = size;
    terrain.HeightScale = 100.0f;
    terrain.SamplesPerMeter = 1.0f;
    terrain.Domain = Components::TerrainDomain::Planar;
    terrain.BaseSource = Components::TerrainBaseSource::HeightmapAsset;
    terrain.TerrainAssetGuid.Set(heightmap);
    return terrain;
}
} // namespace

// The whole footprint of a terrain is pending while its heightmap is read, however long that takes. No system here makes
// its tiles after the read, and that wait ends by time.
TEST(Physics, AFootprintIsPendingGroundWhileItsHeightmapIsRead)
{
    using namespace GameEngine;
    ScopedEngineCore engine;
    ASSERT_TRUE(engine.Initialized);
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    const GUID heightmap = RegisterRawHeightmap(engine, 65u);
    ASSERT_FALSE(heightmap.IsNull());
    HeldFileReads reads;
    const Components::Terrain terrain = MakeHeightmapTerrain(heightmap, 256.0f);
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, terrain);
    world.AddComponentImmediate(entity, Components::WorldTransform{});
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    const Mathematics::WorldPosition inside{100.0, 0.0, 100.0};
    const Mathematics::WorldPosition outside{200.0, 0.0, 100.0};
    constexpr float32 kFrameSeconds = 0.1f;
    for (int frame = 0; frame < 150; ++frame)
    {
        terrainPhysics.Update(world, kFrameSeconds);
        ASSERT_NE(PhysicsECS::FindPendingGround(world, inside), nullptr) << "frame " << frame << " of the read";
        ASSERT_EQ(PhysicsECS::FindPendingGround(world, outside), nullptr);
    }

    reads.Release();
    PagedTE::TerrainService& service = PagedTE::TerrainService::Get();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!service.IsTiledTerrainBaseReady(terrain) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    ASSERT_TRUE(service.IsTiledTerrainBaseReady(terrain)) << service.GetHeightmapDecodeError(heightmap);
    EXPECT_GT(reads.Count(), 0) << "the premise: the heightmap was held";
    terrainPhysics.Update(world, kFrameSeconds);
    EXPECT_NE(PhysicsECS::FindPendingGround(world, inside), nullptr) << "the tiles come in the next frame";
    for (int frame = 0; frame < 110; ++frame)
        terrainPhysics.Update(world, kFrameSeconds);
    EXPECT_EQ(PhysicsECS::FindPendingGround(world, inside), nullptr);
}

// A terrain that is refused for its size never exists, so nothing waits for its ground or reads its heightmap.
TEST(Physics, ATerrainRefusedForItsSizeIsNoPendingGroundAndReadsNoHeightmap)
{
    using namespace GameEngine;
    ScopedEngineCore engine;
    ASSERT_TRUE(engine.Initialized);
    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;
    const GUID heightmap = RegisterRawHeightmap(engine, 65u);
    ASSERT_FALSE(heightmap.IsNull());
    const Components::Terrain terrain = MakeHeightmapTerrain(heightmap, 1.0e7f);
    ASSERT_NE(PagedTE::PlanarTerrainSizeError(terrain.SizeX, terrain.SizeZ, terrain.SamplesPerMeter), "");
    HeldFileReads reads;
    reads.Release();
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, terrain);
    world.AddComponentImmediate(entity, Components::WorldTransform{});
    PagedTE::TerrainPhysicsSystem terrainPhysics;
    for (int frame = 0; frame < 20; ++frame)
    {
        terrainPhysics.Update(world, 1.0f / 60.0f);
        EXPECT_TRUE(PhysicsECS::GetPendingGround(world).empty());
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_EQ(reads.Count(), 0);
}

namespace
{
struct HeadlessWritebackSample
{
    GameEngine::float32 ClockAlpha = 0.0f;
    GameEngine::float64 PublishedBallY = 0.0;
    GameEngine::float64 ExactBallY = 0.0;
    GameEngine::float64 PublishedCharacterY = 0.0;
    GameEngine::float64 ExactCharacterY = 0.0;
    GameEngine::float64 ChildLocalY = 0.0; // of a body that falls beside its parent, the ball
    bool Valid = false;
};

constexpr GameEngine::float64 kChildHeightAboveBall = 3.0; // meters

HeadlessWritebackSample SampleWritebackAtHalfStep(bool headless)
{
    using namespace GameEngine;
    using namespace GameEngine::Components;
    using namespace GameEngine::PhysicsECS;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Physics::Vector3(0.0f, -9.81f, 0.0f);
    ScopedPhysicsWorldService service(settings);

    ECS::World world;
    world.SetHeadless(headless);
    RegisterPhysicsWorldHooks(world);

    const ECS::EntityHandle ball = world.CreateEntity();
    Transform ballTransform = Transform::FromTRS(
        Mathematics::WorldPosition{0.0, 20.0, 0.0},
        Mathematics::Quaternion::Identity(),
        Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    WorldTransform ballWorldTransform{};
    ballWorldTransform.Position = ballTransform.Position;
    ballWorldTransform.Basis = ballTransform.Basis;
    PhysicsBody ballBody{};
    ballBody.motionType = Physics::MotionType::Dynamic;
    ballBody.mass = 1.0f;
    ballBody.allowSleep = false;
    PhysicsCollider ballCollider{};
    ballCollider.layer = Physics::Layers::Dynamic;
    SphereColliderShape ballShape{};
    ballShape.radius = 0.5f;
    world.AddComponentImmediate(ball, ballTransform);
    world.AddComponentImmediate(ball, ballWorldTransform);
    world.AddComponentImmediate(ball, ballBody);
    world.AddComponentImmediate(ball, ballCollider);
    world.AddComponentImmediate(ball, ballShape);

    const ECS::EntityHandle child = world.CreateEntity();
    Transform childTransform = ballTransform;
    childTransform.Position = Mathematics::WorldPosition{0.0, kChildHeightAboveBall, 0.0};
    WorldTransform childWorldTransform = ballWorldTransform;
    childWorldTransform.Position.Y += kChildHeightAboveBall;
    world.AddComponentImmediate(child, Parent{ball});
    world.AddComponentImmediate(child, childTransform);
    world.AddComponentImmediate(child, childWorldTransform);
    world.AddComponentImmediate(child, ballBody);
    world.AddComponentImmediate(child, ballCollider);
    world.AddComponentImmediate(child, ballShape);

    const ECS::EntityHandle character = world.CreateEntity();
    Transform characterTransform = Transform::FromTRS(
        Mathematics::WorldPosition{5.0, 20.0, 0.0},
        Mathematics::Quaternion::Identity(),
        Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    WorldTransform characterWorldTransform{};
    characterWorldTransform.Position = characterTransform.Position;
    characterWorldTransform.Basis = characterTransform.Basis;
    CharacterController controller{};
    controller.gravityScale = 1.0f;
    world.AddComponentImmediate(character, characterTransform);
    world.AddComponentImmediate(character, characterWorldTransform);
    world.AddComponentImmediate(character, controller);

    ECS::SystemScheduleBuilder builder;
    AddPhysicsSystemsToSchedule(builder);
    ECS::SystemManager systems;
    builder.BuildAndRegisterWithWaves(systems, ECS::ScheduleCompleteness::Partial);

    constexpr float32 kStepSeconds = 1.0f / 60.0f;
    world.GetSimulationClock().SetFixedDeltaSeconds(kStepSeconds);
    for (int stepIndex = 0; stepIndex < 5; ++stepIndex)
        systems.Update(world, kStepSeconds);
    systems.Update(world, 0.5f * kStepSeconds);

    HeadlessWritebackSample sample{};
    sample.ClockAlpha = world.GetSimulationClock().GetAlpha();
    const PhysicsBody* resolvedBall = world.GetComponent<PhysicsBody>(ball);
    const CharacterController* resolvedCharacter = world.GetComponent<CharacterController>(character);
    if (!resolvedBall || !resolvedBall->body.IsValid() ||
        !resolvedCharacter || !resolvedCharacter->character.IsValid())
        return sample;

    sample.PublishedBallY = world.GetComponent<Transform>(ball)->Position.Y;
    sample.ExactBallY = PhysicsWorldService::Get().GetBodyTransform(resolvedBall->body).position.Y;
    sample.ChildLocalY = world.GetComponent<Transform>(child)->Position.Y;
    sample.PublishedCharacterY = world.GetComponent<Transform>(character)->Position.Y;
    sample.ExactCharacterY = PhysicsWorldService::Get().GetCharacterTransform(resolvedCharacter->character).position.Y;
    sample.Valid = true;
    return sample;
}
} // namespace

TEST(Physics, HeadlessWorldWritebackPublishesExactCurrentStepPoseWithoutAlteringClockAlpha)
{
    const HeadlessWritebackSample visualSample = SampleWritebackAtHalfStep(/*headless=*/false);
    const HeadlessWritebackSample headlessSample = SampleWritebackAtHalfStep(/*headless=*/true);

    ASSERT_TRUE(visualSample.Valid);
    ASSERT_TRUE(headlessSample.Valid);
    EXPECT_NEAR(visualSample.ClockAlpha, 0.5f, 1e-4f);
    EXPECT_NEAR(headlessSample.ClockAlpha, 0.5f, 1e-4f)
        << "SimulationClock::GetAlpha() must remain raw on headless worlds";

    // Headless world publishes exact current-step poses (alpha = 1.0f) for both rigid body and character.
    EXPECT_NEAR(headlessSample.PublishedBallY, headlessSample.ExactBallY, 1e-5);
    EXPECT_NEAR(headlessSample.PublishedCharacterY, headlessSample.ExactCharacterY, 1e-5);
    // The two bodies fall alike, so the child keeps its local height only when both poses are of the same time.
    EXPECT_NEAR(headlessSample.ChildLocalY, kChildHeightAboveBall, 1e-4);
    EXPECT_NEAR(visualSample.ChildLocalY, kChildHeightAboveBall, 1e-4);

    // Visual world interpolates halfway between previous and current step poses, staying strictly higher.
    EXPECT_GT(visualSample.PublishedBallY, visualSample.ExactBallY + 1e-4);
    EXPECT_GT(visualSample.PublishedCharacterY, visualSample.ExactCharacterY + 1e-4);
}

TEST(Terrain, HeadlessTerrainExtractionStreamsCpuPagesAndSupportsPhysicsCollisionWithoutRenderServices)
{
    using namespace GameEngine;
    namespace TE = GameEngine::TerrainECS;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    ScopedTerrainService terrainService;

    ECS::World world;
    world.SetHeadless(true);
    PhysicsECS::RegisterPhysicsWorldHooks(world);
    TE::RegisterTerrainWorldHooks(world);

    // Planar tiled terrain at Y = 0 (flat base -> ground at Y = 0).
    const ECS::EntityHandle terrainEntity = world.CreateEntity();
    Components::Terrain terrain{};
    terrain.Domain = Components::TerrainDomain::Planar;
    terrain.SizeX = 256.0f;
    terrain.SizeZ = 256.0f;
    terrain.HeightScale = 64.0f;
    terrain.SamplesPerMeter = 1.0f;
    terrain.BaseSource = Components::TerrainBaseSource::Flat;
    world.AddComponentImmediate(terrainEntity, terrain);
    world.AddComponentImmediate(terrainEntity, Components::Transform{});
    world.AddComponentImmediate(terrainEntity, Components::WorldTransform{});

    // GroundStreamingSource pins CPU height pages around (0, 0) without any camera or RenderServices.
    const ECS::EntityHandle groundSource = world.CreateEntity();
    Components::GroundStreamingSource source{};
    source.Radius = 32.0f;
    world.AddComponentImmediate(groundSource, source);
    world.AddComponentImmediate(groundSource, Components::Transform{});
    world.AddComponentImmediate(groundSource, Components::WorldTransform{});

    // Dynamic sphere dropped from Y = 3.0 m above the flat terrain.
    const ECS::EntityHandle ball = world.CreateEntity();
    Components::Transform ballTransform = Components::Transform::FromTRS(
        Mathematics::WorldPosition{0.0, 3.0, 0.0},
        Mathematics::Quaternion::Identity(),
        Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    Components::WorldTransform ballWorldTransform{};
    ballWorldTransform.Position = ballTransform.Position;
    ballWorldTransform.Basis = ballTransform.Basis;
    Components::PhysicsBody body{};
    body.motionType = Physics::MotionType::Dynamic;
    body.mass = 1.0f;
    body.allowSleep = false;
    Components::PhysicsCollider collider{};
    collider.layer = Physics::Layers::Dynamic;
    Components::SphereColliderShape sphere{};
    sphere.radius = 0.5f;
    world.AddComponentImmediate(ball, ballTransform);
    world.AddComponentImmediate(ball, ballWorldTransform);
    world.AddComponentImmediate(ball, body);
    world.AddComponentImmediate(ball, collider);
    world.AddComponentImmediate(ball, sphere);

    // Schedule: headless TerrainExtraction(nullptr) + TerrainPhysics + Physics systems (no RenderServices).
    ECS::SystemScheduleBuilder builder;
    TE::AddTerrainSystemsToSchedule(builder, nullptr);
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    ECS::SystemManager systems;
    builder.BuildAndRegisterWithWaves(systems, ECS::ScheduleCompleteness::Partial);

    // Pump until CPU height pages stream in and TerrainPhysicsSystem provisions page colliders.
    uint32 pageColliders = 0u;
    for (int frame = 0; frame < 2000 && pageColliders == 0u; ++frame)
    {
        systems.Update(world, 1.0f / 60.0f);
        world.ProcessCommands();
        pageColliders = PagedColliderTerrain::CountPageColliders(world);
        if (pageColliders == 0u)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    const auto* provisionedTerrain = world.GetComponent<Components::Terrain>(terrainEntity);
    ASSERT_NE(provisionedTerrain, nullptr);
    EXPECT_NE(provisionedTerrain->TiledTerrainGeneration, 0u)
        << "headless TerrainExtractionSystem(nullptr) must provision TiledTerrainData";
    ASSERT_GT(pageColliders, 0u)
        << "headless TerrainExtractionSystem(nullptr) + TerrainPhysicsSystem must stream CPU page colliders";

    const TE::SurfaceHeightQuery query =
        TE::TerrainService::Get().SurfaceQuery(*provisionedTerrain, Components::WorldTransform{});
    ASSERT_TRUE(query.HasPageSource());
    TE::SurfaceHeightSample sample{};
    ASSERT_TRUE(query.SampleHeight(Mathematics::WorldPosition{0.0, 0.0, 0.0},
                                   TE::SurfaceHeightPolicy::AcceptCoarse, sample));
    EXPECT_NEAR(sample.Height, 0.0f, 0.05f);

    // Drop the ball from Y = 3.0 m now that the page collider is built and verify it lands on the terrain.
    const auto* ballBody = world.GetComponent<Components::PhysicsBody>(ball);
    ASSERT_NE(ballBody, nullptr);
    ASSERT_TRUE(ballBody->body.IsValid());
    Physics::Transform resetPose{};
    resetPose.position = Mathematics::WorldPosition{0.0, 3.0, 0.0};
    resetPose.rotation = Mathematics::Quaternion::Identity();
    PhysicsECS::PhysicsWorldService::Get().SetBodyTransform(ballBody->body, resetPose);
    PhysicsECS::PhysicsWorldService::Get().SetLinearVelocity(
        ballBody->body, Physics::Vector3(0.0f, 0.0f, 0.0f));
    for (int frame = 0; frame < 180; ++frame)
    {
        systems.Update(world, 1.0f / 60.0f);
        world.ProcessCommands();
    }

    const float64 finalY = world.GetComponent<Components::Transform>(ball)->Position.Y;
    EXPECT_NEAR(finalY, 0.5, 0.15)
        << "dynamic sphere must rest on headless terrain page collider instead of falling through";
}

TEST(Terrain, HeadlessSphericalPlanetTerrainStreamsCpuPagesAndBuildsPlanetColliders)
{
    using namespace GameEngine;
    namespace TE = GameEngine::TerrainECS;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    ScopedTerrainService terrainService;

    ECS::World world;
    world.SetHeadless(true);
    PhysicsECS::RegisterPhysicsWorldHooks(world);
    TE::RegisterTerrainWorldHooks(world);

    constexpr float64 kPlanetRadius = 1000.0;
    const ECS::EntityHandle planet = world.CreateEntity();
    Components::Terrain terrain{};
    terrain.Domain = Components::TerrainDomain::Spherical;
    terrain.PlanetRadius = kPlanetRadius;
    terrain.SamplesPerMeter = 1.0f;
    Components::TerrainPlanetRelief relief{};
    relief.Amplitude = 4.0f;
    relief.Frequency = 0.01f;
    relief.Octaves = 2u;
    world.AddComponentImmediate(planet, terrain);
    world.AddComponentImmediate(planet, relief);
    world.AddComponentImmediate(planet, Components::Transform{});
    world.AddComponentImmediate(planet, Components::WorldTransform{});

    // GroundStreamingSource on the planet's +Y pole pins CPU planet pages with no RenderServices.
    const ECS::EntityHandle probe = world.CreateEntity();
    Components::GroundStreamingSource source{};
    source.Radius = 32.0f;
    Components::Transform probeTransform = Components::Transform::FromTRS(
        Mathematics::WorldPosition{0.0, kPlanetRadius + 1.0, 0.0},
        Mathematics::Quaternion::Identity(),
        Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    Components::WorldTransform probeWorldTransform{};
    probeWorldTransform.Position = probeTransform.Position;
    probeWorldTransform.Basis = probeTransform.Basis;
    world.AddComponentImmediate(probe, source);
    world.AddComponentImmediate(probe, probeTransform);
    world.AddComponentImmediate(probe, probeWorldTransform);

    ECS::SystemScheduleBuilder builder;
    TE::AddTerrainSystemsToSchedule(builder, nullptr);
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    ECS::SystemManager systems;
    builder.BuildAndRegisterWithWaves(systems, ECS::ScheduleCompleteness::Partial);

    uint32 planetColliders = 0u;
    for (int frame = 0; frame < 2000 && planetColliders == 0u; ++frame)
    {
        systems.Update(world, 1.0f / 60.0f);
        world.ProcessCommands();
        planetColliders = 0u;
        world.Query<ECS::Read<Components::TerrainPlanetPageCollider>>().Each(
            [&planetColliders](const Components::TerrainPlanetPageCollider&) { ++planetColliders; });
        if (planetColliders == 0u)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    EXPECT_GT(planetColliders, 0u)
        << "headless TerrainExtractionSystem(nullptr) + TerrainPhysicsSystem must build planet page colliders";
}

// Moving a GroundStreamingSource across a headless terrain page boundary streams in the destination
// page collider, tears down the vacated page collider, and keeps a dynamic body supported across
// the boundary seam with zero RenderServices.
TEST(Terrain, HeadlessTerrainPagingMovesAcrossPageCollisionBoundaryWithoutDrop)
{
    using namespace GameEngine;
    namespace TE = GameEngine::TerrainECS;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    ScopedTerrainService terrainService;

    ECS::World world;
    world.SetHeadless(true);
    PhysicsECS::RegisterPhysicsWorldHooks(world);
    TE::RegisterTerrainWorldHooks(world);

    // 2048 x 2048 planar terrain at 1 sample/m => 128 m pages (16 x 16 pages, centered at origin: [-1024, 1024]).
    // Page boundary between page X=7 ([-128, 0]) and page X=8 ([0, 128]) lies at world X = 0.0.
    const ECS::EntityHandle terrainEntity = world.CreateEntity();
    Components::Terrain terrain{};
    terrain.Domain = Components::TerrainDomain::Planar;
    terrain.SizeX = 2048.0f;
    terrain.SizeZ = 2048.0f;
    terrain.HeightScale = 64.0f;
    terrain.SamplesPerMeter = 1.0f;
    terrain.BaseSource = Components::TerrainBaseSource::Flat;
    world.AddComponentImmediate(terrainEntity, terrain);
    world.AddComponentImmediate(terrainEntity, Components::Transform{});
    world.AddComponentImmediate(terrainEntity, Components::WorldTransform{});

    // Start GroundStreamingSource on page (7, 7) near the X = 0 boundary (at X = -20, Z = -20).
    const ECS::EntityHandle sourceEntity = world.CreateEntity();
    Components::GroundStreamingSource source{};
    source.Radius = 32.0f;
    Components::Transform sourceTransform = Components::Transform::FromTRS(
        Mathematics::WorldPosition{-20.0, 0.0, -20.0},
        Mathematics::Quaternion::Identity(),
        Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    Components::WorldTransform sourceWorld{};
    sourceWorld.Position = sourceTransform.Position;
    sourceWorld.Basis = sourceTransform.Basis;
    world.AddComponentImmediate(sourceEntity, source);
    world.AddComponentImmediate(sourceEntity, sourceTransform);
    world.AddComponentImmediate(sourceEntity, sourceWorld);

    // Dynamic sphere resting at (-20, 1.0, -20) on page (7, 7), rolling/moving across X = 0 onto page (8, 7).
    const ECS::EntityHandle ball = world.CreateEntity();
    Components::Transform ballTransform = Components::Transform::FromTRS(
        Mathematics::WorldPosition{-20.0, 1.0, -20.0},
        Mathematics::Quaternion::Identity(),
        Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    Components::WorldTransform ballWorld{};
    ballWorld.Position = ballTransform.Position;
    ballWorld.Basis = ballTransform.Basis;
    Components::PhysicsBody body{};
    body.motionType = Physics::MotionType::Dynamic;
    body.mass = 1.0f;
    body.allowSleep = false;
    Components::PhysicsCollider collider{};
    collider.layer = Physics::Layers::Dynamic;
    Components::SphereColliderShape sphere{};
    sphere.radius = 0.5f;
    world.AddComponentImmediate(ball, ballTransform);
    world.AddComponentImmediate(ball, ballWorld);
    world.AddComponentImmediate(ball, body);
    world.AddComponentImmediate(ball, collider);
    world.AddComponentImmediate(ball, sphere);

    ECS::SystemScheduleBuilder builder;
    TE::AddTerrainSystemsToSchedule(builder, nullptr);
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    ECS::SystemManager systems;
    builder.BuildAndRegisterWithWaves(systems, ECS::ScheduleCompleteness::Partial);

    auto pumpUntilPageBuilt = [&](uint32 pageX, uint32 pageZ) -> bool {
        for (int frame = 0; frame < 2000; ++frame)
        {
            systems.Update(world, 1.0f / 60.0f);
            world.ProcessCommands();
            const ECS::EntityHandle page = PagedColliderTerrain::FindPageCollider(world, pageX, pageZ);
            if (page.IsValid())
            {
                const auto* pageBody = world.GetComponent<Components::PhysicsBody>(page);
                if (pageBody && pageBody->initialized && pageBody->body.IsValid())
                    return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };

    ASSERT_TRUE(pumpUntilPageBuilt(7u, 7u)) << "initial page (7, 7) collider did not stream in";
    ASSERT_TRUE(pumpUntilPageBuilt(8u, 7u)) << "adjacent page (8, 7) collider across X=0 boundary did not stream in";

    // Move streaming source across X = 0 onto page (8, 7) and roll the ball across the boundary.
    auto& pw = PhysicsECS::PhysicsWorldService::Get();
    const auto* ballBody = world.GetComponent<Components::PhysicsBody>(ball);
    ASSERT_NE(ballBody, nullptr);
    ASSERT_TRUE(ballBody->body.IsValid());

    Physics::Transform startAtBoundary{};
    startAtBoundary.position = Mathematics::WorldPosition{-4.0, 0.55, -20.0};
    startAtBoundary.rotation = Mathematics::Quaternion::Identity();
    pw.SetBodyTransform(ballBody->body, startAtBoundary, Physics::ActivationMode::Activate);
    pw.SetLinearVelocity(ballBody->body, Physics::Vector3(8.0f, 0.0f, 0.0f));

    for (int step = 0; step < 90; ++step)
    {
        const Physics::Transform ballPose = pw.GetBodyTransform(ballBody->body);
        world.GetComponentForWrite<Components::Transform>(sourceEntity)->Position = ballPose.position;
        world.GetComponentForWrite<Components::WorldTransform>(sourceEntity)->Position = ballPose.position;
        systems.Update(world, 1.0f / 60.0f);
        world.ProcessCommands();
        EXPECT_GT(pw.GetBodyTransform(ballBody->body).position.Y, 0.25)
            << "ball fell through terrain across page collision boundary at step " << step;
    }
    const float64 crossedX = pw.GetBodyTransform(ballBody->body).position.X;
    EXPECT_GT(crossedX, 1.0) << "ball did not cross the X=0 page boundary";

    // Move both the streaming source and dynamic ball far to page (13, 13) at (+700, +700);
    // old page (7, 7) must tear down once (13, 13) builds and hands over.
    const Mathematics::WorldPosition farPos{700.0, 0.0, 700.0};
    world.GetComponentForWrite<Components::Transform>(sourceEntity)->Position = farPos;
    world.GetComponentForWrite<Components::WorldTransform>(sourceEntity)->Position = farPos;
    Physics::Transform farBallPose{};
    farBallPose.position = Mathematics::WorldPosition{700.0, 1.0, 700.0};
    farBallPose.rotation = Mathematics::Quaternion::Identity();
    pw.SetBodyTransform(ballBody->body, farBallPose, Physics::ActivationMode::Activate);
    pw.SetLinearVelocity(ballBody->body, Physics::Vector3(0.0f, 0.0f, 0.0f));
    world.GetComponentForWrite<Components::Transform>(ball)->Position = farBallPose.position;
    world.GetComponentForWrite<Components::WorldTransform>(ball)->Position = farBallPose.position;

    ASSERT_TRUE(pumpUntilPageBuilt(13u, 13u)) << "destination page (13, 13) collider never streamed in";
    for (int frame = 0; frame < 120 && PagedColliderTerrain::FindPageCollider(world, 7u, 7u).IsValid(); ++frame)
    {
        systems.Update(world, 1.0f / 60.0f);
        world.ProcessCommands();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_FALSE(PagedColliderTerrain::FindPageCollider(world, 7u, 7u).IsValid())
        << "vacated page (7, 7) collider outlived its streaming window";

    // Raycast clear of the ball (at 700, 700) on destination page (13, 13) [640..768, 640..768].
    float32 groundY = -10.0f;
    ASSERT_TRUE(GroundUnder(710.0f, 710.0f, groundY)) << "no collision ground on destination page (13, 13)";
    EXPECT_NEAR(groundY, 0.0f, 0.1f);
}

// In a headless world with no RenderServices, a socket on a moving bone (AnimationSystem, BoneSocketSystem,
// TransformHierarchySystem) carries a kinematic collider (PhysicsStepSystem::MoveKinematicBodies), and the collider
// pushes a dynamic sphere in its path.
TEST(Physics, AnimatedSocketDrivesKinematicColliderAndPushesDynamicBody)
{
    using namespace GameEngine;
    namespace Renderer = GameEngine::Engine::Renderer;

    ScopedEngineCore engine;
    ASSERT_TRUE(engine.Initialized);

    Physics::PhysicsWorldSettings physicsSettings = SmallDeterministicSettings();
    physicsSettings.gravity = Physics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService svc(physicsSettings);

    Renderer::ClipStore::Instance().ClearForTest();
    struct StoreCleanup
    {
        uint32 SkeletonId = 0u;
        uint32 RuntimeId = 0u;
        ~StoreCleanup()
        {
            if (RuntimeId != 0u)
                Renderer::SkeletonStore::Instance().ReleaseRuntime(RuntimeId);
            Renderer::ClipStore::Instance().ClearForTest();
        }
    } cleanup{};

    auto& skStore = Renderer::SkeletonStore::Instance();
    cleanup.SkeletonId = skStore.CreateSkeleton(1u);
    auto* skel = skStore.Get(cleanup.SkeletonId);
    ASSERT_NE(skel, nullptr);
    skel->BoneCount = 1u;
    skel->Parent = {-1};
    skel->BoneNames = {"WeaponSocket"};
    skel->RestTranslation = {0.0f, 0.0f, 0.0f};
    skel->RestRotation = {0.0f, 0.0f, 0.0f, 1.0f};
    skel->RestScale = {1.0f, 1.0f, 1.0f};
    skel->SkinJointCount = 1u;
    skel->JointNodes = {0u};
    skel->BindPose.assign(16u, 0.0f);
    skel->InverseBind.assign(16u, 0.0f);
    for (size_t d : {0u, 5u, 10u, 15u})
    {
        skel->BindPose[d] = 1.0f;
        skel->InverseBind[d] = 1.0f;
    }
    skel->BuildBoneNameLookup();
    cleanup.RuntimeId = skStore.CreateRuntime(cleanup.SkeletonId);
    ASSERT_NE(cleanup.RuntimeId, 0u);

    // Build a 1-second clip that translates the socket bone along +X from (0, 1, 0) to (6, 1, 0).
    const GUID clipGuid = GUID::Generate();
    AnimKeyframe k0{};
    k0.time = 0.0f;
    k0.translation[0] = 0.0f;
    k0.translation[1] = 1.0f;
    k0.translation[2] = 0.0f;
    k0.rotation[3] = 1.0f;
    k0.scale[0] = k0.scale[1] = k0.scale[2] = 1.0f;
    AnimKeyframe k1 = k0;
    k1.time = 1.0f;
    k1.translation[0] = 6.0f;

    AnimChannel ch{};
    ch.boneIndex = 0u;
    ch.targetName = "WeaponSocket";
    ch.targetNameId = HashStringId(ch.targetName);
    ch.path = AnimPath::Translation;
    ch.keys = {k0, k1};

    auto clip = MakeShared<AnimationClip>(clipGuid, std::filesystem::path("Synthetic://SocketSweep"));
    clip->SetChannelsAndDurationForTest({ch}, 1.0f);
    Renderer::ClipStore::Instance().RegisterRuntimeClip(clipGuid, clip);
    const uint32 clipIndex = Renderer::ClipStore::Instance().GetIndexIfPresent(clipGuid);
    ASSERT_NE(clipIndex, 0u);

    ECS::World world;
    world.SetHeadless(true);
    PhysicsECS::RegisterPhysicsWorldHooks(world);

    // The character that AnimationSystem poses.
    const ECS::EntityHandle character = world.CreateEntity();
    Components::SkeletonRef skelRef{};
    skelRef.skeletonId = cleanup.SkeletonId;
    skelRef.runtimeId = cleanup.RuntimeId;
    Components::AnimatorRef animRef{};
    animRef.ClipIndex = clipIndex;
    animRef.Speed = 1.0f;
    animRef.Flags = 0u;
    world.AddComponentImmediate(character, Components::Transform{});
    world.AddComponentImmediate(character, Components::WorldTransform{});
    world.AddComponentImmediate(character, skelRef);
    world.AddComponentImmediate(character, animRef);

    // The socket that BoneSocketSystem moves with the bone.
    const ECS::EntityHandle socket = world.CreateEntity();
    Components::BoneSocket boneSocket{};
    boneSocket.SetBoneName("WeaponSocket");
    world.AddComponentImmediate(socket, Components::Parent{character});
    world.AddComponentImmediate(socket, Components::Transform{});
    world.AddComponentImmediate(socket, Components::WorldTransform{});
    world.AddComponentImmediate(socket, boneSocket);

    // Kinematic collider child attached to the animated socket.
    const ECS::EntityHandle socketCollider = world.CreateEntity();
    world.AddComponentImmediate(socketCollider, Components::Parent{socket});
    world.AddComponentImmediate(socketCollider, Components::Transform{});
    world.AddComponentImmediate(socketCollider, Components::WorldTransform{});
    Components::PhysicsBody kinematicBody{};
    kinematicBody.motionType = Physics::MotionType::Kinematic;
    Components::PhysicsCollider colliderComp{};
    colliderComp.layer = Physics::Layers::Kinematic;
    Components::SphereColliderShape colliderShape{};
    colliderShape.radius = 0.5f;
    world.AddComponentImmediate(socketCollider, kinematicBody);
    world.AddComponentImmediate(socketCollider, colliderComp);
    world.AddComponentImmediate(socketCollider, colliderShape);

    // Dynamic target sphere placed along the socket sweep path at X = 2.0, Y = 1.0, Z = 0.0.
    const ECS::EntityHandle target = world.CreateEntity();
    Components::Transform targetTransform = Components::Transform::FromTRS(
        Mathematics::WorldPosition{2.0, 1.0, 0.0},
        Mathematics::Quaternion::Identity(),
        Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    Components::WorldTransform targetWorld{};
    targetWorld.Position = targetTransform.Position;
    targetWorld.Basis = targetTransform.Basis;
    Components::PhysicsBody targetBody{};
    targetBody.motionType = Physics::MotionType::Dynamic;
    targetBody.mass = 1.0f;
    targetBody.gravityScale = 0.0f;
    targetBody.allowSleep = false;
    Components::PhysicsCollider targetCollider{};
    targetCollider.layer = Physics::Layers::Dynamic;
    Components::SphereColliderShape targetShape{};
    targetShape.radius = 0.5f;
    world.AddComponentImmediate(target, targetTransform);
    world.AddComponentImmediate(target, targetWorld);
    world.AddComponentImmediate(target, targetBody);
    world.AddComponentImmediate(target, targetCollider);
    world.AddComponentImmediate(target, targetShape);

    ECS::SystemScheduleBuilder builder;
    Renderer::AddRenderingSystemsToSchedule(builder, nullptr);
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    ECS::SystemManager systems;
    builder.BuildAndRegisterWithWaves(systems, ECS::ScheduleCompleteness::Partial);

    constexpr float32 kStep = 1.0f / 60.0f;
    world.GetSimulationClock().SetFixedDeltaSeconds(kStep);
    for (int frame = 0; frame < 45; ++frame)
    {
        systems.Update(world, kStep);
        world.ProcessCommands();
    }

    const auto* resolvedSocketBody = world.GetComponent<Components::PhysicsBody>(socketCollider);
    const auto* resolvedTargetBody = world.GetComponent<Components::PhysicsBody>(target);
    ASSERT_NE(resolvedSocketBody, nullptr);
    ASSERT_TRUE(resolvedSocketBody->body.IsValid());
    ASSERT_NE(resolvedTargetBody, nullptr);
    ASSERT_TRUE(resolvedTargetBody->body.IsValid());

    auto& pw = PhysicsECS::PhysicsWorldService::Get();
    const Physics::Transform socketPose = pw.GetBodyTransform(resolvedSocketBody->body);
    const Physics::Transform targetPose = pw.GetBodyTransform(resolvedTargetBody->body);

    // At 0.75 s (45 frames at 60 Hz), the socket reaches X > 4.0 and pushes the target past X = 3.0.
    EXPECT_GT(socketPose.position.X, 4.0)
        << "kinematic collider did not track moving animated socket";
    EXPECT_NEAR(socketPose.position.Y, 1.0, 0.05);
    EXPECT_GT(targetPose.position.X, 3.0)
        << "animated socket collider failed to collide with and push dynamic target";

    // Prevent OnRemove hooks from colliding with StoreCleanup teardown order.
    world.Clear();
    world.ProcessCommands();
}

namespace
{
void ExpectBasisNear(const GameEngine::Mathematics::Matrix3x3& actual,
                     const GameEngine::Mathematics::Matrix3x3& expected,
                     GameEngine::float32 epsilon)
{
    const glm::mat3& actualGlm = actual.GetGLM();
    const glm::mat3& expectedGlm = expected.GetGLM();
    for (int column = 0; column < 3; ++column)
    {
        for (int row = 0; row < 3; ++row)
            EXPECT_NEAR(actualGlm[column][row], expectedGlm[column][row], epsilon);
    }
}

GameEngine::Physics::ShapeHandle CreateUnitBoxShape(GameEngine::Physics::PhysicsWorld& physics,
                                                    GameEngine::float32 halfExtentX = 0.5f)
{
    GameEngine::Physics::BoxShapeDef boxDef{};
    boxDef.halfExtents = GameEngine::Mathematics::Vector3(halfExtentX, 0.5f, 0.5f);
    return physics.CreateShape(boxDef);
}

std::pair<GameEngine::ECS::EntityHandle, GameEngine::Physics::BodyHandle> CreateDynamicWritebackEntity(
    GameEngine::ECS::World& world,
    GameEngine::Physics::PhysicsWorld& physics,
    GameEngine::Physics::ShapeHandle shape,
    const GameEngine::Mathematics::WorldPosition& position,
    const GameEngine::Mathematics::Quaternion& rotation = GameEngine::Mathematics::Quaternion::Identity(),
    GameEngine::ECS::EntityHandle parent = {},
    GameEngine::Physics::MotionType motionType = GameEngine::Physics::MotionType::Dynamic)
{
    using namespace GameEngine;
    const ECS::EntityHandle entity = world.CreateEntity();
    const auto& rotationGlm = rotation.GetGLM();
    Physics::BodySettings bodySettings{};
    bodySettings.shape = shape;
    bodySettings.motionType = motionType;
    bodySettings.layer = motionType == Physics::MotionType::Static ? Physics::Layers::Static : Physics::Layers::Dynamic;
    bodySettings.mass = 1.0f;
    bodySettings.position = position;
    bodySettings.rotation = Physics::Quaternion(rotationGlm.w, rotationGlm.x, rotationGlm.y, rotationGlm.z);
    bodySettings.startAwake = true;
    bodySettings.userData = entity.Bits();
    const Physics::BodyHandle bodyHandle = physics.CreateBody(bodySettings);

    if (parent.IsValid())
        world.AddComponentImmediate(entity, Components::Parent{parent});
    const Components::Transform transform =
        Components::Transform::FromTRS(position, Mathematics::Quaternion::Identity(), Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    Components::WorldTransform worldTransform{transform.Position, transform.Basis};
    Components::PhysicsBody physicsBody{};
    physicsBody.motionType = motionType;
    physicsBody.body = bodyHandle;
    physicsBody.initialized = true;
    world.AddComponentImmediate(entity, transform);
    world.AddComponentImmediate(entity, worldTransform);
    world.AddComponentImmediate(entity, physicsBody);
    return {entity, bodyHandle};
}

GameEngine::ECS::EntityHandle CreateParentPoseEntity(GameEngine::ECS::World& world,
                                                     const GameEngine::Mathematics::WorldPosition& position,
                                                     const GameEngine::Mathematics::Quaternion& rotation,
                                                     GameEngine::ECS::EntityHandle parent = {})
{
    using namespace GameEngine;
    const ECS::EntityHandle entity = world.CreateEntity();
    if (parent.IsValid())
        world.AddComponentImmediate(entity, Components::Parent{parent});
    const Components::Transform transform =
        Components::Transform::FromTRS(position, rotation, Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    Components::WorldTransform worldTransform{transform.Position, transform.Basis};
    worldTransform.Version = 1u;
    world.AddComponentImmediate(entity, transform);
    world.AddComponentImmediate(entity, worldTransform);
    return entity;
}

std::pair<GameEngine::ECS::EntityHandle, GameEngine::Physics::BodyHandle> CreateKinematicStepEntity(
    GameEngine::ECS::World& world,
    GameEngine::Physics::PhysicsWorld& physics,
    GameEngine::Physics::ShapeHandle shape,
    GameEngine::float64 startY,
    GameEngine::uint32 initialWorldVersion)
{
    using namespace GameEngine;
    const ECS::EntityHandle entity = world.CreateEntity();
    const Components::Transform transform = Components::Transform::FromTRS(
        Mathematics::WorldPosition(0.0, startY, 0.0), Mathematics::Quaternion::Identity(), Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    Components::WorldTransform worldTransform{};
    if (initialWorldVersion > 0u)
    {
        worldTransform.Position = transform.Position;
        worldTransform.Basis = transform.Basis;
        worldTransform.Version = initialWorldVersion;
    }
    Physics::BodySettings bodySettings{};
    bodySettings.motionType = Physics::MotionType::Kinematic;
    bodySettings.shape = shape;
    bodySettings.position = transform.Position;
    bodySettings.layer = Physics::Layers::Kinematic;
    bodySettings.userData = entity.Bits();
    Components::PhysicsBody physicsBody{};
    physicsBody.motionType = Physics::MotionType::Kinematic;
    physicsBody.body = physics.CreateBody(bodySettings);
    physicsBody.shape = shape;
    physicsBody.initialized = true;
    world.AddComponentImmediate(entity, transform);
    world.AddComponentImmediate(entity, worldTransform);
    world.AddComponentImmediate(entity, physicsBody);
    world.AddComponentImmediate(entity, Components::KinematicBody{});
    return {entity, physicsBody.body};
}

std::size_t FindSystemWave(const GameEngine::ECS::SystemManager& manager, const char* targetName)
{
    const auto& waves = manager.GetExecutionPlan().Waves;
    for (std::size_t waveIndex = 0u; waveIndex < waves.size(); ++waveIndex)
    {
        for (const std::size_t systemIndex : waves[waveIndex].SystemIndices)
        {
            const char* systemName = manager.GetSequentialSystemName(systemIndex);
            if (systemName != nullptr && std::strcmp(systemName, targetName) == 0)
                return waveIndex;
        }
    }
    return waves.size();
}
} // namespace

TEST(PhysicsWriteback, RestingDynamicBodyDoesNotStampTransformOrWorldTransformColumns)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    const auto [resting, restingHandle] =
        CreateDynamicWritebackEntity(world, physics, shape, Mathematics::WorldPosition(10.0, 2.0, -4.0));
    ASSERT_TRUE(restingHandle.IsValid());

    PhysicsECS::PhysicsWritebackSystem writeback;
    writeback.Update(world, 1.0f / 60.0f);
    const uint64 transformVersionAfterFirst =
        world.GetEntityColumnVersion(resting, ECS::GetComponentTypeId<ComponentTransform>());
    const uint64 worldVersionAfterFirst =
        world.GetEntityColumnVersion(resting, ECS::GetComponentTypeId<Components::WorldTransform>());

    world.NextGlobalSystemVersion();
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(world.GetEntityColumnVersion(resting, ECS::GetComponentTypeId<ComponentTransform>()),
              transformVersionAfterFirst);
    EXPECT_EQ(world.GetEntityColumnVersion(resting, ECS::GetComponentTypeId<Components::WorldTransform>()),
              worldVersionAfterFirst);
}

TEST(PhysicsWriteback, ParentedDynamicBodyInvertsPositionAndBasis)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    const ECS::EntityHandle parent = CreateParentPoseEntity(
        world, Mathematics::WorldPosition(10.0, 0.0, 0.0),
        Components::QuaternionFromEulerXYZDegrees(0.0f, 90.0f, 0.0f));
    const Mathematics::WorldPosition childWorldPos(15.0, 2.0, 0.0);
    const Mathematics::Quaternion childWorldRot = Components::QuaternionFromEulerXYZDegrees(0.0f, 0.0f, 30.0f);
    const auto [child, childHandle] =
        CreateDynamicWritebackEntity(world, physics, shape, childWorldPos, childWorldRot, parent);
    ASSERT_TRUE(childHandle.IsValid());

    PhysicsECS::PhysicsWritebackSystem writeback;
    writeback.Update(world, 1.0f / 60.0f);

    Components::WorldTransform recomposed{};
    Components::ComposeWorldPose(*world.GetComponent<Components::WorldTransform>(parent),
                                 *world.GetComponent<ComponentTransform>(child), recomposed);
    const auto* childWorldTransform = world.GetComponent<Components::WorldTransform>(child);
    EXPECT_NEAR(recomposed.Position.X, childWorldPos.X, 1e-4);
    EXPECT_NEAR(recomposed.Position.Y, childWorldPos.Y, 1e-4);
    EXPECT_NEAR(recomposed.Position.Z, childWorldPos.Z, 1e-4);
    ExpectBasisNear(recomposed.Basis, childWorldTransform->Basis, 1e-4f);
    const auto* childLocal = world.GetComponent<ComponentTransform>(child);
    EXPECT_GT(std::abs(childLocal->Position.X - childWorldPos.X) + std::abs(childLocal->Position.Z - childWorldPos.Z),
              1.0);
}

TEST(PhysicsWriteback, ExternalLocalBasisRescaleUpdatesParentedWorldTransformAndCache)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    const ECS::EntityHandle parent = CreateParentPoseEntity(
        world, Mathematics::WorldPosition(10.0, 0.0, 0.0),
        Components::QuaternionFromEulerXYZDegrees(0.0f, 90.0f, 0.0f));
    const auto [child, childHandle] = CreateDynamicWritebackEntity(
        world, physics, shape, Mathematics::WorldPosition(15.0, 2.0, 0.0),
        Components::QuaternionFromEulerXYZDegrees(0.0f, 0.0f, 30.0f), parent);
    ASSERT_TRUE(childHandle.IsValid());

    PhysicsECS::PhysicsWritebackSystem writeback;
    writeback.Update(world, 1.0f / 60.0f);

    world.NextGlobalSystemVersion();
    auto* editableLocal = world.GetComponentForWrite<ComponentTransform>(child);
    editableLocal->Basis =
        ComponentTransform::FromTRS(editableLocal->Position, editableLocal->GetRotation(), Mathematics::Vector3(3.0f, 3.0f, 3.0f))
            .Basis;
    writeback.Update(world, 1.0f / 60.0f);

    const glm::mat3& basis = world.GetComponent<Components::WorldTransform>(child)->Basis.GetGLM();
    EXPECT_NEAR(glm::length(basis[0]), 3.0f, 1e-3f);
    EXPECT_NEAR(glm::length(basis[1]), 3.0f, 1e-3f);
    EXPECT_NEAR(glm::length(basis[2]), 3.0f, 1e-3f);
    EXPECT_NEAR(world.GetComponent<Components::PhysicsBody>(child)->WritebackRecord.CachedWorldScale.x, 3.0f, 1e-3f);
}

TEST(PhysicsWriteback, MovingParentUpdatesChildLocalTransformWithoutStampingWorldTransform)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    const ECS::EntityHandle parent = CreateParentPoseEntity(
        world, Mathematics::WorldPosition(10.0, 0.0, 0.0),
        Components::QuaternionFromEulerXYZDegrees(0.0f, 90.0f, 0.0f));
    const Mathematics::WorldPosition childWorldPos(15.0, 2.0, 0.0);
    const auto [child, childHandle] = CreateDynamicWritebackEntity(
        world, physics, shape, childWorldPos, Components::QuaternionFromEulerXYZDegrees(0.0f, 0.0f, 30.0f), parent);
    ASSERT_TRUE(childHandle.IsValid());

    PhysicsECS::PhysicsWritebackSystem writeback;
    writeback.Update(world, 1.0f / 60.0f);

    const uint64 worldVersionBefore =
        world.GetEntityColumnVersion(child, ECS::GetComponentTypeId<Components::WorldTransform>());
    const uint64 localVersionBefore =
        world.GetEntityColumnVersion(child, ECS::GetComponentTypeId<ComponentTransform>());
    world.NextGlobalSystemVersion();
    PlaceEntityAt(world, parent, Mathematics::WorldPosition(12.0, 0.0, 3.0));
    writeback.Update(world, 1.0f / 60.0f);

    EXPECT_GT(world.GetEntityColumnVersion(child, ECS::GetComponentTypeId<ComponentTransform>()), localVersionBefore);
    EXPECT_EQ(world.GetEntityColumnVersion(child, ECS::GetComponentTypeId<Components::WorldTransform>()),
              worldVersionBefore);
    Components::WorldTransform recomposed{};
    Components::ComposeWorldPose(*world.GetComponent<Components::WorldTransform>(parent),
                                 *world.GetComponent<ComponentTransform>(child), recomposed);
    EXPECT_NEAR(recomposed.Position.X, childWorldPos.X, 1e-4);
    EXPECT_NEAR(recomposed.Position.Y, childWorldPos.Y, 1e-4);
    EXPECT_NEAR(recomposed.Position.Z, childWorldPos.Z, 1e-4);
    ExpectBasisNear(recomposed.Basis, world.GetComponent<Components::WorldTransform>(child)->Basis, 1e-4f);
}

TEST(PhysicsWriteback, RemovingParentRestoresWorldPoseInLocalTransform)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    const ECS::EntityHandle parent = CreateParentPoseEntity(
        world, Mathematics::WorldPosition(10.0, 0.0, 0.0),
        Components::QuaternionFromEulerXYZDegrees(0.0f, 90.0f, 0.0f));
    const Mathematics::WorldPosition childWorldPos(15.0, 2.0, 0.0);
    const auto [child, childHandle] = CreateDynamicWritebackEntity(
        world, physics, shape, childWorldPos, Components::QuaternionFromEulerXYZDegrees(0.0f, 0.0f, 30.0f), parent);
    ASSERT_TRUE(childHandle.IsValid());

    PhysicsECS::PhysicsWritebackSystem writeback;
    writeback.Update(world, 1.0f / 60.0f);
    world.RemoveComponentImmediate<Components::Parent>(child);
    writeback.Update(world, 1.0f / 60.0f);

    const auto* localTransform = world.GetComponent<ComponentTransform>(child);
    EXPECT_NEAR(localTransform->Position.X, childWorldPos.X, 1e-4);
    EXPECT_NEAR(localTransform->Position.Y, childWorldPos.Y, 1e-4);
    EXPECT_NEAR(localTransform->Position.Z, childWorldPos.Z, 1e-4);
    ExpectBasisNear(localTransform->Basis, world.GetComponent<Components::WorldTransform>(child)->Basis, 1e-4f);
}

TEST(PhysicsWriteback, DynamicGrandparentThroughNonPhysicsParentInvertsChildPose)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    const Mathematics::WorldPosition childPos(20.0, 4.0, -7.0);
    // Create child before grandparent to exercise Pass 2 resolution independent of iteration order.
    const auto [child, childHandle] = CreateDynamicWritebackEntity(world, physics, shape, childPos);
    const ECS::EntityHandle intermediate = CreateParentPoseEntity(
        world, Mathematics::WorldPosition(2.0, 0.0, 0.0), Mathematics::Quaternion::Identity());
    const auto [grandparent, grandparentHandle] = CreateDynamicWritebackEntity(
        world, physics, shape, Mathematics::WorldPosition(20.0, 1.0, 0.0),
        Components::QuaternionFromEulerXYZDegrees(0.0f, 90.0f, 0.0f));
    ASSERT_TRUE(childHandle.IsValid());
    ASSERT_TRUE(grandparentHandle.IsValid());
    world.GetComponentForWrite<Components::WorldTransform>(grandparent)->Position = Mathematics::WorldPosition(0.0, 0.0, 0.0);
    world.AddComponentImmediate(child, Components::Parent{intermediate});
    world.AddComponentImmediate(intermediate, Components::Parent{grandparent});

    PhysicsECS::PhysicsWritebackSystem writeback;
    writeback.Update(world, 1.0f / 60.0f);

    Components::WorldTransform expectedIntermediate{};
    Components::ComposeWorldPose(*world.GetComponent<Components::WorldTransform>(grandparent),
                                 *world.GetComponent<ComponentTransform>(intermediate), expectedIntermediate);
    Components::WorldTransform recomposed{};
    Components::ComposeWorldPose(expectedIntermediate, *world.GetComponent<ComponentTransform>(child), recomposed);
    EXPECT_NEAR(recomposed.Position.X, childPos.X, 1e-4);
    EXPECT_NEAR(recomposed.Position.Y, childPos.Y, 1e-4);
    EXPECT_NEAR(recomposed.Position.Z, childPos.Z, 1e-4);
    ExpectBasisNear(recomposed.Basis, world.GetComponent<Components::WorldTransform>(child)->Basis, 1e-4f);
}

TEST(PhysicsWriteback, KinematicGrandparentThroughNonPhysicsParentInvertsChildPose)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    const auto [kinematicRoot, kinematicHandle] = CreateKinematicStepEntity(world, physics, shape, 0.0, 2u);
    ASSERT_TRUE(kinematicHandle.IsValid());
    world.GetComponentForWrite<ComponentTransform>(kinematicRoot)->Position = Mathematics::WorldPosition(30.0, 0.0, 0.0);
    world.GetComponentForWrite<Components::WorldTransform>(kinematicRoot)->Position =
        Mathematics::WorldPosition(30.0, 0.0, 0.0);

    // Leave intermediate WorldTransform stale, as after kinematic step sync before TransformHierarchyLate.
    const ECS::EntityHandle intermediate = CreateParentPoseEntity(
        world, Mathematics::WorldPosition(2.0, 0.0, 0.0), Mathematics::Quaternion::Identity(), kinematicRoot);
    const auto [child, childHandle] = CreateDynamicWritebackEntity(
        world, physics, shape, Mathematics::WorldPosition(35.0, 1.0, 0.0),
        Mathematics::Quaternion::Identity(), intermediate);
    ASSERT_TRUE(childHandle.IsValid());

    PhysicsECS::PhysicsWritebackSystem writeback;
    writeback.Update(world, 1.0f / 60.0f);

    const auto* childLocal = world.GetComponent<ComponentTransform>(child);
    EXPECT_NEAR(childLocal->Position.X, 3.0, 1e-4);
    EXPECT_NEAR(childLocal->Position.Y, 1.0, 1e-4);
    EXPECT_NEAR(childLocal->Position.Z, 0.0, 1e-4);
}

TEST(PhysicsWriteback, DynamicBodyUnderMovingCharacterInvertsAgainstCurrentFramePose)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    PhysicsECS::RegisterPhysicsWorldHooks(world);

    Physics::CharacterSettings characterSettings{};
    characterSettings.position = Mathematics::WorldPosition(10.0, 0.0, 0.0);
    characterSettings.radius = 0.4f;
    characterSettings.height = 1.8f;
    const Physics::CharacterHandle characterHandle = physics.CreateCharacter(characterSettings);
    ASSERT_TRUE(characterHandle.IsValid());

    const ECS::EntityHandle hero = world.CreateEntity();
    const ComponentTransform heroTransform = ComponentTransform::FromTRS(
        characterSettings.position, Mathematics::Quaternion::Identity(), Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    Components::WorldTransform heroWorld{heroTransform.Position, heroTransform.Basis};
    heroWorld.Version = 1u;
    Components::CharacterController characterController{};
    characterController.character = characterHandle;
    characterController.initialized = true;
    world.AddComponentImmediate(hero, heroTransform);
    world.AddComponentImmediate(hero, heroWorld);
    world.AddComponentImmediate(hero, characterController);

    const ECS::EntityHandle intermediate = CreateParentPoseEntity(
        world, Mathematics::WorldPosition(1.0, 0.0, 0.0), Mathematics::Quaternion::Identity(), hero);
    const Mathematics::WorldPosition propWorldPos(18.0, 2.0, 0.0);
    const auto [prop, propHandle] = CreateDynamicWritebackEntity(
        world, physics, shape, propWorldPos, Mathematics::Quaternion::Identity(), intermediate);
    ASSERT_TRUE(propHandle.IsValid());

    ECS::SystemScheduleBuilder builder;
    Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    JobSystem::WorkStealingThreadPool threadPool(2);
    ECS::SystemManager manager(&threadPool);
    builder.BuildAndRegisterWithWaves(manager);

    const std::size_t charWave = FindSystemWave(manager, "CharacterControllerWriteback");
    const std::size_t bodyWave = FindSystemWave(manager, "PhysicsWriteback");
    ASSERT_LT(charWave, manager.GetExecutionPlan().Waves.size());
    EXPECT_LT(charWave, bodyWave);

    constexpr float32 kFrame = 1.0f / 60.0f;
    RunScheduledFrame(world, manager, kFrame);

    // Move the character backend pose directly before the next frame so CharacterControllerWriteback
    // writes X = 14.0 while intermediate still holds the prior frame's WorldTransform.
    physics.SetCharacterPosition(characterHandle, Mathematics::WorldPosition(14.0, 0.0, 0.0));
    RunScheduledFrame(world, manager, kFrame);

    const auto* propLocal = world.GetComponent<ComponentTransform>(prop);
    EXPECT_NEAR(world.GetComponent<Components::WorldTransform>(hero)->Position.X, 14.0, 1e-4);
    EXPECT_NEAR(propLocal->Position.X, 3.0, 1e-4);
    EXPECT_NEAR(propLocal->Position.Y, 2.0, 1e-4);
    EXPECT_NEAR(propLocal->Position.Z, 0.0, 1e-4);
}

TEST(PhysicsWriteback, SelfParentAndTwoNodeCycleFallBackToWorldPose)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    const auto [entity, bodyHandle] =
        CreateDynamicWritebackEntity(world, physics, shape, Mathematics::WorldPosition(10.0, 2.0, -4.0));
    ASSERT_TRUE(bodyHandle.IsValid());

    PhysicsECS::PhysicsWritebackSystem writeback;
    world.AddComponentImmediate(entity, Components::Parent{entity});
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_NEAR(world.GetComponent<ComponentTransform>(entity)->Position.X, 10.0, 1e-4);

    const ECS::EntityHandle cyclePeer = CreateParentPoseEntity(
        world, Mathematics::WorldPosition(4.0, 0.0, 0.0), Mathematics::Quaternion::Identity(), entity);
    world.GetComponentForWrite<Components::Parent>(entity)->Entity = cyclePeer;
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_NEAR(world.GetComponent<ComponentTransform>(entity)->Position.X, 10.0, 1e-4);
}

TEST(PhysicsWriteback, SharedParentCacheBreaksCycleForMemberWhileComposingSibling)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    for (bool siblingFirst : {false, true})
    {
        Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
        settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
        ScopedPhysicsWorldService service(settings);
        auto& physics = PhysicsECS::PhysicsWorldService::Get();
        const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
        ASSERT_TRUE(shape.IsValid());

        ECS::World world;
        ECS::EntityHandle sibling{};
        Physics::BodyHandle siblingHandle{};
        if (siblingFirst)
        {
            const auto created =
                CreateDynamicWritebackEntity(world, physics, shape, Mathematics::WorldPosition(20.0, 0.0, 0.0));
            sibling = created.first;
            siblingHandle = created.second;
            ASSERT_TRUE(siblingHandle.IsValid());
        }

        const auto [cycleMember, cycleMemberHandle] =
            CreateDynamicWritebackEntity(world, physics, shape, Mathematics::WorldPosition(10.0, 0.0, 0.0));
        ASSERT_TRUE(cycleMemberHandle.IsValid());
        world.GetComponentForWrite<Components::WorldTransform>(cycleMember)->Version = 1u;

        if (!siblingFirst)
        {
            const auto created =
                CreateDynamicWritebackEntity(world, physics, shape, Mathematics::WorldPosition(20.0, 0.0, 0.0));
            sibling = created.first;
            siblingHandle = created.second;
            ASSERT_TRUE(siblingHandle.IsValid());
        }

        const ECS::EntityHandle cyclePeer = CreateParentPoseEntity(
            world, Mathematics::WorldPosition(4.0, 0.0, 0.0), Mathematics::Quaternion::Identity(), cycleMember);
        world.AddComponentImmediate(cycleMember, Components::Parent{cyclePeer});
        world.AddComponentImmediate(sibling, Components::Parent{cyclePeer});

        PhysicsECS::PhysicsWritebackSystem writeback;
        writeback.Update(world, 1.0f / 60.0f);

        // Cycle member falls back to world pose; sibling still resolves cyclePeer under cycleMember (10 + 4 = 14).
        EXPECT_NEAR(world.GetComponent<ComponentTransform>(cycleMember)->Position.X, 10.0, 1e-4);
        EXPECT_NEAR(world.GetComponent<ComponentTransform>(sibling)->Position.X, 6.0, 1e-4);
    }
}

TEST(PhysicsWriteback, RestingHierarchyFastPathWakesOnParentEditDynamicAncestorMoveReparentAndReinit)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);

    // (a)-(d) Direct parent move, dynamic grandparent move, reparenting, and de-init/re-init.
    {
        ScopedPhysicsWorldService service(settings);
        auto& physics = PhysicsECS::PhysicsWorldService::Get();
        const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
        ASSERT_TRUE(shape.IsValid());

        ECS::World world;
        const ECS::EntityHandle staticParent = CreateParentPoseEntity(
            world, Mathematics::WorldPosition(10.0, 0.0, 0.0), Mathematics::Quaternion::Identity());
        const ECS::EntityHandle otherParent = CreateParentPoseEntity(
            world, Mathematics::WorldPosition(50.0, 0.0, 0.0), Mathematics::Quaternion::Identity());
        const auto [childUnderStatic, staticChildHandle] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(15.0, 0.0, 0.0),
            Mathematics::Quaternion::Identity(), staticParent);
        ASSERT_TRUE(staticChildHandle.IsValid());

        const auto [dynamicGrandparent, grandparentHandle] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(100.0, 0.0, 0.0));
        ASSERT_TRUE(grandparentHandle.IsValid());
        world.GetComponentForWrite<Components::WorldTransform>(dynamicGrandparent)->Version = 1u;
        const ECS::EntityHandle intermediate = CreateParentPoseEntity(
            world, Mathematics::WorldPosition(3.0, 0.0, 0.0), Mathematics::Quaternion::Identity(), dynamicGrandparent);
        const auto [childUnderDynamic, dynamicChildHandle] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(108.0, 0.0, 0.0),
            Mathematics::Quaternion::Identity(), intermediate);
        ASSERT_TRUE(dynamicChildHandle.IsValid());

        PhysicsECS::PhysicsWritebackSystem writeback;
        for (int frame = 0; frame < 4; ++frame)
        {
            world.NextGlobalSystemVersion();
            writeback.Update(world, 1.0f / 60.0f);
        }
        EXPECT_NEAR(world.GetComponent<ComponentTransform>(childUnderStatic)->Position.X, 5.0, 1e-4);
        EXPECT_NEAR(world.GetComponent<ComponentTransform>(childUnderDynamic)->Position.X, 5.0, 1e-4);

        // (a) A move of staticParent wakes resting childUnderStatic.
        world.NextGlobalSystemVersion();
        PlaceEntityAt(world, staticParent, Mathematics::WorldPosition(12.0, 0.0, 0.0));
        writeback.Update(world, 1.0f / 60.0f);
        EXPECT_NEAR(world.GetComponent<ComponentTransform>(childUnderStatic)->Position.X, 3.0, 1e-4);

        // Warm resting fast path again, then (b) move dynamicGrandparent in physics only (no ECS write).
        for (int frame = 0; frame < 3; ++frame)
        {
            world.NextGlobalSystemVersion();
            writeback.Update(world, 1.0f / 60.0f);
        }
        const ECS::ComponentTypeId transformTypeId = ECS::GetComponentTypeId<ComponentTransform>();
        const uint64 versionBeforeRest = world.GetEntityColumnVersion(childUnderStatic, transformTypeId);
        world.NextGlobalSystemVersion();
        writeback.Update(world, 1.0f / 60.0f);
        EXPECT_EQ(world.GetEntityColumnVersion(childUnderStatic, transformTypeId), versionBeforeRest);

        Physics::Transform movedGrandparent{};
        movedGrandparent.position = Mathematics::WorldPosition(104.0, 0.0, 0.0);
        physics.SetBodyTransform(grandparentHandle, movedGrandparent);
        world.NextGlobalSystemVersion();
        writeback.Update(world, 1.0f / 60.0f);
        EXPECT_NEAR(world.GetComponent<ComponentTransform>(childUnderDynamic)->Position.X, 1.0, 1e-4);

        // Warm resting fast path again, then (c) reparent childUnderStatic in place.
        for (int frame = 0; frame < 3; ++frame)
        {
            world.NextGlobalSystemVersion();
            writeback.Update(world, 1.0f / 60.0f);
        }
        world.NextGlobalSystemVersion();
        world.GetComponentForWrite<Components::Parent>(childUnderStatic)->Entity = otherParent;
        writeback.Update(world, 1.0f / 60.0f);
        EXPECT_NEAR(world.GetComponent<ComponentTransform>(childUnderStatic)->Position.X, -35.0, 1e-4);

        // (d) De-initializing childUnderStatic while otherParent moves invalidates its cached record.
        world.NextGlobalSystemVersion();
        world.GetComponentForWrite<Components::PhysicsBody>(childUnderStatic)->initialized = false;
        PlaceEntityAt(world, otherParent, Mathematics::WorldPosition(40.0, 0.0, 0.0));
        writeback.Update(world, 1.0f / 60.0f);

        world.NextGlobalSystemVersion();
        world.GetComponentForWrite<Components::PhysicsBody>(childUnderStatic)->initialized = true;
        writeback.Update(world, 1.0f / 60.0f);
        EXPECT_NEAR(world.GetComponent<ComponentTransform>(childUnderStatic)->Position.X, -25.0, 1e-4);
    }

    // (e) Intra-Pass-2 WorldTransform update invalidates sibling parent cache and settles prior sibling on next frame.
    {
        ScopedPhysicsWorldService service(settings);
        auto& physics = PhysicsECS::PhysicsWorldService::Get();
        const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
        ASSERT_TRUE(shape.IsValid());
        ECS::World chainWorld;
        const auto [firstChild, firstChildHandle] = CreateDynamicWritebackEntity(
            chainWorld, physics, shape, Mathematics::WorldPosition(10.0, 0.0, 0.0));
        const auto [midParent, midParentHandle] = CreateDynamicWritebackEntity(
            chainWorld, physics, shape, Mathematics::WorldPosition(2.0, 0.0, 0.0));
        const auto [secondChild, secondChildHandle] = CreateDynamicWritebackEntity(
            chainWorld, physics, shape, Mathematics::WorldPosition(10.0, 0.0, 0.0));
        const auto [rootBody, rootBodyHandle] = CreateDynamicWritebackEntity(
            chainWorld, physics, shape, Mathematics::WorldPosition(0.0, 0.0, 0.0));
        ASSERT_TRUE(firstChildHandle.IsValid() && midParentHandle.IsValid() && secondChildHandle.IsValid() &&
                    rootBodyHandle.IsValid());
        chainWorld.GetComponentForWrite<Components::WorldTransform>(rootBody)->Version = 1u;
        chainWorld.GetComponentForWrite<Components::WorldTransform>(midParent)->Version = 1u;
        // Attach all four to Parent in row order [firstChild, midParent, secondChild, rootBody] inside one
        // archetype chunk so Pass 1 visits midParent before rootBody updates its WorldTransform scale.
        const ECS::EntityHandle anchorParent = CreateParentPoseEntity(
            chainWorld, Mathematics::WorldPosition(0.0, 0.0, 0.0), Mathematics::Quaternion::Identity());
        chainWorld.AddComponentImmediate(firstChild, Components::Parent{midParent});
        chainWorld.AddComponentImmediate(midParent, Components::Parent{rootBody});
        chainWorld.AddComponentImmediate(secondChild, Components::Parent{midParent});
        chainWorld.AddComponentImmediate(rootBody, Components::Parent{anchorParent});

        PhysicsECS::PhysicsWritebackSystem chainWriteback;
        chainWriteback.Update(chainWorld, 1.0f / 60.0f);

        // Rescale rootBody (2x) and midParent (3x) externally so Pass 1 updates midParent against stale
        // rootBody scale (3x), then Pass 2 updates midParent's WorldTransform scale to 6x after firstChild.
        chainWorld.NextGlobalSystemVersion();
        chainWorld.GetComponentForWrite<ComponentTransform>(rootBody)->Basis =
            ComponentTransform::FromTRS(Mathematics::WorldPosition(0.0, 0.0, 0.0),
                                        Mathematics::Quaternion::Identity(),
                                        Mathematics::Vector3(2.0f, 2.0f, 2.0f))
                .Basis;
        chainWorld.GetComponentForWrite<ComponentTransform>(midParent)->Basis =
            ComponentTransform::FromTRS(Mathematics::WorldPosition(2.0, 0.0, 0.0),
                                        Mathematics::Quaternion::Identity(),
                                        Mathematics::Vector3(3.0f, 3.0f, 3.0f))
                .Basis;
        chainWriteback.Update(chainWorld, 1.0f / 60.0f);

        // secondChild (visited after midParent in Pass 2) sees midParent's cleared-cache 6x scale: (10 - 2) / 6.
        EXPECT_NEAR(chainWorld.GetComponent<ComponentTransform>(secondChild)->Position.X, 8.0 / 6.0, 1e-3);

        // Next quiet frame settles firstChild because chains with a physics ancestor always walk Pass 2.
        chainWorld.NextGlobalSystemVersion();
        chainWriteback.Update(chainWorld, 1.0f / 60.0f);
        EXPECT_NEAR(chainWorld.GetComponent<ComponentTransform>(firstChild)->Position.X, 8.0 / 6.0, 1e-3);
    }

    // (f) 3-node cycle where ancestor initializes later still wakes resting cycle member (HasParent was false).
    {
        ScopedPhysicsWorldService service(settings);
        auto& physics = PhysicsECS::PhysicsWorldService::Get();
        const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
        ASSERT_TRUE(shape.IsValid());
        ECS::World cycleWorld;
        const auto [cycleChild, cycleChildHandle] = CreateDynamicWritebackEntity(
            cycleWorld, physics, shape, Mathematics::WorldPosition(20.0, 0.0, 0.0));
        const auto [cycleGrandparent, cycleGrandparentHandle] = CreateDynamicWritebackEntity(
            cycleWorld, physics, shape, Mathematics::WorldPosition(10.0, 0.0, 0.0));
        ASSERT_TRUE(cycleChildHandle.IsValid() && cycleGrandparentHandle.IsValid());
        cycleWorld.GetComponentForWrite<Components::WorldTransform>(cycleGrandparent)->Version = 1u;
        cycleWorld.GetComponentForWrite<Components::PhysicsBody>(cycleGrandparent)->initialized = false;
        const ECS::EntityHandle cycleMid = CreateParentPoseEntity(
            cycleWorld, Mathematics::WorldPosition(4.0, 0.0, 0.0), Mathematics::Quaternion::Identity(),
            cycleGrandparent);
        cycleWorld.AddComponentImmediate(cycleGrandparent, Components::Parent{cycleChild});
        cycleWorld.AddComponentImmediate(cycleChild, Components::Parent{cycleMid});

        PhysicsECS::PhysicsWritebackSystem cycleWriteback;
        for (int frame = 0; frame < 3; ++frame)
        {
            cycleWorld.NextGlobalSystemVersion();
            cycleWriteback.Update(cycleWorld, 1.0f / 60.0f);
        }
        EXPECT_NEAR(cycleWorld.GetComponent<ComponentTransform>(cycleChild)->Position.X, 20.0, 1e-4);

        cycleWorld.NextGlobalSystemVersion();
        cycleWorld.GetComponentForWrite<Components::PhysicsBody>(cycleGrandparent)->initialized = true;
        cycleWriteback.Update(cycleWorld, 1.0f / 60.0f);
        EXPECT_NEAR(cycleWorld.GetComponent<ComponentTransform>(cycleChild)->Position.X, 6.0, 1e-4);
    }

    // (g) Local Transform edit on a non-physics intermediate under a resting dynamic anchor (no WorldTransform write).
    {
        ScopedPhysicsWorldService service(settings);
        auto& physics = PhysicsECS::PhysicsWorldService::Get();
        const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
        ASSERT_TRUE(shape.IsValid());
        ECS::World intermediateWorld;
        const auto [anchorBody, anchorHandle] = CreateDynamicWritebackEntity(
            intermediateWorld, physics, shape, Mathematics::WorldPosition(30.0, 0.0, 0.0));
        ASSERT_TRUE(anchorHandle.IsValid());
        intermediateWorld.GetComponentForWrite<Components::WorldTransform>(anchorBody)->Version = 1u;
        const ECS::EntityHandle intermediateNode = CreateParentPoseEntity(
            intermediateWorld, Mathematics::WorldPosition(2.0, 0.0, 0.0), Mathematics::Quaternion::Identity(),
            anchorBody);
        const auto [leafChild, leafHandle] = CreateDynamicWritebackEntity(
            intermediateWorld, physics, shape, Mathematics::WorldPosition(40.0, 0.0, 0.0),
            Mathematics::Quaternion::Identity(), intermediateNode);
        ASSERT_TRUE(leafHandle.IsValid());

        PhysicsECS::PhysicsWritebackSystem intermediateWriteback;
        for (int frame = 0; frame < 3; ++frame)
        {
            intermediateWorld.NextGlobalSystemVersion();
            intermediateWriteback.Update(intermediateWorld, 1.0f / 60.0f);
        }
        EXPECT_NEAR(intermediateWorld.GetComponent<ComponentTransform>(leafChild)->Position.X, 8.0, 1e-4);

        // Edit only intermediateNode's local Transform (leaving its WorldTransform stale).
        intermediateWorld.NextGlobalSystemVersion();
        intermediateWorld.GetComponentForWrite<ComponentTransform>(intermediateNode)->Position =
            Mathematics::WorldPosition(5.0, 0.0, 0.0);
        intermediateWriteback.Update(intermediateWorld, 1.0f / 60.0f);
        EXPECT_NEAR(intermediateWorld.GetComponent<ComponentTransform>(leafChild)->Position.X, 5.0, 1e-4);
    }

    // (h) Unrelated moving non-physics entity keeps resting non-physics parented child clean while
    // still waking on a move of the parent or reparenting the parent onto a dynamic ancestor.
    {
        ScopedPhysicsWorldService service(settings);
        auto& physics = PhysicsECS::PhysicsWorldService::Get();
        const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
        ASSERT_TRUE(shape.IsValid());
        ECS::World mixedWorld;
        const ECS::EntityHandle mover = CreateParentPoseEntity(
            mixedWorld, Mathematics::WorldPosition(0.0, 10.0, 0.0), Mathematics::Quaternion::Identity());
        const ECS::EntityHandle staticRoot = CreateParentPoseEntity(
            mixedWorld, Mathematics::WorldPosition(0.0, 0.0, 0.0), Mathematics::Quaternion::Identity());
        const ECS::EntityHandle parentNode = CreateParentPoseEntity(
            mixedWorld, Mathematics::WorldPosition(10.0, 0.0, 0.0), Mathematics::Quaternion::Identity(), staticRoot);
        const auto [restingChild, restingHandle] = CreateDynamicWritebackEntity(
            mixedWorld, physics, shape, Mathematics::WorldPosition(15.0, 0.0, 0.0),
            Mathematics::Quaternion::Identity(), parentNode);
        const auto [dynAncestor, dynAncestorHandle] = CreateDynamicWritebackEntity(
            mixedWorld, physics, shape, Mathematics::WorldPosition(50.0, 0.0, 0.0));
        ASSERT_TRUE(restingHandle.IsValid() && dynAncestorHandle.IsValid());
        mixedWorld.GetComponentForWrite<Components::WorldTransform>(dynAncestor)->Version = 1u;

        PhysicsECS::PhysicsWritebackSystem mixedWriteback;
        mixedWorld.NextGlobalSystemVersion();
        mixedWriteback.Update(mixedWorld, 1.0f / 60.0f);

        const ECS::ComponentTypeId mixedTransformType = ECS::GetComponentTypeId<ComponentTransform>();
        const ECS::ComponentTypeId mixedWorldTransformType = ECS::GetComponentTypeId<Components::WorldTransform>();
        const uint64 childTransformVersionBefore =
            mixedWorld.GetEntityColumnVersion(restingChild, mixedTransformType);
        const uint64 childWorldVersionBefore =
            mixedWorld.GetEntityColumnVersion(restingChild, mixedWorldTransformType);

        for (int frame = 0; frame < 3; ++frame)
        {
            mixedWorld.NextGlobalSystemVersion();
            mixedWorld.GetComponentForWrite<ComponentTransform>(mover)->Position.X += 1.0;
            mixedWorld.GetComponentForWrite<Components::WorldTransform>(mover)->Position.X += 1.0;
            mixedWriteback.Update(mixedWorld, 1.0f / 60.0f);
        }
        EXPECT_NEAR(mixedWorld.GetComponent<ComponentTransform>(restingChild)->Position.X, 5.0, 1e-4);
        EXPECT_EQ(mixedWorld.GetEntityColumnVersion(restingChild, mixedTransformType), childTransformVersionBefore);
        EXPECT_EQ(mixedWorld.GetEntityColumnVersion(restingChild, mixedWorldTransformType), childWorldVersionBefore);

        // Moving parentNode while mover still moves wakes restingChild immediately.
        mixedWorld.NextGlobalSystemVersion();
        mixedWorld.GetComponentForWrite<ComponentTransform>(mover)->Position.X += 1.0;
        mixedWorld.GetComponentForWrite<Components::WorldTransform>(mover)->Position.X += 1.0;
        PlaceEntityAt(mixedWorld, parentNode, Mathematics::WorldPosition(12.0, 0.0, 0.0));
        mixedWriteback.Update(mixedWorld, 1.0f / 60.0f);
        EXPECT_NEAR(mixedWorld.GetComponent<ComponentTransform>(restingChild)->Position.X, 3.0, 1e-4);

        // Reparent parentNode in place (no structural change) onto dynAncestor; Parent column change invalidates cache.
        mixedWorld.NextGlobalSystemVersion();
        mixedWorld.GetComponentForWrite<Components::Parent>(parentNode)->Entity = dynAncestor;
        Physics::Transform movedAncestor{};
        movedAncestor.position = Mathematics::WorldPosition(60.0, 0.0, 0.0);
        physics.SetBodyTransform(dynAncestorHandle, movedAncestor);
        mixedWriteback.Update(mixedWorld, 1.0f / 60.0f);
        // Composed parentNode pose = 60 + 12 = 72 -> restingChild local X = 15 - 72 = -57.
        EXPECT_NEAR(mixedWorld.GetComponent<ComponentTransform>(restingChild)->Position.X, -57.0, 1e-4);
    }

    // (i) Unrelated entity spawn/destroy preserves resting skip, while an archetype move of a cached
    // root parent (no Parent column write) or adding a PhysicsBody to a higher ancestor invalidates it.
    {
        struct TestRootParentTag
        {
            uint32 Marker = 1u;
        };

        // Keep rootParent alone in its archetype so moving it leaves the old slot's bytes untouched
        // (no swap-remove overwrite masking a stale cached pointer).
        {
            ScopedPhysicsWorldService service(settings);
            auto& physics = PhysicsECS::PhysicsWorldService::Get();
            const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
            ASSERT_TRUE(shape.IsValid());
            ECS::World rootMoveWorld;
            const ECS::EntityHandle rootParent = CreateParentPoseEntity(
                rootMoveWorld, Mathematics::WorldPosition(10.0, 0.0, 0.0), Mathematics::Quaternion::Identity());
            const auto [childUnderRoot, childUnderRootHandle] = CreateDynamicWritebackEntity(
                rootMoveWorld, physics, shape, Mathematics::WorldPosition(25.0, 0.0, 0.0),
                Mathematics::Quaternion::Identity(), rootParent);
            ASSERT_TRUE(childUnderRootHandle.IsValid());

            PhysicsECS::PhysicsWritebackSystem rootMoveWriteback;
            for (int frame = 0; frame < 2; ++frame)
            {
                rootMoveWorld.NextGlobalSystemVersion();
                rootMoveWriteback.Update(rootMoveWorld, 1.0f / 60.0f);
            }
            EXPECT_NEAR(rootMoveWorld.GetComponent<ComponentTransform>(childUnderRoot)->Position.X, 15.0, 1e-4);

            const ECS::ComponentTypeId transformTypeId = ECS::GetComponentTypeId<ComponentTransform>();
            const ECS::ComponentTypeId worldTransformTypeId = ECS::GetComponentTypeId<Components::WorldTransform>();
            const uint64 rootChildTransformVersionBefore =
                rootMoveWorld.GetEntityColumnVersion(childUnderRoot, transformTypeId);
            const uint64 rootChildWorldVersionBefore =
                rootMoveWorld.GetEntityColumnVersion(childUnderRoot, worldTransformTypeId);

            for (int frame = 0; frame < 3; ++frame)
            {
                rootMoveWorld.NextGlobalSystemVersion();
                const ECS::EntityHandle transient = rootMoveWorld.CreateEntity();
                rootMoveWorld.AddComponentImmediate(transient, ComponentTransform{});
                rootMoveWorld.AddComponentImmediate(transient, Components::WorldTransform{});
                rootMoveWorld.DestroyEntityImmediate(transient);
                rootMoveWriteback.Update(rootMoveWorld, 1.0f / 60.0f);
            }
            EXPECT_EQ(rootMoveWorld.GetEntityColumnVersion(childUnderRoot, transformTypeId),
                      rootChildTransformVersionBefore);
            EXPECT_EQ(rootMoveWorld.GetEntityColumnVersion(childUnderRoot, worldTransformTypeId),
                      rootChildWorldVersionBefore);

            // Move rootParent (which has no Parent component) to another archetype via a tag component, then
            // move it; childUnderRoot must invert against the new archetype row this frame.
            rootMoveWorld.NextGlobalSystemVersion();
            rootMoveWorld.AddComponentImmediate(rootParent, TestRootParentTag{});
            rootMoveWorld.FreeSpareChunks();
            PlaceEntityAt(rootMoveWorld, rootParent, Mathematics::WorldPosition(14.0, 0.0, 0.0));
            rootMoveWriteback.Update(rootMoveWorld, 1.0f / 60.0f);
            EXPECT_NEAR(rootMoveWorld.GetComponent<ComponentTransform>(childUnderRoot)->Position.X, 11.0, 1e-4);
        }

        // Separate world: attach a dynamic PhysicsBody to a higher ancestor (without touching mid or any
        // Parent column); childTwoLevel must rebuild its chain and compose through the new physics anchor.
        {
            ScopedPhysicsWorldService service(settings);
            auto& physics = PhysicsECS::PhysicsWorldService::Get();
            const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
            ASSERT_TRUE(shape.IsValid());
            ECS::World ancestorBodyWorld;
            const ECS::EntityHandle twoLevelRoot = CreateParentPoseEntity(
                ancestorBodyWorld, Mathematics::WorldPosition(0.0, 0.0, 0.0), Mathematics::Quaternion::Identity());
            const ECS::EntityHandle twoLevelMid = CreateParentPoseEntity(
                ancestorBodyWorld, Mathematics::WorldPosition(4.0, 0.0, 0.0), Mathematics::Quaternion::Identity(),
                twoLevelRoot);
            const auto [childTwoLevel, childTwoLevelHandle] = CreateDynamicWritebackEntity(
                ancestorBodyWorld, physics, shape, Mathematics::WorldPosition(30.0, 0.0, 0.0),
                Mathematics::Quaternion::Identity(), twoLevelMid);
            ASSERT_TRUE(childTwoLevelHandle.IsValid());

            PhysicsECS::PhysicsWritebackSystem ancestorBodyWriteback;
            for (int frame = 0; frame < 2; ++frame)
            {
                ancestorBodyWorld.NextGlobalSystemVersion();
                ancestorBodyWriteback.Update(ancestorBodyWorld, 1.0f / 60.0f);
            }
            EXPECT_NEAR(ancestorBodyWorld.GetComponent<ComponentTransform>(childTwoLevel)->Position.X, 26.0, 1e-4);

            ancestorBodyWorld.NextGlobalSystemVersion();
            Physics::BodySettings rootBodySettings{};
            rootBodySettings.motionType = Physics::MotionType::Dynamic;
            rootBodySettings.shape = shape;
            rootBodySettings.position = Mathematics::WorldPosition(10.0, 0.0, 0.0);
            rootBodySettings.layer = Physics::Layers::Dynamic;
            rootBodySettings.userData = twoLevelRoot.Bits();
            Components::PhysicsBody rootPhysicsBody{};
            rootPhysicsBody.motionType = Physics::MotionType::Dynamic;
            rootPhysicsBody.body = physics.CreateBody(rootBodySettings);
            rootPhysicsBody.shape = shape;
            rootPhysicsBody.initialized = true;
            ASSERT_TRUE(rootPhysicsBody.body.IsValid());
            ancestorBodyWorld.AddComponentImmediate(twoLevelRoot, rootPhysicsBody);
            ancestorBodyWriteback.Update(ancestorBodyWorld, 1.0f / 60.0f);
            // Composed twoLevelMid = 10 + 4 = 14 -> childTwoLevel local X = 30 - 14 = 16.
            EXPECT_NEAR(ancestorBodyWorld.GetComponent<ComponentTransform>(childTwoLevel)->Position.X, 16.0, 1e-4);
        }

        // Separate world: late-initialized body promoted on a non-rebuilding frame (while another body
        // already keeps the ancestor cache non-empty) must still record its parent in the ancestor cache.
        {
            ScopedPhysicsWorldService service(settings);
            auto& physics = PhysicsECS::PhysicsWorldService::Get();
            const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
            ASSERT_TRUE(shape.IsValid());
            struct TestSiblingParentTag
            {
                uint32 Marker = 2u;
            };
            ECS::World lateInitWorld;
            const ECS::EntityHandle parent0 = CreateParentPoseEntity(
                lateInitWorld, Mathematics::WorldPosition(0.0, 0.0, 0.0), Mathematics::Quaternion::Identity());
            lateInitWorld.AddComponentImmediate(parent0, TestSiblingParentTag{});
            const auto [child0, child0Handle] = CreateDynamicWritebackEntity(
                lateInitWorld, physics, shape, Mathematics::WorldPosition(5.0, 0.0, 0.0),
                Mathematics::Quaternion::Identity(), parent0);

            const ECS::EntityHandle parent1 = CreateParentPoseEntity(
                lateInitWorld, Mathematics::WorldPosition(10.0, 0.0, 0.0), Mathematics::Quaternion::Identity());
            const auto [child1, child1Handle] = CreateDynamicWritebackEntity(
                lateInitWorld, physics, shape, Mathematics::WorldPosition(25.0, 0.0, 0.0),
                Mathematics::Quaternion::Identity(), parent1);
            ASSERT_TRUE(child0Handle.IsValid() && child1Handle.IsValid());
            lateInitWorld.GetComponentForWrite<Components::PhysicsBody>(child1)->initialized = false;

            PhysicsECS::PhysicsWritebackSystem lateInitWriteback;
            // Frame 1 (rebuilding): child0 caches parent0; child1 is uninitialized (AlwaysWalk, parent1 unseen).
            lateInitWorld.NextGlobalSystemVersion();
            lateInitWriteback.Update(lateInitWorld, 1.0f / 60.0f);

            // Frame 2 (non-rebuilding): child1 finishes initializing and promotes slot 1 in Pass 2.
            lateInitWorld.NextGlobalSystemVersion();
            lateInitWorld.GetComponentForWrite<Components::PhysicsBody>(child1)->initialized = true;
            lateInitWriteback.Update(lateInitWorld, 1.0f / 60.0f);
            EXPECT_NEAR(lateInitWorld.GetComponent<ComponentTransform>(child1)->Position.X, 15.0, 1e-4);

            // Frame 3: move parent1 to a new archetype and free its old chunk, then move parent1.
            lateInitWorld.NextGlobalSystemVersion();
            lateInitWorld.AddComponentImmediate(parent1, TestRootParentTag{});
            lateInitWorld.FreeSpareChunks();
            PlaceEntityAt(lateInitWorld, parent1, Mathematics::WorldPosition(14.0, 0.0, 0.0));
            lateInitWriteback.Update(lateInitWorld, 1.0f / 60.0f);
            EXPECT_NEAR(lateInitWorld.GetComponent<ComponentTransform>(child1)->Position.X, 11.0, 1e-4);
        }
    }
}

TEST(PhysicsWriteback, NearSingularParentFallsBackToOffsetWithFiniteBasis)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    const ECS::EntityHandle singularParent = world.CreateEntity();
    Components::WorldTransform singularWorld{};
    singularWorld.Position = Mathematics::WorldPosition(1.0, 2.0, 3.0);
    singularWorld.Basis = Mathematics::Matrix3x3(glm::mat3(glm::vec3(1.0f, 0.0f, 0.0f),
                                                           glm::vec3(1.0f, 1.0e-7f, 0.0f),
                                                           glm::vec3(0.0f, 0.0f, 1.0f)));
    world.AddComponentImmediate(singularParent, singularWorld);

    const Mathematics::WorldPosition childWorldPos(15.0, 2.0, 0.0);
    const auto [child, childHandle] = CreateDynamicWritebackEntity(
        world, physics, shape, childWorldPos, Mathematics::Quaternion::Identity(), singularParent);
    ASSERT_TRUE(childHandle.IsValid());

    PhysicsECS::PhysicsWritebackSystem writeback;
    writeback.Update(world, 1.0f / 60.0f);

    const ComponentTransform* childLocal = world.GetComponent<ComponentTransform>(child);
    EXPECT_NEAR(childLocal->Position.X, childWorldPos.X - singularWorld.Position.X, 1e-4);
    EXPECT_NEAR(childLocal->Position.Y, childWorldPos.Y - singularWorld.Position.Y, 1e-4);
    EXPECT_NEAR(childLocal->Position.Z, childWorldPos.Z - singularWorld.Position.Z, 1e-4);
    for (int column = 0; column < 3; ++column)
    {
        for (int row = 0; row < 3; ++row)
            EXPECT_TRUE(std::isfinite(childLocal->Basis.GetGLM()[column][row]));
    }
}

TEST(PhysicsWriteback, ParentedCharacterControllerInvertsPoseAndSkipsStampingAtRest)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();

    ECS::World world;
    const ECS::EntityHandle parent = CreateParentPoseEntity(
        world, Mathematics::WorldPosition(12.0, 0.0, 3.0),
        Components::QuaternionFromEulerXYZDegrees(0.0f, 90.0f, 0.0f));

    Physics::CharacterSettings characterSettings{};
    characterSettings.position = Mathematics::WorldPosition(16.0, 2.0, 3.0);
    characterSettings.radius = 0.4f;
    characterSettings.height = 1.8f;
    const Physics::CharacterHandle characterHandle = physics.CreateCharacter(characterSettings);
    ASSERT_TRUE(characterHandle.IsValid());

    const ECS::EntityHandle hero = world.CreateEntity();
    const ComponentTransform heroTransform = ComponentTransform::FromTRS(
        characterSettings.position, Mathematics::Quaternion::Identity(), Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    Components::WorldTransform heroWorld{heroTransform.Position, heroTransform.Basis};
    Components::CharacterController characterController{};
    characterController.character = characterHandle;
    characterController.initialized = true;
    world.AddComponentImmediate(hero, Components::Parent{parent});
    world.AddComponentImmediate(hero, heroTransform);
    world.AddComponentImmediate(hero, heroWorld);
    world.AddComponentImmediate(hero, characterController);

    PhysicsECS::CharacterControllerWritebackSystem characterWriteback;
    characterWriteback.Update(world, 1.0f / 60.0f);

    Components::WorldTransform recomposed{};
    Components::ComposeWorldPose(*world.GetComponent<Components::WorldTransform>(parent),
                                 *world.GetComponent<ComponentTransform>(hero), recomposed);
    EXPECT_NEAR(recomposed.Position.X, characterSettings.position.X, 1e-4);
    EXPECT_NEAR(recomposed.Position.Y, characterSettings.position.Y, 1e-4);
    EXPECT_NEAR(recomposed.Position.Z, characterSettings.position.Z, 1e-4);
    ExpectBasisNear(recomposed.Basis, world.GetComponent<Components::WorldTransform>(hero)->Basis, 1e-4f);

    const uint64 transformVersion = world.GetEntityColumnVersion(hero, ECS::GetComponentTypeId<ComponentTransform>());
    const uint64 worldVersion =
        world.GetEntityColumnVersion(hero, ECS::GetComponentTypeId<Components::WorldTransform>());
    const uint64 controllerVersion =
        world.GetEntityColumnVersion(hero, ECS::GetComponentTypeId<Components::CharacterController>());
    world.NextGlobalSystemVersion();
    characterWriteback.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(world.GetEntityColumnVersion(hero, ECS::GetComponentTypeId<ComponentTransform>()), transformVersion);
    EXPECT_EQ(world.GetEntityColumnVersion(hero, ECS::GetComponentTypeId<Components::WorldTransform>()), worldVersion);
    EXPECT_EQ(world.GetEntityColumnVersion(hero, ECS::GetComponentTypeId<Components::CharacterController>()),
              controllerVersion);
}

TEST(PhysicsWriteback, ClearRuntimeStateResetsWritebackScaleCache)
{
    using namespace GameEngine;

    Components::PhysicsBody physicsBody{};
    physicsBody.WritebackRecord.Valid = true;
    physicsBody.WritebackRecord.HasCachedWorldScale = true;
    physicsBody.WritebackRecord.HasParent = true;
    physicsBody.WritebackRecord.CachedWorldScale = Mathematics::Vector3(3.0f, 3.0f, 3.0f);
    Scene::TakeRuntimeState(physicsBody, Components::PhysicsBody{});
    EXPECT_FALSE(physicsBody.WritebackRecord.Valid);
    EXPECT_FALSE(physicsBody.WritebackRecord.HasCachedWorldScale);
    EXPECT_FALSE(physicsBody.WritebackRecord.HasParent);

    Components::CharacterController characterController{};
    characterController.WritebackRecord.Valid = true;
    characterController.WritebackRecord.HasCachedWorldScale = true;
    characterController.WritebackRecord.HasParent = true;
    characterController.WritebackRecord.CachedWorldScale = Mathematics::Vector3(2.0f, 2.0f, 2.0f);
    Components::ClearCharacterControllerRuntimeState(characterController);
    EXPECT_FALSE(characterController.WritebackRecord.Valid);
    EXPECT_FALSE(characterController.WritebackRecord.HasCachedWorldScale);
    EXPECT_FALSE(characterController.WritebackRecord.HasParent);
}

TEST(PhysicsWriteback, ThreeLevelNonUniformScaleParentRotationPreservesChildWorldScale)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physics = PhysicsECS::PhysicsWorldService::Get();

    ECS::World world;
    const ECS::EntityHandle grandparent = world.CreateEntity();
    world.AddComponentImmediate(grandparent, Components::Transform::FromTRS(
        Mathematics::WorldPosition{0.0, 0.0, 0.0},
        Mathematics::Quaternion::Identity(),
        Mathematics::Vector3(2.0f, 1.0f, 1.0f)));
    world.AddComponentImmediate(grandparent, Components::WorldTransform{});

    const ECS::EntityHandle parent = world.CreateEntity();
    world.AddComponentImmediate(parent, Components::Parent{grandparent});
    world.AddComponentImmediate(parent, Components::Transform::FromTRS(
        Mathematics::WorldPosition{0.0, 0.0, 0.0},
        Mathematics::Quaternion::Identity(),
        Mathematics::Vector3(1.0f, 1.0f, 1.0f)));
    world.AddComponentImmediate(parent, Components::WorldTransform{});

    const ECS::EntityHandle child = world.CreateEntity();
    world.AddComponentImmediate(child, Components::Parent{parent});
    world.AddComponentImmediate(child, Components::Transform::FromTRS(
        Mathematics::WorldPosition{0.0, 2.0, 0.0},
        Mathematics::Quaternion::Identity(),
        Mathematics::Vector3(0.5f, 1.0f, 1.0f)));
    world.AddComponentImmediate(child, Components::WorldTransform{});

    Physics::SphereShapeDef sphereDef{};
    sphereDef.radius = 0.5f;
    const Physics::ShapeHandle shape = physics.CreateShape(sphereDef);
    ASSERT_TRUE(shape.IsValid());
    Physics::BodySettings bodySettings{};
    bodySettings.motionType = Physics::MotionType::Dynamic;
    bodySettings.shape = shape;
    bodySettings.position = Mathematics::WorldPosition{0.0, 2.0, 0.0};
    bodySettings.layer = Physics::Layers::Dynamic;
    bodySettings.mass = 1.0f;
    bodySettings.userData = child.Bits();
    const Physics::BodyHandle bodyHandle = physics.CreateBody(bodySettings);
    ASSERT_TRUE(bodyHandle.IsValid());
    Components::PhysicsBody physicsBody{};
    physicsBody.motionType = Physics::MotionType::Dynamic;
    physicsBody.body = bodyHandle;
    physicsBody.shape = shape;
    physicsBody.initialized = true;
    world.AddComponentImmediate(child, physicsBody);

    Engine::Renderer::TransformHierarchySystem hierarchy;
    PhysicsECS::PhysicsWritebackSystem writeback;
    for (int iteration = 0; iteration < 6; ++iteration)
    {
        const float32 angle = (iteration % 2 == 0) ? 0.0f : 1.57079632679f;
        *world.GetComponentForWrite<Components::Transform>(parent) = Components::Transform::FromTRS(
            Mathematics::WorldPosition{0.0, 0.0, 0.0},
            Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3(0.0f, 1.0f, 0.0f), angle),
            Mathematics::Vector3(1.0f, 1.0f, 1.0f));
        hierarchy.Update(world, 1.0f / 60.0f);
        writeback.Update(world, 1.0f / 60.0f);
    }

    const auto* worldTransform = world.GetComponent<Components::WorldTransform>(child);
    ASSERT_NE(worldTransform, nullptr);
    const glm::mat3& basis = worldTransform->Basis.GetGLM();
    EXPECT_NEAR(glm::length(basis[0]), 1.0f, 1.0e-3f);
    EXPECT_NEAR(glm::length(basis[1]), 1.0f, 1.0e-3f);
    EXPECT_NEAR(glm::length(basis[2]), 1.0f, 1.0e-3f);
}

TEST(PhysicsWriteback, SleepingParentedBodyReadsZeroAtRestAndReInvertsWhenParentMoves)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    const auto makeSleepingDynamic =
        [&world, &physics, shape](const Mathematics::WorldPosition& position, ECS::EntityHandle parent)
    {
        const ECS::EntityHandle entity = world.CreateEntity();
        Physics::BodySettings bodySettings{};
        bodySettings.shape = shape;
        bodySettings.motionType = Physics::MotionType::Dynamic;
        bodySettings.layer = Physics::Layers::Dynamic;
        bodySettings.mass = 1.0f;
        bodySettings.position = position;
        bodySettings.startAwake = false;
        bodySettings.userData = entity.Bits();
        const Physics::BodyHandle bodyHandle = physics.CreateBody(bodySettings);
        if (parent.IsValid())
            world.AddComponentImmediate(entity, Components::Parent{parent});
        const ComponentTransform local = ComponentTransform::FromTRS(
            position, Mathematics::Quaternion::Identity(), Mathematics::Vector3(1.0f, 1.0f, 1.0f));
        Components::WorldTransform worldTransform{local.Position, local.Basis};
        worldTransform.Version = 1u;
        Components::PhysicsBody physicsBody{};
        physicsBody.motionType = Physics::MotionType::Dynamic;
        physicsBody.body = bodyHandle;
        physicsBody.initialized = true;
        world.AddComponentImmediate(entity, local);
        world.AddComponentImmediate(entity, worldTransform);
        world.AddComponentImmediate(entity, physicsBody);
        return std::pair<ECS::EntityHandle, Physics::BodyHandle>{entity, bodyHandle};
    };

    const ECS::EntityHandle staticParent = CreateParentPoseEntity(
        world, Mathematics::WorldPosition(10.0, 0.0, 0.0), Mathematics::Quaternion::Identity());
    const auto [childUnderStatic, staticChildHandle] =
        makeSleepingDynamic(Mathematics::WorldPosition(15.0, 0.0, 0.0), staticParent);
    const auto [dynamicParent, dynamicParentHandle] =
        makeSleepingDynamic(Mathematics::WorldPosition(100.0, 0.0, 0.0), ECS::EntityHandle{});
    const auto [childUnderDynamic, dynamicChildHandle] =
        makeSleepingDynamic(Mathematics::WorldPosition(106.0, 0.0, 0.0), dynamicParent);
    ASSERT_TRUE(staticChildHandle.IsValid() && dynamicParentHandle.IsValid() && dynamicChildHandle.IsValid());

    PhysicsECS::PhysicsWritebackSystem writeback;
    // Frame 1 composes all three bodies and seeds the cached parent table; Frame 2 confirms steady rest.
    world.NextGlobalSystemVersion();
    writeback.Update(world, 1.0f / 60.0f);
    world.NextGlobalSystemVersion();
    writeback.Update(world, 1.0f / 60.0f);

    const ECS::ComponentTypeId transformType = ECS::GetComponentTypeId<ComponentTransform>();
    const ECS::ComponentTypeId worldType = ECS::GetComponentTypeId<Components::WorldTransform>();
    const ECS::ComponentTypeId bodyType = ECS::GetComponentTypeId<Components::PhysicsBody>();
    const uint64 staticChildTransformVersion = world.GetEntityColumnVersion(childUnderStatic, transformType);
    const uint64 staticChildWorldVersion = world.GetEntityColumnVersion(childUnderStatic, worldType);
    const uint64 staticChildBodyVersion = world.GetEntityColumnVersion(childUnderStatic, bodyType);

    // Frame 3: resting sleeping bodies under both non-physics and dynamic parents do zero backend reads and zero stamps.
    world.NextGlobalSystemVersion();
    writeback.Update(world, 1.0f / 60.0f);
    const PhysicsECS::PhysicsReadCounts restCounts = PhysicsECS::PhysicsWorldService::GetLastReadCounts();
    EXPECT_EQ(restCounts.AwakeBodies, 0u);
    EXPECT_EQ(restCounts.WritebackBodiesRead, 0u);
    EXPECT_EQ(PhysicsECS::PhysicsWorldService::GetLastBodiesComposed(), 0u);
    EXPECT_EQ(world.GetEntityColumnVersion(childUnderStatic, transformType), staticChildTransformVersion);
    EXPECT_EQ(world.GetEntityColumnVersion(childUnderStatic, worldType), staticChildWorldVersion);
    EXPECT_EQ(world.GetEntityColumnVersion(childUnderStatic, bodyType), staticChildBodyVersion);

    // Frame 4: moving the non-physics parent wakes local inversion on the sleeping child with zero backend reads.
    world.NextGlobalSystemVersion();
    PlaceEntityAt(world, staticParent, Mathematics::WorldPosition(12.0, 0.0, 0.0));
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_NEAR(world.GetComponent<ComponentTransform>(childUnderStatic)->Position.X, 3.0, 1e-4);
    EXPECT_EQ(PhysicsECS::PhysicsWorldService::GetLastReadCounts().WritebackBodiesRead, 0u);
    EXPECT_EQ(world.GetEntityColumnVersion(childUnderStatic, worldType), staticChildWorldVersion);

    // Frame 5: moving the dynamic parent via SetBodyTransform re-inverts its sleeping child while reading only the parent.
    world.NextGlobalSystemVersion();
    Physics::Transform movedParent{};
    movedParent.position = Mathematics::WorldPosition(104.0, 0.0, 0.0);
    physics.SetBodyTransform(dynamicParentHandle, movedParent, Physics::ActivationMode::DontActivate);
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_NEAR(world.GetComponent<ComponentTransform>(childUnderDynamic)->Position.X, 2.0, 1e-4);
    EXPECT_EQ(PhysicsECS::PhysicsWorldService::GetLastReadCounts().WritebackBodiesRead, 1u);
}

namespace
{
GameEngine::Physics::Transform BlendExpectedPhysicsTransform(const GameEngine::Physics::Transform& from,
                                                             const GameEngine::Physics::Transform& to,
                                                             GameEngine::float32 alpha)
{
    GameEngine::Physics::Transform pose = to;
    pose.position = GameEngine::Mathematics::WorldPosition::Lerp(from.position, to.position, alpha);
    pose.rotation = GameEngine::Physics::Quaternion::Slerp(from.rotation, to.rotation, alpha);
    return pose;
}

GameEngine::Components::WorldTransform MakeExpectedWorldFromPhysicsPose(const GameEngine::Physics::Transform& pose)
{
    const auto& q = pose.rotation.GetGLM();
    const GameEngine::Mathematics::Quaternion rotation{
        static_cast<GameEngine::float32>(q.w), static_cast<GameEngine::float32>(q.x),
        static_cast<GameEngine::float32>(q.y), static_cast<GameEngine::float32>(q.z)};
    const GameEngine::Components::Transform xf = GameEngine::Components::Transform::FromTRS(
        pose.position, rotation, GameEngine::Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    return GameEngine::Components::WorldTransform{xf.Position, xf.Basis};
}

std::pair<GameEngine::ECS::EntityHandle, GameEngine::Physics::CharacterHandle> CreateCharacterWritebackEntity(
    GameEngine::ECS::World& world,
    GameEngine::Physics::PhysicsWorld& physics,
    const GameEngine::Mathematics::WorldPosition& position,
    GameEngine::ECS::EntityHandle parent = {})
{
    using namespace GameEngine;
    Physics::CharacterSettings characterSettings{};
    characterSettings.position = position;
    characterSettings.radius = 0.4f;
    characterSettings.height = 1.8f;
    characterSettings.gravityScale = 0.0f;
    const Physics::CharacterHandle characterHandle = physics.CreateCharacter(characterSettings);

    const ECS::EntityHandle entity = world.CreateEntity();
    if (parent.IsValid())
        world.AddComponentImmediate(entity, Components::Parent{parent});
    const Components::Transform transform = Components::Transform::FromTRS(
        position, Mathematics::Quaternion::Identity(), Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    Components::WorldTransform worldTransform{transform.Position, transform.Basis};
    worldTransform.Version = 1u;
    Components::CharacterController controller{};
    controller.character = characterHandle;
    controller.gravityScale = 0.0f;
    controller.initialized = true;
    world.AddComponentImmediate(entity, transform);
    world.AddComponentImmediate(entity, worldTransform);
    world.AddComponentImmediate(entity, controller);
    return {entity, characterHandle};
}

void ExpectWorldAndLocalMatchExpected(const GameEngine::ECS::World& world,
                                      GameEngine::ECS::EntityHandle child,
                                      const GameEngine::Components::WorldTransform& expectedParentWorld,
                                      const GameEngine::Components::WorldTransform& expectedChildWorld,
                                      const char* label)
{
    using namespace GameEngine;
    const auto* actualChildLocal = world.GetComponent<Components::Transform>(child);
    const auto* actualChildWorld = world.GetComponent<Components::WorldTransform>(child);
    ASSERT_NE(actualChildLocal, nullptr) << label;
    ASSERT_NE(actualChildWorld, nullptr) << label;

    const Components::Transform expectedLocal =
        Components::LocalTransformUnder(expectedChildWorld, &expectedParentWorld);
    EXPECT_NEAR(actualChildLocal->Position.X, expectedLocal.Position.X, 1e-4) << label;
    EXPECT_NEAR(actualChildLocal->Position.Y, expectedLocal.Position.Y, 1e-4) << label;
    EXPECT_NEAR(actualChildLocal->Position.Z, expectedLocal.Position.Z, 1e-4) << label;
    ExpectBasisNear(actualChildLocal->Basis, expectedLocal.Basis, 1e-4f);

    EXPECT_NEAR(actualChildWorld->Position.X, expectedChildWorld.Position.X, 1e-4) << label;
    EXPECT_NEAR(actualChildWorld->Position.Y, expectedChildWorld.Position.Y, 1e-4) << label;
    EXPECT_NEAR(actualChildWorld->Position.Z, expectedChildWorld.Position.Z, 1e-4) << label;
    ExpectBasisNear(actualChildWorld->Basis, expectedChildWorld.Basis, 1e-4f);

    Components::WorldTransform recomposed{};
    Components::ComposeWorldPose(expectedParentWorld, *actualChildLocal, recomposed);
    EXPECT_NEAR(recomposed.Position.X, expectedChildWorld.Position.X, 1e-4) << label;
    EXPECT_NEAR(recomposed.Position.Y, expectedChildWorld.Position.Y, 1e-4) << label;
    EXPECT_NEAR(recomposed.Position.Z, expectedChildWorld.Position.Z, 1e-4) << label;
    ExpectBasisNear(recomposed.Basis, expectedChildWorld.Basis, 1e-4f);
}
} // namespace

TEST(PhysicsWriteback, PhysicsPoseWritebackMixedParentDirectionsAndIntermediateTransformStep2And3)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);

    const auto expectedBodyWorldPose = [](const ECS::World& ecsWorld, const Physics::PhysicsWorld& physicsWorld,
                                          ECS::EntityHandle entity, float32 alpha)
    {
        const auto* body = ecsWorld.GetComponent<Components::PhysicsBody>(entity);
        const Physics::Transform current = physicsWorld.GetBodyTransform(body->body);
        const Physics::Transform blended =
            (body->hasPrevPhysicsTransform && alpha < 1.0f)
                ? BlendExpectedPhysicsTransform(body->prevPhysicsTransform, current, alpha)
                : current;
        return MakeExpectedWorldFromPhysicsPose(blended);
    };

    const auto expectedCharWorldPose = [](const ECS::World& ecsWorld, const Physics::PhysicsWorld& physicsWorld,
                                          ECS::EntityHandle entity, float32 alpha)
    {
        const auto* controller = ecsWorld.GetComponent<Components::CharacterController>(entity);
        const Physics::Transform current = physicsWorld.GetCharacterTransform(controller->character);
        const Physics::Transform blended =
            (controller->HasPreviousPhysicsTransform && alpha < 1.0f)
                ? BlendExpectedPhysicsTransform(controller->PreviousPhysicsTransform, current, alpha)
                : current;
        return MakeExpectedWorldFromPhysicsPose(blended);
    };

    // (1) Full scheduled frame order (CharacterControllerWriteback -> PhysicsWriteback -> TransformHierarchyLate)
    // covering (a) Body -> Char, (b) Char -> Body, (c) Body -> Transform -> Char and Char -> Transform -> Body,
    // and (d) sleeping-body zero-stamp + PhysicsStepSystem kinematic gates across steps 1-3 (parent-only on 2-3).
    {
        ScopedPhysicsWorldService service(settings);
        auto& physics = PhysicsECS::PhysicsWorldService::Get();
        const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
        ASSERT_TRUE(shape.IsValid());

        ECS::World world;
        PhysicsECS::RegisterPhysicsWorldHooks(world);

        // (a) Dynamic PhysicsBody parent -> CharacterController child
        const auto [bodyParentA, bodyParentAHandle] =
            CreateDynamicWritebackEntity(world, physics, shape, Mathematics::WorldPosition(0.0, 20.0, 0.0));
        const auto [charChildA, charChildAHandle] = CreateCharacterWritebackEntity(
            world, physics, Mathematics::WorldPosition(3.0, 20.0, 0.0), bodyParentA);

        // (b) CharacterController parent -> Dynamic PhysicsBody child
        const auto [charParentB, charParentBHandle] =
            CreateCharacterWritebackEntity(world, physics, Mathematics::WorldPosition(0.0, 40.0, 0.0));
        const auto [bodyChildB, bodyChildBHandle] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(4.0, 40.0, 0.0),
            Mathematics::Quaternion::Identity(), charParentB);

        // (c1) Dynamic PhysicsBody grandparent -> non-physics Transform intermediate -> CharacterController child
        const auto [bodyGrandC1, bodyGrandC1Handle] =
            CreateDynamicWritebackEntity(world, physics, shape, Mathematics::WorldPosition(0.0, 60.0, 0.0));
        const ECS::EntityHandle midC1 = CreateParentPoseEntity(
            world, Mathematics::WorldPosition(2.0, 0.0, 1.0),
            Components::QuaternionFromEulerXYZDegrees(0.0f, 90.0f, 0.0f), bodyGrandC1);
        const auto [charChildC1, charChildC1Handle] = CreateCharacterWritebackEntity(
            world, physics, Mathematics::WorldPosition(5.0, 60.0, 2.0), midC1);

        // (c2) CharacterController grandparent -> non-physics Transform intermediate -> Dynamic PhysicsBody child
        const auto [charGrandC2, charGrandC2Handle] =
            CreateCharacterWritebackEntity(world, physics, Mathematics::WorldPosition(0.0, 80.0, 0.0));
        const ECS::EntityHandle midC2 = CreateParentPoseEntity(
            world, Mathematics::WorldPosition(-1.5, 0.5, 2.0),
            Components::QuaternionFromEulerXYZDegrees(0.0f, -90.0f, 0.0f), charGrandC2);
        const auto [bodyChildC2, bodyChildC2Handle] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(6.0, 80.5, 1.0),
            Mathematics::Quaternion::Identity(), midC2);

        // (d) Sleeping parented dynamic body (isolated in its own archetype chunk) + kinematic gate body
        struct TestSleepingTag
        {
            uint32 Marker = 1u;
        };
        const auto makeSleepingDynamic =
            [&world, &physics, shape](const Mathematics::WorldPosition& position, ECS::EntityHandle parent)
        {
            const ECS::EntityHandle entity = world.CreateEntity();
            Physics::BodySettings bodySettings{};
            bodySettings.shape = shape;
            bodySettings.motionType = Physics::MotionType::Dynamic;
            bodySettings.layer = Physics::Layers::Dynamic;
            bodySettings.mass = 1.0f;
            bodySettings.position = position;
            bodySettings.startAwake = false;
            bodySettings.userData = entity.Bits();
            const Physics::BodyHandle bodyHandle = physics.CreateBody(bodySettings);
            if (parent.IsValid())
                world.AddComponentImmediate(entity, Components::Parent{parent});
            const ComponentTransform local = ComponentTransform::FromTRS(
                position, Mathematics::Quaternion::Identity(), Mathematics::Vector3(1.0f, 1.0f, 1.0f));
            Components::WorldTransform worldTransform{local.Position, local.Basis};
            worldTransform.Version = 1u;
            Components::PhysicsBody physicsBody{};
            physicsBody.motionType = Physics::MotionType::Dynamic;
            physicsBody.body = bodyHandle;
            physicsBody.initialized = true;
            world.AddComponentImmediate(entity, local);
            world.AddComponentImmediate(entity, worldTransform);
            world.AddComponentImmediate(entity, physicsBody);
            world.AddComponentImmediate(entity, TestSleepingTag{});
            return std::pair<ECS::EntityHandle, Physics::BodyHandle>{entity, bodyHandle};
        };
        const auto [sleepingParent, sleepingParentHandle] =
            makeSleepingDynamic(Mathematics::WorldPosition(0.0, 200.0, 0.0), ECS::EntityHandle{});
        const auto [sleepingChild, sleepingChildHandle] =
            makeSleepingDynamic(Mathematics::WorldPosition(5.0, 200.0, 0.0), sleepingParent);

        const auto [kinematicGate, kinematicGateHandle] =
            CreateKinematicStepEntity(world, physics, shape, 240.0, 1u);

        ASSERT_TRUE(bodyParentAHandle.IsValid() && charChildAHandle.IsValid());
        ASSERT_TRUE(charParentBHandle.IsValid() && bodyChildBHandle.IsValid());
        ASSERT_TRUE(bodyGrandC1Handle.IsValid() && charChildC1Handle.IsValid());
        ASSERT_TRUE(charGrandC2Handle.IsValid() && bodyChildC2Handle.IsValid());
        ASSERT_TRUE(sleepingParentHandle.IsValid() && sleepingChildHandle.IsValid());
        ASSERT_TRUE(kinematicGateHandle.IsValid());

        ECS::SystemScheduleBuilder builder;
        Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
        PhysicsECS::AddPhysicsSystemsToSchedule(builder);
        JobSystem::WorkStealingThreadPool threadPool(2);
        ECS::SystemManager manager(&threadPool);
        builder.BuildAndRegisterWithWaves(manager);

        const float32 fixedDelta = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());

        // Warm 2 idle frames so sleepingChild settles and initial poses synchronize.
        RunScheduledFrame(world, manager, fixedDelta);
        RunScheduledFrame(world, manager, fixedDelta);

        const ECS::ComponentTypeId transformType = ECS::GetComponentTypeId<ComponentTransform>();
        const ECS::ComponentTypeId worldType = ECS::GetComponentTypeId<Components::WorldTransform>();
        const ECS::ComponentTypeId bodyType = ECS::GetComponentTypeId<Components::PhysicsBody>();
        const uint64 sleepingTransformVersion = world.GetEntityColumnVersion(sleepingChild, transformType);
        const uint64 sleepingWorldVersion = world.GetEntityColumnVersion(sleepingChild, worldType);
        const uint64 sleepingBodyVersion = world.GetEntityColumnVersion(sleepingChild, bodyType);

        const auto verifyAllChains = [&](int stepNumber, float32 alpha)
        {
            const Components::WorldTransform expParentA = expectedBodyWorldPose(world, physics, bodyParentA, alpha);
            const Components::WorldTransform expChildA = expectedCharWorldPose(world, physics, charChildA, alpha);
            ExpectWorldAndLocalMatchExpected(world, charChildA, expParentA, expChildA,
                                             (stepNumber == 1) ? "sched step1 Body->Char"
                                                               : ((stepNumber == 2) ? "sched step2 Body->Char"
                                                                                    : "sched step3 Body->Char"));

            const Components::WorldTransform expParentB = expectedCharWorldPose(world, physics, charParentB, alpha);
            const Components::WorldTransform expChildB = expectedBodyWorldPose(world, physics, bodyChildB, alpha);
            ExpectWorldAndLocalMatchExpected(world, bodyChildB, expParentB, expChildB,
                                             (stepNumber == 1) ? "sched step1 Char->Body"
                                                               : ((stepNumber == 2) ? "sched step2 Char->Body"
                                                                                    : "sched step3 Char->Body"));

            const Components::WorldTransform expGrandC1 = expectedBodyWorldPose(world, physics, bodyGrandC1, alpha);
            Components::WorldTransform expMidC1{};
            Components::ComposeWorldPose(expGrandC1, *world.GetComponent<ComponentTransform>(midC1), expMidC1);
            const Components::WorldTransform expChildC1 = expectedCharWorldPose(world, physics, charChildC1, alpha);
            ExpectWorldAndLocalMatchExpected(world, charChildC1, expMidC1, expChildC1,
                                             (stepNumber == 1) ? "sched step1 Body->Transform->Char"
                                                               : ((stepNumber == 2) ? "sched step2 Body->Transform->Char"
                                                                                    : "sched step3 Body->Transform->Char"));

            const Components::WorldTransform expGrandC2 = expectedCharWorldPose(world, physics, charGrandC2, alpha);
            Components::WorldTransform expMidC2{};
            Components::ComposeWorldPose(expGrandC2, *world.GetComponent<ComponentTransform>(midC2), expMidC2);
            const Components::WorldTransform expChildC2 = expectedBodyWorldPose(world, physics, bodyChildC2, alpha);
            ExpectWorldAndLocalMatchExpected(world, bodyChildC2, expMidC2, expChildC2,
                                             (stepNumber == 1) ? "sched step1 Char->Transform->Body"
                                                               : ((stepNumber == 2) ? "sched step2 Char->Transform->Body"
                                                                                    : "sched step3 Char->Transform->Body"));

            EXPECT_EQ(world.GetEntityColumnVersion(sleepingChild, transformType), sleepingTransformVersion);
            EXPECT_EQ(world.GetEntityColumnVersion(sleepingChild, worldType), sleepingWorldVersion);
            EXPECT_EQ(world.GetEntityColumnVersion(sleepingChild, bodyType), sleepingBodyVersion);
        };

        // Step 1 (alpha = 0.5f): parents and children both move.
        physics.SetLinearVelocity(bodyParentAHandle, Physics::Vector3(6.0f, 0.0f, 0.0f));
        physics.SetLinearVelocity(bodyGrandC1Handle, Physics::Vector3(6.0f, 0.0f, 0.0f));
        world.GetComponentForWrite<Components::CharacterController>(charParentB)->desiredVelocityX = 6.0f;
        world.GetComponentForWrite<Components::CharacterController>(charGrandC2)->desiredVelocityX = 6.0f;
        world.GetComponentForWrite<Components::CharacterController>(charChildA)->desiredVelocityZ = 3.0f;
        world.GetComponentForWrite<Components::CharacterController>(charChildC1)->desiredVelocityZ = 3.0f;
        physics.SetLinearVelocity(bodyChildBHandle, Physics::Vector3(0.0f, 0.0f, 3.0f));
        physics.SetLinearVelocity(bodyChildC2Handle, Physics::Vector3(0.0f, 0.0f, 3.0f));
        world.GetComponentForWrite<ComponentTransform>(kinematicGate)->Position.X = 1.0;
        RunScheduledFrame(world, manager, 1.5f * fixedDelta);
        ASSERT_NEAR(world.GetSimulationClock().GetAlpha(), 0.5f, 1e-4f);
        verifyAllChains(1, 0.5f);
        EXPECT_NEAR(physics.GetBodyTransform(kinematicGateHandle).position.X, 1.0, 1e-3);

        // Step 2 (alpha = 0.5f): parent-only motion (children stay stationary in physics).
        world.GetComponentForWrite<Components::CharacterController>(charChildA)->desiredVelocityZ = 0.0f;
        world.GetComponentForWrite<Components::CharacterController>(charChildC1)->desiredVelocityZ = 0.0f;
        physics.SetLinearVelocity(bodyChildBHandle, Physics::Vector3(0.0f, 0.0f, 0.0f));
        physics.SetLinearVelocity(bodyChildC2Handle, Physics::Vector3(0.0f, 0.0f, 0.0f));
        world.GetComponentForWrite<ComponentTransform>(kinematicGate)->Position.X = 2.0;
        const float64 parentAXBeforeStep2 = physics.GetBodyTransform(bodyParentAHandle).position.X;
        const float64 parentBXBeforeStep2 = physics.GetCharacterTransform(charParentBHandle).position.X;
        RunScheduledFrame(world, manager, fixedDelta);
        ASSERT_NEAR(world.GetSimulationClock().GetAlpha(), 0.5f, 1e-4f);
        ASSERT_GT(physics.GetBodyTransform(bodyParentAHandle).position.X - parentAXBeforeStep2, 0.05);
        ASSERT_GT(physics.GetCharacterTransform(charParentBHandle).position.X - parentBXBeforeStep2, 0.05);
        verifyAllChains(2, 0.5f);
        EXPECT_NEAR(physics.GetBodyTransform(kinematicGateHandle).position.X, 2.0, 1e-3);

        // Step 3 (alpha = 0.5f): parent-only motion continues.
        world.GetComponentForWrite<ComponentTransform>(kinematicGate)->Position.X = 3.0;
        const float64 parentAXBeforeStep3 = physics.GetBodyTransform(bodyParentAHandle).position.X;
        const float64 parentBXBeforeStep3 = physics.GetCharacterTransform(charParentBHandle).position.X;
        RunScheduledFrame(world, manager, fixedDelta);
        ASSERT_NEAR(world.GetSimulationClock().GetAlpha(), 0.5f, 1e-4f);
        ASSERT_GT(physics.GetBodyTransform(bodyParentAHandle).position.X - parentAXBeforeStep3, 0.05);
        ASSERT_GT(physics.GetCharacterTransform(charParentBHandle).position.X - parentBXBeforeStep3, 0.05);
        verifyAllChains(3, 0.5f);
        EXPECT_NEAR(physics.GetBodyTransform(kinematicGateHandle).position.X, 3.0, 1e-3);
    }

    // (2) Reversed writeback order (PhysicsWritebackSystem before CharacterControllerWritebackSystem)
    // and PhysicsStepSystem Pass B kinematic gate across steps 1-3 (parent-only motion on steps 2-3).
    {
        ScopedPhysicsWorldService service(settings);
        auto& physics = PhysicsECS::PhysicsWorldService::Get();
        const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
        ASSERT_TRUE(shape.IsValid());

        ECS::World world;
        PhysicsECS::RegisterPhysicsWorldHooks(world);

        const auto [bodyParentA, bodyParentAHandle] =
            CreateDynamicWritebackEntity(world, physics, shape, Mathematics::WorldPosition(0.0, 20.0, 0.0));
        const auto [charChildA, charChildAHandle] = CreateCharacterWritebackEntity(
            world, physics, Mathematics::WorldPosition(3.0, 20.0, 0.0), bodyParentA);

        const auto [charParentB, charParentBHandle] =
            CreateCharacterWritebackEntity(world, physics, Mathematics::WorldPosition(0.0, 40.0, 0.0));
        const auto [bodyChildB, bodyChildBHandle] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(4.0, 40.0, 0.0),
            Mathematics::Quaternion::Identity(), charParentB);

        const auto [bodyGrandC1, bodyGrandC1Handle] =
            CreateDynamicWritebackEntity(world, physics, shape, Mathematics::WorldPosition(0.0, 60.0, 0.0));
        const ECS::EntityHandle midC1 = CreateParentPoseEntity(
            world, Mathematics::WorldPosition(2.0, 0.0, 1.0),
            Components::QuaternionFromEulerXYZDegrees(0.0f, 90.0f, 0.0f), bodyGrandC1);
        const auto [charChildC1, charChildC1Handle] = CreateCharacterWritebackEntity(
            world, physics, Mathematics::WorldPosition(5.0, 60.0, 2.0), midC1);

        const auto [charGrandC2, charGrandC2Handle] =
            CreateCharacterWritebackEntity(world, physics, Mathematics::WorldPosition(0.0, 80.0, 0.0));
        const ECS::EntityHandle midC2 = CreateParentPoseEntity(
            world, Mathematics::WorldPosition(-1.5, 0.5, 2.0),
            Components::QuaternionFromEulerXYZDegrees(0.0f, -90.0f, 0.0f), charGrandC2);
        const auto [bodyChildC2, bodyChildC2Handle] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(6.0, 80.5, 1.0),
            Mathematics::Quaternion::Identity(), midC2);

        const auto [kinematicPassB, kinematicPassBHandle] =
            CreateKinematicStepEntity(world, physics, shape, 260.0, 0u);
        ASSERT_TRUE(bodyParentAHandle.IsValid() && charChildAHandle.IsValid());
        ASSERT_TRUE(charParentBHandle.IsValid() && bodyChildBHandle.IsValid());
        ASSERT_TRUE(bodyGrandC1Handle.IsValid() && charChildC1Handle.IsValid());
        ASSERT_TRUE(charGrandC2Handle.IsValid() && bodyChildC2Handle.IsValid());
        ASSERT_TRUE(kinematicPassBHandle.IsValid());

        const auto slot = std::make_shared<Engine::Renderer::TransformHierarchySlot>();
        Engine::Renderer::TransformHierarchySystem hierarchy(slot);
        Engine::Renderer::TransformHierarchyLateSystem hierarchyLate(slot);
        PhysicsECS::CharacterControllerSystem charSystem;
        PhysicsECS::PhysicsStepSystem stepSystem;
        PhysicsECS::PhysicsWritebackSystem physicsWriteback;
        PhysicsECS::CharacterControllerWritebackSystem charWriteback;

        const float32 fixedDelta = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
        const auto runReversedFrame = [&](float32 frameDelta, float64 kinematicLocalX)
        {
            world.ProcessCommands();
            world.SwapLifecycleEvents();
            world.GetSimulationClock().Advance(frameDelta);
            world.NextGlobalSystemVersion();
            hierarchy.Update(world, frameDelta);

            while (world.GetSimulationClock().BeginStep())
            {
                world.NextGlobalSystemVersion();
                // Edit kinematicPassB Transform after hierarchy to exercise PhysicsStepSystem Pass B gate.
                world.GetComponentForWrite<ComponentTransform>(kinematicPassB)->Position.X = kinematicLocalX;
                charSystem.Update(world, fixedDelta);
                stepSystem.Update(world, fixedDelta);
                world.ProcessCommands();
            }

            world.NextGlobalSystemVersion();
            physicsWriteback.Update(world, frameDelta);
            world.NextGlobalSystemVersion();
            charWriteback.Update(world, frameDelta);
            world.NextGlobalSystemVersion();
            hierarchyLate.Update(world, frameDelta);
        };

        // Warm 2 idle frames.
        runReversedFrame(fixedDelta, 0.0);
        runReversedFrame(fixedDelta, 0.0);

        const auto verifyReversed = [&](int stepNumber, float32 alpha)
        {
            const Components::WorldTransform expParentA = expectedBodyWorldPose(world, physics, bodyParentA, alpha);
            const Components::WorldTransform expChildA = expectedCharWorldPose(world, physics, charChildA, alpha);
            ExpectWorldAndLocalMatchExpected(world, charChildA, expParentA, expChildA,
                                             (stepNumber == 1) ? "rev step1 Body->Char"
                                                               : ((stepNumber == 2) ? "rev step2 Body->Char"
                                                                                    : "rev step3 Body->Char"));

            const Components::WorldTransform expParentB = expectedCharWorldPose(world, physics, charParentB, alpha);
            const Components::WorldTransform expChildB = expectedBodyWorldPose(world, physics, bodyChildB, alpha);
            ExpectWorldAndLocalMatchExpected(world, bodyChildB, expParentB, expChildB,
                                             (stepNumber == 1) ? "rev step1 Char->Body"
                                                               : ((stepNumber == 2) ? "rev step2 Char->Body"
                                                                                    : "rev step3 Char->Body"));

            const Components::WorldTransform expGrandC1 = expectedBodyWorldPose(world, physics, bodyGrandC1, alpha);
            Components::WorldTransform expMidC1{};
            Components::ComposeWorldPose(expGrandC1, *world.GetComponent<ComponentTransform>(midC1), expMidC1);
            const Components::WorldTransform expChildC1 = expectedCharWorldPose(world, physics, charChildC1, alpha);
            ExpectWorldAndLocalMatchExpected(world, charChildC1, expMidC1, expChildC1,
                                             (stepNumber == 1) ? "rev step1 Body->Transform->Char"
                                                               : ((stepNumber == 2) ? "rev step2 Body->Transform->Char"
                                                                                    : "rev step3 Body->Transform->Char"));

            const Components::WorldTransform expGrandC2 = expectedCharWorldPose(world, physics, charGrandC2, alpha);
            Components::WorldTransform expMidC2{};
            Components::ComposeWorldPose(expGrandC2, *world.GetComponent<ComponentTransform>(midC2), expMidC2);
            const Components::WorldTransform expChildC2 = expectedBodyWorldPose(world, physics, bodyChildC2, alpha);
            ExpectWorldAndLocalMatchExpected(world, bodyChildC2, expMidC2, expChildC2,
                                             (stepNumber == 1) ? "rev step1 Char->Transform->Body"
                                                               : ((stepNumber == 2) ? "rev step2 Char->Transform->Body"
                                                                                    : "rev step3 Char->Transform->Body"));
        };

        // Step 1 (alpha = 0.5f)
        physics.SetLinearVelocity(bodyParentAHandle, Physics::Vector3(6.0f, 0.0f, 0.0f));
        physics.SetLinearVelocity(bodyGrandC1Handle, Physics::Vector3(6.0f, 0.0f, 0.0f));
        world.GetComponentForWrite<Components::CharacterController>(charParentB)->desiredVelocityX = 6.0f;
        world.GetComponentForWrite<Components::CharacterController>(charGrandC2)->desiredVelocityX = 6.0f;
        world.GetComponentForWrite<Components::CharacterController>(charChildA)->desiredVelocityZ = 3.0f;
        world.GetComponentForWrite<Components::CharacterController>(charChildC1)->desiredVelocityZ = 3.0f;
        physics.SetLinearVelocity(bodyChildBHandle, Physics::Vector3(0.0f, 0.0f, 3.0f));
        physics.SetLinearVelocity(bodyChildC2Handle, Physics::Vector3(0.0f, 0.0f, 3.0f));
        runReversedFrame(1.5f * fixedDelta, 1.5);
        ASSERT_NEAR(world.GetSimulationClock().GetAlpha(), 0.5f, 1e-4f);
        verifyReversed(1, 0.5f);
        EXPECT_NEAR(physics.GetBodyTransform(kinematicPassBHandle).position.X, 1.5, 1e-3);

        // Step 2 (alpha = 0.5f, parent-only motion)
        world.GetComponentForWrite<Components::CharacterController>(charChildA)->desiredVelocityZ = 0.0f;
        world.GetComponentForWrite<Components::CharacterController>(charChildC1)->desiredVelocityZ = 0.0f;
        physics.SetLinearVelocity(bodyChildBHandle, Physics::Vector3(0.0f, 0.0f, 0.0f));
        physics.SetLinearVelocity(bodyChildC2Handle, Physics::Vector3(0.0f, 0.0f, 0.0f));
        runReversedFrame(fixedDelta, 3.0);
        ASSERT_NEAR(world.GetSimulationClock().GetAlpha(), 0.5f, 1e-4f);
        verifyReversed(2, 0.5f);
        EXPECT_NEAR(physics.GetBodyTransform(kinematicPassBHandle).position.X, 3.0, 1e-3);

        // Step 3 (alpha = 0.5f, parent-only motion)
        runReversedFrame(fixedDelta, 4.5);
        ASSERT_NEAR(world.GetSimulationClock().GetAlpha(), 0.5f, 1e-4f);
        verifyReversed(3, 0.5f);
        EXPECT_NEAR(physics.GetBodyTransform(kinematicPassBHandle).position.X, 4.5, 1e-3);
    }
}

TEST(PhysicsWriteback, DeepNestedPhysicsChainInitialWritebackWithoutCachedScale)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    constexpr std::size_t kBodyChainDepth = 140u;
    constexpr float64 kRootX = 10.0;
    constexpr float64 kScale = 2.0;

    std::vector<ECS::EntityHandle> bodyNodes;
    bodyNodes.reserve(kBodyChainDepth);
    for (std::size_t index = 0u; index < kBodyChainDepth; ++index)
    {
        const Mathematics::WorldPosition worldPos(kRootX + kScale * static_cast<float64>(index), 0.0, 0.0);
        const ECS::EntityHandle entity = world.CreateEntity();

        Physics::BodySettings bodySettings{};
        bodySettings.shape = shape;
        bodySettings.motionType = Physics::MotionType::Dynamic;
        bodySettings.layer = Physics::Layers::Dynamic;
        bodySettings.mass = 1.0f;
        bodySettings.position = worldPos;
        bodySettings.startAwake = true;
        bodySettings.userData = entity.Bits();
        const Physics::BodyHandle bodyHandle = physics.CreateBody(bodySettings);
        ASSERT_TRUE(bodyHandle.IsValid());

        if (index > 0u)
            world.AddComponentImmediate(entity, Components::Parent{bodyNodes[index - 1u]});

        const ComponentTransform local = (index == 0u)
            ? ComponentTransform::FromTRS(worldPos, Mathematics::Quaternion::Identity(),
                                          Mathematics::Vector3(2.0f, 2.0f, 2.0f))
            : ComponentTransform::FromTRS(Mathematics::WorldPosition(1.0, 0.0, 0.0),
                                          Mathematics::Quaternion::Identity(),
                                          Mathematics::Vector3(1.0f, 1.0f, 1.0f));
        // Leave WorldTransform Version at 0 and WritebackRecord.HasCachedWorldScale false so
        // every nested body must resolve its scale iteratively from its ancestors.
        const Components::WorldTransform worldTransform{local.Position, local.Basis};
        Components::PhysicsBody physicsBody{};
        physicsBody.motionType = Physics::MotionType::Dynamic;
        physicsBody.body = bodyHandle;
        physicsBody.initialized = true;
        world.AddComponentImmediate(entity, local);
        world.AddComponentImmediate(entity, worldTransform);
        world.AddComponentImmediate(entity, physicsBody);
        bodyNodes.push_back(entity);
    }

    const Mathematics::WorldPosition leafPos(kRootX + kScale * static_cast<float64>(kBodyChainDepth), 0.0, 0.0);
    Physics::CharacterSettings charSettings{};
    charSettings.position = leafPos;
    charSettings.radius = 0.4f;
    charSettings.height = 1.8f;
    charSettings.gravityScale = 0.0f;
    const Physics::CharacterHandle charHandle = physics.CreateCharacter(charSettings);
    ASSERT_TRUE(charHandle.IsValid());

    const ECS::EntityHandle leafChar = world.CreateEntity();
    world.AddComponentImmediate(leafChar, Components::Parent{bodyNodes.back()});
    const ComponentTransform leafLocal = ComponentTransform::FromTRS(
        Mathematics::WorldPosition(1.0, 0.0, 0.0), Mathematics::Quaternion::Identity(),
        Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    const Components::WorldTransform leafWorld{leafLocal.Position, leafLocal.Basis};
    Components::CharacterController controller{};
    controller.character = charHandle;
    controller.gravityScale = 0.0f;
    controller.initialized = true;
    world.AddComponentImmediate(leafChar, leafLocal);
    world.AddComponentImmediate(leafChar, leafWorld);
    world.AddComponentImmediate(leafChar, controller);

    // Run CharacterControllerWritebackSystem before PhysicsWritebackSystem while all 140
    // dynamic ancestors still have HasCachedWorldScale == false and Version == 0.
    PhysicsECS::CharacterControllerWritebackSystem charWriteback;
    PhysicsECS::PhysicsWritebackSystem physicsWriteback;
    charWriteback.Update(world, 1.0f / 60.0f);
    physicsWriteback.Update(world, 1.0f / 60.0f);

    const auto* lastBody = world.GetComponent<Components::PhysicsBody>(bodyNodes.back());
    ASSERT_NE(lastBody, nullptr);
    EXPECT_TRUE(lastBody->WritebackRecord.HasCachedWorldScale);
    EXPECT_NEAR(lastBody->WritebackRecord.CachedWorldScale.x, 2.0f, 1e-4f);
    EXPECT_NEAR(world.GetComponent<ComponentTransform>(bodyNodes.back())->Position.X, 1.0, 1e-4);

    const auto* charLocal = world.GetComponent<ComponentTransform>(leafChar);
    const auto* charWorld = world.GetComponent<Components::WorldTransform>(leafChar);
    ASSERT_NE(charLocal, nullptr);
    ASSERT_NE(charWorld, nullptr);
    EXPECT_NEAR(charLocal->Position.X, 1.0, 1e-4);
    EXPECT_NEAR(charWorld->Position.X, leafPos.X, 1e-4);
    Components::WorldTransform recomposed{};
    Components::ComposeWorldPose(*world.GetComponent<Components::WorldTransform>(bodyNodes.back()),
                                 *charLocal, recomposed);
    EXPECT_NEAR(recomposed.Position.X, leafPos.X, 1e-4);
}

// A step moves the Transform of a parent. A later write to a WorldTransform of the parent's chunk does not hide the
// move: neither a write to another entity nor the pose of the parent that is drawn between two steps.
TEST(PhysicsWriteback, ParentPoseComesFromItsTransformWhateverItsChunkHolds)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    for (const int warmFrames : {0, 2})
    {
        for (const bool drawnPose : {false, true})
        {
            SCOPED_TRACE(testing::Message() << "warm frames " << warmFrames
                                            << (drawnPose ? ", drawn pose of the parent" : ", write to a chunk mate"));
            ScopedPhysicsWorldService service(settings);
            auto& physics = PhysicsECS::PhysicsWorldService::Get();
            const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
            ASSERT_TRUE(shape.IsValid());

            ECS::World world;
            const ECS::EntityHandle parent = CreateParentPoseEntity(
                world, Mathematics::WorldPosition(0.0, 0.0, 0.0), Mathematics::Quaternion::Identity());
            const ECS::EntityHandle chunkMate = CreateParentPoseEntity(
                world, Mathematics::WorldPosition(0.0, 0.0, 50.0), Mathematics::Quaternion::Identity());
            const auto [child, childHandle] = CreateDynamicWritebackEntity(
                world, physics, shape, Mathematics::WorldPosition(5.0, 0.0, 0.0),
                Mathematics::Quaternion::Identity(), parent);
            ASSERT_TRUE(childHandle.IsValid());

            PhysicsECS::PhysicsWritebackSystem writeback;
            for (int frame = 0; frame < warmFrames; ++frame)
            {
                world.NextGlobalSystemVersion();
                writeback.Update(world, 1.0f / 60.0f);
            }

            world.NextGlobalSystemVersion();
            world.GetComponentForWrite<ComponentTransform>(parent)->Position.X = 1.0;
            world.NextGlobalSystemVersion();
            world.GetComponentForWrite<Components::WorldTransform>(drawnPose ? parent : chunkMate)->Position.X = 0.5;
            writeback.Update(world, 1.0f / 60.0f);
            EXPECT_NEAR(world.GetComponent<ComponentTransform>(child)->Position.X, 4.0, 1e-4);
        }
    }
}

// The cost of a parent that moves is the cost of its own chain: the parents of the resting bodies are not composed
// again, and a body that moves under a parent at rest composes no parent. A warm frame allocates nothing.
TEST(PhysicsWriteback, AMovingParentComposesOnlyItsOwnChain)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    constexpr int kRestingChains = 16;
    std::vector<ECS::EntityHandle> restingBodies;
    Physics::BodyHandle firstRestingHandle{};
    for (int index = 0; index < kRestingChains; ++index)
    {
        const float64 z = 10.0 + 4.0 * index;
        const ECS::EntityHandle root = CreateParentPoseEntity(
            world, Mathematics::WorldPosition(0.0, 0.0, z), Mathematics::Quaternion::Identity());
        const ECS::EntityHandle middle = CreateParentPoseEntity(
            world, Mathematics::WorldPosition(1.0, 0.0, 0.0), Mathematics::Quaternion::Identity(), root);
        const auto [body, handle] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(5.0, 0.0, z), Mathematics::Quaternion::Identity(),
            middle);
        restingBodies.push_back(body);
        if (index == 0)
            firstRestingHandle = handle;
    }
    const ECS::EntityHandle platform = CreateParentPoseEntity(
        world, Mathematics::WorldPosition(0.0, 0.0, 0.0), Mathematics::Quaternion::Identity());
    const auto [passenger, passengerHandle] = CreateDynamicWritebackEntity(
        world, physics, shape, Mathematics::WorldPosition(5.0, 0.0, 0.0), Mathematics::Quaternion::Identity(),
        platform);
    ASSERT_TRUE(firstRestingHandle.IsValid() && passengerHandle.IsValid());

    Engine::Renderer::TransformHierarchySystem hierarchy;
    hierarchy.Update(world, 1.0f / 60.0f);

    PhysicsECS::PhysicsWritebackSystem writeback;
    const auto runFrame = [&world, &writeback]()
    {
        writeback.Update(world, 1.0f / 60.0f);
        world.NextGlobalSystemVersion();
        return writeback.GetParentPosesComposedForTests();
    };
    runFrame();
    runFrame();
    EXPECT_EQ(runFrame(), 0u) << "no parent moved";

    for (int frame = 1; frame <= 4; ++frame)
    {
        PlaceEntityAt(world, platform, Mathematics::WorldPosition(0.25 * frame, 0.0, 0.0));
        const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
        EXPECT_EQ(runFrame(), 1u) << "frame " << frame << ": one parent moved";
        if (frame > 1)
        {
            EXPECT_EQ(allocations.Count(), 0u) << "frame " << frame;
        }
        EXPECT_NEAR(world.GetComponent<ComponentTransform>(passenger)->Position.X, 5.0 - 0.25 * frame, 1e-4);
    }
    for (const ECS::EntityHandle body : restingBodies)
        EXPECT_NEAR(world.GetComponent<ComponentTransform>(body)->Position.X, 4.0, 1e-4);

    Physics::Transform moved{};
    moved.position = Mathematics::WorldPosition(7.0, 0.0, 10.0);
    physics.SetBodyTransform(firstRestingHandle, moved);
    EXPECT_EQ(runFrame(), 0u) << "a body moved and its parents did not";
    EXPECT_NEAR(world.GetComponent<ComponentTransform>(restingBodies.front())->Position.X, 6.0, 1e-4);
}

// Bodies under resting parents keep the poses of their parents when another parented body leaves the world. The body
// that leaves is alone in its chunk, so nothing marks the Parent columns as changed.
TEST(PhysicsWriteback, ABodyThatLeavesDoesNotMakeTheOthersComposeTheirParentsAgain)
{
    using namespace GameEngine;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    ECS::EntityHandle leaver{};
    for (int index = 0; index < 4; ++index)
    {
        const float64 z = 10.0 * index;
        const ECS::EntityHandle parent = CreateParentPoseEntity(
            world, Mathematics::WorldPosition(1.0, 0.0, z), Mathematics::Quaternion::Identity());
        const auto [body, handle] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(5.0, 0.0, z), Mathematics::Quaternion::Identity(),
            parent);
        ASSERT_TRUE(handle.IsValid());
        if (index == 0)
        {
            leaver = body;
            world.AddComponentImmediate(leaver, Components::RuntimeOnlyEntity{});
        }
    }

    PhysicsECS::PhysicsWritebackSystem writeback;
    const auto runFrame = [&world, &writeback]()
    {
        writeback.Update(world, 1.0f / 60.0f);
        world.NextGlobalSystemVersion();
        return writeback.GetParentPosesComposedForTests();
    };
    runFrame();
    ASSERT_EQ(runFrame(), 0u) << "no parent moved";

    world.DestroyEntityImmediate(leaver);
    EXPECT_EQ(runFrame(), 0u) << "the frame of the destroy";
    EXPECT_EQ(runFrame(), 0u) << "the frame after the destroy";
}

// Static bodies under resting parents cost the writeback no visit. A parent that moves gives each body under it its
// new local pose, also after another body left the world and the last row took its place.
TEST(PhysicsWriteback, ParentedBodiesAreVisitedOnlyWhenTheyOrAnAncestorMoved)
{
    using namespace GameEngine;

    constexpr int kParents = 4;
    constexpr int kBodies = 10000;
    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    settings.maxBodies = kBodies + 1;
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    std::array<ECS::EntityHandle, kParents> parents{};
    std::array<float64, kParents> parentX{};
    for (ECS::EntityHandle& parent : parents)
        parent = CreateParentPoseEntity(world, WorldPosition(0.0, 0.0, 0.0), Mathematics::Quaternion::Identity());
    std::vector<ECS::EntityHandle> bodies;
    for (int index = 0; index < kBodies; ++index)
    {
        const auto [body, handle] = CreateDynamicWritebackEntity(
            world, physics, shape, WorldPosition(2.0 * index, 0.0, 0.0), Mathematics::Quaternion::Identity(),
            parents[index % kParents], Physics::MotionType::Static);
        ASSERT_TRUE(handle.IsValid());
        bodies.push_back(body);
    }

    PhysicsECS::PhysicsWritebackSystem writeback;
    const auto runFrame = [&world, &writeback]()
    {
        writeback.Update(world, 1.0f / 60.0f);
        world.NextGlobalSystemVersion();
        return PhysicsECS::PhysicsWorldService::GetLastReadCounts().WritebackBodiesChecked;
    };
    const auto moveParent = [&world, &parents, &parentX](int parent, float64 x)
    {
        parentX[parent] = x;
        PlaceEntityAt(world, parents[parent], WorldPosition(x, 0.0, 0.0));
    };
    const auto countWrongPoses = [&world, &bodies, &parentX]()
    {
        int wrong = 0;
        for (int index = 0; index < kBodies; ++index)
        {
            const auto* local = world.GetComponent<Components::Transform>(bodies[index]);
            wrong += local && std::abs(local->Position.X - (2.0 * index - parentX[index % kParents])) > 1e-4 ? 1 : 0;
        }
        return wrong;
    };
    // The frame after a write visits the chunks that the write marked.
    runFrame();
    runFrame();
    EXPECT_EQ(runFrame(), 0u) << "bodies at rest were visited";

    moveParent(1, 3.0);
    EXPECT_EQ(runFrame(), static_cast<uint32>(kBodies / kParents)) << "the bodies of the parent that moved";
    EXPECT_EQ(countWrongPoses(), 0);
    runFrame();
    EXPECT_EQ(runFrame(), 0u) << "after a parent moved";

    world.DestroyEntityImmediate(bodies[5]);
    runFrame();
    EXPECT_EQ(countWrongPoses(), 0);
    runFrame();
    EXPECT_EQ(runFrame(), 0u) << "after a body left the world";
    moveParent(2, 7.0);
    runFrame();
    EXPECT_EQ(countWrongPoses(), 0) << "after a body left the world and a parent moved";
}

// A change of one parent relation costs the bodies whose own chain of parents changed. The other bodies keep the poses
// of their parents, also when an unrelated entity gets a parent, changes it or leaves, and when a parent takes another
// row because its neighbor left.
TEST(PhysicsWriteback, AChangedParentCostsOnlyTheBodiesUnderIt)
{
    using namespace GameEngine;

    constexpr int kParents = 4;
    constexpr int kBodies = 1000;
    constexpr uint32 kBodiesOfOneParent = kBodies / kParents;
    const Mathematics::Quaternion noRotation = Mathematics::Quaternion::Identity();
    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    settings.maxBodies = kBodies + 3;
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    const ECS::EntityHandle neighbor = CreateParentPoseEntity(world, WorldPosition(0.0, 0.0, 0.0), noRotation);
    std::array<ECS::EntityHandle, kParents> parents{};
    std::array<float64, kParents> parentX{};
    for (ECS::EntityHandle& parent : parents)
        parent = CreateParentPoseEntity(world, WorldPosition(0.0, 0.0, 0.0), noRotation);
    std::vector<ECS::EntityHandle> bodies;
    std::vector<int> parentOfBody;
    for (int index = 0; index < kBodies; ++index)
    {
        const auto [body, handle] =
            CreateDynamicWritebackEntity(world, physics, shape, WorldPosition(2.0 * index, 0.0, 0.0), noRotation,
                                         parents[index % kParents], Physics::MotionType::Static);
        ASSERT_TRUE(handle.IsValid());
        bodies.push_back(body);
        parentOfBody.push_back(index % kParents);
    }
    // Two parents at rest over one more body. Their rows in the table of ancestors move when it closes its gaps.
    const ECS::EntityHandle upper = CreateParentPoseEntity(world, WorldPosition(0.0, 0.0, 0.0), noRotation);
    const ECS::EntityHandle lower = CreateParentPoseEntity(world, WorldPosition(1.0, 0.0, 0.0), noRotation, upper);
    const ECS::EntityHandle bodyUnderChain =
        CreateDynamicWritebackEntity(world, physics, shape, WorldPosition(5.0, 0.0, 3.0), noRotation, lower,
                                     Physics::MotionType::Static).first;
    // A body whose chain ends at an entity with no Transform.
    const ECS::EntityHandle folder = world.CreateEntity();
    const ECS::EntityHandle inFolder = CreateParentPoseEntity(world, WorldPosition(0.0, 0.0, 0.0), noRotation, folder);
    CreateDynamicWritebackEntity(world, physics, shape, WorldPosition(5.0, 0.0, 6.0), noRotation, inFolder,
                                 Physics::MotionType::Static);

    PhysicsECS::PhysicsWritebackSystem writeback;
    const auto expectFrame = [&](uint32 bodiesChecked, uint32 parentPosesComposed, const char* change)
    {
        writeback.Update(world, 1.0f / 60.0f);
        world.NextGlobalSystemVersion();
        EXPECT_EQ(PhysicsECS::PhysicsWorldService::GetLastReadCounts().WritebackBodiesChecked, bodiesChecked)
            << change;
        EXPECT_EQ(writeback.GetParentPosesComposedForTests(), parentPosesComposed) << change;
        int wrong = 0;
        for (int index = 0; index < kBodies; ++index)
        {
            const auto* local = world.GetComponent<Components::Transform>(bodies[index]);
            wrong += std::abs(local->Position.X - (2.0 * index - parentX[parentOfBody[index]])) > 1e-4 ? 1 : 0;
        }
        EXPECT_EQ(wrong, 0) << change;
    };
    // The frame after a write visits the chunks that the write marked.
    const auto settle = [&world, &writeback]()
    {
        for (int frame = 0; frame < 3; ++frame)
        {
            writeback.Update(world, 1.0f / 60.0f);
            world.NextGlobalSystemVersion();
        }
    };
    settle();
    expectFrame(0u, 0u, "at rest");

    const ECS::EntityHandle prop =
        CreateParentPoseEntity(world, WorldPosition(1.0, 0.0, 0.0), noRotation, parents[0]);
    expectFrame(0u, 0u, "an entity with no body got a parent");
    world.GetComponentForWrite<Components::Parent>(prop)->Entity = parents[1];
    expectFrame(0u, 0u, "an entity with no body got another parent");
    world.DestroyEntityImmediate(prop);
    expectFrame(0u, 0u, "an entity with no body left");

    world.DestroyEntityImmediate(neighbor);
    expectFrame(0u, 0u, "a parent took the row of its neighbor");
    for (int parent = 0; parent < kParents; ++parent)
    {
        parentX[parent] = 3.0 + parent;
        PlaceEntityAt(world, parents[parent], WorldPosition(parentX[parent], 0.0, 0.0));
    }
    expectFrame(kBodies, kParents, "each parent moved from its new row");
    settle();

    parentOfBody[5] = 2;
    world.GetComponentForWrite<Components::Parent>(bodies[5])->Entity = parents[2];
    expectFrame(1u, 0u, "one body got another parent");
    settle();
    expectFrame(0u, 0u, "after one body got another parent");

    // The first body under the changed parent walks the chain, and the others find it. Each round adds and drops an
    // ancestor, so the rounds also close the gaps in the table of ancestors.
    for (int round = 0; round < 8; ++round)
    {
        SCOPED_TRACE(round);
        const ECS::EntityHandle grandparent =
            CreateParentPoseEntity(world, WorldPosition(10.0, 0.0, 0.0), noRotation);
        world.AddComponentImmediate(parents[3], Components::Parent{grandparent});
        parentX[3] += 10.0;
        expectFrame(kBodiesOfOneParent, 1u, "one parent got a parent");
        settle();
        PlaceEntityAt(world, grandparent, WorldPosition(20.0, 0.0, 0.0));
        parentX[3] += 10.0;
        expectFrame(kBodiesOfOneParent, 2u, "the parent of a parent moved");
        settle();

        world.DestroyEntityImmediate(grandparent);
        parentX[3] -= 20.0;
        expectFrame(kBodiesOfOneParent, 1u, "the parent of a parent left");
        settle();
    }
    expectFrame(0u, 0u, "after the parent of a parent left");

    PlaceEntityAt(world, upper, WorldPosition(10.0, 0.0, 0.0));
    expectFrame(1u, 2u, "the upper parent of a chain at rest moved");
    EXPECT_NEAR(world.GetComponent<Components::Transform>(bodyUnderChain)->Position.X, -6.0, 1e-4);
}

// The entities of a new world have the handles of the old one. A body there follows its own parent from the first
// frame on.
TEST(PhysicsWriteback, ABodyDoesNotTakeThePoseOfAParentInTheWorldBefore)
{
    using namespace GameEngine;

    const Mathematics::Quaternion noRotation = Mathematics::Quaternion::Identity();
    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    PhysicsECS::PhysicsWritebackSystem writeback;
    ECS::EntityHandle parentBefore{};
    for (const float64 parentX : {3.0, 100.0})
    {
        ECS::World world;
        const ECS::EntityHandle parent = CreateParentPoseEntity(world, WorldPosition(parentX, 0.0, 0.0), noRotation);
        const ECS::EntityHandle body =
            CreateDynamicWritebackEntity(world, physics, shape, WorldPosition(5.0, 0.0, 0.0), noRotation, parent,
                                         Physics::MotionType::Static).first;
        if (parentBefore.IsValid())
            ASSERT_EQ(parent, parentBefore);
        parentBefore = parent;

        writeback.Update(world, 1.0f / 60.0f);
        EXPECT_NEAR(world.GetComponent<Components::Transform>(body)->Position.X, 5.0 - parentX, 1e-4);
    }
}

// A body can come from the world before with an entry that names the row of its new parent. A folder with no Transform
// places nothing, so the body at rest directly under it is not written a second time.
TEST(PhysicsWriteback, AnEntryOfTheWorldBeforeDoesNotMakeAFolderAPlacedParent)
{
    using namespace GameEngine;

    const Mathematics::Quaternion noRotation = Mathematics::Quaternion::Identity();
    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());
    const auto addBody = [&](ECS::World& world, ECS::EntityHandle parent)
    {
        return CreateDynamicWritebackEntity(world, physics, shape, WorldPosition(5.0, 0.0, 0.0), noRotation, parent,
                                            Physics::MotionType::Static)
            .first;
    };

    PhysicsECS::PhysicsWritebackSystem writeback;
    ECS::World worldBefore;
    const ECS::EntityHandle parentBefore =
        CreateParentPoseEntity(worldBefore, WorldPosition(3.0, 0.0, 0.0), noRotation);
    const ECS::EntityHandle bodyBefore = addBody(worldBefore, parentBefore);
    writeback.Update(worldBefore, 1.0f / 60.0f);

    ECS::World world;
    const ECS::EntityHandle folder = world.CreateEntity();
    const ECS::EntityHandle body = addBody(world, folder);
    ASSERT_EQ(folder, parentBefore);
    ASSERT_EQ(body, bodyBefore);
    // The chain of the second body ends at the folder and gives it the row that the entry names.
    const ECS::EntityHandle parent = CreateParentPoseEntity(world, WorldPosition(1.0, 0.0, 0.0), noRotation, folder);
    const ECS::EntityHandle bodyFurtherDown = addBody(world, parent);

    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(PhysicsECS::PhysicsWorldService::GetLastBodiesComposed(), 2u);
    for (int frame = 0; frame < 2; ++frame)
    {
        SCOPED_TRACE(testing::Message() << "frame " << frame);
        world.NextGlobalSystemVersion();
        writeback.Update(world, 1.0f / 60.0f);
        EXPECT_EQ(PhysicsECS::PhysicsWorldService::GetLastBodiesComposed(), 0u);
        EXPECT_NEAR(world.GetComponent<Components::Transform>(body)->Position.X, 5.0, 1.0e-4);
        EXPECT_NEAR(world.GetComponent<Components::Transform>(bodyFurtherDown)->Position.X, 4.0, 1.0e-4);
    }
}

namespace
{
// Runs the writeback for a crate on a platform and clears the world, as the load of the next scene does. Returns the handle
// of the crate, which the second entity of the next scene gets again.
GameEngine::ECS::EntityHandle LeaveASceneWithABodyOnABody(GameEngine::ECS::World& world,
                                                          GameEngine::Physics::ShapeHandle shape,
                                                          GameEngine::PhysicsECS::PhysicsWritebackSystem& writeback)
{
    using namespace GameEngine;
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Mathematics::Quaternion noRotation = Mathematics::Quaternion::Identity();
    const ECS::EntityHandle platform =
        CreateDynamicWritebackEntity(world, physics, shape, WorldPosition(0.0, 0.0, 0.0), noRotation, {},
                                     Physics::MotionType::Static)
            .first;
    const ECS::EntityHandle crate =
        CreateDynamicWritebackEntity(world, physics, shape, WorldPosition(0.0, 1.0, 0.0), noRotation, platform,
                                     Physics::MotionType::Static)
            .first;
    writeback.Update(world, 1.0f / 60.0f);
    world.Clear();
    return crate;
}
} // namespace

TEST(PhysicsWriteback, AnEntityWithNoBodyGetsTheHandleThatABodyHadInTheSceneBefore)
{
    using namespace GameEngine;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    const Physics::ShapeHandle shape = CreateUnitBoxShape(PhysicsECS::PhysicsWorldService::Get());
    ASSERT_TRUE(shape.IsValid());
    ECS::World world;
    PhysicsECS::PhysicsWritebackSystem writeback;
    const ECS::EntityHandle crate = LeaveASceneWithABodyOnABody(world, shape, writeback);

    const ECS::EntityHandle folder = world.CreateEntity();
    const ECS::EntityHandle lamp =
        CreateParentPoseEntity(world, WorldPosition(7.0, 0.0, 0.0), Mathematics::Quaternion::Identity(), folder);
    ASSERT_EQ(lamp, crate);
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(world.GetComponent<Components::Transform>(lamp)->Position.X, 7.0);
}

TEST(PhysicsWriteback, AKinematicBodyWithTheHandleOfABodyInTheSceneBeforeKeepsItsTransform)
{
    using namespace GameEngine;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());
    ECS::World world;
    PhysicsECS::PhysicsWritebackSystem writeback;
    const ECS::EntityHandle crate = LeaveASceneWithABodyOnABody(world, shape, writeback);

    const ECS::EntityHandle folder = world.CreateEntity();
    const ECS::EntityHandle door =
        CreateDynamicWritebackEntity(world, physics, shape, WorldPosition(2.0, 0.0, 0.0),
                                     Mathematics::Quaternion::Identity(), folder, Physics::MotionType::Kinematic)
            .first;
    world.AddComponentImmediate(door, Components::KinematicBody{});
    ASSERT_EQ(door, crate);
    // A script moved the door, and no physics step has moved its body yet.
    world.GetComponentForWrite<Components::Transform>(door)->Position.X = 7.0;
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(world.GetComponent<Components::Transform>(door)->Position.X, 7.0);
}

// An entity that no body has as a parent any more costs nothing when it moves, also in each frame.
TEST(PhysicsWriteback, AParentWhoseLastBodyLeftItCostsNothingWhenItMoves)
{
    using namespace GameEngine;

    const Mathematics::Quaternion noRotation = Mathematics::Quaternion::Identity();
    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    const ECS::EntityHandle platform = CreateParentPoseEntity(world, WorldPosition(0.0, 0.0, 0.0), noRotation);
    const ECS::EntityHandle ground = CreateParentPoseEntity(world, WorldPosition(0.0, 0.0, 0.0), noRotation);
    std::vector<ECS::EntityHandle> bodies;
    for (int index = 0; index < 8; ++index)
    {
        const auto [body, handle] = CreateDynamicWritebackEntity(
            world, physics, shape, WorldPosition(2.0 * index, 0.0, 0.0), noRotation,
            index == 0 ? platform : ground, Physics::MotionType::Static);
        ASSERT_TRUE(handle.IsValid());
        bodies.push_back(body);
    }

    PhysicsECS::PhysicsWritebackSystem writeback;
    const auto movePlatform = [&world, &writeback, platform](float64 x)
    {
        PlaceEntityAt(world, platform, WorldPosition(x, 0.0, 0.0));
        writeback.Update(world, 1.0f / 60.0f);
        world.NextGlobalSystemVersion();
        return writeback.GetParentPosesComposedForTests();
    };
    const auto localX = [&world, &bodies]()
    { return world.GetComponent<Components::Transform>(bodies[0])->Position.X; };
    movePlatform(0.0); // the first frame walks for the scale of each body
    for (int frame = 1; frame <= 4; ++frame)
    {
        EXPECT_EQ(movePlatform(frame), 1u) << "frame " << frame;
        EXPECT_NEAR(localX(), -1.0 * frame, 1e-4) << "frame " << frame;
    }

    world.GetComponentForWrite<Components::Parent>(bodies[0])->Entity = ground;
    movePlatform(5.0);
    EXPECT_NEAR(localX(), 0.0, 1e-4);
    movePlatform(6.0);
    EXPECT_EQ(movePlatform(7.0), 0u) << "no body is under the platform";

    // The platform comes back when a body does.
    world.GetComponentForWrite<Components::Parent>(bodies[0])->Entity = platform;
    movePlatform(8.0);
    EXPECT_NEAR(localX(), -8.0, 1e-4);
    movePlatform(9.0);
    EXPECT_NEAR(localX(), -9.0, 1e-4);
}

// A world where parents and their bodies come and go keeps its table of parents small, and a warm frame allocates
// nothing.
TEST(PhysicsWriteback, ParentsThatComeAndGoAllocateNothingInAWarmFrame)
{
    using namespace GameEngine;

    const Mathematics::Quaternion noRotation = Mathematics::Quaternion::Identity();
    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    std::vector<ECS::EntityHandle> parents;
    std::vector<ECS::EntityHandle> bodies;
    for (int index = 0; index < 8; ++index)
    {
        parents.push_back(CreateParentPoseEntity(world, WorldPosition(1.0, 0.0, 4.0 * index), noRotation));
        bodies.push_back(CreateDynamicWritebackEntity(world, physics, shape, WorldPosition(5.0, 0.0, 4.0 * index),
                                                      noRotation, parents.back(), Physics::MotionType::Static).first);
    }
    // In each second frame the entity above this parent dies without it. The dead entity is then the end of its chain.
    const ECS::EntityHandle orphan = CreateParentPoseEntity(world, WorldPosition(1.0, 0.0, -4.0), noRotation);
    world.AddComponentImmediate(orphan, Components::Parent{});
    CreateDynamicWritebackEntity(world, physics, shape, WorldPosition(5.0, 0.0, -4.0), noRotation, orphan,
                                 Physics::MotionType::Static);
    ECS::EntityHandle aboveOrphan{};

    PhysicsECS::PhysicsWritebackSystem writeback;
    constexpr int kWarmFrames = 64;
    for (int frame = 0; frame < 2 * kWarmFrames; ++frame)
    {
        const std::size_t picked = static_cast<std::size_t>(frame) % parents.size();
        const float64 z = 4.0 * static_cast<float64>(picked);
        world.DestroyEntityImmediate(parents[picked]);
        parents[picked] = CreateParentPoseEntity(world, WorldPosition(2.0, 0.0, z), noRotation);
        world.GetComponentForWrite<Components::Parent>(bodies[picked])->Entity = parents[picked];
        if (world.IsValid(aboveOrphan))
        {
            world.DestroyEntityImmediate(aboveOrphan);
        }
        else
        {
            aboveOrphan = CreateParentPoseEntity(world, WorldPosition(1.0, 0.0, 0.0), noRotation);
            world.GetComponentForWrite<Components::Parent>(orphan)->Entity = aboveOrphan;
        }

        std::size_t allocations = 0u;
        {
            const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
            writeback.Update(world, 1.0f / 60.0f);
            allocations = scope.Count();
        }
        world.NextGlobalSystemVersion();
        if (frame >= kWarmFrames)
        {
            EXPECT_EQ(allocations, 0u) << "frame " << frame;
        }
        EXPECT_NEAR(world.GetComponent<Components::Transform>(bodies[picked])->Position.X, 3.0, 1e-4)
            << "frame " << frame;
    }
}

// A body whose parent is a body has a visit in each frame, because nothing marks its row when the parent moves. The
// other bodies at rest have none, also a body with an empty Parent.
TEST(PhysicsWriteback, ABodyUnderABodyIsVisitedInEachFrame)
{
    using namespace GameEngine;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    const Mathematics::Quaternion noRotation = Mathematics::Quaternion::Identity();
    const ECS::EntityHandle root = CreateParentPoseEntity(world, WorldPosition(1.0, 0.0, 0.0), noRotation);
    for (int index = 0; index < 8; ++index)
    {
        CreateDynamicWritebackEntity(world, physics, shape, WorldPosition(5.0, 0.0, 10.0 + 4.0 * index), noRotation,
                                     root, Physics::MotionType::Static);
    }
    const auto [unlinked, unlinkedHandle] = CreateDynamicWritebackEntity(
        world, physics, shape, WorldPosition(5.0, 0.0, -10.0), noRotation, {}, Physics::MotionType::Static);
    world.AddComponentImmediate(unlinked, Components::Parent{});
    const auto [carrier, carrierHandle] = CreateDynamicWritebackEntity(
        world, physics, shape, WorldPosition(10.0, 0.0, 0.0), noRotation, {}, Physics::MotionType::Static);
    const auto [rider, riderHandle] = CreateDynamicWritebackEntity(
        world, physics, shape, WorldPosition(15.0, 0.0, 0.0), noRotation, carrier, Physics::MotionType::Static);
    ASSERT_TRUE(unlinkedHandle.IsValid() && carrierHandle.IsValid() && riderHandle.IsValid());
    // The rider is alone in its chunk, so no change mark tells that it leaves.
    world.AddComponentImmediate(rider, Components::RuntimeOnlyEntity{});

    PhysicsECS::PhysicsWritebackSystem writeback;
    const auto runFrame = [&world, &writeback]()
    {
        writeback.Update(world, 1.0f / 60.0f);
        world.NextGlobalSystemVersion();
        return PhysicsECS::PhysicsWorldService::GetLastReadCounts().WritebackBodiesChecked;
    };
    runFrame();
    runFrame();
    EXPECT_EQ(runFrame(), 1u) << "only the rider can have moved";
    EXPECT_EQ(runFrame(), 1u);
    EXPECT_NEAR(world.GetComponent<Components::Transform>(rider)->Position.X, 5.0, 1e-4);

    // The row of the rider is marked and its parent is a body: it still has one visit.
    world.GetComponentForWrite<Components::Transform>(rider);
    EXPECT_EQ(runFrame(), 1u) << "the rider was visited twice";

    Physics::Transform moved{};
    moved.position = WorldPosition(12.0, 0.0, 0.0);
    physics.SetBodyTransform(carrierHandle, moved);
    EXPECT_EQ(runFrame(), 2u) << "the carrier and the rider";
    EXPECT_NEAR(world.GetComponent<Components::Transform>(rider)->Position.X, 3.0, 1e-4);

    world.DestroyEntityImmediate(rider);
    EXPECT_EQ(runFrame(), 1u) << "the carrier";
}

// A write to the Transform alone, or to the WorldTransform alone, of a parented body at rest does not move the body.
// The writeback of the same frame puts back the pose that the body holds.
TEST(PhysicsWriteback, AnEditOfOnePoseOfAParentedBodyAtRestSnapsBackToTheBody)
{
    using namespace GameEngine;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    ECS::World world;
    const ECS::EntityHandle parent =
        CreateParentPoseEntity(world, WorldPosition(10.0, 0.0, 0.0), Mathematics::Quaternion::Identity());
    const auto [body, bodyHandle] = CreateDynamicWritebackEntity(
        world, physics, CreateUnitBoxShape(physics), WorldPosition(15.0, 0.0, 0.0),
        Mathematics::Quaternion::Identity(), parent, Physics::MotionType::Static);
    ASSERT_TRUE(bodyHandle.IsValid());

    PhysicsECS::PhysicsWritebackSystem writeback;
    const auto rest = [&world, &writeback]()
    {
        for (int frame = 0; frame < 3; ++frame)
        {
            writeback.Update(world, 1.0f / 60.0f);
            world.NextGlobalSystemVersion();
        }
    };
    const auto expectHeldPoses = [&world, body = body]()
    {
        EXPECT_NEAR(world.GetComponent<Components::Transform>(body)->Position.X, 5.0, 1e-4);
        EXPECT_NEAR(world.GetComponent<Components::WorldTransform>(body)->Position.X, 15.0, 1e-4);
    };
    rest();
    expectHeldPoses();

    world.GetComponentForWrite<Components::Transform>(body)->Position.X = 70.0;
    writeback.Update(world, 1.0f / 60.0f);
    expectHeldPoses();

    rest();
    world.GetComponentForWrite<Components::WorldTransform>(body)->Position.X = 70.0;
    writeback.Update(world, 1.0f / 60.0f);
    expectHeldPoses();
}

// The parent of a body can get its Transform after the body: from then on it places the body.
TEST(PhysicsWriteback, AParentThatGetsATransformLaterPlacesItsBody)
{
    using namespace GameEngine;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    ECS::World world;
    const ECS::EntityHandle parent = world.CreateEntity();
    const auto [body, bodyHandle] = CreateDynamicWritebackEntity(
        world, physics, CreateUnitBoxShape(physics), WorldPosition(15.0, 0.0, 0.0),
        Mathematics::Quaternion::Identity(), parent, Physics::MotionType::Static);
    ASSERT_TRUE(bodyHandle.IsValid());

    PhysicsECS::PhysicsWritebackSystem writeback;
    for (int frame = 0; frame < 3; ++frame)
    {
        world.NextGlobalSystemVersion();
        writeback.Update(world, 1.0f / 60.0f);
    }
    EXPECT_NEAR(world.GetComponent<Components::Transform>(body)->Position.X, 15.0, 1e-4);

    const Components::Transform placed = Components::Transform::FromTRS(
        WorldPosition(10.0, 0.0, 0.0), Mathematics::Quaternion::Identity(), Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    world.AddComponentImmediate(parent, placed);
    world.AddComponentImmediate(parent, Components::WorldTransform{placed.Position, placed.Basis});
    world.NextGlobalSystemVersion();
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_NEAR(world.GetComponent<Components::Transform>(body)->Position.X, 5.0, 1e-4);
}

namespace
{
// The poses of one entity after a frame. An entity that left the world has zeros.
struct WrittenPose
{
    std::array<std::byte, GameEngine::Components::kTransformPoseBytes> Local{};
    std::array<std::byte, GameEngine::Components::kTransformPoseBytes> World{};
    GameEngine::uint32 WorldVersion = 0;

    bool operator==(const WrittenPose&) const = default;
};

// A scene of bodies under ordinary parents, a parent of a parent, a moving body, a kinematic body and a body that has a
// parent, and the changes that a game makes to them. The same seed gives the same changes.
class ParentedBodyScript
{
public:
    explicit ParentedBodyScript(bool headless)
    {
        using namespace GameEngine;
        World.SetHeadless(headless);
        PhysicsECS::RegisterPhysicsWorldHooks(World);
        const Mathematics::Quaternion noRotation = Mathematics::Quaternion::Identity();
        m_Unrelated = CreateParentPoseEntity(World, WorldPosition(0.0, 0.0, 0.0), noRotation);
        for (std::size_t index = 0; index < kOrdinaryRoots; ++index)
        {
            const float64 z = 100.0 * static_cast<float64>(index);
            m_Parents.push_back(CreateParentPoseEntity(World, WorldPosition(0.0, 0.0, z), noRotation));
        }
        m_Parents.push_back(CreateParentPoseEntity(World, WorldPosition(3.0, 1.0, 0.0), noRotation, m_Parents[0]));
        m_Parents.push_back(CreateBoxBodyAt(World, Physics::MotionType::Dynamic, WorldPosition(0.0, 50.0, 0.0), true));
        m_Parents.push_back(
            CreateBoxBodyAt(World, Physics::MotionType::Kinematic, WorldPosition(0.0, 90.0, 0.0), true));
        World.AddComponentImmediate(m_Parents.back(), Components::KinematicBody{});
        m_Parents.push_back(CreateBoxBodyAt(World, Physics::MotionType::Static, WorldPosition(0.0, -9.0, 0.0), true));
        World.AddComponentImmediate(m_Parents.back(), Components::Parent{m_Parents[1]});
        for (int index = 0; index < 36; ++index)
            Bodies.push_back(AddBody());
    }

    void Change()
    {
        using namespace GameEngine;
        const std::size_t picked = Pick(Bodies.size());
        const ECS::EntityHandle body = Bodies[picked];
        const ECS::EntityHandle parent = m_Parents[Pick(m_Parents.size())];
        const float64 distance = 0.25 * static_cast<float64>(1u + Pick(8));
        switch (Pick(16))
        {
        case 0:
        case 1:
            if (auto* transform = World.GetComponentForWrite<Components::Transform>(parent))
                transform->Position.X += distance;
            break;
        case 2:
            if (auto* transform = World.GetComponentForWrite<Components::Transform>(parent))
            {
                transform->Basis = Components::Transform::FromTRS(
                    WorldPosition{}, Mathematics::Quaternion::Identity(),
                    Mathematics::Vector3(1.0f + static_cast<float32>(distance), 1.0f, 2.0f)).Basis;
            }
            break;
        case 3:
            World.GetComponentForWrite<Components::Parent>(body)->Entity = parent;
            break;
        case 4:
            // The new body can take the index of the destroyed one.
            World.DestroyEntityImmediate(body);
            Bodies[picked] = AddBody();
            break;
        case 5:
            World.SetEntityEnabledImmediate(body, !ECS::Entity(&World, body).IsEnabled());
            break;
        case 6:
            World.SetEntityEnabledImmediate(parent, !ECS::Entity(&World, parent).IsEnabled());
            break;
        case 7:
            MoveBody(body, distance, Physics::ActivationMode::DontActivate);
            break;
        case 8:
            MoveBody(body, distance, Physics::ActivationMode::Activate);
            break;
        case 9:
            World.GetComponentForWrite<Components::Transform>(body)->Position.Y += distance;
            break;
        case 10:
            MoveBody(parent, distance, Physics::ActivationMode::DontActivate);
            break;
        case 11:
            World.GetComponentForWrite<Components::Parent>(m_Parents[kParentUnderAParent])->Entity =
                m_Parents[Pick(kOrdinaryRoots)];
            break;
        case 12:
        {
            // The bodies of the old parent stay under an entity that is dead.
            ECS::EntityHandle& root = m_Parents[Pick(kOrdinaryRoots)];
            World.DestroyEntityImmediate(root);
            root = CreateParentPoseEntity(World, WorldPosition(distance, 0.0, 0.0), Mathematics::Quaternion::Identity());
            break;
        }
        case 13:
        {
            const ECS::EntityHandle root = m_Parents[Pick(kOrdinaryRoots)];
            if (World.HasComponent<Components::Transform>(root))
                World.RemoveComponentImmediate<Components::Transform>(root);
            else
                World.AddComponentImmediate(root, Components::Transform{});
            break;
        }
        case 14:
            // The parent of the entity that leaves keeps its place; the last parent of the chunk takes the free row.
            World.DestroyEntityImmediate(m_Unrelated);
            m_Unrelated = CreateParentPoseEntity(World, WorldPosition(distance, 0.0, 0.0),
                                                 Mathematics::Quaternion::Identity(), parent);
            break;
        default:
            break;
        }
    }

    std::vector<WrittenPose> Poses()
    {
        using namespace GameEngine;
        std::vector<WrittenPose> poses;
        for (const ECS::EntityHandle body : Bodies)
        {
            WrittenPose& pose = poses.emplace_back();
            const auto* world = World.GetComponent<Components::WorldTransform>(body);
            std::memcpy(pose.Local.data(), World.GetComponent<Components::Transform>(body), pose.Local.size());
            std::memcpy(pose.World.data(), world, pose.World.size());
            pose.WorldVersion = world->Version;
        }
        return poses;
    }

    GameEngine::ECS::World World;
    std::vector<GameEngine::ECS::EntityHandle> Bodies;

private:
    std::size_t Pick(std::size_t count) { return m_Random() % count; }

    GameEngine::ECS::EntityHandle AddBody()
    {
        using namespace GameEngine;
        const std::size_t number = m_BodiesMade++;
        const auto motionType = number % 3 == 0 ? Physics::MotionType::Dynamic : Physics::MotionType::Static;
        const ECS::EntityHandle body = CreateBoxBodyAt(
            World, motionType, WorldPosition(4.0 * static_cast<float64>(number), 5.0, 0.0), number % 2 == 0);
        World.AddComponentImmediate(body, Components::Parent{m_Parents[number % m_Parents.size()]});
        // The bodies that fall have chunks of their own, so they do not mark the chunks of the static bodies.
        if (motionType == Physics::MotionType::Dynamic)
            World.AddComponentImmediate(body, Components::RuntimeOnlyEntity{});
        return body;
    }

    void MoveBody(GameEngine::ECS::EntityHandle entity, GameEngine::float64 distance,
                  GameEngine::Physics::ActivationMode activation)
    {
        auto& physics = GameEngine::PhysicsECS::PhysicsWorldService::Get();
        const auto* body = World.GetComponent<GameEngine::Components::PhysicsBody>(entity);
        if (!body || !body->initialized)
            return;
        GameEngine::Physics::Transform pose = physics.GetBodyTransform(body->body);
        pose.position.Z += distance;
        physics.SetBodyTransform(body->body, pose, activation);
    }

    static constexpr std::size_t kOrdinaryRoots = 3u;
    static constexpr std::size_t kParentUnderAParent = kOrdinaryRoots;

    std::vector<GameEngine::ECS::EntityHandle> m_Parents;
    GameEngine::ECS::EntityHandle m_Unrelated;
    std::mt19937 m_Random{1222u};
    std::size_t m_BodiesMade = 0;
};

// The poses after each frame of the script. A new writeback system in each frame has no memory of the frame before, so
// it visits every body.
std::vector<std::vector<WrittenPose>> RunParentedBodyScript(bool headless, bool newWritebackEachFrame,
                                                            GameEngine::uint32& outBodiesChecked)
{
    using namespace GameEngine;
    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Physics::Vector3(0.0f, -1.0f, 0.0f);
    ScopedPhysicsWorldService service(settings);
    ScopedHeightFieldProvider noTerrain(nullptr);
    ParentedBodyScript script(headless);

    ECS::DisabledInHierarchySystem enableState;
    Engine::Renderer::TransformHierarchySystem hierarchy;
    PhysicsECS::PhysicsInitSystem init;
    PhysicsECS::PhysicsStepSystem step;
    PhysicsECS::PhysicsWritebackSystem writeback;
    const float32 frameDeltas[] = {1.0f / 30.0f, 1.0f / 144.0f, 1.0f / 45.0f, 1.0f / 20.0f, 1.0f / 60.0f, 1.0f / 90.0f};
    std::vector<std::vector<WrittenPose>> frames;
    outBodiesChecked = 0;
    for (std::size_t frame = 0; frame < 400; ++frame)
    {
        const float32 frameDelta = frameDeltas[frame % std::size(frameDeltas)];
        const bool changes = frame > 4;
        // A frame script changes the scene before the hierarchy pass, and a step script after it.
        const bool changesInStep = frame % 2 == 1;
        if (changes && !changesInStep)
            script.Change();
        enableState.Update(script.World, frameDelta);
        hierarchy.Update(script.World, frameDelta);
        if (changes && changesInStep)
            script.Change();
        PhysicsECS::PhysicsWritebackSystem newWriteback;
        RunBuiltPhysicsFrame(script.World, init, step, newWritebackEachFrame ? newWriteback : writeback, frameDelta);
        outBodiesChecked += PhysicsECS::PhysicsWorldService::GetLastReadCounts().WritebackBodiesChecked;
        frames.push_back(script.Poses());
    }
    return frames;
}
} // namespace

// The writeback that visits only the bodies that can have moved gives the same Transform and WorldTransform bytes and
// writes in each frame as one that visits every body, while parents and bodies move, go off and on, get another
// parent, lose their Transform, leave the world and come new. A headless world does the same with its step poses.
TEST(PhysicsWriteback, VisitingOnlyWhatMovedGivesThePosesOfAVisitToEveryBody)
{
    for (const bool headless : {false, true})
    {
        GameEngine::uint32 checked = 0;
        GameEngine::uint32 referenceChecked = 0;
        const auto poses = RunParentedBodyScript(headless, /*newWritebackEachFrame=*/false, checked);
        const auto reference = RunParentedBodyScript(headless, /*newWritebackEachFrame=*/true, referenceChecked);
        ASSERT_EQ(poses.size(), reference.size());
        for (std::size_t frame = 0; frame < poses.size(); ++frame)
        {
            for (std::size_t body = 0; body < poses[frame].size(); ++body)
            {
                ASSERT_TRUE(poses[frame][body] == reference[frame][body])
                    << "headless " << headless << ", frame " << frame << ", body " << body;
            }
        }
        EXPECT_LT(checked, referenceChecked) << "headless " << headless;
    }
}

// A static body keeps its place in the world when its parent moves. The local pose of a body under it then stays the
// same, whichever of the two bodies has the first row.
TEST(PhysicsWriteback, BodyUnderAStaticBodyKeepsItsLocalPoseWhileTheirParentMoves)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    for (const bool staticBodyFirst : {true, false})
    {
        SCOPED_TRACE(testing::Message() << "static body first " << staticBodyFirst);
        ScopedPhysicsWorldService service(settings);
        auto& physics = PhysicsECS::PhysicsWorldService::Get();
        const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
        ASSERT_TRUE(shape.IsValid());

        ECS::World world;
        const Mathematics::Quaternion noRotation = Mathematics::Quaternion::Identity();
        const ECS::EntityHandle parent =
            CreateParentPoseEntity(world, Mathematics::WorldPosition(0.0, 0.0, 0.0), noRotation);
        const auto [ground, groundHandle] =
            CreateDynamicWritebackEntity(world, physics, shape, Mathematics::WorldPosition(5.0, 0.0, 0.0), noRotation,
                                         {}, Physics::MotionType::Static);
        const auto [rider, riderHandle] =
            CreateDynamicWritebackEntity(world, physics, shape, Mathematics::WorldPosition(7.0, 0.0, 0.0));
        ASSERT_TRUE(groundHandle.IsValid() && riderHandle.IsValid());
        // The body that gets its Parent first takes the first row.
        if (staticBodyFirst)
            world.AddComponentImmediate(ground, Components::Parent{parent});
        world.AddComponentImmediate(rider, Components::Parent{ground});
        if (!staticBodyFirst)
            world.AddComponentImmediate(ground, Components::Parent{parent});

        PhysicsECS::PhysicsWritebackSystem writeback;
        for (int frame = 1; frame <= 4; ++frame)
        {
            world.NextGlobalSystemVersion();
            PlaceEntityAt(world, parent, Mathematics::WorldPosition(0.25 * frame, 0.0, 0.0));
            writeback.Update(world, 1.0f / 60.0f);
            EXPECT_NEAR(world.GetComponent<ComponentTransform>(ground)->Position.X, 5.0 - 0.25 * frame, 1e-4);
            EXPECT_NEAR(world.GetComponent<ComponentTransform>(rider)->Position.X, 2.0, 1e-4) << "frame " << frame;
        }
    }
}

TEST(PhysicsWriteback, ParentMovedSinceLastHierarchy)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);

    // (a) Direct step/writeback after TransformHierarchy evaluation (cold cache, no prior writeback).
    {
        ScopedPhysicsWorldService service(settings);
        auto& physics = PhysicsECS::PhysicsWorldService::Get();
        const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
        ASSERT_TRUE(shape.IsValid());

        ECS::World world;
        const ECS::EntityHandle root = CreateParentPoseEntity(
            world, Mathematics::WorldPosition(0.0, 0.0, 0.0), Mathematics::Quaternion::Identity());
        const auto [child, childHandle] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(5.0, 0.0, 0.0),
            Mathematics::Quaternion::Identity(), root);
        ASSERT_TRUE(childHandle.IsValid());

        Engine::Renderer::TransformHierarchySystem hierarchy;
        PhysicsECS::PhysicsStepSystem stepSystem;
        PhysicsECS::PhysicsWritebackSystem writeback;

        const float32 fixedDelta = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
        world.NextGlobalSystemVersion();
        hierarchy.Update(world, fixedDelta);
        ASSERT_NEAR(world.GetComponent<Components::WorldTransform>(root)->Position.X, 0.0, 1e-4);

        // Move root's local Transform after hierarchy evaluation, before step and writeback.
        world.NextGlobalSystemVersion();
        world.GetComponentForWrite<ComponentTransform>(root)->Position.X = 1.0;
        world.GetSimulationClock().Advance(static_cast<float64>(fixedDelta));
        ASSERT_TRUE(world.GetSimulationClock().BeginStep());
        stepSystem.Update(world, fixedDelta);
        writeback.Update(world, fixedDelta);

        const ComponentTransform* childLocal = world.GetComponent<ComponentTransform>(child);
        ASSERT_NE(childLocal, nullptr);
        EXPECT_NEAR(childLocal->Position.X, 4.0, 1e-4);

        Components::WorldTransform composed{};
        Components::ComposeWorldPose(
            Components::ComputeWorldPose(world, root), *childLocal, composed);
        EXPECT_NEAR(composed.Position.X, 5.0, 1e-4);
    }

    // (b) Warmed NonPhysicsDirectParent fast-path cache: resting dynamic child + character child +
    // multi-level ordinary chain (root -> mid -> child) when root Transform moves after hierarchy.
    {
        ScopedPhysicsWorldService service(settings);
        auto& physics = PhysicsECS::PhysicsWorldService::Get();
        const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
        ASSERT_TRUE(shape.IsValid());

        ECS::World world;
        const ECS::EntityHandle root = CreateParentPoseEntity(
            world, Mathematics::WorldPosition(0.0, 0.0, 0.0), Mathematics::Quaternion::Identity());
        const ECS::EntityHandle mid = CreateParentPoseEntity(
            world, Mathematics::WorldPosition(0.5, 0.0, 0.0), Mathematics::Quaternion::Identity(), root);
        const auto [directChild, directHandle] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(5.0, 0.0, 0.0),
            Mathematics::Quaternion::Identity(), root);
        const auto [nestedChild, nestedHandle] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(5.0, 10.0, 0.0),
            Mathematics::Quaternion::Identity(), mid);
        const auto [charChild, charHandle] = CreateCharacterWritebackEntity(
            world, physics, Mathematics::WorldPosition(5.0, 20.0, 0.0), root);
        ASSERT_TRUE(directHandle.IsValid() && nestedHandle.IsValid() && charHandle.IsValid());

        Engine::Renderer::TransformHierarchySystem hierarchy;
        PhysicsECS::PhysicsWritebackSystem writeback;
        PhysicsECS::CharacterControllerWritebackSystem charWriteback;

        // Warm 2 idle frames so NonPhysicsDirectParent fast-path cache is populated.
        for (int frame = 0; frame < 2; ++frame)
        {
            world.NextGlobalSystemVersion();
            hierarchy.Update(world, 1.0f / 60.0f);
            writeback.Update(world, 1.0f / 60.0f);
            charWriteback.Update(world, 1.0f / 60.0f);
        }
        EXPECT_NEAR(world.GetComponent<ComponentTransform>(directChild)->Position.X, 5.0, 1e-4);
        EXPECT_NEAR(world.GetComponent<ComponentTransform>(nestedChild)->Position.X, 4.5, 1e-4);
        EXPECT_NEAR(world.GetComponent<ComponentTransform>(charChild)->Position.X, 5.0, 1e-4);

        // Move root's local Transform without re-running TransformHierarchySystem.
        world.NextGlobalSystemVersion();
        world.GetComponentForWrite<ComponentTransform>(root)->Position.X = 1.0;
        writeback.Update(world, 1.0f / 60.0f);
        charWriteback.Update(world, 1.0f / 60.0f);

        EXPECT_NEAR(world.GetComponent<ComponentTransform>(directChild)->Position.X, 4.0, 1e-4);
        EXPECT_NEAR(world.GetComponent<ComponentTransform>(nestedChild)->Position.X, 3.5, 1e-4);
        EXPECT_NEAR(world.GetComponent<ComponentTransform>(charChild)->Position.X, 4.0, 1e-4);

        // Re-running TransformHierarchySystem syncs WorldTransforms cleanly to X = 5.0.
        world.NextGlobalSystemVersion();
        hierarchy.Update(world, 1.0f / 60.0f);
        EXPECT_NEAR(world.GetComponent<Components::WorldTransform>(directChild)->Position.X, 5.0, 1e-4);
        EXPECT_NEAR(world.GetComponent<Components::WorldTransform>(nestedChild)->Position.X, 5.0, 1e-4);
        EXPECT_NEAR(world.GetComponent<Components::WorldTransform>(charChild)->Position.X, 5.0, 1e-4);
    }
}

namespace
{
class OrdinaryParentStepMoverSystem : public GameEngine::ECS::ISystem
{
public:
    static constexpr GameEngine::ECS::SystemCadence Cadence = GameEngine::ECS::SystemCadence::Simulation;

    OrdinaryParentStepMoverSystem(GameEngine::ECS::EntityHandle root, GameEngine::float64 stepDeltaX)
        : m_Root(root), m_StepDeltaX(stepDeltaX)
    {
    }

    const char* GetName() const override { return "OrdinaryParentStepMover"; }
    void Update(GameEngine::ECS::World& world, GameEngine::float32 /*deltaTime*/) override
    {
        if (auto* xf = world.GetComponentForWrite<GameEngine::Components::Transform>(m_Root))
            xf->Position.X += m_StepDeltaX;
    }

private:
    GameEngine::ECS::EntityHandle m_Root{};
    GameEngine::float64 m_StepDeltaX = 0.0;
};
} // namespace

TEST(PhysicsWriteback, OrdinaryParentMoveOneStepVsThreeStepParityAcrossSiblingsAndWorldOnlyAnchor)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);

    struct ParityResult
    {
        float64 SiblingABackendX = 0.0;
        float64 SiblingBBackendX = 0.0;
        float64 SiblingALocalX = 0.0;
        float64 SiblingBLocalX = 0.0;
        float64 SiblingAWorldX = 0.0;
        float64 SiblingBWorldX = 0.0;
        float64 CharSiblingABackendX = 0.0;
        float64 CharSiblingBBackendX = 0.0;
        float64 CharSiblingALocalX = 0.0;
        float64 CharSiblingBLocalX = 0.0;
        float64 CharSiblingAWorldX = 0.0;
        float64 CharSiblingBWorldX = 0.0;
        float64 WorldAnchoredBodyLocalX = 0.0;
        float64 WorldAnchoredBodyWorldX = 0.0;
        float64 WorldAnchoredCharLocalX = 0.0;
        float64 WorldAnchoredCharWorldX = 0.0;
    };

    const auto runSchedule = [&](bool threeStepsInOneFrame) -> ParityResult
    {
        ScopedPhysicsWorldService service(settings);
        auto& physics = PhysicsECS::PhysicsWorldService::Get();
        const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
        EXPECT_TRUE(shape.IsValid());

        ECS::World world;
        PhysicsECS::RegisterPhysicsWorldHooks(world);

        const ECS::EntityHandle root = CreateParentPoseEntity(
            world, Mathematics::WorldPosition(0.0, 0.0, 0.0), Mathematics::Quaternion::Identity());
        const ECS::EntityHandle mid = CreateParentPoseEntity(
            world, Mathematics::WorldPosition(0.5, 0.0, 0.0), Mathematics::Quaternion::Identity(), root);

        const auto [siblingA, handleA] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(5.0, 10.0, 0.0),
            Mathematics::Quaternion::Identity(), mid);
        const auto [siblingB, handleB] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(7.0, 20.0, 0.0),
            Mathematics::Quaternion::Identity(), mid);
        const auto [charSiblingA, charHandleA] = CreateCharacterWritebackEntity(
            world, physics, Mathematics::WorldPosition(6.0, 30.0, 0.0), mid);
        const auto [charSiblingB, charHandleB] = CreateCharacterWritebackEntity(
            world, physics, Mathematics::WorldPosition(8.0, 40.0, 0.0), mid);

        // World-only anchor (WorldTransform without Transform) must stay preserved.
        const ECS::EntityHandle worldAnchor = world.CreateEntity();
        Components::WorldTransform anchorWorld{};
        anchorWorld.Position = Mathematics::WorldPosition(10.0, 0.0, 0.0);
        anchorWorld.Basis = ComponentTransform::FromTRS(
            anchorWorld.Position, Mathematics::Quaternion::Identity(),
            Mathematics::Vector3(1.0f, 1.0f, 1.0f)).Basis;
        anchorWorld.Version = 1u;
        world.AddComponentImmediate(worldAnchor, anchorWorld);

        const auto [worldAnchoredBody, anchoredBodyHandle] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(13.0, 50.0, 0.0),
            Mathematics::Quaternion::Identity(), worldAnchor);
        const auto [worldAnchoredChar, anchoredCharHandle] = CreateCharacterWritebackEntity(
            world, physics, Mathematics::WorldPosition(14.0, 60.0, 0.0), worldAnchor);

        EXPECT_TRUE(handleA.IsValid() && handleB.IsValid());
        EXPECT_TRUE(charHandleA.IsValid() && charHandleB.IsValid());
        EXPECT_TRUE(anchoredBodyHandle.IsValid() && anchoredCharHandle.IsValid());

        ECS::SystemScheduleBuilder builder;
        Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
        PhysicsECS::AddPhysicsSystemsToSchedule(builder);
        builder.Add<OrdinaryParentStepMoverSystem>(
            "OrdinaryParentStepMover", ECS::SystemPhase::Extraction, 2, {"TransformHierarchy"}, root, 0.1);
        ECS::SystemManager manager;
        builder.BuildAndRegisterWithWaves(manager);

        EXPECT_LE(FindSystemWave(manager, "OrdinaryParentStepMover"), FindSystemWave(manager, "PhysicsStep"));

        // Give siblingA and charSiblingA constant velocity while siblingB and charSiblingB stay at rest.
        physics.SetLinearVelocity(handleA, Physics::Vector3(3.0f, 0.0f, 0.0f));
        world.GetComponentForWrite<Components::CharacterController>(charSiblingA)->desiredVelocityX = 3.0f;

        const float32 fixedDelta = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
        if (threeStepsInOneFrame)
        {
            RunScheduledFrame(world, manager, 3.5f * fixedDelta);
        }
        else
        {
            RunScheduledFrame(world, manager, 1.5f * fixedDelta);
            RunScheduledFrame(world, manager, 1.0f * fixedDelta);
            RunScheduledFrame(world, manager, 1.0f * fixedDelta);
        }

        const float32 alpha = world.GetSimulationClock().GetAlpha();
        EXPECT_NEAR(alpha, 0.5f, 1e-4f);

        const auto expectedBodyX = [&](ECS::EntityHandle entity, Physics::BodyHandle handle)
        {
            const auto* body = world.GetComponent<Components::PhysicsBody>(entity);
            const Physics::Transform curr = physics.GetBodyTransform(handle);
            return (body->hasPrevPhysicsTransform && alpha < 1.0f)
                       ? BlendExpectedPhysicsTransform(body->prevPhysicsTransform, curr, alpha).position.X
                       : curr.position.X;
        };
        const auto expectedCharX = [&](ECS::EntityHandle entity, Physics::CharacterHandle handle)
        {
            const auto* cc = world.GetComponent<Components::CharacterController>(entity);
            const Physics::Transform curr = physics.GetCharacterTransform(handle);
            return (cc->HasPreviousPhysicsTransform && alpha < 1.0f)
                       ? BlendExpectedPhysicsTransform(cc->PreviousPhysicsTransform, curr, alpha).position.X
                       : curr.position.X;
        };

        const Components::WorldTransform resolvedMid = Components::ComputeWorldPose(world, mid);
        EXPECT_NEAR(resolvedMid.Position.X, 0.8, 1e-4);

        const auto recomposedX = [&](ECS::EntityHandle entity)
        {
            Components::WorldTransform recomposed{};
            Components::ComposeWorldPose(resolvedMid, *world.GetComponent<ComponentTransform>(entity), recomposed);
            return recomposed.Position.X;
        };
        EXPECT_NEAR(recomposedX(siblingA), expectedBodyX(siblingA, handleA), 1e-4);
        EXPECT_NEAR(recomposedX(siblingB), expectedBodyX(siblingB, handleB), 1e-4);
        EXPECT_NEAR(recomposedX(charSiblingA), expectedCharX(charSiblingA, charHandleA), 1e-4);
        EXPECT_NEAR(recomposedX(charSiblingB), expectedCharX(charSiblingB, charHandleB), 1e-4);
        EXPECT_NEAR(world.GetComponent<ComponentTransform>(worldAnchoredBody)->Position.X, 3.0, 1e-4);
        EXPECT_NEAR(world.GetComponent<ComponentTransform>(worldAnchoredChar)->Position.X, 4.0, 1e-4);

        ParityResult out{};
        out.SiblingABackendX = physics.GetBodyTransform(handleA).position.X;
        out.SiblingBBackendX = physics.GetBodyTransform(handleB).position.X;
        out.SiblingALocalX = world.GetComponent<ComponentTransform>(siblingA)->Position.X;
        out.SiblingBLocalX = world.GetComponent<ComponentTransform>(siblingB)->Position.X;
        out.SiblingAWorldX = recomposedX(siblingA);
        out.SiblingBWorldX = recomposedX(siblingB);
        out.CharSiblingABackendX = physics.GetCharacterTransform(charHandleA).position.X;
        out.CharSiblingBBackendX = physics.GetCharacterTransform(charHandleB).position.X;
        out.CharSiblingALocalX = world.GetComponent<ComponentTransform>(charSiblingA)->Position.X;
        out.CharSiblingBLocalX = world.GetComponent<ComponentTransform>(charSiblingB)->Position.X;
        out.CharSiblingAWorldX = recomposedX(charSiblingA);
        out.CharSiblingBWorldX = recomposedX(charSiblingB);
        out.WorldAnchoredBodyLocalX = world.GetComponent<ComponentTransform>(worldAnchoredBody)->Position.X;
        out.WorldAnchoredBodyWorldX = world.GetComponent<Components::WorldTransform>(worldAnchoredBody)->Position.X;
        out.WorldAnchoredCharLocalX = world.GetComponent<ComponentTransform>(worldAnchoredChar)->Position.X;
        out.WorldAnchoredCharWorldX = world.GetComponent<Components::WorldTransform>(worldAnchoredChar)->Position.X;
        return out;
    };

    const ParityResult oneStepPerFrame = runSchedule(/*threeStepsInOneFrame=*/false);
    const ParityResult threeStepsInOneFrame = runSchedule(/*threeStepsInOneFrame=*/true);

    EXPECT_NEAR(oneStepPerFrame.SiblingABackendX, threeStepsInOneFrame.SiblingABackendX, 1e-4);
    EXPECT_NEAR(oneStepPerFrame.SiblingBBackendX, threeStepsInOneFrame.SiblingBBackendX, 1e-4);
    EXPECT_NEAR(oneStepPerFrame.SiblingALocalX, threeStepsInOneFrame.SiblingALocalX, 1e-4);
    EXPECT_NEAR(oneStepPerFrame.SiblingBLocalX, threeStepsInOneFrame.SiblingBLocalX, 1e-4);
    EXPECT_NEAR(oneStepPerFrame.SiblingAWorldX, threeStepsInOneFrame.SiblingAWorldX, 1e-4);
    EXPECT_NEAR(oneStepPerFrame.SiblingBWorldX, threeStepsInOneFrame.SiblingBWorldX, 1e-4);
    EXPECT_NEAR(oneStepPerFrame.CharSiblingABackendX, threeStepsInOneFrame.CharSiblingABackendX, 1e-4);
    EXPECT_NEAR(oneStepPerFrame.CharSiblingBBackendX, threeStepsInOneFrame.CharSiblingBBackendX, 1e-4);
    EXPECT_NEAR(oneStepPerFrame.CharSiblingALocalX, threeStepsInOneFrame.CharSiblingALocalX, 1e-4);
    EXPECT_NEAR(oneStepPerFrame.CharSiblingBLocalX, threeStepsInOneFrame.CharSiblingBLocalX, 1e-4);
    EXPECT_NEAR(oneStepPerFrame.CharSiblingAWorldX, threeStepsInOneFrame.CharSiblingAWorldX, 1e-4);
    EXPECT_NEAR(oneStepPerFrame.CharSiblingBWorldX, threeStepsInOneFrame.CharSiblingBWorldX, 1e-4);
    EXPECT_NEAR(oneStepPerFrame.WorldAnchoredBodyLocalX, threeStepsInOneFrame.WorldAnchoredBodyLocalX, 1e-4);
    EXPECT_NEAR(oneStepPerFrame.WorldAnchoredBodyWorldX, threeStepsInOneFrame.WorldAnchoredBodyWorldX, 1e-4);
    EXPECT_NEAR(oneStepPerFrame.WorldAnchoredCharLocalX, threeStepsInOneFrame.WorldAnchoredCharLocalX, 1e-4);
    EXPECT_NEAR(oneStepPerFrame.WorldAnchoredCharWorldX, threeStepsInOneFrame.WorldAnchoredCharWorldX, 1e-4);

    // Steady-state writebacks under moving ordinary parent sharing across siblings allocate 0 bytes.
    {
        ScopedPhysicsWorldService service(settings);
        auto& physics = PhysicsECS::PhysicsWorldService::Get();
        const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
        ASSERT_TRUE(shape.IsValid());

        ECS::World world;
        const ECS::EntityHandle root = CreateParentPoseEntity(
            world, Mathematics::WorldPosition(0.0, 0.0, 0.0), Mathematics::Quaternion::Identity());
        const auto [sibBodyA, handleA] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(5.0, 10.0, 0.0),
            Mathematics::Quaternion::Identity(), root);
        const auto [sibBodyB, handleB] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(7.0, 20.0, 0.0),
            Mathematics::Quaternion::Identity(), root);
        const auto [sibCharA, charHandleA] = CreateCharacterWritebackEntity(
            world, physics, Mathematics::WorldPosition(6.0, 30.0, 0.0), root);
        const auto [sibCharB, charHandleB] = CreateCharacterWritebackEntity(
            world, physics, Mathematics::WorldPosition(8.0, 40.0, 0.0), root);
        ASSERT_TRUE(handleA.IsValid() && handleB.IsValid() && charHandleA.IsValid() && charHandleB.IsValid());
        (void)sibBodyA;
        (void)sibBodyB;
        (void)sibCharA;
        (void)sibCharB;

        PhysicsECS::PhysicsWritebackSystem writeback;
        PhysicsECS::CharacterControllerWritebackSystem charWriteback;

        // Warm 3 frames so caches/hash maps reach capacity.
        for (int frame = 0; frame < 3; ++frame)
        {
            world.NextGlobalSystemVersion();
            world.GetComponentForWrite<ComponentTransform>(root)->Position.X += 0.1;
            writeback.Update(world, 1.0f / 60.0f);
            charWriteback.Update(world, 1.0f / 60.0f);
        }

        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (int frame = 0; frame < 5; ++frame)
        {
            world.NextGlobalSystemVersion();
            world.GetComponentForWrite<ComponentTransform>(root)->Position.X += 0.1;
            writeback.Update(world, 1.0f / 60.0f);
            charWriteback.Update(world, 1.0f / 60.0f);
        }
        EXPECT_EQ(scope.Count(), 0u);
    }
}

TEST(Physics, AKinematicBodyUnderACharacterIsWhereTheCharacterStandsAtTheStartOfTheStep)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    ECS::World world;
    const auto [character, characterHandle] =
        CreateCharacterWritebackEntity(world, physics, WorldPosition(10.0, 60.0, 0.0));
    // The body stands at its local pose until the first step.
    const auto [shield, shieldBody] = CreateKinematicStepEntity(world, physics, CreateUnitBoxShape(physics), 1.5, 1u);
    world.AddComponentImmediate(shield, Components::Parent{character});

    PhysicsECS::PhysicsStepSystem step;
    const float32 fixedDelta = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
    world.GetSimulationClock().Advance(3.0 * static_cast<float64>(fixedDelta));
    for (const float64 characterX : {10.0, 11.0, 13.0})
    {
        world.NextGlobalSystemVersion();
        ASSERT_TRUE(world.GetSimulationClock().BeginStep());
        physics.SetCharacterPosition(characterHandle, WorldPosition(characterX, 60.0, 0.0));
        step.Update(world, fixedDelta);
        EXPECT_NEAR(physics.GetBodyTransform(shieldBody).position.X, characterX, 1.0e-4);
        EXPECT_NEAR(physics.GetBodyTransform(shieldBody).position.Y, 61.5, 1.0e-4);
    }
}

// The hierarchy takes the child of an entity with no Transform as a root, so the chain of the writeback ends there too.
TEST(PhysicsWriteback, AGrandparentWithNoTransformDoesNotPlaceItsChild)
{
    using namespace GameEngine;
    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    ECS::World world;
    const ECS::EntityHandle anchor = world.CreateEntity();
    Components::WorldTransform anchorPose{};
    anchorPose.Position.X = 10.0;
    anchorPose.Version = 1u;
    world.AddComponentImmediate(anchor, anchorPose);
    const ECS::EntityHandle parent = CreateParentPoseEntity(world, WorldPosition(1.0, 0.0, 0.0),
                                                            Mathematics::Quaternion::Identity(), anchor);
    const auto [body, bodyHandle] =
        CreateDynamicWritebackEntity(world, physics, CreateUnitBoxShape(physics), WorldPosition(20.0, 0.0, 0.0),
                                     Mathematics::Quaternion::Identity(), parent);
    ASSERT_TRUE(bodyHandle.IsValid());

    PhysicsECS::PhysicsWritebackSystem writeback;
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_NEAR(world.GetComponent<Components::Transform>(body)->Position.X, 19.0, 1.0e-4);
    EXPECT_NEAR(world.GetComponent<Components::WorldTransform>(body)->Position.X, 20.0, 1.0e-4);

    // A Transform that the anchor gets later makes it a part of the chain.
    world.AddComponentImmediate(
        anchor, Components::Transform::FromTRS(WorldPosition(10.0, 0.0, 0.0), Mathematics::Quaternion::Identity(),
                                               Mathematics::Vector3(1.0f, 1.0f, 1.0f)));
    writeback.Update(world, 1.0f / 60.0f);
    EXPECT_NEAR(world.GetComponent<Components::Transform>(body)->Position.X, 9.0, 1.0e-4);
}

TEST(Physics, MoveStepUpdatedKinematicBodiesHandlesMultipleNewBodiesAndStopsCleanly)
{
    using namespace GameEngine;
    using Components::WorldTransform;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    const auto [bodyA, handleA] = CreateKinematicStepEntity(world, physics, shape, 2.0, 1u);
    const auto [bodyB, handleB] = CreateKinematicStepEntity(world, physics, shape, 6.0, 1u);
    ASSERT_TRUE(handleA.IsValid());
    ASSERT_TRUE(handleB.IsValid());

    PhysicsECS::PhysicsStepSystem stepSystem;
    const float32 fixedDelta = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());

    // Frame 1: step 1 idle; step 2 moves A->1 and B->2; step 3 stops A at 1, moves B->4.
    world.GetSimulationClock().Advance(3.0 * static_cast<float64>(fixedDelta));
    ASSERT_TRUE(world.GetSimulationClock().BeginStep());
    stepSystem.Update(world, fixedDelta);

    world.NextGlobalSystemVersion();
    ASSERT_TRUE(world.GetSimulationClock().BeginStep());
    world.GetComponentForWrite<WorldTransform>(bodyA)->Position.X = 1.0;
    world.GetComponentForWrite<WorldTransform>(bodyB)->Position.X = 2.0;
    stepSystem.Update(world, fixedDelta);
    EXPECT_NEAR(physics.GetBodyTransform(handleA).position.X, 1.0, 1e-4);
    EXPECT_NEAR(physics.GetBodyTransform(handleB).position.X, 2.0, 1e-4);

    world.NextGlobalSystemVersion();
    ASSERT_TRUE(world.GetSimulationClock().BeginStep());
    world.GetComponentForWrite<WorldTransform>(bodyB)->Position.X = 4.0;
    stepSystem.Update(world, fixedDelta);
    EXPECT_NEAR(physics.GetBodyTransform(handleA).position.X, 1.0, 1e-4);
    EXPECT_NEAR(physics.GetLinearVelocity(handleA).x, 0.0f, 1e-4f);
    EXPECT_NEAR(physics.GetAngularVelocity(handleA).x, 0.0f, 1e-4f);
    EXPECT_NEAR(physics.GetBodyTransform(handleB).position.X, 4.0, 1e-4);
    EXPECT_GT(physics.GetLinearVelocity(handleB).x, 1.0f);

    // Frame 2: structural spawn in the same chunk must not revert diverged direct WorldTransforms.
    const auto [spawnedC, handleC] = CreateKinematicStepEntity(world, physics, shape, 10.0, 1u);
    (void)spawnedC;
    ASSERT_TRUE(handleC.IsValid());
    world.NextGlobalSystemVersion();
    world.GetSimulationClock().Advance(2.0 * static_cast<float64>(fixedDelta));
    ASSERT_TRUE(world.GetSimulationClock().BeginStep());
    stepSystem.Update(world, fixedDelta);
    ASSERT_TRUE(world.GetSimulationClock().BeginStep());
    stepSystem.Update(world, fixedDelta);
    EXPECT_NEAR(physics.GetBodyTransform(handleA).position.X, 1.0, 1e-4);
    EXPECT_NEAR(physics.GetBodyTransform(handleB).position.X, 4.0, 1e-4);
    EXPECT_NEAR(physics.GetLinearVelocity(handleB).x, 0.0f, 1e-4f);
    EXPECT_NEAR(physics.GetAngularVelocity(handleB).x, 0.0f, 1e-4f);
}

TEST(Physics, MixedChunkDirectWorldAndLocalTransformWritesStayIndependent)
{
    using namespace GameEngine;
    using Components::WorldTransform;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    const auto [bodyA, handleA] = CreateKinematicStepEntity(world, physics, shape, 2.0, 1u);
    const auto [bodyB, handleB] = CreateKinematicStepEntity(world, physics, shape, 6.0, 1u);
    ASSERT_TRUE(handleA.IsValid());
    ASSERT_TRUE(handleB.IsValid());

    PhysicsECS::PhysicsStepSystem stepSystem;
    const float32 fixedDelta = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());

    // Step 1: seed observation at initial poses.
    world.GetSimulationClock().Advance(static_cast<float64>(fixedDelta));
    ASSERT_TRUE(world.GetSimulationClock().BeginStep());
    stepSystem.Update(world, fixedDelta);

    // Frame 2 (2 steps): direct WorldTransform write on A first, then Transform write on B.
    world.NextGlobalSystemVersion();
    world.GetSimulationClock().Advance(2.0 * static_cast<float64>(fixedDelta));
    ASSERT_TRUE(world.GetSimulationClock().BeginStep());
    world.GetComponentForWrite<WorldTransform>(bodyA)->Position.X = 2.0;
    world.NextGlobalSystemVersion();
    world.GetComponentForWrite<Components::Transform>(bodyB)->Position.X = 5.0;
    stepSystem.Update(world, fixedDelta);
    EXPECT_NEAR(physics.GetBodyTransform(handleA).position.X, 1.0, 1e-3);
    EXPECT_NEAR(physics.GetBodyTransform(handleB).position.X, 5.0, 1e-3);

    // Reverse order on step 2: Transform write on B first, then direct WorldTransform write on A.
    world.NextGlobalSystemVersion();
    ASSERT_TRUE(world.GetSimulationClock().BeginStep());
    world.GetComponentForWrite<Components::Transform>(bodyB)->Position.X = 6.0;
    world.NextGlobalSystemVersion();
    world.GetComponentForWrite<WorldTransform>(bodyA)->Position.X = 7.0;
    stepSystem.Update(world, fixedDelta);
    EXPECT_NEAR(physics.GetBodyTransform(handleA).position.X, 7.0, 1e-3);
    EXPECT_NEAR(physics.GetBodyTransform(handleB).position.X, 6.0, 1e-3);
}

TEST(Physics, MultiStepSimulationCadenceKinematicMoverStepsUniformlyFromTransform)
{
    using namespace GameEngine;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics, 1.0f);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    // Version 0 lets TransformHierarchySystem perform initial resolution.
    const auto [simMover, simBody] = CreateKinematicStepEntity(world, physics, shape, 1.0, 0u);
    const auto [frameMover, frameBody] = CreateKinematicStepEntity(world, physics, shape, 5.0, 0u);
    ASSERT_TRUE(simBody.IsValid());
    ASSERT_TRUE(frameBody.IsValid());

    Engine::Renderer::TransformHierarchySystem hierarchy;
    PhysicsECS::PhysicsStepSystem stepSystem;
    const float32 fixedDelta = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());

    world.GetSimulationClock().Advance(3.0 * static_cast<float64>(fixedDelta));
    world.NextGlobalSystemVersion();
    world.GetComponentForWrite<Components::Transform>(frameMover)->Position.X = 1.5;
    world.NextGlobalSystemVersion();
    hierarchy.Update(world, 3.0f * fixedDelta);
    const uint32 worldVersionAfterHierarchy = world.GetComponent<Components::WorldTransform>(simMover)->Version;
    ASSERT_GT(worldVersionAfterHierarchy, 0u);

    // Step 1: Simulation-cadence mover updates canonical Transform to +1.0 m.
    world.NextGlobalSystemVersion();
    ASSERT_TRUE(world.GetSimulationClock().BeginStep());
    world.GetComponentForWrite<Components::Transform>(simMover)->Position.X = 1.0;
    stepSystem.Update(world, fixedDelta);
    EXPECT_NEAR(physics.GetBodyTransform(simBody).position.X, 1.0, 1.0e-3);
    EXPECT_NEAR(world.GetComponent<Components::WorldTransform>(simMover)->Position.X, 1.0, 1.0e-3);
    EXPECT_GT(world.GetComponent<Components::WorldTransform>(simMover)->Version, worldVersionAfterHierarchy);
    EXPECT_NEAR(physics.GetBodyTransform(frameBody).position.X, 0.5, 1.0e-3);

    // Step 2: idle Simulation-cadence mover stops at 1.0; Frame-cadence mover continues to 1.0.
    world.NextGlobalSystemVersion();
    ASSERT_TRUE(world.GetSimulationClock().BeginStep());
    stepSystem.Update(world, fixedDelta);
    EXPECT_NEAR(physics.GetBodyTransform(simBody).position.X, 1.0, 1.0e-3);
    EXPECT_NEAR(physics.GetLinearVelocity(simBody).x, 0.0f, 1.0e-4f);
    EXPECT_NEAR(physics.GetBodyTransform(frameBody).position.X, 1.0, 1.0e-3);

    // Step 3: Simulation-cadence mover resumes to +2.0 m; Frame-cadence mover finishes 1.5 m.
    world.NextGlobalSystemVersion();
    ASSERT_TRUE(world.GetSimulationClock().BeginStep());
    world.GetComponentForWrite<Components::Transform>(simMover)->Position.X = 2.0;
    stepSystem.Update(world, fixedDelta);
    EXPECT_NEAR(physics.GetBodyTransform(simBody).position.X, 2.0, 1.0e-3);
    EXPECT_NEAR(world.GetComponent<Components::WorldTransform>(simMover)->Position.X, 2.0, 1.0e-3);
    EXPECT_NEAR(physics.GetBodyTransform(frameBody).position.X, 1.5, 1.0e-3);

    // Frame 2: idle frame stops both bodies with zero residual velocity.
    world.GetSimulationClock().Advance(static_cast<float64>(fixedDelta));
    world.NextGlobalSystemVersion();
    hierarchy.Update(world, fixedDelta);
    world.NextGlobalSystemVersion();
    ASSERT_TRUE(world.GetSimulationClock().BeginStep());
    stepSystem.Update(world, fixedDelta);
    EXPECT_NEAR(physics.GetBodyTransform(simBody).position.X, 2.0, 1.0e-3);
    EXPECT_NEAR(physics.GetLinearVelocity(simBody).x, 0.0f, 1.0e-4f);
    EXPECT_NEAR(physics.GetBodyTransform(frameBody).position.X, 1.5, 1.0e-3);
    EXPECT_NEAR(physics.GetLinearVelocity(frameBody).x, 0.0f, 1.0e-4f);
}

TEST(Physics, DestroyedDivergentKinematicBodyIsPrunedFromStepTracking)
{
    using namespace GameEngine;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    const auto [entity, bodyHandle] = CreateKinematicStepEntity(world, physics, shape, 2.0, 1u);
    ASSERT_TRUE(bodyHandle.IsValid());

    PhysicsECS::PhysicsStepSystem stepSystem;
    const float32 fixedDelta = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
    world.GetSimulationClock().Advance(2.0 * static_cast<float64>(fixedDelta));

    ASSERT_TRUE(world.GetSimulationClock().BeginStep());
    world.GetComponentForWrite<Components::WorldTransform>(entity)->Position.X = 3.0;
    stepSystem.Update(world, fixedDelta);
    ASSERT_EQ(stepSystem.GetObservedLocalPoseCountForTests(), 1u);

    physics.DestroyBody(bodyHandle);
    world.DestroyEntityImmediate(entity);

    world.NextGlobalSystemVersion();
    ASSERT_TRUE(world.GetSimulationClock().BeginStep());
    stepSystem.Update(world, fixedDelta);
    EXPECT_EQ(stepSystem.GetObservedLocalPoseCountForTests(), 0u);
}

TEST(Physics, DualWriteQueryOnStepTwoMovesKinematicBodyImmediately)
{
    using namespace GameEngine;
    using Components::WorldTransform;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    const auto [entity, bodyHandle] = CreateKinematicStepEntity(world, physics, shape, 2.0, 1u);
    ASSERT_TRUE(bodyHandle.IsValid());

    PhysicsECS::PhysicsStepSystem stepSystem;
    const float32 fixedDelta = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
    world.GetSimulationClock().Advance(2.0 * static_cast<float64>(fixedDelta));

    ASSERT_TRUE(world.GetSimulationClock().BeginStep());
    stepSystem.Update(world, fixedDelta);

    world.NextGlobalSystemVersion();
    ASSERT_TRUE(world.GetSimulationClock().BeginStep());
    world.Query<ECS::Write<Components::Transform>, ECS::Write<WorldTransform>>().Each(
        [](ECS::EntityHandle, Components::Transform& localTransform, WorldTransform& /*worldPose*/)
        {
            localTransform.Position.X = 2.0;
        });
    stepSystem.Update(world, fixedDelta);

    EXPECT_NEAR(physics.GetBodyTransform(bodyHandle).position.X, 2.0, 1.0e-3);
    EXPECT_NEAR(world.GetComponent<WorldTransform>(entity)->Position.X, 2.0, 1.0e-3);
}

TEST(Physics, BrandNewDualWriteAfterHierarchyOnStepOneMovesImmediately)
{
    using namespace GameEngine;
    using Components::WorldTransform;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    const auto [entity, bodyHandle] = CreateKinematicStepEntity(world, physics, shape, 2.0, 0u);
    ASSERT_TRUE(bodyHandle.IsValid());

    Engine::Renderer::TransformHierarchySystem hierarchy;
    PhysicsECS::PhysicsStepSystem stepSystem;
    const float32 fixedDelta = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
    world.GetSimulationClock().Advance(2.0 * static_cast<float64>(fixedDelta));

    world.NextGlobalSystemVersion();
    world.GetComponentForWrite<Components::Transform>(entity)->Position.X = 1.0;
    world.NextGlobalSystemVersion();
    hierarchy.Update(world, 2.0f * fixedDelta);

    world.NextGlobalSystemVersion();
    ASSERT_TRUE(world.GetSimulationClock().BeginStep());
    world.Query<ECS::Write<Components::Transform>, ECS::Write<WorldTransform>>().Each(
        [](ECS::EntityHandle, Components::Transform& localTransform, WorldTransform& /*worldPose*/)
        {
            localTransform.Position.X = 2.0;
        });
    stepSystem.Update(world, fixedDelta);

    EXPECT_NEAR(physics.GetBodyTransform(bodyHandle).position.X, 2.0, 1.0e-3);
    EXPECT_NEAR(world.GetComponent<WorldTransform>(entity)->Position.X, 2.0, 1.0e-3);
}

TEST(Physics, ObservedKinematicDirectWorldTeleportPreservesPoseAfterLocalEdit)
{
    using namespace GameEngine;
    using Components::WorldTransform;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    const auto [entity, bodyHandle] = CreateKinematicStepEntity(world, physics, shape, 2.0, 1u);
    ASSERT_TRUE(bodyHandle.IsValid());

    PhysicsECS::PhysicsStepSystem stepSystem;
    const float32 fixedDelta = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
    world.GetSimulationClock().Advance(2.0 * static_cast<float64>(fixedDelta));

    ASSERT_TRUE(world.GetSimulationClock().BeginStep());
    stepSystem.Update(world, fixedDelta);

    world.NextGlobalSystemVersion();
    world.GetComponentForWrite<Components::Transform>(entity)->Position.X = 2.0;
    world.NextGlobalSystemVersion();
    Physics::Transform teleportPose = physics.GetBodyTransform(bodyHandle);
    teleportPose.position.X = 5.0;
    physics.SetBodyTransform(bodyHandle, teleportPose, Physics::ActivationMode::DontActivate);
    world.GetComponentForWrite<WorldTransform>(entity)->Position.X = 5.0;

    ASSERT_TRUE(world.GetSimulationClock().BeginStep());
    stepSystem.Update(world, fixedDelta);

    EXPECT_NEAR(physics.GetBodyTransform(bodyHandle).position.X, 5.0, 1.0e-3);
    EXPECT_NEAR(world.GetComponent<WorldTransform>(entity)->Position.X, 5.0, 1.0e-3);
}

namespace
{
// How StepSpawnDynamicBodySystem spawns its body.
struct StepSpawnOptions
{
    // Through the command queue, which runs at the end of the step.
    bool Deferred = false;
    // Under a parent that the same step spawns.
    bool Parented = false;
    GameEngine::float32 Scale = 1.0f;
};

// Spawns one dynamic box in the first step, with a Transform and no pose in its WorldTransform, as game code does.
class StepSpawnDynamicBodySystem : public GameEngine::ECS::ISystem
{
public:
    static constexpr GameEngine::ECS::SystemCadence Cadence = GameEngine::ECS::SystemCadence::Simulation;
    static constexpr GameEngine::Mathematics::WorldPosition kLocalPosition{2.0, 5.0, 0.0};
    static constexpr GameEngine::Mathematics::WorldPosition kParentPosition{10.0, 1.0, 0.0};

    StepSpawnDynamicBodySystem(StepSpawnOptions options, GameEngine::ECS::EntityHandle* outEntity)
        : m_Options(options), m_OutEntity(outEntity)
    {
    }

    const char* GetName() const override { return "StepSpawnDynamicBodySystem"; }

    void Update(GameEngine::ECS::World& world, GameEngine::float32 /*deltaTime*/) override
    {
        if (m_OutEntity->IsValid())
            return;

        const GameEngine::ECS::EntityHandle spawned = world.CreateEntity();
        if (m_Options.Parented)
        {
            const GameEngine::ECS::EntityHandle parent = world.CreateEntity();
            Add(world, parent, GameEngine::Components::Transform::FromTRS(
                                   kParentPosition, GameEngine::Mathematics::Quaternion::Identity(),
                                   GameEngine::Mathematics::Vector3(1.0f, 1.0f, 1.0f)));
            Add(world, spawned, GameEngine::Components::Parent{parent});
        }
        const GameEngine::Components::Transform transform = GameEngine::Components::Transform::FromTRS(
            kLocalPosition, GameEngine::Mathematics::Quaternion::Identity(),
            GameEngine::Mathematics::Vector3(m_Options.Scale, m_Options.Scale, m_Options.Scale));

        GameEngine::Components::PhysicsBody body{};
        body.motionType = GameEngine::Physics::MotionType::Dynamic;
        body.mass = 1.0f;
        body.gravityScale = 1.0f;

        GameEngine::Components::PhysicsCollider collider{};
        collider.layer = GameEngine::Physics::Layers::Dynamic;
        GameEngine::Components::BoxColliderShape box{0.5f, 0.5f, 0.5f};

        Add(world, spawned, transform);
        Add(world, spawned, body);
        Add(world, spawned, collider);
        Add(world, spawned, box);
        *m_OutEntity = spawned;
    }

private:
    template <typename T>
    void Add(GameEngine::ECS::World& world, GameEngine::ECS::EntityHandle entity, const T& component) const
    {
        if (m_Options.Deferred)
            world.AddComponent(entity, component);
        else
            world.AddComponentImmediate(entity, component);
    }

    StepSpawnOptions m_Options{};
    GameEngine::ECS::EntityHandle* m_OutEntity = nullptr;
};
} // namespace

TEST(PhysicsWriteback, DynamicKinematicDynamicMovingChainParityAndZeroWarmAllocs)
{
    using namespace GameEngine;
    using ComponentTransform = Components::Transform;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);

    struct ChainSample
    {
        float64 AnchorPreviousX = 0.0;
        float64 AnchorBackendX = 0.0;
        float64 KinematicWorldX = 0.0;
        float64 ChildBackendX = 0.0;
        float64 ChildLocalX = 0.0;
        float64 ChildWorldX = 0.0;
        float64 ChildComposedWorldX = 0.0;
    };

    const auto runChain = [&settings](int32 stepsPerCall, int32 frameCount, float32 trailingAlphaFraction)
    {
        ScopedPhysicsWorldService service(settings);
        auto& physics = PhysicsECS::PhysicsWorldService::Get();
        const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
        EXPECT_TRUE(shape.IsValid());

        ECS::World world;
        PhysicsECS::RegisterPhysicsWorldHooks(world);

        const auto [dynamicAnchor, anchorHandle] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(0.0, 0.0, 0.0));
        EXPECT_TRUE(anchorHandle.IsValid());
        physics.SetLinearVelocity(anchorHandle, Physics::Vector3(6.0f, 0.0f, 0.0f));

        const ECS::EntityHandle kinematicMiddle = world.CreateEntity();
        {
            Physics::BodySettings bodySettings{};
            bodySettings.shape = shape;
            bodySettings.motionType = Physics::MotionType::Kinematic;
            bodySettings.layer = Physics::Layers::Kinematic;
            bodySettings.mass = 1.0f;
            bodySettings.position = Mathematics::WorldPosition(1.0, 4.0, 0.0);
            const Physics::BodyHandle kinematicHandle = physics.CreateBody(bodySettings);
            EXPECT_TRUE(kinematicHandle.IsValid());

            const ComponentTransform local = ComponentTransform::FromTRS(
                Mathematics::WorldPosition(1.0, 4.0, 0.0), Mathematics::Quaternion::Identity(),
                Mathematics::Vector3(1.0f, 1.0f, 1.0f));
            Components::WorldTransform worldTransform{Mathematics::WorldPosition(1.0, 4.0, 0.0), local.Basis};
            worldTransform.Version = 1u;
            Components::PhysicsBody body{};
            body.body = kinematicHandle;
            body.motionType = Physics::MotionType::Kinematic;
            body.initialized = true;
            world.AddComponentImmediate(kinematicMiddle, Components::Parent{dynamicAnchor});
            world.AddComponentImmediate(kinematicMiddle, local);
            world.AddComponentImmediate(kinematicMiddle, worldTransform);
            world.AddComponentImmediate(kinematicMiddle, body);
            world.AddComponentImmediate(kinematicMiddle, Components::KinematicBody{});
        }

        const auto [dynamicChild, childHandle] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(10.0, 8.0, 0.0),
            Mathematics::Quaternion::Identity(), kinematicMiddle);
        EXPECT_TRUE(childHandle.IsValid());

        ECS::SystemScheduleBuilder builder;
        Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
        PhysicsECS::AddPhysicsSystemsToSchedule(builder);
        ECS::SystemManager manager;
        builder.BuildAndRegisterWithWaves(manager);

        const float32 fixedDelta = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
        world.GetSimulationClock().SetFixedDeltaSeconds(fixedDelta);

        for (int32 frame = 0; frame < frameCount; ++frame)
        {
            const float32 frameDelta =
                (frame == frameCount - 1)
                    ? (static_cast<float32>(stepsPerCall) + trailingAlphaFraction) * fixedDelta
                    : static_cast<float32>(stepsPerCall) * fixedDelta;
            RunScheduledFrame(world, manager, frameDelta);
        }

        ChainSample sample{};
        sample.AnchorPreviousX = world.GetComponent<Components::PhysicsBody>(dynamicAnchor)->prevPhysicsTransform.position.X;
        sample.AnchorBackendX = physics.GetBodyTransform(anchorHandle).position.X;
        sample.KinematicWorldX = world.GetComponent<Components::WorldTransform>(kinematicMiddle)->Position.X;
        sample.ChildBackendX = physics.GetBodyTransform(childHandle).position.X;
        sample.ChildLocalX = world.GetComponent<ComponentTransform>(dynamicChild)->Position.X;
        sample.ChildWorldX = world.GetComponent<Components::WorldTransform>(dynamicChild)->Position.X;
        sample.ChildComposedWorldX = Components::ComputeWorldPose(world, dynamicChild).Position.X;
        return sample;
    };

    const ChainSample visualOneStep = runChain(/*stepsPerCall=*/1, /*frameCount=*/3, 0.5f);
    const ChainSample visualThreeStep = runChain(/*stepsPerCall=*/3, /*frameCount=*/1, 0.5f);
    const float64 expectedVisualAnchorX = 0.5 * (visualOneStep.AnchorPreviousX + visualOneStep.AnchorBackendX);
    EXPECT_NEAR(visualOneStep.KinematicWorldX, expectedVisualAnchorX + 1.0, 1e-5);
    EXPECT_NEAR(visualOneStep.ChildLocalX, visualOneStep.ChildBackendX - visualOneStep.KinematicWorldX, 1e-5);
    EXPECT_NEAR(visualOneStep.ChildWorldX, 10.0, 1e-4);
    EXPECT_NEAR(visualOneStep.ChildComposedWorldX, 10.0, 1e-4);
    EXPECT_NEAR(visualThreeStep.ChildLocalX, visualOneStep.ChildLocalX, 1e-5);
    EXPECT_NEAR(visualThreeStep.ChildWorldX, visualOneStep.ChildWorldX, 1e-5);

    // Steady-state moving dynamic->kinematic->dynamic chain allocates 0 bytes on warm frames.
    {
        ScopedPhysicsWorldService service(settings);
        auto& physics = PhysicsECS::PhysicsWorldService::Get();
        const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
        ASSERT_TRUE(shape.IsValid());

        ECS::World world;
        PhysicsECS::RegisterPhysicsWorldHooks(world);

        const auto [dynamicAnchor, anchorHandle] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(0.0, 0.0, 0.0));
        ASSERT_TRUE(anchorHandle.IsValid());
        physics.SetLinearVelocity(anchorHandle, Physics::Vector3(6.0f, 0.0f, 0.0f));

        const ECS::EntityHandle kinematicMiddle = world.CreateEntity();
        {
            Physics::BodySettings bodySettings{};
            bodySettings.shape = shape;
            bodySettings.motionType = Physics::MotionType::Kinematic;
            bodySettings.layer = Physics::Layers::Kinematic;
            bodySettings.mass = 1.0f;
            bodySettings.position = Mathematics::WorldPosition(1.0, 4.0, 0.0);
            const Physics::BodyHandle kinematicHandle = physics.CreateBody(bodySettings);
            ASSERT_TRUE(kinematicHandle.IsValid());

            const ComponentTransform local = ComponentTransform::FromTRS(
                Mathematics::WorldPosition(1.0, 4.0, 0.0), Mathematics::Quaternion::Identity(),
                Mathematics::Vector3(1.0f, 1.0f, 1.0f));
            Components::WorldTransform worldTransform{Mathematics::WorldPosition(1.0, 4.0, 0.0), local.Basis};
            worldTransform.Version = 1u;
            Components::PhysicsBody body{};
            body.body = kinematicHandle;
            body.motionType = Physics::MotionType::Kinematic;
            body.initialized = true;
            world.AddComponentImmediate(kinematicMiddle, Components::Parent{dynamicAnchor});
            world.AddComponentImmediate(kinematicMiddle, local);
            world.AddComponentImmediate(kinematicMiddle, worldTransform);
            world.AddComponentImmediate(kinematicMiddle, body);
            world.AddComponentImmediate(kinematicMiddle, Components::KinematicBody{});
        }

        const auto [dynamicChild, childHandle] = CreateDynamicWritebackEntity(
            world, physics, shape, Mathematics::WorldPosition(10.0, 8.0, 0.0),
            Mathematics::Quaternion::Identity(), kinematicMiddle);
        ASSERT_TRUE(childHandle.IsValid());
        (void)dynamicChild;

        ECS::SystemScheduleBuilder builder;
        Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
        PhysicsECS::AddPhysicsSystemsToSchedule(builder);
        ECS::SystemManager manager;
        builder.BuildAndRegisterWithWaves(manager);

        const float32 fixedDelta = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
        world.GetSimulationClock().SetFixedDeltaSeconds(fixedDelta);

        for (int32 warm = 0; warm < 4; ++warm)
            RunScheduledFrame(world, manager, fixedDelta);

        const Memory::AllocationCountScope allocationScope(Memory::CountWindow::ThisThread);
        for (int32 frame = 0; frame < 6; ++frame)
            RunScheduledFrame(world, manager, fixedDelta);
        EXPECT_EQ(allocationScope.Count(), 0u)
            << "steady-state dynamic->kinematic->dynamic writeback + hierarchy must allocate 0 bytes";
    }
}

TEST(PhysicsStep, StepSpawnedBodyInitializesAndSimulatesImmediately)
{
    using namespace GameEngine;

    ScopedPhysicsWorldService service(SmallDeterministicSettings());
    ECS::World world;
    PhysicsECS::RegisterPhysicsWorldHooks(world);

    ECS::EntityHandle spawnedEntity{};
    ECS::SystemScheduleBuilder builder;
    Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    builder.Add<StepSpawnDynamicBodySystem>("StepSpawnDynamicBody", ECS::SystemPhase::Early, 0, {}, StepSpawnOptions{},
                                            &spawnedEntity);
    ECS::SystemManager manager;
    builder.BuildAndRegisterWithWaves(manager);

    const float32 fixedDelta = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
    RunScheduledFrame(world, manager, 3.0f * fixedDelta);

    ASSERT_TRUE(spawnedEntity.IsValid());
    const auto* spawnedBody = world.GetComponent<Components::PhysicsBody>(spawnedEntity);
    ASSERT_NE(spawnedBody, nullptr);
    EXPECT_TRUE(spawnedBody->initialized);
    ASSERT_TRUE(spawnedBody->body.IsValid());
    // Semi-implicit Euler over 3 steps at 60 Hz drops from 5.0 to ~4.9837 (prev pose after step 2 is ~4.9918).
    EXPECT_LT(PhysicsECS::PhysicsWorldService::Get().GetBodyTransform(spawnedBody->body).position.Y, 4.985)
        << "Body spawned inside step 1 must initialize immediately and solve all 3 steps of the frame";
    EXPECT_LT(world.GetComponent<Components::WorldTransform>(spawnedEntity)->Position.Y, 4.995)
        << "Writeback must publish the falling pose below the initial Y = 5.0";
    EXPECT_GT(PhysicsECS::PhysicsWorldService::GetLastReadCounts().InitBodiesChecked, 0u)
        << "The count of checked bodies must hold the bodies that a step checks";
    EXPECT_EQ(PhysicsECS::PhysicsWorldService::GetLastReadCounts().InitCollidersGathered, 1u)
        << "The count of the frame must hold the collider that its first step gathered";

    world.Clear();
    world.ProcessCommands();
}

// A body that a step spawns is built where its Transform and its parents' Transforms place it, at that scale: the
// hierarchy has not resolved its WorldTransform when the step builds it.
TEST(PhysicsStep, StepSpawnedBodyIsBuiltAtItsAuthoredPose)
{
    using namespace GameEngine;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Physics::Vector3(0.0f, 0.0f, 0.0f);
    const StepSpawnOptions spawns[] = {
        {false, false, 1.0f}, {false, true, 1.0f}, {false, false, 2.0f},
        {true, false, 1.0f},  {true, true, 1.0f},  {true, false, 2.0f},
    };
    for (const StepSpawnOptions& spawn : spawns)
    {
        for (const int stepsPerFrame : {1, 3})
        {
            SCOPED_TRACE(testing::Message() << (spawn.Deferred ? "deferred" : "immediate")
                                            << (spawn.Parented ? ", parented" : "") << ", scale " << spawn.Scale
                                            << ", steps per frame " << stepsPerFrame);
            ScopedPhysicsWorldService service(settings);
            ECS::World world;
            PhysicsECS::RegisterPhysicsWorldHooks(world);
            ECS::EntityHandle spawned{};
            ECS::SystemScheduleBuilder builder;
            Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
            PhysicsECS::AddPhysicsSystemsToSchedule(builder);
            builder.Add<StepSpawnDynamicBodySystem>("StepSpawnDynamicBody", ECS::SystemPhase::Early, 0, {}, spawn,
                                                    &spawned);
            ECS::SystemManager manager;
            builder.BuildAndRegisterWithWaves(manager);

            // A deferred spawn of the last step of a frame is built in the next frame.
            const float32 fixedDelta = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
            world.GetSimulationClock().SetFixedDeltaSeconds(fixedDelta);
            for (int frame = 0; frame < 2; ++frame)
                RunScheduledFrame(world, manager, static_cast<float32>(stepsPerFrame) * fixedDelta);

            Mathematics::WorldPosition expected = StepSpawnDynamicBodySystem::kLocalPosition;
            if (spawn.Parented)
            {
                expected.X += StepSpawnDynamicBodySystem::kParentPosition.X;
                expected.Y += StepSpawnDynamicBodySystem::kParentPosition.Y;
            }
            const auto* body = world.GetComponent<Components::PhysicsBody>(spawned);
            ASSERT_NE(body, nullptr);
            ASSERT_TRUE(body->initialized);
            const auto& physics = PhysicsECS::PhysicsWorldService::Get();
            const Mathematics::WorldPosition built = physics.GetBodyTransform(body->body).position;
            EXPECT_NEAR(built.X, expected.X, 1e-4);
            EXPECT_NEAR(built.Y, expected.Y, 1e-4);
            const Components::WorldTransform authored = Components::ComputeWorldPose(world, spawned);
            EXPECT_NEAR(authored.Position.X, expected.X, 1e-4) << "the writeback moved the Transform";
            EXPECT_NEAR(authored.Position.Y, expected.Y, 1e-4) << "the writeback moved the Transform";
            EXPECT_NEAR(world.GetComponent<Components::Transform>(spawned)->GetScale().x, spawn.Scale, 1e-4f);

            std::vector<Physics::BodyBounds> found;
            physics.GetDynamicBodiesInAABB(Physics::WorldBox{built, Physics::Vector3(4.0f, 4.0f, 4.0f)}, found);
            ASSERT_EQ(found.size(), 1u);
            EXPECT_NEAR(found.front().bounds.HalfExtents.x, 0.5f * spawn.Scale, 0.05f) << "the scale of the collider";

            world.Clear();
            world.ProcessCommands();
        }
    }
}

TEST(PhysicsPoseWriteback, TransformHierarchyLatePreservesPhysicsChildWorldTransformAndPropagatesAttachments)
{
    using namespace GameEngine;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    ScopedPhysicsWorldService service(settings);
    auto& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle shape = CreateUnitBoxShape(physics);
    ASSERT_TRUE(shape.IsValid());

    ECS::World world;
    PhysicsECS::RegisterPhysicsWorldHooks(world);

    const auto [parentEntity, parentHandle] = CreateDynamicWritebackEntity(
        world, physics, shape, Mathematics::WorldPosition(0.0, 0.0, 0.0));
    ASSERT_TRUE(parentHandle.IsValid());

    const auto [dynamicChild, childHandle] = CreateDynamicWritebackEntity(
        world, physics, shape, Mathematics::WorldPosition(4.0, 5.0, 0.0),
        Mathematics::Quaternion::Identity(), parentEntity);
    ASSERT_TRUE(childHandle.IsValid());

    // Non-physics attachment under the simulated child must still compose from the child's physics WorldTransform.
    const ECS::EntityHandle attachment = CreateParentPoseEntity(
        world, Mathematics::WorldPosition(0.5, 0.0, 0.0), Mathematics::Quaternion::Identity(), dynamicChild);

    // CharacterController child under the same moving parent.
    const ECS::EntityHandle characterChild = world.CreateEntity();
    {
        Physics::CharacterSettings characterSettings{};
        characterSettings.position = Mathematics::WorldPosition(8.0, 10.0, 0.0);
        characterSettings.radius = 0.4f;
        characterSettings.height = 1.8f;
        const Physics::CharacterHandle characterHandle = physics.CreateCharacter(characterSettings);
        ASSERT_TRUE(characterHandle.IsValid());

        const Components::Transform local = Components::Transform::FromTRS(
            Mathematics::WorldPosition(8.0, 10.0, 0.0), Mathematics::Quaternion::Identity(),
            Mathematics::Vector3(1.0f, 1.0f, 1.0f));
        Components::WorldTransform worldTransform{Mathematics::WorldPosition(8.0, 10.0, 0.0), local.Basis};
        worldTransform.Version = 1u;
        Components::CharacterController controller{};
        controller.character = characterHandle;
        controller.initialized = true;
        world.AddComponentImmediate(characterChild, Components::Parent{parentEntity});
        world.AddComponentImmediate(characterChild, local);
        world.AddComponentImmediate(characterChild, worldTransform);
        world.AddComponentImmediate(characterChild, controller);
    }

    Engine::Renderer::TransformHierarchySystem hierarchy;
    const float32 fixedDelta = static_cast<float32>(world.GetSimulationClock().GetFixedDeltaSeconds());
    hierarchy.Update(world, fixedDelta);

    // Simulate a late frame where parent moved to X = 0.05 (interpolated), while physics children kept
    // authoritative locals (4.0 - 0.1 = 3.9, 8.0 - 0.1 = 7.9) and physics-written WorldTransforms (4.0, 8.0).
    world.NextGlobalSystemVersion();
    {
        auto* parentWorld = world.GetComponentForWrite<Components::WorldTransform>(parentEntity);
        parentWorld->Position.X = 0.05;
        ++parentWorld->Version;
    }
    world.GetComponentForWrite<Components::Transform>(dynamicChild)->Position.X = 3.9;
    world.GetComponentForWrite<Components::Transform>(characterChild)->Position.X = 7.9;
    {
        auto* childWorld = world.GetComponentForWrite<Components::WorldTransform>(dynamicChild);
        childWorld->Position.X = 4.0;
        ++childWorld->Version;
    }
    {
        auto* characterWorld = world.GetComponentForWrite<Components::WorldTransform>(characterChild);
        characterWorld->Position.X = 8.0;
        ++characterWorld->Version;
    }

    hierarchy.ResolveMovedRoots(world);

    EXPECT_NEAR(world.GetComponent<Components::WorldTransform>(dynamicChild)->Position.X, 4.0, 1e-6)
        << "TransformHierarchyLate must not overwrite physics-written WorldTransform on dynamic child";
    EXPECT_NEAR(world.GetComponent<Components::WorldTransform>(characterChild)->Position.X, 8.0, 1e-6)
        << "TransformHierarchyLate must not overwrite physics-written WorldTransform on character child";
    EXPECT_NEAR(world.GetComponent<Components::WorldTransform>(attachment)->Position.X, 4.5, 1e-6)
        << "Non-physics attachment under simulated child must compose from child's physics WorldTransform";

    world.Clear();
    world.ProcessCommands();
}

namespace
{
class StepEventReaderSystem : public GameEngine::ECS::ISystem
{
public:
    static constexpr GameEngine::ECS::SystemCadence Cadence = GameEngine::ECS::SystemCadence::Simulation;
    const char* GetName() const override { return "StepEventReader"; }

    GameEngine::uint32 MaxStepContactsSeen = 0;
    GameEngine::uint32 LastStepContactsSeen = 0;

    void Update(GameEngine::ECS::World& world, GameEngine::float32 /*deltaTime*/) override
    {
        world.Query<GameEngine::ECS::Read<GameEngine::Components::PhysicsContactEventsBuffer>>()
            .Each([this](const GameEngine::Components::PhysicsContactEventsBuffer& buffer)
                  {
                      LastStepContactsSeen = buffer.stepCount;
                      if (buffer.stepCount > MaxStepContactsSeen)
                          MaxStepContactsSeen = buffer.stepCount;
                  });
    }
};

} // namespace

TEST(Physics, CharacterControllerAnimationDisplacementAmortizesAcrossMultiStepFrameAndRefreshesGrounded)
{
    using namespace GameEngine;
    using namespace GameEngine::Components;
    using namespace GameEngine::PhysicsECS;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    ScopedPhysicsWorldService service(settings);
    auto& physicsWorld = PhysicsWorldService::Get();

    Physics::PlaneShapeDef planeDef{};
    planeDef.normal = Mathematics::Vector3(0.0f, 1.0f, 0.0f);
    planeDef.d = 0.0f;
    planeDef.halfExtent = 500.0f;
    const Physics::ShapeHandle planeShape = physicsWorld.CreateShape(planeDef);
    ASSERT_TRUE(planeShape.IsValid());
    Physics::BodySettings floorSettings{};
    floorSettings.shape = planeShape;
    floorSettings.motionType = Physics::MotionType::Static;
    floorSettings.layer = Physics::Layers::Static;
    ASSERT_TRUE(physicsWorld.CreateBody(floorSettings).IsValid());

    ECS::World world;
    PhysicsECS::RegisterPhysicsWorldHooks(world);
    const ECS::EntityHandle hero = world.CreateEntity();
    Components::Transform heroTransform{};
    heroTransform.Position = Mathematics::WorldPosition(0.0, 0.05, 0.0);
    WorldTransform heroWorld{};
    heroWorld.Position = heroTransform.Position;
    heroWorld.Basis = heroTransform.Basis;
    CharacterController controller{};
    controller.motor = Physics::CharacterMotor::Kinematic;
    controller.radius = 0.4f;
    controller.height = 1.8f;
    world.AddComponentImmediate(hero, heroTransform);
    world.AddComponentImmediate(hero, heroWorld);
    world.AddComponentImmediate(hero, controller);

    ECS::SystemScheduleBuilder builder;
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    ECS::SystemManager manager;
    builder.BuildAndRegisterWithWaves(manager, ECS::ScheduleCompleteness::Partial);

    size_t simulationRuns = 0u;
    bool inSimulation = false;
    for (const ECS::SystemExecutionPlan::Wave& wave : manager.GetExecutionPlan().Waves)
    {
        const bool isSim = (wave.Cadence == ECS::SystemCadence::Simulation);
        if (isSim && !inSimulation)
            ++simulationRuns;
        inSimulation = isSim;
    }
    EXPECT_EQ(simulationRuns, 1u);

    constexpr float32 kStep = 1.0f / 60.0f;
    for (int frameIndex = 0; frameIndex < 6; ++frameIndex)
        manager.Update(world, kStep * 2.0f);
    const auto* settledController = world.GetComponent<CharacterController>(hero);
    ASSERT_NE(settledController, nullptr);
    ASSERT_TRUE(settledController->initialized);
    EXPECT_TRUE(settledController->grounded);

    // Inject full-frame root motion of 0.6 m over a 3-step frame (0.05 s): expected velocity is 12 m/s
    // (not 36 m/s on step 1), total displacement ~0.6 m, and hasAnimationDisplacement cleared after step 3.
    const float64 startX = physicsWorld.GetCharacterTransform(settledController->character).position.X;
    auto* writableController = world.GetComponentForWrite<CharacterController>(hero);
    writableController->hasAnimationDisplacement = true;
    writableController->animationDisplacementX = 0.6f;
    writableController->animationDisplacementZ = 0.0f;
    writableController->animationDisplacementSeconds = kStep * 3.0f;

    manager.Update(world, kStep * 3.0f);
    const float64 endX = physicsWorld.GetCharacterTransform(settledController->character).position.X;
    EXPECT_NEAR(endX - startX, 0.6, 0.05);
    EXPECT_FALSE(world.GetComponent<CharacterController>(hero)->hasAnimationDisplacement);

    // Alternating 0-step and 1-step frames: root motion accumulated across 0-step frames
    // stays pending until the next simulation step consumes it.
    const float64 startHighFpsX = physicsWorld.GetCharacterTransform(settledController->character).position.X;
    auto* highFpsController = world.GetComponentForWrite<CharacterController>(hero);
    highFpsController->animationDisplacementX = 0.05f;
    highFpsController->animationDisplacementSeconds = kStep * 0.5f;
    highFpsController->hasAnimationDisplacement = true;
    manager.Update(world, kStep * 0.5f); // 0 steps
    ASSERT_TRUE(world.GetComponent<CharacterController>(hero)->hasAnimationDisplacement);
    highFpsController = world.GetComponentForWrite<CharacterController>(hero);
    highFpsController->animationDisplacementX += 0.05f;
    highFpsController->animationDisplacementSeconds += kStep * 0.5f;
    manager.Update(world, kStep * 0.5f); // 1 step consumes combined 0.10 m
    EXPECT_NEAR(physicsWorld.GetCharacterTransform(settledController->character).position.X - startHighFpsX, 0.10, 0.02);
    EXPECT_FALSE(world.GetComponent<CharacterController>(hero)->hasAnimationDisplacement);

    // Disabling the character controller before a 0-step frame releases its backend character
    // during Frame-cadence PhysicsInitSystem without waiting for a simulation step.
    ECS::Entity(&world, hero).SetEnabled<CharacterController>(false);
    world.ProcessCommands();
    world.SwapLifecycleEvents();
    manager.Update(world, kStep * 0.25f); // 0 steps
    const auto* disabledController = world.GetComponent<CharacterController>(hero);
    ASSERT_NE(disabledController, nullptr);
    EXPECT_FALSE(disabledController->character.IsValid());
}

TEST(Physics, PhysicsEventsVisibleInSimulationAndClearedForZeroStepFrameReaders)
{
    using namespace GameEngine;
    using namespace GameEngine::Components;
    using namespace GameEngine::PhysicsECS;

    Physics::PhysicsWorldSettings settings = SmallDeterministicSettings();
    ScopedPhysicsWorldService service(settings);

    ECS::World world;
    const ECS::EntityHandle bus = world.CreateEntity();
    world.AddComponentImmediate(bus, PhysicsContactEventsBuffer{});
    world.AddComponentImmediate(bus, PhysicsTriggerEventsBuffer{});

    const ECS::EntityHandle floor = world.CreateEntity();
    world.AddComponentImmediate(floor, Components::Transform{});
    world.AddComponentImmediate(floor, WorldTransform{});
    PhysicsBody floorBody{};
    floorBody.motionType = Physics::MotionType::Static;
    PlaneColliderShape plane{};
    plane.normalY = 1.0f;
    world.AddComponentImmediate(floor, floorBody);
    world.AddComponentImmediate(floor, plane);

    const ECS::EntityHandle ball = world.CreateEntity();
    Components::Transform ballTransform{};
    ballTransform.Position = Mathematics::WorldPosition(0.0, 0.55, 0.0);
    WorldTransform ballWorld{};
    ballWorld.Position = ballTransform.Position;
    PhysicsBody ballBody{};
    ballBody.motionType = Physics::MotionType::Dynamic;
    SphereColliderShape sphere{};
    sphere.radius = 0.5f;
    world.AddComponentImmediate(ball, ballTransform);
    world.AddComponentImmediate(ball, ballWorld);
    world.AddComponentImmediate(ball, ballBody);
    world.AddComponentImmediate(ball, sphere);

    ECS::SystemScheduleBuilder builder;
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    builder.Add<StepEventReaderSystem>("NativeSimulation", ECS::SystemPhase::Early, 0, {});
    ECS::SystemManager manager;
    builder.BuildAndRegisterWithWaves(manager, ECS::ScheduleCompleteness::Partial);

    auto* reader = manager.GetSystem<StepEventReaderSystem>();
    ASSERT_NE(reader, nullptr);

    constexpr float32 kStep = 1.0f / 60.0f;
    for (int frameIndex = 0; frameIndex < 4; ++frameIndex)
        manager.Update(world, kStep * 2.0f);

    const auto* contacts = world.GetComponent<PhysicsContactEventsBuffer>(bus);
    ASSERT_NE(contacts, nullptr);
    EXPECT_GT(contacts->count, 0u);
    EXPECT_GT(contacts->stepCount, 0u);
    EXPECT_GT(contacts->count, contacts->stepCount) << "the second step of a frame keeps the events of the first";
    EXPECT_GT(reader->MaxStepContactsSeen, 0u);

    // A 0-step frame clears Frame buffers without discarding stepEvents for the next Simulation tick.
    manager.Update(world, kStep * 0.25f);
    contacts = world.GetComponent<PhysicsContactEventsBuffer>(bus);
    EXPECT_EQ(contacts->count, 0u);
    EXPECT_GT(contacts->stepCount, 0u);

    // The next frame with no step has no event to clear, so it marks neither buffer.
    const uint64 gate = world.GetGlobalSystemVersion();
    manager.Update(world, kStep * 0.25f);
    EXPECT_TRUE(TestUtils::RowsChangedSince<PhysicsContactEventsBuffer>(world, gate).empty());
    EXPECT_TRUE(TestUtils::RowsChangedSince<PhysicsTriggerEventsBuffer>(world, gate).empty());

    reader->LastStepContactsSeen = 0u;
    manager.Update(world, kStep);
    EXPECT_GT(reader->LastStepContactsSeen, 0u);
}
