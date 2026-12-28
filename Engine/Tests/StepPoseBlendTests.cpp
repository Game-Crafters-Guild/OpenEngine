// An entity that a simulation step moves is drawn between its poses before and after the last step by the
// clock's alpha (design "Draw between steps"): its Transform holds the simulated pose and its WorldTransform
// the drawn pose. The schedule is the engine's transform hierarchy with the step pose blend
// (AddTransformHierarchyToSchedule) and a Simulation test system that moves entities.

#include <gtest/gtest.h>

#include "EngineLogCapture.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SystemScheduling.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PhysicsECS/Components/KinematicBody.h"
#include "PhysicsECS/Components/PhysicsBody.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;
using Components::Parent;
using Components::Transform;
using Components::WorldTransform;

namespace
{

constexpr float32 kFrame240 = 1.0f / 240.0f;
// 3.8 cm a step at 60 steps a second; a quarter of it is the advance of a frame at 240 frames a second.
constexpr float64 kStepMeters = 0.038;
constexpr float64 kFrameAdvance240 = kStepMeters / 4.0;
// 1e-4 cm.
constexpr float64 kAdvanceTolerance = 1.0e-6;

// One entity that the mover moves at each step: its local position changes by (X, 0, Z).
struct Move
{
    ECS::EntityHandle Entity;
    float64 X = 0.0;
    float64 Z = 0.0;
};

// What the movers do at each step. The test changes it between frames.
struct StepPlan
{
    std::vector<Move> Moves;
    // At this tick the mover puts TeleportEntity at TeleportX and snaps it, in place of its move.
    uint64 TeleportTick = 0;
    ECS::EntityHandle TeleportEntity;
    float64 TeleportX = 0.0;
    // At this tick, after its moves, the mover puts CutRoot at CutX and CutChild at CutX under its parent, and calls
    // CutTransformHistory for the root alone.
    uint64 CutTick = 0;
    ECS::EntityHandle CutRoot;
    ECS::EntityHandle CutChild;
    float64 CutX = 0.0;
    // At this tick the mover destroys DestroyEntity.
    uint64 DestroyTick = 0;
    ECS::EntityHandle DestroyEntity;
    // At this tick the mover puts ReparentEntity under ReparentTo.
    uint64 ReparentTick = 0;
    ECS::EntityHandle ReparentEntity;
    ECS::EntityHandle ReparentTo;
    // At this tick the mover creates Spawned under SpawnParent, at the parent's origin.
    uint64 SpawnTick = 0;
    ECS::EntityHandle SpawnParent;
    ECS::EntityHandle Spawned;
    // At this tick the mover adds a component to ComponentEntity.
    uint64 ComponentTick = 0;
    ECS::EntityHandle ComponentEntity;
};

// A Simulation system that applies the plan to the Transforms at each step.
class StepMover : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    explicit StepMover(StepPlan* plan) : m_Plan(plan) {}
    const char* GetName() const override { return "StepMover"; }
    void Update(ECS::World& world, float32) override
    {
        const uint64 tick = world.GetSimulationClock().GetTick();
        if (tick == m_Plan->DestroyTick && m_Plan->DestroyEntity.IsValid())
            world.DestroyEntity(m_Plan->DestroyEntity);
        if (tick == m_Plan->ReparentTick && m_Plan->ReparentEntity.IsValid())
            world.AddComponent(m_Plan->ReparentEntity, Parent{m_Plan->ReparentTo});
        if (tick == m_Plan->SpawnTick && m_Plan->SpawnParent.IsValid())
        {
            m_Plan->Spawned = world.CreateEntity();
            world.AddComponent(m_Plan->Spawned, Transform{});
            world.AddComponent(m_Plan->Spawned, Parent{m_Plan->SpawnParent});
        }
        if (tick == m_Plan->ComponentTick && m_Plan->ComponentEntity.IsValid())
            world.AddComponent(m_Plan->ComponentEntity, Components::HierarchyOrder{});
        for (const Move& move : m_Plan->Moves)
        {
            Transform* transform = world.GetComponentForWrite<Transform>(move.Entity);
            if (!transform)
                continue;
            if (tick == m_Plan->TeleportTick && move.Entity == m_Plan->TeleportEntity)
            {
                transform->Position.X = m_Plan->TeleportX;
                Components::SnapDrawnPose(world, move.Entity);
                continue;
            }
            transform->Position.X += move.X;
            transform->Position.Z += move.Z;
        }
        if (tick == m_Plan->CutTick && m_Plan->CutRoot.IsValid())
        {
            for (const ECS::EntityHandle entity : {m_Plan->CutRoot, m_Plan->CutChild})
                if (entity.IsValid())
                    world.GetComponentForWrite<Transform>(entity)->Position.X = m_Plan->CutX;
            Components::CutTransformHistory(world, m_Plan->CutRoot);
        }
    }

private:
    StepPlan* m_Plan;
};

// A tag that moves an entity to another archetype.
struct WalkingTag
{
};

// A Frame system that moves its entities along Z by the advance of a frame at 240 frames a second, before
// the frame's steps.
class FrameMover : public ECS::ISystem
{
public:
    explicit FrameMover(std::vector<ECS::EntityHandle>* entities) : m_Entities(entities) {}
    const char* GetName() const override { return "FrameMover"; }
    void Update(ECS::World& world, float32) override
    {
        for (const ECS::EntityHandle entity : *m_Entities)
            world.GetComponentForWrite<Transform>(entity)->Position.Z += kFrameAdvance240;
    }

private:
    std::vector<ECS::EntityHandle>* m_Entities;
};

// A Simulation system that puts its entities at one X at one tick and snaps them.
class TeleportSnapper : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    TeleportSnapper(const char* name, const std::vector<ECS::EntityHandle>* entities, const uint64* tick, float64 x)
        : m_Name(name), m_Entities(entities), m_Tick(tick), m_X(x)
    {
    }
    const char* GetName() const override { return m_Name; }
    void Update(ECS::World& world, float32) override
    {
        if (world.GetSimulationClock().GetTick() != *m_Tick)
            return;
        for (const ECS::EntityHandle entity : *m_Entities)
        {
            world.GetComponentForWrite<Transform>(entity)->Position.X = m_X;
            Components::SnapDrawnPose(world, entity);
        }
    }

private:
    const char* m_Name;
    const std::vector<ECS::EntityHandle>* m_Entities;
    const uint64* m_Tick;
    float64 m_X;
};

// Two archetypes, so the entities of two snappers share no chunk.
struct SnapperATag
{
};
struct SnapperBTag
{
};

// A Frame system between two runs of steps.
class BetweenRuns : public ECS::ISystem
{
public:
    const char* GetName() const override { return "BetweenRuns"; }
    void Update(ECS::World&, float32) override {}
};

// The second run's Simulation system: it moves as the first run's mover does.
class SecondRunMover : public StepMover
{
public:
    using StepMover::StepMover;
    const char* GetName() const override { return "SecondRunMover"; }
};

