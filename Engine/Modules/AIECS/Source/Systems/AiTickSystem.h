#pragma once

#include "AiDecisionRow.h"
#include "AiDueAgent.h"
#include "ECS/Systems.h"
#include "StateTree/AiEntityParameterBinder.h"
#include "StateTree/AiStateTreeDecider.h"
#include "StateTree/Save/AiStatePathRestorer.h"

#include <memory>
#include <vector>

namespace GameEngine::AIECS
{

class AiRegistry;
struct AiProgram;
struct AiStateTreeProgram;

/// Publishes the AI clock from the world's SimulationClock, and at each AI tick delivers the AI events, reloads the
/// programs, checks the paths and the entity parameters, adds and removes Components::AiStateTree, and restores the
/// state-tree paths of a game save.
class AiTickSystem : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    static constexpr ECS::SystemRunsIn RunsIn = ECS::SystemRunsIn::PlayOnly;

    /// The commands of a reload go to `rows`, ahead of the decisions of the tick, and its rows for the tasks of script
    /// code to `scriptRows`, which AiDecideSystem runs after its jobs.
    AiTickSystem(AiRegistry& registry, std::shared_ptr<std::vector<AiDecisionRow>> rows,
                 std::shared_ptr<AiScriptTaskRows> scriptRows);
    AiTickSystem(const AiTickSystem&) = delete;
    AiTickSystem& operator=(const AiTickSystem&) = delete;

    void Update(ECS::World& world, float32 deltaTime) override;
    const char* GetName() const override { return "AiTickSystem"; }
    // World::Clear removes the clock and this system adds it again. A singleton write may rehash
    // the map that other systems read, so no other system runs beside this one.
    bool RequiresExclusiveUpdate() const override { return true; }

private:
    // Moves each agent whose path belongs to the reloaded program `id` to its new program.
    void RemapAgents(ECS::World& world, uint32 tick, uint16 id, const AiStateTreeProgram& oldProgram);
    // Keeps the active option of each agent on the reloaded utility program `id` when the new program has the option
    // with the same task and its cooldown cells fit in the agent's cells. Else the task exits with Reloaded and the
    // agent is due at this AI tick; it does not choose while its cells cannot hold the new cooldowns.
    void RemapOptionAgents(ECS::World& world, uint32 tick, uint16 id, const AiProgram& oldProgram);
    // Keeps the path of each agent whose path belongs to a program in m_Bound in its program.
    void KeepPathsInBoundPrograms(ECS::World& world);
    // Adds AiStateTree to each agent whose Program is a state tree, and removes it from each agent whose Program
    // and PathProgram are not.
    void KeepStateTreesWithPrograms(ECS::World& world);

    AiRegistry& m_Registry;
    std::shared_ptr<std::vector<AiDecisionRow>> m_Rows;
    std::shared_ptr<AiScriptTaskRows> m_ScriptRows;
    AiStateTreeDecider m_StateTrees;
    AiEntityParameterBinder m_Parameters;
    AiStatePathRestorer m_SavedPaths;
    std::vector<AiDueAgent> m_Remapped;
    // The programs that a bind filled since this world's last AI tick.
    std::vector<uint16> m_Bound;
    // The programs that a bind or a reload changed in this AI tick.
    std::vector<uint16> m_ChangedPrograms;
    // The agents whose path belongs to a program in m_Bound.
    std::vector<ECS::EntityHandle> m_BoundAgents;
    // The agents that KeepStateTreesWithPrograms changes, kept to reuse its memory.
    std::vector<ECS::EntityHandle> m_Changed;
};

} // namespace GameEngine::AIECS
