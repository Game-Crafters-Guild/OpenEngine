#include <gtest/gtest.h>

#include "EngineLogCapture.h"
#include "PagedTiledTerrain.h"
#include "TestTempDir.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "PageStreaming/GeneratedHeightPageProvider.h"
#include "PageStreaming/Height/HeightLayerStore.h"
#include "PageStreaming/Height/HeightPageLayer.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "PageStreaming/PageStore/PageStoreReader.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Mathematics/RectInt.h"
#include "Physics/PhysicsWorld.h"
#include "PhysicsECS/HeightFieldDataProvider.h"
#include "PhysicsECS/ProceduralMeshColliders.h"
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
#include "PhysicsECS/Components/PhysicsWorldSettingsComponent.h"
#include "PhysicsECS/Components/PlaneColliderShape.h"
#include "PhysicsECS/Components/SphereColliderShape.h"
#include "PhysicsECS/Systems/CharacterControllerSystem.h"
#include "PhysicsECS/Systems/CharacterControllerWritebackSystem.h"
#include "PhysicsECS/Systems/PhysicsInitSystem.h"
#include "PhysicsECS/Systems/PhysicsStepSystem.h"
#include "PhysicsECS/Systems/PhysicsWorldBootstrapSystem.h"
#include "PhysicsECS/Systems/PhysicsWorldHooks.h"
#include "PhysicsECS/Systems/PhysicsWritebackSystem.h"
#include "PhysicsECS/Systems/RegisterPhysicsSystems.h"

#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/HeightPageStoreLoader.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/Systems/RegisterTerrainSystems.h"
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
#include "Rendering/Core/Device.h"
#include "Scripting/ScriptsConfig.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "Components/RuntimeOnlyEntity.h"

#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "Core/CpuProfiler.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SystemScheduling.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "Scene/SceneIO.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <initializer_list>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{
static GameEngine::Physics::PhysicsWorldSettings SmallDeterministicSettings()
{
    using namespace GameEngine::Physics;
    PhysicsWorldSettings settings{};
    settings.gravity = Vector3(0.0f, -9.81f, 0.0f);
    settings.numThreads = 1;
    settings.maxBodies = 1024;
    settings.maxBodyPairs = 1024;
    settings.maxContactConstraints = 1024;
    settings.tempAllocatorBytes = 16u * 1024u * 1024u;
    return settings;
}

struct ScopedPhysicsWorldService
{
    explicit ScopedPhysicsWorldService(const GameEngine::Physics::PhysicsWorldSettings& settings)
    {
        using namespace GameEngine::PhysicsECS;
        // Ensure a clean global state for this test.
        if (PhysicsWorldService::IsInitialized())
            PhysicsWorldService::Shutdown();
        PhysicsEntityEventCallbacks::ClearAll();

        PhysicsWorldService::Initialize(settings, nullptr);
        PhysicsEntityEventCallbacks::NotifyWorldStateChanged();
    }

    ~ScopedPhysicsWorldService()
    {
        using namespace GameEngine::PhysicsECS;
        PhysicsEntityEventCallbacks::ClearAll();
        if (PhysicsWorldService::IsInitialized())
            PhysicsWorldService::Shutdown();
    }
};

// A fresh TerrainService (which registers the real heightfield provider) for one test.
struct ScopedTerrainService
{
    ScopedTerrainService()
    {
        using GameEngine::TerrainECS::TerrainService;
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();
    }

    ~ScopedTerrainService()
    {
        using GameEngine::TerrainECS::TerrainService;
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
    }
};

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
    const BodyHandle body = pw.CreateBody(bs);
    ASSERT_TRUE(body.IsValid());

    GameEngine::ECS::World world;
    world.EnableComponentDirtyFeed(
        GameEngine::ECS::GetComponentTypeId<WorldTransform>());

    auto e = world.CreateEntity();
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
    PhysicsBody pb{};
    pb.motionType = motionType;
    pb.body = pw.CreateBody(bs);
    pb.initialized = true;

    auto e = world.CreateEntity();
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

// One frame as the engine runs it: the deferred commands, the lifecycle swap, then the schedule.
static void RunScheduledFrame(GameEngine::ECS::World& world, GameEngine::ECS::SystemManager& manager,
                              GameEngine::float32 frameDelta)
{
    world.ProcessCommands();
    world.SwapLifecycleEvents();
    manager.Update(world, frameDelta);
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

    PhysicsInitSystem init;
    RunPhysicsInitFrame(world, init);
    const Physics::BodyHandle built = world.GetComponent<PhysicsBody>(e)->body;
    ASSERT_TRUE(pw.IsBodyValid(built));

    ECS::Entity(&world, e).SetEnabled<PhysicsBody>(false);
    world.SwapLifecycleEvents();
    world.SwapLifecycleEvents();
    ASSERT_TRUE(world.GetDisabled<PhysicsBody>().empty()) << "the transition's window is gone";

    init.Update(world, 1.0f / 60.0f);
    EXPECT_FALSE(pw.IsBodyValid(built));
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
    using GameEngine::Components::PhysicsBody;
    using GameEngine::Components::SphereColliderShape;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedHeightFieldProvider noTerrain(nullptr);
    auto& pw = PhysicsWorldService::Get();

    ECS::World world;
    RegisterPhysicsWorldHooks(world);
    world.AddComponentImmediate(CreateBodyWithCollider(world, Physics::MotionType::Dynamic),
                                SphereColliderShape{});
    const ECS::EntityHandle refused = CreateBodyWithCollider(world, Physics::MotionType::Dynamic);
    world.AddComponentImmediate(refused, SphereColliderShape{0.0f});

    PhysicsInitSystem init;
    for (int frame = 0; frame < kInitSettleFrames; ++frame)
        RunPhysicsInitFrame(world, init);
    ASSERT_EQ(pw.GetBodyCount(), 1u);
    ASSERT_FALSE(world.GetComponent<PhysicsBody>(refused)->initialized);

    world.GetComponentForWrite<SphereColliderShape>(refused)->radius = 0.5f;
    RunPhysicsInitFrame(world, init);
    EXPECT_TRUE(world.GetComponent<PhysicsBody>(refused)->initialized);
    EXPECT_TRUE(pw.IsBodyValid(world.GetComponent<PhysicsBody>(refused)->body));
}

