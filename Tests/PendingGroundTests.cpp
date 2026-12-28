// The ground of a paged terrain gets its collider some frames after a character or a body comes to it. Until then the
// place is pending, and a step that falls towards it is taken back.

#include "EngineLogCapture.h"
#include "HangGuard.h"
#include "PendingGroundList.h"
#include "PhysicsTestWorld.h"
#include "SceneLoadTrackerTestAccess.h"
#include "TerrainTestService.h"

#include "AssetCore/GUID.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SimulationClock.h"
#include "ECS/SystemScheduling.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Mathematics/Quaternion.h"
#include "Memory/AllocationCountScope.h"
#include "Physics/PhysicsShapes.h"
#include "Physics/PhysicsWorld.h"
#include "PhysicsECS/Components/BoxColliderShape.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/HeightFieldColliderShape.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "PhysicsECS/Components/MeshColliderShape.h"
#include "PhysicsECS/PhysicsScriptApi.h"
#include "PhysicsECS/ProceduralMeshColliders.h"
#include "PhysicsECS/Systems/PhysicsWorldHooks.h"
#include "PhysicsECS/Systems/RegisterPhysicsSystems.h"
#include "SceneLoadTracker/SceneLoadTracker.h"
#include "Terrain/TerrainTypes.h"
#include "TerrainECS/Components/TerrainPageCollider.h"
#include "TerrainECS/Systems/RegisterTerrainSystems.h"
#include "TerrainECS/Systems/TerrainPhysicsSystem.h"
#include "TerrainECS/Systems/TerrainWorldHooks.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <future>
#include <limits>
#include <numbers>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace
{

using Components::CharacterController;
using Components::PhysicsBody;
using Mathematics::Vector3;
using Mathematics::WorldPosition;

constexpr float32 kStepSeconds = 1.0f / 60.0f;
constexpr int kStepsInFrame = 4;
// The feet of a new character are so far over the ground, and end on it.
constexpr float64 kStartGap = 0.02;
constexpr Vector3 kHalfBoxExtents{0.25f, 0.25f, 0.25f};
constexpr float64 kHalfBox = kHalfBoxExtents.y;
// How far under the ground the feet may be, at the most.
constexpr float64 kSinkTolerance = 0.01;
constexpr float64 kFloorTop = 2.0;
// The top of a lift before it goes down.
constexpr float64 kLiftTop = 8.25;
constexpr float64 kLiftHalfHeight = 0.25;

template <class T>
bool SameBytes(const T& a, const T& b)
{
    return std::memcmp(&a, &b, sizeof(T)) == 0;
}

/// Flat paged ground at height 0, with the shapes of its colliders built by a pool that stands still until the test
/// lets it go on.
class PendingGround : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_World.SetHeadless(true);
        m_World.SetJobSystem(&m_Pool);
        PhysicsECS::RegisterPhysicsWorldHooks(m_World);
        TerrainECS::RegisterTerrainWorldHooks(m_World);
        m_World.GetSimulationClock().SetFixedDeltaSeconds(kStepSeconds);

        ECS::SystemScheduleBuilder builder;
        TerrainECS::AddTerrainSystemsToSchedule(builder, nullptr);
        PhysicsECS::AddPhysicsSystemsToSchedule(builder);
        builder.BuildAndRegisterWithWaves(m_Systems, ECS::ScheduleCompleteness::Partial);
        m_Systems.GetSystem<TerrainECS::TerrainPhysicsSystem>()->ReportLoadingWork(m_Tracker);
        StopPool();
    }

    void TearDown() override
    {
        ReleasePool();
        if (m_RoadMesh.IsValid())
        {
            m_World.Clear();
            PhysicsECS::ProceduralMeshColliders::Release(m_RoadMesh);
        }
    }

    // The only worker of the pool waits, so no collider shape is built.
    void StopPool()
    {
        m_Pool.Submit(
            [this, released = m_Release.get_future().share()]
            {
                m_Stopped.set_value();
                released.wait();
            });
        m_Stopped.get_future().wait();
    }

    void ReleasePool()
    {
        if (!std::exchange(m_IsReleased, true))
            m_Release.set_value();
    }

    ECS::EntityHandle AddEntity(const WorldPosition& at)
    {
        const ECS::EntityHandle entity = m_World.CreateEntity();
        Components::Transform transform{};
        transform.Position = at;
        Components::WorldTransform worldTransform{};
        worldTransform.Position = at;
        m_World.AddComponentImmediate(entity, transform);
        m_World.AddComponentImmediate(entity, worldTransform);
        return entity;
    }

    void AddTerrain(const Components::Terrain& base = {})
    {
        Components::Terrain terrain = base;
        terrain.Domain = Components::TerrainDomain::Planar;
        terrain.SizeX = 256.0f;
        terrain.SizeZ = 256.0f;
        terrain.HeightScale = 64.0f;
        terrain.SamplesPerMeter = 1.0f;
        m_World.AddComponentImmediate(AddEntity({}), terrain);
    }

    ECS::EntityHandle AddCharacter(const WorldPosition& at, const CharacterController& controller = {})
    {
        const ECS::EntityHandle character = AddEntity(at);
        m_World.AddComponentImmediate(character, controller);
        return character;
    }

    // A static box with its top at kFloorTop.
    ECS::EntityHandle AddFloor(float32 halfWidth, float64 atX = 0.0)
    {
        constexpr float64 kHalfHeight = 0.25;
        return AddBox({atX, kFloorTop - kHalfHeight, 0.0}, Physics::MotionType::Static,
                      Vector3(halfWidth, static_cast<float32>(kHalfHeight), halfWidth));
    }

    // A mesh road of 20 x 8 m with its middle at `middle`, which goes down along x at `slope`.
    void AddMeshRoad(const WorldPosition& middle, float32 slope)
    {
        const float32 drop = 10.0f * std::tan(slope);
        Physics::MeshShapeDef mesh;
        mesh.vertices = {{-10.0f, drop, -4.0f}, {-10.0f, drop, 4.0f}, {10.0f, -drop, 4.0f}, {10.0f, -drop, -4.0f}};
        mesh.indices = {0u, 1u, 2u, 0u, 2u, 3u};
        m_RoadMesh = PhysicsECS::ProceduralMeshColliders::Register(std::move(mesh));
        const ECS::EntityHandle road = AddEntity(middle);
        PhysicsBody body{};
        body.motionType = Physics::MotionType::Static;
        m_World.AddComponentImmediate(road, body);
        Components::MeshColliderShape shape;
        shape.Mesh = m_RoadMesh;
        m_World.AddComponentImmediate(road, shape);
    }

    ECS::EntityHandle AddBox(const WorldPosition& at, Physics::MotionType motionType, const Vector3& halfExtents,
                             const PhysicsBody& base = {})
    {
        const ECS::EntityHandle box = AddEntity(at);
        PhysicsBody body = base;
        body.motionType = motionType;
        m_World.AddComponentImmediate(box, body);
        m_World.AddComponentImmediate(box, Components::PhysicsCollider{});
        m_World.AddComponentImmediate(box, Components::BoxColliderShape{halfExtents.x, halfExtents.y, halfExtents.z});
        return box;
    }

    // Three crates on each other, the lowest one first, with its underside at `bottom`. `isMadeFromAbove`: the highest
    // crate gets the first body.
    std::array<ECS::EntityHandle, 3> AddStack(float64 atX, float64 bottom, bool isMadeFromAbove = false)
    {
        std::array<ECS::EntityHandle, 3> stack{};
        for (std::size_t made = 0; made < stack.size(); ++made)
        {
            const std::size_t index = isMadeFromAbove ? stack.size() - 1u - made : made;
            stack[index] = AddBox({atX, bottom + kHalfBox * (1.0 + 2.0 * static_cast<float64>(index)), 0.0},
                                  Physics::MotionType::Dynamic, kHalfBoxExtents);
        }
        return stack;
    }

    void ExpectStackAt(const std::array<ECS::EntityHandle, 3>& stack, float64 bottom, float64 tolerance)
    {
        for (std::size_t index = 0; index < stack.size(); ++index)
            EXPECT_NEAR(HeightOf(stack[index]), bottom + kHalfBox * (1.0 + 2.0 * static_cast<float64>(index)), tolerance)
                << "crate " << index;
    }

    ECS::EntityHandle AddLift()
    {
        return AddBox({0.0, kLiftTop - kLiftHalfHeight, 0.0}, Physics::MotionType::Kinematic,
                      Vector3(3.0f, static_cast<float32>(kLiftHalfHeight), 3.0f));
    }

    // The lift goes down 4 m at 1 m/s from its first step on, and stops. What is on it hops on the way, also with no
    // pending ground, and rests at the end. Returns the top of the lift there.
    float64 RunLiftDown(ECS::EntityHandle lift)
    {
        constexpr float64 kSpeed = 1.0;
        m_OnFrame = [this, lift]
        {
            const float64 height = HeightOf(lift) - kSpeed * kStepsInFrame * kStepSeconds;
            m_World.GetComponentForWrite<Components::Transform>(lift)->Position.Y = height;
            m_World.GetComponentForWrite<Components::WorldTransform>(lift)->Position.Y = height;
        };
        RunFrames(60);
        m_OnFrame = [] {};
        RunFrames(30);
        const float64 top =
            PhysicsECS::PhysicsWorldService::Get().GetBodyTransform(BodyOf(lift)).position.Y + kLiftHalfHeight;
        EXPECT_LT(top, kLiftTop - 3.0);
        EXPECT_FALSE(HasBuiltGround());
        return top;
    }

    void RunFrames(int count)
    {
        for (int frame = 0; frame < count; ++frame)
        {
            TestUtils::RunScheduledFrame(m_World, m_Systems, kStepsInFrame * kStepSeconds);
            m_OnFrame();
        }
    }

    // False when a body is still awake after 60 frames.
    bool RunUntilAllSleep()
    {
        RunFrames(3);
        for (int frame = 0; frame < 60 && CountAwakeBodies() != 0u; ++frame)
            RunFrames(1);
        return CountAwakeBodies() == 0u;
    }

    // The frames that ran before the ground had a body: `lateFrames`, and those that its shape takes after them.
    int RunUntilGroundIsBuilt(int lateFrames)
    {
        RunFrames(lateFrames);
        EXPECT_FALSE(HasBuiltGround()) << "the pool stood still";
        ReleasePool();
        int frames = lateFrames;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!HasBuiltGround() && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            RunFrames(1);
            ++frames;
        }
        EXPECT_TRUE(HasBuiltGround()) << "the ground never got its body";
        return frames;
    }

    // The character comes down on the floor under it and walks there.
    void ExpectToStandAndWalkOnTheFloor(ECS::EntityHandle character)
    {
        RunFrames(20);
        EXPECT_NEAR(HeightOf(character), kFloorTop, kSinkTolerance);
        EXPECT_TRUE(PhysicsECS::Script::IsGrounded(m_World, character));
        const float64 startX = PlaceOf(character).X;
        PhysicsECS::Script::SetDesiredVelocity(m_World, character, Vector3(2.0f, 0.0f, 0.0f));
        RunFrames(20);
        EXPECT_NEAR(PlaceOf(character).X - startX, 2.0 * 20 * kStepsInFrame * kStepSeconds, 0.2);
        EXPECT_NEAR(HeightOf(character), kFloorTop, kSinkTolerance);
    }

    void FailTheCollidersOfTheGround()
    {
        m_World.Query<ECS::Write<Components::HeightFieldColliderShape>>().Each(
            [](Components::HeightFieldColliderShape& shape) { shape.buildFailedVersion = 1u; });
    }

    // As when the physics takes the shapes and makes no body of them: no work is under way any more.
    void RefuseTheBodiesOfTheGround()
    {
        m_World.Query<ECS::Write<Components::HeightFieldColliderShape>>().Each(
            [](Components::HeightFieldColliderShape& shape) { shape.lastBuiltVersion = 1u; });
    }

    bool HasBuiltGround()
    {
        bool built = false;
        m_World.Query<ECS::Read<Components::TerrainPageCollider>, ECS::Read<PhysicsBody>>().Each(
            [&built](const Components::TerrainPageCollider&, const PhysicsBody& body) { built |= body.initialized; });
        return built;
    }

    const WorldPosition& PlaceOf(ECS::EntityHandle entity)
    {
        return m_World.GetComponent<Components::Transform>(entity)->Position;
    }
    float64 HeightOf(ECS::EntityHandle entity) { return PlaceOf(entity).Y; }

    Physics::BodyHandle BodyOf(ECS::EntityHandle entity) { return m_World.GetComponent<PhysicsBody>(entity)->body; }

    bool IsPendingAt(const WorldPosition& place) { return PhysicsECS::FindPendingGround(m_World, place) != nullptr; }

    // The characters that hold a scene load now. The engine asks at the start of each frame, before the systems run.
    std::size_t CountCharactersThatHoldALoad()
    {
        SceneLoadTrackerTestAccess::Tick(m_Tracker, std::chrono::steady_clock::now());
        std::size_t characters = 0u;
        for (const SceneLoadTracker::CategoryStatus& category : m_Tracker.GetStatus().Categories)
            characters += category.GatePending;
        EXPECT_EQ(m_Tracker.IsReadyToShow(), characters == 0u);
        return characters;
    }

    // An additive load puts a character on a terrain of `tilesPerSide` x `tilesPerSide` tiles that is there already, far
    // from the character that has its ground. The characters that hold the load in its first frame.
    std::size_t CountThatWaitWhenOneMoreComesFarAway(uint32 tilesPerSide)
    {
        constexpr float32 kSamplesPerMeter = 0.25f;
        const float32 size = static_cast<float32>(tilesPerSide * (Terrain::kMaxTileResolution - 1u)) / kSamplesPerMeter;
        AddTerrain();
        m_World.Query<ECS::Write<Components::Terrain>>().Each(
            [size](Components::Terrain& terrain)
            {
                terrain.SizeX = terrain.SizeZ = size;
                terrain.SamplesPerMeter = kSamplesPerMeter;
            });
        AddCharacter({0.0, kStartGap, 0.0});
        RunUntilGroundIsBuilt(0);
        EXPECT_TRUE(Tests::HoldsBeforeHangGuard(
            [this]
            {
                RunFrames(1);
                return PhysicsECS::GetPendingGround(m_World).empty();
            }));
        EXPECT_EQ(CountCharactersThatHoldALoad(), 0u) << "the first character stands on its ground";

        const float64 distance = 0.44 * size;
        AddCharacter({distance, kStartGap, distance});
        RunFrames(1);
        return CountCharactersThatHoldALoad();
    }

    static uint32 CountAwakeBodies()
    {
        std::vector<Physics::BodyPose> poses;
        return PhysicsECS::PhysicsWorldService::Get().GetMovingBodyPoses(poses, Physics::MovedBodyRecord::Keep);
    }

    // Declared before the pool: its job can still be inside set_value() after a wait returns.
    std::promise<void> m_Stopped;
    std::promise<void> m_Release;
    bool m_IsReleased = false;
    JobSystem::WorkStealingThreadPool m_Pool{1};

    TestUtils::ScopedPhysicsWorldService m_Physics{TestUtils::SmallDeterministicSettings()};
    TestUtils::ScopedTerrainService m_Terrain;
    SceneLoadTracker m_Tracker;
    ECS::World m_World;
    ECS::SystemManager m_Systems;
    std::function<void()> m_OnFrame = [] {};
    GenerationalVector::Handle m_RoadMesh;
};

