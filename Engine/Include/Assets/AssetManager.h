#pragma once

#include "Types/Types.h"
#include "AssetCore/Asset.h"
#include "AssetCore/Result.h"
#include "AssetCore/AssetRegistry.h"
#include "AssetCore/AssetEvents.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ExpectedAssetWrite.h" // brings ExpectedWriteLedger with it
#include "Events/Event.h"
#include "FileWatcher/FileWatcher.h"
#include "Assets/FileWatchingService.h"
#include "Assets/ParserRegistry.h"
#include "Assets/ReferencesFoundByPath.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include <future>
#include <functional>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <shared_mutex>

#include <unordered_map>
namespace GameEngine {

// Use fully qualified JobSystem types to avoid conflicts

// Forward declarations
namespace FileSystem
{
class FileReadQueue;
}
class AssetManager;
class AssetBatchCoordinator;
class AssetIOService;
class TextureCookActivity;
class TextureCookWorkers;
struct EmbeddedTextureLoad;

/**
 * @brief Asset loading result for async operations
 */
struct AssetLoadResult {
    SharedPtr<Asset> LoadedAsset;
    bool Success;
    String ErrorMessage;

    AssetLoadResult(SharedPtr<Asset> a = nullptr, bool s = false, const String& error = "")
        : LoadedAsset(a), Success(s), ErrorMessage(error) {}
};

/**
 * @brief Shared future of one asset load, as returned by LoadAssetAsync.
 *
 * The future resolves with the asset, or nullptr when the load failed, was
 * refused or was cancelled. OnComplete and OnError subscribe to the event
 * dispatcher's AssetLoaded / AssetLoadFailed events for this GUID; loads run on
 * the job system dispatch neither event, so completion is observed through
 * get() or wait_for(), or through LoadAsset's callback.
 */
class AssetFuture {
public:
    /**
     * @brief Constructor
     * @param future The underlying std::future for the asset loading operation
     * @param dispatcher Event dispatcher for callback registration
     * @param assetGuid GUID of the asset being loaded
     * @param manager The manager that runs the load; get() uses it only until the future resolves
     * @param load The cancel flag of the load in flight, its identity; null when the future is already resolved
     */
    AssetFuture(std::shared_future<SharedPtr<Asset>> future, AssetEventDispatcher* dispatcher, const GUID& assetGuid,
                AssetManager& manager, std::shared_ptr<std::atomic<bool>> load)
        : m_Future(std::move(future)), m_Dispatcher(dispatcher), m_AssetGuid(assetGuid), m_Manager(&manager),
          m_Load(std::move(load)) {}

    /**
     * @brief Get the loaded asset, and block until it is loaded.
     *
     * A load that waits in a queue runs on the calling thread, before every other load. A load that another
     * thread runs is waited for. Legal on a job system worker, but not for a load that waits for the calling
     * decode.
     * @return SharedPtr to the loaded asset, or nullptr if loading failed
     */
    SharedPtr<Asset> get();

    /**


     * @brief Wait for the loading operation to complete with timeout
     * @param timeout Maximum time to wait
     * @return Status indicating whether the operation completed, timed out, or is deferred
     */
    std::future_status wait_for(const std::chrono::milliseconds& timeout) {
        return m_Future.wait_for(timeout);
    }

    /**
     * @brief Check if the future is valid and associated with a shared state
     * @return True if the future is valid
     */
    bool Valid() const { return m_Future.valid(); }

    /**
     * @brief Call @p callback on an AssetLoaded event for this GUID once the future is ready
     * @param callback Function to call with the loaded asset
     * @return Reference to this AssetFuture for method chaining
     *
     * The destructor unregisters the most recent OnComplete registration only.
     */
    AssetFuture& OnComplete(std::function<void(SharedPtr<Asset>)> callback) {
        if (m_Dispatcher && callback) {
            m_CompleteCallbackHandle = m_Dispatcher->AddCallback([this, callback](const AssetEvent& event) {
                if (event.AssetGuid == m_AssetGuid && event.EventType == AssetEventType::AssetLoaded) {
                    if (m_Future.valid() && m_Future.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                        callback(m_Future.get());
                    }
                }
            });
        }
        return *this;
    }

    /**
     * @brief Call @p callback on an AssetLoadFailed event for this GUID
     * @param callback Function to call with the error message
     * @return Reference to this AssetFuture for method chaining
     *
     * The destructor unregisters the most recent OnError registration only.
     */
    AssetFuture& OnError(std::function<void(const String&)> callback) {
        if (m_Dispatcher && callback) {
            m_ErrorCallbackHandle = m_Dispatcher->AddCallback([this, callback](const AssetEvent& event) {
                if (event.AssetGuid == m_AssetGuid && event.EventType == AssetEventType::AssetLoadFailed) {
                    callback(event.Message);
                }
            });
        }
        return *this;
    }

    /**
     * @brief Destructor - automatically unregisters any callbacks
     */
    ~AssetFuture() {
        if (m_Dispatcher) {
            if (m_CompleteCallbackHandle != 0) {
                m_Dispatcher->RemoveCallback(m_CompleteCallbackHandle);
            }
            if (m_ErrorCallbackHandle != 0) {
                m_Dispatcher->RemoveCallback(m_ErrorCallbackHandle);
            }
        }
    }

    // Move-only type for safe resource management
    AssetFuture(const AssetFuture&) = delete;
    AssetFuture& operator=(const AssetFuture&) = delete;
    AssetFuture(AssetFuture&&) = default;
    AssetFuture& operator=(AssetFuture&&) = default;

private:
    std::shared_future<SharedPtr<Asset>> m_Future;
    AssetEventDispatcher* m_Dispatcher;
    GUID m_AssetGuid;
    AssetManager* m_Manager;
    std::shared_ptr<std::atomic<bool>> m_Load;
    uint32 m_CompleteCallbackHandle = 0;
    uint32 m_ErrorCallbackHandle = 0;
};

/**
 * @brief Tracking handle for one asset load request.
 *
 * Holding the handle is optional: the completion callback passed to LoadAsset
 * is delivered whether or not the caller keeps it, and destroying the handle
 * withdraws nothing. A caller that must not be called back after it dies
 * withdraws the request explicitly with Cancel() while it is still alive.
 * Cancel() does not wait for a callback that has already started on another
 * thread, so such a callback must reach its owner through state that outlives it.
 */
struct AssetLoadHandle {
    GUID AssetGuid;
    /// Ready when the load has ended: poll it. A thread that must wait for the asset calls
    /// LoadAssetAsync(guid).get(), which runs a load that waits in a queue.
    std::optional<std::shared_future<SharedPtr<Asset>>> Future;
    // Withdrawal token shared with the load's registered completion callback.
    // Set only by Cancel(); a set token means the callback is not invoked.
    std::shared_ptr<std::atomic_bool> Cancelled;

    AssetLoadHandle() = default;
    explicit AssetLoadHandle(const GUID& guid)
        : AssetGuid(guid), Cancelled(std::make_shared<std::atomic_bool>(false)) {}

    /// Withdraws the request: a completion callback that has not started is not invoked. One that
    /// has started on another thread is not waited for and can still run after Cancel returns.
    void Cancel() {
        // seq_cst on the store-load pair so the worker thread observing
        // Cancelled is also guaranteed to see prior writes by the cancelling
        // thread (typical: an owner tearing down the state the callback would
        // otherwise reference). The JobSystem queue mutex plus the
        // shared_ptr/weak_ptr control block do provide happens-before in
        // practice, but we don't want to depend on that implicitly.
        if (Cancelled)
            Cancelled->store(true, std::memory_order_seq_cst);
    }

    bool IsComplete() const {
        return Future.has_value() &&
               Future->valid() &&
               Future->wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    }

    SharedPtr<Asset> GetResult() const {
        if (IsComplete()) {
            return Future->get();
        }
        return nullptr;
    }

