// What Arrived means at scale: 80 mesh agents in ten groups, the navigation systems as the module
// schedules them, at up to 16 simulation steps a frame. At every step, an agent that reads Arrived
// stands within the arrival tolerance of its current goal.

#include "NavigationTestSurfaces.h"

#include "Components/Navigation/NavigationAgent.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PathfindingECS/Components/NavigationObstacle.h"
#include "PathfindingECS/Navigation.h"
#include "PathfindingECS/NavigationScriptApi.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/Systems/NavigationPathfindingSystem.h"
#include "PathfindingECS/Systems/NavigationSurfaceSystem.h"
#include "PathfindingECS/Systems/NavigationWorldHooks.h"
#include "PathfindingECS/Systems/RegisterPathfindingSystems.h"
#include "Pathfinding/PathBuffer.h"

#include "Components/Transform.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SystemScheduling.h"
#include "ECS/Systems.h"
#include "ECS/World.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <memory>
#include <span>
#include <sstream>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::PathfindingECS;
using Navigation::AgentState;

namespace
{

constexpr uint32 kGroups = 10;
constexpr uint32 kAgentsPerGroup = 8;
constexpr uint32 kAgents = kGroups * kAgentsPerGroup;
// Meters between two agents of a group's block at the start.
constexpr float64 kSpacing = 1.2;
// Five block rows on each side, kRowStep meters apart about z = 0.
constexpr uint32 kRows = kGroups / 2;
constexpr float64 kRowStep = 12.0;
// Meters past its block, away from the field, that a group is ordered back to.
constexpr float64 kReturnBeyond = 8.0;
constexpr uint32 kStepRates[] = {1, 4, 16};

// Where the groups stand and walk: blocks at x = -SideX and x = SideX, on a mesh MeshHalfX by MeshHalfZ
// meters about the origin.
struct Field
{
    float64 SideX = 0.0;
    float32 MeshHalfX = 0.0f;
    float32 MeshHalfZ = 0.0f;
    // Seconds of game time for one walk across, through the crossing.
    float64 WalkSeconds = 0.0;
};

// Walks of 44 to 65 m. The last agent of a group arrives within 40 s.
constexpr Field kNearField{22.0, 48.0f, 48.0f, 40.0};
// The near field round a 6 m by 30 m block: the last agent of the lanes round it arrives within 80 s.
constexpr Field kBlockedField{22.0, 48.0f, 48.0f, 80.0};
// Walks of 200 to 206 m on a mesh 750 m by 300 m. The last agent arrives within 90 s.
constexpr Field kFarField{100.0, 375.0f, 150.0f, 90.0};
// The steps a frame of the game that reported agents reading Arrived far from their goals.
constexpr uint32 kManySteps = 16;
// One agent next to a block 3 m high on a mesh 128 m square: a walk of at most 10 m and its stop take less than 10 s.
constexpr Field kBlockField{0.0, 64.0f, 64.0f, 10.0};
// The block's middle, and the top of the block, 3 m above the ground. Its sides are 12 m along x and 8 m along z,
// so its top lies on two mesh tiles, either side of z = 0.
constexpr float32 kBlockX = -30.0f;
constexpr float64 kBlockTop = 3.0;
// The line, 1.2 m north of the tiles' seam, on which the agents stand and their goals lie.
constexpr float64 kLaneZ = 1.2;
// Points on the ground east of the block, 4 m and 9 m from its side.
constexpr float64 kBesideBlockX = kBlockX + 10.0;
constexpr float64 kAwayFromBlockX = kBlockX + 15.0;
// Meters within which an agent stands at a height: the ground, or the top of the block.
constexpr float64 kHeightTolerance = 0.1;

// A pen of four walls 2 m high round a 6 m square at (0, kPenZ): the middle of each wall is kPenWallOffset m from the
// pen's center, and each wall is 7 m long and 0.5 m thick.
constexpr float32 kPenZ = 36.0f;
constexpr float32 kPenWallOffset = 3.25f;
constexpr float32 kPenWallHalfLength = 3.5f;
constexpr float32 kPenWallHalfThickness = 0.25f;
// One agent 16 m south of the pen's center on the near field's mesh: its walk into the pen and its stop take less
// than 10 s. A game opens or closes the pen kPenChangeSeconds into the walk.
constexpr Field kPenField{0.0, 48.0f, 48.0f, 10.0};
constexpr float64 kPenStartZ = kPenZ - 16.0;
constexpr float64 kPenChangeSeconds = 1.0;

// One agent with no order at the origin and walkers near it on a mesh 32 m square: a walk of at most 11 m and its stop
// take less than 10 s.
constexpr Field kIdleAgentField{0.0, 16.0f, 16.0f, 10.0};
// Meters from the agent with no order to the walker's goal on +X: beyond the two radii of the default agents, and
// within the 12 radii at which the walker keeps its separation from that agent.
constexpr float64 kGoalsNearIdleAgent[] = {1.5, 2.0, 3.0, 4.0};
// Meters from the agent with no order to a goal within the two radii of the default agents.
constexpr float64 kGoalAtIdleAgent = 0.6;
// Meters from its goal at which a walker starts.
constexpr float64 kApproachMeters = 6.0;
// Meters that the crowd's collision pass lets two bodies overlap in a step before it pushes them apart, and that it
// moves an agent with no order that a walker touches.
constexpr float64 kOverlapTolerance = 0.02;

// A wall along z = 0 on a mesh 32 m square, with a door 2.4 m wide about x = 0 between two boxes 10 m long. A walk of
// at most 16 m, after a stream of walkers went through the door, takes less than 20 s.
constexpr Field kDoorwayField{0.0, 16.0f, 16.0f, 20.0};
constexpr float32 kDoorWallX = 6.2f;
constexpr float32 kDoorWallHalfLength = 5.0f;
constexpr float32 kDoorWallHalfThickness = 0.25f;
// The stream: walkers in two files 0.8 m apart, kSpacing apart in each file, that start south of the door and walk to
// goals in a row 9 m north of the wall.
constexpr uint32 kStreamWalkers = 8;
constexpr float64 kStreamFileX = 0.4;
constexpr float64 kStreamStartZ = -4.0;
constexpr float64 kStreamGoalZ = 9.0;
// The walker ordered into the door starts 6 m north of it.
constexpr float64 kDoorApproachZ = 6.0;
// An agent with an order that an agent in the door holds up: it starts 4 m north of the door, is ordered to a point 8 m
// south of it, and waits at the door for kWaiterSeconds before a walker is ordered to the point where it waits.
constexpr float64 kWaiterStartZ = 4.0;
constexpr float64 kWaiterGoalZ = -8.0;
constexpr float64 kWaiterSeconds = 5.0;
// That walker starts 9 m north of the door, and comes to the waiting agent along the line to the door's middle.
constexpr float64 kWaiterApproachZ = 9.0;
// Boxes from the ends of the door's boxes past the edges of the mesh: the door is the only way, so the agent with an
// order waits there and takes no way round.
constexpr float32 kDoorWallEndX = 14.0f;
constexpr float32 kDoorWallEndHalfLength = 3.0f;

// Streams that cross goals for kCrossingSeconds of game time: the groups of rows 0 to 4 on the west side walk to and fro
// between their blocks at x = -SideX and x = SideX; the groups of the east side walk to and fro inside a block in the
// middle of the same row, which the streams walk through. Each agent has a goal of its own in each block.
constexpr float64 kCrossingSeconds = 180.0;
// Meters between two goals of a block. Two goals of the run lie at least 1.84 m apart, more than the touch distance of
// the default agents (IsHeldOffGoal, 1.25 m): an agent that stands on its own goal stands on no other goal.
constexpr float64 kGoalSpacing = 2.6;
// An arrival farther than this from the goal, in meters, is one that a game sees as short of its goal.
constexpr float64 kShortArrivalMeters = 1.0;
// The most arrivals of the crossing run, as a fraction of all, that may end farther than kShortArrivalMeters from the
// goal while another agent covers the goal.
constexpr float64 kCoveredShortArrivalFraction = 0.01;

// An agent with no order: placed and never ordered, or ordered to its place and arrived there.
enum class IdleAgent : uint8
{
    NeverOrdered,
    Arrived,
};

// The ways a walker comes to its goal at (goalX, 0, 0), with the agent with no order at the origin: toward the agent,
// which stands beyond the goal; past it, from behind and beside it; from the side; and from straight behind it, so that
// it stands on the walker's line to the goal.
constexpr std::array<const char*, 4> kApproachNames = {"toward", "past", "beside", "from behind"};

std::array<Mathematics::WorldPosition, 4> ApproachStarts(float64 goalX)
{
    return {{{goalX + kApproachMeters, 0.0, 0.0},
             {-kApproachMeters, 0.0, 3.0},
             {goalX, 0.0, kApproachMeters},
             {-kApproachMeters, 0.0, 0.0}}};
}

// The arrival tolerance of a group ordered to one point: StoppingDistance plus the half-disc pile
// (Testing::ApproachPileRadius). A crowd agent arrives within StoppingDistance, or once goal-holding
// neighbors stall it for 0.25 s by touch or by the avoidance stand-off (IsHeldOffGoal).
float64 PileTolerance(const Components::NavigationAgent& agent, uint32 groupSize)
{
    return agent.StoppingDistance + Testing::ApproachPileRadius(agent.Radius, groupSize);
}

uint32 GroupOf(size_t agentIndex)
{
    return static_cast<uint32>(agentIndex / kAgentsPerGroup);
}

float64 RowZ(uint32 row)
{
    return kRowStep * (static_cast<float64>(row) - 0.5 * static_cast<float64>(kRows - 1));
}

// The center of group `group`'s block: groups 0 to 4 on the west side, 5 to 9 on the east.
Mathematics::WorldPosition BlockCenter(const Field& field, uint32 group)
{
    return {group < kRows ? -field.SideX : field.SideX, 0.0, RowZ(group % kRows)};
}

// The goal of group `group`: the block center across the field in the mirrored row, so the groups'
// routes cross in the middle.
Mathematics::WorldPosition GroupGoal(const Field& field, uint32 group)
{
    return {group < kRows ? field.SideX : -field.SideX, 0.0, RowZ(kRows - 1 - group % kRows)};
}

// The goal of agent `index` (0 to 7) of a block about `center`: two columns along x and four rows along z, kGoalSpacing
// apart. Goal 7 - index lies opposite it through the block's center.
Mathematics::WorldPosition BlockGoal(const Mathematics::WorldPosition& center, uint32 index)
{
    const float64 column = static_cast<float64>(index / 4) - 0.5;
    const float64 row = static_cast<float64>(index % 4) - 1.5;
    return {center.X + kGoalSpacing * column, 0.0, center.Z + kGoalSpacing * row};
}

// The two goals that agent `index` of the crossing run walks between: for a stream (groups 0 to 4), its goal in the
// block on each side of its row; for a group of the middle (groups 5 to 9), its goal in the block in the middle of its
// row, and the opposite goal of a second block half a spacing off along x and z. No other agent has either goal.
std::array<Mathematics::WorldPosition, 2> CrossingGoals(const Field& field, size_t index)
{
    const uint32 group = GroupOf(index);
    const uint32 member = static_cast<uint32>(index % kAgentsPerGroup);
    const float64 rowZ = RowZ(group % kRows);
    if (group < kRows)
        return {BlockGoal({-field.SideX, 0.0, rowZ}, member), BlockGoal({field.SideX, 0.0, rowZ}, member)};
    const float64 offset = 0.5 * kGoalSpacing;
    return {BlockGoal({0.0, 0.0, rowZ}, member), BlockGoal({offset, 0.0, rowZ + offset}, kAgentsPerGroup - 1 - member)};
}

// The point behind group `group`'s block that it is ordered back to: no other group's goal.
Mathematics::WorldPosition ReturnPoint(const Field& field, uint32 group)
{
    const Mathematics::WorldPosition block = BlockCenter(field, group);
    return {block.X + (block.X < 0.0 ? -kReturnBeyond : kReturnBeyond), 0.0, block.Z};
}

// The agents of a run, the goal each was last given, and what the probe saw.
struct ArrivalLedger
{
    std::vector<ECS::EntityHandle> Agents;
    std::vector<Mathematics::WorldPosition> Goals;
    // False for a goal that no route reaches: there, only Arrived with PartialPath may show.
    std::vector<bool> Reachable;
    float64 Tolerance = 0.0;