/// The number of frames that the ground is late.
class LateGround : public PendingGround, public ::testing::WithParamInterface<int>
{
};

TEST_P(LateGround, ACharacterKeepsItsPlaceUntilItsGroundIsBuilt)
{
    AddTerrain();
    const ECS::EntityHandle character = AddCharacter({0.0, kStartGap, 0.0});
    float64 lowest = std::numeric_limits<float64>::max();
    m_OnFrame = [&] { lowest = std::min(lowest, HeightOf(character)); };

    const int frames = RunUntilGroundIsBuilt(GetParam());
    RunFrames(30);

    EXPECT_GE(lowest, -kSinkTolerance) << "the feet went under the ground, " << frames << " frames late";
    EXPECT_NEAR(HeightOf(character), 0.0, kSinkTolerance) << frames << " frames late";
    EXPECT_TRUE(PhysicsECS::Script::IsGrounded(m_World, character)) << frames << " frames late";
}

TEST_P(LateGround, ABodyKeepsItsPlaceUntilItsGroundIsBuilt)
{
    AddTerrain();
    const ECS::EntityHandle box = AddBox({0.0, kHalfBox, 0.0}, Physics::MotionType::Dynamic, kHalfBoxExtents);
    float64 lowest = std::numeric_limits<float64>::max();
    m_OnFrame = [&] { lowest = std::min(lowest, HeightOf(box)); };

    const int frames = RunUntilGroundIsBuilt(GetParam());
    RunFrames(30);

    EXPECT_GE(lowest, kHalfBox - 2.0 * kSinkTolerance) << "the box went into the ground, " << frames << " frames late";
    EXPECT_NEAR(HeightOf(box), kHalfBox, 2.0 * kSinkTolerance) << frames << " frames late";
}