struct StepPoseWorld
{
    ECS::World World{nullptr};
    ECS::SystemManager Systems;
    StepPlan Plan;
    StepPlan SecondRunPlan;
    std::vector<ECS::EntityHandle> FrameMoved;

    // The hierarchy with the step pose blend and one run of steps; with `secondRun`, a second run after a
    // Frame system, which steps the same ticks again.
    explicit StepPoseWorld(bool secondRun = false)
    {
        ECS::SystemScheduleBuilder builder;
        Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
        builder.Add<StepMover>("StepMover", ECS::SystemPhase::Early, 0, {"TransformHierarchy"}, &Plan);
        builder.Add<FrameMover>("FrameMover", ECS::SystemPhase::Early, 0, {}, &FrameMoved);
        if (secondRun)
        {
            builder.Add<BetweenRuns>("BetweenRuns", ECS::SystemPhase::Early, 0, {"StepMover"});
            builder.Add<SecondRunMover>("SecondRunMover", ECS::SystemPhase::Early, 0, {"BetweenRuns"},
                                        &SecondRunPlan);
        }
        builder.BuildAndRegisterWithWaves(Systems);
    }

    ECS::EntityHandle Create(const Mathematics::WorldPosition& position, ECS::EntityHandle parent = {})
    {
        ECS::Entity entity = World.Create();
        Transform transform;
        transform.Position = position;
        entity.Set(transform);
        if (parent.IsValid())
            entity.Set(Parent{parent});
        World.ProcessCommands();
        return entity.GetHandle();
    }

    void Frame(float32 deltaSeconds = kFrame240) { Systems.Update(World, deltaSeconds); }

    // Frames until the blend draws a mover: the first frame installs the table, the next step fills it.
    void Warm()
    {
        for (int frame = 0; frame < 8; ++frame)
            Frame();
    }

    const WorldTransform& Drawn(ECS::EntityHandle entity) const { return *World.GetComponent<WorldTransform>(entity); }
    float64 DrawnX(ECS::EntityHandle entity) const { return Drawn(entity).Position.X; }
};

// True when `x` is a whole number of steps from 0: the pose after a step, never one between two steps.
bool IsWholeSteps(float64 x)
{
    const float64 steps = x / kStepMeters;
    return std::abs(steps - std::round(steps)) * kStepMeters < kAdvanceTolerance;
}

} // namespace

// (1) At 240 frames a second and 60 steps, an entity that moves 3.8 cm a step advances 0.95 cm in every frame.
TEST(StepPoseBlend, DrawnPoseAdvancesEvenlyAt240FramesASecond)
{
    StepPoseWorld world;
    const ECS::EntityHandle mover = world.Create({0.0, 0.0, 0.0});
    world.Plan.Moves = {{mover, kStepMeters}};
    world.Warm();

    float64 previous = world.DrawnX(mover);
    for (int frame = 0; frame < 40; ++frame)
    {
        world.Frame();
        const float64 drawn = world.DrawnX(mover);
        EXPECT_NEAR(drawn - previous, kFrameAdvance240, kAdvanceTolerance) << "frame " << frame;
        previous = drawn;
    }
    // The drawn pose trails the simulated pose by less than one step.
    const float64 simulated = world.World.GetComponent<Transform>(mover)->Position.X;
    EXPECT_LT(simulated - world.DrawnX(mover), kStepMeters + kAdvanceTolerance);
}

// (2) Two runs step the same ticks and both move the entity: the row keeps the pose before the first run's
// step and the pose after the second run's step, so the drawn advance stays even.
TEST(StepPoseBlend, TwoRunsThatStepTheSameTicksKeepOnePoseBeforeAndOneAfter)
{
    StepPoseWorld world(true);
    const ECS::EntityHandle mover = world.Create({0.0, 0.0, 0.0});
    world.Plan.Moves = {{mover, kStepMeters / 2.0}};
    world.SecondRunPlan.Moves = {{mover, kStepMeters / 2.0}};
    world.Warm();

    float64 previous = world.DrawnX(mover);
    for (int frame = 0; frame < 40; ++frame)
    {
        world.Frame();
        const float64 drawn = world.DrawnX(mover);
        EXPECT_NEAR(drawn - previous, kFrameAdvance240, kAdvanceTolerance) << "frame " << frame;
        previous = drawn;
    }
}

// Two roots stop on the same step. The last mover takes their slots in turn and keeps its own pose.
TEST(StepPoseBlend, LastMoverKeepsItsPoseWhenTwoOtherRootsStop)
{
    StepPoseWorld world;
    const ECS::EntityHandle first = world.Create({0.0, 0.0, 0.0});
    const ECS::EntityHandle second = world.Create({10.0, 0.0, 0.0});
    const ECS::EntityHandle last = world.Create({20.0, 0.0, 0.0});
    world.Plan.Moves = {{first, kStepMeters}, {second, kStepMeters}, {last, kStepMeters}};
    world.Warm();
    world.Plan.Moves = {{last, kStepMeters}};

    const float64 previous = world.DrawnX(last);
    world.Frame(5.0f * kFrame240);
    EXPECT_EQ(world.DrawnX(first), world.World.GetComponent<Transform>(first)->Position.X);
    EXPECT_EQ(world.DrawnX(second), world.World.GetComponent<Transform>(second)->Position.X);
    EXPECT_NEAR(world.DrawnX(last) - previous, kStepMeters + kFrameAdvance240, kAdvanceTolerance);
}

// (3) A Transform write between frames and a teleport in a step that calls SnapDrawnPose each draw the new
// place in the next drawn frame, with no frame between the old place and the new one.
TEST(StepPoseBlend, FrameWriteAndStepSnapDrawTheNewPlaceWithNoInBetweenValue)
{
    StepPoseWorld world;
    const ECS::EntityHandle written = world.Create({0.0, 0.0, 0.0});
    const ECS::EntityHandle snapped = world.Create({0.0, 0.0, 5.0});
    world.Plan.Moves = {{written, kStepMeters}, {snapped, kStepMeters}};
    world.Warm();
    world.Frame();
    world.Frame(); // between two steps: the drawn poses are in flight

    world.World.GetComponentForWrite<Transform>(written)->Position.X = 100.0;
    const uint64 tick = world.World.GetSimulationClock().GetTick();
    world.Plan.TeleportTick = tick + 1;
    world.Plan.TeleportEntity = snapped;
    world.Plan.TeleportX = 200.0;
    world.Frame();
    EXPECT_EQ(world.DrawnX(written), 100.0);

    bool snapSeen = false;
    for (int frame = 0; frame < 12; ++frame)
    {
        world.Frame();
        EXPECT_GE(world.DrawnX(written), 100.0) << "frame " << frame;
        const float64 drawn = world.DrawnX(snapped);
        if (world.World.GetSimulationClock().GetTick() >= world.Plan.TeleportTick)
        {
            // The frame of the snap's step draws the new place exactly, and every later frame is past it.
            if (!snapSeen)
                EXPECT_EQ(drawn, 200.0) << "frame " << frame;
            EXPECT_GE(drawn, 200.0) << "frame " << frame;
            snapSeen = true;
        }
        else
        {
            EXPECT_LT(drawn, 1.0) << "frame " << frame;
        }
    }
    EXPECT_TRUE(snapSeen);
}

