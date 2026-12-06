#include "StateTree/Link/AiStateTreeLinker.h"

#include "AI/StateTree/StateTreeDefinition.h"
#include "AI/StateTree/StateTreeProgram.h"
#include "AIECS/AiArgument.h"
#include "AIECS/AiProgram.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "Assets/AiJsonFields.h"
#include "Types/Fnv1a.h"
#include "Types/StringHash.h"
#include "Types/Types.h"

#include <algorithm>
#include <functional>
#include <string>
#include <utility>

namespace GameEngine::AIECS
{

namespace
{

using NameIndex = FastHashMap<std::string, uint16, StringHash, std::equal_to<>>;
using Definition = AI::StateTreeDefinition;

// The id of state `fileId` of the file `file` that the run state `runStateId` of the linked program runs.
uint32 RunFileStateId(uint32 runStateId, const GUID& file, uint32 fileId)
{
    uint64 hash = Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, runStateId);
    hash = Hashing::Fnv1a64Value(hash, file.GetData());
    hash = Hashing::Fnv1a64Value(hash, fileId);
    const uint32 id = static_cast<uint32>(hash ^ (hash >> 32));
    // kNoParent is not an id; the check of equal ids refuses the rare id that this gives twice.
    return id == Definition::kNoParent ? id - 1 : id;
}

// One file in the link: the run state above its root, and the outer parameter of each of its parameters.
struct FileUse
{
    // The id in the linked program of state `fileId` of the file.
    uint32 LinkedId(uint32 fileId) const
    {
        return RunState.empty() ? fileId : RunFileStateId(RunStateId, File->Id, fileId);
    }

