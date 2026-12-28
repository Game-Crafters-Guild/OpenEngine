#include "Panels/Scribe/ScribeDocument.h"

#include "AI/StateTree/StateTreeDefinition.h"
#include "AI/StateTree/StateTreeProgram.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "Assets/AssetManager.h"
#include "Core/Engine.h"
#include "Editor/Shortcuts/EditorShortcuts.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Panels/Scribe/ScribeEditCommand.h"
#include "Types/FlatMap.h"
#include "Types/FormatNumber.h"
#include "Types/StringUtils.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <iterator>
#include <span>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
using Row = ScribeOutlineRow;

// The text of a transition row whose target is not in the program. The file does not keep the name of a removed
// state, so the row cannot name it.
constexpr const char* kMissingTargetText = "a missing state";

// The shortcut catalog entry of the editor's Undo (EditorShortcuts.cpp).
constexpr const char* kUndoShortcutGroup = "Global";
constexpr const char* kUndoShortcut = "Undo";

// The refusal of such a row after the row's path, with the binding of Undo when it has one.
std::string MissingTargetCause()
{
    return "this transition goes to a state that is not in the program. If you removed the state, undo the removal" +
           ScribeDocument::UndoBindingInParentheses() +
           ". If not, set the transition's target to a state of this program in the program file (.scribe).";
}

std::string NameAt(const std::vector<std::string>& names, uint16 index)
{
    return index < names.size() ? names[index] : std::string("(none)");
}

// How a state chooses its active child, as a verb phrase after the state's name.
const char* PolicyText(AI::StateTreePolicy policy)
{
    switch (policy)
    {
    case AI::StateTreePolicy::First: return "picks the first child";
    case AI::StateTreePolicy::Sequence: return "runs children in order";
    case AI::StateTreePolicy::Random: return "picks a random child";
    case AI::StateTreePolicy::Utility: return "picks the child with the best score";
    }
    return "picks the first child";
}

bool HasChildren(const AI::StateTreeDefinition& definition, uint32 id)
{
    for (const AI::StateTreeDefinition::State& state : definition.States)
        if (state.ParentId == id)
            return true;
    return false;
}

const char* CompletionText(AI::StateTreeCompletion completion)
{
    switch (completion)
    {
    case AI::StateTreeCompletion::Any: return "on completion";
    case AI::StateTreeCompletion::Succeeded: return "on success";
    case AI::StateTreeCompletion::Failed: return "on failure";
    }
    return "on completion";
}

std::string TriggerText(const AIECS::AiStateTreeSource& source, const AI::StateTreeDefinition::Transition& transition)
{
    switch (transition.Trigger)
    {
    case AI::StateTreeTrigger::Condition: return "when " + NameAt(source.ConditionNames, transition.Condition);
    case AI::StateTreeTrigger::Completion: return CompletionText(transition.On);
    case AI::StateTreeTrigger::Timeout: return "after " + std::to_string(transition.TimeoutTicks) + " ticks";
    case AI::StateTreeTrigger::Event:
        if (const GUID signal = AIECS::EventSignal(source, transition.Event); !signal.IsNull())
            return "on signal " + signal.ToString();
        return "on event " + NameAt(source.EventNames, transition.Event);
    }
    return {};
}

// The Utility parent of `state` and the index of the option that scores the state. False when the parent is not
// a Utility state or has no option for the state. A parent comes before its children in the definition.
bool FindOptionIndex(const AI::StateTreeDefinition& definition, uint16 state, uint16& outParent, uint16& outOption)
{
    if (state >= definition.States.size())
        return false;
    const uint32 parentId = definition.States[state].ParentId;
    outParent = Row::kNoState;
    uint16 option = 0;
    for (uint16 index = 0; index < state; ++index)
    {
        if (definition.States[index].Id == parentId)
            outParent = index;
        else if (definition.States[index].ParentId == parentId)
            ++option;
    }
    if (outParent == Row::kNoState)
        return false;
    const AI::StateTreeDefinition::State& parent = definition.States[outParent];
    if (parent.Policy != AI::StateTreePolicy::Utility || option >= parent.Utility.Options.size())
        return false;
    outOption = option;
    return true;
}

// The index of child `child` of state `parent`, in the children's order; kNoState when there is no such child.
uint16 ChildAt(const AI::StateTreeDefinition& definition, uint16 parent, uint16 child)
{
    uint16 seen = 0;
    for (uint16 index = static_cast<uint16>(parent + 1); index < definition.States.size(); ++index)
        if (definition.States[index].ParentId == definition.States[parent].Id && seen++ == child)
            return index;
    return Row::kNoState;
}

// The detail of an option's state row: its rank, which decides first, then its weight.
std::string OptionText(const AI::OptionSet::Option& option)
{
    return "rank " + std::to_string(option.Rank) + ", weight " + FormatFloat(option.Weight);
}

using NamedInput = AIECS::AiRegistry::NamedInput;

// The registered input with the name `name`; null when no loaded code registers it.
const NamedInput* FindNamedInput(const std::vector<NamedInput>& inputs, std::string_view name)
{
    const auto found =
        std::find_if(inputs.begin(), inputs.end(), [name](const NamedInput& input) { return input.Name == name; });
    return found == inputs.end() ? nullptr : &*found;
}

// The words of an input row: the caption that the game registers, or the name when the game gives no caption.
std::string InputCaption(const NamedInput* input, const std::string& name)
{
    return input && !input->Caption.empty() ? input->Caption : name;
}

// The unit that the game registers for an input; empty for an input with no unit or no registration.
std::string InputUnit(const NamedInput* input)
{
    return input ? input->Unit : std::string();
}