// A jump in a step needs CutTransformHistory for its root alone: the frame of the step draws the whole tree at its new
// place, and no frame draws an entity between the two places. The root moves at each step, or rests until the jump and
// then has no step pose yet.
TEST(StepPoseBlend, CutTransformHistoryInAStepDrawsTheTreeAtItsNewPlaceAtOnce)
{
    for (const bool rootMoves : {false, true})
    {
        SCOPED_TRACE(rootMoves ? "the root moves" : "the root rests");
        StepPoseWorld world;
        const ECS::EntityHandle root = world.Create({0.0, 0.0, 0.0});
        const ECS::EntityHandle child = world.Create({1.0, 0.0, 0.0}, root);
        const ECS::EntityHandle grandchild = world.Create({0.0, 1.0, 0.0}, child);
        world.Plan.Moves = {{child, kStepMeters}};
        if (rootMoves)
            world.Plan.Moves.push_back({root, kStepMeters});
        world.Warm();
        const uint64 cutTick = world.World.GetSimulationClock().GetTick() + 2;
        world.Plan.CutTick = cutTick;
        world.Plan.CutRoot = root;
        world.Plan.CutChild = child;
        world.Plan.CutX = 100.0;

        uint64 tick = 0;
        for (int frame = 0; frame < 24; ++frame)
        {
            SCOPED_TRACE(frame);
            const uint64 tickBefore = world.World.GetSimulationClock().GetTick();
            world.Frame();
            tick = world.World.GetSimulationClock().GetTick();
            const float64 rootX = world.DrawnX(root);
            const float64 childX = world.DrawnX(child);
            if (tick < cutTick)
            {
                EXPECT_LT(rootX, 1.0);
                EXPECT_LT(childX, 3.0);
            }
            else if (tickBefore < cutTick)
            {
                EXPECT_EQ(rootX, 100.0);
                EXPECT_EQ(childX, 200.0);
            }
            else
            {
                EXPECT_GE(rootX, 100.0);
                EXPECT_GE(childX, 200.0);
            }
            EXPECT_NEAR(world.DrawnX(grandchild), childX, kAdvanceTolerance);
        }
        EXPECT_GT(tick, cutTick + 2);
    }
}

// (4) A child that a step moves under a parent that a step moves composes its blended local pose under its
// parent's drawn pose, and its own child follows it in the same frame.
TEST(StepPoseBlend, MovingChildUnderAMovingParentFollowsItsDrawnParent)
{
    StepPoseWorld world;
    const ECS::EntityHandle parent = world.Create({0.0, 0.0, 0.0});
    const ECS::EntityHandle child = world.Create({1.0, 0.0, 0.0}, parent);
    const ECS::EntityHandle grandchild = world.Create({0.0, 1.0, 0.0}, child);
    world.Plan.Moves = {{parent, kStepMeters}, {child, 0.0, kStepMeters}};
    world.Warm();

    float64 previousZ = world.Drawn(child).Position.Z;
    for (int frame = 0; frame < 24; ++frame)
    {
        world.Frame();
        const WorldTransform& drawnParent = world.Drawn(parent);
        const WorldTransform& drawnChild = world.Drawn(child);
        const WorldTransform& drawnGrandchild = world.Drawn(grandchild);
        EXPECT_NEAR(drawnChild.Position.X - drawnParent.Position.X, 1.0, kAdvanceTolerance) << "frame " << frame;
        EXPECT_NEAR(drawnChild.Position.Z - previousZ, kFrameAdvance240, kAdvanceTolerance) << "frame " << frame;
        EXPECT_NEAR(drawnGrandchild.Position.X, drawnChild.Position.X, kAdvanceTolerance) << "frame " << frame;
        EXPECT_NEAR(drawnGrandchild.Position.Z, drawnChild.Position.Z, kAdvanceTolerance) << "frame " << frame;
        previousZ = drawnChild.Position.Z;
    }
}

// (4, U6) The hierarchy's late pass composes the subtree of a moving child whose parent is at rest: the
// child's own child is at the child's drawn pose in the same frame.
TEST(StepPoseBlend, ChildOfAMovingChildUnderAParentAtRestFollowsInTheSameFrame)
{
    StepPoseWorld world;
    const ECS::EntityHandle parent = world.Create({0.0, 0.0, 0.0});
    const ECS::EntityHandle child = world.Create({1.0, 0.0, 0.0}, parent);
    const ECS::EntityHandle grandchild = world.Create({0.0, 1.0, 0.0}, child);
    world.Plan.Moves = {{child, kStepMeters}};
    world.Warm();

    for (int frame = 0; frame < 12; ++frame)
    {
        world.Frame();
        EXPECT_NEAR(world.DrawnX(grandchild), world.DrawnX(child), kAdvanceTolerance) << "frame " << frame;
    }
}

// A Simulation system that turns one entity 20 degrees about +Y at each step.
class StepRotator : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    explicit StepRotator(const ECS::EntityHandle* entity) : m_Entity(entity) {}
    const char* GetName() const override { return "StepRotator"; }
    void Update(ECS::World& world, float32) override
    {
        const float32 yaw = glm::radians(20.0f) * static_cast<float32>(world.GetSimulationClock().GetTick() % 18);
        Transform* transform = world.GetComponentForWrite<Transform>(*m_Entity);
        *transform = Transform::FromTRS(transform->Position,
                                        Mathematics::Quaternion::FromAxisAngle({0.0f, 1.0f, 0.0f}, yaw),
                                        {1.0f, 1.0f, 1.0f});
    }

private:
    const ECS::EntityHandle* m_Entity;
};

// A child that a step moves under a parent at rest, with its own child: the scene the three tests below share.
struct MovingChildScene
{
    StepPoseWorld World;
    ECS::EntityHandle Child;
    ECS::EntityHandle Grandchild;

    MovingChildScene()
    {
        const ECS::EntityHandle parent = World.Create({0.0, 0.0, 0.0});
        Child = World.Create({1.0, 0.0, 0.0}, parent);
        Grandchild = World.Create({0.0, 1.0, 0.0}, Child);
        World.Plan.Moves = {{Child, kStepMeters}};
        World.Warm();
        World.Frame();
        World.Frame();
    }

    // The grandchild stands at its child's drawn place in each of `frames` frames.
    void ExpectTheGrandchildFollows(int frames)
    {
        for (int frame = 0; frame < frames; ++frame)
        {
            World.Frame();
            EXPECT_NEAR(World.DrawnX(Grandchild), World.DrawnX(Child), kAdvanceTolerance) << "frame " << frame;
        }
    }

    // The child, under a parent at the origin, is drawn at its Transform.
    void ExpectTheChildAtItsTransform()
    {
        EXPECT_NEAR(World.DrawnX(Child), World.World.GetComponent<Transform>(Child)->Position.X, kAdvanceTolerance);
    }
};

