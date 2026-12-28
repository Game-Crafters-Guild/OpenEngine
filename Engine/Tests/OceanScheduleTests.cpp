#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Ocean/OceanCollisionProvider.h"
#include "Ocean/OceanFlowSim.h"
#include "Ocean/OceanRenderFeature.h"
#include "Ocean/OceanSeabedDepth.h"
#include "Ocean/Systems/OceanBuoyancySystem.h"
#include "Ocean/Systems/OceanExtractionSystem.h"
#include "Ocean/Systems/RegisterOceanSystems.h"
#include "SplineECS/Systems/RegisterSplineSystems.h"
#include "WindECS/Systems/SceneWindSystem.h"
#include "Components/Rendering/Ocean.h"
#include "Components/Rendering/WindVolume.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SystemScheduling.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Physics/PhysicsWorld.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "PhysicsECS/Components/SphereColliderShape.h"
#include "PhysicsECS/PhysicsEntityEventCallbacks.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "PhysicsECS/Systems/PhysicsWorldHooks.h"
#include "PhysicsECS/Systems/RegisterPhysicsSystems.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace GameEngine::Ocean
{
namespace
{

int WaveOf(const ECS::SystemManager& manager, std::string_view systemName)
{
    const ECS::SystemExecutionPlan& plan = manager.GetExecutionPlan();
    for (std::size_t wave = 0; wave < plan.Waves.size(); ++wave)
    {
        for (std::size_t index : plan.Waves[wave].SystemIndices)
        {
            const char* name = manager.GetSequentialSystemName(index);
            if (name && std::string_view(name) == systemName)
                return static_cast<int>(wave);
        }
    }
    return -1;
}

TEST(OceanWindSchedule, OceanReadsTheWindAfterTheVolumePosesRefresh)
{
    ECS::SystemScheduleBuilder builder;
    WindECS::AddWindSystemsToSchedule(builder);
    AddOceanSystemsToSchedule(builder, nullptr, nullptr);
    ECS::SystemManager manager;
    builder.BuildAndRegisterWithWaves(manager, ECS::ScheduleCompleteness::Partial);
    ASSERT_TRUE(manager.GetExecutionPlan().IsValid());
    const int windWave = WaveOf(manager, "WindPoses");
    ASSERT_GE(windWave, 0);
    EXPECT_LT(windWave, WaveOf(manager, "OceanExtraction"));
}

// OceanExtraction samples spline data through pointers into SplineService
// storage, which SplineExtraction grows and rebuilds; systems inside one wave
// run in parallel, so the ordering has to be a declared edge. Built from the two
// modules' own schedule contributions only, so an undeclared edge puts both in
// wave 0 and fails here.
TEST(OceanSplineSchedule, SplineExtractionIsScheduledBeforeOceanExtraction)
{
    ECS::SystemScheduleBuilder builder;
    SplineECS::AddSplineSystemsToSchedule(builder);
    AddOceanSystemsToSchedule(builder, nullptr, nullptr);

    ECS::SystemManager manager;
    // Partial by design: this fixture's falsifiability depends on TransformHierarchy
    // and Camera being ABSENT. Registering them would place OceanExtraction in a
    // later wave than the dependency-less SplineExtraction whether or not the edge
    // under test exists, and the assertion below would pass vacuously.
    builder.BuildAndRegisterWithWaves(manager, ECS::ScheduleCompleteness::Partial);
    ASSERT_TRUE(manager.GetExecutionPlan().IsValid());

    const int splineWave = WaveOf(manager, "SplineExtraction");
    const int oceanWave = WaveOf(manager, "OceanExtraction");
    ASSERT_GE(splineWave, 0);
    ASSERT_GE(oceanWave, 0);
    EXPECT_LT(splineWave, oceanWave)
        << "OceanExtraction does not declare a dependency on SplineExtraction — "
           "same-wave systems execute in parallel";
}

constexpr float32 kGravity = 9.81f; // m/s^2, downward
constexpr float32 kStepSeconds = 1.0f / 60.0f;
constexpr uint64 kSimulatedSteps = 600u; // 10 s of simulation
// A body that holds its rest height stays well inside this band; one that gets 1/N of its lift does not.
constexpr float32 kRestTolerance = 0.02f; // meters

// A physics world of the service for one run, shut down at the end.
struct ScopedPhysicsWorld
{
    ScopedPhysicsWorld()
    {
        if (PhysicsECS::PhysicsWorldService::IsInitialized())
            PhysicsECS::PhysicsWorldService::Shutdown();
        PhysicsECS::PhysicsEntityEventCallbacks::ClearAll();
        Physics::PhysicsWorldSettings settings{};
        settings.gravity = Physics::Vector3(0.0f, -kGravity, 0.0f);
        settings.numThreads = 1;
        settings.maxBodies = 64;
        settings.maxBodyPairs = 64;
        settings.maxContactConstraints = 64;
        settings.tempAllocatorBytes = 4u * 1024u * 1024u;
        PhysicsECS::PhysicsWorldService::Initialize(settings, nullptr);
        PhysicsECS::PhysicsEntityEventCallbacks::NotifyWorldStateChanged();
    }

    ~ScopedPhysicsWorld()
    {
        PhysicsECS::PhysicsEntityEventCallbacks::ClearAll();
        if (PhysicsECS::PhysicsWorldService::IsInitialized())
            PhysicsECS::PhysicsWorldService::Shutdown();
    }
};

// The height where the lift of the four probes balances gravity on calm water at sea level 0:
// lift = mass * Strength * ((0 - y) + Draft + WaterLineOffset).
float32 RestHeight(const Components::OceanBuoyancy& buoyancy)
{
    return buoyancy.Draft + buoyancy.WaterLineOffset - kGravity / buoyancy.BuoyancyStrength;
}

// A Wind Volume over the whole world, which gives the sea its waves. The direction is the one the air moves to, in
// degrees from +X to +Z. The wind systems of the schedule publish it.
void AddWind(ECS::World& world, float32 speed, float32 blowsTowardDegrees = 0.0f)
{
    const float32 radians = Mathematics::ToRadians(blowsTowardDegrees);
    Components::WindVolume wind{};
    wind.IsGlobal = true;
    wind.DirectionX = std::cos(radians);
    wind.DirectionZ = std::sin(radians);
    wind.Speed = speed;
    world.AddComponentImmediate(world.CreateEntity(), wind);
}

// A unit body with the default OceanBuoyancy, at rest at its float height on a sea that is calm at wind speed 0
// (m/s), and the wind, ocean and physics systems from their own schedule registrations. The physics world outlives the
// ECS world.
class FloatingBodyWorld
{
public:
    explicit FloatingBodyWorld(float32 windSpeed = 0.0f)
    {
        PhysicsECS::RegisterPhysicsWorldHooks(m_World);

        m_Sea = m_World.CreateEntity();
        m_World.AddComponentImmediate(m_Sea, Components::OceanSurface{});
        AddWind(m_World, windSpeed);

        const Components::OceanBuoyancy buoyancy{};
        const Mathematics::WorldPosition start{0.0, static_cast<double>(RestHeight(buoyancy)), 0.0};
        const Components::Transform pose = Components::Transform::FromTRS(
            start, Mathematics::Quaternion::Identity(), Mathematics::Vector3(1.0f, 1.0f, 1.0f));
        Components::WorldTransform worldPose{};
        worldPose.Position = pose.Position;
        worldPose.Basis = pose.Basis;
        m_Body = m_World.CreateEntity();
        m_World.AddComponentImmediate(m_Body, pose);
        m_World.AddComponentImmediate(m_Body, worldPose);
        m_World.AddComponentImmediate(m_Body, Components::PhysicsBody{});
        m_World.AddComponentImmediate(m_Body, Components::PhysicsCollider{});
        m_World.AddComponentImmediate(m_Body, Components::SphereColliderShape{});
        m_World.AddComponentImmediate(m_Body, buoyancy);

        ECS::SystemScheduleBuilder builder;
        WindECS::AddWindSystemsToSchedule(builder);
        PhysicsECS::AddPhysicsSystemsToSchedule(builder);
        AddOceanSystemsToSchedule(builder, &m_RenderServices, nullptr);
        // Partial: the hierarchy, camera and spline systems the two modules name are not part of this world.
        builder.BuildAndRegisterWithWaves(m_Systems, ECS::ScheduleCompleteness::Partial);
        m_World.GetSimulationClock().SetFixedDeltaSeconds(kStepSeconds);
    }

    void RunFrame(float32 frameSeconds) { m_Systems.Update(m_World, frameSeconds); }
    ECS::SimulationClock& Clock() { return m_World.GetSimulationClock(); }

    // The backend body; an invalid handle when the physics init system did not build it.
    Physics::BodyHandle Body() const
    {
        const Components::PhysicsBody* built = m_World.GetComponent<Components::PhysicsBody>(m_Body);
        return built && built->initialized ? built->body : Physics::BodyHandle{};
    }

    // The collision provider of the ocean feature; null before the first frame makes the feature.
    IOceanCollisionProvider* Collision()
    {
        OceanRenderFeature* feature = m_RenderServices.GetFeature<OceanRenderFeature>();
        return feature ? &feature->GetCollisionProvider() : nullptr;
    }

    // The owner id under which the buoyancy system keeps the query of the body: the handle's Bits() plus 1.
    OceanCollisionOwnerId QueryOwner() const { return m_Body.Bits() + 1u; }

    void RemoveBuoyancy() { m_World.RemoveComponentImmediate<Components::OceanBuoyancy>(m_Body); }
    void RemoveSea() { m_World.DestroyEntityImmediate(m_Sea); }
    ECS::World& World() { return m_World; }
    Engine::Renderer::RenderServices& RenderServices() { return m_RenderServices; }

private:
    ScopedPhysicsWorld m_Physics;
    ECS::World m_World;
    Engine::Renderer::RenderServices m_RenderServices;
    ECS::SystemManager m_Systems;
    ECS::EntityHandle m_Sea{};
    ECS::EntityHandle m_Body{};
};

// The height of the floating body after kSimulatedSteps physics steps in frames of `frameSeconds`.
float32 HeightAfterTenSeconds(float32 frameSeconds)
{
    FloatingBodyWorld scene;
    while (scene.Clock().GetTick() < kSimulatedSteps)
        scene.RunFrame(frameSeconds);

    const Physics::BodyHandle body = scene.Body();
    EXPECT_TRUE(body.IsValid()) << "the physics init system did not build the body";
    if (!body.IsValid())
        return 0.0f;
    return static_cast<float32>(PhysicsECS::PhysicsWorldService::Get().GetBodyTransform(body).position.Y);
}

// Jolt clears the force of a body after each update, so the lift and drag must reach every physics step.
// A body at rest at its float height holds it at one, two and four steps per frame, and at frames that run
// a step only every second frame.
TEST(OceanBuoyancySchedule, ABodyAtRestHoldsItsFloatHeightAtAnyNumberOfStepsPerFrame)
{
    const float32 rest = RestHeight(Components::OceanBuoyancy{});
    EXPECT_NEAR(HeightAfterTenSeconds(kStepSeconds), rest, kRestTolerance) << "one step per frame";
    EXPECT_NEAR(HeightAfterTenSeconds(2.0f * kStepSeconds), rest, kRestTolerance) << "two steps per frame";
    EXPECT_NEAR(HeightAfterTenSeconds(4.0f * kStepSeconds), rest, kRestTolerance) << "four steps per frame";
    EXPECT_NEAR(HeightAfterTenSeconds(0.5f * kStepSeconds), rest, kRestTolerance) << "one step every second frame";
}

constexpr float32 kWavyWindSpeed = 10.0f; // m/s

// The height of a body on wavy water at the end of each frame of `stepsPerFrame` physics steps.
std::vector<double> HeightsOnWaves(uint32 stepsPerFrame, uint64 ticks)
{
    FloatingBodyWorld scene(kWavyWindSpeed);
    std::vector<double> heights;
    while (scene.Clock().GetTick() < ticks)
    {
        scene.RunFrame(static_cast<float32>(stepsPerFrame) * kStepSeconds);
        const Physics::BodyHandle body = scene.Body();
        EXPECT_TRUE(body.IsValid()) << "the physics init system did not build the body";
        if (!body.IsValid())
            return {};
        heights.push_back(PhysicsECS::PhysicsWorldService::Get().GetBodyTransform(body).position.Y);
    }
    return heights;
}

// A frame completes the water query of a body once, and each step of the frame reads that result. So a body on waves
// moves nearly the same at one and at two steps per frame.
TEST(OceanBuoyancySchedule, ABodyOnWavesMovesTheSameAtOneAndTwoStepsPerFrame)
{
    constexpr uint32 kStepsPerFrame = 2u;
    constexpr uint64 kTicks = 1200u;       // 20 s of simulation
    constexpr uint64 kSettleTicks = 300u;  // the start transient is not compared
    constexpr double kHeightErrorLimit = 0.05; // meters, root mean square
    const std::vector<double> oneStep = HeightsOnWaves(1u, kTicks);
    const std::vector<double> twoSteps = HeightsOnWaves(kStepsPerFrame, kTicks);
    ASSERT_EQ(oneStep.size(), kTicks);
    ASSERT_EQ(twoSteps.size(), kTicks / kStepsPerFrame);

    double sumOfSquares = 0.0;
    double highest = 0.0;
    uint32 compared = 0u;
    for (std::size_t frame = kSettleTicks / kStepsPerFrame; frame < twoSteps.size(); ++frame)
    {
        const double reference = oneStep[(frame + 1u) * kStepsPerFrame - 1u];
        sumOfSquares += (twoSteps[frame] - reference) * (twoSteps[frame] - reference);
        highest = std::max(highest, std::abs(reference));
        ++compared;
    }
    EXPECT_LT(std::sqrt(sumOfSquares / compared), kHeightErrorLimit);
    EXPECT_GT(highest, 10.0 * kHeightErrorLimit) << "the waves do not move the body";
}

// Holds a body still at its start pose, and returns the X velocity (m/s) that the drag of the moving water gives it in
// one step of `buoyancy` and the physics.
float32 DragVelocityOfOneStep(FloatingBodyWorld& scene, OceanBuoyancySystem& buoyancy, const Physics::Transform& pose)
{
    Physics::PhysicsWorld& physics = PhysicsECS::PhysicsWorldService::Get();
    physics.SetBodyTransform(scene.Body(), pose, Physics::ActivationMode::Activate);
    physics.SetLinearVelocity(scene.Body(), Physics::Vector3(0.0f, 0.0f, 0.0f));
    physics.SetAngularVelocity(scene.Body(), Physics::Vector3(0.0f, 0.0f, 0.0f));
    buoyancy.Update(scene.World(), kStepSeconds);
    physics.Step(kStepSeconds);
    return physics.GetLinearVelocity(scene.Body()).x;
}

// The waves move the water, and the drag pulls a still body with it. The second step of a frame reads the same water
// as the first, so it pulls the same.
TEST(OceanBuoyancySchedule, TheSecondStepOfAFrameDragsABodyWithTheMovingWater)
{
    constexpr uint32 kFrames = 60u;
    constexpr float32 kMovingWater = 1e-3f; // m/s in one step
    FloatingBodyWorld scene(kWavyWindSpeed);
    scene.RunFrame(kStepSeconds);
    ASSERT_TRUE(scene.Body().IsValid()) << "the physics init system did not build the body";
    const Physics::Transform pose = PhysicsECS::PhysicsWorldService::Get().GetBodyTransform(scene.Body());

    OceanExtractionSystem extraction(&scene.RenderServices());
    OceanBuoyancySystem buoyancy(&scene.RenderServices());
    // The first frame submits the first query of this system.
    extraction.Update(scene.World(), 2.0f * kStepSeconds);
    DragVelocityOfOneStep(scene, buoyancy, pose);
    float32 fastest = 0.0f;
    for (uint32 frame = 0u; frame < kFrames; ++frame)
    {
        extraction.Update(scene.World(), 2.0f * kStepSeconds);
        const float32 firstStep = DragVelocityOfOneStep(scene, buoyancy, pose);
        const float32 secondStep = DragVelocityOfOneStep(scene, buoyancy, pose);
        EXPECT_FLOAT_EQ(secondStep, firstStep) << "frame " << frame;
        fastest = std::max(fastest, std::abs(secondStep));
    }
    EXPECT_GT(fastest, kMovingWater) << "the second step reads still water";
}

// Systems in one wave run in parallel, and buoyancy adds forces to the bodies that the step moves.
// So buoyancy has a wave before the step, and no Frame wave splits the two into separate runs of steps.
TEST(OceanBuoyancySchedule, BuoyancyRunsBeforeThePhysicsStepInTheSameRunOfSteps)
{
    ECS::SystemScheduleBuilder builder;
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    AddOceanSystemsToSchedule(builder, nullptr, nullptr);
    ECS::SystemManager manager;
    builder.BuildAndRegisterWithWaves(manager, ECS::ScheduleCompleteness::Partial);
    const ECS::SystemExecutionPlan& plan = manager.GetExecutionPlan();
    ASSERT_TRUE(plan.IsValid());
    const int buoyancyWave = WaveOf(manager, "OceanBuoyancy");
    const int stepWave = WaveOf(manager, "PhysicsStep");
    ASSERT_GE(buoyancyWave, 0);
    ASSERT_GE(stepWave, 0);
    ASSERT_LT(buoyancyWave, stepWave) << "PhysicsStep declares no edge on OceanBuoyancy";
    for (int wave = buoyancyWave; wave <= stepWave; ++wave)
        EXPECT_EQ(plan.Waves[wave].Cadence, ECS::SystemCadence::Simulation) << "wave " << wave;
}

// A clock at time scale 0, as a paused clock, runs no physics step, so a force added in those frames would
// reach the first step after the resume, once for each such frame. A body at rest leaves that step at rest.
TEST(OceanBuoyancySchedule, ABodyAtRestStaysAtRestOnTheFirstStepAfterAPause)
{
    constexpr int kPausedFrames = 10;
    // One extra step of lift (mass * g for 1/60 s) gives about 0.16 m/s; a body at rest stays far below.
    constexpr float32 kRestSpeedTolerance = 0.05f; // m/s

    FloatingBodyWorld scene;
    scene.RunFrame(kStepSeconds);
    scene.Clock().SetTimeScale(0.0);
    for (int frame = 0; frame < kPausedFrames; ++frame)
        scene.RunFrame(kStepSeconds);
    scene.Clock().SetTimeScale(1.0);
    const uint64 ticksBeforeResume = scene.Clock().GetTick();
    scene.RunFrame(kStepSeconds);
    ASSERT_EQ(scene.Clock().GetTick(), ticksBeforeResume + 1u) << "the resumed frame did not run one step";

    const Physics::BodyHandle body = scene.Body();
    ASSERT_TRUE(body.IsValid()) << "the physics init system did not build the body";
    EXPECT_NEAR(PhysicsECS::PhysicsWorldService::Get().GetLinearVelocity(body).y, 0.0f, kRestSpeedTolerance);
}

// The handle that the provider holds for `owner`, or a new one when it holds none. For a known owner, Submit
// only replaces the points, and the buoyancy system replaces them again on its next step.
OceanCollisionQueryHandle HandleOfOwner(IOceanCollisionProvider& provider, OceanCollisionOwnerId owner)
{
    const Mathematics::WorldPosition point{};
    OceanCollisionQueryDesc query{};
    query.Owner = owner;
    query.Points = &point;
    query.Count = 1u;
    return provider.Submit(query);
}

// A body that the buoyancy system visits at each step keeps its one query at the provider, and a body that
// loses its OceanBuoyancy has its query cancelled at the end of the next step.
TEST(OceanBuoyancySchedule, AVisitedBodyKeepsItsQueryAndABodyWithoutBuoyancyLosesIt)
{
    FloatingBodyWorld scene;
    scene.RunFrame(kStepSeconds);
    IOceanCollisionProvider* provider = scene.Collision();
    ASSERT_NE(provider, nullptr);
    const OceanCollisionQueryHandle handle = HandleOfOwner(*provider, scene.QueryOwner());
    ASSERT_NE(handle, 0u);

    scene.RunFrame(kStepSeconds);
    EXPECT_EQ(HandleOfOwner(*provider, scene.QueryOwner()), handle) << "the query of a visited body was cancelled";

    scene.RemoveBuoyancy();
    scene.RunFrame(kStepSeconds);
    EXPECT_EQ(provider->GetStatus(handle), OceanQueryStatus::InvalidArgument)
        << "the query of a body without OceanBuoyancy is still at the provider";
}

// A frame can run no physics step, so an ocean can leave when no query of a body waits. The results of the query go
// with the ocean: the body reads none of them when another ocean appears.
TEST(OceanBuoyancySchedule, AnOceanThatLeavesInAFrameWithNoStepLeavesNoResult)
{
    FloatingBodyWorld scene;
    scene.RunFrame(kStepSeconds);
    IOceanCollisionProvider* provider = scene.Collision();
    ASSERT_NE(provider, nullptr);
    const OceanCollisionQueryHandle handle = HandleOfOwner(*provider, scene.QueryOwner());
    scene.RunFrame(kStepSeconds);

    scene.Clock().SetTimeScale(0.0);
    scene.RunFrame(kStepSeconds);
    OceanSurfaceSample water[4]{};
    ASSERT_EQ(provider->GetStatus(handle), OceanQueryStatus::Success) << "the query of the last step still waits";
    ASSERT_TRUE(provider->CopyResults(handle, water, nullptr, 4u));

    scene.RemoveSea();
    scene.RunFrame(kStepSeconds);
    EXPECT_FALSE(provider->CopyResults(handle, water, nullptr, 4u)) << "a result of the removed ocean";
}

// A headless world with no OceanSurface leaves its engine-owned OceanRenderFeature inactive.
TEST(OceanBuoyancySchedule, AHeadlessWorldWithNoWaterLeavesHeadlessOceanFeatureInactive)
{
    ECS::World world;
    world.SetHeadless(true);
    const ECS::EntityHandle body = world.CreateEntity();
    world.AddComponentImmediate(body, Components::OceanWaterBody{});
    world.AddComponentImmediate(body, Components::WorldTransform{});

    OceanRenderFeature headlessFeature;
    headlessFeature.SetDeterministicCpuOnly(true);
    ECS::SystemScheduleBuilder builder;
    AddOceanSystemsToSchedule(builder, nullptr, &headlessFeature);
    ECS::SystemManager systems;
    builder.BuildAndRegisterWithWaves(systems, ECS::ScheduleCompleteness::Partial);
    systems.Update(world, kStepSeconds);

    EXPECT_FALSE(headlessFeature.HasOcean());
}

// A headless world has no light to filter, so a sea that takes light runs there with no renderer.
TEST(OceanBuoyancySchedule, AHeadlessSeaThatTakesLightRunsWithNoRenderServices)
{
    ECS::World world;
    world.SetHeadless(true);
    Components::OceanSurface sea{};
    sea.UnderwaterLightAttenuation = ColorLinear(0.4f, 0.1f, 0.05f, 1.0f);
    world.AddComponentImmediate(world.CreateEntity(), sea);

    OceanRenderFeature headlessFeature;
    headlessFeature.SetDeterministicCpuOnly(true);
    ECS::SystemScheduleBuilder builder;
    AddOceanSystemsToSchedule(builder, nullptr, &headlessFeature);
    ECS::SystemManager systems;
    builder.BuildAndRegisterWithWaves(systems, ECS::ScheduleCompleteness::Partial);
    systems.Update(world, kStepSeconds);

    EXPECT_TRUE(headlessFeature.HasOcean());
}

// Builds a floating sphere on a wavy sea with an active flow source, returning the ship entity.
ECS::EntityHandle BuildDeterministicOceanScene(ECS::World& world)
{
    const ECS::EntityHandle sea = world.CreateEntity();
    Components::OceanSurface surface{};
    surface.Flow = true;
    surface.SeaLevel = 0.0f;
    world.AddComponentImmediate(sea, surface);
    AddWind(world, 4.0f, 30.0f);

    const ECS::EntityHandle flowEntity = world.CreateEntity();
    Components::OceanFlowSource flow{};
    flow.ExtentX = 500.0f;
    flow.ExtentZ = 500.0f;
    flow.FlowX = 4.0f;
    flow.FlowZ = -2.0f;
    world.AddComponentImmediate(flowEntity, flow);
    world.AddComponentImmediate(flowEntity, Components::WorldTransform{});

    const Components::OceanBuoyancy buoyancy{};
    const Mathematics::WorldPosition start{0.0, static_cast<double>(RestHeight(buoyancy)), 0.0};
    const Components::Transform pose = Components::Transform::FromTRS(
        start, Mathematics::Quaternion::Identity(), Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    Components::WorldTransform worldPose{};
    worldPose.Position = pose.Position;
    worldPose.Basis = pose.Basis;

    const ECS::EntityHandle ship = world.CreateEntity();
    world.AddComponentImmediate(ship, pose);
    world.AddComponentImmediate(ship, worldPose);
    world.AddComponentImmediate(ship, Components::PhysicsBody{});
    world.AddComponentImmediate(ship, Components::PhysicsCollider{});
    world.AddComponentImmediate(ship, Components::SphereColliderShape{});
    world.AddComponentImmediate(ship, buoyancy);
    world.GetSimulationClock().SetFixedDeltaSeconds(kStepSeconds);
    return ship;
}

// Not final: SystemScheduleBuilder::Add derives a NamedSystem wrapper from it.
class PriorSimulationStubSystem : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    const char* GetName() const override { return "PriorSimStub"; }
    void Update(ECS::World&, float32) override { ++Steps; }
    uint64 Steps = 0u;
};

struct DeterministicOceanOutcome
{
    Physics::Transform Pose{};
    Physics::Vector3 Velocity{};
    OceanCurrentSample FlowSample{};
    float32 LowestWater = 0.0f;  // meters, at the origin over all frames
    float32 HighestWater = 0.0f; // meters, at the origin over all frames
    bool Valid = false;
};

DeterministicOceanOutcome RunDeterministicOceanTrajectory(bool headless, float32 frameSeconds, uint64 totalTicks,
                                                          bool attachFarClientCamera = false)
{
    DeterministicOceanOutcome outcome{};
    ScopedPhysicsWorld physics;
    ECS::World world;
    world.SetHeadless(headless);
    PhysicsECS::RegisterPhysicsWorldHooks(world);

    const ECS::EntityHandle ship = BuildDeterministicOceanScene(world);

    Engine::Renderer::RenderServices renderServices;
    OceanRenderFeature headlessFeature;
    headlessFeature.SetDeterministicCpuOnly(true);
    if (!headless)
    {
        renderServices.EnsureFeature<OceanRenderFeature>().SetDeterministicCpuOnly(true);
        if (attachFarClientCamera)
        {
            const Rendering::CameraId cameraId = renderServices.Views().AllocateCamera("FarClientCam");
            Rendering::CameraData camera{};
            Engine::Renderer::SetCameraEye(camera, Mathematics::WorldPosition{5000.0, 10.0, 5000.0});
            renderServices.Views().SetCameraData(cameraId, camera, Rendering::CameraRanges{});
            renderServices.Views().SetViewpointCamera(cameraId);
        }
    }

    ECS::SystemScheduleBuilder builder;
    WindECS::AddWindSystemsToSchedule(builder);
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    AddOceanSystemsToSchedule(builder, headless ? nullptr : &renderServices,
                              headless ? &headlessFeature : nullptr);
    ECS::SystemManager systems;
    builder.BuildAndRegisterWithWaves(systems, ECS::ScheduleCompleteness::Partial);

    const OceanRenderFeature* feature =
        headless ? &headlessFeature : renderServices.GetFeature<OceanRenderFeature>();
    while (world.GetSimulationClock().GetTick() < totalTicks)
    {
        systems.Update(world, frameSeconds);
        const float32 water = feature->SampleSurface(Mathematics::WorldPosition{}).Height;
        outcome.LowestWater = std::min(outcome.LowestWater, water);
        outcome.HighestWater = std::max(outcome.HighestWater, water);
    }

    EXPECT_EQ(world.GetSimulationClock().GetTick(), totalTicks);

    if (feature->HasOcean())
        outcome.FlowSample = feature->SampleFlow(Mathematics::WorldPosition{0.0, 0.0, 0.0});

    const Components::PhysicsBody* body = world.GetComponent<Components::PhysicsBody>(ship);
    if (body && body->body.IsValid())
    {
        outcome.Pose = PhysicsECS::PhysicsWorldService::Get().GetBodyTransform(body->body);
        outcome.Velocity = PhysicsECS::PhysicsWorldService::Get().GetLinearVelocity(body->body);
        outcome.Valid = true;
    }

    return outcome;
}

// A headless server world (renderServices == nullptr, 1 step/frame) and a world with render
// services and SetDeterministicCpuOnly(true) (2 steps/frame) evaluate identical fixed-step ocean
// waves, flow currents, seabed depth, and buoyant rigid-body trajectories within the same build.
TEST(OceanBuoyancySchedule, HeadlessOceanBuoyancyAndFlowMatchDeterministicClientAcrossStepCounts)
{
    constexpr uint64 kTotalTicks = 120u;
    constexpr float32 kSmallestWaveRange = 0.05f; // meters
    const DeterministicOceanOutcome headlessOutcome =
        RunDeterministicOceanTrajectory(/*headless=*/true, kStepSeconds, kTotalTicks);
    const DeterministicOceanOutcome clientOutcome =
        RunDeterministicOceanTrajectory(/*headless=*/false, 2.0f * kStepSeconds, kTotalTicks,
                                        /*attachFarClientCamera=*/true);

    ASSERT_TRUE(headlessOutcome.Valid);
    ASSERT_TRUE(clientOutcome.Valid);
    EXPECT_TRUE(headlessOutcome.FlowSample.Valid);
    EXPECT_NEAR(headlessOutcome.FlowSample.FlowX, 4.0f, 1e-4f);
    EXPECT_NEAR(headlessOutcome.FlowSample.FlowZ, -2.0f, 1e-4f);
    EXPECT_GT(headlessOutcome.HighestWater - headlessOutcome.LowestWater, kSmallestWaveRange) << "the sea is flat";

    // Body actually floated and drifted along the headless flow current (+X, -Z).
    EXPECT_GT(headlessOutcome.Pose.position.X, 0.5);
    EXPECT_LT(headlessOutcome.Pose.position.Z, -0.25);
    EXPECT_NEAR(headlessOutcome.Pose.position.Y, static_cast<double>(RestHeight(Components::OceanBuoyancy{})), 1.5);

    // Identical fixed-step trajectory within the same build between headless (1 step/frame)
    // and deterministic client (2 steps/frame).
    EXPECT_DOUBLE_EQ(headlessOutcome.Pose.position.X, clientOutcome.Pose.position.X);
    EXPECT_DOUBLE_EQ(headlessOutcome.Pose.position.Y, clientOutcome.Pose.position.Y);
    EXPECT_DOUBLE_EQ(headlessOutcome.Pose.position.Z, clientOutcome.Pose.position.Z);
    EXPECT_FLOAT_EQ(headlessOutcome.Velocity.x, clientOutcome.Velocity.x);
    EXPECT_FLOAT_EQ(headlessOutcome.Velocity.y, clientOutcome.Velocity.y);
    EXPECT_FLOAT_EQ(headlessOutcome.Velocity.z, clientOutcome.Velocity.z);
}

// Clearing a world with render services from an ocean scene to a waterless scene clears HasOcean
// on RenderServices and cancels prior buoyancy collision handles.
TEST(OceanBuoyancySchedule, RenderServicesWorldClearToWaterlessSceneClearsOceanAndCancelsBuoyancyQueries)
{
    ScopedPhysicsWorld physics;
    ECS::World world;
    PhysicsECS::RegisterPhysicsWorldHooks(world);
    const ECS::EntityHandle ship = BuildDeterministicOceanScene(world);

    Engine::Renderer::RenderServices renderServices;
    ECS::SystemScheduleBuilder builder;
    WindECS::AddWindSystemsToSchedule(builder);
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    AddOceanSystemsToSchedule(builder, &renderServices, nullptr);
    ECS::SystemManager systems;
    builder.BuildAndRegisterWithWaves(systems, ECS::ScheduleCompleteness::Partial);

    systems.Update(world, kStepSeconds);
    OceanRenderFeature* feature = renderServices.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(feature->HasOcean());
    const OceanCollisionQueryHandle handle =
        HandleOfOwner(feature->GetCollisionProvider(), ship.Bits() + 1u);
    ASSERT_NE(handle, 0u);

    // Clear world to a waterless scene; next frame must tear down HasOcean and cancel the old query.
    world.Clear();
    systems.Update(world, kStepSeconds);
    EXPECT_FALSE(feature->HasOcean()) << "World::Clear to a waterless scene left a ghost ocean";
    EXPECT_EQ(feature->GetCollisionProvider().GetStatus(handle), OceanQueryStatus::InvalidArgument)
        << "World::Clear leaked prior buoyancy collision query on RenderServices";
}

// Clearing a headless world from an ocean scene to a waterless scene clears HasOcean on the
// engine-owned headless OceanRenderFeature and cancels prior buoyancy collision handles.
TEST(OceanBuoyancySchedule, HeadlessWorldClearToWaterlessSceneClearsHeadlessOceanFeature)
{
    ScopedPhysicsWorld physics;
    ECS::World world;
    world.SetHeadless(true);
    PhysicsECS::RegisterPhysicsWorldHooks(world);
    const ECS::EntityHandle ship = BuildDeterministicOceanScene(world);

    OceanRenderFeature headlessFeature;
    headlessFeature.SetDeterministicCpuOnly(true);
    ECS::SystemScheduleBuilder builder;
    WindECS::AddWindSystemsToSchedule(builder);
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    AddOceanSystemsToSchedule(builder, nullptr, &headlessFeature);
    ECS::SystemManager systems;
    builder.BuildAndRegisterWithWaves(systems, ECS::ScheduleCompleteness::Partial);

    systems.Update(world, kStepSeconds);
    ASSERT_TRUE(headlessFeature.HasOcean());
    const OceanCollisionQueryHandle handle =
        HandleOfOwner(headlessFeature.GetCollisionProvider(), ship.Bits() + 1u);
    ASSERT_NE(handle, 0u);

    world.Clear();
    systems.Update(world, kStepSeconds);
    EXPECT_FALSE(headlessFeature.HasOcean())
        << "World::Clear on a headless world must tear down HasOcean on the headless ocean feature";
    EXPECT_EQ(headlessFeature.GetCollisionProvider().GetStatus(handle), OceanQueryStatus::InvalidArgument)
        << "World::Clear leaked prior buoyancy collision query on headless ocean feature";
}

// A world with render services keeps its ocean clock advancing across World::Clear() and uses
// frame delta rather than fixed-step simulation ticks.
TEST(OceanBuoyancySchedule, RenderServicesWorldClearKeepsOceanClockRunningAndUsesFrameDelta)
{
    ECS::World world;
    world.GetSimulationClock().SetFixedDeltaSeconds(kStepSeconds);
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});

    Engine::Renderer::RenderServices renderServices;
    ECS::SystemScheduleBuilder builder;
    AddOceanSystemsToSchedule(builder, &renderServices, nullptr);
    ECS::SystemManager systems;
    builder.BuildAndRegisterWithWaves(systems, ECS::ScheduleCompleteness::Partial);

    // Advance the simulation clock by 1 tick (1/60 s), while feeding a 0.25 s frame delta so a
    // world with render services that wrongly took fixed-step time would report ~1/60 instead of 0.25.
    world.GetSimulationClock().Advance(kStepSeconds);
    ASSERT_TRUE(world.GetSimulationClock().BeginStep());
    systems.Update(world, 0.25f);

    OceanRenderFeature* feature = renderServices.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_FALSE(feature->IsDeterministicCpuOnly());
    const float32 timeBeforeClear = feature->GetParams().Time;
    EXPECT_NEAR(timeBeforeClear, 0.25f, 1e-4f);

    world.Clear();
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    systems.Update(world, 0.15f);
    EXPECT_NEAR(feature->GetParams().Time, timeBeforeClear + 0.15f, 1e-4f)
        << "World::Clear on a world with render services must keep the ocean clock running instead of resetting to 0";
}

