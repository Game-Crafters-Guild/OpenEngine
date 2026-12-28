#pragma once

#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetsShownByPath.h"
#include "EditorChangeNotifications.h"
#include "Events/Event.h"
#include "MissingAssets/SceneAssetReader.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/Types.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace ECS { class World; }
class AssetRegistry;
class DeferredActionQueue;
struct EditorContext;

// One asset of the scene that the AssetRegistry does not know, or that has a record there and no file.
// Populated by MissingAssetTracker::Rescan; consumed by the Missing Assets
// panel UI and by the AssetsPanel's ghost-thumb rendering. Of the entities that
// reference the asset, it describes the one with the lowest index.
struct MissingAssetEntry
{
    GUID Guid;
    AssetType Type = AssetType::Unknown;
    std::string AuthoredPath;     // path string from the saved scene, may be empty
    // Last path anyone recorded for this GUID: what the scene text named when
    // the load could not bind the reference, else the last path that the registry
    // knows, else the file that the asset had at an earlier scan. Empty when
    // none exists — the GUID reached this project with no path attached at all.
    std::string LastKnownPath;
    std::string EntityName;       // the owning entity as the Hierarchy shows it (Editor::EntityDisplayName)
    std::string ComponentName;    // e.g. "MeshRenderer", or "Prefab" or "Scene" for what the entity is an instance of
    std::string PropertyName;     // e.g. "material"
    uint32_t EntityCount = 1;     // entities that reference the asset, the owning one included
    bool IsPlaced = false;        // an entity of the scene is an instance of this prefab or scene
    bool HasRecord = false;       // the registry has a record of the asset, and its file is gone or not there yet

    // Where the missing asset was, as the panels show it. Empty when nobody recorded it.
    const std::string& Path() const { return LastKnownPath.empty() ? AuthoredPath : LastKnownPath; }
};

// Editor-side service that scans the active scene for references to missing assets
// (see MissingAssetEntry). Single instance owned by EditorApplication.
//
// Thread model: rescans run on the main thread (they walk the ECS world). Reads
// are gated by a mutex so listeners can query from the UI thread without
// racing a concurrent rescan. Listeners fire on the rescanning thread — keep
// listener bodies short or `PostAction` back to the UI thread inside.
class MissingAssetTracker
{
  public:
    using Listener = std::function<void()>;
    // Registration handle: unsubscribes when destroyed, and does nothing if the
    // tracker died first. Subscribers are UI panels, which the editor destroys
    // after the services they observe.
    using Subscription = EventSubscription;

    MissingAssetTracker() = default;
    MissingAssetTracker(const MissingAssetTracker&) = delete;
    MissingAssetTracker& operator=(const MissingAssetTracker&) = delete;
    ~MissingAssetTracker();

    void Clear();

    // Listens to `context`'s FilesChanged and to Scene::SubscribeKeptDataApplied (one queued rescan per frame on
    // `preUiActions`), and rescans at once on each structure change of `context`'s ChangeNotifications, except a
    // switch on or off and the two ends of Play (OnWorldStructureChanged). A renamed entity queues a rescan too while
    // an asset is missing. Both are borrowed. Pass nullptr to unbind.
    void Bind(EditorContext* context, DeferredActionQueue* preUiActions);

    // Resolve world+registry through the bound EditorContext, then dispatch
    // to the explicit-arg implementation. UI callers (panels, controllers)
    // use these — the explicit-arg forms are private to keep the active-
    // world lookup in one place.
    void RescanActive();
    // RescanActive without the list of GetShownByPath: a change of the scene does not change it, and each entry of it
    // costs disk calls.
    void RescanScene();
    size_t ClearAllReferencesToActive(const GUID& guid);

    // Snapshot accessors: each returns a copy of the result of the last rescan. The entries are in the order of
    // MissingAssetEntry::Path, so a change of the scene's components moves no row.
    std::vector<MissingAssetEntry> GetMissing() const;
    bool IsAssetMissing(const GUID& guid) const;
    size_t GetMissingCount() const;
    // The assets that are shown only because of their path, for each file that this session loaded. Not only for the
    // open scene: a file keeps its reference until somebody saves it again.
    std::vector<AssetShownByPath> GetShownByPath() const;
    uint32_t GetVersion() const;

    // Listeners fire on the rescanning thread. Unsubscribing does not join a
    // callback already running, so a subscriber that can be destroyed
    // mid-callback needs its own liveness flag as well.
    [[nodiscard]] Subscription AddListener(Listener cb);