// A moving child that stops is drawn at its last step pose, and its own child follows it there.
TEST(StepPoseBlend, ChildOfAMovingChildThatStopsFollowsIt)
{
    MovingChildScene scene;
    scene.World.Plan.Moves.clear();
    scene.ExpectTheGrandchildFollows(12);
    scene.ExpectTheChildAtItsTransform();
}

// The clock's DrawBetweenSteps turned off while a child moves draws the child at its Transform, and its own
// child follows it in the same frame.
TEST(StepPoseBlend, ChildOfAMovingChildFollowsItWhenTheDialTurnsOff)
{
    MovingChildScene scene;
    scene.World.World.GetSimulationClock().SetDrawBetweenSteps(false);
    scene.ExpectTheGrandchildFollows(8);
}

// A frame write of 10 m on a moving child draws the child at the new place, and its own child follows it in
// the same frame.
TEST(StepPoseBlend, ChildOfAFrameWrittenMovingChildFollowsIt)
{
    MovingChildScene scene;
    scene.World.World.GetComponentForWrite<Transform>(scene.Child)->Position.X += 10.0;
    scene.ExpectTheGrandchildFollows(1);
    scene.ExpectTheChildAtItsTransform();
    scene.ExpectTheGrandchildFollows(5);
}

// A turn of 20 degrees a step is drawn as 5 degrees in each frame at 240 frames a second, on the short arc.
TEST(StepPoseBlend, YawAdvancesEvenlyAt240FramesASecond)
{
    ECS::World world(nullptr);
    ECS::SystemManager systems;
    ECS::EntityHandle spinner;
    ECS::SystemScheduleBuilder builder;
    Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
    builder.Add<StepRotator>("StepRotator", ECS::SystemPhase::Early, 0, {"TransformHierarchy"}, &spinner);
    builder.BuildAndRegisterWithWaves(systems);
    ECS::Entity entity = world.Create();
    entity.Set(Transform{});
    world.ProcessCommands();
    spinner = entity.GetHandle();
    for (int frame = 0; frame < 8; ++frame)
        systems.Update(world, kFrame240);

    glm::vec3 previous = world.GetComponent<WorldTransform>(spinner)->Basis.GetGLM()[0];
    for (int frame = 0; frame < 60; ++frame)
    {
        systems.Update(world, kFrame240);
        const glm::vec3 axis = world.GetComponent<WorldTransform>(spinner)->Basis.GetGLM()[0];
        const float32 cosine = std::min(1.0f, glm::dot(glm::normalize(previous), glm::normalize(axis)));
        // The tick wraps every 18 steps, 360 degrees: the wrap is a step of 20 degrees too.
        EXPECT_NEAR(glm::degrees(std::acos(cosine)), 5.0f, 0.05f) << "frame " << frame;
        previous = axis;
    }
}

// A mirrored basis is not a rotation times a positive scale: the blend moves the position and keeps the
// basis's exact bytes.
TEST(StepPoseBlend, AMirroredBasisKeepsItsExactBytes)
{
    StepPoseWorld world;
    const ECS::EntityHandle mirrored = world.Create({0.0, 0.0, 0.0});
    *world.World.GetComponentForWrite<Transform>(mirrored) =
        Transform::FromTRS({0.0, 0.0, 0.0}, Mathematics::Quaternion::Identity(), {-1.0f, 1.0f, 1.0f});
    world.Plan.Moves = {{mirrored, kStepMeters}};
    world.Warm();

    float64 previous = world.DrawnX(mirrored);
    for (int frame = 0; frame < 16; ++frame)
    {
        world.Frame();
        const WorldTransform& drawn = world.Drawn(mirrored);
        EXPECT_EQ(std::memcmp(&drawn.Basis, &world.World.GetComponent<Transform>(mirrored)->Basis,
                              sizeof(drawn.Basis)),
                  0)
            << "frame " << frame;
        EXPECT_NEAR(drawn.Position.X - previous, kFrameAdvance240, kAdvanceTolerance) << "frame " << frame;
        previous = drawn.Position.X;
    }
}

// A clock that starts again (SimulationClock::Reset) drops every row: the next frame draws the mover at its
// Transform.
TEST(StepPoseBlend, AClockResetDrawsEachMoverAtItsTransform)
{
    StepPoseWorld world;
    const ECS::EntityHandle mover = world.Create({0.0, 0.0, 0.0});
    world.Plan.Moves = {{mover, kStepMeters}};
    world.Warm();
    world.Frame();
    ASSERT_FALSE(IsWholeSteps(world.DrawnX(mover))) << "the mover is drawn between two steps";

    world.World.GetSimulationClock().Reset();
    world.Frame();
    EXPECT_EQ(world.DrawnX(mover), world.World.GetComponent<Transform>(mover)->Position.X);
}

// A row that a step puts under a new parent is drawn under that parent from the frame of that step: its
// drawn place is never more than one step away from the place under the new parent.
TEST(StepPoseBlend, ARowReparentedInAStepIsDrawnUnderItsNewParentAtOnce)
{
    StepPoseWorld world;
    const ECS::EntityHandle mover = world.Create({0.0, 0.0, 0.0});
    const ECS::EntityHandle newParent = world.Create({10.0, 0.0, 0.0});
    world.Plan.Moves = {{mover, kStepMeters}};
    world.Warm();
    world.Plan.ReparentTick = world.World.GetSimulationClock().GetTick() + 1;
    world.Plan.ReparentEntity = mover;
    world.Plan.ReparentTo = newParent;

    for (int frame = 0; frame < 12; ++frame)
    {
        world.Frame();
        if (world.World.GetSimulationClock().GetTick() < world.Plan.ReparentTick)
            continue;
        const float64 underNewParent = 10.0 + world.World.GetComponent<Transform>(mover)->Position.X;
        EXPECT_NEAR(world.DrawnX(mover), underNewParent, kStepMeters + kAdvanceTolerance) << "frame " << frame;
    }
}