    // Arrived readings outside the tolerance, and the first kViolationsShown as text.
    static constexpr size_t kViolationsShown = 8;
    uint32 Violations = 0;
    std::vector<std::string> FirstViolations;
    float64 WorstDistance = 0.0;
    uint64 ProbedSteps = 0;
    // When true, an arrival outside the tolerance is allowed when another agent covers the goal at the first Arrived
    // reading after the order (IsGoalCovered). The probe counts these arrivals in CoveredShortArrivals.
    bool AllowsArrivalAtACoveredGoal = false;
    uint32 CoveredShortArrivals = 0;
    // For each agent since its last order: it read Arrived, and it arrived outside the tolerance at a covered goal.
    std::vector<bool> ArrivalRead;
    std::vector<bool> ArrivedAtACoveredGoal;

    void Order(ECS::World& world, size_t index, const Mathematics::WorldPosition& goal)
    {
        EXPECT_TRUE(Navigation::SetDestination(world, Agents[index], goal));
        Goals[index] = goal;
        ArrivalRead.resize(Agents.size());
        ArrivedAtACoveredGoal.resize(Agents.size());
        ArrivalRead[index] = false;
        ArrivedAtACoveredGoal[index] = false;
    }

    // True when another agent covers the goal of agent `index`: its center lies nearer the goal than their two radii.
    bool IsGoalCovered(const ECS::World& world, size_t index) const
    {
        const float64 radius = world.GetComponent<Components::NavigationAgent>(Agents[index])->Radius;
        for (size_t other = 0; other < Agents.size(); ++other)
        {
            if (other == index)
                continue;
            const auto* state = world.GetComponent<Components::NavigationAgentState>(Agents[other]);
            const float64 otherRadius = world.GetComponent<Components::NavigationAgent>(Agents[other])->Radius;
            if (Testing::DistanceAcross(state->StepPosition, Goals[index]) < radius + otherRadius)
                return true;
        }
        return false;
    }

    void Probe(const ECS::World& world)
    {
        ++ProbedSteps;
        const ECS::SimulationClock& clock = world.GetSimulationClock();
        for (size_t index = 0; index < Agents.size(); ++index)
        {
            const Navigation::AgentStatus status = Navigation::ReadAgentStatus(world, Agents[index]);
            if (status.State != AgentState::Arrived)
                continue;
            const auto* state = world.GetComponent<Components::NavigationAgentState>(Agents[index]);
            const float64 distance = Testing::DistanceAcross(state->StepPosition, Goals[index]);
            if (AllowsArrivalAtACoveredGoal && !ArrivalRead[index])
            {
                ArrivalRead[index] = true;
                ArrivedAtACoveredGoal[index] = distance > Tolerance && IsGoalCovered(world, index);
                CoveredShortArrivals += ArrivedAtACoveredGoal[index] ? 1u : 0u;
            }
            const bool covered = AllowsArrivalAtACoveredGoal && ArrivedAtACoveredGoal[index];
            const bool allowed = Reachable[index] ? distance <= Tolerance || covered : status.PartialPath;
            if (allowed)
                continue;
            ++Violations;
            WorstDistance = std::max(WorstDistance, distance);
            if (FirstViolations.size() < kViolationsShown)
            {
                std::ostringstream text;
                text << "agent " << index << " reads Arrived" << (status.PartialPath ? " (partial path)" : "")
                     << " at tick " << clock.GetTick() << " (step " << clock.GetStepInFrame() << " of "
                     << clock.GetStepsThisFrame() << "), " << distance << " m from its goal ("
                     << Goals[index].X << ", " << Goals[index].Z << ")";
                FirstViolations.push_back(text.str());
            }
        }
    }

    std::string Report() const
    {
        std::string text = std::to_string(Violations) + " Arrived readings out of tolerance " +
                           std::to_string(Tolerance) + " m in " + std::to_string(ProbedSteps) +
                           " steps, worst " + std::to_string(WorstDistance) + " m";
        for (const std::string& line : FirstViolations)
            text += "\n  " + line;
        return text;
    }
};

// At tick Tick, a game's simulation system orders the agents First to Last - 1 to their group's
// ReturnPoint.
struct StepOrder
{
    uint64 Tick = 0;
    size_t First = 0;
    size_t Last = 0;
};

// Takes the place of a system that another module owns, or of one the test runs itself.
class StandInSystem : public ECS::ISystem
{
public:
    const char* GetName() const override { return "StandIn"; }
    void Update(ECS::World&, float32) override {}
};

// At each simulation step, after the movement: every agent that reads Arrived against its goal.
class ArrivalProbe : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;

    explicit ArrivalProbe(ArrivalLedger* ledger) : m_Ledger(ledger) {}

    const char* GetName() const override { return "ArrivalProbe"; }
    void Update(ECS::World& world, float32) override { m_Ledger->Probe(world); }

private:
    ArrivalLedger* m_Ledger;
};

