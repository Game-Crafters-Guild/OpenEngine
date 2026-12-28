#include "AIECS/AiRegistry.h"

#include "AiArgumentResolver.h"
#include "AIECS/AiScriptTask/AiScriptArgumentBytes.h"
#include "AiScriptCommand/AiCommandData.h"
#include "AiScriptTask/AiScriptTaskRow.h"
#include "Assets/AiJsonFields.h"
#include "AI/StateTree/StateTreeCompileError.h"
#include "AIECS/AiEvent.h"
#include "AIECS/Assets/AiOptionSetData.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCellsLarge.h"
#include "AssetCore/AssetTypes.h"
#include "ECS/SystemScheduling.h"
#include "ECS/StructuralChangeRefusal.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "StateTree/Link/AiStateTreeLinker.h"
#include "Systems/AiApplySystem.h"
#include "Systems/AiDecideSystem.h"
#include "Systems/AiKnowledgeSystem.h"
#include "Systems/AiTickSystem.h"
#include "Types/FlatMap.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cassert>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <utility>

namespace GameEngine::AIECS
{

namespace
{

template <typename T>
uint16 Append(std::vector<T>& entries, T entry)
{
    assert(entries.size() < std::numeric_limits<uint16>::max() && "AiRegistry: a table holds at most 65535 entries");
    entries.push_back(std::move(entry));
    return static_cast<uint16>(entries.size() - 1);
}

// Fills the titles (StateTitle) and the file tables of each state of out.Program, by program index; the program orders
// the states breadth first and the file depth first, so the stable id joins them. `linked` is null for a program of
// one file, named `fileName`. A state with no name is titled by its id in its file.
void FillStateTables(const AiStateTreeSource& source, const AiStateTreeLinker::Linked* linked,
                     std::string_view fileName, AiStateTreeProgram& out)
{
    const size_t count = out.Program.GetStates().size();
    out.StateNames.assign(count, {});
    out.StateFiles.assign(count, 0);
    out.StateFileIds.assign(count, 0);
    out.Files = linked != nullptr ? linked->Files : std::vector<GUID>{out.StableId};
    out.FileNames = linked != nullptr ? linked->FileNames : std::vector<std::string>{std::string(fileName)};
    for (size_t index = 0; index < source.Definition.States.size(); ++index)
    {
        const uint16 state = out.Program.FindState(source.Definition.States[index].Id);
        if (state == AI::kStateTreeNone)
            continue;
        const uint32 fileId = linked != nullptr ? linked->StateFileIds[index] : source.Definition.States[index].Id;
        const std::string& name = index < source.States.size() ? source.States[index].Name : std::string();
        out.StateNames[state] = name.empty() ? "State " + std::to_string(fileId) : name;
        out.StateFiles[state] = linked != nullptr ? linked->StateFiles[index] : 0;
        out.StateFileIds[state] = fileId;
    }
}

// The name of a program file in a refusal: the file name of its asset, or its GUID.
std::string ProgramFileName(const Asset& asset)
{
    const std::filesystem::path name = asset.GetPath().OnDisk().filename();
    return name.empty() ? asset.GetGUID().ToString() : PathToUtf8(name);
}

// The end of the task memory of the path from the root to `state`: the cells of its tasks and of its ancestors' tasks.
uint32 PathMemoryEnd(const AI::StateTreeProgram& program, uint16 state)
{
    uint32 end = 0;
    for (uint16 at = state; at != AI::kStateTreeNone; at = program.GetStates()[at].Parent)
    {
        const AI::StateTreeProgram::State& entry = program.GetStates()[at];
        for (uint32 task = entry.FirstTask; task < uint32{entry.FirstTask} + entry.TaskCount; ++task)
            end = std::max<uint32>(end, uint32{program.GetTasks()[task].MemoryOffset} +
                                            program.GetTasks()[task].MemoryCells);
    }
    return end;
}

// " (<n> of them for <file>, which <state> runs)": the share of the task memory that the outermost file that a state
// runs takes on the path with the most task memory. Empty when that path runs no other file.
std::string RunFileMemoryShare(const AiStateTreeProgram& program, std::span<const std::string> fileNames)
{
    const std::span<const AI::StateTreeProgram::Task> tasks = program.Program.GetTasks();
    const auto deepest = std::max_element(tasks.begin(), tasks.end(),
                                          [](const auto& left, const auto& right)
                                          { return left.MemoryOffset + left.MemoryCells <
                                                   right.MemoryOffset + right.MemoryCells; });
    if (deepest == tasks.end())
        return {};
    const std::span<const AI::StateTreeProgram::State> states = program.Program.GetStates();
    uint16 runState = AI::kStateTreeNone;
    for (uint16 at = deepest->State; states[at].Parent != AI::kStateTreeNone; at = states[at].Parent)
    {
        if (program.StateFiles[at] != program.StateFiles[states[at].Parent])
            runState = states[at].Parent;
    }
    if (runState == AI::kStateTreeNone)
        return {};
    const uint32 share =
        uint32{deepest->MemoryOffset} + deepest->MemoryCells - PathMemoryEnd(program.Program, runState);
    const uint16 runFile = program.StateFiles[states[runState].FirstChild];
    // A state with no name is titled "State <id>" already.
    const std::string& title = program.StateNames[runState];
    const std::string id = std::to_string(program.StateFileIds[runState]);
    const std::string runStateName = title == "State " + id ? title : title + " (state " + id + ")";
    return " (" + std::to_string(share) + " of them for " + fileNames[runFile] + ", which " + runStateName + " runs)";
}

// True when the registration `module` may take the entry of a registered name: the entry was
// removed, or a newer generation of its module registers it again.
bool MayReplace(bool removed, const ECS::ModuleRegistrationStamp& owner, const ECS::ModuleRegistrationStamp& module)
{
    return removed || module.Supersedes(owner);
}

// The assembly of a load of script code (AiScriptNames gives it the id "<managed>:<assembly>"). Empty for a native
// module.
std::string_view ScriptAssembly(std::string_view moduleId)
{
    const std::string scriptPrefix = std::string(ECS::kManagedModuleId) + ":";
    return moduleId.starts_with(scriptPrefix) ? moduleId.substr(scriptPrefix.size()) : std::string_view{};
}

// The text of a module for a user: "the C# scripts '<assembly>'" for a load of script code, else "module '<id>'".
std::string ModuleText(std::string_view moduleId)
{
    if (const std::string_view assembly = ScriptAssembly(moduleId); !assembly.empty())
        return "the C# scripts '" + std::string(assembly) + "'";
    return "module '" + std::string(moduleId) + "'";
}

// Who registered a name, in the words of a refusal: " by the engine" or " by " and the module's text.
std::string OwnerText(const ECS::ModuleRegistrationStamp& owner)
{
    return owner.IsSet() ? " by " + ModuleText(owner.ModuleId) : std::string(" by the engine");
}

// The fix for a refused name of a `kind`. The load of a native module that has the name already runs the registration
// twice, as the constructor of a user system does at each Play, and another name would only move the error.
std::string NameFix(const char* kind, const ECS::ModuleRegistrationStamp& owner,
                    const ECS::ModuleRegistrationStamp& module)
{
    const bool isSecondOfItsLoad = module.IsSet() && module.Matches(owner.ModuleId, owner.Generation);
    const char* fix = isSecondOfItsLoad && ScriptAssembly(module.ModuleId).empty()
                          ? "The module registered it before. Register it once, at file scope, or give the second "
                          : "Give the ";
    return std::string(fix) + kind + " a name of its own.";
}

// The text of a refused change of the world by a bound input, condition or task: a C# method reads it in its exception.
constexpr const char* kBoundCallRefusal =
    "An AI input, condition or task only reads: while the AI decides, it cannot change the world, also not through a "
    "deferred command. Make the change in a system.";

// Counts the bound calls that run, so that the registry refuses to grow while one runs (AiRegistry::RefuseInBoundCall).
class BoundCallScope
{
public:
    explicit BoundCallScope(uint32& depth) : m_Depth(depth) { ++m_Depth; }
    ~BoundCallScope() { --m_Depth; }
    BoundCallScope(const BoundCallScope&) = delete;
    BoundCallScope& operator=(const BoundCallScope&) = delete;

private:
    uint32& m_Depth;
};

// False, with an error from `caller`, when a struct of `structBytes` is over kMaxScriptArgumentBytes or is not the sum of
// the sizes of its arguments.
bool FitsArgumentStruct(const char* caller, const char* kind, std::string_view name,
                        const std::vector<AiRegistry::NamedArgument>& arguments, uint32 structBytes)
{
    if (structBytes > kMaxScriptArgumentBytes)
    {
        Logger::Log::Error("{}: the arguments struct of the {} '{}' is {} bytes, and the arguments of a task or a "
                           "condition take {} bytes at most, so no {} is added. Use fewer arguments.",
                           caller, kind, name, structBytes, kMaxScriptArgumentBytes, kind);
        return false;
    }
    size_t taken = 0;
    for (const AiRegistry::NamedArgument& argument : arguments)
        taken += GetArgumentByteCount(argument.Type);
    if (taken == structBytes)
        return true;
    const bool one = arguments.size() == 1;
    Logger::Log::Error("{}: the arguments struct of the {} '{}' is {} bytes, and its {} argument{} take{} {} bytes, "
                       "so no {} is added. Give the struct one field for each argument and no other field, with the "
                       "default layout.",
                       caller, kind, name, structBytes, arguments.size(), one ? "" : "s", one ? "s" : "", taken, kind);
    return false;
}

// True when `stamp` is an older generation of `moduleId`.
bool IsOlderGeneration(const ECS::ModuleRegistrationStamp& stamp, std::string_view moduleId, uint64 generation)
{
    return stamp.ModuleId == moduleId && stamp.Generation < generation;
}

// The non-empty names, comma separated; empty when there is none.
std::string JoinNames(const std::vector<std::string>& names)
{
    std::vector<std::string_view> named;
    for (const std::string& name : names)
    {
        if (!name.empty())
            named.push_back(name);
    }
    return Join(named, ", ");
}

// The refusal of the name `name` of `kind` that `user` names and the game does not register: the cause in the
// Scribe panel's words, then the fix. The fix offers the registered names of the kind when there is one.
std::string UnregisteredNameRefusal(std::string_view user, std::string_view kind, std::string_view name,
                                    const std::vector<std::string>& registered)
{
    std::string refusal = std::string(user) + " names the " + std::string(kind) + " '" + std::string(name) +
                          "', which the game does not register. Register it in the game's code with " +
                          std::string(RegistrationMacro(kind));
    const std::string names = JoinNames(registered);
    if (names.empty())
        return refusal + ".";
    return refusal + ", or use one of the registered " + std::string(kind) + "s: " + names + ".";
}

// The refusal of signal `id` that `user` waits for and the list of SetSignals does not hold, with the fix.
std::string MissingSignalRefusal(std::string_view user, const GUID& id)
{
    return std::string(user) + " waits for the signal " + id.ToString() +
           ", which the game's signals do not hold. Add the signal to the list that AiRegistry::SetSignals takes, or "
           "change the id in the row.";
}

// The most signals that a number holds: kSignalTypeBit | n for n below it, and AiRegistry::kNoId is not a number.
constexpr size_t kMaxSignals = kSignalTypeBit - 1;

// The first signal of `signals` that cannot be in the list of SetSignals, with the fix; empty when each can.
std::string FindSignalListError(std::span<const AiSignal> signals)
{
    for (size_t index = 0; index < signals.size(); ++index)
    {
        const AiSignal& signal = signals[index];
        if (signal.Id.IsNull())
            return "signal " + std::to_string(index) + " ('" + signal.Name +
                   "') has no id. Give each signal the id that was made with it.";
        if (signal.Name.empty())
            return "signal " + std::to_string(index) + " (" + signal.Id.ToString() + ") has no name. Give it a name.";
    }
    std::vector<size_t> order(signals.size());
    for (size_t index = 0; index < order.size(); ++index)
        order[index] = index;
    std::sort(order.begin(), order.end(),
              [signals](size_t left, size_t right) { return signals[left].Id < signals[right].Id; });
    for (size_t index = 1; index < order.size(); ++index)
    {
        const size_t first = std::min(order[index - 1], order[index]);
        const size_t second = std::max(order[index - 1], order[index]);
        if (signals[first].Id == signals[second].Id)
            return "signals " + std::to_string(first) + " and " + std::to_string(second) + " have the id " +
                   signals[first].Id.ToString() + ". Give each signal its own id.";
    }
    std::sort(order.begin(), order.end(),
              [signals](size_t left, size_t right) { return LessIgnoreCase(signals[left].Name, signals[right].Name); });
    for (size_t index = 1; index < order.size(); ++index)
    {
        const size_t first = std::min(order[index - 1], order[index]);
        const size_t second = std::max(order[index - 1], order[index]);
        if (EqualsIgnoreCase(signals[first].Name, signals[second].Name))
            return "signals " + std::to_string(first) + " and " + std::to_string(second) + " are both named '" +
                   signals[second].Name + "', with upper and lower case ignored. Rename one of them.";
    }
    return {};
}

// Appends "<kind> '<name>'" to `out` for each id in `ids` whose entry has a name.
void AppendKindNames(const char* kind, const std::vector<std::string>& names, const std::vector<uint16>& ids,
                     std::vector<std::string>& out)
{
    for (const uint16 id : ids)
    {
        if (!names[id].empty())
            out.push_back(std::string(kind) + " '" + names[id] + "'");
    }
}

// One name list of a program file, with a flag per name that is true when a module registered the name.
struct NameCheck
{
    // `ids` holds the id of each name in `registered` (AiRegistry::kNoId: not registered).
    NameCheck(const std::vector<std::string>& names, const std::vector<std::string>& registered, const char* kind,
              const std::vector<uint16>& ids)
        : Names(names), Registered(registered), Kind(kind)
    {
        Known.reserve(names.size());
        for (const uint16 id : ids)
            Known.push_back(id != AiRegistry::kNoId);
        Named.assign(names.size(), false);
    }

