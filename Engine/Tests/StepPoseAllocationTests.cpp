// Once warm, the step pose capture and blend ask the heap for nothing on any thread (design "Draw between
// steps"): every column, page, list and buffer is kept storage that grows only past its capacity. The window
// is process-wide, because the blend forks its ranges onto the workers.

#include <gtest/gtest.h>

#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SystemScheduling.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/AllocationCountScope.h"

#include <cstdint>
#include <cstdio>
#include <vector>

using namespace GameEngine;
using Components::Parent;
using Components::Transform;

namespace
{

constexpr size_t kMovers = 1000;
constexpr size_t kChildMovers = 100;
constexpr size_t kVisitedAtRest = 200;
constexpr size_t kSleepers = 50;
constexpr uint64 kStepsPerHalfPass = 700;
constexpr uint64 kStepsPerPass = 2 * kStepsPerHalfPass;
constexpr uint64 kStepsPerPhase = 50;
constexpr uint64 kSleeperSpacingSteps = kStepsPerPass / kSleepers;
constexpr float64 kStepMeters = 0.01;

// An entity that a Simulation system visits with write access and never moves.
struct VisitedAtRestTag
{
};

// The entities of the sequence. The steps count from the start of the pass, so each pass repeats it.
struct AllocationScene
{
    std::vector<ECS::EntityHandle> Movers;
    std::vector<ECS::EntityHandle> ChildMovers;
    std::vector<ECS::EntityHandle> Sleepers;
    uint64 PassStartTick = 0;
};

// At each step: each mover moves in two phases of three and rests in the third, and the child movers move.
// Each sleeper moves at one step of the pass and rests longer than the table keeps an idle row, so the
// pass evicts its row and adds it again.
class SequenceSystem : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    explicit SequenceSystem(AllocationScene* scene) : m_Scene(scene) {}
    const char* GetName() const override { return "Sequence"; }
    void Update(ECS::World& world, float32) override
    {
        const uint64 step = world.GetSimulationClock().GetTick() - m_Scene->PassStartTick;
        for (size_t index = 0; index < m_Scene->Movers.size(); ++index)
            if ((step / kStepsPerPhase + index) % 3 != 0)
                world.GetComponentForWrite<Transform>(m_Scene->Movers[index])->Position.X += kStepMeters;
        for (const ECS::EntityHandle child : m_Scene->ChildMovers)
            world.GetComponentForWrite<Transform>(child)->Position.Z += kStepMeters;

        for (size_t index = 0; index < m_Scene->Sleepers.size(); ++index)
            if ((step + index * kSleeperSpacingSteps) % kStepsPerPass == 0)
                world.GetComponentForWrite<Transform>(m_Scene->Sleepers[index])->Position.Y += kStepMeters;
    }

private:
    AllocationScene* m_Scene;
};

// Visits the tagged entities with write access at each step and writes nothing.
class VisitAtRestSystem : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    const char* GetName() const override { return "VisitAtRest"; }
    void Update(ECS::World& world, float32) override
    {
        auto query = world.Query<ECS::Write<Transform>>();
        query.With<VisitedAtRestTag>();
        query.Each([](ECS::EntityHandle, Transform&) {});
    }
};

ECS::EntityHandle CreateAt(ECS::World& world, float64 x, ECS::EntityHandle parent = {})
{
    Transform transform;
    transform.Position = Mathematics::WorldPosition{x, 0.0, 0.0};
    ECS::Entity entity = world.Create();
    entity.Set(transform);
    if (parent.IsValid())
        entity.Set(Parent{parent});
    return entity.GetHandle();
}

// The sequence's steps: half of them at 240 frames a second, then half at 30 frames a second.
void RunPass(ECS::SystemManager& systems, ECS::World& world, AllocationScene& scene)
{
    scene.PassStartTick = world.GetSimulationClock().GetTick();
    for (uint64 frame = 0; frame < kStepsPerHalfPass * 4; ++frame)
        systems.Update(world, 1.0f / 240.0f);
    for (uint64 frame = 0; frame < kStepsPerHalfPass / 2; ++frame)
        systems.Update(world, 1.0f / 30.0f);
}

} // namespace

// (6) After two passes of the sequence, a third pass of it makes no allocation on any thread. Two passes
// warm up, so each sleeper's row is added and evicted at least once before the count.
TEST(StepPoseAllocation, WarmCaptureAndBlendAskTheHeapForNothing)
{
    JobSystem::WorkStealingThreadPool pool(4);
    ECS::World world(&pool);
    ECS::SystemManager systems(&pool);
    AllocationScene scene;
    ECS::SystemScheduleBuilder builder;
    Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
    builder.Add<SequenceSystem>("Sequence", ECS::SystemPhase::Early, 0, {"TransformHierarchy"}, &scene);
    // One system a wave: each runs on the step driver's thread, so no worker's first command buffer
    // depends on which worker took a fork.
    builder.Add<VisitAtRestSystem>("VisitAtRest", ECS::SystemPhase::Early, 0, {"Sequence"});
    builder.BuildAndRegisterWithWaves(systems);

    for (size_t index = 0; index < kMovers; ++index)
        scene.Movers.push_back(CreateAt(world, static_cast<float64>(index)));
    for (size_t index = 0; index < kChildMovers; ++index)
        scene.ChildMovers.push_back(CreateAt(world, 0.5, scene.Movers[index]));
    for (size_t index = 0; index < kVisitedAtRest; ++index)
    {
        const ECS::EntityHandle entity = CreateAt(world, -1.0 - static_cast<float64>(index));
        world.AddComponent(entity, VisitedAtRestTag{});
    }
    for (size_t index = 0; index < kSleepers; ++index)
        scene.Sleepers.push_back(CreateAt(world, 2.0 * static_cast<float64>(index)));
    world.ProcessCommands();

    RunPass(systems, world, scene);
    RunPass(systems, world, scene);
    Memory::AllocationCountScope scope(Memory::CountWindow::Process);
    RunPass(systems, world, scene);
    const uint64_t allocations = scope.Count();
    std::printf("allocations in the measured pass: %llu\n", static_cast<unsigned long long>(allocations));
    EXPECT_EQ(allocations, 0u);
}