void AddConsiderationRows(const AIECS::AiStateTreeSource& source, const std::vector<NamedInput>& inputs, uint16 state,
                          uint8 depth, std::vector<Row>& rows)
{
    uint16 parent = Row::kNoState;
    uint16 option = 0;
    if (!FindOptionIndex(source.Definition, state, parent, option))
        return;
    const AI::OptionSet& options = source.Definition.States[parent].Utility;
    const AI::OptionSet::Option& scored = options.Options[option];
    for (uint16 index = 0; index < scored.ConsiderationCount; ++index)
    {
        const uint32 at = scored.FirstConsideration + index;
        const AI::OptionSet::Consideration& consideration = options.Considerations[at];
        const AIECS::AiStateTreeSource::Curve& curve = source.States[parent].Curves[at];
        const std::string name = NameAt(source.InputNames, consideration.Column);
        const NamedInput* input = FindNamedInput(inputs, name);
        const std::string unit = InputUnit(input);
        // A Minimum above the Maximum is a valid range: the curve starts at the higher input value.
        const char* to = consideration.Min > consideration.Max ? " down to " : " to ";
        rows.push_back({Row::Kind::Consideration, state, index, depth, InputCaption(input, name),
                        FormatFloat(consideration.Min) + to + FormatFloat(consideration.Max) +
                            (unit.empty() ? "" : " " + unit) + ", " + ScribeDocument::CurveWord(curve.Preset),
                        name});
    }
}

void AddStateRows(const AIECS::AiStateTreeSource& source, const std::vector<NamedInput>& inputs,
                  const FlatMap<uint32, uint16>& indexOfId, std::vector<uint8>& depths, uint16 state,
                  std::vector<Row>& rows)
{
    const AI::StateTreeDefinition::State& definition = source.Definition.States[state];
    const uint16* parent = indexOfId.Find(definition.ParentId);
    depths[state] = parent ? static_cast<uint8>(depths[*parent] + 1) : 0;
    const uint8 depth = depths[state];

    std::string detail = HasChildren(source.Definition, definition.Id) ? PolicyText(definition.Policy) : "";
    uint16 utility = Row::kNoState;
    uint16 option = 0;
    const bool isOption = FindOptionIndex(source.Definition, state, utility, option);
    if (isOption)
        detail += (detail.empty() ? "" : "; ") + OptionText(source.Definition.States[utility].Utility.Options[option]);
    rows.push_back({Row::Kind::State, state, 0, depth, AIECS::StateTitle(source, state), std::move(detail), {}});
    rows.back().IsOption = isOption;
    if (definition.EnterCondition != AI::kStateTreeNone)
        rows.push_back({Row::Kind::EnterCondition, state, 0, static_cast<uint8>(depth + 1),
                        NameAt(source.ConditionNames, definition.EnterCondition), {}, {}});
    AddConsiderationRows(source, inputs, state, static_cast<uint8>(depth + 1), rows);
    for (uint16 task = 0; task < definition.Tasks.size(); ++task)
        rows.push_back({Row::Kind::Task, state, task, static_cast<uint8>(depth + 1),
                        NameAt(source.TaskNames, definition.Tasks[task]), {}, {}});
    for (uint16 index = 0; index < definition.Transitions.size(); ++index)
    {
        const AI::StateTreeDefinition::Transition& transition = definition.Transitions[index];
        const uint16* target = indexOfId.Find(transition.TargetId);
        rows.push_back({Row::Kind::Transition, state, index, static_cast<uint8>(depth + 1),
                        target ? AIECS::StateTitle(source, *target) : kMissingTargetText,
                        TriggerText(source, transition), {}});
        rows.back().MissingTarget = target == nullptr;
    }
}

// The heading of a group of the program's names, then one row per name. `inputs` gives the caption and the unit of
// each input; null for a group of event names.
void AddNameGroup(const char* heading, const std::vector<std::string>& names, const std::vector<NamedInput>* inputs,
                  std::vector<Row>& rows)
{
    rows.push_back({Row::Kind::Group, Row::kNoState, 0, 0, heading, std::to_string(names.size()), {}});
    for (uint16 index = 0; index < names.size(); ++index)
    {
        const NamedInput* input = inputs ? FindNamedInput(*inputs, names[index]) : nullptr;
        rows.push_back(
            {Row::Kind::Name, Row::kNoState, index, 1, InputCaption(input, names[index]), InputUnit(input), names[index]});
    }
}

// Gives each signal of the Events group, whose rows start at `first`, the text "signal <id>". Its Identifier stays
// empty: the registry, not the event names, checks a signal.
void NameSignalRows(const AIECS::AiStateTreeSource& source, size_t first, std::vector<Row>& rows)
{
    for (size_t event = 0; event < source.EventNames.size(); ++event)
        if (const GUID signal = AIECS::EventSignal(source, event); !signal.IsNull())
            rows[first + event].Text = "signal " + signal.ToString();
}

// Puts `refusal` on `row`. The refusal names no path of the row, so the notice under the heading shows it whole.
void HoldRefusal(Row& row, const std::string& refusal)
{
    row.Refusal = refusal;
    row.Reason = refusal;
}

// True when `row`, a row of the refusal's state, is the row that the refusal names.
bool HoldsRefusal(const Row& row, const AI::StateTreeCompileError& refusal)
{
    switch (refusal.Item)
    {
    case AI::StateTreeCompileItem::EnterCondition: return row.RowKind == Row::Kind::EnterCondition;
    case AI::StateTreeCompileItem::Task: return row.RowKind == Row::Kind::Task && row.Item == refusal.ItemIndex;
    case AI::StateTreeCompileItem::Transition:
        return row.RowKind == Row::Kind::Transition && row.Item == refusal.ItemIndex;
    case AI::StateTreeCompileItem::Program: return false;
    case AI::StateTreeCompileItem::State:
    case AI::StateTreeCompileItem::Modifier:
    case AI::StateTreeCompileItem::Option: return row.RowKind == Row::Kind::State;
    }
    return false;
}

// The names that the registry gives, for the fix of a name refusal.
struct RegisteredNames
{
    std::vector<std::string> Inputs;
    std::vector<std::string> Conditions;
    std::vector<std::string> Events;
};

// A name that no module registers. Field names the panel's field that chooses the name; null when no field does.
// Kind is null when the refusal names no single name of its state.
struct UnregisteredName
{
    const char* Kind = nullptr;
    std::string Name;
    const char* Field = nullptr;
    // True when the registry gives at least one name of this kind, so that the field has a name to choose.
    bool KindRegistered = false;
};