// Before the flow feature initializes on a world with render services, SampleFlow reports zero
// current even when OceanFlowSource entities exist in the scene.
TEST(OceanBuoyancySchedule, RenderServicesWorldSampleFlowReturnsNoCurrentBeforeFlowFeatureInitialized)
{
    ScopedPhysicsWorld physics;
    ECS::World world;
    PhysicsECS::RegisterPhysicsWorldHooks(world);
    (void)BuildDeterministicOceanScene(world);

    Engine::Renderer::RenderServices renderServices;
    ECS::SystemScheduleBuilder builder;
    WindECS::AddWindSystemsToSchedule(builder);
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    AddOceanSystemsToSchedule(builder, &renderServices, nullptr);
    ECS::SystemManager systems;
    builder.BuildAndRegisterWithWaves(systems, ECS::ScheduleCompleteness::Partial);

    systems.Update(world, kStepSeconds);
    OceanRenderFeature* feature = renderServices.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_FALSE(feature->IsFlowReady());
    ASSERT_FALSE(feature->IsDeterministicCpuOnly());
    EXPECT_FALSE(feature->GetFlow().HasSources());

    const OceanCurrentSample sample = feature->SampleFlow(Mathematics::WorldPosition{0.0, 0.0, 0.0});
    EXPECT_TRUE(sample.Valid);
    EXPECT_FLOAT_EQ(sample.FlowX, 0.0f);
    EXPECT_FLOAT_EQ(sample.FlowZ, 0.0f);
}

