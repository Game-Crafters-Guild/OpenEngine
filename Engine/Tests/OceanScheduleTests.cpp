#include "Ocean/OceanCollisionProvider.h"
#include "Ocean/OceanRenderFeature.h"
#include "Ocean/Systems/RegisterOceanSystems.h"
#include "SplineECS/Systems/RegisterSplineSystems.h"
#include "Components/Rendering/Ocean.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SystemScheduling.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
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

#include <cstddef>
#include <string_view>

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

// OceanExtraction samples spline data through pointers into SplineService
// storage, which SplineExtraction grows and rebuilds; systems inside one wave
// run in parallel, so the ordering has to be a declared edge. Built from the two
// modules' own schedule contributions only, so an undeclared edge puts both in
// wave 0 and fails here.
TEST(OceanSplineSchedule, SplineExtractionIsScheduledBeforeOceanExtraction)
{
    ECS::SystemScheduleBuilder builder;
    SplineECS::AddSplineSystemsToSchedule(builder);
    AddOceanSystemsToSchedule(builder, nullptr);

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

// A unit body with the default OceanBuoyancy, at rest at its float height on a calm sea, and the ocean
// and physics systems from their own schedule registrations. The physics world outlives the ECS world.
class FloatingBodyWorld
{
public:
    FloatingBodyWorld()
    {
        PhysicsECS::RegisterPhysicsWorldHooks(m_World);

        const ECS::EntityHandle sea = m_World.CreateEntity();
        m_World.AddComponentImmediate(sea, Components::OceanSurface{});
        Components::OceanWaveSpectrum calm{};
        calm.WindSpeed = 0.0f;
        m_World.AddComponentImmediate(sea, calm);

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
        PhysicsECS::AddPhysicsSystemsToSchedule(builder);
        AddOceanSystemsToSchedule(builder, &m_RenderServices);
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

private:
    ScopedPhysicsWorld m_Physics;
    ECS::World m_World;
    Engine::Renderer::RenderServices m_RenderServices;
    ECS::SystemManager m_Systems;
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

// Systems in one wave run in parallel, and buoyancy adds forces to the bodies that the step moves.
// So buoyancy has a wave before the step, and no Frame wave splits the two into separate runs of steps.
TEST(OceanBuoyancySchedule, BuoyancyRunsBeforeThePhysicsStepInTheSameRunOfSteps)
{
    ECS::SystemScheduleBuilder builder;
    PhysicsECS::AddPhysicsSystemsToSchedule(builder);
    AddOceanSystemsToSchedule(builder, nullptr);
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

} // namespace
} // namespace GameEngine::Ocean
