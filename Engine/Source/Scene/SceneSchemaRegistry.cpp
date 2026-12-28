#include "Scene/SceneSchemaRegistry.h"

#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "Scene/ReflectionSceneSchema.h"
#include "Scene/SceneComponentNames.h"
#include "Types/NearestName.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <numeric>
#include <unordered_map>
#include <utility>
#include <vector>

namespace GameEngine::Scene
{
namespace
{
// A registered schema + the module/generation stamp active when it was
// registered (C12): hand-written schema objects live in the registering
// module's image, so the loader's abort-purge must drop them before that image
// unmaps, and a stale-generation entry blocks the image's unload.
struct SchemaEntry
{
    std::unique_ptr<ISceneComponentSchema> Schema;
    ECS::ModuleRegistrationStamp Module;
};

static std::unordered_map<std::string, SchemaEntry>& Schemas()
{
    static std::unordered_map<std::string, SchemaEntry> s;
    return s;
}

// Component type -> registry key of the schema that states it (GetOwnedComponentType); the last one when two schemas
// state one type. Maintained alongside Schemas() under SchemasMutex.
static std::unordered_map<ECS::ComponentTypeId, std::string>& OwnedTypes()
{
    static std::unordered_map<ECS::ComponentTypeId, std::string> s;
    return s;
}

static std::mutex& SchemasMutex()
{
    static std::mutex m;
    return m;
}

// The synthesized reflection schemas of a component type: one for its short name, one for its full name. An entry stays
// for the process lifetime, so GetComponentName()'s string_view (into the schema's owned m_Name) stays valid.
using ReflectionSchemasOfType = std::vector<std::unique_ptr<ReflectionSceneSchema>>;

static std::unordered_map<ECS::ComponentTypeId, ReflectionSchemasOfType>& ReflectionSchemas()
{
    static std::unordered_map<ECS::ComponentTypeId, ReflectionSchemasOfType> s;
    return s;
}

// The names in files of the components that are registered now, under SchemasMutex.
struct ComponentNamesCache
{
    SceneComponentNames Names;
    std::uint64_t Revision = 0; // ComponentFieldRegistry::GetNamesRevision of Names
    bool IsCurrent = false;     // false after a change of Schemas()
};

static ComponentNamesCache& NamesCache()
{
    static ComponentNamesCache s;
    return s;
}

// Caller must hold SchemasMutex.
static const SceneComponentNames& ComponentNamesLocked()
{
    ComponentNamesCache& cache = NamesCache();
    const std::uint64_t revision = ECS::ComponentFieldRegistry::GetNamesRevision();
    if (cache.IsCurrent && cache.Revision == revision)
        return cache.Names;
    SceneComponentNames::FormatTypes formats;
    for (const auto& [key, entry] : Schemas())
        formats.emplace(key, entry.Schema->GetOwnedComponentType());
    cache.Names = SceneComponentNames(formats);
    cache.Revision = revision;
    cache.IsCurrent = true;
    return cache.Names;
}

// Caller must hold SchemasMutex. The part of SceneSchemaRegistry::GetVersion that counts the schemas.
static std::uint64_t& SchemasVersionLocked()
{
    static std::uint64_t version = 0;
    return version;
}

// Caller must hold SchemasMutex.
static const ISceneComponentSchema* FindForComponentTypeLocked(ECS::ComponentTypeId typeId)
{
    const auto owned = OwnedTypes().find(typeId);
    if (owned == OwnedTypes().end())
        return nullptr;
    const auto it = Schemas().find(owned->second);
    return it != Schemas().end() ? it->second.Schema.get() : nullptr;
}

// Caller must hold SchemasMutex. Call it when the schema `key`, which stated `typeId`, has left Schemas(). A type that
// it had goes to another schema that states it.
static void ReleaseOwnedTypeLocked(const std::string& key, ECS::ComponentTypeId typeId)
{
    const auto owned = OwnedTypes().find(typeId);
    if (owned == OwnedTypes().end() || owned->second != key)
        return;
    OwnedTypes().erase(owned);
    const auto other = std::ranges::find_if(Schemas(), [typeId](const auto& schema)
                                            { return schema.second.Schema->GetOwnedComponentType() == typeId; });
    if (other != Schemas().end())
        OwnedTypes().emplace(typeId, other->first);
}

// Caller must hold SchemasMutex. Whether the lines "key.field" are those of a component of the engine in a program
// without the schema `key`.
static bool IsNameOfEngineComponentLocked(const std::string& key)
{
    using Fields = ECS::ComponentFieldRegistry;
    return std::ranges::any_of(Fields::GetNamedTypes(),
                               [&key](ECS::ComponentTypeId type)
                               { return Fields::GetLoads(type).ModuleId.empty() && !OwnedTypes().contains(type) &&
                                        !Fields::IsComponentDoNotSerialize(type) &&
                                        EqualsIgnoreCase(UnqualifiedName(Fields::GetCanonicalName(type)), key); });
}

// `name` in the namespace of the component `type`: "Combat::Health".
static std::string NameInNamespaceOf(ECS::ComponentTypeId type, std::string_view name)
{
    std::string_view scope = ECS::ComponentFieldRegistry::GetCanonicalName(type);
    scope.remove_suffix(UnqualifiedName(scope).size());
    return (scope.empty() ? "MyGame::" : ReplaceAll(std::string(scope), ".", "::")) + std::string(name);
}

// Caller must hold SchemasMutex. Null when a file has no name for the type (SceneComponentNames::FileNameOf).
static const ISceneComponentSchema* ReflectionSchemaLocked(ECS::ComponentTypeId typeId)
{
    const std::string_view name = ComponentNamesLocked().FileNameOf(typeId);
    if (name.empty())
        return nullptr;
    ReflectionSchemasOfType& schemas = ReflectionSchemas()[typeId];
    const auto schema = std::ranges::find_if(schemas, [name](const std::unique_ptr<ReflectionSceneSchema>& candidate)
                                             { return candidate->GetComponentName() == name; });
    if (schema != schemas.end())
        return schema->get();
    return schemas.emplace_back(std::make_unique<ReflectionSceneSchema>(typeId, std::string(name))).get();
}
} // namespace

bool ISceneComponentSchema::IsPresent(const ECS::World& world, ECS::EntityHandle entity) const
{
    return world.HasComponent(entity, GetOwnedComponentType()) && IsSavedState(world, entity);
}

bool ISceneComponentSchema::Remove(ECS::World& world, ECS::EntityHandle entity) const
{
    const ECS::ComponentTypeId typeId = GetOwnedComponentType();
    return !world.HasComponent(entity, typeId) || world.RemoveComponentByTypeIdImmediate(entity, typeId);
}

void SceneSchemaRegistry::Register(std::unique_ptr<ISceneComponentSchema> schema)
{
    if (!schema)
        return;
    const std::string key = ToLowerAscii(schema->GetComponentName());
    if (key.empty())
        return;

    const ECS::ComponentTypeId ownedType = schema->GetOwnedComponentType();
    if (ownedType == 0)
    {
        Logger::Log::Error("SceneSchemaRegistry: schema '{}' is not registered, because it states no component. "
                           "Return ECS::GetComponentTypeId<YourComponent>() from its GetOwnedComponentType",
                           schema->GetComponentName());
        return;
    }

    const ECS::ModuleRegistrationStamp& module = ECS::GetActiveRegistrationModule();
    std::lock_guard<std::mutex> lk(SchemasMutex());
    auto& m = Schemas();
    auto it = m.find(key);
    if (it != m.end())
    {
        const ECS::ComponentTypeId previousType = it->second.Schema->GetOwnedComponentType();
        const ECS::ModuleRegistrationStamp& previousModule = it->second.Module;
        // The engine's schema keeps its name, also when the module of the other schema registered first.
        if (previousType != ownedType && module.IsSet() != previousModule.IsSet())
        {
            Logger::Log::Error("The scene schema '{}' of module '{}' is not used, because the engine has a schema of "
                               "that name for another component. Give the schema another name in its GetComponentName "
                               "and in the lines that it writes, and write that name on its lines in the scenes "
                               "and prefabs before you save them. Until then a save writes the component only if it "
                               "has a field table",
                               schema->GetComponentName(), (module.IsSet() ? module : previousModule).ModuleId);
            if (module.IsSet())
                return;
        }
        else
        {
            Logger::Log::Warning("SceneSchemaRegistry: schema '{}' already registered; overriding", key);
        }
        it->second = SchemaEntry{std::move(schema), module};
        ReleaseOwnedTypeLocked(key, previousType);
    }
    else
    {
        m.emplace(key, SchemaEntry{std::move(schema), module});
    }
    OwnedTypes()[ownedType] = key;
    NamesCache().IsCurrent = false;
    ++SchemasVersionLocked();
    if (module.IsSet() && IsNameOfEngineComponentLocked(key))
    {
        const std::string_view name = Schemas().at(key).Schema->GetComponentName();
        Logger::Log::Warning("The scene schema '{}' of module '{}' has the name of a component of the engine, so a "
                             "scene that opens without the module gives its lines to that component. Give the schema "
                             "a name such as '{}' in its GetComponentName and in the lines that it writes, and write "
                             "that name on its lines in the scenes and prefabs before you open them again",
                             name, module.ModuleId, NameInNamespaceOf(ownedType, name));
    }
}

std::uint64_t SceneSchemaRegistry::GetVersion()
{
    std::lock_guard<std::mutex> lk(SchemasMutex());
    return SchemasVersionLocked() + ECS::ComponentFieldRegistry::GetNamesRevision();
}

std::size_t SceneSchemaRegistry::PurgeModuleSchemas(std::string_view moduleId, std::uint64_t generation)
{
    if (moduleId.empty())
        return 0;
    std::lock_guard<std::mutex> lk(SchemasMutex());
    auto& m = Schemas();
    std::size_t purged = 0;
    for (auto it = m.begin(); it != m.end();)
    {
        if (it->second.Module.Matches(moduleId, generation))
        {
            Logger::Log::Info("SceneSchemaRegistry: schema '{}' purged: its module '{}' (generation {}) is not "
                              "loaded now",
                              it->first, moduleId, generation);
            const std::string key = it->first;
            const ECS::ComponentTypeId typeId = it->second.Schema->GetOwnedComponentType();
            it = m.erase(it);
            ReleaseOwnedTypeLocked(key, typeId);
            ++purged;
        }
        else
        {
            ++it;
        }
    }
    if (purged != 0)
    {
        NamesCache().IsCurrent = false;
        ++SchemasVersionLocked();
    }
    return purged;
}

std::size_t SceneSchemaRegistry::CountSupersededModuleSchemas(std::string_view moduleId,
                                                              std::uint64_t currentGeneration)
{
    if (moduleId.empty())
        return 0;
    std::lock_guard<std::mutex> lk(SchemasMutex());
    std::size_t stale = 0;
    for (const auto& [key, entry] : Schemas())
    {
        if (entry.Module.ModuleId == moduleId && entry.Module.Generation < currentGeneration)
        {
            Logger::Log::Warning("SceneSchemaRegistry: schema '{}' still owned by superseded generation {} "
                                 "of module '{}' (current {})",
                                 key, entry.Module.Generation, moduleId, currentGeneration);
            ++stale;
        }
    }
    return stale;
}

const ISceneComponentSchema* SceneSchemaRegistry::Find(std::string_view componentName)
{
    const std::string name = ToLowerAscii(componentName);
    std::lock_guard<std::mutex> lk(SchemasMutex());
    auto& m = Schemas();
    auto it = m.find(name);
    if (it != m.end())
        return it->second.Schema.get();

    // A component without a hand-written schema, which most components of a game are, has a reflection schema. The full
    // name of a component also leads to its hand-written schema.
    const ECS::ComponentTypeId typeId = ComponentNamesLocked().Find(name);
    const ISceneComponentSchema* handWritten = FindForComponentTypeLocked(typeId);
    return handWritten ? handWritten : ReflectionSchemaLocked(typeId);
}

const ISceneComponentSchema* SceneSchemaRegistry::FindOnEntity(const ECS::World& world, ECS::EntityHandle entity,
                                                              std::string_view componentName)
{
    if (const ISceneComponentSchema* schema = Find(componentName))
        return schema;
    if (const ECS::UnresolvedComponentStore* kept = world.TryGetUnresolvedComponents();
        kept && kept->FindComponent(entity, componentName))
        return nullptr;
    const std::string name = ToLowerAscii(componentName);
    std::lock_guard<std::mutex> lk(SchemasMutex());
    ECS::ComponentTypeId held = 0;
    for (const ECS::ComponentTypeId type : ComponentNamesLocked().FindUnclear(name))
    {
        if (!world.HasComponent(entity, type))
            continue;
        if (held != 0)
            return nullptr;
        held = type;
    }
    return ReflectionSchemaLocked(held);
}

bool SceneSchemaRegistry::CanMean(std::string_view componentName, ECS::ComponentTypeId typeId)
{
    if (const ISceneComponentSchema* schema = Find(componentName))
        return schema->GetOwnedComponentType() == typeId;
    const std::string name = ToLowerAscii(componentName);
    std::lock_guard<std::mutex> lk(SchemasMutex());
    const std::span<const ECS::ComponentTypeId> unclear = ComponentNamesLocked().FindUnclear(name);
    return std::ranges::find(unclear, typeId) != unclear.end();
}

std::string SceneSchemaRegistry::DescribeUnclearName(std::string_view componentName)
{
    const std::string name = ToLowerAscii(componentName);
    std::lock_guard<std::mutex> lk(SchemasMutex());
    const SceneComponentNames& names = ComponentNamesLocked();
    std::vector<std::string> fullNames;
    for (const ECS::ComponentTypeId type : names.FindUnclear(name))
        fullNames.push_back("'" + std::string(names.FullNameOf(type)) + "'");
    if (fullNames.empty())
        return {};
    return "the game has " + Join(fullNames, ", ", " and ");
}

std::string SceneSchemaRegistry::FullComponentName(ECS::ComponentTypeId typeId)
{
    std::lock_guard<std::mutex> lk(SchemasMutex());
    return std::string(ComponentNamesLocked().FullNameOf(typeId));
}

std::vector<std::string> SceneSchemaRegistry::NamesOfComponents(bool (*isWanted)(ECS::ComponentTypeId))
{
    std::lock_guard<std::mutex> lk(SchemasMutex());
    std::vector<std::string> names;
    for (const auto& [key, entry] : Schemas())
        if (isWanted(entry.Schema->GetOwnedComponentType()))
            names.push_back(key);
    for (std::string& name : ComponentNamesLocked().NamesOf(isWanted))
        if (!Schemas().contains(name))
            names.push_back(std::move(name));
    return names;
}

bool SceneSchemaRegistry::HasRegistered(std::string_view componentName)
{
    std::lock_guard<std::mutex> lk(SchemasMutex());
    return Schemas().find(ToLowerAscii(componentName)) != Schemas().end();
}

const ISceneComponentSchema* SceneSchemaRegistry::FindForComponentType(ECS::ComponentTypeId typeId)
{
    std::lock_guard<std::mutex> lk(SchemasMutex());
    return FindForComponentTypeLocked(typeId);
}

const ISceneComponentSchema* SceneSchemaRegistry::SchemaForComponentType(ECS::ComponentTypeId typeId)
{
    const ISceneComponentSchema* schema = FindForComponentType(typeId);
    return schema ? schema : ReflectionSchemaForUnhandledType(typeId);
}

std::string_view SceneSchemaRegistry::SchemaTokenForComponentType(ECS::ComponentTypeId typeId)
{
    const ISceneComponentSchema* schema = SchemaForComponentType(typeId);
    return schema ? schema->GetComponentName() : std::string_view();
}

std::string_view SceneSchemaRegistry::ComponentNameForMessages(ECS::ComponentTypeId typeId)
{
    if (const std::string_view token = SchemaTokenForComponentType(typeId); !token.empty())
        return token;
    const ECS::ComponentRegistry::ComponentInfo* info = ECS::ComponentRegistry::GetComponentInfo(typeId);
    if (!info)
        info = ECS::ComponentRegistry::GetPurgedComponentInfo(typeId); // its module is not loaded
    return info ? std::string_view(info->Name) : std::string_view();
}

const ISceneComponentSchema* SceneSchemaRegistry::ReflectionSchemaForUnhandledType(ECS::ComponentTypeId typeId)
{
    std::lock_guard<std::mutex> lk(SchemasMutex());
    return ReflectionSchemaLocked(typeId);
}

std::vector<RefusedLine> ApplyAcceptedLines(const ISceneComponentSchema& schema, ECS::World& world,
                                            ECS::EntityHandle entity, const SceneReadContext& ctx,
                                            std::span<const std::pair<std::string_view, std::string_view>> lines)
{
    std::vector<std::pair<std::string_view, std::string_view>> accepted(lines.begin(), lines.end());
    std::vector<std::size_t> indices(lines.size()); // the index in `lines` of each accepted line
    std::iota(indices.begin(), indices.end(), std::size_t{0});
    std::vector<RefusedLine> refused;
    const auto clearReports = [&ctx]
    {
        if (ctx.UnknownFields)
            ctx.UnknownFields->clear();
        if (ctx.UnknownEntityIds)
            ctx.UnknownEntityIds->clear();
    };
    clearReports();
    // A schema that refuses the block as a whole names no line: each line is then refused, from the first on.
    std::string error;
    std::size_t failedIndex = 0;
    while (!accepted.empty() && !schema.ApplyProperties(world, entity, ctx, accepted, &error, &failedIndex))
    {
        // A schema of a game can name a line that is not in the block. The last line goes out then.
        failedIndex = std::min(failedIndex, accepted.size() - 1);
        refused.push_back({indices[failedIndex], error});
        accepted.erase(accepted.begin() + static_cast<std::ptrdiff_t>(failedIndex));
        indices.erase(indices.begin() + static_cast<std::ptrdiff_t>(failedIndex));
        error.clear();
        failedIndex = 0;
        clearReports();
    }
    std::ranges::sort(refused, {}, &RefusedLine::Index);
    return refused;
}

bool SplitComponentLine(std::string_view line, std::string_view component, std::string_view& outKey,
                        std::string_view& outValue)
{
    const std::size_t equals = line.find(" = ");
    if (equals == std::string_view::npos || equals <= component.size() + 1 || !line.starts_with(component) ||
        line[component.size()] != '.')
        return false;
    outKey = line.substr(component.size() + 1, equals - component.size() - 1);
    outValue = line.substr(equals + 3);
    return true;
}

std::string UnknownFieldMessage(std::string_view component, std::string_view field)
{
    return std::string(component) + " has no field named '" + std::string(field) +
           "': delete the line or correct the spelling";
}

std::string NearestFieldSuffix(ECS::ComponentTypeId typeId, std::string_view name)
{
    std::vector<std::string_view> fieldNames;
    for (const ECS::FieldInfo& field : ECS::ComponentFieldRegistry::Get(typeId))
        fieldNames.push_back(field.Name);
    return NearestNameSuffix(name, fieldNames);
}

bool ReportUnknownField(const SceneReadContext& ctx, std::string_view component, std::string_view field,
                        std::string* outError)
{
    if (ctx.UnknownFields)
    {
        ctx.UnknownFields->emplace_back(field);
        return true;
    }
    if (outError)
        *outError = UnknownFieldMessage(component, field);
    return false;
}

std::vector<const ISceneComponentSchema*> SceneSchemaRegistry::GetAllSorted()
{
    std::vector<const ISceneComponentSchema*> out;
    {
        std::lock_guard<std::mutex> lk(SchemasMutex());
        auto& m = Schemas();
        out.reserve(m.size());
        for (auto& kv : m)
            out.push_back(kv.second.Schema.get());
    }

    std::sort(out.begin(), out.end(), [](const ISceneComponentSchema* a, const ISceneComponentSchema* b)
              {
                  if (!a || !b)
                      return a < b;
                  return a->GetComponentName() < b->GetComponentName();
              });
    return out;
}

std::vector<ECS::ComponentTypeId> SceneSchemaRegistry::GetSavedComponentTypes()
{
    std::vector<ECS::ComponentTypeId> types;
    for (const ISceneComponentSchema* schema : GetAllSorted())
        types.push_back(schema->GetOwnedComponentType());
    for (const auto& [typeId, handler] : ECS::ComponentRegistry::GetAllHandlers())
        if (ReflectionSchemaForUnhandledType(typeId) != nullptr)
            types.push_back(typeId);
    std::sort(types.begin(), types.end());
    types.erase(std::unique(types.begin(), types.end()), types.end());
    return types;
}

} // namespace GameEngine::Scene

