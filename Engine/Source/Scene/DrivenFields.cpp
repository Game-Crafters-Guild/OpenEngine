#include "Scene/DrivenFields.h"

#include "Core/Engine.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "Scene/DrivenFieldListerLedger.h"
#include "Scene/PrefabOverrideRecords.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneIOContext.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Scripting/AbiMainThread.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/FormatNumber.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cassert>
#include <string>
#include <tuple>

namespace GameEngine::Scene
{
namespace
{
// A registered lister and the stamp of the module load that registered it (ECS/ModuleRegistration.h): the lister is
// code in that module's image, so the purge drops it before the image unmaps.
struct ListerEntry
{
    DrivenFieldLister Lister = nullptr;
    ECS::ModuleRegistrationStamp Module;
};

FlatMap<ECS::ComponentTypeId, ListerEntry>& Listers()
{
    static FlatMap<ECS::ComponentTypeId, ListerEntry> s_Listers;
    return s_Listers;
}

bool OnMainThread()
{
    return ScriptingAbi::OnEngineMainThreadFor(EngineCore::GetInstance());
}

// The name of `type` in a message: its scene token, else its id in hexadecimal.
std::string TypeName(ECS::ComponentTypeId type)
{
    const std::string_view token = SceneSchemaRegistry::SchemaTokenForComponentType(type);
    return token.empty() ? "component type 0x" + FormatHex(type) : std::string(token);
}

std::string StampName(const ECS::ModuleRegistrationStamp& stamp)
{
    return stamp.IsSet() ? "module '" + stamp.ModuleId + "'" : std::string("the engine");
}

bool EntryBefore(const DrivenFieldList::Entry& left, const DrivenFieldList::Entry& right)
{
    return std::tie(left.Target, left.TargetType, left.Property, left.Driver, left.DriverType) <
           std::tie(right.Target, right.TargetType, right.Property, right.Driver, right.DriverType);
}

bool TargetBefore(const DrivenFieldList::Entry& entry, ECS::EntityHandle target)
{
    return entry.Target < target;
}

bool TargetAfter(ECS::EntityHandle target, const DrivenFieldList::Entry& entry)
{
    return target < entry.Target;
}

// The id that the save of `context` gives `entity`, or empty.
std::string SavedId(const SceneWriteContext& context, ECS::EntityHandle entity)
{
    if (!context.EntityTagById)
        return {};
    const auto id = context.EntityTagById->find(entity);
    return id == context.EntityTagById->end() ? std::string() : id->second;
}

// Logs an error when the schema of `entry`'s component writes no line and has no form field with `entry`'s key, once
// in a process for each component and key. A target without the component is not checked.
void CheckDrivenKey(const ECS::World& world, const DrivenFieldList::Entry& entry, std::string_view key)
{
    static FlatSet<std::string> s_CheckedKeys;
    const std::string checkedKey = ToLowerAscii(key);
    if (s_CheckedKeys.Contains(checkedKey))
        return;
    const ISceneComponentSchema* schema = SceneSchemaRegistry::SchemaForComponentType(entry.TargetType);
    if (!schema || !schema->IsPresent(world, entry.Target))
        return;
    s_CheckedKeys.Insert(checkedKey);
    SceneWriteContext everyField = SceneWriteContext::WithoutWorld();
    everyField.WriteEveryField = true;
    std::vector<std::string> lines;
    schema->Serialize(world, entry.Target, everyField, lines);
    const bool written = std::any_of(lines.begin(), lines.end(), [key](const std::string& line)
                                     { return EqualsIgnoreCase(PrefabOverrideRecords::LineKey(line), key); });
    const std::span<const std::string_view> formFields = schema->GetFormFields();
    const bool formField = std::any_of(formFields.begin(), formFields.end(), [&entry](std::string_view field)
                                       { return EqualsIgnoreCase(field, entry.Property); });
    if (written || formField)
        return;
    Logger::Log::Error("The driven field lister of {} names the key '{}', which the scene schema of {} does not write. "
                       "Correct the key in the lister: it is the key of a line of a saved scene, after the dot.",
                       TypeName(entry.DriverType), key, schema->GetComponentName());
}
} // namespace

void RegisterDrivenFieldLister(ECS::ComponentTypeId driverType, DrivenFieldLister lister)
{
    assert(OnMainThread() && "Scene::RegisterDrivenFieldLister runs on the main thread only");
    if (driverType == 0 || lister == nullptr)
    {
        Logger::Log::Error("A driven field lister needs a component type and a function: the registration of {} is "
                           "ignored.",
                           TypeName(driverType));
        return;
    }
    const ECS::ModuleRegistrationStamp& active = ECS::GetActiveRegistrationModule();
    if (ListerEntry* registered = Listers().Find(driverType))
    {
        if (!active.Supersedes(registered->Module))
        {
            Logger::Log::Error("{} registers a second driven field lister for {}, which {} registered: the first stays. "
                               "Register one lister for a component type.",
                               StampName(active), TypeName(driverType), StampName(registered->Module));
            return;
        }
        *registered = ListerEntry{lister, active};
        return;
    }
    Listers().InsertOrAssign(driverType, ListerEntry{lister, active});
}

std::size_t PurgeModuleDrivenFieldListers(std::string_view moduleId, std::uint64_t generation)
{
    if (moduleId.empty())
        return 0;
    return Listers().EraseIf([moduleId, generation](ECS::ComponentTypeId, const ListerEntry& entry)
                             { return entry.Module.Matches(moduleId, generation); });
}

std::size_t CountSupersededModuleDrivenFieldListers(std::string_view moduleId, std::uint64_t currentGeneration)
{
    if (moduleId.empty())
        return 0;
    std::size_t stale = 0;
    for (const auto& [type, entry] : Listers())
    {
        if (entry.Module.ModuleId == moduleId && entry.Module.Generation < currentGeneration)
            ++stale;
    }
    return stale;
}

void CollectDrivenFields(ECS::World& world, DrivenFieldList& out)
{
    assert(OnMainThread() && "Scene::CollectDrivenFields runs on the main thread only");
    EnsureBuiltInSchemasRegistered();
    out.WorldId = world.GetWorldId();
    out.Entries.clear();
    std::vector<DrivenField> fields;
    for (const auto& [driverType, entry] : Listers())
    {
        fields.clear();
        entry.Lister(world, fields);
        for (const DrivenField& field : fields)
            out.Entries.push_back({field.Target, field.TargetType, std::string(field.Property), field.Driver, driverType});
    }
    std::sort(out.Entries.begin(), out.Entries.end(), EntryBefore);
}

bool HasDrivenLines(const SceneWriteContext& context, const ECS::World& world, ECS::EntityHandle entity)
{
    const DrivenFieldList& list = context.DrivenFields;
    if (list.Entries.empty() || list.WorldId != world.GetWorldId())
        return false;
    const auto first = std::lower_bound(list.Entries.begin(), list.Entries.end(), entity, TargetBefore);
    return first != list.Entries.end() && first->Target == entity;
}

void RemoveDrivenLines(const SceneWriteContext& context, const ECS::World& world, ECS::EntityHandle entity,
                       std::vector<std::string>& lines)
{
    const DrivenFieldList& list = context.DrivenFields;
    if (list.Entries.empty() || list.WorldId != world.GetWorldId())
        return;
    const auto first = std::lower_bound(list.Entries.begin(), list.Entries.end(), entity, TargetBefore);
    const auto last = std::upper_bound(first, list.Entries.end(), entity, TargetAfter);
    for (auto entry = first; entry != last; ++entry)
    {
        const std::string_view token = SceneSchemaRegistry::SchemaTokenForComponentType(entry->TargetType);
        if (token.empty())
            continue;
        const std::string key = std::string(token) + "." + entry->Property;
        const auto line = std::find_if(lines.begin(), lines.end(), [&key](const std::string& text)
                                       { return EqualsIgnoreCase(PrefabOverrideRecords::LineKey(text), key); });
        if (line == lines.end())
        {
            CheckDrivenKey(world, *entry, key);
            continue;
        }
        if (context.LinesLeftOut)
            context.LinesLeftOut->push_back({SavedId(context, entity), std::string(PrefabOverrideRecords::LineKey(*line)),
                                             SavedId(context, entry->Driver), entity, entry->Driver, entry->DriverType});
        lines.erase(line);
    }
}

} // namespace GameEngine::Scene
