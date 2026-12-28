#include "NavigationTestSurfaces.h"

#include "Components/Navigation/NavigationAgent.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Components/Transform.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Quaternion.h"
#include "Memory/AllocationCountScope.h"
#include "Pathfinding/NavigationWorld.h"
#include "Pathfinding/ObstacleAvoidance.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PathfindingECS/Navigation.h"
#include "PathfindingECS/NavigationScriptApi.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/Systems/NavigationMovementSystem.h"
#include "PathfindingECS/Systems/NavigationPathfindingSystem.h"
#include "PathfindingECS/Systems/NavigationSurfaceSystem.h"
#include "PathfindingECS/Systems/NavigationWorldHooks.h"
#include "Systems/Navigation/NavigationAgentReservations.h"
#include "Systems/Navigation/NavigationMeshMakeWay.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <ostream>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::PathfindingECS;
using Navigation::AgentState;

namespace
{

constexpr float32 kDt = 1.0f / 60.0f;
constexpr float32 kAgentRadius = 0.5f;
// The pocket: two side walls from x = -8 to x = 0 and a back wall at x = -8, open to +X.
constexpr float32 kWallHalfThickness = 0.25f;
constexpr float32 kPocketHalfLength = 4.0f;
constexpr float64 kWalkerStartX = -6.5;
// The standing agent stands 0.8 m inside the pocket's mouth, on its middle line.
constexpr float64 kMouthX = -0.8;
constexpr float64 kGoalX = 12.0;
// Degrees about +Y: the standing agent faces into the pocket.
constexpr float32 kStanderFacingDegrees = -90.0f;
// Seconds that a make-way may add to the walker's way out of the pocket with nobody in the mouth: the walker
// stands at most kBlockedRetrySeconds before the decision, the agent in the mouth walks out of the way, the walker
// walks round it.
constexpr float64 kMakeWayDelaySeconds = 5.0;
// Meters and radians: the standing agent is back at its place and its facing within these.
constexpr float64 kHomeTolerance = 0.02;
constexpr float32 kYawTolerance = 1.0e-3f;
// Seconds: a make-way ends this soon after its walker has gone past (HasGoneBy): the pass runs in each step of it.
constexpr float64 kGoneByEndSeconds = 0.5;
// Meters per second squared: a walker this slow to reach a quarter of its speed stands by the crowd's count for its
// first seconds (CrowdManager::GetAgentStalledSeconds), with nothing in its way.
constexpr float32 kSlowAcceleration = 0.2f;
// Meters: the lanes of walkers on open ground, farther apart than two radii.
constexpr float64 kFirstLaneZ = -12.0;
constexpr float64 kLaneSpacing = 1.6;
// Seconds after the order by which a held walker reads why it is held: it walks about 2 s up to the agent in the
// mouth, slowed by its avoidance, and stands kBlockedRetrySeconds there.
constexpr float64 kHeldReasonSeconds = 4.0;

enum class Stander : uint8
{
    None,
    Idle,
    Arrived,
};

struct PocketCase
{
    float32 Width = 2.4f;
    Stander Kind = Stander::Idle;
    Components::NavigationGridBody Body = Components::NavigationGridBody::StepsAside;
    Mathematics::WorldPosition Goal{kGoalX, 0.0, 0.0};
    float64 Seconds = 40.0;
};

std::ostream& operator<<(std::ostream& out, const PocketCase& pocket)
{
    constexpr std::array<const char*, 3> kKinds = {"nobody", "idle", "arrived"};
    return out << pocket.Width << " m, " << kKinds[static_cast<int>(pocket.Kind)];
}

struct PocketOutcome
{
    // Seconds from the order to the walker's arrival; negative when it did not arrive.
    float64 ArrivedSeconds = -1.0;
    // The standing agent: how far it went from its place, where it ended, and how far its facing ends from its own.
    float64 FarthestFromHome = 0.0;
    float64 EndFromHome = 0.0;
    float32 EndYawError = 0.0f;
    // Steps in which the standing agent's status was not Idle or Arrived.
    int32 StatusChanges = 0;
    // Make-ways that the standing agent started.
    int32 MakeWays = 0;
    // The nearest that the standing agent came to the walker's goal while it made way, where it stood or walked, and
    // the nearest that its place aside (its CrowdGoal) lay to that goal.
    float64 NearestToGoal = 1.0e9;
    // Seconds after the order: the first step after a make-way started in which the walker stood past the place of the
    // agent in the mouth, beyond their two radii from it; and the first step after which it had ended. Negative: none.
    float64 PassedSeconds = -1.0;
    float64 MakeWayEndSeconds = -1.0;
    // The first second after the order at which the walker read Waiting with a reason, or negative; and its last status.
    float64 HeldReasonSeconds = -1.0;
    Navigation::AgentStatus WalkerEnd;
};

class NavigationMeshMakeWayTest : public ::testing::Test
{
protected:
    void SetUp() override { StartWorld(); }

