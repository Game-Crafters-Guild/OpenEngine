#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"

#include "AI/StateTree/StateTreeCompileError.h"
#include "AI/StateTree/StateTreeDefinition.h"
#include "AIECS/AiProgram.h"
#include "AIECS/Components/AiEntityParameters.h"
#include "AiJsonFields.h"
#include "Serialization/JsonRead.h"
#include "Types/StringHash.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <functional>
#include <initializer_list>
#include <limits>
#include <utility>
#include <variant>

namespace GameEngine::AIECS
{

namespace
{

constexpr Keywords<AI::StateTreePolicy, 4> kPolicies{{{"first", AI::StateTreePolicy::First},
                                                      {"sequence", AI::StateTreePolicy::Sequence},
                                                      {"utility", AI::StateTreePolicy::Utility},
                                                      {"random", AI::StateTreePolicy::Random}}};
constexpr Keywords<AI::StateTreeJoin, 4> kJoins{{{"sequence", AI::StateTreeJoin::Sequence},
                                                 {"all", AI::StateTreeJoin::All},
                                                 {"any", AI::StateTreeJoin::Any},
                                                 {"primary", AI::StateTreeJoin::Primary}}};
// The "on" keywords. A signal row reads as an Event transition; KeywordOf gives "event", the first keyword of Event.
constexpr const char* kSignalKeyword = "signal";
constexpr Keywords<AI::StateTreeTrigger, 5> kTriggers{{{"condition", AI::StateTreeTrigger::Condition},
                                                       {"completion", AI::StateTreeTrigger::Completion},
                                                       {"timeout", AI::StateTreeTrigger::Timeout},
                                                       {"event", AI::StateTreeTrigger::Event},
                                                       {kSignalKeyword, AI::StateTreeTrigger::Event}}};
constexpr Keywords<AI::StateTreeCompletion, 3> kResults{{{"any", AI::StateTreeCompletion::Any},
                                                         {"succeeded", AI::StateTreeCompletion::Succeeded},
                                                         {"failed", AI::StateTreeCompletion::Failed}}};
constexpr Keywords<AI::StateTreeModifierKind, 3> kModifiers{{{"abortIf", AI::StateTreeModifierKind::AbortIf},
                                                             {"cooldown", AI::StateTreeModifierKind::Cooldown},
                                                             {"repeat", AI::StateTreeModifierKind::Repeat}}};
// The GameSDK macro of each kind of name (GameSDK/AiNames.h).
constexpr Keywords<std::string_view, 4> kRegistrationMacros{{{"input", "GE_REGISTER_AI_INPUT"},
                                                             {"task", "GE_REGISTER_AI_TASK"},
                                                             {"condition", "GE_REGISTER_AI_CONDITION"},
                                                             {"event", "GE_REGISTER_AI_EVENT"}}};

constexpr uint32 kMaxTicks = std::numeric_limits<uint32>::max();

using NameIndex = FastHashMap<std::string, uint16, StringHash, std::equal_to<>>;

// The parse of one file: the source it builds, with an index of each name list.
struct ParseState
{
    AiStateTreeSource& Out;
    NameIndex ConditionIndex;
    NameIndex EventIndex;
    NameIndex TaskIndex;
    // The text of the state that the parse reads now: its items' arguments go there.
    AiStateTreeSource::StateText* Text = nullptr;
};

// True when `value` is a number that a float32 holds as a finite value.
bool IsFiniteFloat(const Json& value)
{
    return value.is_number() && std::isfinite(static_cast<float32>(value.get<double>()));
}

// The forms of an argument value, as a refusal lists them.
constexpr const char* kValueForms =
    " is not a number, a whole number from 0 to 4294967295, a list of three numbers, { \"asset\": \"<GUID>\" } or "
    "{ \"parameter\": <id> }. Write a value such as 40, 0.5, [1, 0, 2], { \"asset\": "
    "\"3f2a1b4c-0d5e-4f60-8a71-92b3c4d5e6f7\" } or { \"parameter\": 1 }.";

// Reads a reference value: { "asset": "<GUID>" } or { "parameter": <id> }.
bool ReadReferenceValue(const Json& value, const std::string& where, AiArgumentValue& out, std::string& outError)
{
    if (value.size() != 1 || (!value.contains("asset") && !value.contains("parameter")))
    {
        outError = where + ": the value" + kValueForms;
        return false;
    }
    if (const auto asset = value.find("asset"); asset != value.end())
    {
        const GUID guid = asset->is_string() ? GUID(asset->get<std::string>()) : GUID();
        if (guid.IsNull())
        {
            outError = where + ".asset: the value is not the GUID of an asset. Write the asset's GUID, "
                               "such as \"3f2a1b4c-0d5e-4f60-8a71-92b3c4d5e6f7\".";
            return false;
        }
        out = guid;
        return true;
    }
    uint32 parameter = 0;
    if (!ReadInteger(value, "parameter", where, 0, std::numeric_limits<uint32>::max(), parameter, outError))
        return false;
    out = AiEntityArgument{parameter};
    return true;
}

// Reads one argument value in the form the file writes it: a whole number, another number, three numbers, an asset
// or an entity parameter.
bool ReadArgumentValue(const Json& value, const std::string& where, AiArgumentValue& out, std::string& outError)
{
    if (value.is_object())
        return ReadReferenceValue(value, where, out, outError);
    if (value.is_number_unsigned() && value.get<uint64>() <= std::numeric_limits<uint32>::max())
    {
        out = static_cast<uint32>(value.get<uint64>());
        return true;
    }
    // A whole number above the uint32 range reads as a float, so that only a WholeNumber argument refuses it.
    if (IsFiniteFloat(value))
    {
        out = value.get<float32>();
        return true;
    }
    if (value.is_array() && value.size() == 3 && std::all_of(value.begin(), value.end(), &IsFiniteFloat))
    {
        out = Mathematics::Vector3(value[0].get<float32>(), value[1].get<float32>(), value[2].get<float32>());
        return true;
    }
    outError = where + ": the value" + kValueForms;
    return false;
}

// Reads the optional "arguments" object of a task or condition item.
bool ReadArguments(const Json& item, const std::string& where, AiStateTreeSource::Arguments& out, std::string& outError)
{
    const auto arguments = item.find("arguments");
    if (arguments == item.end())
        return true;
    if (!arguments->is_object())
    {
        outError = where + ".arguments: the value is not an object. Write it as { \"<argument>\": <value>, ... }.";
        return false;
    }
    for (const auto& [name, value] : arguments->items())
    {
        AiArgumentValue parsed;
        if (!ReadArgumentValue(value, where + ".arguments." + name, parsed, outError))
            return false;
        out.InsertOrAssign(name, parsed);
    }
    return true;
}

// Reads a task or condition item: a name, or { "name": ..., "arguments": { ... } }. `noun` is "task" or "condition".
bool ReadReference(const Json& value, const std::string& where, const char* noun, std::string& outName,
                   AiStateTreeSource::Arguments& outArguments, std::string& outError)
{
    if (value.is_string() && !value.get_ref<const std::string&>().empty())
    {
        outName = value.get<std::string>();
        return true;
    }
    if (!value.is_object())
    {
        outError = where + ": the " + noun + " is not a name. Write its name as a string, or as { \"name\": \"<" +
                   noun + ">\", \"arguments\": { ... } }.";
        return false;
    }
    return CheckObject(value, where, {"name", "arguments"}, outError) &&
           ReadName(value, "name", where, outName, outError) && ReadArguments(value, where, outArguments, outError);
}

// Writes the index of `name` in `names` to `out` and adds the name at the end when it is new. Refuses a
// name whose index does not fit below kStateTreeNone.
bool Intern(std::vector<std::string>& names, NameIndex& index, std::string name, const char* noun,
            const std::string& where, uint16& out, std::string& outError)
{
    if (const auto it = index.find(name); it != index.end())
    {
        out = it->second;
        return true;
    }
    if (names.size() >= AI::kStateTreeNone)
    {
        outError = where + ": the file has more than " + std::to_string(AI::kStateTreeNone) + " " + noun +
                   " names; the limit is " + std::to_string(AI::kStateTreeNone) + ". Reuse names or split the program.";
        return false;
    }
    out = static_cast<uint16>(names.size());
    index.emplace(name, out);
    names.push_back(std::move(name));
    return true;
}

// Reads the optional "name" of a state: a non-empty string when the field is present.
bool ReadStateName(const Json& object, const std::string& where, std::string& out, std::string& outError)
{
    const auto it = object.find("name");
    if (it == object.end())
        return true;
    if (!it->is_string() || it->get_ref<const std::string&>().empty())
    {
        outError = where + ": 'name' is not a name. Write a non-empty string, or delete the field.";
        return false;
    }
    out = it->get<std::string>();
    return true;
}

// Reads the optional condition `key`, a name or a name with arguments, as an index in ConditionNames and its
// arguments; kStateTreeNone when absent.
bool ReadCondition(const Json& object, const char* key, const std::string& where, ParseState& state, uint16& out,
                   AiStateTreeSource::Arguments& outArguments, std::string& outError)
{
    const auto it = object.find(key);
    if (it == object.end())
        return true;
    std::string name;
    if (!ReadReference(*it, where + "." + key, "condition", name, outArguments, outError))
        return false;
    return Intern(state.Out.ConditionNames, state.ConditionIndex, std::move(name), "condition", where, out, outError);
}

// Reads the optional event name `key` as an index in EventNames; kStateTreeNone when absent.
bool ReadEvent(const Json& object, const char* key, const std::string& where, ParseState& state, uint16& out,
               std::string& outError)
{
    if (!object.contains(key))
        return true;
    std::string name;
    if (!ReadName(object, key, where, name, outError))
        return false;
    return Intern(state.Out.EventNames, state.EventIndex, std::move(name), "event", where, out, outError);
}

// Reads the optional signal id "signal" as an index in the program's events: the signal's entry has an empty name in
// EventNames and its id in EventSignals, each id once.
bool ReadSignal(const Json& object, const std::string& where, ParseState& state, uint16& out, std::string& outError)
{
    const auto it = object.find(kSignalKeyword);
    if (it == object.end())
        return true;
    const GUID id = it->is_string() ? GUID(it->get<std::string>()) : GUID();
    if (id.IsNull())
    {
        outError = where + ".signal: the value is not the id of a signal. Write the id of a signal that the game "
                           "gives AiRegistry::SetSignals, such as \"6b0d7c4e-2f1a-4c3b-9e8d-1a2b3c4d5e6f\".";
        return false;
    }
    std::vector<std::string>& names = state.Out.EventNames;
    std::vector<GUID>& signals = state.Out.EventSignals;
    if (const auto found = std::find(signals.begin(), signals.end(), id); found != signals.end())
    {
        out = static_cast<uint16>(found - signals.begin());
        return true;
    }
    if (names.size() >= AI::kStateTreeNone)
    {
        outError = where + ": the file has more than " + std::to_string(AI::kStateTreeNone) + " events and signals; "
                   "the limit is " + std::to_string(AI::kStateTreeNone) + ". Reuse them or split the program.";
        return false;
    }
    out = static_cast<uint16>(names.size());
    names.emplace_back();
    signals.resize(names.size());
    signals.back() = id;
    return true;
}

// True when the transition's "on" is "signal".
bool IsSignalRow(const Json& transition)
{
    const auto on = transition.find("on");
    return on != transition.end() && on->is_string() && on->get_ref<const std::string&>() == kSignalKeyword;
}

// Refuses a field of `object` that the kind written in `kindKey` does not use, and a missing `required` field.
bool CheckKindFields(const Json& object, const char* kindKey, const std::string& where,
                     std::initializer_list<std::string_view> fields, const char* required, std::string& outError)
{
    const std::string& kind = object.at(kindKey).get_ref<const std::string&>();
    for (const auto& [key, field] : object.items())
    {
        if (std::find(fields.begin(), fields.end(), key) == fields.end())
        {
            outError = where + ": a '" + kind + "' does not use the field '" + key + "'. Remove it.";
            return false;
        }
    }
    if (required && !object.contains(required))
    {
        outError = where + ": a '" + kind + "' needs the field '" + required + "'. Add it.";
        return false;
    }
    return true;
}

// Refuses a transition field that its trigger does not use, and a missing field that it needs.
bool CheckTransitionFields(const Json& value, AI::StateTreeTrigger trigger, const std::string& where,
                           std::string& outError)
{
    switch (trigger)
    {
    case AI::StateTreeTrigger::Condition:
        return CheckKindFields(value, "on", where, {"to", "on", "condition"}, "condition", outError);
    case AI::StateTreeTrigger::Completion:
        return CheckKindFields(value, "on", where, {"to", "on", "result"}, nullptr, outError);
    case AI::StateTreeTrigger::Timeout:
        return CheckKindFields(value, "on", where, {"to", "on", "ticks"}, "ticks", outError);
    case AI::StateTreeTrigger::Event:
        if (IsSignalRow(value))
            return CheckKindFields(value, "on", where, {"to", "on", "signal"}, "signal", outError);
        return CheckKindFields(value, "on", where, {"to", "on", "event"}, "event", outError);
    }
    return false;
}

// Refuses a modifier field that its kind does not use, and a missing field that it needs.
bool CheckModifierFields(const Json& value, AI::StateTreeModifierKind kind, const std::string& where,
                         std::string& outError)
{
    switch (kind)
    {
    case AI::StateTreeModifierKind::AbortIf:
        return CheckKindFields(value, "kind", where, {"kind", "condition"}, "condition", outError);
    case AI::StateTreeModifierKind::Cooldown:
        return CheckKindFields(value, "kind", where, {"kind", "ticks"}, "ticks", outError);
    case AI::StateTreeModifierKind::Repeat:
        return CheckKindFields(value, "kind", where, {"kind", "count"}, "count", outError);
    }
    return false;
}

bool ParseTransition(const Json& value, const std::string& where, ParseState& state,
                     AI::StateTreeDefinition::Transition& out, std::string& outError)
{
    if (!CheckObject(value, where, {"to", "on", "condition", "event", "signal", "result", "ticks"}, outError))
        return false;
    if (!value.contains("to"))
    {
        outError = where + ": the transition has no 'to'. Write the id of the state it goes to.";
        return false;
    }
    AiStateTreeSource::Arguments& arguments = state.Text->TransitionArguments.emplace_back();
    return ReadInteger(value, "to", where, 0, kMaxTicks - 1, out.TargetId, outError) &&
           ReadKeyword(value, "on", where, kTriggers, true, out.Trigger, outError) &&
           CheckTransitionFields(value, out.Trigger, where, outError) &&
           ReadCondition(value, "condition", where, state, out.Condition, arguments, outError) &&
           ReadEvent(value, "event", where, state, out.Event, outError) &&
           ReadSignal(value, where, state, out.Event, outError) &&
           ReadKeyword(value, "result", where, kResults, false, out.On, outError) &&
           ReadInteger(value, "ticks", where, 0, kMaxTicks, out.TimeoutTicks, outError);
}

bool ParseModifier(const Json& value, const std::string& where, ParseState& state, AI::StateTreeModifier& out,
                   std::string& outError)
{
    if (!CheckObject(value, where, {"kind", "condition", "ticks", "count"}, outError))
        return false;
    AiStateTreeSource::Arguments& arguments = state.Text->ModifierArguments.emplace_back();
    return ReadKeyword(value, "kind", where, kModifiers, true, out.Kind, outError) &&
           CheckModifierFields(value, out.Kind, where, outError) &&
           ReadCondition(value, "condition", where, state, out.Condition, arguments, outError) &&
           ReadInteger(value, "ticks", where, 0, kMaxTicks, out.Value, outError) &&
           ReadInteger(value, "count", where, 0, std::numeric_limits<uint16>::max(), out.Value, outError);
}

// Reads the "utility" object of a Utility state into its option set.
bool ParseUtility(const Json& value, const std::string& where, AI::OptionSet& out, std::string& outError)
{
    if (!CheckObject(value, where, {"commitmentMargin", "minimumTicks", "noiseMargin"}, outError))
        return false;
    return ReadFloat(value, "commitmentMargin", where, out.CommitmentMargin, outError) &&
           ReadFloat(value, "noiseMargin", where, out.NoiseMargin, outError) &&
           ReadInteger(value, "minimumTicks", where, 0, kMaxTicks, out.MinimumTicks, outError);
}

// Reads the "option" object of a Utility state's child into the parent's options and curves; a child with no
// "option" scores its weight 1.
bool ParseOption(const Json* value, const std::string& where, ParseState& state, AI::OptionSet& options,
                 std::vector<AiStateTreeSource::Curve>& curves, std::string& outError)
{
    AI::OptionSet::Option option;
    option.FirstConsideration = static_cast<uint16>(options.Considerations.size());
    if (value)
    {
        if (!CheckObject(*value, where, {"weight", "rank", "considerations"}, outError))
            return false;
        uint32 rank = 0;
        if (!ReadFloat(*value, "weight", where, option.Weight, outError) ||
            !ReadInteger(*value, "rank", where, 0, std::numeric_limits<uint8>::max(), rank, outError))
            return false;
        option.Rank = static_cast<uint8>(rank);
        const Json considerations = value->value("considerations", Json::array());
        if (!considerations.is_array())
        {
            outError = where + ": 'considerations' is not a list. Write it as [ { \"input\": ... } ].";
            return false;
        }
        for (size_t index = 0; index < considerations.size(); ++index)
        {
            if (!ParseConsideration(considerations[index], where + ".considerations[" + std::to_string(index) + "]",
                                    options, state.Out.InputNames, &curves, outError))
                return false;
        }
    }
    option.ConsiderationCount = static_cast<uint16>(options.Considerations.size() - option.FirstConsideration);
    options.Options.push_back(option);
    return true;
}

// Reads the list `key` of `object` with `parse` into `out`.
template <typename T, typename Parse>
bool ParseList(const Json& object, const char* key, const std::string& where, ParseState& state, std::vector<T>& out,
               Parse parse, std::string& outError)
{
    const Json list = object.value(key, Json::array());
    if (!list.is_array())
    {
        outError = where + ": '" + key + "' is not a list. Write it as [ ... ].";
        return false;
    }
    for (size_t index = 0; index < list.size(); ++index)
    {
        if (!parse(list[index], where + "." + key + "[" + std::to_string(index) + "]", state, out.emplace_back(),
                   outError))
            return false;
    }
    return true;
}

// Reads one item of "tasks": a name, or a name with arguments.
bool ParseTask(const Json& value, const std::string& where, ParseState& state, uint16& out, std::string& outError)
{
    std::string name;
    return ReadReference(value, where, "task", name, state.Text->TaskArguments.emplace_back(), outError) &&
           Intern(state.Out.TaskNames, state.TaskIndex, std::move(name), "task", where, out, outError);
}

// Reads one entry of a "program" object's "parameters": { "id": <a parameter of the program>, "parameter": <one of
// this file> }.
bool ParseProgramParameter(const Json& value, const std::string& where, AiStateTreeSource::ProgramParameter& out,
                           std::string& outError)
{
    if (!CheckObject(value, where, {"id", "parameter"}, outError))
        return false;
    if (!value.contains("id") || !value.contains("parameter"))
    {
        outError = where + ": the entry needs 'id' (a parameter of the program that the state runs) and 'parameter' "
                           "(a parameter of this file). Write it as { \"id\": 7, \"parameter\": 1 }.";
        return false;
    }
    return ReadInteger(value, "id", where, 0, std::numeric_limits<uint32>::max(), out.Id, outError) &&
           ReadInteger(value, "parameter", where, 0, std::numeric_limits<uint32>::max(), out.Parameter, outError);
}

// Reads the "program" object of a state: { "asset": "<GUID>", "parameters": [ { "id", "parameter" } ] }.
bool ParseProgram(const Json& value, const std::string& where, AiStateTreeSource::StateText& out, std::string& outError)
{
    if (!CheckObject(value, where, {"asset", "parameters"}, outError))
        return false;
    const auto asset = value.find("asset");
    out.Program = asset != value.end() && asset->is_string() ? GUID(asset->get<std::string>()) : GUID();
    if (out.Program.IsNull())
    {
        outError = where + ".asset: the value is not the GUID of a program file. Write the GUID of a .scribe asset, "
                           "such as \"3f2a1b4c-0d5e-4f60-8a71-92b3c4d5e6f7\".";
        return false;
    }
    const Json list = value.value("parameters", Json::array());
    if (!list.is_array())
    {
        outError = where + ".parameters: the value is not a list. Write it as [ { \"id\": 7, \"parameter\": 1 } ].";
        return false;
    }
    for (size_t index = 0; index < list.size(); ++index)
    {
        const std::string entry = where + ".parameters[" + std::to_string(index) + "]";
        AiStateTreeSource::ProgramParameter parameter;
        if (!ParseProgramParameter(list[index], entry, parameter, outError))
            return false;
        for (const AiStateTreeSource::ProgramParameter& earlier : out.ProgramParameters)
        {
            if (earlier.Id == parameter.Id)
            {
                outError = entry + ": another entry gives the parameter " + std::to_string(parameter.Id) +
                           ". Give each parameter of the program one entry.";
                return false;
            }
        }
        out.ProgramParameters.push_back(parameter);
    }
    return true;
}

// Refuses a state that runs a program and has its own children, policy or utility: the program is its one child.
bool CheckRunState(const Json& value, const std::string& where, std::string& outError)
{
    if (!value.contains("children") && !value.contains("policy") && !value.contains("utility"))
        return true;
    outError = where + ": a state with 'program' cannot have 'children', 'policy' or 'utility': the program is its one "
                       "child. Move the children into a state of their own, or remove 'program'.";
    return false;
}

// Reads one state and, depth first, its children. `parent` is the definition index of its parent, or
// kStateTreeNone for the root.
bool ParseStateObject(const Json& value, const std::string& where, uint16 parent, uint8 depth, ParseState& state,
                      std::string& outError)
{
    if (depth >= AI::StateTreeProgram::kMaxDepth)
    {
        outError = where + ": the state is deeper than " + std::to_string(AI::StateTreeProgram::kMaxDepth) +
                   " levels. Move it up.";
        return false;
    }
    if (!CheckObject(value, where,
                     {"id", "name", "policy", "join", "enterIf", "program", "weight", "tasks", "transitions",
                      "modifiers", "utility", "option", "children"},
                     outError))
        return false;
    if (!value.contains("id"))
    {
        outError = where + ": the state has no 'id'. Give it a number that no other state in the file uses.";
        return false;
    }
    std::vector<AI::StateTreeDefinition::State>& states = state.Out.Definition.States;
    if (states.size() >= AI::kStateTreeNone - 1)
    {
        outError = where + ": the program has more than " + std::to_string(AI::kStateTreeNone - 1) +
                   " states; the limit is " + std::to_string(AI::kStateTreeNone - 1) +
                   ". Split the program into smaller programs.";
        return false;
    }
    const uint16 index = static_cast<uint16>(states.size());
    AI::StateTreeDefinition::State entry;
    AiStateTreeSource::StateText text;
    state.Text = &text;
    if (parent != AI::kStateTreeNone)
        entry.ParentId = states[parent].Id;
    if (!ReadInteger(value, "id", where, 0, AI::StateTreeDefinition::kNoParent - 1, entry.Id, outError) ||
        !ReadStateName(value, where, text.Name, outError) ||
        !ReadKeyword(value, "policy", where, kPolicies, false, entry.Policy, outError) ||
        !ReadKeyword(value, "join", where, kJoins, false, entry.Join, outError) ||
        !ReadCondition(value, "enterIf", where, state, entry.EnterCondition, text.EnterIfArguments, outError) ||
        !ReadFloat(value, "weight", where, entry.Weight, outError) ||
        !ParseList(value, "tasks", where, state, entry.Tasks, &ParseTask, outError) ||
        !ParseList(value, "transitions", where, state, entry.Transitions, &ParseTransition, outError) ||
        !ParseList(value, "modifiers", where, state, entry.Modifiers, &ParseModifier, outError))
        return false;
    if (const auto program = value.find("program");
        program != value.end() &&
        (!CheckRunState(value, where, outError) || !ParseProgram(*program, where + ".program", text, outError)))
        return false;
    if (const auto utility = value.find("utility"); utility != value.end() &&
                                                    !ParseUtility(*utility, where + ".utility", entry.Utility, outError))
        return false;
    const auto option = value.find("option");
    const bool parentIsUtility = parent != AI::kStateTreeNone && states[parent].Policy == AI::StateTreePolicy::Utility;
    if (option != value.end() && !parentIsUtility)
    {
        outError = where + ": 'option' is only for a child of a utility state. Remove it or set the parent's "
                           "policy to \"utility\".";
        return false;
    }
    if (parentIsUtility && !ParseOption(option != value.end() ? &*option : nullptr, where + ".option", state,
                                        states[parent].Utility, state.Out.States[parent].Curves, outError))
        return false;
    states.push_back(std::move(entry));
    state.Out.States.push_back(std::move(text));

    const Json children = value.value("children", Json::array());
    if (!children.is_array())
    {
        outError = where + ": 'children' is not a list. Write it as [ { \"id\": ... } ].";
        return false;
    }
    for (size_t child = 0; child < children.size(); ++child)
    {
        if (!ParseStateObject(children[child], where + ".children[" + std::to_string(child) + "]", index,
                              static_cast<uint8>(depth + 1), state, outError))
            return false;
    }
    return true;
}

// Writes the name at `index` of `names` as the field `key`; writes nothing for an index outside the list.
void WriteName(OrderedJson& object, const char* key, const std::vector<std::string>& names, uint16 index)
{
    if (index < names.size())
        object[key] = names[index];
}

// The arguments at `index` of `lists`; null past the end of the list.
const AiStateTreeSource::Arguments* ArgumentsAt(const std::vector<AiStateTreeSource::Arguments>& lists, size_t index)
{
    return index < lists.size() ? &lists[index] : nullptr;
}

OrderedJson WriteArgumentValue(const AiArgumentValue& value)
{
    if (const float32* number = std::get_if<float32>(&value))
        return WriteFloat(*number);
    if (const uint32* whole = std::get_if<uint32>(&value))
        return *whole;
    if (const GUID* asset = std::get_if<GUID>(&value))
        return OrderedJson{{"asset", asset->ToString()}};
    if (const AiEntityArgument* entity = std::get_if<AiEntityArgument>(&value))
        return OrderedJson{{"parameter", entity->Parameter}};
    const Mathematics::Vector3& vector = *std::get_if<Mathematics::Vector3>(&value);
    OrderedJson written = OrderedJson::array();
    for (const float32 component : vector.v)
        written.push_back(WriteFloat(component));
    return written;
}

// Writes the program's entity parameters as a list of { "id", "name" }.
OrderedJson WriteParameters(const std::vector<AiStateTreeSource::Parameter>& parameters)
{
    OrderedJson written = OrderedJson::array();
    for (const AiStateTreeSource::Parameter& parameter : parameters)
    {
        OrderedJson entry = OrderedJson::object();
        entry["id"] = parameter.Id;
        entry["name"] = parameter.Name;
        written.push_back(std::move(entry));
    }
    return written;
}

// Writes the "program" object of a state that runs a program.
OrderedJson WriteProgram(const AiStateTreeSource::StateText& text)
{
    OrderedJson written = OrderedJson::object();
    written["asset"] = text.Program.ToString();
    for (const AiStateTreeSource::ProgramParameter& parameter : text.ProgramParameters)
        written["parameters"].push_back(OrderedJson{{"id", parameter.Id}, {"parameter", parameter.Parameter}});
    return written;
}

// Writes a task or condition item: its name, or { "name", "arguments" } when the item gives arguments.
OrderedJson WriteReference(const std::string& name, const AiStateTreeSource::Arguments* arguments)
{
    if (arguments == nullptr || arguments->Empty())
        return name;
    OrderedJson written = OrderedJson::object();
    written["name"] = name;
    OrderedJson& values = written["arguments"];
    for (const auto& [argument, value] : *arguments)
        values[argument] = WriteArgumentValue(value);
    return written;
}

// Writes the condition at `index` of the condition names as the field `key`; writes nothing for an index outside the
// list.
void WriteCondition(OrderedJson& object, const char* key, const AiStateTreeSource& source, uint16 index,
                    const AiStateTreeSource::Arguments* arguments)
{
    if (index < source.ConditionNames.size())
        object[key] = WriteReference(source.ConditionNames[index], arguments);
}

OrderedJson WriteTransition(const AI::StateTreeDefinition::Transition& transition, const AiStateTreeSource& source,
                            const AiStateTreeSource::Arguments* arguments)
{
    OrderedJson written = OrderedJson::object();
    written["to"] = transition.TargetId;
    written["on"] = KeywordOf(kTriggers, transition.Trigger);
    switch (transition.Trigger)
    {
    case AI::StateTreeTrigger::Condition:
        WriteCondition(written, "condition", source, transition.Condition, arguments);
        break;
    case AI::StateTreeTrigger::Completion:
        if (transition.On != AI::StateTreeCompletion::Any)
            written["result"] = KeywordOf(kResults, transition.On);
        break;
    case AI::StateTreeTrigger::Timeout:
        written["ticks"] = transition.TimeoutTicks;
        break;
    case AI::StateTreeTrigger::Event:
        if (const GUID signal = EventSignal(source, transition.Event); !signal.IsNull())
        {
            written["on"] = kSignalKeyword;
            written[kSignalKeyword] = signal.ToString();
        }
        else
        {
            WriteName(written, "event", source.EventNames, transition.Event);
        }
        break;
    }
    return written;
}

OrderedJson WriteModifier(const AI::StateTreeModifier& modifier, const AiStateTreeSource& source,
                          const AiStateTreeSource::Arguments* arguments)
{
    OrderedJson written = OrderedJson::object();
    written["kind"] = KeywordOf(kModifiers, modifier.Kind);
    switch (modifier.Kind)
    {
    case AI::StateTreeModifierKind::AbortIf:
        WriteCondition(written, "condition", source, modifier.Condition, arguments);
        break;
    case AI::StateTreeModifierKind::Cooldown:
        written["ticks"] = modifier.Value;
        break;
    case AI::StateTreeModifierKind::Repeat:
        written["count"] = modifier.Value;
        break;
    }
    return written;
}

// Writes option `optionIndex` of the Utility state `parent`; null when the option has the default fields.
OrderedJson WriteOption(const AiStateTreeSource& source, uint16 parent, size_t optionIndex)
{
    const AI::OptionSet& options = source.Definition.States[parent].Utility;
    if (optionIndex >= options.Options.size())
        return nullptr;
    const AI::OptionSet::Option& option = options.Options[optionIndex];
    const AI::OptionSet::Option defaults;
    if (option.Weight == defaults.Weight && option.Rank == defaults.Rank && option.ConsiderationCount == 0)
        return nullptr;
    OrderedJson written = OrderedJson::object();
    if (option.Weight != defaults.Weight)
        written["weight"] = WriteFloat(option.Weight);
    if (option.Rank != defaults.Rank)
        written["rank"] = static_cast<uint32>(option.Rank);
    const std::vector<AiStateTreeSource::Curve>& curves = source.States[parent].Curves;
    const uint32 end = option.FirstConsideration + option.ConsiderationCount;
    for (uint32 index = option.FirstConsideration; index < end; ++index)
        written["considerations"].push_back(
            WriteConsideration(options.Considerations[index], curves[index], source.InputNames));
    return written;
}

OrderedJson WriteUtility(const AI::OptionSet& options)
{
    const AI::OptionSet defaults;
    OrderedJson written = OrderedJson::object();
    if (options.CommitmentMargin != defaults.CommitmentMargin)
        written["commitmentMargin"] = WriteFloat(options.CommitmentMargin);
    if (options.MinimumTicks != defaults.MinimumTicks)
        written["minimumTicks"] = options.MinimumTicks;
    if (options.NoiseMargin != defaults.NoiseMargin)
        written["noiseMargin"] = WriteFloat(options.NoiseMargin);
    return written;
}

// Writes state `index` and, depth first, its children; `children[s]` lists the children of state s in order.
// `option` is the state's option in its Utility parent, or null.
OrderedJson WriteState(const AiStateTreeSource& source, const std::vector<std::vector<uint16>>& children, uint16 index,
                       OrderedJson option)
{
    const AI::StateTreeDefinition::State& state = source.Definition.States[index];
    const AI::StateTreeDefinition::State defaults;
    const AiStateTreeSource::StateText noText;
    const AiStateTreeSource::StateText& text = index < source.States.size() ? source.States[index] : noText;
    OrderedJson written = OrderedJson::object();
    written["id"] = state.Id;
    if (!text.Name.empty())
        written["name"] = text.Name;
    if (state.Policy != defaults.Policy)
        written["policy"] = KeywordOf(kPolicies, state.Policy);
    if (state.Join != defaults.Join)
        written["join"] = KeywordOf(kJoins, state.Join);
    WriteCondition(written, "enterIf", source, state.EnterCondition, &text.EnterIfArguments);
    if (!text.Program.IsNull())
        written["program"] = WriteProgram(text);
    for (size_t task = 0; task < state.Tasks.size(); ++task)
    {
        if (state.Tasks[task] < source.TaskNames.size())
            written["tasks"].push_back(
                WriteReference(source.TaskNames[state.Tasks[task]], ArgumentsAt(text.TaskArguments, task)));
    }
    for (size_t transition = 0; transition < state.Transitions.size(); ++transition)
        written["transitions"].push_back(WriteTransition(state.Transitions[transition], source,
                                                         ArgumentsAt(text.TransitionArguments, transition)));
    for (size_t modifier = 0; modifier < state.Modifiers.size(); ++modifier)
        written["modifiers"].push_back(
            WriteModifier(state.Modifiers[modifier], source, ArgumentsAt(text.ModifierArguments, modifier)));
    if (state.Weight != defaults.Weight)
        written["weight"] = WriteFloat(state.Weight);
    if (OrderedJson utility = WriteUtility(state.Utility); !utility.empty())
        written["utility"] = std::move(utility);
    if (!option.is_null())
        written["option"] = std::move(option);
    const bool utilityParent = state.Policy == AI::StateTreePolicy::Utility;
    for (size_t child = 0; child < children[index].size(); ++child)
        written["children"].push_back(WriteState(source, children, children[index][child],
                                                 utilityParent ? WriteOption(source, index, child) : nullptr));
    return written;
}

// Refuses `value` when it is not finite: the file format holds only finite numbers.
bool CheckFinite(float32 value, const std::string& where, const char* key, std::string& outError)
{
    if (std::isfinite(value))
        return true;
    outError = where + ": '" + key + "' is not a finite number. Write a finite number such as 1.0.";
    return false;
}

// Refuses the first argument value of `arguments` with a float that is not finite.
bool CheckArgumentFloats(const AiStateTreeSource::Arguments& arguments, const std::string& where, std::string& outError)
{
    for (const auto& [name, value] : arguments)
    {
        const std::string key = "arguments." + name;
        if (const float32* number = std::get_if<float32>(&value);
            number != nullptr && !CheckFinite(*number, where, key.c_str(), outError))
            return false;
        if (const Mathematics::Vector3* vector = std::get_if<Mathematics::Vector3>(&value))
        {
            for (const float32 component : vector->v)
            {
                if (!CheckFinite(component, where, key.c_str(), outError))
                    return false;
            }
        }
    }
    return true;
}

// Refuses the first float of `source` that the file writes and that is not finite.
bool CheckFloats(const AiStateTreeSource& source, std::string& outError)
{
    for (size_t index = 0; index < source.Definition.States.size(); ++index)
    {
        const AI::StateTreeDefinition::State& state = source.Definition.States[index];
        const AI::OptionSet& options = state.Utility;
        const std::string where = StateRefusalName(source, index);
        if (!CheckFinite(state.Weight, where, "weight", outError) ||
            !CheckFinite(options.CommitmentMargin, where, "commitmentMargin", outError) ||
            !CheckFinite(options.NoiseMargin, where, "noiseMargin", outError))
            return false;
        for (const AI::OptionSet::Option& option : options.Options)
        {
            if (!CheckFinite(option.Weight, where + ", option", "weight", outError))
                return false;
        }
        for (const AI::OptionSet::Consideration& consideration : options.Considerations)
        {
            if (!CheckFinite(consideration.Min, where + ", consideration", "min", outError) ||
                !CheckFinite(consideration.Max, where + ", consideration", "max", outError))
                return false;
        }
        if (index >= source.States.size())
            continue;
        const AiStateTreeSource::StateText& text = source.States[index];
        for (const AiStateTreeSource::Curve& curve : text.Curves)
        {
            if (!CheckFinite(curve.Shape, where + ", curve", "shape", outError) ||
                !CheckFinite(curve.Midpoint, where + ", curve", "midpoint", outError))
                return false;
        }
        if (!CheckArgumentFloats(text.EnterIfArguments, where, outError))
            return false;
        for (const auto* lists : {&text.TaskArguments, &text.TransitionArguments, &text.ModifierArguments})
        {
            for (const AiStateTreeSource::Arguments& arguments : *lists)
            {
                if (!CheckArgumentFloats(arguments, where, outError))
                    return false;
            }
        }
    }
    return true;
}

// Reads the optional "parameters" list of the file: each entry { "id", "name" }, with an id and a name of its own.
bool ParseParameters(const Json& file, std::vector<AiStateTreeSource::Parameter>& out, std::string& outError)
{
    const Json list = file.value("parameters", Json::array());
    if (!list.is_array())
    {
        outError = "parameters: the value is not a list. Write it as [ { \"id\": 1, \"name\": \"Gate\" } ].";
        return false;
    }
    if (list.size() > Components::AiEntityParameters::kCapacity)
    {
        outError = "parameters: the program has " + std::to_string(list.size()) + " entity parameters; the limit is " +
                   std::to_string(Components::AiEntityParameters::kCapacity) + ". Remove parameters or split the program.";
        return false;
    }
    for (size_t index = 0; index < list.size(); ++index)
    {
        const std::string where = "parameters[" + std::to_string(index) + "]";
        AiStateTreeSource::Parameter parameter;
        if (!CheckObject(list[index], where, {"id", "name"}, outError))
            return false;
        if (!list[index].contains("id"))
        {
            outError = where + ": the parameter has no 'id'. Give it a number that no other parameter uses.";
            return false;
        }
        if (!ReadInteger(list[index], "id", where, 0, std::numeric_limits<uint32>::max(), parameter.Id, outError) ||
            !ReadName(list[index], "name", where, parameter.Name, outError))
            return false;
        for (const AiStateTreeSource::Parameter& earlier : out)
        {
            const std::string same = earlier.Id == parameter.Id     ? "the id " + std::to_string(parameter.Id)
                                     : earlier.Name == parameter.Name ? "the name '" + parameter.Name + "'"
                                                                      : std::string();
            if (!same.empty())
            {
                outError = where + ": another parameter has " + same + ". Give each parameter an id and a name of "
                                                                       "its own.";
                return false;
            }
        }
        out.push_back(std::move(parameter));
    }
    return true;
}

} // namespace

bool ParseAiStateTreeSource(std::string_view text, AiStateTreeSource& out, std::string& outError)
{
    out = {};
    Json root;
    if (!Serialization::ParseJson(text, root, outError))
    {
        outError = "the file is not JSON: " + outError;
        return false;
    }
    if (!CheckObject(root, "the file", {"entityCells", "parameters", "root"}, outError))
        return false;
    if (const std::string repeated = Serialization::FirstRepeatedKey(text); !repeated.empty())
    {
        outError = "the file: the field '" + repeated + "' is written twice in one object. Keep one.";
        return false;
    }
    if (!root.contains("root"))
    {
        outError = "the file has no 'root'. Write the root state as \"root\": { \"id\": 1, ... }.";
        return false;
    }
    if (!ParseParameters(root, out.Parameters, outError) || !ReadEntityCellList(root, out.EntityCells, outError))
        return false;
    // The cooldowns take the last cells of each agent, so AiDecideSystem checks them against the agent's cells.
    if (const std::string conflict = FindEntityCellConflict(out.EntityCells, AiProgram::kNoCell, 0); !conflict.empty())
    {
        outError = "entityCells: " + conflict;
        return false;
    }
    ParseState state{out, {}, {}, {}};
    return ParseStateObject(root["root"], "root", AI::kStateTreeNone, 0, state, outError);
}

bool WriteAiStateTree(const AiStateTreeSource& source, std::string& outText, std::string& outError)
{
    if (!CheckFloats(source, outError))
        return false;
    const std::vector<AI::StateTreeDefinition::State>& states = source.Definition.States;
    OrderedJson file = OrderedJson::object();
    if (!source.Parameters.empty())
        file["parameters"] = WriteParameters(source.Parameters);
    if (!source.EntityCells.empty())
        file["entityCells"] = source.EntityCells;
    if (!states.empty())
    {
        FastHashMap<uint32, uint16> indexOfId;
        for (uint16 index = 0; index < states.size(); ++index)
            indexOfId.emplace(states[index].Id, index);
        std::vector<std::vector<uint16>> children(states.size());
        for (uint16 index = 1; index < states.size(); ++index)
        {
            if (const auto parent = indexOfId.find(states[index].ParentId); parent != indexOfId.end())
                children[parent->second].push_back(index);
        }
        file["root"] = WriteState(source, children, 0, nullptr);
    }
    outText = file.dump(2) + "\n";
    return true;
}

bool ParseAiStateTree(std::string_view text, AiStateTreeData& out, std::string& outError)
{
    out = {};
    if (!ParseAiStateTreeSource(text, out.Source, outError))
        return false;
    AI::StateTreeCompileError error;
    if (!CompileAiStateTree(out.Source, out.Program, error))
    {
        outError = "the program: " + error.Message;
        return false;
    }
    return true;
}

bool CompileAiStateTree(const AiStateTreeSource& source, AI::StateTreeProgram& out, AI::StateTreeCompileError& outError)
{
    if (AI::StateTreeProgram::Compile(source.Definition, out, outError))
        return true;
    // The compiler leads the refusal of a state with "state <id>:"; only the source knows the state's name.
    const std::string lead = "state " + std::to_string(outError.StateId);
    const std::vector<AI::StateTreeDefinition::State>& states = source.Definition.States;
    for (size_t index = 0; index < states.size(); ++index)
    {
        if (states[index].Id != outError.StateId)
            continue;
        if (outError.Message.starts_with(lead + ":"))
            outError.Message = StateRefusalName(source, index) + outError.Message.substr(lead.size());
        break;
    }
    return false;
}

std::string_view TriggerKeyword(AI::StateTreeTrigger trigger)
{
    return KeywordOf(kTriggers, trigger);
}

GUID EventSignal(const AiStateTreeSource& source, size_t event)
{
    return event < source.EventSignals.size() ? source.EventSignals[event] : GUID();
}

std::string StateTitle(const AiStateTreeSource& source, size_t index)
{
    if (index < source.States.size() && !source.States[index].Name.empty())
        return source.States[index].Name;
    return "State " + std::to_string(source.Definition.States[index].Id);
}

std::string StateRefusalName(const AiStateTreeSource& source, size_t index)
{
    const std::string id = std::to_string(source.Definition.States[index].Id);
    if (index < source.States.size() && !source.States[index].Name.empty())
        return source.States[index].Name + " (state " + id + ")";
    return "State " + id;
}

std::string_view RegistrationMacro(std::string_view kind)
{
    for (const auto& [name, macro] : kRegistrationMacros)
    {
        if (name == kind)
            return macro;
    }
    assert(false && "RegistrationMacro: the kind is not input, task, condition or event");
    return {};
}

} // namespace GameEngine::AIECS