// A game's simulation system after the probe that gives the orders of a StepOrder at its tick.
class OrderBetweenSteps : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;

    OrderBetweenSteps(ArrivalLedger* ledger, Field field, StepOrder order)
        : m_Ledger(ledger), m_Field(field), m_Order(order)
    {
    }

    const char* GetName() const override { return "OrderBetweenSteps"; }
    void Update(ECS::World& world, float32) override
    {
        if (world.GetSimulationClock().GetTick() != m_Order.Tick)
            return;
        for (size_t index = m_Order.First; index < m_Order.Last; ++index)
            m_Ledger->Order(world, index, ReturnPoint(m_Field, GroupOf(index)));
    }

private:
    ArrivalLedger* m_Ledger;
    Field m_Field;
    StepOrder m_Order;
};

class NavigationArrivalTest : public ::testing::Test
{
protected:
    void SetUp() override { StartWorld(); }

    void TearDown() override { StopWorld(); }

    void StartWorld()
    {
        NavigationService::Initialize();
        world = std::make_unique<ECS::World>();
        RegisterNavigationWorldHooks(*world);
        ledger = ArrivalLedger{};
    }

    void StopWorld()
    {
        systems.reset();
        bake.reset();
        world.reset();
        ECS::ComponentRegistry::Clear();
        NavigationService::Shutdown();
    }

    void RestartWorld()
    {
        StopWorld();
        StartWorld();
    }

    // A mesh surface over level ground, the field's mesh about the origin, baked by one NavigationSurfaceSystem
    // in at most kBakeUpdates updates. One system holds the bake: a new system per update starts it again.
    // Returns false, with the bake's state as a failure, when the bake does not finish.
    bool BakeMesh()
    {
        constexpr int32 kBakeUpdates = 64;
        Testing::CreateGroundPlane(*world);
        auto entity = world->Create();
        Components::NavigationSurface navigation{};
        navigation.FitBounds = false;
        navigation.Extent = {field.MeshHalfX, 10.0f, field.MeshHalfZ};
        entity.Set(navigation);
        world->ProcessCommands();
        surface = entity.GetHandle();
        bake = std::make_unique<NavigationSurfaceSystem>();
        for (int32 update = 0; update < kBakeUpdates && entity.Get<Components::NavigationSurface>()->BakePhase !=
                                                            Components::NavigationBakePhase::Baked;
             ++update)
        {
            bake->Update(*world, 1.0f / 60.0f);
            world->ProcessCommands();
        }
        const auto& baked = *entity.Get<Components::NavigationSurface>();
        EXPECT_EQ(baked.BakePhase, Components::NavigationBakePhase::Baked)
            << "after " << kBakeUpdates << " updates: " << Navigation::FormatBakeStatus(baked);
        return baked.BakePhase == Components::NavigationBakePhase::Baked;
    }

    // Steps `bake` until every queued dirty-tile rebake finishes applying to the mesh.
    bool SettleRebake()
    {
        constexpr int32 kBakeUpdates = 64;
        for (int32 update = 0; update < kBakeUpdates; ++update)
        {
            bake->Update(*world, 1.0f / 60.0f);
            world->ProcessCommands();
            const auto& baked = *world->GetComponent<Components::NavigationSurface>(surface);
            if (baked.BakePhase == Components::NavigationBakePhase::Baked && baked.TilesDirty == 0 &&
                baked.TilesBaking == 0)
                return true;
        }
        const auto& baked = *world->GetComponent<Components::NavigationSurface>(surface);
        ADD_FAILURE() << "dirty-tile rebake did not settle after " << kBakeUpdates
                      << " updates: " << Navigation::FormatBakeStatus(baked);
        return false;
    }

    // A static box 2 m high: `halfX` by `halfZ` meters about (x, z).
    ECS::Entity AddBox(float32 x, float32 z, float32 halfX, float32 halfZ)
    {
        ECS::Entity box = Testing::CreateTurnedBox(*world, x, 1.0f, z, halfX, 1.0f, halfZ, 1.0f, 0.0f);
        world->ProcessCommands();
        return box;
    }

    // The pen's north, west and east walls.
    void AddPenSideWalls()
    {
        AddBox(0.0f, kPenZ + kPenWallOffset, kPenWallHalfLength, kPenWallHalfThickness);
        AddBox(-kPenWallOffset, kPenZ, kPenWallHalfThickness, kPenWallHalfLength);
        AddBox(kPenWallOffset, kPenZ, kPenWallHalfThickness, kPenWallHalfLength);
    }

    ECS::Entity AddPenSouthWall()
    {
        return AddBox(0.0f, kPenZ - kPenWallOffset, kPenWallHalfLength, kPenWallHalfThickness);
    }

    // A game that removed or placed the pen's south wall asks for a rebake of the tiles under it.
    void MarkPenSouthWallDirty()
    {
        const float64 wallZ = kPenZ - kPenWallOffset;
        EXPECT_TRUE(Navigation::MarkDirty(*world, surface, {-kPenWallHalfLength, 0.0, wallZ - kPenWallHalfThickness},
                                          {kPenWallHalfLength, 2.0, wallZ + kPenWallHalfThickness}));
    }

    // A solid block of six static boxes, 4 m square and 3 m high, that touch: 12 m by 8 m about (kBlockX, 0). The bake
    // walks the ground inside one box of that size, under its top, but the inside of a 4 m box is too small to walk.
    void AddBlock()
    {
        for (const float32 z : {-2.0f, 2.0f})
            for (const float32 x : {kBlockX - 4.0f, kBlockX, kBlockX + 4.0f})
                Testing::CreateTurnedBox(*world, x, 1.5f, z, 2.0f, 1.5f, 2.0f, 1.0f, 0.0f);
        world->ProcessCommands();
    }

    // One agent placed at `start` and ordered to `goal`. At a goal that no route reaches, the probe allows Arrived
    // only with PartialPath; at a reachable goal, only within the agent's Stopping Distance.
    void OrderOneAgent(const Mathematics::WorldPosition& start, const Mathematics::WorldPosition& goal, bool reachable)
    {
        ledger.Agents.push_back(CreateAgent(start));
        ledger.Goals.push_back({});
        ledger.Reachable.push_back(reachable);
        ledger.Tolerance = Components::NavigationAgent{}.StoppingDistance;
        ledger.Order(*world, 0, goal);
    }

    // One agent placed at `start` and ordered to `goal`, stepped for the field's walk. Its goal counts as one that
    // no route reaches, so the probe allows Arrived only with PartialPath. Returns the agent's status at the end.
    Navigation::AgentStatus WalkOneAgent(const Mathematics::WorldPosition& start, const Mathematics::WorldPosition& goal,
                                         uint32 stepsPerFrame)
    {
        OrderOneAgent(start, goal, false);
        Schedule(stepsPerFrame);
        const uint32 frames = FramesOf(field.WalkSeconds, stepsPerFrame);
        for (uint32 frame = 0; frame < frames; ++frame)
            RunFrame(stepsPerFrame);
        EXPECT_EQ(ledger.Violations, 0u) << ledger.Report();
        return Navigation::ReadAgentStatus(*world, ledger.Agents[0]);
    }

    // Meters across from the agent to the last point of its path; -1 when it holds no path.
    float64 DistanceToPathEnd(ECS::EntityHandle agent) const
    {
        const auto* state = world->GetComponent<Components::NavigationAgentState>(agent);
        const Pathfinding::PathHandle path{state->PathIndex, state->PathGeneration};
        const Pathfinding::PathBuffer& paths = NavigationService::Get().GetPathBuffer();
        const uint32 points = path.IsValid() ? paths.GetPointCount(path) : 0u;
        if (points == 0)
            return -1.0;
        return Testing::DistanceAcross(state->StepPosition, paths.GetPoint(path, points - 1));
    }

    // An agent with the default configuration, as a game places it.
    ECS::EntityHandle CreateAgent(const Mathematics::WorldPosition& position)
    {
        auto entity = world->Create();
        entity.Set(Components::NavigationAgent{});
        Components::Transform transform{};
        transform.Position = position;
        entity.Set(transform);
        Components::WorldTransform worldTransform{};
        worldTransform.Position = position;
        entity.Set(worldTransform);
        world->ProcessCommands();
        return entity.GetHandle();
    }

