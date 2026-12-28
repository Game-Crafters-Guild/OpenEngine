#include "MissingAssetTracker.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetPathKey.h"
#include "Assets/AssetRegistry.h"
#include "Core/CpuProfiler.h"
#include "Core/DeferredActionQueue.h"
#include "Components/Name.h"
#include "ECS/ECSTemplates.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "EditorContext.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Logger/Logger.h"
#include "Scene/KeptComponentResolver.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/FlatMap.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "UndoRedo/EntityComponentsEdit.h"
#include "UndoRedo/GenericEditUndo.h"
#include "UndoRedo/IEditorCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <limits>
#include <memory>
#include <span>
#include <string_view>
#include <utility>

namespace GameEngine
{

namespace
{
// What one rescan reads for every asset. All are borrowed for the time of the walk.
struct RescanSources
{
    AssetRegistry& Registry;
    const ECS::World& World;
    const ECS::UnresolvedComponentStore* Unresolved = nullptr; // null when the world recorded no unresolved data
    const FastHashMap<GUID, std::filesystem::path>& EarlierFiles; // the referenced files of the scan before
};

constexpr std::size_t kNoEntry = std::numeric_limits<std::size_t>::max();

// What one rescan collects from the world.
struct RescanResult
{
    std::vector<MissingAssetEntry> Entries;    // one for each missing asset
    std::vector<ECS::EntityHandle> FirstUsers; // for each entry, the entity that it describes
    std::vector<ECS::EntityHandle> LastUsers;  // for each entry, the last entity that it counts
    // See MissingAssetTracker::m_MissingEntries; kNoEntry until the first reference is recorded.
    FlatMap<GUID, std::size_t> MissingEntries;
    FastHashMap<GUID, std::filesystem::path> ReferencedFiles; // see MissingAssetTracker::m_ReferencedFiles
    FastHashSet<GUID> MissingGuids;         // each GUID by which the scene names a missing asset
    FastHashMap<GUID, GUID> MissingFormers; // for each of them that the registry redirects, the GUID of the asset
};

// Makes `entry` describe the reference `found`.
void DescribeUser(MissingAssetEntry& entry, const RescanSources& sources, const SceneAssetReference& found)
{
    entry.Type = found.Type;
    entry.AuthoredPath = std::string(found.AuthoredPath);
    entry.EntityName = Editor::EntityDisplayName(sources.World, found.Entity);
    entry.ComponentName = std::string(found.ComponentName);
    entry.PropertyName = std::string(found.PropertyName);
}

// Asks the registry for the asset that the scene names by `guid`.
void FindAsset(RescanResult& result, const RescanSources& sources, const GUID& guid)
{
    const GUID canonical = sources.Registry.ResolveGuid(guid);
    const auto [referenced, isNew] = result.ReferencedFiles.try_emplace(canonical);
    // An engine built-in has no file and no registry row, and is never missing.
    if (isNew && Engine::Renderer::PrimitiveGenerator::BuiltInAssetName(canonical).empty())
    {
        referenced->second = sources.Registry.FindAssetPath(canonical);
        if (const auto earlier = sources.EarlierFiles.find(canonical);
            referenced->second.empty() && earlier != sources.EarlierFiles.end())
            referenced->second = earlier->second;
        if (!sources.Registry.HasAssetFile(canonical))
            result.MissingEntries.InsertOrAssign(canonical, kNoEntry);
    }
    if (!result.MissingEntries.Contains(canonical))
        return;
    result.MissingGuids.insert(guid);
    if (canonical != guid)
        result.MissingFormers.emplace(guid, canonical);
}

// The entry of the missing asset `guid`, from its first reference.
MissingAssetEntry MakeEntry(const RescanSources& sources, const GUID& guid, const SceneAssetReference& found)
{
    MissingAssetEntry entry;
    entry.Guid = guid;
    entry.HasRecord = sources.Registry.HasAssetMetadata(guid);
    DescribeUser(entry, sources, found);
    if (const std::string* recorded =
            sources.Unresolved ? sources.Unresolved->FindUnresolvedReference(guid.ToString()) : nullptr;
        recorded && !recorded->empty())
        entry.LastKnownPath = *recorded;
    return entry;
}

// Records `found`, a reference to a missing asset. An entry counts each entity once.
void RecordReference(RescanResult& result, const RescanSources& sources, const SceneAssetReference& found)
{
    const auto former = result.MissingFormers.find(found.Guid);
    const GUID& canonical = former == result.MissingFormers.end() ? found.Guid : former->second;
    std::size_t& index = *result.MissingEntries.Find(canonical);
    if (index == kNoEntry)
    {
        index = result.Entries.size();
        result.Entries.push_back(MakeEntry(sources, canonical, found));
        result.FirstUsers.push_back(found.Entity);
        result.LastUsers.push_back(found.Entity);
    }
    if (std::exchange(result.LastUsers[index], found.Entity) != found.Entity)
        ++result.Entries[index].EntityCount;
    result.Entries[index].IsPlaced |= !found.Schema;
    // The walk goes by archetype, and an entity changes its archetype with each component that it gets.
    if (found.Entity.Index < result.FirstUsers[index].Index)
    {
        result.FirstUsers[index] = found.Entity;
        DescribeUser(result.Entries[index], sources, found);
    }
}

// Gives each entry for which the scene names no path the last path that the registry knows, in the spelling of the
// file, else the file that the asset had at an earlier scan. Asks for these assets alone.
void FillLastKnownPaths(const AssetRegistry& registry, RescanResult& result)
{
    if (result.Entries.empty())
        return;
    const std::filesystem::path assetRoot = registry.GetAssetRoot();
    for (MissingAssetEntry& entry : result.Entries)
    {
        if (!entry.LastKnownPath.empty())
            continue;
        const std::filesystem::path last = registry.FindLastKnownPath(entry.Guid);
        const std::filesystem::path& file = last.empty() ? result.ReferencedFiles.at(entry.Guid) : last;
        std::string relative;
        // Without the disk, so a file below a link has the path that the project names.
        if (!last.empty() && AssetPaths::TryMakeCanonicalRelativePath(assetRoot, last, relative))
            entry.LastKnownPath = PathToNativeUtf8(PathFromUtf8(relative).make_preferred());
        else if (!file.empty())
            entry.LastKnownPath = AssetDisplayPath(file, assetRoot);
    }
}

// Puts the entries in the order of their paths, as a user reads them: without the letter case. Gives MissingEntries
// their new indices. Call it after the walk: the other indices of `result` are wrong then. An asset for which the walk
// found no entity is not missing: a schema that reads another component than its own can name one.
void SortEntriesByPath(RescanResult& result)
{
    std::ranges::sort(result.Entries, [](const MissingAssetEntry& left, const MissingAssetEntry& right)
    {
        return EqualsIgnoreCase(left.Path(), right.Path()) ? left.Guid < right.Guid
                                                           : LessIgnoreCase(left.Path(), right.Path());
    });
    result.MissingEntries.Clear();
    for (std::size_t index = 0; index < result.Entries.size(); ++index)
        result.MissingEntries.InsertOrAssign(result.Entries[index].Guid, index);
}

constexpr const char* kRemoveReferencesLabel = "Remove Reference from Scene";

// The references of one entity to one asset.
struct EntityReferences
{
    struct Slot
    {
        const Scene::ISceneComponentSchema* Schema = nullptr;
        std::string PropertyName;
    };
    ECS::EntityHandle Entity;
    std::vector<Slot> Slots;
};

// The references in `world` that the registry resolves to `canonical`, with `assets` as it read the world, and without
// the source of an instance: no field names it. A caller changes the world after this returned.
std::vector<EntityReferences> CollectReferencesTo(const ECS::World& world, const SceneAssetReader& assets,
                                                  const AssetRegistry& registry, const GUID& canonical)
{
    FastHashSet<GUID> named;
    for (const auto& [guid, chunkCount] : assets.GetAssets())
        if (registry.ResolveGuid(guid) == canonical)
            named.insert(guid);
    std::vector<EntityReferences> result;
    assets.Visit(world, named, [&result](const SceneAssetReference& found) {
        if (!found.Schema)
            return;
        if (result.empty() || result.back().Entity != found.Entity)
            result.push_back({found.Entity, {}});
        result.back().Slots.push_back({found.Schema, std::string(found.PropertyName)});
    });
    return result;
}

// Clears `references` as one undo command and announces the changed components. Returns the number of cleared ones.
size_t ClearReferences(ECS::World& world, const EntityReferences& references, Editor::UndoRedoService* undo,
                       Editor::EditorChangeNotifications* notifications)
{
    size_t cleared = 0;
    const auto clear = [&world, &references, &cleared]() {
        const Scene::SceneReadContext context{};
        for (const EntityReferences::Slot& slot : references.Slots)
        {
            std::string error;
            if (slot.Schema->ApplyProperty(world, references.Entity, context, slot.PropertyName, "0", &error))
                ++cleared;
            else
                Logger::Log::Warning("MissingAssetTracker: failed to clear {}.{} on entity {}: {}",
                                     slot.Schema->GetComponentName(), slot.PropertyName, references.Entity.ToString(), error);
        }
        return cleared > 0;
    };
    const auto announce = [&world, &references, notifications]() {
        if (!notifications)
            return;
        for (const EntityReferences::Slot& slot : references.Slots)
            notifications->NotifyComponentChanged({&world, references.Entity, slot.Schema->GetOwnedComponentType(),
                                                   Editor::EditChangeKind::UndoRedo});
    };
    Editor::CommitEntityComponentsEdit(world, references.Entity, undo, notifications, kRemoveReferencesLabel, clear,
                                       announce);
    return cleared;
}

// The last command of the undo step. It writes nothing, and a replay of the step scans the scene again.
class ScanAgainStep final : public Editor::IEditorCommand
{
  public:
    explicit ScanAgainStep(MissingAssetTracker& tracker) : m_Tracker(tracker) {}