    void TearDown() override { StopWorld(); }

    void StartWorld()
    {
        NavigationService::Initialize();
        world = std::make_unique<ECS::World>();
        RegisterNavigationWorldHooks(*world);
        surfaces = std::make_unique<NavigationSurfaceSystem>();
        paths = std::make_unique<NavigationPathfindingSystem>();
        movement = std::make_unique<NavigationMovementSystem>();
    }

    void StopWorld()
    {
        movement.reset();
        paths.reset();
        surfaces.reset();
        world.reset();
        ECS::ComponentRegistry::Clear();
        NavigationService::Shutdown();
    }

    ECS::Entity CreateAgent(float64 x, float64 z)
    {
        auto entity = world->Create();
        Components::NavigationAgent agent{};
        agent.ReplanInterval = 0.0f;
        agent.Radius = kAgentRadius;
        entity.Set(agent);
        Components::Transform transform{};
        transform.Position = Mathematics::WorldPosition{x, 0.0, z};
        entity.Set(transform);
        Components::WorldTransform placed{};
        placed.Position = transform.Position;
        placed.Version = 1u;
        entity.Set(placed);
        world->ProcessCommands();
        return entity;
    }

    // Turns the agent to `degrees` about +Y in both of its transforms, as a game does.
    void FaceAgent(ECS::Entity& agent, float32 degrees)
    {
        const Mathematics::Quaternion turn = Mathematics::Quaternion::FromAxisAngle(
            Mathematics::Vector3{0.0f, 1.0f, 0.0f}, Mathematics::ToRadians(degrees));
        auto* transform = agent.GetForWrite<Components::Transform>();
        transform->Basis =
            Components::Transform::FromTRS(transform->Position, turn, Mathematics::Vector3{1.0f, 1.0f, 1.0f}).Basis;
        agent.GetForWrite<Components::WorldTransform>()->Basis = transform->Basis;
        world->ProcessCommands();
    }

    // A static box collider 2 m tall of half size (halfX, halfZ) on the ground about (x, z).
    void CreateWall(float32 x, float32 z, float32 halfX, float32 halfZ)
    {
        Testing::CreateTurnedBox(*world, x, 1.0f, z, halfX, 1.0f, halfZ, 1.0f, 0.0f);
        world->ProcessCommands();
    }

    // A pocket `width` meters wide between its walls, from x = -8 to its mouth at x = 0, on a baked mesh surface
    // 16 m on each side of the origin.
    void CreatePocket(float32 width)
    {
        const float32 sideZ = 0.5f * width + kWallHalfThickness;
        CreateWall(-kPocketHalfLength, sideZ, kPocketHalfLength, kWallHalfThickness);
        CreateWall(-kPocketHalfLength, -sideZ, kPocketHalfLength, kWallHalfThickness);
        CreateWall(-2.0f * kPocketHalfLength - kWallHalfThickness, 0.0f, kWallHalfThickness,
                   sideZ + kWallHalfThickness);
        Testing::CreateFlatMeshSurface(*world, 16.0f);
    }