    // 80 agents in ten blocks of 2 rows of 4, each block ordered to its own point across the field.
    void OrderTheGroups()
    {
        for (uint32 group = 0; group < kGroups; ++group)
        {
            const Mathematics::WorldPosition center = BlockCenter(field, group);
            const float64 away = center.X < 0.0 ? -1.0 : 1.0;
            for (uint32 index = 0; index < kAgentsPerGroup; ++index)
            {
                const float64 row = static_cast<float64>(index / 4);
                const float64 column = static_cast<float64>(index % 4) - 1.5;
                ledger.Agents.push_back(
                    CreateAgent({center.X + away * kSpacing * row, 0.0, center.Z + kSpacing * column}));
                ledger.Goals.push_back({});
                ledger.Reachable.push_back(true);
                ledger.Order(*world, ledger.Agents.size() - 1, GroupGoal(field, group));
            }
        }
        ledger.Tolerance = PileTolerance(Components::NavigationAgent{}, kAgentsPerGroup);
    }

    // The module's schedule at `stepsPerFrame` steps of 1/60 s in each frame of 1/60 s, with the probe after
    // the movement and a game's system after the probe for each of `orders`. The surface is baked by the
    // test, so a stand-in takes the scheduled bake.
    void Schedule(uint32 stepsPerFrame, const std::vector<StepOrder>& orders = {})
    {
        world->GetSimulationClock().SetMaxStepsPerFrame(stepsPerFrame);
        world->GetSimulationClock().SetTimeScale(static_cast<float64>(stepsPerFrame));
        systems = std::make_unique<ECS::SystemManager>();
        ECS::SystemScheduleBuilder builder;
        builder.Add<StandInSystem>("TransformHierarchy", ECS::SystemPhase::Extraction, 1, {});
        builder.Add<StandInSystem>("PhysicsWriteback", ECS::SystemPhase::Extraction, 7, {});
        builder.Add<StandInSystem>("NavigationSurfaceSystem", ECS::SystemPhase::Early, 10,
                                   {"TransformHierarchy", "PhysicsWriteback"});
        builder.Add<StandInSystem>("NavigationDebugSystem", ECS::SystemPhase::Render, 5, {});
        AddPathfindingSystemsToSchedule(builder);
        builder.Add<ArrivalProbe>("ArrivalProbe", ECS::SystemPhase::Early, 31, {"NavigationMovementSystem"}, &ledger);
        for (size_t index = 0; index < orders.size(); ++index)
            builder.Add<OrderBetweenSteps>("OrderBetweenSteps" + std::to_string(index), ECS::SystemPhase::Early, 32,
                                           {"ArrivalProbe"}, &ledger, field, orders[index]);
        builder.BuildAndRegisterWithWaves(*systems);
    }

    // One frame of 1/60 s; the frame must run `stepsPerFrame` steps.
    void RunFrame(uint32 stepsPerFrame)
    {
        systems->Update(*world, 1.0f / 60.0f);
        world->ProcessCommands();
        EXPECT_EQ(world->GetSimulationClock().GetStepsThisFrame(), stepsPerFrame);
    }

    // Frames of kManySteps steps for `seconds` of game time. Before each frame, the surface system of the bake rebakes
    // the tiles that MarkDirty queued, as the module's schedule runs it before the pathfinding.
    void RunFramesAndRebake(float64 seconds)
    {
        const uint32 frames = FramesOf(seconds, kManySteps);
        for (uint32 frame = 0; frame < frames; ++frame)
        {
            bake->Update(*world, 1.0f / 60.0f);
            world->ProcessCommands();
            RunFrame(kManySteps);
        }
    }

    static uint32 FramesOf(float64 seconds, uint32 stepsPerFrame)
    {
        return static_cast<uint32>(std::lround(seconds * 60.0 / static_cast<float64>(stepsPerFrame)));
    }

    bool ReadsArrived(size_t index) const
    {
        return Navigation::ReadAgentStatus(*world, ledger.Agents[index]).State == AgentState::Arrived;
    }

    uint32 CountArrived() const
    {
        uint32 arrived = 0;
        for (size_t index = 0; index < ledger.Agents.size(); ++index)
            arrived += ReadsArrived(index) ? 1u : 0u;
        return arrived;
    }

    // Each agent that does not read Arrived: its status and how far it stands from its goal.
    std::string NotArrived() const
    {
        std::ostringstream text;
        for (size_t index = 0; index < ledger.Agents.size(); ++index)
        {
            if (ReadsArrived(index))
                continue;
            text << "\n  agent " << index << ": "
                 << Navigation::FormatAgentStatus(Navigation::ReadAgentStatus(*world, ledger.Agents[index])) << ", "
                 << DistanceToGoal(index) << " m from its goal";
        }
        return text.str();
    }

    // Meters across from agent `index` to the goal it was last given.
    float64 DistanceToGoal(size_t index) const
    {
        const auto* state = world->GetComponent<Components::NavigationAgentState>(ledger.Agents[index]);
        return Testing::DistanceAcross(state->StepPosition, ledger.Goals[index]);
    }

    // Where the movement placed the agent in the last step; before that, where the game placed it.
    Mathematics::WorldPosition PositionOf(ECS::EntityHandle agent) const
    {
        const auto* state = world->GetComponent<Components::NavigationAgentState>(agent);
        if (state && state->HasStepPosition)
            return state->StepPosition;
        return world->GetComponent<Components::WorldTransform>(agent)->Position;
    }

    // An agent with the default configuration at the origin, with no order: never ordered, or ordered there and
    // arrived. Call it after Schedule.
    ECS::EntityHandle PlaceIdleAgent(IdleAgent kind)
    {
        const ECS::EntityHandle agent = CreateAgent({});
        if (kind == IdleAgent::NeverOrdered)
            return agent;
        EXPECT_TRUE(Navigation::SetDestination(*world, agent, {}));
        for (uint32 frame = 0; frame < 60 && Navigation::ReadAgentStatus(*world, agent).State != AgentState::Arrived;
             ++frame)
            RunFrame(1);
        EXPECT_EQ(Navigation::ReadAgentStatus(*world, agent).State, AgentState::Arrived)
            << "setup: the agent ordered to its place did not arrive";
        return agent;
    }

    // Steps the field's walk at one step a frame and returns the nearest, across, that any two of `bodies` came.
    float64 WalkAndMeasureNearestPair(std::span<const ECS::EntityHandle> bodies)
    {
        float64 nearest = std::numeric_limits<float64>::max();
        const uint32 frames = FramesOf(field.WalkSeconds, 1);
        for (uint32 frame = 0; frame < frames; ++frame)
        {
            RunFrame(1);
            for (size_t first = 0; first < bodies.size(); ++first)
                for (size_t second = first + 1; second < bodies.size(); ++second)
                    nearest = std::min(nearest,
                                       Testing::DistanceAcross(PositionOf(bodies[first]), PositionOf(bodies[second])));
        }
        return nearest;
    }

    // Orders the groups, steps one walk across at `stepsPerFrame`, and checks every step.
    void RunTheGroups(uint32 stepsPerFrame)
    {
        OrderTheGroups();
        Schedule(stepsPerFrame);
        const uint32 frames = FramesOf(field.WalkSeconds, stepsPerFrame);
        for (uint32 frame = 0; frame < frames; ++frame)
            RunFrame(stepsPerFrame);
        EXPECT_EQ(ledger.ProbedSteps, uint64{frames} * stepsPerFrame) << stepsPerFrame << " steps a frame";
        EXPECT_EQ(ledger.Violations, 0u) << stepsPerFrame << " steps a frame: " << ledger.Report();
        EXPECT_EQ(CountArrived(), kAgents) << stepsPerFrame << " steps a frame:" << NotArrived();
    }

    Field field = kNearField;
    std::unique_ptr<ECS::World> world;
    std::unique_ptr<ECS::SystemManager> systems;
    // The surface system that baked the mesh, and the surface.
    std::unique_ptr<NavigationSurfaceSystem> bake;
    ECS::EntityHandle surface;
    ArrivalLedger ledger;
};

} // namespace

// Groups ordered 200 m across a mesh of 750 m by 300 m.
TEST_F(NavigationArrivalTest, EveryArrivedAgentOfEightyStandsAtItsGoalOnAFlatMesh)
{
    field = kFarField;
    for (const uint32 stepsPerFrame : kStepRates)
    {
        RestartWorld();
        ASSERT_TRUE(BakeMesh());
        RunTheGroups(stepsPerFrame);
    }
}

// A block 6 m by 30 m in the middle of the field: the three middle rows of each side walk around it.
TEST_F(NavigationArrivalTest, EveryArrivedAgentOfEightyStandsAtItsGoalAroundAnObstacle)
{
    field = kBlockedField;
    for (const uint32 stepsPerFrame : kStepRates)
    {
        RestartWorld();
        AddBox(0.0f, 0.0f, 3.0f, 15.0f);
        ASSERT_TRUE(BakeMesh());
        RunTheGroups(stepsPerFrame);
    }
}