// Writes a uniform scale into the body's world matrix, as the transform system would.
static void SetUniformWorldScale(GameEngine::ECS::World& world, GameEngine::ECS::EntityHandle e, GameEngine::float32 scale)
{
    GameEngine::Components::WorldTransform* wt = world.GetComponentForWrite<GameEngine::Components::WorldTransform>(e);
    wt->Basis[0][0] = scale;
    wt->Basis[1][1] = scale;
    wt->Basis[2][2] = scale;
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

// A single (untiled) terrain's collider is queued with its shape in one flush; the shape's
// required PhysicsCollider default must not replace the provisioned one.
TEST(Physics, PlanarTerrainColliderKeepsTheStaticLayer)
{
    using namespace GameEngine;
    using GameEngine::Components::PhysicsCollider;
    namespace TE = GameEngine::TerrainECS;

    ScopedPhysicsWorldService svc(SmallDeterministicSettings());
    ScopedTerrainService terrainService;

    Terrain::TerrainConfig config{};
    config.HeightmapWidth = config.HeightmapHeight = 33;
    config.WorldSizeX = config.WorldSizeZ = 64.0f;
    config.HeightScale = 16.0f;
    config.LODLevels = 2;
    const TE::TerrainHandle data = TE::TerrainService::Get().CreateTerrain(config);
    ASSERT_NE(TE::TerrainService::Get().GetTerrainData(data), nullptr);
    TE::TerrainService::Get().GetTerrainData(data)->MarkFullDirty();

    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    Components::Terrain tc{};
    tc.SizeX = tc.SizeZ = 64.0f;
    tc.HeightScale = 16.0f;
    tc.TerrainDataHandle = data.Index;
    tc.TerrainDataGeneration = data.Generation;
    world.AddComponentImmediate<Components::Terrain>(entity, tc);
    world.AddComponentImmediate<Components::WorldTransform>(entity, Components::WorldTransform{});

    TE::TerrainPhysicsSystem terrainPhysics;
    terrainPhysics.Update(world, 1.0f / 60.0f);
    world.ProcessCommands();

    const auto* collider = world.GetComponent<PhysicsCollider>(entity);
    ASSERT_NE(collider, nullptr);
    EXPECT_EQ(collider->layer, Physics::Layers::Static);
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
               const GameEngine::Mathematics::Vector3& camera)
    {
        StreamPages(world, camera);
        system.Update(world, 1.0f / 60.0f);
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

    // True when the CPU window has pages and the level-0 heights of each are on the CPU (sampled at
    // the page's centre).
    bool WindowIsOnTheCpu() const
    {
        using namespace GameEngine;
        constexpr float32 kPageMeters = static_cast<float32>(PageStreaming::kPageOwnedSamples);
        PagedTE::TerrainService& service = PagedTE::TerrainService::Get();
        const PagedTE::SurfaceHeightQuery query = service.SurfaceQuery(Paged.Component, Components::WorldTransform{});
        const std::span<const PageStreaming::PageAddress> window = service.FinestWindowPages(Paged.Component);
        if (window.empty())
            return false;
        for (const PageStreaming::PageAddress& page : window)
        {
            const Mathematics::Vector3 centre = At((static_cast<float32>(page.X) + 0.5f) * kPageMeters,
                                                   (static_cast<float32>(page.Z) + 0.5f) * kPageMeters);
            PagedTE::SurfaceHeightSample sample;
            if (!query.SampleHeight(Mathematics::WorldPosition::FromVector3(centre),
                                    PagedTE::SurfaceHeightPolicy::RequireFinest, sample))
                return false;
        }
        return true;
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
    bool onNewSurface = false;
    for (int frame = 0; frame < 2000 && !onNewSurface; ++frame)
    {
        terrain.StreamPages(world, camera);
        terrainPhysics.Update(world, 1.0f / 60.0f);
        float32 y = 0.0f;
        const bool met = GroundUnder(camera.x, camera.z, y);
        stepsWithoutGround += met ? 0 : 1;
        onNewSurface = met && std::abs(y) < 0.05f;
        world.ProcessCommands();
        init.Update(world, 1.0f / 60.0f);
        world.ProcessCommands();
        if (!onNewSurface)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(onNewSurface) << "the probe never met the new source's surface";
    EXPECT_EQ(stepsWithoutGround, 0) << "physics steps of the restart with no ground under the probe";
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
        PagedTE::RequestTiledTerrainPages(service, *device, *tiled, extent, render, "Heightmap512", 0.0f, kHeightScale,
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
        PagedTE::RequestTiledTerrainPages(service, *device, *tiled, extent, render, "Function512", 0.0f, kHeightScale,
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
    PagedTE::RequestPlanetHeightPages(service, device, planet.Request.Planet, planet.Request.Center,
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
