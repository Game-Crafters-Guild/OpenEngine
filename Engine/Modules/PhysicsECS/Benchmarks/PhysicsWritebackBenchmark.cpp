// Standalone headless Release micro-benchmark for the physics frame, parented writeback and kinematic stepping.
// Runs headless with no GPU device or arguments and emits one record line per scene.
#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECSModules/Rendering/Systems/TransformHierarchyLateSystem.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Physics/PhysicsShapes.h"
#include "Physics/PhysicsWorld.h"
#include "PhysicsECS/Components/BoxColliderShape.h"
#include "PhysicsECS/Components/KinematicBody.h"
#include "PhysicsECS/Components/MeshColliderShape.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/PhysicsEntityEventCallbacks.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "PhysicsECS/ProceduralMeshColliders.h"
#include "PhysicsECS/Systems/PhysicsInitSystem.h"
#include "PhysicsECS/Systems/PhysicsStepSystem.h"
#include "PhysicsECS/Systems/PhysicsWritebackSystem.h"
#include "Types/Types.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <numeric>
#include <utility>
#include <vector>

#include "BuildInfo/BuildCommit.h"

#ifndef GE_BUILD_CONFIG
#define GE_BUILD_CONFIG "Unknown"
#endif

namespace
{

using namespace GameEngine;
using SteadyClock = std::chrono::steady_clock;

constexpr float32 kFixedDeltaSeconds = 1.0f / 60.0f;
constexpr uint32 kWarmupFrames = 60u;
constexpr uint32 kWritebackMeasuredFrames = 300u;
constexpr uint32 kKinematicMoverMeasuredFrames = 200u;
constexpr uint32 kKinematicPruneMeasuredFrames = 300u;
constexpr uint32 kRestingDynamicBodyCount = 1000u;
constexpr uint32 kSimulationKinematicMoverCount = 100u;
constexpr uint32 kFrameKinematicMoverCount = 100u;
constexpr uint32 kRestingKinematicBodyCount = 1000u;
constexpr uint32 kMultiStepsPerFrame = 3u;
constexpr uint32 kMaxSettleSteps = 240u;
constexpr uint32 kMeshColliderCount = 1000u;
constexpr uint32 kMovingBodyCount = 1000u;
constexpr uint32 kPhysicsFrameMeasuredSteps = 300u;
constexpr float64 kFastFrameDeltaSeconds = 1.0 / 144.0;
constexpr float32 kMovingBodySpeed = 5.0f;
constexpr float64 kBodySpacingMeters = 4.0;

struct ScopedPhysicsService
{
    explicit ScopedPhysicsService(const Physics::PhysicsWorldSettings& settings)
    {
        if (PhysicsECS::PhysicsWorldService::IsInitialized())
            PhysicsECS::PhysicsWorldService::Shutdown();
        PhysicsECS::PhysicsEntityEventCallbacks::ClearAll();
        PhysicsECS::PhysicsWorldService::Initialize(settings, nullptr);
        PhysicsECS::PhysicsEntityEventCallbacks::NotifyWorldStateChanged();
    }

    ~ScopedPhysicsService()
    {
        PhysicsECS::PhysicsEntityEventCallbacks::ClearAll();
        if (PhysicsECS::PhysicsWorldService::IsInitialized())
            PhysicsECS::PhysicsWorldService::Shutdown();
    }