// The game's frame code sees an agent read Arrived and, in that frame, orders it to a point behind its
// block. From then on the agent reads Arrived only at its new goal.
TEST_F(NavigationArrivalTest, AnAgentOrderedOnInTheFrameItArrivesReadsArrivedOnlyAtItsNewGoal)
{
    ASSERT_TRUE(BakeMesh());
    OrderTheGroups();
    Schedule(kManySteps);
    std::vector<bool> sentBack(kAgents, false);
    uint32 sent = 0;
    const uint32 frames = FramesOf(2.0 * field.WalkSeconds, kManySteps);
    for (uint32 frame = 0; frame < frames; ++frame)
    {
        RunFrame(kManySteps);
        for (size_t index = 0; index < kAgents; ++index)
        {
            if (sentBack[index] || !ReadsArrived(index))
                continue;
            ledger.Order(*world, index, ReturnPoint(field, GroupOf(index)));
            sentBack[index] = true;
            ++sent;
        }
    }
    EXPECT_EQ(sent, kAgents) << "agents that arrived at their first goal";
    EXPECT_EQ(ledger.ProbedSteps, uint64{frames} * kManySteps);
    EXPECT_EQ(ledger.Violations, 0u) << ledger.Report();
    EXPECT_EQ(CountArrived(), kAgents) << "agents that arrived back behind their block:" << NotArrived();
}

// A game's simulation system orders two groups back between steps 8 and 9 of a frame of 16 while
// they walk, and two other groups after they arrived.
TEST_F(NavigationArrivalTest, AnAgentOrderedBetweenTwoStepsOfAFrameReadsArrivedOnlyAtItsNewGoal)
{
    ASSERT_TRUE(BakeMesh());
    OrderTheGroups();
    // Frame 12 (3.2 s, mid-walk) and frame 100 (26.7 s, after most arrived), each after its eighth step.
    const StepOrder walking{12 * kManySteps + kManySteps / 2, 0, 2 * kAgentsPerGroup};
    const StepOrder arrived{100 * kManySteps + kManySteps / 2, 5 * kAgentsPerGroup, 7 * kAgentsPerGroup};
    Schedule(kManySteps, {walking, arrived});
    const uint32 frames = FramesOf(2.0 * field.WalkSeconds, kManySteps);
    for (uint32 frame = 0; frame < frames; ++frame)
        RunFrame(kManySteps);
    for (const StepOrder& order : {walking, arrived})
        for (size_t index = order.First; index < order.Last; ++index)
            EXPECT_EQ(Testing::DistanceAcross(ledger.Goals[index], ReturnPoint(field, GroupOf(index))), 0.0)
                << "agent " << index << " was not ordered between steps";
    EXPECT_EQ(ledger.ProbedSteps, uint64{frames} * kManySteps);
    EXPECT_EQ(ledger.Violations, 0u) << ledger.Report();
    EXPECT_EQ(CountArrived(), kAgents) << NotArrived();
}

// A pen of four walls 2 m high round a 6 m square at (0, 36): group 0 is ordered to its center, which
// no route reaches, while the other groups cross the field. It never reads Arrived without PartialPath.
TEST_F(NavigationArrivalTest, AnAgentWhoseGoalNoRouteReachesNeverReadsArrivedThere)
{
    AddPenSouthWall();
    AddPenSideWalls();
    ASSERT_TRUE(BakeMesh());
    OrderTheGroups();
    for (size_t index = 0; index < kAgentsPerGroup; ++index)
    {
        ledger.Order(*world, index, {0.0, 0.0, kPenZ});
        ledger.Reachable[index] = false;
    }
    Schedule(kManySteps);
    const uint32 frames = FramesOf(field.WalkSeconds, kManySteps);
    for (uint32 frame = 0; frame < frames; ++frame)
        RunFrame(kManySteps);
    EXPECT_EQ(ledger.ProbedSteps, uint64{frames} * kManySteps);
    EXPECT_EQ(ledger.Violations, 0u) << ledger.Report();
    for (size_t index = 0; index < kAgentsPerGroup; ++index)
    {
        const Navigation::AgentStatus status = Navigation::ReadAgentStatus(*world, ledger.Agents[index]);
        EXPECT_TRUE(status.State != AgentState::Arrived || status.PartialPath)
            << "agent " << index << ": " << Navigation::FormatAgentStatus(status);
    }
}

// The agent walks with PartialPath to the center of the closed pen, and a game removes the pen's south wall. A later
// path reaches the center: the agent walks on into the pen and arrives at its center without PartialPath.
TEST_F(NavigationArrivalTest, AnAgentWhoseRouteOpensWhileItWalksArrivesAtItsDestination)
{
    field = kPenField;
    ECS::Entity southWall = AddPenSouthWall();
    AddPenSideWalls();
    ASSERT_TRUE(BakeMesh());
    OrderOneAgent({0.0, 0.0, kPenStartZ}, {0.0, 0.0, kPenZ}, true);
    Schedule(kManySteps);
    RunFramesAndRebake(kPenChangeSeconds);
    const Navigation::AgentStatus closed = Navigation::ReadAgentStatus(*world, ledger.Agents[0]);
    ASSERT_EQ(closed.State, AgentState::Walking) << Navigation::FormatAgentStatus(closed);
    ASSERT_TRUE(closed.PartialPath);

    southWall.Destroy();
    world->ProcessCommands();
    MarkPenSouthWallDirty();
    RunFramesAndRebake(field.WalkSeconds - kPenChangeSeconds);
    const Navigation::AgentStatus status = Navigation::ReadAgentStatus(*world, ledger.Agents[0]);
    EXPECT_EQ(status.State, AgentState::Arrived) << Navigation::FormatAgentStatus(status) << NotArrived();
    EXPECT_FALSE(status.PartialPath);
    EXPECT_EQ(ledger.Violations, 0u) << ledger.Report();
}

// The agent walks to the center of the pen through its open south side, and a game places the south wall. A later
// path ends outside the pen: the agent arrives at the end of that path with PartialPath.
TEST_F(NavigationArrivalTest, AnAgentWhoseRouteClosesWhileItWalksArrivesAtTheEndOfItsPath)
{
    field = kPenField;
    AddPenSideWalls();
    ASSERT_TRUE(BakeMesh());
    OrderOneAgent({0.0, 0.0, kPenStartZ}, {0.0, 0.0, kPenZ}, false);
    Schedule(kManySteps);
    RunFramesAndRebake(kPenChangeSeconds);
    const Navigation::AgentStatus open = Navigation::ReadAgentStatus(*world, ledger.Agents[0]);
    ASSERT_EQ(open.State, AgentState::Walking) << Navigation::FormatAgentStatus(open);
    ASSERT_FALSE(open.PartialPath);

    AddPenSouthWall();
    MarkPenSouthWallDirty();
    RunFramesAndRebake(field.WalkSeconds - kPenChangeSeconds);
    const Navigation::AgentStatus status = Navigation::ReadAgentStatus(*world, ledger.Agents[0]);
    EXPECT_EQ(status.State, AgentState::Arrived) << Navigation::FormatAgentStatus(status) << NotArrived();
    EXPECT_TRUE(status.PartialPath);
    const float64 toPathEnd = DistanceToPathEnd(ledger.Agents[0]);
    EXPECT_GE(toPathEnd, 0.0);
    EXPECT_LE(toPathEnd, Components::NavigationAgent{}.StoppingDistance);
    EXPECT_EQ(ledger.Violations, 0u) << ledger.Report();
}

// An agent placed inside a solid block stands on its top, which no route leaves, and is ordered to the ground beside
// it. Its first path ends at the top's edge on one tile; replans from where it walks end on the other, 1.2 m away.
// It arrives at the end of its path and reads Arrived with PartialPath.
TEST_F(NavigationArrivalTest, AnAgentPlacedInsideABlockArrivesAtTheEdgeOfItsTopNearestTheGoal)
{
    field = kBlockField;
    for (const uint32 stepsPerFrame : kStepRates)
    {
        RestartWorld();
        AddBlock();
        ASSERT_TRUE(BakeMesh());
        const Navigation::AgentStatus status = WalkOneAgent({kBlockX, 0.0, kLaneZ}, {kBesideBlockX, 0.0, kLaneZ}, stepsPerFrame);
        EXPECT_EQ(status.State, AgentState::Arrived)
            << stepsPerFrame << " steps a frame: " << Navigation::FormatAgentStatus(status) << NotArrived();
        EXPECT_TRUE(status.PartialPath) << stepsPerFrame << " steps a frame";
        const float64 toPathEnd = DistanceToPathEnd(ledger.Agents[0]);
        EXPECT_GE(toPathEnd, 0.0) << stepsPerFrame << " steps a frame";
        EXPECT_LE(toPathEnd, Components::NavigationAgent{}.StoppingDistance) << stepsPerFrame << " steps a frame";
    }
}