namespace
{

// What a step changes in the hierarchy of the scene below.
enum class StepHierarchyChange
{
    DestroyAnotherChild,
    SpawnAChildOfTheRoot,
    ReparentTheRoot,
    AddAComponentToTheChild,
};

// A root that a step moves, with one child, and another root with a child, at 100 frames a second. A step
// `afterTicks` after the warm frames makes `change`. In every frame the children of the moving root stand on
// it, and the topology is built again once, in the frame of the change; a component that a child gets builds nothing.
void ExpectTheChildrenOfAMovingRootOnItWhenAStepChanges(StepHierarchyChange change, uint64 afterTicks)
{
    StepPoseWorld world;
    const ECS::EntityHandle root = world.Create({0.0, 0.0, 0.0});
    const ECS::EntityHandle child = world.Create({0.0, 1.0, 0.0}, root);
    const ECS::EntityHandle otherRoot = world.Create({50.0, 0.0, 0.0});
    const ECS::EntityHandle otherChild = world.Create({0.0, 1.0, 0.0}, otherRoot);
    world.Plan.Moves = {{root, kStepMeters}};
    world.Warm();
    const uint64 changeTick = world.World.GetSimulationClock().GetTick() + afterTicks;
    switch (change)
    {
    case StepHierarchyChange::DestroyAnotherChild:
        world.Plan.DestroyTick = changeTick;
        world.Plan.DestroyEntity = otherChild;
        break;
    case StepHierarchyChange::SpawnAChildOfTheRoot:
        world.Plan.SpawnTick = changeTick;
        world.Plan.SpawnParent = root;
        break;
    case StepHierarchyChange::ReparentTheRoot:
        world.Plan.ReparentTick = changeTick;
        world.Plan.ReparentEntity = root;
        world.Plan.ReparentTo = otherRoot;
        break;
    case StepHierarchyChange::AddAComponentToTheChild:
        world.Plan.ComponentTick = changeTick;
        world.Plan.ComponentEntity = child;
        break;
    }
    const auto* hierarchy = world.Systems.GetSystem<Engine::Renderer::TransformHierarchySystem>();
    ASSERT_NE(hierarchy, nullptr);
    const size_t buildsBefore = hierarchy->GetTopologyBuildCount();

    for (int frame = 0; frame < 12; ++frame)
    {
        world.Frame(0.01f);
        const bool changed = world.World.GetSimulationClock().GetTick() >= changeTick;
        EXPECT_NEAR(world.DrawnX(child), world.DrawnX(root), kAdvanceTolerance)
            << "frame " << frame << " alpha " << world.World.GetSimulationClock().GetAlpha();
        if (changed && change == StepHierarchyChange::SpawnAChildOfTheRoot)
            EXPECT_NEAR(world.DrawnX(world.Plan.Spawned), world.DrawnX(root), kAdvanceTolerance) << "frame " << frame;
        const bool rebuilt = changed && change != StepHierarchyChange::AddAComponentToTheChild;
        EXPECT_EQ(hierarchy->GetTopologyBuildCount(), buildsBefore + (rebuilt ? 1u : 0u)) << "frame " << frame;
    }
}

} // namespace

// A step destroys a child of another root: the child of the moving root stays on it.
TEST(StepPoseBlend, AChildOfAMovingRootStaysOnItInAFrameWhoseStepDestroysAHierarchyMember)
{
    for (uint64 afterTicks = 1; afterTicks <= 6; ++afterTicks)
    {
        SCOPED_TRACE(afterTicks);
        ExpectTheChildrenOfAMovingRootOnItWhenAStepChanges(StepHierarchyChange::DestroyAnotherChild, afterTicks);
    }
}

// A step creates a child of the moving root: the new child stands on the root from the frame of that step.
TEST(StepPoseBlend, AChildThatAStepCreatesUnderAMovingRootStandsOnIt)
{
    for (uint64 afterTicks = 1; afterTicks <= 6; ++afterTicks)
    {
        SCOPED_TRACE(afterTicks);
        ExpectTheChildrenOfAMovingRootOnItWhenAStepChanges(StepHierarchyChange::SpawnAChildOfTheRoot, afterTicks);
    }
}

// A step puts the moving root under another root: the root's own child stays on it.
TEST(StepPoseBlend, AChildOfARootReparentedInAStepStaysOnIt)
{
    for (uint64 afterTicks = 1; afterTicks <= 6; ++afterTicks)
    {
        SCOPED_TRACE(afterTicks);
        ExpectTheChildrenOfAMovingRootOnItWhenAStepChanges(StepHierarchyChange::ReparentTheRoot, afterTicks);
    }
}

// A step adds a component to the child of the moving root: the child stays on it, and the topology stays.
TEST(StepPoseBlend, AChildThatGetsAComponentInAStepStaysOnItsMovingRoot)
{
    for (uint64 afterTicks = 1; afterTicks <= 6; ++afterTicks)
    {
        SCOPED_TRACE(afterTicks);
        ExpectTheChildrenOfAMovingRootOnItWhenAStepChanges(StepHierarchyChange::AddAComponentToTheChild, afterTicks);
    }
}

// A step creates the first child of a world with no hierarchy, under a moving root: the child stands on the root
// from the frame of that step, and the topology is built once, in that frame. With the dial off the world has no
// table, and the topology is built in the next frame, as before.
TEST(StepPoseBlend, TheFirstChildThatAStepCreatesInAWorldWithNoHierarchyStandsOnItsMovingRoot)
{
    for (const bool drawBetweenSteps : {true, false})
    {
        for (uint64 afterTicks = 1; afterTicks <= 6; ++afterTicks)
        {
            SCOPED_TRACE(testing::Message() << "dial " << drawBetweenSteps << ", after " << afterTicks << " ticks");
            StepPoseWorld world;
            world.World.GetSimulationClock().SetDrawBetweenSteps(drawBetweenSteps);
            const ECS::EntityHandle root = world.Create({0.0, 0.0, 0.0});
            world.Plan.Moves = {{root, kStepMeters}};
            world.Warm();
            const uint64 changeTick = world.World.GetSimulationClock().GetTick() + afterTicks;
            world.Plan.SpawnTick = changeTick;
            world.Plan.SpawnParent = root;
            const auto* hierarchy = world.Systems.GetSystem<Engine::Renderer::TransformHierarchySystem>();
            ASSERT_NE(hierarchy, nullptr);
            const size_t buildsBefore = hierarchy->GetTopologyBuildCount();
            for (int frame = 0; frame < 12; ++frame)
            {
                const bool changedBefore = world.World.GetSimulationClock().GetTick() >= changeTick;
                world.Frame(0.01f);
                const bool changed = world.World.GetSimulationClock().GetTick() >= changeTick;
                const bool built = drawBetweenSteps ? changed : changedBefore;
                EXPECT_EQ(hierarchy->GetTopologyBuildCount(), buildsBefore + (built ? 1u : 0u)) << "frame " << frame;
                if (drawBetweenSteps && changed)
                    EXPECT_NEAR(world.DrawnX(world.Plan.Spawned), world.DrawnX(root), kAdvanceTolerance)
                        << "frame " << frame;
            }
        }
    }
}

// (5) A tag added to a walking entity moves it to another archetype; the row is keyed by the entity, so the
// drawn advance stays even and nothing snaps.
TEST(StepPoseBlend, TagAddedToAWalkingEntityCausesNoSnap)
{
    StepPoseWorld world;
    const ECS::EntityHandle walker = world.Create({0.0, 0.0, 0.0});
    world.Plan.Moves = {{walker, kStepMeters}};
    world.Warm();
    world.Frame();

    float64 previous = world.DrawnX(walker);
    world.World.AddComponent(walker, WalkingTag{});
    world.World.ProcessCommands();
    ASSERT_TRUE(world.World.HasComponent<WalkingTag>(walker));
    for (int frame = 0; frame < 12; ++frame)
    {
        world.Frame();
        const float64 drawn = world.DrawnX(walker);
        EXPECT_NEAR(drawn - previous, kFrameAdvance240, kAdvanceTolerance) << "frame " << frame;
        previous = drawn;
    }
}