    const AiStateTreeLinker::File* File = nullptr;
    // The id of the run state in the linked program; kNoParent for the outer file.
    uint32 RunStateId = Definition::kNoParent;
    // The level of the run state in the linked path, the root at level 1; 0 for the outer file.
    uint32 RunStateLevel = 0;
    // The file in a refusal: "<outer file>" for the outer file, else "<outer file>: <file>".
    std::string Where;
    // "<Where of its file>: <run state>", the run state in a refusal; empty for the outer file.
    std::string RunState;
    // The outer parameter id of each parameter id of the file; empty for the outer file, whose ids are its own.
    FastHashMap<uint32, uint32> Parameters;
};

// The file in a refusal: the outer file's name, then the name of `file` when it is another file.
std::string WhereIs(const AiStateTreeLinker::File& outer, const AiStateTreeLinker::File& file)
{
    return &file == &outer ? outer.Name : outer.Name + ": " + file.Name;
}

// The linked source as the link builds it, with an index of each name list and of the state ids.
struct LinkState
{
    AiStateTreeLinker::Linked& Out;
    std::string& Error;
    NameIndex Tasks;
    NameIndex Conditions;
    NameIndex Events;
    NameIndex Inputs;
    // The index in the linked source of each linked state id.
    FastHashMap<uint32, uint32> Ids;
};

// The index of `name` in `names`, added when it is new.
uint16 InternName(std::vector<std::string>& names, NameIndex& index, const std::string& name)
{
    const auto [found, added] = index.try_emplace(name, static_cast<uint16>(names.size()));
    if (added)
        names.push_back(name);
    return found->second;
}

// The index in the linked source's events of event `event` of `source`: a signal by its id, else a name.
uint16 InternEvent(const AiStateTreeSource& source, size_t event, LinkState& state)
{
    AiStateTreeSource& out = state.Out.Source;
    const GUID signal = EventSignal(source, event);
    if (signal.IsNull())
        return InternName(out.EventNames, state.Events, source.EventNames[event]);
    if (const auto found = std::find(out.EventSignals.begin(), out.EventSignals.end(), signal);
        found != out.EventSignals.end())
        return static_cast<uint16>(found - out.EventSignals.begin());
    out.EventNames.emplace_back();
    out.EventSignals.resize(out.EventNames.size());
    out.EventSignals.back() = signal;
    return static_cast<uint16>(out.EventNames.size() - 1);
}

// The index in the linked lists of each name of `source`, by the file's index. False, with the refusal, when a list
// of the linked source holds more names than an index can name.
bool MapNames(const AiStateTreeSource& source, const std::string& outerName, LinkState& state,
              std::vector<uint16>& tasks, std::vector<uint16>& conditions, std::vector<uint16>& events,
              std::vector<uint16>& inputs)
{
    AiStateTreeSource& out = state.Out.Source;
    for (const std::string& name : source.TaskNames)
        tasks.push_back(InternName(out.TaskNames, state.Tasks, name));
    for (const std::string& name : source.ConditionNames)
        conditions.push_back(InternName(out.ConditionNames, state.Conditions, name));
    for (size_t event = 0; event < source.EventNames.size(); ++event)
        events.push_back(InternEvent(source, event, state));
    for (const std::string& name : source.InputNames)
        inputs.push_back(InternName(out.InputNames, state.Inputs, name));
    for (const size_t count : {out.TaskNames.size(), out.ConditionNames.size(), out.EventNames.size(),
                               out.InputNames.size()})
    {
        if (count < AI::kStateTreeNone)
            continue;
        state.Error = outerName + ": the program and the programs that its states run have more than " +
                      std::to_string(AI::kStateTreeNone - 1) +
                      " names of one kind (tasks, conditions, events or inputs). Run fewer programs from one program.";
        return false;
    }
    return true;
}

// An index of a file's name list as the index of the linked list; kStateTreeNone stays.
uint16 Remap(const std::vector<uint16>& map, uint16 index)
{
    return index < map.size() ? map[index] : index;
}

// Changes each entity parameter of `arguments` to the outer parameter that the run state gives. False, with the
// refusal, for a parameter that the run state does not give. `item` names the item ("the task 'Flee'").
bool MapParameters(AiStateTreeSource::Arguments& arguments, const FileUse& use, const std::string& item,
                   const std::string& stateName, std::string& outError)
{
    for (auto& [name, value] : arguments)
    {
        AiEntityArgument* entity = std::get_if<AiEntityArgument>(&value);
        if (entity == nullptr)
            continue;
        if (const auto found = use.Parameters.find(entity->Parameter); found != use.Parameters.end())
        {
            entity->Parameter = found->second;
            continue;
        }
        const std::vector<AiStateTreeSource::Parameter>& parameters = use.File->Source->Parameters;
        const auto parameter = std::find_if(parameters.begin(), parameters.end(),
                                            [entity](const auto& entry) { return entry.Id == entity->Parameter; });
        const std::string label = parameter != parameters.end() ? "'" + parameter->Name + "' " : std::string();
        outError = use.RunState + " runs " + use.File->Name + " and gives no entity for its parameter " + label +
                   "(id " + std::to_string(entity->Parameter) + "), which " + item + " of " + stateName + " of " +
                   use.File->Name + " reads. Add { \"id\": " + std::to_string(entity->Parameter) +
                   ", \"parameter\": <an id of this file's 'parameters'> } to the state's 'program'.";
        return false;
    }
    return true;
}

// The name of item `index` of `names` in a refusal: "the task 'Flee'".
std::string ItemWords(const char* noun, const std::vector<std::string>& names, uint16 index)
{
    return std::string(noun) + " '" + (index < names.size() ? names[index] : std::string()) + "'";
}

// Copies the text of state `index` of the use's file into `out`, with each entity parameter of its items changed to
// the outer parameter.
bool CopyText(const FileUse& use, size_t index, AiStateTreeSource::StateText& out, std::string& outError)
{
    const AiStateTreeSource& source = *use.File->Source;
    const Definition::State& state = source.Definition.States[index];
    out = index < source.States.size() ? source.States[index] : AiStateTreeSource::StateText{};
    out.Program = {};
    out.ProgramParameters.clear();
    if (use.RunState.empty())
        return true;
    const std::string stateName = StateRefusalName(source, index);
    if (!MapParameters(out.EnterIfArguments, use,
                       ItemWords("the condition", source.ConditionNames, state.EnterCondition), stateName, outError))
        return false;
    for (size_t item = 0; item < out.TaskArguments.size() && item < state.Tasks.size(); ++item)
    {
        if (!MapParameters(out.TaskArguments[item], use, ItemWords("the task", source.TaskNames, state.Tasks[item]),
                           stateName, outError))
            return false;
    }
    for (size_t item = 0; item < out.TransitionArguments.size() && item < state.Transitions.size(); ++item)
    {
        if (!MapParameters(out.TransitionArguments[item], use,
                           ItemWords("the condition", source.ConditionNames, state.Transitions[item].Condition),
                           stateName, outError))
            return false;
    }
    for (size_t item = 0; item < out.ModifierArguments.size() && item < state.Modifiers.size(); ++item)
    {
        if (!MapParameters(out.ModifierArguments[item], use,
                           ItemWords("the condition", source.ConditionNames, state.Modifiers[item].Condition),
                           stateName, outError))
            return false;
    }
    return true;
}

// The level of each state of `source` in its file, the root at level 1, by index.
std::vector<uint32> FileLevels(const AiStateTreeSource& source)
{
    const std::vector<Definition::State>& states = source.Definition.States;
    FastHashMap<uint32, uint32> levelOfId;
    std::vector<uint32> levels(states.size(), 1);
    // The file lists each state after its parent.
    for (size_t index = 0; index < states.size(); ++index)
    {
        if (const auto parent = levelOfId.find(states[index].ParentId); parent != levelOfId.end())
            levels[index] = parent->second + 1;
        levelOfId.emplace(states[index].Id, levels[index]);
    }
    return levels;
}

// Adds the entity cells of `source` to the linked cells. False, with the refusal, when two entities share a cell.
bool AddEntityCells(const AiStateTreeSource& source, const FileUse& use, const std::string& outerName,
                    std::vector<uint16>& cells, std::string& outError)
{
    for (const uint16 cell : source.EntityCells)
    {
        if (std::find(cells.begin(), cells.end(), cell) == cells.end())
            cells.push_back(cell);
    }
    const std::string conflict = FindEntityCellConflict(cells, AiProgram::kNoCell, 0);
    if (conflict.empty())
        return true;
    outError = outerName + ": the 'entityCells' of " + use.File->Name +
               " and of the programs that run it share a cell. " + conflict;
    return false;
}

} // namespace