// A game places the agent on the top of the block on purpose and orders it to the ground beside the block.
TEST_F(NavigationArrivalTest, AnAgentPlacedOnTopOfABlockArrivesAtTheEdgeNearestTheGoal)
{
    field = kBlockField;
    AddBlock();
    ASSERT_TRUE(BakeMesh());
    const Navigation::AgentStatus status =
        WalkOneAgent({kBlockX, kBlockTop, kLaneZ}, {kBesideBlockX, 0.0, kLaneZ}, kManySteps);
    EXPECT_EQ(status.State, AgentState::Arrived) << Navigation::FormatAgentStatus(status) << NotArrived();
    EXPECT_TRUE(status.PartialPath);
    const auto* state = world->GetComponent<Components::NavigationAgentState>(ledger.Agents[0]);
    EXPECT_NEAR(state->StepPosition.Y, kBlockTop, kHeightTolerance);
    EXPECT_LE(DistanceToPathEnd(ledger.Agents[0]), Components::NavigationAgent{}.StoppingDistance);
}

// An agent on the ground is ordered to a point inside the block. The destination moves up onto the top of the block,
// which no route reaches, and the agent arrives on the ground beside the block.
TEST_F(NavigationArrivalTest, AnAgentOrderedIntoABlockArrivesOnTheGroundBesideIt)
{
    field = kBlockField;
    AddBlock();
    ASSERT_TRUE(BakeMesh());
    const Navigation::AgentStatus status = WalkOneAgent({kAwayFromBlockX, 0.0, kLaneZ}, {kBlockX, 0.0, kLaneZ}, kManySteps);
    EXPECT_EQ(status.State, AgentState::Arrived) << Navigation::FormatAgentStatus(status) << NotArrived();
    EXPECT_TRUE(status.PartialPath);
    const auto* state = world->GetComponent<Components::NavigationAgentState>(ledger.Agents[0]);
    EXPECT_NEAR(state->Destination.Y, kBlockTop, kHeightTolerance);
    EXPECT_NEAR(state->StepPosition.Y, 0.0, kHeightTolerance);
    EXPECT_LE(DistanceToPathEnd(ledger.Agents[0]), Components::NavigationAgent{}.StoppingDistance);
}

// A game orders the agent again to its goal as the agent reaches it, while older orders of other agents use up a
// solve budget of one solve a step. The agent waits for the path of its new order and then reads Arrived.
TEST_F(NavigationArrivalTest, AnAgentOrderedAgainAsItReachesItsGoalArrivesOnceItsNewPathIsSolved)
{
    // The other agents' orders, each solved in a step of its own before the agent's new order, and the meters from
    // its goal at which the agent is ordered again: it closes them in fewer steps than the other orders take.
    constexpr uint32 kOlderOrders = 60;
    constexpr float64 kOrderAgainWithin = 0.5;
    const Mathematics::WorldPosition goal{-5.0, 0.0, 0.0};
    ASSERT_TRUE(BakeMesh());
    OrderOneAgent({-10.0, 0.0, 0.0}, goal, true);
    std::vector<ECS::EntityHandle> others;
    for (uint32 index = 0; index < kOlderOrders; ++index)
        others.push_back(CreateAgent({30.0, 0.0, kSpacing * (static_cast<float64>(index) - 0.5 * kOlderOrders)}));
    Schedule(1);
    systems->GetSystem<NavigationPathfindingSystem>()->MaxPathSolvesPerFrame = 1;
    const uint32 frames = FramesOf(field.WalkSeconds, 1);
    for (uint32 frame = 0; frame < frames && DistanceToGoal(0) > kOrderAgainWithin; ++frame)
        RunFrame(1);
    ASSERT_EQ(Navigation::ReadAgentStatus(*world, ledger.Agents[0]).State, AgentState::Walking)
        << DistanceToGoal(0) << " m from its goal";

    // The other orders take their places in the queue in the next step, the agent's new order in the step after it.
    for (const ECS::EntityHandle other : others)
    {
        const Mathematics::WorldPosition start =
            world->GetComponent<Components::NavigationAgentState>(other)->StepPosition;
        EXPECT_TRUE(Navigation::SetDestination(*world, other, {start.X + 10.0, 0.0, start.Z}));
    }
    RunFrame(1);
    ledger.Order(*world, 0, goal);
    RunFrame(1);
    ASSERT_EQ(Navigation::ReadAgentStatus(*world, ledger.Agents[0]).State, AgentState::Waiting)
        << "the new order was solved in its first step";

    for (uint32 frame = 0; frame < 2 * kOlderOrders; ++frame)
        RunFrame(1);
    const Navigation::AgentStatus status = Navigation::ReadAgentStatus(*world, ledger.Agents[0]);
    EXPECT_EQ(status.State, AgentState::Arrived)
        << Navigation::FormatAgentStatus(status) << ", " << DistanceToGoal(0) << " m from its goal";
    EXPECT_EQ(ledger.Violations, 0u) << ledger.Report();
}

