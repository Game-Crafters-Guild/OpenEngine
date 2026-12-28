// The wave runner and the wave trace allocate nothing per frame once warm: an
// untraced call of a forking wave makes no allocation, and with tracing on a
// frame of a forking plan makes exactly as many allocations as with tracing off.
// Its own target because the window is process-wide: forked bodies run on
// workers and on the caller, which runs its own forks' jobs while it waits.

#include <gtest/gtest.h>

#include "ECS/ECSTemplates.h"
#include "ECS/SystemWaveTrace.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Memory/AllocationCountScope.h"
#include "SteppedScenePlan.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::ECS;

namespace
{
class EmptySystem : public ISystem
{
public:
    void Update(World&, float32) override {}
    const char* GetName() const override { return "Empty"; }
};

// A body with enough work that the wave's other forks reach the workers.
class SpinSystem : public ISystem
{
public:
    void Update(World&, float32) override
    {
        std::uint64_t value = 1;
        for (int i = 0; i < 2000; ++i)
            value = value * 6364136223846793005ull + 1442695040888963407ull;
        g_SpinSink.fetch_add(value & 1u, std::memory_order_relaxed);
    }
    const char* GetName() const override { return "Spin"; }

    static inline std::atomic<std::uint64_t> g_SpinSink{0};
};

class ExclusiveSystem : public EmptySystem
{
public:
    bool RequiresExclusiveUpdate() const override { return true; }
};

constexpr int kWarmFrames = 200;
constexpr int kMeasuredFrames = 100;

// Three forked waves, an inline wave and a wave an exclusive system splits.
void BuildPlan(SystemManager& manager)
{
    for (int i = 0; i < 9; ++i)
        manager.AddSystem<EmptySystem>();
    manager.AddSystem<ExclusiveSystem>();
    SystemExecutionPlan plan;
    plan.Waves.push_back({{0, 1, 2}});
    plan.Waves.push_back({{3, 4}});
    plan.Waves.push_back({{5}});
    plan.Waves.push_back({{9, 6, 7}});
    plan.Waves.push_back({{8}});
    manager.SetExecutionPlan(std::move(plan));
}

std::uint64_t CountFrameAllocations(SystemManager& manager, World& world, float32 deltaSeconds)
{
    for (int i = 0; i < kWarmFrames; ++i)
        manager.Update(world, deltaSeconds);
    Memory::AllocationCountScope scope(Memory::CountWindow::Process);
    for (int i = 0; i < kMeasuredFrames; ++i)
        manager.Update(world, deltaSeconds);
    return scope.Count();
}
} // namespace

TEST(SystemWaveTraceAllocation, TracingAddsNoAllocationsPerFrame)
{
    JobSystem::WorkStealingThreadPool pool(2);
    World world(nullptr);
    SystemManager manager(&pool);
    BuildPlan(manager);

    const std::uint64_t untraced = CountFrameAllocations(manager, world, 0.016f);
    manager.GetWaveTrace().SetEnabled(true);
    const std::uint64_t traced = CountFrameAllocations(manager, world, 0.016f);
    std::printf("allocations over %d frames: untraced %llu, traced %llu\n", kMeasuredFrames,
                static_cast<unsigned long long>(untraced), static_cast<unsigned long long>(traced));
    EXPECT_EQ(traced, untraced);
    EXPECT_GE(manager.GetWaveTrace().GetFramesRecorded(), static_cast<std::uint64_t>(kMeasuredFrames));
}

// The first traced frame sizes the tables for the whole plan at four steps (68 waves, 204 system
// updates). After that, a traced frame makes as many allocations as an untraced one.
TEST(SystemWaveTraceAllocation, AFourStepPlanOfManyWavesAddsNoAllocationsPerTracedFrame)
{
    using test::SteppedScenePlan;
    JobSystem::WorkStealingThreadPool pool(2);
    World world(nullptr);
    SystemManager manager(&pool);
    SteppedScenePlan::Install(manager);

    const std::uint64_t untraced = CountFrameAllocations(manager, world, SteppedScenePlan::kFourStepDelta);
    manager.GetWaveTrace().SetEnabled(true);
    const std::uint64_t traced = CountFrameAllocations(manager, world, SteppedScenePlan::kFourStepDelta);
    std::printf("allocations over %d frames of %zu waves: untraced %llu, traced %llu\n", kMeasuredFrames,
                SteppedScenePlan::WavesPerFrame(4), static_cast<unsigned long long>(untraced),
                static_cast<unsigned long long>(traced));
    EXPECT_EQ(traced, untraced);

    SystemWaveTrace::FrameSet frames;
    manager.GetWaveTrace().CopyFrames(frames, 1);
    ASSERT_EQ(frames.Frames.size(), 1u);
    EXPECT_EQ(frames.Frames[0].DroppedWaves, 0u);
    EXPECT_EQ(frames.Frames[0].Systems.size(), SteppedScenePlan::SystemsPerFrame(4));
}

