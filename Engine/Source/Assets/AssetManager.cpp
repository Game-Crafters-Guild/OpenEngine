#include "Assets/AssetManager.h"
#include "AssetPathSyntax.h"

#include "Audio/AudioDecoderConfig.h"

#include "Assets/AssetDbProfiler.h"
#include "Assets/AssetDecodeInputFiles.h"
#include "Assets/AssetDecodeGate.h"
#include "Assets/AssetIOService.h"
#include "Assets/AssetTasks.h"
#include "Assets/ShaderProgramAsset.h"
#include "Assets/TextureAsset.h"
#include "Assets/TextureCookActivity.h"
#include "Assets/TextureCookWorkers.h"
#include "Assets/CoreAssetRegistrations.h"
#include "AssetCore/PathNormalization.h"
#include "Core/CpuProfiler.h"
#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Memory/FrameJoinedScope.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <system_error>
#include <thread>
#include <utility>

namespace GameEngine
{

namespace
{
using AssetPathSyntax::NormalizeAssetSourceAlias;
using AssetPathSyntax::IsValidAssetSourceAlias;
using AssetPathSyntax::NormalizeRelativeAssetPath;
using AssetPathSyntax::TrySplitAssetSourcePrefix;

// How long an eject may wait on loads that never complete before it says so.
// Long enough that a genuinely slow decode (a large texture cook) is not
// reported, short enough that a user who opened a project and is looking at a
// picker that has not gone away gets an answer in the log.
constexpr auto kEjectStallWarningDelay = std::chrono::seconds(5);
constexpr size_t kMaxNamedStalledLoads = 8;

void WarnLoadSuppressed(const GUID& guid, const AssetMetadata& metadata, const String& reason)
{
    Logger::Log::Warning(
        "AssetManager: suppressing repeated loads for asset {} ('{}'): {}",
        guid.ToString(),
        PathToUtf8(metadata.Path),
        reason);
}

template <typename T>
inline std::pair<std::shared_ptr<std::promise<T>>, std::shared_future<T>> MakeSharedPromise()
{
    auto p = std::make_shared<std::promise<T>>();
    auto sf = p->get_future().share();
    return {std::move(p), sf};
}

static std::string NormalizePathForCompare(const std::filesystem::path& p)
{
    if (p.empty())
        return {};
    std::error_code ec;
    std::filesystem::path abs = std::filesystem::absolute(p, ec).lexically_normal();
    std::string s = PathToUtf8(abs);
#ifdef _WIN32
    s = ToLowerAscii(s);
#endif
    return s;
}

static bool PathIsWithinRoot(const std::filesystem::path& root, const std::filesystem::path& path)
{
    if (root.empty() || path.empty())
        return false;
    std::string normRoot = NormalizePathForCompare(root);
    std::string normPath = NormalizePathForCompare(path);
    if (normRoot.empty() || normPath.empty())
        return false;
    if (normPath == normRoot)
        return true;
    if (!normRoot.empty() && normRoot.back() != '/')
        normRoot.push_back('/');
    return normPath.starts_with(normRoot);
}

// Raises `load`, the priority of a load in flight, to that of a request that joins it. True when it went up. The
// caller holds m_InFlightMutex.
bool RaiseLoadPriority(std::atomic<AssetLoadPriority>& load, AssetLoadPriority requested)
{
    if (requested <= load.load(std::memory_order_relaxed))
        return false;
    load.store(requested, std::memory_order_release);
    return true;
}

} // namespace

thread_local AssetManager* AssetManager::t_threadCurrent = nullptr;

// Out-of-line so all t_threadCurrent (thread_local) access stays inside Engine.dll;
// the SHARED library does not export TLS data symbols, so inlining these into
// external TUs would leave the symbol unresolved at link.
AssetManager::ScopedThreadAssetManager::ScopedThreadAssetManager(AssetManager* current)
    : m_Prev(t_threadCurrent)
{
    t_threadCurrent = current;
}

AssetManager::ScopedThreadAssetManager::~ScopedThreadAssetManager()
{
    t_threadCurrent = m_Prev;
}

AssetManager* AssetManager::GetThreadCurrent()
{
    return t_threadCurrent;
}

bool AssetManager::IsOwnerThread() const
{
    return m_OwnerThreadId.load(std::memory_order_acquire) == std::this_thread::get_id();
}

bool AssetManager::IsAssetSupportedForLoad(const AssetMetadata& metadata, String* outReason) const
{
    // Determine support based on either:
    // - an AssetTypeRegistry factory for the resolved type, OR
    // - a ParserRegistry parser for the file extension.
    const auto& typeRegistry = m_Registry.GetTypeRegistry();

    AssetType resolvedType = metadata.Type;
    if (resolvedType == AssetType::Unknown)
    {
        resolvedType = typeRegistry.GetAssetTypeFromExtension(metadata.Extension);
    }

    const bool hasFactory =
        (resolvedType != AssetType::Unknown) && typeRegistry.IsAssetTypeRegistered(resolvedType);

    const bool hasParser = m_ParserRegistry.HasParserForExtension(metadata.Extension);

    if (outReason)
    {
        if (hasFactory || hasParser)
        {
            *outReason = "";
        }
        else if (const std::string_view unsupportedAudio =
                     Audio::FindUnsupportedAudioExtensionFormat(metadata.Extension);
                 !unsupportedAudio.empty())
        {
            *outReason = Audio::FormatUnsupportedAudioMessage(metadata.Name, metadata.Path, unsupportedAudio);
        }
        else if (const std::string_view unsupportedTexture =
                     FindUnsupportedTextureExtensionFormat(metadata.Extension);
                 !unsupportedTexture.empty())
        {
            *outReason = FormatUnsupportedTextureMessage(metadata.Name, metadata.Path, unsupportedTexture);
        }
        else
        {
            *outReason =
                "Unsupported asset extension '" + metadata.Extension +
                "' (no registered type factory and no parser)";
        }
    }

    return hasFactory || hasParser;
}

bool AssetManager::IsLoadSuppressed(const GUID& guid, String* outReason) const
{
    if (guid.IsNull())
        return false;

    std::lock_guard<std::mutex> lk(m_SuppressedLoadMutex);
    auto it = m_SuppressedLoads.find(guid);
    if (it == m_SuppressedLoads.end())
        return false;
    if (outReason)
        *outReason = it->second.reason;
    return true;
}

void AssetManager::SuppressLoadRetries(const GUID& guid, const AssetMetadata& metadata, const String& reason)
{
    MarkLoadSuppressed(guid, metadata, reason);
}

void AssetManager::MarkLoadSuppressed(const GUID& guid, const AssetMetadata& metadata, const String& reason)
{
    if (guid.IsNull())
        return;

    bool first = false;
    {
        std::lock_guard<std::mutex> inFlightLock(m_InFlightMutex);
        if (LoadInFlightReadReplacedBytes(guid))
            return;
        std::lock_guard<std::mutex> lk(m_SuppressedLoadMutex);
        auto it = m_SuppressedLoads.find(guid);
        if (it == m_SuppressedLoads.end())
        {
            SuppressedLoadInfo info{};
            info.extension = metadata.Extension;
            info.reason = reason;
            info.firstSeen = std::chrono::steady_clock::now();
            m_SuppressedLoads.emplace(guid, std::move(info));
            first = true;
        }
        else
        {
            // Keep the firstSeen timestamp stable; update details for diagnostics.
            it->second.extension = metadata.Extension;
            it->second.reason = reason;
        }
    }

    if (first)
        WarnLoadSuppressed(guid, metadata, reason);
}

void AssetManager::MarkLoadSuppressed(const GUID& guid, const String& reason)
{
    AssetMetadata metadata{};
    m_Registry.TryGetAssetMetadata(guid, metadata);
    MarkLoadSuppressed(guid, metadata, reason);
}

void AssetManager::MarkLoadFailed(const GUID& guid)
{
    static const String kReason = "Load failed";
    if (guid.IsNull())
        return;

    AssetMetadata metadata{};
    m_Registry.TryGetAssetMetadata(guid, metadata);
    {
        std::lock_guard<std::mutex> inFlightLock(m_InFlightMutex);
        if (LoadInFlightReadReplacedBytes(guid))
            return;
        std::lock_guard<std::mutex> lk(m_SuppressedLoadMutex);
        SuppressedLoadInfo info{};
        info.extension = metadata.Extension;
        info.reason = kReason;
        info.firstSeen = std::chrono::steady_clock::now();
        // The decode job records why a load failed before the load completes;
        // that reason stays.
        if (!m_SuppressedLoads.emplace(guid, std::move(info)).second)
            return;
    }
    WarnLoadSuppressed(guid, metadata, kReason);
}

void AssetManager::SuppressLoadsWhileEjecting(const std::vector<GUID>& guids)
{
    static const String kReason = "source eject in progress";
    size_t refused = 0;
    {
        std::lock_guard<std::mutex> lk(m_SuppressedLoadMutex);
        for (const auto& guid : guids)
        {
            if (guid.IsNull())
                continue;
            SuppressedLoadInfo info{};
            info.reason = kReason;
            info.firstSeen = std::chrono::steady_clock::now();
            // An asset already suppressed for a real reason keeps that reason:
            // the eject clears the whole set at step 5 either way.
            if (m_SuppressedLoads.emplace(guid, std::move(info)).second)
                ++refused;
        }
    }
    if (refused > 0)
        Logger::Log::Debug("AssetManager: refusing loads for {} asset(s) while their source ejects", refused);
}

void AssetManager::ClearLoadSuppressed(const GUID& guid)
{
    if (guid.IsNull())
        return;
    std::lock_guard<std::mutex> lk(m_SuppressedLoadMutex);
    m_SuppressedLoads.erase(guid);
}

// How long after a write is reported the file watcher's report of the same write can
// still arrive. It has to outlast the watcher's own latency: the polling backend looks
// once a second, holds a Deleted for 200 ms to see whether a replace-rename brings the
// path back, and defers a Modified for the 100 ms debounce — all of which stretch under
// load. Erring long costs nothing, because what protects an edit made inside the window
// is the reported file's identity rather than the clock; erring short brings back a
// second drive for one save.
static constexpr std::chrono::milliseconds kWriteEchoWindow{5000};

AssetManager::AssetManager()
    : m_Initialized(false), m_OwnerThreadId(std::this_thread::get_id()), m_HotReloadEnabled(false), m_JobSystem(nullptr),
      m_ExpectedWrites(kWriteEchoWindow), m_TextureCookActivity(std::make_unique<TextureCookActivity>())
{
}

AssetManager::~AssetManager()
{
    if (m_Initialized)
    {
        Shutdown();
    }
}

// ------------------------------------------------------------------
// Infrastructure-only Initialize
// ------------------------------------------------------------------

bool AssetManager::Initialize(FileSystem::FileReadQueue* fileReadQueue)
{
    if (m_Initialized)
    {
        Logger::Log::Warning("AssetManager already initialized");
        return true;
    }

    m_OwnerThreadId.store(std::this_thread::get_id(), std::memory_order_release);

    Logger::Log::Info("Initializing Asset Manager (infrastructure) with {} job system",
                      fileReadQueue ? "async" : "sync");

    {
        std::unique_lock<std::shared_mutex> lock(m_AssetSourcesMutex);
        m_AssetSources.clear();
    }
    m_SuppressedLoads.clear();
    m_JobSystem = fileReadQueue ? &fileReadQueue->Pool() : nullptr;

    // Initialize parser registry
    if (!m_ParserRegistry.Initialize())
    {
        Logger::Log::Error("Failed to initialize parser registry");
        return false;
    }

    // Set parser registry reference in asset registry
    m_Registry.SetParserRegistry(&m_ParserRegistry);

    // Initialize asset registry infrastructure (type registry, async coordinator).
    if (!m_Registry.Initialize(m_JobSystem))
    {
        Logger::Log::Error("Failed to initialize asset registry");
        return false;
    }

    // Ensure core engine asset types are registered.
    RegisterCoreAssetTypes(GetAssetTypeRegistry());

    // E5: consume registry GUID remaps (overlapping-source re-claims)
    // atomically, so loads started under the old GUID stay reachable under
    // the new one.
    m_Registry.SetGuidRemapCallback(
        [this](const GUID& oldGuid, const GUID& newGuid, const std::filesystem::path& path)
        { OnGuidRemapped(oldGuid, newGuid, path); });

    // Initialize the blocking-read front-end and the unified loading coordinator
    if (m_JobSystem)
    {
        m_IOService = std::make_unique<AssetIOService>();
        m_IOService->Start(*fileReadQueue);
        // Inline mode has no gate and no workers to spread to: cooks encode on their own thread.
        if (std::shared_ptr<AssetDecodeGate> gate = m_IOService->GetDecodeGate())
            m_TextureCookWorkers = std::make_unique<TextureCookWorkers>(*m_JobSystem, std::move(gate));

        m_BatchCoordinator = std::make_unique<AssetBatchCoordinator>(*this, *m_IOService);
        Logger::Log::Info("Unified asset loading coordinator initialized");
    }

    m_Initialized = true;
    Logger::Log::Info("Asset Manager infrastructure initialized");
    return true;
}

// ------------------------------------------------------------------
// Convenience Initialize overload
// ------------------------------------------------------------------

namespace
{
bool IsPackagedPlayerEnvironment()
{
    const char* env = std::getenv("GE_PACKAGED_PLAYER");
    return env && env[0] != '\0' && !(env[0] == '0' && env[1] == '\0');
}

// One place decides what an inline reload outcome means for the log and for
// the event stream. Deferred is a save in progress rather than a failure, so
// it stays at Debug and raises nothing: an AssetLoadFailed on every ordinary
// non-atomic save would teach consumers to ignore the event.
void ReportInlineReloadOutcome(ReloadOutcome outcome, const Asset& asset, const GUID& guid,
                               double reloadMs, std::vector<AssetEvent>& pendingEvents)
{
    const std::filesystem::path& path = asset.GetPath();
    const String pathText = PathToUtf8(path);
    switch (outcome)
    {
    case ReloadOutcome::Reloaded:
        Logger::Log::Info("[AssetReload] '{}' reloaded in {:.2f} ms (inline on main thread)", pathText,
                          reloadMs);
        pendingEvents.push_back(AssetEvents::AssetReloaded(guid, asset.GetType(), path));
        break;
    case ReloadOutcome::Deferred:
        Logger::Log::Debug("[AssetReload] '{}' deferred in {:.2f} ms: empty read, save in progress",
                           pathText, reloadMs);
        break;
    case ReloadOutcome::Failed:
        Logger::Log::Info("[AssetReload] '{}' reload FAILED in {:.2f} ms (inline on main thread)",
                          pathText, reloadMs);
        pendingEvents.push_back(
            AssetEvents::AssetLoadFailed(guid, asset.GetType(), path, "Reload failed"));
        break;
    }
}
} // namespace

bool AssetManager::Initialize(const std::filesystem::path& assetRoot,
                              FileSystem::FileReadQueue* fileReadQueue,
                              const std::filesystem::path& authoritativeDbFile,
                              const std::filesystem::path& cacheRoot)
{
    if (!Initialize(fileReadQueue))
        return false;

    const std::filesystem::path normalizedRoot = AssetPaths::NormalizeMountRoot(assetRoot);

    // A packaged game ships a flat, read-only `.assetmanifest` (the authoritative
    // GUID<->path identity, JSONL) at the asset root instead of the editor's
    // writable AssetDatabase.assetdb. Mount it as an immutable, manifest-driven
    // package source: no filesystem scan, no DB write-back, no SQLite cache —
    // identity is resolved entirely from the manifest. This is the standalone
    // Player's path.
    std::error_code manifestEc;
    const std::filesystem::path manifestFile = normalizedRoot / ".assetmanifest";
    if (std::filesystem::exists(manifestFile, manifestEc))
    {
        AssetSourceDesc packageDesc = MakePackageMount("project", normalizedRoot, 100);
        if (!RegisterSource(packageDesc))
        {
            Logger::Log::Error("AssetManager: failed to register packaged project source at '{}'", PathToUtf8(assetRoot));
            return false;
        }
        Logger::Log::Info("AssetManager: mounted packaged content (read-only manifest) at '{}'", PathToUtf8(normalizedRoot));
        m_ContentIsPackaged = true;
        return true;
    }

    // Editor / dev: a scanning project source whose identity is DERIVED from the
    // canonical asset path. A file's GUID is Derive(namespace, normalize("project/"
    // + relPath)) — reproducible on every machine with no shipped GUID->path map.
    // The authoritative DB, when present, is kept purely as a derived cache:
    // PopulateHotCachesFromSource
    // re-derives each record from its path on load, so a project still holding
    // pre-flip random GUIDs resolves identically to one rebuilt from scratch.
    AssetSourceDesc projectDesc{};
    projectDesc.Alias = "project";
    projectDesc.Root = normalizedRoot;
    projectDesc.DerivedIdentity = true;
    projectDesc.AuthoritativeDbFile = authoritativeDbFile;
    projectDesc.CacheRoot = cacheRoot;
    projectDesc.Priority = 100;
    if (IsPackagedPlayerEnvironment())
        projectDesc.RegisterFileWatcher = false;

    if (!RegisterSource(projectDesc))
    {
        Logger::Log::Error("AssetManager: failed to register project source at '{}'", PathToUtf8(assetRoot));
        return false;
    }

    return true;
}

// ------------------------------------------------------------------
// GetAssetRoot
// ------------------------------------------------------------------

std::filesystem::path AssetManager::GetAssetRoot() const
{
    return m_Registry.GetAssetRoot();
}

void AssetManager::Shutdown()
{
    if (!m_Initialized)
    {
        return;
    }

    Logger::Log::Info("Shutting down Asset Manager");

    // Unsubscribe all source watchers (does not stop the shared service).
    for (auto& source : m_AssetSources)
    {
        source.WatchSubscription.reset();
    }
    {
        std::unique_lock<std::shared_mutex> lock(m_AssetSourcesMutex);
        m_AssetSources.clear();
    }

    // Unload all assets. Locked: decode jobs still run until the drain below
    // and register/suppress concurrently under these same mutexes.
    {
        std::unique_lock<std::shared_mutex> lk(m_LoadedAssetsMutex);
        m_LoadedAssets.clear();
    }
    {
        std::lock_guard<std::mutex> lk(m_SuppressedLoadMutex);
        m_SuppressedLoads.clear();
    }
    InvalidateResolveMemo();
    m_Registry.SetGuidRemapCallback(nullptr);

    // Withdraw async reload pipelines before stopping the IO service: flags
    // first (claimed reads and queued/running decodes defuse themselves),
    // then queued reads. CancelRequest may fire a request's OnFailure inline
    // — no locks held here.
    {
        std::vector<std::shared_ptr<std::atomic<bool>>> activeReloads;
        {
            std::lock_guard<std::mutex> lk(m_ActiveReloadMutex);
            activeReloads.reserve(m_ActiveReloads.size());
            for (auto& [guid, entry] : m_ActiveReloads)
            {
                if (entry.CancelRequested)
                    entry.CancelRequested->store(true, std::memory_order_release);
                activeReloads.push_back(entry.CancelRequested);
            }
        }
        for (const auto& flag : activeReloads)
        {
            if (m_IOService)
                m_IOService->CancelRequest(flag);
        }
    }

    // Stop the read front-end BEFORE the engine's JobSystem pool
    // shuts down: reads still queued and chains that wait for a job are taken
    // back with their promises resolved, and chain steps that run now complete.
    // Loads are handed to the coordinator inline on
    // the submitting caller's thread (no internal producer to stop first), so
    // this Stop() is the submission gate: a LoadAsset racing it fails its
    // request inline on the stopped service and resolves its promise on the
    // calling thread, never producing a decode job. The object itself stays
    // alive (stopped) so any straggling submission fails its request inline
    // instead of dereferencing a dead service.
    if (m_IOService)
    {
        m_IOService->Stop();
    }

    // A decode that runs and its callbacks hold this manager raw, and the pool outlives the manager. Stop has ended
    // or taken back every load that does not decode now: raise each cancel flag, then wait
    // for each future. A callback resolves its future as its last use of the manager.
    {
        std::vector<std::shared_future<SharedPtr<Asset>>> pending;
        {
            std::lock_guard<std::mutex> lock(m_InFlightMutex);
            pending.reserve(m_InFlight.size());
            for (auto& [guid, entry] : m_InFlight)
            {
                if (entry.CancelRequested)
                    entry.CancelRequested->store(true, std::memory_order_release);
                pending.push_back(entry.Future);
            }
        }
        for (const auto& future : pending)
        {
            if (future.valid())
            {
                try { future.wait(); } catch (...) {}
            }
        }
        if (!pending.empty())
        {
            Logger::Log::Info("AssetManager: drained {} in-flight load(s) during shutdown", pending.size());
        }
        // A load that left m_InFlight before the snapshot above still pins its asset, resolves its
        // promise and delivers its callbacks. No load callback runs after Shutdown returns.
        std::atomic<size_t>& finishing = *m_FinishingLoads;
        for (size_t count = finishing.load(std::memory_order_acquire); count != 0;
             count = finishing.load(std::memory_order_acquire))
        {
            finishing.wait(count, std::memory_order_acquire);
        }
    }

    // Drop the pending ejects without finishing them and without running their
    // continuations. Everything an eject would still do, this Shutdown does —
    // the sources are gone, the loaded assets are released, the registry shuts
    // down below — and a continuation here would run editor code (remounting
    // packages, touching a window that no longer exists) into a torn-down
    // application: the editor destroys its UI before the engine shuts down.
    m_PendingEjects.clear();

    // The reload and embedded texture callbacks hold this manager raw, and the pool outlives the manager. The wait is
    // bounded: Stop failed each queued read, and a decode job with its cancel flag set returns at once. An embedded
    // texture that its owner did not cancel ends its cook first.
    {
        std::unique_lock<std::mutex> lk(m_ReloadDrainMutex);
        m_ReloadDrainCv.wait(lk, [this]
                             { return m_ActiveReloadJobCount.load(std::memory_order_acquire) == 0; });
    }
    {
        std::lock_guard<std::mutex> lk(m_ActiveReloadMutex);
        m_ActiveReloads.clear();
    }
    {
        std::lock_guard<std::mutex> lk(m_CompletedReloadMutex);
        m_CompletedReloads.clear();
    }
    {
        std::lock_guard<std::mutex> lk(m_InFlightMutex);
        m_ReloadsRequestedDuringLoad.clear();
    }
    {
        std::lock_guard<std::mutex> lk(m_ReloadMutex);
        m_PendingPathSyncs.clear();
        m_HasPendingPathSyncs.store(false, std::memory_order_release);
    }

    // The registry shuts down after the IO service stops and every decode and
    // reload job is done: a decode reads it (a model's LOD slots, its meta
    // values) until its last instruction, and the registry releases the stores
    // those reads use.
    m_Registry.Shutdown();

    // Shutdown parser registry
    m_ParserRegistry.Shutdown();

    m_Initialized = false;
    AssetDbProfiler::EmitSummary("shutdown");
    Logger::Log::Info("Asset Manager shutdown complete");
}

void AssetManager::Update()
{
    if (!m_Initialized)
    {
        return;
    }

    GE_CPU_PROFILE_SCOPE("AssetManager.Update");
    AssetDbProfiler::LatchMainThread();

    {
        GE_CPU_PROFILE_SCOPE("AssetManager.Update.DrainPendingPathSyncs");
        DrainPendingPathSyncs();
    }

    {
        GE_CPU_PROFILE_SCOPE("AssetManager.Update.StartReloadsRequestedDuringLoad");
        StartReloadsRequestedDuringLoad();
    }

    {
        GE_CPU_PROFILE_SCOPE("AssetManager.Update.DrainPendingEjects");
        DrainPendingEjects();
    }

    {
        GE_CPU_PROFILE_SCOPE("AssetManager.Update.TickPersistence");
        m_Registry.TickPersistence();
        AnnounceDatabaseFileChange(m_Registry.TakeDatabaseFileChange());
    }

    {
        GE_CPU_PROFILE_SCOPE("AssetManager.Update.CheckForReloads");
        CheckForReloads();
    }

    // A load adds entries over many frames. The listeners hear of them once, when a frame adds none.
    const bool hasNewReferences = m_ReferencesFoundByPath.TakeChange();
    if (std::exchange(m_HadNewReferencesFoundByPath, hasNewReferences) && !hasNewReferences)
        ReferencesFoundByPathChanged.Invoke();

    AssetDbProfiler::TickMainThread();
}

bool AssetManager::RegisterSource(const AssetSourceDesc& source)
{
    if (!m_Initialized)
    {
        Logger::Log::Warning("AssetManager: cannot register source '{}' before initialization", source.Alias);
        return false;
    }

    if (source.Alias.empty())
    {
        Logger::Log::Warning("AssetManager: cannot register source with empty alias");
        return false;
    }

    AssetSourceDesc normalized = source;
    normalized.Alias = NormalizeAssetSourceAlias(source.Alias);
    if (!IsValidAssetSourceAlias(normalized.Alias))
    {
        Logger::Log::Warning("AssetManager: source alias '{}' is invalid (allowed: [a-zA-Z0-9_-])", source.Alias);
        return false;
    }
    // Note: "project" is now a valid alias (no longer reserved).
    normalized.Root = AssetPaths::NormalizeMountRoot(source.Root);
    if (normalized.Root.empty())
    {
        Logger::Log::Warning("AssetManager: source '{}' has empty root", normalized.Alias);
        return false;
    }

    // Check for duplicate alias in our local list.
    for (const auto& entry : m_AssetSources)
    {
        if (entry.Desc.Alias == normalized.Alias)
        {
            Logger::Log::Warning("AssetManager: source alias '{}' is already registered", normalized.Alias);
            return false;
        }
    }

    // Delegate to registry (which handles DB loading, reconciliation, scanning, etc.).
    if (!m_Registry.RegisterSource(normalized))
    {
        Logger::Log::Warning("AssetManager: failed to register source '{}' in AssetRegistry", normalized.Alias);
        return false;
    }

    // Subscribe to file watching for this source.
    // F.1: RegisterFileWatcher=false (Package mounts, read-only/remote
    // sources, transient/scratch mounts) skips the watcher subscription —
    // their content is either manifest-driven, network-mounted (where
    // watching produces spurious events), or short-lived.
    RegisteredAssetSource state{};
    state.Desc = normalized;
    if (normalized.RegisterFileWatcher)
    {
        FilePattern pattern(normalized.Root, ".*", {}, true);
        auto& service = FileWatchingService::GetInstance();
        state.WatchSubscription.emplace(service.Subscribe(pattern, [this, alias = normalized.Alias](const FileChangeEvent& event)
                                                          { OnWatchedFileChanged(event, alias); }));
    }
    else
    {
        Logger::Log::Trace("AssetManager: source '{}' has RegisterFileWatcher=false; skipping subscription",
                           normalized.Alias);
    }

    // Insert sorted by priority descending.
    {
        std::unique_lock<std::shared_mutex> lock(m_AssetSourcesMutex);
        auto insertPos = std::find_if(m_AssetSources.begin(), m_AssetSources.end(), [&](const RegisteredAssetSource& e)
                                      { return e.Desc.Priority < normalized.Priority; });
        m_AssetSources.insert(insertPos, std::move(state));
    }
    m_SourceSetVersion.fetch_add(1, std::memory_order_release);
    InvalidateResolveMemo();
    Logger::Log::Info("AssetManager: mounted source '{}' at '{}'", normalized.Alias, PathToUtf8(normalized.Root));
    return true;
}

void AssetManager::WaitForStartupScan(std::string_view sourceAlias)
{
    m_Registry.WaitForStartupScan(sourceAlias);
}

bool AssetManager::BeginUnregisterSource(std::string_view sourceAlias, Function<void(bool)> onUnregistered)
{
    if (!m_Initialized)
        return false;
    const std::string normalizedAlias = NormalizeAssetSourceAlias(sourceAlias);
    if (normalizedAlias.empty())
        return false;

    const auto it = std::find_if(m_AssetSources.begin(), m_AssetSources.end(),
                                 [&normalizedAlias](const RegisteredAssetSource& entry)
                                 { return entry.Desc.Alias == normalizedAlias; });
    if (it == m_AssetSources.end())
        return false;

    if (IsEjectPendingForSource(normalizedAlias))
    {
        Logger::Log::Error("AssetManager::BeginUnregisterSource: an eject of source '{}' is still pending;"
                           " wait for the first one to complete",
                           normalizedAlias);
        return false;
    }

    // The source stays mounted and resolvable while its assets drain; removing
    // it here would let a load started in between resolve against a root the
    // eject is in the middle of abandoning.
    BeginEjectAssetsForSource(
        normalizedAlias,
        [this, normalizedAlias, onUnregistered = std::move(onUnregistered)]()
        {
            const auto entry = std::find_if(m_AssetSources.begin(), m_AssetSources.end(),
                                            [&normalizedAlias](const RegisteredAssetSource& source)
                                            { return source.Desc.Alias == normalizedAlias; });
            if (entry == m_AssetSources.end())
            {
                if (onUnregistered)
                    onUnregistered(false);
                return;
            }
            const std::filesystem::path removedRoot = entry->Desc.Root;
            entry->WatchSubscription.reset();
            {
                std::unique_lock<std::shared_mutex> lock(m_AssetSourcesMutex);
                m_AssetSources.erase(entry);
            }
            m_SourceSetVersion.fetch_add(1, std::memory_order_release);
            if (!m_Registry.UnregisterSource(normalizedAlias))
            {
                Logger::Log::Warning("AssetManager: source '{}' removed locally, but registry unregister failed",
                                     normalizedAlias);
            }
            // After the registry drops the source: resolution reads the registry's
            // sources, so a resolve between the two steps could memoize a path
            // under the removed root.
            InvalidateResolveMemo();
            Logger::Log::Info("AssetManager: removed source '{}' mounted at '{}'", normalizedAlias,
                              PathToUtf8(removedRoot));
            if (onUnregistered)
                onUnregistered(true);
        });
    return true;
}

std::vector<AssetSourceDesc> AssetManager::GetRegisteredSources() const
{
    std::vector<AssetSourceDesc> out;
    std::shared_lock<std::shared_mutex> lock(m_AssetSourcesMutex);
    out.reserve(m_AssetSources.size());
    for (const auto& entry : m_AssetSources)
    {
        out.push_back(entry.Desc);
    }
    return out;
}

const std::filesystem::path& AssetManager::GetSourceRoot(std::string_view sourceAlias) const
{
    static const std::filesystem::path kNoSourceRoot;
    // RegisterSource stores the alias trimmed and in lower case, so this compare in place finds it with no copy.
    const std::string_view alias = TrimWhitespaceView(sourceAlias);

    std::shared_lock<std::shared_mutex> lock(m_AssetSourcesMutex);
    for (const auto& entry : m_AssetSources)
    {
        if (EqualsIgnoreCase(entry.Desc.Alias, alias))
            return entry.Desc.Root;
    }
    return kNoSourceRoot;
}

bool AssetManager::IsSourceMounted(std::string_view sourceAlias) const
{
    const std::string_view alias = TrimWhitespaceView(sourceAlias);
    std::shared_lock<std::shared_mutex> lock(m_AssetSourcesMutex);
    return std::any_of(m_AssetSources.begin(), m_AssetSources.end(), [alias](const RegisteredAssetSource& entry)
                       { return EqualsIgnoreCase(entry.Desc.Alias, alias); });
}

std::string AssetManager::GetSourceAliasForPath(const std::filesystem::path& assetPath) const
{
    if (assetPath.empty())
        return {};

    // Prefer registered sources first so callers can intentionally keep lookups in the
    // importer's namespace even when that source maps to the same physical root as project.
    {
        std::shared_lock<std::shared_mutex> lock(m_AssetSourcesMutex);
        for (const auto& entry : m_AssetSources)
        {
            if (PathIsWithinRoot(entry.Desc.Root, assetPath))
                return entry.Desc.Alias;
        }
    }

    if (PathIsWithinRoot(GetAssetRoot(), assetPath))
        return "project";

    return {};
}

// ------------------------------------------------------------------
// BeginEjectAssetsForSource
// ------------------------------------------------------------------

std::vector<GUID> AssetManager::CollectAssetsToEject(std::string_view sourceAlias) const
{
    // Copied under each lock, so that the registry is asked with no lock held.
    std::vector<AssetRegistry::AssetInMemory> inMemory;
    FastHashSet<GUID> loading;
    {
        std::lock_guard<std::mutex> lock(m_InFlightMutex);
        for (const auto& [guid, load] : m_InFlight)
        {
            loading.insert(guid);
            inMemory.push_back({guid, load.File});
        }
    }
    {
        std::shared_lock<std::shared_mutex> lock(m_LoadedAssetsMutex);
        for (const auto& [guid, entry] : m_LoadedAssets)
        {
            if (entry.Instance && !loading.contains(guid))
                inMemory.push_back({guid, entry.Instance->GetPath()});
        }
    }

    std::vector<GUID> guids = m_Registry.GetAssetsForSource(sourceAlias);
    const std::vector<GUID> unrecorded = m_Registry.FindUnrecordedAssetsOfSource(sourceAlias, inMemory);
    guids.insert(guids.end(), unrecorded.begin(), unrecorded.end());
    return guids;
}

void AssetManager::BeginEjectAssetsForSource(std::string_view sourceAlias, Function<void()> onDrained)
{
    // 1. Collect GUIDs belonging to this source.
    const std::vector<GUID> guids = CollectAssetsToEject(sourceAlias);
    if (guids.empty())
    {
        // Nothing to eject, but the continuation still unregisters or rebinds
        // the source, which a save in progress forbids. Go through the same
        // readiness test rather than round it.
        PendingSourceEject storeOnly;
        storeOnly.SourceAlias = std::string(sourceAlias);
        storeOnly.OnDrained = std::move(onDrained);
        storeOnly.Started = std::chrono::steady_clock::now();
        if (IsEjectDrained(storeOnly))
        {
            if (storeOnly.OnDrained)
                storeOnly.OnDrained();
            return;
        }
        Logger::Log::Info("AssetManager: eject of source '{}' is waiting for its store to finish saving",
                          storeOnly.SourceAlias);
        m_PendingEjects.push_back(std::move(storeOnly));
        return;
    }

    // 2. Cancel the source's in-flight loads: set every entry's cancel flag
    //    first (any read/decode claimed from here on defuses itself), then
    //    withdraw queued reads and queued decode jobs. Won cancels fire the
    //    loads' failure callbacks inline on this thread — they acquire
    //    m_InFlightMutex, so no lock is held while cancelling. Waiters
    //    resolve with nullptr promptly instead of after a full-backlog load.
    //
    //    Shut the window first. Cancelling resolves the loads' waiters, and a
    //    waiter that reacts by asking for the asset again would be served from
    //    the outgoing root while the eject is still pending — a load this eject
    //    never recorded, whose callbacks the finish would drop and whose result
    //    would land as a resident under a GUID the incoming root owns. Step 5
    //    lifts the refusal, so the retry that follows the eject loads from the
    //    root that is live by then.
    SuppressLoadsWhileEjecting(guids);

    struct PendingLoad
    {
        GUID Guid;
        std::shared_ptr<std::atomic<bool>> CancelRequested;
        std::shared_ptr<std::atomic<bool>> Completed;
        std::shared_future<SharedPtr<Asset>> Future;
    };
    std::vector<PendingLoad> pending;
    {
        std::lock_guard<std::mutex> lk(m_InFlightMutex);
        for (const auto& guid : guids)
        {
            auto it = m_InFlight.find(guid);
            if (it == m_InFlight.end())
                continue;
            if (it->second.CancelRequested)
                it->second.CancelRequested->store(true, std::memory_order_release);
            pending.push_back({guid, it->second.CancelRequested, it->second.Completed, it->second.Future});
        }
    }
    for (auto& load : pending)
    {
        if (m_IOService)
            m_IOService->CancelRequest(load.CancelRequested);
    }

    // 2b. Withdraw the source's async reload pipelines. Entries are erased
    //     here so any straggler completion is dropped at drain (no entry =
    //     stale); cancelled reads/decodes defuse themselves via the flag.
    //     CancelRequest may fire OnFailure inline — no locks held.
    {
        std::vector<std::shared_ptr<std::atomic<bool>>> activeReloads;
        {
            std::lock_guard<std::mutex> lk(m_ActiveReloadMutex);
            for (const auto& guid : guids)
            {
                auto it = m_ActiveReloads.find(guid);
                if (it == m_ActiveReloads.end())
                    continue;
                if (it->second.CancelRequested)
                    it->second.CancelRequested->store(true, std::memory_order_release);
                activeReloads.push_back(it->second.CancelRequested);
                m_ActiveReloads.erase(it);
            }
        }
        for (const auto& flag : activeReloads)
        {
            if (m_IOService)
                m_IOService->CancelRequest(flag);
        }
    }

    // 3. Record what the eject still has to outlast, and stop. A claimed read
    //    or a running decode may still register its asset (cancel is an
    //    optimization, F12), so steps 3b-7 must not run until every one of
    //    those has resolved — but waiting for them here would block whatever
    //    thread called this, which in the editor is the thread that runs the
    //    frame. The wait becomes a per-frame readiness test instead.
    PendingSourceEject eject;
    eject.SourceAlias = std::string(sourceAlias);
    eject.Guids = guids;
    eject.Outstanding.reserve(pending.size());
    for (const auto& load : pending)
        eject.Outstanding.push_back({load.Guid, load.Completed, load.Future});
    eject.OnDrained = std::move(onDrained);
    eject.Started = std::chrono::steady_clock::now();

    // Nothing genuinely in progress is the common case, and finishing it here
    // keeps that case a single synchronous step for every caller.
    if (IsEjectDrained(eject))
    {
        FinishEject(eject);
        if (eject.OnDrained)
            eject.OnDrained();
        return;
    }

    // Worth a line: from here the source's assets are unavailable and, for a
    // project switch, the switch itself is unfinished until this drains.
    Logger::Log::Info("AssetManager: eject of source '{}' is waiting on {} load(s) still running"
                      " and on any save in progress",
                      eject.SourceAlias, eject.Outstanding.size());
    m_PendingEjects.push_back(std::move(eject));
}

bool AssetManager::IsEjectPendingForSource(std::string_view normalizedAlias) const
{
    return std::any_of(m_PendingEjects.begin(), m_PendingEjects.end(),
                       [normalizedAlias](const PendingSourceEject& eject)
                       { return eject.SourceAlias == normalizedAlias; });
}

bool AssetManager::IsEjectDrained(const PendingSourceEject& eject) const
{
    for (const auto& load : eject.Outstanding)
    {
        if (load.Future.valid() && load.Future.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return false;
    }
    // The registry's own barrier: unregistering or rebinding a source destroys
    // objects an in-flight save holds raw pointers to, so neither may run while
    // one is writing. The registry enforces that by waiting; this thread runs
    // the frame and must not, so the eject waits here instead and the registry's
    // wait finds nothing to wait for.
    return !m_Registry.IsSourceFlushInProgress(eject.SourceAlias);
}

void AssetManager::FinishEject(const PendingSourceEject& eject)
{
    const std::vector<GUID>& guids = eject.Guids;

    // 3b. Remove the entries this eject recorded that their own callbacks did
    //     not already erase — and only those. A later load of the same GUID is
    //     a different generation with its own waiters; erasing it here would
    //     drop those waiters and strand its result.
    {
        std::lock_guard<std::mutex> lk(m_InFlightMutex);
        for (const auto& load : eject.Outstanding)
        {
            auto it = m_InFlight.find(load.Guid);
            if (it != m_InFlight.end() && it->second.Completed == load.Completed)
                m_InFlight.erase(it);
        }
    }

    // 4. Remove from m_LoadedAssets, with the assets each one published. The instances are
    //    released after the lock.
    Vector<SharedPtr<Asset>> erased;
    {
        std::unique_lock<std::shared_mutex> lk(m_LoadedAssetsMutex);
        for (const auto& guid : guids)
        {
            const auto it = m_LoadedAssets.find(guid);
            if (it == m_LoadedAssets.end())
                continue;
            SharedPtr<Asset> instance = std::move(it->second.Instance);
            m_LoadedAssets.erase(it);
            if (!instance)
                continue;
            for (SharedPtr<Asset>& published : ErasePublishedAssetsLocked(*instance))
                erased.push_back(std::move(published));
            erased.push_back(std::move(instance));
        }
    }

    // 5. Remove from m_SuppressedLoads.
    {
        std::lock_guard<std::mutex> lk(m_SuppressedLoadMutex);
        for (const auto& guid : guids)
            m_SuppressedLoads.erase(guid);
    }

    // 6. Remove from m_PendingReloads and m_PendingPathSyncs.
    {
        std::lock_guard<std::mutex> lk(m_ReloadMutex);
        for (const auto& guid : guids)
        {
            m_PendingReloads.erase(guid);
            m_PendingPathSyncs.erase(guid);
        }
        if (m_PendingPathSyncs.empty())
            m_HasPendingPathSyncs.store(false, std::memory_order_release);
    }

    // 7. Dispatch AssetDestroyed events (no lock held).
    for (const auto& guid : guids)
    {
        m_EventDispatcher.DispatchEvent(AssetEvent(AssetEventType::AssetDestroyed, guid, AssetType::Unknown, {}, String{}));
    }
}

void AssetManager::DrainPendingEjects()
{
    for (size_t i = 0; i < m_PendingEjects.size();)
    {
        if (!IsEjectDrained(m_PendingEjects[i]))
        {
            ReportStalledEject(m_PendingEjects[i]);
            ++i;
            continue;
        }
        // Move out and erase BEFORE the continuation runs: it re-enters this
        // manager (registering sources, starting loads, starting another
        // eject) and must not observe or invalidate the vector being walked.
        PendingSourceEject eject = std::move(m_PendingEjects[i]);
        m_PendingEjects.erase(m_PendingEjects.begin() + static_cast<std::ptrdiff_t>(i));
        FinishEject(eject);
        if (eject.OnDrained)
            eject.OnDrained();
    }
}

void AssetManager::ReportStalledEject(PendingSourceEject& eject)
{
    if (eject.Warned || std::chrono::steady_clock::now() - eject.Started < kEjectStallWarningDelay)
        return;
    eject.Warned = true;

    std::string outstanding;
    size_t named = 0;
    for (const auto& load : eject.Outstanding)
    {
        if (load.Future.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
            continue;
        if (named++ >= kMaxNamedStalledLoads)
            break;
        if (!outstanding.empty())
            outstanding += ", ";
        outstanding += load.Guid.ToString();
    }
    if (outstanding.empty())
    {
        Logger::Log::Warning(
            "AssetManager: ejecting source '{}' has waited {}s for its store to finish saving; "
            "the source stays mounted until it does",
            eject.SourceAlias,
            std::chrono::duration_cast<std::chrono::seconds>(kEjectStallWarningDelay).count());
        return;
    }
    Logger::Log::Warning(
        "AssetManager: ejecting source '{}' has waited {}s for loads that have not completed ({}); "
        "the source stays mounted until they do",
        eject.SourceAlias,
        std::chrono::duration_cast<std::chrono::seconds>(kEjectStallWarningDelay).count(), outstanding);
}

// ------------------------------------------------------------------
// BeginRebindSource
// ------------------------------------------------------------------

bool AssetManager::BeginRebindSource(std::string_view sourceAlias, const SourceRebindDesc& desc,
                                    Function<void(bool)> onRebound)
{
    if (!m_Initialized)
        return false;

    const std::string normalizedAlias = NormalizeAssetSourceAlias(sourceAlias);
    if (normalizedAlias.empty())
        return false;

    // Reject before anything changes: an unknown alias or an unusable root is
    // the caller's mistake, not a state the eject should be started for.
    const auto it = std::find_if(m_AssetSources.begin(), m_AssetSources.end(),
                                 [&normalizedAlias](const RegisteredAssetSource& entry)
                                 { return entry.Desc.Alias == normalizedAlias; });
    if (it == m_AssetSources.end())
    {
        Logger::Log::Error("AssetManager::BeginRebindSource: unknown alias '{}'", normalizedAlias);
        return false;
    }

    std::error_code ec;
    if (desc.NewRoot.empty() || !std::filesystem::exists(desc.NewRoot, ec) || !std::filesystem::is_directory(desc.NewRoot, ec))
    {
        Logger::Log::Error("AssetManager::BeginRebindSource: invalid new root '{}'", PathToUtf8(desc.NewRoot));
        return false;
    }

    if (IsEjectPendingForSource(normalizedAlias))
    {
        Logger::Log::Error("AssetManager::BeginRebindSource: an eject of source '{}' is still pending;"
                           " wait for the first one to complete",
                           normalizedAlias);
        return false;
    }

    BeginEjectAssetsForSource(normalizedAlias,
                              [this, normalizedAlias, desc, onRebound = std::move(onRebound)]()
                              {
                                  const bool ok = CompleteRebindSource(normalizedAlias, desc);
                                  if (onRebound)
                                      onRebound(ok);
                              });
    return true;
}

bool AssetManager::CompleteRebindSource(const std::string& normalizedAlias, const SourceRebindDesc& desc)
{
    const auto it = std::find_if(m_AssetSources.begin(), m_AssetSources.end(),
                                 [&normalizedAlias](const RegisteredAssetSource& entry)
                                 { return entry.Desc.Alias == normalizedAlias; });
    if (it == m_AssetSources.end())
    {
        Logger::Log::Error("AssetManager: source '{}' disappeared while its assets were ejected",
                           normalizedAlias);
        return false;
    }
    const std::filesystem::path oldRoot = it->Desc.Root;

    // Build new descriptor for the registry.
    AssetSourceDesc newDesc = it->Desc;
    newDesc.Root = desc.NewRoot;
    if (!desc.AuthoritativeDbFile.empty())
        newDesc.AuthoritativeDbFile = desc.AuthoritativeDbFile;
    if (!desc.CacheRoot.empty())
        newDesc.CacheRoot = desc.CacheRoot;

    // Delegate to registry (closes old store, loads new store, reconciles, populates, scans).
    if (!m_Registry.RebindSource(normalizedAlias, newDesc))
    {
        Logger::Log::Error("AssetManager: registry rebind failed for '{}'", normalizedAlias);
        return false;
    }

    // Swap the file watcher. A source mounted with RegisterFileWatcher=false gets none.
    it->WatchSubscription.reset();
    if (it->Desc.RegisterFileWatcher)
    {
        FilePattern pattern(desc.NewRoot, ".*", {}, true);
        auto& service = FileWatchingService::GetInstance();
        it->WatchSubscription.emplace(service.Subscribe(pattern, [this, alias = normalizedAlias](const FileChangeEvent& event)
                                                        { OnWatchedFileChanged(event, alias); }));
    }

    // Update local descriptor.
    {
        std::unique_lock<std::shared_mutex> lock(m_AssetSourcesMutex);
        it->Desc.Root = desc.NewRoot;
        if (!desc.AuthoritativeDbFile.empty())
            it->Desc.AuthoritativeDbFile = desc.AuthoritativeDbFile;
        if (!desc.CacheRoot.empty())
            it->Desc.CacheRoot = desc.CacheRoot;
    }
    m_SourceSetVersion.fetch_add(1, std::memory_order_release);
    InvalidateResolveMemo();

    Logger::Log::Info("AssetManager: remounted source '{}' from '{}' to '{}'",
                      normalizedAlias,
                      PathToUtf8(oldRoot),
                      PathToUtf8(it->Desc.Root));
    return true;
}

// ------------------------------------------------------------------
// Resolution APIs
// ------------------------------------------------------------------

std::filesystem::path AssetManager::ResolveAssetPath(const std::filesystem::path& assetPath) const
{
    if (assetPath.empty())
        return {};
    if (assetPath.is_absolute())
        return assetPath;

    // Only implicit paths enter the memo. A hit needs neither prefix parsing nor a UTF-8 copy.
    uint64_t memoGeneration = 0;
    {
        std::shared_lock<std::shared_mutex> lk(m_ResolveMemoMutex);
        auto it = m_ResolveMemo.find(assetPath);
        if (it != m_ResolveMemo.end())
            return it->second;
        memoGeneration = m_ResolveMemoGeneration;
    }
    // A memo hit is never refused: a refused path is not memoized.
    if (AssetPathSyntax::WarnIfColonAfterPrefix(assetPath))
        return {};

    std::string prefixedAlias;
    std::filesystem::path prefixedRelativeAssetPath;
    if (TrySplitAssetSourcePrefix(assetPath, prefixedAlias, prefixedRelativeAssetPath))
    {
        return ResolveAssetPath(prefixedRelativeAssetPath, prefixedAlias);
    }

    const std::filesystem::path normalizedRelativeAssetPath = NormalizeRelativeAssetPath(assetPath);

    // The registry resolves it: the project root first, then the registered sources
    // by priority. Files and read-only manifest identities are memoized; a not-found fallback must keep
    // re-probing so a file created later resolves correctly even when no
    // watcher event reaches us.
    // An invalidation during the resolve can remove the source of the answer: then do not store it.
    const auto memoize = [this, &assetPath, memoGeneration](const std::filesystem::path& resolved)
    {
        std::unique_lock<std::shared_mutex> lk(m_ResolveMemoMutex);
        if (m_ResolveMemoGeneration == memoGeneration)
            m_ResolveMemo[assetPath] = resolved;
    };

    const std::filesystem::path resolved = m_Registry.ResolveRelativeAssetPath(normalizedRelativeAssetPath);
    if (!resolved.empty())
    {
        memoize(resolved);
        return resolved;
    }
    return (GetAssetRoot() / normalizedRelativeAssetPath).lexically_normal();
}

void AssetManager::InvalidateResolveMemo()
{
    std::unique_lock<std::shared_mutex> lk(m_ResolveMemoMutex);
    m_ResolveMemo.clear();
    ++m_ResolveMemoGeneration;
}

std::filesystem::path AssetManager::ResolveAssetPathInSource(
    const std::filesystem::path& normalizedRelativeAssetPath, const std::string& normalizedAlias) const
{
    if (normalizedAlias == kAssetSourceAliasProject)
        return (GetAssetRoot() / normalizedRelativeAssetPath).lexically_normal();

    std::shared_lock<std::shared_mutex> lock(m_AssetSourcesMutex);
    for (const auto& source : m_AssetSources)
    {
        if (source.Desc.Alias == normalizedAlias)
            return (source.Desc.Root / normalizedRelativeAssetPath).lexically_normal();
    }
    return {};
}

std::filesystem::path AssetManager::ResolveAssetPath(const std::filesystem::path& assetPath,
                                                     std::string_view sourceAlias) const
{
    if (assetPath.empty())
        return {};
    if (assetPath.is_absolute())
        return assetPath;
    if (AssetPathSyntax::WarnIfColonAfterPrefix(assetPath))
        return {};
    const std::string normalizedAlias = NormalizeAssetSourceAlias(sourceAlias);
    if (normalizedAlias.empty())
    {
        Logger::Log::Warning("AssetManager: explicit ResolveAssetPath called with empty source alias");
        return {};
    }
    if (!IsValidAssetSourceAlias(normalizedAlias))
    {
        Logger::Log::Warning("AssetManager: explicit ResolveAssetPath called with invalid source alias '{}'",
                             std::string(sourceAlias));
        return {};
    }

    std::filesystem::path resolved =
        ResolveAssetPathInSource(NormalizeRelativeAssetPath(assetPath), normalizedAlias);
    if (!resolved.empty())
        return resolved;

    // Once per alias: explicit-alias resolution sits on per-frame paths
    // (shader lookups), so an unregistered alias must not flood the log.
    bool firstMiss = false;
    {
        std::lock_guard<std::mutex> lock(m_UnknownAliasWarnMutex);
        firstMiss = m_UnknownAliasesWarned.insert(normalizedAlias).second;
    }
    if (firstMiss)
    {
        Logger::Log::Warning("AssetManager: unknown asset source alias '{}' for '{}' "
                             "(further misses for this alias are not logged)",
                             normalizedAlias,
                             PathToUtf8(assetPath));
    }
    return {};
}

std::filesystem::path AssetManager::ResolveAssetPathPreferringSource(const std::filesystem::path& assetPath,
                                                                     std::string_view sourceAlias,
                                                                     AssetPathKind candidateKind) const
{
    if (assetPath.empty())
        return {};
    if (assetPath.is_absolute())
        return assetPath;
    if (AssetPathSyntax::WarnIfColonAfterPrefix(assetPath))
        return {};

    const std::string normalizedAlias = NormalizeAssetSourceAlias(sourceAlias);
    if (!normalizedAlias.empty() && IsValidAssetSourceAlias(normalizedAlias))
    {
        const std::filesystem::path preferred =
            ResolveAssetPathInSource(NormalizeRelativeAssetPath(assetPath), normalizedAlias);
        if (!preferred.empty())
        {
            const bool present = candidateKind == AssetPathKind::Directory
                                     ? FileSystem::ContentOrDiskHasFolder(preferred)
                                     : m_Registry.IsAssetPathAvailable(preferred);
            if (present)
                return preferred;
        }
    }

    return ResolveAssetPath(assetPath);
}

std::filesystem::path AssetManager::ResolveAssetPathFromReference(
    const std::filesystem::path& assetPath, const std::filesystem::path& referrerAssetPath) const
{
    if (assetPath.empty())
        return {};
    if (assetPath.is_absolute())
        return assetPath;

    // A source prefix names the source, and the path stays inside the root of that source.
    std::string prefixedAlias;
    std::filesystem::path prefixedPath;
    if (TrySplitAssetSourcePrefix(assetPath, prefixedAlias, prefixedPath))
    {
        const std::filesystem::path inSource = NormalizeRelativeAssetPath(prefixedPath).lexically_normal();
        if (!inSource.empty() && *inSource.begin() == "..")
        {
            Logger::Log::Warning("AssetManager: '{}' names '{}', which walks out of the root of source '{}', so it "
                                 "is not read. Write a path inside that source, as '{}:<path from its root>'.",
                                 PathToUtf8(referrerAssetPath), PathToUtf8(assetPath), prefixedAlias, prefixedAlias);
            return {};
        }
        return ResolveAssetPath(prefixedPath, prefixedAlias);
    }

    std::string referrerAlias = m_Registry.GetAssetSourceOwnerAlias(referrerAssetPath);
    if (referrerAlias.empty())
        referrerAlias = GetSourceAliasForPath(referrerAssetPath);

    // A referrer under no registered source yields no alias, which the
    // preferring resolve reads as "nothing to prefer" — the same fallthrough
    // as a referrer whose own source simply lacks the file.
    return ResolveAssetPathPreferringSource(assetPath, referrerAlias, AssetPathKind::AnyEntry);
}

GUID AssetManager::ResolveAssetGuid(const std::filesystem::path& assetPath)
{
    if (!assetPath.empty() && assetPath.is_relative())
    {
        // Borrow the path for a read-only lookup. Read the current GUID from the registry after
        // remaps and release the memo lock before any file resolution or registration.
        std::shared_lock<std::shared_mutex> lk(m_ResolveMemoMutex);
        const auto it = m_ResolveMemo.find(assetPath);
        if (it != m_ResolveMemo.end())
        {
            const GUID registered = m_Registry.FindRegisteredGuid(it->second);
            if (!registered.IsNull())
                return registered;
        }
    }

    const std::filesystem::path resolvedAssetPath = ResolveAssetPath(assetPath);
    if (resolvedAssetPath.empty())
        return GUID::Null();

    if (const GUID registered = m_Registry.GetAssetGUID(resolvedAssetPath); !registered.IsNull())
        return registered;
    (void)m_Registry.RegisterAsset(resolvedAssetPath);
    return m_Registry.GetAssetGUID(resolvedAssetPath);
}

GUID AssetManager::ResolveAssetGuid(const std::filesystem::path& assetPath, std::string_view sourceAlias)
{
    const std::filesystem::path resolvedAssetPath = ResolveAssetPath(assetPath, sourceAlias);
    if (resolvedAssetPath.empty())
        return GUID::Null();

    // Use the source-aware overload so that when project and editor share the
    // same root, the asset gets the correct derived-identity GUID for the
    // requested source rather than the project's stored GUID.
    const std::string normalizedAlias = NormalizeAssetSourceAlias(sourceAlias);
    (void)m_Registry.RegisterAsset(resolvedAssetPath, normalizedAlias);
    return m_Registry.GetAssetGUID(resolvedAssetPath);
}

GUID AssetManager::ResolveAssetGuidFromReference(const std::filesystem::path& assetPath,
                                                 const std::filesystem::path& referrerAssetPath)
{
    const std::filesystem::path resolvedAssetPath = ResolveAssetPathFromReference(assetPath, referrerAssetPath);
    if (resolvedAssetPath.empty())
        return GUID::Null();

    // Prefer explicit source ownership of the referrer when available.
    std::string preferredAlias = m_Registry.GetAssetSourceOwnerAlias(referrerAssetPath);
    if (preferredAlias.empty())
        preferredAlias = GetSourceAliasForPath(referrerAssetPath);
    if (preferredAlias.empty())
        preferredAlias = GetSourceAliasForPath(resolvedAssetPath);

    if (!preferredAlias.empty())
    {
        (void)m_Registry.RegisterAsset(resolvedAssetPath, preferredAlias);
    }
    else if (!m_Registry.IsAssetRegistered(resolvedAssetPath))
    {
        (void)m_Registry.RegisterAsset(resolvedAssetPath);
    }

    return m_Registry.GetAssetGUID(resolvedAssetPath);
}

void AssetManager::ReportAssetNotInBuild(std::string_view assetId)
{
    // Outside a packaged game no string is made.
    if (!m_ContentIsPackaged)
        return;
    WarnNotInBuildOnce(NotInBuildId(std::in_place_type<std::string>, assetId));
}

void AssetManager::WarnNotInBuildOnce(const NotInBuildId& id)
{
    const GUID* guid = std::get_if<GUID>(&id);
    if (!m_ContentIsPackaged || (guid && guid->IsNull()))
        return;
    {
        std::lock_guard<std::mutex> lock(m_NotInBuildWarnMutex);
        // Find first: the set's insert stores the value before it looks for a duplicate.
        if (m_NotInBuildWarned.contains(id))
            return;
        m_NotInBuildWarned.insert(id);
    }
    const std::string text = guid ? std::string(guid->ToString()) : std::get<std::string>(id);
    Logger::Log::Warning("asset {} is not in this build: reference it from a scene or material in the build, "
                         "or list it under runtimeAssets in the package's package.json",
                         text);
}

AssetFuture AssetManager::LoadAssetAsync(const GUID& requestedGuid, AssetLoadPriority priority)
{
    const GUID guid = m_Registry.ResolveRecordGuid(requestedGuid);

    // Fast path: already loaded. Point lookups of m_LoadedAssets go through
    // GetLoadedAsset so the map lock stays inside it and can never span the
    // handle/future construction that follows.
    if (SharedPtr<Asset> cached = GetLoadedAsset(guid, true))
    {
        std::promise<SharedPtr<Asset>> p;
        p.set_value(std::move(cached));
        return CreateEnhancedFuture(p.get_future().share(), guid);
    }

    // Short-circuit if this GUID already failed or is unsupported.
    if (IsLoadSuppressed(guid))
    {
        std::promise<SharedPtr<Asset>> p;
        p.set_value(nullptr);
        return CreateEnhancedFuture(p.get_future().share(), guid);
    }

    // Dedupe: join or create a new in-flight entry
    std::shared_future<SharedPtr<Asset>> sharedFut;
    std::shared_ptr<std::atomic<bool>> load;
    std::shared_ptr<std::atomic<bool>> raisedLoad;
    bool created = false;
    {
        std::lock_guard<std::mutex> inflightLock(m_InFlightMutex);
        auto it = m_InFlight.find(guid);
        if (it != m_InFlight.end())
        {
            if (RaiseLoadPriority(*it->second.Priority, priority))
                raisedLoad = it->second.CancelRequested;
            it->second.Transient = false;
            sharedFut = it->second.Future;
            load = it->second.CancelRequested;
        }
        else
        {
            // Create new in-flight entry
            InFlightEntry entry;
            {
                auto pair = MakeSharedPromise<SharedPtr<Asset>>();
                entry.Promise = pair.first;
                entry.Future = pair.second;
            }
            entry.Priority->store(priority, std::memory_order_relaxed);
            entry.Completed = std::make_shared<std::atomic<bool>>(false);
            entry.CancelRequested = std::make_shared<std::atomic<bool>>(false);
            sharedFut = entry.Future;
            load = entry.CancelRequested;
            m_InFlight.emplace(guid, std::move(entry));
            created = true;
        }
    }
    if (raisedLoad && m_IOService)
        m_IOService->RequeueRaisedLoad(raisedLoad);

    // If we just created it, submit the actual load now
    if (created)
    {
        AssetMetadata metadata{};
        if (!m_Registry.TryGetAssetMetadata(guid, metadata))
        {
            WarnNotInBuildOnce(guid);
            // Fail + erase the entry, firing any dedupe joiner's callbacks.
            ResolveAndEraseInFlight(guid, nullptr);
            std::promise<SharedPtr<Asset>> p;
            p.set_value(nullptr);
            return CreateEnhancedFuture(p.get_future().share(), guid);
        }

        // Avoid building a full pipeline when we know the asset cannot be created.
        // This commonly happens for unknown file types that are still tracked by the AssetDatabase.
        String unsupportedReason;
        if (!IsAssetSupportedForLoad(metadata, &unsupportedReason))
        {
            MarkLoadSuppressed(guid, metadata, unsupportedReason);
            ResolveAndEraseInFlight(guid, nullptr);

            std::promise<SharedPtr<Asset>> p;
            p.set_value(nullptr);
            return CreateEnhancedFuture(p.get_future().share(), guid);
        }

        std::shared_ptr<const std::atomic<AssetLoadPriority>> loadPriority;
        std::shared_ptr<std::promise<SharedPtr<Asset>>> promise;
        std::shared_ptr<std::atomic<bool>> doneFlag;
        std::shared_ptr<std::atomic<bool>> cancelFlag;
        {
            std::lock_guard<std::mutex> inflightLock(m_InFlightMutex);
            auto& e = m_InFlight[guid];
            e.File = metadata.Path;
            loadPriority = e.Priority;
            promise = e.Promise;
            doneFlag = e.Completed;
            cancelFlag = e.CancelRequested;
        }

        if (m_JobSystem)
        {
            SubmitInFlightLoad(metadata, loadPriority, promise, doneFlag, cancelFlag);
        }
        else
        {
            // No job system: run the load synchronously and fulfill the promise
            // immediately (no extra thread)
            SharedPtr<Asset> result;
            try
            {
                result = LoadAssetSynchronous(metadata).get();
            }
            catch (...)
            {
                result = nullptr;
            }
            if (!result)
            {
                MarkLoadFailed(guid);
            }
            // Resolve + erase the entry (firing any dedupe joiner's callbacks);
            // uses the entry's own promise/Completed (same shared_ptrs grabbed above).
            ResolveAndEraseInFlight(guid, result);
        }
    }

    // Return an enhanced future for callers without scheduling a JobSystem worker
    // that blocks on completion. Blocking the same worker pool that the asset
    // pipeline uses can deadlock small pools (common in unit tests).
    return CreateEnhancedFuture(sharedFut, guid, std::move(load));
}

AssetLoadHandle AssetManager::LoadAsset(const GUID& guid,
                                              AssetLoadResultCallback callback,
                                              AssetLoadPriority priority)
{
    AssetLoadRequest request(guid, std::move(callback), priority);
    return LoadAsset(request);
}

AssetLoadHandle AssetManager::LoadAsset(const std::filesystem::path& assetPath,
                                              AssetLoadResultCallback callback,
                                              AssetLoadPriority priority)
{
    const GUID guid = ResolveAssetGuid(assetPath);
    if (guid.IsNull())
    {
        ReportAssetNotInBuild(PathToUtf8(assetPath));
        if (callback)
        {
            callback(Result<SharedPtr<Asset>, AssetError>(AssetError::Missing));
        }
        return {};
    }
    return LoadAsset(guid, std::move(callback), priority);
}

AssetLoadHandle AssetManager::LoadAsset(const std::filesystem::path& assetPath,
                                              std::string_view sourceAlias,
                                              AssetLoadResultCallback callback,
                                              AssetLoadPriority priority)
{
    const GUID guid = ResolveAssetGuid(assetPath, sourceAlias);
    if (guid.IsNull())
    {
        ReportAssetNotInBuild(PathToUtf8(assetPath));
        if (callback)
        {
            callback(Result<SharedPtr<Asset>, AssetError>(AssetError::Missing));
        }
        return {};
    }
    return LoadAsset(guid, std::move(callback), priority);
}

AssetLoadHandle AssetManager::LoadAsset(const AssetLoadRequest& request)
{
    const GUID guid = m_Registry.ResolveRecordGuid(request.AssetGuid);

    // Fast path: already loaded. The lookup owns the map lock and releases it
    // before CreateLoadHandle runs: that path re-reads the map (GetLoadedAsset)
    // and invokes the caller's callback, and m_LoadedAssetsMutex must be held
    // across neither. std::shared_mutex is not recursive (a nested shared
    // acquire is UB) and SRW locks are writer-priority, so a second shared
    // acquire behind a decode thread queued for exclusive in RegisterLoadedAsset
    // never clears. Firing the callback outside the lock also matches the
    // completion path (FirePendingLoadCallbacks), so a callback behaves the same
    // whether or not the asset was already cached.
    if (SharedPtr<Asset> cached = GetLoadedAsset(guid, request.Residency == AssetResidency::Pinned))
    {
        // Provide a ready shared_future
        std::promise<SharedPtr<Asset>> p;
        p.set_value(std::move(cached));
        return CreateLoadHandle(guid, request.OnComplete, p.get_future().share());
    }

    // Short-circuit if this GUID already failed or is unsupported.
    if (IsLoadSuppressed(guid))
    {
        std::promise<SharedPtr<Asset>> p;
        p.set_value(nullptr);
        return CreateLoadHandle(guid, request.OnComplete, p.get_future().share());
    }

    // Dedupe: join or create a new in-flight entry
    std::shared_future<SharedPtr<Asset>> sharedFut;
    std::shared_ptr<std::atomic<bool>> raisedLoad;
    bool created = false;
    {
        std::lock_guard<std::mutex> inflightLock(m_InFlightMutex);
        auto it = m_InFlight.find(guid);
        if (it != m_InFlight.end())
        {
            if (RaiseLoadPriority(*it->second.Priority, request.Priority))
                raisedLoad = it->second.CancelRequested;
            if (request.Residency == AssetResidency::Pinned)
                it->second.Transient = false;
            sharedFut = it->second.Future;
        }
        else
        {
            InFlightEntry entry;
            {
                auto pair = MakeSharedPromise<SharedPtr<Asset>>();
                entry.Promise = pair.first;
                entry.Future = pair.second;
            }
            entry.Priority->store(request.Priority, std::memory_order_relaxed);
            entry.Completed = std::make_shared<std::atomic<bool>>(false);
            entry.CancelRequested = std::make_shared<std::atomic<bool>>(false);
            entry.Transient = request.Residency == AssetResidency::Transient;
            sharedFut = entry.Future;
            m_InFlight.emplace(guid, std::move(entry));
            created = true;
        }
    }
    if (raisedLoad && m_IOService)
        m_IOService->RequeueRaisedLoad(raisedLoad);

    // If we created the entry, kick off the actual load
    if (created)
    {
        AssetMetadata metadata{};
        if (!m_Registry.TryGetAssetMetadata(guid, metadata))
        {
            WarnNotInBuildOnce(guid);
            // Fail + erase the entry, firing any dedupe joiner's callbacks.
            ResolveAndEraseInFlight(guid, nullptr);
            // Return handle with a ready future for error
            std::promise<SharedPtr<Asset>> p;
            p.set_value(nullptr);
            return CreateLoadHandle(guid, request.OnComplete, p.get_future().share());
        }

        // Avoid building a full pipeline when we know the asset cannot be created.
        String unsupportedReason;
        if (!IsAssetSupportedForLoad(metadata, &unsupportedReason))
        {
            MarkLoadSuppressed(guid, metadata, unsupportedReason);
            ResolveAndEraseInFlight(guid, nullptr);

            std::promise<SharedPtr<Asset>> p;
            p.set_value(nullptr);
            return CreateLoadHandle(guid, request.OnComplete, p.get_future().share());
        }

        std::shared_ptr<const std::atomic<AssetLoadPriority>> loadPriority;
        std::shared_ptr<std::promise<SharedPtr<Asset>>> promise;
        std::shared_ptr<std::atomic<bool>> doneFlag;
        std::shared_ptr<std::atomic<bool>> cancelFlag;
        {
            std::lock_guard<std::mutex> inflightLock(m_InFlightMutex);
            auto& e = m_InFlight[guid];
            e.File = metadata.Path;
            loadPriority = e.Priority;
            promise = e.Promise;
            doneFlag = e.Completed;
            cancelFlag = e.CancelRequested;
        }

        if (m_JobSystem)
        {
            SubmitInFlightLoad(metadata, loadPriority, promise, doneFlag, cancelFlag);
        }
        else
        {
            // No job system: run the load synchronously and fulfill the promise
            // immediately (no extra thread)
            SharedPtr<Asset> result;
            try
            {
                result = LoadAssetSynchronous(metadata).get();
            }
            catch (...)
            {
                result = nullptr;
            }
            if (!result)
            {
                MarkLoadFailed(guid);
            }
            // Resolve + erase the entry (firing any dedupe joiner's callbacks);
            // uses the entry's own promise/Completed (same shared_ptrs grabbed above).
            ResolveAndEraseInFlight(guid, result);
        }
    }

    // Return a handle that shares the same future and wires the callback appropriately
    return CreateLoadHandle(guid, request.OnComplete, sharedFut);
}

void AssetManager::UnloadAsset(const GUID& guid)
{
    // An in-flight load of this GUID is moot once the caller decided to
    // unload: withdraw it (queued work dies, waiters resolve with nullptr,
    // no suppression is recorded).
    CancelInFlightLoad(guid);
    UnregisterLoadedAsset(guid);
}

bool AssetManager::ReleaseTransientAsset(const GUID& requestedGuid)
{
    const GUID guid = m_Registry.ResolveRecordGuid(requestedGuid);
    // A reload in flight still adopts its payload into this instance.
    if (IsReloadInFlight(guid))
        return false;
    SharedPtr<Asset> released;
    Vector<SharedPtr<Asset>> published;
    {
        // The exclusive lock orders this check after every GetAsset that
        // pinned the asset.
        std::unique_lock<std::shared_mutex> lock(m_LoadedAssetsMutex);
        auto it = m_LoadedAssets.find(guid);
        if (it == m_LoadedAssets.end() || !it->second.Transient.load())
            return false;
        released = std::move(it->second.Instance);
        m_LoadedAssets.erase(it);
        published = ErasePublishedAssetsLocked(*released);
    }

    AnnounceDroppedAsset(guid, std::move(released), std::move(published), true);
    return true;
}

SharedPtr<Asset> AssetManager::GetAsset(const GUID& requestedGuid) const
{
    const GUID guid = m_Registry.ResolveRecordGuid(requestedGuid);
    AssetDbProfiler::LockScope profileLock(AssetDbProfiler::IsOnMainThread()
        ? AssetDbProfiler::Bucket::LockLoadedAssetsMain
        : AssetDbProfiler::Bucket::LockLoadedAssetsWorker);
    std::shared_lock<std::shared_mutex> lock(m_LoadedAssetsMutex);
    profileLock.OnAcquired();
    auto it = m_LoadedAssets.find(guid);
    if (it == m_LoadedAssets.end())
        return nullptr;
    it->second.Pin();
    return it->second.Instance;
}

AssetRequestResult AssetManager::GetAssetOrRequestLoad(const GUID& requestedGuid, AssetLoadPriority priority)
{
    // The manager keeps a loaded asset and its failure under the GUID that holds its record.
    const GUID guid = m_Registry.ResolveRecordGuid(requestedGuid);
    if (SharedPtr<Asset> resident = GetAsset(guid))
        return {std::move(resident), AssetRequestState::Resident};
    // A frame system asks every frame. An id that cannot load gets its answer from
    // the failure record or the registry: no future, no in-flight entry, no heap request.
    if (IsLoadSuppressed(guid))
        return {nullptr, AssetRequestState::CannotLoad};
    // The registry's answer for LoadAssetAsync's metadata lookup, with no copy.
    if (!m_Registry.HasAssetMetadata(guid))
    {
        WarnNotInBuildOnce(guid);
        return {nullptr, AssetRequestState::CannotLoad};
    }
    (void)LoadAssetAsync(guid, priority);
    return {nullptr, AssetRequestState::Loading};
}

bool AssetManager::IsAssetLoaded(const GUID& requestedGuid) const
{
    const GUID guid = m_Registry.ResolveRecordGuid(requestedGuid);
    AssetDbProfiler::LockScope profileLock(AssetDbProfiler::IsOnMainThread()
        ? AssetDbProfiler::Bucket::LockLoadedAssetsMain
        : AssetDbProfiler::Bucket::LockLoadedAssetsWorker);
    std::shared_lock<std::shared_mutex> lock(m_LoadedAssetsMutex);
    profileLock.OnAcquired();
    return m_LoadedAssets.find(guid) != m_LoadedAssets.end();
}

void AssetManager::SetHotReloadEnabled(bool enabled)
{
    m_HotReloadEnabled = enabled;
    // File watching is provided by FileWatchingService. We keep the subscription active
    // and only toggle whether change events schedule reloads of loaded assets.
    Logger::Log::Info("Asset hot reloading {}", enabled ? "enabled" : "disabled");
}

AssetManager::MemoryStats AssetManager::RecalculateMemoryStats() const
{
    MemoryStats stats{};
    std::shared_lock<std::shared_mutex> lock(m_LoadedAssetsMutex);

    stats.LoadedAssetCount = m_LoadedAssets.size();
    stats.TotalMemoryUsed = 0;
    stats.LastUpdated = std::chrono::steady_clock::now();

    // Calculate actual memory usage from loaded assets
    for (const auto& [guid, entry] : m_LoadedAssets)
    {
        const auto& asset = entry.Instance;
        if (asset)
        {
            uint64 assetMemory = asset->GetMemoryUsage();
            stats.TotalMemoryUsed += assetMemory;

            // Track by asset type
            AssetType type = asset->GetType();
            stats.MemoryByType[type] += assetMemory;
            ++stats.CountByType[type];
        }
    }

    return stats;
}

SharedPtr<Asset> AssetManager::CreateAsset(const AssetMetadata& metadata)
{
    // First try to use asset type registry for direct creation
    auto& typeRegistry = m_Registry.GetTypeRegistry();
    AssetType resolvedType = metadata.Type;
    if (resolvedType == AssetType::Unknown)
    {
        resolvedType = typeRegistry.GetAssetTypeFromExtension(metadata.Extension);
    }

    if (resolvedType != AssetType::Unknown && typeRegistry.IsAssetTypeRegistered(resolvedType))
    {
        AssetMetadata md = metadata;
        md.Type = resolvedType;
        SharedPtr<Asset> asset;
        String failureReason = "factory returned null";
        try
        {
            asset = typeRegistry.CreateAsset(md);
        }
        catch (const std::exception& e)
        {
            failureReason = e.what();
        }
        catch (...)
        {
            failureReason = "factory threw a non-standard exception";
        }

        if (asset)
        {
            Logger::Log::Debug("Created asset using asset type registry: {}", metadata.Name);
            asset->SetName(metadata.Name);
            return asset;
        }
        Logger::Log::Warning("Asset type registry failed to create asset: {} (type: {}): {}",
                             metadata.Name, AssetTypeToString(resolvedType), failureReason);
    }

    // Fallback to parser registry for backward compatibility
    AssetParseResult result = m_ParserRegistry.ParseAsset(metadata, *this);

    if (result.Success && result.ParsedAsset)
    {
        Logger::Log::Debug("Created asset using parser registry: {}", metadata.Name);
        result.ParsedAsset->SetName(metadata.Name);
        return result.ParsedAsset;
    }

    // Log detailed error information
    Logger::Log::Error("Failed to create asset: {} - Type: {}, Extension: {}, Error: {}",
                       metadata.Name, AssetTypeToString(metadata.Type), metadata.Extension, result.ErrorMessage);

    return nullptr;
}

void AssetManager::OnWatchedFileChanged(const FileChangeEvent& event, std::string_view sourceAliasHint)
{
    // A change that carries a write this process announced has already been delivered by
    // the writer's own report, and applying it again would re-sync the registry, dispatch
    // a second asset-changed event and re-mark the reload for a change nobody made.
    //
    // Only the event types that say "the file has these bytes now" can repeat a write.
    // A Deleted is left alone: the watcher already cancels the one a replace-rename
    // produces, and swallowing a real deletion would strand the asset in the registry.
    const bool carriesContent = event.Type == FileChangeType::Created ||
                                event.Type == FileChangeType::Modified ||
                                event.Type == FileChangeType::Renamed;
    if (carriesContent && m_ExpectedWrites.IsEchoOfOurWrite(event.Path))
    {
        Logger::Log::Debug("Already delivered this write: {}", PathToUtf8(event.Path));
        return;
    }

    ApplyFileChange(event, sourceAliasHint);
}

void AssetManager::ApplyFileChange(const FileChangeEvent& event, std::string_view sourceAliasHint)
{
    Logger::Log::Debug("File changed: {} ({})", PathToUtf8(event.Path), static_cast<int>(event.Type));

    // E4: any watched change may flip which mount a relative path resolves
    // to (create/delete under an overlapping root) — drop the whole memo.
    InvalidateResolveMemo();

    // Version control writes the asset database and the files in one go. The rows say what became of a file, for
    // example that a removed one is at another path now, so they come before the event.
    AnnounceDatabaseFileChange(m_Registry.JoinDatabaseFile());

    const std::string normalizedHint = NormalizeAssetSourceAlias(sourceAliasHint);

    // A source root's ignore file is no asset: its change makes the registry apply the rules again.
    // A rename between it and another file also applies the other file's side: a removal or a create.
    const bool pathIsIgnoreFile = EqualsIgnoreCase(PathToUtf8(event.Path.filename()), ".assetignore");
    const bool oldPathIsIgnoreFile =
        !event.OldPath.empty() && EqualsIgnoreCase(PathToUtf8(event.OldPath.filename()), ".assetignore");
    if (pathIsIgnoreFile || oldPathIsIgnoreFile)
    {
        const bool renamed = event.Type == FileChangeType::Renamed && !event.OldPath.empty();
        if (renamed && !oldPathIsIgnoreFile)
        {
            FileChangeEvent removal = event;
            removal.Type = FileChangeType::Deleted;
            removal.Path = event.OldPath;
            removal.OldPath.clear();
            ApplyFileChange(removal, sourceAliasHint);
        }
        // A rename that only changes the capitals of the name leaves the file in place.
        const bool sameFile =
            oldPathIsIgnoreFile && pathIsIgnoreFile && event.OldPath.parent_path() == event.Path.parent_path();
        if (oldPathIsIgnoreFile && !sameFile)
            ApplyIgnoreFileChange(event.OldPath, AssetRegistry::IgnoreFileEdit::Removed);
        if (pathIsIgnoreFile)
            ApplyIgnoreFileChange(event.Path, event.Type == FileChangeType::Deleted ? AssetRegistry::IgnoreFileEdit::Removed
                                                                                    : AssetRegistry::IgnoreFileEdit::Written);
        if (renamed && !pathIsIgnoreFile)
        {
            FileChangeEvent creation = event;
            creation.Type = FileChangeType::Created;
            creation.OldPath.clear();
            ApplyFileChange(creation, sourceAliasHint);
        }
        return;
    }

    // Skip the authoritative DB and internal/cache files to prevent recursive processing / feedback loops.
    const auto IsIgnoredPath = [](const std::filesystem::path& p) -> bool
    {
        if (p.empty())
            return true;

        // Authoritative DB file (should not be treated as an asset).
        if (p.filename() == "AssetDatabase.assetdb")
            return true;

        // Published stored-identity manifest: lives inside a package's
        // Assets/, written by the explicit publish step — never an asset.
        if (p.filename() == ".assetmanifest")
            return true;

        // Derived/cache folders (best-effort; note that FileWatcher also excludes these).
        std::string s = PathToUtf8(p);
        std::replace(s.begin(), s.end(), '\\', '/');
        if (s.find("/.Cache/") != std::string::npos)
            return true;
        if (s.find("/.MyEngine/") != std::string::npos)
            return true;
        if (s.find("/.Editor/") != std::string::npos)
            return true;

        return false;
    };

    if (IsIgnoredPath(event.Path) || (!event.OldPath.empty() && IsIgnoredPath(event.OldPath)))
    {
        Logger::Log::Debug("Ignoring internal file change: {}", PathToUtf8(event.Path));
        return;
    }

    // Helper: test whether a path currently points to a regular file. Past the 260 characters of a plain Windows
    // path the check takes the extended form.
    auto IsRegularFile = [](const std::filesystem::path& p) -> bool
    {
        if (p.empty())
            return false;
        std::error_code ec;
        std::filesystem::path extended;
        const std::filesystem::path& systemPath = FileSystem::SystemPathOf(p, extended);
        return std::filesystem::exists(systemPath, ec) && std::filesystem::is_regular_file(systemPath, ec);
    };

    // Keep AssetRegistry in sync with on-disk changes on the reporting thread.
    // Marked reloads and off-owner-thread path syncs drain on the owner thread in Update().
    //
    // Ownership handling:
    // - preserve explicit ownership when present (editor/project overlap safety),
    // - avoid assigning ownership in ambiguous overlap cases,
    // - otherwise use source hint or unique root membership when available.
    auto inferRegistrationAlias = [&](const std::filesystem::path& p) -> std::string
    {
        // Explicit ownership always wins.
        std::string ownerAlias = m_Registry.GetAssetSourceOwnerAlias(p);
        if (!ownerAlias.empty())
            return ownerAlias;

        // Determine unique containing source by root membership.
        std::string uniqueAlias;
        int matchCount = 0;
        const auto sources = m_Registry.GetRegisteredSources();
        for (const auto& source : sources)
        {
            if (!PathIsWithinRoot(source.Root, p))
                continue;
            ++matchCount;
            uniqueAlias = source.Alias;
            if (matchCount > 1)
            {
                uniqueAlias.clear();
                break; // ambiguous overlap, avoid assigning new owner
            }
        }
        if (!uniqueAlias.empty())
            return uniqueAlias;

        // Last resort: use watcher hint only when we had no ambiguity signal.
        if (matchCount == 0 && !normalizedHint.empty())
            return normalizedHint;

        return {};
    };

    // A notice does not change the GUID of a registered path. After a rename the record keeps its
    // GUID for the session, and a registration would move it to the GUID the new path derives.
    auto findOrRegisterWithBestAlias = [&](const std::filesystem::path& p) -> GUID
    {
        if (p.empty() || m_Registry.RefuseUnusedTwin(p))
            return GUID::Null();
        if (const GUID registered = m_Registry.GetAssetGUID(p); !registered.IsNull())
        {
            // A rename that changes only the letter case can come as a change of the file. The row takes the new name.
            if (const AssetPath held = m_Registry.FindAssetPath(registered); !held.empty() && held.OnDisk() != p)
            {
                const AssetPath onDisk = AssetPath(p).WithNameOnDisk();
                if (onDisk == held && onDisk.OnDisk() != held.OnDisk())
                    (void)RenameAssetPath(held, onDisk);
            }
            return registered;
        }

        const std::string alias = inferRegistrationAlias(p);
        if (!alias.empty())
        {
            (void)m_Registry.RegisterAsset(p, alias);
        }
        else
        {
            (void)m_Registry.RegisterAsset(p);
        }
        return m_Registry.GetAssetGUID(p);
    };

    // The asset of a file that is gone. The path alone also finds the asset of the file's twin.
    const auto findAssetOf = [this](const std::filesystem::path& gone)
    { return m_Registry.FindUsedTwin(gone).empty() ? m_Registry.GetAssetGUID(gone) : GUID::Null(); };

    // Many programs save a file through a backup: they rename it, for example to "rock.png~", and put a new file at
    // its name. The asset goes back to its name and has the new content.
    bool hasAssetComeBack = false;
    if (event.Type != FileChangeType::Deleted)
    {
        const std::filesystem::path backup = m_Registry.FindBackupOf(event.Path, event.OldPath);
        hasAssetComeBack = !backup.empty() && IsRegularFile(event.Path) && RenameAssetPath(backup, event.Path);
        if (hasAssetComeBack && IsRegularFile(backup))
            (void)findOrRegisterWithBestAlias(backup);
    }

    GUID guid = GUID::Null();
    switch (event.Type)
    {
    case FileChangeType::Created:
    {
        if (IsRegularFile(event.Path))
        {
            guid = findOrRegisterWithBestAlias(event.Path);
        }
        break;
    }
    case FileChangeType::Modified:
    {
        if (IsRegularFile(event.Path))
        {
            guid = findOrRegisterWithBestAlias(event.Path);
            if (!guid.IsNull())
                (void)m_Registry.TryUpdateFilesystemMetadata(event.Path);
        }
        break;
    }
    case FileChangeType::Deleted:
    {
        guid = findAssetOf(event.Path);
        (void)m_Registry.TryUnregisterAssetByPath(event.Path);
        break;
    }
    case FileChangeType::Renamed:
    {
        // GUID is tracked by oldPath when available.
        if (!event.OldPath.empty())
        {
            const GUID oldGuid = findAssetOf(event.OldPath);
            guid = oldGuid;
            // RenameAssetPath (not the bare registry call) so a loaded
            // instance's recorded path moves with the file on external
            // renames too.
            if (RenameAssetPath(event.OldPath, event.Path))
            {
                // Replace-style renames (safe-save temp -> target) keep the
                // destination's identity, so re-query to dispatch the event
                // with the surviving GUID. Plain renames resolve to the same
                // GUID that rode along with the path.
                guid = m_Registry.GetAssetGUID(event.Path);
                // A reference to the file with the new content finds the asset. Only a file of the project gets this
                // redirect.
                if (hasAssetComeBack && oldGuid == m_Registry.GetDerivedAssetGUID(event.OldPath))
                    (void)m_Registry.AddRedirect(oldGuid, guid);
            }
            else
            {
                // If the old path was not registered, attempt to register the new path so
                // future loads have identity in the asset database.
                if (IsRegularFile(event.Path))
                {
                    guid = findOrRegisterWithBestAlias(event.Path);
                }
            }
        }
        else
        {
            // Best-effort fallback: treat as create+delete without GUID preservation.
            if (IsRegularFile(event.Path))
            {
                guid = findOrRegisterWithBestAlias(event.Path);
            }
        }
        break;
    }
    }

    AnnounceFileChange(guid, event);
}

void AssetManager::ApplyIgnoreFileChange(const std::filesystem::path& ignoreFile, AssetRegistry::IgnoreFileEdit edit)
{
    // Another root's file is read only at its mount (see ReloadProjectIgnoreRules).
    if (AssetPaths::NormalizeForRegistryKey(ignoreFile.parent_path()) !=
        AssetPaths::NormalizeForRegistryKey(m_Registry.GetAssetRoot()))
        return;

    const AssetRegistry::IgnoreRulesChange change = m_Registry.ReloadProjectIgnoreRules(edit);
    FileChangeEvent event;
    event.Timestamp = std::filesystem::file_time_type::clock::now();
    event.Type = FileChangeType::Deleted;
    for (const AssetRegistry::IgnoreRulesAsset& asset : change.Removed)
    {
        event.Path = asset.Path;
        AnnounceFileChange(asset.Guid, event);
    }
    event.Type = FileChangeType::Created;
    for (const AssetRegistry::IgnoreRulesAsset& asset : change.Added)
    {
        event.Path = asset.Path;
        AnnounceFileChange(asset.Guid, event);
    }
}

// The files that a change of the asset database moved, as AssetsRenamed gives them.
static std::vector<AssetRename> RenamesOfDatabase(const AssetRegistry::DatabaseFileChange& change)
{
    std::vector<AssetRegistry::DatabaseFileAsset> moved = change.Moved;
    moved.insert(moved.end(), change.Returned.begin(), change.Returned.end());
    FastHashMap<std::string, size_t> moveFrom;
    moveFrom.reserve(moved.size());
    for (size_t i = 0; i < moved.size(); ++i)
        moveFrom.emplace(moved[i].OldPath.Key(), i);

    std::vector<AssetRename> renames;
    renames.reserve(moved.size());
    std::vector<bool> isVisited(moved.size());
    std::vector<size_t> chain;
    for (size_t first = 0; first < moved.size(); ++first)
    {
        // The file, the one that left its new path, and so on. The last of them goes first.
        for (size_t i = first; !isVisited[i];)
        {
            isVisited[i] = true;
            chain.push_back(i);
            if (const auto left = moveFrom.find(moved[i].Path.Key()); left != moveFrom.end())
                i = left->second;
        }
        for (; !chain.empty(); chain.pop_back())
        {
            const AssetRegistry::DatabaseFileAsset& asset = moved[chain.back()];
            // The rows have '/'.
            std::filesystem::path oldPath = asset.OldPath;
            std::filesystem::path newPath = asset.Path;
            renames.push_back({asset.OldGuid, std::move(oldPath.make_preferred()), std::move(newPath.make_preferred()),
                               /*IsFromDatabase=*/true});
        }
    }
    return renames;
}

void AssetManager::AnnounceDatabaseFileChange(const AssetRegistry::DatabaseFileChange& change)
{
    for (const AssetRegistry::DatabaseFileAsset& asset : change.Moved)
        SyncMovedAssetPath(asset.Guid);
    if (!change.Moved.empty() || !change.Returned.empty())
        AssetsRenamed.Invoke(RenamesOfDatabase(change));

    FileChangeEvent event;
    event.Timestamp = std::filesystem::file_time_type::clock::now();
    const auto announce = [&](FileChangeType type, const std::vector<AssetRegistry::DatabaseFileAsset>& assets)
    {
        event.Type = type;
        for (const AssetRegistry::DatabaseFileAsset& asset : assets)
        {
            event.Path = asset.Path;
            event.OldPath = asset.OldPath;
            AnnounceFileChange(asset.Guid, event);
        }
    };
    announce(FileChangeType::Deleted, change.Removed);
    announce(FileChangeType::Renamed, change.Moved);
    announce(FileChangeType::Created, change.Added);
    announce(FileChangeType::Modified, change.Modified);
}

void AssetManager::AnnounceFileChange(const GUID& guid, const FileChangeEvent& event)
{
    // The asset of a file that was moved and then deleted stays loaded with its last path, and a new file at the first
    // path has its GUID. The asset takes the path of the record first: the reload reads it, and an edit writes there.
    if (!guid.IsNull() && event.Type != FileChangeType::Deleted)
        SyncMovedAssetPath(guid);

    // Dispatch an event for the changed asset itself (if registered).
    if (!guid.IsNull())
    {
        // A load in flight can have read the bytes that the change replaced. Mark it and
        // clear the record under one hold: a failure of that load is then not recorded
        // and loads again (LoadAgainIfChangedDuringLoad).
        {
            std::lock_guard<std::mutex> lock(m_InFlightMutex);
            if (auto it = m_InFlight.find(guid); it != m_InFlight.end())
                it->second.ChangedDuringLoad = true;
            // Any on-disk change can make a previously unsupported asset become supported
            // (e.g., rename changes extension), so clear the suppression cache.
            ClearLoadSuppressed(guid);
        }

        // Determine asset type for this change.
        //
        // IMPORTANT: do not rely solely on the registry's stored metadata.Type here.
        // In practice, files can be registered before parsers/types are available,
        // and some update paths only refresh mtime/size (not type). UI hot reload
        // routes off AssetEvent.EventAssetType, so ensure we have a correct classification
        // even in those cases.
        AssetMetadata metadata{};
        AssetType assetType = AssetType::Unknown;
        if (m_Registry.TryGetAssetMetadata(guid, metadata))
        {
            assetType = metadata.Type;
        }
        if (assetType == AssetType::Unknown)
        {
            assetType = m_Registry.ClassifyAssetType(event.Path);
        }
        if (assetType == AssetType::Unknown)
        {
            assetType = GetAssetTypeFromExtension(PathToUtf8(event.Path.extension()));
        }

        // Create and dispatch asset event
        AssetEventType eventType = AssetEventType::AssetModified; // Default to modified
        switch (event.Type)
        {
        case FileChangeType::Created:
            eventType = AssetEventType::AssetCreated;
            break;
        case FileChangeType::Modified:
            eventType = AssetEventType::AssetModified;
            break;
        case FileChangeType::Deleted:
            eventType = AssetEventType::AssetDestroyed;
            break;
        case FileChangeType::Renamed:
            eventType = AssetEventType::AssetModified;
            break; // Map renamed to modified
        }

        DispatchWithRedirectSources(AssetEvent(eventType, guid, assetType, event.Path));
    }

    // If a shader source file changed, schedule reload of any loaded shader programs that reference it.
    std::vector<GUID> dependentShaderPrograms;
    {
        const std::string ext = LowerCaseExtension(event.Path);
        const bool isShaderSource =
            (ext == ".glsl" || ext == ".hlsl" || ext == ".vert" || ext == ".frag" || ext == ".comp" || ext == ".geom");

        if (isShaderSource)
        {
            std::shared_lock<std::shared_mutex> lk(m_LoadedAssetsMutex);
            std::error_code ec;
            for (const auto& [aguid, entry] : m_LoadedAssets)
            {
                const auto& a = entry.Instance;
                if (!a)
                    continue;
                auto* prog = dynamic_cast<ShaderProgramAsset*>(a.get());
                if (!prog)
                    continue;

                const auto& doc = prog->GetDocument();
                const std::filesystem::path progDir = prog->GetPath().OnDisk().parent_path();
                for (const auto& kv : doc.stages)
                {
                    const std::filesystem::path srcRel(kv.second.source);
                    const std::filesystem::path srcAbs = srcRel.is_absolute() ? srcRel : (progDir / srcRel);
                    if (std::filesystem::equivalent(srcAbs, event.Path, ec) ||
                        AssetPath::Absolute(srcAbs) == AssetPath(event.Path))
                    {
                        dependentShaderPrograms.push_back(aguid);
                        break;
                    }
                }
            }
        }
    }

    // Marked, not performed: a reload runs on the main thread, so it is never done on the
    // thread that reported the change — the file watcher's for an external edit, the
    // writer's own for a save, where performing it here would import inside the save.
    if (m_HotReloadEnabled && (!guid.IsNull() || !dependentShaderPrograms.empty()))
    {
        std::lock_guard<std::mutex> rl(m_ReloadMutex);
        if (!guid.IsNull())
        {
            m_PendingReloads.insert(guid);
        }
        for (const auto& g : dependentShaderPrograms)
        {
            m_PendingReloads.insert(g);
        }
    }
}

void AssetManager::CheckForReloads()
{
    // Ensure the thread-local AssetManager context is set so that asset Load()
    // implementations (e.g. UIStyleAsset CSS @import resolution) can reach this
    // manager via AssetManager::GetThreadCurrent().
    ScopedThreadAssetManager ctx(this);

    // Event dispatches are pure notifications: subscribers commonly re-enter
    // LoadAsset to schedule fresh loads for invalidated textures / materials
    // (see RenderServices::InstallAssetReloadInvalidators). Collect first,
    // then fire after all reload work completes.
    std::vector<AssetEvent> pendingEvents;

    // Adopt async-reload payloads decoded since the last update BEFORE
    // draining new marks: a mark for the same GUID processed below then sees
    // the finished pipeline's entry already gone and starts a fresh one.
    // In every host: RequestAsyncReload starts reloads with no file watch too.
    DrainCompletedReloads(pendingEvents);
    if (m_HotReloadEnabled)
        ReloadChangedAssets(pendingEvents);

    // No lock is held. Safe for handlers to re-enter LoadAsset etc.
    for (auto& evt : pendingEvents)
        DispatchWithRedirectSources(std::move(evt));
}

void AssetManager::ReloadChangedAssets(std::vector<AssetEvent>& pendingEvents)
{
    struct ReloadCandidate
    {
        GUID Guid;
        SharedPtr<Asset> AssetPtr;
    };

    // Drain pending reloads and any path syncs queued after the top-of-Update drain under one lock.
    std::vector<GUID> toReload;
    std::vector<GUID> pendingPathSyncs;
    {
        std::lock_guard<std::mutex> lk(m_ReloadMutex);
        if (!m_PendingPathSyncs.empty())
        {
            pendingPathSyncs.reserve(m_PendingPathSyncs.size());
            for (const GUID& g : m_PendingPathSyncs)
                pendingPathSyncs.push_back(g);
            m_PendingPathSyncs.clear();
            m_HasPendingPathSyncs.store(false, std::memory_order_release);
        }
        if (!m_PendingReloads.empty())
        {
            toReload.reserve(m_PendingReloads.size());
            for (const auto& g : m_PendingReloads)
                toReload.push_back(g);
            m_PendingReloads.clear();
        }
    }

    std::vector<GUID> deferredPathSyncs;
    if (!pendingPathSyncs.empty())
        ApplyPendingPathSyncs(pendingPathSyncs, &deferredPathSyncs);

    // Stale-generation guard: a change event for a GUID whose load is still
    // in flight must not be dropped — the in-flight read/decode may already
    // carry the pre-change bytes. Keep the mark pending until the load
    // resolves, then reload in place with the fresh bytes. Checked BEFORE the
    // loaded map below: a load that completes between the two checks is then
    // found loaded and reloads this frame; the reverse order would drop it.
    if (!toReload.empty())
    {
        std::vector<GUID> deferred;
        if (!deferredPathSyncs.empty())
        {
            FastHashSet<GUID> deferredPathSyncSet;
            deferredPathSyncSet.reserve(deferredPathSyncs.size());
            for (const GUID& guid : deferredPathSyncs)
                deferredPathSyncSet.insert(guid);
            // Resolve aliases before taking m_InFlightMutex so m_Registry never nests inside it.
            for (const GUID& guid : toReload)
            {
                if (deferredPathSyncSet.find(m_Registry.ResolveSessionAlias(guid)) != deferredPathSyncSet.end())
                    deferred.push_back(guid);
            }
        }
        {
            std::lock_guard<std::mutex> lk(m_InFlightMutex);
            for (const auto& guid : toReload)
            {
                if (m_InFlight.find(guid) != m_InFlight.end())
                    deferred.push_back(guid);
            }
        }
        if (!deferred.empty())
        {
            {
                std::lock_guard<std::mutex> rl(m_ReloadMutex);
                for (const auto& guid : deferred)
                    m_PendingReloads.insert(guid);
            }
            FastHashSet<GUID> deferredSet(deferred.begin(), deferred.end());
            toReload.erase(std::remove_if(toReload.begin(), toReload.end(),
                                          [&deferredSet](const GUID& g)
                                          { return deferredSet.find(g) != deferredSet.end(); }),
                           toReload.end());
        }
    }

    // Before the listeners: a listener can read the changed file, and that read adds its references again.
    for (const GUID& guid : toReload)
        m_ReferencesFoundByPath.Forget(guid);
    if (!toReload.empty())
        FilesChanged.Invoke(toReload);

    // A removed asset has no file to read: its listeners heard of the removal above, and a
    // reload would only fail. Each mark names the GUID that the registry holds, never a redirect.
    std::erase_if(toReload, [this](const GUID& guid) { return !m_Registry.IsAssetRegistered(guid); });

    // Only a change that a watcher or a writer reported reloads an asset: no file is read here.
    // Snapshot the assets under the map lock, then run Reload() with no AssetManager lock held,
    // so asset-specific code does not block normal lookups and callback re-entry.
    std::vector<ReloadCandidate> reloadCandidates;
    if (!toReload.empty())
    {
        // The pending set already deduplicated the GUIDs. Deferral and removal only drop entries.
        std::shared_lock<std::shared_mutex> lock(m_LoadedAssetsMutex);
        for (const auto& guid : toReload)
        {
            auto it = m_LoadedAssets.find(guid);
            if (it != m_LoadedAssets.end() && it->second.Instance)
                reloadCandidates.push_back({guid, it->second.Instance});
        }
    }

    for (const auto& candidate : reloadCandidates)
    {
        const auto& guid = candidate.Guid;
        const auto& asset = candidate.AssetPtr;

        // Assets that support it reload through the async pipeline: read +
        // decode on workers, in-place payload adopt on the main thread (next
        // DrainCompletedReloads). Everything else keeps the inline path.
        if (m_IOService && asset->SupportsAsyncReload())
        {
            StartAsyncReload(guid, asset, /*watchReason=*/true);
            continue;
        }

        Logger::Log::Info("Hot-reloading asset: {}", PathToUtf8(asset->GetPath()));
        // Reload() runs inline on this (main) thread: file re-read + decode + GPU
        // re-upload all land in this frame. One log line per reload event so the
        // stall each reload causes is visible in the editor log.
        const auto reloadStart = std::chrono::steady_clock::now();
        const ReloadOutcome outcome = asset->Reload();
        const double reloadMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - reloadStart).count();
        ReportInlineReloadOutcome(outcome, *asset, guid, reloadMs, pendingEvents);
    }
}

void AssetManager::DispatchWithRedirectSources(AssetEvent event)
{
    // A consumer may hold the asset under any GUID that names it, so the event carries them all.
    // After a rename the event names the record's GUID, which redirects to the GUID that
    // ResolveGuid gives a cache; the sources of that end include the record's GUID.
    const GUID chainEnd = m_Registry.ResolveGuid(event.AssetGuid);
    event.RedirectSources = m_Registry.FindRedirectsTo(chainEnd);
    if (chainEnd != event.AssetGuid)
    {
        std::erase(event.RedirectSources, event.AssetGuid);
        event.RedirectSources.push_back(chainEnd);
    }
    m_EventDispatcher.DispatchEvent(event);
}

void AssetManager::StartAsyncReload(const GUID& guid, const SharedPtr<Asset>& asset, bool watchReason,
                                    bool restartSameMtime, AssetLoadPriority priority)
{
    AssetMetadata metadata{};
    if (!m_Registry.TryGetAssetMetadata(guid, metadata) || metadata.Path.empty())
    {
        // Registry no longer resolves the GUID (rename/eject race): stay on the inline path's source of
        // truth, the asset's own path, and keep the name the registry gave the asset at its load.
        metadata = AssetMetadata{};
        metadata.Guid = guid;
        metadata.Type = asset->GetType();
        metadata.TypeId = AssetTypeToString(metadata.Type);
        metadata.Path = asset->GetPath();
        metadata.Name = asset->GetName();
        metadata.Extension = GetCompoundExtensionFromPath(PathToUtf8(metadata.Path));
        std::error_code statError;
        const std::uintmax_t fileSize = std::filesystem::file_size(metadata.Path, statError);
        if (!statError)
        {
            metadata.FileSize = static_cast<size_t>(fileSize);
            metadata.LastModified = std::filesystem::last_write_time(metadata.Path, statError);
        }
    }

    const auto currentMtime = asset->GetLastModified();
    auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> supersededFlag;
    uint64 generation = 0;
    {
        std::lock_guard<std::mutex> lk(m_ActiveReloadMutex);
        auto [it, inserted] = m_ActiveReloads.try_emplace(guid);
        if (!inserted)
        {
            // A reload is in flight: a watcher can report the same write again before its swap lands,
            // and a restart on that mark cancels the decode. Only newer bytes supersede a watch mark;
            // an explicit RequestAsyncReload restarts even when the file time is unchanged.
            if (!restartSameMtime && currentMtime <= it->second.SubmittedMtime)
                return;
            supersededFlag = it->second.CancelRequested;
        }
        it->second.Generation++;
        it->second.CancelRequested = cancelFlag;
        it->second.SubmittedMtime = currentMtime;
        generation = it->second.Generation;
    }
    if (supersededFlag)
    {
        // Drop/restart: defuse the superseded generation (a claimed read or
        // running decode discards its result), then withdraw its queued read.
        // CancelRequest may fire that request's OnFailure inline — no locks held.
        supersededFlag->store(true, std::memory_order_release);
        m_IOService->CancelRequest(supersededFlag);
    }

    Logger::Log::Info("{} asset (async): {}", watchReason ? "Hot-reloading" : "Auto-reloading",
                      PathToUtf8(asset->GetPath()));

    m_ActiveReloadJobCount.fetch_add(1, std::memory_order_acq_rel);
    const auto submitTime = std::chrono::steady_clock::now();

    AssetIOService::ReadRequest request;
    request.AssetGuid = guid;
    request.Metadata = metadata;
    request.Metadata.Path = m_ParserRegistry.ResolveReadPath(metadata, *this);
    request.Priority = std::make_shared<std::atomic<AssetLoadPriority>>(priority);
    request.CancelRequested = cancelFlag;
    request.ProcessData = [this, guid, metadata, cancelFlag, generation,
                           submitTime](ByteBuffer data) -> SharedPtr<Asset>
    {
        SharedPtr<Asset> staged;
        const bool keepsPayload = std::any_cast<KeepsHeldPayload>(CurrentAssetDecodePlan()) != nullptr;
        if (!keepsPayload && !cancelFlag->load(std::memory_order_acquire))
        {
            staged = DecodeAssetPayload(*this, guid, metadata, std::move(data), cancelFlag);
        }
        const double offThreadMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - submitTime).count();
        if (!cancelFlag->load(std::memory_order_acquire))
        {
            std::lock_guard<std::mutex> lk(m_CompletedReloadMutex);
            m_CompletedReloads.push_back(
                {guid, generation, staged, staged || keepsPayload ? String{} : String("decode failed"), offThreadMs,
                 keepsPayload});
        }
        FinishReloadJob();
        return staged;
    };
    request.NextLoadStep = MakeLoadStep(*this, metadata, asset->GetPayloadName());
    request.OnFailure = [this, guid, cancelFlag, generation, submitTime](const String& error)
    {
        if (!cancelFlag->load(std::memory_order_acquire))
        {
            const double offThreadMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - submitTime).count();
            std::lock_guard<std::mutex> lk(m_CompletedReloadMutex);
            m_CompletedReloads.push_back({guid, generation, nullptr, error, offThreadMs});
        }
        FinishReloadJob();
    };
    m_IOService->SubmitRead(std::move(request));
}

