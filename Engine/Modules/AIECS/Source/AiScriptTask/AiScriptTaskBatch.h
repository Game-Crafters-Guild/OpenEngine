#pragma once

#include "AIECS/AiScriptTask/AiScriptTask.h"
#include "AiScriptTask/AiScriptTaskRows.h"
#include "ECS/ECS.h"
#include "Types/Types.h"

#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::AIECS
{

class AiCommandData;
class AiRegistry;
struct AiDecisionRow;

/// Runs the rows of the tasks of script code of one AI tick on the calling thread of AiDecideSystem, after its jobs:
/// every exit, then every enter, then every tick, one call for each kind and task. A result that ends a task goes
/// into the hidden cell and wakes the agent; an event or an order of a call goes into the agent's decision row.
class AiScriptTaskBatch
{
public:
    /// `rows` is the list that the AI systems of the schedule fill in one AI tick; `commandData` keeps the data of the
    /// orders whose command takes a struct of its class, for AiApplySystem.
    AiScriptTaskBatch(const AiRegistry& registry, std::shared_ptr<AiScriptTaskRows> rows,
                      std::shared_ptr<AiCommandData> commandData);

    /// Runs and empties the rows of the AI tick `tick`. `decisionRows` are the AI tick's decision rows, which
    /// AiScriptTaskRow::DecisionRow indexes.
    void Run(ECS::World& world, uint32 tick, std::span<AiDecisionRow> decisionRows);

private:
    // Fills m_Kept with the rows that the two removal rules keep.
    void KeepRows();
    // Runs the kept rows [begin, end), which have one kind and one task.
    void RunCall(ECS::World& world, uint32 tick, std::span<AiDecisionRow> decisionRows, size_t begin, size_t end);
    // Collects the rows of the call into the spans of m_Call, with the arguments struct of argumentBytes of each row;
    // false when no row is left.
    bool CollectCall(ECS::World& world, std::span<AiDecisionRow> decisionRows, size_t begin, size_t end,
                     uint16 memoryCells, uint32 argumentBytes);
    // Writes back the memory, the results, the events and the orders of the call.
    void FinishCall(ECS::World& world, uint32 tick, std::span<AiDecisionRow> decisionRows, AiScriptTaskRowKind kind);
    // Adds the order `given` to the decision row of its agent when the command takes data of its size and the decision
    // row is of the agent of its row: a row of an older AI tick can name another agent's decision row.
    void AddOrder(const AiScriptTaskOrder& given, std::span<AiDecisionRow> decisionRows);

    const AiRegistry& m_Registry;
    std::shared_ptr<AiScriptTaskRows> m_Rows;
    std::shared_ptr<AiCommandData> m_CommandData;
    std::vector<AiScriptTaskRow> m_Kept;
    // The instances whose Enter failed in this batch: their tick rows do not run.
    std::vector<std::pair<ECS::EntityHandle, uint16>> m_FailedEnters;
    // The spans of one call, row by row: the agent, the first cell and the cells of the use (empty for an exit), the
    // memory, the arguments struct, the reason, the result, the room of its decision row.
    AiScriptTaskCall m_Call;
    std::vector<ECS::EntityHandle> m_Agents;
    std::vector<uint16> m_FirstCells;
    std::vector<std::span<uint32>> m_Uses;
    std::vector<uint32> m_Memory;
    std::vector<uint8> m_Arguments;
    std::vector<uint8> m_Reasons;
    std::vector<uint8> m_Results;
    std::vector<uint32> m_RoomOf;
    // One room for each decision row of the call, for its events and for its orders, and that row's index.
    std::vector<uint8> m_Rooms;
    std::vector<uint8> m_OrderRooms;
    std::vector<uint32> m_RoomRows;
    std::vector<AiScriptTaskEvent> m_Events;
    std::vector<AiScriptTaskOrder> m_Orders;
};

} // namespace GameEngine::AIECS
