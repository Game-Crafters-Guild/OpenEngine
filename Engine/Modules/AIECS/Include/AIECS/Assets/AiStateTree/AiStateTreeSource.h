#pragma once

#include "AI/ResponseCurve.h"
#include "AI/StateTree/StateTreeDefinition.h"
#include "AIECS/AiArgument.h"
#include "AssetCore/GUID.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <string>
#include <vector>

namespace GameEngine::AIECS
{

/// A state-tree program file (.scribe) as the author wrote it. Name list X[k] is the name of index k in the
/// definition (task kind, condition, event, input column); each list holds each name once, in first-use order.
struct AiStateTreeSource
{
    /// The curve of one consideration as the file writes it.
    struct Curve
    {
        AI::CurvePreset Preset = AI::CurvePreset::Linear;
        float32 Shape = 1.0f;
        float32 Midpoint = 0.5f;
    };

    /// The argument values that the file gives one task or condition, by argument name. A value keeps the form the
    /// file writes: a whole number, another number, three numbers, an asset's GUID or an entity parameter's id. The
    /// registry checks it against the registered argument when the program compiles.
    using Arguments = FlatMap<std::string, AiArgumentValue>;

    /// An entity parameter of the program: an Entity argument names it, and each agent that runs the program gives
    /// it a scene entity (Components::AiEntityParameters).
    struct Parameter
    {
        /// Stable: an agent's scene save names the parameter by it, so a rename keeps the agent's entity.
        uint32 Id = 0;
        /// The words the editor shows, for example "Gate". Not empty, and one name per program.
        std::string Name;
    };

    /// An entity parameter of the program that a state runs, and the parameter of this file that gives its entity.
    struct ProgramParameter
    {
        /// The id of the parameter in the file of the program that the state runs.
        uint32 Id = 0;
        /// The id of the parameter in this file.
        uint32 Parameter = 0;
    };

    /// The text of one state that the definition does not keep.
    struct StateText
    {
        /// Empty when the file gives the state no name.
        std::string Name;
        /// The GUID of the program file (.scribe) that the state runs below it: its one child. Null when the state
        /// runs no program.
        GUID Program;
        /// The entities that the state gives the entity parameters of Program, in the file's order.
        std::vector<ProgramParameter> ProgramParameters;
        /// For a Utility state: curve i is the curve of Definition.States[s].Utility.Considerations[i].
        std::vector<Curve> Curves;
        /// The arguments of task t of the state, of its enter condition, of transition t and of modifier t. A list
        /// may be shorter than the state's list of items: an item past its end gives no argument.
        std::vector<Arguments> TaskArguments;
        Arguments EnterIfArguments;
        std::vector<Arguments> TransitionArguments;
        std::vector<Arguments> ModifierArguments;
    };

    /// The states in the file's order: depth first, each state before its children.
    AI::StateTreeDefinition Definition;
    /// States[s] is the text of Definition.States[s].
    std::vector<StateText> States;
    /// The program's entity parameters, in the file's order; at most Components::AiEntityParameters::kCapacity.
    std::vector<Parameter> Parameters;
    /// The first cell of each pair of agent cells that hold an entity, in the file's order
    /// (AiStateTreeProgram::EntityCells).
    std::vector<uint16> EntityCells;
    std::vector<std::string> TaskNames;
    std::vector<std::string> ConditionNames;
    std::vector<std::string> EventNames;
    /// EventSignals[e] is the id of the signal (AIECS/AiSignal.h) that event e waits for, and EventNames[e] is
    /// then empty. A null id, or an index past the end of the list, is the event EventNames[e]. Each id once, in
    /// first-use order (EventSignal in AiStateTreeData.h reads it).
    std::vector<GUID> EventSignals;
    std::vector<std::string> InputNames;
};

} // namespace GameEngine::AIECS
