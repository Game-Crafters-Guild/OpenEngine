#pragma once

#include "Mathematics/WorldPosition.h"
#include "Types/Types.h"

#include <memory>
#include <span>

namespace GameEngine::Pathfinding
{

class DetourNavMap;

enum class ObstacleAvoidanceQuality : uint8
{
    Low = 0,
    Medium = 1,
    Good = 2,
    High = 3
};

struct CrowdAgentParams
{
    float32 Radius = 0.6f;
    float32 Height = 2.0f;
    float32 MaxAcceleration = 8.0f;
    float32 MaxSpeed = 3.5f;
    ObstacleAvoidanceQuality AvoidanceQuality = ObstacleAvoidanceQuality::High;
    float32 SeparationWeight = 2.0f;
    float32 CollisionQueryRange = 0.0f;    // 0 = auto (Radius * 12)
    float32 PathOptimizationRange = 0.0f;  // 0 = auto (Radius * 30)
};

// A body in the crowd that the crowd does not move, such as a player character: a vertical cylinder
// of Radius about Position, Height tall. Velocity is in meters per second; the agents' avoidance
// uses it to anticipate the body.
struct CrowdPassiveMember
{
    Mathematics::WorldPosition Position;
    Mathematics::Vector3 Velocity;
    float32 Radius = 0.5f;
    float32 Height = 2.0f;
};

using CrowdAgentHandle = int32;
static constexpr CrowdAgentHandle kInvalidCrowdAgent = -1;

// Thread safety: CrowdManager is NOT internally synchronized. All public methods
// (Initialize, Shutdown, AddAgent, RemoveAgent, SetAgentTarget, SetAgentParams,
// Update, and all getters) must be called from the same thread or externally
// synchronized. The goal is to make this thread-safe in the future — avoid
// adding shared mutable state without synchronization.
class CrowdManager
{
public:
    CrowdManager();
    ~CrowdManager();

    CrowdManager(const CrowdManager&) = delete;
    CrowdManager& operator=(const CrowdManager&) = delete;
    CrowdManager(CrowdManager&&) noexcept;
    CrowdManager& operator=(CrowdManager&&) noexcept;

    bool Initialize(DetourNavMap& navMap, uint32 maxAgents);
    void Shutdown();
    bool IsInitialized() const;
    // Counts the crowd's starts; 0 before the first. A handle AddAgent returned under another
    // generation names a slot of an earlier start, which another agent may now hold.
    uint32 GetGeneration() const;

    // Agents come first: in a full crowd, the passive member farthest from its nearest agent leaves
    // for the new agent. kInvalidCrowdAgent when the crowd holds only agents, or is not started.
    CrowdAgentHandle AddAgent(const Mathematics::WorldPosition& position, const CrowdAgentParams& params);
    // Removes an agent or a passive member.
    void RemoveAgent(CrowdAgentHandle agent);
    // Adds a passive member: the agents steer round it and keep their separation from it, and the crowd
    // never moves it. kInvalidCrowdAgent when the crowd is full or not started, or no mesh tile is under
    // the member or next to it. A full crowd logs the first member it refuses, once in each start.
    CrowdAgentHandle AddPassiveMember(const CrowdPassiveMember& member);
    // Sets the place, velocity and size of a passive member for the next Update. False when the member
    // left instead: the mesh has no tile under its new place or next to it.
    bool PlacePassiveMember(CrowdAgentHandle member, const CrowdPassiveMember& placed);
    // The serial that AddPassiveMember gave the member in slot `member`, unique in this start; 0 when the
    // slot holds no passive member. A slot that an agent or a later member took reads another value.
    uint32 GetPassiveMemberSerial(CrowdAgentHandle member) const;
    // True after an Update in which the agent's target lay within the two radii of a passive member and
    // the agent stood within the two radii and 5 cm of that member's center. On the way, the agent steers
    // without separation and avoidance while that member is within its collision query range.
    bool IsAgentAtTargetMember(CrowdAgentHandle agent) const;

    void SetAgentTarget(CrowdAgentHandle agent, const Mathematics::WorldPosition& target);
    // Marks the agent arrived at the goal it steered to: it drops its move target and stays in the
    // crowd as a stationary member, which keeps its place and yields to a push. A new target or its
    // removal ends that.
    void MarkAgentArrived(CrowdAgentHandle agent);
    void SetAgentParams(CrowdAgentHandle agent, const CrowdAgentParams& params);
    // The parameters the agent steers with. CollisionQueryRange and PathOptimizationRange hold the
    // ranges in use, derived from the radius when set as 0. A handle that names no active agent gives the defaults.
    CrowdAgentParams GetAgentParams(CrowdAgentHandle agent) const;

    // The origin for an agent that the crowd does not hold.
    Mathematics::WorldPosition GetAgentPosition(CrowdAgentHandle agent) const;
    // True when the crowd holds `agent` at the chart-local value of `position`, compared in the crowd's 32-bit
    // chart frame: the crowd did not move an agent that stands at `position`. False for an agent it does not hold.
    bool HoldsAgentAt(CrowdAgentHandle agent, const Mathematics::WorldPosition& position) const;
    // Meters per second; zero for an agent that the crowd does not hold.
    Mathematics::Vector3 GetAgentVelocity(CrowdAgentHandle agent) const;
    Mathematics::WorldPosition GetAgentTarget(CrowdAgentHandle agent) const;
    bool IsAgentActive(CrowdAgentHandle agent) const;
    /// The active agents of this start, without the passive members; 0 when the crowd is not started.
    uint32 GetAgentCount() const;
    // Seconds of crowd steps without a break in which the agent came nearer its goal slower than a tenth of its MaxSpeed
    // while a neighbor beside it held it off: one arrived at the same goal, or one that stands where its body covers the
    // goal (arrived, stalled at its own path end, or stalled for kDestinationHolderWaitSeconds). 0 after a new target,
    // an arrival or a join.
    float32 GetAgentHeldOffSeconds(CrowdAgentHandle agent) const;
    // Seconds of crowd steps without a break in which the agent, with a target, came nearer it slower than a quarter
    // of its MaxSpeed, for any cause. 0 after a new target, an arrival or a join, and for a passive member.
    float32 GetAgentStalledSeconds(CrowdAgentHandle agent) const;
    // Writes the corners that the agent steers by after the last Update, nearest first, as world points, at most
    // `outCorners.size()` of them (Detour keeps 4), and returns their count. The last is its target once the
    // target is that near. 0 for an agent that the crowd does not hold or that has no path yet.
    uint32 GetAgentCorners(CrowdAgentHandle agent, std::span<Mathematics::WorldPosition> outCorners) const;

    // Advances the crowd by one step of `deltaTime` seconds.
    void Update(float32 deltaTime);

private:
    struct Impl;
    std::unique_ptr<Impl> m_Impl;
};

} // namespace GameEngine::Pathfinding
