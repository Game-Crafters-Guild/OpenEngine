#include "NavigationTestSurfaces.h"

#include "Components/Navigation/NavigationAgent.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Components/Transform.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Memory/AllocationCountScope.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PathfindingECS/Components/NavigationObstacle.h"
#include "PathfindingECS/Navigation.h"
#include "PathfindingECS/NavigationScriptApi.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/Systems/NavigationMovementSystem.h"
#include "PathfindingECS/Systems/NavigationPathfindingSystem.h"
#include "PathfindingECS/Systems/NavigationSurfaceSystem.h"
#include "PathfindingECS/Systems/NavigationWorldHooks.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>

using namespace GameEngine;
using namespace GameEngine::PathfindingECS;
using Navigation::AgentState;

namespace
{

constexpr float32 kDt = 1.0f / 60.0f;
constexpr float32 kAgentRadius = 0.5f;
// A wall along x = 0 across the whole surface splits it into two rooms. Its near door is at z = 0, its far door at
// z = kFarDoorZ; each door is kDoorWidth wide, so a body of kAgentRadius in a door closes it.
constexpr float32 kWallHalfThickness = 0.25f;
constexpr float32 kSurfaceExtent = 16.0f;
constexpr float32 kDoorWidth = 2.0f;
// A far door that two agents pass in at once: their two radii fit beside each other in it.
constexpr float32 kWideDoorWidth = 3.0f;
constexpr float32 kFarDoorZ = 10.0f;
// On a surface kWideSurfaceExtent on each side, a far door at kFarPastBoundDoorZ is past the bound of another route:
// about 56 m against twice the 6 m of the near way plus 20 m.
constexpr float32 kWideSurfaceExtent = 32.0f;
constexpr float32 kFarPastBoundDoorZ = 28.0f;
// The near way as a passage kPassageHalfLength on each side of x = 0 through a thick part of the wall, as on a bridge;
// the body stands kPassageBodyX along it, off the tile seam at x = 0, so no portal of the mesh lies within its reach.
constexpr float32 kPassageHalfLength = 3.0f;
constexpr float32 kPassageBlockHalfZ = 1.5f;
constexpr float64 kPassageBodyX = 1.5;
constexpr float64 kWalkerStartX = -5.0;
constexpr float64 kGoalX = 5.0;
// Seconds for the walker to arrive by the far door: 22 m at 3.5 m/s, after a walk to the near door and its wait.
constexpr float64 kFarDoorArrivalSeconds = 20.0;
// Meters: past this the walker is on its way to the far door.
constexpr float64 kOnFarRouteZ = 2.5;
// A box of kRebakeBoxHalfSize, kRebakeBoxOffset meters back from the walker across the room and kRebakeBoxOffset
// along the wall, comes once the walker is past kRebakeAtZ on its way to the far door. Its tile under the walker's
// route is rebaked.
constexpr float64 kRebakeAtZ = 4.0;
constexpr float64 kRebakeBoxOffset = 2.5;
constexpr float32 kRebakeBoxHalfSize = 0.3f;
// Seconds from the order for the walker to arrive by the far door when the route changes under it: a walk back to the
// body, a new stand of 3 s and the walk round.
constexpr float64 kSecondTryArrivalSeconds = 30.0;
// An obstacle in the near door shifts its feet kShiftMeters along the door and back every kShiftSeconds; at each place
// it closes the door.
constexpr float64 kShiftMeters = 0.6;
constexpr float64 kShiftSeconds = 4.0;
// A second goal past the near door, given to the walker on its way to the far door.
constexpr float64 kSecondGoalZ = 2.0;
// Meters: within this of the near door's line, a walker that set out for the far door turned back.
constexpr float64 kBackAtNearDoorZ = 1.0;
// Meters a walker goes on once it turns back: at its Speed of 3.5 m/s and Acceleration of 8 m/s^2 it stops in 0.8 m.
constexpr float64 kTurnBackMeters = 1.5;
// The obstacle in the near door walks out of it to a place kWalkOutSteps * kWalkOutStepMeters from the door on each
// axis, in the walker's room on the side that the walker left.
constexpr int32 kWalkOutSteps = 40;
constexpr float64 kWalkOutStepMeters = 0.08;
// Seconds after the order: the walker stands at the body in the near door from about 1.5 s, and tries for another
// route at 3 s of stall.
constexpr float64 kStandsAtBodySeconds = 2.5;

enum class Holder : uint8
{
    // An agent with no order whose Body is Holds Place.
    HoldsPlace,
    // An agent with no order whose Body is Steps Aside.
    StepsAside,
    // A Navigation Obstacle without Carve.
    Obstacle,
};

struct HeldWayOutcome
{
    // Seconds from the order to the walker's arrival; negative when it did not arrive.
    float64 ArrivedSeconds = -1.0;
    // The farthest the walker went from the line of the near door, across the room: past kFarDoorZ / 2 it took
    // the far door.
    float64 FarthestZ = 0.0;
    // Seconds in which the walker read Waiting, and the farthest the body in the near door went from its place.
    float64 WaitingSeconds = 0.0;
    float64 HolderFarthest = 0.0;
    Navigation::AgentStatus WalkerEnd;
};

class NavigationMeshHeldWayTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        NavigationService::Initialize();
        world = std::make_unique<ECS::World>();
        RegisterNavigationWorldHooks(*world);
        surfaces = std::make_unique<NavigationSurfaceSystem>();
        paths = std::make_unique<NavigationPathfindingSystem>();
        movement = std::make_unique<NavigationMovementSystem>();
    }

    void TearDown() override
    {
        movement.reset();
        paths.reset();
        surfaces.reset();
        world.reset();
        ECS::ComponentRegistry::Clear();
        NavigationService::Shutdown();
    }

    // Places `entity` at (x, 0, z) by its Transform and WorldTransform, as a game does.
    void PlaceAt(ECS::Entity& entity, float64 x, float64 z)
    {
        Components::Transform transform{};
        transform.Position = Mathematics::WorldPosition{x, 0.0, z};
        entity.Set(transform);
        Components::WorldTransform placed{};
        placed.Position = transform.Position;
        placed.Version = 1u;
        entity.Set(placed);
        world->ProcessCommands();
    }

    ECS::Entity CreateAgent(float64 x, float64 z,
                            Components::NavigationGridBody body = Components::NavigationGridBody::StepsAside)
    {
        auto entity = world->Create();
        Components::NavigationAgent agent{};
        agent.ReplanInterval = 0.0f;
        agent.Radius = kAgentRadius;
        agent.GridBody = body;
        entity.Set(agent);
        PlaceAt(entity, x, z);
        return entity;
    }

    ECS::Entity CreateHolder(Holder kind, float64 x, float64 z)
    {
        if (kind != Holder::Obstacle)
            return CreateAgent(x, z,
                               kind == Holder::HoldsPlace ? Components::NavigationGridBody::HoldsPlace
                                                          : Components::NavigationGridBody::StepsAside);
        auto entity = world->Create();
        entity.Set(Components::NavigationObstacle{kAgentRadius, 2.0f, false});
        PlaceAt(entity, x, z);
        return entity;
    }

    // A static box collider 2 m tall of half size (halfX, halfZ) on the ground about (x, z).
    void CreateWall(float32 x, float32 z, float32 halfX, float32 halfZ)
    {
        Testing::CreateTurnedBox(*world, x, 1.0f, z, halfX, 1.0f, halfZ, 1.0f, 0.0f);
        world->ProcessCommands();
    }

    // The wall from z = `fromZ` to z = `toZ` along x = 0.
    void CreateWallSpan(float32 fromZ, float32 toZ)
    {
        CreateWall(0.0f, 0.5f * (fromZ + toZ), kWallHalfThickness, 0.5f * (toZ - fromZ));
    }

    // The two rooms with the near door at z = 0 and, when `farDoorZ` is not 0, the far door `farDoorWidth` wide at
    // z = `farDoorZ`, on a baked mesh surface `extent` meters on each side of the origin, which it returns. The wall
    // reaches past the surface's edges.
    ECS::Entity CreateRooms(float32 farDoorZ, float32 extent = kSurfaceExtent, float32 farDoorWidth = kDoorWidth)
    {
        const float32 edge = extent + 1.0f;
        const float32 halfDoor = 0.5f * kDoorWidth;
        CreateWallSpan(-edge, -halfDoor);
        if (farDoorZ != 0.0f)
        {
            CreateWallSpan(halfDoor, farDoorZ - 0.5f * farDoorWidth);
            CreateWallSpan(farDoorZ + 0.5f * farDoorWidth, edge);
        }
        else
        {
            CreateWallSpan(halfDoor, edge);
        }
        return Testing::CreateFlatMeshSurface(*world, extent);
    }

    // The two rooms, with the near door made a passage through blocks on both sides of it, and the far door.
    void CreatePassageRooms()
    {
        const float32 edge = kSurfaceExtent + 1.0f;
        const float32 halfDoor = 0.5f * kDoorWidth;
        const float32 blockEnd = halfDoor + 2.0f * kPassageBlockHalfZ;
        CreateWallSpan(-edge, -blockEnd);
        CreateWall(0.0f, -(halfDoor + kPassageBlockHalfZ), kPassageHalfLength, kPassageBlockHalfZ);
        CreateWall(0.0f, halfDoor + kPassageBlockHalfZ, kPassageHalfLength, kPassageBlockHalfZ);
        CreateWallSpan(blockEnd, kFarDoorZ - halfDoor);
        CreateWallSpan(kFarDoorZ + halfDoor, edge);
        Testing::CreateFlatMeshSurface(*world, kSurfaceExtent);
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

    static Mathematics::WorldPosition PlaceOf(ECS::Entity& entity)
    {
        return entity.Has<Components::NavigationAgentState>() ? Testing::SimulatedPosition(entity)
                                                              : entity.Get<Components::WorldTransform>()->Position;
    }

    // Steps until `walker` reads Arrived, for at most `seconds`, and adds the farthest it went from z = 0 to
    // `farthestZ`. True when it arrived.
    bool StepUntilArrived(ECS::Entity& walker, float64 seconds, float64& farthestZ)
    {
        for (int32 frame = 0; frame < static_cast<int32>(seconds / kDt); ++frame)
        {
            Step();
            farthestZ = std::max(farthestZ, std::abs(PlaceOf(walker).Z));
            if (StatusOf(walker).State == AgentState::Arrived)
                return true;
        }
        return false;
    }

    // Steps until `walker` is more than `z` from the line of the near door, for at most kFarDoorArrivalSeconds. True
    // when it is.
    bool StepUntilPast(ECS::Entity& walker, float64 z)
    {
        for (int32 frame = 0; frame < static_cast<int32>(kFarDoorArrivalSeconds / kDt); ++frame)
        {
            if (std::abs(PlaceOf(walker).Z) > z)
                return true;
            Step();
        }
        return std::abs(PlaceOf(walker).Z) > z;
    }

    // Orders `walker` to the goal in the other room and steps for `seconds`, or until 1 s after it arrived.
    HeldWayOutcome Walk(ECS::Entity& walker, std::optional<ECS::Entity> holder, float64 seconds)
    {
        HeldWayOutcome outcome;
        const Mathematics::WorldPosition holderHome = holder ? PlaceOf(*holder) : Mathematics::WorldPosition{};
        EXPECT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {kGoalX, 0.0, 0.0}));
        const int32 frames = static_cast<int32>(seconds / kDt);
        int32 afterArrival = 0;
        for (int32 frame = 1; frame <= frames && afterArrival < 60; ++frame)
        {
            Step();
            const Navigation::AgentStatus status = StatusOf(walker);
            if (status.State == AgentState::Arrived && outcome.ArrivedSeconds < 0.0)
                outcome.ArrivedSeconds = static_cast<float64>(frame) * kDt;
            afterArrival = outcome.ArrivedSeconds >= 0.0 ? afterArrival + 1 : 0;
            outcome.WaitingSeconds += status.State == AgentState::Waiting ? kDt : 0.0;
            outcome.FarthestZ = std::max(outcome.FarthestZ, std::abs(PlaceOf(walker).Z));
            if (holder)
                outcome.HolderFarthest =
                    std::max(outcome.HolderFarthest, Testing::DistanceAcross(PlaceOf(*holder), holderHome));
        }
        outcome.WalkerEnd = StatusOf(walker);
        RecordProperty("arrived_ms", static_cast<int>(outcome.ArrivedSeconds * 1000.0));
        RecordProperty("farthest_z_mm", static_cast<int>(outcome.FarthestZ * 1000.0));
        RecordProperty("waiting_ms", static_cast<int>(outcome.WaitingSeconds * 1000.0));
        RecordProperty("holder_farthest_mm", static_cast<int>(outcome.HolderFarthest * 1000.0));
        RecordProperty("end_state", static_cast<int>(outcome.WalkerEnd.State));
        RecordProperty("end_reason", static_cast<int>(outcome.WalkerEnd.Reason));
        RecordProperty("end_partial", static_cast<int>(outcome.WalkerEnd.PartialPath));
        RecordProperty("end_x_mm", static_cast<int>(PlaceOf(walker).X * 1000.0));
        return outcome;
    }

    std::unique_ptr<ECS::World> world;
    std::unique_ptr<NavigationSurfaceSystem> surfaces;
    std::unique_ptr<NavigationPathfindingSystem> paths;
    std::unique_ptr<NavigationMovementSystem> movement;
};

