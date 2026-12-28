#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "JobSystem/TaskSlabPool.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Physics/PhysicsWorld.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "PhysicsECS/Components/PhysicsWorldSettingsComponent.h"
#include "PhysicsECS/Systems/PhysicsWorldBootstrapSystem.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

#include "ProcessThreadCount.h"

namespace
{
using namespace GameEngine::Physics;
using JobSystem::WorkStealingThreadPool;

constexpr size_t kPoolWorkers = 4;
constexpr int kPileBodies = 200;
constexpr int kPileColumns = 10;
constexpr int kSteps = 120;
constexpr float32 kStepSeconds = 1.0f / 60.0f;

using GameEngine::TestUtils::CountProcessThreads;

PhysicsWorldSettings PileSettings(int32 numThreads)
{
    PhysicsWorldSettings settings{};
    settings.gravity = Vector3(0.0f, -9.81f, 0.0f);
    settings.numThreads = numThreads;
    settings.maxBodies = 1024;
    settings.maxBodyPairs = 4096;
    settings.maxContactConstraints = 4096;
    settings.tempAllocatorBytes = 16u * 1024u * 1024u;
    return settings;
}

// A floor and columns of boxes that fall onto it and onto each other, so each step solves contacts.
std::vector<BodyHandle> BuildPile(PhysicsWorld& world)
{
    PlaneShapeDef plane{};
    plane.normal = Vector3(0.0f, 1.0f, 0.0f);
    plane.halfExtent = 200.0f;
    BodySettings floor{};
    floor.shape = world.CreateShape(plane);
    floor.motionType = MotionType::Static;
    floor.layer = Layers::Static;
    world.CreateBody(floor);

    const ShapeHandle box = world.CreateShape(BoxShapeDef{});
    std::vector<BodyHandle> bodies;
    for (int i = 0; i < kPileBodies; ++i)
    {
        BodySettings body{};
        body.shape = box;
        body.motionType = MotionType::Dynamic;
        body.layer = Layers::Dynamic;
        body.mass = 1.0f;
        body.startAwake = true;
        body.position = WorldPosition::FromVector3(Vector3(static_cast<float32>(i % kPileColumns) * 1.5f,
                                                           1.0f + static_cast<float32>(i / kPileColumns) * 1.2f,
                                                           static_cast<float32>(i % 7) * 0.2f));
        bodies.push_back(world.CreateBody(body));
    }
    return bodies;
}

// The jobs that kSteps steps of a falling pile publish on a pool of its own. The pool shuts down before the read,
// so the read counts each publish of every worker.
std::uint64_t PileStepJobs(int32 numThreads)
{
    WorkStealingThreadPool pool(kPoolWorkers);
    {
        PhysicsWorld world(PileSettings(numThreads), &pool);
        const std::vector<BodyHandle> bodies = BuildPile(world);
        const double topStartY = world.GetBodyTransform(bodies.back()).position.Y;
        for (int step = 0; step < kSteps; ++step)
            world.Step(kStepSeconds);
        EXPECT_LT(world.GetBodyTransform(bodies.back()).position.Y, topStartY) << "numThreads " << numThreads;
    }
    pool.Shutdown();
    return pool.GetPublishedJobCount();
}
} // namespace

TEST(PhysicsOnEnginePool, InitializeAndStepStartNoThread)
{
    WorkStealingThreadPool pool(kPoolWorkers);
    {
        // Jolt's process-wide setup and the logger start before the census.
        PhysicsWorld warmUp(PileSettings(-1), &pool);
    }
    const size_t before = CountProcessThreads();
    if (before == 0)
        GTEST_SKIP() << "No thread census on this platform.";

    PhysicsWorld world(PileSettings(-1), &pool);
    BuildPile(world);
    world.Step(kStepSeconds);

    EXPECT_LE(CountProcessThreads(), before);
}

TEST(PhysicsOnEnginePool, StepPublishesItsJobsOnThePoolUnlessNumThreadsIsOne)
{
    WorkStealingThreadPool pool(kPoolWorkers);
    PhysicsWorld pooled(PileSettings(-1), &pool);
    PhysicsWorld steppingThreadOnly(PileSettings(1), &pool);
    BuildPile(pooled);
    BuildPile(steppingThreadOnly);

    const auto beforePooled = pool.GetPublishedJobCount();
    pooled.Step(kStepSeconds);
    EXPECT_GT(pool.GetPublishedJobCount(), beforePooled);

    const auto beforeSteppingThreadOnly = pool.GetPublishedJobCount();
    steppingThreadOnly.Step(kStepSeconds);
    EXPECT_EQ(pool.GetPublishedJobCount(), beforeSteppingThreadOnly);
}