INSTANTIATE_TEST_SUITE_P(FramesLate, LateGround, ::testing::Values(6, 10));

// It starts on the floor: one that is high over a floor waits, as a jump does at its top.
TEST_F(PendingGround, ACharacterOnAFloorStandsAndWalksOverPendingGround)
{
    AddTerrain();
    AddFloor(4.0f);
    const ECS::EntityHandle character = AddCharacter({0.0, kFloorTop, 0.0});
    RunFrames(3);
    EXPECT_TRUE(PhysicsECS::Script::IsGrounded(m_World, character));

    PhysicsECS::Script::SetDesiredVelocity(m_World, character, Vector3(2.0f, 0.0f, 0.0f));
    RunFrames(20);
    EXPECT_NEAR(PlaceOf(character).X, 2.0 * 20 * kStepsInFrame * kStepSeconds, 0.2);
    EXPECT_NEAR(HeightOf(character), kFloorTop, kSinkTolerance);
    EXPECT_TRUE(PhysicsECS::Script::IsGrounded(m_World, character));
    EXPECT_FALSE(HasBuiltGround());
}

TEST_F(PendingGround, ACharacterWalksDownARampOverPendingGround)
{
    AddTerrain();
    constexpr float32 kSlope = std::numbers::pi_v<float32> / 9.0f; // 20 degrees
    const ECS::EntityHandle ramp =
        AddBox({0.0, 3.0, 0.0}, Physics::MotionType::Static, Vector3(6.0f, 0.25f, 4.0f));
    const Components::Transform pose = Components::Transform::FromTRS(
        PlaceOf(ramp), Mathematics::Quaternion::FromAxisAngle(Vector3(0.0f, 0.0f, 1.0f), -kSlope),
        Vector3(1.0f, 1.0f, 1.0f));
    m_World.GetComponentForWrite<Components::Transform>(ramp)->Basis = pose.Basis;
    m_World.GetComponentForWrite<Components::WorldTransform>(ramp)->Basis = pose.Basis;
    const float64 top = 3.0 + 0.25 / std::cos(kSlope);
    const ECS::EntityHandle character = AddCharacter({0.0, top, 0.0});
    RunFrames(1);

    PhysicsECS::Script::SetDesiredVelocity(m_World, character, Vector3(2.0f, 0.0f, 0.0f));
    RunFrames(20);
    const float64 way = PlaceOf(character).X;
    EXPECT_GT(way, 2.0);
    // The round end of the capsule touches the slope beside its lowest point.
    EXPECT_NEAR(HeightOf(character), top - way * std::tan(kSlope), 0.05);
    EXPECT_FALSE(HasBuiltGround());
}