class NavigationMeshHeldWayHolderTest : public NavigationMeshHeldWayTest, public ::testing::WithParamInterface<Holder>
{
};

} // namespace

// A body that does not move stands in the near door: an agent with no order that holds its place, or an obstacle.
// The walker takes the far door, about twice as long, and arrives; the body does not move.
TEST_P(NavigationMeshHeldWayHolderTest, AWalkerTakesTheFarDoorWhenABodyThatDoesNotMoveHoldsTheNearDoor)
{
    CreateRooms(kFarDoorZ);
    auto holder = CreateHolder(GetParam(), 0.0, 0.0);
    auto walker = CreateAgent(kWalkerStartX, 0.0);
    Step();
    const HeldWayOutcome outcome = Walk(walker, holder, 40.0);

    EXPECT_GT(outcome.ArrivedSeconds, 0.0) << "the walker did not arrive; it ends " << static_cast<int>(outcome.WalkerEnd.State)
                                           << " with reason " << static_cast<int>(outcome.WalkerEnd.Reason);
    EXPECT_LE(outcome.ArrivedSeconds, kFarDoorArrivalSeconds);
    EXPECT_GT(outcome.FarthestZ, 0.5 * kFarDoorZ) << "the walker did not take the far door";
    EXPECT_LE(outcome.HolderFarthest, 1.0e-6) << "the body in the near door moved";
}