    // One simulation step of the module, in the schedule's order: surfaces, paths, movement.
    void Step()
    {
        surfaces->Update(*world, kDt);
        paths->Update(*world, kDt);
        movement->Update(*world, kDt);
        world->ProcessCommands();
    }

    Navigation::AgentStatus StatusOf(ECS::Entity& agent) { return Navigation::GetStatus(*world, agent.GetHandle()); }

    static const Components::NavigationAgentState& StateOf(ECS::Entity& agent)
    {
        return *agent.Get<Components::NavigationAgentState>();
    }

    // A walker in the pocket ordered to `pocket.Goal`, past the agent that stands in the mouth, in a new world. The
    // run ends `pocket.Seconds` after the order, or 1 s after the walker arrived and the standing agent has no home.
    PocketOutcome RunPocket(const PocketCase& pocket)
    {
        StopWorld();
        StartWorld();
        CreatePocket(pocket.Width);
        PocketOutcome outcome;
        std::optional<ECS::Entity> stander;
        if (pocket.Kind != Stander::None)
        {
            stander = CreateAgent(kMouthX, 0.0);
            stander->GetForWrite<Components::NavigationAgent>()->GridBody = pocket.Body;
            FaceAgent(*stander, kStanderFacingDegrees);
            if (pocket.Kind == Stander::Arrived)
            {
                EXPECT_TRUE(Navigation::SetDestination(*world, stander->GetHandle(), {kMouthX, 0.0, 0.0}));
                for (int32 frame = 0; frame < 120 && StatusOf(*stander).State != AgentState::Arrived; ++frame)
                    Step();
                EXPECT_EQ(StatusOf(*stander).State, AgentState::Arrived) << "the agent in the mouth did not arrive";
            }
        }
        auto walker = CreateAgent(kWalkerStartX, 0.0);
        Step();
        const AgentState standing = pocket.Kind == Stander::Arrived ? AgentState::Arrived : AgentState::Idle;
        const Mathematics::WorldPosition home =
            pocket.Kind != Stander::None ? Testing::SimulatedPosition(*stander) : Mathematics::WorldPosition{};
        const float32 homeYaw = pocket.Kind != Stander::None ? StateOf(*stander).StepYaw : 0.0f;

        EXPECT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), pocket.Goal));
        const int32 frames = static_cast<int32>(pocket.Seconds / kDt);
        uint32 madeWayFor = 0;
        int32 settled = 0;
        for (int32 frame = 1; frame <= frames && settled < 60; ++frame)
        {
            Step();
            const float64 seconds = static_cast<float64>(frame) * kDt;
            const Navigation::AgentStatus walkerStatus = StatusOf(walker);
            if (walkerStatus.State == AgentState::Arrived && outcome.ArrivedSeconds < 0.0)
                outcome.ArrivedSeconds = seconds;
            if (walkerStatus.State == AgentState::Waiting && walkerStatus.Reason != Navigation::StatusReason::None &&
                outcome.HeldReasonSeconds < 0.0)
                outcome.HeldReasonSeconds = seconds;
            bool standerSettled = true;
            if (pocket.Kind != Stander::None)
            {
                const Components::NavigationAgentState& state = StateOf(*stander);
                const Mathematics::WorldPosition place = Testing::SimulatedPosition(*stander);
                outcome.FarthestFromHome = std::max(outcome.FarthestFromHome, Testing::DistanceAcross(place, home));
                outcome.StatusChanges += StatusOf(*stander).State != standing ? 1 : 0;
                outcome.MakeWays += state.MakeWayFor != 0 && state.MakeWayFor != madeWayFor ? 1 : 0;
                if (madeWayFor != 0 && state.MakeWayFor == 0 && outcome.MakeWayEndSeconds < 0.0)
                    outcome.MakeWayEndSeconds = seconds;
                madeWayFor = state.MakeWayFor;
                if (state.MakeWayFor != 0)
                    outcome.NearestToGoal = std::min({outcome.NearestToGoal, Testing::DistanceAcross(place, pocket.Goal),
                                                      Testing::DistanceAcross(state.CrowdGoal, pocket.Goal)});
                const Mathematics::WorldPosition walkerAt = Testing::SimulatedPosition(walker);
                if (outcome.MakeWays > 0 && outcome.PassedSeconds < 0.0 && walkerAt.X > home.X &&
                    Testing::DistanceAcross(walkerAt, home) > 2.0 * kAgentRadius)
                    outcome.PassedSeconds = seconds;
                standerSettled = state.MakeWayFor == 0 && state.MakeWayDepth == 0;
            }
            settled = outcome.ArrivedSeconds >= 0.0 && standerSettled ? settled + 1 : 0;
        }
        outcome.WalkerEnd = StatusOf(walker);
        if (pocket.Kind != Stander::None)
        {
            outcome.EndFromHome = Testing::DistanceAcross(Testing::SimulatedPosition(*stander), home);
            outcome.EndYawError = std::abs(Mathematics::SignedAngleDifference(StateOf(*stander).StepYaw, homeYaw));
        }
        RecordProperty("arrived_ms", static_cast<int>(outcome.ArrivedSeconds * 1000.0));
        RecordProperty("make_ways", outcome.MakeWays);
        RecordProperty("stander_farthest_mm", static_cast<int>(outcome.FarthestFromHome * 1000.0));
        RecordProperty("stander_end_mm", static_cast<int>(outcome.EndFromHome * 1000.0));
        return outcome;
    }

    // The walker's time out of the pocket with nobody in the mouth.
    float64 OpenSeconds(float32 width)
    {
        PocketCase open;
        open.Width = width;
        open.Kind = Stander::None;
        const PocketOutcome outcome = RunPocket(open);
        EXPECT_GT(outcome.ArrivedSeconds, 0.0) << "the walker did not leave an empty pocket";
        return outcome.ArrivedSeconds;
    }

    // Orders `walker` to `goal` and steps until it arrived and `stander` has no home, for at most 40 s. Adds the
    // allocations of each movement step to `allocations` when it is given. True when `stander` made way for it.
    bool LeavePast(ECS::Entity& walker, ECS::Entity& stander, const Mathematics::WorldPosition& goal,
                   uint64* allocations)
    {
        EXPECT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), goal));
        const uint32 walkerId = NavigationAgentId(walker.GetHandle());
        bool madeWay = false;
        for (int32 frame = 0; frame < 2400; ++frame)
        {
            surfaces->Update(*world, kDt);
            paths->Update(*world, kDt);
            {
                const Memory::AllocationCountScope count(Memory::CountWindow::ThisThread);
                movement->Update(*world, kDt);
                if (allocations)
                    *allocations += count.Count();
            }
            world->ProcessCommands();
            madeWay = madeWay || StateOf(stander).MakeWayFor == walkerId;
            if (StatusOf(walker).State == AgentState::Arrived && StateOf(stander).MakeWayFor == 0 &&
                StateOf(stander).MakeWayDepth == 0)
                break;
        }
        return madeWay;
    }

    std::unique_ptr<ECS::World> world;
    std::unique_ptr<NavigationSurfaceSystem> surfaces;
    std::unique_ptr<NavigationPathfindingSystem> paths;
    std::unique_ptr<NavigationMovementSystem> movement;
};