// The name that a name refusal of `state` names.
UnregisteredName NamedName(const AIECS::AiStateTreeSource& source, uint16 state,
                           const AI::StateTreeCompileError& refusal, const RegisteredNames& registered)
{
    const AI::StateTreeDefinition::State& definition = source.Definition.States[state];
    const uint16 item = refusal.ItemIndex;
    switch (refusal.Item)
    {
    case AI::StateTreeCompileItem::EnterCondition:
        return {"condition", NameAt(source.ConditionNames, definition.EnterCondition), "Enter if",
                !registered.Conditions.empty()};
    case AI::StateTreeCompileItem::Task:
        if (item < definition.Tasks.size())
            return {"task", NameAt(source.TaskNames, definition.Tasks[item]), nullptr, false};
        break;
    case AI::StateTreeCompileItem::Transition:
    {
        if (item >= definition.Transitions.size())
            break;
        const AI::StateTreeDefinition::Transition& transition = definition.Transitions[item];
        if (transition.Trigger != AI::StateTreeTrigger::Event)
            return {"condition", NameAt(source.ConditionNames, transition.Condition), nullptr, false};
        // A signal is not a registered name: the registry's own refusal of a signal row names its fix.
        if (!AIECS::EventSignal(source, transition.Event).IsNull())
            return {};
        return {"event", NameAt(source.EventNames, transition.Event), "Event", !registered.Events.empty()};
    }
    case AI::StateTreeCompileItem::Modifier:
        if (item < definition.Modifiers.size())
            return {"condition", NameAt(source.ConditionNames, definition.Modifiers[item].Condition), nullptr, false};
        break;
    case AI::StateTreeCompileItem::Program:
    case AI::StateTreeCompileItem::State:
    case AI::StateTreeCompileItem::Option: break;
    }
    return {};
}

// The row as a path: the title of the state that holds it, then the row's kind word and its name
// ("Attack > Consider Morale"). The state that holds an option's row is its Utility parent. A row of no state, such as
// a name of the Inputs group, is its name alone.
std::string RowPath(const AIECS::AiStateTreeSource& source, const Row& row)
{
    const std::string kindWord = ScribeDocument::KindWord(row);
    const std::string title = kindWord.empty() ? row.Text : kindWord + " " + row.Text;
    uint16 holder = row.State;
    uint16 option = 0;
    if (row.State == Row::kNoState ||
        (row.RowKind == Row::Kind::State && !FindOptionIndex(source.Definition, row.State, holder, option)))
        return title;
    return AIECS::StateTitle(source, holder) + " > " + title;
}

// The cause of a refusal of the name `name` of `kind`, after "The game does not register" (" the input 'Morale'. ").
std::string UnregisteredWhat(std::string_view kind, std::string_view name)
{
    return " the " + std::string(kind) + " '" + std::string(name) + "'. ";
}

// The end of the programmer's fix for a name of `kind` ("input", "condition", "event" or "task"), after "register
// it": the GameSDK macro and when the row clears. It is true when no code ever registered the name and when a
// reload removed it.
std::string RegistrationFix(std::string_view kind)
{
    return " in the game's code with " + std::string(AIECS::RegistrationMacro(kind)) +
           "; the row is accepted when the code reloads.";
}

// Puts the refusal of `name` on `row`: the row, the cause, the designer's fix in the field that chooses the name,
// then the programmer's fix.
void HoldUnregisteredName(const AIECS::AiStateTreeSource& source, const UnregisteredName& name, Row& row)
{
    const std::string kind = name.Kind;
    const std::string what = UnregisteredWhat(kind, name.Name);
    std::string fix;
    if (!name.Field)
        fix = "Remove the " + kind + " from the program file, or register it" + RegistrationFix(kind);
    else if (!name.KindRegistered)
        fix = "Register it" + RegistrationFix(kind);
    else
        fix = "Choose another " + kind + " in " + name.Field + ", or register it" + RegistrationFix(kind);
    row.Refusal = RowPath(source, row) + ": the game does not register" + what + fix;
    row.Reason = "The game does not register" + what + fix;
    row.UnregisteredKind = name.Kind;
    row.UnregisteredName = name.Name;
}

// The rows of the outline and where the rows of each state are: the rows of state s are
// [StateRows[s], StateRows[s + 1]), and the first of them is the state's row.
struct RefusalPlacement
{
    const AIECS::AiStateTreeSource& Source;
    const FlatMap<uint32, uint16>& IndexOfId;
    const std::vector<size_t>& StateRows;
    std::vector<Row>& Rows;
    // The rows of the refusals that name no state; they go at the top of the outline.
    std::vector<Row> ProgramRows;

    std::span<Row> RowsOf(uint16 state) const
    {
        return std::span<Row>(Rows).subspan(StateRows[state], StateRows[state + 1] - StateRows[state]);
    }
};

// Puts a refusal of option `refusal.ItemIndex` of the Utility state `utility` on the row of the option's state.
// A name refusal goes on the first consideration of the option whose input is not registered and that holds no
// refusal. False when the Utility state has no child for the option.
bool LocateOptionRefusal(RefusalPlacement& placement, uint16 utility, const AI::StateTreeCompileError& refusal,
                         const RegisteredNames* registered)
{
    const uint16 child = ChildAt(placement.Source.Definition, utility, refusal.ItemIndex);
    if (child == Row::kNoState)
        return false;
    const std::span<Row> rows = placement.RowsOf(child);
    if (registered)
        for (Row& row : rows)
            if (row.RowKind == Row::Kind::Consideration && row.Refusal.empty() &&
                std::find(registered->Inputs.begin(), registered->Inputs.end(), row.Identifier) ==
                    registered->Inputs.end())
            {
                HoldUnregisteredName(placement.Source, {"input", row.Identifier, "Input", !registered->Inputs.empty()},
                                     row);
                return true;
            }
    if (rows.front().Refusal.empty())
        HoldRefusal(rows.front(), refusal.Message);
    return true;
}