    ScopedPhysicsService(const ScopedPhysicsService&) = delete;
    ScopedPhysicsService& operator=(const ScopedPhysicsService&) = delete;
};

struct TimingSummary
{
    float64 MedianMs = 0.0;
    float64 MeanMs = 0.0;
    float64 Percentile95Ms = 0.0;
    float64 Percentile99Ms = 0.0;
    float64 MinMs = 0.0;
    float64 MaxMs = 0.0;
};

Physics::PhysicsWorldSettings MakeDeterministicSettings()
{
    Physics::PhysicsWorldSettings settings{};
    settings.gravity = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
    settings.numThreads = 1;
    settings.maxBodies = 4096u;
    settings.maxBodyPairs = 4096u;
    settings.maxContactConstraints = 4096u;
    settings.tempAllocatorBytes = 16u * 1024u * 1024u;
    return settings;
}

float64 QuantileSorted(const std::vector<float64>& sortedSamples, float64 fraction)
{
    if (sortedSamples.empty())
        return 0.0;
    const size_t lastIndex = sortedSamples.size() - 1u;
    const float64 position = fraction * static_cast<float64>(lastIndex);
    const size_t lowerIndex = static_cast<size_t>(std::floor(position));
    const size_t upperIndex = std::min(lastIndex, lowerIndex + 1u);
    const float64 blend = position - static_cast<float64>(lowerIndex);
    return sortedSamples[lowerIndex] + (sortedSamples[upperIndex] - sortedSamples[lowerIndex]) * blend;
}

TimingSummary SummarizeSamples(std::vector<float64> samplesMs)
{
    TimingSummary summary{};
    if (samplesMs.empty())
        return summary;
    std::sort(samplesMs.begin(), samplesMs.end());
    const float64 totalMs = std::accumulate(samplesMs.begin(), samplesMs.end(), 0.0);
    summary.MedianMs = QuantileSorted(samplesMs, 0.50);
    summary.MeanMs = totalMs / static_cast<float64>(samplesMs.size());
    summary.Percentile95Ms = QuantileSorted(samplesMs, 0.95);
    summary.Percentile99Ms = QuantileSorted(samplesMs, 0.99);
    summary.MinMs = samplesMs.front();
    summary.MaxMs = samplesMs.back();
    return summary;
}

float64 ElapsedMilliseconds(SteadyClock::time_point startTime, SteadyClock::time_point endTime)
{
    return std::chrono::duration<float64, std::milli>(endTime - startTime).count();
}

void PrintRecord(const char* sceneName,
                 uint32 bodyCount,
                 uint32 measuredFrames,
                 uint32 stepsPerFrame,
                 const TimingSummary& summary,
                 uint64 columnVersionDelta,
                 float64 checksum,
                 uint32 awakeBodies)
{
    std::printf("sha=%s config=%s scene=%s bodies=%u frames=%u steps_per_frame=%u warmup=%u "
                "median_ms=%.4f mean_ms=%.4f p95_ms=%.4f p99_ms=%.4f min_ms=%.4f max_ms=%.4f "
                "col_ver_delta=%llu checksum=%.3f awake=%u\n",
                BuildInfo::kBuildCommit,
                GE_BUILD_CONFIG,
                sceneName,
                bodyCount,
                measuredFrames,
                stepsPerFrame,
                kWarmupFrames,
                summary.MedianMs,
                summary.MeanMs,
                summary.Percentile95Ms,
                summary.Percentile99Ms,
                summary.MinMs,
                summary.MaxMs,
                static_cast<unsigned long long>(columnVersionDelta),
                checksum,
                awakeBodies);
}

uint32 CountAwakeBodies(Physics::PhysicsWorld& physics)
{
    std::vector<Physics::BodyPose> poses;
    return physics.GetMovingBodyPoses(poses, Physics::MovedBodyRecord::Keep);
}

// Steps the physics world until each body sleeps, at most kMaxSettleSteps steps. A body starts awake, and only a
// step puts it to sleep.
void SettleBodies(Physics::PhysicsWorld& physics)
{
    for (uint32 step = 0u; step < kMaxSettleSteps && CountAwakeBodies(physics) != 0u; ++step)
        physics.Step(kFixedDeltaSeconds);
}

// False, with a message, when a scene that measures the cost at rest has an awake body.
bool IsAtRest(const char* sceneName, uint32 awakeBodies)
{
    if (awakeBodies == 0u)
        return true;
    std::fprintf(stderr, "PhysicsWritebackBenchmark: scene %s has %u awake bodies at rest\n", sceneName, awakeBodies);
    return false;
}

Physics::ShapeHandle CreateUnitBoxShape(Physics::PhysicsWorld& physics)
{
    Physics::BoxShapeDef boxShape{};
    boxShape.halfExtents = Mathematics::Vector3(0.5f, 0.5f, 0.5f);
    return physics.CreateShape(boxShape);
}

ECS::EntityHandle CreateParentNode(ECS::World& world,
                                   const Mathematics::WorldPosition& localPosition,
                                   const Mathematics::WorldPosition& worldPosition,
                                   ECS::EntityHandle parentEntity)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    const Components::Transform localTransform = Components::Transform::FromTRS(
        localPosition, Mathematics::Quaternion::Identity(), Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    Components::WorldTransform worldTransform{};
    worldTransform.Position = worldPosition;
    worldTransform.Basis = localTransform.Basis;
    worldTransform.Version = 1u;
    world.AddComponentImmediate(entity, localTransform);
    world.AddComponentImmediate(entity, worldTransform);
    if (parentEntity.IsValid())
        world.AddComponentImmediate(entity, Components::Parent{parentEntity});
    return entity;
}

ECS::EntityHandle CreateKinematicEntity(ECS::World& world,
                                        Physics::PhysicsWorld& physics,
                                        Physics::ShapeHandle shape,
                                        const Mathematics::WorldPosition& position,
                                        Physics::BodyHandle& outHandle)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    const Components::Transform localTransform = Components::Transform::FromTRS(
        position, Mathematics::Quaternion::Identity(), Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    Components::WorldTransform worldTransform{};
    worldTransform.Position = position;
    worldTransform.Basis = localTransform.Basis;
    worldTransform.Version = 1u;

    Physics::BodySettings bodySettings{};
    bodySettings.motionType = Physics::MotionType::Kinematic;
    bodySettings.shape = shape;
    bodySettings.position = position;
    bodySettings.layer = Physics::Layers::Kinematic;
    bodySettings.userData = entity.Bits();

    Components::PhysicsBody physicsBody{};
    physicsBody.motionType = Physics::MotionType::Kinematic;
    physicsBody.body = physics.CreateBody(bodySettings);
    physicsBody.shape = shape;
    physicsBody.initialized = true;
    outHandle = physicsBody.body;

    world.AddComponentImmediate(entity, localTransform);
    world.AddComponentImmediate(entity, worldTransform);
    world.AddComponentImmediate(entity, physicsBody);
    world.AddComponentImmediate(entity, Components::KinematicBody{});
    return entity;
}

// Creates a dynamic box body at `worldPosition`, under `parentEntity` when it is valid.
ECS::EntityHandle CreateDynamicEntity(ECS::World& world,
                                      Physics::PhysicsWorld& physics,
                                      Physics::ShapeHandle shape,
                                      const Mathematics::WorldPosition& localPosition,
                                      const Mathematics::WorldPosition& worldPosition,
                                      ECS::EntityHandle parentEntity,
                                      const Physics::Vector3& linearVelocity = Physics::Vector3(0.0f, 0.0f, 0.0f))
{
    const ECS::EntityHandle entity = CreateParentNode(world, localPosition, worldPosition, parentEntity);
    Physics::BodySettings bodySettings{};
    bodySettings.motionType = Physics::MotionType::Dynamic;
    bodySettings.shape = shape;
    bodySettings.position = worldPosition;
    bodySettings.layer = Physics::Layers::Dynamic;
    bodySettings.linearVelocity = linearVelocity;
    bodySettings.userData = entity.Bits();

    Components::PhysicsBody physicsBody{};
    physicsBody.motionType = Physics::MotionType::Dynamic;
    physicsBody.body = physics.CreateBody(bodySettings);
    physicsBody.shape = shape;
    physicsBody.initialized = true;
    if (!physicsBody.body.IsValid())
        return ECS::EntityHandle{};
    world.AddComponentImmediate(entity, physicsBody);
    return entity;
}

// U1: 1,000 sleeping dynamic bodies with no parent, 300 frames.
bool RunSceneU1()
{
    ScopedPhysicsService service(MakeDeterministicSettings());
    Physics::PhysicsWorld& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle boxShape = CreateUnitBoxShape(physics);
    if (!boxShape.IsValid())
        return false;

    ECS::World world;
    std::vector<ECS::EntityHandle> bodies;
    bodies.reserve(kRestingDynamicBodyCount);
    for (uint32 index = 0u; index < kRestingDynamicBodyCount; ++index)
    {
        const Mathematics::WorldPosition worldPosition(static_cast<float64>(index) * kBodySpacingMeters, 3.5, 0.0);
        const ECS::EntityHandle entity =
            CreateDynamicEntity(world, physics, boxShape, worldPosition, worldPosition, ECS::EntityHandle{});
        if (!entity.IsValid())
            return false;
        bodies.push_back(entity);
    }
    SettleBodies(physics);

    PhysicsECS::PhysicsWritebackSystem writebackSystem;
    for (uint32 frame = 0u; frame < kWarmupFrames; ++frame)
    {
        world.NextGlobalSystemVersion();
        writebackSystem.Update(world, kFixedDeltaSeconds);
    }
    const uint32 awakeBodies = CountAwakeBodies(physics);
    if (!IsAtRest("U1", awakeBodies))
        return false;

    const ECS::EntityHandle probeEntity = bodies.front();
    const ECS::ComponentTypeId transformTypeId = ECS::GetComponentTypeId<Components::Transform>();
    const ECS::ComponentTypeId worldTransformTypeId = ECS::GetComponentTypeId<Components::WorldTransform>();
    const uint64 transformVersionBefore = world.GetEntityColumnVersion(probeEntity, transformTypeId);
    const uint64 worldVersionBefore = world.GetEntityColumnVersion(probeEntity, worldTransformTypeId);

    std::vector<float64> samplesMs;
    samplesMs.reserve(kWritebackMeasuredFrames);
    for (uint32 frame = 0u; frame < kWritebackMeasuredFrames; ++frame)
    {
        world.NextGlobalSystemVersion();
        const SteadyClock::time_point startTime = SteadyClock::now();
        writebackSystem.Update(world, kFixedDeltaSeconds);
        const SteadyClock::time_point endTime = SteadyClock::now();
        samplesMs.push_back(ElapsedMilliseconds(startTime, endTime));
    }

    const uint64 transformVersionAfter = world.GetEntityColumnVersion(probeEntity, transformTypeId);
    const uint64 worldVersionAfter = world.GetEntityColumnVersion(probeEntity, worldTransformTypeId);
    const uint64 columnVersionDelta =
        (transformVersionAfter - transformVersionBefore) + (worldVersionAfter - worldVersionBefore);

    float64 checksum = 0.0;
    for (const ECS::EntityHandle entity : bodies)
    {
        const Components::Transform* local = world.GetComponent<Components::Transform>(entity);
        if (local != nullptr)
            checksum += local->Position.X + local->Position.Y;
    }

    PrintRecord("U1",
                kRestingDynamicBodyCount,
                kWritebackMeasuredFrames,
                1u,
                SummarizeSamples(std::move(samplesMs)),
                columnVersionDelta,
                checksum,
                awakeBodies);
    return true;
}

// The ordinary entity that a parented scene moves on each frame.
enum class SceneMover : uint8
{
    None,
    Unrelated,
    TopOfOneChain,
};

bool AdvanceMover(ECS::World& world, ECS::EntityHandle mover)
{
    if (!mover.IsValid())
        return true;
    Components::Transform* moverLocal = world.GetComponentForWrite<Components::Transform>(mover);
    Components::WorldTransform* moverWorld = world.GetComponentForWrite<Components::WorldTransform>(mover);
    if (moverLocal == nullptr || moverWorld == nullptr)
        return false;
    moverLocal->Position.X += 0.01;
    moverWorld->Position.X = moverLocal->Position.X;
    ++moverWorld->Version;
    return true;
}

void ChurnUnrelatedEntity(ECS::World& world)
{
    const ECS::EntityHandle transient = world.CreateEntity();
    world.AddComponentImmediate(transient, Components::Transform{});
    world.AddComponentImmediate(transient, Components::WorldTransform{});
    world.DestroyEntityImmediate(transient);
}

// W1 / W1m / W1p / W1s: 1,000 sleeping dynamic bodies under distinct two-level non-physics parent chains, 300 frames,
// optionally alongside one moving entity or one unrelated entity created and destroyed each frame.
bool RunParentedWritebackScene(const char* sceneName,
                               SceneMover sceneMover,
                               bool withUnrelatedStructuralChurn)
{
    ScopedPhysicsService service(MakeDeterministicSettings());
    Physics::PhysicsWorld& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle boxShape = CreateUnitBoxShape(physics);
    if (!boxShape.IsValid())
        return false;

    ECS::World world;
    ECS::EntityHandle mover{};
    if (sceneMover == SceneMover::Unrelated)
    {
        mover = CreateParentNode(
            world,
            Mathematics::WorldPosition(0.0, 10.0, 0.0),
            Mathematics::WorldPosition(0.0, 10.0, 0.0),
            ECS::EntityHandle{});
    }

    std::vector<ECS::EntityHandle> children;
    children.reserve(kRestingDynamicBodyCount);
    for (uint32 index = 0u; index < kRestingDynamicBodyCount; ++index)
    {
        const float64 offsetX = static_cast<float64>(index) * kBodySpacingMeters;
        const ECS::EntityHandle grandparent = CreateParentNode(
            world,
            Mathematics::WorldPosition(offsetX, 0.0, 0.0),
            Mathematics::WorldPosition(offsetX, 0.0, 0.0),
            ECS::EntityHandle{});
        const ECS::EntityHandle parent = CreateParentNode(
            world,
            Mathematics::WorldPosition(0.0, 2.0, 0.0),
            Mathematics::WorldPosition(offsetX, 2.0, 0.0),
            grandparent);
        if (sceneMover == SceneMover::TopOfOneChain && index == 0u)
            mover = grandparent;

        const ECS::EntityHandle child = CreateDynamicEntity(world,
                                                            physics,
                                                            boxShape,
                                                            Mathematics::WorldPosition(0.0, 1.5, 0.0),
                                                            Mathematics::WorldPosition(offsetX, 3.5, 0.0),
                                                            parent);
        if (!child.IsValid())
            return false;
        children.push_back(child);
    }
    SettleBodies(physics);

    PhysicsECS::PhysicsWritebackSystem writebackSystem;
    for (uint32 frame = 0u; frame < kWarmupFrames; ++frame)
    {
        world.NextGlobalSystemVersion();
        if (!AdvanceMover(world, mover))
            return false;
        if (withUnrelatedStructuralChurn)
            ChurnUnrelatedEntity(world);
        writebackSystem.Update(world, kFixedDeltaSeconds);
    }
    const uint32 awakeBodies = CountAwakeBodies(physics);
    if (!IsAtRest(sceneName, awakeBodies))
        return false;

    const ECS::EntityHandle probeEntity = children.front();
    const ECS::ComponentTypeId transformTypeId = ECS::GetComponentTypeId<Components::Transform>();
    const ECS::ComponentTypeId worldTransformTypeId = ECS::GetComponentTypeId<Components::WorldTransform>();
    const uint64 transformVersionBefore = world.GetEntityColumnVersion(probeEntity, transformTypeId);
    const uint64 worldVersionBefore = world.GetEntityColumnVersion(probeEntity, worldTransformTypeId);

    std::vector<float64> samplesMs;
    samplesMs.reserve(kWritebackMeasuredFrames);
    for (uint32 frame = 0u; frame < kWritebackMeasuredFrames; ++frame)
    {
        world.NextGlobalSystemVersion();
        if (!AdvanceMover(world, mover))
            return false;
        if (withUnrelatedStructuralChurn)
            ChurnUnrelatedEntity(world);
        const SteadyClock::time_point startTime = SteadyClock::now();
        writebackSystem.Update(world, kFixedDeltaSeconds);
        const SteadyClock::time_point endTime = SteadyClock::now();
        samplesMs.push_back(ElapsedMilliseconds(startTime, endTime));
    }

    const uint64 transformVersionAfter = world.GetEntityColumnVersion(probeEntity, transformTypeId);
    const uint64 worldVersionAfter = world.GetEntityColumnVersion(probeEntity, worldTransformTypeId);
    const uint64 columnVersionDelta =
        (transformVersionAfter - transformVersionBefore) + (worldVersionAfter - worldVersionBefore);

    float64 checksum = 0.0;
    for (const ECS::EntityHandle child : children)
    {
        const Components::Transform* local = world.GetComponent<Components::Transform>(child);
        if (local != nullptr)
            checksum += local->Position.X + local->Position.Y;
    }

    PrintRecord(sceneName,
                kRestingDynamicBodyCount,
                kWritebackMeasuredFrames,
                1u,
                SummarizeSamples(std::move(samplesMs)),
                columnVersionDelta,
                checksum,
                awakeBodies);
    return true;
}

bool RunSceneW1()
{
    return RunParentedWritebackScene("W1", SceneMover::None, /*withUnrelatedStructuralChurn=*/false);
}

bool RunSceneW1m()
{
    return RunParentedWritebackScene("W1m", SceneMover::Unrelated, /*withUnrelatedStructuralChurn=*/false);
}

// One parent chain moves and the 999 others rest.
bool RunSceneW1p()
{
    return RunParentedWritebackScene("W1p", SceneMover::TopOfOneChain, /*withUnrelatedStructuralChurn=*/false);
}

bool RunSceneW1s()
{
    return RunParentedWritebackScene("W1s", SceneMover::None, /*withUnrelatedStructuralChurn=*/true);
}

// K1: 200 kinematic movers (100 simulation-cadence Transform, 100 frame-cadence WorldTransform) on 3-step frames.
// Only the three PhysicsStepSystem::Update calls per frame are timed (pose writes happen outside the timer).
bool RunSceneK1()
{
    ScopedPhysicsService service(MakeDeterministicSettings());
    Physics::PhysicsWorld& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle boxShape = CreateUnitBoxShape(physics);
    if (!boxShape.IsValid())
        return false;

    ECS::World world;
    std::vector<ECS::EntityHandle> simulationMovers;
    std::vector<ECS::EntityHandle> frameMovers;
    std::vector<Physics::BodyHandle> bodyHandles;
    simulationMovers.reserve(kSimulationKinematicMoverCount);
    frameMovers.reserve(kFrameKinematicMoverCount);
    bodyHandles.reserve(kSimulationKinematicMoverCount + kFrameKinematicMoverCount);

    for (uint32 index = 0u; index < kSimulationKinematicMoverCount; ++index)
    {
        Physics::BodyHandle handle{};
        const Mathematics::WorldPosition startPosition(0.0, static_cast<float64>(index) * kBodySpacingMeters, 0.0);
        simulationMovers.push_back(CreateKinematicEntity(world, physics, boxShape, startPosition, handle));
        if (!handle.IsValid())
            return false;
        bodyHandles.push_back(handle);
    }
    for (uint32 index = 0u; index < kFrameKinematicMoverCount; ++index)
    {
        Physics::BodyHandle handle{};
        const Mathematics::WorldPosition startPosition(
            0.0, static_cast<float64>(kSimulationKinematicMoverCount + index) * kBodySpacingMeters, 10.0);
        frameMovers.push_back(CreateKinematicEntity(world, physics, boxShape, startPosition, handle));
        if (!handle.IsValid())
            return false;
        bodyHandles.push_back(handle);
    }

    PhysicsECS::PhysicsStepSystem stepSystem;
    const float64 fixedDeltaDouble = world.GetSimulationClock().GetFixedDeltaSeconds();
    const float32 fixedDeltaSeconds = static_cast<float32>(fixedDeltaDouble);
    const uint32 totalFrames = kWarmupFrames + kKinematicMoverMeasuredFrames;
    const ECS::EntityHandle probeEntity = simulationMovers.front();
    const ECS::ComponentTypeId worldTransformTypeId = ECS::GetComponentTypeId<Components::WorldTransform>();
    uint64 columnVersionDelta = 0u;
    std::vector<float64> samplesMs;
    samplesMs.reserve(kKinematicMoverMeasuredFrames);

    for (uint32 frame = 0u; frame < totalFrames; ++frame)
    {
        world.GetSimulationClock().Advance(static_cast<float64>(kMultiStepsPerFrame) * fixedDeltaDouble);
        float64 frameStepMs = 0.0;
        for (uint32 step = 0u; step < kMultiStepsPerFrame; ++step)
        {
            world.NextGlobalSystemVersion();
            if (!world.GetSimulationClock().BeginStep())
                return false;

            const float64 targetX =
                static_cast<float64>(frame * kMultiStepsPerFrame + step + 1u) * 0.05;
            if (step == 0u)
            {
                for (const ECS::EntityHandle entity : frameMovers)
                {
                    Components::WorldTransform* worldTransform =
                        world.GetComponentForWrite<Components::WorldTransform>(entity);
                    if (worldTransform == nullptr)
                        return false;
                    worldTransform->Position.X = targetX;
                    ++worldTransform->Version;
                }
            }
            for (const ECS::EntityHandle entity : simulationMovers)
            {
                Components::Transform* localTransform = world.GetComponentForWrite<Components::Transform>(entity);
                if (localTransform == nullptr)
                    return false;
                localTransform->Position.X = targetX;
            }

            const uint64 worldVersionBeforeStep =
                (frame >= kWarmupFrames) ? world.GetEntityColumnVersion(probeEntity, worldTransformTypeId) : 0u;
            const SteadyClock::time_point startTime = SteadyClock::now();
            stepSystem.Update(world, fixedDeltaSeconds);
            const SteadyClock::time_point endTime = SteadyClock::now();
            if (frame >= kWarmupFrames)
            {
                const uint64 worldVersionAfterStep = world.GetEntityColumnVersion(probeEntity, worldTransformTypeId);
                columnVersionDelta += (worldVersionAfterStep - worldVersionBeforeStep);
            }
            frameStepMs += ElapsedMilliseconds(startTime, endTime);
        }
        if (frame >= kWarmupFrames)
            samplesMs.push_back(frameStepMs);
    }

    float64 checksum = 0.0;
    for (const Physics::BodyHandle handle : bodyHandles)
        checksum += physics.GetBodyTransform(handle).position.X;

    PrintRecord("K1",
                kSimulationKinematicMoverCount + kFrameKinematicMoverCount,
                kKinematicMoverMeasuredFrames,
                kMultiStepsPerFrame,
                SummarizeSamples(std::move(samplesMs)),
                columnVersionDelta,
                checksum,
                CountAwakeBodies(physics));
    return true;
}

// K2: 1,000 sleeping kinematic bodies after seeding local-transform tracking so the per-step prune loop scans all 1,000.
bool RunSceneK2()
{
    ScopedPhysicsService service(MakeDeterministicSettings());
    Physics::PhysicsWorld& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle boxShape = CreateUnitBoxShape(physics);
    if (!boxShape.IsValid())
        return false;

    ECS::World world;
    std::vector<ECS::EntityHandle> bodies;
    std::vector<Physics::BodyHandle> bodyHandles;
    bodies.reserve(kRestingKinematicBodyCount);
    bodyHandles.reserve(kRestingKinematicBodyCount);
    for (uint32 index = 0u; index < kRestingKinematicBodyCount; ++index)
    {
        Physics::BodyHandle handle{};
        const Mathematics::WorldPosition startPosition(static_cast<float64>(index) * kBodySpacingMeters, 0.0, 0.0);
        bodies.push_back(CreateKinematicEntity(world, physics, boxShape, startPosition, handle));
        if (!handle.IsValid())
            return false;
        bodyHandles.push_back(handle);
    }

    PhysicsECS::PhysicsStepSystem stepSystem;
    const float64 fixedDeltaDouble = world.GetSimulationClock().GetFixedDeltaSeconds();
    const float32 fixedDeltaSeconds = static_cast<float32>(fixedDeltaDouble);

    // Seed both Transform and WorldTransform once so every kinematic body enters steady tracking
    // from a consistent physics sleep state.
    world.NextGlobalSystemVersion();
    world.GetSimulationClock().Advance(fixedDeltaDouble);
    if (!world.GetSimulationClock().BeginStep())
        return false;
    for (const ECS::EntityHandle entity : bodies)
    {
        Components::Transform* localTransform = world.GetComponentForWrite<Components::Transform>(entity);
        Components::WorldTransform* worldTransform = world.GetComponentForWrite<Components::WorldTransform>(entity);
        if (localTransform == nullptr || worldTransform == nullptr)
            return false;
        localTransform->Position.X += 0.1;
        worldTransform->Position.X += 0.1;
        ++worldTransform->Version;
    }
    stepSystem.Update(world, fixedDeltaSeconds);

    const ECS::EntityHandle probeEntity = bodies.front();
    const ECS::ComponentTypeId transformTypeId = ECS::GetComponentTypeId<Components::Transform>();
    const ECS::ComponentTypeId worldTransformTypeId = ECS::GetComponentTypeId<Components::WorldTransform>();
    uint64 transformVersionBefore = 0u;
    uint64 worldVersionBefore = 0u;
    uint32 awakeBodies = 0u;

    const uint32 totalFrames = kWarmupFrames + kKinematicPruneMeasuredFrames;
    std::vector<float64> samplesMs;
    samplesMs.reserve(kKinematicPruneMeasuredFrames);
    for (uint32 frame = 0u; frame < totalFrames; ++frame)
    {
        if (frame == kWarmupFrames)
        {
            awakeBodies = CountAwakeBodies(physics);
            if (!IsAtRest("K2", awakeBodies))
                return false;
            transformVersionBefore = world.GetEntityColumnVersion(probeEntity, transformTypeId);
            worldVersionBefore = world.GetEntityColumnVersion(probeEntity, worldTransformTypeId);
        }
        world.NextGlobalSystemVersion();
        world.GetSimulationClock().Advance(fixedDeltaDouble);
        if (!world.GetSimulationClock().BeginStep())
            return false;

        const SteadyClock::time_point startTime = SteadyClock::now();
        stepSystem.Update(world, fixedDeltaSeconds);
        const SteadyClock::time_point endTime = SteadyClock::now();
        if (frame >= kWarmupFrames)
            samplesMs.push_back(ElapsedMilliseconds(startTime, endTime));
    }

    const uint64 transformVersionAfter = world.GetEntityColumnVersion(probeEntity, transformTypeId);
    const uint64 worldVersionAfter = world.GetEntityColumnVersion(probeEntity, worldTransformTypeId);
    const uint64 columnVersionDelta =
        (transformVersionAfter - transformVersionBefore) + (worldVersionAfter - worldVersionBefore);

    float64 checksum = 0.0;
    for (const Physics::BodyHandle handle : bodyHandles)
        checksum += physics.GetBodyTransform(handle).position.X;

    PrintRecord("K2",
                kRestingKinematicBodyCount,
                kKinematicPruneMeasuredFrames,
                1u,
                SummarizeSamples(std::move(samplesMs)),
                columnVersionDelta,
                checksum,
                awakeBodies);
    return true;
}

// K3 / K3p: 1,000 kinematic bodies, each under its own ordinary parent, one step per frame. All rest in K3; in K3p one
// parent moves before each step. Only PhysicsStepSystem::Update is timed.
bool RunParentedKinematicScene(const char* sceneName, bool withMovingParent)
{
    ScopedPhysicsService service(MakeDeterministicSettings());
    Physics::PhysicsWorld& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle boxShape = CreateUnitBoxShape(physics);
    if (!boxShape.IsValid())
        return false;

    ECS::World world;
    ECS::EntityHandle movingParent{};
    std::vector<Physics::BodyHandle> bodyHandles;
    bodyHandles.reserve(kRestingKinematicBodyCount);
    for (uint32 index = 0u; index < kRestingKinematicBodyCount; ++index)
    {
        // The parent is at the origin, so the local pose of the body is its world pose.
        const ECS::EntityHandle parent = CreateParentNode(world, {}, {}, {});
        Physics::BodyHandle handle{};
        const Mathematics::WorldPosition position(static_cast<float64>(index) * kBodySpacingMeters, 0.0, 0.0);
        const ECS::EntityHandle body = CreateKinematicEntity(world, physics, boxShape, position, handle);
        if (!handle.IsValid())
            return false;
        world.AddComponentImmediate(body, Components::Parent{parent});
        bodyHandles.push_back(handle);
        if (withMovingParent && !movingParent.IsValid())
            movingParent = parent;
    }
    SettleBodies(physics);

    PhysicsECS::PhysicsStepSystem stepSystem;
    const float64 fixedDeltaDouble = world.GetSimulationClock().GetFixedDeltaSeconds();
    const float32 fixedDeltaSeconds = static_cast<float32>(fixedDeltaDouble);
    std::vector<float64> samplesMs;
    samplesMs.reserve(kKinematicPruneMeasuredFrames);
    for (uint32 frame = 0u; frame < kWarmupFrames + kKinematicPruneMeasuredFrames; ++frame)
    {
        world.NextGlobalSystemVersion();
        world.GetSimulationClock().Advance(fixedDeltaDouble);
        if (!world.GetSimulationClock().BeginStep())
            return false;
        if (movingParent.IsValid())
            world.GetComponentForWrite<Components::Transform>(movingParent)->Position.Y += 0.01;

        const SteadyClock::time_point startTime = SteadyClock::now();
        stepSystem.Update(world, fixedDeltaSeconds);
        const SteadyClock::time_point endTime = SteadyClock::now();
        if (frame >= kWarmupFrames)
            samplesMs.push_back(ElapsedMilliseconds(startTime, endTime));
    }

    const uint32 awakeBodies = CountAwakeBodies(physics);
    if (!withMovingParent && !IsAtRest(sceneName, awakeBodies))
        return false;
    float64 checksum = 0.0;
    for (const Physics::BodyHandle handle : bodyHandles)
        checksum += physics.GetBodyTransform(handle).position.X + physics.GetBodyTransform(handle).position.Y;
    PrintRecord(sceneName, kRestingKinematicBodyCount, kKinematicPruneMeasuredFrames, 1u,
                SummarizeSamples(std::move(samplesMs)), /*columnVersionDelta=*/0u, checksum, awakeBodies);
    return true;
}

bool RunSceneK3()
{
    return RunParentedKinematicScene("K3", /*withMovingParent=*/false);
}

bool RunSceneK3p()
{
    return RunParentedKinematicScene("K3p", /*withMovingParent=*/true);
}

// Keeps one triangle registered for the mesh colliders of a scene. Declare it before the world that uses it.
struct ScopedTriangleMesh
{
    ScopedTriangleMesh()
    {
        Physics::MeshShapeDef mesh{};
        mesh.vertices = {{-1.0f, 0.0f, -1.0f}, {1.0f, 0.0f, -1.0f}, {0.0f, 0.0f, 1.0f}};
        mesh.indices = {0u, 2u, 1u};
        Handle = PhysicsECS::ProceduralMeshColliders::Register(std::move(mesh));
    }
    ~ScopedTriangleMesh() { PhysicsECS::ProceduralMeshColliders::Release(Handle); }
    ScopedTriangleMesh(const ScopedTriangleMesh&) = delete;
    ScopedTriangleMesh& operator=(const ScopedTriangleMesh&) = delete;