// Before the seabed depth feature initializes on a world with render services, OceanExtraction
// leaves seabeds and saved depth caches unset even when seabed sources exist in the scene.
TEST(OceanBuoyancySchedule, RenderServicesWorldSkipsSeabedsBeforeSeabedFeatureInitialized)
{
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});

    const ECS::EntityHandle seabedEntity = world.CreateEntity();
    Components::OceanSeabed seabed{};
    seabed.ExtentX = 20.0f;
    seabed.ExtentZ = 20.0f;
    seabed.BaseHeight = -2.0f;
    world.AddComponentImmediate(seabedEntity, seabed);
    world.AddComponentImmediate(seabedEntity, Components::WorldTransform{});

    Engine::Renderer::RenderServices renderServices;
    ECS::SystemScheduleBuilder builder;
    AddOceanSystemsToSchedule(builder, &renderServices, nullptr);
    ECS::SystemManager systems;
    builder.BuildAndRegisterWithWaves(systems, ECS::ScheduleCompleteness::Partial);

    systems.Update(world, kStepSeconds);
    OceanRenderFeature* feature = renderServices.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_FALSE(feature->IsSeabedDepthReady());
    ASSERT_FALSE(feature->IsDeterministicCpuOnly());
    EXPECT_FALSE(feature->GetSeabedDepth().HasSeabeds());
    float32 sampledDepth = 0.0f;
    EXPECT_FALSE(feature->GetSeabedDepth().SampleDepth(0.0f, 0.0f, sampledDepth));

    // Enabling deterministic CPU mode on the same scene uploads the seabed to the CPU mirror.
    feature->SetDeterministicCpuOnly(true);
    systems.Update(world, kStepSeconds);
    EXPECT_TRUE(feature->GetSeabedDepth().HasSeabeds());
    EXPECT_TRUE(feature->GetSeabedDepth().SampleDepth(0.0f, 0.0f, sampledDepth));
    EXPECT_NEAR(sampledDepth, 2.0f, 1e-4f);
}