// A crowd agent stands at its goal while a carving obstacle cuts the mesh under it so its path fails.
// It reads Failed, keeps its order and retries its path, and arrives on the step a solved path lands.
TEST_F(NavigationArrivalTest, AnAgentWhosePathFailedAtItsGoalKeepsItsOrderAndArrivesOnceSolved)
{
    // A 24 m carve covers the center 32 m tile around the origin (corner at 22.6 m) so no polygon AABB overlaps
    // either FindPath's 4-radius search (2 m) or the crowd's recovery box (4.8 m), while outer tiles keep the mesh up.
    constexpr float32 kCarveRadius = 24.0f;
    constexpr float32 kCarveHeight = 2.0f;
    constexpr float64 kFailedWaitSeconds = 0.5;
    constexpr float64 kRecoveryWaitSeconds = 1.0;
    const Mathematics::WorldPosition goal{0.0, 0.0, 0.0};

    ASSERT_TRUE(BakeMesh());
    const ECS::EntityHandle firstOther = CreateAgent({30.0, 0.0, 0.0});
    const ECS::EntityHandle secondOther = CreateAgent({30.0, 0.0, 2.0});
    Schedule(1);
    auto* pathfinding = systems->GetSystem<NavigationPathfindingSystem>();
    ASSERT_NE(pathfinding, nullptr);
    pathfinding->MaxPathSolvesPerFrame = 1;

    // Two older orders hold a one-solve-a-step queue so the agent's order checks its destination on open ground,
    // joins the crowd at its goal, and waits Pending for one step before the carve cuts the mesh under it.
    ASSERT_TRUE(Navigation::SetDestination(*world, firstOther, {34.0, 0.0, 0.0}));
    ASSERT_TRUE(Navigation::SetDestination(*world, secondOther, {34.0, 0.0, 2.0}));
    RunFrame(1);
    OrderOneAgent(goal, goal, true);
    const ECS::EntityHandle agent = ledger.Agents[0];
    RunFrame(1);
    Navigation::ClearDestination(*world, firstOther);
    Navigation::ClearDestination(*world, secondOther);

    const auto* pendingState = world->GetComponent<Components::NavigationAgentState>(agent);
    ASSERT_NE(pendingState, nullptr);
    ASSERT_EQ(Navigation::ReadAgentStatus(*world, agent).State, AgentState::Waiting);
    ASSERT_TRUE(pendingState->HasDestination);
    ASSERT_GE(pendingState->CrowdAgentHandle, 0);
    ASSERT_LE(DistanceToGoal(0), Components::NavigationAgent{}.StoppingDistance);
    const Mathematics::WorldPosition orderedDestination = pendingState->Destination;

    ECS::Entity obstacle = world->Create();
    obstacle.Set(Components::NavigationObstacle{kCarveRadius, kCarveHeight, true});
    Components::WorldTransform obstacleTransform{};
    obstacleTransform.Position = goal;
    obstacleTransform.Version = 1u;
    obstacle.Set(obstacleTransform);
    world->ProcessCommands();
    ASSERT_TRUE(SettleRebake());

    // The queued solve fails while the agent stands in the crowd at its goal: it reads Failed and keeps its order.
    RunFrame(1);
    {
        const auto* failedState = world->GetComponent<Components::NavigationAgentState>(agent);
        const Navigation::AgentStatus failedStatus = Navigation::ReadAgentStatus(*world, agent);
        EXPECT_EQ(failedState->Status, Pathfinding::PathStatus::Failed);
        EXPECT_EQ(failedStatus.State, AgentState::Failed) << Navigation::FormatAgentStatus(failedStatus);
        EXPECT_TRUE(failedState->HasDestination);
        EXPECT_EQ(failedState->Destination, orderedDestination);
        EXPECT_GE(failedState->CrowdAgentHandle, 0);
        EXPECT_LE(DistanceToGoal(0), Components::NavigationAgent{}.StoppingDistance);
    }

    // Across more than kFailedPathRetrySeconds while the carve stays, the agent keeps reading Failed, keeps its order,
    // stays in the crowd, and retries its path.
    const uint64 solvedAfterFailure = pathfinding->GetStatistics().TotalSolved;
    const uint32 failedWaitFrames = FramesOf(kFailedWaitSeconds, 1);
    uint32 nonFailedFrames = 0;
    uint32 droppedOrderFrames = 0;
    uint32 changedDestinationFrames = 0;
    uint32 leftCrowdFrames = 0;
    for (uint32 frame = 0; frame < failedWaitFrames; ++frame)
    {
        RunFrame(1);
        const auto* state = world->GetComponent<Components::NavigationAgentState>(agent);
        const Navigation::AgentStatus status = Navigation::ReadAgentStatus(*world, agent);
        if (state->Status != Pathfinding::PathStatus::Failed || status.State != AgentState::Failed)
            ++nonFailedFrames;
        if (!state->HasDestination)
            ++droppedOrderFrames;
        if (state->Destination != orderedDestination)
            ++changedDestinationFrames;
        if (state->CrowdAgentHandle < 0)
            ++leftCrowdFrames;
    }
    EXPECT_EQ(nonFailedFrames, 0u);
    EXPECT_EQ(droppedOrderFrames, 0u);
    EXPECT_EQ(changedDestinationFrames, 0u);
    EXPECT_EQ(leftCrowdFrames, 0u);
    EXPECT_GT(pathfinding->GetStatistics().TotalSolved, solvedAfterFailure) << "the agent did not retry its failed path";

    // Once the obstacle is gone and the tile rebakes, the retry solves and the agent arrives in that same step.
    obstacle.Destroy();
    world->ProcessCommands();
    ASSERT_TRUE(SettleRebake());

    bool arrivedOnSolveStep = false;
    uint32 preSolveUnexpectedFrames = 0;
    const uint32 recoveryFrames = FramesOf(kRecoveryWaitSeconds, 1);
    for (uint32 frame = 0; frame < recoveryFrames; ++frame)
    {
        const uint64 solvedBeforeStep = pathfinding->GetStatistics().TotalSolved;
        RunFrame(1);
        const auto* state = world->GetComponent<Components::NavigationAgentState>(agent);
        const Navigation::AgentStatus status = Navigation::ReadAgentStatus(*world, agent);
        if (pathfinding->GetStatistics().TotalSolved == solvedBeforeStep)
        {
            if (state->Status != Pathfinding::PathStatus::Failed || status.State != AgentState::Failed ||
                !state->HasDestination)
                ++preSolveUnexpectedFrames;
            continue;
        }
        EXPECT_EQ(state->Status, Pathfinding::PathStatus::Complete);
        EXPECT_FALSE(state->HasDestination);
        EXPECT_EQ(status.State, AgentState::Arrived)
            << Navigation::FormatAgentStatus(status) << ", " << DistanceToGoal(0) << " m from its goal";
        EXPECT_FALSE(status.PartialPath);
        EXPECT_LE(DistanceToGoal(0), Components::NavigationAgent{}.StoppingDistance);
        arrivedOnSolveStep = true;
        break;
    }
    EXPECT_EQ(preSolveUnexpectedFrames, 0u);
    EXPECT_TRUE(arrivedOnSolveStep) << "the agent did not arrive when a solved path landed";
    EXPECT_EQ(ledger.Violations, 0u) << ledger.Report();
}

// A walker is ordered to a goal 1.5 to 4 m from an agent with no order (never ordered, or arrived), and comes toward
// that agent, past it, from the side or from behind it. It reads Arrived within its Stopping Distance of the goal, and
// the two bodies never overlap, and the walker does not push the other agent off its place.
TEST_F(NavigationArrivalTest, AWalkerArrivesAtAGoalNearAnAgentWithNoOrder)
{
    field = kIdleAgentField;
    const float64 twoRadii = 2.0 * Components::NavigationAgent{}.Radius;
    for (const IdleAgent kind : {IdleAgent::NeverOrdered, IdleAgent::Arrived})
        for (const float64 goalX : kGoalsNearIdleAgent)
            for (size_t approach = 0; approach < kApproachNames.size(); ++approach)
            {
                SCOPED_TRACE(testing::Message() << (kind == IdleAgent::Arrived ? "arrived" : "never ordered")
                                                << " agent, goal " << goalX << " m from it, "
                                                << kApproachNames[approach]);
                RestartWorld();
                ASSERT_TRUE(BakeMesh());
                Schedule(1);
                const ECS::EntityHandle idle = PlaceIdleAgent(kind);
                OrderOneAgent(ApproachStarts(goalX)[approach], {goalX, 0.0, 0.0}, true);
                const float64 nearest = WalkAndMeasureNearestPair(std::array{ledger.Agents[0], idle});

                const Navigation::AgentStatus status = Navigation::ReadAgentStatus(*world, ledger.Agents[0]);
                EXPECT_EQ(status.State, AgentState::Arrived)
                    << Navigation::FormatAgentStatus(status) << ", " << DistanceToGoal(0) << " m from its goal";
                EXPECT_EQ(ledger.Violations, 0u) << ledger.Report();
                EXPECT_GE(nearest, twoRadii - kOverlapTolerance) << "the walker overlapped the agent with no order";
                EXPECT_LE(Testing::DistanceAcross(PositionOf(idle), {}), kOverlapTolerance)
                    << "the walker pushed the agent with no order off its place";
            }
}

// A goal 0.6 m from an agent with no order lies within the two radii of their bodies. The walker arrives at the body: at a
// never-ordered agent by touch (CrowdManager::IsAgentAtTargetMember), at an arrived agent by the crowd's held-off time.
// The bodies never overlap, and the walker does not push the other agent off its place.
TEST_F(NavigationArrivalTest, AWalkerWhoseGoalLiesAtAnAgentWithNoOrderArrivesAtItsBody)
{
    field = kIdleAgentField;
    const float64 twoRadii = 2.0 * Components::NavigationAgent{}.Radius;
    for (const IdleAgent kind : {IdleAgent::NeverOrdered, IdleAgent::Arrived})
        for (size_t approach = 0; approach < kApproachNames.size(); ++approach)
        {
            SCOPED_TRACE(testing::Message() << (kind == IdleAgent::Arrived ? "arrived" : "never ordered") << " agent, "
                                            << kApproachNames[approach]);
            RestartWorld();
            ASSERT_TRUE(BakeMesh());
            Schedule(1);
            const ECS::EntityHandle idle = PlaceIdleAgent(kind);
            OrderOneAgent(ApproachStarts(kGoalAtIdleAgent)[approach], {kGoalAtIdleAgent, 0.0, 0.0}, true);
            const float64 nearest = WalkAndMeasureNearestPair(std::array{ledger.Agents[0], idle});

            const Navigation::AgentStatus status = Navigation::ReadAgentStatus(*world, ledger.Agents[0]);
            EXPECT_EQ(status.State, AgentState::Arrived)
                << Navigation::FormatAgentStatus(status) << ", " << DistanceToGoal(0) << " m from its goal";
            EXPECT_GE(nearest, twoRadii - kOverlapTolerance) << "the walker overlapped the agent with no order";
            EXPECT_LE(Testing::DistanceAcross(PositionOf(idle), {}), kOverlapTolerance)
                << "the walker pushed the agent with no order off its place";
        }
}

