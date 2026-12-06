#pragma once

#include "AIECS/AiCommand.h"
#include "AIECS/AiEvent.h"
#include "ECS/ECS.h"
#include "Types/Types.h"

#include <algorithm>
#include <array>
#include <span>

namespace GameEngine::AIECS
{

/// The orders one agent issued in one decision. AiDecideSystem gives each due agent its own row,
/// so the job threads never share one; AiApplySystem reads the rows in entity order.
struct AiDecisionRow
{
    static constexpr uint32 kMaxCommands = 4;
    static constexpr uint32 kMaxRefusedTypes = 4;
    static constexpr uint32 kMaxEvents = 4;

    ECS::EntityHandle Agent;
    uint32 CommandCount = 0;
    std::array<AiCommand, kMaxCommands> Commands{};
    // Bit i is set when a task of script code gave Commands[i] with its data in AiCommandData. Only such an order reads
    // that list: the number of a C++ order can equal the place of another order's data.
    uint32 StructDataSlots = 0;
    // The first 4 distinct command types that IssueCommand refused in this decision.
    // AiApplySystem logs each type once.
    uint32 RefusedTypeCount = 0;
    std::array<uint16, kMaxRefusedTypes> RefusedTypes{};
    // The events the agent posted; AiApplySystem posts them in entity order.
    uint32 EventCount = 0;
    std::array<AiEvent, kMaxEvents> Events{};

    /// Adds an order of a task of this decision; `commandCount` is the number of commands in the registry.
    /// @return false when the decision holds kMaxCommands orders, or the type is not below `commandCount`: the order is
    ///         dropped, and AiApplySystem logs such a type once.
    bool AddCommand(const AiCommand& command, size_t commandCount)
    {
        if (command.Type >= commandCount)
        {
            const auto refused = std::span(RefusedTypes).first(RefusedTypeCount);
            if (std::find(refused.begin(), refused.end(), command.Type) == refused.end() &&
                RefusedTypeCount < kMaxRefusedTypes)
                RefusedTypes[RefusedTypeCount++] = command.Type;
            return false;
        }
        if (CommandCount >= kMaxCommands)
            return false;
        Commands[CommandCount++] = command;
        return true;
    }

    /// True when a task of script code gave the order at `index` with its data in AiCommandData (StructDataSlots).
    bool HasStructData(uint32 index) const
    {
        return (StructDataSlots & (1u << index)) != 0;
    }

    /// Adds an event of a task of this decision.
    /// @return false when the decision holds kMaxEvents events, or the type is a signal's number; the event is dropped.
    bool AddEvent(const AiEvent& event)
    {
        if (EventCount >= kMaxEvents || IsSignalType(event.Type))
            return false;
        Events[EventCount++] = event;
        return true;
    }
};

} // namespace GameEngine::AIECS