bool AssetManager::RequestAsyncReload(const GUID& requestedGuid, AssetLoadPriority priority)
{
    const GUID guid = m_Registry.ResolveRecordGuid(requestedGuid);
    // A first load still in flight may already have read the settings this request is
    // about, and there is nothing resident to reload yet, so the request waits for the load
    // (StartReloadsRequestedDuringLoad). Checked before the loaded map: a load registers its
    // asset before it leaves the in-flight table, so one that completes between the two
    // checks is found loaded below.
    {
        std::lock_guard<std::mutex> lock(m_InFlightMutex);
        if (m_InFlight.find(guid) != m_InFlight.end())
        {
            auto [requested, inserted] = m_ReloadsRequestedDuringLoad.try_emplace(guid, priority);
            if (!inserted)
                requested->second = std::max(requested->second, priority);
            return true;
        }
    }
    SharedPtr<Asset> asset = GetLoadedAsset(guid);
    if (!asset)
        return false;
    StartAsyncReload(guid, asset, /*watchReason=*/false, /*restartSameMtime=*/true, priority);
    return true;
}

void AssetManager::StartReloadsRequestedDuringLoad()
{
    std::vector<std::pair<GUID, AssetLoadPriority>> landed;
    {
        std::lock_guard<std::mutex> lock(m_InFlightMutex);
        for (auto it = m_ReloadsRequestedDuringLoad.begin(); it != m_ReloadsRequestedDuringLoad.end();)
        {
            if (m_InFlight.find(it->first) != m_InFlight.end())
            {
                ++it;
                continue;
            }
            landed.push_back(*it);
            it = m_ReloadsRequestedDuringLoad.erase(it);
        }
    }
    // A load that failed or was cancelled left nothing resident; its request goes with it.
    for (const auto& [guid, priority] : landed)
    {
        if (SharedPtr<Asset> asset = GetLoadedAsset(guid))
            StartAsyncReload(guid, asset, /*watchReason=*/false, /*restartSameMtime=*/true, priority);
    }
}