    // Move-only type
    AssetLoadHandle(const AssetLoadHandle&) = delete;
    AssetLoadHandle& operator=(const AssetLoadHandle&) = delete;
    AssetLoadHandle(AssetLoadHandle&&) noexcept = default;
    AssetLoadHandle& operator=(AssetLoadHandle&&) noexcept = default;
};

using AssetProgressCallback = std::function<void(float progress)>;

/**
 * @brief Asset load completion callback.
 *
 * Receives a Result<SharedPtr<Asset>, AssetError>. Success carries the
 * loaded asset. Failure carries AssetError::Missing when a path overload
 * resolves no GUID, otherwise AssetError::ImportFailed (the load failed, was
 * refused, or was cancelled by an unload). A request withdrawn with
 * AssetLoadHandle::Cancel() is not called back. Use ToString(err) for
 * diagnostics.
 *
 * Example:
 *   manager.LoadAsset(guid, [](Result<SharedPtr<Asset>, AssetError> r) {
 *       if (r.IsOk()) { Use(r.Value()); }
 *       else          { Logger::Warning("load failed: {}", ToString(r.Error())); }
 *   });
 */
using AssetLoadResultCallback = std::function<void(Result<SharedPtr<Asset>, AssetError>)>;

/**
 * @brief How long a load keeps its asset in memory.
 */
enum class AssetResidency : uint8
{
    /// Resident until an explicit unload. GetAsset, LoadAssetAsync and every
    /// LoadAsset without a residency keep an asset this way, and one of them
    /// reaching a transient asset pins it.
    Pinned,
    /// Resident for the requester's work only: ReleaseTransientAsset unloads it
    /// again unless a pinning access reached it since it loaded. For work that
    /// reads an asset once and keeps a derived result, such as a thumbnail bake.
    Transient,
};

/**
 * @brief Where an asset is that GetAssetOrRequestLoad was asked for.
 */
enum class AssetRequestState : uint8
{
    /// The asset is resident; the result holds it.
    Resident,
    /// Its load runs; ask again on a later frame.
    Loading,
    /// The registry does not know the id, or its load failed. Asking again starts no load.
    CannotLoad,
};

/**
 * @brief GetAssetOrRequestLoad's answer: the asset when it is resident, and its state.
 */
struct AssetRequestResult
{
    /// The resident asset; null unless State is Resident.
    SharedPtr<Asset> Instance;
    AssetRequestState State = AssetRequestState::CannotLoad;
};

/// One file of AssetManager::AssetsRenamed: the GUID of its record before the move, and its old and new paths in the
/// letter case of the disk.
struct AssetRename
{
    GUID Guid;
    std::filesystem::path OldPath;
    std::filesystem::path NewPath;
    /// Another program wrote the move into the project's asset database, with the settings that the asset has there. An
    /// asset that only this project has keeps its settings. The file can come to its new path later.
    bool IsFromDatabase = false;
};

struct AssetLoadRequest {
    GUID AssetGuid;
    AssetLoadPriority Priority = AssetLoadPriority::Normal;
    AssetResidency Residency = AssetResidency::Pinned;
    AssetLoadResultCallback OnComplete;
    AssetProgressCallback OnProgress;

    AssetLoadRequest() = default;
    AssetLoadRequest(const GUID& guid, AssetLoadResultCallback callback, AssetLoadPriority prio = AssetLoadPriority::Normal)
        : AssetGuid(guid), Priority(prio), OnComplete(std::move(callback)) {}
};

/**
 * @brief What must be present at a candidate path for it to count as a hit.
 *
 * Selects the filesystem probe ResolveAssetPathPreferringSource applies to the
 * alias-pinned candidate before preferring it over implicit priority.
 */
enum class AssetPathKind {
    /// Any entry counts. For assets that are files.
    AnyEntry,
    /// Only a directory counts. For assets that ARE a directory tree (an
    /// adapter-shader root); a same-named file must fall through, not be
    /// handed to a consumer that will walk into it.
    Directory,
};

/**
 * @brief Manages all assets in the engine
 */
class AssetManager {
public:
    // ========================================
    // THREAD-LOCAL LOADING CONTEXT
    // ========================================
    //
    // Some asset types (e.g. UIStyleAsset) need access to the AssetRegistry/AssetRoot
    // of the AssetManager that is currently performing the load/reload. Using the
    // Engine singleton here is incorrect in tests/tools that construct their own
    // AssetManager instance.
    //
    // AssetManager establishes this context while executing asset load work.
    // ctor/dtor and GetThreadCurrent are defined out-of-line in AssetManager.cpp
    // on purpose: t_threadCurrent is a thread_local static, and a SHARED Engine.dll
    // does not export TLS symbols (WINDOWS_EXPORT_ALL_SYMBOLS skips them). Keeping
    // every t_threadCurrent access inside the .cpp means external TUs (e.g.
    // UIStyleAsset, test targets) link against the exported accessor functions
    // instead of an unresolved TLS data symbol.
    class ScopedThreadAssetManager
    {
      public:
        explicit ScopedThreadAssetManager(AssetManager* current);
        ~ScopedThreadAssetManager();

        ScopedThreadAssetManager(const ScopedThreadAssetManager&) = delete;
        ScopedThreadAssetManager& operator=(const ScopedThreadAssetManager&) = delete;

      private:
        AssetManager* m_Prev = nullptr;
    };

    // Returns the AssetManager currently performing asset load/reload work on this thread.
    // May be null if called outside an AssetManager loading context.
    static AssetManager* GetThreadCurrent();

    AssetManager();
    ~AssetManager();

    // ------------------------------------------------------------------
    // Lifecycle
    // ------------------------------------------------------------------

    /**
     * @brief Infrastructure-only init: parser registry, type registry, batch coordinator.
     * Does NOT register any sources, load any DB, or subscribe any watchers.
     * Loads run on the job system of `fileReadQueue`. That job system must outlive the manager. A null
     * `fileReadQueue` runs loads on the calling thread.
     */
    bool Initialize(FileSystem::FileReadQueue* fileReadQueue = nullptr);

    /**
     * @brief Convenience: initialize infrastructure + register a "project" source.
     */
    bool Initialize(const std::filesystem::path& assetRoot,
                    FileSystem::FileReadQueue* fileReadQueue = nullptr,
                    const std::filesystem::path& authoritativeDbFile = {},
                    const std::filesystem::path& cacheRoot = {});

    /**
     * @brief Shutdown asset manager. It returns only after the callbacks of every load ran, so do not call it
     * from a load callback, or from the only pool worker that can run a queued load callback.
     */
    void Shutdown();

    /**
     * @brief Update asset manager (check for changes, process completed tasks)
     */
    void Update();

    // ------------------------------------------------------------------
    // Source management
    // ------------------------------------------------------------------

    /**
     * @brief Get the configured asset root directory (convenience for project source root).
     *
     * Returns by value because the underlying registry holds the SourceEntry
     * via SharedPtr; returning a reference would race Shutdown / source
     * rebind.
     */
    std::filesystem::path GetAssetRoot() const;

    /**
     * @brief Register an asset source. "project" is a valid alias.
     */
    bool RegisterSource(const AssetSourceDesc& source);

    /**
     * @brief Block until a source's startup directory scan finishes (see AssetRegistry::WaitForStartupScan).
     */
    void WaitForStartupScan(std::string_view sourceAlias = std::string_view(kAssetSourceAliasProject));

    /**
     * @brief Begin removing a previously registered asset source. Returns false
     * when the alias names no source, in which case nothing changed and
     * `onUnregistered` never runs.
     *
     * Otherwise the source's assets are ejected and `onUnregistered(ok)` runs
     * when that finishes — **possibly before this call returns**, otherwise from
     * a later AssetManager::Update. The source stays mounted until then, but
     * loads of its assets are refused for the duration, so a waiter that reacts
     * to a cancellation by asking again is answered rather than served from a
     * root that is being abandoned.
     *
     * Main thread only, like Update, which is where the completion runs. A
     * completion never runs once Shutdown has begun.
     */
    bool BeginUnregisterSource(std::string_view sourceAlias, Function<void(bool)> onUnregistered = {});

    /**
     * @brief Rebind a source to a new root (and optionally a new DB location).
     * Ejects loaded assets for the old root, swaps root/DB/watcher, scans the
     * new root. All other sources and their loaded assets are preserved.
     */
    struct SourceRebindDesc
    {
        std::filesystem::path NewRoot;
        std::filesystem::path AuthoritativeDbFile;  // empty = derive from NewRoot
        std::filesystem::path CacheRoot;            // empty = derive from NewRoot
    };

    /**
     * @brief Begin rebinding a source. Returns false when the request is
     * rejected outright — unknown alias, or a new root that is not a directory
     * — in which case nothing changed and `onRebound` never runs.
     *
     * Otherwise the source's in-flight loads are cancelled and `onRebound(ok)`
     * runs once the last of them reports done. **It may run before this call
     * returns** (the usual case: nothing of that source was in flight), or from
     * a later AssetManager::Update. Callers must express what happens next
     * inside `onRebound`, never in statements after this call. Loads of the
     * source's assets are refused until the rebind lands.
     *
     * Main thread only, like Update, which is where the completion runs. A
     * completion never runs once Shutdown has begun.
     */
    bool BeginRebindSource(std::string_view sourceAlias, const SourceRebindDesc& desc,
                           Function<void(bool)> onRebound = {});

    /**
     * @brief Snapshot registered asset sources (in priority order).
     */
    std::vector<AssetSourceDesc> GetRegisteredSources() const;

