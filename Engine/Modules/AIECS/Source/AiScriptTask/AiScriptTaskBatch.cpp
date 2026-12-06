#include "AiScriptTask/AiScriptTaskBatch.h"

#include "AIECS/AiRegistry.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCells.h"
#include "AiDecisionRow.h"
#include "AiScriptCommand/AiCommandData.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <utility>

namespace GameEngine::AIECS
{

namespace
{

// By entity, then first cell.
bool InstanceFirst(const AiScriptTaskRow& left, const AiScriptTaskRow& right)
{
    return left.Agent != right.Agent ? left.Agent < right.Agent : left.FirstCell < right.FirstCell;
}

// The rows of one instance follow each other, in the order of writing (AiScriptTaskRow::Order).
bool InstanceThenWritingFirst(const AiScriptTaskRow& left, const AiScriptTaskRow& right)
{
    if (left.Agent != right.Agent || left.FirstCell != right.FirstCell)
        return InstanceFirst(left, right);
    return left.Order < right.Order;
}

bool SameInstance(const AiScriptTaskRow& left, const AiScriptTaskRow& right)
{
    return left.Agent == right.Agent && left.FirstCell == right.FirstCell;
}

// The order of the batch: kind, then task, then entity, then first cell.
bool BatchFirst(const AiScriptTaskRow& left, const AiScriptTaskRow& right)
{
    if (left.Kind != right.Kind)
        return left.Kind < right.Kind;
    if (left.Task != right.Task)
        return left.Task < right.Task;
    return InstanceFirst(left, right);
}

bool IsTick(const AiScriptTaskRow& row)
{
    return row.Kind == AiScriptTaskRowKind::Tick;
}

bool IsEnter(const AiScriptTaskRow& row)
{
    return row.Kind == AiScriptTaskRowKind::Enter;
}

AiScriptTaskFunction FunctionOf(const AiScriptTask& task, AiScriptTaskRowKind kind)
{
    switch (kind)
    {
    case AiScriptTaskRowKind::Exit:
        return task.Exit;
    case AiScriptTaskRowKind::Enter:
        return task.Enter;
    case AiScriptTaskRowKind::Tick:
        return task.Tick;
    }
    return nullptr;
}

} // namespace

AiScriptTaskBatch::AiScriptTaskBatch(const AiRegistry& registry, std::shared_ptr<AiScriptTaskRows> rows,
                                     std::shared_ptr<AiCommandData> commandData)
    : m_Registry(registry), m_Rows(std::move(rows)), m_CommandData(std::move(commandData))
{
}

void AiScriptTaskBatch::Run(ECS::World& world, uint32 tick, std::span<AiDecisionRow> decisionRows)
{
    if (m_Rows->Rows.empty())
        return;
    KeepRows();
    std::sort(m_Kept.begin(), m_Kept.end(), &BatchFirst);
    m_FailedEnters.clear();
    for (size_t begin = 0; begin < m_Kept.size();)
    {
        size_t end = begin + 1;
        while (end < m_Kept.size() && m_Kept[end].Kind == m_Kept[begin].Kind && m_Kept[end].Task == m_Kept[begin].Task)
            ++end;
        RunCall(world, tick, decisionRows, begin, end);
        begin = end;
    }
    m_Rows->Clear();
}

void AiScriptTaskBatch::KeepRows()
{
    std::vector<AiScriptTaskRow>& rows = m_Rows->Rows;
    // The rows of one instance come from one thread in the order of writing; the place in the list keeps that order
    // through a sort that asks for no memory.
    for (size_t index = 0; index < rows.size(); ++index)
        rows[index].Order = static_cast<uint32>(index);
    std::sort(rows.begin(), rows.end(), &InstanceThenWritingFirst);
    m_Kept.clear();
    for (size_t begin = 0; begin < rows.size();)
    {
        const size_t first = m_Kept.size();
        size_t end = begin;
        for (; end < rows.size() && SameInstance(rows[end], rows[begin]); ++end)
        {
            const AiScriptTaskRow& row = rows[end];
            if (row.Kind == AiScriptTaskRowKind::Exit)
            {
                // An exit ends the instance: its tick of the same step does not run, and an instance that the same
                // AI tick entered gets neither call.
                m_Kept.erase(std::remove_if(m_Kept.begin() + first, m_Kept.end(), &IsTick), m_Kept.end());
                const auto entered = std::find_if(m_Kept.begin() + first, m_Kept.end(), &IsEnter);
                if (entered != m_Kept.end())
                {
                    m_Kept.erase(entered);
                    continue;
                }
            }
            m_Kept.push_back(row);
        }
        // The interpreter ticks an instance at most once in an AI tick; a second tick row is a defect of the writer.
        assert(std::count_if(m_Kept.begin() + first, m_Kept.end(), &IsTick) <= 1 &&
               "AiScriptTaskBatch: an instance has two tick rows in one AI tick");
        begin = end;
    }
}

void AiScriptTaskBatch::RunCall(ECS::World& world, uint32 tick, std::span<AiDecisionRow> decisionRows, size_t begin,
                                size_t end)
{
    const AiScriptTaskRowKind kind = m_Kept[begin].Kind;
    const uint16 task = m_Kept[begin].Task;
    const AiScriptTask* script = m_Registry.FindScriptTask(task);
    if (script == nullptr)
        return;
    const AiScriptTaskFunction function = FunctionOf(*script, kind);
    // A class with no Enter or no Exit: the rows only took part in the removal.
    if (function == nullptr ||
        !CollectCall(world, decisionRows, begin, end, m_Registry.GetTask(task).MemoryCells, script->ArgumentBytes))
        return;
    m_Call.Tick = tick;
    m_Registry.CallScriptTask(function, script->Context, world, m_Call);
    FinishCall(world, tick, decisionRows, kind);
}

bool AiScriptTaskBatch::CollectCall(ECS::World& world, std::span<AiDecisionRow> decisionRows, size_t begin, size_t end,
                                    uint16 memoryCells, uint32 argumentBytes)
{
    const AiScriptTaskRowKind kind = m_Kept[begin].Kind;
    const uint32 structCells = memoryCells - kScriptTaskHiddenCells;
    m_Agents.clear();
    m_FirstCells.clear();
    m_Uses.clear();
    m_Memory.clear();
    m_Arguments.clear();
    m_Reasons.clear();
    m_RoomOf.clear();
    m_Rooms.clear();
    m_OrderRooms.clear();
    m_RoomRows.clear();
    // The rooms of the decision rows of the current agent start here; the rows of one agent follow each other.
    size_t agentRooms = 0;
    for (size_t index = begin; index < end; ++index)
    {
        const AiScriptTaskRow& row = m_Kept[index];
        // Systems between the remap and the batch can destroy the entity or remove its AiAgent: no call.
        if (row.Cells != memoryCells || !world.IsValid(row.Agent) ||
            !world.HasComponent<Components::AiAgent>(row.Agent))
            continue;
        const std::pair<ECS::EntityHandle, uint16> instance{row.Agent, row.FirstCell};
        if (kind == AiScriptTaskRowKind::Tick &&
            std::find(m_FailedEnters.begin(), m_FailedEnters.end(), instance) != m_FailedEnters.end())
            continue;
        std::span<uint32> use;
        if (kind != AiScriptTaskRowKind::Exit)
        {
            use = FindTaskMemory(world, row.Agent, row.FirstCell, memoryCells);
            if (use.empty())
                continue;
        }
        if (m_Agents.empty() || m_Agents.back() != row.Agent)
            agentRooms = m_Rooms.size();
        const auto room = std::find(m_RoomRows.begin() + static_cast<std::ptrdiff_t>(agentRooms), m_RoomRows.end(),
                                    row.DecisionRow);
        if (room == m_RoomRows.end())
        {
            const AiDecisionRow& decisionRow = decisionRows[row.DecisionRow];
            m_Rooms.push_back(
                static_cast<uint8>(AiDecisionRow::kMaxEvents - std::min(decisionRow.EventCount, AiDecisionRow::kMaxEvents)));
            m_OrderRooms.push_back(static_cast<uint8>(
                AiDecisionRow::kMaxCommands - std::min(decisionRow.CommandCount, AiDecisionRow::kMaxCommands)));
            m_RoomRows.push_back(row.DecisionRow);
            m_RoomOf.push_back(static_cast<uint32>(m_Rooms.size() - 1));
        }
        else
        {
            m_RoomOf.push_back(static_cast<uint32>(room - m_RoomRows.begin()));
        }
        m_Agents.push_back(row.Agent);
        m_FirstCells.push_back(row.FirstCell);
        m_Uses.push_back(use);
        // A row holds the struct of its use for the task's current argument list (AiRegistry::TaskArgumentsOf).
        const std::vector<uint8>& arguments = m_Rows->Arguments;
        assert(size_t{row.Arguments} + argumentBytes <= arguments.size() &&
               "AiScriptTaskBatch: a row has fewer argument bytes than its task's struct");
        m_Arguments.insert(m_Arguments.end(), arguments.begin() + row.Arguments,
                           arguments.begin() + row.Arguments + argumentBytes);
        switch (kind)
        {
        case AiScriptTaskRowKind::Exit:
            m_Memory.insert(m_Memory.end(), m_Rows->Copies.begin() + row.Copy,
                            m_Rows->Copies.begin() + row.Copy + structCells);
            m_Reasons.push_back(static_cast<uint8>(row.Reason));
            break;
        case AiScriptTaskRowKind::Enter:
            m_Memory.resize(m_Memory.size() + structCells, 0u);
            break;
        case AiScriptTaskRowKind::Tick:
        {
            const std::span<const uint32> memory = ScriptTaskMemoryOf(use);
            m_Memory.insert(m_Memory.end(), memory.begin(), memory.end());
            break;
        }
        }
    }
    if (m_Agents.empty())
        return false;
    const uint32 count = static_cast<uint32>(m_Agents.size());
    m_Results.assign(count, static_cast<uint8>(AiTaskStatus::Running));
    m_Events.resize(m_Rooms.size() * AiDecisionRow::kMaxEvents);
    m_Orders.resize(m_Rooms.size() * AiDecisionRow::kMaxCommands);
    m_Call = {};
    m_Call.Agents = m_Agents.data();
    m_Call.Memory = m_Memory.data();
    m_Call.Arguments = m_Arguments.data();
    m_Call.Reasons = kind == AiScriptTaskRowKind::Exit ? m_Reasons.data() : nullptr;
    m_Call.Results = m_Results.data();
    m_Call.EventRooms = m_Rooms.data();
    m_Call.RoomOf = m_RoomOf.data();
    m_Call.Events = m_Events.data();
    m_Call.EventCapacity = static_cast<uint32>(m_Events.size());
    m_Call.OrderRooms = m_OrderRooms.data();
    m_Call.Orders = m_Orders.data();
    m_Call.OrderCapacity = static_cast<uint32>(m_Orders.size());
    m_Call.Count = count;
    m_Call.MemoryCells = structCells;
    m_Call.ArgumentBytes = argumentBytes;
    return true;
}

void AiScriptTaskBatch::FinishCall(ECS::World& world, uint32 tick, std::span<AiDecisionRow> decisionRows,
                                   AiScriptTaskRowKind kind)
{
    const uint32 eventCount = std::min(m_Call.EventCount, m_Call.EventCapacity);
    for (const AiScriptTaskEvent& posted : std::span(m_Events).first(eventCount))
    {
        if (posted.Row >= m_Call.Count)
            continue;
        AiEvent event;
        event.Type = posted.Type;
        event.Source = m_Agents[posted.Row];
        event.Target = posted.Target;
        event.Tick = tick;
        event.Payload = posted.Payload;
        decisionRows[m_RoomRows[m_RoomOf[posted.Row]]].AddEvent(event);
    }
    const uint32 orderCount = std::min(m_Call.OrderCount, m_Call.OrderCapacity);
    for (const AiScriptTaskOrder& given : std::span(m_Orders).first(orderCount))
        AddOrder(given, decisionRows);
    if (kind == AiScriptTaskRowKind::Exit)
        return;
    for (uint32 row = 0; row < m_Call.Count; ++row)
    {
        const std::span<uint32> use = m_Uses[row];
        const std::span<const uint32> memory = std::span(m_Memory).subspan(size_t{row} * m_Call.MemoryCells,
                                                                           m_Call.MemoryCells);
        std::copy(memory.begin(), memory.end(), ScriptTaskMemoryOf(use).begin());
        const AiTaskStatus status = static_cast<AiTaskStatus>(m_Results[row]);
        if (status == AiTaskStatus::Running)
            continue;
        // An enter only fails: its instance does not tick in this batch, and the next decision reads the failure.
        if (kind == AiScriptTaskRowKind::Enter)
        {
            if (status != AiTaskStatus::Failed)
                continue;
            m_FailedEnters.emplace_back(m_Agents[row], m_FirstCells[row]);
        }
        ScriptTaskResultOf(use) = static_cast<uint32>(status == AiTaskStatus::Succeeded ? AiScriptTaskResult::Succeeded
                                                                                        : AiScriptTaskResult::Failed);
        world.GetComponentForWrite<Components::AiAgent>(m_Agents[row])->Wake();
    }
}

void AiScriptTaskBatch::AddOrder(const AiScriptTaskOrder& given, std::span<AiDecisionRow> decisionRows)
{
    if (given.Row >= m_Call.Count)
        return;
    const ECS::EntityHandle agent = m_Agents[given.Row];
    AiDecisionRow& row = decisionRows[m_RoomRows[m_RoomOf[given.Row]]];
    if (row.Agent != agent)
        return;
    AiCommand command;
    command.Type = given.Command;
    if (given.Command < m_Registry.GetCommandCount())
    {
        // A native command takes AiOrderData.
        const AiScriptCommand* script = m_Registry.FindScriptCommand(given.Command);
        const AiCommandDataKind kind = script != nullptr ? script->DataKind : AiCommandDataKind::OrderData;
        const uint32 size = script != nullptr ? script->DataSize : sizeof(AiOrderData);
        if (given.Size != size)
            return;
        if (kind == AiCommandDataKind::OrderData)
        {
            AiOrderData data;
            std::memcpy(&data, given.Data.data(), sizeof(data));
            command.Target = data.Target;
            command.Argument = data.Argument;
        }
        else if (kind == AiCommandDataKind::Struct)
        {
            if (row.CommandCount >= AiDecisionRow::kMaxCommands)
                return;
            command.Argument = m_CommandData->Add(agent, given.Command, std::span(given.Data).first(size));
            // AddCommand below takes the slot CommandCount: the room and the id are checked above.
            row.StructDataSlots |= 1u << row.CommandCount;
        }
    }
    row.AddCommand(command, m_Registry.GetCommandCount());
}

} // namespace GameEngine::AIECS
