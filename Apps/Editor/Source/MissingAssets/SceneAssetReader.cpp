#include "MissingAssets/SceneAssetReader.h"

#include "Assets/AssetRegistry.h"
#include "Components/PrefabInstance.h"
#include "Components/SceneLostPrefab.h"
#include "Components/SceneSubsceneInstance.h"
#include "ECS/Archetype/ArchetypeTable.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "Scene/ReflectionSceneSchema.h"
#include "Scene/SavedComponentSchemas.h"
#include "Scene/SceneSchemaRegistry.h"

#include <algorithm>
#include <array>
#include <optional>
#include <string>

namespace GameEngine
{

namespace
{
// The schemas that can name an asset for the entities of `archetype`: those of a scene save, without a reflection
// schema of a component that has no asset field. Only ISceneComponentSchema::IsSavedState can differ between two
// entities of one archetype.
std::vector<const Scene::ISceneComponentSchema*> SchemasOf(const ECS::Archetype& archetype,
                                                           Scene::SavedComponentSchemas& saved)
{
    std::vector<const Scene::ISceneComponentSchema*> schemas = saved.FindForArchetype(archetype).Schemas;
    std::erase_if(schemas,
                  [&saved](const Scene::ISceneComponentSchema* schema)
                  {
                      const ECS::ComponentTypeId type = schema->GetOwnedComponentType();
                      return saved.Find(type).Reflected && !Scene::HoldsAssetField(type);
                  });
    return schemas;
}

std::span<const ECS::EntityHandle> EntitiesOf(const ECS::ArchetypeChunk& chunk)
{
    return {chunk.GetEntityHandles(), chunk.GetCount()};
}

// Calls `visit` for the prefab and for the scene that `entity` is an instance of. No schema lists these two.
void VisitSources(const ECS::World& world, ECS::EntityHandle entity, SceneAssetReader::ReferenceVisitor visit)
{
    const auto* prefab = world.GetComponent<Components::PrefabInstance>(entity);
    if (prefab && !prefab->Source.IsNull())
        visit({.Entity = entity, .ComponentName = "Prefab", .Guid = prefab->Source, .Type = AssetType::Prefab});
    const auto* lost = world.GetComponent<Components::SceneLostPrefab>(entity);
    if (const GUID source = lost ? GUID(std::string(lost->SourceGuid.View())) : GUID(); !source.IsNull())
        visit({.Entity = entity,
               .ComponentName = "Prefab",
               .Guid = source,
               .Type = AssetType::Prefab,
               .AuthoredPath = lost->SourcePath.View()});
    const auto* scene = world.GetComponent<Components::SceneSubsceneInstance>(entity);
    if (const GUID source = scene ? GUID(std::string(scene->SourceGuid())) : GUID(); !source.IsNull())
        visit({.Entity = entity,
               .ComponentName = "Scene",
               .Guid = source,
               .Type = AssetType::Scene,
               .AuthoredPath = scene->SourcePath()});
}

// Calls `visit` for each reference that `schemas` enumerate for `entities`, except the null ones and those of a
// component in a state that no save writes, and with `hasSource` for the sources of the instances.
void VisitEntities(const ECS::World& world, std::span<const ECS::EntityHandle> entities,
                   std::span<const Scene::ISceneComponentSchema* const> schemas, bool hasSource,
                   SceneAssetReader::ReferenceVisitor visit)
{
    SceneAssetReference found;
    const Scene::ISceneComponentSchema::AssetRefVisitor visitReference =
        [&world, &found, visit](const GUID& guid, AssetType type, std::string_view authoredPath,
                                std::string_view propertyName)
    {
        // Asked for a found reference only: some schemas read the component to answer, and most name no asset.
        if (guid.IsNull() || !found.Schema->IsSavedState(world, found.Entity))
            return;
        found.Guid = guid;
        found.Type = type;
        found.AuthoredPath = authoredPath;
        found.PropertyName = propertyName;
        visit(found);
    };
    for (const ECS::EntityHandle entity : entities)
    {
        found.Entity = entity;
        for (const Scene::ISceneComponentSchema* schema : schemas)
        {
            found.Schema = schema;
            found.ComponentName = schema->GetComponentName();
            schema->EnumerateAssetReferences(world, entity, visitReference);
        }
        if (hasSource)
            VisitSources(world, entity, visit);
    }
}
} // namespace

void SceneAssetReader::Read(const ECS::World& world, const AssetRegistry& registry)
{
    Scene::EnsureBuiltInSchemasRegistered();
    // Sampled before the read, as ECS::ChangeGate asks: another thread can register an asset or load a clip during it.
    const Sources sources{.WorldId = world.GetWorldId(),
                          .ResetGeneration = world.GetLifecycleResetGeneration(),
                          .SchemaVersion = Scene::SceneSchemaRegistry::GetVersion(),
                          .AssetChanges = registry.GetMetaValueChangeCount(),
                          .ClipChanges = Engine::Renderer::ClipStore::Instance().GetChangeCount()};
    if (m_Sources != sources)
        *this = {};
    const std::uint64_t entryVersion = world.GetGlobalSystemVersion();
    m_EntitiesRead = 0;
    FollowArchetypes(world);
    for (const ECS::Archetype* archetype : m_Archetypes)
        ReadArchetype(world, *archetype, m_Known.find(archetype)->second);

    m_Gate.LastRunVersion = entryVersion;
    m_Sources = sources;
}

void SceneAssetReader::Visit(const ECS::World& world, const FastHashSet<GUID>& assets, ReferenceVisitor visit) const
{
    const auto visitNamed = [&assets, visit](const SceneAssetReference& found)
    {
        if (assets.contains(found.Guid))
            visit(found);
    };
    for (const ECS::Archetype* archetype : m_Archetypes)
    {
        const KnownArchetype& known = m_Known.find(archetype)->second;
        const std::span<const ECS::ArchetypeChunk> chunks = archetype->GetTable().GetChunks();
        for (std::size_t index = 0; index < known.Chunks.size(); ++index)
            if (std::ranges::any_of(known.Chunks[index].Assets,
                                    [&assets](const GUID& guid) { return assets.contains(guid); }))
                VisitEntities(world, EntitiesOf(chunks[index]), known.Schemas, known.HasSource, visitNamed);
    }
}

void SceneAssetReader::FollowArchetypes(const ECS::World& world)
{
    m_Archetypes.clear();
    m_EntityCount = 0;
    for (auto& [archetype, known] : m_Known)
        known.Found = false;
    const std::array sourceTypes = {ECS::GetComponentTypeId<Components::PrefabInstance>(),
                                    ECS::GetComponentTypeId<Components::SceneLostPrefab>(),
                                    ECS::GetComponentTypeId<Components::SceneSubsceneInstance>()};
    std::optional<Scene::SavedComponentSchemas> saved; // for new archetypes only
    for (const ECS::Archetype* archetype : world.GetAllArchetypes())
    {
        if (!archetype || !archetype->HasTable())
            continue;
        m_EntityCount += archetype->GetEntityCount();
        const ECS::ComponentSignature& signature = archetype->GetSignature();
        const auto [entry, added] = m_Known.try_emplace(archetype);
        KnownArchetype& known = entry->second;
        // A pruned archetype's address can come back with other components.
        if (added || known.Signature.GetComponents() != signature.GetComponents())
        {
            DropChunks(known, 0);
            if (!saved)
                saved.emplace();
            known.Signature = signature;
            known.Schemas = SchemasOf(*archetype, *saved);
            known.Columns.clear();
            for (const Scene::ISceneComponentSchema* schema : known.Schemas)
            {
                known.Columns.push_back(archetype->GetTable().FindColumnIndex(schema->GetOwnedComponentType()));
                for (const ECS::ComponentTypeId type : schema->GetOtherSourceTypes())
                    known.Columns.push_back(archetype->GetTable().FindColumnIndex(type));
            }
            known.HasSource = false;
            for (const ECS::ComponentTypeId source : sourceTypes)
            {
                if (!signature.Contains(source))
                    continue;
                known.HasSource = true;
                known.Columns.push_back(archetype->GetTable().FindColumnIndex(source));
            }
        }
        known.Found = true;
        if (!known.Schemas.empty() || known.HasSource)
            m_Archetypes.push_back(archetype);
    }
    for (auto entry = m_Known.begin(); entry != m_Known.end();)
    {
        if (entry->second.Found)
        {
            ++entry;
            continue;
        }
        DropChunks(entry->second, 0);
        entry = m_Known.erase(entry);
    }
}

void SceneAssetReader::ReadArchetype(const ECS::World& world, const ECS::Archetype& archetype, KnownArchetype& known)
{
    const ECS::ArchetypeTable& table = archetype.GetTable();
    const std::span<const ECS::ArchetypeChunk> chunks = table.GetChunks();
    if (known.Chunks.size() > chunks.size())
        DropChunks(known, chunks.size());
    known.Chunks.resize(chunks.size());
    // A stamp says that a row of the chunk has a new value. A removal moves the last row of the table into the hole and
    // stamps the chunk of the hole alone. So the last chunk loses a row with no stamp, and its number of rows shows it.
    for (std::size_t index = 0; index < chunks.size(); ++index)
        if (chunks[index].GetCount() != known.Chunks[index].EntityCount ||
            table.AnyColumnChangedSince(index, known.Columns, m_Gate.LastRunVersion))
            ReadChunk(world, EntitiesOf(chunks[index]), known, known.Chunks[index]);
}

void SceneAssetReader::ReadChunk(const ECS::World& world, std::span<const ECS::EntityHandle> entities,
                                 const KnownArchetype& known, KnownChunk& chunk)
{
    m_EntitiesRead += entities.size();
    chunk.EntityCount = entities.size();
    m_ChunkAssets.clear();
    VisitEntities(world, entities, known.Schemas, known.HasSource,
                  [this](const SceneAssetReference& found) { m_ChunkAssets.push_back(found.Guid); });
    m_ReferenceCount += m_ChunkAssets.size();
    m_ReferenceCount -= chunk.References;
    chunk.References = m_ChunkAssets.size();

    std::sort(m_ChunkAssets.begin(), m_ChunkAssets.end());
    m_ChunkAssets.erase(std::unique(m_ChunkAssets.begin(), m_ChunkAssets.end()), m_ChunkAssets.end());
    if (m_ChunkAssets == chunk.Assets)
        return;
    for (const GUID& guid : m_ChunkAssets)
        ++m_Assets[guid];
    ReleaseAssets(chunk);
    chunk.Assets.assign(m_ChunkAssets.begin(), m_ChunkAssets.end());
}

void SceneAssetReader::DropChunks(KnownArchetype& known, std::size_t first)
{
    for (std::size_t index = first; index < known.Chunks.size(); ++index)
    {
        m_ReferenceCount -= known.Chunks[index].References;
        ReleaseAssets(known.Chunks[index]);
    }
    known.Chunks.resize(first);
}

void SceneAssetReader::ReleaseAssets(const KnownChunk& chunk)
{
    for (const GUID& guid : chunk.Assets)
        if (const auto held = m_Assets.find(guid); --held->second == 0)
            m_Assets.erase(held);
}

} // namespace GameEngine