    /**
     * @brief Monotonic counter bumped whenever the SOURCE SET changes
     * (register / unregister / rebind) — never on mere file events. Lets
     * consumers holding a snapshot derived from the mounts (e.g. the material
     * build context's package shader roots) re-derive only when the mount
     * table actually moved.
     */
    uint64_t GetSourceSetVersion() const { return m_SourceSetVersion.load(std::memory_order_acquire); }

    /**
     * @brief The root directory of a source alias, or an empty path when no source has the alias.
     *
     * The reference is valid until the source set changes (GetSourceSetVersion moves) or Shutdown runs. Copy the path to keep it.
     * The owner thread changes the source set, so use the reference there; on another thread, use
     * AssetRegistry::GetSourceRoot, which returns a copy.
     */
    const std::filesystem::path& GetSourceRoot(std::string_view sourceAlias) const;

    /// @brief True while a source with this alias is mounted. Any thread may ask, and the answer asks for no memory.
    bool IsSourceMounted(std::string_view sourceAlias) const;

    /**
     * @brief Infer source alias for an absolute asset path.
     *
     * Returns the first matching registered source alias when the path is under a registered source root,
     * otherwise returns "project" when under the project asset root, or empty when no source matches.
     */
    std::string GetSourceAliasForPath(const std::filesystem::path& assetPath) const;

    /**
     * @brief Resolve an asset path using implicit source priority (project first, then registered sources).
     *
     * Every overload returns empty for a relative path with a ':' after its first part or two ':' in it, such as
     * `Assets/C:x` or `editor:C:x`: on Windows that ':' starts a drive or a file stream. A bare `Assets` names
     * the asset root.
     */
    std::filesystem::path ResolveAssetPath(const std::filesystem::path& assetPath) const;

    /**
     * @brief Resolve an asset path from a specific source alias (no implicit fallback).
     *
     * For AUTHORED aliases — an `editor:Icons/foo.png` URL, an asset reference
     * carrying a source prefix — where an unregistered alias is a mistake worth
     * reporting: this overload logs it (once per alias) and returns empty. Code
     * that pins a hard-coded alias as a *preference* wants
     * ResolveAssetPathPreferringSource instead, where an absent source is a
     * legitimate deployment shape rather than an error.
     */
    std::filesystem::path ResolveAssetPath(const std::filesystem::path& assetPath,
                                           std::string_view sourceAlias) const;

    /**
     * @brief Resolve preferring one source, falling back to implicit priority.
     *
     * The engine's standard "prefer this mount when it actually supplies the
     * asset" resolution: take the candidate pinned to @p sourceAlias when that
     * source is registered AND something of @p candidateKind is there, else
     * resolve through implicit priority ('project' is preferred without being
     * registered — the implicit chain special-cases it). An unregistered
     * @p sourceAlias is NOT an error here and is never logged — the whole point
     * is that the preferred mount is optional (a shipped game has no 'editor'
     * source; a referrer may sit outside every registered source). A PREFIXED
     * @p path ("alias:...") still routes through the explicit overload, which
     * warns once and can return empty for an unknown authored prefix.
     *
     * The result is only as strong as the implicit overload's: it is empty for
     * an empty, refused or unknown-prefixed input and otherwise NEVER empty, because
     * implicit resolution yields the project candidate whether or not it
     * exists. Callers must
     * therefore treat EXISTENCE, not emptiness, as "resolved", and must
     * re-resolve when GetSourceSetVersion() moves — a call made before the
     * preferred source registers returns a fallback that no later call revisits
     * on its own.
     */
    std::filesystem::path ResolveAssetPathPreferringSource(const std::filesystem::path& assetPath,
                                                           std::string_view sourceAlias,
                                                           AssetPathKind candidateKind) const;

    /**
     * @brief Resolve an asset path using the referrer's source first, then implicit priority.
     *
     * Useful for nested references like CSS @import where source-local lookup should win.
     */
    std::filesystem::path ResolveAssetPathFromReference(const std::filesystem::path& assetPath,
                                                        const std::filesystem::path& referrerAssetPath) const;

    /**
     * @brief Resolve and register a GUID for an asset path using implicit source priority.
     */
    GUID ResolveAssetGuid(const std::filesystem::path& assetPath);

    /**
     * @brief Resolve and register a GUID for an asset path from a specific source alias.
     */
    GUID ResolveAssetGuid(const std::filesystem::path& assetPath, std::string_view sourceAlias);

    /**
     * @brief Resolve and register a GUID using referrer source context first.
     *
     * Useful for dependency paths (for example CSS @import) where the dependency
     * should stay in the same source namespace as the importer when possible.
     */
    GUID ResolveAssetGuidFromReference(const std::filesystem::path& assetPath,
                                       const std::filesystem::path& referrerAssetPath);

    /**
     * @brief Report that a GUID or asset path a packaged game asked for is not in it.
     *
     * A packaged game mounts its content from shipped manifests, and an export ships
     * only what its scenes reference plus each package's Shaders/ folder and listed
     * runtimeAssets, so an asset a script or a package's code loads with no reference
     * is missing there. Logs one warning per id that states the fix; does nothing
     * outside a packaged game, where a miss has other causes. LoadAssetAsync, LoadAsset
     * and the path overloads of LoadAsset report their misses themselves; code that
     * resolves an asset path to a GUID itself calls this when the path resolves nowhere.
     *
     * @param assetId The GUID string or asset path that resolved to nothing
     */
    void ReportAssetNotInBuild(std::string_view assetId);

    // ========================================
    // ASSET LOADING API
    // ========================================

    /**
     * @brief Load a single asset and return its shared future.
     *
     * The future is ready on return when the asset is resident, its loads are
     * suppressed or its GUID has no metadata; a request for a GUID already in
     * flight joins that load, and raises its priority when this one is higher.
     * Without a job system the load runs on the calling thread before this
     * returns.
     *
     * @param guid Asset GUID to load
     * @param priority Orders the load in the AssetIOService queue and picks the lane of its jobs
     * @return AssetFuture sharing the load's result
     */
    AssetFuture LoadAssetAsync(const GUID& guid,
                              AssetLoadPriority priority = AssetLoadPriority::Normal);

    /**
     * @brief Get a resident asset, or start its load and say that it loads.
     *
     * For an asset that is not resident, this starts its load (or joins the load
     * already in flight) and answers Loading; the caller asks again on a later frame.
     * Any thread may call it: it never waits on a load that runs on the job system.
     * Without a job system the load runs on the calling thread before this returns,
     * as LoadAssetAsync's does, and this call still answers Loading.
     * A GUID the registry does not know, or whose load failed, answers CannotLoad
     * and starts no new load; a repeated ask for it makes no heap request.
     * A returned asset stays pinned, as with GetAsset.
     *
     * @param guid Asset GUID to get
     * @param priority Orders the read when this call starts the load
     * @return The resident asset with Resident, or no asset with Loading or CannotLoad
     */
    AssetRequestResult GetAssetOrRequestLoad(const GUID& guid,
                                             AssetLoadPriority priority = AssetLoadPriority::Normal);

    /**
     * @brief Move an asset's file binding: the registry keeps its GUID under the new
     * path and a resident instance follows, so a later reload reads the new file.
     * For a folder or a link to a folder, every registered asset under it moves the same way.
     * The caller has already moved the file or folder. On the owner thread a resident
     * instance updates inline; on other threads (such as the file watcher) the registry
     * updates immediately and the resident path/name sync drains on the owner thread in
     * Update(). False when the old path was not a registered asset (for a folder: when
     * no asset under it was), or the rename crossed a source root.
     */
    bool RenameAssetPath(const std::filesystem::path& oldPath, const std::filesystem::path& newPath);

    /**
     * @brief Unregister the asset at @p path, or every asset under a folder, and dispatch AssetDestroyed for
     * each one. A relative path is read against the project root; with no project open it is refused with an
     * error. Call before the files go; if they stay, announce them again with ExpectWritesUnder. An asset used
     * through a link to a folder stays registered, so its GUID is the same when the link comes back. Owner thread only.
     */
    void UnregisterAssetPath(const std::filesystem::path& path);

    /**
     * @brief Register a file that the caller just made, and return its GUID. A file has the GUID of its path, so
     * an asset that is still loaded from a deleted file at the same path reads the new file here, or goes when it
     * cannot: GetAsset does not give the deleted content, which an edit would write into the new file. A writer that
     * announces its file with ExpectWrite can leave this call out: the next Update reloads the asset. Until then, and
     * while the hot reload is off, GetAsset gives the deleted content. Owner thread only.
     */
    GUID RegisterCreatedFile(const std::filesystem::path& file);

