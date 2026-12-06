#include "AiArgumentResolver.h"

#include "AI/StateTree/StateTreeCompileError.h"
#include "AI/StateTree/StateTreeDefinition.h"
#include "AIECS/AiStateTreeProgram.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeSource.h"
#include "AssetCore/AssetTypes.h"
#include "Logger/Logger.h"
#include "Types/FlatMap.h"
#include "Types/Fnv1a.h"
#include "Types/FormatNumber.h"
#include "Types/FunctionRef.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <functional>
#include <optional>
#include <string>
#include <variant>

namespace GameEngine::AIECS
{

namespace
{

// The parameter id of an Entity argument that names no parameter.
constexpr uint32 kNoParameter = 0xFFFFFFFFu;

AiArgumentType TypeOf(const AiArgumentValue& value)
{
    return static_cast<AiArgumentType>(value.index());
}

// The words of a value of `type` in a refusal.
const char* TypeWords(AiArgumentType type)
{
    switch (type)
    {
    case AiArgumentType::Number: return "a number";
    case AiArgumentType::WholeNumber: return "a whole number";
    case AiArgumentType::Vector3: return "a list of three numbers";
    case AiArgumentType::Asset: return "an asset";
    case AiArgumentType::Entity: return "an entity parameter";
    }
    return "";
}

// How a file writes a value of `type`, as the fix of a value of another type.
const char* TypeFix(AiArgumentType type)
{
    switch (type)
    {
    case AiArgumentType::Number: return "Write a number, such as 0.5.";
    case AiArgumentType::WholeNumber: return "Write a whole number of 0 or more, such as 20.";
    case AiArgumentType::Vector3: return "Write a list of three numbers, such as [1, 0, 2].";
    case AiArgumentType::Asset: return "Write { \"asset\": \"<GUID>\" } with the GUID of an asset of the project.";
    case AiArgumentType::Entity: return "Write { \"parameter\": <id> } with the id of a parameter in \"parameters\".";
    }
    return "";
}

// A float as a file writes it: a whole value in fixed form with ".0", never with an exponent.
std::string NumberText(float32 number)
{
    if (std::isfinite(number) && std::trunc(number) == number)
        return FormatFixedPlaces(number, 1);
    return FormatFloat(number);
}

// The value as a file writes it, for a refusal.
std::string ValueText(const AiArgumentValue& value)
{
    if (const float32* number = std::get_if<float32>(&value))
        return NumberText(*number);
    if (const uint32* whole = std::get_if<uint32>(&value))
        return std::to_string(*whole);
    if (const GUID* asset = std::get_if<GUID>(&value))
        return "{ \"asset\": \"" + asset->ToString() + "\" }";
    if (const AiEntityArgument* entity = std::get_if<AiEntityArgument>(&value))
        return "{ \"parameter\": " + std::to_string(entity->Parameter) + " }";
    const Mathematics::Vector3& vector = *std::get_if<Mathematics::Vector3>(&value);
    return "[" + NumberText(vector.x) + ", " + NumberText(vector.y) + ", " + NumberText(vector.z) + "]";
}

bool IsFiniteValue(const AiArgumentValue& value)
{
    if (const float32* number = std::get_if<float32>(&value))
        return std::isfinite(*number);
    const Mathematics::Vector3* vector = std::get_if<Mathematics::Vector3>(&value);
    return vector == nullptr || (std::isfinite(vector->x) && std::isfinite(vector->y) && std::isfinite(vector->z));
}

// True when the two values have the same type and the same bits, as HashValue hashes them: 0.0 and -0.0 differ.
bool SameValue(const AiArgumentValue& left, const AiArgumentValue& right)
{
    if (left.index() != right.index())
        return false;
    if (const Mathematics::Vector3* vector = std::get_if<Mathematics::Vector3>(&left))
    {
        const Mathematics::Vector3& other = *std::get_if<Mathematics::Vector3>(&right);
        return std::bit_cast<uint32>(vector->x) == std::bit_cast<uint32>(other.x) &&
               std::bit_cast<uint32>(vector->y) == std::bit_cast<uint32>(other.y) &&
               std::bit_cast<uint32>(vector->z) == std::bit_cast<uint32>(other.z);
    }
    if (const float32* number = std::get_if<float32>(&left))
        return std::bit_cast<uint32>(*number) == std::bit_cast<uint32>(*std::get_if<float32>(&right));
    if (const GUID* asset = std::get_if<GUID>(&left))
        return *asset == *std::get_if<GUID>(&right);
    if (const AiEntityArgument* entity = std::get_if<AiEntityArgument>(&left))
        return *entity == *std::get_if<AiEntityArgument>(&right);
    return *std::get_if<uint32>(&left) == *std::get_if<uint32>(&right);
}

AiArgumentValue ZeroValue(AiArgumentType type)
{
    switch (type)
    {
    case AiArgumentType::Number: return 0.0f;
    case AiArgumentType::WholeNumber: return uint32{0};
    case AiArgumentType::Vector3: return Mathematics::Vector3();
    case AiArgumentType::Asset: return GUID();
    // No parameter has the id: AiArguments::GetEntity gives an invalid handle.
    case AiArgumentType::Entity: return AiEntityArgument{kNoParameter};
    }
    return 0.0f;
}

uint64 HashValue(uint64 hash, const AiArgumentValue& value)
{
    if (const float32* number = std::get_if<float32>(&value))
        return Hashing::Fnv1a64Value(hash, *number);
    if (const uint32* whole = std::get_if<uint32>(&value))
        return Hashing::Fnv1a64Value(hash, *whole);
    if (const GUID* asset = std::get_if<GUID>(&value))
        return Hashing::Fnv1a64Value(hash, asset->GetData());
    if (const AiEntityArgument* entity = std::get_if<AiEntityArgument>(&value))
        return Hashing::Fnv1a64Value(hash, *entity);
    const Mathematics::Vector3& vector = *std::get_if<Mathematics::Vector3>(&value);
    for (const float32 component : vector.v)
        hash = Hashing::Fnv1a64Value(hash, component);
    return hash;
}

// `value` as a value of `type`: a whole number for a Number becomes a float. Empty when the file's form does not fit.
std::optional<AiArgumentValue> ConvertValue(const AiArgumentValue& value, AiArgumentType type)
{
    if (TypeOf(value) == type)
        return value;
    if (type == AiArgumentType::Number && TypeOf(value) == AiArgumentType::WholeNumber)
        return static_cast<float32>(*std::get_if<uint32>(&value));
    return std::nullopt;
}

// The index of the argument `name` in `arguments`, or arguments.size().
size_t FindArgument(const std::vector<AiRegistry::NamedArgument>& arguments, std::string_view name)
{
    const auto it = std::find_if(arguments.begin(), arguments.end(),
                                 [name](const AiRegistry::NamedArgument& argument) { return argument.Name == name; });
    return static_cast<size_t>(it - arguments.begin());
}

// The index of the parameter `id` in `parameters`, or parameters.size().
size_t FindParameter(const std::vector<AiStateTreeSource::Parameter>& parameters, uint32 id)
{
    const auto it = std::find_if(parameters.begin(), parameters.end(),
                                 [id](const AiStateTreeSource::Parameter& parameter) { return parameter.Id == id; });
    return static_cast<size_t>(it - parameters.begin());
}

// The value of each argument: the file's value converted to the argument's type, else the default, appended to `out`.
// Each given value must convert, and each argument with no default must be given.
void AppendValues(const std::vector<AiRegistry::NamedArgument>& arguments, const AiStateTreeSource::Arguments* given,
                  std::vector<AiArgumentValue>& out)
{
    for (const AiRegistry::NamedArgument& argument : arguments)
    {
        const AiArgumentValue* value = given != nullptr ? given->Find(argument.Name) : nullptr;
        if (value != nullptr)
            out.push_back(*ConvertValue(*value, argument.Type));
        else
            out.push_back(*argument.Default);
    }
}

// The arguments of the item at `index` of `lists`; null past the end of the list.
const AiStateTreeSource::Arguments* ItemArguments(const std::vector<AiStateTreeSource::Arguments>& lists, size_t index)
{
    return index < lists.size() ? &lists[index] : nullptr;
}

// The state whose item a refusal names: its name in a refusal, and its stable id.
struct ItemUser
{
    std::string Name;
    uint32 StateId = 0;
};

// Adds the refusal "<state> gives <what> <message>" of the item to `out`.
void AddArgumentRefusal(const ItemUser& user, const std::string& what, AI::StateTreeCompileItem item, uint16 itemIndex,
                        const std::string& message, std::vector<AI::StateTreeCompileError>& out)
{
    out.push_back({user.Name + " gives " + what + " " + message, user.StateId, item, itemIndex});
}

// What the check of an Asset or an Entity value reads: the file's parameters, and the project's assets (an empty
// lookup checks no asset).
struct ReferenceScope
{
    const std::vector<AiStateTreeSource::Parameter>& Parameters;
    const std::function<bool(const GUID& guid, AssetType& outType)>& Assets;
};

// The refusal of the Asset or Entity value `value` of `argument`, or empty when the parameter or the asset exists.
std::string CheckReference(const AiRegistry::NamedArgument& argument, const AiArgumentValue& value,
                           const ReferenceScope& scope)
{
    const std::string lead = ValueText(value) + " for the argument '" + argument.Name + "'";
    if (const AiEntityArgument* entity = std::get_if<AiEntityArgument>(&value))
    {
        if (FindParameter(scope.Parameters, entity->Parameter) != scope.Parameters.size())
            return {};
        std::vector<std::string> ids;
        for (const AiStateTreeSource::Parameter& parameter : scope.Parameters)
            ids.push_back(std::to_string(parameter.Id) + " (" + parameter.Name + ")");
        return lead + ", but the program has no parameter " + std::to_string(entity->Parameter) + ". Add { \"id\": " +
               std::to_string(entity->Parameter) + ", \"name\": \"<name>\" } to \"parameters\"" +
               (ids.empty() ? std::string(".") : ", or use one of its parameters: " + Join(ids, ", ") + ".");
    }
    const GUID* asset = std::get_if<GUID>(&value);
    AssetType type = AssetType::Unknown;
    if (asset == nullptr || !scope.Assets)
        return {};
    if (!scope.Assets(*asset, type))
        return lead + ", but the project has no asset with this GUID. Add the asset to the project, or choose an "
                      "asset that it has.";
    if (argument.AssetKind == AssetType::Unknown || type == argument.AssetKind)
        return {};
    return lead + ", which takes an asset of type " + AssetTypeToString(argument.AssetKind) +
           ", but the asset is of type " + AssetTypeToString(type) + ". Choose an asset of type " +
           AssetTypeToString(argument.AssetKind) + ".";
}

// Adds one refusal to `out` for each argument of `given` that `arguments` does not take, that has another type or
// that names a parameter or an asset that `scope` does not have, and for each argument of `arguments` with no
// default that `given` leaves out. `what` names the item ("the task 'Wait' (task 2)").
void CheckItemArguments(const std::vector<AiRegistry::NamedArgument>& arguments,
                        const AiStateTreeSource::Arguments* given, const ReferenceScope& scope, const ItemUser& user,
                        const std::string& what, AI::StateTreeCompileItem item, uint16 itemIndex,
                        std::vector<AI::StateTreeCompileError>& out)
{
    if (given != nullptr)
    {
        for (const auto& [name, value] : *given)
        {
            const size_t index = FindArgument(arguments, name);
            if (index == arguments.size())
            {
                std::vector<std::string_view> names;
                for (const AiRegistry::NamedArgument& argument : arguments)
                    names.push_back(argument.Name);
                AddArgumentRefusal(user, what, item, itemIndex,
                                   "the argument '" + name + "', which it does not take. " +
                                       (names.empty() ? std::string("It takes no arguments: remove \"arguments\".")
                                                      : "Use one of its arguments: " + Join(names, ", ") + "."),
                                   out);
                continue;
            }
            const AiArgumentType type = arguments[index].Type;
            if (!ConvertValue(value, type).has_value())
                AddArgumentRefusal(user, what, item, itemIndex,
                                   ValueText(value) + " for the argument '" + name + "', which takes " +
                                       TypeWords(type) + ". " + TypeFix(type),
                                   out);
            else if (std::string refusal = CheckReference(arguments[index], value, scope); !refusal.empty())
                AddArgumentRefusal(user, what, item, itemIndex, refusal, out);
        }
    }
    for (const AiRegistry::NamedArgument& argument : arguments)
    {
        if (!argument.Default.has_value() && (given == nullptr || given->Find(argument.Name) == nullptr))
            AddArgumentRefusal(user, what, item, itemIndex,
                               "no value for the argument '" + argument.Name +
                                   "', which has no default. Add it: \"arguments\": { \"" + argument.Name + "\": <" +
                                   TypeWords(argument.Type) + "> }.",
                               out);
    }
}

// One task or condition use of a file, with the arguments that the file gives it.
struct ItemUse
{
    ItemUser User;
    AI::StateTreeCompileItem Item = AI::StateTreeCompileItem::Program;
    uint16 ItemIndex = 0;
    bool IsTask = false;
    // The index in the file's TaskNames or ConditionNames.
    uint16 Name = 0;
    const AiStateTreeSource::Arguments* Given = nullptr;
    // The words of the item in a refusal: "the task 'Wait' (task 2)", "the condition 'Above' (enterIf)".
    std::string What;
};

// True when the transition tests its condition. Check and Resolve read a condition only of such an item.
bool TestsCondition(const AI::StateTreeDefinition::Transition& transition)
{
    return transition.Trigger == AI::StateTreeTrigger::Condition;
}

// True when the modifier tests its condition.
bool TestsCondition(const AI::StateTreeModifier& modifier)
{
    return modifier.Kind == AI::StateTreeModifierKind::AbortIf;
}

// Calls `visit` for the use of condition `condition` (an index in the file's ConditionNames) by `user`, when the file
// has the name. `place` names the field: "enterIf", "transition 2".
void VisitCondition(const AiStateTreeSource& source, const ItemUser& user, uint16 condition,
                    const AiStateTreeSource::Arguments* given, const std::string& place, AI::StateTreeCompileItem item,
                    uint16 itemIndex, FunctionRef<void(const ItemUse&)> visit)
{
    if (condition < source.ConditionNames.size())
        visit({user, item, itemIndex, false, condition, given,
               "the condition '" + source.ConditionNames[condition] + "' (" + place + ")"});
}

// Calls `visit` for each task and each tested condition of the file whose name is in the file's lists, state by
// state: enterIf, tasks, transitions, modifiers.
void ForEachItemUse(const AiStateTreeSource& source, FunctionRef<void(const ItemUse&)> visit)
{
    using Item = AI::StateTreeCompileItem;
    for (size_t index = 0; index < source.Definition.States.size(); ++index)
    {
        const AI::StateTreeDefinition::State& state = source.Definition.States[index];
        const AiStateTreeSource::StateText noText;
        const AiStateTreeSource::StateText& text = index < source.States.size() ? source.States[index] : noText;
        const ItemUser user{StateRefusalName(source, index), state.Id};
        VisitCondition(source, user, state.EnterCondition, &text.EnterIfArguments, "enterIf", Item::EnterCondition, 0,
                       visit);
        for (uint16 item = 0; item < state.Tasks.size(); ++item)
        {
            const uint16 kind = state.Tasks[item];
            if (kind < source.TaskNames.size())
                visit({user, Item::Task, item, true, kind, ItemArguments(text.TaskArguments, item),
                       "the task '" + source.TaskNames[kind] + "' (task " + std::to_string(item + 1) + ")"});
        }
        for (uint16 item = 0; item < state.Transitions.size(); ++item)
        {
            if (TestsCondition(state.Transitions[item]))
                VisitCondition(source, user, state.Transitions[item].Condition,
                               ItemArguments(text.TransitionArguments, item), "transition " + std::to_string(item + 1),
                               Item::Transition, item, visit);
        }
        for (uint16 item = 0; item < state.Modifiers.size(); ++item)
        {
            if (TestsCondition(state.Modifiers[item]))
                VisitCondition(source, user, state.Modifiers[item].Condition, ItemArguments(text.ModifierArguments, item),
                               "modifier " + std::to_string(item + 1), Item::Modifier, item, visit);
        }
    }
}

// Adds one refusal for each state whose "program" names an asset that `scope` does not have or that is not a program
// file, and for each entry of its "parameters" that names no parameter of the file.
void CheckRunStates(const AiStateTreeSource& source, const ReferenceScope& scope,
                    std::vector<AI::StateTreeCompileError>& out)
{
    for (size_t index = 0; index < source.States.size() && index < source.Definition.States.size(); ++index)
    {
        const AiStateTreeSource::StateText& text = source.States[index];
        if (text.Program.IsNull())
            continue;
        const ItemUser user{StateRefusalName(source, index), source.Definition.States[index].Id};
        if (std::string refusal = AiArgumentResolver::CheckRunFile(user.Name, text.Program, scope.Assets);
            !refusal.empty())
            out.push_back({std::move(refusal), user.StateId, AI::StateTreeCompileItem::State, 0});
        for (const AiStateTreeSource::ProgramParameter& given : text.ProgramParameters)
        {
            if (FindParameter(source.Parameters, given.Parameter) != source.Parameters.size())
                continue;
            const std::string id = std::to_string(given.Parameter);
            out.push_back({user.Name + " gives the parameter " + id + " of the file to the program that it runs, but "
                                       "the file has no parameter " + id + ". Add { \"id\": " + id +
                               ", \"name\": \"<name>\" } to \"parameters\", or use one of its parameters.",
                           user.StateId, AI::StateTreeCompileItem::State, 0});
        }
    }
}

// True when condition `index` of `out` is the condition `id` with `values`.
bool IsCondition(const AiStateTreeProgram& out, size_t index, uint16 id, const std::vector<AiArgumentValue>& values)
{
    const AiStateTreeProgram::ArgumentRange range = out.ConditionArguments[index];
    const auto first = out.Arguments.begin() + range.First;
    return out.Conditions[index] == id && std::equal(values.begin(), values.end(), first, first + range.Count, &SameValue);
}

// The index in `out` of the condition `id` with `values`; adds the condition when `out` has none with them.
// `byKey` maps a hash of (id, values) to the first condition with it; a hash that two conditions share scans `out`.
uint32 InternCondition(uint16 id, const std::vector<AiArgumentValue>& values, AiStateTreeProgram& out,
                       FastHashMap<uint64, uint32>& byKey)
{
    uint64 key = Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, id);
    for (const AiArgumentValue& value : values)
        key = HashValue(key, value);
    const uint32 added = static_cast<uint32>(out.Conditions.size());
    const auto [found, inserted] = byKey.try_emplace(key, added);
    if (!inserted)
    {
        if (IsCondition(out, found->second, id, values))
            return found->second;
        for (uint32 index = 0; index < added; ++index)
        {
            if (IsCondition(out, index, id, values))
                return index;
        }
    }
    out.Conditions.push_back(id);
    out.ConditionArguments.push_back({static_cast<uint32>(out.Arguments.size()), static_cast<uint32>(values.size())});
    out.Arguments.insert(out.Arguments.end(), values.begin(), values.end());
    return added;
}

// Sets the use of each entity parameter that `use` gives and that has no use yet in `outUses`.
void RecordUse(const ItemUse& use, const std::vector<AiStateTreeSource::Parameter>& parameters,
               std::vector<std::string>& outUses)
{
    if (use.Given == nullptr)
        return;
    for (const auto& [name, value] : *use.Given)
    {
        const AiEntityArgument* entity = std::get_if<AiEntityArgument>(&value);
        const size_t slot = entity != nullptr ? FindParameter(parameters, entity->Parameter) : parameters.size();
        if (slot >= parameters.size() || !outUses[slot].empty())
            continue;
        outUses[slot] = use.User.Name + " gives " + use.What + " the parameter '" + parameters[slot].Name + "' (id " +
                        std::to_string(entity->Parameter) + ")";
    }
}

// Fills out.ParameterIds and out.ParameterUses: the first item that gives each entity parameter, in the order of
// ForEachItemUse. A parameter that no item gives has an empty use.
void RecordParameterUses(const AiStateTreeSource& source, AiStateTreeProgram& out)
{
    out.ParameterIds.clear();
    for (const AiStateTreeSource::Parameter& parameter : source.Parameters)
        out.ParameterIds.push_back(parameter.Id);
    out.ParameterUses.assign(source.Parameters.size(), {});
    ForEachItemUse(source, [&source, &out](const ItemUse& use) { RecordUse(use, source.Parameters, out.ParameterUses); });
}

} // namespace