// When a Simulation run executes before OceanExtraction, deterministic ocean time must not
// double-count GetStepsThisFrame().
TEST(OceanBuoyancySchedule, DeterministicOceanDoesNotDoubleCountTicksAfterPriorSimulationWave)
{
    ECS::World world;
    world.SetHeadless(true);
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    world.GetSimulationClock().SetFixedDeltaSeconds(kStepSeconds);

    OceanRenderFeature headlessFeature;
    headlessFeature.SetDeterministicCpuOnly(true);
    ECS::SystemScheduleBuilder builder;
    builder.Add<PriorSimulationStubSystem>("PriorSimStub", ECS::SystemPhase::Early, 20, {});
    AddOceanSystemsToSchedule(builder, nullptr, &headlessFeature);
    ECS::SystemManager systems;
    builder.BuildAndRegisterWithWaves(systems, ECS::ScheduleCompleteness::Partial);

    // Run 3 steps in a single frame: PriorSimStub advances clock tick 0 -> 3 before OceanExtraction.
    systems.Update(world, 3.0f * kStepSeconds);
    ASSERT_EQ(world.GetSimulationClock().GetTick(), 3u);
    ASSERT_TRUE(headlessFeature.HasOcean());
    EXPECT_NEAR(headlessFeature.GetParams().Time, 3.0f * kStepSeconds, 1e-5f)
        << "OceanExtraction must not double-count GetStepsThisFrame() after a prior Simulation wave";
}