TEST(PhysicsOnEnginePool, NumThreadsAboveOneWithNoPoolStepsOnTheSteppingThread)
{
    PhysicsWorld world(PileSettings(4), nullptr);
    const std::vector<BodyHandle> bodies = BuildPile(world);
    const double topStartY = world.GetBodyTransform(bodies.back()).position.Y;
    world.Step(kStepSeconds);
    EXPECT_LT(world.GetBodyTransform(bodies.back()).position.Y, topStartY);
}

// With a pool, numThreads above 1 caps a step at that many threads. Jolt cuts each stage into at most that many
// jobs, so a step publishes fewer jobs than a step at the pool's cap. Each count is exact: the worlds step the same
// pile and each made job is published once.
TEST(PhysicsOnEnginePool, NumThreadsAboveOneWithAPoolCapsTheJobsOfAStep)
{
    const std::uint64_t cappedJobs = PileStepJobs(2);
    const std::uint64_t atPoolCapJobs = PileStepJobs(-1);

    EXPECT_GT(cappedJobs, 0u);
    EXPECT_LT(cappedJobs, atPoolCapJobs);
}

// Jolt's barrier runs each job that no worker has started on the stepping thread, so a step completes when no worker
// runs a job. A job body publishes the jobs it releases on the thread that runs it, and the scope counts only this
// thread's publishes: the other publishes come from job bodies that a pool worker ran.
TEST(PhysicsOnEnginePool, PoolWorkersRunJobsOfTheStep)
{
    WorkStealingThreadPool pool(kPoolWorkers);
    uint32 steppingThreadJobs = 0;
    std::uint64_t before = 0;
    {
        PhysicsWorld world(PileSettings(-1), &pool);
        BuildPile(world);
        before = pool.GetPublishedJobCount();
        WorkStealingThreadPool::PublishCountScope scope(steppingThreadJobs);
        for (int step = 0; step < kSteps; ++step)
            world.Step(kStepSeconds);
    }
    // The pool shuts down before the read, so the read counts each publish of every worker.
    pool.Shutdown();
    const std::uint64_t allJobs = pool.GetPublishedJobCount() - before;

    ASSERT_GT(steppingThreadJobs, 0u);
    EXPECT_GT(allJobs, steppingThreadJobs) << "no job body ran on a pool worker";
}

TEST(PhysicsOnEnginePool, BootstrapStepsTheServiceWorldOnTheEcsWorldsPool)
{
    using GameEngine::PhysicsECS::PhysicsWorldService;

    WorkStealingThreadPool pool(kPoolWorkers);
    // Destroys the service world before the pool, and leaves no service world for the next test.
    struct ServiceWorldScope
    {
        ServiceWorldScope()
        {
            if (PhysicsWorldService::IsInitialized())
                PhysicsWorldService::Shutdown();
        }
        ~ServiceWorldScope()
        {
            if (PhysicsWorldService::IsInitialized())
                PhysicsWorldService::Shutdown();
        }
    } serviceWorldScope;

    GameEngine::ECS::World ecsWorld;
    ecsWorld.SetJobSystem(&pool);
    const GameEngine::ECS::EntityHandle settingsEntity = ecsWorld.CreateEntity();
    ecsWorld.AddComponentImmediate(settingsEntity, GameEngine::Components::PhysicsWorldSettingsComponent{PileSettings(-1)});
    GameEngine::PhysicsECS::PhysicsWorldBootstrapSystem bootstrap;
    bootstrap.Update(ecsWorld, kStepSeconds);
    ASSERT_TRUE(PhysicsWorldService::IsInitialized());

    PhysicsWorld& physics = PhysicsWorldService::Get();
    BuildPile(physics);
    const auto before = pool.GetPublishedJobCount();
    physics.Step(kStepSeconds);
    EXPECT_GT(pool.GetPublishedJobCount(), before);
}