class NavigationMeshMakeWayPocketTest : public NavigationMeshMakeWayTest,
                                        public ::testing::WithParamInterface<PocketCase>
{
};

} // namespace

// A walker in a pocket open to one side and an agent with no order (never ordered, or arrived) in its mouth: 2.4 m
// leaves no room to pass, 3.6 m and 4.0 m room on one side only. The agent steps aside, the walker leaves within
// kMakeWayDelaySeconds of its empty-pocket time, and the agent walks back to its place and facing; its status stays.
TEST_P(NavigationMeshMakeWayPocketTest, AnAgentInThePocketsMouthStepsAsideForTheWalkerAndWalksBackToItsPlaceAndFacing)
{
    const PocketCase pocket = GetParam();
    const float64 open = OpenSeconds(pocket.Width);
    const PocketOutcome outcome = RunPocket(pocket);

    EXPECT_GT(outcome.ArrivedSeconds, 0.0) << "the walker did not get out of the pocket";
    EXPECT_LE(outcome.ArrivedSeconds, open + kMakeWayDelaySeconds) << "with nobody in the mouth: " << open << " s";
    EXPECT_GE(outcome.MakeWays, 1) << "the agent in the mouth did not make way";
    EXPECT_LE(outcome.EndFromHome, kHomeTolerance) << "the agent in the mouth did not walk back to its place";
    EXPECT_LE(outcome.EndYawError, kYawTolerance) << "the agent in the mouth did not turn back to its facing";
    EXPECT_EQ(outcome.StatusChanges, 0) << "steps in which the status of the agent in the mouth changed";
}