// In deterministic CPU-only mode, a world with render services and an active camera does not cull
// saved depth caches by camera distance so it selects the same depth set as a headless server.
TEST(OceanBuoyancySchedule, DeterministicClientIgnoresCameraForSavedDepthCacheSelection)
{
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle cacheEntity = world.CreateEntity();
    Components::OceanDepthCacheSource cache{};
    cache.CacheAsset.Set(GUID::Generate());
    cache.BakeOriginX = 5000.0f;
    cache.BakeOriginZ = 5000.0f;
    cache.BakeSizeX = 64.0f;
    cache.BakeSizeZ = 64.0f;
    cache.StreamRadius = 100.0f;
    world.AddComponentImmediate(cacheEntity, cache);

    Engine::Renderer::RenderServices renderServices;
    const Rendering::CameraId cameraId = renderServices.Views().AllocateCamera("TestCam");
    Rendering::CameraData camera{};
    Engine::Renderer::SetCameraEye(camera, Mathematics::WorldPosition{0.0, 10.0, 0.0});
    renderServices.Views().SetCameraData(cameraId, camera, Rendering::CameraRanges{});
    renderServices.Views().SetViewpointCamera(cameraId);

    ECS::SystemScheduleBuilder builder;
    AddOceanSystemsToSchedule(builder, &renderServices, nullptr);
    ECS::SystemManager systems;
    builder.BuildAndRegisterWithWaves(systems, ECS::ScheduleCompleteness::Partial);

    // Non-deterministic mode: camera at origin drops the far depth cache outside StreamRadius=100.
    systems.Update(world, kStepSeconds);
    OceanRenderFeature* feature = renderServices.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    EXPECT_EQ(feature->GetInputStats().DroppedSavedDepthCaches, 1u);

    // Deterministic CPU-only mode: camera distance culling is disabled to match headless servers.
    feature->SetDeterministicCpuOnly(true);
    systems.Update(world, kStepSeconds);
    EXPECT_EQ(feature->GetInputStats().DroppedSavedDepthCaches, 0u);
}