INSTANTIATE_TEST_SUITE_P(Holders, NavigationMeshHeldWayHolderTest,
                         ::testing::Values(Holder::HoldsPlace, Holder::Obstacle));

// A game's agent plans its path again each second or two (the default Replan Interval). The path still leads through the
// near door, and the walker keeps the far door all the same.
TEST_F(NavigationMeshHeldWayTest, AWalkerKeepsTheFarDoorWhenItsPathIsPlannedAgainByTheTimer)
{
    CreateRooms(kFarDoorZ);
    auto holder = CreateHolder(Holder::Obstacle, 0.0, 0.0);
    auto walker = CreateAgent(kWalkerStartX, 0.0);
    walker.GetForWrite<Components::NavigationAgent>()->ReplanInterval = Components::NavigationAgent{}.ReplanInterval;
    Step();
    const HeldWayOutcome outcome = Walk(walker, holder, 40.0);

    EXPECT_GT(paths->GetStatistics().TotalSolved, 3u) << "the timer planned no path again: the test covers nothing";
    EXPECT_GT(outcome.ArrivedSeconds, 0.0) << "the walker did not arrive";
    EXPECT_LE(outcome.ArrivedSeconds, kFarDoorArrivalSeconds) << "the walker went back to the body";
    EXPECT_GT(outcome.FarthestZ, 0.5 * kFarDoorZ) << "the walker did not take the far door";
}