// A cut in a frame, as a camera cut or the release of a held item makes it, leaves the blend of what the steps move: a
// walker, and a walker under a root at rest, advance evenly also when each frame cuts them.
TEST(StepPoseBlend, CutTransformHistoryInAFrameKeepsTheBlendOfAWalkingEntity)
{
    StepPoseWorld world;
    const ECS::EntityHandle walker = world.Create({0.0, 0.0, 0.0});
    const ECS::EntityHandle root = world.Create({10.0, 0.0, 0.0});
    const ECS::EntityHandle child = world.Create({1.0, 0.0, 0.0}, root);
    world.Plan.Moves = {{walker, kStepMeters}, {child, kStepMeters}};
    world.Warm();
    world.Frame();

    float64 previousWalker = world.DrawnX(walker);
    float64 previousChild = world.DrawnX(child);
    for (int frame = 0; frame < 12; ++frame)
    {
        SCOPED_TRACE(frame);
        Components::CutTransformHistory(world.World, walker);
        Components::CutTransformHistory(world.World, root);
        world.Frame();
        const float64 drawnWalker = world.DrawnX(walker);
        const float64 drawnChild = world.DrawnX(child);
        EXPECT_NEAR(drawnWalker - previousWalker, kFrameAdvance240, kAdvanceTolerance);
        EXPECT_NEAR(drawnChild - previousChild, kFrameAdvance240, kAdvanceTolerance);
        previousWalker = drawnWalker;
        previousChild = drawnChild;
    }
}

// A frame puts a walker elsewhere and cuts it, and the same frame runs a step: the picture is between the new place and
// the pose after that step.
TEST(StepPoseBlend, CutTransformHistoryInAFrameBlendsTheNextStepFromTheNewPlace)
{
    StepPoseWorld world;
    const ECS::EntityHandle walker = world.Create({0.0, 0.0, 0.0});
    world.Plan.Moves = {{walker, kStepMeters}};
    world.Warm();

    world.World.GetComponentForWrite<Transform>(walker)->Position.X = 100.0;
    Components::CutTransformHistory(world.World, walker);
    world.Frame(6.0f * kFrame240);
    const ECS::SimulationClock& clock = world.World.GetSimulationClock();
    ASSERT_EQ(clock.GetStepsThisFrame(), 1u);
    ASSERT_NEAR(clock.GetAlpha(), 0.5f, 0.01f);
    EXPECT_NEAR(world.DrawnX(walker), 100.0 + clock.GetAlpha() * kStepMeters, kAdvanceTolerance);
}

// An entity destroyed in a step leaves the table before the blend: an entity created in its slot afterwards
// is drawn by the hierarchy at its own place.
TEST(StepPoseBlend, EntityDestroyedInAStepLeavesNoRowForItsSlot)
{
    StepPoseWorld world;
    const ECS::EntityHandle mover = world.Create({0.0, 0.0, 0.0});
    world.Plan.Moves = {{mover, kStepMeters}};
    world.Warm();
    world.Plan.DestroyTick = world.World.GetSimulationClock().GetTick() + 1;
    world.Plan.DestroyEntity = mover;
    for (int frame = 0; frame < 4; ++frame)
        world.Frame();
    ASSERT_FALSE(world.World.IsValid(mover));

    const ECS::EntityHandle reused = world.Create({5.0, 0.0, 0.0});
    ASSERT_EQ(reused.Index, mover.Index) << "the test needs the destroyed entity's slot";
    world.Frame();
    EXPECT_EQ(world.DrawnX(reused), 5.0);
}

// With the clock's DrawBetweenSteps off, the frame of the change drops every row, the next frame takes the
// step hooks away, so no row is visited, and the drawn pose is the simulated pose that the hierarchy composes.
TEST(StepPoseBlend, DialOffVisitsNoRowAndDrawsTheSimulatedPose)
{
    StepPoseWorld world;
    const ECS::EntityHandle mover = world.Create({0.0, 0.0, 0.0});
    world.Plan.Moves = {{mover, kStepMeters}};
    world.Warm();
    ASSERT_NE(world.World.GetStepHooks().EndStep, nullptr);

    world.World.GetSimulationClock().SetDrawBetweenSteps(false);
    world.Frame();
    world.Frame();
    EXPECT_EQ(world.World.GetStepHooks().EndStep, nullptr);
    EXPECT_EQ(world.World.GetStepHooks().Context, nullptr);
    for (int frame = 0; frame < 8; ++frame)
    {
        const float64 simulatedBefore = world.World.GetComponent<Transform>(mover)->Position.X;
        world.Frame();
        // The hierarchy runs before the frame's steps and draws the pose of the last step.
        EXPECT_EQ(world.DrawnX(mover), simulatedBefore) << "frame " << frame;
    }
}

// A kinematic body that a step moves stays with physics, whose sync reads its WorldTransform, so the table
// leaves every body out: the hierarchy draws the body at the pose of a whole step in every frame.
TEST(StepPoseBlend, AKinematicBodyThatAStepMovesIsDrawnAtTheLastStepPose)
{
    StepPoseWorld world;
    const ECS::EntityHandle platform = world.Create({0.0, 0.0, 0.0});
    world.World.AddComponent(platform, Components::PhysicsBody{});
    world.World.AddComponent(platform, Components::KinematicBody{});
    world.World.ProcessCommands();
    world.Plan.Moves = {{platform, kStepMeters}};
    world.Warm();

    for (int frame = 0; frame < 12; ++frame)
    {
        world.Frame();
        EXPECT_TRUE(IsWholeSteps(world.DrawnX(platform))) << "frame " << frame << ": " << world.DrawnX(platform);
    }
    EXPECT_GT(world.DrawnX(platform), 0.0);
}

// A walking entity that gains a body leaves the table in the next frame, drawn at its Transform, which the
// physics writeback writes from then on. No frame draws it between two steps.
TEST(StepPoseBlend, AWalkingEntityThatGainsABodyLeavesTheTableAtItsTransform)
{
    StepPoseWorld world;
    const ECS::EntityHandle walker = world.Create({0.0, 0.0, 0.0});
    world.Plan.Moves = {{walker, kStepMeters}};
    world.Warm();
    bool between = false;
    for (int frame = 0; frame < 4 && !between; ++frame)
    {
        world.Frame();
        between = !IsWholeSteps(world.DrawnX(walker));
    }
    ASSERT_TRUE(between) << "the walker is drawn between two steps";

    world.World.AddComponent(walker, Components::PhysicsBody{});
    world.World.ProcessCommands();
    for (int frame = 0; frame < 12; ++frame)
    {
        world.Frame();
        EXPECT_TRUE(IsWholeSteps(world.DrawnX(walker))) << "frame " << frame << ": " << world.DrawnX(walker);
    }
}