// The probes of a body under a typed ocean input read the input at each step. A warm headless step reads it with no
// heap request.
TEST(OceanBuoyancySchedule, AWarmHeadlessStepUnderATypedOceanInputAsksNoHeap)
{
    constexpr uint32 kWarmFrames = 10u;
    ScopedPhysicsWorld physics;
    ECS::World world;
    world.SetHeadless(true);
    PhysicsECS::RegisterPhysicsWorldHooks(world);
    BuildDeterministicOceanScene(world);
    const ECS::EntityHandle input = world.CreateEntity();
    world.AddComponentImmediate(input, Components::OceanAnimatedWaveInput{});
    world.AddComponentImmediate(input, Components::WorldTransform{});

    OceanRenderFeature headlessFeature;
    headlessFeature.SetDeterministicCpuOnly(true);
    ECS::SystemScheduleBuilder builder;
    WindECS::AddWindSystemsToSchedule(builder);
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    AddOceanSystemsToSchedule(builder, nullptr, &headlessFeature);
    ECS::SystemManager systems;
    builder.BuildAndRegisterWithWaves(systems, ECS::ScheduleCompleteness::Partial);
    OceanBuoyancySystem buoyancy(nullptr, &headlessFeature);
    for (uint32 frame = 0u; frame < kWarmFrames; ++frame)
    {
        systems.Update(world, kStepSeconds);
        buoyancy.Update(world, kStepSeconds);
    }
    ASSERT_EQ(headlessFeature.GetInputStats().TypedInputs, 1u);

    std::uint64_t requests = 0u;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        buoyancy.Update(world, kStepSeconds);
        requests = scope.Count();
    }
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 0u);
}

