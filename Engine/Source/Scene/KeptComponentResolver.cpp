#include "Scene/KeptComponentResolver.h"

#include "Assets/AssetManager.h"
#include "Core/Engine.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "Events/Event.h"
#include "Logger/Logger.h"
#include "Scene/EngineSceneLoadOptions.h"
#include "Scene/PrefabLibrary.h"
#include "Scene/PrefabPlacement.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneIOContext.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/StringUtils.h"
#include "Types/Types.h"

#include <algorithm>
#include <filesystem>
#include <iterator>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace GameEngine::Scene
{
namespace
{
Event<ECS::World&>& KeptDataApplied()
{
    static Event<ECS::World&> event;
    return event;
}

// The kept lines as the parser reads a component block: the name and the keys in lower case, with
// their authored spelling.
SceneDoc::ComponentProps ToComponentBlock(const ECS::PreservedComponent& kept)
{
    SceneDoc::ComponentProps block{ToLowerAscii(kept.Name), kept.Name, {}};
    block.props.reserve(kept.Props.size());
    for (const auto& [property, value] : kept.Props)
        block.props.emplace_back(ToLowerAscii(property), SceneDoc::PropValue{value, 0, property});
    return block;
}

// The id map of an apply of kept lines: each entity id names the entity that it named when the load
// kept the lines. The id of one that is deleted since has an invalid handle.
std::unordered_map<std::string, ECS::EntityHandle>
NamedEntitiesNow(const ECS::World& world, const std::vector<std::pair<std::string, ECS::EntityHandle>>& named)
{
    std::unordered_map<std::string, ECS::EntityHandle> now;
    for (const auto& [id, entity] : named)
        now.emplace(id, world.IsValid(entity) ? entity : ECS::EntityHandle{});
    return now;
}

// Applies one kept component as a load applies a component block. True when the entity holds the
// component after the apply, as after a load: a refused value of a field that the save writes stays
// as a preserved field, which the save writes back. Then logs each line that did not apply, with what
// a save does with it.
bool ApplyKeptComponent(ECS::World& world, ECS::EntityHandle entity, const std::string& entityLabel,
                        const ISceneComponentSchema& schema, SceneReadContext& context,
                        const ECS::PreservedComponent& kept)
{
    const std::unordered_map<std::string, ECS::EntityHandle> namedEntities = NamedEntitiesNow(world, kept.NamedEntities);
    context.EntityIdMap = &namedEntities;
    SceneDegradation degradation;
    ApplyComponentBlock(world, context, schema, entity, ToComponentBlock(kept), entityLabel, *context.SceneFile, 0,
                        &degradation);
    context.EntityIdMap = nullptr;
    if (!world.HasComponent(entity, schema.GetOwnedComponentType()))
        return false;
    for (const SceneDegradation::Skip& skip : degradation.skips)
        Logger::Log::Warning("Scene: a line of kept component '{}' on '{}' does not fit the component, and {}: {}",
                             kept.Name, entityLabel,
                             skip.preserved ? "a save writes it back as written" : "a save drops it", skip.message);
    return true;
}

// Logs that the lines of `kept` go, because `entity` has the component of `schema` with values of its own.
void LogOutOfDateLines(const ECS::PreservedComponent& kept, const ISceneComponentSchema& schema,
                       const std::string& entityLabel)
{
    if (kept.Props.empty())
        return;
    std::vector<std::string> lines;
    for (const auto& [property, value] : kept.Props)
        lines.push_back(kept.Name + "." + property + " = " + value);
    Logger::Log::Warning("Scene: '{}' has the component '{}' with values of its own, and the name '{}' means that "
                         "component now. The old lines '{}' go. If you want their values, set them in the Inspector",
                         entityLabel, SceneSchemaRegistry::FullComponentName(schema.GetOwnedComponentType()), kept.Name,
                         Join(lines, ", "));
}

// Applies each of the kept components `kept` of `entity` whose name is clear and drops those that are out of date, so
// that the ones without a component stay. Returns the number applied, and adds it to `appliedCounts` by name.
std::size_t ApplyKeptComponentsOf(ECS::World& world, ECS::EntityHandle entity, SceneReadContext& context,
                                  std::vector<ECS::PreservedComponent>& kept,
                                  FastHashMap<std::string, std::size_t>& appliedCounts)
{
    // Lines under a full name are newer than those under the short name (IsOlderBlock).
    std::ranges::stable_partition(kept, [](const ECS::PreservedComponent& component)
                                  { return IsFullComponentName(component.Name); });
    // Decided before the first apply: an apply can also add a component that its own one requires, with default values.
    struct Meaning
    {
        const ISceneComponentSchema* Schema = nullptr;
        bool IsOutOfDate = false;
    };
    std::vector<Meaning> meanings;
    for (const ECS::PreservedComponent& component : kept)
    {
        Meaning meaning{SceneSchemaRegistry::Find(component.Name)};
        if (meaning.Schema)
        {
            const ECS::ComponentTypeId type = meaning.Schema->GetOwnedComponentType();
            meaning.IsOutOfDate = UseOfKeptLines(world, entity, component.Name, type) == KeptLinesUse::OutOfDate;
            for (std::size_t newer = 0; newer < meanings.size() && !meaning.IsOutOfDate; ++newer)
            {
                const ISceneComponentSchema* other = meanings[newer].Schema;
                meaning.IsOutOfDate = other && other->GetOwnedComponentType() == type &&
                                      !EqualsIgnoreCase(kept[newer].Name, component.Name);
            }
        }
        meanings.push_back(meaning);
    }

    std::size_t applied = 0;
    std::vector<ECS::PreservedComponent> staying;
    for (std::size_t index = 0; index < kept.size(); ++index)
    {
        ECS::PreservedComponent& component = kept[index];
        if (!meanings[index].Schema)
        {
            const std::string unclear = SceneSchemaRegistry::DescribeUnclearName(component.Name);
            if (!unclear.empty() && !IsUnclearNameReported(component.Name, unclear))
                ReportUnclearComponentName(component.Name, unclear, DescribeEntity(world, entity));
            staying.push_back(std::move(component));
            continue;
        }
        const std::string entityLabel = DescribeEntity(world, entity);
        if (meanings[index].IsOutOfDate)
        {
            LogOutOfDateLines(component, *meanings[index].Schema, entityLabel);
            continue;
        }
        if (!ApplyKeptComponent(world, entity, entityLabel, *meanings[index].Schema, context, component))
        {
            Logger::Log::Warning("Scene: kept component '{}' on '{}' did not apply now that its type is "
                                 "registered: the entity cannot hold the component, so its lines stay kept and "
                                 "a save writes them back as written",
                                 component.Name, entityLabel);
            staying.push_back(std::move(component));
            continue;
        }
        ++appliedCounts[component.Name];
        ++applied;
    }
    kept = std::move(staying);
    return applied;
}

// Applies every kept component of `world` whose type is registered now, through `options` as a
// scene load reads. Adds each entity that got a component to `entities` once. Returns the number of
// components applied, with one log line for each component type.
std::size_t ApplyRegisteredKeptComponents(ECS::World& world, const SceneLoadOptions& options,
                                          std::vector<ECS::EntityHandle>& entities)
{
    ECS::UnresolvedComponentStore& kept = world.GetUnresolvedComponents();
    // The store keeps no scene file and no document tables, so a line resolves through the roots.
    const std::filesystem::path noSceneFile;
    SceneReadContext context = MakeDocumentLoadContext(world, noSceneFile, SceneDoc{}, options);
    FastHashMap<std::string, std::size_t> appliedCounts; // by component name
    std::size_t applied = 0;
    for (auto entityIt = kept.Map().begin(); entityIt != kept.Map().end();)
    {
        const ECS::EntityHandle entity = entityIt->first;
        // The text of a deleted entity is for the undo that brings the entity back.
        if (!world.IsValid(entity))
        {
            ++entityIt;
            continue;
        }
        const std::size_t appliedHere = ApplyKeptComponentsOf(world, entity, context, entityIt->second, appliedCounts);
        applied += appliedHere;
        if (appliedHere > 0)
            entities.push_back(entity);
        if (entityIt->second.empty())
            entityIt = kept.Map().erase(entityIt);
        else
            ++entityIt;
    }
    for (const auto& [component, count] : appliedCounts)
        Logger::Log::Info("Scene: applied kept component '{}' now that its type is registered (entities: {})", component,
                          count);
    if (applied > 0)
        world.ProcessCommands();
    return applied;
}

// A kept line of a field its component did not have, as the parser reads a one-line component block.
SceneDoc::ComponentProps ToComponentBlock(const ECS::PreservedField& line)
{
    SceneDoc::ComponentProps block{ToLowerAscii(line.Component), line.Component, {}};
    block.props.emplace_back(ToLowerAscii(line.Field), SceneDoc::PropValue{line.RawText, 0, line.Field});
    return block;
}

// Applies each kept line of a missing field as a one-line component block, and adds each entity whose
// line applied to `entities` once. The apply keeps the line again while the field is missing; a line that
// the field does not take stays kept for the save, with one warning. One log line for each field counts the others.
void ApplyAwaitedFieldLines(ECS::World& world, const SceneLoadOptions& options,
                            std::vector<ECS::EntityHandle>& entities)
{
    ECS::UnresolvedComponentStore& kept = world.GetUnresolvedComponents();
    // Copied: the apply writes into the store this walks.
    std::vector<std::pair<ECS::EntityHandle, ECS::PreservedField>> awaited;
    for (const auto& [entity, fields] : kept.FieldMap())
    {
        if (!world.IsValid(entity))
            continue;
        for (const ECS::PreservedField& field : fields)
        {
            if (field.AwaitsField && world.HasComponent(entity, field.TypeId))
                awaited.emplace_back(entity, field);
        }
    }
    if (awaited.empty())
        return;
    // The store keeps no scene file and no document tables, so a line resolves through the roots.
    const std::filesystem::path noSceneFile;
    SceneReadContext context = MakeDocumentLoadContext(world, noSceneFile, SceneDoc{}, options);
    FastHashMap<std::string, std::size_t> appliedCounts; // by Component.Field
    FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash> listed(entities.begin(), entities.end());
    for (const auto& [entity, line] : awaited)
    {
        // Another component can have the same short name, so line.Component does not lead to the component of the line
        // for sure. The line waits while no schema writes its component.
        const ISceneComponentSchema* schema = SceneSchemaRegistry::SchemaForComponentType(line.TypeId);
        if (!schema)
            continue;
        const std::string entityLabel = DescribeEntity(world, entity);
        const std::unordered_map<std::string, ECS::EntityHandle> namedEntities =
            NamedEntitiesNow(world, line.NamedEntities);
        context.EntityIdMap = &namedEntities;
        SceneDegradation degradation;
        ApplyComponentBlock(world, context, *schema, entity, ToComponentBlock(line), entityLabel, noSceneFile, 0,
                            &degradation);
        context.EntityIdMap = nullptr;
        // The component still lacks the field: the apply kept the text again, and the line has more than its text.
        if (ECS::PreservedField* again = kept.FindAwaitedField(entity, line.TypeId, line.Field))
        {
            *again = line;
            continue;
        }
        for (const SceneDegradation::Skip& skip : degradation.skips)
        {
            if (!skip.preserved)
                KeepUnappliedLine(world, entity, line);
            Logger::Log::Warning("Scene: the kept line '{}.{} = {}' on '{}' did not apply now that {} has the field, "
                                 "and a save writes it back as written. Correct the value in the scene file, or set "
                                 "the field in the Inspector: {}",
                                 line.Component, line.Field, line.RawText, entityLabel, line.Component, skip.message);
        }
        if (degradation.skips.empty())
        {
            ++appliedCounts[line.Component + "." + line.Field];
            if (listed.insert(entity).second)
                entities.push_back(entity);
        }
    }
    for (const auto& [field, count] : appliedCounts)
        Logger::Log::Info("Scene: applied the kept lines of '{}' now that the component has the field (entities: {})",
                          field, count);
}

// The kept components of `entity` that are values of the component `typeId` (KeptLinesUse::Values). Copies: an apply
// can add to the store.
std::vector<ECS::PreservedComponent> KeptValuesOf(const ECS::World& world, ECS::EntityHandle entity,
                                                  ECS::ComponentTypeId typeId)
{
    std::vector<ECS::PreservedComponent> values;
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    if (!store)
        return values;
    if (const auto entry = store->Map().find(entity); entry != store->Map().end())
        std::ranges::copy_if(entry->second, std::back_inserter(values),
                             [&world, entity, typeId](const ECS::PreservedComponent& kept)
                             { return UseOfKeptLines(world, entity, kept.Name, typeId) == KeptLinesUse::Values; });
    return values;
}

// `context` for kept lines: they come from a file of their own, so the tables of the file it reads are not theirs. The
// loader does not apply them again when the subscenes are placed: the ids of the scene are not theirs either.
SceneReadContext WithoutTables(const SceneReadContext& context, const std::filesystem::path& noSceneFile)
{
    SceneReadContext own = context;
    own.SceneFile = &noSceneFile;
    own.ResourceAbsPathById.clear();
    own.ResourceGuidById.clear();
    own.EmbedsById.clear();
    own.BlocksToRepeat = nullptr;
    return own;
}
} // namespace

KeptLinesUse UseOfKeptLines(const ECS::World& world, ECS::EntityHandle entity, std::string_view name,
                            ECS::ComponentTypeId typeId)
{
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    if (!store || !store->FindComponent(entity, name) || !SceneSchemaRegistry::CanMean(name, typeId))
        return KeptLinesUse::None;
    return world.HasComponent(entity, typeId) ? KeptLinesUse::OutOfDate : KeptLinesUse::Values;
}

bool KeepsValuesOf(const ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId)
{
    return !KeptValuesOf(world, entity, typeId).empty();
}

bool ReadKeptComponentsAs(ECS::World& world, ECS::EntityHandle from, ECS::EntityHandle to,
                          const ISceneComponentSchema& schema, const SceneReadContext& loadContext)
{
    const std::filesystem::path noSceneFile;
    SceneReadContext context = WithoutTables(loadContext, noSceneFile);
    for (const ECS::PreservedComponent& kept : KeptValuesOf(world, from, schema.GetOwnedComponentType()))
    {
        const std::unordered_map<std::string, ECS::EntityHandle> named = NamedEntitiesNow(world, kept.NamedEntities);
        context.EntityIdMap = &named;
        ApplyComponentBlock(world, context, schema, to, ToComponentBlock(kept), {}, noSceneFile, 0, nullptr);
    }
    return world.HasComponent(to, schema.GetOwnedComponentType());
}

bool TakeKeptComponentsAs(ECS::World& world, ECS::EntityHandle entity, const ISceneComponentSchema& schema,
                          const SceneReadContext& loadContext)
{
    const std::vector<ECS::PreservedComponent> values = KeptValuesOf(world, entity, schema.GetOwnedComponentType());
    if (values.empty())
        return false;
    const std::filesystem::path noSceneFile;
    SceneReadContext context = WithoutTables(loadContext, noSceneFile);
    bool taken = false;
    for (const ECS::PreservedComponent& kept : values)
        taken = ApplyKeptComponent(world, entity, DescribeEntity(world, entity), schema, context, kept) || taken;
    return taken && DiscardKeptComponentsOf(world, entity, schema.GetOwnedComponentType());
}

bool DiscardKeptComponentsOf(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId)
{
    ECS::UnresolvedComponentStore& store = world.GetUnresolvedComponents();
    const auto entry = store.Map().find(entity);
    if (entry == store.Map().end())
        return false;
    const std::size_t dropped = std::erase_if(entry->second, [typeId](const ECS::PreservedComponent& kept)
                                              { return SceneSchemaRegistry::CanMean(kept.Name, typeId); });
    if (entry->second.empty())
        store.Map().erase(entry);
    return dropped != 0;
}

std::size_t ResolveKeptComponents(ECS::World& world)
{
    EngineCore& engine = EngineCore::GetInstance();
    PrefabLibrary* library = engine.TryGetPrefabLibrary();
    // A template built before the type or the field arrived keeps its data in the library's world. The rebuild
    // comes first: an instance still keeps its copy of that data, so its field follows the prefab and gets no
    // override record.
    std::vector<ECS::World*> worldsWithChangedInstances;
    if (library)
        worldsWithChangedInstances = library->RebuildTemplatesAfterReload();
    std::size_t applied = 0;
    std::vector<ECS::EntityHandle> entities;
    // A world without a store has kept nothing; GetUnresolvedComponents would create one.
    const ECS::UnresolvedComponentStore* kept = world.TryGetUnresolvedComponents();
    if (kept && (!kept->Empty() || !kept->FieldsEmpty()))
    {
        const EngineSceneLoadOptions load(engine.GetAssetManager(), engine.GetResolvedAssetRoot(),
                                          engine.GetWorkspaceRoot());
        applied = ApplyRegisteredKeptComponents(world, load.Options, entities);
        ApplyAwaitedFieldLines(world, load.Options, entities);
        // As a scene load does, hold the prefabs that the PrefabRef fields of the applied components name.
        if (library && !entities.empty())
            HoldReferencedPrefabs(*library, world, load.Options, entities);
    }
    if (!entities.empty())
        KeptDataApplied().Invoke(world);
    for (ECS::World* changed : worldsWithChangedInstances)
        library->InstancesChanged.Invoke(*changed);
    return applied;
}

EventSubscription SubscribeKeptDataApplied(std::function<void(ECS::World&)> onApplied)
{
    return KeptDataApplied().Subscribe(std::move(onApplied));
}
} // namespace GameEngine::Scene