// One wave of eight forked systems on an eight-worker pool: after 100 warm-up
// calls, a call allocates nothing on any thread.
TEST(SystemWaveTraceAllocation, WaveUpdateAllocatesNothingAfterWarmup)
{
    constexpr int kWarmupCalls = 100;
    constexpr int kMeasuredCalls = 100;
    JobSystem::WorkStealingThreadPool pool(8);
    World world(&pool);
    SystemManager manager(&pool);
    SystemExecutionPlan plan;
    SystemExecutionPlan::Wave wave;
    for (size_t i = 0; i < 8; ++i)
    {
        manager.AddSystem<SpinSystem>();
        wave.SystemIndices.push_back(i);
    }
    plan.Waves.push_back(wave);
    manager.SetExecutionPlan(std::move(plan));

    for (int i = 0; i < kWarmupCalls; ++i)
        manager.Update(world, 0.016f);
    Memory::AllocationCountScope scope(Memory::CountWindow::Process);
    for (int i = 0; i < kMeasuredCalls; ++i)
        manager.Update(world, 0.016f);
    const std::uint64_t allocations = scope.Count();
    std::printf("allocations over %d one-wave calls of eight systems: %llu\n", kMeasuredCalls,
                static_cast<unsigned long long>(allocations));
    EXPECT_EQ(allocations, 0u);
}

#if GE_DEBUG_INSTRUMENTATION
namespace
{
struct AuditedValue
{
    float Value = 1.0f;
};

// Each writer grants every chunk of AuditedValue and changes nothing, so every grant is a false mark.
class QueryWriter : public ISystem
{
public:
    void Update(World& world, float32) override
    {
        world.Query<Write<AuditedValue>>().Each([](AuditedValue& value) { value.Value = std::max(value.Value, 0.0f); });
    }
    const char* GetName() const override { return "QueryWriter"; }
};

class UnitWriter : public ISystem
{
public:
    void Update(World& world, float32) override
    {
        world.Query<Write<AuditedValue>>().Parallel(
            [](EntityHandle, AuditedValue& value) { value.Value = std::max(value.Value, 0.0f); }, 256);
    }
    const char* GetName() const override { return "UnitWriter"; }
};

class EntityWriter : public ISystem
{
public:
    void Update(World& world, float32) override
    {
        world.Query<Read<AuditedValue>>().Each([&world](EntityHandle entity, const AuditedValue&)
                                               { world.GetComponentForWrite<AuditedValue>(entity); });
    }
    const char* GetName() const override { return "EntityWriter"; }
};

// Warms the plan, delivers the warm-up's log lines (the audit names each writer once), then counts.
std::uint64_t CountWarmFrameAllocations(SystemManager& manager, World& world)
{
    for (int i = 0; i < kWarmFrames; ++i)
        manager.Update(world, 0.016f);
    Logger::Log::Flush();
    Memory::AllocationCountScope scope(Memory::CountWindow::Process);
    for (int i = 0; i < kMeasuredFrames; ++i)
        manager.Update(world, 0.016f);
    return scope.Count();
}
} // namespace

// The stamp audit's records live in each system's log, which grows only in its first updates:
// a warm traced frame whose systems mark chunks falsely, in a query, in parallel units and by
// entity, makes as many allocations as an untraced frame.
TEST(SystemWaveTraceAllocation, TheStampAuditAllocatesNothingInAWarmTracedFrame)
{
    JobSystem::WorkStealingThreadPool pool(2);
    World world(&pool);
    for (int i = 0; i < 3000; ++i)
        world.CreateHandle(AuditedValue{});
    SystemManager manager(&pool);
    manager.AddSystem<QueryWriter>();
    manager.AddSystem<UnitWriter>();
    manager.AddSystem<EntityWriter>();
    SystemExecutionPlan plan;
    plan.Waves.push_back({{0}});
    plan.Waves.push_back({{1}});
    plan.Waves.push_back({{2}});
    manager.SetExecutionPlan(std::move(plan));

    const std::uint64_t untraced = CountWarmFrameAllocations(manager, world);
    manager.GetWaveTrace().SetEnabled(true);
    const std::uint64_t traced = CountWarmFrameAllocations(manager, world);
    std::printf("allocations over %d frames with false marks: untraced %llu, traced %llu\n", kMeasuredFrames,
                static_cast<unsigned long long>(untraced), static_cast<unsigned long long>(traced));
    EXPECT_EQ(traced, untraced);

    SystemWaveTrace::FrameSet frames;
    manager.GetWaveTrace().CopyFrames(frames, 1);
    ASSERT_EQ(frames.Frames.size(), 1u);
    ASSERT_EQ(frames.Systems.size(), 3u);
    for (std::size_t s = 0; s < 3; ++s)
    {
        EXPECT_GT(frames.Systems[s].StampedChunks, 0u) << s;
        EXPECT_EQ(frames.Systems[s].FalseStamps, frames.Systems[s].StampedChunks) << s;
    }
}
#endif // GE_DEBUG_INSTRUMENTATION
