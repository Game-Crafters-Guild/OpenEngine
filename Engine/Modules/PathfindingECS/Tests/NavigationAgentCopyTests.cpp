// A copy of a walking agent (Scene::CopyEntitySubtrees): it has the order of the original and nothing that navigation
// holds for the original, so neither one steers, stops or frees the other.

#include "NavigationTestSurfaces.h"

#include "Components/Navigation/NavigationAgent.h"
#include "Components/Transform.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Pathfinding/NavigationWorld.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PathfindingECS/Navigation.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/Systems/NavigationMovementSystem.h"
#include "PathfindingECS/Systems/NavigationPathfindingSystem.h"
#include "PathfindingECS/Systems/NavigationSurfaceSystem.h"
#include "PathfindingECS/Systems/NavigationWorldHooks.h"
#include "Scene/EntityCopy.h"

#include <gtest/gtest.h>

#include <array>
#include <memory>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::PathfindingECS;
using Navigation::AgentState;

namespace
{

constexpr float32 kDt = 1.0f / 60.0f;
constexpr float32 kAgentRadius = 0.5f;
constexpr float32 kSurfaceExtent = 16.0f;
// Steps of a walk before the copy: the agent is in the crowd and on its way.
constexpr int32 kStepsBeforeCopy = 60;
// Steps in which each walk of these tests, at most 25 m, ends.
constexpr int32 kStepsOfAWalk = 1500;
// Meters: an agent that arrived stands this near its goal.
constexpr float64 kArrivedWithin = 0.5;
const Mathematics::WorldPosition kStart{-10.0, 0.0, -5.0};
const Mathematics::WorldPosition kGoal{10.0, 0.0, -5.0};

class NavigationAgentCopyTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        NavigationService::Initialize();
        m_World = std::make_unique<ECS::World>();
        RegisterNavigationWorldHooks(*m_World);
        m_Surfaces = std::make_unique<NavigationSurfaceSystem>();
        m_Paths = std::make_unique<NavigationPathfindingSystem>();
        m_Movement = std::make_unique<NavigationMovementSystem>();
    }

    void TearDown() override
    {
        m_Movement.reset();
        m_Paths.reset();
        m_Surfaces.reset();
        m_World.reset();
        ECS::ComponentRegistry::Clear();
        NavigationService::Shutdown();
    }

    // An agent at `place` that walks to `goal`.
    ECS::EntityHandle CreateWalker(const Mathematics::WorldPosition& place, const Mathematics::WorldPosition& goal)
    {
        ECS::Entity entity = m_World->Create();
        Components::NavigationAgent agent{};
        agent.ReplanInterval = 0.0f;
        agent.Radius = kAgentRadius;
        entity.Set(agent);
        entity.Set(Components::Transform{});
        Components::WorldTransform placed{};
        placed.Version = 1u;
        entity.Set(placed);
        m_World->ProcessCommands();
        MoveTo(entity.GetHandle(), place);
        EXPECT_TRUE(Navigation::SetDestination(*m_World, entity.GetHandle(), goal));
        return entity.GetHandle();
    }

    // Moves the entity as a game does; the test runs no TransformHierarchySystem, so it writes both transforms.
    void MoveTo(ECS::EntityHandle entity, const Mathematics::WorldPosition& place)
    {
        m_World->GetComponentForWrite<Components::Transform>(entity)->Position = place;
        m_World->GetComponentForWrite<Components::WorldTransform>(entity)->Position = place;
    }

    void Step(int32 count)
    {
        for (int32 step = 0; step < count; ++step)
        {
            m_Surfaces->Update(*m_World, kDt);
            m_Paths->Update(*m_World, kDt);
            m_Movement->Update(*m_World, kDt);
            m_World->ProcessCommands();
        }
    }

    const Components::NavigationAgentState& StateOf(ECS::EntityHandle agent) const
    {
        return *m_World->GetComponent<Components::NavigationAgentState>(agent);
    }

    void ExpectArrivedAt(ECS::EntityHandle agent, const Mathematics::WorldPosition& goal, const char* who)
    {
        const Navigation::AgentStatus status = Navigation::GetStatus(*m_World, agent);
        EXPECT_EQ(status.State, AgentState::Arrived) << who << ": " << Navigation::FormatAgentStatus(status);
        EXPECT_LE(Testing::DistanceAcross(StateOf(agent).StepPosition, goal), kArrivedWithin) << who;
    }

    std::unique_ptr<ECS::World> m_World;
    std::unique_ptr<NavigationSurfaceSystem> m_Surfaces;
    std::unique_ptr<NavigationPathfindingSystem> m_Paths;
    std::unique_ptr<NavigationMovementSystem> m_Movement;
};

} // namespace