bool AssetManager::IsReloadInFlight(const GUID& guid) const
{
    if (guid.IsNull())
        return false;
    std::lock_guard<std::mutex> lk(m_ActiveReloadMutex);
    return m_ActiveReloads.find(guid) != m_ActiveReloads.end();
}

ExpectedAssetWrite AssetManager::ExpectWrite(const std::filesystem::path& file)
{
    return ExpectedAssetWrite(*this, m_ExpectedWrites.Expect(file, /*subtree=*/false));
}

ExpectedAssetWrite AssetManager::ExpectWritesUnder(const std::filesystem::path& root)
{
    return ExpectedAssetWrite(*this, m_ExpectedWrites.Expect(root, /*subtree=*/true));
}

void AssetManager::ReportExpectedWrite(const std::filesystem::path& written)
{
    if (written.empty())
        return;

    // Recorded before the drive, not after: on a watched host the watcher's report of
    // the same write can arrive while this one is still running.
    m_ExpectedWrites.Reported(written);

    // Created vs Modified is decided by what is on disk now rather than by what
    // the caller believes: a save that replaced a file and a save that created
    // one reach here identically, and ApplyFileChange treats the two differently
    // (register a new asset vs refresh an existing one).
    std::error_code ec;
    const bool known = !m_Registry.GetAssetGUID(written).IsNull();

    FileChangeEvent event;
    event.Path = written;
    event.Type = known ? FileChangeType::Modified : FileChangeType::Created;
    event.Timestamp = std::filesystem::last_write_time(written, ec);
    if (ec)
        event.Timestamp = std::filesystem::file_time_type::clock::now();

    ApplyFileChange(event);
}

