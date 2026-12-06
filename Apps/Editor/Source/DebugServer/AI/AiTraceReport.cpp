#include "DebugServer/AI/AiDebugHandlers.h"

#include "AIECS/AiRegistry.h"
#include "AIECS/AiStateTreeProgram.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiPathTrace.h"
#include "AIECS/Components/AiTrace.h"
#include "DebugServer/DebugServerReply.h"

#include <algorithm>
#include <string_view>

namespace GameEngine::Editor
{

namespace
{

using json = nlohmann::json;

std::string_view OutcomeName(AIECS::AiTraceOutcome outcome)
{
    switch (outcome)
    {
        case AIECS::AiTraceOutcome::None:
            return "none";
        case AIECS::AiTraceOutcome::Running:
            return "running";
        case AIECS::AiTraceOutcome::Succeeded:
            return "succeeded";
        case AIECS::AiTraceOutcome::Failed:
            return "failed";
    }
    return "none";
}

std::string_view ResultName(AI::StateTreeTaskStatus result)
{
    switch (result)
    {
        case AI::StateTreeTaskStatus::Running:
            return "running";
        case AI::StateTreeTaskStatus::Succeeded:
            return "succeeded";
        case AI::StateTreeTaskStatus::Failed:
            return "failed";
    }
    return "running";
}

json OptionIndex(uint16 option)
{
    return option == AIECS::AiTraceRecord::kNoOption ? json(nullptr) : json(option);
}

json RecordJson(const AIECS::AiTraceRecord& record)
{
    json commands = json::array();
    const uint32 kept = std::min<uint32>(record.CommandCount, AIECS::AiTraceRecord::kMaxCommands);
    for (uint32 index = 0; index < kept; ++index)
    {
        commands.push_back({{"type", record.CommandTypes[index]},
                            {"targetEntityId", EntityJson(record.CommandTargets[index])},
                            {"argument", record.CommandArguments[index]}});
    }
    return {{"tick", record.Tick},
            {"enteredTick", record.EnteredTick},
            {"program", record.Program},
            {"previous", OptionIndex(record.Previous)},
            {"chosen", OptionIndex(record.Chosen)},
            {"score", record.Score},
            {"outcome", OutcomeName(record.Outcome)},
            {"commandCount", record.CommandCount},
            {"commands", std::move(commands)}};
}

std::string_view CauseName(AI::StateTreeMoveCause cause)
{
    switch (cause)
    {
        case AI::StateTreeMoveCause::None:
            return "none";
        case AI::StateTreeMoveCause::Start:
            return "start";
        case AI::StateTreeMoveCause::Transition:
            return "transition";
        case AI::StateTreeMoveCause::AbortIf:
            return "abortIf";
        case AI::StateTreeMoveCause::Utility:
            return "utility";
        case AI::StateTreeMoveCause::Choice:
            return "choice";
        case AI::StateTreeMoveCause::Completed:
            return "completed";
    }
    return "none";
}

// A state of the record as {index, name, file}; null for no state. The name is null when the registry has no name for
// it, and the file (the GUID of the program file of the state) when the program has no asset for it.
json StateJson(const AIECS::AiStateTreeProgram* program, uint16 state)
{
    if (state == AI::kStateTreeNone)
        return nullptr;
    const bool named = program != nullptr && state < program->StateNames.size() && !program->StateNames[state].empty();
    const bool filed = program != nullptr && state < program->StateFiles.size() &&
                       program->StateFiles[state] < program->Files.size() &&
                       !program->Files[program->StateFiles[state]].IsNull();
    return {{"index", state},
            {"name", named ? json(program->StateNames[state]) : json(nullptr)},
            {"file", filed ? json(program->Files[program->StateFiles[state]].ToString()) : json(nullptr)}};
}

json MoveJson(const AIECS::AiStateTreeProgram* program, const AI::StateTreeMove& move)
{
    const bool fired = move.Transition != AI::kStateTreeNone;
    const bool known = fired && program != nullptr && move.Transition < program->Program.GetTransitions().size();
    return {{"cause", CauseName(move.Cause)},
            {"from", StateJson(program, move.Source)},
            {"to", StateJson(program, move.Target)},
            {"transition", fired ? json(move.Transition) : json(nullptr)},
            {"trigger", known ? json(AIECS::TriggerKeyword(program->Program.GetTransitions()[move.Transition].Trigger))
                              : json(nullptr)},
            {"completedWith",
             move.Result == AI::StateTreeTaskStatus::Running ? json(nullptr) : json(ResultName(move.Result))}};
}

json PathRecordJson(const AIECS::AiPathTraceRecord& record, const AIECS::AiRegistry& registry)
{
    const AIECS::AiStateTreeProgram* program = registry.FindStateTree(record.Program);
    json states = json::array();
    for (uint8 depth = 0; depth < record.Depth; ++depth)
        states.push_back(StateJson(program, record.States[depth]));
    return {{"tick", record.Tick},
            {"program", record.Program},
            {"result", ResultName(record.Result)},
            {"states", std::move(states)},
            {"move", MoveJson(program, record.Move)}};
}

// The record number of the oldest record shown: a ring of `capacity` records that recorded `count` shows its
// newest `maxRecords`, oldest first.
uint32 FirstShownRecord(uint32 count, uint32 capacity, uint32 maxRecords)
{
    return count - std::min({count, capacity, maxRecords});
}

} // namespace

json BuildAiTraceReport(const Components::AiTrace& trace, std::uint32_t maxRecords)
{
    json records = json::array();
    for (uint32 record = FirstShownRecord(trace.Count, Components::AiTrace::kCapacity, maxRecords);
         record < trace.Count; ++record)
        records.push_back(RecordJson(trace.Records[record % Components::AiTrace::kCapacity]));
    return {{"recorded", trace.Count}, {"records", std::move(records)}};
}

json BuildAiPathTraceReport(const Components::AiPathTrace& trace, const AIECS::AiRegistry& registry,
                            std::uint32_t maxRecords)
{
    json records = json::array();
    for (uint32 record = FirstShownRecord(trace.Count, Components::AiPathTrace::kCapacity, maxRecords);
         record < trace.Count; ++record)
        records.push_back(PathRecordJson(trace.Records[record % Components::AiPathTrace::kCapacity], registry));
    return {{"pathRecorded", trace.Count}, {"pathRecords", std::move(records)}};
}

std::optional<std::uint32_t> ReadAiTraceTicks(const json& params)
{
    if (!params.contains("ticks"))
        return Components::AiTrace::kCapacity;
    const json& ticks = params["ticks"];
    if (!ticks.is_number_unsigned())
        return std::nullopt;
    const uint64 value = ticks.get<uint64>();
    if (value == 0 || value > Components::AiTrace::kCapacity)
        return std::nullopt;
    return static_cast<std::uint32_t>(value);
}

} // namespace GameEngine::Editor