// Puts the refusal on the row it names: the state row when the state has no row for the item, and a program row
// when it names no state. A row that holds a refusal keeps it. `registered` is null for the compile refusal, and
// gives the registered names for a name refusal.
void LocateRefusal(RefusalPlacement& placement, const AI::StateTreeCompileError& refusal,
                   const RegisteredNames* registered)
{
    const uint16* found = placement.IndexOfId.Find(refusal.StateId);
    if (!found)
    {
        placement.ProgramRows.push_back(Row{Row::Kind::Program, Row::kNoState, 0, 0, "Program"});
        HoldRefusal(placement.ProgramRows.back(), refusal.Message);
        return;
    }
    const uint16 state = *found;
    if (refusal.Item == AI::StateTreeCompileItem::Option && LocateOptionRefusal(placement, state, refusal, registered))
        return;
    const std::span<Row> rows = placement.RowsOf(state);
    const auto named = std::find_if(rows.begin(), rows.end(), [&refusal](const Row& row)
                                    { return row.Refusal.empty() && HoldsRefusal(row, refusal); });
    Row& holder = named != rows.end() ? *named : rows.front();
    if (!holder.Refusal.empty())
        return;
    const UnregisteredName name =
        registered ? NamedName(placement.Source, state, refusal, *registered) : UnregisteredName{};
    if (name.Kind)
        HoldUnregisteredName(placement.Source, name, holder);
    else
        HoldRefusal(holder, refusal.Message);
}

// Puts a refusal of a repeated state name on the row of each state with that name. The registry gives the
// refusal once, on the second state. A row that holds a refusal keeps it.
void LocateNameRefusal(RefusalPlacement& placement, const AI::StateTreeCompileError& refusal)
{
    const uint16* named = placement.IndexOfId.Find(refusal.StateId);
    if (!named || *named >= placement.Source.States.size())
    {
        LocateRefusal(placement, refusal, nullptr);
        return;
    }
    const std::string& name = placement.Source.States[*named].Name;
    for (uint16 state = 0; state < placement.Source.States.size(); ++state)
    {
        Row& row = placement.Rows[placement.StateRows[state]];
        if (row.Refusal.empty() && placement.Source.States[state].Name == name)
            HoldRefusal(row, refusal.Message);
    }
}

// A group of the program's names at the end of the outline: the rows [First, End) and the rows that use a name.
struct NameGroup
{
    const char* Kind;
    // The rows that use a name of the group, after "on each" ("consideration that reads it").
    const char* Users;
    size_t First;
    size_t End;
};

// Marks each row of `group` whose name no loaded code registers. A signal's row has no name (NameSignalRows).
void MarkUnregisteredNames(const NameGroup& group, const std::vector<std::string>& registered, std::vector<Row>& rows)
{
    const std::string kind = group.Kind;
    for (size_t index = group.First; index < group.End; ++index)
    {
        Row& row = rows[index];
        if (row.Identifier.empty() ||
            std::find(registered.begin(), registered.end(), row.Identifier) != registered.end())
            continue;
        HoldRefusal(row, "The game does not register" + UnregisteredWhat(kind, row.Identifier) +
                             (registered.empty()
                                  ? "Register it"
                                  : "Choose another " + kind + " on each " + group.Users + ", or register it") +
                             RegistrationFix(kind));
        row.UnregisteredKind = group.Kind;
        row.UnregisteredName = row.Identifier;
    }
}

// Puts a refusal with the panel's fix on each transition row whose target is not in the program. The compile names
// only the first such transition, with the fix for the file. A row that holds another refusal keeps it.
void MarkMissingTargets(const AIECS::AiStateTreeSource& source, const FlatMap<uint32, uint16>& indexOfId,
                        const std::string& compileRefusal, std::vector<Row>& rows)
{
    for (Row& row : rows)
    {
        if (row.RowKind != Row::Kind::Transition)
            continue;
        const uint32 target = source.Definition.States[row.State].Transitions[row.Item].TargetId;
        if (indexOfId.Find(target) || (!row.Refusal.empty() && row.Reason != compileRefusal))
            continue;
        const std::string cause = MissingTargetCause();
        row.Refusal = RowPath(source, row) + ": " + cause;
        row.Reason = CapitalizeFirstAscii(cause);
    }
}

// The index after the last state under `state`. The states are depth first, so the states under it follow it.
uint16 SubtreeEnd(const AI::StateTreeDefinition& definition, uint16 state)
{
    std::vector<uint32> subtree{definition.States[state].Id};
    uint16 end = static_cast<uint16>(state + 1);
    for (; end < definition.States.size(); ++end)
    {
        if (std::find(subtree.begin(), subtree.end(), definition.States[end].ParentId) == subtree.end())
            break;
        subtree.push_back(definition.States[end].Id);
    }
    return end;
}

// The number of states above `state`: 0 for the root. A parent comes before its children in the definition.
uint8 DepthOf(const AI::StateTreeDefinition& definition, uint16 state)
{
    uint8 depth = 0;
    uint32 parent = definition.States[state].ParentId;
    for (uint16 index = state; index-- > 0 && parent != AI::StateTreeDefinition::kNoParent;)
    {
        if (definition.States[index].Id != parent)
            continue;
        ++depth;
        parent = definition.States[index].ParentId;
    }
    return depth;
}

// An id that no state has and no transition goes to: one above the largest, or the lowest free id when the largest is
// the last id that the file holds. A transition to a removed state keeps its id, so a new state does not take it.
uint32 FreeStateId(const AI::StateTreeDefinition& definition)
{
    std::vector<uint32> used;
    for (const AI::StateTreeDefinition::State& state : definition.States)
    {
        used.push_back(state.Id);
        for (const AI::StateTreeDefinition::Transition& transition : state.Transitions)
            used.push_back(transition.TargetId);
    }
    std::sort(used.begin(), used.end());
    constexpr uint32 kLastId = AI::StateTreeDefinition::kNoParent - 1;
    if (!used.empty() && used.back() < kLastId)
        return used.back() + 1;
    uint32 free = 0;
    for (const uint32 id : used)
    {
        if (id > free)
            break;
        if (id == free)
            ++free;
    }
    return free;
}