    /**
     * @brief Reload a loaded asset while establishing this AssetManager as the thread-local context.
     *
     * Owner thread only. Publishes no event: the caller owns what the reload
     * means (a material caller picks its own compile mode, a UI layout reload
     * announces itself to the other UI managers), so it dispatches whatever
     * event its consumers need. Observers must not reload in response.
     *
     * Failed when the GUID names no resident asset, otherwise the asset's own
     * Reload() outcome — Deferred means the file read back empty and the live
     * payload was kept, so the caller may ask again once the save completes.
     */
    ReloadOutcome ReloadAssetNow(const GUID& guid);

    /**
     * @brief Queue an async reload of a loaded asset (decode on a worker, adopt
     * on the main thread — the same pipeline file-watch reloads use). For
     * settings-driven payload rebuilds (e.g. texture cook meta changes) where a
     * synchronous ReloadAssetNow would hitch the caller. While the asset's first
     * load is in flight the request is kept and the reload starts once that load
     * lands (Update), because the load may already have read the settings the
     * request is about. No-op when the asset is neither resident nor loading.
     * Returns true when a reload was queued or kept for the load. `priority` is the
     * read's place in the decode reader's queue: High for a person's edit, Low for
     * work nobody is waiting to see (a texture's usage re-key).
     */
    bool RequestAsyncReload(const GUID& guid, AssetLoadPriority priority = AssetLoadPriority::High);

    /**
     * @brief True while an async reload of @p guid is reading and decoding — from
     * the moment it is queued until its payload is adopted. The AssetReloaded
     * event is dispatched after the entry is cleared, so a handler of that event
     * reads false. A request RequestAsyncReload kept for an in-flight first load
     * reads false until that load lands and the reload starts. For a panel that
     * has to say the payload it shows is being rebuilt.
     */
    bool IsReloadInFlight(const GUID& guid) const;

    /**
     * @brief Load an image that a model file embeds through the texture import cook, as an image file
     * loads: in the Background lane, within the decode gate's texture share. The load registers no
     * asset. Its OnLoaded runs once, from any thread.
     */
    void LoadEmbeddedTexture(EmbeddedTextureLoad load);

    /**
     * @brief Cancel the embedded load that @p cancelRequested identifies. A load that waits for the gate, or
     * whose decode waits for a worker, ends inside this call, so the caller must hold no lock that OnLoaded
     * takes. A running one stops at its next check. No effect on a load that ended or never started.
     */
    void CancelEmbeddedTextureLoad(const std::shared_ptr<std::atomic<bool>>& cancelRequested);

    /**
     * @brief Announce a write of @p file that is about to happen.
     *
     * Every writer of a file this manager tracks announces it, writes it, then reports
     * it through the returned handle. Reporting is what drives the change: registry
     * metadata sync, asset-changed dispatch, dependent fan-out and the pending-reload
     * mark, on the reporting thread, on every host. A file watcher, where one runs,
     * reports the same write a moment later; that report matches the announcement and
     * is dropped, so one save drives the pipeline once whether or not the host watches
     * files at all.
     *
     * The announcement must precede the write: on a watched host the watcher can report
     * a new file appearing before its writer does.
     *
     * **Threading**: announce, write and report on the writer's own thread; the only
     * work the report does inline is the registry sync and the event dispatch, exactly
     * as a watcher-thread change does. The reload it marks is drained on the main
     * thread by Update() as before, so reporting a save does not import inside the save.
     */
    [[nodiscard]] ExpectedAssetWrite ExpectWrite(const std::filesystem::path& file);

    /**
     * @brief Announce a write of every file under @p root.
     *
     * For writes whose files cannot be named in advance because producing them is what
     * discovers them — copying a directory into the project. Otherwise identical to
     * ExpectWrite: report each file the write produced through the returned handle.
     */
    [[nodiscard]] ExpectedAssetWrite ExpectWritesUnder(const std::filesystem::path& root);

    /**
     * @brief Load a single asset with a Result<>-based completion callback.
     *
     * Fire-and-forget asset loading. The callback receives a typed
     * Result<SharedPtr<Asset>, AssetError> — success carries the asset,
     * failure carries an AssetError enum.
     *
     * @param guid Asset GUID to load
     * @param callback Function called when loading completes (success or failure)
     * @param priority Orders the read in the AssetIOService queue
     * @return AssetLoadHandle for tracking and optional cancellation
     *
     * **Delivery**: The callback is invoked once, whether the asset is already
     * resident, is loaded by this request, or joins a load another caller
     * started. Keeping the returned handle is optional and does not affect
     * delivery.
     * **Threading**: The callback runs on the thread that completes the load —
     * a JobSystem worker, or the calling thread when the result is already
     * available on entry. UI code should post to the UI thread before touching
     * UI state.
     * **Cancellation**: Explicit. Call Cancel() on the handle to withdraw the
     * request before it completes; destroying the handle does not.
     *
     * **Example Usage**:
     * ```cpp
     * auto handle = assetManager.LoadAsset(modelGuid,
     *     [](Result<SharedPtr<Asset>, AssetError> r) {
     *         if (r.IsOk()) Logger::Log::Info("Model loaded: {}", r.Value()->GetName());
     *         else          Logger::Log::Error("Loading failed: {}", ToString(r.Error()));
     *     }, AssetLoadPriority::High);
     * ```
     */
    AssetLoadHandle LoadAsset(const GUID& guid,
                                    AssetLoadResultCallback callback,
                                    AssetLoadPriority priority = AssetLoadPriority::Normal);

    /**
     * @brief Load an asset by path using implicit source priority.
     */
    AssetLoadHandle LoadAsset(const std::filesystem::path& assetPath,
                                    AssetLoadResultCallback callback,
                                    AssetLoadPriority priority = AssetLoadPriority::Normal);

    /**
     * @brief Load an asset by path from a specific source alias.
     */
    AssetLoadHandle LoadAsset(const std::filesystem::path& assetPath,
                                    std::string_view sourceAlias,
                                    AssetLoadResultCallback callback,
                                    AssetLoadPriority priority = AssetLoadPriority::Normal);

    /**
     * @brief Load a single asset from a request structure (GUID, priority,
     * completion callback). The request's OnProgress is not invoked.
     */
    AssetLoadHandle LoadAsset(const AssetLoadRequest& request);

    /**
     * @brief Unload an asset on the caller's thread, withdrawing its in-flight load first.
     * The asset is out of the loaded list on return. Raises AssetUnloaded for the asset and each part it published.
     */
    void UnloadAsset(const GUID& guid);

    /**
     * @brief Explicitly release an asset that only transient requests have reached.
     *
     * Called by the thumbnail owner after its work completes. This is not an
     * LRU, age-based eviction, or memory-pressure sweep.
     *
     * The asset leaves memory when AssetResidency::Transient requests loaded it
     * and no pinning access (GetAsset, LoadAssetAsync, a pinned LoadAsset)
     * reached it since. The manager cannot see who else still works with it:
     * its own finished load tasks keep references for a while, so a reference
     * count says nothing. The caller drops its own references first, and
     * transient requesters of one asset agree among themselves on the last one
     * to release it. The unload raises AssetUnloaded, so the caches that mirror
     * the asset (GPU meshes, textures) drop their copies.
     *
     * @return true when the asset was unloaded.
     */
    bool ReleaseTransientAsset(const GUID& guid);

    /**
     * @brief Get loaded asset by GUID (returns nullptr if not loaded)
     * @param guid Asset GUID
     * @return Loaded asset or nullptr. The asset stays pinned (AssetResidency).
     */
    SharedPtr<Asset> GetAsset(const GUID& guid) const;

    /**
     * @brief Check if asset is currently loaded
     * @param guid Asset GUID
     * @return True if asset is loaded in memory
     */
    bool IsAssetLoaded(const GUID& guid) const;

    /**
     * @brief Get asset registry
     */
    AssetRegistry& GetRegistry() { return m_Registry; }
    const AssetRegistry& GetRegistry() const { return m_Registry; }

    /**
     * @brief Get parser registry
     */
    ParserRegistry& GetParserRegistry() { return m_ParserRegistry; }
    const ParserRegistry& GetParserRegistry() const { return m_ParserRegistry; }

    /**
     * @brief Get asset type registry (from AssetCore)
     */
    AssetTypeRegistry& GetAssetTypeRegistry() { return m_Registry.GetTypeRegistry(); }
    const AssetTypeRegistry& GetAssetTypeRegistry() const { return m_Registry.GetTypeRegistry(); }

    /// The references that a load found by their path, because no asset has their GUID.
    ReferencesFoundByPath& GetReferencesFoundByPath() { return m_ReferencesFoundByPath; }

    /**
     * @brief Enable/disable hot reloading: the reload of a loaded asset whose file changed. A reload that
     * RequestAsyncReload starts lands without it.
     */
    void SetHotReloadEnabled(bool enabled);