// An obstacle stands in the middle of a 6 m passage that leaves no room beside it, as on a bridge: the walker that
// stands at it inside the passage walks back out and takes the far door.
TEST_F(NavigationMeshHeldWayTest, AWalkerTakesTheFarDoorWhenABodyThatDoesNotMoveHoldsALongPassage)
{
    CreatePassageRooms();
    auto holder = CreateHolder(Holder::Obstacle, kPassageBodyX, 0.0);
    auto walker = CreateAgent(kWalkerStartX, 0.0);
    Step();
    const HeldWayOutcome outcome = Walk(walker, holder, 40.0);

    EXPECT_GT(outcome.ArrivedSeconds, 0.0);
    EXPECT_LE(outcome.ArrivedSeconds, kFarDoorArrivalSeconds);
    EXPECT_GT(outcome.FarthestZ, 0.5 * kFarDoorZ) << "the walker did not take the far door";
}

// An agent with no order that steps aside stands in the near door: it makes way, and the walker takes the near door.
TEST_F(NavigationMeshHeldWayTest, AWalkerTakesTheNearDoorWhenTheAgentInItStepsAside)
{
    CreateRooms(kFarDoorZ);
    auto holder = CreateHolder(Holder::StepsAside, 0.0, 0.0);
    auto walker = CreateAgent(kWalkerStartX, 0.0);
    Step();
    const HeldWayOutcome outcome = Walk(walker, holder, 40.0);

    EXPECT_GT(outcome.ArrivedSeconds, 0.0);
    EXPECT_LT(outcome.FarthestZ, 0.5 * kFarDoorZ) << "the walker took the far door";
}