constexpr const char* kNewStateName = "New State";

// "New State", or "New State 2", "New State 3" and on when a state has the name: a repeated name is refused.
std::string FreeStateName(const std::vector<AIECS::AiStateTreeSource::StateText>& states)
{
    std::string name = kNewStateName;
    const auto taken = [&name](const AIECS::AiStateTreeSource::StateText& state) { return state.Name == name; };
    for (uint32 number = 2; std::any_of(states.begin(), states.end(), taken); ++number)
        name = std::string(kNewStateName) + " " + std::to_string(number);
    return name;
}

// Removes option `option` of the Utility state `utility` with its considerations and their curves.
void RemoveOption(AIECS::AiStateTreeSource& source, uint16 utility, uint16 option)
{
    AI::OptionSet& options = source.Definition.States[utility].Utility;
    const AI::OptionSet::Option removed = options.Options[option];
    const auto first = options.Considerations.begin() + removed.FirstConsideration;
    options.Considerations.erase(first, first + removed.ConsiderationCount);
    std::vector<AIECS::AiStateTreeSource::Curve>& curves = source.States[utility].Curves;
    const auto firstCurve = curves.begin() + removed.FirstConsideration;
    curves.erase(firstCurve, firstCurve + removed.ConsiderationCount);
    options.Options.erase(options.Options.begin() + option);
    for (size_t later = option; later < options.Options.size(); ++later)
    {
        uint16& firstOfLater = options.Options[later].FirstConsideration;
        firstOfLater = static_cast<uint16>(firstOfLater - removed.ConsiderationCount);
    }
}

// True when the two sources write the same file text.
bool WriteSameText(const AIECS::AiStateTreeSource& first, const AIECS::AiStateTreeSource& second)
{
    std::string firstText;
    std::string secondText;
    std::string error;
    return AIECS::WriteAiStateTree(first, firstText, error) && AIECS::WriteAiStateTree(second, secondText, error) &&
           firstText == secondText;
}

// The source as the file reads it back: each name list holds the names in use, in first-use order.
bool Normalize(const AIECS::AiStateTreeSource& source, AIECS::AiStateTreeSource& out, std::string& outError)
{
    std::string text;
    return AIECS::WriteAiStateTree(source, text, outError) && AIECS::ParseAiStateTreeSource(text, out, outError);
}

uint16 InternName(std::vector<std::string>& names, std::string_view name)
{
    for (uint16 index = 0; index < names.size(); ++index)
        if (names[index] == name)
            return index;
    names.emplace_back(name);
    return static_cast<uint16>(names.size() - 1);
}

// A new file takes the place of the old one, so a write that fails keeps the old program whole.
bool WriteFile(const std::filesystem::path& path, const std::string& text, std::string& outError)
{
    std::string reason;
    if (FileSystem::ReplaceFileContents(path, text, &reason))
        return true;
    outError = std::format("Could not write {}: {}. Check that the file is not read-only or open elsewhere.",
                           path.string(), reason);
    return false;
}
} // namespace

ScribeDocument::ScribeDocument(ConstructionKey, std::filesystem::path path, UndoRedoService* undo,
                               const AIECS::AiRegistry* names)
    : m_File(std::move(path), EngineCore::GetInstance().TryGetAssetManager()), m_Undo(undo), m_Names(names)
{
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (!assets)
        return;
    m_FileChanges = assets->FilesChanged.Subscribe(
        [this, assets](std::span<const GUID> changed) { m_File.NoteFilesChanged(*assets, changed); });
}

void ScribeDocument::TakeNewText()
{
    if (!m_File.LooksAtFile() || m_Dirty || IsPreviewing() || !m_File.FindsNewText())
        return;
    // A text that does not parse, such as one with the marks of a merge, stays out. The next save asks.
    std::string error;
    if (!Reload(error))
        Logger::Log::Warning("Scribe: '{}' changed on disk and was not read again: {}", PathToUtf8(GetPath()), error);
}

std::shared_ptr<ScribeDocument> ScribeDocument::Open(const std::filesystem::path& path, UndoRedoService* undo,
                                                     const AIECS::AiRegistry* names, std::string& outError)
{
    const std::shared_ptr<ScribeDocument> document =
        std::make_shared<ScribeDocument>(ConstructionKey{}, path, undo, names);
    return document->Reload(outError) ? document : nullptr;
}

bool ScribeDocument::Reload(std::string& outError)
{
    const std::filesystem::path path = GetPath();
    String text;
    if (!ReadFileTextShared(path, text))
    {
        outError = "Could not read " + path.string() + "; check that the file exists and is not open elsewhere.";
        return false;
    }
    AIECS::AiStateTreeSource source;
    std::string savedText;
    if (!AIECS::ParseAiStateTreeSource(text, source, outError) || !AIECS::WriteAiStateTree(source, savedText, outError))
        return false;
    m_File.NoteRead(AssetFileContentOf(std::move(text)));
    m_SavedText = std::move(savedText);
    ReplaceSource(std::move(source));
    return true;
}

const AI::OptionSet::Option* ScribeDocument::FindOption(uint16 state, uint16& outUtility) const
{
    uint16 option = 0;
    if (!FindOptionIndex(m_Source.Definition, state, outUtility, option))
        return nullptr;
    return &m_Source.Definition.States[outUtility].Utility.Options[option];
}

const char* ScribeDocument::CurveWord(AI::CurvePreset preset)
{
    switch (preset)
    {
    case AI::CurvePreset::Linear: return "linear";
    case AI::CurvePreset::Polynomial: return "polynomial";
    case AI::CurvePreset::Logistic: return "logistic";
    case AI::CurvePreset::Logit: return "logit";
    case AI::CurvePreset::Step: return "step";
    }
    return "linear";
}