// Drives a buoyant body through success, moved probes with a failed provider, and recovery.
// Phase 2 switches OceanRenderer to BakedFFTCPU (no asset -> ProviderUnavailable) while HasOcean stays true.
struct BuoyancyFallbackTrajectory
{
    Physics::Transform Phase1Pose{};
    Physics::Transform Phase2Pose{};
    Physics::Vector3 Phase2Velocity{};
    Physics::Transform Phase3Pose{};
    Physics::Vector3 Phase3Velocity{};
    OceanQueryStatus Phase2ProviderStatus = OceanQueryStatus::Success;
    bool Phase2CopiesAResult = true;
    OceanQueryStatus Phase3ProviderStatus = OceanQueryStatus::Success;
    bool Phase3CopiesAResult = false;
    float32 WaterStepBetweenRegions = 0.0f; // meters, region B less region A when the body moves
    bool Valid = false;
};

BuoyancyFallbackTrajectory RunBuoyancyFallbackScenario(uint32 stepsPerFrame, bool injectFailure)
{
    BuoyancyFallbackTrajectory out{};
    ScopedPhysicsWorld physics;
    ECS::World world;
    world.SetHeadless(true);
    PhysicsECS::RegisterPhysicsWorldHooks(world);

    const ECS::EntityHandle sea = world.CreateEntity();
    Components::OceanSurface surface{};
    surface.Flow = true;
    surface.SeaLevel = 0.0f;
    world.AddComponentImmediate(sea, surface);
    Components::OceanRenderer renderer{};
    renderer.CollisionProvider = 0u; // Auto
    world.AddComponentImmediate(sea, renderer);
    AddWind(world, 4.0f);

    // Region A around (0, 0): strong +X flow.
    const ECS::EntityHandle flowA = world.CreateEntity();
    Components::OceanFlowSource sourceA{};
    sourceA.ExtentX = 40.0f;
    sourceA.ExtentZ = 40.0f;
    sourceA.FlowX = 6.0f;
    sourceA.FlowZ = 0.0f;
    world.AddComponentImmediate(flowA, sourceA);
    world.AddComponentImmediate(flowA, Components::WorldTransform{});

    // Region B around (200, 0): opposite -X/+Z flow and distinct wave phase.
    const ECS::EntityHandle flowB = world.CreateEntity();
    Components::OceanFlowSource sourceB{};
    sourceB.ExtentX = 40.0f;
    sourceB.ExtentZ = 40.0f;
    sourceB.FlowX = -6.0f;
    sourceB.FlowZ = 4.0f;
    world.AddComponentImmediate(flowB, sourceB);
    Components::WorldTransform flowBTransform{};
    flowBTransform.Position = Mathematics::WorldPosition{200.0, 0.0, 0.0};
    world.AddComponentImmediate(flowB, flowBTransform);

    const Components::OceanBuoyancy buoyancy{};
    const float32 startY = RestHeight(buoyancy);
    const Components::Transform startPose = Components::Transform::FromTRS(
        Mathematics::WorldPosition{0.0, static_cast<double>(startY), 0.0},
        Mathematics::Quaternion::Identity(), Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    Components::WorldTransform startWorldPose{};
    startWorldPose.Position = startPose.Position;
    startWorldPose.Basis = startPose.Basis;

    const ECS::EntityHandle ship = world.CreateEntity();
    world.AddComponentImmediate(ship, startPose);
    world.AddComponentImmediate(ship, startWorldPose);
    Components::PhysicsBody shipBody{};
    shipBody.allowSleep = false;
    world.AddComponentImmediate(ship, shipBody);
    world.AddComponentImmediate(ship, Components::PhysicsCollider{});
    world.AddComponentImmediate(ship, Components::SphereColliderShape{});
    world.AddComponentImmediate(ship, buoyancy);
    world.GetSimulationClock().SetFixedDeltaSeconds(kStepSeconds);

    OceanRenderFeature headlessFeature;
    headlessFeature.SetDeterministicCpuOnly(true);
    ECS::SystemScheduleBuilder builder;
    WindECS::AddWindSystemsToSchedule(builder);
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    AddOceanSystemsToSchedule(builder, nullptr, &headlessFeature);
    ECS::SystemManager systems;
    builder.BuildAndRegisterWithWaves(systems, ECS::ScheduleCompleteness::Partial);

    const float32 frameDelta = static_cast<float32>(stepsPerFrame) * kStepSeconds;
    const uint32 framesPerPhase = 6u / stepsPerFrame; // 6 ticks per phase for both 1 and 3 steps/frame

    // Phase 1: healthy Auto provider at region A.
    for (uint32 f = 0u; f < framesPerPhase; ++f)
        systems.Update(world, frameDelta);

    const Components::PhysicsBody* bodyComp = world.GetComponent<Components::PhysicsBody>(ship);
    if (!bodyComp || !bodyComp->body.IsValid())
        return out;
    auto& pw = PhysicsECS::PhysicsWorldService::Get();
    out.Phase1Pose = pw.GetBodyTransform(bodyComp->body);

    auto& provider = static_cast<OceanFeatureCollisionProvider&>(headlessFeature.GetCollisionProvider());
    const OceanCollisionQueryHandle queryHandle = HandleOfOwner(provider, ship.Bits() + 1u);
    if (queryHandle == 0u)
        return out;
    OceanSurfaceSample probeSurface[4]{};
    OceanCurrentSample probeFlow[4]{};

    // Move probes to region B (submerged below local wave height, different wave phase, and opposite flow).
    const OceanSurfaceSample surfaceAtB = headlessFeature.SampleSurface({200.0, 0.0, 0.0});
    out.WaterStepBetweenRegions = surfaceAtB.Height - headlessFeature.SampleSurface({0.0, 0.0, 0.0}).Height;
    const Mathematics::WorldPosition movedPos{
        200.0,
        static_cast<double>(surfaceAtB.Valid ? surfaceAtB.Height : 0.0f) + static_cast<double>(startY) - 0.15,
        0.0};
    Physics::Transform movedPhysicsPose{};
    movedPhysicsPose.position = movedPos;
    movedPhysicsPose.rotation = Mathematics::Quaternion::Identity();
    pw.SetBodyTransform(bodyComp->body, movedPhysicsPose, Physics::ActivationMode::Activate);
    pw.SetLinearVelocity(bodyComp->body, Physics::Vector3(0.0f, 0.0f, 0.0f));
    pw.SetAngularVelocity(bodyComp->body, Physics::Vector3(0.0f, 0.0f, 0.0f));
    world.GetComponentForWrite<Components::Transform>(ship)->Position = movedPos;
    world.GetComponentForWrite<Components::WorldTransform>(ship)->Position = movedPos;

    // Phase 2 at region B: injectFailure keeps the Region-A query and fails via BakedFFTCPU;
    // the clean reference cancels the old query and uses None so it evaluates CPU fallback directly.
    if (injectFailure)
    {
        world.GetComponentForWrite<Components::OceanRenderer>(sea)->CollisionProvider = 2u;
    }
    else
    {
        provider.Cancel(queryHandle);
        world.GetComponentForWrite<Components::OceanRenderer>(sea)->CollisionProvider = 4u;
    }

    for (uint32 f = 0u; f < framesPerPhase; ++f)
        systems.Update(world, frameDelta);

    out.Phase2Pose = pw.GetBodyTransform(bodyComp->body);
    out.Phase2Velocity = pw.GetLinearVelocity(bodyComp->body);
    out.Phase2ProviderStatus = provider.GetStatus(queryHandle);
    out.Phase2CopiesAResult = provider.CopyResults(queryHandle, probeSurface, probeFlow, 4u);

    // Phase 3: recover provider back to Auto and verify continued parity.
    world.GetComponentForWrite<Components::OceanRenderer>(sea)->CollisionProvider = 0u;

    for (uint32 f = 0u; f < framesPerPhase; ++f)
        systems.Update(world, frameDelta);

    out.Phase3Pose = pw.GetBodyTransform(bodyComp->body);
    out.Phase3Velocity = pw.GetLinearVelocity(bodyComp->body);
    out.Phase3ProviderStatus = provider.GetStatus(queryHandle);
    out.Phase3CopiesAResult = provider.CopyResults(queryHandle, probeSurface, probeFlow, 4u);
    out.Valid = true;
    return out;
}

// A query that fails drops its last result, at the failure and after the next submit.
TEST(OceanBuoyancySchedule, AFailedCollisionQueryCopiesNoFormerResult)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetParams(OceanParamsGPU{});
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    provider.SetMode(OceanCollisionProviderMode::AnalyticGerstner);
    const Mathematics::WorldPosition point{};
    OceanCollisionQueryDesc query{};
    query.Owner = 42u;
    query.Points = &point;
    query.Count = 1u;
    query.Fields = OceanQueryField::All;
    const OceanCollisionQueryHandle handle = provider.Submit(query);
    provider.Update();
    OceanSurfaceSample surface{};
    OceanCurrentSample flow{};
    ASSERT_TRUE(provider.CopyResults(handle, &surface, &flow, 1u));

    // Baked FFT with no baked data fails.
    provider.SetMode(OceanCollisionProviderMode::BakedFFTCPU);
    const Mathematics::WorldPosition movedPoint{50.0, 0.0, 0.0};
    query.Points = &movedPoint;
    ASSERT_EQ(provider.Submit(query), handle);
    provider.Update();
    EXPECT_EQ(provider.GetStatus(handle), OceanQueryStatus::ProviderUnavailable);
    EXPECT_FALSE(provider.CopyResults(handle, &surface, &flow, 1u));
    ASSERT_EQ(provider.Submit(query), handle);
    EXPECT_FALSE(provider.CopyResults(handle, &surface, &flow, 1u));
}