    /**
     * @brief Check if hot reload is enabled
     */
    bool IsHotReloadEnabled() const { return m_HotReloadEnabled; }

    /// Fires on the main thread from Update with the GUIDs of the changed files, each GUID once.
    /// It also gives the GUIDs that no loaded asset holds, so a subsystem that builds state from
    /// files the AssetManager does not load (the prefab library) can rebuild that state.
    Event<std::span<const GUID>> FilesChanged;

    /// Fires on the main thread from Update after GetReferencesFoundByPath changed, at the first Update without a
    /// further change.
    Event<> ReferencesFoundByPathChanged;

    /// Fires once for each RenameAssetPath call that moved a file, with every file it moved (all the files of a
    /// folder in one call). It fires on the thread that renames, before RenameAssetPath returns: an Editor road on
    /// the main thread, the file watcher's on its own thread. RenameAssetPath holds no lock of its own when it
    /// fires, so a subscriber may read and write the registry.
    /// It also fires once for each change of the project's asset database by another program that moves files, such as
    /// an update by version control: from Update, or on the file watcher's thread before its next event. An asset whose
    /// file went away earlier in the session is in it too, however long that is ago. The moves of such a call happen at
    /// the same time. A file that took the path of another one comes after that one. When files change places, no such
    /// order exists, and one of them comes first.
    Event<std::span<const AssetRename>> AssetsRenamed;

    /**
     * @brief Memory usage statistics of the resident assets
     */
    struct MemoryStats {
        uint64 TotalMemoryUsed;
        uint64 LoadedAssetCount;
        HashMap<AssetType, uint64> MemoryByType;
        HashMap<AssetType, uint64> CountByType;
        std::chrono::steady_clock::time_point LastUpdated;
    };

    /**
     * @brief Compute memory statistics across all resident assets (Asset::GetMemoryUsage).
     * Owner thread only: a reload in place writes a resident asset on that thread, and no lock guards it.
     */
    MemoryStats RecalculateMemoryStats() const;

    /**
     * @brief Get the asset event dispatcher for advanced usage
     */
    AssetEventDispatcher& GetEventDispatcher() { return m_EventDispatcher; }

    /**
     * @brief Get the job system for task submission
     */
    JobSystem::WorkStealingThreadPool& GetJobSystem() { return *m_JobSystem; }
    /// False for a manager initialized without a job system; GetJobSystem is
    /// not callable then and loads run synchronously.
    bool HasJobSystem() const { return m_JobSystem != nullptr; }

    /**
     * @brief The workers texture cooks spread their encode across (CookTexture's
     * `workers`), within the asset decode gate's texture share; null when the job
     * system runs inline.
     */
    TextureCookWorkers* GetTextureCookWorkers() { return m_TextureCookWorkers.get(); }

    /**
     * @brief The textures whose import cook runs now, in this manager's loads.
     */
    TextureCookActivity& GetTextureCookActivity() { return *m_TextureCookActivity; }

    /**
     * @brief Number of loads currently tracked as in flight (dedupe map size).
     * Diagnostic surface; also used by tests to assert load conservation.
     */
    size_t GetInFlightLoadCount() const;

public:
    /**
     * @brief Create asset instance based on type (made public for async tasks)
     */
    SharedPtr<Asset> CreateAsset(const AssetMetadata& metadata);

    /**
     * @brief Query whether load attempts are currently suppressed for a GUID.
     *
     * This is a read-only view into the AssetManager's suppression cache (used to avoid
     * hammering unsupported or repeatedly failing assets). External systems that poll
     * assets (e.g. render-pipeline selection) can use this to avoid retrying every frame
     * and to surface the suppression reason.
     */
    bool IsLoadSuppressed(const GUID& guid, String* outReason = nullptr) const;

    /**
     * @brief Suppress repeated load attempts for a GUID until the source file changes.
     *
     * This is used by background decode jobs to prevent "error loops"
     * where the host keeps requesting the same asset every frame and it keeps failing.
     * The suppression is automatically cleared when the underlying asset file changes.
     * It records nothing while a change notice marks the asset's load in flight.
     */
    void SuppressLoadRetries(const GUID& guid, const AssetMetadata& metadata, const String& reason);

    /**
     * @brief Clear load suppression for a GUID (e.g. after registry path sync or explicit user retry).
     */
    void ClearLoadSuppressed(const GUID& guid);

    /**
     * @brief Asset registration helpers (thread-safe, made public for async tasks)
     */
    void RegisterLoadedAsset(const GUID& guid, SharedPtr<Asset> asset);
    void UnregisterLoadedAsset(const GUID& guid);
    /**
     * @brief Remove the asset registered under a GUID and do not unload it: a holder of its
     * shared pointer keeps a whole asset. Raises AssetUnloaded. No-op when nothing is registered under the GUID.
     */
    void RetireLoadedAsset(const GUID& guid);

private:
    static thread_local AssetManager* t_threadCurrent;

    friend class ExpectedAssetWrite;
    friend struct WatchedFileChangeTestAccess;

    /**
     * @brief Handle a file change the watcher reported.
     *
     * The one place the two sources of change meet: a change that repeats a write this
     * process announced has already been delivered by the writer's own report and stops
     * here. Everything else is an edit nobody in this process made and is applied.
     */
    void OnWatchedFileChanged(const FileChangeEvent& event, std::string_view sourceAliasHint = {});

    /**
     * @brief Apply a file change: registry sync, asset event, dependent fan-out, reload mark.
     *
     * Runs on the reporting thread. Marked reloads (m_PendingReloads) and off-owner-thread
     * resident path/name syncs (m_PendingPathSyncs) drain on the owner thread in Update().
     */
    void ApplyFileChange(const FileChangeEvent& event, std::string_view sourceAliasHint = {});

    /// Applies @p edit of @p ignoreFile when it is the project root's .assetignore, then announces
    /// each asset that left as a watched delete and each asset that came as a watched create.
    void ApplyIgnoreFileChange(const std::filesystem::path& ignoreFile, AssetRegistry::IgnoreFileEdit edit);

    /// Announces what another program's write of the project's AssetDatabase.assetdb changed in the registry, as a
    /// watched change of each file, and gives each loaded asset that moved its new path.
    void AnnounceDatabaseFileChange(const AssetRegistry::DatabaseFileChange& change);

    /// The part of ApplyFileChange after the registry took the change: the path of the loaded asset, the asset event
    /// and the reload mark. @p guid is null when the change named no registered asset.
    void AnnounceFileChange(const GUID& guid, const FileChangeEvent& event);

    /// Drive the pipeline for a file a writer just produced, and remember the bytes it
    /// left so the watcher's report of the same write is recognizable. See ExpectWrite.
    void ReportExpectedWrite(const std::filesystem::path& written);

    /// Stop expecting an announced write. See ExpectedAssetWrite's destructor.
    void RetireExpectedWrite(ExpectedWriteLedger::Registration id);

    /**
     * @brief Check whether an asset can be created/loaded with the currently registered factories/parsers.
     * Used to avoid repeatedly retrying unsupported extensions (e.g., no parser and no registered type factory).
     */
    bool IsAssetSupportedForLoad(const AssetMetadata& metadata, String* outReason = nullptr) const;

    /**
     * @brief Suppress repeated load attempts for assets that failed or are unsupported.
     */
    void MarkLoadSuppressed(const GUID& guid, const AssetMetadata& metadata, const String& reason);
    void MarkLoadSuppressed(const GUID& guid, const String& reason);

    // An asset id that a packaged game did not find: a GUID, or a path as the caller spelled it.
    using NotInBuildId = std::variant<GUID, std::string>;
    // Warns once per id in a packaged game. A repeated GUID is a lookup only: no string is made.
    void WarnNotInBuildOnce(const NotInBuildId& id);

    /**
     * @brief Suppress repeated load attempts for a load that produced no asset and
     * reported no reason. A reason already recorded for the GUID stays.
     */
    void MarkLoadFailed(const GUID& guid);

    /// True when the calling thread owns this AssetManager instance.
    bool IsOwnerThread() const;

    /// Gives the loaded instance of an asset that the registry moved its new path and name: at once on the owner
    /// thread when no load of it is in flight, else in Update().
    void SyncMovedAssetPath(const GUID& guid);

    /// RenameAssetPath without AssetsRenamed: adds each file it moves to `renamed`.
    bool MoveAssetPath(const std::filesystem::path& oldPath,
                       const std::filesystem::path& newPath,
                       std::vector<AssetRename>& renamed);

    /// Sync one loaded asset's path and name to the registry on the owner thread.
    void SyncResidentAssetPath(const GUID& currentGuid);