// Two, then eight walkers in a row are ordered to goals in a row one diameter apart. Each arrives nearer its own goal
// than its neighbors' goals, and no two bodies overlap on the way or at the end: the walkers do not pile on one point. A
// walker whose goal a neighbor's body covers arrives when that neighbor holds it off (the crowd's held-off time).
TEST_F(NavigationArrivalTest, WalkersOrderedToGoalsOneDiameterApartStandApartAtTheirGoals)
{
    field = kIdleAgentField;
    const float64 radius = Components::NavigationAgent{}.Radius;
    for (const uint32 walkers : {2u, 8u})
    {
        SCOPED_TRACE(testing::Message() << walkers << " walkers");
        RestartWorld();
        ASSERT_TRUE(BakeMesh());
        Schedule(1);
        const float64 middle = 0.5 * static_cast<float64>(walkers - 1);
        for (uint32 index = 0; index < walkers; ++index)
        {
            const float64 lane = static_cast<float64>(index) - middle;
            ledger.Agents.push_back(CreateAgent({-kApproachMeters, 0.0, kSpacing * lane}));
            ledger.Goals.push_back({});
            ledger.Reachable.push_back(true);
            ledger.Order(*world, index, {0.0, 0.0, 2.0 * radius * lane});
        }
        ledger.Tolerance = radius;
        const float64 nearest = WalkAndMeasureNearestPair(ledger.Agents);

        EXPECT_EQ(CountArrived(), walkers) << NotArrived();
        EXPECT_EQ(ledger.Violations, 0u) << ledger.Report();
        EXPECT_GE(nearest, 2.0 * radius - kOverlapTolerance) << "two walkers overlapped";
    }
}

// A walker is ordered into a door 2.4 m wide while a stream of 8 walkers walks through the door. A walker of the stream
// that passes over the door does not stand there: the walker reads Arrived only within its Stopping Distance of the
// door, and the stream walks on to its goals.
TEST_F(NavigationArrivalTest, AWalkerOrderedIntoADoorThatAStreamWalksThroughArrivesInTheDoor)
{
    field = kDoorwayField;
    AddBox(-kDoorWallX, 0.0f, kDoorWallHalfLength, kDoorWallHalfThickness);
    AddBox(kDoorWallX, 0.0f, kDoorWallHalfLength, kDoorWallHalfThickness);
    ASSERT_TRUE(BakeMesh());
    Schedule(1);
    OrderOneAgent({0.0, 0.0, kDoorApproachZ}, {}, true);
    std::vector<ECS::EntityHandle> stream;
    for (uint32 index = 0; index < kStreamWalkers; ++index)
    {
        const float64 file = index % 2 == 0 ? -kStreamFileX : kStreamFileX;
        const float64 lane = static_cast<float64>(index) - 0.5 * static_cast<float64>(kStreamWalkers - 1);
        stream.push_back(CreateAgent({file, 0.0, kStreamStartZ - kSpacing * static_cast<float64>(index)}));
        EXPECT_TRUE(Navigation::SetDestination(*world, stream.back(), {kSpacing * lane, 0.0, kStreamGoalZ}));
    }
    const uint32 frames = FramesOf(field.WalkSeconds, 1);
    for (uint32 frame = 0; frame < frames; ++frame)
        RunFrame(1);

    const Navigation::AgentStatus status = Navigation::ReadAgentStatus(*world, ledger.Agents[0]);
    EXPECT_EQ(status.State, AgentState::Arrived)
        << Navigation::FormatAgentStatus(status) << ", " << DistanceToGoal(0) << " m from the door";
    EXPECT_EQ(ledger.Violations, 0u) << ledger.Report();
    uint32 streamArrived = 0;
    for (const ECS::EntityHandle walker : stream)
        streamArrived += Navigation::ReadAgentStatus(*world, walker).State == AgentState::Arrived ? 1u : 0u;
    EXPECT_EQ(streamArrived, kStreamWalkers);
}

// An agent with Body Holds Place stands in a door 2.4 m wide, and an agent with an order waits at the door. A walker
// ordered to the point where that agent waits arrives beside it, as that agent stood for the wait for a holder.
TEST_F(NavigationArrivalTest, AWalkerOrderedToWhereAnAgentWaitsAtADoorArrivesBesideIt)
{
    field = kDoorwayField;
    AddBox(-kDoorWallX, 0.0f, kDoorWallHalfLength, kDoorWallHalfThickness);
    AddBox(kDoorWallX, 0.0f, kDoorWallHalfLength, kDoorWallHalfThickness);
    AddBox(-kDoorWallEndX, 0.0f, kDoorWallEndHalfLength, kDoorWallHalfThickness);
    AddBox(kDoorWallEndX, 0.0f, kDoorWallEndHalfLength, kDoorWallHalfThickness);
    ASSERT_TRUE(BakeMesh());
    Schedule(1);
    const ECS::EntityHandle door = CreateAgent({});
    world->GetComponentForWrite<Components::NavigationAgent>(door)->GridBody =
        Components::NavigationGridBody::HoldsPlace;
    world->ProcessCommands();
    const ECS::EntityHandle waiter = CreateAgent({0.0, 0.0, kWaiterStartZ});
    EXPECT_TRUE(Navigation::SetDestination(*world, waiter, {0.0, 0.0, kWaiterGoalZ}));
    for (uint32 frame = 0; frame < FramesOf(kWaiterSeconds, 1); ++frame)
        RunFrame(1);
    const Navigation::AgentStatus waiting = Navigation::ReadAgentStatus(*world, waiter);
    ASSERT_EQ(waiting.Reason, Navigation::StatusReason::BlockedByAgent) << Navigation::FormatAgentStatus(waiting);

    const Mathematics::WorldPosition point = PositionOf(waiter);
    const ECS::EntityHandle walker = CreateAgent({0.0, 0.0, kWaiterApproachZ});
    EXPECT_TRUE(Navigation::SetDestination(*world, walker, point));
    for (uint32 frame = 0; frame < FramesOf(field.WalkSeconds, 1); ++frame)
        RunFrame(1);
    const Navigation::AgentStatus status = Navigation::ReadAgentStatus(*world, walker);
    const float64 distance = Testing::DistanceAcross(PositionOf(walker), point);
    EXPECT_EQ(status.State, AgentState::Arrived) << Navigation::FormatAgentStatus(status) << ", " << distance << " m";
    // Beside the waiting agent: within three radii of the point.
    EXPECT_LE(distance, 3.0 * Components::NavigationAgent{}.Radius);
}

// Streams cross the goals of the groups in the middle of each row while every group walks to and fro between its two
// goals, for three minutes at 16 steps a frame. The game reads each agent at each frame and orders an agent that reads
// Arrived to its other goal. An agent reads Arrived farther than 1 m from its goal only when another agent covers that
// goal as it arrives, and such arrivals stay rare. No agent stands for good.
TEST_F(NavigationArrivalTest, AgentsWhoseGoalsStreamsCrossForMinutesArriveAtTheirGoals)
{
    ASSERT_TRUE(BakeMesh());
    std::vector<std::array<Mathematics::WorldPosition, 2>> goals;
    for (size_t index = 0; index < kAgents; ++index)
    {
        goals.push_back(CrossingGoals(field, index));
        ledger.Agents.push_back(CreateAgent(goals[index][0]));
        ledger.Goals.push_back({});
        ledger.Reachable.push_back(true);
        ledger.Order(*world, index, goals[index][1]);
    }
    ledger.Tolerance = kShortArrivalMeters;
    ledger.AllowsArrivalAtACoveredGoal = true;
    Schedule(kManySteps);
    std::vector<uint32> arrivals(kAgents, 0);
    uint32 shortArrivals = 0;
    std::ostringstream firstShort;
    const uint32 frames = FramesOf(kCrossingSeconds, kManySteps);
    for (uint32 frame = 0; frame < frames; ++frame)
    {
        RunFrame(kManySteps);
        for (size_t index = 0; index < kAgents; ++index)
        {
            if (!ReadsArrived(index))
                continue;
            const float64 distance = DistanceToGoal(index);
            const bool shortOfAFreeGoal = distance > kShortArrivalMeters && !ledger.ArrivedAtACoveredGoal[index];
            if (shortOfAFreeGoal && shortArrivals++ < ArrivalLedger::kViolationsShown)
                firstShort << "\n  agent " << index << " at frame " << frame << ", " << distance << " m from its goal";
            ++arrivals[index];
            ledger.Order(*world, index, goals[index][arrivals[index] % 2 == 0 ? 1 : 0]);
        }
    }
    uint32 totalArrivals = 0;
    for (const uint32 count : arrivals)
        totalArrivals += count;
    RecordProperty("Arrivals", static_cast<int>(totalArrivals));
    RecordProperty("ShortArrivals", static_cast<int>(shortArrivals));
    RecordProperty("ShortArrivalsAtACoveredGoal", static_cast<int>(ledger.CoveredShortArrivals));
    RecordProperty("FewestArrivalsOfAnAgent", static_cast<int>(*std::min_element(arrivals.begin(), arrivals.end())));
    EXPECT_EQ(shortArrivals, 0u) << "of " << totalArrivals << " arrivals:" << firstShort.str();
    EXPECT_EQ(ledger.Violations, 0u) << ledger.Report();
    EXPECT_LE(ledger.CoveredShortArrivals, kCoveredShortArrivalFraction * totalArrivals)
        << "of " << totalArrivals << " arrivals";
}