    const char* GetName() const override { return kRemoveReferencesLabel; }
    void Do() override { NotifyReplay(); }
    void Undo() override { NotifyReplay(); }
    Editor::ReplayResult TryUndo() override { return Editor::ReplayResult::PassedOver; }
    Editor::ReplayResult TryRedo() override { return Editor::ReplayResult::PassedOver; }
    void NotifyReplay() override { m_Tracker.RescanScene(); }

  private:
    MissingAssetTracker& m_Tracker;
};
} // namespace

bool MissingAssetTracker::Rescan(ECS::World& world, AssetRegistry& registry)
{
    GE_CPU_PROFILE_SCOPE("MissingAssetTracker.Rescan");
    RescanResult result;
    const RescanSources sources{registry, world, world.TryGetUnresolvedComponents(), m_ReferencedFiles};
    // The registry is asked for each asset at each scan: an asset can land or go away with no change of the world.
    m_SceneAssets.Read(world, registry);
    result.ReferencedFiles.reserve(m_SceneAssets.GetAssets().size());
    for (const auto& [guid, chunkCount] : m_SceneAssets.GetAssets())
        FindAsset(result, sources, guid);
    if (!result.MissingGuids.empty())
        m_SceneAssets.Visit(world, result.MissingGuids, [&result, &sources](const SceneAssetReference& found)
                            { RecordReference(result, sources, found); });
    FillLastKnownPaths(registry, result);
    SortEntriesByPath(result);

    const std::size_t assetCount = result.ReferencedFiles.size();
    const size_t missingCount = result.Entries.size();
    bool missingSetChanged = false;
    {
        std::scoped_lock lock(m_Mutex);
        const auto guidOf = &std::pair<GUID, size_t>::first;
        missingSetChanged = !std::ranges::equal(result.MissingEntries, m_MissingEntries, {}, guidOf, guidOf);
        m_Entries = std::move(result.Entries);
        m_MissingEntries = std::move(result.MissingEntries);
        m_ReferencedFiles = std::move(result.ReferencedFiles);
        ++m_Version;
    }
    m_ResultIsFromPlayStart = false;
    m_RescanQueued = false;
    m_FilesChangedSinceRescan = false;
    Logger::Log::Info("MissingAssetTracker: rescan complete — {} missing asset reference(s). {} entity(ies) name {} asset(s) in {} reference(s); {} entity(ies) read again.",
                      missingCount, m_SceneAssets.GetEntityCount(), assetCount, m_SceneAssets.GetReferenceCount(),
                      m_SceneAssets.GetEntitiesRead());
    return missingSetChanged;
}

void MissingAssetTracker::OnFilesChanged(std::span<const GUID> changed)
{
    if (!m_PreUiActions)
        return;
    // The file at the path of a reference can be gone now, or back.
    if (!m_BoundContext->Assets->GetReferencesFoundByPath().IsEmpty() && RefreshShownByPath())
        m_Changed.Invoke();
    ECS::World* world = nullptr;
    AssetRegistry* registry = nullptr;
    if (!ResolveActiveTargets(world, registry))
        return;
    bool canChange = false;
    {
        std::scoped_lock lock(m_Mutex);
        for (const GUID& guid : changed)
        {
            if (!registry->HasAssetMetadata(guid))
            {
                canChange = true; // A component can name it since the last scan, so the list of files does not decide.
                continue;
            }
            // The registry can lead to a new GUID since the last scan, so the batch can name the asset by either one.
            const GUID canonical = registry->ResolveGuid(guid);
            if (!m_ReferencedFiles.contains(guid) && !m_ReferencedFiles.contains(canonical))
                continue;
            // The record can go away on another thread since the question above, and an empty path means a built-in.
            if (std::filesystem::path file = registry->FindAssetPath(guid); !file.empty())
                m_ReferencedFiles.insert_or_assign(canonical, std::move(file));
        }
        // The batch does not name each asset that came or went: a file that replaces another by a rename loses its own
        // record, and a redirect brings an asset back under the GUID of its new file.
        const auto cameOrWent = [this, registry](const auto& used) {
            const size_t* const missing = m_MissingEntries.Find(used.first);
            if (!missing) // An engine built-in has no path. It has no file and no record, and is never missing.
                return !used.second.empty() && !registry->HasAssetFile(used.first);
            return registry->HasAssetFile(used.first) ||
                   registry->HasAssetMetadata(used.first) != m_Entries[*missing].HasRecord;
        };
        canChange = canChange || std::ranges::any_of(m_ReferencedFiles, cameOrWent);
    }
    if (!canChange)
        return;
    m_FilesChangedSinceRescan = true;
    QueueRescan();
}

void MissingAssetTracker::OnKeptDataApplied(const ECS::World& world)
{
    if (m_BoundContext && m_BoundContext->World == &world)
        QueueRescan();
}

void MissingAssetTracker::QueueRescan()
{
    if (!m_PreUiActions)
        return;
    m_RescanQueued = true;
    m_PreUiActions->EnqueueUnique("editor.missing-assets-rescan", [this]() { RescanIfQueued(); });
}

void MissingAssetTracker::RescanIfQueued()
{
    if (!m_RescanQueued)
        return;
    ECS::World* world = nullptr;
    AssetRegistry* registry = nullptr;
    if (!ResolveActiveTargets(world, registry))
        return;
    FlatSet<GUID> goneBefore;
    for (const MissingAssetEntry& entry : m_Entries)
        if (!entry.HasRecord)
            goneBefore.Insert(entry.Guid);
    const bool filesChanged = m_FilesChangedSinceRescan;
    const bool hasChanged = Rescan(*world, *registry);
    // The record of an asset that is on the list already can go, and that changes no row of the list. Without a changed
    // file no asset went away: a component that arrived names one that is not there.
    if (filesChanged)
        ReportLostAssets(goneBefore, *registry);
    // Components that arrived can add entities to a row, also when the set of missing assets stays the same.
    // Invoked outside m_Mutex: a listener can call the snapshot accessors, which take the lock.
    if (hasChanged || !filesChanged)
        m_Changed.Invoke();
}

void MissingAssetTracker::ReportLostAssets(const FlatSet<GUID>& goneBefore, AssetRegistry& registry) const
{
    // A change of the branch can take many assets. The first ones say what happened, and the panel lists all.
    constexpr size_t kNamedAssets = 5;
    constexpr std::string_view kNamedAssetIsGone =
        "The scene keeps the reference and finds the asset again when it comes back. To use another asset, assign it "
        "to these entities.";
    constexpr std::string_view kPlacedAssetIsGone =
        "When the scene opens again without it, these entities have no parts. Restore the file, or delete these "
        "entities.";
    size_t lost = 0;
    const std::string scene = m_BoundContext->OpenSceneName ? m_BoundContext->OpenSceneName() : std::string();
    for (const MissingAssetEntry& entry : GetMissing())
    {
        if (entry.HasRecord || goneBefore.Contains(entry.Guid) || ++lost > kNamedAssets)
            continue;
        const auto file = m_ReferencedFiles.find(entry.Guid);
        const bool isOtherFileThere = file != m_ReferencedFiles.end() && !file->second.empty() &&
                                      registry.HasAssetFile(registry.FindRegisteredGuid(file->second));
        Logger::Log::Warning("The asset '{}' is gone{}. Entities that use it in the open scene{}: {}.\n"
                             "{} The Missing Assets panel lists the asset.",
                             entry.LastKnownPath.empty() ? entry.Guid.ToString() : entry.LastKnownPath,
                             isOtherFileThere ? ", and another file has this name now" : "",
                             scene.empty() ? "" : " '" + scene + "'", entry.EntityCount,
                             entry.IsPlaced ? kPlacedAssetIsGone : kNamedAssetIsGone);
    }
    if (lost > kNamedAssets)
        Logger::Log::Warning("{} more assets of the open scene are gone. The Missing Assets panel lists them.",
                             lost - kNamedAssets);
}

bool MissingAssetTracker::RefreshShownByPath()
{
    std::vector<AssetShownByPath> shown = CollectAssetsShownByPath(*m_BoundContext->Assets);
    if (shown == m_ShownByPath)
        return false;
    ReportAssetsShownByPath(shown);
    std::scoped_lock lock(m_Mutex);
    m_ShownByPath = std::move(shown);
    ++m_Version;
    return true;
}

void MissingAssetTracker::ReportAssetsShownByPath(std::span<const AssetShownByPath> shown)
{
    // A project that lost its asset table finds each asset by its path.
    constexpr size_t kLoggedAssets = 20;
    size_t reported = 0;
    for (const AssetShownByPath& asset : shown)
        if (m_ReportedShownByPath.Insert({asset.User, asset.Guid}) && ++reported <= kLoggedAssets)
            Logger::Log::Warning("{}", DescribeAssetShownByPath(asset));
    if (reported > kLoggedAssets)
        Logger::Log::Warning("{} more assets are used only because of their path. The Missing Assets panel lists them.",
                             reported - kLoggedAssets);
}

size_t MissingAssetTracker::ClearAllReferencesTo(ECS::World& world,
                                                 AssetRegistry& registry,
                                                 const GUID& guid)
{
    if (guid.IsNull())
        return 0;

    // The list that the user sees can be older than the files, and a reference to an asset that came back works.
    Rescan(world, registry);
    const GUID canonical = registry.ResolveGuid(guid);
    size_t cleared = 0;
    if (IsAssetMissing(canonical))
    {
        const std::vector<EntityReferences> toClear = CollectReferencesTo(world, m_SceneAssets, registry, canonical);
        const auto clearAll = [this, &world, &toClear, &cleared]() {
            for (const EntityReferences& references : toClear)
                cleared += ClearReferences(world, references, m_BoundContext->UndoRedo, m_BoundContext->ChangeNotifications);
        };
        if (Editor::UndoRedoService* undo = m_BoundContext->UndoRedo)
        {
            Editor::CommitGenericEdit(world, *undo, kRemoveReferencesLabel, [this, undo, &clearAll, &cleared]() {
                clearAll();
                if (cleared > 0)
                    undo->CommitAlreadyApplied(std::make_unique<ScanAgainStep>(*this));
            });
        }
        else
            clearAll();
        Rescan(world, registry);
    }
    Logger::Log::Info("MissingAssetTracker: cleared {} reference(s) to {} from the scene.", cleared, guid.ToString());
    m_Changed.Invoke();
    return cleared;
}

MissingAssetTracker::~MissingAssetTracker()
{
    if (!m_Notifications)
        return;
    m_Notifications->Unsubscribe(m_StructureSubscription);
    m_Notifications->Unsubscribe(m_ComponentSubscription);
}

void MissingAssetTracker::Bind(EditorContext* context, DeferredActionQueue* preUiActions)
{
    m_BoundContext = context;
    m_PreUiActions = preUiActions;
    m_FilesChanged.Reset();
    m_KeptDataApplied.Reset();
    m_ReferencesFoundByPathChanged.Reset();
    if (m_Notifications)
    {
        m_Notifications->Unsubscribe(m_StructureSubscription);
        m_Notifications->Unsubscribe(m_ComponentSubscription);
    }
    m_Notifications = nullptr;
    m_StructureSubscription = {};
    m_ComponentSubscription = {};
    if (context && context->Assets)
    {
        m_FilesChanged = context->Assets->FilesChanged.Subscribe([this](std::span<const GUID> changed) { OnFilesChanged(changed); });
        m_ReferencesFoundByPathChanged = context->Assets->ReferencesFoundByPathChanged.Subscribe(
            [this]()
            {
                if (RefreshShownByPath())
                    m_Changed.Invoke();
            });
        // A load before this can have added entries, and the event for them is over.
        if (RefreshShownByPath())
            m_Changed.Invoke();
    }
    if (context)
        m_KeptDataApplied = Scene::SubscribeKeptDataApplied([this](ECS::World& world) { OnKeptDataApplied(world); });
    if (context && context->ChangeNotifications)
    {
        m_Notifications = context->ChangeNotifications;
        m_StructureSubscription = m_Notifications->SubscribeWorldStructureChanged(
            [this](const Editor::EditorChangeNotifications::WorldStructureChangedEvent& change) { OnWorldStructureChanged(change); });
        m_ComponentSubscription = m_Notifications->SubscribeComponentChanged(
            [this](const Editor::EditorChangeNotifications::ComponentChangedEvent& change) { OnComponentChanged(change); });
    }
}

void MissingAssetTracker::OnComponentChanged(const Editor::EditorChangeNotifications::ComponentChangedEvent& change)
{
    // A row of the panel shows the name of an entity. One step can rename many entities, so the frame scans once.
    const bool isRename = change.componentType == ECS::GetComponentTypeId<Components::Name>() &&
                          change.kind != Editor::EditorChangeNotifications::ChangeKind::Preview;
    if (isRename && m_PreUiActions && GetMissingCount() > 0)
        m_PreUiActions->EnqueueUnique("editor.missing-assets-names", [this]() { RescanScene(); });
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
    case StructureChange::PrefabFile:
        // The tracker hears of the file itself: OnFilesChanged queues the scan that names each lost asset in the log.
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
    RescanScene();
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
    if (m_BoundContext && m_BoundContext->Assets)
        (void)RefreshShownByPath();
    RescanScene();
}

void MissingAssetTracker::RescanScene()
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
        m_MissingEntries.Clear();
        m_ReferencedFiles.clear();
        ++m_Version;
    }
    m_SceneAssets = {};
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
    return m_MissingEntries.Contains(guid);
}

size_t MissingAssetTracker::GetMissingCount() const
{
    std::scoped_lock lock(m_Mutex);
    return m_Entries.size();
}

std::vector<AssetShownByPath> MissingAssetTracker::GetShownByPath() const
{
    std::scoped_lock lock(m_Mutex);
    return m_ShownByPath;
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