// With no far door, the walker stands at an agent that holds its place in the only door and reads why, as before.
TEST_F(NavigationMeshHeldWayTest, AWalkerWaitsAtAnAgentThatHoldsTheOnlyDoor)
{
    CreateRooms(0.0f);
    auto holder = CreateHolder(Holder::HoldsPlace, 0.0, 0.0);
    auto walker = CreateAgent(kWalkerStartX, 0.0);
    Step();
    const HeldWayOutcome outcome = Walk(walker, holder, 20.0);

    EXPECT_LT(outcome.ArrivedSeconds, 0.0);
    EXPECT_LT(PlaceOf(walker).X, 0.0) << "the walker passed the agent that holds the door";
    EXPECT_EQ(outcome.WalkerEnd.State, AgentState::Waiting);
    EXPECT_EQ(outcome.WalkerEnd.Reason, Navigation::StatusReason::BlockedByAgent);
}

// The far door lies past the bound of another route: the walker stands at the agent that holds the near door and reads
// why, as with no far door.
TEST_F(NavigationMeshHeldWayTest, AWalkerWaitsAtTheNearDoorWhenTheFarDoorIsPastTheBound)
{
    CreateRooms(kFarPastBoundDoorZ, kWideSurfaceExtent);
    auto holder = CreateHolder(Holder::HoldsPlace, 0.0, 0.0);
    auto walker = CreateAgent(kWalkerStartX, 0.0);
    Step();
    const HeldWayOutcome outcome = Walk(walker, holder, 20.0);

    EXPECT_LT(outcome.ArrivedSeconds, 0.0);
    EXPECT_LT(outcome.FarthestZ, kOnFarRouteZ) << "the walker set out for the far door";
    EXPECT_EQ(outcome.WalkerEnd.State, AgentState::Waiting);
    EXPECT_EQ(outcome.WalkerEnd.Reason, Navigation::StatusReason::BlockedByAgent);
}