AiStateTreeLinker::AiStateTreeLinker(std::span<const File> files, FunctionRef<GUID(const GUID&)> resolve)
    : m_Files(files), m_Resolve(resolve)
{
}

bool AiStateTreeLinker::RunsPrograms(const AiStateTreeSource& source)
{
    return std::any_of(source.States.begin(), source.States.end(),
                       [](const AiStateTreeSource::StateText& text) { return !text.Program.IsNull(); });
}

const AiStateTreeLinker::File* AiStateTreeLinker::FindFile(const GUID& id) const
{
    const auto found = std::find_if(m_Files.begin(), m_Files.end(), [&id](const File& file) { return file.Id == id; });
    return found != m_Files.end() ? &*found : nullptr;
}

GUID AiStateTreeLinker::ProgramOf(const AiStateTreeSource& source, size_t index) const
{
    if (index >= source.States.size() || source.States[index].Program.IsNull())
        return {};
    return m_Resolve(source.States[index].Program);
}

void AiStateTreeLinker::FindFiles(const File& outer, std::vector<const File*>& outFound,
                                  std::vector<MissingFile>& outMissing) const
{
    outFound.clear();
    outMissing.clear();
    FlatSet<GUID> seen;
    seen.Insert(outer.Id);
    std::vector<const File*> queue{&outer};
    for (size_t next = 0; next < queue.size(); ++next)
    {
        const File& file = *queue[next];
        const AiStateTreeSource& source = *file.Source;
        for (size_t index = 0; index < source.States.size(); ++index)
        {
            const GUID program = ProgramOf(source, index);
            if (program.IsNull() || !seen.Insert(program))
                continue;
            if (const File* found = FindFile(program))
            {
                outFound.push_back(found);
                queue.push_back(found);
                continue;
            }
            outMissing.push_back({program, WhereIs(outer, file) + ": " + StateRefusalName(source, index)});
        }
    }
}