INSTANTIATE_TEST_SUITE_P(Pockets, NavigationMeshMakeWayPocketTest,
                         ::testing::Values(PocketCase{2.4f, Stander::Idle}, PocketCase{2.4f, Stander::Arrived},
                                           PocketCase{3.6f, Stander::Idle}, PocketCase{4.0f, Stander::Idle}));

// The 2.4 m pocket with Body Holds Place on the agent in the mouth: it never moves, and the walker reads
// Waiting with the reason, not Walking.
TEST_F(NavigationMeshMakeWayTest, AnAgentThatHoldsItsPlaceInThePocketsMouthNeverMovesAndTheWalkerReadsWhy)
{
    PocketCase pocket;
    pocket.Body = Components::NavigationGridBody::HoldsPlace;
    pocket.Seconds = 20.0;
    const PocketOutcome outcome = RunPocket(pocket);

    EXPECT_LT(outcome.ArrivedSeconds, 0.0) << "the walker got past an agent that holds its place";
    EXPECT_EQ(outcome.MakeWays, 0);
    EXPECT_LE(outcome.FarthestFromHome, 1.0e-6) << "the agent that holds its place moved";
    EXPECT_GE(outcome.HeldReasonSeconds, 0.0) << "the held walker never read a reason";
    EXPECT_LE(outcome.HeldReasonSeconds, kHeldReasonSeconds);
    EXPECT_EQ(outcome.WalkerEnd.State, AgentState::Waiting);
    EXPECT_EQ(outcome.WalkerEnd.Reason, Navigation::StatusReason::BlockedByAgent);
}

// A pocket 4.4 m wide has room to pass the agent in the mouth: the walker walks round it, and nobody moves it.
TEST_F(NavigationMeshMakeWayTest, AWalkerThatHasRoomToPassTheAgentInThePocketsMouthMovesNobody)
{
    PocketCase pocket;
    pocket.Width = 4.4f;
    const PocketOutcome outcome = RunPocket(pocket);

    EXPECT_GT(outcome.ArrivedSeconds, 0.0) << "the walker did not get out of the pocket";
    EXPECT_EQ(outcome.MakeWays, 0) << "the agent in the mouth made way for a walker that had room to pass";
    EXPECT_LE(outcome.FarthestFromHome, 1.0e-6) << "the agent in the mouth moved";
}