    /// Sync pending GUIDs on the owner thread, re-queueing any still in m_InFlight
    /// and optionally reporting those deferred resolved GUIDs to outDeferred.
    void ApplyPendingPathSyncs(std::span<const GUID> pending, std::vector<GUID>* outDeferred = nullptr);

    /// Apply resident Asset::SetPath/SetName updates queued by off-owner-thread renames.
    void DrainPendingPathSyncs();

    /**
     * @brief Adopt the reloads that finished, reload the changed assets while hot reload is on, then
     * dispatch the events of both (called from Update).
     */
    void CheckForReloads();

    /**
     * @brief Reload the loaded assets whose change a watcher or a writer reported. Reads no file time.
     * Appends the events of the inline reloads to pendingEvents.
     */
    void ReloadChangedAssets(std::vector<AssetEvent>& pendingEvents);

    /**
     * @brief Dispatch an asset event with its RedirectSources filled, so an invalidator reaches a
     * cache that holds the asset under another GUID that names it: a GUID redirected to it, or
     * the GUID it redirects to after a rename. Safe from any thread.
     */
    void DispatchWithRedirectSources(AssetEvent event);

    /**
     * @brief Start the reloads RequestAsyncReload kept for first loads that
     * have since landed; drop those whose load failed or was cancelled.
     * Main thread only (called from Update).
     */
    void StartReloadsRequestedDuringLoad();

    /**
     * @brief Kick the async reload pipeline for one changed loaded asset:
     * read on the AssetIOService, decode into a staged instance on a
     * Background pool job, then adopt in place on the main thread via
     * DrainCompletedReloads. A newer change for the same GUID supersedes the
     * in-flight generation (drop/restart) instead of queueing a duplicate.
     * File-watch marks whose mtime hasn't advanced past the in-flight
     * generation are dropped (a watcher can report one write twice).
     * RequestAsyncReload passes restartSameMtime: inspector kv edits do
     * not bump mtime and must still restart. Main thread only.
     */
    void StartAsyncReload(const GUID& guid, const SharedPtr<Asset>& asset, bool watchReason,
                          bool restartSameMtime = false,
                          AssetLoadPriority priority = AssetLoadPriority::High);

    /**
     * @brief Adopt staged async-reload payloads into their live assets (main
     * thread, called from CheckForReloads). Stale generations and completions
     * for since-unloaded assets are dropped. Appends the resulting
     * AssetReloaded/AssetReloadUnchanged/AssetLoadFailed events to pendingEvents;
     * the caller dispatches them after all reload work, matching the inline path.
     */
    void DrainCompletedReloads(std::vector<AssetEvent>& pendingEvents);

    /**
     * @brief Balance one StartAsyncReload or LoadEmbeddedTexture pipeline
     * (exactly-once per pipeline, from its decode job or its failure callback).
     * Shutdown waits for the count to reach zero so no such work can touch a
     * dead manager.
     */
    void FinishReloadJob();

    /**
     * @brief Fallback synchronous load for managers without a job system.
     */
    std::future<SharedPtr<Asset>> LoadAssetSynchronous(const AssetMetadata& metadata);

    // Store a loaded asset under the current identity of `guid`. When a remap ran during the store,
    // the store reads the alias of its key again and moves its entry there if the alias differs.
    void StoreLoadedAsset(const GUID& guid, const SharedPtr<Asset>& asset, bool transient);

    // A per-request completion callback awaiting an in-flight load, paired with
    // the originating handle's cancel flag. These are fired as a CONTINUATION
    // from the load-completion path (FirePendingLoadCallbacks, driven by
    // EraseInFlightLoadGeneration) rather than by a pool task that blocks on the
    // decode future: a worker parked on a future whose producer (the decode job)
    // runs on the SAME pool starves the pool -- the CreateLoadHandle
    // futureWaitTask deadlock.
    struct PendingLoadCallback
    {
        AssetLoadResultCallback Callback;
        std::shared_ptr<std::atomic_bool> Cancelled;
    };

    // Invoke drained continuation callbacks with the completed asset (or an
    // ImportFailed error when null), skipping any whose handle was cancelled.
    // Static (touches no manager state) so the "resolved future =>
    // manager done with its state" shutdown invariant holds even though callers
    // fire AFTER resolving the promise; always called outside m_InFlightMutex.
    // Fire-after is deliberate: a callback that (transitively) blocks on its own
    // asset's future must not wedge the completion thread before resolution.
    static void FirePendingLoadCallbacks(std::vector<PendingLoadCallback>& pending, const SharedPtr<Asset>& asset);

    // FirePendingLoadCallbacks on the thread that ran the load, or in a job of `pool` when that thread ran it for
    // itself (RunLoadForBlockedCaller). `finishing` is released after the last callback.
    static void DeliverPendingLoadCallbacks(JobSystem::WorkStealingThreadPool& pool,
                                            std::vector<PendingLoadCallback> pending, const SharedPtr<Asset>& asset,
                                            std::shared_ptr<void> finishing);

    // One count of m_FinishingLoads, released when the last copy of the result goes. The release
    // touches only the shared counter, so it can come after the manager is gone.
    static std::shared_ptr<void> HoldFinishingLoad(const std::shared_ptr<std::atomic<size_t>>& count);

    // AssetFuture::get: AssetIOService::RunLoadOnThisThread for the load in flight with the cancel flag `load`.
    // The callbacks of LoadAsset requests that joined it run in a job: the blocked caller can hold a lock that
    // one of them takes. Returns false when the load is not waiting in a queue.
    friend class AssetFuture;
    bool RunLoadForBlockedCaller(const std::shared_ptr<std::atomic<bool>>& load);

    // Unconditionally erase the in-flight entry for `guid`, resolve its promise
    // with `result`, then drain and fire its pending continuation callbacks
    // (fire-after, outside the lock). Used by the synchronous teardown paths
    // (metadata miss / unsupported / no-job-system) where a concurrent dedupe
    // joiner may have registered a callback that must not be dropped.
    void ResolveAndEraseInFlight(const GUID& guid, const SharedPtr<Asset>& result);

    /**
     * @brief The single submission route: hand a freshly-created in-flight
     * load to the AssetBatchCoordinator on the calling thread and wire its
     * completion callbacks to the entry's shared promise. The coordinator
     * hand-off is a cancel check plus an AssetIOService queue push and does
     * not block, so by the time this returns the load is in the IO priority
     * queue (or already resolved); no "accepted but unsubmitted" state exists.
     */
    void SubmitInFlightLoad(const AssetMetadata& metadata,
                            std::shared_ptr<const std::atomic<AssetLoadPriority>> priority,
                            std::shared_ptr<std::promise<SharedPtr<Asset>>> promise,
                            std::shared_ptr<std::atomic<bool>> completed,
                            std::shared_ptr<std::atomic<bool>> cancelRequested);

    // What an erased in-flight entry hands to its completion: the continuation
    // callbacks, and whether every request that reached the load was transient.
    // LoadAgain: the entry was kept for a new load under CurrentGuid, the GUID it is
    // under now, at Priority. Finishing holds the load in m_FinishingLoads until its callbacks ran.
    struct ErasedInFlightLoad
    {
        std::shared_ptr<void> Finishing;
        std::vector<PendingLoadCallback> Callbacks;
        bool Transient = false;
        bool LoadAgain = false;
        GUID CurrentGuid;
        std::shared_ptr<const std::atomic<AssetLoadPriority>> Priority;
    };

    /**
     * @brief Erase the in-flight entry for a GUID only if it still belongs to
     * this load generation (identified by its Completed flag). Keeps a stale
     * completion callback — e.g. a cancelled load whose claimed read finishes
     * after an eject already erased the entry and a fresh load re-created it —
     * from erasing the newer generation out from under its own pipeline and
     * the shutdown drain. Returns the entry's pending continuation callbacks
     * (moved out under the lock) so the caller can fire them after publishing
     * the result, and its residency; returns empty and pinned if the generation
     * no longer matches. When the load `failed` and a change notice marked the
     * entry, it clears the mark and keeps the entry (LoadAgain) in the same hold.
     */
    ErasedInFlightLoad EraseInFlightLoadGeneration(const GUID& guid, const std::shared_ptr<std::atomic<bool>>& completed,
                                                   bool failed);

    // True while every request that reached the in-flight load of `guid` was
    // AssetResidency::Transient; false when no load of it is in flight.
    bool IsInFlightLoadTransient(const GUID& guid) const;

    // A pinning access reached `asset` (see AssetResidency).
    void PinResidency(const GUID& guid, const SharedPtr<Asset>& asset);

    /**
     * @brief Internal helper for creating enhanced futures. `load` is the cancel flag of the load in flight,
     * null for a resolved future.
     */
    AssetFuture CreateEnhancedFuture(std::shared_future<SharedPtr<Asset>> future, const GUID& assetGuid,
                                     std::shared_ptr<std::atomic<bool>> load = nullptr);

