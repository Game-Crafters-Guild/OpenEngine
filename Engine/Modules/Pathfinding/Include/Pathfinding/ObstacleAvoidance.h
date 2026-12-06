#pragma once

#include "Mathematics/WorldPosition.h"
#include "Types/Types.h"

#include <memory>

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

    CrowdAgentHandle AddAgent(const Mathematics::WorldPosition& position, const CrowdAgentParams& params);
    void RemoveAgent(CrowdAgentHandle agent);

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
    /// The active agents of this start; 0 when the crowd is not started.
    uint32 GetAgentCount() const;
    // Seconds of crowd steps without a break in which the agent came nearer its goal slower than a
    // tenth of its MaxSpeed while a neighbor beside it, arrived at the same goal or on it, held it off.
    // 0 after a new target, an arrival or a join.
    float32 GetAgentHeldOffSeconds(CrowdAgentHandle agent) const;

    // Advances the crowd by one step of `deltaTime` seconds.
    void Update(float32 deltaTime);

private:
    struct Impl;
    std::unique_ptr<Impl> m_Impl;
};

} // namespace GameEngine::Pathfinding