// Two step systems of one wave snap their own entities at the same tick, on the workers of a pool: each
// entity is drawn at its new place in the frame of that step.
TEST(StepPoseBlend, TwoStepSystemsOfOneWaveSnapAtTheSameTick)
{
    constexpr size_t kPerSnapper = 64;
    JobSystem::WorkStealingThreadPool pool(4);
    ECS::World world(&pool);
    ECS::SystemManager systems(&pool);
    StepPlan plan;
    uint64 teleportTick = 0;
    std::vector<ECS::EntityHandle> first;
    std::vector<ECS::EntityHandle> second;
    ECS::SystemScheduleBuilder builder;
    Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
    builder.Add<StepMover>("StepMover", ECS::SystemPhase::Early, 0, {"TransformHierarchy"}, &plan);
    builder.Add<TeleportSnapper>("SnapperA", ECS::SystemPhase::Early, 0, {"StepMover"}, "SnapperA", &first,
                                 &teleportTick, 100.0);
    builder.Add<TeleportSnapper>("SnapperB", ECS::SystemPhase::Early, 0, {"StepMover"}, "SnapperB", &second,
                                 &teleportTick, 200.0);
    builder.BuildAndRegisterWithWaves(systems);

    for (size_t index = 0; index < kPerSnapper; ++index)
    {
        ECS::Entity a = world.Create();
        a.Set(Transform{});
        a.Set(SnapperATag{});
        first.push_back(a.GetHandle());
        ECS::Entity b = world.Create();
        b.Set(Transform{});
        b.Set(SnapperBTag{});
        second.push_back(b.GetHandle());
        plan.Moves.push_back({a.GetHandle(), kStepMeters});
        plan.Moves.push_back({b.GetHandle(), kStepMeters});
    }
    world.ProcessCommands();
    for (int frame = 0; frame < 10; ++frame)
        systems.Update(world, kFrame240);

    teleportTick = world.GetSimulationClock().GetTick() + 1;
    while (world.GetSimulationClock().GetTick() < teleportTick)
        systems.Update(world, kFrame240);
    for (const ECS::EntityHandle entity : first)
        EXPECT_EQ(world.GetComponent<WorldTransform>(entity)->Position.X, 100.0);
    for (const ECS::EntityHandle entity : second)
        EXPECT_EQ(world.GetComponent<WorldTransform>(entity)->Position.X, 200.0);
}

// An entity that a step and a frame system both move is drawn unblended: each frame draws the frame's move
// at once, and the steps' moves show as whole steps.
TEST(StepPoseBlend, AnEntityMovedInBothCadencesIsDrawnUnblended)
{
    StepPoseWorld world;
    const ECS::EntityHandle mover = world.Create({0.0, 0.0, 0.0});
    world.Plan.Moves = {{mover, kStepMeters}};
    world.FrameMoved = {mover};
    world.Warm();

    for (int frame = 0; frame < 16; ++frame)
    {
        world.Frame();
        const WorldTransform& drawn = world.Drawn(mover);
        EXPECT_EQ(drawn.Position.Z, world.World.GetComponent<Transform>(mover)->Position.Z) << "frame " << frame;
        EXPECT_TRUE(IsWholeSteps(drawn.Position.X)) << "frame " << frame << ": " << drawn.Position.X;
    }
}

namespace
{

// A Simulation system that reads one entity's WorldTransform at each step.
class StepWorldPoseReader : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    StepWorldPoseReader(const ECS::EntityHandle* entity, std::vector<float64>* reads)
        : m_Entity(entity), m_Reads(reads)
    {
    }
    const char* GetName() const override { return "StepWorldPoseReader"; }
    void Update(ECS::World& world, float32) override
    {
        if (m_Entity->IsValid())
            m_Reads->push_back(world.GetComponent<WorldTransform>(*m_Entity)->Position.X);
    }

private:
    const ECS::EntityHandle* m_Entity;
    std::vector<float64>* m_Reads;
};

// The hierarchy with the step pose blend, the mover and a reader after it, at 240 frames a second.
struct StepReadWorld
{
    ECS::World World{nullptr};
    ECS::SystemManager Systems;
    StepPlan Plan;
    ECS::EntityHandle Read;
    std::vector<float64> Reads;

    StepReadWorld()
    {
        ECS::SystemScheduleBuilder builder;
        Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
        builder.Add<StepMover>("StepMover", ECS::SystemPhase::Early, 0, {"TransformHierarchy"}, &Plan);
        builder.Add<StepWorldPoseReader>("StepWorldPoseReader", ECS::SystemPhase::Early, 1, {"StepMover"}, &Read,
                                         &Reads);
        builder.BuildAndRegisterWithWaves(Systems);
    }

    ECS::EntityHandle Create(const Mathematics::WorldPosition& position, ECS::EntityHandle parent = {})
    {
        ECS::Entity entity = World.Create();
        Transform transform;
        transform.Position = position;
        entity.Set(transform);
        if (parent.IsValid())
            entity.Set(Parent{parent});
        World.ProcessCommands();
        return entity.GetHandle();
    }

    // Runs 64 frames and expects each step after the first four to read the pose of a whole step.
    void ExpectWholeStepReads()
    {
        for (int frame = 0; frame < 64; ++frame)
            Systems.Update(World, kFrame240);
        ASSERT_GT(Reads.size(), 12u);
        for (size_t index = 4; index < Reads.size(); ++index)
            EXPECT_TRUE(IsWholeSteps(Reads[index])) << "step read " << index << ": " << Reads[index];
    }
};

} // namespace

// A step reads the WorldTransform of a mover with no child, and of a mover with one, at their simulated pose.
TEST(StepPoseBlend, AStepReadsTheSimulatedWorldPoseOfAMover)
{
    for (const bool withChild : {false, true})
    {
        SCOPED_TRACE(withChild ? "with a child" : "no child");
        StepReadWorld world;
        const ECS::EntityHandle mover = world.Create({0.0, 0.0, 0.0});
        if (withChild)
            world.Create({0.0, 1.0, 0.0}, mover);
        world.Read = mover;
        world.Plan.Moves = {{mover, kStepMeters}};
        world.ExpectWholeStepReads();
    }
}

// A step reads the WorldTransform of the child of a moving child row at its simulated pose.
TEST(StepPoseBlend, AStepReadsTheSimulatedWorldPoseOfAGrandchildUnderAMovingChild)
{
    StepReadWorld world;
    const ECS::EntityHandle parent = world.Create({0.0, 0.0, 0.0});
    const ECS::EntityHandle child = world.Create({0.0, 0.0, 0.0}, parent);
    world.Read = world.Create({0.0, 1.0, 0.0}, child);
    world.Plan.Moves = {{child, kStepMeters}};
    world.ExpectWholeStepReads();
}

// A step reads the WorldTransform of a moving child row with no child of its own at its simulated pose.
TEST(StepPoseBlend, AStepReadsTheSimulatedWorldPoseOfAChildlessMovingChild)
{
    StepReadWorld world;
    const ECS::EntityHandle parent = world.Create({0.0, 0.0, 0.0});
    world.Read = world.Create({0.0, 0.0, 0.0}, parent);
    world.Plan.Moves = {{world.Read, kStepMeters}};
    world.ExpectWholeStepReads();
}