// What is close over a floor comes down on it: the fall ends before it can miss the ground.
TEST_F(PendingGround, ACharacterAndACrateCloseOverAFloorComeDownOnIt)
{
    AddTerrain();
    AddFloor(4.0f);
    const ECS::EntityHandle character = AddCharacter({0.0, kFloorTop + 0.15, 0.0});
    const ECS::EntityHandle crate =
        AddBox({2.0, kFloorTop + 0.15 + kHalfBox, 0.0}, Physics::MotionType::Dynamic, kHalfBoxExtents);
    // Its ground test ends at its feet, so it falls.
    CharacterController pushed{};
    pushed.motor = Physics::CharacterMotor::Dynamic;
    pushed.maxStepHeight = 0.0f;
    const ECS::EntityHandle dynamicCharacter = AddCharacter({-2.0, kFloorTop + 0.15, 0.0}, pushed);
    RunFrames(10);
    EXPECT_NEAR(HeightOf(character), kFloorTop, kSinkTolerance);
    EXPECT_NEAR(HeightOf(dynamicCharacter), kFloorTop, 2.0 * kSinkTolerance);
    EXPECT_NEAR(HeightOf(crate), kFloorTop + kHalfBox, 2.0 * kSinkTolerance);
    EXPECT_FALSE(HasBuiltGround());
}

TEST_F(PendingGround, ACharacterAndACrateGoDownWithALift)
{
    AddTerrain();
    const ECS::EntityHandle lift = AddLift();
    const ECS::EntityHandle character = AddCharacter({-1.0, kLiftTop, 0.0});
    const ECS::EntityHandle crate =
        AddBox({1.0, kLiftTop + kHalfBox, 0.0}, Physics::MotionType::Dynamic, kHalfBoxExtents);
    RunFrames(3);
    const float64 top = RunLiftDown(lift);
    EXPECT_NEAR(HeightOf(character), top, 2.0 * kSinkTolerance);
    EXPECT_NEAR(HeightOf(crate), top + kHalfBox, 2.0 * kSinkTolerance);
}

// What falls close over another body does what that body does, whichever of the two has the first body.
TEST_F(PendingGround, StacksAndACharacterOnATruckGoDownWithALift)
{
    AddTerrain();
    const ECS::EntityHandle lift = AddLift();
    const auto fromBelow = AddStack(1.0, kLiftTop);
    const auto fromAbove = AddStack(2.0, kLiftTop, /*isMadeFromAbove=*/true);
    constexpr float64 kHalfTruck = 0.3;
    PhysicsBody heavy{};
    heavy.mass = 1000.0f; // kg
    const ECS::EntityHandle character = AddCharacter({-1.5, kLiftTop + 2.0 * kHalfTruck, 0.0});
    const ECS::EntityHandle truck = AddBox({-1.5, kLiftTop + kHalfTruck, 0.0}, Physics::MotionType::Dynamic,
                                           Vector3(1.0f, static_cast<float32>(kHalfTruck), 1.0f), heavy);
    RunFrames(3);
    const float64 top = RunLiftDown(lift);
    ExpectStackAt(fromBelow, top, 4.0 * kSinkTolerance);
    ExpectStackAt(fromAbove, top, 4.0 * kSinkTolerance);
    EXPECT_NEAR(HeightOf(truck), top + kHalfTruck, 2.0 * kSinkTolerance);
    EXPECT_NEAR(HeightOf(character), top + 2.0 * kHalfTruck, 4.0 * kSinkTolerance);
}

// Off the platform nothing is under the crate, so it waits there for its ground.
TEST_F(PendingGround, ACrateThatSlidesOffAPlatformIsHeldBesideIt)
{
    AddTerrain();
    constexpr float64 kHalfDeck = 0.25;
    constexpr float32 kHalfWidth = 1.0f;
    const ECS::EntityHandle platform = AddBox({0.0, 5.0, 0.0}, Physics::MotionType::Kinematic,
                                              Vector3(kHalfWidth, static_cast<float32>(kHalfDeck), kHalfWidth));
    PhysicsBody smooth{};
    smooth.material.friction = 0.0f;
    const ECS::EntityHandle crate = AddBox({0.0, 5.0 + kHalfDeck + kHalfBox, 0.0}, Physics::MotionType::Dynamic,
                                           kHalfBoxExtents, smooth);
    RunFrames(3);
    PhysicsECS::Script::SetLinearVelocity(m_World, crate, Vector3(2.0f, 0.0f, 0.0f));
    RunFrames(30);

    const WorldPosition held = PlaceOf(crate);
    EXPECT_GT(held.X, kHalfWidth) << "the crate left the platform";
    EXPECT_GT(held.Y, HeightOf(platform) - 1.0) << "the crate fell past the platform";
    RunFrames(10);
    EXPECT_NEAR(PlaceOf(crate).X, held.X, kSinkTolerance);
    EXPECT_NEAR(HeightOf(crate), held.Y, kSinkTolerance);

    RunUntilGroundIsBuilt(0);
    RunFrames(60);
    EXPECT_LT(HeightOf(crate), 1.0) << "the crate goes on when its ground is there";
    EXPECT_GT(HeightOf(crate), 0.0);
}

// The edge of the floor is as a wall: the character stops there and stands.
TEST_F(PendingGround, ACharacterThatWalksOffAFloorStopsAtItsEdge)
{
    AddTerrain();
    AddFloor(1.0f);
    const ECS::EntityHandle character = AddCharacter({0.0, kFloorTop, 0.0});
    RunFrames(3);
    PhysicsECS::Script::SetDesiredVelocity(m_World, character, Vector3(3.0f, 0.0f, 0.0f));
    RunFrames(30);

    const WorldPosition stopped = PlaceOf(character);
    EXPECT_NEAR(stopped.X, 1.0, 0.5) << "the capsule's middle can stand past the edge";
    EXPECT_GT(stopped.Y, kFloorTop - 0.15) << "its round end stands lower on the edge";
    RunFrames(10);
    EXPECT_NEAR(PlaceOf(character).X, stopped.X, kSinkTolerance);
    EXPECT_NEAR(HeightOf(character), stopped.Y, kSinkTolerance);

    // On the built ground it walks on.
    RunUntilGroundIsBuilt(0);
    RunFrames(30);
    EXPECT_GT(PlaceOf(character).X, stopped.X + 1.0);
    EXPECT_NEAR(HeightOf(character), 0.0, kSinkTolerance);
}