  private:
    // Explicit-arg implementations. Private because callers should go
    // through the *Active overloads above, which resolve world+registry
    // from the bound EditorContext — keeps the world lookup in one place.
    // Returns true when the set of missing GUIDs changed. Does not notify listeners.
    bool Rescan(ECS::World& world, AssetRegistry& registry);

    // Queues a rescan when an asset of the last scan came back or lost its file or its record, or when a GUID of the
    // batch has no record (a component can name it since that scan). Else it only updates the last known file of a
    // changed asset.
    void OnFilesChanged(std::span<const GUID> changed);
    // Queues a rescan when `world` is the scene: a module that arrived gave it components or field values, which can
    // name an asset. No other panel needs this, so it is no structure change.
    void OnKeptDataApplied(const ECS::World& world);
    // Queues one rescan for the next frame.
    void QueueRescan();
    // The queued rescan: does nothing when another rescan ran since it was queued. After a change of files it notifies
    // listeners only when the missing set changed.
    void RescanIfQueued();
    void OnComponentChanged(const Editor::EditorChangeNotifications::ComponentChangedEvent& change);
    // One Warning for each missing asset that has no record and is not in `goneBefore`, the assets without a record at
    // the scan before. A pull writes the asset table before the files, so the file of a record can still be on its way.
    void ReportLostAssets(const FlatSet<GUID>& goneBefore, AssetRegistry& registry) const;

    // Reads the list of GetShownByPath again and logs what is new in it. Returns true when the list changed. Does not
    // notify listeners. Call it only when a context with an AssetManager is bound.
    bool RefreshShownByPath();
    // One Warning in a session for each user and asset of `shown`.
    void ReportAssetsShownByPath(std::span<const AssetShownByPath> shown);

    // Rescans for a structure change of a world that can add or remove an asset reference of the scene.
    // The start of Play scans nothing. The end of Play scans only when a scan ran during Play.
    void OnWorldStructureChanged(const Editor::EditorChangeNotifications::WorldStructureChangedEvent& change);

    // Scans again. When the asset of `guid` is still missing, clears each reference to it in `world`, also by a former
    // GUID, with ApplyProperty(..., "0"), as one undo step. Returns the number of cleared references. Clears none when
    // the asset is back. Notifies the listeners, and an undo or a redo of the step scans and notifies again.
    size_t ClearAllReferencesTo(ECS::World& world, AssetRegistry& registry, const GUID& guid);

    // Resolve the bound context's world+registry. Returns false (and logs)
    // if the tracker is unbound or the world isn't ready yet.
    bool ResolveActiveTargets(ECS::World*& outWorld, AssetRegistry*& outRegistry) const;

    mutable std::mutex m_Mutex;
    std::vector<MissingAssetEntry> m_Entries;
    FlatMap<GUID, size_t> m_MissingEntries; // the index in m_Entries of each missing GUID
    // Every GUID the scene referenced at the last rescan, missing or not, with the last known file of the asset. A file
    // change updates the path. It is absolute, and empty for an engine built-in and for an asset that no scan saw.
    FastHashMap<GUID, std::filesystem::path> m_ReferencedFiles;
    // The assets that the scene names, as the last rescan found them. Used on the main thread only.
    SceneAssetReader m_SceneAssets;
    std::vector<AssetShownByPath> m_ShownByPath; // written on the main thread only
    FlatSet<std::pair<GUID, GUID>> m_ReportedShownByPath; // the user and the asset of each line that the log has
    uint32_t m_Version = 0;
    // True from the start of Play until the next scan: the result is the one of the scene as Play found
    // it, and the end of Play restores that scene. Read and written on the main thread only.
    bool m_ResultIsFromPlayStart = false;
    // True from QueueRescan until the next rescan. Read and written on the main thread only.
    bool m_RescanQueued = false;
    // True when a change of files queued that rescan: only then can an asset have gone away.
    bool m_FilesChangedSinceRescan = false;

    Event<> m_Changed;
    // The bound AssetManager's FilesChanged; the handle is inert when the manager dies first.
    EventSubscription m_FilesChanged;
    EventSubscription m_KeptDataApplied;
    EventSubscription m_ReferencesFoundByPathChanged;
    // The bound context's change channel and the subscriptions on it. The channel outlives the
    // tracker (the editor destroys the tracker first).
    Editor::EditorChangeNotifications* m_Notifications = nullptr;
    Editor::EditorChangeNotifications::SubscriptionToken m_StructureSubscription{};
    Editor::EditorChangeNotifications::SubscriptionToken m_ComponentSubscription{};

    EditorContext* m_BoundContext = nullptr;
    DeferredActionQueue* m_PreUiActions = nullptr;
};

} // namespace GameEngine