    GenerationalVector::Handle Handle;
};

// Runs the physics systems for one frame at 144 frames per second. Returns true when the frame stepped.
bool RunFastPhysicsFrame(ECS::World& world,
                         PhysicsECS::PhysicsInitSystem& initSystem,
                         PhysicsECS::PhysicsStepSystem& stepSystem,
                         PhysicsECS::PhysicsWritebackSystem& writebackSystem)
{
    const float32 frameDelta = static_cast<float32>(kFastFrameDeltaSeconds);
    world.SwapLifecycleEvents();
    world.NextGlobalSystemVersion();
    initSystem.Update(world, frameDelta);
    world.GetSimulationClock().Advance(kFastFrameDeltaSeconds);
    bool stepped = false;
    while (world.GetSimulationClock().BeginStep())
    {
        world.NextGlobalSystemVersion();
        stepSystem.Update(world, kFixedDeltaSeconds);
        stepped = true;
    }
    world.NextGlobalSystemVersion();
    writebackSystem.Update(world, frameDelta);
    return stepped;
}

// F144: the physics systems of a whole frame, with 1,000 dynamic bodies and 1,000 static mesh colliders at rest, at
// 144 frames per second and a 60 Hz step. A sample is a frame that steps; the frames between two steps are not timed.
bool RunSceneF144()
{
    ScopedPhysicsService service(MakeDeterministicSettings());
    Physics::PhysicsWorld& physics = PhysicsECS::PhysicsWorldService::Get();
    const ScopedTriangleMesh triangle;

    ECS::World world;
    std::vector<ECS::EntityHandle> bodies;
    bodies.reserve(kRestingDynamicBodyCount + kMeshColliderCount);
    for (uint32 index = 0u; index < kRestingDynamicBodyCount + kMeshColliderCount; ++index)
    {
        const bool isMeshCollider = index >= kRestingDynamicBodyCount;
        const float64 offsetX = static_cast<float64>(index % kRestingDynamicBodyCount) * kBodySpacingMeters;
        const Mathematics::WorldPosition position(offsetX, isMeshCollider ? 0.0 : 3.5, 0.0);
        const ECS::EntityHandle entity = CreateParentNode(world, position, position, ECS::EntityHandle{});
        Components::PhysicsBody physicsBody{};
        physicsBody.motionType = isMeshCollider ? Physics::MotionType::Static : Physics::MotionType::Dynamic;
        world.AddComponentImmediate(entity, physicsBody);
        if (isMeshCollider)
            world.AddComponentImmediate(entity, Components::MeshColliderShape{triangle.Handle, {}});
        else
            world.AddComponentImmediate(entity, Components::BoxColliderShape{});
        bodies.push_back(entity);
    }

    PhysicsECS::PhysicsInitSystem initSystem;
    PhysicsECS::PhysicsStepSystem stepSystem;
    PhysicsECS::PhysicsWritebackSystem writebackSystem;

    RunFastPhysicsFrame(world, initSystem, stepSystem, writebackSystem);
    for (const ECS::EntityHandle entity : bodies)
    {
        if (!world.GetComponent<Components::PhysicsBody>(entity)->initialized)
            return false;
    }
    SettleBodies(physics);
    for (uint32 frame = 0u; frame < kWarmupFrames; ++frame)
        RunFastPhysicsFrame(world, initSystem, stepSystem, writebackSystem);
    const uint32 awakeBodies = CountAwakeBodies(physics);
    if (!IsAtRest("F144", awakeBodies))
        return false;

    const ECS::EntityHandle probeEntity = bodies.front();
    const ECS::ComponentTypeId bodyTypeId = ECS::GetComponentTypeId<Components::PhysicsBody>();
    const uint64 bodyVersionBefore = world.GetEntityColumnVersion(probeEntity, bodyTypeId);

    std::vector<float64> samplesMs;
    samplesMs.reserve(kPhysicsFrameMeasuredSteps);
    while (samplesMs.size() < kPhysicsFrameMeasuredSteps)
    {
        const SteadyClock::time_point startTime = SteadyClock::now();
        const bool stepped = RunFastPhysicsFrame(world, initSystem, stepSystem, writebackSystem);
        const SteadyClock::time_point endTime = SteadyClock::now();
        if (stepped)
            samplesMs.push_back(ElapsedMilliseconds(startTime, endTime));
    }
    const uint64 columnVersionDelta = world.GetEntityColumnVersion(probeEntity, bodyTypeId) - bodyVersionBefore;

    float64 checksum = 0.0;
    for (const ECS::EntityHandle entity : bodies)
        checksum += world.GetComponent<Components::WorldTransform>(entity)->Position.X;

    PrintRecord("F144",
                kRestingDynamicBodyCount + kMeshColliderCount,
                kPhysicsFrameMeasuredSteps,
                1u,
                SummarizeSamples(std::move(samplesMs)),
                columnVersionDelta,
                checksum,
                awakeBodies);
    return true;
}

// L1: the late hierarchy pass alone, with 1,000 moving bodies that have one ordinary child each.
bool RunSceneL1()
{
    ScopedPhysicsService service(MakeDeterministicSettings());
    Physics::PhysicsWorld& physics = PhysicsECS::PhysicsWorldService::Get();
    const Physics::ShapeHandle boxShape = CreateUnitBoxShape(physics);
    if (!boxShape.IsValid())
        return false;

    ECS::World world;
    std::vector<ECS::EntityHandle> children;
    children.reserve(kMovingBodyCount);
    for (uint32 index = 0u; index < kMovingBodyCount; ++index)
    {
        const Mathematics::WorldPosition position(static_cast<float64>(index) * kBodySpacingMeters, 0.0, 0.0);
        const ECS::EntityHandle body = CreateDynamicEntity(world,
                                                           physics,
                                                           boxShape,
                                                           position,
                                                           position,
                                                           ECS::EntityHandle{},
                                                           Physics::Vector3(0.0f, 0.0f, kMovingBodySpeed));
        if (!body.IsValid())
            return false;
        children.push_back(CreateParentNode(world, Mathematics::WorldPosition(0.0, 1.0, 0.0), position, body));
    }

    const auto hierarchySlot = std::make_shared<Engine::Renderer::TransformHierarchySlot>();
    Engine::Renderer::TransformHierarchySystem hierarchySystem(hierarchySlot);
    Engine::Renderer::TransformHierarchyLateSystem lateHierarchySystem(hierarchySlot);
    PhysicsECS::PhysicsStepSystem stepSystem;
    PhysicsECS::PhysicsWritebackSystem writebackSystem;
    const float64 fixedDelta = world.GetSimulationClock().GetFixedDeltaSeconds();

    const ECS::EntityHandle probeEntity = children.front();
    const ECS::ComponentTypeId worldTransformTypeId = ECS::GetComponentTypeId<Components::WorldTransform>();
    uint64 worldVersionBefore = 0u;
    std::vector<float64> samplesMs;
    samplesMs.reserve(kWritebackMeasuredFrames);
    for (uint32 frame = 0u; frame < kWarmupFrames + kWritebackMeasuredFrames; ++frame)
    {
        if (frame == kWarmupFrames)
            worldVersionBefore = world.GetEntityColumnVersion(probeEntity, worldTransformTypeId);
        world.NextGlobalSystemVersion();
        hierarchySystem.Update(world, kFixedDeltaSeconds);
        world.GetSimulationClock().Advance(fixedDelta);
        if (!world.GetSimulationClock().BeginStep())
            return false;
        world.NextGlobalSystemVersion();
        stepSystem.Update(world, kFixedDeltaSeconds);
        world.NextGlobalSystemVersion();
        writebackSystem.Update(world, kFixedDeltaSeconds);
        world.NextGlobalSystemVersion();
        const SteadyClock::time_point startTime = SteadyClock::now();
        lateHierarchySystem.Update(world, kFixedDeltaSeconds);
        const SteadyClock::time_point endTime = SteadyClock::now();
        if (frame >= kWarmupFrames)
            samplesMs.push_back(ElapsedMilliseconds(startTime, endTime));
    }
    const uint64 columnVersionDelta =
        world.GetEntityColumnVersion(probeEntity, worldTransformTypeId) - worldVersionBefore;

    const uint32 awakeBodies = CountAwakeBodies(physics);
    if (awakeBodies != kMovingBodyCount)
    {
        std::fprintf(stderr, "PhysicsWritebackBenchmark: scene L1 has only %u moving bodies\n", awakeBodies);
        return false;
    }

    float64 checksum = 0.0;
    for (const ECS::EntityHandle child : children)
        checksum += world.GetComponent<Components::WorldTransform>(child)->Position.Z;

    PrintRecord("L1",
                kMovingBodyCount,
                kWritebackMeasuredFrames,
                1u,
                SummarizeSamples(std::move(samplesMs)),
                columnVersionDelta,
                checksum,
                awakeBodies);
    return true;
}

} // namespace

int main()
{
    struct Scene
    {
        const char* Name;
        bool (*Run)();
    };
    constexpr Scene kScenes[] = {
        {"U1", RunSceneU1},
        {"W1", RunSceneW1},
        {"W1m", RunSceneW1m},
        {"W1p", RunSceneW1p},
        {"W1s", RunSceneW1s},
        {"K1", RunSceneK1},
        {"K2", RunSceneK2},
        {"K3", RunSceneK3},
        {"K3p", RunSceneK3p},
        {"F144", RunSceneF144},
        {"L1", RunSceneL1},
    };
    for (const Scene& scene : kScenes)
    {
        if (!scene.Run())
        {
            std::fprintf(stderr, "PhysicsWritebackBenchmark: scene %s failed\n", scene.Name);
            return 1;
        }
    }
    return 0;
}