TEST_F(PendingGround, AJumpGoesUpAndWaitsAtItsTop)
{
    AddTerrain();
    AddFloor(0.5f);
    const ECS::EntityHandle character = AddCharacter({0.0, kFloorTop, 0.0});
    RunFrames(3);
    float64 highest = 0.0;
    m_OnFrame = [&] { highest = std::max(highest, HeightOf(character)); };
    PhysicsECS::Script::SetDesiredVelocity(m_World, character, Vector3(4.0f, 4.0f, 0.0f));
    RunFrames(20);

    EXPECT_NEAR(highest, kFloorTop + 0.8, 0.1);
    EXPECT_NEAR(HeightOf(character), highest, kSinkTolerance);
    const auto& controller = *m_World.GetComponent<CharacterController>(character);
    const float32 fallSpeed =
        -PhysicsECS::PhysicsWorldService::Get().GetCharacterLinearVelocity(controller.character).y;
    EXPECT_NEAR(fallSpeed, 0.0f, 1.0e-3f) << "the wait must add no fall speed";
}

TEST_F(PendingGround, ACharacterWithNoGravityMovesFreely)
{
    AddTerrain();
    CharacterController flyer{};
    flyer.gravityScale = 0.0f;
    const ECS::EntityHandle character = AddCharacter({0.0, 3.0, 0.0}, flyer);
    RunFrames(3);
    PhysicsECS::Script::SetDesiredVelocity(m_World, character, Vector3(3.0f, 0.0f, 0.0f));
    RunFrames(15);
    EXPECT_NEAR(PlaceOf(character).X, 3.0, 0.2);
    EXPECT_NEAR(HeightOf(character), 3.0, kSinkTolerance);

    // Its way down is no fall.
    PhysicsECS::PhysicsWorldService::Get().SetCharacterLinearVelocity(
        m_World.GetComponent<CharacterController>(character)->character, Vector3(3.0f, -1.0f, 0.0f));
    RunFrames(15);
    EXPECT_NEAR(PlaceOf(character).X, 6.0, 0.2);
    EXPECT_NEAR(HeightOf(character), 2.0, 0.1);
}

// Far over the ground a fall is free. It is held near the height that the ground can have, and ends on the ground.
TEST_F(PendingGround, AFallFromFarOverPendingGroundIsHeldAboveIt)
{
    AddTerrain();
    constexpr float64 kStart = 150.0;
    const ECS::EntityHandle character = AddCharacter({0.0, kStart, 0.0});
    RunFrames(10);
    EXPECT_LT(HeightOf(character), kStart - 1.0) << "the fall began far over the ground";
    RunFrames(90);
    const float64 held = HeightOf(character);
    EXPECT_GT(held, 5.0);
    RunFrames(5);
    EXPECT_NEAR(HeightOf(character), held, kSinkTolerance);

    RunUntilGroundIsBuilt(0);
    RunFrames(90);
    EXPECT_NEAR(HeightOf(character), 0.0, kSinkTolerance);
}

TEST_F(PendingGround, ADynamicCharacterKeepsItsPlace)
{
    AddTerrain();
    CharacterController controller{};
    controller.motor = Physics::CharacterMotor::Dynamic;
    const ECS::EntityHandle character = AddCharacter({0.0, 0.5, 0.0}, controller);
    RunFrames(10);
    EXPECT_NEAR(HeightOf(character), 0.5, kSinkTolerance);
}

// A box at rest on a bridge stays at rest: the ground under the bridge has no part in it.
TEST_F(PendingGround, ACrateRestsOnABridge)
{
    AddTerrain();
    AddFloor(4.0f);
    const ECS::EntityHandle crate =
        AddBox({0.0, kFloorTop + kHalfBox, 0.0}, Physics::MotionType::Dynamic, kHalfBoxExtents);
    RunFrames(10);
    EXPECT_NEAR(HeightOf(crate), kFloorTop + kHalfBox, 2.0 * kSinkTolerance);
}

// A car: it comes down on the road from 5 cm and goes on along it.
TEST_F(PendingGround, ACrateGoesDownAMeshRoad)
{
    AddTerrain();
    constexpr float32 kSlope = std::numbers::pi_v<float32> / 9.0f; // 20 degrees
    AddMeshRoad({4.0, 5.0, 0.0}, kSlope);
    PhysicsBody smooth{};
    smooth.material.friction = 0.0f;
    const auto roadHeight = [&](float64 x) { return 5.0 - (x - 4.0) * std::tan(kSlope); };
    const ECS::EntityHandle crate =
        AddBox({0.0, roadHeight(0.0) + 0.05 + kHalfBox * (1.0 + std::tan(kSlope)), 0.0}, Physics::MotionType::Dynamic,
               kHalfBoxExtents, smooth);
    RunFrames(20);
    const WorldPosition place = PlaceOf(crate);
    EXPECT_GT(place.X, 1.5);
    EXPECT_GT(place.Y, roadHeight(place.X) + 0.8 * kHalfBox);
    EXPECT_LT(place.Y, roadHeight(place.X) + 2.0 * kHalfBox);
    EXPECT_FALSE(HasBuiltGround());
}

// The air carries it, so its steady way down is no fall.
TEST_F(PendingGround, AGliderGoesOnDown)
{
    AddTerrain();
    PhysicsBody body{};
    body.linearDamping = 0.0f;
    const ECS::EntityHandle glider =
        AddBox({0.0, 8.0, 0.0}, Physics::MotionType::Dynamic, kHalfBoxExtents, body);
    RunFrames(1);
    const WorldPosition start = PlaceOf(glider);
    PhysicsECS::Script::SetLinearVelocity(m_World, glider, Vector3(4.0f, -1.0f, 0.0f));
    // The force acts in the first step of the frame.
    PhysicsECS::PhysicsWorldService::Get().AddForce(BodyOf(glider), Vector3(0.0f, 9.81f * body.mass, 0.0f));
    RunFrames(1);
    EXPECT_NEAR(HeightOf(glider), start.Y - kStepSeconds, 0.005);
    EXPECT_NEAR(PlaceOf(glider).X, start.X + 4.0 * kStepSeconds, 0.005);
}

// The lowest crate of a stack is held, so the whole stack keeps its place. So does a body with little gravity.
TEST_F(PendingGround, AStackAndALightBodyKeepTheirPlace)
{
    AddTerrain();
    const auto fromBelow = AddStack(0.0, 0.0);
    const auto fromAbove = AddStack(-3.0, 0.0, /*isMadeFromAbove=*/true);
    PhysicsBody light{};
    light.gravityScale = 0.2f;
    const ECS::EntityHandle slowBody =
        AddBox({3.0, 1.0, 0.0}, Physics::MotionType::Dynamic, kHalfBoxExtents, light);
    RunFrames(30);
    ExpectStackAt(fromBelow, 0.0, kSinkTolerance);
    ExpectStackAt(fromAbove, 0.0, kSinkTolerance);
    EXPECT_NEAR(HeightOf(slowBody), 1.0, kSinkTolerance);
    EXPECT_FALSE(HasBuiltGround());
}

