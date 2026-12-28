#include "Pathfinding/ObstacleAvoidance.h"
#include "Pathfinding/DetourNavMap.h"
#include "Pathfinding/PathfindingTypes.h"
#include "Logger/Logger.h"
#include "CrowdBypassSearch.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>
#include <vector>

#if GE_PATHFINDING_BACKEND_DETOUR
#include <DetourCommon.h>
#include <DetourCrowd.h>
#include <DetourNavMesh.h>
#include <DetourNavMeshQuery.h>
#include <DetourObstacleAvoidance.h>
#endif

namespace GameEngine::Pathfinding
{

#if GE_PATHFINDING_BACKEND_DETOUR

namespace
{
// An agent that comes nearer its goal slower than this fraction of its MaxSpeed (meters per second)
// makes no more progress to it, also while it slides around a neighbor at the same distance.
constexpr float32 kHeldOffSpeedFraction = 0.1f;
// Two agents touch within their radii and this share of the agent's radius.
constexpr float32 kTouchMarginRadii = 0.5f;
// Two goals this close, in meters, are the same goal: both orders named one point.
constexpr float32 kSameGoalMeters = 0.05f;
// Tolerance on a navmesh raycast hit parameter for an endpoint standing on a boundary edge.
constexpr float32 kClearRayTolerance = 0.001f;
// Minimum forward speed, as a share of wanted speed, that counts as unblocked without the goal's holders.
constexpr float32 kUnblockedSpeedFraction = 0.25f;
// A walker that a body holds takes another route when that route is at most this many times the near way's remaining
// length, plus kBypassExtraMeters: a body that holds its place can stand for ever, but a walker far from its goal does
// not cross the map, and one near its goal still reaches the next door of a room.
constexpr float32 kBypassLengthFactor = 2.0f;
constexpr float32 kBypassExtraMeters = 20.0f;
// The tries for another route in one step of a crowd, first the walker that waits longest since its last try
// (SearchesFirst). Their searches share kBypassNodesPerStep nodes, so a step can serve fewer.
constexpr std::size_t kBypassTriesPerStep = 8;
// The nodes of a navmesh query, the crowd's own and its search for another route.
constexpr int32 kQueryNodes = 2048;
// The nodes that the searches of one step's tries share. A search that fills the pool costs about 0.4 ms in DebugFast,
// so a step costs about one such search however many walkers try.
constexpr int32 kBypassNodesPerStep = kQueryNodes;
// A crowd agent's corridor holds this many polygons (dtCrowd::init); setCorridor takes fewer.
constexpr int32 kCorridorPolygons = 256;
// Matches dtCrowd::init's obstacle segment capacity.
constexpr int32 kMaxAvoidanceSegments = 8;
// Minimum squared 2D separation distance and weight matching Detour's separation pass.
constexpr float32 kSeparationMinDistanceSquared = 0.00001f;
constexpr float32 kSeparationWeightEpsilon = 0.0001f;
// Matches Detour's calcSmoothSteerDirection turn-anticipation weight.
constexpr float32 kSteeringTurnWeight = 0.5f;
// Matches Detour's dtCrowd::update end-of-path slowdown radius scale.
constexpr float32 kSteeringSlowDownRadiusScale = 2.0f;
// Meters beyond the two radii within which an agent has reached the passive member its target names.
constexpr float32 kMemberReachMeters = 0.05f;
// How an agent steers on most of its way, and how it steers up to a body and near the end of its path: without
// separation and avoidance, where the collision pass alone keeps it out of bodies. Near the end Detour scales the pull
// down to 0, and a separation push or an avoidance penalty that does not scale with it would hold the agent short.
constexpr uint8 kAgentUpdateFlags = static_cast<uint8>(DT_CROWD_ANTICIPATE_TURNS | DT_CROWD_OPTIMIZE_VIS |
                                                       DT_CROWD_OPTIMIZE_TOPO | DT_CROWD_OBSTACLE_AVOIDANCE |
                                                       DT_CROWD_SEPARATION);
constexpr uint8 kApproachUpdateFlags =
    static_cast<uint8>(kAgentUpdateFlags & ~(DT_CROWD_OBSTACLE_AVOIDANCE | DT_CROWD_SEPARATION));
// The fix that the full-crowd line gives for a refused walking agent, for a refused body, and for a body
// that a crowd of walking agents only refuses.
constexpr std::string_view kAgentRefusalAdvice =
    "A walking agent with no place walks its path without avoiding others. Order fewer agents at once on this surface.";
constexpr std::string_view kMemberRefusalAdvice =
    "Walking agents take the places of the standing agents and obstacles farthest from them, and walk through a body "
    "with no place. Set Carve on obstacles that stand (NavigationObstacle), so that they cut the surface instead.";
constexpr std::string_view kWalkersHoldEveryPlaceAdvice =
    "Walking agents hold every place, so standing agents and obstacles get none, and walking agents walk through "
    "them. Order fewer agents at once on this surface.";

Mathematics::Vector3 HorizontalOf(const float32* components)
{
    return {components[0], 0.0f, components[2]};
}

// Remaining horizontal distance along the agent's visible straight-path corners, or to its target
// before corners reach the end. Measuring along corners keeps a detour around a wall from reading as stalled.
float32 RemainingPathDistance(const dtCrowdAgent& agent)
{
    if (agent.targetState == DT_CROWDAGENT_TARGET_VALID && agent.ncorners > 0 &&
        (agent.cornerFlags[agent.ncorners - 1] & DT_STRAIGHTPATH_END) != 0)
    {
        float32 distance = dtVdist2D(agent.npos, &agent.cornerVerts[0]);
        for (int32 corner = 1; corner < agent.ncorners; ++corner)
        {
            distance += dtVdist2D(&agent.cornerVerts[(corner - 1) * 3], &agent.cornerVerts[corner * 3]);
        }
        return distance;
    }
    return dtVdist2D(agent.npos, agent.targetPos);
}

// Unit horizontal steering direction matching Detour's turn-anticipation or straight steering pass.
Mathematics::Vector3 SteerDirection(const dtCrowdAgent& agent)
{
    if (agent.ncorners == 0)
        return {};
    const Mathematics::Vector3 position = HorizontalOf(agent.npos);
    const Mathematics::Vector3 first = HorizontalOf(&agent.cornerVerts[0]);
    if ((agent.params.updateFlags & DT_CROWD_ANTICIPATE_TURNS) == 0)
        return (first - position).NormalizeOrZero();

    const int32 secondIndex = std::min(1, agent.ncorners - 1);
    const Mathematics::Vector3 second = HorizontalOf(&agent.cornerVerts[secondIndex * 3]);
    const Mathematics::Vector3 toFirst = first - position;
    const Mathematics::Vector3 toSecond = (second - position).NormalizeOrZero();
    return (toFirst - toSecond * (toFirst.Length() * kSteeringTurnWeight)).NormalizeOrZero();
}

// True when the end of the agent's path is one of its steering corners and lies within the radius in which
// Detour's dtCrowd::update slows the agent down (its getDistanceToGoal).
bool IsWithinSlowDownOfPathEnd(const dtCrowdAgent& agent)
{
    if (agent.ncorners == 0 || (agent.cornerFlags[agent.ncorners - 1] & DT_STRAIGHTPATH_END) == 0)
        return false;
    const float32 slowDownRadius = agent.params.radius * kSteeringSlowDownRadiusScale;
    return dtVdist2D(agent.npos, &agent.cornerVerts[(agent.ncorners - 1) * 3]) < slowDownRadius;
}
} // namespace

struct CrowdManager::Impl
{
    dtCrowd* Crowd = nullptr;
    dtNavMesh* NavMesh = nullptr;
    dtNavMeshQuery* NavQuery = nullptr;
    dtObstacleAvoidanceQuery* AvoidanceProbe = nullptr;
    // The frame of the mesh the crowd steers on: agents live in chart-local coordinates and the
    // public functions take and return world points.
    NavMeshChart Chart;
    // Counts the successful Initialize calls.
    uint32 Generation = 0;
    // The active agents: AddAgent adds one, RemoveAgent of an active agent takes one.
    uint32 AgentCount = 0;
    // Per crowd agent index: whether it arrived (MarkAgentArrived), and the goal it arrived at, in
    // chart-local coordinates, as the float[3] that Detour's dt* vector functions take.
    struct Arrival
    {
        bool Arrived = false;
        Mathematics::Vector3 Goal;
    };
    std::vector<Arrival> Arrivals;
    // Per crowd agent index: the seconds of steps, without a break, it stood held off its goal, and those in which it
    // came no nearer its target for any cause.
    std::vector<float32> HeldOffSeconds;
    std::vector<float32> StalledSeconds;
    // Per crowd agent index: its remaining path distance, in meters, at the start of the step.
    std::vector<float32> StepStartDistances;
    // Per crowd agent index: true for a passive member.
    std::vector<bool> Passive;
    // The passive members, in no order.
    std::vector<CrowdAgentHandle> PassiveHandles;
    // Per crowd agent index: the serial of the passive member it holds, 0 for none; and the next serial.
    std::vector<uint32> MemberSerials;
    uint32 NextMemberSerial = 1;
    // Per crowd agent index: the passive member that its target lies at, or kInvalidCrowdAgent; and
    // whether it touched that member after the last step.
    std::vector<CrowdAgentHandle> TargetMembers;
    std::vector<bool> AtTargetMember;
    // The agents whose target lay at a passive member in the last step.
    uint32 TargetMemberCount = 0;
    // True once this start logged a refused passive member, and a refused agent: one line of each.
    bool MemberRefusalLogged = false;
    bool AgentRefusalLogged = false;
    // Per crowd agent index: the body that holds its near way while it walks another route, with its passive serial
    // (0 for an agent); and its stalled time at its last try for a route. When the body closes a portal of the near
    // way by its reach, that portal and reach; else (it closes its polygon) the body's place and radius at the try.
    struct Bypass
    {
        CrowdAgentHandle Body = kInvalidCrowdAgent;
        uint32 BodySerial = 0;
        bool ClosesPortal = false;
        Mathematics::Vector3 PortalLeft;
        Mathematics::Vector3 PortalRight;
        float32 Reach = 0.0f;
        Mathematics::Vector3 BodyPlace;
        float32 BodyRadius = 0.0f;
        float32 TriedAtStall = 0.0f;
    };
    std::vector<Bypass> Bypasses;
    CrowdBypassSearch BypassSearch;
    // The route of the last try, at most a corridor's polygons less one; and the corners of a straight path along a
    // corridor, one more than its polygons and the start.
    std::vector<dtPolyRef> BypassRoute;
    std::vector<float32> StraightCorners;