AiArgumentResolver::AiArgumentResolver(const AiRegistry& registry) : m_Registry(registry)
{
}

bool AiArgumentResolver::CopyArguments(const char* caller, const std::string& owner,
                                       std::span<const AiArgument> arguments, AiRegistry::ArgumentList& out)
{
    out = {};
    uint64 stamp = Hashing::kFnv1a64OffsetBasis;
    for (size_t index = 0; index < arguments.size(); ++index)
    {
        const AiArgument& argument = arguments[index];
        if (argument.Name.empty())
        {
            Logger::Log::Error("{}: argument {} of {} has no name, so nothing is added. Give it the key that a program "
                               "file writes in \"arguments\".",
                               caller, index, owner);
            return false;
        }
        if (FindArgument(out.Arguments, argument.Name) != out.Arguments.size())
        {
            Logger::Log::Error("{}: {} has two arguments named '{}', so nothing is added. Give each argument a name of "
                               "its own.",
                               caller, owner, argument.Name);
            return false;
        }
        if (argument.Default.has_value() &&
            (TypeOf(*argument.Default) != argument.Type || !IsFiniteValue(*argument.Default)))
        {
            Logger::Log::Error("{}: the default of the argument '{}' of {} is not {} with finite values, so nothing is "
                               "added. Give a default of the argument's type, or no default.",
                               caller, argument.Name, owner, TypeWords(argument.Type));
            return false;
        }
        if (argument.Type == AiArgumentType::Entity && argument.Default.has_value())
        {
            Logger::Log::Error("{}: the Entity argument '{}' of {} has a default, so nothing is added. Remove the "
                               "default: each agent gives the entity of the parameter that the program names.",
                               caller, argument.Name, owner);
            return false;
        }
        out.Arguments.push_back({std::string(argument.Name), argument.Type, argument.Default,
                                 std::string(argument.Caption), std::string(argument.Unit), argument.AssetKind});
        out.Defaults.push_back(argument.Default.value_or(ZeroValue(argument.Type)));
        out.HasRequired = out.HasRequired || !argument.Default.has_value();
        stamp = Hashing::Fnv1a64(argument.Name, stamp);
        stamp = Hashing::Fnv1a64Value(stamp, static_cast<uint8>(argument.Type));
        stamp = Hashing::Fnv1a64Value(stamp, static_cast<uint8>(argument.Default.has_value()));
        stamp = Hashing::Fnv1a64Value(stamp, argument.AssetKind);
        if (argument.Default.has_value())
            stamp = HashValue(stamp, *argument.Default);
    }
    out.Stamp = stamp;
    return true;
}