// A balloon: gravity alone moves it, but away from the ground.
TEST_F(PendingGround, ABodyThatGravityLiftsGoesUp)
{
    AddTerrain();
    PhysicsBody lifted{};
    lifted.gravityScale = -0.5f;
    const ECS::EntityHandle balloon = AddBox({0.0, 1.0, 0.0}, Physics::MotionType::Dynamic, kHalfBoxExtents, lifted);
    RunFrames(15);
    EXPECT_GT(HeightOf(balloon), 2.0);
}

// Both motors stand on a crate that is held, also over its edge, where nothing is under the middle of the feet.
TEST_F(PendingGround, ACharacterOnACrateKeepsItsPlace)
{
    AddTerrain();
    constexpr float64 kTop = 1.0 + kHalfBox;
    CharacterController pushed{};
    pushed.motor = Physics::CharacterMotor::Dynamic;
    const Vector3 halfCrate(1.0f, kHalfBoxExtents.y, 1.0f);
    const ECS::EntityHandle character = AddCharacter({0.0, kTop, 0.0});
    const ECS::EntityHandle crate = AddBox({0.0, 1.0, 0.0}, Physics::MotionType::Dynamic, halfCrate);
    const ECS::EntityHandle dynamicCharacter = AddCharacter({4.0, kTop, 0.0}, pushed);
    const ECS::EntityHandle otherCrate = AddBox({4.0, 1.0, 0.0}, Physics::MotionType::Dynamic, halfCrate);
    constexpr float64 kOverTheEdge = 1.15;
    const ECS::EntityHandle atEdge = AddCharacter({8.0 + kOverTheEdge, kTop, 0.0});
    AddBox({8.0, 1.0, 0.0}, Physics::MotionType::Dynamic, halfCrate);
    const ECS::EntityHandle dynamicAtEdge = AddCharacter({12.0 + kOverTheEdge, kTop, 0.0}, pushed);
    AddBox({12.0, 1.0, 0.0}, Physics::MotionType::Dynamic, halfCrate);
    RunFrames(30);
    EXPECT_NEAR(HeightOf(crate), 1.0, kSinkTolerance);
    EXPECT_NEAR(HeightOf(otherCrate), 1.0, kSinkTolerance);
    EXPECT_NEAR(HeightOf(character), kTop, 2.0 * kSinkTolerance);
    EXPECT_NEAR(HeightOf(dynamicCharacter), kTop, 2.0 * kSinkTolerance);
    EXPECT_NEAR(HeightOf(atEdge), kTop, 2.0 * kSinkTolerance);
    EXPECT_NEAR(HeightOf(dynamicAtEdge), kTop, 2.0 * kSinkTolerance);
}

// At the end of a long fall the air takes most of the speed that gravity gives.
TEST_F(PendingGround, ABodyThatFallsVeryFastIsHeldToo)
{
    AddTerrain();
    const ECS::EntityHandle stone = AddBox({0.0, 6.0, 0.0}, Physics::MotionType::Dynamic, kHalfBoxExtents);
    RunFrames(2);
    PhysicsECS::Script::SetLinearVelocity(m_World, stone, Vector3(0.0f, -190.0f, 0.0f));
    const float64 height = HeightOf(stone);
    RunFrames(5);
    EXPECT_NEAR(HeightOf(stone), height, kSinkTolerance);
}

TEST_F(PendingGround, AStackAsleepOnABridgeStaysAsleep)
{
    AddTerrain();
    AddFloor(4.0f);
    const auto stack = AddStack(0.0, kFloorTop);
    ASSERT_TRUE(RunUntilAllSleep());

    std::array<Physics::Transform, 3> before{};
    const Physics::PhysicsWorld& physics = PhysicsECS::PhysicsWorldService::Get();
    for (std::size_t index = 0; index < stack.size(); ++index)
        before[index] = physics.GetBodyTransform(BodyOf(stack[index]));
    m_OnFrame = [] { EXPECT_EQ(CountAwakeBodies(), 0u); };
    RunFrames(30);
    for (std::size_t index = 0; index < stack.size(); ++index)
    {
        const Physics::Transform after = physics.GetBodyTransform(BodyOf(stack[index]));
        EXPECT_TRUE(SameBytes(after, before[index])) << "crate " << index;
    }
}

// A stack that sleeps does not fall when its bridge goes. When it wakes, it falls, so it is held.
TEST_F(PendingGround, AStackThatWakesOverPendingGroundIsHeld)
{
    AddTerrain();
    const ECS::EntityHandle floor = AddFloor(4.0f);
    const auto stack = AddStack(0.0, kFloorTop);
    ASSERT_TRUE(RunUntilAllSleep());
    m_World.DestroyEntityImmediate(floor);
    RunFrames(1);
    PhysicsECS::PhysicsWorldService::Get().ActivateBodiesInAABB(
        Physics::WorldBox{PlaceOf(stack[1]), Vector3(1.0f, 1.0f, 1.0f)});
    ASSERT_EQ(CountAwakeBodies(), 3u);
    RunFrames(20);
    ExpectStackAt(stack, kFloorTop, kSinkTolerance);

    RunUntilGroundIsBuilt(0);
    RunFrames(60);
    EXPECT_LT(HeightOf(stack[0]), 1.0) << "the stack falls when its ground is there";
    EXPECT_GT(HeightOf(stack[0]), 0.0);
}

TEST_F(PendingGround, AThrownStoneKeepsItsSpeedAndGoesOn)
{
    AddTerrain();
    const ECS::EntityHandle stone = AddBox({0.0, 3.0, 0.0}, Physics::MotionType::Dynamic, kHalfBoxExtents);
    RunFrames(2);
    PhysicsECS::Script::SetLinearVelocity(m_World, stone, Vector3(6.0f, -2.0f, 0.0f));
    const WorldPosition before = PlaceOf(stone);
    RunFrames(10);
    EXPECT_NEAR(PlaceOf(stone).X, before.X, kSinkTolerance);
    EXPECT_NEAR(HeightOf(stone), before.Y, kSinkTolerance);
    const Vector3 speed = PhysicsECS::Script::GetLinearVelocity(m_World, stone);
    EXPECT_FLOAT_EQ(speed.x, 6.0f);
    EXPECT_FLOAT_EQ(speed.y, -2.0f);

    RunUntilGroundIsBuilt(0);
    RunFrames(30);
    EXPECT_GT(PlaceOf(stone).X, before.X + 1.0);
    EXPECT_NEAR(HeightOf(stone), kHalfBox, 2.0 * kSinkTolerance);
}