TEST(PhysicsOnEnginePool, PoolStepsMatchSteppingThreadStepsBitForBit)
{
    WorkStealingThreadPool pool(kPoolWorkers);
    PhysicsWorld pooled(PileSettings(-1), &pool);
    PhysicsWorld steppingThreadOnly(PileSettings(1), nullptr);
    const std::vector<BodyHandle> pooledBodies = BuildPile(pooled);
    const std::vector<BodyHandle> steppingThreadBodies = BuildPile(steppingThreadOnly);
    const double topStartY = pooled.GetBodyTransform(pooledBodies.back()).position.Y;

    for (int i = 0; i < kSteps; ++i)
    {
        pooled.Step(kStepSeconds);
        steppingThreadOnly.Step(kStepSeconds);
    }

    EXPECT_LT(pooled.GetBodyTransform(pooledBodies.back()).position.Y, topStartY);
    for (size_t i = 0; i < pooledBodies.size(); ++i)
    {
        const Transform a = pooled.GetBodyTransform(pooledBodies[i]);
        const Transform b = steppingThreadOnly.GetBodyTransform(steppingThreadBodies[i]);
        EXPECT_EQ(a.position.X, b.position.X) << "body " << i;
        EXPECT_EQ(a.position.Y, b.position.Y) << "body " << i;
        EXPECT_EQ(a.position.Z, b.position.Z) << "body " << i;
        EXPECT_EQ(a.rotation.GetGLM().x, b.rotation.GetGLM().x) << "body " << i;
        EXPECT_EQ(a.rotation.GetGLM().y, b.rotation.GetGLM().y) << "body " << i;
        EXPECT_EQ(a.rotation.GetGLM().z, b.rotation.GetGLM().z) << "body " << i;
        EXPECT_EQ(a.rotation.GetGLM().w, b.rotation.GetGLM().w) << "body " << i;
    }
}

// Every worker is held, so Jolt's barrier runs the step on this thread and the pool copies of its
// jobs stay queued until after the world is gone.
TEST(PhysicsOnEnginePool, WorldDestroyedWithItsJobsStillQueuedTearsDownCleanly)
{
    WorkStealingThreadPool pool(kPoolWorkers);
    std::atomic<bool> release{false};
    std::atomic<size_t> held{0};
    for (size_t i = 0; i < kPoolWorkers; ++i)
    {
        pool.EnqueueWork([&release, &held]
                         {
                             held.fetch_add(1);
                             while (!release.load())
                                 std::this_thread::yield();
                         });
    }
    while (held.load() < kPoolWorkers)
        std::this_thread::yield();

    {
        PhysicsWorld world(PileSettings(-1), &pool);
        const std::vector<BodyHandle> bodies = BuildPile(world);
        const double topStartY = world.GetBodyTransform(bodies.back()).position.Y;
        world.Step(kStepSeconds);
        EXPECT_LT(world.GetBodyTransform(bodies.back()).position.Y, topStartY);
        EXPECT_GT(pool.GetApproximateQueueSize(), 0u);
    }

    release.store(true);
    pool.Shutdown();
    EXPECT_EQ(pool.GetApproximateQueueSize(), 0u);
}

// A step publishes each job it makes once, so it takes exactly two slabs a job: the job and its pool envelope.
// A job that is made but not published takes one slab only. Every slab is back once the pool has run its queue.
// Neither check needs a freelist hit: hits depend on how fast workers drain.
TEST(PhysicsOnEnginePool, WarmStepsPublishEachJobOnceFromTheSlabPool)
{
    constexpr int warmUpSteps = 10;
    constexpr int measuredSteps = 20;
    const auto liveBefore = JobSystem::Detail::GetTaskSlabStatsForTests().Live;
    std::uint64_t jobs = 0;
    std::uint64_t slabs = 0;
    {
        WorkStealingThreadPool pool(kPoolWorkers);
        PhysicsWorld world(PileSettings(-1), &pool);
        BuildPile(world);
        for (int step = 0; step < warmUpSteps; ++step)
            world.Step(kStepSeconds);

        const auto before = JobSystem::Detail::GetTaskSlabStatsForTests();
        const auto jobsBefore = pool.GetPublishedJobCount();
        for (int step = 0; step < measuredSteps; ++step)
            world.Step(kStepSeconds);
        const auto after = JobSystem::Detail::GetTaskSlabStatsForTests();
        jobs = pool.GetPublishedJobCount() - jobsBefore;
        slabs = (after.PoolReuses + after.HeapAllocs) - (before.PoolReuses + before.HeapAllocs);
    }

    ASSERT_GT(jobs, 0u) << "the pile must be awake, so each step publishes jobs";
    EXPECT_EQ(slabs, 2 * jobs) << jobs << " published jobs took " << slabs << " slabs";
    EXPECT_EQ(JobSystem::Detail::GetTaskSlabStatsForTests().Live, liveBefore) << "a freed job kept its slab";
}