    /**
     * @brief Wrap a load's shared future in a handle and attach @p callback.
     *
     * While the load is in flight the callback joins the entry's continuation
     * list (FirePendingLoadCallbacks); otherwise it runs at once on the calling
     * thread. A null result is delivered as AssetError::ImportFailed.
     */
    AssetLoadHandle CreateLoadHandle(const GUID& assetGuid, AssetLoadResultCallback callback,
                                   std::shared_future<SharedPtr<Asset>> future);

    // Erases the assets that `owner` published beside it (Asset::GetPublishedAssetGuids) and does not unload
    // them: a holder keeps a whole asset. Call it under the exclusive m_LoadedAssetsMutex, before owner's Unload.
    Vector<SharedPtr<Asset>> ErasePublishedAssetsLocked(const Asset& owner);

    // Finishes a drop after the lock: unloads `dropped` when `unload` is true, then raises AssetUnloaded for it
    // under `guid` and for each published part, so the caches that mirror them drop their copies.
    void AnnounceDroppedAsset(const GUID& guid, SharedPtr<Asset> dropped, Vector<SharedPtr<Asset>> published,
                              bool unload);

    /**
     * @brief Get loaded asset by GUID (thread-safe, optimized for callbacks)
     * @param guid Asset GUID to retrieve
     * @return SharedPtr to asset if loaded, nullptr otherwise
     */
    SharedPtr<Asset> GetLoadedAsset(const GUID& guid, bool pinResidency = false) const;





    /**
     * @brief Cancel an in-flight load: set the entry's CancelRequested flag and
     * take its queued read or decode back from the AssetIOService. Work already running
     * completes and its result is discarded by the flag checks; waiters
     * resolve with nullptr through the existing failure path, without
     * poisoning m_SuppressedLoads. Idempotent.
     * @return True when an in-flight entry existed for the GUID.
     */
    bool CancelInFlightLoad(const GUID& guid);

    // Re-key the loaded, in-flight, reload and suppression maps from oldGuid to newGuid, then send
    // GuidRemapped. A load that captured oldGuid stores its asset under the current alias of oldGuid,
    // which is oldGuid itself once a new file claims oldGuid as a primary.
    void OnGuidRemapped(const GUID& oldGuid, const GUID& newGuid, const std::filesystem::path& path);

    /**
     * @brief Drop every memoized implicit path resolution (E4).
     *
     * Called on any source-set change (register/unregister/rebind) and on
     * every applied file change (ApplyFileChange). Conservative whole-memo invalidation:
     * correctness over cleverness — the memo refills in a handful of
     * resolutions.
     */
    void InvalidateResolveMemo();

    /**
     * @brief Build the candidate path for one source, without judging the alias.
     *
     * Empty return means the alias names no source; 'project' always resolves
     * (it is the asset root, whether or not it is also registered), and a
     * registered source always has a non-empty root, so the caller can read an
     * empty result as exactly "unknown alias" and decide for itself whether
     * that is worth logging. Takes pre-normalized inputs.
     */
    std::filesystem::path ResolveAssetPathInSource(const std::filesystem::path& normalizedRelativeAssetPath,
                                                   const std::string& normalizedAlias) const;

    /**
     * @brief Begin ejecting all loaded assets belonging to a source.
     *
     * Cancels the source's in-flight loads without waiting: queued reads and
     * queued decode jobs die immediately and their waiters resolve with
     * nullptr. Loads already claimed by a reader or running as a decode job
     * cannot be withdrawn, and the eject must not finish before they stop
     * touching the source's assets, so the rest — dropping the assets, the
     * suppressed loads and the pending reloads, and dispatching AssetDestroyed
     * — runs when the last of those futures reports ready. That is inside this
     * call when nothing was in flight, and from AssetManager::Update otherwise.
     * No thread is ever blocked on another thread's progress.
     */
    void BeginEjectAssetsForSource(std::string_view sourceAlias, Function<void()> onDrained = {});

private:
    struct RegisteredAssetSource
    {
        AssetSourceDesc Desc;
        std::optional<FileWatchSubscription> WatchSubscription;
    };

    // One entry per eject that could not finish inside its own call. Main
    // thread only: every API that reaches BeginEjectAssetsForSource is a
    // main-thread API, and Update drains these from the main thread.
    struct PendingSourceEject
    {
        // One load the eject has to outlast, kept with its GUID so a stall can
        // name what it is waiting for and with its completion flag so the
        // finish can tell this generation from a later load of the same GUID.
        struct OutstandingLoad
        {
            GUID Guid;
            std::shared_ptr<std::atomic<bool>> Completed;
            std::shared_future<SharedPtr<Asset>> Future;
        };

        std::string SourceAlias;
        std::vector<GUID> Guids;
        std::vector<OutstandingLoad> Outstanding;
        Function<void()> OnDrained;
        std::chrono::steady_clock::time_point Started{};
        bool Warned = false;
    };

    /// True while an eject of this source is recorded and has not drained.
    /// A second one would share the first's suppression window and leave the
    /// order of the two continuations undefined, so the Begin* entry points
    /// refuse it.
    bool IsEjectPendingForSource(std::string_view normalizedAlias) const;

    /// True once every recorded future reports ready, tested without blocking.
    bool IsEjectDrained(const PendingSourceEject& eject) const;

    /// Every asset of a source: those with a record, and the loaded assets and loads in flight of deleted files.
    /// The next root of the alias gives the same path the same GUID, so none of them may stay.
    std::vector<GUID> CollectAssetsToEject(std::string_view sourceAlias) const;

    /// Steps that must not run while a claimed read or a running decode can
    /// still register one of the source's assets: drop the in-flight entries,
    /// the loaded assets, the suppressed loads and the pending reloads, then
    /// dispatch AssetDestroyed.
    void FinishEject(const PendingSourceEject& eject);

    /// Finish every drained eject. Called from Update, and once from Shutdown
    /// after its blocking drain so no eject is left half-applied.
    void DrainPendingEjects();

    /// Say once, in the log, that an eject is outlasting loads that are not
    /// finishing. Nothing forces it to complete: a running decode may still
    /// register the asset the eject is about to drop, which is the whole
    /// reason the wait exists.
    void ReportStalledEject(PendingSourceEject& eject);

    /// Refuse loads of a source's assets for as long as its eject is pending.
    /// Without this a request that arrives inside the window resolves against
    /// the outgoing root, and the eject's finish would then drop its callbacks
    /// and leave its result resident under a GUID the incoming root owns. One
    /// log line for the set, not one per asset: this is bookkeeping, not the
    /// repeated-failure suppression MarkLoadSuppressed reports.
    void SuppressLoadsWhileEjecting(const std::vector<GUID>& guids);

    /// The registry rebind, watcher swap and descriptor update, run once the
    /// old root's assets are gone.
    bool CompleteRebindSource(const std::string& normalizedAlias, const SourceRebindDesc& desc);

    std::vector<PendingSourceEject> m_PendingEjects;

    bool m_Initialized = false;
    std::atomic<std::thread::id> m_OwnerThreadId{std::this_thread::get_id()};
    std::vector<RegisteredAssetSource> m_AssetSources;
    // Readers on any thread take it shared. The owner thread changes m_AssetSources and takes it
    // exclusive only for the change itself, never across a registry scan or a watcher call.
    mutable std::shared_mutex m_AssetSourcesMutex;
    std::atomic<uint64_t> m_SourceSetVersion{0};
    AssetRegistry m_Registry;
    ParserRegistry m_ParserRegistry;
    ReferencesFoundByPath m_ReferencesFoundByPath;
    bool m_HadNewReferencesFoundByPath = false; // at the last Update
    bool m_HotReloadEnabled = false;

    // Event system
    AssetEventDispatcher m_EventDispatcher;

    // Job system integration
    JobSystem::WorkStealingThreadPool* m_JobSystem;

    // Asset storage — read-heavy (main-thread GetAsset/IsAssetLoaded); writers are
    // worker-thread inserts from RegisterLoadedAsset plus erases from Unload paths.
    struct LoadedAssetEntry
    {
        SharedPtr<Asset> Instance;
        mutable std::atomic<bool> Transient{false};