// The walker's goal lies just outside the mouth: on either place beside the mouth that the agent in the mouth could
// step to, or straight out of it. The agent makes way, never comes within the two radii of the walker's goal while
// it makes way, nor takes a place aside within them, and it ends at its place.
TEST_F(NavigationMeshMakeWayTest, AnAgentThatMakesWayNeverStandsOnTheWalkersGoal)
{
    for (const Mathematics::WorldPosition goal : {Mathematics::WorldPosition{0.7, 0.0, 1.5},
                                                  Mathematics::WorldPosition{0.7, 0.0, -1.5},
                                                  Mathematics::WorldPosition{1.2, 0.0, 0.0}})
    {
        SCOPED_TRACE(testing::Message() << "goal (" << goal.X << ", " << goal.Z << ")");
        PocketCase pocket;
        pocket.Goal = goal;
        pocket.Seconds = 20.0;
        const PocketOutcome outcome = RunPocket(pocket);

        EXPECT_GE(outcome.MakeWays, 1) << "the agent in the mouth did not make way";
        EXPECT_GE(outcome.NearestToGoal, 2.0 * kAgentRadius) << "the agent came onto the walker's goal";
        EXPECT_LE(outcome.EndFromHome, kHomeTolerance) << "the agent in the mouth did not end at its place";
    }
}

// The 2.4 m pocket: the agent in the mouth ends its make-way within kGoneByEndSeconds of the step in which the walker
// stands past its place by the two radii, before the walker arrives. It does not stand aside until its hold time ends.
TEST_F(NavigationMeshMakeWayTest, AMakeWayEndsSoonAfterTheWalkerHasGonePast)
{
    const PocketOutcome outcome = RunPocket(PocketCase{});

    ASSERT_GE(outcome.PassedSeconds, 0.0) << "the walker never went past the agent in the mouth while it made way";
    ASSERT_GE(outcome.MakeWayEndSeconds, 0.0) << "the make-way did not end";
    EXPECT_LE(outcome.MakeWayEndSeconds - outcome.PassedSeconds, kGoneByEndSeconds)
        << "the walker went past at " << outcome.PassedSeconds << " s";
    EXPECT_TRUE(outcome.ArrivedSeconds < 0.0 || outcome.MakeWayEndSeconds < outcome.ArrivedSeconds)
        << "the make-way ended at " << outcome.MakeWayEndSeconds << " s, the walker arrived at " << outcome.ArrivedSeconds
        << " s";
}

// Sixteen walkers on open ground, each with an agent with no order 2 m ahead on its line, are ordered in one step.
// They accelerate slowly (kSlowAcceleration), so they all stand from the same step. At most kMeshDecisionsPerStep
// walkers decide in a step, and as many agents ahead; every walker decides within ceil(16 / cap) steps of the first.
TEST_F(NavigationMeshMakeWayTest, WalkersThatStandInOneStepDecideAFewAStepAndEachInTurn)
{
    Testing::CreateFlatMeshSurface(*world, 16.0f);
    constexpr int32 kLanes = 16;
    std::vector<ECS::Entity> walkers;
    std::vector<ECS::Entity> standers;
    for (int32 lane = 0; lane < kLanes; ++lane)
    {
        const float64 z = kFirstLaneZ + kLaneSpacing * static_cast<float64>(lane);
        walkers.push_back(CreateAgent(-10.0, z));
        walkers.back().GetForWrite<Components::NavigationAgent>()->Acceleration = kSlowAcceleration;
        standers.push_back(CreateAgent(-8.0, z));
    }
    Step();
    for (int32 lane = 0; lane < kLanes; ++lane)
        EXPECT_TRUE(Navigation::SetDestination(*world, walkers[lane].GetHandle(),
                                               {kGoalX, 0.0, kFirstLaneZ + kLaneSpacing * static_cast<float64>(lane)}));

    std::vector<float32> walkerRetry(kLanes, 0.0f);
    std::vector<float32> standerRetry(kLanes, 0.0f);
    std::vector<int32> decidedAt(kLanes, -1);
    int32 mostWalkersInAStep = 0;
    int32 mostStandersInAStep = 0;
    for (int32 frame = 1; frame <= 120; ++frame)
    {
        Step();
        int32 walkersNow = 0;
        int32 standersNow = 0;
        for (int32 lane = 0; lane < kLanes; ++lane)
        {
            const float32 walkerTime = StateOf(walkers[lane]).BlockedRetryTime;
            if (walkerTime != walkerRetry[lane])
            {
                ++walkersNow;
                walkerRetry[lane] = walkerTime;
                decidedAt[lane] = decidedAt[lane] < 0 ? frame : decidedAt[lane];
            }
            const float32 standerTime = StateOf(standers[lane]).BlockedRetryTime;
            standersNow += standerTime != standerRetry[lane] ? 1 : 0;
            standerRetry[lane] = standerTime;
        }
        mostWalkersInAStep = std::max(mostWalkersInAStep, walkersNow);
        mostStandersInAStep = std::max(mostStandersInAStep, standersNow);
    }
    RecordProperty("most_walkers_in_a_step", mostWalkersInAStep);
    RecordProperty("most_standers_in_a_step", mostStandersInAStep);

    EXPECT_LE(mostWalkersInAStep, kMeshDecisionsPerStep) << "walkers that decided in one step";
    EXPECT_LE(mostStandersInAStep, kMeshDecisionsPerStep) << "agents with no order that got a new retry time in one step";
    ASSERT_TRUE(std::ranges::none_of(decidedAt, [](int32 frame) { return frame < 0; })) << "a walker never decided";
    const auto [first, last] = std::ranges::minmax(decidedAt);
    EXPECT_LT(last - first, (kLanes + kMeshDecisionsPerStep - 1) / kMeshDecisionsPerStep)
        << "steps from the first decision to the last walker's";
}

