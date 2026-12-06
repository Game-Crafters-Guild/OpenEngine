#pragma once

#include "AI/StateTree/StateTreeProgram.h"
#include "AIECS/AiArgument.h"
#include "AssetCore/GUID.h"
#include "Types/Types.h"

#include <algorithm>
#include <string>
#include <vector>

namespace GameEngine::AIECS
{

/// A state-tree program with resolved ids: task kind k runs Tasks[k], condition c tests Conditions[c], event e is
/// Events[e], and input column c reads Inputs[c]. A condition of Program is one registered condition with one set of
/// argument values.
struct AiStateTreeProgram
{
    /// The values [First, First + Count) of Arguments.
    struct ArgumentRange
    {
        uint32 First = 0;
        uint32 Count = 0;
    };

    AI::StateTreeProgram Program;
    std::vector<uint16> Tasks;
    std::vector<uint16> Conditions;
    std::vector<uint16> Events;
    std::vector<uint16> Inputs;
    /// The argument values of the tasks and the conditions, resolved from the file and the defaults when the program
    /// compiles: task t of Program (an index in Program.GetTasks) reads TaskArguments[t], and condition c reads
    /// ConditionArguments[c].
    std::vector<AiArgumentValue> Arguments;
    std::vector<ArgumentRange> TaskArguments;
    std::vector<ArgumentRange> ConditionArguments;
    /// The registry's argument stamp of task kind k and of condition c when the program compiled. A program whose
    /// stamps are not those of the registry was compiled for other arguments, and does not run.
    std::vector<uint64> TaskStamps;
    std::vector<uint64> ConditionStamps;
    /// The ids of the program's entity parameters, in the file's order. An Entity argument value is an index in it,
    /// and an agent's AiEntityParameters holds them first, in this order, when the program runs on it.
    std::vector<uint32> ParameterIds;
    /// ParameterUses[p] is the first item that reads parameter p, as a refusal names it ("Patrol (state 2) gives the
    /// task 'Approach' (task 1)"), with the parameter: "the parameter 'Gate' (id 1)". The bind refusal reads it.
    std::vector<std::string> ParameterUses;
    /// The first cell of each pair of agent cells that hold an entity (AIECS::WriteEntityCells), from the file's
    /// "entityCells". A scene save writes each pair as a reference to the entity.
    std::vector<uint16> EntityCells;
    /// StateNames[s] is the title of state s of Program (StateTitle): its name in the file, or "State <id>". The
    /// debug tools read it; the decisions do not.
    std::vector<std::string> StateNames;
    /// The program files whose states the program holds: its own file first, then each file that a state runs (a
    /// state's "program"), in the order of the link. A GUID is null for a file with no asset.
    std::vector<GUID> Files;
    /// FileNames[f] is the name of file f in a log line, for example "Flee.scribe"; empty for a file with no asset.
    std::vector<std::string> FileNames;
    /// StateFiles[s] is the index in Files of the file of state s of Program, and StateFileIds[s] the id of the state
    /// in that file. A state of a program that a state runs has another id in Program. The tools read them; the
    /// decisions do not.
    std::vector<uint16> StateFiles;
    std::vector<uint32> StateFileIds;
    /// The GUID of the program asset, or a fixed GUID a game gives a program it builds in code. A scene save names
    /// the agent's program by it, and a load finds the program with it or loads the asset. Null when the program
    /// has neither.
    GUID StableId;

    /// The cell after the last entity cell: an agent's cells hold the entity cells in front of the program's task
    /// memory and cooldowns.
    size_t GetEntityCellEnd() const
    {
        // Each entity takes its first cell and the cell after it.
        size_t end = 0;
        for (const uint16 cell : EntityCells)
            end = std::max<size_t>(end, cell + size_t{2});
        return end;
    }
};

} // namespace GameEngine::AIECS