void AssetManager::RetireExpectedWrite(ExpectedWriteLedger::Registration id)
{
    m_ExpectedWrites.Retire(id);
}

void AssetManager::DrainCompletedReloads(std::vector<AssetEvent>& pendingEvents)
{
    std::vector<CompletedReloadEntry> completed;
    {
        std::lock_guard<std::mutex> lk(m_CompletedReloadMutex);
        completed.swap(m_CompletedReloads);
    }

    for (auto& done : completed)
    {
        // E5: the identity may have been re-keyed while the reload was in flight.
        // A completion posted under a GUID that a new file has since claimed
        // resolves to that primary and is dropped below (see OnGuidRemapped).
        const GUID guid = m_Registry.ResolveSessionAlias(done.Guid);
        {
            std::lock_guard<std::mutex> lk(m_ActiveReloadMutex);
            auto it = m_ActiveReloads.find(guid);
            if (it == m_ActiveReloads.end() || it->second.Generation != done.Generation)
                continue; // superseded by a newer change — its pipeline owns the entry
            m_ActiveReloads.erase(it);
        }

        SharedPtr<Asset> target = GetLoadedAsset(guid);
        if (!target)
            continue; // unloaded/ejected while the reload was in flight

        if (done.KeepsPayload)
        {
            Logger::Log::Info("[AssetReload] '{}' keeps its payload: the reload ended at the same one ({:.2f} ms off-thread)",
                              PathToUtf8(target->GetPath()), done.OffThreadMs);
            pendingEvents.push_back(
                AssetEvents::AssetReloadUnchanged(guid, target->GetType(), target->GetPath()));
            continue;
        }

        if (!done.Staged)
        {
            Logger::Log::Error(
                "[AssetReload] '{}' reload FAILED off-thread after {:.2f} ms — keeping previous payload ({})",
                PathToUtf8(target->GetPath()), done.OffThreadMs,
                done.Error.empty() ? String("decode failed") : done.Error);
            pendingEvents.push_back(
                AssetEvents::AssetLoadFailed(guid, target->GetType(), target->GetPath(), "Reload failed"));
            continue;
        }

        const auto swapStart = std::chrono::steady_clock::now();
        const bool adopted = target->AdoptReload(*done.Staged);
        const double swapMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - swapStart).count();
        if (!adopted)
        {
            // The staged instance was not adoptable (factory produced a
            // different concrete type than the live asset). Fall back to the
            // inline path so the change still lands.
            const auto reloadStart = std::chrono::steady_clock::now();
            const ReloadOutcome outcome = target->Reload();
            const double reloadMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - reloadStart).count();
            ReportInlineReloadOutcome(outcome, *target, guid, reloadMs, pendingEvents);
            continue;
        }

        Logger::Log::Info(
            "[AssetReload] '{}' reloaded in {:.2f} ms on main thread (async swap; read+decode {:.2f} ms off-thread)",
            PathToUtf8(target->GetPath()), swapMs, done.OffThreadMs);
        pendingEvents.push_back(
            AssetEvents::AssetReloaded(guid, target->GetType(), target->GetPath()));
    }
}