// At the crowd's limit: 127 arrived agents away from the way and the walker fill a crowd of 128, so the agent with
// no order on the walker's line holds no place in the crowd: it closes no way, and it could not join the crowd to make
// way. The walker accelerates slowly (kSlowAcceleration) and stands by the crowd's count: the agent is not asked.
TEST_F(NavigationMeshMakeWayTest, AtTheCrowdsLimitAnAgentOutsideTheCrowdIsNotAskedToMakeWay)
{
    ECS::Entity surface = Testing::CreateFlatMeshSurface(*world, 16.0f);
    constexpr int32 kParked = 127;
    constexpr int32 kParkedRow = 26;
    std::vector<ECS::Entity> parked;
    for (int32 index = 0; index < kParked; ++index)
    {
        const Mathematics::WorldPosition at{-15.0 + 1.2 * static_cast<float64>(index % kParkedRow), 0.0,
                                            6.0 + 1.2 * static_cast<float64>(index / kParkedRow)};
        parked.push_back(CreateAgent(at.X, at.Z));
        EXPECT_TRUE(Navigation::SetDestination(*world, parked.back().GetHandle(), at));
    }
    for (int32 frame = 0; frame < 30; ++frame)
        Step();
    ASSERT_TRUE(std::ranges::all_of(parked, [this](ECS::Entity& agent) { return StatusOf(agent).State == AgentState::Arrived; }))
        << "setup: an agent did not arrive at its own place";
    auto stander = CreateAgent(-6.0, 0.0);
    auto walker = CreateAgent(-8.0, 0.0);
    walker.GetForWrite<Components::NavigationAgent>()->Acceleration = kSlowAcceleration;
    Step();
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {kGoalX, 0.0, 0.0}));
    Step();
    const Pathfinding::CrowdManager* crowd = NavigationService::Get().GetCrowd(Testing::SurfaceMap(*world, surface));
    ASSERT_NE(crowd, nullptr);
    ASSERT_EQ(crowd->GetAgentCount(), static_cast<uint32>(kParked + 1)) << "setup: the crowd is not at its limit";

    int32 makeWays = 0;
    bool walkerWaited = false;
    float64 nearest = 1.0e9;
    for (int32 frame = 0; frame < 360; ++frame)
    {
        Step();
        makeWays += StateOf(stander).MakeWayFor != 0 ? 1 : 0;
        walkerWaited = walkerWaited || StatusOf(walker).State == AgentState::Waiting;
        nearest = std::min(nearest, Testing::DistanceAcross(Testing::SimulatedPosition(walker),
                                                            Testing::SimulatedPosition(stander)));
    }
    RecordProperty("walker_nearest_stander_mm", static_cast<int>(nearest * 1000.0));
    EXPECT_EQ(makeWays, 0) << "steps in which the agent outside the crowd made way";
    EXPECT_FALSE(walkerWaited) << "the walker read Waiting for an agent that holds no place in the crowd";
}