// The obstacle in the near door goes while the walker is on its way to the far door: the walker turns back at once,
// within the way it needs to stop, and arrives through the near door.
TEST_F(NavigationMeshHeldWayTest, AWalkerOnItsWayToTheFarDoorTakesTheNearDoorOnceTheBodyGoes)
{
    CreateRooms(kFarDoorZ);
    auto holder = CreateHolder(Holder::Obstacle, 0.0, 0.0);
    auto walker = CreateAgent(kWalkerStartX, 0.0);
    Step();
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {kGoalX, 0.0, 0.0}));
    ASSERT_TRUE(StepUntilPast(walker, kOnFarRouteZ)) << "the walker did not set out for the far door";

    const float64 goneAtZ = std::abs(PlaceOf(walker).Z);
    holder.Destroy();
    world->ProcessCommands();
    float64 farthestZ = 0.0;
    EXPECT_TRUE(StepUntilArrived(walker, kFarDoorArrivalSeconds, farthestZ));
    EXPECT_LT(farthestZ - goneAtZ, kTurnBackMeters) << "the walker went on toward the far door";
}

// The obstacle in the near door walks out of it and stays in the crowd: the door is open again, so the walker on its way
// to the far door turns back at once and arrives through the near door.
TEST_F(NavigationMeshHeldWayTest, AWalkerOnItsWayToTheFarDoorTakesTheNearDoorOnceTheBodyWalksOutOfIt)
{
    CreateRooms(kFarDoorZ);
    auto holder = CreateHolder(Holder::Obstacle, 0.0, 0.0);
    auto walker = CreateAgent(kWalkerStartX, 0.0);
    Step();
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {kGoalX, 0.0, 0.0}));
    ASSERT_TRUE(StepUntilPast(walker, kOnFarRouteZ)) << "the walker did not set out for the far door";

    const float64 leavesAtZ = PlaceOf(walker).Z;
    float64 farthestZ = 0.0;
    for (int32 step = 1; step <= kWalkOutSteps; ++step)
    {
        const float64 moved = static_cast<float64>(step) * kWalkOutStepMeters;
        PlaceAt(holder, -moved, -std::copysign(moved, leavesAtZ));
        Step();
        farthestZ = std::max(farthestZ, std::abs(PlaceOf(walker).Z));
    }
    EXPECT_TRUE(StepUntilArrived(walker, kFarDoorArrivalSeconds, farthestZ));
    EXPECT_LT(farthestZ - std::abs(leavesAtZ), kTurnBackMeters) << "the walker went on toward the far door";
}