// A cut in the first of two steps of a frame places a child of its root for the second step. It writes no pose of a
// body: the kinematic sync of physics takes a new WorldTransform as a move. An agent needs the write, also with a body.
TEST(StepPoseBlend, ACutInAStepLeavesTheWorldPoseOfABodyToPhysics)
{
    for (const auto& [body, agent] : {std::pair{false, false}, {true, false}, {false, true}, {true, true}})
    {
        SCOPED_TRACE(body ? "a body" : "no body");
        SCOPED_TRACE(agent ? "an agent" : "no agent");
        StepReadWorld world;
        const ECS::EntityHandle root = world.Create({0.0, 0.0, 0.0});
        world.Read = world.Create({1.0, 0.0, 0.0}, root);
        if (body)
        {
            world.World.AddComponent(world.Read, Components::PhysicsBody{});
            world.World.AddComponent(world.Read, Components::KinematicBody{});
        }
        if (agent)
            world.World.AddComponent(world.Read, Components::NavigationAgentState{});
        world.World.ProcessCommands();
        for (int frame = 0; frame < 8; ++frame)
            world.Systems.Update(world.World, kFrame240);
        world.Plan.CutTick = world.World.GetSimulationClock().GetTick() + 1;
        world.Plan.CutRoot = root;
        world.Plan.CutX = 100.0;
        world.Reads.clear();
        world.Systems.Update(world.World, 2.0f / 60.0f);
        ASSERT_EQ(world.Reads.size(), 2u);
        EXPECT_EQ(world.Reads[0], 1.0) << "the cut applies at the end of its step";
        EXPECT_EQ(world.Reads[1], body && !agent ? 1.0 : 101.0);
    }
}

// In the frame that turns the dial off or on, and after it, a step reads a mover at its simulated pose.
TEST(StepPoseBlend, AStepReadsTheSimulatedPoseInTheFrameThatTurnsTheDial)
{
    for (const bool turnOff : {true, false})
    {
        for (int offset = 0; offset < 4; ++offset)
        {
            SCOPED_TRACE(testing::Message() << (turnOff ? "off" : "on") << ", offset " << offset);
            StepReadWorld world;
            world.World.GetSimulationClock().SetDrawBetweenSteps(turnOff);
            const ECS::EntityHandle mover = world.Create({0.0, 0.0, 0.0});
            world.Read = mover;
            world.Plan.Moves = {{mover, kStepMeters}};
            for (int frame = 0; frame < 40 + offset; ++frame)
                world.Systems.Update(world.World, kFrame240);
            const size_t first = world.Reads.size();
            world.World.GetSimulationClock().SetDrawBetweenSteps(!turnOff);
            world.Systems.Update(world.World, 1.0f / 60.0f);
            for (int frame = 0; frame < 8; ++frame)
                world.Systems.Update(world.World, kFrame240);
            ASSERT_GT(world.Reads.size(), first + 2);
            for (size_t index = first; index < world.Reads.size(); ++index)
                EXPECT_TRUE(IsWholeSteps(world.Reads[index])) << "step read " << index << ": " << world.Reads[index];
        }
    }
}

// A moving child with no child of its own that stops rests at its Transform.
TEST(StepPoseBlend, AChildlessMovingChildThatStopsRestsAtItsTransform)
{
    StepPoseWorld world;
    const ECS::EntityHandle parent = world.Create({0.0, 0.0, 0.0});
    const ECS::EntityHandle child = world.Create({1.0, 0.0, 0.0}, parent);
    world.Plan.Moves = {{child, kStepMeters}};
    world.Warm();
    world.Frame();
    world.Frame();
    world.Plan.Moves.clear();
    for (int frame = 0; frame < 12; ++frame)
        world.Frame();
    EXPECT_NEAR(world.DrawnX(child), world.World.GetComponent<Transform>(child)->Position.X, kAdvanceTolerance);
}

namespace
{

// A Simulation system that moves one entity by a step at each tick up to and including StopTick.
class MoverUpToATick : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    MoverUpToATick(const ECS::EntityHandle* entity, const uint64* stopTick) : m_Entity(entity), m_StopTick(stopTick)
    {
    }
    const char* GetName() const override { return "MoverUpToATick"; }
    void Update(ECS::World& world, float32) override
    {
        if (world.GetSimulationClock().GetTick() > *m_StopTick)
            return;
        if (Transform* transform = world.GetComponentForWrite<Transform>(*m_Entity))
            transform->Position.X += kStepMeters;
    }

private:
    const ECS::EntityHandle* m_Entity;
    const uint64* m_StopTick;
};

} // namespace

// A child with no child of its own that moves in the first step of a frame and holds in the second is drawn at its
// Transform in that frame.
TEST(StepPoseBlend, AChildThatMovesInTheFirstStepOfAFrameAndHoldsInTheSecondIsDrawnAtItsTransform)
{
    ECS::World world(nullptr);
    ECS::SystemManager systems;
    ECS::EntityHandle child;
    uint64 stopTick = ~0ull;
    ECS::SystemScheduleBuilder builder;
    Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
    builder.Add<MoverUpToATick>("MoverUpToATick", ECS::SystemPhase::Early, 0, {"TransformHierarchy"}, &child,
                                &stopTick);
    builder.BuildAndRegisterWithWaves(systems);
    ECS::Entity parent = world.Create();
    parent.Set(Transform{});
    world.ProcessCommands();
    ECS::Entity entity = world.Create();
    entity.Set(Transform{});
    entity.Set(Parent{parent.GetHandle()});
    world.ProcessCommands();
    child = entity.GetHandle();
    for (int frame = 0; frame < 40; ++frame)
        systems.Update(world, kFrame240);
    stopTick = world.GetSimulationClock().GetTick() + 1;
    systems.Update(world, 1.0f / 30.0f);
    ASSERT_GE(world.GetSimulationClock().GetStepsThisFrame(), 2u);
    EXPECT_NEAR(world.GetComponent<WorldTransform>(child)->Position.X,
                world.GetComponent<Transform>(child)->Position.X, kAdvanceTolerance);
}

namespace
{

void DoNothingAtEndStep(ECS::World&, void*) {}

} // namespace

// Over another owner's step hooks the blend installs nothing, says so once, and the frames draw the simulated
// poses.
TEST(StepPoseBlend, OverAnotherOwnersStepHooksTheBlendDrawsTheSimulatedPoses)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
    StepPoseWorld world;
    ECS::World::StepHooks recorder;
    recorder.Context = std::make_shared<int>(0);
    recorder.EndStep = &DoNothingAtEndStep;
    recorder.Owner = "ReplayRecorder";
    ASSERT_TRUE(world.World.SetStepHooks(recorder));
    const ECS::EntityHandle mover = world.Create({0.0, 0.0, 0.0});
    world.Plan.Moves = {{mover, kStepMeters}};

    for (int frame = 0; frame < 24; ++frame)
    {
        world.Frame();
        EXPECT_TRUE(IsWholeSteps(world.DrawnX(mover))) << "frame " << frame << ": " << world.DrawnX(mover);
    }
    EXPECT_EQ(world.World.GetStepHooks().Context, recorder.Context);
    Logger::Log::Flush();
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find("belong to 'ReplayRecorder'"), std::string::npos) << lines[0];
}
