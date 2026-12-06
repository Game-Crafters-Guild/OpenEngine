#pragma once

#include "ECS/ECS.h"
#include "Types/Types.h"

#include <span>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Components
{
struct AiSavedStatePath;
struct AiStateTree;
} // namespace GameEngine::Components

namespace GameEngine::AIECS
{

class AiRegistry;
struct AiStateTreeProgram;

/// Moves each saved path (Components::AiSavedStatePath) into AiStateTree when the program can run. It keeps the saved
/// states, from the root, that match the program, and runs no Enter or Exit.
class AiStatePathRestorer
{
public:
    explicit AiStatePathRestorer(const AiRegistry& registry);

    /// A key of the tasks of state `state` of `program`: its join, its task names in order and the place of each
    /// task's memory. A save keeps it, so a load can tell whether the state still runs the same tasks with their memory
    /// in the same cells.
    static uint32 TaskListKey(const AiRegistry& registry, const AiStateTreeProgram& program, uint16 state);
    /// A key of the cooldown layout of `program`: its slot count and the stable ids of its cooldown states in slot
    /// order. A save keeps it, so a load can tell whether the cooldown cells still belong to the same states.
    static uint32 CooldownLayoutKey(const AiStateTreeProgram& program);

    /// Restores the saved path of each agent whose program can run, and drops the saved path of an agent whose program
    /// is no state tree. A saved tick after `tick` becomes `tick`. Call it on the main thread while no AI system runs,
    /// after the agents with a state-tree program have their AiStateTree.
    void Restore(ECS::World& world, uint32 tick);

private:
    // The number of saved frames, from the root, that `program` still has under the same parent with the same tasks
    // and whose progress fits. `outStates` gets their state indices; `outProgressDoesNotFit` is true when the first
    // frame that does not match is in the program and only its progress does not fit.
    uint8 CountMatchingFrames(const AiStateTreeProgram& program, const Components::AiSavedStatePath& saved,
                              std::span<uint16> outStates, bool& outProgressDoesNotFit) const;
    void RestoreAgent(ECS::World& world, ECS::EntityHandle entity, const Components::AiSavedStatePath& saved,
                      uint32 tick, Components::AiStateTree& tree) const;
    // Logs that the saved state `stateId` at `depth` does not match the program, why, and what the agent does. `parent`
    // is the program index of the kept state above it, or kStateTreeNone; the log names the file of its children.
    static void ReportMismatch(ECS::EntityHandle entity, uint16 programId, const AiStateTreeProgram& program,
                               uint32 stateId, uint8 depth, uint16 parent, bool progressDoesNotFit);
    // Logs that the agent's cooldowns end: the program's cooldown states changed after the save, or, when
    // `hasLayout` is false, the save holds no cooldown layout.
    static void ReportCooldownChange(ECS::EntityHandle entity, uint16 programId, const AiStateTreeProgram& program,
                                     bool hasLayout);

    const AiRegistry& m_Registry;
    std::vector<ECS::EntityHandle> m_Restored;
};

} // namespace GameEngine::AIECS