    const std::vector<std::string>& Names;
    const std::vector<std::string>& Registered;
    const char* Kind;
    std::vector<bool> Known;
    // True for each name that a state uses: the program-level pass refuses only the names that no state uses.
    std::vector<bool> Named;
    // For the events: the source, whose signal entries the list of SetSignals holds or not (EventSignal).
    const AiStateTreeSource* Signals = nullptr;
};

// Adds a refusal to `out` when no module registered the name at `index` of `check`, or the list of SetSignals does not
// hold its signal; `where` names its user.
void CheckName(NameCheck& check, uint16 index, const std::string& where, uint32 stateId, AI::StateTreeCompileItem item,
               uint16 itemIndex, std::vector<AI::StateTreeCompileError>& out)
{
    if (index >= check.Names.size())
        return;
    check.Named[index] = true;
    if (check.Known[index])
        return;
    AI::StateTreeCompileError& refusal = out.emplace_back();
    const GUID signal = check.Signals != nullptr ? EventSignal(*check.Signals, index) : GUID();
    refusal.Message = signal.IsNull() ? UnregisteredNameRefusal(where, check.Kind, check.Names[index], check.Registered)
                                      : MissingSignalRefusal(where, signal);
    refusal.StateId = stateId;
    refusal.Item = item;
    refusal.ItemIndex = itemIndex;
}

// How many states of a program use one name, and how many of them the check passed.
struct NameUse
{
    uint16 Count = 0;
    uint16 Seen = 0;
};

// The use of each state name of `source`. A state with no name has no entry.
FlatMap<std::string, NameUse> CountStateNames(const AiStateTreeSource& source)
{
    FlatMap<std::string, NameUse> uses;
    uses.Reserve(source.States.size());
    for (const AiStateTreeSource::StateText& state : source.States)
    {
        if (state.Name.empty())
            continue;
        if (NameUse* use = uses.Find(state.Name))
            ++use->Count;
        else
            uses.InsertOrAssign(state.Name, NameUse{1, 0});
    }
    return uses;
}

// Refuses the name of state `index` when it is the second state with a name that more than one state uses.
void CheckRepeatedName(const AiStateTreeSource& source, size_t index, FlatMap<std::string, NameUse>& uses,
                       std::vector<AI::StateTreeCompileError>& out)
{
    if (index >= source.States.size())
        return;
    const std::string& name = source.States[index].Name;
    NameUse* use = name.empty() ? nullptr : uses.Find(name);
    if (!use || use->Count < 2 || ++use->Seen != 2)
        return;
    AI::StateTreeCompileError& refusal = out.emplace_back();
    refusal.Message = std::to_string(use->Count) + " states are named " + name + ". Give each state its own name.";
    refusal.StateId = source.Definition.States[index].Id;
    refusal.Item = AI::StateTreeCompileItem::State;
}

// Refuses each unregistered name that state `index` of `source` uses: its entry condition, its tasks, its
// transitions, its modifiers, then the inputs of its options.
void CheckStateNames(const AiStateTreeSource& source, size_t index, NameCheck& tasks, NameCheck& conditions,
                     NameCheck& events, NameCheck& inputs, std::vector<AI::StateTreeCompileError>& out)
{
    using Item = AI::StateTreeCompileItem;
    const AI::StateTreeDefinition::State& state = source.Definition.States[index];
    const std::string where = StateRefusalName(source, index);
    CheckName(conditions, state.EnterCondition, where, state.Id, Item::EnterCondition, 0, out);
    for (uint16 item = 0; item < state.Tasks.size(); ++item)
        CheckName(tasks, state.Tasks[item], where, state.Id, Item::Task, item, out);
    for (uint16 item = 0; item < state.Transitions.size(); ++item)
    {
        const AI::StateTreeDefinition::Transition& transition = state.Transitions[item];
        if (transition.Trigger == AI::StateTreeTrigger::Condition)
            CheckName(conditions, transition.Condition, where, state.Id, Item::Transition, item, out);
        if (transition.Trigger == AI::StateTreeTrigger::Event)
            CheckName(events, transition.Event, where, state.Id, Item::Transition, item, out);
    }
    for (uint16 item = 0; item < state.Modifiers.size(); ++item)
    {
        const AI::StateTreeModifier& modifier = state.Modifiers[item];
        if (modifier.Kind == AI::StateTreeModifierKind::AbortIf)
            CheckName(conditions, modifier.Condition, where, state.Id, Item::Modifier, item, out);
    }
    const AI::OptionSet& options = state.Utility;
    for (uint16 item = 0; item < options.Options.size(); ++item)
    {
        const AI::OptionSet::Option& option = options.Options[item];
        const uint32 end = option.FirstConsideration + option.ConsiderationCount;
        for (uint32 consideration = option.FirstConsideration; consideration < end; ++consideration)
            CheckName(inputs, options.Considerations[consideration].Column, where, state.Id, Item::Option, item, out);
    }
}

// The option, consideration and column indices of the program. Logs the first bad index with its fix.
bool CheckProgramIndices(const AiProgram& program, size_t taskCount, size_t inputCount)
{
    const AI::OptionSet& options = program.Options;
    for (size_t option = 0; option < options.Options.size(); ++option)
    {
        const AI::OptionSet::Option& entry = options.Options[option];
        if (entry.Action >= taskCount)
        {
            Logger::Log::Error("AiRegistry::AddProgram: option {} names task {}, but {} tasks are registered. "
                               "Set Action to an id that RegisterTask returned.",
                               option, entry.Action, taskCount);
            return false;
        }
        if (static_cast<size_t>(entry.FirstConsideration) + entry.ConsiderationCount > options.Considerations.size())
        {
            Logger::Log::Error("AiRegistry::AddProgram: option {} uses considerations {} to {}, but the program has {}. "
                               "Add them to Options.Considerations or lower ConsiderationCount.",
                               option, entry.FirstConsideration, entry.FirstConsideration + entry.ConsiderationCount - 1,
                               options.Considerations.size());
            return false;
        }
    }
    for (size_t index = 0; index < options.Considerations.size(); ++index)
    {
        const AI::OptionSet::Consideration& consideration = options.Considerations[index];
        if (consideration.Column >= program.ColumnInputs.size())
        {
            Logger::Log::Error("AiRegistry::AddProgram: consideration {} reads column {}, but the program has {} columns. "
                               "Add the input to ColumnInputs.",
                               index, consideration.Column, program.ColumnInputs.size());
            return false;
        }
        if (consideration.Curve >= options.Curves.size())
        {
            Logger::Log::Error("AiRegistry::AddProgram: consideration {} uses curve {}, but the program has {} curves. "
                               "Add the curve to Options.Curves.",
                               index, consideration.Curve, options.Curves.size());
            return false;
        }
    }
    for (size_t column = 0; column < program.ColumnInputs.size(); ++column)
    {
        if (program.ColumnInputs[column] >= inputCount)
        {
            Logger::Log::Error("AiRegistry::AddProgram: column {} names input {}, but {} inputs are registered. "
                               "Use an id that RegisterInput returned.",
                               column, program.ColumnInputs[column], inputCount);
            return false;
        }
    }
    return true;
}

// A program with a cooldown has cooldown cells, and they fit in the largest cell class.
bool CheckCooldownCell(const AiProgram& program)
{
    if (program.CooldownCell == AiProgram::kNoCell)
    {
        const std::vector<AI::OptionSet::Option>& options = program.Options.Options;
        for (size_t option = 0; option < options.size(); ++option)
        {
            if (options[option].CooldownTicks == 0)
                continue;
            Logger::Log::Error("AiRegistry::AddProgram: option {} has CooldownTicks {}, but the program has no "
                               "CooldownCell. Set CooldownCell to the first of {} free cells.",
                               option, options[option].CooldownTicks, options.size());
            return false;
        }
        return true;
    }
    if (program.CooldownCell + program.Options.Options.size() <= Components::AiCellsLarge::kCount)
        return true;
    Logger::Log::Error("AiRegistry::AddProgram: CooldownCell {} with {} options needs cells up to {}, but the largest "
                       "cell class (AiCellsLarge) holds {}. Lower CooldownCell.",
                       program.CooldownCell, program.Options.Options.size(),
                       program.CooldownCell + program.Options.Options.size() - 1, Components::AiCellsLarge::kCount);
    return false;
}

// Every entity takes two cells of the largest cell class, apart from the other entities and the cooldown cells.
bool CheckEntityCells(const AiProgram& program)
{
    const std::string conflict =
        FindEntityCellConflict(program.EntityCells, program.CooldownCell, program.Options.Options.size());
    if (conflict.empty())
        return true;
    Logger::Log::Error("AiRegistry::AddProgram: program {}: {}",
                       program.StableId.IsNull() ? std::string("with no stable id") : program.StableId.ToString(),
                       conflict);
    return false;
}

} // namespace

uint16 AiRegistry::FindName(const std::vector<std::string>& names, std::string_view name)
{
    if (name.empty())
        return kNoId;
    const auto it = std::find(names.begin(), names.end(), name);
    return it != names.end() ? static_cast<uint16>(it - names.begin()) : kNoId;
}

bool AiRegistry::ResolveNames(const char* source, const std::vector<std::string>& names,
                              const std::vector<std::string>& registered, const std::vector<std::string>& table,
                              const char* kind, std::vector<uint16>& outIds)
{
    outIds.clear();
    for (const std::string& name : names)
    {
        if (FindName(registered, name) == kNoId)
        {
            Logger::Log::Error("{}", UnregisteredNameRefusal(source, kind, name, registered));
            return false;
        }
        outIds.push_back(FindName(table, name));
    }
    return true;
}

std::vector<uint16> AiRegistry::ResolveCheckedNames(const std::vector<std::string>& names,
                                                    const std::vector<std::string>& registered)
{
    std::vector<uint16> ids;
    ids.reserve(names.size());
    for (const std::string& name : names)
        ids.push_back(FindName(registered, name));
    return ids;
}

AiRegistry& AiRegistry::Get()
{
    static AiRegistry registry;
    return registry;
}

void AiRegistry::AddSystemsToSchedule(ECS::SystemScheduleBuilder& schedule)
{
    // AiDecideSystem fills the rows and AiApplySystem drains them in the same step. The rows for the tasks of script
    // code of an AI tick come from AiTickSystem and AiDecideSystem, which runs them after its jobs; their orders keep
    // their data in commandData until AiApplySystem empties it.
    auto rows = std::make_shared<std::vector<AiDecisionRow>>();
    auto scriptRows = std::make_shared<AiScriptTaskRows>();
    auto commandData = std::make_shared<AiCommandData>();
    schedule.Add<AiTickSystem>("AiTickSystem", ECS::SystemPhase::Early, 10, {}, std::ref(*this), rows, scriptRows);
    schedule.Add<AiKnowledgeSystem>("AiKnowledgeSystem", ECS::SystemPhase::Early, 12, {"AiTickSystem"}, std::cref(*this));
    schedule.Add<AiDecideSystem>("AiDecideSystem", ECS::SystemPhase::Early, 14, {"AiKnowledgeSystem"}, std::cref(*this),
                                 rows, scriptRows, commandData);
    schedule.Add<AiApplySystem>("AiApplySystem", ECS::SystemPhase::Early, 16, {"AiDecideSystem"}, std::cref(*this), rows,
                                commandData);
}

uint16 AiRegistry::RegisterInput(AiInputFunction input, AiCallThreading threading, std::string_view name,
                                 std::string_view caption, std::string_view unit)
{
    ++m_Version;
    if (input == nullptr)
    {
        Logger::Log::Error("AiRegistry::RegisterInput: the input function is null, so no input is added. Pass a "
                           "function that fills out[i] for agents[i].");
        return kNoId;
    }
    InputEntry entry;
    entry.Function = input;
    entry.Threading = threading;
    entry.Caption = caption;
    entry.Unit = unit;
    return AddInput("AiRegistry::RegisterInput", std::move(entry), name);
}

uint16 AiRegistry::RegisterInput(AiBoundInput input, std::string_view name, std::string_view caption,
                                 std::string_view unit)
{
    if (RefuseInBoundCall("AiRegistry::RegisterInput"))
        return kNoId;
    ++m_Version;
    if (input.Function == nullptr)
    {
        Logger::Log::Error("AiRegistry::RegisterInput: the input '{}' has no function, so no input is added. Pass a "
                           "function that fills out[i] for agents[i].",
                           name);
        return kNoId;
    }
    InputEntry entry;
    entry.Bound = input;
    entry.Threading = AiCallThreading::CallingThread;
    entry.Caption = caption;
    entry.Unit = unit;
    return AddInput("AiRegistry::RegisterInput", std::move(entry), name);
}

uint16 AiRegistry::AddInput(const char* caller, InputEntry entry, std::string_view name)
{
    const ECS::ModuleRegistrationStamp& module = ECS::GetActiveRegistrationModule();
    const uint16 existing = FindName(m_InputNames, name);
    if (existing != kNoId)
    {
        if (!MayReplace(!m_Inputs[existing].IsLoaded(), m_InputOwners[existing].Current, module))
        {
            const ECS::ModuleRegistrationStamp& owner = m_InputOwners[existing].Current;
            Logger::Log::Error("{}: the input '{}' is registered{}, so no input is added. {}", caller, name,
                               OwnerText(owner), NameFix("input", owner, module));
            return kNoId;
        }
        m_ReplacedInputs[existing] = std::move(m_Inputs[existing]);
        m_InputOwners[existing] = {module, m_InputOwners[existing].Current};
        m_Inputs[existing] = std::move(entry);
        RefreshRunnablePrograms();
        return existing;
    }
    m_InputNames.emplace_back(name);
    m_InputOwners.push_back({module, {}});
    m_ReplacedInputs.emplace_back();
    return Append(m_Inputs, std::move(entry));
}

void AiRegistry::ReadInput(uint16 id, const ECS::World& world, std::span<const ECS::EntityHandle> agents,
                           std::span<float32> out) const
{
    const InputEntry& entry = m_Inputs[id];
    assert(entry.IsLoaded() && "AiRegistry::ReadInput: the input is not loaded");
    if (entry.Function != nullptr)
    {
        entry.Function(world, agents, out);
        return;
    }
    const ECS::StructuralChangeRefusal refusal(world, kBoundCallRefusal);
    const BoundCallScope boundCall(m_BoundCallDepth);
    entry.Bound.Function(entry.Bound.Context, agents.data(), static_cast<uint32>(agents.size()), out.data());
}

uint16 AiRegistry::RegisterCondition(AiConditionFunction condition, std::string_view name,
                                     std::span<const AiArgument> arguments)
{
    ++m_Version;
    if (condition == nullptr || name.empty())
    {
        Logger::Log::Error("AiRegistry::RegisterCondition: the condition '{}' has no function or no name, so no "
                           "condition is added. Pass a function that sets out[i] for agents[i] and the name a "
                           "program file gives it.",
                           name);
        return kNoId;
    }
    ConditionEntry entry;
    entry.Function = condition;
    if (!AiArgumentResolver::CopyArguments("AiRegistry::RegisterCondition", "the condition '" + std::string(name) + "'", arguments,
                       entry.Arguments))
        return kNoId;
    return AddCondition("AiRegistry::RegisterCondition", std::move(entry), name);
}

uint16 AiRegistry::RegisterCondition(AiBoundCondition condition, std::string_view name,
                                     std::span<const AiArgument> arguments)
{
    if (RefuseInBoundCall("AiRegistry::RegisterCondition"))
        return kNoId;
    ++m_Version;
    if (condition.Function == nullptr || name.empty())
    {
        Logger::Log::Error("AiRegistry::RegisterCondition: the condition '{}' has no function or no name, so no "
                           "condition is added. Pass a function that sets out[i] for agents[i] and the name a "
                           "program file gives it.",
                           name);
        return kNoId;
    }
    ConditionEntry entry;
    entry.Bound = condition;
    entry.Threading = AiCallThreading::CallingThread;
    if (!AiArgumentResolver::CopyArguments("AiRegistry::RegisterCondition", "the condition '" + std::string(name) + "'",
                                           arguments, entry.Arguments) ||
        !FitsArgumentStruct("AiRegistry::RegisterCondition", "condition", name, entry.Arguments.Arguments,
                            condition.ArgumentBytes))
        return kNoId;
    return AddCondition("AiRegistry::RegisterCondition", std::move(entry), name);
}

void AiRegistry::TestCondition(uint16 id, const ECS::World& world, const AiArguments& arguments,
                               std::span<const ECS::EntityHandle> agents, std::span<uint8> out) const
{
    const ConditionEntry& entry = m_Conditions[id];
    assert(entry.IsLoaded() && "AiRegistry::TestCondition: the condition is not loaded");
    if (entry.Function != nullptr)
    {
        entry.Function(world, arguments, agents, out);
        return;
    }
    // One struct for the call, or one for each agent when an argument is an Entity: each agent gives its own entity.
    const size_t structBytes = arguments.GetByteCount();
    const bool eachAgent = arguments.HasEntity();
    m_ConditionArguments.resize(eachAgent ? structBytes * agents.size() : structBytes);
    for (size_t index = 0; index < (eachAgent ? agents.size() : size_t{1}); ++index)
        arguments.WriteBytes(std::span(m_ConditionArguments).subspan(index * structBytes, structBytes), world,
                             eachAgent ? agents[index] : ECS::EntityHandle{});
    const ECS::StructuralChangeRefusal refusal(world, kBoundCallRefusal);
    const BoundCallScope boundCall(m_BoundCallDepth);
    entry.Bound.Function(entry.Bound.Context, agents.data(), static_cast<uint32>(agents.size()),
                         m_ConditionArguments.data(), eachAgent ? static_cast<uint32>(structBytes) : 0, out.data());
}

uint16 AiRegistry::AddCondition(const char* caller, ConditionEntry entry, std::string_view name)
{
    const ECS::ModuleRegistrationStamp& module = ECS::GetActiveRegistrationModule();
    const uint16 existing = FindName(m_ConditionNames, name);
    if (existing != kNoId)
    {
        const ConditionEntry& current = m_Conditions[existing];
        if (!MayReplace(!current.IsLoaded(), m_ConditionOwners[existing].Current, module))
        {
            const ECS::ModuleRegistrationStamp& owner = m_ConditionOwners[existing].Current;
            Logger::Log::Error("{}: the condition '{}' is registered{}, so no condition is added. {}", caller, name,
                               OwnerText(owner), NameFix("condition", owner, module));
            return kNoId;
        }
        if (current.IsLoaded() && current.Arguments.Stamp != entry.Arguments.Stamp)
            Logger::Log::Warning("{}: the condition '{}' takes other arguments than the code it replaces. A program "
                                 "that uses it compiles again at the next AI tick when it follows its asset "
                                 "(LoadStateTree), and else does not run until the game compiles it again.",
                                 caller, name);
        m_ReplacedConditions[existing] = std::move(m_Conditions[existing]);
        m_ConditionOwners[existing] = {module, m_ConditionOwners[existing].Current};
        m_Conditions[existing] = std::move(entry);
        RefreshRunnablePrograms();
        return existing;
    }
    m_ConditionNames.emplace_back(name);
    m_ConditionOwners.push_back({module, {}});
    m_ReplacedConditions.emplace_back();
    return Append(m_Conditions, std::move(entry));
}

std::vector<AiRegistry::NamedArgument> AiRegistry::GetTaskArguments(std::string_view task) const
{
    const uint16 id = FindName(m_TaskNames, task);
    return id != kNoId && m_Tasks[id].IsLoaded() ? m_Tasks[id].Arguments.Arguments : std::vector<NamedArgument>{};
}

std::vector<AiRegistry::NamedArgument> AiRegistry::GetConditionArguments(std::string_view condition) const
{
    const uint16 id = FindName(m_ConditionNames, condition);
    return id != kNoId && m_Conditions[id].IsLoaded() ? m_Conditions[id].Arguments.Arguments
                                                               : std::vector<NamedArgument>{};
}

uint16 AiRegistry::RegisterEventType(std::string_view name)
{
    if (RefuseInBoundCall("AiRegistry::RegisterEventType"))
        return kNoId;
    ++m_Version;
    if (name.empty())
    {
        Logger::Log::Error("AiRegistry::RegisterEventType: the name is empty, so no event type is added. Pass the "
                           "name a program file gives in an \"event\" field.");
        return kNoId;
    }
    const ECS::ModuleRegistrationStamp& module = ECS::GetActiveRegistrationModule();
    const uint16 existing = FindName(m_EventTypeNames, name);
    if (existing != kNoId)
    {
        const bool removed = m_EventTypes[existing] == 0;
        // Only a module load takes a removed name, so that a reload can remove it again.
        if (removed && !module.IsSet())
        {
            Logger::Log::Error("AiRegistry::RegisterEventType: the event '{}' was removed by a reload of its module, "
                               "so a call outside a module load does not register it again. Register it with {} in "
                               "a game module.",
                               name, RegistrationMacro("event"));
            return kNoId;
        }
        if (!MayReplace(removed, m_EventTypeOwners[existing].Current, module))
        {
            Logger::Log::Error("AiRegistry::RegisterEventType: the event '{}' is registered, so no event type is "
                               "added. A program names it with no second registration, and code gets its id from "
                               "AiRegistry::FindEventType.",
                               name);
            return kNoId;
        }
        // The name keeps its id. A module takes a removed name; only a newer generation of the owner's module takes
        // a registered name.
        m_ReplacedEventTypes[existing] = m_EventTypes[existing];
        m_EventTypeOwners[existing] = {module, m_EventTypeOwners[existing].Current};
        m_EventTypes[existing] = 1;
        RefreshRunnablePrograms();
        return existing;
    }
    if (m_EventTypes.size() >= kSignalTypeBit)
    {
        Logger::Log::Error("AiRegistry::RegisterEventType: the registry holds {} event types, the most it can hold, so "
                           "'{}' is not added. Reuse an event type, or use a signal (AiRegistry::SetSignals).",
                           m_EventTypes.size(), name);
        return kNoId;
    }
    m_EventTypeNames.emplace_back(name);
    m_EventTypeOwners.push_back({module, {}});
    m_ReplacedEventTypes.emplace_back();
    return Append(m_EventTypes, uint8{1});
}

uint16 AiRegistry::FindEventType(std::string_view name) const
{
    const uint16 id = FindName(m_EventTypeNames, name);
    return id != kNoId && m_EventTypes[id] != 0 ? id : kNoId;
}

std::vector<std::string> AiRegistry::GetEventTypeNames() const
{
    std::vector<std::string> names;
    names.reserve(m_EventTypeNames.size());
    for (size_t id = 0; id < m_EventTypeNames.size(); ++id)
        if (m_EventTypes[id] != 0)
            names.push_back(m_EventTypeNames[id]);
    return names;
}

bool AiRegistry::SetSignals(std::span<const AiSignal> signals)
{
    if (const std::string error = FindSignalListError(signals); !error.empty())
    {
        Logger::Log::Error("AiRegistry::SetSignals: {} The signals do not change.", error);
        return false;
    }
    const size_t added = static_cast<size_t>(std::count_if(signals.begin(), signals.end(), [this](const AiSignal& signal)
                                                           { return !m_SignalIndices.Contains(signal.Id); }));
    if (m_Signals.size() + added > kMaxSignals)
    {
        Logger::Log::Error("AiRegistry::SetSignals: the list adds {} signals to the {} that the registry numbers, and "
                           "it numbers at most {}, so the signals do not change. Remove signals that nothing uses, and "
                           "start the game again: a removed signal keeps its number until then.",
                           added, m_Signals.size(), kMaxSignals);
        return false;
    }
    for (SignalEntry& entry : m_Signals)
        entry.InList = false;
    for (const AiSignal& signal : signals)
    {
        if (const uint16* index = m_SignalIndices.Find(signal.Id))
        {
            m_Signals[*index] = {signal.Name, true};
            continue;
        }
        m_SignalIndices.InsertOrAssign(signal.Id, static_cast<uint16>(m_Signals.size()));
        m_Signals.push_back({signal.Name, true});
    }
    ++m_Version;
    RefreshRunnablePrograms();
    return true;
}

uint16 AiRegistry::FindSignal(std::string_view name) const
{
    for (size_t index = 0; index < m_Signals.size(); ++index)
    {
        if (m_Signals[index].InList && EqualsIgnoreCase(m_Signals[index].Name, name))
            return static_cast<uint16>(kSignalTypeBit | index);
    }
    return kNoId;
}

uint16 AiRegistry::FindSignalNumber(const GUID& id) const
{
    const uint16* index = m_SignalIndices.Find(id);
    return index != nullptr && m_Signals[*index].InList ? static_cast<uint16>(kSignalTypeBit | *index) : kNoId;
}

bool AiRegistry::IsSignalInList(uint16 type) const
{
    const size_t index = type & ~kSignalTypeBit;
    return IsSignalType(type) && type != kNoId && index < m_Signals.size() && m_Signals[index].InList;
}

GUID AiRegistry::FindMissingSignal(uint16 programId) const
{
    const AiStateTreeProgram* program = FindStateTree(programId);
    if (program == nullptr)
        return {};
    for (const uint16 event : program->Events)
    {
        if (!IsSignalType(event) || IsSignalInList(event))
            continue;
        for (const auto& [id, index] : m_SignalIndices)
        {
            if ((kSignalTypeBit | index) == event)
                return id;
        }
    }
    return {};
}

std::vector<AiRegistry::NamedInput> AiRegistry::GetNamedInputs() const
{
    std::vector<NamedInput> inputs;
    inputs.reserve(m_InputNames.size());
    for (size_t id = 0; id < m_InputNames.size(); ++id)
        if (m_Inputs[id].IsLoaded() && !m_InputNames[id].empty())
            inputs.push_back({m_InputNames[id], m_Inputs[id].Caption, m_Inputs[id].Unit});
    return inputs;
}

std::vector<std::string> AiRegistry::GetInputNames() const
{
    std::vector<std::string> names;
    for (NamedInput& input : GetNamedInputs())
        names.push_back(std::move(input.Name));
    return names;
}

std::vector<std::string> AiRegistry::GetConditionNames() const
{
    std::vector<std::string> names;
    names.reserve(m_ConditionNames.size());
    for (size_t id = 0; id < m_ConditionNames.size(); ++id)
        if (m_Conditions[id].IsLoaded())
            names.push_back(m_ConditionNames[id]);
    return names;
}

std::vector<std::string> AiRegistry::GetTaskNames() const
{
    std::vector<std::string> names;
    names.reserve(m_TaskNames.size());
    for (size_t id = 0; id < m_TaskNames.size(); ++id)
        if (m_Tasks[id].IsLoaded())
            names.push_back(m_TaskNames[id]);
    return names;
}

uint16 AiRegistry::RegisterTask(const AiTaskDefinition& task)
{
    ++m_Version;
    if (task.Tick == nullptr)
    {
        Logger::Log::Error("AiRegistry::RegisterTask: the task has no Tick function, so no task is added. Set "
                           "AiTaskDefinition::Tick to a function that returns the task's status.");
        return kNoId;
    }
    if (task.MemoryCells > Components::AiCellsLarge::kCount)
    {
        Logger::Log::Error("AiRegistry::RegisterTask: the task '{}' keeps {} memory cells, and the largest cell class "
                           "(AiCellsLarge) holds {}, so no task is added. Give the task {} memory cells or fewer.",
                           task.Name, task.MemoryCells, Components::AiCellsLarge::kCount,
                           Components::AiCellsLarge::kCount);
        return kNoId;
    }
    // The registry keeps its own copy of the name and the arguments; the views can point into a module that unloads.
    TaskEntry stored{task, {}, {}};
    stored.Definition.Name = {};
    stored.Definition.Arguments = {};
    const std::string owner = task.Name.empty() ? std::string("a task with no name")
                                                : "the task '" + std::string(task.Name) + "'";
    if (!AiArgumentResolver::CopyArguments("AiRegistry::RegisterTask", owner, task.Arguments, stored.Arguments))
        return kNoId;
    return AddTask("AiRegistry::RegisterTask", std::move(stored), task.Name);
}

uint16 AiRegistry::RegisterTask(AiScriptTask task, std::string_view name, uint16 memoryCells,
                                std::span<const AiArgument> arguments)
{
    if (RefuseInBoundCall("AiRegistry::RegisterTask"))
        return kNoId;
    ++m_Version;
    if (task.Tick == nullptr || name.empty())
    {
        Logger::Log::Error("AiRegistry::RegisterTask: the task '{}' has no Tick function or no name, so no task is "
                           "added. Pass the batch function of the class's Tick and the name a program file gives it.",
                           name);
        return kNoId;
    }
    const size_t cells = size_t{memoryCells} + kScriptTaskHiddenCells;
    if (cells > Components::AiCellsLarge::kCount)
    {
        Logger::Log::Error("AiRegistry::RegisterTask: the memory of the task '{}' takes {} cells, and the task keeps 1 "
                           "cell more for its result, so it needs {} cells, and the largest cell class (AiCellsLarge) "
                           "holds {}, so no task is added. Make the memory struct {} bytes or smaller.",
                           name, memoryCells, cells, Components::AiCellsLarge::kCount,
                           (Components::AiCellsLarge::kCount - kScriptTaskHiddenCells) * sizeof(uint32));
        return kNoId;
    }
    TaskEntry entry;
    entry.Definition.MemoryCells = static_cast<uint16>(cells);
    entry.Script = task;
    if (!AiArgumentResolver::CopyArguments("AiRegistry::RegisterTask", "the task '" + std::string(name) + "'",
                                           arguments, entry.Arguments) ||
        !FitsArgumentStruct("AiRegistry::RegisterTask", "task", name, entry.Arguments.Arguments, task.ArgumentBytes))
        return kNoId;
    return AddTask("AiRegistry::RegisterTask", std::move(entry), name);
}

uint16 AiRegistry::AddTask(const char* caller, TaskEntry entry, std::string_view name)
{
    // A program lays out the memory of its tasks when it compiles, so the stamp holds the memory size too.
    if (entry.Definition.MemoryCells != 0)
        entry.Arguments.Stamp = Hashing::Fnv1a64Value(entry.Arguments.Stamp, entry.Definition.MemoryCells);
    const ECS::ModuleRegistrationStamp& module = ECS::GetActiveRegistrationModule();
    const uint16 existing = FindName(m_TaskNames, name);
    if (existing != kNoId)
    {
        const TaskEntry& current = m_Tasks[existing];
        if (!MayReplace(!current.IsLoaded(), m_TaskOwners[existing].Current, module))
        {
            const ECS::ModuleRegistrationStamp& owner = m_TaskOwners[existing].Current;
            Logger::Log::Error("{}: the task '{}' is registered{}, so no task is added. {}", caller, name,
                               OwnerText(owner), NameFix("task", owner, module));
            return kNoId;
        }
        if (current.IsLoaded() && current.Arguments.Stamp != entry.Arguments.Stamp)
            Logger::Log::Warning("{}: the task '{}' takes other arguments or memory cells than the code it replaces. A "
                                 "program that uses it compiles again at the next AI tick when it follows its asset "
                                 "(LoadStateTree), and else does not run until the game compiles it again.",
                                 caller, name);
        m_ReplacedTasks[existing] = std::move(m_Tasks[existing]);
        m_TaskOwners[existing] = {module, m_TaskOwners[existing].Current};
        m_Tasks[existing] = std::move(entry);
        RefreshRunnablePrograms();
        return existing;
    }
    m_TaskNames.emplace_back(name);
    m_TaskOwners.push_back({module, {}});
    m_ReplacedTasks.emplace_back();
    return Append(m_Tasks, std::move(entry));
}

void AiRegistry::CallScriptTask(AiScriptTaskFunction function, uint64 context, const ECS::World& world,
                                AiScriptTaskCall& call) const
{
    const ECS::StructuralChangeRefusal refusal(world, kBoundCallRefusal);
    const BoundCallScope boundCall(m_BoundCallDepth);
    function(context, &call);
}

uint16 AiRegistry::RegisterSensor(AiSensorFunction sensor)
{
    ++m_Version;
    if (sensor == nullptr)
    {
        Logger::Log::Error("AiRegistry::RegisterSensor: the sensor function is null, so no sensor is added. Pass a "
                           "function that writes what the group sees into its records.");
        return kNoId;
    }
    m_SensorOwners.push_back({ECS::GetActiveRegistrationModule(), {}});
    return Append(m_Sensors, sensor);
}

uint16 AiRegistry::RegisterCommand(AiCommandFunction command, std::string_view name)
{
    ++m_Version;
    if (command == nullptr)
    {
        Logger::Log::Error("AiRegistry::RegisterCommand: the command function is null, so no command is added. Pass "
                           "a function that carries out the order.");
        return kNoId;
    }
    return AddCommand("AiRegistry::RegisterCommand", {command}, name);
}

uint16 AiRegistry::RegisterCommand(AiScriptCommand command, std::string_view name)
{
    if (RefuseInBoundCall("AiRegistry::RegisterCommand"))
        return kNoId;
    ++m_Version;
    if (command.Function == nullptr || name.empty())
    {
        Logger::Log::Error("AiRegistry::RegisterCommand: the command '{}' has no function or no name, so no command is "
                           "added. Pass the batch function of the class's Apply and the name that a task gives.",
                           name);
        return kNoId;
    }
    if (command.DataSize > kMaxCommandDataBytes)
    {
        Logger::Log::Error("AiRegistry::RegisterCommand: the data '{}' of the command '{}' is {} bytes, and an order "
                           "holds {} bytes at most, so no command is added. Make the struct smaller, or keep the rest "
                           "in a component and give its entity.",
                           command.DataName, name, command.DataSize, kMaxCommandDataBytes);
        return kNoId;
    }
    const bool sizeFits = command.DataKind == AiCommandDataKind::None        ? command.DataSize == 0
                          : command.DataKind == AiCommandDataKind::OrderData ? command.DataSize == sizeof(AiOrderData)
                                                                             : command.DataSize > 0;
    if (!sizeFits)
    {
        Logger::Log::Error("AiRegistry::RegisterCommand: the command '{}' gives {} bytes for the kind of its data, so "
                           "no command is added. Give 0 bytes for no data, {} for AiOrderData, and the size of the "
                           "struct for a struct of the class.",
                           name, command.DataSize, sizeof(AiOrderData));
        return kNoId;
    }
    CommandEntry entry;
    entry.Script = std::move(command);
    return AddCommand("AiRegistry::RegisterCommand", std::move(entry), name);
}

uint16 AiRegistry::AddCommand(const char* caller, CommandEntry entry, std::string_view name)
{
    const ECS::ModuleRegistrationStamp& module = ECS::GetActiveRegistrationModule();
    const uint16 existing = FindName(m_CommandNames, name);
    if (existing != kNoId)
    {
        if (!MayReplace(!m_Commands[existing].IsLoaded(), m_CommandOwners[existing].Current, module))
        {
            const ECS::ModuleRegistrationStamp& owner = m_CommandOwners[existing].Current;
            Logger::Log::Error("{}: the command '{}' is registered{}, so no command is added. {}", caller, name,
                               OwnerText(owner), NameFix("command", owner, module));
            return kNoId;
        }
        m_ReplacedCommands[existing] = std::move(m_Commands[existing]);
        m_CommandOwners[existing] = {module, m_CommandOwners[existing].Current};
        m_Commands[existing] = std::move(entry);
        return existing;
    }
    m_CommandNames.emplace_back(name);
    m_CommandOwners.push_back({module, {}});
    m_ReplacedCommands.emplace_back();
    return Append(m_Commands, std::move(entry));
}

uint16 AiRegistry::FindCommand(std::string_view name) const
{
    const uint16 id = FindName(m_CommandNames, name);
    return id != kNoId && m_Commands[id].IsLoaded() ? id : kNoId;
}

uint16 AiRegistry::AddProgram(AiProgram program)
{
    if (!CheckProgramIndices(program, m_Tasks.size(), m_Inputs.size()) || !CheckCooldownCell(program) ||
        !CheckEntityCells(program) || !CheckOptionTasks("AiRegistry::AddProgram", program))
        return Components::AiAgent::kNoProgram;
    if (m_Programs.size() >= Components::AiAgent::kStateTreeProgramBit)
    {
        Logger::Log::Error("AiRegistry::AddProgram: the registry holds {} utility programs, the most it can hold, so "
                           "the program is not added. Compile each option set once and share its id.",
                           m_Programs.size());
        return Components::AiAgent::kNoProgram;
    }
    m_ProgramRunnable.push_back(IsRunnable(program) ? 1 : 0);
    m_ProgramPending.push_back(0);
    m_ProgramSources.emplace_back();
    return Append(m_Programs, std::move(program));
}

uint16 AiRegistry::CompileProgram(const AiOptionSetData& data)
{
    AiProgram program;
    if (!ResolveProgram("AiRegistry::CompileProgram: the option set", data, program))
        return Components::AiAgent::kNoProgram;
    return AddProgram(std::move(program));
}

uint16 AiRegistry::LoadProgram(SharedPtr<const AiOptionSetAsset> asset)
{
    SharedPtr<const AiOptionSetData> data = asset != nullptr ? asset->GetData() : nullptr;
    if (data == nullptr)
    {
        Logger::Log::Error("AiRegistry::LoadProgram: the asset has no data, so no program is added. Load the asset "
                           "first, and fix the errors its load logged.");
        return Components::AiAgent::kNoProgram;
    }
    const uint16 id = CompileProgram(*data);
    if (id != Components::AiAgent::kNoProgram)
        m_ProgramSources.back() = {std::move(asset), std::move(data)};
    return id;
}

bool AiRegistry::CheckOptionTasks(const char* caller, const AiProgram& program) const
{
    const std::vector<AI::OptionSet::Option>& options = program.Options.Options;
    for (size_t option = 0; option < options.size(); ++option)
    {
        if (FindScriptTask(options[option].Action) != nullptr)
        {
            Logger::Log::Error("{}: option {} runs the C# task '{}'. An option set cannot run a C# task: the result of "
                               "a C# task comes one decision late and is kept in task memory, and an option set gives "
                               "a task no memory. Run the task from a state-tree program, or provide the task from C++ "
                               "(GE_REGISTER_AI_TASK).",
                               caller, option, m_TaskNames[options[option].Action]);
            return false;
        }
        if (const uint16 memory = m_Tasks[options[option].Action].Definition.MemoryCells; memory > 0)
        {
            Logger::Log::Error("{}: option {} runs the task '{}', which keeps {} memory {}, and an option set gives a "
                               "task no memory. Run the task from a state-tree program.",
                               caller, option, m_TaskNames[options[option].Action], memory,
                               memory == 1 ? "cell" : "cells");
            return false;
        }
        const ArgumentList& arguments = m_Tasks[options[option].Action].Arguments;
        if (!arguments.HasRequired)
            continue;
        const auto required = std::find_if(arguments.Arguments.begin(), arguments.Arguments.end(),
                                           [](const NamedArgument& argument) { return !argument.Default.has_value(); });
        Logger::Log::Error("{}: option {} runs the task '{}', whose argument '{}' has no default, and an option set "
                           "gives a task no arguments. Run the task from a state-tree program, or give the argument a "
                           "default where the task is registered.",
                           caller, option, m_TaskNames[options[option].Action], required->Name);
        return false;
    }
    return true;
}

bool AiRegistry::CompileOptionSet(const char* source, const AiOptionSetData& data, AiProgram& out) const
{
    return ResolveProgram(source, data, out) && CheckProgramIndices(out, m_Tasks.size(), m_Inputs.size()) &&
           CheckCooldownCell(out) && CheckEntityCells(out) && CheckOptionTasks(source, out);
}

bool AiRegistry::ResolveProgram(const char* source, const AiOptionSetData& data, AiProgram& out) const
{
    std::vector<uint16> tasks;
    if (!ResolveNames(source, data.TaskNames, GetTaskNames(), m_TaskNames, "task", tasks) ||
        !ResolveNames(source, data.InputNames, GetInputNames(), m_InputNames, "input", out.ColumnInputs))
        return false;
    out.Options = data.Options;
    for (AI::OptionSet::Option& option : out.Options.Options)
        option.Action = tasks[option.Action];
    out.CooldownCell = data.CooldownCell;
    out.EntityCells = data.EntityCells;
    out.StableId = data.StableId;
    return true;
}

uint16 AiRegistry::ReserveProgram(const GUID& stableId, AssetType type)
{
    if (RefuseInBoundCall("AiRegistry::ReserveProgram"))
        return Components::AiAgent::kNoProgram;
    if (stableId.IsNull() || (type != AssetType::AiOptionSet && type != AssetType::AiStateTree))
    {
        Logger::Log::Error("AiRegistry::ReserveProgram: the asset {} of type {} is not an AI program, so no program "
                           "is reserved. Pass the GUID of a .aioptions or a .scribe asset.",
                           stableId.ToString(), AssetTypeToString(type));
        return Components::AiAgent::kNoProgram;
    }
    uint16 id = Components::AiAgent::kNoProgram;
    if (type == AssetType::AiOptionSet && m_Programs.size() < Components::AiAgent::kStateTreeProgramBit)
    {
        m_ProgramRunnable.push_back(0);
        m_ProgramPending.push_back(1);
        m_ProgramSources.emplace_back();
        id = Append(m_Programs, AiProgram{.StableId = stableId});
    }
    else if (type == AssetType::AiStateTree && m_StateTrees.size() < Components::AiAgent::kStateTreeProgramBit - 1)
    {
        m_StateTreeRunnable.push_back(0);
        m_StateTreePending.push_back(1);
        m_StateTreeSources.emplace_back();
        m_StateTrees.push_back(AiStateTreeProgram{.StableId = stableId});
        id = static_cast<uint16>((m_StateTrees.size() - 1) | Components::AiAgent::kStateTreeProgramBit);
    }
    if (id == Components::AiAgent::kNoProgram)
    {
        Logger::Log::Error("AiRegistry::ReserveProgram: the registry holds the most programs of the kind of asset {}, "
                           "so no program is reserved. Name fewer program assets in the loaded scenes.",
                           stableId.ToString());
        return id;
    }
    m_PendingPrograms.push_back(id);
    return id;
}

bool AiRegistry::BindProgram(uint16 id, SharedPtr<const AiOptionSetAsset> asset)
{
    assert(IsProgramPending(id) && (id & Components::AiAgent::kStateTreeProgramBit) == 0 &&
           "AiRegistry::BindProgram: the id is not a pending utility program");
    SharedPtr<const AiOptionSetData> data = asset != nullptr ? asset->GetData() : nullptr;
    if (data == nullptr)
    {
        Logger::Log::Error("AiRegistry::BindProgram: the asset has no data, so program {} stays pending. Load the "
                           "asset first, and fix the errors its load logged.",
                           id);
        return false;
    }
    AiProgram program;
    if (!CompileOptionSet("AiRegistry::BindProgram: the option set", *data, program))
        return false;
    // The id was reserved for its stable id; the scene names the program by it.
    program.StableId = m_Programs[id].StableId;
    m_ProgramRunnable[id] = IsRunnable(program) ? 1 : 0;
    m_Programs[id] = std::move(program);
    m_ProgramSources[id] = {std::move(asset), std::move(data)};
    FinishBind(id);
    return true;
}

bool AiRegistry::BindStateTree(uint16 id, SharedPtr<const AiStateTreeAsset> asset)
{
    assert(IsProgramPending(id) && (id & Components::AiAgent::kStateTreeProgramBit) != 0 &&
           "AiRegistry::BindStateTree: the id is not a pending state-tree program");
    SharedPtr<const AiStateTreeData> data = asset != nullptr ? asset->GetData() : nullptr;
    if (data == nullptr)
    {
        Logger::Log::Error("AiRegistry::BindStateTree: the asset has no data, so program {:#x} stays pending. Load "
                           "the asset first, and fix the errors its load logged.",
                           id);
        return false;
    }
    AiStateTreeProgram program;
    std::vector<LinkedFile> files;
    const FileCompile compile =
        CompileProgramFile("AiRegistry::BindStateTree: the program file", *asset, *data, program, files);
    if (compile == FileCompile::Refused)
        return false;
    const size_t index = id & ~Components::AiAgent::kStateTreeProgramBit;
    m_ProgramFiles.InsertOrAssign(asset->GetGUID(), asset);
    if (compile == FileCompile::WaitsForFiles)
    {
        // The program stays pending, and the loader does not load its asset again: AddProgramFile binds it.
        m_StateTreeSources[index] = {{std::move(asset), nullptr}, {}, true};
        std::erase(m_PendingPrograms, id);
        return true;
    }
    program.StableId = m_StateTrees[index].StableId;
    m_StateTreeRunnable[index] = IsRunnable(program) ? 1 : 0;
    // A pending program has no parameters.
    m_EntityParameterPrograms += program.ParameterIds.empty() ? 0 : 1;
    m_StateTrees[index] = std::move(program);
    m_StateTreeSources[index] = {{std::move(asset), std::move(data)}, std::move(files), false};
    FinishBind(id);
    return true;
}

void AiRegistry::FinishBind(uint16 id)
{
    if ((id & Components::AiAgent::kStateTreeProgramBit) == 0)
        m_ProgramPending[id] = 0;
    else
        m_StateTreePending[id & ~Components::AiAgent::kStateTreeProgramBit] = 0;
    std::erase(m_PendingPrograms, id);
    m_BoundPrograms.push_back(id);
}

bool AiRegistry::IsProgramPending(uint16 id) const
{
    if ((id & Components::AiAgent::kStateTreeProgramBit) == 0)
        return id < m_ProgramPending.size() && m_ProgramPending[id] != 0;
    const size_t index = id & ~Components::AiAgent::kStateTreeProgramBit;
    return id != Components::AiAgent::kNoProgram && index < m_StateTreePending.size() && m_StateTreePending[index] != 0;
}

GUID AiRegistry::GetStableId(uint16 id) const
{
    if (const AiProgram* program = FindProgram(id))
        return program->StableId;
    if (const AiStateTreeProgram* program = FindStateTree(id))
        return program->StableId;
    return {};
}

void AiRegistry::KeepPathInProgram(ECS::EntityHandle entity, Components::AiAgent& agent) const
{
    const AiProgram* program = FindProgram(agent.PathProgram);
    if (program == nullptr || IsProgramPending(agent.PathProgram) || agent.PathDepth == 0 ||
        agent.ActivePath[0] < program->Options.Options.size())
        return;
    Logger::Log::Warning("AiAgent of entity {}: the active option {} is not an option of program {} (stable id {}, {} "
                         "options), so the agent chooses again at its next decision. The program has fewer options "
                         "than when the scene was saved; save the scene again to keep the new choice.",
                         entity.ToString(), agent.ActivePath[0], agent.PathProgram, program->StableId.ToString(),
                         program->Options.Options.size());
    agent.ActivePath[0] = Components::AiAgent::kNoState;
    agent.PathDepth = 0;
}

void AiRegistry::TakeBoundPrograms(uint64 worldId, std::vector<uint16>& out)
{
    out.clear();
    if (m_BoundPrograms.empty())
        return;
    m_CheckedBinds.EraseIf([](uint64 world, uint32)
                           { return !ECS::World::FindLiveEntityHandleEpoch(world).has_value(); });
    // A world at its first AI tick checks every bind: its scene may have loaded before the bind.
    const uint32* found = m_CheckedBinds.Find(worldId);
    const size_t checked = found != nullptr ? *found : 0;
    out.assign(m_BoundPrograms.begin() + static_cast<std::ptrdiff_t>(checked), m_BoundPrograms.end());
    m_CheckedBinds.InsertOrAssign(worldId, static_cast<uint32>(m_BoundPrograms.size()));
}

std::vector<AI::StateTreeCompileError> AiRegistry::CheckStateTreeNames(const AiStateTreeSource& source) const
{
    // A task, a condition, an event or an input that its module removed is not registered: the check uses the
    // lists of the getters.
    const std::vector<std::string> taskNames = GetTaskNames();
    const std::vector<std::string> conditionNames = GetConditionNames();
    const std::vector<std::string> eventNames = GetEventTypeNames();
    const std::vector<std::string> inputNames = GetInputNames();
    NameCheck tasks(source.TaskNames, taskNames, "task", ResolveCheckedNames(source.TaskNames, taskNames));
    NameCheck conditions(source.ConditionNames, conditionNames, "condition", ResolveCheckedNames(source.ConditionNames, conditionNames));
    NameCheck events(source.EventNames, eventNames, "event", ResolveCheckedNames(source.EventNames, eventNames));
    events.Signals = &source;
    for (size_t event = 0; event < events.Known.size(); ++event)
    {
        if (const GUID signal = EventSignal(source, event); !signal.IsNull())
            events.Known[event] = FindSignalNumber(signal) != kNoId;
    }
    NameCheck inputs(source.InputNames, inputNames, "input", ResolveCheckedNames(source.InputNames, inputNames));
    FlatMap<std::string, NameUse> stateNames = CountStateNames(source);
    std::vector<AI::StateTreeCompileError> refusals;
    for (size_t index = 0; index < source.Definition.States.size(); ++index)
    {
        CheckRepeatedName(source, index, stateNames, refusals);
        CheckStateNames(source, index, tasks, conditions, events, inputs, refusals);
    }
    for (NameCheck* check : {&tasks, &conditions, &events, &inputs})
    {
        for (uint16 index = 0; index < check->Names.size(); ++index)
        {
            if (!check->Named[index])
                CheckName(*check, index, "The program", AI::StateTreeCompileError::kNoState,
                          AI::StateTreeCompileItem::Program, 0, refusals);
        }
    }
    return refusals;
}

std::vector<AI::StateTreeCompileError> AiRegistry::CheckStateTreeArguments(const AiStateTreeSource& source) const
{
    return AiArgumentResolver(*this).Check(source);
}

bool AiRegistry::ResolveStateTree(const char* source, const AiStateTreeData& data, std::string_view fileName,
                                  const AiStateTreeLinker* linker, AiStateTreeProgram& out) const
{
    AiStateTreeLinker::Linked linked;
    const bool links = linker != nullptr && AiStateTreeLinker::RunsPrograms(data.Source);
    std::string linkError;
    if (links && !linker->Link({data.StableId, std::string(fileName), &data.Source}, linked, linkError))
    {
        Logger::Log::Error("{}: {}", source, linkError);
        return false;
    }
    // Each file is checked on its own: a state name is its own in its file, and a refusal names the id in the file.
    const size_t fileCount = links ? linked.Files.size() : 1;
    for (size_t file = 0; file < fileCount; ++file)
    {
        if (file > 0 && std::find(linked.Files.begin(), linked.Files.begin() + static_cast<std::ptrdiff_t>(file),
                                  linked.Files[file]) != linked.Files.begin() + static_cast<std::ptrdiff_t>(file))
            continue;
        const AiStateTreeSource& checked = file == 0 ? data.Source : *linker->FindFile(linked.Files[file])->Source;
        std::vector<AI::StateTreeCompileError> refusals = CheckStateTreeNames(checked);
        if (refusals.empty())
            refusals = CheckStateTreeArguments(checked);
        if (!refusals.empty())
        {
            // A refusal in a run file names the outer file first: many programs can run one file.
            const std::string where =
                file == 0 ? std::string() : std::string(fileName) + ": " + linked.FileNames[file] + ": ";
            Logger::Log::Error("{}: {}{}", source, where, refusals.front().Message);
            return false;
        }
    }
    AiStateTreeData linkedData;
    if (links)
    {
        linkedData.Source = std::move(linked.Source);
        linkedData.StableId = data.StableId;
    }
    const AiStateTreeData& resolved = links ? linkedData : data;
    out.Tasks = ResolveCheckedNames(resolved.Source.TaskNames, m_TaskNames);
    out.Events = ResolveCheckedNames(resolved.Source.EventNames, m_EventTypeNames);
    for (size_t event = 0; event < out.Events.size(); ++event)
    {
        if (const GUID signal = EventSignal(resolved.Source, event); !signal.IsNull())
            out.Events[event] = FindSignalNumber(signal);
    }
    out.Inputs = ResolveCheckedNames(resolved.Source.InputNames, m_InputNames);
    out.EntityCells = resolved.Source.EntityCells;
    out.StableId = data.StableId;
    AI::StateTreeCompileError error;
    if (!AiArgumentResolver(*this).Resolve(resolved, out, error))
    {
        Logger::Log::Error("{}: {}", source, error.Message);
        return false;
    }
    FillStateTables(resolved.Source, links ? &linked : nullptr, fileName, out);
    const size_t memory = out.Program.GetTaskMemoryCellCount();
    const size_t cooldowns = out.Program.GetCooldownSlotCount();
    const size_t entityEnd = out.GetEntityCellEnd();
    if (entityEnd + memory + cooldowns > Components::AiCellsLarge::kCount)
    {
        const std::string entities = entityEnd == 0 ? std::string()
                                                    : ", after entity cells up to cell " +
                                                          std::to_string(entityEnd - 1) + " ('entityCells')";
        const std::string share = links ? RunFileMemoryShare(out, linked.FileNames) : std::string();
        Logger::Log::Error("{}: the program needs {} cells of task memory{} and {} cooldowns{}, {} cells in all, but "
                           "the largest cell class (AiCellsLarge) holds {}. Give the tasks of one path fewer memory "
                           "cells (states that are never active together share their memory), use fewer cooldowns, "
                           "or move the entity cells to lower cells.",
                           source, memory, share, cooldowns, entities, entityEnd + memory + cooldowns,
                           Components::AiCellsLarge::kCount);
        return false;
    }
    return true;
}

uint16 AiRegistry::InternStateTree(AiStateTreeProgram program, const char* caller)
{
    if (m_StateTrees.size() >= Components::AiAgent::kStateTreeProgramBit - 1)
    {
        Logger::Log::Error("{}: the registry holds {} state-tree programs, the most it can hold, so the program is not "
                           "added. Compile each program file once and share its id.",
                           caller, m_StateTrees.size());
        return Components::AiAgent::kNoProgram;
    }
    m_StateTreeRunnable.push_back(IsRunnable(program) ? 1 : 0);
    m_StateTreePending.push_back(0);
    m_EntityParameterPrograms += program.ParameterIds.empty() ? 0 : 1;
    m_StateTrees.push_back(std::move(program));
    m_StateTreeSources.emplace_back();
    return static_cast<uint16>((m_StateTrees.size() - 1) | Components::AiAgent::kStateTreeProgramBit);
}

uint16 AiRegistry::CompileStateTree(const AiStateTreeData& data)
{
    const auto runState = std::find_if(data.Source.States.begin(), data.Source.States.end(),
                                       [](const AiStateTreeSource::StateText& text) { return !text.Program.IsNull(); });
    if (runState != data.Source.States.end())
    {
        Logger::Log::Error("AiRegistry::CompileStateTree: {} runs a program file, and a program with no asset has no "
                           "files to run. Load the file as an asset with AiRegistry::LoadStateTree.",
                           StateRefusalName(data.Source, static_cast<size_t>(runState - data.Source.States.begin())));
        return Components::AiAgent::kNoProgram;
    }
    AiStateTreeProgram program;
    if (!ResolveStateTree("AiRegistry::CompileStateTree: the program file", data, {}, nullptr, program))
        return Components::AiAgent::kNoProgram;
    return InternStateTree(std::move(program), "AiRegistry::CompileStateTree");
}

uint16 AiRegistry::LoadStateTree(SharedPtr<const AiStateTreeAsset> asset)
{
    if (RefuseInBoundCall("AiRegistry::LoadStateTree"))
        return Components::AiAgent::kNoProgram;
    SharedPtr<const AiStateTreeData> data = asset != nullptr ? asset->GetData() : nullptr;
    if (data == nullptr)
    {
        Logger::Log::Error("AiRegistry::LoadStateTree: the asset has no data, so no program is added. Load the asset "
                           "first, and fix the errors its load logged.");
        return Components::AiAgent::kNoProgram;
    }
    AiStateTreeProgram program;
    std::vector<LinkedFile> files;
    const FileCompile compile =
        CompileProgramFile("AiRegistry::LoadStateTree: the program file", *asset, *data, program, files);
    if (compile == FileCompile::Refused)
        return Components::AiAgent::kNoProgram;
    m_ProgramFiles.InsertOrAssign(asset->GetGUID(), asset);
    if (compile == FileCompile::WaitsForFiles)
    {
        // AddProgramFile binds the program when the engine's loader has loaded its files.
        const uint16 id = ReserveProgram(data->StableId, AssetType::AiStateTree);
        if (id != Components::AiAgent::kNoProgram)
        {
            const size_t index = id & ~Components::AiAgent::kStateTreeProgramBit;
            m_StateTreeSources[index] = {{std::move(asset), nullptr}, {}, true};
            std::erase(m_PendingPrograms, id);
        }
        return id;
    }
    const uint16 id = InternStateTree(std::move(program), "AiRegistry::LoadStateTree");
    if (id != Components::AiAgent::kNoProgram)
        m_StateTreeSources.back() = {{std::move(asset), std::move(data)}, std::move(files), false};
    return id;
}

AiRegistry::FileCompile AiRegistry::CompileProgramFile(const char* source, const AiStateTreeAsset& asset,
                                                       const AiStateTreeData& data, AiStateTreeProgram& out,
                                                       std::vector<LinkedFile>& outFiles)
{
    outFiles.clear();
    const std::string fileName = ProgramFileName(asset);
    if (!AiStateTreeLinker::RunsPrograms(data.Source))
        return ResolveStateTree(source, data, fileName, nullptr, out) ? FileCompile::Compiled : FileCompile::Refused;
    // The link reads each program file of the registry that has data, as it is now.
    std::vector<AiStateTreeLinker::File> files;
    std::vector<LinkedFile> held;
    for (const auto& [id, file] : m_ProgramFiles)
    {
        if (SharedPtr<const AiStateTreeData> fileData = file->GetData())
        {
            files.push_back({id, ProgramFileName(*file), &fileData->Source});
            held.push_back({file, std::move(fileData)});
        }
    }
    const auto resolve = [this](const GUID& id) { return m_GuidResolve ? m_GuidResolve(id) : id; };
    const AiStateTreeLinker linker(files, resolve);
    std::vector<const AiStateTreeLinker::File*> found;
    std::vector<AiStateTreeLinker::MissingFile> missing;
    linker.FindFiles({data.StableId, fileName, &data.Source}, found, missing);
    // The program follows each file that the link reads, also when the link refuses one of them.
    for (const AiStateTreeLinker::File* file : found)
        outFiles.push_back(held[static_cast<size_t>(file - files.data())]);
    if (missing.empty())
        return ResolveStateTree(source, data, fileName, &linker, out) ? FileCompile::Compiled : FileCompile::Refused;
    // The list of missing files asks the loader for a load: each file of each level is checked before its load.
    for (const AiStateTreeLinker::MissingFile& file : missing)
    {
        if (const std::string refusal = AiArgumentResolver::CheckRunFile(file.User, file.Id, m_AssetLookup);
            !refusal.empty())
        {
            Logger::Log::Error("{}: {}", source, refusal);
            return FileCompile::Refused;
        }
    }
    for (const AiStateTreeLinker::MissingFile& file : missing)
    {
        const auto listed = std::find(m_MissingProgramFiles.begin(), m_MissingProgramFiles.end(), file.Id);
        if (listed == m_MissingProgramFiles.end())
            m_MissingProgramFiles.push_back(file.Id);
    }
    return FileCompile::WaitsForFiles;
}

void AiRegistry::AddProgramFile(SharedPtr<const AiStateTreeAsset> asset)
{
    // The loader's update and the test access call it, never a bound input, condition or task.
    assert(m_BoundCallDepth == 0 && "AiRegistry::AddProgramFile: a bound input, condition or task runs");
    if (asset == nullptr)
        return;
    const GUID file = asset->GetGUID();
    std::erase(m_MissingProgramFiles, file);
    m_ProgramFiles.InsertOrAssign(file, std::move(asset));
    for (size_t index = 0; index < m_StateTreeSources.size(); ++index)
    {
        StateTreeSource& source = m_StateTreeSources[index];
        if (!source.WaitsForFiles)
            continue;
        source.WaitsForFiles = false;
        // A program that runs compiles again at the next AI tick.
        if (m_StateTreePending[index] == 0)
            source.Data = nullptr;
        else
            BindWaitingProgram(index);
    }
}

void AiRegistry::BindWaitingProgram(size_t index)
{
    const uint16 id = static_cast<uint16>(index | Components::AiAgent::kStateTreeProgramBit);
    // A refused program goes back to the loader, which reports it and asks again after a change of the registrations.
    if (!BindStateTree(id, m_StateTreeSources[index].Asset) &&
        std::find(m_PendingPrograms.begin(), m_PendingPrograms.end(), id) == m_PendingPrograms.end())
        m_PendingPrograms.push_back(id);
}

void AiRegistry::ReloadPrograms(uint64 worldId, FunctionRef<void(uint16 id, const AiProgram& oldProgram)> remapOptions,
                               FunctionRef<void(uint16 id, const AiStateTreeProgram& oldProgram)> remapStateTree)
{
    // A world at its first AI tick has no path of a program that an earlier reload replaced.
    const uint32* found = m_RemappedGenerations.Find(worldId);
    const uint32 remapped = found != nullptr ? *found : m_ReloadGeneration;
    CompileReloadedPrograms();
    // The agents of the world run the oldest program of each id that the world did not remap.
    for (size_t index = 0; index < m_RetiredPrograms.size(); ++index)
    {
        const RetiredProgram& retired = m_RetiredPrograms[index];
        const auto sameId = [&retired, remapped](const RetiredProgram& other)
        { return other.Id == retired.Id && other.Generation > remapped; };
        if (retired.Generation <= remapped ||
            std::any_of(m_RetiredPrograms.begin(), m_RetiredPrograms.begin() + index, sameId))
            continue;
        if (const AiProgram* options = std::get_if<AiProgram>(&retired.Program))
            remapOptions(retired.Id, *options);
        else
            remapStateTree(retired.Id, std::get<AiStateTreeProgram>(retired.Program));
    }
    m_RemappedGenerations.InsertOrAssign(worldId, m_ReloadGeneration);
    FreeRetiredPrograms();
}

void AiRegistry::CompileReloadedPrograms()
{
    for (size_t id = 0; id < m_Programs.size(); ++id)
    {
        AssetSource<AiOptionSetData>& source = m_ProgramSources[id];
        if (source.Asset == nullptr)
            continue;
        SharedPtr<const AiOptionSetData> data = source.Asset->GetData();
        if (data == nullptr || data == source.Data)
            continue;
        // The source keeps the data, so a refused file is reported once and its address is not used again.
        source.Data = data;
        AiProgram program;
        if (!CompileOptionSet("AiRegistry::ReloadPrograms: the reloaded option set", *data, program))
            continue;
        program.StableId = m_Programs[id].StableId;
        std::swap(m_Programs[id], program);
        m_ProgramRunnable[id] = IsRunnable(m_Programs[id]) ? 1 : 0;
        m_RetiredPrograms.push_back({static_cast<uint16>(id), ++m_ReloadGeneration, std::move(program)});
    }
    for (size_t index = 0; index < m_StateTrees.size(); ++index)
    {
        StateTreeSource& source = m_StateTreeSources[index];
        // A pending program that waits for its files binds in AddProgramFile.
        if (source.Asset == nullptr || m_StateTreePending[index] != 0)
            continue;
        SharedPtr<const AiStateTreeData> data = source.Asset->GetData();
        const auto changed = [](const LinkedFile& file) { return file.Asset->GetData() != file.Data; };
        if (data == nullptr || (data == source.Data && std::none_of(source.Files.begin(), source.Files.end(), changed)))
            continue;
        // The source keeps the data of each file, so a refused file is reported once and its address is not used
        // again.
        source.Data = data;
        AiStateTreeProgram program;
        std::vector<LinkedFile> files;
        const FileCompile compile = CompileProgramFile("AiRegistry::ReloadPrograms: the reloaded program file",
                                                       *source.Asset, *data, program, files);
        source.Files = std::move(files);
        source.WaitsForFiles = compile == FileCompile::WaitsForFiles;
        if (compile != FileCompile::Compiled)
            continue;
        std::swap(m_StateTrees[index], program);
        m_EntityParameterPrograms += m_StateTrees[index].ParameterIds.empty() ? 0 : 1;
        m_EntityParameterPrograms -= program.ParameterIds.empty() ? 0 : 1;
        m_StateTreeRunnable[index] = IsRunnable(m_StateTrees[index]) ? 1 : 0;
        m_RetiredPrograms.push_back({static_cast<uint16>(index | Components::AiAgent::kStateTreeProgramBit),
                                     ++m_ReloadGeneration, std::move(program)});
    }
}

void AiRegistry::FreeRetiredPrograms()
{
    m_RemappedGenerations.EraseIf([](uint64 worldId, uint32)
                                  { return !ECS::World::FindLiveEntityHandleEpoch(worldId).has_value(); });
    if (m_RetiredPrograms.empty())
        return;
    uint32 oldest = m_ReloadGeneration;
    m_RemappedGenerations.ForEach([&oldest](uint64, uint32 generation) { oldest = std::min(oldest, generation); });
    std::erase_if(m_RetiredPrograms, [oldest](const RetiredProgram& retired)
                  { return retired.Generation <= oldest; });
}

const AiStateTreeProgram* AiRegistry::FindStateTree(uint16 id) const
{
    if (id == Components::AiAgent::kNoProgram || (id & Components::AiAgent::kStateTreeProgramBit) == 0)
        return nullptr;
    const size_t index = id & ~Components::AiAgent::kStateTreeProgramBit;
    return index < m_StateTrees.size() ? &m_StateTrees[index] : nullptr;
}

bool AiRegistry::IsProgramRunnable(uint16 id) const
{
    if ((id & Components::AiAgent::kStateTreeProgramBit) == 0)
        return m_ProgramRunnable[id] != 0;
    return m_StateTreeRunnable[id & ~Components::AiAgent::kStateTreeProgramBit] != 0;
}

template <typename T>
void AiRegistry::PurgeTable(std::vector<T>& values, std::vector<EntryOwner>& owners,
                            std::type_identity_t<std::vector<T>>* replaced, std::string_view moduleId,
                            uint64 generation)
{
    for (size_t id = 0; id < values.size(); ++id)
    {
        EntryOwner& owner = owners[id];
        if (!owner.Current.Matches(moduleId, generation))
            continue;
        // An entry that replaced none restores the empty value, which removes it.
        values[id] = replaced != nullptr ? std::exchange((*replaced)[id], T{}) : T{};
        owner = {owner.Replaced, {}};
    }
}

bool AiRegistry::IsRetired(const ECS::ModuleRegistrationStamp& stamp, std::string_view moduleId, uint64 generation,
                           RetireScope scope)
{
    return scope == RetireScope::OlderGenerations ? IsOlderGeneration(stamp, moduleId, generation)
                                                  : stamp.Matches(moduleId, generation);
}

template <typename T>
std::vector<uint16> AiRegistry::RetireTable(std::vector<T>& values, std::vector<EntryOwner>& owners,
                                            std::type_identity_t<std::vector<T>>* replaced,
                                            std::string_view moduleId, uint64 generation, RetireScope scope)
{
    std::vector<uint16> retired;
    for (size_t id = 0; id < values.size(); ++id)
    {
        EntryOwner& owner = owners[id];
        if (IsRetired(owner.Replaced, moduleId, generation, scope))
        {
            if (replaced != nullptr)
                (*replaced)[id] = T{};
            owner.Replaced = {};
        }
        if (!IsRetired(owner.Current, moduleId, generation, scope))
            continue;
        // One load ends while an older load that it replaced stays open: the older load's entry comes back.
        if (scope == RetireScope::OneGeneration && replaced != nullptr && owner.Replaced.IsSet())
        {
            values[id] = std::exchange((*replaced)[id], T{});
            owner = {owner.Replaced, {}};
            continue;
        }
        values[id] = T{};
        owner.Current = {};
        retired.push_back(static_cast<uint16>(id));
    }
    return retired;
}

void AiRegistry::PurgeModuleRegistrations(std::string_view moduleId, uint64 generation)
{
    if (moduleId.empty())
        return;
    PurgeTable(m_Inputs, m_InputOwners, &m_ReplacedInputs, moduleId, generation);
    PurgeTable(m_Conditions, m_ConditionOwners, &m_ReplacedConditions, moduleId, generation);
    PurgeTable(m_EventTypes, m_EventTypeOwners, &m_ReplacedEventTypes, moduleId, generation);
    PurgeTable(m_Tasks, m_TaskOwners, &m_ReplacedTasks, moduleId, generation);
    PurgeTable(m_Sensors, m_SensorOwners, nullptr, moduleId, generation);
    PurgeTable(m_Commands, m_CommandOwners, &m_ReplacedCommands, moduleId, generation);
    ++m_Version;
    RefreshRunnablePrograms();
}

void AiRegistry::RetireSupersededModuleRegistrations(std::string_view moduleId, uint64 currentGeneration)
{
    Retire(moduleId, currentGeneration, RetireScope::OlderGenerations);
}

bool AiRegistry::RetireModuleLoad(std::string_view moduleId, uint64 generation)
{
    if (RefuseInBoundCall("AiRegistry::RetireModuleLoad"))
        return false;
    Retire(moduleId, generation, RetireScope::OneGeneration);
    return true;
}

void AiRegistry::Retire(std::string_view moduleId, uint64 generation, RetireScope scope)
{
    if (moduleId.empty())
        return;
    std::vector<std::string> removed;
    AppendKindNames("input", m_InputNames,
                    RetireTable(m_Inputs, m_InputOwners, &m_ReplacedInputs, moduleId, generation, scope), removed);
    AppendKindNames("condition", m_ConditionNames,
                    RetireTable(m_Conditions, m_ConditionOwners, &m_ReplacedConditions, moduleId, generation, scope),
                    removed);
    AppendKindNames("event", m_EventTypeNames,
                    RetireTable(m_EventTypes, m_EventTypeOwners, &m_ReplacedEventTypes, moduleId, generation, scope),
                    removed);
    AppendKindNames("task", m_TaskNames,
                    RetireTable(m_Tasks, m_TaskOwners, &m_ReplacedTasks, moduleId, generation, scope), removed);
    RetireTable(m_Sensors, m_SensorOwners, nullptr, moduleId, generation, scope);
    AppendKindNames("command", m_CommandNames,
                    RetireTable(m_Commands, m_CommandOwners, &m_ReplacedCommands, moduleId, generation, scope),
                    removed);
    if (!removed.empty())
        Logger::Log::Warning("AiRegistry: these names of {} are not registered now: {}. A program that uses one of "
                             "them does not run, and a task that gives one of these commands gets false, until the "
                             "code registers the name again.",
                             ModuleText(moduleId), JoinNames(removed));
    ++m_Version;
    RefreshRunnablePrograms();
}

bool AiRegistry::RefuseInBoundCall(const char* caller) const
{
    if (m_BoundCallDepth == 0)
        return false;
    Logger::Log::Error("{}: an AI input, condition or task of script code runs, and it only reads, so the AI programs "
                       "and names do not change. Set a program or register a name in a system, outside the AI's decide.",
                       caller);
    return true;
}

bool AiRegistry::IsRunnable(const AiProgram& program) const
{
    for (const AI::OptionSet::Option& option : program.Options.Options)
    {
        const TaskEntry& task = m_Tasks[option.Action];
        if (task.Definition.Tick == nullptr || task.Arguments.HasRequired || task.Definition.MemoryCells > 0)
            return false;
    }
    for (const uint16 input : program.ColumnInputs)
    {
        if (!m_Inputs[input].IsLoaded())
            return false;
    }
    return true;
}

bool AiRegistry::IsRunnable(const AiStateTreeProgram& program) const
{
    const auto removedTask = [this](uint16 task) { return !m_Tasks[task].IsLoaded(); };
    const auto removedCondition = [this](uint16 condition) { return !m_Conditions[condition].IsLoaded(); };
    const auto removedEvent = [this](uint16 event)
    { return IsSignalType(event) ? !IsSignalInList(event) : m_EventTypes[event] == 0; };
    const auto removedInput = [this](uint16 input) { return !m_Inputs[input].IsLoaded(); };
    return std::none_of(program.Tasks.begin(), program.Tasks.end(), removedTask) &&
           std::none_of(program.Conditions.begin(), program.Conditions.end(), removedCondition) &&
           std::none_of(program.Events.begin(), program.Events.end(), removedEvent) &&
           std::none_of(program.Inputs.begin(), program.Inputs.end(), removedInput) && HasCurrentArguments(program);
}

bool AiRegistry::HasCurrentArguments(const AiStateTreeProgram& program) const
{
    for (size_t kind = 0; kind < program.Tasks.size(); ++kind)
    {
        const TaskEntry& task = m_Tasks[program.Tasks[kind]];
        if (task.IsLoaded() && program.TaskStamps[kind] != task.Arguments.Stamp)
            return false;
    }
    for (size_t condition = 0; condition < program.Conditions.size(); ++condition)
    {
        const ConditionEntry& entry = m_Conditions[program.Conditions[condition]];
        if (entry.IsLoaded() && program.ConditionStamps[condition] != entry.Arguments.Stamp)
            return false;
    }
    return true;
}

AiArguments AiRegistry::TaskArgumentsOf(const AiStateTreeProgram& program, uint32 task, uint16 kind) const
{
    const uint16 id = program.Tasks[kind];
    if (program.TaskStamps[kind] != m_Tasks[id].Arguments.Stamp)
        return GetTaskDefaults(id);
    const AiStateTreeProgram::ArgumentRange range = program.TaskArguments[task];
    return AiArguments(std::span(program.Arguments).subspan(range.First, range.Count));
}

void AiRegistry::RefreshRunnablePrograms()
{
    for (size_t id = 0; id < m_Programs.size(); ++id)
        m_ProgramRunnable[id] = m_ProgramPending[id] == 0 && IsRunnable(m_Programs[id]) ? 1 : 0;
    for (size_t index = 0; index < m_StateTrees.size(); ++index)
    {
        m_StateTreeRunnable[index] = m_StateTreePending[index] == 0 && IsRunnable(m_StateTrees[index]) ? 1 : 0;
        // A program of an asset that was compiled for other arguments compiles again at the next AI tick.
        if (m_StateTreeSources[index].Asset != nullptr && !HasCurrentArguments(m_StateTrees[index]))
            m_StateTreeSources[index].Data = nullptr;
    }
}

} // namespace GameEngine::AIECS