// A box comes beside the walker on its way to the far door, and the tile under its route is rebaked: Detour plans the
// walker's path again, back past the body in the near door. The walker stands at the body once more, tries again and
// arrives by the far door.
TEST_F(NavigationMeshHeldWayTest, AWalkerOnTheFarRouteTriesAgainAfterATileUnderItsRouteIsRebaked)
{
    auto surface = CreateRooms(kFarDoorZ);
    auto holder = CreateHolder(Holder::HoldsPlace, 0.0, 0.0);
    auto walker = CreateAgent(kWalkerStartX, 0.0);
    Step();
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {kGoalX, 0.0, 0.0}));
    ASSERT_TRUE(StepUntilPast(walker, kRebakeAtZ)) << "the walker did not set out for the far door";

    const Mathematics::WorldPosition place = PlaceOf(walker);
    const float64 boxX = place.X - kRebakeBoxOffset;
    const float64 boxZ = place.Z + std::copysign(kRebakeBoxOffset, place.Z);
    CreateWall(static_cast<float32>(boxX), static_cast<float32>(boxZ), kRebakeBoxHalfSize, kRebakeBoxHalfSize);
    const float64 dirty = 2.0 * kRebakeBoxHalfSize;
    ASSERT_TRUE(Navigation::MarkDirty(*world, surface.GetHandle(), {boxX - dirty, 0.0, boxZ - dirty},
                                      {boxX + dirty, 2.0, boxZ + dirty}));
    float64 farthestZ = 0.0;
    EXPECT_TRUE(StepUntilArrived(walker, kSecondTryArrivalSeconds, farthestZ))
        << "the walker ends " << static_cast<int>(StatusOf(walker).State) << " with reason "
        << static_cast<int>(StatusOf(walker).Reason) << " at x " << PlaceOf(walker).X << ", z " << PlaceOf(walker).Z;
    EXPECT_GT(farthestZ, 0.5 * kFarDoorZ) << "the walker did not take the far door";
}

// An obstacle in the near door shifts its feet along the door and back, and closes the door at each place: the walker
// sets out for the far door once, keeps that route and arrives.
TEST_F(NavigationMeshHeldWayTest, AWalkerKeepsTheFarDoorWhileTheBodyShiftsInTheNearDoor)
{
    CreateRooms(kFarDoorZ);
    auto holder = CreateHolder(Holder::Obstacle, 0.0, 0.0);
    auto walker = CreateAgent(kWalkerStartX, 0.0);
    Step();
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {kGoalX, 0.0, 0.0}));
    const int32 shiftFrames = static_cast<int32>(kShiftSeconds / kDt);
    int32 setOuts = 0;
    bool outward = false;
    bool arrived = false;
    for (int32 frame = 1; frame <= static_cast<int32>(kSecondTryArrivalSeconds / kDt) && !arrived; ++frame)
    {
        if (frame % shiftFrames == 0)
            PlaceAt(holder, 0.0, (frame / shiftFrames) % 2 != 0 ? kShiftMeters : 0.0);
        Step();
        const Mathematics::WorldPosition place = PlaceOf(walker);
        if (place.X < 0.0 && !outward && std::abs(place.Z) > kOnFarRouteZ)
        {
            outward = true;
            ++setOuts;
        }
        else if (place.X < 0.0 && outward && std::abs(place.Z) < kBackAtNearDoorZ)
        {
            outward = false;
        }
        arrived = StatusOf(walker).State == AgentState::Arrived;
    }

    EXPECT_TRUE(arrived) << "the walker ends " << static_cast<int>(StatusOf(walker).State) << " at x "
                         << PlaceOf(walker).X << ", z " << PlaceOf(walker).Z;
    EXPECT_EQ(setOuts, 1) << "the walker changed its route more than once";
}

// The walker on its way to the far door gets a new order to a second goal past the near door: Detour plans its path
// past the body, and the walker stands there, tries again and arrives by the far door.
TEST_F(NavigationMeshHeldWayTest, AWalkerOrderedAnewOnTheFarRouteTriesAgain)
{
    CreateRooms(kFarDoorZ);
    auto holder = CreateHolder(Holder::HoldsPlace, 0.0, 0.0);
    auto walker = CreateAgent(kWalkerStartX, 0.0);
    Step();
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {kGoalX, 0.0, 0.0}));
    ASSERT_TRUE(StepUntilPast(walker, kOnFarRouteZ)) << "the walker did not set out for the far door";

    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {kGoalX, 0.0, kSecondGoalZ}));
    float64 farthestZ = 0.0;
    EXPECT_TRUE(StepUntilArrived(walker, kSecondTryArrivalSeconds, farthestZ))
        << "the walker ends " << static_cast<int>(StatusOf(walker).State) << " with reason "
        << static_cast<int>(StatusOf(walker).Reason) << " at x " << PlaceOf(walker).X << ", z " << PlaceOf(walker).Z;
    EXPECT_GT(farthestZ, 0.5 * kFarDoorZ) << "the walker did not take the far door";
}