std::string AiArgumentResolver::CheckRunFile(const std::string& user, const GUID& file,
                                             const AiRegistry::AssetLookup& assets)
{
    AssetType type = AssetType::Unknown;
    if (!assets)
        return {};
    const std::string lead = user + " runs " + file.ToString();
    if (!assets(file, type))
        return lead + ", but the project has no asset with this GUID. Add the program file to the project, or name a "
                      ".scribe asset that it has.";
    if (type == AssetType::AiOptionSet)
        return lead + ", which is an option set file, and a state runs only a .scribe program. Write the options as "
                      "the children of a state with the policy \"utility\".";
    if (type != AssetType::AiStateTree)
        return lead + ", which is an asset of type " + AssetTypeToString(type) +
               ", and a state runs only a .scribe program. Name a .scribe asset.";
    return {};
}

std::vector<AI::StateTreeCompileError> AiArgumentResolver::Check(const AiStateTreeSource& source) const
{
    // A task or a condition that no loaded code registers has no arguments to check: CheckStateTreeNames refuses it.
    std::vector<const std::vector<AiRegistry::NamedArgument>*> taskArguments;
    for (const std::string& name : source.TaskNames)
    {
        const uint16 id = AiRegistry::FindName(m_Registry.m_TaskNames, name);
        taskArguments.push_back(id != AiRegistry::kNoId && m_Registry.m_Tasks[id].IsLoaded()
                                    ? &m_Registry.m_Tasks[id].Arguments.Arguments
                                    : nullptr);
    }
    std::vector<const std::vector<AiRegistry::NamedArgument>*> conditionArguments;
    for (const std::string& name : source.ConditionNames)
    {
        const uint16 id = AiRegistry::FindName(m_Registry.m_ConditionNames, name);
        conditionArguments.push_back(id != AiRegistry::kNoId && m_Registry.m_Conditions[id].IsLoaded() ? &m_Registry.m_Conditions[id].Arguments.Arguments
                                                                              : nullptr);
    }
    std::vector<AI::StateTreeCompileError> refusals;
    const ReferenceScope scope{source.Parameters, m_Registry.m_AssetLookup};
    ForEachItemUse(source,
                   [&taskArguments, &conditionArguments, &scope, &refusals](const ItemUse& use)
                   {
                       const auto& lists = use.IsTask ? taskArguments : conditionArguments;
                       if (lists[use.Name] != nullptr)
                           CheckItemArguments(*lists[use.Name], use.Given, scope, use.User, use.What, use.Item,
                                              use.ItemIndex, refusals);
                   });
    CheckRunStates(source, scope, refusals);
    return refusals;
}

