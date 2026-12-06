#include "Scene/KeptComponentResolver.h"

#include "Assets/AssetManager.h"
#include "Core/Engine.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "Scene/EngineSceneLoadOptions.h"
#include "Scene/PrefabLibrary.h"
#include "Scene/PrefabPlacement.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneIOContext.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace GameEngine::Scene
{
namespace
{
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
// kept the lines, while that entity lives.
std::unordered_map<std::string, ECS::EntityHandle>
LiveNamedEntities(const ECS::World& world, const std::vector<std::pair<std::string, ECS::EntityHandle>>& named)
{
    std::unordered_map<std::string, ECS::EntityHandle> live;
    for (const auto& [id, entity] : named)
    {
        if (world.IsValid(entity))
            live.emplace(id, entity);
    }
    return live;
}

// Applies one kept component as a load applies a component block. True when the entity holds the
// component after the apply, as after a load: a refused value of a field that the save writes stays
// as a preserved field, which the save writes back. Then logs each line that did not apply, with what
// a save does with it.
bool ApplyKeptComponent(ECS::World& world, ECS::EntityHandle entity, const std::string& entityLabel,
                        const ISceneComponentSchema& schema, SceneReadContext& context,
                        const ECS::PreservedComponent& kept)
{
    const std::unordered_map<std::string, ECS::EntityHandle> namedEntities = LiveNamedEntities(world, kept.NamedEntities);
    context.EntityIdMap = &namedEntities;
    SceneDegradation degradation;
    ApplyComponentBlock(world, context, schema, entity, ToComponentBlock(kept), entityLabel, *context.SceneFile, 0,
                        &degradation);
    context.EntityIdMap = nullptr;
    if (!world.HasComponent(entity, SceneSchemaRegistry::ComponentTypeForSchema(schema)))
        return false;
    for (const SceneDegradation::Skip& skip : degradation.skips)
        Logger::Log::Warning("Scene: a line of kept component '{}' on '{}' did not apply now that its type is "
                             "registered: {}; {}",
                             kept.Name, entityLabel, skip.message,
                             skip.preserved ? "a save writes it back as written" : "a save drops it");
    return true;
}

// Applies every kept component of `world` whose type is registered now, through `options` as a
// scene load reads. Adds each entity that got a component to `entities` once. Returns the number of
// components applied.
std::size_t ApplyRegisteredKeptComponents(ECS::World& world, const SceneLoadOptions& options,
                                          std::vector<ECS::EntityHandle>& entities)
{
    ECS::UnresolvedComponentStore& kept = world.GetUnresolvedComponents();
    // The store keeps no scene file and no document tables, so a line resolves through the roots.
    const std::filesystem::path noSceneFile;
    SceneReadContext context = MakeDocumentLoadContext(world, noSceneFile, SceneDoc{}, options);
    std::size_t applied = 0;
    for (auto entityIt = kept.Map().begin(); entityIt != kept.Map().end();)
    {
        const ECS::EntityHandle entity = entityIt->first;
        if (!world.IsValid(entity))
        {
            entityIt = kept.Map().erase(entityIt);
            continue;
        }
        auto& components = entityIt->second;
        const std::size_t appliedBefore = applied;
        for (auto componentIt = components.begin(); componentIt != components.end();)
        {
            const ISceneComponentSchema* schema = SceneSchemaRegistry::Find(componentIt->Name);
            if (!schema)
            {
                ++componentIt;
                continue;
            }
            const std::string entityLabel = DescribeEntity(world, entity);
            if (!ApplyKeptComponent(world, entity, entityLabel, *schema, context, *componentIt))
            {
                Logger::Log::Warning("Scene: kept component '{}' on '{}' did not apply now that its type is "
                                     "registered: the entity cannot hold the component, so its lines stay kept and "
                                     "a save writes them back as written",
                                     componentIt->Name, entityLabel);
                ++componentIt;
                continue;
            }
            Logger::Log::Info("Scene: applied kept component '{}' now that its type is registered", componentIt->Name);
            componentIt = components.erase(componentIt);
            ++applied;
        }
        if (applied > appliedBefore)
            entities.push_back(entity);
        if (components.empty())
            entityIt = kept.Map().erase(entityIt);
        else
            ++entityIt;
    }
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
// line applied to `entities`. The apply keeps the line again while the field is missing; a line that
// the field does not take stays kept for the save, with one warning.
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
    for (const auto& [entity, line] : awaited)
    {
        const ISceneComponentSchema* schema = SceneSchemaRegistry::Find(line.Component);
        if (!schema)
            continue;
        (void)kept.DiscardField(entity, line.TypeId, line.Field);
        const std::string entityLabel = DescribeEntity(world, entity);
        const std::unordered_map<std::string, ECS::EntityHandle> namedEntities =
            LiveNamedEntities(world, line.NamedEntities);
        context.EntityIdMap = &namedEntities;
        SceneDegradation degradation;
        ApplyComponentBlock(world, context, *schema, entity, ToComponentBlock(line), entityLabel, noSceneFile, 0,
                            &degradation);
        context.EntityIdMap = nullptr;
        // The component still lacks the field: the apply kept the line again.
        if (kept.FindAwaitedField(entity, line.TypeId, line.Field))
            continue;
        for (const SceneDegradation::Skip& skip : degradation.skips)
        {
            if (!skip.preserved)
                KeepUnappliedLine(world, entity, line);
            Logger::Log::Warning("Scene: the kept line '{}.{} = {}' on '{}' did not apply now that {} has the field: "
                                 "{}; a save writes it back as written. Correct the value in the scene file, or set "
                                 "the field in the Inspector",
                                 line.Component, line.Field, line.RawText, entityLabel, line.Component, skip.message);
        }
        if (degradation.skips.empty())
        {
            Logger::Log::Info("Scene: applied the kept line '{}.{}' on '{}' now that the component has the field",
                              line.Component, line.Field, entityLabel);
            if (std::find(entities.begin(), entities.end(), entity) == entities.end())
                entities.push_back(entity);
        }
    }
}
} // namespace

std::size_t ResolveKeptComponents(ECS::World& world)
{
    EngineCore& engine = EngineCore::GetInstance();
    PrefabLibrary* library = engine.TryGetPrefabLibrary();
    std::size_t applied = 0;
    // A world without a store has kept nothing; GetUnresolvedComponents would create one.
    const ECS::UnresolvedComponentStore* kept = world.TryGetUnresolvedComponents();
    if (kept && (!kept->Empty() || !kept->FieldsEmpty()))
    {
        const EngineSceneLoadOptions load(engine.GetAssetManager(), engine.GetResolvedAssetRoot(),
                                          engine.GetWorkspaceRoot());
        std::vector<ECS::EntityHandle> entities;
        applied = ApplyRegisteredKeptComponents(world, load.Options, entities);
        ApplyAwaitedFieldLines(world, load.Options, entities);
        // As a scene load does, hold the prefabs that the PrefabRef fields of the applied components name.
        if (library && !entities.empty())
            HoldReferencedPrefabs(*library, world, load.Options, entities);
    }
    // A template built before the type registered keeps the component in the library's world.
    if (library)
        library->RebuildForRegisteredTypes();
    return applied;
}
} // namespace GameEngine::Scene
