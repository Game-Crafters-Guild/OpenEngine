#pragma once

#include "AIECS/AiTaskDefinition.h"
#include "ECS/ECS.h"
#include "Types/Types.h"

#include <span>

namespace GameEngine::AIECS
{

// The memory of a use of a task of script code starts with one hidden cell: the result of the instance's last tick,
// which the next decision reads. The memory struct of the class starts at the cell after it.
inline constexpr uint16 kScriptTaskResultCell = 0;
inline constexpr uint16 kScriptTaskHiddenCells = 1;

// The values of the hidden cell.
enum class AiScriptTaskResult : uint32
{
    // No result: the next decision writes a tick row.
    None = 0,
    // The last tick returned Succeeded.
    Succeeded = 1,
    // The last tick returned Failed, or Enter or Tick threw.
    Failed = 2,
};

// The hidden cell of the use whose cells are `use`.
inline uint32& ScriptTaskResultOf(std::span<uint32> use)
{
    return use[kScriptTaskResultCell];
}

// The cells of the memory struct of the use whose cells are `use`.
inline std::span<uint32> ScriptTaskMemoryOf(std::span<uint32> use)
{
    return use.subspan(kScriptTaskHiddenCells);
}

// The kind of a row, in the order of the batch: every exit, then every enter, then every tick.
enum class AiScriptTaskRowKind : uint8
{
    Exit,
    Enter,
    Tick,
};

// One request of the state-tree host for one call of a method of a task of script code for one instance. An instance
// is the use whose hidden cell is FirstCell in the cells of Agent.
struct AiScriptTaskRow
{
    ECS::EntityHandle Agent;
    // The index of the agent's decision row in the AI tick's decision rows; its events go there.
    uint32 DecisionRow = 0;
    // An exit: the first of the cells of the memory copy in AiScriptTaskRows::Copies.
    uint32 Copy = 0;
    // The first byte of the copy of the arguments struct of the row's use in AiScriptTaskRows::Arguments.
    uint32 Arguments = 0;
    // The place of the row in the AI tick's list; the batch sets it to keep the order of writing.
    uint32 Order = 0;
    // The registry id of the task.
    uint16 Task = 0;
    uint16 FirstCell = 0;
    // The cells of the use, the hidden cell included.
    uint16 Cells = 0;
    AiScriptTaskRowKind Kind = AiScriptTaskRowKind::Tick;
    AiTaskExitReason Reason = AiTaskExitReason::Completed;
};

} // namespace GameEngine::AIECS
