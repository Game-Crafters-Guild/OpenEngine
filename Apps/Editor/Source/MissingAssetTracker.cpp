#include "MissingAssetTracker.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/CpuProfiler.h"
#include "Core/DeferredActionQueue.h"
#include "Components/SceneEntityTag.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "EditorContext.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Logger/Logger.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/FlatMap.h"

#include <algorithm>
#include <cstring>
#include <span>
#include <string_view>
#include <filesystem>
#include <system_error>
#include <utility>

namespace GameEngine
{

// The virtual IsPresent's default infers presence by running the schema's full
// Serialize (string formatting of every property) — per (entity x schema) that
// made a 21k-entity rescan a ~40 s main-thread block in Debug. Schemas whose
// name maps to a registered ECS component get an O(1) signature test instead;
// unmapped names keep the serialize probe (correct, just slow).
namespace
{
struct SchemaPresence
{
    const Scene::ISceneComponentSchema* Schema = nullptr;
    ECS::ComponentTypeId TypeId = 0; // 0 = no ECS mapping; use schema->IsPresent
};

std::vector<SchemaPresence> BuildPresenceTable(
    const std::vector<const Scene::ISceneComponentSchema*>& schemas)
{
    std::vector<SchemaPresence> table;
    table.reserve(schemas.size());
    for (const auto* schema : schemas)
    {
        if (!schema)
            continue;
        table.push_back({schema, ECS::ComponentRegistry::GetComponentTypeId(
                                     std::string(schema->GetComponentName()))});
    }
    return table;
}

bool IsSchemaPresent(const SchemaPresence& sp, const ECS::World& world, ECS::EntityHandle handle)
{
    return sp.TypeId != 0 ? world.HasComponent(handle, sp.TypeId)
                          : sp.Schema->IsPresent(world, handle);
}

// The schemas holding the asset references of every entity in `arch`: the hand-written schemas
// present on the entity, then the reflection schemas of its reflected components no hand-written
// schema serializes (the ones the scene save writes through reflection).
void AppendReflectionSchemas(const ECS::Archetype& arch, std::vector<const Scene::ISceneComponentSchema*>& out)
{
    out.clear();
    for (ECS::ComponentTypeId typeId : arch.GetSignature().GetComponents())
        if (const auto* schema = Scene::SceneSchemaRegistry::ReflectionSchemaForUnhandledType(typeId))
            out.push_back(schema);
}

void CollectEntitySchemas(const std::vector<SchemaPresence>& presence,
                          const std::vector<const Scene::ISceneComponentSchema*>& reflected, const ECS::World& world,
                          ECS::EntityHandle handle, std::vector<const Scene::ISceneComponentSchema*>& out)
{
    out.clear();
    for (const auto& sp : presence)
        if (IsSchemaPresent(sp, world, handle))
            out.push_back(sp.Schema);
    out.insert(out.end(), reflected.begin(), reflected.end());
}

// What one rescan reads for every reference. All are borrowed for the time of the walk.
struct RescanSources
{
    const AssetRegistry& Registry;
    const ECS::UnresolvedComponentStore* Unresolved = nullptr; // null when the world recorded no unresolved data
    const FlatMap<GUID, std::string>& LastKnownPaths;          // tombstone path by GUID, relative to the asset root
};

// What one rescan collects from the world.
struct RescanResult
{
    std::vector<MissingAssetEntry> Entries; // one for each missing GUID, from its first reference
    FlatSet<GUID> MissingGuids;
    FlatSet<GUID> ReferencedGuids; // every GUID that a component references, missing or not
    size_t EntityCount = 0;
    size_t ReferenceCount = 0; // references with a GUID that is not null
};

// Records one asset reference of `componentName` on the entity `entityTag`. A missing GUID gets one entry.
void RecordReference(RescanResult& result, const RescanSources& sources, std::string_view entityTag,
                     std::string_view componentName, const GUID& guid, AssetType type, std::string_view authoredPath,
                     std::string_view propertyName)
{
    if (guid.IsNull())
        return;
    ++result.ReferenceCount;
    const GUID canonical = sources.Registry.ResolveGuid(guid);
    result.ReferencedGuids.Insert(canonical);
    if (!Engine::Renderer::PrimitiveGenerator::BuiltInAssetName(canonical).empty())
        return; // An engine built-in has no file and no registry row, and is never missing.
    AssetMetadata metaUnused;
    if (sources.Registry.TryGetAssetMetadata(canonical, metaUnused))
        return; // Known to the registry — not missing.

    if (!result.MissingGuids.Insert(canonical))
        return; // Already seen this missing guid; skip duplicate.

    MissingAssetEntry e{};
    e.Guid = canonical;
    e.Type = type;
    e.AuthoredPath = std::string(authoredPath);
    if (const std::string* recorded =
            sources.Unresolved ? sources.Unresolved->FindUnresolvedReference(canonical.ToString()) : nullptr;
        recorded && !recorded->empty())
        e.LastKnownPath = *recorded;
    else if (const std::string* tomb = sources.LastKnownPaths.Find(canonical))
        e.LastKnownPath = *tomb;
    e.EntityTag = std::string(entityTag);
    e.ComponentName = std::string(componentName);
    e.PropertyName = std::string(propertyName);
    result.Entries.push_back(std::move(e));
}
} // namespace

bool MissingAssetTracker::Rescan(ECS::World& world, AssetRegistry& registry)
{
    GE_CPU_PROFILE_SCOPE("MissingAssetTracker.Rescan");
    Scene::EnsureBuiltInSchemasRegistered();
    const std::vector<SchemaPresence> presence =
        BuildPresenceTable(Scene::SceneSchemaRegistry::GetAllSorted());

    RescanResult result;

    // Two path sources, weakest last. The scene's authored path (recorded on the
    // world at load, since components keep only the GUID) names what the
    // reference asked for; the registry's tombstone names what this project last
    // had on disk for that GUID. The tombstones are built once per rescan —
    // GetMissingAssets enumerates the whole store, so it must not run per
    // reference.
    const std::filesystem::path assetRoot = registry.GetAssetRoot();
    FlatMap<GUID, std::string> lastKnownPaths;
    for (const auto& missing : registry.GetMissingAssets())
    {
        if (lastKnownPaths.Contains(missing.guid))
            continue;
        std::error_code error;
        const std::filesystem::path relativePath = std::filesystem::relative(missing.lastKnownPath, assetRoot, error);
        lastKnownPaths.InsertOrAssign(missing.guid,
                                      (error || relativePath.empty()) ? missing.lastKnownPath.string() : relativePath.string());
    }
    const RescanSources sources{registry, world.TryGetUnresolvedComponents(), lastKnownPaths};

    std::vector<const Scene::ISceneComponentSchema*> reflected;
    std::vector<const Scene::ISceneComponentSchema*> schemas;
    auto archetypes = world.GetAllArchetypes();
    for (auto* arch : archetypes)
    {
        if (!arch)
            continue;
        AppendReflectionSchemas(*arch, reflected);
        for (const auto& handle : arch->CollectEntities())
        {
            if (!handle.IsValid() || !world.IsValid(handle))
                continue;
            ++result.EntityCount;

            std::string entityTag;
            if (const auto* tag = world.GetComponent<Components::SceneEntityTag>(handle))
                entityTag.assign(tag->View());

            CollectEntitySchemas(presence, reflected, world, handle, schemas);
            for (const auto* schema : schemas)
            {
                schema->EnumerateAssetReferences(world, handle,
                    [&result, &sources, &entityTag, schema](const GUID& guid, AssetType type, std::string_view authoredPath,
                                                            std::string_view propertyName)
                    {
                        RecordReference(result, sources, entityTag, schema->GetComponentName(), guid, type, authoredPath,
                                        propertyName);
                    });
            }
        }
    }

    const size_t missingCount = result.Entries.size();
    bool missingSetChanged = false;
    {
        std::scoped_lock lock(m_Mutex);
        missingSetChanged = !std::ranges::equal(result.MissingGuids, m_MissingGuids);
        m_Entries = std::move(result.Entries);
        m_MissingGuids = std::move(result.MissingGuids);
        m_ReferencedGuids = std::move(result.ReferencedGuids);
        ++m_Version;
    }
    m_ResultIsFromPlayStart = false;
    Logger::Log::Info("MissingAssetTracker: rescan complete — {} missing asset reference(s). Walked {} reference(s) of {} entity(ies).",
                      missingCount, result.ReferenceCount, result.EntityCount);
    return missingSetChanged;
}

void MissingAssetTracker::OnFilesChanged(std::span<const GUID> changed)
{
    if (!m_PreUiActions)
        return;
    ECS::World* world = nullptr;
    AssetRegistry* registry = nullptr;
    if (!ResolveActiveTargets(world, registry))
        return;
    bool canChange = false;
    {
        std::scoped_lock lock(m_Mutex);
        canChange = std::any_of(changed.begin(), changed.end(), [this, registry](const GUID& guid) {
            AssetMetadata metaUnused;
            return m_ReferencedGuids.Contains(guid) || m_MissingGuids.Contains(guid) ||
                   !registry->TryGetAssetMetadata(guid, metaUnused);
        });
    }
    if (canChange)
        m_PreUiActions->EnqueueUnique("editor.missing-assets-rescan", [this]() { RescanForChangedFiles(); });
}

void MissingAssetTracker::RescanForChangedFiles()
{
    ECS::World* world = nullptr;
    AssetRegistry* registry = nullptr;
    if (!ResolveActiveTargets(world, registry))
        return;
    // Invoked outside m_Mutex: a listener can call the snapshot accessors, which take the lock.
    if (Rescan(*world, *registry))
        m_Changed.Invoke();
}

size_t MissingAssetTracker::ClearAllReferencesTo(ECS::World& world,
                                                 AssetRegistry& registry,
                                                 const GUID& guid)
{
    if (guid.IsNull())
        return 0;

    Scene::EnsureBuiltInSchemasRegistered();
    const std::vector<SchemaPresence> presence =
        BuildPresenceTable(Scene::SceneSchemaRegistry::GetAllSorted());

    size_t cleared = 0;
    std::vector<const Scene::ISceneComponentSchema*> reflected;
    std::vector<const Scene::ISceneComponentSchema*> schemas;
    auto archetypes = world.GetAllArchetypes();
    for (auto* arch : archetypes)
    {
        if (!arch)
            continue;
        AppendReflectionSchemas(*arch, reflected);
        for (const auto& handle : arch->CollectEntities())
        {
            if (!handle.IsValid() || !world.IsValid(handle))
                continue;
            CollectEntitySchemas(presence, reflected, world, handle, schemas);
            for (const auto* schema : schemas)
            {
                // Collect property names referencing this guid first; mutating
                // the entity during enumeration would invalidate the schema's
                // internal walk.
                std::vector<std::string> propsToClear;
                schema->EnumerateAssetReferences(world, handle,
                    [&](const GUID& g, AssetType, std::string_view, std::string_view propertyName)
                    {
                        if (g == guid)
                            propsToClear.emplace_back(propertyName);
                    });
                Scene::SceneReadContext stubCtx{};
                for (const auto& prop : propsToClear)
                {
                    std::string err;
                    if (schema->ApplyProperty(world, handle, stubCtx, prop, "0", &err))
                        ++cleared;
                    else
                        Logger::Log::Warning("MissingAssetTracker: failed to clear "
                                             "{}.{} on entity {}: {}",
                                             schema->GetComponentName(), prop, handle.ToString(), err);
                }
            }
        }
    }

    if (cleared > 0)
    {
        Logger::Log::Info("MissingAssetTracker: cleared {} reference(s) to {} from the scene.",
                          cleared, guid.ToString());
        Rescan(world, registry);
        m_Changed.Invoke();
    }
    return cleared;
}

MissingAssetTracker::~MissingAssetTracker()
{
    if (m_Notifications)
        m_Notifications->Unsubscribe(m_StructureSubscription);
}

void MissingAssetTracker::Bind(EditorContext* context, DeferredActionQueue* preUiActions)
{
    m_BoundContext = context;
    m_PreUiActions = preUiActions;
    m_FilesChanged.Reset();
    if (m_Notifications)
        m_Notifications->Unsubscribe(m_StructureSubscription);
    m_Notifications = nullptr;
    m_StructureSubscription = {};
    if (context && context->Assets)
        m_FilesChanged = context->Assets->FilesChanged.Subscribe([this](std::span<const GUID> changed) { OnFilesChanged(changed); });
    if (context && context->ChangeNotifications)
    {
        m_Notifications = context->ChangeNotifications;
        m_StructureSubscription = m_Notifications->SubscribeWorldStructureChanged(
            [this](const Editor::EditorChangeNotifications::WorldStructureChangedEvent& change) { OnWorldStructureChanged(change); });
    }
}

void MissingAssetTracker::OnWorldStructureChanged(const Editor::EditorChangeNotifications::WorldStructureChangedEvent& change)
{
    using StructureChange = Editor::EditorChangeNotifications::StructureChange;
    if (!change.world)
        return;
    switch (change.change)
    {
    case StructureChange::EnableState:
        // An entity switched on or off keeps its components, so it keeps its asset references.
        return;
    case StructureChange::PlayBegan:
        // The list is the list of the scene that is edited: the entities that the game makes are not scanned.
        m_ResultIsFromPlayStart = true;
        return;
    case StructureChange::PlayEnded:
        // Stop restores the scene of before Play, and the last scan before Play is correct for it.
        // A scan during Play read the Play world: only then is the restored scene scanned.
        if (std::exchange(m_ResultIsFromPlayStart, false))
            return;
        break;
    case StructureChange::Composition:
        break;
    }
    RescanActive();
}

bool MissingAssetTracker::ResolveActiveTargets(ECS::World*& outWorld,
                                               AssetRegistry*& outRegistry) const
{
    outWorld = nullptr;
    outRegistry = nullptr;
    if (!m_BoundContext)
    {
        Logger::Log::Warning("MissingAssetTracker: not bound to an EditorContext.");
        return false;
    }
    if (!m_BoundContext->World)
    {
        Logger::Log::Warning("MissingAssetTracker: bound context has no active World.");
        return false;
    }
    if (!m_BoundContext->Assets)
    {
        Logger::Log::Warning("MissingAssetTracker: bound context has no AssetManager.");
        return false;
    }
    outWorld = m_BoundContext->World;
    outRegistry = &m_BoundContext->Assets->GetRegistry();
    return true;
}

void MissingAssetTracker::RescanActive()
{
    ECS::World* world = nullptr;
    AssetRegistry* reg = nullptr;
    if (!ResolveActiveTargets(world, reg))
        return;
    Rescan(*world, *reg);
    m_Changed.Invoke();
}

size_t MissingAssetTracker::ClearAllReferencesToActive(const GUID& guid)
{
    ECS::World* world = nullptr;
    AssetRegistry* reg = nullptr;
    if (!ResolveActiveTargets(world, reg))
        return 0;
    return ClearAllReferencesTo(*world, *reg, guid);
}

void MissingAssetTracker::Clear()
{
    {
        std::scoped_lock lock(m_Mutex);
        m_Entries.clear();
        m_MissingGuids.Clear();
        m_ReferencedGuids.Clear();
        ++m_Version;
    }
    m_ResultIsFromPlayStart = false;
    m_Changed.Invoke();
}

std::vector<MissingAssetEntry> MissingAssetTracker::GetMissing() const
{
    std::scoped_lock lock(m_Mutex);
    return m_Entries;
}

bool MissingAssetTracker::IsAssetMissing(const GUID& guid) const
{
    std::scoped_lock lock(m_Mutex);
    return m_MissingGuids.Contains(guid);
}

size_t MissingAssetTracker::GetMissingCount() const
{
    std::scoped_lock lock(m_Mutex);
    return m_Entries.size();
}

uint32_t MissingAssetTracker::GetVersion() const
{
    std::scoped_lock lock(m_Mutex);
    return m_Version;
}

MissingAssetTracker::Subscription MissingAssetTracker::AddListener(Listener cb)
{
    return m_Changed.Subscribe(std::move(cb));
}

} // namespace GameEngine