// At the crowd's limit: 126 arrived agents away from the way, an arrived agent on the walker's line and the walker
// fill a crowd of 128. The arrived agent holds a place in the crowd and closes the way, so it is asked to make way.
TEST_F(NavigationMeshMakeWayTest, AtTheCrowdsLimitAnArrivedMemberInTheWayMakesWay)
{
    ECS::Entity surface = Testing::CreateFlatMeshSurface(*world, 16.0f);
    constexpr int32 kParked = 126;
    constexpr int32 kParkedRow = 26;
    std::vector<ECS::Entity> parked;
    for (int32 index = 0; index < kParked; ++index)
    {
        const Mathematics::WorldPosition at{-15.0 + 1.2 * static_cast<float64>(index % kParkedRow), 0.0,
                                            6.0 + 1.2 * static_cast<float64>(index / kParkedRow)};
        parked.push_back(CreateAgent(at.X, at.Z));
        EXPECT_TRUE(Navigation::SetDestination(*world, parked.back().GetHandle(), at));
    }
    auto stander = CreateAgent(-6.0, 0.0);
    EXPECT_TRUE(Navigation::SetDestination(*world, stander.GetHandle(), {-6.0, 0.0, 0.0}));
    for (int32 frame = 0; frame < 30; ++frame)
        Step();
    ASSERT_EQ(StatusOf(stander).State, AgentState::Arrived) << "setup: the agent on the line did not arrive";
    auto walker = CreateAgent(-8.0, 0.0);
    walker.GetForWrite<Components::NavigationAgent>()->Acceleration = kSlowAcceleration;
    Step();
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {kGoalX, 0.0, 0.0}));
    Step();
    const Pathfinding::CrowdManager* crowd = NavigationService::Get().GetCrowd(Testing::SurfaceMap(*world, surface));
    ASSERT_NE(crowd, nullptr);
    ASSERT_EQ(crowd->GetAgentCount(), static_cast<uint32>(kParked + 2)) << "setup: the crowd is not at its limit";

    int32 makeWays = 0;
    for (int32 frame = 0; frame < 360; ++frame)
    {
        Step();
        makeWays += StateOf(stander).MakeWayFor != 0 ? 1 : 0;
    }
    RecordProperty("make_way_steps", makeWays);
    EXPECT_GT(makeWays, 0) << "steps in which the arrived agent in the walker's way made way";
}

// The movement steps of a make-way and a walk back allocate nothing after the first: two walkers leave the 2.4 m
// pocket one after the other past the agent in the mouth, and the steps of the second allocate nothing.
TEST_F(NavigationMeshMakeWayTest, AMakeWayAndAWalkBackAfterTheFirstAllocateNothing)
{
    CreatePocket(2.4f);
    auto stander = CreateAgent(kMouthX, 0.0);
    auto first = CreateAgent(-4.0, 0.0);
    auto second = CreateAgent(kWalkerStartX, 0.0);
    Step();
    const Mathematics::WorldPosition home = Testing::SimulatedPosition(stander);

    ASSERT_TRUE(LeavePast(first, stander, {kGoalX, 0.0, -3.0}, nullptr))
        << "the agent in the mouth did not make way for the first walker";
    uint64 allocations = 0;
    EXPECT_TRUE(LeavePast(second, stander, {kGoalX, 0.0, 3.0}, &allocations))
        << "the agent in the mouth did not make way for the second walker";
    EXPECT_EQ(StatusOf(second).State, AgentState::Arrived);
    EXPECT_LE(Testing::DistanceAcross(Testing::SimulatedPosition(stander), home), kHomeTolerance);
    EXPECT_EQ(allocations, 0u) << "allocations in the movement steps of the second make-way and walk back";
}
