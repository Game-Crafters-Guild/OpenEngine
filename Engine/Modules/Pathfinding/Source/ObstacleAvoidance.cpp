#include "Pathfinding/ObstacleAvoidance.h"
#include "Pathfinding/DetourNavMap.h"
#include "Logger/Logger.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <span>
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
// Matches dtCrowd::init's obstacle segment capacity.
constexpr int32 kMaxAvoidanceSegments = 8;
// Minimum squared 2D separation distance and weight matching Detour's separation pass.
constexpr float32 kSeparationMinDistanceSquared = 0.00001f;
constexpr float32 kSeparationWeightEpsilon = 0.0001f;
// Matches Detour's calcSmoothSteerDirection turn-anticipation weight.
constexpr float32 kSteeringTurnWeight = 0.5f;
// Matches Detour's dtCrowd::update end-of-path slowdown radius scale.
constexpr float32 kSteeringSlowDownRadiusScale = 2.0f;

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
    // Per crowd agent index: the seconds of steps, without a break, it stood held off its goal.
    std::vector<float32> HeldOffSeconds;
    // Per crowd agent index: its remaining path distance, in meters, at the start of the step.
    std::vector<float32> StepStartDistances;

    void ResetAgent(CrowdAgentHandle agent)
    {
        if (agent < 0 || static_cast<std::size_t>(agent) >= Arrivals.size())
            return;
        Arrivals[static_cast<std::size_t>(agent)] = {};
        HeldOffSeconds[static_cast<std::size_t>(agent)] = 0.0f;
    }

    bool HasClearNavMeshSegment(dtPolyRef startPoly, const Mathematics::Vector3& start,
                                const Mathematics::Vector3& end, uint8 filterIndex) const;
    bool WouldAdvanceWithout(const dtCrowdAgent& agent, std::span<const bool> excludedNeighbors,
                             const Mathematics::Vector3& steerDirection, float32 ownDistance) const;
    bool IsHeldOffGoal(const dtCrowdAgent& agent) const;
    void RecordStepStarts();
    void CountHeldOffTime(float32 deltaTime);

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

    if (dtStatusFailed(m_Impl->NavQuery->init(m_Impl->NavMesh, 2048)))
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
    m_Impl->StepStartDistances.assign(maxAgents, 0.0f);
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
    m_Impl->StepStartDistances.clear();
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
    agentParams.updateFlags = DT_CROWD_ANTICIPATE_TURNS | DT_CROWD_OPTIMIZE_VIS |
                              DT_CROWD_OPTIMIZE_TOPO | DT_CROWD_OBSTACLE_AVOIDANCE |
                              DT_CROWD_SEPARATION;
    agentParams.obstacleAvoidanceType = static_cast<uint8>(params.AvoidanceQuality);
    agentParams.queryFilterType = 0;

    const auto handle = static_cast<CrowdAgentHandle>(m_Impl->Crowd->addAgent(pos.v, &agentParams));
    m_Impl->ResetAgent(handle);
    if (handle != kInvalidCrowdAgent)
        ++m_Impl->AgentCount;
    return handle;
}

void CrowdManager::RemoveAgent(CrowdAgentHandle agent)
{
    if (!IsAgentActive(agent))
        return;
    m_Impl->Crowd->removeAgent(static_cast<int32>(agent));
    --m_Impl->AgentCount;
    m_Impl->ResetAgent(agent);
}

void CrowdManager::SetAgentTarget(CrowdAgentHandle agent, const Mathematics::WorldPosition& target)
{
    if (!IsInitialized() || agent == kInvalidCrowdAgent)
        return;
    // A new target starts the held-off time again, also when the crowd keeps the old target.
    if (static_cast<std::size_t>(agent) < m_Impl->HeldOffSeconds.size())
        m_Impl->HeldOffSeconds[static_cast<std::size_t>(agent)] = 0.0f;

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

// True when the end of the agent's path is one of its next steering corners, within its height
// vertically, and clear-line neighbors arrived at the same goal or standing on the goal either touch
// it or hold its planned avoidance velocity stalled.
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
        if (!neighbor || !neighbor->active)
            continue;
        const float32 touch = agent.params.radius * (1.0f + kTouchMarginRadii) + neighbor->params.radius;
        const Arrival& arrival = Arrivals[static_cast<std::size_t>(neighborId)];
        const bool arrivedAtSameGoal = arrival.Arrived && dtVdist2D(arrival.Goal.v, agent.targetPos) <= kSameGoalMeters;
        const Mathematics::Vector3 neighborPosition{neighbor->npos[0], neighbor->npos[1], neighbor->npos[2]};
        const float32 neighborDistance = dtVdist2D(neighbor->npos, goal);
        const bool standsOnGoal = neighborDistance < ownDistance && neighborDistance <= touch &&
            HasClearNavMeshSegment(neighbor->corridor.getFirstPoly(), neighborPosition, goalPosition,
                                   agent.params.queryFilterType);
        if (!arrivedAtSameGoal && !standsOnGoal)
            continue;

        if (!HasClearNavMeshSegment(agentPoly, agentPosition, neighborPosition, agent.params.queryFilterType))
            continue;
        if (dtVdist2D(neighbor->npos, agent.npos) <= touch)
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

// After a step: an agent that came nearer its target by at most kHeldOffSpeedFraction of its
// MaxSpeed times the step, and is held off its goal, adds the step; any other agent starts from 0.
// Progress, not the velocity or the move: a pinned or a circling agent moves but gets no nearer.
void CrowdManager::Impl::CountHeldOffTime(float32 deltaTime)
{
    for (std::size_t agentIndex = 0; agentIndex < HeldOffSeconds.size(); ++agentIndex)
    {
        const dtCrowdAgent* agent = Crowd->getAgent(static_cast<int32>(agentIndex));
        bool heldOff = false;
        if (agent && agent->active && !Arrivals[agentIndex].Arrived)
        {
            const float32 progress = StepStartDistances[agentIndex] - RemainingPathDistance(*agent);
            const float32 stallProgress = kHeldOffSpeedFraction * agent->params.maxSpeed * deltaTime;
            heldOff = progress <= stallProgress && IsHeldOffGoal(*agent);
        }
        HeldOffSeconds[agentIndex] = heldOff ? HeldOffSeconds[agentIndex] + deltaTime : 0.0f;
    }
}

void CrowdManager::Update(float32 deltaTime)
{
    if (!IsInitialized())
        return;
    m_Impl->RecordStepStarts();
    m_Impl->Crowd->update(deltaTime, nullptr);
    m_Impl->CountHeldOffTime(deltaTime);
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

void CrowdManager::Update(float32 /*deltaTime*/)
{
}

#endif // GE_PATHFINDING_BACKEND_DETOUR

} // namespace GameEngine::Pathfinding