std::string AiStateTreeLinker::FindCycle(const File& file, std::vector<const File*>& chain,
                                         std::vector<size_t>& states, FlatSet<GUID>& finished) const
{
    chain.push_back(&file);
    const AiStateTreeSource& source = *file.Source;
    for (size_t index = 0; index < source.States.size(); ++index)
    {
        const GUID program = ProgramOf(source, index);
        if (program.IsNull() || finished.Contains(program))
            continue;
        const auto again = std::find_if(chain.begin(), chain.end(),
                                        [&program](const File* earlier) { return earlier->Id == program; });
        const File* next = again != chain.end() ? *again : FindFile(program);
        if (next == nullptr)
            continue;
        states.push_back(index);
        if (again != chain.end())
        {
            // Each step of the chain: "<state> of <file> runs <file>"; the first step is in the outer file.
            std::string steps;
            for (size_t step = 0; step < states.size(); ++step)
            {
                const File& from = *chain[step];
                const std::string runs = StateRefusalName(*from.Source, states[step]) +
                                         (step == 0 ? std::string() : " of " + from.Name) + " runs " +
                                         (step + 1 < chain.size() ? chain[step + 1]->Name : next->Name);
                steps += step == 0 ? runs : (step + 1 == states.size() ? ", and " : ", ") + runs;
            }
            const std::string repeat = chain.size() == 1 ? ", its own file" : " again";
            return chain.front()->Name + ": " + steps + repeat +
                   ". A program cannot run itself. Remove one of the 'program' fields of the chain, or move the "
                   "states that both need into a third program.";
        }
        if (std::string refusal = FindCycle(*next, chain, states, finished); !refusal.empty())
            return refusal;
        states.pop_back();
    }
    chain.pop_back();
    finished.Insert(file.Id);
    return {};
}

uint32 AiStateTreeLinker::CountLevels(const File& file, FlatMap<GUID, uint32>& levels) const
{
    if (const uint32* counted = levels.Find(file.Id))
        return *counted;
    const AiStateTreeSource& source = *file.Source;
    const std::vector<uint32> fileLevels = FileLevels(source);
    uint32 deepest = 0;
    for (size_t index = 0; index < fileLevels.size(); ++index)
    {
        const GUID program = ProgramOf(source, index);
        const File* run = program.IsNull() ? nullptr : FindFile(program);
        deepest = std::max(deepest, fileLevels[index] + (run != nullptr ? CountLevels(*run, levels) : 0));
    }
    levels.InsertOrAssign(file.Id, deepest);
    return deepest;
}