void AssetManager::FinishReloadJob()
{
    // The count falls inside the mutex that Shutdown's wait reads it under: Shutdown cannot see zero,
    // return and let the engine free this manager before this call has left the mutex and the cv.
    std::lock_guard<std::mutex> lk(m_ReloadDrainMutex);
    if (m_ActiveReloadJobCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        m_ReloadDrainCv.notify_all();
}

// Helper methods for async loading (IMPROVED - no redundant GUID parameter)
std::future<SharedPtr<Asset>> AssetManager::LoadAssetSynchronous(const AssetMetadata& metadata)
{
    std::promise<SharedPtr<Asset>> promise;

    try
    {
        // Establish AssetManager thread-local context so asset PostLoad /
        // Load implementations (humanoid auto-import, UI @import resolution)
        // can reach this manager via AssetManager::GetThreadCurrent().
        ScopedThreadAssetManager ctx(this);

        SharedPtr<Asset> asset = CreateAsset(metadata);
        if (!asset)
        {
            throw std::runtime_error("Failed to create asset instance");
        }

        if (!asset->Load())
        {
            throw std::runtime_error("Failed to load asset");
        }

        asset->PostLoad();

        StoreLoadedAsset(metadata.Guid, asset, IsInFlightLoadTransient(metadata.Guid));

        Logger::Log::Debug("Loaded asset synchronously: {}", metadata.Name);

        // Dispatch success event
        m_EventDispatcher.DispatchEvent(AssetEvents::AssetLoaded(metadata.Guid, metadata.Type, metadata.Path));

        promise.set_value(asset);
    }
    catch (const std::exception& e)
    {
        Logger::Log::Error("Synchronous asset loading failed for {}: {}", metadata.Name, e.what());

        // Dispatch failure event
        m_EventDispatcher.DispatchEvent(AssetEvents::AssetLoadFailed(metadata.Guid, metadata.Type, metadata.Path, e.what()));

        promise.set_value(nullptr);
    }

    return promise.get_future();
}

void AssetManager::RegisterLoadedAsset(const GUID& guid, SharedPtr<Asset> asset)
{
    // Residency is decided before the asset becomes visible; after this it can
    // only be pinned (a pinned request that joins the load later is pinned by
    // the load's completion).
    const bool transient = IsInFlightLoadTransient(guid);
    StoreLoadedAsset(guid, asset, transient);
}

void AssetManager::StoreLoadedAsset(const GUID& guid, const SharedPtr<Asset>& asset, bool transient)
{
    // Once a new file has claimed the captured GUID, this stores the old
    // document under the re-claimed primary (see OnGuidRemapped).
    uint64 remapCount = m_GuidRemapCount.load(std::memory_order_acquire);
    const GUID key = m_Registry.ResolveSessionAlias(guid);
    {
        AssetDbProfiler::LockScope profileLock(AssetDbProfiler::IsOnMainThread()
            ? AssetDbProfiler::Bucket::LockLoadedAssetsMain
            : AssetDbProfiler::Bucket::LockLoadedAssetsWorker);
        std::unique_lock<std::shared_mutex> lock(m_LoadedAssetsMutex);
        profileLock.OnAcquired();
        m_LoadedAssets.insert_or_assign(key, LoadedAssetEntry{asset, transient});
        if (m_GuidRemapCount.load(std::memory_order_relaxed) == remapCount)
            return;
    }

    // A remap ran during the store: read the alias of the key again until no remap runs between
    // that read and the count check under the lock, then move this entry to it. A heal remap
    // writes no alias, so an entry inserted after its re-key stays under the re-claimed GUID.
    for (;;)
    {
        remapCount = m_GuidRemapCount.load(std::memory_order_acquire);
        const GUID current = m_Registry.ResolveSessionAlias(key);
        std::unique_lock<std::shared_mutex> lock(m_LoadedAssetsMutex);
        const auto it = m_LoadedAssets.find(key);
        if (it == m_LoadedAssets.end() || it->second.Instance != asset)
            return;
        if (m_GuidRemapCount.load(std::memory_order_relaxed) != remapCount)
            continue;
        if (current != key)
        {
            LoadedAssetEntry entry = std::move(it->second);
            m_LoadedAssets.erase(it);
            m_LoadedAssets.insert_or_assign(current, std::move(entry));
        }
        return;
    }
}

void AssetManager::UnregisterLoadedAsset(const GUID& guid)
{
    SharedPtr<Asset> removedAsset;
    Vector<SharedPtr<Asset>> published;

    {
        std::unique_lock<std::shared_mutex> lock(m_LoadedAssetsMutex);
        auto it = m_LoadedAssets.find(guid);
        if (it == m_LoadedAssets.end())
            return;
        removedAsset = std::move(it->second.Instance);
        m_LoadedAssets.erase(it);
        published = ErasePublishedAssetsLocked(*removedAsset);
    }

    AnnounceDroppedAsset(guid, std::move(removedAsset), std::move(published), true);
}

void AssetManager::RetireLoadedAsset(const GUID& guid)
{
    const GUID key = m_Registry.ResolveSessionAlias(guid);
    SharedPtr<Asset> retired;
    {
        std::unique_lock<std::shared_mutex> lock(m_LoadedAssetsMutex);
        const auto it = m_LoadedAssets.find(key);
        if (it == m_LoadedAssets.end())
            return;
        retired = std::move(it->second.Instance);
        m_LoadedAssets.erase(it);
    }

    AnnounceDroppedAsset(key, std::move(retired), {}, false);
}

void AssetManager::AnnounceDroppedAsset(const GUID& guid, SharedPtr<Asset> dropped,
                                        Vector<SharedPtr<Asset>> published, bool unload)
{
    const AssetType type = dropped->GetType();
    const std::filesystem::path path = dropped->GetPath();
    if (unload)
        dropped->Unload();
    dropped.reset();
    DispatchWithRedirectSources(AssetEvents::AssetUnloaded(guid, type, path));

    // A published part stays whole for its holders; its own readers drop their copies.
    for (SharedPtr<Asset>& part : published)
    {
        AssetEvent partEvent = AssetEvents::AssetUnloaded(part->GetGUID(), part->GetType(), part->GetPath());
        part.reset();
        DispatchWithRedirectSources(std::move(partEvent));
    }
}

Vector<SharedPtr<Asset>> AssetManager::ErasePublishedAssetsLocked(const Asset& owner)
{
    Vector<SharedPtr<Asset>> erased;
    for (const GUID& published : owner.GetPublishedAssetGuids())
    {
        const auto it = m_LoadedAssets.find(m_Registry.ResolveSessionAlias(published));
        if (it == m_LoadedAssets.end())
            continue;
        erased.push_back(std::move(it->second.Instance));
        m_LoadedAssets.erase(it);
    }
    return erased;
}

// ========================================
// HELPER METHOD IMPLEMENTATIONS
// ========================================

AssetFuture AssetManager::CreateEnhancedFuture(std::shared_future<SharedPtr<Asset>> future, const GUID& assetGuid,
                                               std::shared_ptr<std::atomic<bool>> load)
{
    return AssetFuture(std::move(future), &m_EventDispatcher, assetGuid, *this, std::move(load));
}

SharedPtr<Asset> AssetFuture::get()
{
    // A run leaves the future open when the file changed during the load: the new load is then in the queue.
    while (m_Load && m_Future.wait_for(std::chrono::seconds(0)) != std::future_status::ready &&
           m_Manager->RunLoadForBlockedCaller(m_Load))
    {
    }
    return m_Future.get();
}

namespace
{
// This thread runs a load for its own blocked call (AssetManager::RunLoadForBlockedCaller).
thread_local bool t_RunsLoadForItself = false;
} // namespace

bool AssetManager::RunLoadForBlockedCaller(const std::shared_ptr<std::atomic<bool>>& load)
{
    if (!m_IOService)
        return false;
    struct Scope
    {
        bool Outer = std::exchange(t_RunsLoadForItself, true);
        ~Scope() { t_RunsLoadForItself = Outer; }
    };
    const Scope scope;
#if GE_DEBUG_INSTRUMENTATION
    // As in a job: the asset outlives the frame, so its decode must not take frame memory.
    const Memory::Detail::FrameJoinedScope notFrameJoined(false);
#endif
    return m_IOService->RunLoadOnThisThread(load);
}

void AssetManager::SyncResidentAssetPath(const GUID& currentGuid)
{
    // A rename can change only the letter case, so the exact names are compared.
    AssetMetadata metadata{};
    if (SharedPtr<Asset> asset = GetLoadedAsset(currentGuid);
        asset && m_Registry.TryGetAssetMetadata(currentGuid, metadata) &&
        (asset->GetPath().OnDisk() != metadata.Path.OnDisk() || asset->GetName() != metadata.Name))
    {
        asset->SetPath(metadata.Path);
        asset->SetName(metadata.Name);
    }
}

void AssetManager::ApplyPendingPathSyncs(std::span<const GUID> pending, std::vector<GUID>* outDeferred)
{
    if (pending.empty())
        return;

    std::vector<GUID> resolved;
    resolved.reserve(pending.size());
    for (const GUID& guid : pending)
        resolved.push_back(m_Registry.ResolveSessionAlias(guid));

    // Partition into deferred (still in flight) and ready in one pass under m_InFlightMutex:
    // RegisterLoadedAsset precedes EraseInFlightLoadGeneration, so checking m_InFlight first
    // never drops a landing load.
    std::vector<GUID> deferred;
    std::vector<GUID> ready;
    ready.reserve(resolved.size());
    {
        std::lock_guard<std::mutex> lock(m_InFlightMutex);
        for (const GUID& currentGuid : resolved)
        {
            if (m_InFlight.find(currentGuid) != m_InFlight.end())
                deferred.push_back(currentGuid);
            else
                ready.push_back(currentGuid);
        }
    }
    if (!deferred.empty())
    {
        std::lock_guard<std::mutex> lock(m_ReloadMutex);
        for (const GUID& currentGuid : deferred)
            m_PendingPathSyncs.insert(currentGuid);
        m_HasPendingPathSyncs.store(true, std::memory_order_release);
    }

    for (const GUID& currentGuid : ready)
        SyncResidentAssetPath(currentGuid);

    if (outDeferred && !deferred.empty())
        *outDeferred = std::move(deferred);
}

void AssetManager::DrainPendingPathSyncs()
{
    if (!m_HasPendingPathSyncs.load(std::memory_order_acquire))
        return;

    std::vector<GUID> pending;
    {
        std::lock_guard<std::mutex> lock(m_ReloadMutex);
        if (m_PendingPathSyncs.empty())
        {
            m_HasPendingPathSyncs.store(false, std::memory_order_release);
            return;
        }
        pending.reserve(m_PendingPathSyncs.size());
        for (const GUID& guid : m_PendingPathSyncs)
            pending.push_back(guid);
        m_PendingPathSyncs.clear();
        m_HasPendingPathSyncs.store(false, std::memory_order_release);
    }

    ApplyPendingPathSyncs(pending);
}

namespace
{
// The registered assets under the folder link that was at `oldLink`, relative to it.
std::vector<std::filesystem::path> AssetsUsedThroughLink(const AssetRegistry& registry,
                                                         const std::filesystem::path& oldLink)
{
    const std::filesystem::path root = oldLink.is_relative() ? registry.GetAssetRoot() / oldLink : oldLink;
    std::vector<std::filesystem::path> used;
    std::string relative;
    for (const std::filesystem::path& asset : registry.GetRegisteredAssetPaths())
    {
        if (AssetPaths::TryMakeCanonicalRelativePath(root, asset, relative))
            used.push_back(PathFromUtf8(relative));
    }
    return used;
}

// The files and the links under `folder`, relative to it. A link is an entry of its own and is not entered.
std::vector<std::filesystem::path> FilesAndLinksUnder(const std::filesystem::path& folder)
{
    std::vector<std::filesystem::path> entries;
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
    {
        std::error_code typeError;
        if (it->is_regular_file(typeError) || FileSystem::IsLink(it->path()))
            entries.push_back(it->path().lexically_relative(folder));
    }
    if (ec)
        LOG_WARNING("AssetManager: walking '{}' failed ({})", PathToUtf8(folder), ec.message());
    return entries;
}
} // namespace

bool AssetManager::RenameAssetPath(const std::filesystem::path& oldPath, const std::filesystem::path& newPath)
{
    std::vector<AssetRename> renamed;
    const bool moved = MoveAssetPath(oldPath, newPath, renamed);
    if (!renamed.empty())
        AssetsRenamed.Invoke(std::span<const AssetRename>(renamed));
    return moved;
}

bool AssetManager::MoveAssetPath(const std::filesystem::path& oldPath,
                                 const std::filesystem::path& newPath,
                                 std::vector<AssetRename>& renamed)
{
    // A folder is not a registered asset; the files under it are. Each one keeps its GUID at its
    // new path, so references to it stay valid and a loaded instance reports where it now lives.
    // A folder link is one entry, also without its target. The target is not walked: what was used through it moves.
    std::error_code ec;
    if (!std::filesystem::is_regular_file(newPath, ec))
    {
        const bool isLink = FileSystem::IsLink(newPath);
        std::vector<std::filesystem::path> entries;
        if (isLink)
            entries = AssetsUsedThroughLink(m_Registry, oldPath);
        else if (std::filesystem::is_directory(newPath, ec))
            entries = FilesAndLinksUnder(newPath);
        bool movedAny = false;
        for (const std::filesystem::path& entry : entries)
            movedAny |= MoveAssetPath(oldPath / entry, newPath / entry, renamed);
        if (!entries.empty())
            return movedAny;
    }

    // The file was no asset, because its twin is one. With its new name it can be one.
    if (!m_Registry.FindUsedTwin(oldPath).empty())
        return m_Registry.RegisterAsset(newPath);
    const GUID oldGuid = m_Registry.GetAssetGUID(oldPath);
    if (!m_Registry.TryRenameAssetPath(oldPath, newPath))
        return false;
    if (!oldGuid.IsNull())
        renamed.push_back({oldGuid, oldPath, newPath});
    const GUID guid =
        (!oldGuid.IsNull() && m_Registry.IsAssetRegistered(oldGuid)) ? oldGuid : m_Registry.GetAssetGUID(newPath);
    if (!guid.IsNull())
        SyncMovedAssetPath(guid);
    return true;
}

void AssetManager::SyncMovedAssetPath(const GUID& guid)
{
    if (!IsOwnerThread())
    {
        std::lock_guard<std::mutex> lock(m_ReloadMutex);
        m_PendingPathSyncs.insert(guid);
        m_HasPendingPathSyncs.store(true, std::memory_order_release);
        return;
    }

    const GUID currentGuid = m_Registry.ResolveSessionAlias(guid);
    bool inFlight = false;
    {
        std::lock_guard<std::mutex> lock(m_InFlightMutex);
        inFlight = m_InFlight.find(currentGuid) != m_InFlight.end();
    }
    if (inFlight && !GetLoadedAsset(currentGuid))
    {
        std::lock_guard<std::mutex> lock(m_ReloadMutex);
        if (currentGuid != guid)
            m_PendingPathSyncs.erase(guid);
        m_PendingPathSyncs.insert(currentGuid);
        m_HasPendingPathSyncs.store(true, std::memory_order_release);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(m_ReloadMutex);
        m_PendingPathSyncs.erase(guid);
        if (currentGuid != guid)
            m_PendingPathSyncs.erase(currentGuid);
        if (m_PendingPathSyncs.empty())
            m_HasPendingPathSyncs.store(false, std::memory_order_release);
    }
    // The instance carries the registry's normalized form of the path and the file's
    // spelling, as it did when it was loaded.
    SyncResidentAssetPath(currentGuid);
}

void AssetManager::UnregisterAssetPath(const std::filesystem::path& path)
{
    // A relative path is read against the project root, as the registry reads it.
    const std::filesystem::path target = path.is_relative() ? m_Registry.GetAssetRoot() / path : path;
    if (!target.is_absolute())
    {
        Logger::Log::Error("UnregisterAssetPath: '{}' is relative and no project is open; pass an absolute path",
                           PathToUtf8(path));
        return;
    }

    // The same drive as the watcher's report of a deletion, while the files still exist.
    std::vector<std::filesystem::path> removed;
    std::error_code ec;
    if (std::filesystem::is_directory(target, ec) && !FileSystem::IsLink(target))
        removed = FileSystem::ListFilesUnder(target);
    removed.push_back(target);

    FileChangeEvent event;
    event.Type = FileChangeType::Deleted;
    event.Timestamp = std::filesystem::file_time_type::clock::now();
    for (const std::filesystem::path& file : removed)
    {
        event.Path = file;
        ApplyFileChange(event);
    }
}

GUID AssetManager::RegisterCreatedFile(const std::filesystem::path& file)
{
    if (m_Registry.RefuseUnusedTwin(file))
        return GUID::Null();
    const GUID guid = ResolveAssetGuid(file);
    const SharedPtr<Asset> leftover = guid.IsNull() ? nullptr : GetLoadedAsset(guid, false);
    if (!leftover)
        return guid;
    // Reloaded in place, so that each holder of the asset has the new file. A file that does not load, an empty one
    // for example, leaves the old content: the asset goes, and the next load reads the file.
    SyncResidentAssetPath(guid); // the deleted file can have been moved, and the reload reads the asset's path
    if (ReloadAssetNow(guid) == ReloadOutcome::Reloaded)
        DispatchWithRedirectSources(AssetEvents::AssetReloaded(guid, leftover->GetType(), leftover->GetPath()));
    else
        RetireLoadedAsset(guid);
    return guid;
}

ReloadOutcome AssetManager::ReloadAssetNow(const GUID& guid)
{
    if (guid.IsNull())
        return ReloadOutcome::Failed;

    SharedPtr<Asset> asset;
    {
        std::shared_lock<std::shared_mutex> lk(m_LoadedAssetsMutex);
        auto it = m_LoadedAssets.find(guid);
        if (it == m_LoadedAssets.end())
            return ReloadOutcome::Failed;
        asset = it->second.Instance;
    }

    if (!asset)
        return ReloadOutcome::Failed;

    ScopedThreadAssetManager ctx(this);
    return asset->Reload();
}

AssetLoadHandle AssetManager::CreateLoadHandle(const GUID& assetGuid, AssetLoadResultCallback callback, std::shared_future<SharedPtr<Asset>> future)
{
    AssetLoadHandle handle(assetGuid);
    handle.Future = std::move(future);

    if (callback)
    {
        // Fire the callback as a CONTINUATION on load completion, never from a
        // pool task that parks on the decode future. A task blocked on fut.get()
        // here occupies a pool worker while the decode that fulfills that future
        // is queued on the SAME pool; enough concurrent callback-loads then park
        // every worker and the decodes starve -- the deadlock that wedged
        // ElvenRealm/Demo_unity.scene on a cold-cache open (fresh appdata ->
        // thumbnail/FBX import storm flooding LoadAsset(guid, callback)).
        //
        // Register on the in-flight entry so the completion path
        // (EraseInFlightLoadGeneration -> FirePendingLoadCallbacks) invokes it.
        // If there is no in-flight entry the load already finished (cache/fast
        // path, suppressed, or the no-job-system synchronous path erased it), so
        // resolve immediately on the calling thread.
        std::unique_lock<std::mutex> lock(m_InFlightMutex);
        auto it = m_InFlight.find(assetGuid);
        if (it != m_InFlight.end())
        {
            it->second.Callbacks.push_back(PendingLoadCallback{std::move(callback), handle.Cancelled});
        }
        else
        {
            lock.unlock(); // never invoke user code while holding m_InFlightMutex
            // Prefer the handle's own future once it has settled: the handle
            // and its callback then report the same asset by construction,
            // with no second map lookup a concurrent unload could make
            // disagree. The map read remains the fallback for the case this
            // branch exists to serve -- an in-flight entry that retired
            // before its promise was fulfilled.
            SharedPtr<Asset> asset = handle.IsComplete() ? handle.GetResult() : GetLoadedAsset(assetGuid);
            callback(asset ? Result<SharedPtr<Asset>, AssetError>(std::move(asset))
                           : Result<SharedPtr<Asset>, AssetError>(AssetError::ImportFailed));
        }
    }

    return handle;
}

SharedPtr<Asset> AssetManager::GetLoadedAsset(const GUID& guid, bool pinResidency) const
{
    std::shared_lock<std::shared_mutex> lock(m_LoadedAssetsMutex);
    auto it = m_LoadedAssets.find(guid);
    if (it == m_LoadedAssets.end())
        return nullptr;
    // Promotion must precede any concurrent transient eviction. Do not keep
    // this lock across handle construction or user callbacks.
    if (pinResidency)
        it->second.Pin();
    return it->second.Instance;
}

// ========================================
// IN-FLIGHT TRACKING HELPERS
// ========================================

void AssetManager::SubmitInFlightLoad(const AssetMetadata& metadata,
                                      std::shared_ptr<const std::atomic<AssetLoadPriority>> priority,
                                      std::shared_ptr<std::promise<SharedPtr<Asset>>> promise,
                                      std::shared_ptr<std::atomic<bool>> completed,
                                      std::shared_ptr<std::atomic<bool>> cancelRequested)
{
    const GUID guid = metadata.Guid;

    // The entry's CancelRequested flag is both the pre-submission early-out
    // (checked first thing by the coordinator) and the suppression
    // discriminator in the completion callbacks: a cancelled load is a
    // withdrawn request, not a failure, and must not poison
    // m_SuppressedLoads.
    //
    // Exactly one of the two callbacks fires per pipeline (coordinator
    // contract), including read failures, a cancel and AssetIOService
    // teardown — so the promise cannot strand.
    // A failed load that a change notice marked hands its entry to a new pipeline
    // (LoadAgainIfChangedDuringLoad). The hand-over is the callback's last act, so
    // a resolved future still means that the callback is done with manager state.
    // In both callbacks the promise resolution is deliberately LAST:
    // AssetManager::Shutdown waits on the in-flight futures as its
    // no-decode-touches-a-dead-manager guarantee, so a resolved future must
    // mean the callback is done with manager state.
    m_BatchCoordinator->LoadAsset(
        metadata, std::move(priority), cancelRequested,
        [this, guid, promise, completed, cancelRequested](const SharedPtr<Asset>& asset)
        {
            const bool failed = !asset && !cancelRequested->load(std::memory_order_acquire);
            if (failed)
                MarkLoadFailed(guid);
            // One hold reads the change mark and ends or keeps the entry. A change notice after
            // that hold finds no entry, or marks the new load that the kept entry runs.
            ErasedInFlightLoad erased = EraseInFlightLoadGeneration(guid, completed, failed);
            if (LoadAgainIfChangedDuringLoad(guid, completed, promise, cancelRequested, erased))
                return;
            // A pinned request that joined after registration pins the asset
            // before any requester receives it.
            if (asset && !erased.Transient)
                PinResidency(guid, asset);
            // Read before the promise resolves: the manager can be gone after that.
            JobSystem::WorkStealingThreadPool& pool = *m_JobSystem;
            const bool setNow = (completed ? !completed->exchange(true) : true);
            if (setNow && promise)
                promise->set_value(asset);
            // Continuation: notify LoadAsset(guid, callback) waiters (never from a
            // parked pool worker). Fired AFTER set_value: a downstream callback
            // that (transitively) blocks on this asset's OWN future would wedge
            // this completion thread if fired before resolution.
            // DeliverPendingLoadCallbacks is static (touches no manager state). Shutdown waits
            // for erased.Finishing, which it releases after the last callback.
            DeliverPendingLoadCallbacks(pool, std::move(erased.Callbacks), asset, std::move(erased.Finishing));
        },
        [this, guid, promise, completed, cancelRequested](const String& error)
        {
            const bool failed = !cancelRequested->load(std::memory_order_acquire);
            if (failed)
            {
                if (error.empty())
                    MarkLoadFailed(guid);
                else
                    MarkLoadSuppressed(guid, error);
            }
            ErasedInFlightLoad erased = EraseInFlightLoadGeneration(guid, completed, failed);
            if (LoadAgainIfChangedDuringLoad(guid, completed, promise, cancelRequested, erased))
                return;
            JobSystem::WorkStealingThreadPool& pool = *m_JobSystem;
            const bool setNow = (completed ? !completed->exchange(true) : true);
            if (setNow && promise)
                promise->set_value(nullptr);
            // After set_value (see success path).
            DeliverPendingLoadCallbacks(pool, std::move(erased.Callbacks), nullptr, std::move(erased.Finishing));
        });
}

AssetManager::ErasedInFlightLoad AssetManager::EraseInFlightLoadGeneration(
    const GUID& guid, const std::shared_ptr<std::atomic<bool>>& completed, bool failed)
{
    ErasedInFlightLoad erased;
    std::lock_guard<std::mutex> lock(m_InFlightMutex);
    auto it = FindInFlightGeneration(guid, completed);
    if (it == m_InFlight.end())
        return erased;
    // The new load takes the mark: a failure with no later change notice is then recorded.
    if (failed && it->second.ChangedDuringLoad)
    {
        it->second.ChangedDuringLoad = false;
        erased.LoadAgain = true;
        erased.CurrentGuid = it->first;
        erased.Priority = it->second.Priority;
        return erased;
    }
    // Return callbacks to the caller for delivery after the promise settles,
    // outside this lock. A replacement generation keeps its own callbacks.
    // Counted under this lock: Shutdown's snapshot sees the entry or the count.
    erased.Finishing = HoldFinishingLoad(m_FinishingLoads);
    erased.Callbacks = std::move(it->second.Callbacks);
    erased.Transient = it->second.Transient;
    m_InFlight.erase(it);
    return erased;
}

auto AssetManager::FindInFlightGeneration(const GUID& guid, const std::shared_ptr<std::atomic<bool>>& completed)
    -> decltype(m_InFlight)::iterator
{
    auto it = m_InFlight.find(guid);
    if (it != m_InFlight.end() && it->second.Completed == completed)
        return it;
    // A remap can move the entry, and a new file can reclaim its old GUID.
    // The generation token stays with the load across both identity changes.
    if (!completed)
        return m_InFlight.end();
    return std::find_if(m_InFlight.begin(), m_InFlight.end(),
                        [&completed](const auto& entry) { return entry.second.Completed == completed; });
}

bool AssetManager::LoadInFlightReadReplacedBytes(const GUID& guid) const
{
    auto it = m_InFlight.find(guid);
    return it != m_InFlight.end() && it->second.ChangedDuringLoad;
}

bool AssetManager::LoadAgainIfChangedDuringLoad(const GUID& guid, const std::shared_ptr<std::atomic<bool>>& completed,
                                                const decltype(InFlightEntry::Promise)& promise,
                                                const decltype(InFlightEntry::CancelRequested)& cancelRequested,
                                                ErasedInFlightLoad& erased)
{
    while (erased.LoadAgain)
    {
        AssetMetadata metadata{};
        if (m_Registry.TryGetAssetMetadata(erased.CurrentGuid, metadata))
        {
            // A writer finds the mark by the GUID it knows. After a remap moved the entry,
            // the failure of the bytes from before the change is recorded under the old GUID.
            if (erased.CurrentGuid != guid)
                ClearLoadSuppressed(guid);
            SubmitInFlightLoad(metadata, erased.Priority, promise, completed, cancelRequested);
            return true;
        }
        // With no metadata the load ends as failed. If a change notice marked the entry
        // again since the last hold, the erase keeps it for one more pass.
        erased = EraseInFlightLoadGeneration(guid, completed, true);
    }
    return false;
}

bool AssetManager::IsInFlightLoadTransient(const GUID& guid) const
{
    std::lock_guard<std::mutex> lock(m_InFlightMutex);
    const auto it = m_InFlight.find(guid);
    return it != m_InFlight.end() && it->second.Transient;
}

void AssetManager::PinResidency(const GUID& guid, const SharedPtr<Asset>& asset)
{
    const GUID key = m_Registry.ResolveSessionAlias(guid);
    std::shared_lock<std::shared_mutex> lock(m_LoadedAssetsMutex);
    const auto it = m_LoadedAssets.find(key);
    // A late completion must not promote a replacement loaded under this GUID.
    if (it != m_LoadedAssets.end() && it->second.Instance == asset)
        it->second.Pin();
}

void AssetManager::FirePendingLoadCallbacks(std::vector<PendingLoadCallback>& pending, const SharedPtr<Asset>& asset)
{
    for (auto& pc : pending)
    {
        if (!pc.Callback)
            continue;
        // Skip callbacks whose request was withdrawn with AssetLoadHandle::Cancel().
        if (!pc.Cancelled || pc.Cancelled->load(std::memory_order_seq_cst))
            continue;
        if (asset)
            pc.Callback(Result<SharedPtr<Asset>, AssetError>(asset));
        else
            pc.Callback(Result<SharedPtr<Asset>, AssetError>(AssetError::ImportFailed));
    }
}

void AssetManager::DeliverPendingLoadCallbacks(JobSystem::WorkStealingThreadPool& pool,
                                               std::vector<PendingLoadCallback> pending, const SharedPtr<Asset>& asset,
                                               std::shared_ptr<void> finishing)
{
    if (pending.empty())
        return;
    if (!t_RunsLoadForItself)
    {
        FirePendingLoadCallbacks(pending, asset);
        pending.clear();
        return;
    }
    // The callbacks and their captures go before the count: Shutdown returns only after both.
    pool.EnqueueWork(
        [pending = std::move(pending), asset, finishing = std::move(finishing)]() mutable
        {
            FirePendingLoadCallbacks(pending, asset);
            pending.clear();
            finishing.reset();
        });
}

std::shared_ptr<void> AssetManager::HoldFinishingLoad(const std::shared_ptr<std::atomic<size_t>>& count)
{
    count->fetch_add(1, std::memory_order_relaxed);
    return std::shared_ptr<void>(nullptr,
                                 [count](void*)
                                 {
                                     if (count->fetch_sub(1, std::memory_order_acq_rel) == 1)
                                         count->notify_all();
                                 });
}

void AssetManager::ResolveAndEraseInFlight(const GUID& guid, const SharedPtr<Asset>& result)
{
    // Declared first, so it is released after the callbacks below are destroyed.
    std::shared_ptr<void> finishing;
    std::shared_ptr<std::promise<SharedPtr<Asset>>> promiseToResolve;
    std::vector<PendingLoadCallback> callbacks;
    bool transient = false;
    {
        std::lock_guard<std::mutex> lock(m_InFlightMutex);
        auto it = m_InFlight.find(guid);
        if (it != m_InFlight.end())
        {
            bool setNow = true;
            if (it->second.Completed)
                setNow = !it->second.Completed->exchange(true);
            if (setNow)
                promiseToResolve = it->second.Promise;
            finishing = HoldFinishingLoad(m_FinishingLoads);
            callbacks = std::move(it->second.Callbacks);
            transient = it->second.Transient;
            m_InFlight.erase(it);
        }
    }
    if (result && !transient)
        PinResidency(guid, result);
    // Resolve first, then fire (fire-after): a downstream callback that blocks on
    // this asset's own future must not wedge us before resolution. Firing is
    // static (touches no manager state), so the shutdown invariant holds.
    if (promiseToResolve)
        promiseToResolve->set_value(result);
    FirePendingLoadCallbacks(callbacks, result);
}

void AssetManager::OnGuidRemapped(const GUID& oldGuid, const GUID& newGuid, const std::filesystem::path& path)
{
    if (oldGuid.IsNull() || newGuid.IsNull() || oldGuid == newGuid)
        return;

    // Re-key the loaded-asset map under its own lock.
    {
        std::unique_lock<std::shared_mutex> lock(m_LoadedAssetsMutex);
        m_GuidRemapCount.fetch_add(1, std::memory_order_release);
        auto it = m_LoadedAssets.find(oldGuid);
        if (it != m_LoadedAssets.end())
        {
            LoadedAssetEntry asset = std::move(it->second);
            m_LoadedAssets.erase(it);
            m_LoadedAssets[newGuid] = std::move(asset);
        }
    }

    // Re-key the in-flight entry when the new key is free; if a fresh load
    // already started under the new GUID, the old entry stays and erases
    // itself through the completion callback's generation match. A reload kept
    // for the load follows the identity either way: the load registers its
    // asset under the new GUID.
    {
        std::lock_guard<std::mutex> lock(m_InFlightMutex);
        auto it = m_InFlight.find(oldGuid);
        if (it != m_InFlight.end() && m_InFlight.find(newGuid) == m_InFlight.end())
        {
            InFlightEntry entry = std::move(it->second);
            m_InFlight.erase(it);
            m_InFlight.emplace(newGuid, std::move(entry));
        }
        if (auto requested = m_ReloadsRequestedDuringLoad.extract(oldGuid))
            m_ReloadsRequestedDuringLoad.try_emplace(newGuid, requested->second);
    }

    // Pending reloads, path syncs, and suppression follow the identity.
    {
        std::lock_guard<std::mutex> lk(m_ReloadMutex);
        if (m_PendingReloads.erase(oldGuid) > 0)
            m_PendingReloads.insert(newGuid);
        if (m_PendingPathSyncs.erase(oldGuid) > 0)
        {
            m_PendingPathSyncs.insert(newGuid);
            m_HasPendingPathSyncs.store(true, std::memory_order_release);
        }
    }
    // Active async reloads too (completions posted under the old GUID reach
    // the re-keyed entry through ResolveSessionAlias at drain).
    {
        std::lock_guard<std::mutex> lk(m_ActiveReloadMutex);
        auto it = m_ActiveReloads.find(oldGuid);
        if (it != m_ActiveReloads.end() && m_ActiveReloads.find(newGuid) == m_ActiveReloads.end())
        {
            ActiveReloadEntry entry = std::move(it->second);
            m_ActiveReloads.erase(it);
            m_ActiveReloads.emplace(newGuid, std::move(entry));
        }
    }
    {
        std::lock_guard<std::mutex> lk(m_SuppressedLoadMutex);
        auto it = m_SuppressedLoads.find(oldGuid);
        if (it != m_SuppressedLoads.end())
        {
            SuppressedLoadInfo info = std::move(it->second);
            m_SuppressedLoads.erase(it);
            m_SuppressedLoads.emplace(newGuid, std::move(info));
        }
    }

    m_EventDispatcher.DispatchEvent(AssetEvent(
        AssetEventType::GuidRemapped, newGuid, AssetType::Unknown,
        path, oldGuid.ToString()));
}

size_t AssetManager::GetInFlightLoadCount() const
{
    std::lock_guard<std::mutex> lock(m_InFlightMutex);
    return m_InFlight.size();
}

bool AssetManager::CancelInFlightLoad(const GUID& guid)
{
    std::shared_ptr<std::atomic<bool>> cancelFlag;
    {
        std::lock_guard<std::mutex> lock(m_InFlightMutex);
        auto it = m_InFlight.find(guid);
        if (it == m_InFlight.end())
            return false;
        cancelFlag = it->second.CancelRequested;
    }

    // Flag first: any read/decode claimed from here on defuses itself. Then
    // withdraw queued work — matched by the flag's identity, so a newer load
    // of the same GUID (fresh flag) is never withdrawn by a stale canceller.
    // The withdrawal may fire the load's failure callbacks inline on this
    // thread (they acquire m_InFlightMutex), so no lock is held.
    if (cancelFlag)
        cancelFlag->store(true, std::memory_order_release);
    if (m_IOService)
        m_IOService->CancelRequest(cancelFlag);
    return true;
}

} // namespace GameEngine