// A collider that does not build gives no ground, so nothing waits for it.
TEST_F(PendingGround, ACharacterFallsWhenTheColliderOfItsGroundFails)
{
    AddTerrain();
    const ECS::EntityHandle character = AddCharacter({0.0, kStartGap, 0.0});
    RunFrames(3);
    ASSERT_NEAR(HeightOf(character), kStartGap, kSinkTolerance);
    FailTheCollidersOfTheGround();
    RunFrames(10);
    EXPECT_LT(HeightOf(character), -1.0);
}

// The next scene gives the same handles again, so a wait that ended in this one must not count there. The log says
// nothing in the next scene about a terrain of this one.
TEST_F(PendingGround, TheGroundOfTheNextSceneIsWaitedForAgain)
{
    std::vector<std::string> lines;
    const TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    AddTerrain();
    AddCharacter({0.0, kStartGap, 0.0});
    RunFrames(3);
    FailTheCollidersOfTheGround();
    RunFrames(2);
    ASSERT_TRUE(PhysicsECS::GetPendingGround(m_World).empty());

    m_World.Clear();
    AddTerrain();
    const ECS::EntityHandle character = AddCharacter({0.0, kStartGap, 0.0});
    RunFrames(20);
    EXPECT_NEAR(HeightOf(character), kStartGap, kSinkTolerance);
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "gets no collider"), 0u);
}

// A collider that is switched off gets no body.
TEST_F(PendingGround, ACharacterFallsWhenTheColliderOfItsGroundIsOff)
{
    AddTerrain();
    const ECS::EntityHandle character = AddCharacter({0.0, kStartGap, 0.0});
    RunFrames(3);
    std::vector<ECS::EntityHandle> colliders;
    m_World.Query<ECS::Read<Components::TerrainPageCollider>>().Each(
        [&colliders](ECS::EntityHandle entity, const Components::TerrainPageCollider&)
        { colliders.push_back(entity); });
    ASSERT_FALSE(colliders.empty());
    for (const ECS::EntityHandle collider : colliders)
        ECS::Entity(&m_World, collider).SetEnabled(false);
    RunFrames(10);
    EXPECT_LT(HeightOf(character), -1.0);
}

// A character in the air over a floor waits for the ground under the floor. When that ground never comes, the wait
// ends, and the character stands and walks on the floor that is there.
TEST_F(PendingGround, ACharacterOverAFloorComesDownWhenTheColliderUnderItFails)
{
    AddTerrain();
    AddFloor(4.0f);
    const ECS::EntityHandle character = AddCharacter({0.0, kFloorTop + 0.5, 0.0});
    RunFrames(10);
    ASSERT_NEAR(HeightOf(character), kFloorTop + 0.5, kSinkTolerance);
    FailTheCollidersOfTheGround();
    ExpectToStandAndWalkOnTheFloor(character);
}

// The shapes of the colliders come one in each frame and no body follows, as when the physics world is full: no job
// runs. So the waits of the four pages end in different frames. The log gets one line when the wait is long and one
// when it ends, for all pages of the ground together.
TEST_F(PendingGround, ACharacterOverAFloorComesDownTenSecondsAfterTheLastWorkForItsGround)
{
    std::vector<std::string> lines;
    const TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    AddTerrain();
    AddFloor(4.0f);
    const ECS::EntityHandle character = AddCharacter({0.0, kFloorTop + 0.5, 0.0});
    m_OnFrame = [this]
    {
        bool hasOne = false;
        m_World.Query<ECS::Write<Components::HeightFieldColliderShape>>().Each(
            [&hasOne](Components::HeightFieldColliderShape& shape)
            {
                if (shape.lastBuiltVersion == 0u && !std::exchange(hasOne, true))
                    shape.lastBuiltVersion = 1u;
            });
    };
    RunFrames(3);
    constexpr float32 kFrameSeconds = kStepsInFrame * kStepSeconds;
    RunFrames(static_cast<int>(9.5f / kFrameSeconds));
    EXPECT_NEAR(HeightOf(character), kFloorTop + 0.5, kSinkTolerance);
    RunFrames(static_cast<int>(1.0f / kFrameSeconds));
    ExpectToStandAndWalkOnTheFloor(character);

    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "is not built after 5 s. The first, in"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "the ground at 4 place(s) gets no collider"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "the build of its collider gave no result"), 1u);
}

// The pages of the first terrain wait from the second frame on. Those of the second terrain begin some frames later, so
// they are long some frames later too.
TEST_F(PendingGround, GroundThatIsLateInTwoFramesGivesOneLineInTheLog)
{
    std::vector<std::string> lines;
    const TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    AddTerrain();
    RunFrames(3);
    AddTerrain();
    RunFrames(static_cast<int>(7.0f / (kStepsInFrame * kStepSeconds)));

    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "is not built after 5 s. The first, in"), 1u);
}

TEST_F(PendingGround, ACharacterOverAFloorComesDownWhenTheTerrainHasNoHeights)
{
    Components::Terrain missing{};
    missing.BaseSource = Components::TerrainBaseSource::HeightmapAsset;
    missing.TerrainAssetGuid.Set(GUID::Generate()); // no such asset
    AddTerrain(missing);
    AddFloor(4.0f);
    ExpectToStandAndWalkOnTheFloor(AddCharacter({0.0, kFloorTop + 0.5, 0.0}));
}

// Past the edge of the terrain no ground is asked for, also when the floor reaches over the edge.
TEST_F(PendingGround, ACharacterOverAFloorPastTheEdgeOfTheTerrainComesDown)
{
    AddTerrain();
    constexpr float64 kEdge = 128.0;
    AddFloor(4.0f, kEdge);
    ExpectToStandAndWalkOnTheFloor(AddCharacter({kEdge + 0.5, kFloorTop + 0.5, 0.0}));
}

TEST_F(PendingGround, AGroundThatIsOnlySlowStillHoldsAfterTenSeconds)
{
    AddTerrain();
    const ECS::EntityHandle character = AddCharacter({0.0, kStartGap, 0.0});
    RunFrames(static_cast<int>(10.5f / (kStepsInFrame * kStepSeconds)));
    EXPECT_NEAR(HeightOf(character), kStartGap, kSinkTolerance);
}

TEST_F(PendingGround, APlaceOutsideTheTerrainHoldsNothing)
{
    AddTerrain();
    const ECS::EntityHandle character = AddCharacter({400.0, 1.0, 0.0});
    RunFrames(10);
    EXPECT_LT(HeightOf(character), -1.0);
}