// Two walkers meet the agent that holds the near door from both rooms: each takes the far door, wide enough for both,
// and both arrive.
TEST_F(NavigationMeshHeldWayTest, WalkersFromBothRoomsTakeTheFarDoorPastAnAgentThatHoldsTheNearDoor)
{
    CreateRooms(kFarDoorZ, kSurfaceExtent, kWideDoorWidth);
    auto holder = CreateHolder(Holder::HoldsPlace, 0.0, 0.0);
    auto east = CreateAgent(kWalkerStartX, 0.0);
    auto west = CreateAgent(kGoalX, 0.0);
    Step();
    ASSERT_TRUE(Navigation::SetDestination(*world, east.GetHandle(), {kGoalX, 0.0, 0.0}));
    ASSERT_TRUE(Navigation::SetDestination(*world, west.GetHandle(), {kWalkerStartX, 0.0, 0.0}));
    float64 eastFarthestZ = 0.0;
    float64 westFarthestZ = 0.0;
    bool eastArrived = false;
    bool westArrived = false;
    for (int32 frame = 0; frame < static_cast<int32>(kFarDoorArrivalSeconds / kDt) && !(eastArrived && westArrived);
         ++frame)
    {
        Step();
        eastFarthestZ = std::max(eastFarthestZ, std::abs(PlaceOf(east).Z));
        westFarthestZ = std::max(westFarthestZ, std::abs(PlaceOf(west).Z));
        eastArrived = eastArrived || StatusOf(east).State == AgentState::Arrived;
        westArrived = westArrived || StatusOf(west).State == AgentState::Arrived;
    }

    EXPECT_TRUE(eastArrived);
    EXPECT_TRUE(westArrived);
    EXPECT_GT(eastFarthestZ, 0.5 * kFarDoorZ);
    EXPECT_GT(westFarthestZ, 0.5 * kFarDoorZ);
    EXPECT_LE(Testing::DistanceAcross(PlaceOf(holder), {}), 1.0e-6) << "the agent in the near door moved";
}

// The steps from the walker's stand at the body, through its try for another route, to its arrival allocate nothing.
TEST_F(NavigationMeshHeldWayTest, ATryForAnotherRouteAndTheWalkAllocateNothing)
{
    CreateRooms(kFarDoorZ);
    auto holder = CreateHolder(Holder::HoldsPlace, 0.0, 0.0);
    auto walker = CreateAgent(kWalkerStartX, 0.0);
    Step();
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {kGoalX, 0.0, 0.0}));
    for (int32 frame = 0; frame < static_cast<int32>(kStandsAtBodySeconds / kDt); ++frame)
        Step();

    uint64 allocations = 0;
    float64 farthestZ = 0.0;
    for (int32 frame = 0; frame < static_cast<int32>(kFarDoorArrivalSeconds / kDt) &&
                          StatusOf(walker).State != AgentState::Arrived;
         ++frame)
    {
        surfaces->Update(*world, kDt);
        paths->Update(*world, kDt);
        {
            const Memory::AllocationCountScope count(Memory::CountWindow::ThisThread);
            movement->Update(*world, kDt);
            allocations += count.Count();
        }
        world->ProcessCommands();
        farthestZ = std::max(farthestZ, std::abs(PlaceOf(walker).Z));
    }

    EXPECT_EQ(StatusOf(walker).State, AgentState::Arrived);
    EXPECT_GT(farthestZ, 0.5 * kFarDoorZ) << "the walker did not take the far door";
    EXPECT_EQ(allocations, 0u);
}