const char* ScribeDocument::KindWord(const ScribeOutlineRow& row)
{
    switch (row.RowKind)
    {
    case Row::Kind::State: return row.IsOption ? "Option" : "State";
    case Row::Kind::EnterCondition: return "Enter if";
    case Row::Kind::Consideration: return "Consider";
    case Row::Kind::Task: return "Task";
    case Row::Kind::Transition: return "To";
    case Row::Kind::Program:
    case Row::Kind::Group:
    case Row::Kind::Name: return "";
    }
    return "";
}

std::string ScribeDocument::UndoBindingInParentheses()
{
    return CatalogShortcutInParentheses(kUndoShortcutGroup, kUndoShortcut);
}

std::string ScribeDocument::GetRowPath(const ScribeOutlineRow& row) const
{
    return RowPath(m_Source, row);
}

std::vector<ScribeOutlineRow> ScribeDocument::BuildOutline() const
{
    const std::vector<AI::StateTreeDefinition::State>& states = m_Source.Definition.States;
    FlatMap<uint32, uint16> indexOfId;
    indexOfId.Reserve(states.size());
    for (uint16 state = 0; state < states.size(); ++state)
        indexOfId.InsertOrAssign(states[state].Id, state);

    RegisteredNames registered;
    std::vector<NamedInput> namedInputs;
    if (m_Names)
    {
        namedInputs = m_Names->GetNamedInputs();
        for (const NamedInput& input : namedInputs)
            registered.Inputs.push_back(input.Name);
        registered.Conditions = m_Names->GetConditionNames();
        registered.Events = m_Names->GetEventTypeNames();
    }

    std::vector<Row> rows;
    std::vector<size_t> stateRows;
    stateRows.reserve(states.size() + 1);
    std::vector<uint8> depths(states.size(), 0);
    for (uint16 state = 0; state < states.size(); ++state)
    {
        stateRows.push_back(rows.size());
        AddStateRows(m_Source, namedInputs, indexOfId, depths, state, rows);
    }
    stateRows.push_back(rows.size());
    // The first row of each group is after its heading.
    const NameGroup events{"event", "transition that fires on it", rows.size() + 1,
                           rows.size() + 1 + m_Source.EventNames.size()};
    AddNameGroup("Events", m_Source.EventNames, nullptr, rows);
    NameSignalRows(m_Source, events.First, rows);
    const NameGroup inputs{"input", "consideration that reads it", rows.size() + 1,
                           rows.size() + 1 + m_Source.InputNames.size()};
    AddNameGroup("Inputs", m_Source.InputNames, &namedInputs, rows);

    RefusalPlacement placement{m_Source, indexOfId, stateRows, rows, {}};
    // A name refusal of the registry with the item State is a repeated state name.
    for (size_t index = 0; index < m_Refusals.size(); ++index)
    {
        const AI::StateTreeCompileError& refusal = m_Refusals[index];
        const bool nameRefusal = !(m_CompileRefused && index == 0);
        if (nameRefusal && refusal.Item == AI::StateTreeCompileItem::State)
            LocateNameRefusal(placement, refusal);
        else
            LocateRefusal(placement, refusal, nameRefusal ? &registered : nullptr);
    }
    MarkMissingTargets(m_Source, indexOfId, m_CompileRefused ? m_Refusals.front().Message : std::string(), rows);
    if (m_Names)
    {
        MarkUnregisteredNames(events, registered.Events, rows);
        MarkUnregisteredNames(inputs, registered.Inputs, rows);
    }
    rows.insert(rows.begin(), std::make_move_iterator(placement.ProgramRows.begin()),
                std::make_move_iterator(placement.ProgramRows.end()));
    uint16 noStateRow = 0;
    for (Row& row : rows)
        if (row.State == Row::kNoState)
            row.Item = noStateRow++;
    return rows;
}

uint16 ScribeDocument::FindState(uint32 id) const
{
    const std::vector<AI::StateTreeDefinition::State>& states = m_Source.Definition.States;
    for (uint16 state = 0; state < states.size(); ++state)
        if (states[state].Id == id)
            return state;
    return Row::kNoState;
}

bool ScribeDocument::CanAddChildState(uint16 state) const
{
    // A state that runs a program has that program's root as its one child.
    const bool runsProgram = state < m_Source.States.size() && !m_Source.States[state].Program.IsNull();
    return state < m_Source.Definition.States.size() && !runsProgram &&
           DepthOf(m_Source.Definition, state) + 1 < AI::StateTreeProgram::kMaxDepth;
}

uint16 ScribeDocument::AddChildState(uint16 parent)
{
    if (!CanAddChildState(parent))
        return Row::kNoState;
    AIECS::AiStateTreeSource edited = m_Source;
    AI::StateTreeDefinition::State added;
    added.Id = FreeStateId(edited.Definition);
    added.ParentId = edited.Definition.States[parent].Id;
    // The new state is the last child, so its option is the last option.
    if (AI::OptionSet& options = edited.Definition.States[parent].Utility;
        edited.Definition.States[parent].Policy == AI::StateTreePolicy::Utility)
    {
        AI::OptionSet::Option option;
        option.FirstConsideration = static_cast<uint16>(options.Considerations.size());
        options.Options.push_back(option);
    }
    const uint16 at = SubtreeEnd(edited.Definition, parent);
    const uint32 id = added.Id;
    edited.Definition.States.insert(edited.Definition.States.begin() + at, std::move(added));
    edited.States.insert(edited.States.begin() + at, {FreeStateName(edited.States), {}});
    Commit("Add Child State", std::move(edited));
    return FindState(id);
}

uint16 ScribeDocument::RemoveState(uint16 state)
{
    if (state >= m_Source.Definition.States.size() ||
        m_Source.Definition.States[state].ParentId == AI::StateTreeDefinition::kNoParent)
        return 0;
    const uint32 id = m_Source.Definition.States[state].Id;
    AIECS::AiStateTreeSource edited = m_Source;
    uint16 utility = Row::kNoState;
    uint16 option = 0;
    if (FindOptionIndex(edited.Definition, state, utility, option))
        RemoveOption(edited, utility, option);
    const uint16 end = SubtreeEnd(edited.Definition, state);
    edited.Definition.States.erase(edited.Definition.States.begin() + state, edited.Definition.States.begin() + end);
    edited.States.erase(edited.States.begin() + state, edited.States.begin() + end);
    Commit("Remove State", std::move(edited));
    return FindState(id) == Row::kNoState ? static_cast<uint16>(end - state) : uint16{0};
}