    void ResetAgent(CrowdAgentHandle agent)
    {
        if (agent < 0 || static_cast<std::size_t>(agent) >= Arrivals.size())
            return;
        Arrivals[static_cast<std::size_t>(agent)] = {};
        HeldOffSeconds[static_cast<std::size_t>(agent)] = 0.0f;
        StalledSeconds[static_cast<std::size_t>(agent)] = 0.0f;
        TargetMembers[static_cast<std::size_t>(agent)] = kInvalidCrowdAgent;
        AtTargetMember[static_cast<std::size_t>(agent)] = false;
        Bypasses[static_cast<std::size_t>(agent)] = {};
    }

    bool HasClearNavMeshSegment(dtPolyRef startPoly, const Mathematics::Vector3& start,
                                const Mathematics::Vector3& end, uint8 filterIndex) const;
    bool WouldAdvanceWithout(const dtCrowdAgent& agent, std::span<const bool> excludedNeighbors,
                             const Mathematics::Vector3& steerDirection, float32 ownDistance) const;
    bool Stands(int32 agentIndex) const;
    bool IsHeldOffGoal(const dtCrowdAgent& agent) const;
    void RecordStepStarts();
    void CountHeldOffTime(float32 deltaTime);
    void LogFullOnce(bool& logged, std::string_view advice);
    bool IsFull() const;
    void EvictMemberFarthestFromAgents();
    bool HasTileNear(const Mathematics::Vector3& position) const;
    bool OnSameTile(const Mathematics::Vector3& from, const Mathematics::Vector3& to) const;
    CrowdAgentHandle MemberAt(const Mathematics::Vector3& point, const dtCrowdAgent& agent) const;
    bool HasNeighborOnPathEnd(const dtCrowdAgent& agent) const;
    void ChooseUpdateFlags();
    void MarkTargetMembersReached();
    void PlaceMember(CrowdAgentHandle member, const CrowdPassiveMember& placed);
    bool StandsStill(int32 bodyIndex, const dtCrowdAgent& walker) const;
    CrowdAgentHandle FindHoldingBody(const dtCrowdAgent& walker) const;
    HeldBody HeldBodyOf(const dtCrowdAgent& walker, const dtCrowdAgent& holder, const dtQueryFilter& filter) const;
    BypassRouteSearch TryBypass(int32 agentIndex, CrowdAgentHandle body, int32 maxNodes);
    bool HasWayOpened(const Bypass& bypass) const;
    float32 StraightLength(std::span<const dtPolyRef> path, const float32* start, const float32* end);
    // The serial of the passive member in slot `member`, 0 for an agent.
    uint32 SerialOf(CrowdAgentHandle member) const
    {
        const auto index = static_cast<std::size_t>(member);
        return Passive[index] ? MemberSerials[index] : 0;
    }
    void RouteRoundHeldWays();

    // `local` is a point in one of Detour's float buffers.
    Mathematics::WorldPosition ToWorld(const float32* local) const
    {
        return Chart.ToWorld(Mathematics::Vector3(local[0], local[1], local[2]));
    }