void AiArgumentResolver::RemapCondition(uint16& condition, const std::vector<uint16>& conditionIds,
                                        const AiStateTreeSource::Arguments* given, ConditionScratch& scratch,
                                        AiStateTreeProgram& out) const
{
    if (condition >= conditionIds.size())
        return;
    scratch.Values.clear();
    AppendValues(m_Registry.m_Conditions[conditionIds[condition]].Arguments.Arguments, given, scratch.Values);
    // An index past the 16-bit range is refused after the remap, so its cast does not matter.
    condition = static_cast<uint16>(InternCondition(conditionIds[condition], scratch.Values, out, scratch.ByKey));
}

bool AiArgumentResolver::Resolve(const AiStateTreeData& data, AiStateTreeProgram& out,
                                 AI::StateTreeCompileError& outError) const
{
    const AiStateTreeSource& source = data.Source;
    const std::vector<uint16> conditionIds =
        AiRegistry::ResolveCheckedNames(source.ConditionNames, m_Registry.m_ConditionNames);
    out.Arguments.clear();
    out.Conditions.clear();
    out.ConditionArguments.clear();
    // The program compiles from a copy of the definition whose condition indices name the conditions of `out`.
    ConditionScratch scratch;
    AI::StateTreeDefinition definition = source.Definition;
    // A task kind is an index in the file's names; the registry id names the same task in each program.
    definition.TaskKinds.reserve(out.Tasks.size());
    for (const uint16 id : out.Tasks)
        definition.TaskKinds.push_back({id, m_Registry.m_Tasks[id].Definition.MemoryCells});
    for (size_t index = 0; index < definition.States.size(); ++index)
    {
        AI::StateTreeDefinition::State& state = definition.States[index];
        const AiStateTreeSource::StateText noText;
        const AiStateTreeSource::StateText& text = index < source.States.size() ? source.States[index] : noText;
        RemapCondition(state.EnterCondition, conditionIds, &text.EnterIfArguments, scratch, out);
        for (size_t item = 0; item < state.Transitions.size(); ++item)
        {
            AI::StateTreeDefinition::Transition& transition = state.Transitions[item];
            if (TestsCondition(transition))
                RemapCondition(transition.Condition, conditionIds, ItemArguments(text.TransitionArguments, item),
                               scratch, out);
            else
                transition.Condition = AI::kStateTreeNone;
        }
        for (size_t item = 0; item < state.Modifiers.size(); ++item)
        {
            AI::StateTreeModifier& modifier = state.Modifiers[item];
            if (TestsCondition(modifier))
                RemapCondition(modifier.Condition, conditionIds, ItemArguments(text.ModifierArguments, item), scratch,
                               out);
            else
                modifier.Condition = AI::kStateTreeNone;
        }
    }
    // A condition index is 16 bits, and kStateTreeNone is "no condition": the last index is kStateTreeNone - 1.
    if (out.Conditions.size() > AI::kStateTreeNone)
    {
        outError = {"the program has " + std::to_string(out.Conditions.size()) +
                        " condition uses with distinct values; the limit is " + std::to_string(AI::kStateTreeNone) +
                        ". Split the program into smaller programs.",
                    AI::StateTreeCompileError::kNoState, AI::StateTreeCompileItem::Program, 0};
        return false;
    }
    if (!AI::StateTreeProgram::Compile(definition, out.Program, outError))
        return false;

    // The tasks of each program state, in program order, with the values of the file's state of the same id.
    FlatMap<uint32, uint16> indexOfId;
    indexOfId.Reserve(source.Definition.States.size());
    for (uint16 index = 0; index < source.Definition.States.size(); ++index)
        indexOfId.InsertOrAssign(source.Definition.States[index].Id, index);
    out.TaskArguments.assign(out.Program.GetTasks().size(), {});
    for (const AI::StateTreeProgram::State& state : out.Program.GetStates())
    {
        const uint16 index = *indexOfId.Find(state.StableId);
        const std::vector<AiStateTreeSource::Arguments>* given =
            index < source.States.size() ? &source.States[index].TaskArguments : nullptr;
        for (uint16 item = 0; item < state.TaskCount; ++item)
        {
            const uint16 id = out.Tasks[source.Definition.States[index].Tasks[item]];
            const size_t first = out.Arguments.size();
            AppendValues(m_Registry.m_Tasks[id].Arguments.Arguments, given ? ItemArguments(*given, item) : nullptr,
                         out.Arguments);
            out.TaskArguments[state.FirstTask + item] = {static_cast<uint32>(first),
                                                         static_cast<uint32>(out.Arguments.size() - first)};
        }
    }
    out.TaskStamps.clear();
    for (const uint16 id : out.Tasks)
        out.TaskStamps.push_back(m_Registry.m_Tasks[id].Arguments.Stamp);
    out.ConditionStamps.clear();
    for (const uint16 id : out.Conditions)
        out.ConditionStamps.push_back(m_Registry.m_Conditions[id].Arguments.Stamp);
    RecordParameterUses(source, out);
    return true;
}

} // namespace GameEngine::AIECS