TEST_F(NavigationAgentCopyTest, ACopyOfAWalkerHasItsOrderAndNothingThatNavigationHoldsForIt)
{
    Testing::CreateFlatGridSurface(*m_World, 32, 32, 1.0f);
    const ECS::EntityHandle walker = CreateWalker({2.0, 0.0, 2.0}, {28.0, 0.0, 20.0});
    Step(kStepsBeforeCopy);
    const Components::NavigationAgentState before = StateOf(walker);
    ASSERT_NE(before.PathGeneration, 0u) << "setup: the walker has no path";
    ASSERT_NE(before.CellReservationOwner, 0u) << "setup: the walker holds no cell";

    const std::vector<ECS::EntityHandle> copies = Scene::CopyEntitySubtrees(*m_World, std::array{walker});

    ASSERT_EQ(copies.size(), 1u);
    const Components::NavigationAgentState& copied = StateOf(copies[0]);
    EXPECT_TRUE(copied.HasDestination);
    EXPECT_EQ(copied.Destination, before.Destination);
    EXPECT_EQ(copied.Order, before.Order) << "a task of the copied agent waits for the end of this order";
    EXPECT_EQ(copied.Status, Pathfinding::PathStatus::Pending);
    EXPECT_EQ(copied.PathGeneration, 0u);
    EXPECT_EQ(copied.CellReservationOwner, 0u);
    EXPECT_LT(copied.CrowdAgentHandle, 0);
    EXPECT_EQ(StateOf(walker).PathGeneration, before.PathGeneration) << "the original changed";
}

// Two agents with one place in the crowd stand in one place, and an order to one steers the other.
TEST_F(NavigationAgentCopyTest, AWalkerAndItsCopyEachWalkToTheirOwnGoal)
{
    ECS::Entity surface = Testing::CreateFlatMeshSurface(*m_World, kSurfaceExtent);
    const ECS::EntityHandle walker = CreateWalker(kStart, kGoal);
    Step(kStepsBeforeCopy);
    ASSERT_GE(StateOf(walker).CrowdAgentHandle, 0) << "setup: the walker is not in the crowd";

    const std::vector<ECS::EntityHandle> copies = Scene::CopyEntitySubtrees(*m_World, std::array{walker});
    ASSERT_EQ(copies.size(), 1u);
    MoveTo(copies[0], {-10.0, 0.0, 5.0});
    Step(2);
    const Pathfinding::CrowdManager* crowd = NavigationService::Get().GetCrowd(Testing::SurfaceMap(*m_World, surface));
    ASSERT_NE(crowd, nullptr);
    EXPECT_EQ(crowd->GetAgentCount(), 2u);
    const Mathematics::WorldPosition goalOfTheCopy{10.0, 0.0, 8.0};
    ASSERT_TRUE(Navigation::SetDestination(*m_World, copies[0], goalOfTheCopy));
    Step(kStepsOfAWalk);

    ExpectArrivedAt(walker, kGoal, "the original");
    ExpectArrivedAt(copies[0], goalOfTheCopy, "the copy");
}

// The place that an ended copy took out of the crowd goes to the next agent that joins it, which then carries the
// original along.
TEST_F(NavigationAgentCopyTest, TheEndOfACopyAndARefusedCopyLeaveTheOriginalOnItsWay)
{
    for (const bool refused : {false, true})
    {
        SCOPED_TRACE(refused ? "a refused copy" : "the end of a copy");
        ECS::Entity surface = Testing::CreateFlatMeshSurface(*m_World, kSurfaceExtent);
        const ECS::EntityHandle walker = CreateWalker(kStart, kGoal);
        const ECS::EntityHandle other = CreateWalker({-10.0, 0.0, 0.0}, {10.0, 0.0, 0.0});
        Step(kStepsBeforeCopy);
        ASSERT_GE(StateOf(walker).CrowdAgentHandle, 0) << "setup: the walker is not in the crowd";

        if (refused)
        {
            const ECS::EntityHandle gone = m_World->CreateEntity();
            m_World->DestroyEntityImmediate(gone);
            EXPECT_TRUE(Scene::CopyEntitySubtrees(*m_World, std::array{walker, gone}).empty());
        }
        else
        {
            const std::vector<ECS::EntityHandle> copies = Scene::CopyEntitySubtrees(*m_World, std::array{walker});
            ASSERT_EQ(copies.size(), 1u);
            m_World->DestroyEntityImmediate(copies[0]);
        }
        const Mathematics::WorldPosition lateGoal{-10.0, 0.0, 12.0};
        const ECS::EntityHandle late = CreateWalker({-10.0, 0.0, 8.0}, lateGoal);
        Step(2);
        const Pathfinding::CrowdManager* crowd =
            NavigationService::Get().GetCrowd(Testing::SurfaceMap(*m_World, surface));
        ASSERT_NE(crowd, nullptr);
        EXPECT_EQ(crowd->GetAgentCount(), 3u);
        Step(kStepsOfAWalk);

        ExpectArrivedAt(walker, kGoal, "the original");
        ExpectArrivedAt(other, {10.0, 0.0, 0.0}, "the other agent");
        ExpectArrivedAt(late, lateGoal, "the agent that joined later");
        m_World->Clear();
    }
}