    ~Impl()
    {
        if (AvoidanceProbe)
        {
            dtFreeObstacleAvoidanceQuery(AvoidanceProbe);
            AvoidanceProbe = nullptr;
        }
        if (NavQuery)
        {
            dtFreeNavMeshQuery(NavQuery);
            NavQuery = nullptr;
        }
        if (Crowd)
        {
            dtFreeCrowd(Crowd);
            Crowd = nullptr;
        }
    }
};

CrowdManager::CrowdManager()
    : m_Impl(std::make_unique<Impl>())
{
}

CrowdManager::~CrowdManager() = default;
CrowdManager::CrowdManager(CrowdManager&&) noexcept = default;
CrowdManager& CrowdManager::operator=(CrowdManager&&) noexcept = default;

bool CrowdManager::Initialize(DetourNavMap& navMap, uint32 maxAgents)
{
    if (!navMap.IsBuilt())
        return false;

    // Clean up any previous initialization to prevent leaking the old dtCrowd.
    if (m_Impl->Crowd)
        Shutdown();

    m_Impl->NavMesh = static_cast<dtNavMesh*>(navMap.GetDetourNavMesh());
    if (!m_Impl->NavMesh)
        return false;
    m_Impl->Chart = navMap.GetChart();

    m_Impl->NavQuery = dtAllocNavMeshQuery();
    if (!m_Impl->NavQuery)
        return false;

    if (dtStatusFailed(m_Impl->NavQuery->init(m_Impl->NavMesh, kQueryNodes)))
    {
        dtFreeNavMeshQuery(m_Impl->NavQuery);
        m_Impl->NavQuery = nullptr;
        return false;
    }

    m_Impl->Crowd = dtAllocCrowd();
    if (!m_Impl->Crowd)
    {
        dtFreeNavMeshQuery(m_Impl->NavQuery);
        m_Impl->NavQuery = nullptr;
        return false;
    }

    static constexpr float32 kDefaultMaxAgentRadius = 2.4f;
    if (!m_Impl->Crowd->init(static_cast<int32>(maxAgents), kDefaultMaxAgentRadius,
                              m_Impl->NavMesh))
    {
        dtFreeCrowd(m_Impl->Crowd);
        m_Impl->Crowd = nullptr;
        dtFreeNavMeshQuery(m_Impl->NavQuery);
        m_Impl->NavQuery = nullptr;
        return false;
    }

    // Configure obstacle avoidance params. All fields must be set — leaving
    // weightDesVel/weightCurVel/gridSize at zero causes the avoidance query
    // to produce zero velocity, making agents unable to move.
    dtObstacleAvoidanceParams avoidanceParams;

    // Low quality
    avoidanceParams.velBias = 0.5f;
    avoidanceParams.weightDesVel = 2.0f;
    avoidanceParams.weightCurVel = 0.75f;
    avoidanceParams.weightSide = 0.75f;
    avoidanceParams.weightToi = 2.5f;
    avoidanceParams.horizTime = 2.5f;
    avoidanceParams.gridSize = 33;
    avoidanceParams.adaptiveDivs = 5;
    avoidanceParams.adaptiveRings = 2;
    avoidanceParams.adaptiveDepth = 1;
    m_Impl->Crowd->setObstacleAvoidanceParams(0, &avoidanceParams);

    // Medium quality
    avoidanceParams.adaptiveDivs = 5;
    avoidanceParams.adaptiveRings = 2;
    avoidanceParams.adaptiveDepth = 2;
    m_Impl->Crowd->setObstacleAvoidanceParams(1, &avoidanceParams);

    // Good quality
    avoidanceParams.adaptiveDivs = 7;
    avoidanceParams.adaptiveRings = 2;
    avoidanceParams.adaptiveDepth = 3;
    m_Impl->Crowd->setObstacleAvoidanceParams(2, &avoidanceParams);

    // High quality
    avoidanceParams.adaptiveDivs = 7;
    avoidanceParams.adaptiveRings = 3;
    avoidanceParams.adaptiveDepth = 3;
    m_Impl->Crowd->setObstacleAvoidanceParams(3, &avoidanceParams);

    m_Impl->AvoidanceProbe = dtAllocObstacleAvoidanceQuery();
    if (!m_Impl->AvoidanceProbe ||
        !m_Impl->AvoidanceProbe->init(DT_CROWDAGENT_MAX_NEIGHBOURS, kMaxAvoidanceSegments))
    {
        dtFreeObstacleAvoidanceQuery(m_Impl->AvoidanceProbe);
        m_Impl->AvoidanceProbe = nullptr;
        dtFreeCrowd(m_Impl->Crowd);
        m_Impl->Crowd = nullptr;
        dtFreeNavMeshQuery(m_Impl->NavQuery);
        m_Impl->NavQuery = nullptr;
        return false;
    }

    m_Impl->Arrivals.assign(maxAgents, {});
    m_Impl->HeldOffSeconds.assign(maxAgents, 0.0f);
    m_Impl->StalledSeconds.assign(maxAgents, 0.0f);
    m_Impl->StepStartDistances.assign(maxAgents, 0.0f);
    m_Impl->Passive.assign(maxAgents, false);
    m_Impl->MemberSerials.assign(maxAgents, 0);
    m_Impl->TargetMembers.assign(maxAgents, kInvalidCrowdAgent);
    m_Impl->AtTargetMember.assign(maxAgents, false);
    m_Impl->BypassSearch.Initialize(kQueryNodes);
    m_Impl->Bypasses.assign(maxAgents, {});
    m_Impl->BypassRoute.assign(static_cast<std::size_t>(kCorridorPolygons - 1), 0);
    m_Impl->StraightCorners.assign(static_cast<std::size_t>(kCorridorPolygons + 1) * 3, 0.0f);
    m_Impl->TargetMemberCount = 0;
    m_Impl->MemberRefusalLogged = false;
    m_Impl->AgentRefusalLogged = false;
    ++m_Impl->Generation;
    return true;
}

void CrowdManager::Shutdown()
{
    if (m_Impl->AvoidanceProbe)
    {
        dtFreeObstacleAvoidanceQuery(m_Impl->AvoidanceProbe);
        m_Impl->AvoidanceProbe = nullptr;
    }
    if (m_Impl->Crowd)
    {
        dtFreeCrowd(m_Impl->Crowd);
        m_Impl->Crowd = nullptr;
    }
    if (m_Impl->NavQuery)
    {
        dtFreeNavMeshQuery(m_Impl->NavQuery);
        m_Impl->NavQuery = nullptr;
    }
    m_Impl->NavMesh = nullptr;
    m_Impl->Arrivals.clear();
    m_Impl->HeldOffSeconds.clear();
    m_Impl->StalledSeconds.clear();
    m_Impl->StepStartDistances.clear();
    m_Impl->Passive.clear();
    m_Impl->MemberSerials.clear();
    m_Impl->PassiveHandles.clear();
    m_Impl->TargetMembers.clear();
    m_Impl->AtTargetMember.clear();
    m_Impl->Bypasses.clear();
    m_Impl->TargetMemberCount = 0;
    m_Impl->AgentCount = 0;
}

bool CrowdManager::IsInitialized() const
{
    return m_Impl && m_Impl->Crowd != nullptr;
}

uint32 CrowdManager::GetGeneration() const
{
    return m_Impl ? m_Impl->Generation : 0;
}

CrowdAgentHandle CrowdManager::AddAgent(const Mathematics::WorldPosition& position, const CrowdAgentParams& params)
{
    if (!IsInitialized())
        return kInvalidCrowdAgent;

    const Mathematics::Vector3 pos = m_Impl->Chart.ToChart(position);

    dtCrowdAgentParams agentParams = {};
    agentParams.radius = params.Radius;
    agentParams.height = params.Height;
    agentParams.maxAcceleration = params.MaxAcceleration;
    agentParams.maxSpeed = params.MaxSpeed;
    agentParams.collisionQueryRange = (params.CollisionQueryRange > 0.0f)
        ? params.CollisionQueryRange : params.Radius * 12.0f;
    agentParams.pathOptimizationRange = (params.PathOptimizationRange > 0.0f)
        ? params.PathOptimizationRange : params.Radius * 30.0f;
    agentParams.separationWeight = params.SeparationWeight;
    agentParams.updateFlags = kAgentUpdateFlags;
    agentParams.obstacleAvoidanceType = static_cast<uint8>(params.AvoidanceQuality);
    agentParams.queryFilterType = 0;

    if (m_Impl->IsFull())
        m_Impl->EvictMemberFarthestFromAgents();
    const auto handle = static_cast<CrowdAgentHandle>(m_Impl->Crowd->addAgent(pos.v, &agentParams));
    if (handle == kInvalidCrowdAgent)
    {
        m_Impl->LogFullOnce(m_Impl->AgentRefusalLogged, kAgentRefusalAdvice);
        return handle;
    }
    m_Impl->ResetAgent(handle);
    ++m_Impl->AgentCount;
    return handle;
}

void CrowdManager::RemoveAgent(CrowdAgentHandle agent)
{
    if (!IsAgentActive(agent))
        return;
    m_Impl->Crowd->removeAgent(static_cast<int32>(agent));
    const auto index = static_cast<std::size_t>(agent);
    if (m_Impl->Passive[index])
    {
        m_Impl->Passive[index] = false;
        std::erase(m_Impl->PassiveHandles, agent);
    }
    else
    {
        --m_Impl->AgentCount;
    }
    m_Impl->ResetAgent(agent);
}

// A passive member is a Detour agent in DT_CROWDAGENT_STATE_INVALID, the state Detour gives an agent
// off the mesh: every pass that moves an agent skips it, but the agents near it read it as a
// neighbor, so they separate from it, avoid its circle and collide with it.
CrowdAgentHandle CrowdManager::AddPassiveMember(const CrowdPassiveMember& member)
{
    if (!IsInitialized())
        return kInvalidCrowdAgent;
    const Mathematics::Vector3 pos = m_Impl->Chart.ToChart(member.Position);
    // A full crowd refuses a body before its tile lookups, at every step for each body without a place.
    // Once in each start it logs a refused body, with the advice for a crowd that holds bodies or not.
    if (m_Impl->IsFull())
    {
        if (!m_Impl->MemberRefusalLogged && m_Impl->HasTileNear(pos))
            m_Impl->LogFullOnce(m_Impl->MemberRefusalLogged, m_Impl->PassiveHandles.empty() ? kWalkersHoldEveryPlaceAdvice
                                                                                            : kMemberRefusalAdvice);
        return kInvalidCrowdAgent;
    }
    if (!m_Impl->HasTileNear(pos))
        return kInvalidCrowdAgent;

    dtCrowdAgentParams memberParams = {};
    memberParams.radius = member.Radius;
    memberParams.height = member.Height;
    memberParams.collisionQueryRange = member.Radius;
    memberParams.pathOptimizationRange = member.Radius;
    const auto handle = static_cast<CrowdAgentHandle>(m_Impl->Crowd->addAgent(pos.v, &memberParams));
    if (handle == kInvalidCrowdAgent)
        return handle;
    m_Impl->ResetAgent(handle);
    m_Impl->Passive[static_cast<std::size_t>(handle)] = true;
    m_Impl->MemberSerials[static_cast<std::size_t>(handle)] = m_Impl->NextMemberSerial;
    // 0 names no member, so the serial skips it when it wraps.
    m_Impl->NextMemberSerial = std::max(m_Impl->NextMemberSerial + 1, 1u);
    m_Impl->PassiveHandles.push_back(handle);
    m_Impl->Crowd->getEditableAgent(static_cast<int32>(handle))->state = DT_CROWDAGENT_STATE_INVALID;
    m_Impl->PlaceMember(handle, member);
    return handle;
}

// A member placed on another tile than before leaves when the mesh has no tile under it or next to it.
bool CrowdManager::PlacePassiveMember(CrowdAgentHandle member, const CrowdPassiveMember& placed)
{
    if (GetPassiveMemberSerial(member) == 0)
        return false;
    const dtCrowdAgent* agent = m_Impl->Crowd->getAgent(static_cast<int32>(member));
    const Mathematics::Vector3 position = m_Impl->Chart.ToChart(placed.Position);
    const Mathematics::Vector3 placedBefore{agent->npos[0], agent->npos[1], agent->npos[2]};
    if (!m_Impl->OnSameTile(placedBefore, position) && !m_Impl->HasTileNear(position))
    {
        RemoveAgent(member);
        return false;
    }
    m_Impl->PlaceMember(member, placed);
    return true;
}

uint32 CrowdManager::GetPassiveMemberSerial(CrowdAgentHandle member) const
{
    return IsAgentActive(member) && m_Impl->Passive[static_cast<std::size_t>(member)]
               ? m_Impl->MemberSerials[static_cast<std::size_t>(member)]
               : 0;
}

bool CrowdManager::IsAgentAtTargetMember(CrowdAgentHandle agent) const
{
    if (!IsInitialized() || agent < 0 || static_cast<std::size_t>(agent) >= m_Impl->AtTargetMember.size())
        return false;
    return m_Impl->AtTargetMember[static_cast<std::size_t>(agent)];
}

// The member stands where it is placed, off the mesh too: its corridor is not used. Its velocity
// is also its desired velocity, which the avoidance of its neighbors reads.
void CrowdManager::Impl::PlaceMember(CrowdAgentHandle member, const CrowdPassiveMember& placed)
{
    dtCrowdAgent* agent = Crowd->getEditableAgent(static_cast<int32>(member));
    const Mathematics::Vector3 position = Chart.ToChart(placed.Position);
    dtVcopy(agent->npos, position.v);
    dtVcopy(agent->vel, placed.Velocity.v);
    dtVcopy(agent->dvel, placed.Velocity.v);
    agent->params.radius = placed.Radius;
    agent->params.height = placed.Height;
}

void CrowdManager::Impl::LogFullOnce(bool& logged, std::string_view advice)
{
    if (logged)
        return;
    logged = true;
    Logger::Log::Warning("[Navigation] The navigation crowd of a surface is full: {} walking agents and {} standing "
                         "agents and obstacles hold its {} places. {}",
                         AgentCount, PassiveHandles.size(), Arrivals.size(), advice);
}

bool CrowdManager::Impl::IsFull() const
{
    return AgentCount + PassiveHandles.size() >= Arrivals.size();
}

// Measure: the passive member whose nearest agent is farthest, across. It scans every member against
// every agent, at most 128 x 128 distances, and runs only when an agent finds the crowd full.
void CrowdManager::Impl::EvictMemberFarthestFromAgents()
{
    CrowdAgentHandle farthest = kInvalidCrowdAgent;
    float32 farthestDistance = -1.0f;
    for (const CrowdAgentHandle handle : PassiveHandles)
    {
        const dtCrowdAgent* member = Crowd->getAgent(static_cast<int32>(handle));
        float32 nearestAgent = std::numeric_limits<float32>::max();
        for (std::size_t agentIndex = 0; agentIndex < Passive.size(); ++agentIndex)
        {
            const dtCrowdAgent* agent = Crowd->getAgent(static_cast<int32>(agentIndex));
            if (agent->active && !Passive[agentIndex])
                nearestAgent = std::min(nearestAgent, dtVdist2DSqr(agent->npos, member->npos));
        }
        if (nearestAgent > farthestDistance)
        {
            farthestDistance = nearestAgent;
            farthest = handle;
        }
    }
    if (farthest == kInvalidCrowdAgent)
        return;
    LogFullOnce(MemberRefusalLogged, kMemberRefusalAdvice);
    Crowd->removeAgent(static_cast<int32>(farthest));
    Passive[static_cast<std::size_t>(farthest)] = false;
    std::erase(PassiveHandles, farthest);
    ResetAgent(farthest);
}

// The mesh's tiles are 64 cells wide, 8 m at the finest 0.125 m cell: the tile under `position` or
// one next to it holds the ground that an agent's query range reaches at the default radius.
bool CrowdManager::Impl::HasTileNear(const Mathematics::Vector3& position) const
{
    int32 tileX = 0;
    int32 tileZ = 0;
    NavMesh->calcTileLoc(position.v, &tileX, &tileZ);
    const dtMeshTile* tile = nullptr;
    for (int32 offsetZ = -1; offsetZ <= 1; ++offsetZ)
        for (int32 offsetX = -1; offsetX <= 1; ++offsetX)
            if (static_cast<const dtNavMesh*>(NavMesh)->getTilesAt(tileX + offsetX, tileZ + offsetZ, &tile, 1) > 0)
                return true;
    return false;
}

bool CrowdManager::Impl::OnSameTile(const Mathematics::Vector3& from, const Mathematics::Vector3& to) const
{
    int32 fromX = 0;
    int32 fromZ = 0;
    int32 toX = 0;
    int32 toZ = 0;
    NavMesh->calcTileLoc(from.v, &fromX, &fromZ);
    NavMesh->calcTileLoc(to.v, &toX, &toZ);
    return fromX == toX && fromZ == toZ;
}

void CrowdManager::SetAgentTarget(CrowdAgentHandle agent, const Mathematics::WorldPosition& target)
{
    if (!IsInitialized() || agent == kInvalidCrowdAgent)
        return;
    // A new target starts the held-off time again, also when the crowd keeps the old target.
    if (static_cast<std::size_t>(agent) < m_Impl->HeldOffSeconds.size())
    {
        m_Impl->HeldOffSeconds[static_cast<std::size_t>(agent)] = 0.0f;
        m_Impl->StalledSeconds[static_cast<std::size_t>(agent)] = 0.0f;
    }

    const Mathematics::Vector3 targetPos = m_Impl->Chart.ToChart(target);

    const dtCrowdAgent* crowdAgent = m_Impl->Crowd->getAgent(static_cast<int32>(agent));
    const float32 agentRadius = (crowdAgent && crowdAgent->active) ? crowdAgent->params.radius : 0.6f;
    const float32 agentHeight = (crowdAgent && crowdAgent->active) ? crowdAgent->params.height : 2.0f;
    const Mathematics::Vector3 extent(std::max(2.0f, agentRadius * 4.0f), std::max(4.0f, agentHeight * 2.0f),
                                      std::max(2.0f, agentRadius * 4.0f));

    dtPolyRef targetRef = 0;
    Mathematics::Vector3 nearestPos = targetPos;
    dtStatus status = m_Impl->NavQuery->findNearestPoly(targetPos.v, extent.v,
                                                         m_Impl->Crowd->getFilter(0),
                                                         &targetRef, nearestPos.v);
    if (dtStatusFailed(status) || targetRef == 0)
    {
        Logger::Log::Warning("[CrowdManager] SetAgentTarget: findNearestPoly failed for target ({}, {}, {})",
                             target.X, target.Y, target.Z);
        return;
    }

    m_Impl->ResetAgent(agent);
    if (!m_Impl->Crowd->requestMoveTarget(static_cast<int32>(agent), targetRef, nearestPos.v))
    {
        Logger::Log::Warning("[CrowdManager] SetAgentTarget: requestMoveTarget failed for agent {} "
                             "to ({}, {}, {})", agent, target.X, target.Y, target.Z);
    }
}

void CrowdManager::MarkAgentArrived(CrowdAgentHandle agent)
{
    if (!IsInitialized() || agent == kInvalidCrowdAgent ||
        static_cast<std::size_t>(agent) >= m_Impl->Arrivals.size())
        return;
    const dtCrowdAgent* crowdAgent = m_Impl->Crowd->getAgent(static_cast<int32>(agent));
    if (!crowdAgent || !crowdAgent->active)
        return;
    Impl::Arrival& arrival = m_Impl->Arrivals[static_cast<std::size_t>(agent)];
    arrival.Arrived = true;
    dtVcopy(arrival.Goal.v, crowdAgent->targetPos);
    m_Impl->HeldOffSeconds[static_cast<std::size_t>(agent)] = 0.0f;
    m_Impl->StalledSeconds[static_cast<std::size_t>(agent)] = 0.0f;
    m_Impl->Bypasses[static_cast<std::size_t>(agent)] = {};
    m_Impl->Crowd->resetMoveTarget(static_cast<int32>(agent));
}

void CrowdManager::SetAgentParams(CrowdAgentHandle agent, const CrowdAgentParams& params)
{
    if (!IsInitialized() || agent == kInvalidCrowdAgent)
        return;

    const dtCrowdAgent* existingAgent = m_Impl->Crowd->getAgent(static_cast<int32>(agent));
    if (!existingAgent || !existingAgent->active)
        return;

    dtCrowdAgentParams agentParams = existingAgent->params;
    agentParams.radius = params.Radius;
    agentParams.height = params.Height;
    agentParams.maxAcceleration = params.MaxAcceleration;
    agentParams.maxSpeed = params.MaxSpeed;
    agentParams.separationWeight = params.SeparationWeight;
    agentParams.obstacleAvoidanceType = static_cast<uint8>(params.AvoidanceQuality);
    // Recompute derived ranges from the new radius to keep them consistent.
    agentParams.collisionQueryRange = (params.CollisionQueryRange > 0.0f)
        ? params.CollisionQueryRange : params.Radius * 12.0f;
    agentParams.pathOptimizationRange = (params.PathOptimizationRange > 0.0f)
        ? params.PathOptimizationRange : params.Radius * 30.0f;

    m_Impl->Crowd->updateAgentParameters(static_cast<int32>(agent), &agentParams);
}

CrowdAgentParams CrowdManager::GetAgentParams(CrowdAgentHandle agent) const
{
    CrowdAgentParams params;
    if (!IsInitialized() || agent == kInvalidCrowdAgent)
        return params;

    const dtCrowdAgent* crowdAgent = m_Impl->Crowd->getAgent(static_cast<int32>(agent));
    if (!crowdAgent || !crowdAgent->active)
        return params;

    const dtCrowdAgentParams& held = crowdAgent->params;
    params.Radius = held.radius;
    params.Height = held.height;
    params.MaxAcceleration = held.maxAcceleration;
    params.MaxSpeed = held.maxSpeed;
    params.AvoidanceQuality = static_cast<ObstacleAvoidanceQuality>(held.obstacleAvoidanceType);
    params.SeparationWeight = held.separationWeight;
    params.CollisionQueryRange = held.collisionQueryRange;
    params.PathOptimizationRange = held.pathOptimizationRange;
    return params;
}

Mathematics::WorldPosition CrowdManager::GetAgentPosition(CrowdAgentHandle agent) const
{
    if (!IsInitialized() || agent == kInvalidCrowdAgent)
        return {};

    const dtCrowdAgent* crowdAgent = m_Impl->Crowd->getAgent(static_cast<int32>(agent));
    if (!crowdAgent || !crowdAgent->active)
        return {};

    return m_Impl->ToWorld(crowdAgent->npos);
}

Mathematics::Vector3 CrowdManager::GetAgentVelocity(CrowdAgentHandle agent) const
{
    if (!IsInitialized() || agent == kInvalidCrowdAgent)
        return {};

    const dtCrowdAgent* crowdAgent = m_Impl->Crowd->getAgent(static_cast<int32>(agent));
    if (!crowdAgent || !crowdAgent->active)
        return {};

    return {crowdAgent->vel[0], crowdAgent->vel[1], crowdAgent->vel[2]};
}

Mathematics::WorldPosition CrowdManager::GetAgentTarget(CrowdAgentHandle agent) const
{
    if (!IsInitialized() || agent == kInvalidCrowdAgent)
        return {};

    const dtCrowdAgent* crowdAgent = m_Impl->Crowd->getAgent(static_cast<int32>(agent));
    if (!crowdAgent || !crowdAgent->active)
        return {};

    return m_Impl->ToWorld(crowdAgent->targetPos);
}

bool CrowdManager::IsAgentActive(CrowdAgentHandle agent) const
{
    if (!IsInitialized() || agent == kInvalidCrowdAgent)
        return false;

    const dtCrowdAgent* crowdAgent = m_Impl->Crowd->getAgent(static_cast<int32>(agent));
    return crowdAgent && crowdAgent->active;
}

bool CrowdManager::HoldsAgentAt(CrowdAgentHandle agent, const Mathematics::WorldPosition& position) const
{
    if (!IsAgentActive(agent))
        return false;

    const dtCrowdAgent* crowdAgent = m_Impl->Crowd->getAgent(static_cast<int32>(agent));
    const Mathematics::Vector3 local = m_Impl->Chart.ToChart(position);
    return local.x == crowdAgent->npos[0] && local.y == crowdAgent->npos[1] && local.z == crowdAgent->npos[2];
}

uint32 CrowdManager::GetAgentCount() const
{
    return m_Impl ? m_Impl->AgentCount : 0;
}

float32 CrowdManager::GetAgentHeldOffSeconds(CrowdAgentHandle agent) const
{
    if (!IsInitialized() || agent < 0 || static_cast<std::size_t>(agent) >= m_Impl->HeldOffSeconds.size())
        return 0.0f;
    return m_Impl->HeldOffSeconds[static_cast<std::size_t>(agent)];
}

float32 CrowdManager::GetAgentStalledSeconds(CrowdAgentHandle agent) const
{
    if (!IsInitialized() || agent < 0 || static_cast<std::size_t>(agent) >= m_Impl->StalledSeconds.size())
        return 0.0f;
    return m_Impl->StalledSeconds[static_cast<std::size_t>(agent)];
}

uint32 CrowdManager::GetAgentCorners(CrowdAgentHandle agent, std::span<Mathematics::WorldPosition> outCorners) const
{
    if (!IsAgentActive(agent))
        return 0;
    const dtCrowdAgent* crowdAgent = m_Impl->Crowd->getAgent(static_cast<int32>(agent));
    const std::size_t count = std::min(static_cast<std::size_t>(std::max(crowdAgent->ncorners, 0)), outCorners.size());
    for (std::size_t corner = 0; corner < count; ++corner)
        outCorners[corner] = m_Impl->ToWorld(&crowdAgent->cornerVerts[corner * 3]);
    return static_cast<uint32>(count);
}

bool CrowdManager::Impl::HasClearNavMeshSegment(dtPolyRef startPoly, const Mathematics::Vector3& start,
                                                const Mathematics::Vector3& end, uint8 filterIndex) const
{
    if (!NavQuery || startPoly == 0)
        return false;
    const dtQueryFilter* filter = Crowd->getFilter(filterIndex);
    if (!filter)
        return false;
    dtRaycastHit hit{};
    const dtStatus status = NavQuery->raycast(startPoly, start.v, end.v, filter, 0, &hit);
    return dtStatusSucceed(status) && hit.t >= 1.0f - kClearRayTolerance;
}

// Re-runs Detour's separation and obstacle-avoidance query with the goal-holding neighbors removed.
// Returns true when planned forward speed was stalled with them and unblocks without them.
bool CrowdManager::Impl::WouldAdvanceWithout(const dtCrowdAgent& agent, std::span<const bool> excludedNeighbors,
                                             const Mathematics::Vector3& steerDirection, float32 ownDistance) const
{
    if (!AvoidanceProbe)
        return false;
    const float32 desiredSpeed = agent.params.maxSpeed;
    const float32 stallSpeed = kHeldOffSpeedFraction * desiredSpeed;
    const float32 actualForward = Mathematics::Vector3::Dot(HorizontalOf(agent.nvel), steerDirection);
    if (actualForward > stallSpeed)
        return false;

    const float32 slowDownRadius = agent.params.radius * kSteeringSlowDownRadiusScale;
    const float32 speedScale = slowDownRadius > 0.0f ? std::min(ownDistance, slowDownRadius) / slowDownRadius : 1.0f;
    const float32 wantedSpeed = desiredSpeed * speedScale;
    if (wantedSpeed <= 0.0f)
        return false;

    const int32 neighborCount = std::min(agent.nneis, static_cast<int32>(excludedNeighbors.size()));
    Mathematics::Vector3 desiredVelocity = steerDirection * wantedSpeed;
    if ((agent.params.updateFlags & DT_CROWD_SEPARATION) != 0 && agent.params.collisionQueryRange > 0.0f)
    {
        const float32 separationRange = agent.params.collisionQueryRange;
        const float32 inverseRange = 1.0f / separationRange;
        const float32 separationRangeSquared = separationRange * separationRange;
        const Mathematics::Vector3 agentHorizontal = HorizontalOf(agent.npos);
        Mathematics::Vector3 displacement{};
        float32 neighborWeight = 0.0f;
        for (int32 neighborIndex = 0; neighborIndex < neighborCount; ++neighborIndex)
        {
            if (excludedNeighbors[static_cast<std::size_t>(neighborIndex)])
                continue;
            const dtCrowdAgent* neighbor = Crowd->getAgent(agent.neis[neighborIndex].idx);
            if (!neighbor || !neighbor->active)
                continue;
            const Mathematics::Vector3 difference = agentHorizontal - HorizontalOf(neighbor->npos);
            const float32 distanceSquared = difference.LengthSquared();
            if (distanceSquared < kSeparationMinDistanceSquared || distanceSquared > separationRangeSquared)
                continue;
            const float32 distance = std::sqrt(distanceSquared);
            const float32 normalized = distance * inverseRange;
            const float32 weight = agent.params.separationWeight * (1.0f - normalized * normalized);
            displacement = displacement + difference * (weight / distance);
            neighborWeight += 1.0f;
        }
        if (neighborWeight > kSeparationWeightEpsilon)
        {
            desiredVelocity = desiredVelocity + displacement * (1.0f / neighborWeight);
            const float32 speedSquared = desiredVelocity.LengthSquared();
            const float32 maxSpeedSquared = desiredSpeed * desiredSpeed;
            if (speedSquared > maxSpeedSquared)
                desiredVelocity = desiredVelocity * (maxSpeedSquared / speedSquared);
        }
    }

    Mathematics::Vector3 freeVelocity = desiredVelocity;
    if ((agent.params.updateFlags & DT_CROWD_OBSTACLE_AVOIDANCE) != 0)
    {
        const dtObstacleAvoidanceParams* avoidanceParams =
            Crowd->getObstacleAvoidanceParams(agent.params.obstacleAvoidanceType);
        if (!avoidanceParams)
            return false;
        AvoidanceProbe->reset();
        for (int32 neighborIndex = 0; neighborIndex < neighborCount; ++neighborIndex)
        {
            if (excludedNeighbors[static_cast<std::size_t>(neighborIndex)])
                continue;
            const dtCrowdAgent* neighbor = Crowd->getAgent(agent.neis[neighborIndex].idx);
            if (!neighbor || !neighbor->active)
                continue;
            AvoidanceProbe->addCircle(neighbor->npos, neighbor->params.radius, neighbor->vel, neighbor->dvel);
        }
        for (int32 segmentIndex = 0; segmentIndex < agent.boundary.getSegmentCount(); ++segmentIndex)
        {
            const float32* segment = agent.boundary.getSegment(segmentIndex);
            if (dtTriArea2D(agent.npos, segment, segment + 3) < 0.0f)
                continue;
            AvoidanceProbe->addSegment(segment, segment + 3);
        }
        AvoidanceProbe->sampleVelocityAdaptive(agent.npos, agent.params.radius, desiredSpeed, agent.vel,
                                               desiredVelocity.v, freeVelocity.v, avoidanceParams, nullptr);
    }

    const float32 freeForward = Mathematics::Vector3::Dot(HorizontalOf(freeVelocity.v), steerDirection);
    const float32 unblockedSpeed = std::max(stallSpeed, kUnblockedSpeedFraction * wantedSpeed);
    return freeForward > unblockedSpeed && freeForward > std::max(actualForward, 0.0f) + stallSpeed;
}

// True when the agent stays where it is: it arrived; or it came nearer its target by at most a quarter of its MaxSpeed
// in this step within the slow-down radius of its own path end, or in each step for kDestinationHolderWaitSeconds.
bool CrowdManager::Impl::Stands(int32 agentIndex) const
{
    const auto index = static_cast<std::size_t>(agentIndex);
    return Arrivals[index].Arrived || StalledSeconds[index] >= kDestinationHolderWaitSeconds ||
           (StalledSeconds[index] > 0.0f && IsWithinSlowDownOfPathEnd(*Crowd->getAgent(agentIndex)));
}

// True when the end of the agent's path is one of its next steering corners, within its height vertically, and
// clear-line neighbors arrived at the same goal or standing on the goal (Stands) either touch it or hold its planned
// avoidance velocity stalled. A neighbor that stands on the goal stalls it only within its slow-down radius past touch.
bool CrowdManager::Impl::IsHeldOffGoal(const dtCrowdAgent& agent) const
{
    if (agent.targetState != DT_CROWDAGENT_TARGET_VALID || agent.ncorners == 0 ||
        (agent.cornerFlags[agent.ncorners - 1] & DT_STRAIGHTPATH_END) == 0 ||
        agent.params.maxSpeed <= 0.0f || agent.nneis == 0)
        return false;
    const float32* goal = &agent.cornerVerts[(agent.ncorners - 1) * 3];
    if (std::abs(goal[1] - agent.npos[1]) > agent.params.height)
        return false;

    const float32 ownDistance = dtVdist2D(agent.npos, goal);
    const Mathematics::Vector3 agentPosition{agent.npos[0], agent.npos[1], agent.npos[2]};
    const Mathematics::Vector3 goalPosition{goal[0], goal[1], goal[2]};
    const dtPolyRef agentPoly = agent.corridor.getFirstPoly();
    const int32 neighborCount = std::min(agent.nneis, DT_CROWDAGENT_MAX_NEIGHBOURS);
    std::array<bool, DT_CROWDAGENT_MAX_NEIGHBOURS> qualifying{};
    bool hasQualifying = false;
    for (int32 neighborIndex = 0; neighborIndex < neighborCount; ++neighborIndex)
    {
        const int32 neighborId = agent.neis[neighborIndex].idx;
        const dtCrowdAgent* neighbor = Crowd->getAgent(neighborId);
        // A passive member at the goal ends the order by IsAgentAtTargetMember instead.
        if (!neighbor || !neighbor->active || Passive[static_cast<std::size_t>(neighborId)])
            continue;
        const float32 touch = agent.params.radius * (1.0f + kTouchMarginRadii) + neighbor->params.radius;
        const Arrival& arrival = Arrivals[static_cast<std::size_t>(neighborId)];
        const bool arrivedAtSameGoal = arrival.Arrived && dtVdist2D(arrival.Goal.v, agent.targetPos) <= kSameGoalMeters;
        const Mathematics::Vector3 neighborPosition{neighbor->npos[0], neighbor->npos[1], neighbor->npos[2]};
        const float32 neighborDistance = dtVdist2D(neighbor->npos, goal);
        // A neighbor that stands where its body keeps the agent off the goal stands on the goal.
        const bool coversGoal = neighborDistance < agent.params.radius + neighbor->params.radius;
        const bool standsOnGoal = coversGoal && Stands(neighborId) &&
            HasClearNavMeshSegment(neighbor->corridor.getFirstPoly(), neighborPosition, goalPosition,
                                   agent.params.queryFilterType);
        if (!arrivedAtSameGoal && !standsOnGoal)
            continue;

        const float32 neighborSeparation = dtVdist2D(neighbor->npos, agent.npos);
        if (!arrivedAtSameGoal && neighborSeparation > touch + agent.params.radius * kSteeringSlowDownRadiusScale)
            continue;
        if (!HasClearNavMeshSegment(agentPoly, agentPosition, neighborPosition, agent.params.queryFilterType))
            continue;
        if (neighborSeparation <= touch)
            return true;
        qualifying[static_cast<std::size_t>(neighborIndex)] = true;
        hasQualifying = true;
    }
    if (!hasQualifying)
        return false;

    const Mathematics::Vector3 steerDirection = SteerDirection(agent);
    if (steerDirection.LengthSquared() <= 0.0f)
        return false;
    return WouldAdvanceWithout(agent, qualifying, steerDirection, ownDistance);
}

void CrowdManager::Impl::RecordStepStarts()
{
    for (std::size_t agentIndex = 0; agentIndex < StepStartDistances.size(); ++agentIndex)
    {
        const dtCrowdAgent* agent = Crowd->getAgent(static_cast<int32>(agentIndex));
        if (agent && agent->active)
            StepStartDistances[agentIndex] = RemainingPathDistance(*agent);
    }
}

// After a step, an agent with a target adds the step to its stalled time when it came nearer by at most
// kUnblockedSpeedFraction of MaxSpeed times the step, then to its held-off time when by kHeldOffSpeedFraction and held
// off its goal; else each is 0. Stalled times come first, because Stands reads them. Progress counts, not the move.
void CrowdManager::Impl::CountHeldOffTime(float32 deltaTime)
{
    for (std::size_t agentIndex = 0; agentIndex < HeldOffSeconds.size(); ++agentIndex)
    {
        const dtCrowdAgent* agent = Crowd->getAgent(static_cast<int32>(agentIndex));
        const bool counts = agent && agent->active && !Arrivals[agentIndex].Arrived && !Passive[agentIndex] &&
                            agent->targetState != DT_CROWDAGENT_TARGET_NONE;
        const float32 stallProgress = counts ? kUnblockedSpeedFraction * agent->params.maxSpeed * deltaTime : 0.0f;
        const bool stalled = counts && StepStartDistances[agentIndex] - RemainingPathDistance(*agent) <= stallProgress;
        StalledSeconds[agentIndex] = stalled ? StalledSeconds[agentIndex] + deltaTime : 0.0f;
    }
    for (std::size_t agentIndex = 0; agentIndex < HeldOffSeconds.size(); ++agentIndex)
    {
        bool heldOff = false;
        if (StalledSeconds[agentIndex] > 0.0f)
        {
            const dtCrowdAgent* agent = Crowd->getAgent(static_cast<int32>(agentIndex));
            const float32 progress = StepStartDistances[agentIndex] - RemainingPathDistance(*agent);
            const float32 heldOffProgress = kHeldOffSpeedFraction * agent->params.maxSpeed * deltaTime;
            heldOff = progress <= heldOffProgress && IsHeldOffGoal(*agent);
        }
        HeldOffSeconds[agentIndex] = heldOff ? HeldOffSeconds[agentIndex] + deltaTime : 0.0f;
    }
}

// The passive member that `point` lies at for `agent`: closer to its center than their two radii,
// and within the member's height vertically. kInvalidCrowdAgent when there is none.
CrowdAgentHandle CrowdManager::Impl::MemberAt(const Mathematics::Vector3& point, const dtCrowdAgent& agent) const
{
    for (const CrowdAgentHandle handle : PassiveHandles)
    {
        const dtCrowdAgent* member = Crowd->getAgent(static_cast<int32>(handle));
        if (std::abs(point.y - member->npos[1]) <= member->params.height &&
            dtVdist2D(point.v, member->npos) < agent.params.radius + member->params.radius)
            return handle;
    }
    return kInvalidCrowdAgent;
}

// True when the end of the agent's path lies closer than their two radii to a neighbor's center, within the
// neighbor's height: the agent cannot stand on the end. The agent must have a path end among its corners.
bool CrowdManager::Impl::HasNeighborOnPathEnd(const dtCrowdAgent& agent) const
{
    const float32* end = &agent.cornerVerts[(agent.ncorners - 1) * 3];
    const int32 neighborCount = std::min(agent.nneis, DT_CROWDAGENT_MAX_NEIGHBOURS);
    for (int32 neighborIndex = 0; neighborIndex < neighborCount; ++neighborIndex)
    {
        const dtCrowdAgent* neighbor = Crowd->getAgent(agent.neis[neighborIndex].idx);
        if (neighbor && neighbor->active && std::abs(end[1] - neighbor->npos[1]) <= neighbor->params.height &&
            dtVdist2D(end, neighbor->npos) < agent.params.radius + neighbor->params.radius)
            return true;
    }
    return false;
}

// Sets the flags of each agent for the next update: kApproachUpdateFlags while the passive member at its target is
// within its collision query range, and within the slow-down radius of the end of its path when no neighbor stands on
// that end (there IsHeldOffGoal decides), so that it reaches the body or the end; else kAgentUpdateFlags.
void CrowdManager::Impl::ChooseUpdateFlags()
{
    TargetMemberCount = 0;
    for (std::size_t agentIndex = 0; agentIndex < TargetMembers.size(); ++agentIndex)
    {
        TargetMembers[agentIndex] = kInvalidCrowdAgent;
        AtTargetMember[agentIndex] = false;
        dtCrowdAgent* agent = Crowd->getEditableAgent(static_cast<int32>(agentIndex));
        if (!agent->active || Passive[agentIndex])
            continue;
        const bool steers = agent->state == DT_CROWDAGENT_STATE_WALKING && !Arrivals[agentIndex].Arrived &&
                            agent->targetState != DT_CROWDAGENT_TARGET_NONE &&
                            agent->targetState != DT_CROWDAGENT_TARGET_FAILED &&
                            agent->targetState != DT_CROWDAGENT_TARGET_VELOCITY;
        const Mathematics::Vector3 target{agent->targetPos[0], agent->targetPos[1], agent->targetPos[2]};
        TargetMembers[agentIndex] = steers && !PassiveHandles.empty() ? MemberAt(target, *agent) : kInvalidCrowdAgent;
        bool approaches = false;
        if (TargetMembers[agentIndex] != kInvalidCrowdAgent)
        {
            ++TargetMemberCount;
            const dtCrowdAgent* member = Crowd->getAgent(static_cast<int32>(TargetMembers[agentIndex]));
            approaches = dtVdist2D(agent->npos, member->npos) <= agent->params.collisionQueryRange;
        }
        const bool arrives = steers && IsWithinSlowDownOfPathEnd(*agent) && !HasNeighborOnPathEnd(*agent);
        agent->params.updateFlags = approaches || arrives ? kApproachUpdateFlags : kAgentUpdateFlags;
        // Detour's topology optimization would lead the corridor of an agent on another route back past the body.
        if (Bypasses[agentIndex].Body != kInvalidCrowdAgent)
            agent->params.updateFlags = static_cast<uint8>(agent->params.updateFlags & ~DT_CROWD_OPTIMIZE_TOPO);
    }
}

void CrowdManager::Impl::MarkTargetMembersReached()
{
    if (TargetMemberCount == 0)
        return;
    for (std::size_t agentIndex = 0; agentIndex < TargetMembers.size(); ++agentIndex)
    {
        AtTargetMember[agentIndex] = false;
        if (TargetMembers[agentIndex] == kInvalidCrowdAgent)
            continue;
        const dtCrowdAgent* agent = Crowd->getAgent(static_cast<int32>(agentIndex));
        const dtCrowdAgent* member = Crowd->getAgent(static_cast<int32>(TargetMembers[agentIndex]));
        AtTargetMember[agentIndex] = agent->active && member->active &&
                                     dtVdist2D(agent->npos, member->npos) <=
                                         agent->params.radius + member->params.radius + kMemberReachMeters;
    }
}

// True when the body in slot `bodyIndex` does not move for `walker`: a passive member slower than a quarter of the
// walker's MaxSpeed (a player that walks moves), or an agent that stands (Stands).
bool CrowdManager::Impl::StandsStill(int32 bodyIndex, const dtCrowdAgent& walker) const
{
    if (!Passive[static_cast<std::size_t>(bodyIndex)])
        return Stands(bodyIndex);
    const dtCrowdAgent* body = Crowd->getAgent(bodyIndex);
    return HorizontalOf(body->vel).Length() < kUnblockedSpeedFraction * walker.params.maxSpeed;
}

// The nearest neighbor that holds the walker's way: it stands still, within half their two heights vertically and
// within the reach of IsHeldOffGoal, ahead on the walker's route closer than their two radii across, and not within
// the two radii of the walker's goal (there the arrival rules decide). kInvalidCrowdAgent when there is none.
CrowdAgentHandle CrowdManager::Impl::FindHoldingBody(const dtCrowdAgent& walker) const
{
    const int32 neighborCount = std::min(walker.nneis, DT_CROWDAGENT_MAX_NEIGHBOURS);
    for (int32 neighborIndex = 0; neighborIndex < neighborCount; ++neighborIndex)
    {
        const int32 bodyIndex = walker.neis[neighborIndex].idx;
        const dtCrowdAgent* body = Crowd->getAgent(bodyIndex);
        if (!body || !body->active || !StandsStill(bodyIndex, walker) ||
            std::abs(body->npos[1] - walker.npos[1]) > 0.5f * (walker.params.height + body->params.height))
            continue;
        const float32 clear = walker.params.radius + body->params.radius;
        const float32 reach = walker.params.radius * (1.0f + kTouchMarginRadii + kSteeringSlowDownRadiusScale) +
                              body->params.radius;
        if (dtVdist2D(body->npos, walker.targetPos) < clear || dtVdist2D(body->npos, walker.npos) > reach)
            continue;
        const float32* from = walker.npos;
        for (int32 corner = 0; corner < walker.ncorners; ++corner)
        {
            const float32* to = &walker.cornerVerts[corner * 3];
            float32 along = 0.0f;
            const float32 acrossSquared = dtDistancePtSegSqr2D(body->npos, from, to, along);
            if (acrossSquared < clear * clear && (corner > 0 || along > 0.0f))
                return static_cast<CrowdAgentHandle>(bodyIndex);
            from = to;
        }
    }
    return kInvalidCrowdAgent;
}

// The body as the route search reads it (HeldBody): its reach is the walker's touch distance, and it closes the polygon
// it stands on when Detour's rays from it across the walker's way meet the edge of the mesh within that reach on both
// sides, so that the walker cannot pass beside it.
HeldBody CrowdManager::Impl::HeldBodyOf(const dtCrowdAgent& walker, const dtCrowdAgent& holder,
                                        const dtQueryFilter& filter) const
{
    HeldBody held;
    dtVcopy(held.Center.v, holder.npos);
    held.Ahead = (HorizontalOf(holder.npos) - HorizontalOf(walker.npos)).NormalizeOrZero();
    held.Reach = walker.params.radius * (1.0f + kTouchMarginRadii) + holder.params.radius;
    const Mathematics::Vector3 extent(holder.params.radius, holder.params.height, holder.params.radius);
    dtPolyRef polygon = 0;
    Mathematics::Vector3 onMesh;
    if (dtStatusFailed(NavQuery->findNearestPoly(holder.npos, extent.v, &filter, &polygon, onMesh.v)) || polygon == 0)
        return held;
    const Mathematics::Vector3 across{-held.Ahead.z, 0.0f, held.Ahead.x};
    for (const float32 side : {1.0f, -1.0f})
    {
        const Mathematics::Vector3 end = onMesh + across * (side * held.Reach);
        dtRaycastHit hit{};
        if (dtStatusFailed(NavQuery->raycast(polygon, onMesh.v, end.v, &filter, 0, &hit)) || hit.t >= 1.0f)
            return held;
    }
    held.Polygon = polygon;
    return held;
}

// Searches a route to the walker's target that does not pass `body` (HeldBodyOf). The walker's corridor takes it when
// its straight path is at most kBypassLengthFactor times the near way's plus kBypassExtraMeters. The search uses at most
// `maxNodes` nodes; returns its outcome.
BypassRouteSearch CrowdManager::Impl::TryBypass(int32 agentIndex, CrowdAgentHandle body, int32 maxNodes)
{
    dtCrowdAgent* walker = Crowd->getEditableAgent(agentIndex);
    const dtCrowdAgent* holder = Crowd->getAgent(static_cast<int32>(body));
    const int32 pathCount = walker->corridor.getPathCount();
    const std::span<const dtPolyRef> path(walker->corridor.getPath(), static_cast<std::size_t>(pathCount));
    if (pathCount == 0 || path.back() != walker->targetRef)
        return {};

    const dtQueryFilter& filter = *Crowd->getFilter(walker->params.queryFilterType);
    int32 routeCount = 0;
    const Mathematics::Vector3 start{walker->npos[0], walker->npos[1], walker->npos[2]};
    const Mathematics::Vector3 target{walker->targetPos[0], walker->targetPos[1], walker->targetPos[2]};
    const HeldBody held = HeldBodyOf(*walker, *holder, filter);
    const BypassRouteSearch search = BypassSearch.FindRoute(*NavMesh, filter, path.front(), start, walker->targetRef,
                                                            target, held, maxNodes, BypassRoute, routeCount);
    if (search.Status != BypassRouteStatus::Found)
        return search;
    const float32 nearLength = StraightLength(path, walker->npos, walker->targetPos);
    const float32 routeLength = StraightLength(std::span(BypassRoute.data(), static_cast<std::size_t>(routeCount)),
                                               walker->npos, walker->targetPos);
    if (nearLength < 0.0f || routeLength < 0.0f || routeLength > kBypassLengthFactor * nearLength + kBypassExtraMeters)
        return search;
    Bypass& bypass = Bypasses[static_cast<std::size_t>(agentIndex)];
    bypass.ClosesPortal = FindPortalClosedByReach(*NavMesh, path, held, bypass.PortalLeft, bypass.PortalRight);
    walker->corridor.setCorridor(walker->targetPos, BypassRoute.data(), routeCount);
    // An earlier replan of Detour must not end this route (RouteRoundHeldWays).
    walker->targetReplan = false;
    bypass.Body = body;
    bypass.BodySerial = SerialOf(body);
    bypass.Reach = held.Reach;
    dtVcopy(bypass.BodyPlace.v, holder->npos);
    bypass.BodyRadius = holder->params.radius;
    return search;
}

// The length in meters of the straight path from `start` to `end` along the polygons of `path`, as the crowd walks a
// corridor; negative when Detour finds no straight path.
float32 CrowdManager::Impl::StraightLength(std::span<const dtPolyRef> path, const float32* start, const float32* end)
{
    int32 cornerCount = 0;
    const auto maxCorners = static_cast<int32>(StraightCorners.size() / 3);
    if (dtStatusFailed(NavQuery->findStraightPath(start, end, path.data(), static_cast<int32>(path.size()),
                                                  StraightCorners.data(), nullptr, nullptr, &cornerCount, maxCorners)) ||
        cornerCount == 0)
        return -1.0f;
    float32 length = dtVdist(start, StraightCorners.data());
    for (int32 corner = 1; corner < cornerCount; ++corner)
        length += dtVdist(&StraightCorners[static_cast<std::size_t>(corner - 1) * 3],
                          &StraightCorners[static_cast<std::size_t>(corner) * 3]);
    return length;
}

// True when the body of a bypass left the crowd, or another body holds its slot. Else true when an end of the portal
// that the body closed lies beyond its reach, or, for a body that closed its polygon, when it moved more than its
// radius: a body that shifts its feet in a door still closes it.
bool CrowdManager::Impl::HasWayOpened(const Bypass& bypass) const
{
    const dtCrowdAgent* body = Crowd->getAgent(static_cast<int32>(bypass.Body));
    if (!body || !body->active || SerialOf(bypass.Body) != bypass.BodySerial)
        return true;
    if (bypass.ClosesPortal)
    {
        const Mathematics::Vector3 place{body->npos[0], body->npos[1], body->npos[2]};
        return !IsPortalWithinReach(place, bypass.Reach, bypass.PortalLeft, bypass.PortalRight);
    }
    return dtVdist2D(body->npos, bypass.BodyPlace.v) > bypass.BodyRadius;
}

// After a step: a walker on another route whose way opened asks Detour for its path again. A walker stalled for
// kDestinationHolderWaitSeconds since its last try, slower than a quarter of its MaxSpeed, tries another route
// (TryBypass). At most kBypassTriesPerStep walkers try in a step, and their searches share kBypassNodesPerStep nodes;
// a try reads no other walker's route.
void CrowdManager::Impl::RouteRoundHeldWays()
{
    std::array<BypassTry, kBypassTriesPerStep> tries{};
    std::size_t tryCount = 0;
    for (std::size_t agentIndex = 0; agentIndex < Bypasses.size(); ++agentIndex)
    {
        Bypass& bypass = Bypasses[agentIndex];
        const dtCrowdAgent* agent = Crowd->getAgent(static_cast<int32>(agentIndex));
        const bool walks = agent->active && !Passive[agentIndex] && !Arrivals[agentIndex].Arrived &&
                           agent->targetState == DT_CROWDAGENT_TARGET_VALID;
        if (StalledSeconds[agentIndex] == 0.0f)
            bypass.TriedAtStall = 0.0f;
        if (bypass.Body != kInvalidCrowdAgent)
        {
            const bool wayOpened = HasWayOpened(bypass);
            if (walks && wayOpened)
                Crowd->requestMoveTarget(static_cast<int32>(agentIndex), agent->targetRef, agent->targetPos);
            // After a replan (a tile under the corridor changed), Detour's corridor passes the body again.
            if (!walks || wayOpened || agent->targetReplan)
                bypass.Body = kInvalidCrowdAgent;
            continue;
        }
        if (!walks || StalledSeconds[agentIndex] < bypass.TriedAtStall + kDestinationHolderWaitSeconds ||
            HorizontalOf(agent->vel).Length() >= kUnblockedSpeedFraction * agent->params.maxSpeed)
            continue;
        const BypassTry candidate{static_cast<int32>(agentIndex), StalledSeconds[agentIndex], bypass.TriedAtStall};
        if (tryCount < tries.size())
        {
            tries[tryCount++] = candidate;
            std::push_heap(tries.begin(), tries.begin() + static_cast<std::ptrdiff_t>(tryCount), SearchesFirst);
        }
        else if (SearchesFirst(candidate, tries.front()))
        {
            std::pop_heap(tries.begin(), tries.end(), SearchesFirst);
            tries.back() = candidate;
            std::push_heap(tries.begin(), tries.end(), SearchesFirst);
        }
    }
    // A walker whose search the shared nodes cut short, or that finds none left, has not tried and searches in a later
    // step.
    std::sort_heap(tries.begin(), tries.begin() + static_cast<std::ptrdiff_t>(tryCount), SearchesFirst);
    int32 nodesLeft = kBypassNodesPerStep;
    for (std::size_t index = 0; index < tryCount && nodesLeft > 0; ++index)
    {
        const int32 agentIndex = tries[index].Agent;
        const CrowdAgentHandle body = FindHoldingBody(*Crowd->getAgent(agentIndex));
        const BypassRouteSearch search =
            body != kInvalidCrowdAgent ? TryBypass(agentIndex, body, nodesLeft) : BypassRouteSearch{};
        const bool cutShort = search.Status == BypassRouteStatus::OutOfNodes && nodesLeft < kQueryNodes;
        nodesLeft -= search.Nodes;
        if (!cutShort)
            Bypasses[static_cast<std::size_t>(agentIndex)].TriedAtStall = tries[index].StalledSeconds;
    }
}

void CrowdManager::Update(float32 deltaTime)
{
    if (!IsInitialized())
        return;
    m_Impl->RecordStepStarts();
    m_Impl->ChooseUpdateFlags();
    m_Impl->Crowd->update(deltaTime, nullptr);
    m_Impl->CountHeldOffTime(deltaTime);
    m_Impl->MarkTargetMembersReached();
    m_Impl->RouteRoundHeldWays();
}

#else // !GE_PATHFINDING_BACKEND_DETOUR

struct CrowdManager::Impl
{
};

CrowdManager::CrowdManager()
    : m_Impl(std::make_unique<Impl>())
{
}

CrowdManager::~CrowdManager() = default;
CrowdManager::CrowdManager(CrowdManager&&) noexcept = default;
CrowdManager& CrowdManager::operator=(CrowdManager&&) noexcept = default;

bool CrowdManager::Initialize(DetourNavMap& /*navMap*/, uint32 /*maxAgents*/)
{
    return false;
}

void CrowdManager::Shutdown()
{
}

bool CrowdManager::IsInitialized() const
{
    return false;
}

uint32 CrowdManager::GetGeneration() const
{
    return 0;
}

CrowdAgentHandle CrowdManager::AddAgent(const Mathematics::WorldPosition& /*position*/, const CrowdAgentParams& /*params*/)
{
    return kInvalidCrowdAgent;
}

void CrowdManager::RemoveAgent(CrowdAgentHandle /*agent*/)
{
}

CrowdAgentHandle CrowdManager::AddPassiveMember(const CrowdPassiveMember& /*member*/)
{
    return kInvalidCrowdAgent;
}

bool CrowdManager::PlacePassiveMember(CrowdAgentHandle /*member*/, const CrowdPassiveMember& /*placed*/)
{
    return false;
}

uint32 CrowdManager::GetPassiveMemberSerial(CrowdAgentHandle /*member*/) const
{
    return 0;
}

bool CrowdManager::IsAgentAtTargetMember(CrowdAgentHandle /*agent*/) const
{
    return false;
}

void CrowdManager::SetAgentTarget(CrowdAgentHandle /*agent*/, const Mathematics::WorldPosition& /*target*/)
{
}

void CrowdManager::MarkAgentArrived(CrowdAgentHandle /*agent*/)
{
}

void CrowdManager::SetAgentParams(CrowdAgentHandle /*agent*/, const CrowdAgentParams& /*params*/)
{
}

CrowdAgentParams CrowdManager::GetAgentParams(CrowdAgentHandle /*agent*/) const
{
    return {};
}

Mathematics::WorldPosition CrowdManager::GetAgentPosition(CrowdAgentHandle /*agent*/) const
{
    return {};
}

Mathematics::Vector3 CrowdManager::GetAgentVelocity(CrowdAgentHandle /*agent*/) const
{
    return {};
}

Mathematics::WorldPosition CrowdManager::GetAgentTarget(CrowdAgentHandle /*agent*/) const
{
    return {};
}

bool CrowdManager::IsAgentActive(CrowdAgentHandle /*agent*/) const
{
    return false;
}

bool CrowdManager::HoldsAgentAt(CrowdAgentHandle /*agent*/, const Mathematics::WorldPosition& /*position*/) const
{
    return false;
}

uint32 CrowdManager::GetAgentCount() const
{
    return 0;
}

float32 CrowdManager::GetAgentHeldOffSeconds(CrowdAgentHandle /*agent*/) const
{
    return 0.0f;
}

float32 CrowdManager::GetAgentStalledSeconds(CrowdAgentHandle /*agent*/) const
{
    return 0.0f;
}

uint32 CrowdManager::GetAgentCorners(CrowdAgentHandle /*agent*/, std::span<Mathematics::WorldPosition> /*outCorners*/) const
{
    return 0;
}

void CrowdManager::Update(float32 /*deltaTime*/)
{
}

#endif // GE_PATHFINDING_BACKEND_DETOUR

} // namespace GameEngine::Pathfinding