bool AiStateTreeLinker::Link(const File& outer, Linked& out, std::string& outError) const
{
    out = {};
    {
        std::vector<const File*> chain;
        std::vector<size_t> states;
        FlatSet<GUID> finished;
        if (std::string refusal = FindCycle(outer, chain, states, finished); !refusal.empty())
        {
            outError = std::move(refusal);
            return false;
        }
    }
    out.Source.Parameters = outer.Source->Parameters;
    LinkState state{out, outError, {}, {}, {}, {}, {}};
    FlatMap<GUID, uint32> runLevels;
    std::vector<FileUse> uses(1);
    uses[0].File = &outer;
    uses[0].Where = outer.Name;
    // Each use adds its states; a run state adds a use of the file that it runs, which links after it.
    for (size_t next = 0; next < uses.size(); ++next)
    {
        const FileUse use = std::move(uses[next]);
        const AiStateTreeSource& source = *use.File->Source;
        out.Files.push_back(use.File->Id);
        out.FileNames.push_back(use.File->Name);
        std::vector<uint16> tasks, conditions, events, inputs;
        if (!MapNames(source, outer.Name, state, tasks, conditions, events, inputs) ||
            !AddEntityCells(source, use, outer.Name, out.Source.EntityCells, outError))
            return false;
        const std::vector<uint32> levels = FileLevels(source);
        for (size_t index = 0; index < source.Definition.States.size(); ++index)
        {
            Definition::State linked = source.Definition.States[index];
            const uint32 fileId = linked.Id;
            linked.Id = use.LinkedId(fileId);
            linked.ParentId = index == 0 ? use.RunStateId : use.LinkedId(linked.ParentId);
            linked.EnterCondition = Remap(conditions, linked.EnterCondition);
            for (uint16& task : linked.Tasks)
                task = Remap(tasks, task);
            for (Definition::Transition& transition : linked.Transitions)
            {
                transition.TargetId = use.LinkedId(transition.TargetId);
                transition.Condition = Remap(conditions, transition.Condition);
                transition.Event = Remap(events, transition.Event);
            }
            for (AI::StateTreeModifier& modifier : linked.Modifiers)
                modifier.Condition = Remap(conditions, modifier.Condition);
            for (AI::OptionSet::Consideration& consideration : linked.Utility.Considerations)
                consideration.Column = Remap(inputs, consideration.Column);
            const auto [found, added] =
                state.Ids.try_emplace(linked.Id, static_cast<uint32>(out.Source.Definition.States.size()));
            if (!added)
            {
                const uint32 other = found->second;
                const std::string& otherName = out.Source.States[other].Name;
                const std::string otherId = std::to_string(out.StateFileIds[other]);
                outError = outer.Name + ": " + StateRefusalName(source, index) + " of " + use.File->Name + " and " +
                           (otherName.empty() ? "State " + otherId : otherName + " (state " + otherId + ")") + " of " +
                           out.FileNames[out.StateFiles[other]] +
                           " get the same id in the program. Change the id of one of the two states in its file.";
                return false;
            }
            AiStateTreeSource::StateText text;
            if (!CopyText(use, index, text, outError))
                return false;
            const GUID program = ProgramOf(source, index);
            if (!program.IsNull())
            {
                const File& run = *FindFile(program);
                const uint32 level = use.RunStateLevel + levels[index];
                const uint32 depth = CountLevels(run, runLevels);
                const std::string runState = StateRefusalName(source, index);
                if (level + depth > AI::StateTreeProgram::kMaxDepth)
                {
                    outError = use.Where + ": " + runState + " is at level " + std::to_string(level) + " and runs " +
                               run.Name + ", which is " + std::to_string(depth) + " levels deep. A path is at most " +
                               std::to_string(AI::StateTreeProgram::kMaxDepth) + " states deep. Move " + runState +
                               " up, or make " + run.Name + " less deep.";
                    return false;
                }
                FileUse& nested = uses.emplace_back();
                nested.File = &run;
                nested.RunStateId = linked.Id;
                nested.RunStateLevel = level;
                nested.Where = WhereIs(outer, run);
                nested.RunState = use.Where + ": " + runState;
                for (const AiStateTreeSource::ProgramParameter& given : source.States[index].ProgramParameters)
                {
                    const std::vector<AiStateTreeSource::Parameter>& runParameters = run.Source->Parameters;
                    if (std::none_of(runParameters.begin(), runParameters.end(),
                                     [&given](const auto& parameter) { return parameter.Id == given.Id; }))
                    {
                        outError = nested.RunState + " gives an entity to the parameter " + std::to_string(given.Id) +
                                   " of " + run.Name + ", which " + run.Name +
                                   " does not have. Use the id of a parameter in the 'parameters' of " + run.Name +
                                   ", or remove the entry.";
                        return false;
                    }
                    if (use.RunState.empty())
                    {
                        nested.Parameters.emplace(given.Id, given.Parameter);
                        continue;
                    }
                    if (const auto outerId = use.Parameters.find(given.Parameter); outerId != use.Parameters.end())
                    {
                        nested.Parameters.emplace(given.Id, outerId->second);
                        continue;
                    }
                    outError = use.RunState + " runs " + use.File->Name + " and gives no entity for its parameter " +
                               std::to_string(given.Parameter) + ", which " + runState + " gives to " + run.Name +
                               ". Add { \"id\": " + std::to_string(given.Parameter) +
                               ", \"parameter\": <an id of this file's 'parameters'> } to the state's 'program'.";
                    return false;
                }
            }
            out.Source.Definition.States.push_back(std::move(linked));
            out.Source.States.push_back(std::move(text));
            out.StateFiles.push_back(static_cast<uint16>(out.Files.size() - 1));
            out.StateFileIds.push_back(fileId);
        }
    }
    return true;
}

} // namespace GameEngine::AIECS