void ScribeDocument::RenameState(uint16 state, std::string name)
{
    if (state >= m_Source.States.size() || m_Source.States[state].Name == name)
        return;
    AIECS::AiStateTreeSource edited = m_Source;
    edited.States[state].Name = std::move(name);
    Commit("Rename State", std::move(edited));
}

void ScribeDocument::SetEnterCondition(uint16 state, std::string_view conditionName)
{
    if (state >= m_Source.Definition.States.size())
        return;
    AIECS::AiStateTreeSource edited = m_Source;
    const uint16 condition =
        conditionName.empty() ? AI::kStateTreeNone : InternName(edited.ConditionNames, conditionName);
    // The arguments of a condition are not arguments of another condition.
    if (condition != edited.Definition.States[state].EnterCondition && state < edited.States.size())
        edited.States[state].EnterIfArguments.Clear();
    edited.Definition.States[state].EnterCondition = condition;
    Commit("Set Enter Condition", std::move(edited));
}

void ScribeDocument::SetTransitionEvent(uint16 state, uint16 transition, std::string_view eventName)
{
    if (state >= m_Source.Definition.States.size() || eventName.empty())
        return;
    AIECS::AiStateTreeSource edited = m_Source;
    std::vector<AI::StateTreeDefinition::Transition>& transitions = edited.Definition.States[state].Transitions;
    // A signal row stays a signal row: the panel does not choose a signal.
    if (transition >= transitions.size() || transitions[transition].Trigger != AI::StateTreeTrigger::Event ||
        !AIECS::EventSignal(edited, transitions[transition].Event).IsNull())
        return;
    transitions[transition].Event = InternName(edited.EventNames, eventName);
    Commit("Set Transition Event", std::move(edited));
}

void ScribeDocument::SetOptionWeight(uint16 state, float32 weight, Phase phase)
{
    uint16 utility = Row::kNoState;
    uint16 option = 0;
    if (!FindOptionIndex(EditBase().Definition, state, utility, option))
        return;
    AIECS::AiStateTreeSource edited = EditBase();
    edited.Definition.States[utility].Utility.Options[option].Weight = weight;
    Apply("Set Option Weight", std::move(edited), phase);
}

void ScribeDocument::SetOptionRank(uint16 state, uint8 rank)
{
    uint16 utility = Row::kNoState;
    uint16 option = 0;
    if (!FindOptionIndex(EditBase().Definition, state, utility, option))
        return;
    AIECS::AiStateTreeSource edited = EditBase();
    edited.Definition.States[utility].Utility.Options[option].Rank = rank;
    Apply("Set Option Rank", std::move(edited), Phase::Commit);
}

void ScribeDocument::AddConsideration(uint16 state, std::string_view input)
{
    uint16 utility = Row::kNoState;
    uint16 option = 0;
    if (input.empty() || !FindOptionIndex(EditBase().Definition, state, utility, option))
        return;
    AIECS::AiStateTreeSource edited = EditBase();
    AI::OptionSet& options = edited.Definition.States[utility].Utility;
    AI::OptionSet::Option& scored = options.Options[option];
    const uint32 at = scored.FirstConsideration + scored.ConsiderationCount;
    AI::OptionSet::Consideration consideration;
    consideration.Column = InternName(edited.InputNames, input);
    options.Considerations.insert(options.Considerations.begin() + at, consideration);
    std::vector<AIECS::AiStateTreeSource::Curve>& curves = edited.States[utility].Curves;
    curves.insert(curves.begin() + at, AIECS::AiStateTreeSource::Curve{});
    ++scored.ConsiderationCount;
    for (size_t later = option + 1; later < options.Options.size(); ++later)
        ++options.Options[later].FirstConsideration;
    Apply("Add Consideration", std::move(edited), Phase::Commit);
}

void ScribeDocument::RemoveConsideration(uint16 state, uint16 consideration)
{
    uint16 utility = Row::kNoState;
    uint16 option = 0;
    if (!FindOptionIndex(EditBase().Definition, state, utility, option))
        return;
    AIECS::AiStateTreeSource edited = EditBase();
    AI::OptionSet& options = edited.Definition.States[utility].Utility;
    AI::OptionSet::Option& scored = options.Options[option];
    if (consideration >= scored.ConsiderationCount)
        return;
    const uint32 at = scored.FirstConsideration + consideration;
    options.Considerations.erase(options.Considerations.begin() + at);
    std::vector<AIECS::AiStateTreeSource::Curve>& curves = edited.States[utility].Curves;
    curves.erase(curves.begin() + at);
    --scored.ConsiderationCount;
    for (size_t later = option + 1; later < options.Options.size(); ++later)
        --options.Options[later].FirstConsideration;
    Apply("Remove Consideration", std::move(edited), Phase::Commit);
}

void ScribeDocument::SetConsiderationInput(uint16 state, uint16 consideration, std::string_view input)
{
    uint16 utility = Row::kNoState;
    uint16 option = 0;
    if (input.empty() || !FindOptionIndex(EditBase().Definition, state, utility, option))
        return;
    AIECS::AiStateTreeSource edited = EditBase();
    AI::OptionSet& options = edited.Definition.States[utility].Utility;
    const AI::OptionSet::Option& scored = options.Options[option];
    if (consideration >= scored.ConsiderationCount)
        return;
    options.Considerations[scored.FirstConsideration + consideration].Column = InternName(edited.InputNames, input);
    Apply("Set Consideration Input", std::move(edited), Phase::Commit);
}