        LoadedAssetEntry() = default;
        LoadedAssetEntry(SharedPtr<Asset> asset, bool transient)
            : Instance(std::move(asset)), Transient(transient) {}
        LoadedAssetEntry(LoadedAssetEntry&& other) noexcept
            : Instance(std::move(other.Instance)), Transient(other.Transient.load()) {}
        LoadedAssetEntry& operator=(LoadedAssetEntry&& other) noexcept
        {
            Instance = std::move(other.Instance);
            Transient.store(other.Transient.load());
            return *this;
        }
        void Pin() const
        {
            // Shared map readers can promote concurrently; avoid dirtying the
            // entry on the normal already-pinned lookup path.
            if (Transient.load(std::memory_order_relaxed))
                Transient.store(false);
        }
    };
    HashMap<GUID, LoadedAssetEntry> m_LoadedAssets;
    mutable std::shared_mutex m_LoadedAssetsMutex;
    // Count of re-keys by OnGuidRemapped, incremented under m_LoadedAssetsMutex. StoreLoadedAsset
    // compares it across its store to see whether a remap ran during the store.
    std::atomic<uint64> m_GuidRemapCount{0};
    // Centralized in-flight dedupe shared across all APIs
    struct InFlightEntry {
        std::shared_ptr<std::promise<SharedPtr<Asset>>> Promise; // underlying promise fulfilled by the loader
        std::shared_future<SharedPtr<Asset>> Future;             // shared among all requesters
        // The highest priority of the requests that reached this load; AssetIOService reads it while the load runs.
        std::shared_ptr<std::atomic<AssetLoadPriority>> Priority =
            std::make_shared<std::atomic<AssetLoadPriority>>(AssetLoadPriority::Low);
        std::shared_ptr<std::atomic<bool>> Completed;            // guards against double fulfillment
        std::shared_ptr<std::atomic<bool>> CancelRequested;      // the load's identity in AssetIOService; set by cancel triggers, and read/decode results are discarded once set
        std::vector<PendingLoadCallback> Callbacks;              // continuation callbacks fired on completion (no parked pool waiter)
        std::filesystem::path File;                              // the file that the load reads, from its metadata
        bool Transient = false;                                  // every request that reached this load was AssetResidency::Transient
        bool ChangedDuringLoad = false;                          // a change notice came after the load started; see LoadAgainIfChangedDuringLoad
    };
    HashMap<GUID, InFlightEntry> m_InFlight;
    mutable std::mutex m_InFlightMutex;
    // The in-flight entry of the load generation `completed`, also after a remap
    // moved it to another GUID; end() when it is gone. Hold m_InFlightMutex.
    decltype(m_InFlight)::iterator FindInFlightGeneration(const GUID& guid,
                                                          const std::shared_ptr<std::atomic<bool>>& completed);
    // True when a change notice reached the load of `guid` in flight: its failure is about
    // replaced bytes, and the record writers skip it. Hold m_InFlightMutex.
    bool LoadInFlightReadReplacedBytes(const GUID& guid) const;
    /**
     * @brief When `erased.LoadAgain` is set, load the current file into the kept entry with its own promise and cancel
     * flag. The failure of the old bytes is not recorded. Returns false, with `erased` set to what the completion
     * resolves, when no new load was submitted.
     */
    bool LoadAgainIfChangedDuringLoad(const GUID& guid, const std::shared_ptr<std::atomic<bool>>& completed,
                                      const decltype(InFlightEntry::Promise)& promise,
                                      const decltype(InFlightEntry::CancelRequested)& cancelRequested,
                                      ErasedInFlightLoad& erased);
    // RequestAsyncReload calls that arrived while the asset's first load was in flight
    // (StartReloadsRequestedDuringLoad). Guarded by m_InFlightMutex, like the table it is
    // checked against. The highest priority any of them asked for.
    FastHashMap<GUID, AssetLoadPriority> m_ReloadsRequestedDuringLoad;
    // Writes announced by this process, so a watcher's report of one is recognizable as
    // that write arriving rather than as a second change. See ExpectWrite.
    ExpectedWriteLedger m_ExpectedWrites;
    // Pending hot-reloads marked by the change pipeline; drained on main thread in CheckForReloads
    FastHashSet<GUID> m_PendingReloads;
    // Loaded asset path/name updates queued by off-owner-thread renames; drained in Update().
    // m_HasPendingPathSyncs lets idle Update() frames skip m_ReloadMutex; updated under m_ReloadMutex.
    FastHashSet<GUID> m_PendingPathSyncs;
    std::atomic<bool> m_HasPendingPathSyncs{false};
    std::mutex m_ReloadMutex;

    // Async reload pipeline (SupportsAsyncReload asset types). An entry lives
    // while a reload read/decode is in flight for a loaded asset; a newer
    // change bumps Generation and cancels the old flag (supersede) rather
    // than queueing a duplicate. Entries are erased when their generation's
    // completion is drained (or the asset is ejected/shut down).
    struct ActiveReloadEntry
    {
        uint64 Generation = 0;
        std::shared_ptr<std::atomic<bool>> CancelRequested;
        std::filesystem::file_time_type SubmittedMtime{};
    };
    HashMap<GUID, ActiveReloadEntry> m_ActiveReloads; // guarded by m_ActiveReloadMutex
    mutable std::mutex m_ActiveReloadMutex;

    // Payloads decoded off-thread, awaiting the main-thread in-place adopt in
    // DrainCompletedReloads. Null Staged = read/decode failure (the live
    // asset keeps its previous payload), unless KeepsPayload is set.
    struct CompletedReloadEntry
    {
        GUID Guid;
        uint64 Generation = 0;
        SharedPtr<Asset> Staged;
        String Error;
        double OffThreadMs = 0.0;
        // The reload ended at the payload that the live asset holds: there is nothing to adopt.
        bool KeepsPayload = false;
    };
    std::vector<CompletedReloadEntry> m_CompletedReloads; // guarded by m_CompletedReloadMutex
    std::mutex m_CompletedReloadMutex;

    // Count of reload and embedded texture pipelines whose read/decode may still
    // touch this manager. Shutdown waits for zero after stopping the IO service — the
    // engine destroys the manager before the JobSystem pool.
    std::atomic<size_t> m_ActiveReloadJobCount{0};
    std::mutex m_ReloadDrainMutex;
    std::condition_variable m_ReloadDrainCv;

    // Count of loads that left m_InFlight and have not yet delivered their callbacks. Raised under
    // m_InFlightMutex where the entry is erased; Shutdown waits for zero. Shared: the last release
    // can run after the manager is destroyed.
    std::shared_ptr<std::atomic<size_t>> m_FinishingLoads = std::make_shared<std::atomic<size_t>>(0);

    // Memo of ResolveAssetPath's implicit resolution, keyed by the caller's relative path. It holds
    // only paths that resolved (a miss probes again, so a new file is found). Source-set changes and watched
    // file events clear it.
    mutable std::shared_mutex m_ResolveMemoMutex;
    mutable FastHashMap<std::filesystem::path, std::filesystem::path> m_ResolveMemo;
    // InvalidateResolveMemo increments it under m_ResolveMemoMutex. A resolve stores its answer only
    // when it did not move since the resolve's memo lookup.
    uint64_t m_ResolveMemoGeneration = 0;

    // Aliases whose explicit resolution already warned about being
    // unregistered — the miss is logged once per alias, not per call.
    mutable std::mutex m_UnknownAliasWarnMutex;
    mutable FastHashSet<std::string> m_UnknownAliasesWarned;

    // True when the project mounted from a shipped .assetmanifest (a packaged game):
    // the condition under which ReportAssetNotInBuild warns. Set once in Initialize.
    bool m_ContentIsPackaged = false;
    // Ids WarnNotInBuildOnce already warned about — one warning per id.
    std::mutex m_NotInBuildWarnMutex;
    FastHashSet<NotInBuildId> m_NotInBuildWarned;

    // Assets whose loads are suppressed (unsupported type, or a previous load attempt failed).
    // Cleared automatically when the underlying file changes on disk.
    struct SuppressedLoadInfo
    {
        String extension;
        String reason;
        std::chrono::steady_clock::time_point firstSeen{};
    };
    mutable std::mutex m_SuppressedLoadMutex;
    HashMap<GUID, SuppressedLoadInfo> m_SuppressedLoads;

    // The read front-end. Started with the job system; stopped in Shutdown()
    // BEFORE the engine pool shuts down (its chain steps are Submit producers).
    std::unique_ptr<AssetIOService> m_IOService;

    // The pool workers texture cooks spread their bands across: helpers take
    // their slots from m_IOService's decode gate, as texture decodes do.
    std::unique_ptr<TextureCookWorkers> m_TextureCookWorkers;

    // Entered by a cook on a miss in this manager's loads (TextureAsset::TryLoadViaCook).
    std::unique_ptr<TextureCookActivity> m_TextureCookActivity;

    // Unified asset loading coordinator
    std::unique_ptr<AssetBatchCoordinator> m_BatchCoordinator;

    // Disable copy constructor and assignment operator
    AssetManager(const AssetManager&) = delete;
    AssetManager& operator=(const AssetManager&) = delete;
};

} // namespace GameEngine