// A body that moves while its query fails feels the water at its new place, and its path does not change when the
// query works again.
TEST(OceanBuoyancySchedule, ABodyFallsBackToTheCpuSampleOnAFailedQueryAndRecovers)
{
    constexpr float32 kSmallestWaterStep = 0.02f; // meters
    for (const uint32 stepsPerFrame : {1u, 3u})
    {
        SCOPED_TRACE(testing::Message() << stepsPerFrame << " step(s)/frame");
        const BuoyancyFallbackTrajectory reference =
            RunBuoyancyFallbackScenario(stepsPerFrame, /*injectFailure=*/false);
        const BuoyancyFallbackTrajectory withFailure =
            RunBuoyancyFallbackScenario(stepsPerFrame, /*injectFailure=*/true);

        ASSERT_TRUE(reference.Valid);
        ASSERT_TRUE(withFailure.Valid);
        EXPECT_GT(std::abs(withFailure.WaterStepBetweenRegions), kSmallestWaterStep) << "the sea is flat";

        EXPECT_EQ(withFailure.Phase2ProviderStatus, OceanQueryStatus::ProviderUnavailable);
        EXPECT_FALSE(withFailure.Phase2CopiesAResult) << "a result of region A after the failure";

        // Flow at region B is (-6, +4), opposite of region A's (+6, 0). Stale region-A samples would push +X.
        EXPECT_LT(withFailure.Phase2Velocity.x, -0.1f);
        EXPECT_GT(withFailure.Phase2Velocity.z, 0.05f);

        // Exact parity with healthy CPU-sampled reference during failure phase (no stale height/flow applied).
        EXPECT_DOUBLE_EQ(withFailure.Phase2Pose.position.X, reference.Phase2Pose.position.X);
        EXPECT_DOUBLE_EQ(withFailure.Phase2Pose.position.Y, reference.Phase2Pose.position.Y);
        EXPECT_DOUBLE_EQ(withFailure.Phase2Pose.position.Z, reference.Phase2Pose.position.Z);
        EXPECT_FLOAT_EQ(withFailure.Phase2Velocity.x, reference.Phase2Velocity.x);
        EXPECT_FLOAT_EQ(withFailure.Phase2Velocity.y, reference.Phase2Velocity.y);
        EXPECT_FLOAT_EQ(withFailure.Phase2Velocity.z, reference.Phase2Velocity.z);

        // Recovery back to Auto preserves exact parity.
        EXPECT_EQ(withFailure.Phase3ProviderStatus, OceanQueryStatus::Success);
        EXPECT_TRUE(withFailure.Phase3CopiesAResult);
        EXPECT_DOUBLE_EQ(withFailure.Phase3Pose.position.X, reference.Phase3Pose.position.X);
        EXPECT_DOUBLE_EQ(withFailure.Phase3Pose.position.Y, reference.Phase3Pose.position.Y);
        EXPECT_DOUBLE_EQ(withFailure.Phase3Pose.position.Z, reference.Phase3Pose.position.Z);
        EXPECT_FLOAT_EQ(withFailure.Phase3Velocity.x, reference.Phase3Velocity.x);
        EXPECT_FLOAT_EQ(withFailure.Phase3Velocity.y, reference.Phase3Velocity.y);
        EXPECT_FLOAT_EQ(withFailure.Phase3Velocity.z, reference.Phase3Velocity.z);
    }

    // Step-count independence across 1 vs 3 steps/frame during failure and recovery.
    const BuoyancyFallbackTrajectory oneStep =
        RunBuoyancyFallbackScenario(1u, /*injectFailure=*/true);
    const BuoyancyFallbackTrajectory threeStep =
        RunBuoyancyFallbackScenario(3u, /*injectFailure=*/true);
    EXPECT_DOUBLE_EQ(oneStep.Phase2Pose.position.X, threeStep.Phase2Pose.position.X);
    EXPECT_DOUBLE_EQ(oneStep.Phase2Pose.position.Y, threeStep.Phase2Pose.position.Y);
    EXPECT_DOUBLE_EQ(oneStep.Phase2Pose.position.Z, threeStep.Phase2Pose.position.Z);
    EXPECT_DOUBLE_EQ(oneStep.Phase3Pose.position.X, threeStep.Phase3Pose.position.X);
    EXPECT_DOUBLE_EQ(oneStep.Phase3Pose.position.Y, threeStep.Phase3Pose.position.Y);
    EXPECT_DOUBLE_EQ(oneStep.Phase3Pose.position.Z, threeStep.Phase3Pose.position.Z);
}

} // namespace
} // namespace GameEngine::Ocean