void ScribeDocument::SetConsiderationRange(uint16 state, uint16 consideration, float32 min, float32 max, Phase phase)
{
    uint16 utility = Row::kNoState;
    uint16 option = 0;
    if (!FindOptionIndex(EditBase().Definition, state, utility, option))
        return;
    AIECS::AiStateTreeSource edited = EditBase();
    AI::OptionSet& options = edited.Definition.States[utility].Utility;
    const AI::OptionSet::Option& scored = options.Options[option];
    if (consideration >= scored.ConsiderationCount)
        return;
    AI::OptionSet::Consideration& edit = options.Considerations[scored.FirstConsideration + consideration];
    edit.Min = min;
    edit.Max = max;
    Apply("Set Consideration Range", std::move(edited), phase);
}

void ScribeDocument::SetCommitmentMargin(uint16 state, float32 margin, Phase phase)
{
    const std::vector<AI::StateTreeDefinition::State>& states = EditBase().Definition.States;
    if (state >= states.size() || states[state].Policy != AI::StateTreePolicy::Utility)
        return;
    AIECS::AiStateTreeSource edited = EditBase();
    edited.Definition.States[state].Utility.CommitmentMargin = margin;
    Apply("Set Commitment Margin", std::move(edited), phase);
}

void ScribeDocument::SetMinimumTicks(uint16 state, uint32 ticks)
{
    const std::vector<AI::StateTreeDefinition::State>& states = EditBase().Definition.States;
    if (state >= states.size() || states[state].Policy != AI::StateTreePolicy::Utility)
        return;
    AIECS::AiStateTreeSource edited = EditBase();
    edited.Definition.States[state].Utility.MinimumTicks = ticks;
    Apply("Set Minimum Ticks", std::move(edited), Phase::Commit);
}

void ScribeDocument::SetNoiseMargin(uint16 state, float32 margin, Phase phase)
{
    const std::vector<AI::StateTreeDefinition::State>& states = EditBase().Definition.States;
    if (state >= states.size() || states[state].Policy != AI::StateTreePolicy::Utility)
        return;
    AIECS::AiStateTreeSource edited = EditBase();
    edited.Definition.States[state].Utility.NoiseMargin = margin;
    Apply("Set Noise Margin", std::move(edited), phase);
}

DocumentSave ScribeDocument::Save(std::string& outError)
{
    std::string text;
    if (!AIECS::WriteAiStateTree(m_Source, text, outError))
        return DocumentSave::Failed;
    if (const std::optional<DocumentSave> stopped = m_File.FindWhatStopsASave(outError))
        return *stopped;
    const std::filesystem::path path = GetPath();
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (!assets)
    {
        if (!WriteFile(path, text, outError))
            return DocumentSave::Failed;
    }
    else
    {
        // The report reloads the asset; the reload moves the running agents to the new program.
        ExpectedAssetWrite write = assets->ExpectWrite(path);
        if (!WriteFile(path, text, outError))
            return DocumentSave::Failed;
        write.Report(path);
    }
    m_File.NoteWritten(AssetFileContentOf(text));
    m_SavedText = std::move(text);
    m_Dirty = false;
    ++m_Version;
    return DocumentSave::Saved;
}

bool ScribeDocument::SaveACopy(const std::filesystem::path& newFile, std::string& outError) const
{
    std::string text;
    return AIECS::WriteAiStateTree(m_Source, text, outError) && WriteFile(newFile, text, outError);
}

void ScribeDocument::ReplaceSource(AIECS::AiStateTreeSource source)
{
    m_PreviewStart.reset();
    Show(std::move(source));
}

const AIECS::AiStateTreeSource& ScribeDocument::EditBase() const
{
    return m_PreviewStart ? *m_PreviewStart : m_Source;
}

void ScribeDocument::Show(AIECS::AiStateTreeSource source)
{
    m_Source = std::move(source);
    std::string text;
    std::string error;
    m_Dirty = !AIECS::WriteAiStateTree(m_Source, text, error) || text != m_SavedText;
    CheckNames();
}

void ScribeDocument::Commit(const char* name, AIECS::AiStateTreeSource edited)
{
    AIECS::AiStateTreeSource normalized;
    std::string error;
    if (!Normalize(edited, normalized, error))
    {
        Logger::Log::Error("Scribe: '{}' was not applied to {}: {}", name, GetPath().string(), error);
        return;
    }
    std::optional<AIECS::AiStateTreeSource> start = std::exchange(m_PreviewStart, std::nullopt);
    if (!m_Undo)
    {
        ReplaceSource(std::move(normalized));
        return;
    }
    AIECS::AiStateTreeSource before = start ? std::move(*start) : m_Source;
    // An edit that ends at the value it started from takes no undo step; a drag shows its start again.
    if (WriteSameText(before, normalized))
    {
        if (start)
            ReplaceSource(std::move(before));
        return;
    }
    m_Undo->Execute(std::make_unique<ScribeEditCommand>(weak_from_this(), name, std::move(before), std::move(normalized)));
}

void ScribeDocument::Apply(const char* name, AIECS::AiStateTreeSource edited, Phase phase)
{
    if (phase == Phase::Commit)
    {
        Commit(name, std::move(edited));
        return;
    }
    AIECS::AiStateTreeSource normalized;
    std::string error;
    if (!Normalize(edited, normalized, error))
    {
        Logger::Log::Error("Scribe: the preview of '{}' was not shown for {}: {}", name, GetPath().string(), error);
        return;
    }
    if (!m_PreviewStart)
        m_PreviewStart = m_Source;
    Show(std::move(normalized));
}

void ScribeDocument::CheckNames()
{
    m_Refusals.clear();
    AI::StateTreeProgram program;
    AI::StateTreeCompileError refusal;
    m_CompileRefused = !AIECS::CompileAiStateTree(m_Source, program, refusal);
    if (m_CompileRefused)
    {
        m_Refusals.push_back(std::move(refusal));
    }
    // The name check runs also when the compile refuses, so that each row that needs a fix shows at once.
    if (m_Names)
    {
        std::vector<AI::StateTreeCompileError> names = m_Names->CheckStateTreeNames(m_Source);
        m_Refusals.insert(m_Refusals.end(), std::make_move_iterator(names.begin()),
                          std::make_move_iterator(names.end()));
    }
    ++m_Version;
}

} // namespace GameEngine::Editor
