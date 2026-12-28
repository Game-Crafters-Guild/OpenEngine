#pragma once

#include "AssetCore/Asset.h"
#include "AssetCore/AssetRegistry.h"
#include "AssetCore/DepEdge.h"
#include "AssetCore/GUID.h"
#include "AssetCore/Result.h"
#include "AssetCore/SnapshotFingerprint.h"
#include "AssetCore/AssetIgnoreRules.h"
#include "FileSystem/FileIdentity.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace GameEngine
{

// Forward declarations
class ParserRegistry;
class AsyncRegistryCoordinator;
class UnsavedStoreChanges;

namespace AssetDatabase
{
class IAssetStore;
class IAssetDbCache;
struct AssetRecord;
struct FolderShipRuleRecord;
struct RedirectRecord;
struct ReconcileHeal;
enum class StoreFileState : uint8;

// Mirror of the alias in AssetDatabase/IAssetDbCache.h. Declared here (rather
// than including that header) so this Engine public header stays free of the
// AssetDatabase include dir — modules like UI/Scene that pull in
// Assets/AssetRegistry.h don't link AssetDatabase and would otherwise fail to
// resolve the include. std::function only needs IAssetDbCache forward-declared.
using AssetDbCacheFactory = std::function<std::unique_ptr<IAssetDbCache>()>;
} // namespace AssetDatabase

/// How a directory scan ended.
enum class AssetScanStatus : uint8
{
    Complete,  ///< every file of the tree was found, processed and registered
    Partial,   ///< a folder or a file could not be read, and the log names it; every other file is registered
    Failed,    ///< a stage of the scan failed; the result's Error says why
    Cancelled, ///< the registry stopped the scan first; batches it registered before the stop stay registered
};

/// The outcome of a directory scan: the count of files it registered when Complete or Partial, else why it stopped.
struct AssetScanResult
{
    AssetScanStatus Status = AssetScanStatus::Failed;
    size_t RegisteredCount = 0;
    std::string Error;
};

/// What a scan could not read. The log names each folder, and the next start reads it again.
struct AssetScanGaps
{
    /// Gave no list, or a list with an entry that did not tell its kind: nothing at or below them counts as compared.
    std::vector<std::filesystem::path> UnreadFolders;
    /// Hold a file that told nothing about itself.
    std::vector<std::filesystem::path> PartlyReadFolders;

    bool IsEmpty() const { return UnreadFolders.empty() && PartlyReadFolders.empty(); }
};

/// Well-known source alias constants.
/// Use collision-safe names to avoid shadowing local constants in editor modules.
inline constexpr std::string_view kAssetSourceAliasProject = "project";
inline constexpr std::string_view kAssetSourceAliasEditor  = "editor";

struct AssetSourceDesc
{
    // Stable logical source name used by callers (for example: "project", "editor", "package", "mod").
    std::string Alias;
    // Absolute or relative filesystem root for this source.
    std::filesystem::path Root;

    // GUID assignment strategy.
    // true (default): GUIDs are derived deterministically from alias + relative path.
    //   No DB is needed for identity. Suitable for: editor, packages, mods.
    // false: GUIDs are stored in the authoritative DB. New assets get GUID::Generate().
    //   Requires AuthoritativeDbFile to be set. Suitable for: project.
    bool DerivedIdentity = true;

    // Optional authoritative metadata store.
    // For DerivedIdentity=false: required. Stores GUIDs and metadata. Source of truth.
    // For DerivedIdentity=true: optional. Stores type info and KV metadata alongside
    //   derived GUIDs. If empty, metadata is in-memory only.
    std::filesystem::path AuthoritativeDbFile;
    // Directory of the derived SQLite cache for a source with an
    // AuthoritativeDbFile; its parent holds cooked textures (TryGetCacheRoot).
    // Unused without a store. Empty means the store's own directory. For a
    // read-only store such as a shipped .assetmanifest that is what it should
    // be: the export publishes its texture bakes beside the content, the mount
    // reads them from there and never writes. A mount that cooks on a miss needs
    // a writable directory of the host's here.
    std::filesystem::path CacheRoot;

    // Optional published stored-identity manifest (.assetmanifest, same JSONL
    // schema as the store). When set and the file exists, SetupSourceStore
    // loads it and merges its records into the authoritative store at mount,
    // with the MANIFEST winning identity conflicts ({guid, path} bindings) —
    // the manifest is the package's published identity contract; the local DB
    // is the working copy. The registry never writes this file; refreshing it
    // is the explicit publish step (PublishPackageAssetManifest). Used by the
    // mutable stored-identity package mount (extracted packages): set together
    // with DerivedIdentity=false and a writable AuthoritativeDbFile.
    std::filesystem::path IdentityManifestFile;
    // The version of the package that the manifest is part of. A new version can change only the content of files,
    // which the manifest does not name.
    std::string IdentityManifestVersion;

    // Implicit resolution priority. Higher values are checked first during implicit path/GUID resolution.
    // Convention: project ~100, editor ~50, mods ~25.
    int32_t Priority = 0;

    // Folders under Root, relative to it, that hold the source's own interface files (icons,
    // layouts, style sheets) and no content a user assigns to a field. The files stay registered
    // and loadable. Wired: AssetSearchProvider does not list them in an asset picker.
    std::vector<std::filesystem::path> InterfaceFolders;

    // ------------------------------------------------------------------
    // Mount lifecycle flags. Defaults preserve standard project-mount
    // behavior; MakePackageMount sets the read-only/immutable shape used by
    // the packaged Player. Each flag's "Wired:" note below says where it takes
    // effect at runtime.
    // ------------------------------------------------------------------

    // false for Package mounts (manifest-driven, no fs walk needed).
    // Wired: RegisterSource skips the auto ScanDirectoryAsync when false.
    bool RequiresScan = true;

    // true for Package mounts: treats the mount as read-only metadata where
    // assets cannot be added or removed at runtime. Wired: RegisterAsset,
    // UnregisterAsset, TryRenameAssetPath, and TryUnregisterAssetByPath
    // reject + warn when the affected path falls under an immutable source.
    bool IsImmutable = false;

    // Whether per-asset key/value metadata (import settings) may be written
    // into this source's store. Deliberately independent of IsImmutable: a
    // published package's ASSET SET is fixed by its manifest — nothing may be
    // added, removed or renamed — while the import settings of the files that
    // manifest already declares are precisely what the package's author edits.
    // Wired: SetMetaValue and GetImportSettingsOrigin (SourceAcceptsMetaWrites), which
    // also require a store and a writable mount.
    bool AcceptsMetadataWrites = true;

    // true when this source's store file is reachable by other PROCESSES — an
    // engine package's manifest is written by every editor and developer Player
    // built from the same checkout. Wired: SetupSourceStore gives the store an
    // advisory lock beside its file, so two processes' writes cannot land inside
    // one another and each write re-reads the file under that lock and replays
    // its own deltas on top, so neither process rewrites away the other's rows.
    bool StoreIsSharedAcrossProcesses = false;

    // Whether the render path may INFER this source's texture import settings —
    // the color space a data-slot bind records for this session when none
    // is set, and the cook usage every bind widens to serve its slot
    // (WidenTextureCookUsage). False for every published package: its settings
    // are authored and committed with it, so drawing one of its meshes must never
    // author them. Wired: TextureService's EnsureTextureColorSpaceTagged and
    // EnsureTextureCookUsageTagged, through GetDerivedArtifactPolicy.
    bool InfersTextureImportSettings = true;

    // Whether loaders may generate missing derived artifacts in the owning
    // source's cache. Independent of metadata and asset-record mutability:
    // editors and developer Players own writable host caches even for immutable
    // packages. Shipped Player mounts consume their baked artifacts without
    // writing to the install folder. TextureAsset and ModelAsset query this
    // through GetDerivedArtifactPolicy.
    bool CooksDerivedArtifactsOnMiss = true;

    // true for CI / headless / shared-volume scenarios. When true, the registry
    // skips persistent writes (no flush, no snapshot, no file-watcher subscription).
    // Already wired: TickPersistence + Shutdown snapshot write skip when IsReadOnly.
    bool IsReadOnly = false;

    // false for transient/scratch mounts: don't preserve identity for missing
    // assets; just remove the entry instead of marking missing. Wired:
    // TryUnregisterAssetByPath drops to RemoveAsset when the affected
    // source has this flag false (both npStore and project paths).
    bool TracksTombstones = true;

    // false for read-only/remote mounts where we don't want active fs watching
    // (avoids spurious events on networked or virtual filesystems). Wired:
    // AssetManager::RegisterSource skips the FileWatchingService subscription
    // when this flag is false.
    bool RegisterFileWatcher = true;

    // E5 overlap policy: when true, RegisterSource fails loudly if this
    // source's root nests with an existing source root (either direction),
    // as spelled or once symlinks are resolved.
    // Package mounts default to true via MakePackageMount — overlapping
    // mounts remap GUIDs in place, which the packaged Player must never
    // encounter. The legacy project/editor same-root overlap keeps working
    // (both default to false) and is covered by the GuidRemapped event.
    bool RejectOverlappingRoots = false;

    // When TracksTombstones is true, deleting an asset normally tombstones it
    // (MarkMissing=true) to preserve GUID identity in case anything still
    // references it. AggressiveTombstoneCleanup=true upgrades that to: tombstone
    // ONLY if something still references the asset; otherwise actually remove
    // the row from the store. Hygiene over time — long-lived projects accumulate
    // throwaway test assets that nothing references, and they don't need to
    // linger as tombstones. Includes a cascade: when an asset is removed, its
    // outgoing dep edges are re-checked, and any orphaned tombstone (zero live
    // refs, zero path refs, zero produced sidecars) gets removed too. An asset
    // whose file is there stays, also when nothing references it. Ignored when
    // TracksTombstones=false (which always removes anyway).
    bool AggressiveTombstoneCleanup = true;

    // Ghost retention for derived-identity mounts, applied by the startup
    // reconcile pass (see AssetDatabase::ReconcileGhostRetention for the
    // invariants that hold whatever these say). Both defaults keep every ghost
    // forever: a mount collects nothing until it opts in.
    //
    // Sessions a ghost must have been continuously missing before it is
    // collected; 0 disables age-based collection.
    uint32_t GhostRetentionSessions = 0;
    // Collect ghosts the rename matcher can never bind — records the cache
    // holds no fingerprint for, so no tier indexes them and no amount of
    // waiting can heal them.
    bool CollectNeverHealableGhosts = false;
};

/// Source policy for inferred texture settings and derived-artifact generation.
/// Resolved together under one lock. Unknown or unmounted assets permit neither
/// inferred metadata writes nor persistent artifact generation.
struct DerivedArtifactPolicy
{
    bool InfersTextureImportSettings = false;
    bool CooksOnMiss = false;
};

/// Where an asset's import settings come from and what this editor may do with
/// them. Resolved from one source entry under one lock take: an editor asking
/// whether it may write has already paid for the name to put in the refusal.
struct AssetImportSettingsOrigin
{
    /// The owning source's alias ("project", "editor", a package's name). Empty
    /// when no mounted source owns the path.
    std::string SourceAlias;
    /// Whether SetMetaValue on this asset would persist.
    bool Writable = false;
};

/// Lightweight immutable row used by editor indexes that need to enumerate
/// every live asset. Unlike AssetMetadata, this intentionally excludes
/// dependency and subasset vectors so taking a project-wide snapshot does not
/// copy unrelated graph data.
struct AssetIndexRecord
{
    GUID Guid;
    AssetType Type = AssetType::Unknown;
    String TypeId;
    AssetPath Path;
    String Name;
    String Extension;
    std::filesystem::file_time_type LastModified{};
    size_t FileSize = 0;
};

/// The one projection from full metadata down to an index row. Callers that
/// hold an AssetMetadata but must satisfy a record-shaped interface — a
/// single-asset validation against the same filter a bulk index applies — use
/// this rather than re-listing the fields, so the two can never drift.
AssetIndexRecord ToAssetIndexRecord(const AssetMetadata& metadata);

// Immutable manifest-driven mount (Package mount) — the packaged Player's
// asset source. No filesystem walk (assets enumerated from
// <root>/.assetmanifest), no writes, no file watcher. Identity is stored in
// the manifest (DerivedIdentity=false) — the editor derives every GUID at
// build time and bakes {guid, path} into the manifest, so the Player reads
// stable GUIDs verbatim rather than re-deriving. The manifest is the
// authoritative store, like a project DB but read-only.
//
// SetupSourceStore loads <root>/.assetmanifest as the source's JSONL store;
// the lifecycle flags (RequiresScan/IsImmutable/AcceptsMetadataWrites/
// IsReadOnly/TracksTombstones/RegisterFileWatcher) handle the
// read-only-immutable behavior.
inline AssetSourceDesc MakePackageMount(std::string alias,
                                        std::filesystem::path root,
                                        int32_t priority = 25)
{
    AssetSourceDesc d;
    d.Alias = std::move(alias);
    d.Root = root;
    d.DerivedIdentity = false;
    d.AuthoritativeDbFile = root / ".assetmanifest";
    d.Priority = priority;
    d.RequiresScan = false;
    d.IsImmutable = true;
    d.AcceptsMetadataWrites = false;
    d.InfersTextureImportSettings = false;
    d.CooksDerivedArtifactsOnMiss = false;
    d.IsReadOnly = true;
    d.TracksTombstones = false;
    d.RegisterFileWatcher = false;
    d.RejectOverlappingRoots = true;
    return d;
}

// Use fully qualified JobSystem types to avoid conflicts

// AssetMetadata is now defined in AssetCore/Asset.h

/**
 * @brief Central registry for all assets in a project: maps filesystem paths to
 *        stable asset GUIDs and the metadata/dependency graph built around them.
 *
 * Identity model (DB-derived-from-path, no .meta sidecars):
 *  - An asset's GUID is DERIVED deterministically from its source alias + canonical
 *    relative path (GUID::Derive) for derived-identity mounts (editor, packages,
 *    mods); for the project mount the same derived id is the default while the
 *    AssetDatabase (AssetDatabase.assetdb) is a committed, git-friendly file of
 *    type/KV metadata and folder ship rules. It is NOT the source of truth for
 *    identity, but its settings exist nowhere else, so it is not delete-safe.
 *    No asset has a ".meta" sidecar file beside it carrying its GUID or
 *    settings. The ".meta" extension is filtered in exactly one authoritative place —
 *    AssetIgnoreRules (AssetCore/AssetIgnoreRules.cpp), which every scan /
 *    registration enumeration path consults — so .meta files are never registered.
 *  - Per-asset key/value metadata (e.g. the texture color-space and swizzle
 *    overrides, keys "assets.texture.colorSpace"/"assets.texture.swizzle") lives
 *    in the AssetDatabase KV store keyed by GUID, reached via TryGetMetaValue /
 *    SetMetaValue. "Meta" in those names refers to DB metadata, not a file.
 *
 * The REAL sidecars that DO exist are a separate, unrelated concept: the
 * humanoid-rig JSON written next to a model (ModelAsset SidecarPathForModel).
 * It is an authored/derived content product, not an identity sidecar.
 */
class AssetRegistry
{
  public:
    AssetRegistry();
    ~AssetRegistry();

    // ------------------------------------------------------------------
    // Derived-cache factory injection.
    //
    // The concrete derived cache (SQLite) lives in a separate library that
    // only editor/tooling/test targets link, so the engine + standalone
    // Player ship no SQL engine. Those targets call SetAssetDbCacheFactory
    // once at startup to register the implementation; runtimes that never
    // register one (the Player) run fully cache-less — every cache call site
    // already degrades gracefully to "continuing without cache".
    // ------------------------------------------------------------------
    static void SetAssetDbCacheFactory(AssetDatabase::AssetDbCacheFactory factory);

    // ------------------------------------------------------------------
    // Lifecycle
    // ------------------------------------------------------------------

    /**
     * @brief Infrastructure-only initialization (type registry, async coordinator).
     *
     * Does NOT register any sources, load any DB, or start any scans.
     * Call RegisterSource() afterwards to add sources.
     */
    bool Initialize(JobSystem::WorkStealingThreadPool* jobSystem = nullptr);

    /**
     * @brief Convenience: initialize infrastructure + register a "project" source.
     *
     * Equivalent to Initialize(jobSystem) followed by
     * RegisterSource({Alias="project", DerivedIdentity=false, Root=assetRoot,
     *                  AuthoritativeDbFile=dbFile, CacheRoot=cacheRoot, Priority=100}).
     */
    bool Initialize(const std::filesystem::path& assetRoot,
                    JobSystem::WorkStealingThreadPool* jobSystem = nullptr,
                    const std::filesystem::path& authoritativeDbFile = {},
                    const std::filesystem::path& cacheRoot = {});

    /**
     * @brief Shutdown registry (flushes all source stores, clears all state).
     * Waits until each source's background save in flight ends, because one store has one writer at a time.
     * Do not call it from inside a save of a source store.
     */
    void Shutdown();

    // ------------------------------------------------------------------
    // Source management (unified model)
    // ------------------------------------------------------------------

    /**
     * @brief Register a new asset source.
     *
     * Validates alias/root, loads DB (if configured via AuthoritativeDbFile),
     * runs reconciliation for stored-identity sources, populates hot caches, and starts a directory scan.
     * "project" is a valid alias (no longer reserved).
     */
    bool RegisterSource(const AssetSourceDesc& source);

    /**
     * @brief Block until a source's startup directory scan finishes.
     *
     * No-op when the alias is unknown, the source has RequiresScan=false, or no
     * scan was started (for example synchronous scan without a job system).
     * Empty alias waits for all sources that have an in-flight scan.
     */
    void WaitForStartupScan(std::string_view sourceAlias = std::string_view(kAssetSourceAliasProject));

    /**
     * @brief Non-blocking: true while the source's startup (or rebind) directory
     * scan is still registering files. False when it finished, was waited on,
     * or never started.
     */
    bool IsStartupScanRunning(std::string_view sourceAlias) const;

    /**
     * @brief Post-scan reconcile for a derived-identity source.
     *
     * Called by the scan pipeline's registry-update tail with the scanned
     * directory, before the scan's count promise resolves — anything waiting
     * on StartupScanFuture observes a fully reconciled registry. Matches the
     * derived source whose root equals scanDirectory (partial-directory scans
     * match nothing and no-op). Missing observations are written to the
     * source's per-machine derived cache. Offline renames are healed by
     * matching absentees against the unpaired files that the cache lists: the
     * files that this scan, or an earlier scan that was stopped, registered
     * without a store row. Heals DO write the journaled store: a redirect
     * old→new, migrated kv, and the ghost record's removal. Healed ghosts are
     * also dropped from the in-memory registry so lookups chase the redirect
     * instead of a stale resident record.
     *
     * With gaps no ghost is collected, because its new path can be in one of them. The close
     * gives the folders of the gaps no proven time.
     */
    void ReconcileDerivedSourceAfterScan(const std::filesystem::path& scanDirectory, const AssetScanGaps& gaps);

    /**
     * @brief Unregister a source by alias.
     *
     * Flushes its store, clears its hot-cache entries from m_Assets/m_PathToGuid,
     * and removes it from the sources list.
     */
    bool UnregisterSource(std::string_view sourceAlias);

    /**
     * @brief Whether a background save still owns this source's store.
     *
     * Unregistering or rebinding a source destroys objects an in-flight save
     * holds raw pointers to, so those calls must not run while this is true.
     * They enforce that themselves by waiting; a caller on a thread that must
     * not block — the one running the frame — polls this instead and defers
     * its own work until it clears.
     */
    bool IsSourceFlushInProgress(std::string_view sourceAlias) const;

    /**
     * @brief Rebind a source to a new root (and optionally new DB location).
     *
     * Flushes old store, clears old hot-cache entries, loads new store, reconciles,
     * populates hot caches, and starts a new scan. Other sources are untouched.
     */
    bool RebindSource(std::string_view sourceAlias, const AssetSourceDesc& newDesc);

    /**
     * @brief Collect all GUIDs belonging to a source (for ejection during rebind/unregister).
     */
    std::vector<GUID> GetAssetsForSource(std::string_view sourceAlias) const;

    /// @brief An asset in memory and the file that it was read from.
    struct AssetInMemory
    {
        GUID Guid;
        std::filesystem::path File;
    };

    /**
     * @brief The assets of @p inMemory that have no record and whose file lies under the root of a source.
     * The record of a file goes when the file is deleted; its asset stays in memory. A relative File is in no source.
     */
    std::vector<GUID> FindUnrecordedAssetsOfSource(std::string_view sourceAlias,
                                                   std::span<const AssetInMemory> inMemory) const;

    /**
     * @brief Snapshot all currently registered sources.
     */
    std::vector<AssetSourceDesc> GetRegisteredSources() const;

    /**
     * @brief Visit the authoritative store records (identity + kv) of one
     * source, tombstones included (rec.missing == true). Returns false when
     * the alias is unknown or the source has no store configured.
     *
     * Used by package publishing (PublishPackageAssetManifest) to snapshot a
     * mounted package's identity without exposing the store in this header.
     * The visitor runs outside the registry lock against a copied record
     * vector, so it may safely call back into the registry.
     */
    bool VisitSourceStoreRecords(
        std::string_view sourceAlias,
        const std::function<void(const AssetDatabase::AssetRecord&)>& visitor) const;

    /// The files in `folder` that the store of the source has no record of, or that it takes for deleted, relative to
    /// `folder`. It walks the folder and skips what the startup scan skips. Empty when the alias is unknown or the
    /// source has no store.
    std::vector<std::string> FindFilesWithoutRecord(std::string_view sourceAlias,
                                                    const std::filesystem::path& folder) const;

    /// Whether `manifest` gives each asset the path that the manifest at the mount gave it, or the last one that this
    /// session saved. A source without a manifest has no such paths.
    bool HasPublishedPaths(std::string_view sourceAlias, const AssetDatabase::IAssetStore& manifest) const;

    /// Saves the rows of `manifest` as `file`, the published manifest of the source, for the version `packageVersion`
    /// of the package. From then on the source takes its GUIDs from this manifest, as after a mount with it. When
    /// `file` is the table itself, as for a package of the engine, the save joins what other processes wrote there.
    bool SavePublishedManifest(std::string_view sourceAlias, AssetDatabase::IAssetStore& manifest,
                               const std::filesystem::path& file, const std::string& packageVersion,
                               std::string* outError);

    /// The redirects in the store of one source. Empty when the alias is unknown or the source has no store.
    std::vector<AssetDatabase::RedirectRecord> ListSourceRedirects(std::string_view sourceAlias) const;

    /**
     * @brief The folder ship rules that the store of one source holds. Empty when the alias is
     * unknown or the source has no store.
     */
    std::vector<AssetDatabase::FolderShipRuleRecord> ListSourceFolderShipRules(std::string_view sourceAlias) const;

    /**
     * @brief The lines of one source's store that name a folder ship rule but hold no valid one, as written.
     * Empty when the alias is unknown or the source has no store.
     */
    std::vector<std::string> ListSourceUnreadableFolderShipRules(std::string_view sourceAlias) const;

    /**
     * @brief The source that holds the absolute `path`, and `path` relative to its root in the spelling of `path`.
     * Where roots nest, the first source by priority whose root holds `path` wins.
     * False when no registered source holds `path`.
     */
    bool TryFindSourceOf(const std::filesystem::path& path, std::string& outAlias, std::string& outRelativePath) const;

    /**
     * @brief `path` relative to the root of its source, as a setting or a scene stores it: UTF-8 with '/'. A path
     * that is written with the target of a link counts; one outside the roots reads the disk to find that out.
     * Empty for a path that no registered source holds, and for a root itself.
     */
    std::string GetPathInSource(const std::filesystem::path& path) const;

    /**
     * @brief Sets the ship rule text of `folder` (relative to the root of `sourceAlias`; "" is the root) in the
     * store of that source, and marks the store for a save. False when the alias is unknown, the source takes no
     * metadata writes, or the store refuses the text.
     */
    bool SetSourceFolderShipRule(std::string_view sourceAlias, const std::string& folder, const std::string& ship);

    /**
     * @brief Removes the ship rule of `folder` from the store of `sourceAlias`, and marks the store for a save.
     * True when the folder has no rule after the call.
     */
    bool ClearSourceFolderShipRule(std::string_view sourceAlias, const std::string& folder);

    /**
     * @brief Deterministic GUID for a path under a derived-identity source,
     * computed WITHOUT the source being registered. Exactly the derivation a
     * mounted derived-identity source (project, dev packages) performs, so a
     * build can attribute a dangling scene reference to a disabled package by
     * deriving over that package's (unmounted) asset tree. Null on bad inputs.
     */
    static GUID DeriveGuidForSourcePath(std::string_view sourceAlias,
                                        std::string_view relativePath);

    /// The key of a note in the row of a published file that a rename took away from its path in the manifest: that
    /// path. A new version can move a file too, and only the note tells that a person chose the path.
    static constexpr const char* kRenamedFromKvKey = "package.renamedFrom";

    /**
     * @brief Resolve the project-wide derived-artifact cache root (typically
     * <ProjectRoot>/.Cache/) for the source that owns the given GUID.
     * Each derived-artifact subsystem appends its own subdir name under
     * this root — AssetDatabase/, Shaders/, MeshBvh/, etc. — so they all
     * sit as siblings instead of nesting inside AssetDatabase's folder.
     *
     * Returns nullopt for derived-identity sources whose AssetSourceDesc::
     * CacheRoot is empty, or for unknown GUIDs.
     */
    std::optional<std::filesystem::path> TryGetCacheRoot(const GUID& guid) const;

    // The owning source's texture inference and derived-artifact policy under one
    // lock take. Unknown or unmounted assets refuse both; explicit source
    // ownership wins over root overlap.
    DerivedArtifactPolicy GetDerivedArtifactPolicy(const GUID& guid) const;

    /**
     * @brief Path-based variant of TryGetCacheRoot. Used by derived-artifact
     * stores during AssetDestroyed handling: by the time the event fires
     * the GUID has been erased from m_Assets, but AssetEvent carries the
     * path so the cache file location can still be computed.
     */
    std::optional<std::filesystem::path> TryGetCacheRoot(const std::filesystem::path& absPath) const;

    /**
     * @brief Whether loader output describing the asset at absPath (a model's
     * imported materials) may be recorded in its source's derived cache.
     *
     * False when the owning source's content is fixed (IsImmutable or
     * IsReadOnly: a published package, or a packaged game whose cache root is
     * its install directory) and when no source owns the path. Ask this, not
     * whether TryGetCacheRoot answers: a manifest mount has a cache root too.
     */
    bool AcceptsDerivedRecords(const std::filesystem::path& absPath) const;

    /**
     * @brief FNV-1a-64 of every byte of absPath, or nullopt when it cannot be read. A project file whose size, write
     * time and file id equal its record is not read (an edit that keeps all three is not seen). A record lasts the
     * session, or longer with the fingerprint cache. Any thread may call it; a read blocks it but takes no registry lock.
     */
    std::optional<uint64_t> TryGetWholeFileHash(const std::filesystem::path& absPath) const;

    /// What the registry holds in memory for a project file's whole-file hash.
    struct WholeFileRecord
    {
        FileSystem::FileFacts Facts;
        /// The hash of every byte at Facts that TryGetWholeFileHash returns; nullopt when no load asked for it.
        std::optional<uint64_t> WholeFileHash;
        /// The fingerprint that the scan records (SnapshotFingerprint::ReadHash); empty when none.
        std::string Fingerprint;
    };

    /**
     * @brief The record of the project file absPath, or nullopt. Reads no file and takes the registry's shared lock.
     * The record is current only while the file's facts equal record.Facts.
     */
    std::optional<WholeFileRecord> FindWholeFileRecord(const std::filesystem::path& absPath) const;

    /**
     * @brief Records the facts, whole-file hash and fingerprint of the project file absPath under one writer lock;
     * any other file records nothing. Reads no file. When the record had other facts and guid is not null, queues
     * the cache row that Shutdown writes. A texture load's step records what its reads found here.
     */
    void RecordWholeFileHash(const GUID& guid, const std::filesystem::path& absPath, const FileSystem::FileFacts& facts,
                             uint64_t wholeFileHash, std::string fingerprint) const;

    /**
     * @brief Set parser registry for asset type detection
     */
    void SetParserRegistry(ParserRegistry* parserRegistry);

    /**
     * @brief Register an asset.
     * A path that reaches a source root through a symbolic link registers under its
     * resolved spelling. The path lookups and the meta value calls accept both spellings.
     */
    bool RegisterAsset(const std::filesystem::path& path);

    /**
     * @brief Register an asset with explicit source ownership.
     *
     * When @p preferredSourceAlias names a derived-identity source whose root
     * contains @p path, the asset is assigned a deterministic derived GUID from
     * that source's namespace instead of the project's stored identity.  If the
     * asset was already registered under a different GUID (e.g. from the project
     * scan), the in-memory maps are remapped to the derived GUID so that
     * UIHotReload bindings, loaded-asset caches, and file-watcher events all
     * agree on a single stable identity.
     *
     * Ownership is recorded so that `GetAssetsForSource` / `RebindSource` /
     * `UnregisterSource` only eject assets belonging to the correct source,
     * even when multiple sources share the same physical root.
     */
    bool RegisterAsset(const std::filesystem::path& path, std::string_view preferredSourceAlias);

    /**
     * @brief Notification for in-place GUID remaps (E5).
     *
     * Fired when an overlapping source re-claims an already-registered path
     * (RegisterAsset(path, preferredSourceAlias) reassigning the derived
     * GUID), and when registering a path releases a rename-kept identity
     * (TryHealRenameKeptIdentityLocked migrating the renamed asset onto its
     * own path-derived GUID). Invoked AFTER the registry maps are consistent
     * and OUTSIDE the registry lock. AssetManager installs one at Initialize
     * to atomically re-key its loaded-asset / in-flight maps — the fix for
     * the historical "overlapping-source load flake".
     */
    using GuidRemapCallback = std::function<void(const GUID& oldGuid,
                                                 const GUID& newGuid,
                                                 const std::filesystem::path& path)>;
    void SetGuidRemapCallback(GuidRemapCallback callback);

    /**
     * @brief Register asset with pre-computed metadata (for async operations)
     */
    bool RegisterAssetMetadata(const AssetMetadata& metadata);

    /**
     * @brief Batched RegisterAssetMetadata for the scan fan-in (E2).
     *
     * Same per-asset semantics as RegisterAssetMetadata (ownership routing,
     * immutable-source gate, fingerprint persistence), restructured for
     * throughput: expensive per-file work (classification, hashing, store
     * upserts) runs without the registry lock, derived-cache rows land in one
     * SQLite transaction per batch, and the in-memory maps are committed
     * under a single writer-lock acquisition for the whole batch.
     *
     * Entries must carry a resolved (non-null) Guid. Returns the number of
     * assets registered into the in-memory maps.
     *
     * In a source with derived identity, the cache row of an entry that had
     * no store record before this batch is marked as unpaired:
     * ReconcileDerivedSourceAfterScan compares it with the absentees.
     *
     * scanReadMark is the Mark() of the ScanRead that the scan which read the batch opened.
     * The batch then skips each path that the registry removed or bound again after that read, and keeps the file
     * size and time that a record took after that read.
     */
    size_t RegisterAssetMetadataBatch(
        Vector<AssetMetadata>&& batch,
        std::optional<uint64_t> scanReadMark = std::nullopt);

    /**
     * @brief One open scan read of the disk. It ends at End() or at its destruction, once.
     *
     * While a read is open, the registry records each path that it removes or binds again, so that
     * RegisterAssetMetadataBatch does not change the binding of a path changed after the read.
     * A move hands the read on; the moved-from object ends nothing.
     */
    class ScanRead
    {
      public:
        ScanRead(ScanRead&& other) noexcept;
        ~ScanRead() { End(); }
        ScanRead(const ScanRead&) = delete;
        ScanRead& operator=(const ScanRead&) = delete;
        ScanRead& operator=(ScanRead&&) = delete;

        /// The read mark that RegisterAssetMetadataBatch takes.
        uint64_t Mark() const { return m_Mark; }
        /// Ends the read. Later calls do nothing.
        void End();

      private:
        friend class AssetRegistry;
        ScanRead(AssetRegistry& registry, uint64_t mark) : m_Registry(&registry), m_Mark(mark) {}
        AssetRegistry* m_Registry;
        uint64_t m_Mark;
    };

    /// Opens a scan read before the scan reads the disk.
    ScanRead BeginScanRead();

    /**
     * @brief Test hook: RegisterAssetMetadataBatch calls it after its first path check and before
     * its store and cache writes, with no lock held. Empty in production. Set it while no scan runs.
     */
    void SetBeforeBatchStoreWritesForTest(std::function<void()> hook) { m_BeforeBatchStoreWritesForTest = std::move(hook); }

    /**
     * @brief Number of warm-start snapshot records loaded for a source.
     *
     * Returns the count of (path, mtime, size, fileId) records loaded from
     * <cacheRoot>/watcher.snapshot.bin at SetupSourceStore time. 0 if no
     * snapshot was found, the source has no cache, or the source alias
     * doesn't match a registered source. Used by tests + diagnostics to
     * verify the warm-start data flow (Phase 5 step 2a writes, step 2b
     * loads). A non-zero count after Initialize on a project that's been
     * shut down at least once means the data round-trip is working; the
     * actual reconcile-path use of those records is a future optimization.
     */
    size_t GetSnapshotRecordCount(std::string_view sourceAlias) const;

    /**
     * @brief Compute the canonical relative path used as a key in the registry
     *        and the snapshot map. Public so the async scan path can match
     *        snapshot keys without duplicating the normalization logic.
     *
     * Containment and spelling are decided separately. Containment compares
     * the two paths element by element in the identity domain, so it holds
     * however either side is spelled. The tail is then emitted verbatim
     * from `assetPath`, because this string is joined back onto a root to
     * reopen the file. Callers needing a spelling-blind key run the result
     * through AssetPaths::FoldStorePathKey, as the store does with its rows.
     *
     * Returns false when the path is not strictly inside the asset root.
     */
    static bool TryComputeCanonicalRelativePath(const std::filesystem::path& assetRoot,
                                                const std::filesystem::path& assetPath,
                                                std::string& outCanonical);

    /**
     * @brief Return how many files the most recent reconcile pass reused a
     *        hash for from the warm-start snapshot. Test-only diagnostic for
     *        Block D — confirms the delta-scan code path actually fires on
     *        round-trip rather than silently no-op'ing.
     *
     * Returns 0 if no reconcile has run yet, the source alias doesn't match,
     * or the source had no snapshot. The counter is per-source (not
     * cumulative across multiple registrations).
     */
    size_t GetLastReconcileHashesReused(std::string_view sourceAlias) const;

    /**
     * @brief Explicitly register an asset by path and return its GUID.
     *
     * The caller-driven discovery API for paste-path / drag-drop / CLI cook
     * flows where the file may not have been observed by a scan or
     * FileWatcher event yet. Combines RegisterAsset + GetAssetGUID into a
     * single call returning a typed Result so callers handle the failure
     * shape explicitly instead of "did register succeed?" + "is GUID null?".
     *
     * On success the returned Result holds the (newly-derived or
     * already-registered) GUID. On failure:
     *   AssetError::MountUnavailable — no source contains @p path (path
     *      is outside any registered mount root or registry not Initialized).
     *   AssetError::Missing — RegisterAsset succeeded but GUID resolution
     *      came back null (should not normally happen; defensive).
     *
     * Idempotent for paths already registered (returns the existing GUID).
     */
    Result<GUID, AssetError> RegisterAssetByPath(const std::filesystem::path& path);

    /**
     * @brief Unregister an asset
     */
    void UnregisterAsset(const GUID& guid);

    /**
     * @brief Get asset metadata by GUID
     */
    bool TryGetAssetMetadata(const GUID& guid, AssetMetadata& outMetadata) const;

    /**
     * @brief True when TryGetAssetMetadata finds a record for this GUID: directly, through a
     * redirect, or through a redirect to it. Copies no metadata.
     */
    bool HasAssetMetadata(const GUID& guid) const;

    /**
     * @brief The path of the record that TryGetAssetMetadata finds, empty when there is none.
     * Copies the path alone, for a caller that asks for many assets.
     */
    AssetPath FindAssetPath(const GUID& guid) const;

    /**
     * @brief The file that the project uses in place of `file`; empty when `file` can be the file of an asset.
     *
     * Two files can have one key: "Strasse.png" and "Straße.png", and "a.png" and "A.png" where the disk tells letter
     * case apart. An asset has one file, so the asset keeps the file that it has. `file` can be missing. The disk is
     * read only when the asset's path has other letters than `file`.
     */
    AssetPath FindUsedTwin(const std::filesystem::path& file) const;

    /**
     * @brief True when `file` is there and FindUsedTwin finds the twin that keeps it from being an asset.
     * The log names the two files once, with what to do.
     */
    bool RefuseUnusedTwin(const std::filesystem::path& file);

    /**
     * @brief The path of a project's asset in the letters of its file, also when the file is gone: the one of its row
     * in the table, else the one that it had when it went away in this session. An asset that nothing else needs loses
     * its row with its file. Empty when neither path is known.
     */
    std::filesystem::path FindLastKnownPath(const GUID& guid) const;

    /**
     * @brief True when the asset that TryGetAssetMetadata finds has a file.
     * In a project and in an open package: a file on the disk or in the mounted content. The table keeps the row of a
     * file that is gone, and a start makes a record for each row, so a record alone does not tell. In a package with a
     * fixed manifest and in an exported game (AssetSourceDesc::IsImmutable): the row, because an export ships the
     * cooked form of a picture and not the file that the row names.
     * Keeps the answer of an asset that has a file, until a registration or a change of the file. Asks the disk each
     * time for an asset that has none. It holds the registry's lock while it asks, so do not call it in the loop of a
     * frame.
     */
    bool HasAssetFile(const GUID& guid);

    /**
     * @brief Get asset metadata by path
     */
    bool TryGetAssetMetadata(const std::filesystem::path& path, AssetMetadata& outMetadata) const;

    /**
     * @brief Get GUID for asset path
     */
    GUID GetAssetGUID(const std::filesystem::path& path) const;

    /**
     * @brief GUID registered at path as spelled, or null. Reads only the path map: unlike GetAssetGUID, it does not
     * resolve the symbolic links of a path under no source root, so it reads no file.
     */
    GUID FindRegisteredGuid(const std::filesystem::path& path) const;

    /**
     * @brief Get an existing GUID for an on-disk asset path, or create one if absent.
     *
     * Intended for high-throughput scanners that already validated ignore rules and file existence.
     * This avoids doing expensive per-file work (hashing/fingerprinting) during bulk scans.
     */
    GUID GetOrCreateAssetGUID(const std::filesystem::path& path);

    /**
     * @brief Get all assets of a specific type
     */
    Vector<GUID> GetAssetsByType(AssetType type) const;

    /**
     * @brief Get the assets of a specific type that the project source holds, without those of the editor and packages.
     *
     * Ask the references of these alone (GetDependencies): the registry stores what it reads there in the cache of the
     * project, whatever source the asset is from.
     */
    Vector<GUID> GetProjectAssetsByType(AssetType type) const;

    /**
     * @brief Get one lock-consistent, lightweight snapshot of every live asset.
     *
     * This is the bulk read path for search and browsing indexes. It replaces
     * repeated GetAssetsByType + TryGetAssetMetadata calls, which otherwise
     * walk the registry and acquire its shared lock once per asset.
     */
    Vector<AssetIndexRecord> GetAssetIndexSnapshot() const;

    /**
     * @brief Get a snapshot of the active ignore rules (defaults + <AssetRoot>/.assetignore).
     * This is used by background scanners to avoid indexing tool/build/generated folders.
     */
    AssetIgnoreRules GetIgnoreRulesSnapshot() const;

    /**
     * @brief Get the number of registered assets (thread-safe)
     */
    size_t GetAssetCount() const;

    /**
     * @brief Resolve a GUID through any configured redirects.
     * If no redirect exists, returns the input GUID. When the last redirect leads to another file than
     * `guid` names, or to none, returns the own GUID of the asset that `guid` names. A table of loaded
     * assets keys by ResolveRecordGuid instead: after a rename, the record keeps the GUID this resolves
     * away from.
     */
    GUID ResolveGuid(const GUID& guid) const;

    /**
     * @brief The GUID that holds the record of the asset `guid` names: the GUID that
     * TryGetAssetMetadata(guid) returns in AssetMetadata::Guid. The asset manager keeps a loaded
     * asset under this GUID. A rename keeps the record under the old GUID for the session and
     * redirects the old GUID to the new path's GUID, so both GUIDs resolve to the old one. When
     * no record exists, the result is ResolveGuid(guid).
     */
    GUID ResolveRecordGuid(const GUID& guid) const;

    /// The GUID that the project source derives for `path`: the GUID that the asset at `path` gets when the project
    /// opens again. A renamed asset keeps its old GUID until then. Null for a path outside the project source, or
    /// when that source does not derive GUIDs.
    GUID GetDerivedAssetGUID(const std::filesystem::path& path) const;

    /**
     * @brief Every GUID whose redirect chain leads to `resolvedGuid`, directly or through other
     * redirects; `resolvedGuid` itself is never included, even inside a redirect cycle. Empty, at
     * the cost of two atomic loads, when no source has redirects. Served from the reverse index of
     * each table, so the cost follows the result, not the size of the redirect table.
     */
    std::vector<GUID> FindRedirectsTo(const GUID& resolvedGuid) const;

    /**
     * @brief The identity a GUID carries through this session's remap
     * aliases — the E5 reassign and the rename-kept-identity heal, which
     * migrate a record to another GUID and alias the old one to it.
     *
     * A GUID with a primary record is its own identity: a registration
     * retires the alias the GUID left behind, so only alias-only GUIDs chase.
     * Identity for GUIDs never remapped. The registry is the single owner of
     * this table; a load pipeline that captured a GUID before a remap resolves
     * it here at completion, which lands the result under the current key only
     * while the captured GUID has no primary record — once a new file claims
     * it, the captured GUID resolves to that primary (AssetManager::OnGuidRemapped
     * states the consequence).
     */
    GUID ResolveSessionAlias(const GUID& guid) const;

    /**
     * @brief Resolve a `<alias>:<relativePath>` URL to a registered asset GUID.
     *
     * Used by code paths that want to point at an asset shipped under a
     * specific source mount without hard-coding the absolute path. For
     * example: `editor:SkeletonProfiles/HumanoidStandard.profile.json`
     * resolves through the editor mount.
     *
     * The leading `<alias>:` is required; without it the function returns
     * a default-constructed GUID. If the alias matches no registered source,
     * or the file isn't registered under that source, returns a
     * default-constructed GUID.
     *
     * Resolution is alias-scoped: a path that exists under both the project
     * mount and the editor mount but is requested via `editor:` returns the
     * editor-mount asset, NOT a fall-through to project.
     */
    GUID ResolveByAlias(std::string_view aliasUrl) const;

    /**
     * @brief Get the assets that this asset directly depends on (derived reference index).
     * `namedGuid` can be a GUID that a redirect leads away from, as a file names it.
     * Returns an empty list if the derived cache is unavailable.
     */
    Vector<GUID> GetDependencies(const GUID& namedGuid);

    /**
     * @brief Re-extract this asset's dependencies from its file NOW and return them.
     *
     * GetDependencies is lazy AND never invalidated on file edits: an asset
     * whose edges were extracted before a reference was authored keeps the
     * stale (possibly empty) edge set. Correctness-critical consumers — the
     * build pipeline's asset collector walking the scenes being shipped —
     * re-extract here instead of trusting the cache. Persists the fresh edges
     * to the derived cache (same as the lazy path) and returns the extracted
     * targets directly, so the result does not depend on cache availability.
     */
    Vector<GUID> RefreshDependencies(const GUID& assetGuid);

    /**
     * @brief Re-extract this asset's dependencies from its file NOW and return its edges
     * (kind + field locator + target), path-form edges resolved as RefreshDependencies resolves them.
     *
     * For a consumer that must know which field holds a reference and must be right whether or
     * not the derived cache is available. A file that no parser handles gives edges with a target only.
     */
    std::vector<DepEdge> RefreshDependencyEdges(const GUID& namedGuid);

    /**
     * @brief The parser's error when the asset's file did not parse at its last dependency extraction, else empty.
     *
     * The edges of such a file are not known, so a consumer that ships the file can warn. The registry itself
     * logs nothing, so a file that an editor reads while it is half written gives no log line.
     */
    std::string GetDependencyParseError(const GUID& namedGuid) const;

    /**
     * @brief Get the assets that reference this asset (reverse edge query).
     * Returns an empty list if the derived cache is unavailable.
     */
    Vector<GUID> GetDependents(const GUID& assetGuid) const;

    /**
     * @brief Get the full dep-edge list (kind + locator + target) for an asset,
     * with path-form edges resolved to GUIDs where the path-target is registered.
     *
     * Edges with `Target.IsNull() && !TargetPath.empty()` after this call are
     * unresolved — the path-target wasn't found in any mount. Phase 4 retarget
     * UX uses this signal to show "missing reference" rows.
     * Reads the derived cache only: returns an empty list if the cache is unavailable.
     */
    std::vector<DepEdge> GetResolvedDependencyEdges(const GUID& assetGuid) const;

    /**
     * @brief Resolve a canonical mount-relative path to its registered GUID.
     *
     * Looks up the path through the same map AssetMetadata::Path uses. Returns
     * GUID::Null() if no asset is registered at that path. Pure read; takes a
     * shared lock on the registry.
     */
    GUID ResolvePathTarget(std::string_view canonicalRel) const;

    // -------------------------------------------------------------------------
    // Provenance: importer-time "produced_by" relationships.
    //
    // Distinct from the runtime dep graph (GetDependencies / GetDependents).
    // Provenance answers "what asset was this produced from during import?" —
    // e.g. ExportModelMaterials writes Materials/X.material from a glb;
    // RegisterProvenance(materialGuid, modelGuid, "ExportModelMaterials")
    // records that lineage so the editor can surface it (delete-confirm
    // dialog, reimport flow, asset panel "produced from X" badge).
    //
    // Backed by the v6 provenance table on the project source's SQLite
    // cache; mirrored by an in-memory cache populated lazily on first
    // touch (no warm-start cost when the feature is unused).
    // -------------------------------------------------------------------------

    /**
     * @brief Register an importer-time produced->producer relationship.
     *
     * Both GUIDs must be registered with the registry. Idempotent: re-registering
     * the same produced GUID with a different producer overwrites (the schema's
     * 1:1 produced->producer cardinality is enforced by the SQLite PK).
     *
     * @return true on success; false on null GUIDs or unregistered inputs.
     */
    bool RegisterProvenance(const GUID& produced,
                            const GUID& producer,
                            std::string_view importerId);

    /**
     * @brief Drop the provenance row for the produced GUID.
     *
     * Called from the SQLite-asset-row removal paths (not from MarkMissing
     * tombstoning — provenance survives tombstones). Idempotent — no-op if
     * no row exists.
     */
    void UnregisterProvenance(const GUID& produced);

    /**
     * @brief List the assets this producer wrote during import.
     *
     * Returns an empty list if the producer has no recorded provenance.
     */
    Vector<GUID> GetProducedAssets(const GUID& producer) const;

    /**
     * @brief Find the producer that wrote this produced asset, if any.
     *
     * Returns GUID::Null() if the asset has no recorded producer
     * (i.e. it was authored, not produced).
     */
    GUID GetProducer(const GUID& produced) const;

    /**
     * @brief List missing (tombstoned) assets of the project mount.
     *
     * Covers both residences of the missing flag: the journaled record field
     * (stored-identity mounts) and the per-machine cache's ghost set
     * (derived-identity mounts, whose git-shared journal never carries disk
     * observations). One entry per store record, so a record flagged in both
     * appears once; a cache ghost row with no record behind it is not
     * surfaced, having no path or type to report.
     */
    struct MissingAssetInfo
    {
        GUID guid;
        AssetType type = AssetType::Unknown;
        std::filesystem::path lastKnownPath; // absolute (may not exist)
        size_t dependentCount = 0;
    };
    Vector<MissingAssetInfo> GetMissingAssets() const;

    /**
     * @brief Add/remove a redirect: a project-store row that forwards the `from` GUID
     *        to `to`, so references to an asset's old GUID keep resolving after it is
     *        renamed or re-identified.
     */
    bool AddRedirect(const GUID& from, const GUID& to);
    bool RemoveRedirect(const GUID& from);

    /**
     * @brief Rewrite references in text-based assets according to redirects, then remove redirects that were fully fixed.
     * Returns number of asset files modified.
     */
    size_t FixUpRedirects();

    /**
     * @brief Extract dependencies for every resident asset that has not been
     * extracted yet, so the reverse index answers about the project rather
     * than about what happens to have been queried. Returns the number
     * extracted.
     *
     * Nothing else populates that index: the startup scan writes no edges
     * (ShouldExtractDependenciesDuringScan is unconditionally false) and only
     * a forward query extracts, so an empty IterateDependents means "nobody
     * asked yet". Any sweep whose decision to DESTROY something reads the
     * index must either call this first or carry its own cold-index guard, as
     * the startup retention pass does — this re-reads and re-parses every
     * resident text asset and costs seconds on a real project, so it belongs
     * to deliberate user-initiated operations only, never startup or per-frame
     * paths.
     */
    size_t ExtractPendingDependencies();

    /**
     * @brief Returns any load/merge conflicts detected when reading the authoritative asset database file.
     */
    Vector<String> GetAssetDatabaseConflicts() const;

    /**
     * @brief Rename/move an asset path while preserving its GUID.
     *
     * Updates internal path->GUID mapping and the stored AssetMetadata::path/name/extension/type.
     * Intended to be called by file-watching driven systems (editor/runtime).
     * False when it moved no asset. The caller then registers the file at `newPath`.
     */
    bool TryRenameAssetPath(const std::filesystem::path& oldPath, const std::filesystem::path& newPath);

    /**
     * @brief The backup that a program made when it saved the file at `path`, for example "rock.png~" of "rock.png".
     *
     * The program renamed the file to a name that no asset type has, and the asset is still there. The new file at
     * `path` is the same asset: move it back with a rename. `previousName` is the name that the new file had, empty
     * when it had none. Empty when there is no such backup, or when the new file is an asset of its own.
     */
    std::filesystem::path FindBackupOf(const std::filesystem::path& path,
                                       const std::filesystem::path& previousName) const;

    /**
     * @brief Unregister an asset by its on-disk path. The asset stays when FindUsedTwin finds its file.
     */
    bool TryUnregisterAssetByPath(const std::filesystem::path& path);

    /**
     * @brief Update cached file stats for a registered asset (size/mtime) from disk.
     * Best-effort; returns false if the asset is not registered.
     */
    bool TryUpdateFilesystemMetadata(const std::filesystem::path& path);

    /**
     * @brief Get all registered assets
     */
    // Intentionally not exposed by reference: callers must use thread-safe snapshot APIs above.

    /**
     * @brief Check if asset is registered
     */
    bool IsAssetRegistered(const GUID& guid) const;
    bool IsAssetRegistered(const std::filesystem::path& path) const;

    /**
     * @brief Scan directory for assets (synchronous). The result is Complete or Partial.
     */
    AssetScanResult ScanDirectory(const std::filesystem::path& directory, bool recursive = true);

    /**
     * @brief Scan a directory for assets on the job system. The future reports Complete with the count
     * registered, Partial when a folder or a file could not be read, Failed with the error text, or Cancelled when
     * Shutdown stopped the scan.
     */
    std::future<AssetScanResult> ScanDirectoryAsync(const std::filesystem::path& directory, bool recursive = true);

    /// An asset that a reload of the project's .assetignore took out of the registry or registered.
    struct IgnoreRulesAsset
    {
        GUID Guid;
        AssetPath Path;
    };

    /// The assets that a reload of the project's .assetignore took out of the registry and those it registered.
    struct IgnoreRulesChange
    {
        std::vector<IgnoreRulesAsset> Removed;
        std::vector<IgnoreRulesAsset> Added;
    };

    /// What happened to the project's .assetignore: written (created or changed) or removed.
    enum class IgnoreFileEdit
    {
        Written,
        Removed,
    };

    /**
     * @brief Load <project asset root>/.assetignore again and apply it.
     *
     * Records that the new rules ignore leave the registry, its store and its cache; files
     * that the old rules ignored and the new rules do not are registered. Returns each asset
     * that left and each that came. A file that cannot be read keeps the current rules, with a
     * warning. A missing file keeps them too, unless @p edit is Removed: then only the built-in
     * rules apply. Does nothing when the rules did not change. Another root's file is read only
     * at its mount: an open scans another root with the built-in or the project's rules.
     * Runs on the calling thread; one reload runs at a time, and a second caller waits.
     */
    IgnoreRulesChange ReloadProjectIgnoreRules(IgnoreFileEdit edit);

    /// An asset that the project's AssetDatabase.assetdb describes otherwise than before.
    struct DatabaseFileAsset
    {
        GUID Guid;
        AssetPath Path;
        // Set for a moved and for a returned asset only:
        AssetPath OldPath;
        GUID OldGuid = GUID::Null();          ///< The GUID of its record before the move.
    };

    /// What another program's write of the project's AssetDatabase.assetdb changed in the registry.
    struct DatabaseFileChange
    {
        std::vector<DatabaseFileAsset> Removed;  ///< No row has the GUID. The path can come again in Added.
        std::vector<DatabaseFileAsset> Moved;
        std::vector<DatabaseFileAsset> Added;
        std::vector<DatabaseFileAsset> Modified; ///< Another type or other import settings.
        /// The file of the asset went away earlier in the session, and its row has another path now. OldPath is where
        /// it was last. When the file is at the new path already, the asset is in Added too.
        std::vector<DatabaseFileAsset> Returned;
    };

    /**
     * @brief Read the project's AssetDatabase.assetdb when another program wrote it, and follow its rows.
     *
     * Version control, a second editor or a tool can write the file while the project is open. The rows are joined
     * with the changes that are not saved yet, and the assets of the registry follow: an asset that the file moved
     * keeps its record and its settings, and a GUID that the file replaced leads to the new one for the session.
     * Call this before a file event is applied: the rows say what became of the file. Costs one file-system call
     * when nobody else wrote the file. Runs on the calling thread.
     */
    DatabaseFileChange JoinDatabaseFile();

    /// The same for the rows that a save or TickPersistence joined since the last call. No file-system call when
    /// there are none, so a frame can call it.
    DatabaseFileChange TakeDatabaseFileChange();

    /**
     * @brief Read an arbitrary key/value from the authoritative asset database (kv map).
     * @return true if the key was found and outValue was set.
     */
    bool TryGetMetaValue(const std::filesystem::path& assetPath,
                         const std::string& key,
                         std::string& outValue) const;

    /**
     * @brief TryGetMetaValue from what the registry holds, for a thread that must not reach the disk
     * (FileSystem::NoFileIoScope): nullopt for a path under no source root, which TryGetMetaValue resolves
     * through its symbolic links on the disk; else whether the key was found.
     */
    std::optional<bool> TryGetMetaValueWithoutDisk(const std::filesystem::path& assetPath, const std::string& key,
                                                   std::string& outValue) const;

    /**
     * @brief Where this asset's import settings come from and what may be done
     * with them here.
     * Writable is true for project assets and for any mount that owns a writable
     * store (a local package, an engine package); false for a package cache
     * entry, for shipped content, and for a mount that publishes no store at
     * all. Editors ask before offering a field whose value they could not save,
     * and use the alias to name the package the author has to edit instead.
     */
    AssetImportSettingsOrigin GetImportSettingsOrigin(const std::filesystem::path& assetPath) const;

    /**
     * @brief Set or add an arbitrary key/value in the authoritative asset database (kv map).
     * Ensures the asset is registered first so it has a stable GUID identity.
     * Returns false for an asset owned by an immutable or read-only mount:
     * kv rows are store state, and those mounts are never written to.
     */
    bool SetMetaValue(const std::filesystem::path& assetPath,
                      const std::string& key,
                      const std::string& value);

    /**
     * @brief Remove a key from the authoritative asset database (kv map), under the same
     * writability rule as SetMetaValue. True when the key is gone, also when it was not set.
     */
    bool RemoveMetaValue(const std::filesystem::path& assetPath, const std::string& key);

    /// Record a value that the engine works out from the asset's file, such as the boxes of a model's meshes. It goes
    /// to the source's derived cache and never to its store, so it is in no file that version control holds, and it is
    /// gone when the cache is deleted. False for an asset whose source has no cache (a read-only package, a Player).
    bool SetDerivedValue(const GUID& guid, const std::string& key, const std::string& value);

    /// The value that SetDerivedValue recorded; in a Player, the one that the export wrote into the .assetmanifest.
    bool TryGetDerivedValue(const GUID& guid, const std::string& key, std::string& outValue) const;

    /// Moves on each kv write (SetMetaValue, RemoveMetaValue), each change of the set of assets (a registration, a
    /// mount, a rebind, a store load, a removal), each new path of an asset and each change of the redirects: the ways
    /// by which TryGetMetaValue can answer differently, or a GUID or a path can name another asset. It does not follow
    /// the type, the dependencies, the size or the time of an asset. A reader that keeps such an answer asks again only
    /// when the count moved.
    uint64 GetMetaValueChangeCount() const { return m_MetaValueChanges.load(std::memory_order_acquire); }

    /**
     * @brief Hold a value for `key` that the engine works out again in each session, such as a
     * texture setting inferred from the materials that bind it. It is never saved. A write of the
     * same key through SetMetaValue or RemoveMetaValue drops it, so a stored choice made later wins.
     */
    void SetSessionMetaValue(const GUID& guid, const std::string& key, const std::string& value);

    /**
     * @brief The session value of `key` (SetSessionMetaValue), else the stored value (TryGetMetaValue).
     * Code that applies a setting reads this. Code that shows or copies what the file holds reads
     * TryGetMetaValue.
     */
    bool TryGetSessionOrStoredMetaValue(const std::filesystem::path& assetPath, const std::string& key,
                                        std::string& outValue) const;

    /**
     * @brief TryGetSessionOrStoredMetaValue for a thread that must not reach the disk (FileSystem::NoFileIoScope):
     * nullopt when a session value exists and the registry holds no GUID at `assetPath` as spelled, else as
     * TryGetMetaValueWithoutDisk after the session value.
     */
    std::optional<bool> TryGetSessionOrStoredMetaValueWithoutDisk(const std::filesystem::path& assetPath,
                                                                  const std::string& key, std::string& outValue) const;

    /**
     * @brief Journal a container's subasset derive keys (kSubassetDeriveKeysKvKey
     * kv row) so a container rename can cascade redirects for the identities
     * derived from its GUID. The row is a union: a call adds only the keys the
     * row lacks, keeps every stored key, stores the row sorted when it adds a
     * key, and writes nothing when it adds none. It also clears any redirect that shadows one of THIS
     * container's own derived subasset identities (the subasset analog of the
     * stale-redirect-on-registration rule) — unless the container itself still
     * carries an outgoing redirect (live-rename residue), in which case its
     * cascades stay load-bearing. Called by container loaders after a
     * successful load; rejects immutable/read-only sources. Keys must be
     * non-empty and newline-free.
     */
    bool RegisterSubassetDeriveKeys(const std::filesystem::path& assetPath,
                                    const Vector<String>& keys);

    /**
     * @brief The container whose journaled derive keys (RegisterSubassetDeriveKeys) derive
     * `subasset`: for an embedded clip's GUID, the model that holds it. Null when no journal
     * names it, which includes every subasset of a container never loaded in this project,
     * since containers journal their keys as they load. The lookup is a map built from the
     * project store's journal on first use and kept current as containers journal.
     */
    GUID FindSubassetContainer(const GUID& subasset) const;

    /**
     * @brief Save the authoritative asset database to disk.
     * Waits until a flush of the project store in flight ends, because one store has one writer at a time.
     * Do not call it from a frame path or from inside a save of the project store.
     */
    bool SaveToFile(const std::filesystem::path& path);

    /**
     * @brief Debounced persistence tick (flushes the authoritative store occasionally when dirty).
     * Called by AssetManager::Update().
     */
    void TickPersistence();

    /**
     * @brief Load registry from file
     */
    bool LoadFromFile(const std::filesystem::path& path);

    /**
     * @brief Get asset root directory (convenience for the "project" source root).
     */
    // Returns a copy of the project source's root. By value (not by const&)
    // because returning a reference into the SharedPtr-owned SourceEntry
    // would race Shutdown — the entry can be destroyed between return and
    // first use. Path copies are ~32 bytes; cost is negligible.
    std::filesystem::path GetAssetRoot() const;

    /**
     * @brief Get root directory for a specific source alias.
     */
    std::filesystem::path GetSourceRoot(std::string_view sourceAlias) const;

    /**
     * @brief The file a relative asset path names under the implicit mount priority.
     *
     * The project root first, then the other registered sources by priority; empty
     * when no mount has the file. AssetManager::ResolveAssetPath resolves through this,
     * and dependency extraction falls back to it for a path reference the project root
     * (and, for parser edges, the referrer's own folder) does not hold, so the reference
     * becomes an edge to the file the runtime loads for it, whichever mount holds it.
     */
    std::filesystem::path ResolveRelativeAssetPath(const std::filesystem::path& relativePath) const;

    /// A file of the game's mounted content (a packed file included), an existing filesystem entry, or a logical
    /// identity in a read-only manifest mount.
    bool IsAssetPathAvailable(const std::filesystem::path& absolutePath) const;

    /**
     * @brief Get explicit source ownership alias for an asset path.
     *
     * Returns the alias recorded by RegisterAsset(path, preferredSourceAlias),
     * or empty when no explicit ownership has been recorded for this path.
     */
    std::string GetAssetSourceOwnerAlias(const std::filesystem::path& path) const;

    /**
     * @brief The root of the asset source that @p path belongs to.
     *
     * The source the path is registered under, else the source whose root holds it, as FindSourceForPath picks it;
     * empty when no source holds it. The root is spelled as @p path spells it, so a lexical test
     * holds: a path that a file names walks up only inside this root (JoinAuthoredPath).
     */
    std::filesystem::path GetSourceRootOf(const std::filesystem::path& path) const;

    /**
     * @brief Get asset type registry
     */
    GameEngine::AssetTypeRegistry& GetTypeRegistry() { return m_TypeRegistry; }
    const GameEngine::AssetTypeRegistry& GetTypeRegistry() const { return m_TypeRegistry; }

    /**
     * @brief Classify an asset type for a path, using ParserRegistry sniffing when available.
     * Falls back to the type registry's extension table when no parser matches or the parser reads
     * several types (its type is Unknown).
     */
    AssetType ClassifyAssetType(const std::filesystem::path& path) const;

    /**
     * @brief Get a snapshot of all registered asset paths (for bulk meta updates, e.g. removing a tag from all assets).
     */
    std::vector<std::filesystem::path> GetRegisteredAssetPaths() const;

    // Per-source snapshot record fingerprint, loaded from
    // <cacheRoot>/watcher.snapshot.bin at mount setup time. Used by the
    // SnapshotFingerprint lives in the AssetDatabase module; this alias keeps
    // existing references like `AssetRegistry::SnapshotFingerprint` working
    // while making the canonical name available elsewhere.
    using SnapshotFingerprint = AssetCore::SnapshotFingerprint;

    /**
     * @brief Copy the warm-start snapshot map for the source whose root is
     *        `directory` (or the project source if directory is the project root).
     *
     * Returns an empty map when no source covers the directory or the source
     * has no snapshot loaded. The scan skips a file whose (mtime, size) match
     * and whose store row existed at load, without a lock on the registry.
     */
    std::unordered_map<std::string, SnapshotFingerprint>
        CopySnapshotByPathForRoot(const std::filesystem::path& directory) const;

    /**
     * @brief Copy the warm-start per-directory mtime map for the source
     *        whose root is `directory`. Used by the scan path to gate
     *        subtree recursion: when the on-disk dir's mtime matches the
     *        snapshot's recorded mtime, the subtree is skipped.
     *
     * Returns an empty map when no source covers the directory, the source has
     * no snapshot loaded (cold start), or the store lacked a file that the
     * snapshot names (the scan then walks every folder once).
     */
    std::unordered_map<std::string, int64_t>
        CopyDirectoryMtimesByPathForRoot(const std::filesystem::path& directory) const;

    // ------------------------------------------------------------------
    // Per-source entry. Replaces the old split between project-only
    // (m_store/m_Cache/m_assetRoot) and non-persistent (m_npStore/m_npCache/NonPersistentRoot).
    //
    // Public because ProjectSourcePinned() returns a SharedPtr<SourceEntry>;
    // callers (stress tests, future tools) need to name the type. The
    // fields are exposed by design — this struct is the unit of source
    // ownership in the registry. Callers MUST hold the registry mutex (or
    // a pin from ProjectSourcePinned()) to access non-atomic members.
    // ------------------------------------------------------------------
    struct SourceEntry
    {
        std::string Alias;
        // Absolute, lexically normal, ON-DISK spelling: the path the registry
        // opens and enumerates files from, so it must name a real directory.
        // Never case-folded — a full Unicode fold is 1:N ("Straße" → "strasse"),
        // and creating that folded path makes a phantom root beside the real
        // one. Fold Root only to compare it (RootPrefixKey).
        std::filesystem::path Root;
        // E4: the folded, compare-only key for Root plus a trailing '/', so
        // path→source resolution is a prefix compare (no syscalls, no
        // per-source lexically_relative) on the hot path. Built by
        // MakeRootPrefixKey, which puts it in the same domain as every
        // NormalizePathForMap'd asset path in m_PathToGuid.
        std::string RootPrefixKey;
        // RootPrefixKey built from Root with every symlink resolved. Read by
        // the RejectOverlappingRoots check only, so a root spelled through a
        // link cannot land inside another root unnoticed. Built once by
        // MakeCanonicalRootPrefixKey at registration and rebind.
        std::string CanonicalRootPrefixKey;
        GUID NamespaceGuid;                 // = GUID::Derive(Null, "asset-source-namespace:" + alias)
        int32_t Priority = 0;
        // The first publish of a package sets it to false. A registration reads it without the registry's lock.
        std::atomic<bool> DerivedIdentity{true};

        // Lifecycle flags — copies of the AssetSourceDesc flags for runtime
        // decision-making; defaults match the standard project mount.
        // RegisterFileWatcher is intentionally absent: it's a mount-time
        // concern read by AssetManager directly from the desc; the registry
        // has no use for it after RegisterSource returns.
        bool RequiresScan = true;
        bool IsImmutable = false;
        bool AcceptsMetadataWrites = true;
        bool StoreIsSharedAcrossProcesses = false;
        bool InfersTextureImportSettings = true;
        bool CooksDerivedArtifactsOnMiss = true;
        bool IsReadOnly = false;
        bool TracksTombstones = true;
        bool AggressiveTombstoneCleanup = true;
        bool RejectOverlappingRoots = false;
        uint32_t GhostRetentionSessions = 0;
        bool CollectNeverHealableGhosts = false;
        // AssetSourceDesc::InterfaceFolders, relative to Root.
        std::vector<std::filesystem::path> InterfaceFolders;

        // Persistent store (null when no DB is configured for this source)
        UniquePtr<AssetDatabase::IAssetStore> Store;
        UniquePtr<AssetDatabase::IAssetDbCache> Cache;
        std::filesystem::path DbFile;
        std::filesystem::path CacheDbFile;
        // Published stored-identity manifest merged into Store at setup
        // (see AssetSourceDesc::IdentityManifestFile). Empty when unused.
        std::filesystem::path IdentityManifestFile;
        std::string IdentityManifestVersion;
        // The path that the manifest gives each published GUID. Empty without a manifest.
        FastHashMap<GUID, std::string> PublishedPaths;
        // Throttle for the "not in published identity; derived fallback GUID"
        // advisory: full Info once per source per session, Trace afterwards.
        std::atomic<bool> StoredFallbackLogged{false};
        // Throttle for the refused-metadata-write warning: the material-bind
        // auto-tagger retries on every bind, so the reason is stated once.
        std::atomic<bool> MetaWriteRefusalLogged{false};
        std::atomic<bool> StoreDirty{false};
        // The source's one-writer claim: true while a writer of the store holds it (FlushClaim in AssetRegistry.cpp).
        std::atomic<bool> FlushInProgress{false};
        std::mutex StoreFlushMutex;
        std::chrono::steady_clock::time_point LastStoreFlush{};

        AssetIgnoreRules IgnoreRules;
        std::future<AssetScanResult> StartupScanFuture;
        // True from the start of a startup scan until its result says that it went through the tree, so also after a
        // scan that was cancelled or failed. Shutdown then records no folder times: the next start reads every folder.
        std::atomic<bool> StartupScanIncomplete{false};

        // Phase 5: warm-start snapshot loaded at mount setup. Keyed by the
        // FOLDED canonical relative path, so a record and the disk file it
        // describes meet whatever spelling each side carries. Safe to fold
        // because nothing rebuilds a path from these keys — the value holds
        // everything a lookup needs. Consumed by the reconcile path (delta
        // scan) so files whose fingerprints match disk are skipped instead of
        // re-stat'd. Empty at mount when no snapshot loaded. TryGetWholeFileHash
        // adds and updates entries under the registry's writer lock.
        std::unordered_map<std::string, SnapshotFingerprint> SnapshotByPath;

        // C.1: per-directory mtimes from the warm-start snapshot. Keyed by the
        // canonical-relative path of the directory under `Root` in the spelling
        // the snapshot recorded — NOT folded, because the scan joins these keys
        // back onto `Root` to stat the directory, and on a case-sensitive
        // filesystem only the recorded spelling names it. Empty key
        // (the mount root itself) is excluded by the snapshot writer. Used
        // by the warm-path scan/reconcile to skip subtrees whose dir mtime
        // is unchanged since the snapshot was written.
        std::unordered_map<std::string, int64_t> SnapshotDirMtimeByPath;

        // The cache's mutation count when the snapshot loaded; 0 when no snapshot loaded.
        // Shutdown keeps the snapshot file when the count is the same, the store is clean
        // and SnapshotNamesFilesTheStoreLacks is false.
        uint64_t SnapshotLoadTimeMutationCount = 0;

        // True when the warm-start snapshot names a file that the store does not hold, or holds without its letters.
        // Shutdown then writes the snapshot again, also when the session changed nothing.
        bool SnapshotNamesFilesTheStoreLacks = false;

        // True when TryGetWholeFileHash recorded a hash in SnapshotByPath this session; set and read under
        // the registry's writer lock. Shutdown then writes the snapshot again, also when the cache did not change.
        bool SnapshotGainedWholeFileHashes = false;

        // A cache row that TryGetWholeFileHash refreshed. Shutdown writes it before the snapshot, unless the cache
        // row no longer has ReplacedFacts. Added under the registry's writer lock, only when the source has a cache.
        struct RefreshedFingerprintRow
        {
            GUID Guid;
            FileSystem::FileFacts Facts;
            std::string Fingerprint;
            FileSystem::FileFacts ReplacedFacts;
        };
        std::vector<RefreshedFingerprintRow> RefreshedFingerprintRows;

        // Block D diagnostic: how many files the most recent reconcile pass
        // skipped re-hashing for because the snapshot's stat matched disk.
        // Reset to 0 at the start of each reconcile.
        size_t LastReconcileHashesReused = 0;

        // Diagnostic: per-record exists() checks the most recent reconcile
        // pass performed. The dir-mtime gate elides them for records in
        // clean directories, so a warm start over an unchanged tree reads 0.
        size_t LastReconcileExistenceChecks = 0;

        // The folders of this session's AssetScanGaps, and those of the rows whose file gave no answer, as fold keys
        // (AssetPaths::FoldStorePathKey) relative to Root; the root is the empty key. Shutdown stores no proven time
        // for such a folder when it changed since the last list. Written under m_RegistryMutex once the source is
        // mounted.
        FastHashSet<std::string> UnreadFolders;
        FastHashSet<std::string> PartlyReadFolders;

        // S11: GUIDs of records currently in the GLOBAL maps attributed to
        // this source (owner-alias override first, else path-prefix — the
        // same rule the old unmount/rebind eviction walks applied). Lets
        // unmount/rebind evict O(source) instead of walking the whole
        // registry (~50 ms at 100k) under the writer lock. Maintained by
        // the Index/Unindex helpers at every global-map insert/erase
        // (O(1) amortized per record); overlay-resident records are NOT
        // indexed until their drain commits them. Guarded by
        // m_RegistryMutex (writer).
        FastHashSet<GUID> ResidentGuids;

        // When another program last wrote DbFile, and how the store found the file then. Guarded by StoreFlushMutex.
        std::chrono::steady_clock::time_point LastDbFileChange{};
        AssetDatabase::StoreFileState DbFileState{};
        std::string DbFileBrokenLine; // AssetDatabase::StoreFileLook::BrokenLine
        // Why the last periodic save failed, so that one cause gives one message. Empty: it did not. Read and written
        // under the FlushInProgress claim.
        std::string LastSyncError;
        // The next look of TickPersistence at DbFile. Read and written on its thread only.
        std::chrono::steady_clock::time_point NextDbFileLook{};
        // The store joined rows of DbFile that the registry does not follow yet.
        std::atomic<bool> HasJoinedRows{false};
        // Held while the registry follows the rows of one join, so two threads never follow parts of it. Taken before
        // the registry's mutex, never while it is held.
        std::mutex JoinedRowsMutex;
        // The files with the changes that no save of DbFile took. Read and written under the FlushInProgress claim.
        SharedPtr<UnsavedStoreChanges> UnsavedChanges;

        bool HasStore() const { return Store != nullptr; }
    };

    // Block A.2 pin point: copies m_ProjectSource under shared_lock and
    // returns the SharedPtr to the caller. See declaration in private
    // section below — moved here so the public stress test can name it.
    SharedPtr<SourceEntry> ProjectSourcePinned() const;
    // Where the derived values of one asset are: the asset's own GUID (an entity can name it by one from before a
    // rename), its source, pinned, and that source's cache and store. The pointers are null for an unknown asset.
    struct DerivedValueHome
    {
        GUID Asset;
        SharedPtr<SourceEntry> Source;
        AssetDatabase::IAssetDbCache* Cache = nullptr;
        AssetDatabase::IAssetStore* Store = nullptr;
    };
    DerivedValueHome FindDerivedValueHome(const GUID& guid) const;

  private:
    // The project's part of TickPersistence that finds a write of another program.
    void LookAtProjectDbFile(std::chrono::steady_clock::time_point now);
    // Starts SyncSourceStore on a job, or runs it here when there is no job system. Does nothing while a writer of the
    // store holds the source's claim.
    void SubmitSourceStoreSync(const SharedPtr<SourceEntry>& source);
    // Makes the registry follow the rows that the store of the project joined.
    class JoinedRowsFollower;
    DatabaseFileChange FollowJoinedRows(SourceEntry& project);

    // The record of a store row with no file facts and no dependencies, under `guid`. `spelledPath` is absolute.
    AssetMetadata MakeRowMetadata(const AssetDatabase::AssetRecord& row, const GUID& guid,
                                  const std::filesystem::path& spelledPath) const;

    // Whether the record `guid` is only that of a file that the engine does not load: its name has no asset type and
    // no parser, it did not come from another path, no redirect leads to it, and it has no settings.
    bool IsFileOfNoAssetLocked(const GUID& guid) const;

    // The type of the file at the normalized path `normPath`: the parser's type, else the extension table's. Takes no
    // lock, so a caller that holds the registry lock can call it.
    AssetType ClassifyNormalizedPath(ParserRegistry* parserRegistry, const std::filesystem::path& normPath) const;

    // TryGetMetaValue and TryGetMetaValueWithoutDisk; nullopt only when resolvesLinks is false and the answer
    // needs the disk.
    std::optional<bool> FindMetaValue(const std::filesystem::path& assetPath, const std::string& key,
                                      std::string& outValue, bool resolvesLinks) const;

    // SetMetaValue with `value`, RemoveMetaValue with null.
    bool WriteMetaValue(const std::filesystem::path& assetPath, const std::string& key, const std::string* value);
    // Sets `*ship` as the rule of `folder` in the store of `sourceAlias`, or clears it when `ship` is null.
    bool WriteSourceFolderShipRule(std::string_view sourceAlias, const std::string& folder, const std::string* ship);

    // Find the source whose root contains the given absolute path.
    // Returns nullptr if no source matches. Iterates by priority (descending).
    SourceEntry* FindSourceForPath(const std::filesystem::path& absPath);
    const SourceEntry* FindSourceForPath(const std::filesystem::path& absPath) const;

    // A path spelled under no source root whose resolved path is under one: the resolved path, or under a
    // root spelled through a symbolic link, the path spelled under that root. A path spelled under a source
    // root gives nullopt with no filesystem access. Takes the registry lock: do not hold it.
    std::optional<std::filesystem::path> TryResolveIntoSource(const std::filesystem::path& path) const;

    // The project bound of a model load: AssetSourceScope reads it.
    friend class AssetSourceScope;

    // True when the absolute path `path` lies in an asset source, by its spelling or with its symbolic links
    // resolved. An export ships only such files. It resolves only a path on the drive of a source (for a share,
    // its server), so it reads no other drive or machine. Takes the registry lock: do not hold it.
    bool IsInsideAssetSource(const std::filesystem::path& path) const;

    // True when the absolute path `path` has the root of a source's root folder, as spelled or with its symbolic
    // links resolved: on Windows its drive (for a share, its server), elsewhere the one root of every path.
    // Reads no file system. Takes the registry lock: do not hold it.
    bool IsOnAssetSourceDrive(const std::filesystem::path& path) const;

    // The warning for the asset at `asset` that names `file` outside every asset source: it names both files and
    // tells the user to move `file` into the project's assets. It is given once per pair for this registry. It
    // resolves the links of `file` only on the drive of a source (for a share, its server).
    void WarnFileOutsideProject(const std::filesystem::path& asset, const std::filesystem::path& file) const;

    // The warning for the asset at `asset` that holds a dependency path that is not UTF-8 text: it names the
    // asset and `fieldLocator` (when UTF-8 with no control character) and says that an export does not ship
    // the file. It is given once per asset and locator for this registry.
    void WarnNonUtf8DependencyPath(const std::filesystem::path& asset, std::string_view fieldLocator) const;

    // Find source entry by alias. Returns nullptr if not found.
    SourceEntry* FindSourceByAlias(std::string_view alias);
    const SourceEntry* FindSourceByAlias(std::string_view alias) const;

    // Block A.2 pin point for non-project sources: returns the m_Sources
    // SharedPtr co-owning `found`, so a caller that keeps using the entry
    // after releasing m_RegistryMutex survives a concurrent unmount.
    // Caller must hold m_RegistryMutex; returns null when `found` is null or
    // is no longer a member of m_Sources.
    SharedPtr<SourceEntry> PinSourceLocked(const SourceEntry* found) const;

    // Helper: load authoritative store + derived cache into a SourceEntry.
    bool SetupSourceStore(SourceEntry& entry);

    // Helper: run startup reconciliation, prune, legacy-path normalization, type fix-up, and the merge of the identity
    // manifest. False when the manifest cannot be read, and then the source must not mount.
    bool ReconcileSourceStore(SourceEntry& entry);

    // Merges the manifest of a published package that stays mutable into its table. `renamed` are the rows whose files
    // were renamed while the editor was closed. False when the manifest cannot be read.
    bool MergeIdentityManifest(SourceEntry& entry, const std::vector<GUID>& renamed);

    // Helper: build the hot-cache records for a source's store into
    // outRecords (E3: staging output — the caller commits them under the
    // writer lock via CommitMetadataToMapsLocked). Safe to run without the
    // registry lock: reads only the entry, the parser registry pointer, and
    // the type registry (both immutable after Initialize).
    void PopulateHotCachesFromSource(SourceEntry& entry, Vector<AssetMetadata>& outRecords);

    // Redirects each identity that `entry`'s store evicted from its path key to the row that owns the path now, with
    // its subasset derive keys, and returns the count; callers arm the resolve seam on a non-zero count. A derived
    // source logs one Warning with the count of those that did not already redirect to the derived identity.
    size_t DrainDisplacedIdentities(SourceEntry& entry);

    // Saves the facts and the content hash of the file of a row in the cache of `source`, which has one. The next start
    // finds a renamed file by them. Takes the registry lock.
    void SaveFileFingerprint(const SourceEntry& source, const GUID& guid, const std::string& canonicalRel,
                             const std::filesystem::path& path, const FileSystem::FileFacts& facts) const;

    // Apply one fully-prepared metadata record to m_Assets / m_PathToGuid
    // (path-eviction, GUID-move, and refresh semantics of
    // RegisterAssetMetadata's tail). Caller must hold the writer lock and
    // have resolved Path/Name/Extension/Type/TypeId already.
    void CommitMetadataToMapsLocked(const AssetMetadata& md);

  private:
    // Unified source list, sorted by priority descending.
    //
    // Block A.2: SharedPtr (not UniquePtr) so callers that release the
    // registry lock can pin a source's lifetime via ProjectSourcePinned()
    // and keep using it while the registry's mutex is unheld. The atomic
    // refcount cost is dwarfed by the existing m_RegistryMutex traffic.
    std::vector<SharedPtr<SourceEntry>> m_Sources;

    // Cached SharedPtr to the "project" source for O(1) GetAssetRoot().
    // Updated when "project" is registered/unregistered/rebound. The
    // SharedPtr is co-owned with m_Sources; clearing m_Sources at Shutdown
    // does NOT immediately destroy the entry while a caller has a pinned
    // copy outstanding — the entry destructs when the last refcount drops.
    SharedPtr<SourceEntry> m_ProjectSource;

    // FindSubassetContainer's map from a derived subasset GUID to its container, built from the
    // project store's subasset journal on first use, updated by RegisterSubassetDeriveKeys and
    // dropped when a source is registered, unregistered or rebound. A container deleted since the
    // map was built keeps its entries until then; that is harmless, since a lookup that names it
    // leads to a load that fails, which playback reports and does not retry. Its own mutex, taken
    // before m_RegistryMutex and never while holding it.
    mutable std::mutex m_SubassetContainerMutex;
    mutable std::unordered_map<GUID, GUID> m_SubassetContainers;
    mutable bool m_SubassetContainersBuilt = false;
    void ForgetSubassetContainers();

    // SetSessionMetaValue's values: ResolveGuid(asset GUID) -> key -> value, never saved, so a
    // redirected GUID and the path's GUID find one entry. Its own mutex, never taken while holding
    // m_RegistryMutex.
    mutable std::mutex m_SessionMetaMutex;
    FlatMap<GUID, FlatMap<std::string, std::string>> m_SessionMetaValues;
    void ForgetSessionMetaValue(const GUID& guid, const std::string& key);
    // The session value of `key` at `assetPath`; nullopt only when resolvesLinks is false and the GUID at the path is
    // known only through the disk.
    std::optional<bool> FindSessionMetaValue(const std::filesystem::path& assetPath, const std::string& key,
                                             std::string& outValue, bool resolvesLinks) const;
    std::unique_lock<std::mutex> LockSessionMetaValues() const;

    // ------------------------------------------------------------------
    // Project-source inline accessors.
    // These read directly from m_ProjectSource. Caller MUST hold
    // m_RegistryMutex (shared or exclusive) for the entire dereference
    // window — the SharedPtr's pointee is co-owned with m_Sources and
    // can be reassigned to nullptr by Shutdown/UnregisterSource (which
    // takes the unique_lock).
    //
    // BLOCK A.2 PIN PATTERN: callers that need to release the lock and
    // keep using the source MUST go through ProjectSourcePinned(), which
    // copies the SharedPtr under shared_lock so the local copy keeps the
    // SourceEntry alive even if the registry's m_ProjectSource is later
    // cleared. The raw accessors below stay valid only inside the lock.
    // ------------------------------------------------------------------
    const std::filesystem::path& ProjectRoot() const { static const std::filesystem::path empty; return m_ProjectSource ? m_ProjectSource->Root : empty; }
    AssetDatabase::IAssetStore* ProjectStore() const { return m_ProjectSource ? m_ProjectSource->Store.get() : nullptr; }
    AssetDatabase::IAssetDbCache* ProjectCache() const { return m_ProjectSource ? m_ProjectSource->Cache.get() : nullptr; }
    const std::filesystem::path& ProjectDbFile() const { static const std::filesystem::path empty; return m_ProjectSource ? m_ProjectSource->DbFile : empty; }
    AssetIgnoreRules ProjectIgnoreRules() const { return m_ProjectSource ? m_ProjectSource->IgnoreRules : AssetIgnoreRules{}; }

    // ------------------------------------------------------------------
    // Block A: lock-discipline foundation.
    //
    // LockedRef<T> bundles a shared_lock + raw pointer in one move-only
    // RAII handle so callers can't accidentally use a project-source
    // pointer outside its lock. Returned by the *Locked() accessors below.
    //
    // Usage:
    //   if (auto cache = reg.ProjectCacheLocked()) {
    //       cache->UpsertAsset(...);   // lock held for whole scope
    //   }
    //
    // The handle is null when no project source is registered or the
    // source has no store/cache configured. Default lock is *shared*
    // (reads dominate registry usage); use the helper for exclusive
    // mutations of SourceEntry contents.
    // ------------------------------------------------------------------
    template <typename T>
    class LockedRef
    {
    public:
        LockedRef() = default;
        LockedRef(std::shared_lock<std::shared_mutex> lock, T* ptr) noexcept
            : m_Lock(std::move(lock)), m_Ptr(ptr) {}

        LockedRef(LockedRef&&) noexcept = default;
        LockedRef& operator=(LockedRef&&) noexcept = default;
        LockedRef(const LockedRef&) = delete;
        LockedRef& operator=(const LockedRef&) = delete;

        T* operator->() const noexcept { return m_Ptr; }
        T& operator*() const noexcept { return *m_Ptr; }
        T* get() const noexcept { return m_Ptr; }
        explicit operator bool() const noexcept { return m_Ptr != nullptr; }

    private:
        std::shared_lock<std::shared_mutex> m_Lock;
        T* m_Ptr = nullptr;
    };

    LockedRef<AssetDatabase::IAssetStore> ProjectStoreLocked() const;
    LockedRef<AssetDatabase::IAssetDbCache> ProjectCacheLocked() const;

    // Run `f(SourceEntry&)` under a shared lock if the project source is
    // registered. No-op otherwise. The closure receives a reference (not
    // pointer) so the body can't accidentally smuggle the pointer out.
    // For mutations that require an exclusive lock, use
    // WithProjectSourceExclusive instead.
    template <typename F>
    void WithProjectSource(F&& f) const
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        if (m_ProjectSource)
            f(*m_ProjectSource);
    }

    template <typename F>
    void WithProjectSourceExclusive(F&& f)
    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        if (m_ProjectSource)
            f(*m_ProjectSource);
    }

    // ------------------------------------------------------------------
    // Non-persistent (derived-identity) source helpers.
    // These replace the old m_npStore / m_npCache / m_nonPersistentRoots
    // shadow fields by computing the result from m_Sources on the fly.
    // Caller must hold m_RegistryMutex.
    // ------------------------------------------------------------------

    // Find the first derived-identity source that has a store configured.
    SourceEntry* FindFirstDerivedSourceWithStore() const
    {
        for (const auto& src : m_Sources)
        {
            if (src->DerivedIdentity && src->HasStore())
                return src.get();
        }
        return nullptr;
    }

    // Resolve derived-source identity context for a non-project asset path.
    // Iterates all derived-identity sources to find the matching root.
    // Returns false if the path doesn't belong to any derived source.
    // outCanonicalRel (when provided) receives the canonical source-relative path in the letters of absPath, for a row.
    bool TryBuildSourceScopedKeyForPath(const std::filesystem::path& absPath,
                                        std::string& outKey,
                                        GUID& outNamespaceGuid,
                                        std::string* outCanonicalRel = nullptr) const;

    // Aggressive-tombstone-cleanup helper. Given a GUID that's about to be
    // removed (or has been removed) from the SQLite store, walks its outgoing
    // dep edges and recursively removes newly-orphaned tombstones. An asset
    // that is registered stays. A tombstone is "orphaned" when:
    //   - It has zero GUID-form referrers (excluding tombstones)
    //   - It has zero path-form referrers
    //   - It has zero produced provenance children
    //
    // Operates iteratively with a visited set to handle cycles. Acquires the
    // registry writer lock internally; caller must NOT hold it.
    void CleanupOrphanedDependenciesCascade(const GUID& startGuid,
                                            AssetDatabase::IAssetStore* store,
                                            AssetDatabase::IAssetDbCache* cache);

    // E4: transparent hasher so the path maps can be probed with
    // string_view keys (no per-lookup std::string construction where the
    // caller already holds a view).
    struct PathKeyHash
    {
        using is_transparent = void;
        using is_avalanching = void;
        uint64_t operator()(std::string_view v) const noexcept
        {
            return ankerl::unordered_dense::hash<std::string_view>{}(v);
        }
        uint64_t operator()(const std::string& v) const noexcept
        {
            return operator()(std::string_view(v));
        }
    };

    // ------------------------------------------------------------------
    // S10b: the global maps are hash-sharded into fixed sub-tables so any
    // single container growth event (values-vector realloc, bucket-array
    // rehash at a capacity crossing) is bounded by shard size (~1/32 of the
    // registry) instead of the whole table — the residual O(N)-under-lock
    // wall that time-boxed drain sections cannot split, measured at
    // 26-47 ms per crossing at 100k records unsharded. Routing is a byte
    // extract for GUIDs (uniform: GUIDs are random/hashed) and one wyhash
    // for path keys — noise against the path-normalization cost that
    // dominates every path lookup. This is storage partitioning only: one
    // mutex, one lock discipline, and all access flows through the routers
    // + the overlay-aware *Locked helpers below (grep-audited; the arrays
    // are never touched directly outside them).
    //
    // Path shards are keyed by the canonical UTF-8 string form of the
    // normalized path (AssetPath::Key) — see E4.
    // ------------------------------------------------------------------
    static constexpr size_t kMapShardCount = 32; // power of two
    using AssetShardMap = FastHashMap<GUID, AssetMetadata>;
    using PathShardMap = FastHashMap<std::string, GUID, PathKeyHash, std::equal_to<>>;
    std::array<AssetShardMap, kMapShardCount> m_AssetShards;
    std::array<PathShardMap, kMapShardCount> m_PathShards;

    AssetShardMap& AssetShard(const GUID& guid)
    {
        return m_AssetShards[guid.GetData()[0] & (kMapShardCount - 1)];
    }
    const AssetShardMap& AssetShard(const GUID& guid) const
    {
        return m_AssetShards[guid.GetData()[0] & (kMapShardCount - 1)];
    }
    PathShardMap& PathShard(std::string_view pathKey)
    {
        return m_PathShards[PathKeyHash{}(pathKey) & (kMapShardCount - 1)];
    }
    const PathShardMap& PathShard(std::string_view pathKey) const
    {
        return m_PathShards[PathKeyHash{}(pathKey) & (kMapShardCount - 1)];
    }

    // ------------------------------------------------------------------
    // S10 mount overlay: a mounting source's staged records, built entirely
    // off-lock by RegisterSource and published under one O(1) writer section
    // — the atomic visibility point that keeps mounts atomic to readers —
    // then drained into m_Assets/m_PathToGuid in time-boxed writer sections
    // so the maximum reader stall is bounded by the drain budget instead of
    // the source's record count. Steady state has zero overlays; every
    // access goes through the overlay-aware *Locked helpers below, which
    // reduce to a plain global-map probe when m_MountOverlays is empty.
    //
    // Read semantics during a drain window: overlays win path conflicts
    // (matching splice-evict order), GUIDs are unique across layers, and
    // aggregate queries see the union. Guarded by m_RegistryMutex.
    // ------------------------------------------------------------------
    struct MountOverlay
    {
        std::string SourceAlias;
        FastHashMap<GUID, AssetMetadata> Assets;
        FastHashMap<std::string, GUID, PathKeyHash, std::equal_to<>> PathToGuid;
    };
    std::vector<UniquePtr<MountOverlay>> m_MountOverlays;

    // S10c overlap remap aliases: when an overlapping source re-claims an
    // already-registered path (RegisterAsset(path, preferredSourceAlias)
    // reassigning the derived GUID, the E5 flow), the OLD GUID's map entry
    // is erased and the record re-keyed — but callers that resolved the old
    // GUID before the remap (scene refs mid-parse, queued loads) still hold
    // it. The GuidRemapCallback re-keys AssetManager's maps, yet between
    // the map rewrite and any such re-key the registry itself answered
    // "unknown GUID" for the old identity — the overlapping-source
    // load-null window. This table records old→new IN THE SAME writer
    // section as the rewrite, and FindAsset*Locked chase it ONLY on a
    // primary miss, so old-GUID lookups stay reachable with zero window and
    // zero hot-path cost for direct hits. Entries are session-scoped
    // (remaps re-derive deterministically every session). A registration of
    // an aliased GUID retires its alias (RetireStaleAliasesOnRegistrationLocked):
    // the path speaks for itself again, and the alias must not resurface
    // once that registration is gone. Guarded by m_RegistryMutex.
    FastHashMap<GUID, GUID> m_GuidRemaps;
    // The parser's error for each asset whose file did not parse at its last extraction in this session, for
    // GetDependencyParseError. Guarded by m_RegistryMutex.
    FastHashMap<GUID, std::string> m_DependencyParseErrors;
    // !m_GuidRemaps.empty(), for a read without m_RegistryMutex. Written in the writer section of each
    // m_GuidRemaps change; a stale `true` only costs ResolveRecordGuid its locked lookup.
    std::atomic<bool> m_HasGuidRemaps{false};

    // S10 atomic path→GUID claim table: pending first-registration identity
    // reservations, arbitrated under the writer lock BEFORE any store write.
    // Both random-mint sites (RegisterAsset and GetOrCreateAssetGUID) claim
    // here, so racing first registrations of one path converge on a single
    // GUID and the store only ever sees the winner — closing the dual-mint
    // window behind the PinnedSource flake family. Claims are consumed when
    // the registration commits to the maps; a stale claim (aborted
    // registration) merely pins path→GUID determinism until its source is
    // unregistered. Guarded by m_RegistryMutex.
    FastHashMap<std::string, GUID, PathKeyHash, std::equal_to<>> m_PathClaims;

    // Path key -> the asset that left this path for a name that no asset type has, for FindBackupOf. The asset's
    // record tells whether it is still there. The entry goes when a later asset leaves the path, and when its asset
    // leaves another path in the same way. Guarded by m_RegistryMutex.
    FastHashMap<std::string, GUID, PathKeyHash, std::equal_to<>> m_AssetsAtBackupNames;

    // The path that each asset had when its file or its row went away in this session. It tells where an asset moved from
    // when its row comes back with another path, and it counts only while the asset has no record. Guarded by
    // m_RegistryMutex.
    FastHashMap<GUID, AssetPath> m_LastPaths;

    // Path key -> change number of the last change of its binding while a scan read is open (BeginScanRead).
    // A scan commit skips a path whose number is above the scan's read mark. Guarded by m_RegistryMutex.
    FastHashMap<std::string, uint64_t, PathKeyHash, std::equal_to<>> m_PathChangesDuringScanReads;
    // Path key -> change number of the last write of its record's file size and time while a scan read is open. A scan
    // commit keeps the record's size and time when the number is above the scan's read mark. Guarded by m_RegistryMutex.
    FastHashMap<std::string, uint64_t, PathKeyHash, std::equal_to<>> m_FileFactChangesDuringScanReads;
    uint64_t m_PathChangeCount = 0;
    size_t m_OpenScanReads = 0;
    void EndScanRead();
    // Every site that removes a path's binding, or binds a path that a scan can hold under another GUID, calls this
    // with the writer lock held.
    void RecordPathChangeLocked(std::string_view pathKey);
    bool IsPathChangedAfterLocked(std::string_view pathKey, std::optional<uint64_t> scanReadMark) const;
    // Requires the writer lock. Writes the size and time read from the record's file after a scan read can have opened.
    // Call it only when a stat read one of them.
    void WriteFileFactsLocked(AssetMetadata& record, std::filesystem::file_time_type lastModified, size_t fileSize);
    // Requires a registry lock. Gives scanned the size and time of the record at pathKey when they were written after
    // the scan's read mark: those were read from the file later.
    void KeepLaterFileFactsLocked(AssetMetadata& scanned, std::string_view pathKey,
                                  std::optional<uint64_t> scanReadMark) const;
    // Writes again what an unregister wrote to the source's store and cache for guid at rel.
    void RewriteUnregisterTombstone(SourceEntry& source, const GUID& guid, const std::string& rel);
    // Writes guid to the source's store and cache again as the maps hold it: the live record with its type at its path
    // in the source, in the letters of its row when that names the same path; else the unregister's tombstone at
    // rel, unless another record holds path. Writes again until the maps did not change during a write.
    void RewriteRecordFromMaps(SourceEntry& source, const GUID& guid, const AssetPath& path,
                               const std::string& rel, bool persistent, const std::filesystem::path& projectRoot);
    std::function<void()> m_BeforeBatchStoreWritesForTest;

    // Overlay-aware map accessors. Caller must hold m_RegistryMutex (shared
    // for finds/iteration/count, exclusive for mutation and claims).
    const GUID* FindPathGuidLocked(std::string_view pathKey) const;
    // The GUID bound at a path as spelled, project-relative or absolute. An absolute, ASCII, lexically normal path
    // is keyed in a stack buffer and asks for no memory.
    const GUID* FindGuidAtPathLocked(const std::filesystem::path& path) const;
    const AssetMetadata* FindAssetLocked(const GUID& guid) const;
    // TryGetAssetMetadata(guid) for a caller that holds m_RegistryMutex. A shared_mutex is not
    // recursive: a second shared lock on one thread waits behind a queued writer.
    bool TryGetAssetMetadataLocked(const GUID& guid, AssetMetadata& outMetadata) const;
    // Primary maps only — no S10c alias chase. Occupancy questions (the
    // derive-collision guard, the heal's migration target) must see the maps
    // as they are: an alias is shadowed by a real registration, so a GUID
    // reachable only through m_GuidRemaps is free, not occupied.
    const AssetMetadata* FindAssetPrimaryLocked(const GUID& guid) const;
    AssetMetadata* FindAssetMutableLocked(const GUID& guid);
    // ResolveSessionAlias without the lock: follows the remap aliases from @p guid to the
    // first GUID with a primary record. The caller holds m_RegistryMutex.
    GUID ChaseSessionAliasLocked(const GUID& guid) const;
    // Gives the path to `guid` in the global map. Each new entry of that map comes here, so m_MetaValueChanges moves when
    // the path names another asset than before.
    void BindPathLocked(const std::string& pathKey, const GUID& guid);
    bool ErasePathMappingLocked(std::string_view pathKey);
    bool EraseAssetEntryLocked(const GUID& guid);
    // Erases the in-memory record of @p guid, bound at @p path:
    // its source owner, its path mapping, its resident index and its entry. Caller holds the write lock.
    void EraseAssetRecordLocked(const GUID& guid, const AssetPath& path);
    // S12: exact registry occupancy — global shard records + published
    // overlay records (the same union GetAssetCount always reported).
    // Mutated ONLY under the writer lock at the same compile-enforced choke
    // points that maintain ResidentGuids: every insert/erase applies its net
    // delta exactly once (commit paths batch a whole record's delta so
    // lock-free readers never see an intra-record dip), overlay publish
    // adds the set size, drain/evict sections apply their per-section sums,
    // discard subtracts what it drops. Exact at every operation boundary;
    // transient by at most one in-flight section's records.
    //
    // std::atomic with RELAXED ordering throughout: the count is a
    // standalone scalar with no ordering dependency on the maps — a reader
    // acting on it never dereferences map state "as of" the count, so no
    // acquire/release pairing is needed. This makes GetAssetCount a
    // lock-free load; the old shared-lock walk summed 32 shards + overlays
    // and measured 3-14 ms max latency while mount-family writers held the
    // lock under machine load.
    std::atomic<size_t> m_AssetCount{0};

    void ApplyAssetCountDelta(ptrdiff_t delta)
    {
        if (delta > 0)
            m_AssetCount.fetch_add(static_cast<size_t>(delta), std::memory_order_relaxed);
        else if (delta < 0)
            m_AssetCount.fetch_sub(static_cast<size_t>(-delta), std::memory_order_relaxed);
        // A record that arrives or leaves changes what TryGetMetaValue answers for its asset.
        if (delta != 0)
            m_MetaValueChanges.fetch_add(1u, std::memory_order_relaxed);
    }

    template <typename F>
    void ForEachAssetLocked(F&& f) const
    {
        for (const auto& shard : m_AssetShards)
            for (const auto& [guid, md] : shard)
                f(guid, md);
        for (const auto& overlay : m_MountOverlays)
            for (const auto& [guid, md] : overlay->Assets)
                f(guid, md);
    }

    template <typename F>
    void ForEachPathGuidLocked(F&& f) const
    {
        for (const auto& shard : m_PathShards)
            for (const auto& [key, guid] : shard)
                f(key, guid);
        for (const auto& overlay : m_MountOverlays)
            for (const auto& [key, guid] : overlay->PathToGuid)
                f(key, guid);
    }

    // Atomic first-mint arbitration (see m_PathClaims). Returns the winning
    // GUID for the path: an already-registered binding, a pending claim, or
    // — when neither exists — @p candidate, recorded as the new claim.
    GUID ClaimPathGuidLocked(const std::string& pathKey, const GUID& candidate);

    // OccupancyDelta is the net change of the record count, which every caller
    // folds into m_AssetCount through ApplyAssetCountDelta. Guid is the GUID the record committed
    // under: a record with a superseded GUID commits under the GUID its remaps lead to.
    struct GlobalMapsCommit
    {
        ptrdiff_t OccupancyDelta = 0;
        GUID Guid;
    };
    // Commits one record into the global maps only. By value: the drain moves
    // records from its overlay into the shard with no deep copy under the lock.
    [[nodiscard]] GlobalMapsCommit CommitToGlobalMapsLocked(AssetMetadata md);

    // Drain the published overlay for @p alias into the global maps in
    // writer sections bounded by kSpliceDrainBudget. Takes its own locks;
    // returns when the overlay is gone (fully drained, discarded by an
    // unregister/rebind, or shutdown).
    struct DrainStats
    {
        size_t Sections = 0;
        double MaxSectionMs = 0.0;
        size_t SectionsOverMs = 0; // sections that ran past 1 ms wall
    };
    DrainStats DrainMountOverlay(std::string_view alias);

    // S11: evict a captured set of global-resident records in paced,
    // budget-boxed writer sections (the unmount/rebind counterpart of
    // DrainMountOverlay). Records whose GUID is present in @p
    // overlaySkipAlias's published overlay are skipped — the drain refreshes
    // them in place, so shared-identity rebinds never expose a resolution
    // gap. Takes its own locks; returns DrainStats-shaped section timings.
    DrainStats EvictSourceRecordsPaced(FastHashSet<GUID>&& guids, std::string_view overlaySkipAlias);

    // Discard a source's pending overlay + purge its path claims. Caller
    // holds the writer lock. Used by UnregisterSource/RebindSource/Shutdown.
    void DiscardOverlayForAliasLocked(std::string_view alias);
    void PurgeClaimsUnderPrefixLocked(std::string_view rootPrefixKey);

    // ------------------------------------------------------------------
    // S11 per-source resident-GUID index maintenance. Caller holds the
    // writer lock. Insert attributes by the eviction rule (owner-alias
    // override, else priority-ordered path prefix); erase searches the
    // (few) sources' sets directly so attribution-time skew can never
    // strand a stale membership.
    // ------------------------------------------------------------------
    void IndexResidentGuidLocked(const GUID& guid, const AssetPath& path);
    void UnindexResidentGuidLocked(const GUID& guid);
    // Owner-alias recorded/changed for a bound path: move its GUID's index
    // membership to the owning source (matches the eviction rule's
    // owner-first branch).
    void MoveResidentGuidToOwnerLocked(const GUID& guid, std::string_view ownerAlias);


    // Provenance in-memory cache. Mirrors the project source's SQLite
    // provenance table for O(1) GetProducer / GetProducedAssets lookups.
    // Populated lazily on first touch (PopulateProvenanceCacheLocked) so
    // sessions that never query provenance pay no warm-start cost.
    // Both maps protected by m_RegistryMutex.
    HashMap<GUID, GUID> m_ProvenanceProducer;             // produced -> producer
    HashMap<GUID, Vector<GUID>> m_ProvenanceProduced;     // producer -> produced[]
    bool m_ProvenanceCachePopulated = false;
    // The next query reads the rows again. After a change of the provenance table; requires the registry write lock.
    void ForgetProvenanceLocked();

    // Explicit source-ownership map (AssetPath::Key -> owning source
    // alias). Populated by RegisterAsset(path, preferredSourceAlias).
    // Consulted by GetAssetsForSource / RebindSource / UnregisterSource
    // to avoid ejecting assets that belong to a different overlapping source.
    FastHashMap<std::string, std::string, PathKeyHash, std::equal_to<>> m_AssetSourceOwner;

    // E3: aliases reserved by an in-flight RegisterSource whose staging work
    // runs off-lock. Guarded by m_RegistryMutex.
    FastHashSet<std::string> m_PendingSourceAliases;

    // Missing-file log episodes (keyed by AssetPath::Key). Hot callers (per-frame texture
    // resolution, asset retry loops) re-probe the same missing path every
    // frame; RegisterAsset logs the ERROR once per episode and stays silent
    // until the file appears, which clears the episode (transition-logged) so
    // a later disappearance is a fresh episode. Own mutex — the miss path
    // runs outside m_RegistryMutex and must not contend with registry reads.
    mutable std::mutex m_MissingAssetLogMutex;
    FastHashSet<std::string> m_MissingAssetLogEpisodes;

    // Folders that an ignore rule skips and RegisterAsset has warned about, one Warning
    // per folder per project. Guarded by m_MissingAssetLogMutex.
    FastHashSet<std::string> m_IgnoredFolderWarnings;
    // Unsupported asset files warned about on registration, once per path.
    // Guarded by m_MissingAssetLogMutex.
    FastHashSet<std::string> m_UnsupportedAssetWarnings;
    void WarnUnsupportedAssetOnce(const std::filesystem::path& path,
                                  std::string_view name,
                                  std::string_view extension);
    // Pairs of files with one key, as "unused|used". Guarded by m_MissingAssetLogMutex.
    FastHashSet<std::string> m_UnusedTwinWarnings;
    void WarnUnusedTwinOnce(const AssetPath& unused, const AssetPath& used);
    // Held from the lookup of a file's row to the merge, so that two units of one scan give a row one file.
    std::mutex m_ScannedRowMutex;
    // FindIgnoredFolder's answer per parent folder of a project file, so a folder's marker files
    // are read once. ScanDirectory and RebindSource clear it. Guarded by m_MissingAssetLogMutex.
    FastHashMap<std::string, std::optional<AssetIgnoreRules::IgnoredFolder>> m_IgnoredFolderByParent;
    std::optional<AssetIgnoreRules::IgnoredFolder> FindIgnoredFolderCached(const AssetIgnoreRules& rules,
                                                                          std::string_view canonicalRel,
                                                                          const std::filesystem::path& projectRoot);

    // E5: guarded by m_RegistryMutex; copied out before invocation so the
    // callback runs lock-free.
    GuidRemapCallback m_GuidRemapCallback;

    bool m_Initialized = false;
    ParserRegistry* m_ParserRegistry = nullptr;
    GameEngine::AssetTypeRegistry m_TypeRegistry;

    // E6a: redirect empty fast-path. TryGetAssetMetadata used to pay up to
    // 8 ResolveRedirect store probes per lookup even with zero redirects.
    // Maintained on redirect add/remove/load; read relaxed on the lookup
    // hot path. False negatives are impossible (every mutation path
    // refreshes it); a stale `true` only costs the old probe behavior.
    std::atomic<bool> m_ProjectHasRedirects{false};
    // The same for the stores of the other sources. Kept at mount, unmount and the scan's heals; a stale `true` only
    // costs the probes.
    std::atomic<bool> m_OtherSourceHasRedirects{false};
    bool HasRedirects() const;
    // Recompute m_OtherSourceHasRedirects from every store but the project's. Caller holds
    // m_RegistryMutex.
    void RefreshOtherSourceRedirectFlagLocked();
    // Sets one of the two flags above, or m_HasGuidRemaps. Call it after the redirects of a store or the remaps changed:
    // they decide which asset a GUID names, so m_MetaValueChanges moves too.
    void SetRedirectFlag(std::atomic<bool>& flag, bool hasRedirects);

    // Moves after each kv write that a store accepted (WriteMetaValue), on each nonzero ApplyAssetCountDelta, on each
    // erase in EraseAssetEntryLocked, in BindPathLocked, in SetRedirectFlag, and at the resets in Shutdown and
    // LoadFromFile. A reader that sees it move reads after it. The redirect flags and m_HasGuidRemaps are read with no
    // lock, so SetRedirectFlag releases and the reader acquires. The registry's or the store's lock orders each other
    // read.
    std::atomic<uint64> m_MetaValueChanges{0};

    // Recompute m_ProjectHasRedirects from the project store. Caller must
    // hold m_RegistryMutex (shared or exclusive) for the ProjectStore()
    // dereference.
    void RefreshProjectRedirectFlagLocked();
    std::atomic<bool>& RedirectFlagOf(const SourceEntry& source);
    void RefreshRedirectFlagLocked(const SourceEntry& source);

    // The source whose table has a redirect of `guid`, or null. The table of a source has the redirects of its files.
    // Caller holds m_RegistryMutex.
    SourceEntry* FindSourceWithRedirectLocked(const GUID& guid) const;
    // The record of the asset that `guid` names: the first one on the way from guid along its redirects that has a
    // file, else the first one, else the record of a GUID whose redirect chain leads to the end. When it finds no
    // record, `outChainEnd` has the chain's last GUID. Caller holds m_RegistryMutex.
    const AssetMetadata* FindAssetMetadataLocked(const GUID& guid, GUID& outChainEnd) const;
    // The record of a GUID in `store` whose redirect chain leads to `target`: the only live one, else the
    // one whose path derives `target`, else null. Allocates only when two or more are live.
    // Caller holds m_RegistryMutex.
    const AssetMetadata* FindRedirectSourceRecordLocked(const AssetDatabase::IAssetStore* store,
                                                        const GUID& target) const;
    // The GUID that the record's path derives under the first source that holds the path; null when
    // that source has stored identity or no source holds the path. Caller holds m_RegistryMutex.
    GUID DerivedGuidOfRecordPathLocked(const AssetMetadata& md) const;

    // A registered GUID answers for itself: removes its session alias, and its redirect when that leads to an asset with
    // a record. The redirect of a renamed file stays: the path of its record derives another GUID. Call it after the
    // record is in the maps, with the writer lock held.
    void RetireStaleAliasesOnRegistrationLocked(const GUID& guid);
    // The GUID that a file gets with the name `rowPath` of a deleted one, when it does not keep its own GUID `moved`.
    // Requires the registry write lock.
    std::optional<GUID> FindGuidOfDeletedFileLocked(SourceEntry& source, const std::string& rowPath,
                                                    const GUID& moved) const;
    // Writes into the table of `source` that the file with the GUID `from`, and each of its subassets, has the GUID that
    // `to` gives. `subassetKeys` are the keys that the file's row has. A redirect of `to` that leads back to `from`
    // goes. Requires the registry write lock.
    void AddRenameRedirectsLocked(SourceEntry& source, const GUID& from, const GUID& to,
                                  const Vector<String>& subassetKeys);
    // Removes the redirect of `guid` and those of its subassets. Requires the registry write lock.
    void RemoveOwnRedirectsLocked(SourceEntry& source, const GUID& guid, const Vector<String>& subassetKeys);

    // One asset that changed its GUID, with its path.
    struct MovedGuid
    {
        GUID From;
        GUID To;
        std::filesystem::path Path;
    };
    // An asset that is to change its GUID. `Path` is its path in the source, and `RowPath` the one of its row, which
    // has the letters of the file.
    struct GuidChange
    {
        GUID From;
        GUID To;
        AssetMetadata Asset;
        std::string Path;
        std::string RowPath;
    };
    // Gives the asset its new GUID, in the maps, in its row and in the rows of what it made. Requires the registry
    // write lock. The caller tells the asset manager.
    void ChangeGuidLocked(SourceEntry& source, const GuidChange& change);

    // Rename-kept identity heal. A live rename keeps the renamed asset's
    // session GUID attached to its NEW path (TryRenameAssetPath), so the first
    // registration of the OLD path finds its own derived identity occupied by
    // an asset that no longer lives there. Migrate that asset onto the GUID its
    // current path derives — the identity a fresh session would give it — via
    // the E5 remap machinery, freeing `collidingGuid` for the registrant.
    // That GUID can still be with an asset that an earlier rename took away from the path, so it migrates first.
    // Returns false when the occupancy is NOT the rename-kept shape (a genuine
    // derive collision), leaving `holder` untouched. Caller must hold the
    // writer lock, copy any `holder` fields needed afterwards BEFORE the call
    // (the entry is erased), and fire the GuidRemapCallback for each entry of
    // `outMoved`, in its order, after releasing the lock. `holderRowPath` is the path of its row, which has the
    // letters of the file.
    bool TryHealRenameKeptIdentityLocked(const GUID& collidingGuid,
                                         const AssetMetadata& holder,
                                         SourceEntry& source,
                                         const std::filesystem::path& projectRoot,
                                         const std::string& holderRowPath,
                                         std::vector<MovedGuid>& outMoved);

    // Guards all registry state below (maps, init flags, and async coordinator).
    // Shared lock for reads; unique lock for mutations.
    mutable std::shared_mutex m_RegistryMutex;

    // Held across a whole ReloadProjectIgnoreRules, so the rules of the file read last are the
    // rules applied. Taken before m_RegistryMutex, never while it is held.
    std::mutex m_IgnoreRulesReloadMutex;

    // The asset/file pairs of WarnFileOutsideProject and asset/locator pairs of WarnNonUtf8DependencyPath,
    // so a load, a scan and a reload warn once.
    mutable std::mutex m_OutsideFileWarnMutex;
    mutable FastHashSet<std::string> m_OutsideFilesWarned;

    // Job system integration
    JobSystem::WorkStealingThreadPool* m_JobSystem = nullptr;
    UniquePtr<AsyncRegistryCoordinator> m_AsyncCoordinator;

    // Injected derived-cache factory (see SetAssetDbCacheFactory). Null in
    // runtimes that don't link a cache implementation (the Player), which is
    // what makes them cache-less and SQL-free.
    static AssetDatabase::AssetDbCacheFactory s_CacheFactory;
};

} // namespace GameEngine