TEST_F(PendingGround, GroundIsPendingFromTheFirstFrameUntilItIsBuilt)
{
    AddTerrain();
    const WorldPosition inside{0.0, kStartGap, 0.0};
    const WorldPosition outside{400.0, 0.0, 0.0};
    AddCharacter(inside);
    EXPECT_FALSE(IsPendingAt(inside)) << "no terrain gave a list yet";

    RunFrames(1);
    EXPECT_TRUE(IsPendingAt(inside));
    EXPECT_FALSE(IsPendingAt(outside));
    ECS::World otherWorld;
    EXPECT_EQ(PhysicsECS::FindPendingGround(otherWorld, inside), nullptr);

    m_World.Clear();
    EXPECT_FALSE(IsPendingAt(inside)) << "the list is of the scene before";

    AddTerrain();
    AddCharacter(inside);
    RunFrames(1);
    EXPECT_TRUE(IsPendingAt(inside));
    RunUntilGroundIsBuilt(0);
    RunFrames(30);
    EXPECT_TRUE(PhysicsECS::GetPendingGround(m_World).empty());
}

TEST_F(PendingGround, ALoadWaitsUntilTheGroundUnderEachCharacterIsBuilt)
{
    AddTerrain();
    AddCharacter({0.0, kStartGap, 0.0});
    AddCharacter({3.0, kStartGap, 0.0});
    for (int frame = 0; frame < 5; ++frame)
    {
        RunFrames(1);
        EXPECT_EQ(CountCharactersThatHoldALoad(), 2u) << "frame " << frame;
    }
    RunUntilGroundIsBuilt(0);
    RunFrames(30);
    EXPECT_EQ(CountCharactersThatHoldALoad(), 0u);
}

TEST_F(PendingGround, ALoadWaitsForTheGroundOfACharacterFromItsFirstFrame)
{
    EXPECT_EQ(CountThatWaitWhenOneMoreComesFarAway(2u), 1u);
}

// A terrain of one tile keeps ground at every place, so nothing is on its way.
TEST_F(PendingGround, ALoadWaitsForNoGroundOnATerrainOfOneTile)
{
    EXPECT_EQ(CountThatWaitWhenOneMoreComesFarAway(1u), 0u);
}

TEST_F(PendingGround, ACharacterThatDoesNotFallTowardsComingGroundHoldsNoLoad)
{
    AddTerrain();
    AddCharacter({400.0, 0.0, 0.0}); // beside the terrain
    CharacterController flyer;
    flyer.gravityScale = 0.0f;
    AddCharacter({0.0, 0.5, 0.0}, flyer);
    m_World.SetEntityEnabledImmediate(AddCharacter({3.0, kStartGap, 0.0}), false);
    RunFrames(1);
    ASSERT_TRUE(IsPendingAt({0.0, 0.5, 0.0}));
    EXPECT_EQ(CountCharactersThatHoldALoad(), 0u);
}

// A game can keep its clock paused until the load is ready, so the limit of a wait must not depend on that clock.
TEST_F(PendingGround, ALoadOfAPausedGameEndsItsWaitForGroundThatNeverComes)
{
    AddTerrain();
    AddCharacter({0.0, kStartGap, 0.0});
    RunFrames(3);
    RefuseTheBodiesOfTheGround();
    m_World.GetSimulationClock().Pause(ECS::SimulationClock::PauseSource::Game);
    constexpr float32 kFrameSeconds = kStepsInFrame * kStepSeconds;
    RunFrames(static_cast<int>(9.5f / kFrameSeconds));
    EXPECT_EQ(CountCharactersThatHoldALoad(), 1u);
    RunFrames(static_cast<int>(1.0f / kFrameSeconds));
    EXPECT_EQ(CountCharactersThatHoldALoad(), 0u);
}

// Play mode can end while the ground is on its way. Then nothing builds it, so nothing may wait for it.
TEST_F(PendingGround, AWorldWhoseSystemsRunNoMoreHoldsNoLoad)
{
    AddTerrain();
    AddCharacter({0.0, kStartGap, 0.0});
    RunFrames(1);
    ASSERT_EQ(CountCharactersThatHoldALoad(), 1u);
    EXPECT_EQ(CountCharactersThatHoldALoad(), 0u);
}

// The hold keeps nothing between two steps: a step that is taken back leaves the poses and speeds as they were.
TEST_F(PendingGround, AStepThatIsTakenBackChangesNothing)
{
    AddTerrain();
    const ECS::EntityHandle character = AddCharacter({0.0, 0.5, 0.0});
    const ECS::EntityHandle box = AddBox({3.0, 1.0, 0.0}, Physics::MotionType::Dynamic, kHalfBoxExtents);
    RunFrames(3);

    struct State
    {
        Physics::Transform Character;
        Physics::Transform Box;
        Vector3 CharacterSpeed;
        Vector3 BoxSpeed;
        Vector3 BoxTurn;

        bool Equals(const State& other) const
        {
            return SameBytes(Character, other.Character) && SameBytes(Box, other.Box) &&
                   SameBytes(CharacterSpeed, other.CharacterSpeed) && SameBytes(BoxSpeed, other.BoxSpeed) &&
                   SameBytes(BoxTurn, other.BoxTurn);
        }
    };
    const auto read = [&]
    {
        const Physics::PhysicsWorld& physics = PhysicsECS::PhysicsWorldService::Get();
        const Physics::CharacterHandle capsule = m_World.GetComponent<CharacterController>(character)->character;
        return State{physics.GetCharacterTransform(capsule), physics.GetBodyTransform(BodyOf(box)),
                     physics.GetCharacterLinearVelocity(capsule), physics.GetLinearVelocity(BodyOf(box)),
                     physics.GetAngularVelocity(BodyOf(box))};
    };
    const State before = read();
    m_OnFrame = [&] { EXPECT_TRUE(read().Equals(before)); };
    RunFrames(10);
}

TEST_F(PendingGround, AWarmFrameAsksNoMemory)
{
    AddTerrain();
    const ECS::EntityHandle character = AddCharacter({0.0, kStartGap, 0.0});
    AddBox({3.0, 1.0, 0.0}, Physics::MotionType::Dynamic, kHalfBoxExtents);
    RunFrames(16);
    {
        const Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
        RunFrames(16);
        EXPECT_EQ(allocations.Count(), 0u) << "while the ground is pending";
    }
    ASSERT_NEAR(HeightOf(character), kStartGap, kSinkTolerance);

    RunUntilGroundIsBuilt(0);
    RunFrames(60);
    const Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
    RunFrames(16);
    EXPECT_EQ(allocations.Count(), 0u) << "with all ground built";
}

} // namespace
} // namespace GameEngine
