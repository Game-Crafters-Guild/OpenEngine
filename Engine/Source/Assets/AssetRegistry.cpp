#include "Assets/AssetRegistry.h"
#include "Assets/TextureAsset.h"
#include "Audio/AudioDecoderConfig.h"
#include "FileSystem/Content/ContentFileReader.h"
#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/FileSystem.h"
#include "Assets/FbxLoaderOptions.h"
#include "AssetMetaReadCounts.h"
#include "AssetPathSyntax.h"
#include "AssetSource/AssetSourceStoreFile.h"
#include "AsyncRegistryTasks.h"
#include "Assets/AssetDependencyExtractor.h"
#include "FileSystem/FileIdentity.h"
#include "Assets/ParserRegistry.h"
#include "AssetCore/AssetTreeWalk.h"
#include "AssetCore/FoldedPathIndex.h"
#include "AssetCore/PathNormalization.h"
#include "FileSystem/SharedFileRead.h"
#include "AssetCore/SubassetDeriveKeys.h"
#include "AssetDatabase/AssetDatabasePaths.h"
#include "AssetDatabase/IAssetDbCache.h"
#include "AssetDatabase/AssetSourceSnapshot.h"
#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "AssetDatabase/AssetStoreReconciler.h"
#include "AssetDatabase/RedirectChain.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Types/FlatSet.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <cstdint>
#include <format>
#include <mutex>
#include <optional>
#include <regex>
#include <chrono>
#include <thread>
#include <unordered_map>
#include <sstream>
#include <unordered_set>
#include <utility>
#include <vector>

namespace GameEngine
{

namespace
{
// Under the registry mutex. The scan counts as incomplete until its result says that it went through the tree.
static void StoreStartupScan(AssetRegistry::SourceEntry& source, std::future<AssetScanResult> scan)
{
    source.StartupScanIncomplete.store(true, std::memory_order_relaxed);
    source.StartupScanFuture = std::move(scan);
}

// Waits for the startup scan of `source` and logs why it did not go through the tree. The scan itself logs its gaps.
static void TakeStartupScanResult(AssetRegistry::SourceEntry& source, std::future<AssetScanResult> scan)
{
    try
    {
        const AssetScanResult result = scan.get();
        if (result.Status == AssetScanStatus::Complete || result.Status == AssetScanStatus::Partial)
            source.StartupScanIncomplete.store(false, std::memory_order_relaxed);
        else if (result.Status == AssetScanStatus::Cancelled)
            Logger::Log::Info("AssetRegistry: shutdown stopped the startup scan of '{}' before it finished",
                              source.Alias);
        else if (result.Status == AssetScanStatus::Failed)
            Logger::Log::Warning("AssetRegistry: the startup scan of '{}' failed: {}", source.Alias, result.Error);
    }
    catch (const std::exception& e)
    {
        Logger::Log::Warning("AssetRegistry: the startup scan of '{}' ended with exception: {}", source.Alias,
                             e.what());
    }
    catch (...)
    {
        Logger::Log::Warning("AssetRegistry: the startup scan of '{}' ended with unknown exception", source.Alias);
    }
}

// The source and store must outlive their background save. A timeout cannot
// authorize replacing or destroying either object: the save retains raw
// pointers to them. Preserve the ownership barrier even when a save is slow.
static void WaitForFlushRelease(const std::atomic<bool>& flushInProgress,
                                const std::string& alias,
                                const char* site)
{
    constexpr auto kReportInterval = std::chrono::seconds(5);
    constexpr auto kPollInterval = std::chrono::milliseconds(5);
    auto nextReport = std::chrono::steady_clock::now() + kReportInterval;
    while (flushInProgress.load(std::memory_order_acquire))
    {
        if (std::chrono::steady_clock::now() >= nextReport)
        {
            Logger::Log::Warning(
                "AssetRegistry::{}: still waiting for source '{}' to finish saving",
                site, alias);
            nextReport = std::chrono::steady_clock::now() + kReportInterval;
        }
        std::this_thread::sleep_for(kPollInterval);
    }
}

// One writer per source store: only the holder of the source's FlushInProgress
// claim writes the store's file. The holder releases the claim on every exit; a
// claim that outlived a throwing save would stay set, and every wait on it would spin.
class FlushClaim
{
  public:
    // Takes over a claim that the caller won with a compare-exchange.
    explicit FlushClaim(std::atomic<bool>& flushInProgress) : m_Flag(&flushInProgress) {}

    // Waits for the writer in flight, then claims. The wait has no time limit,
    // so a holder of the claim must not ask for it again.
    FlushClaim(std::atomic<bool>& flushInProgress, const std::string& alias, const char* site)
        : m_Flag(&flushInProgress)
    {
        bool expected = false;
        while (!m_Flag->compare_exchange_strong(expected, true))
        {
            WaitForFlushRelease(*m_Flag, alias, site);
            expected = false;
        }
    }

    // A move hands the claim on; the moved-from guard releases nothing.
    FlushClaim(FlushClaim&& other) noexcept : m_Flag(std::exchange(other.m_Flag, nullptr)) {}

    ~FlushClaim()
    {
        if (m_Flag)
            m_Flag->store(false, std::memory_order_release);
    }

    FlushClaim(const FlushClaim&) = delete;
    FlushClaim& operator=(const FlushClaim&) = delete;
    FlushClaim& operator=(FlushClaim&&) = delete;

  private:
    std::atomic<bool>* m_Flag;
};

// The periodic save's job. It owns the source's claim from the tick's compare-exchange on, so a job that the pool
// destroys unrun releases the claim and leaves the dirty flag for the close.
class StoreSyncJob
{
  public:
    StoreSyncJob(SharedPtr<AssetRegistry::SourceEntry> source, FlushClaim claim)
        : m_Source(std::move(source)), m_Claim(std::move(claim))
    {
    }

    void operator()()
    {
        const FlushClaim release = std::move(m_Claim);
        SyncSourceStore(*m_Source);
    }

  private:
    SharedPtr<AssetRegistry::SourceEntry> m_Source;
    // Declared last, so it is destroyed first: the claim is released while m_Source still keeps its flag alive.
    FlushClaim m_Claim;
};

// The longest path whose map key is written on the stack; a longer path builds its key on the heap.
constexpr size_t kPathMapKeyBufferSize = 1024;

// The fs::path form of a map key (AssetPath::Key), to compare it. It names no file.
static std::filesystem::path PathFromMapKey(std::string_view key)
{
    return PathFromUtf8(key);
}

// True when `pathKey` denotes a path strictly inside the root whose
// precomputed prefix (AssetPath(root).Key() + '/') is `rootPrefix`.
static bool PathKeyHasRootPrefix(std::string_view pathKey, std::string_view rootPrefix)
{
    return !rootPrefix.empty() &&
           pathKey.size() > rootPrefix.size() &&
           pathKey.starts_with(rootPrefix);
}

// True when two root prefix keys name the same directory or one nests inside
// the other, in either direction.
static bool RootPrefixKeysNest(std::string_view a, std::string_view b)
{
    return a == b || PathKeyHasRootPrefix(a, b) || PathKeyHasRootPrefix(b, a);
}

// The key a source root is indexed under: the on-disk root run through the same
// normalizer as every asset path (AssetPath::Key), plus the trailing '/'
// that turns a prefix test into a containment test. Compare-only — the root
// itself keeps its on-disk spelling because files are opened from it.
static std::string MakeRootPrefixKey(const std::filesystem::path& root)
{
    return AssetPath(root).Key() + '/';
}

// The overlap policy's second key for a root: the prefix key of the path with
// every symlink resolved, so two spellings of one directory nest under
// RootPrefixKeysNest even when their lexical keys share no prefix. Compare-only
// — files are opened from Root, never from this. Touches the filesystem once
// per registration; falls back to the lexical key when the root cannot be
// resolved.
static std::string MakeCanonicalRootPrefixKey(const std::filesystem::path& root)
{
    return MakeRootPrefixKey(FileSystem::PathAsOnDisk(root));
}

static std::string NormalizeRegistryAssetSourceAlias(std::string_view alias)
{
    std::string out(TrimWhitespaceView(alias));
    return ToLowerAscii(std::move(out));
}

static bool IsValidRegistryAssetSourceAlias(std::string_view alias)
{
    if (alias.empty())
        return false;
    for (char c : alias)
    {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (!(std::isalnum(uc) || c == '_' || c == '-'))
            return false;
    }
    return true;
}

static GUID BuildRegistryAssetSourceNamespaceGuid(std::string_view sourceAlias)
{
    return GUID::Derive(GUID::Null(), String("asset-source-namespace:") + std::string(sourceAlias));
}

// The scan's fingerprint of the file at path with `size` bytes; empty when the file does not open or refuses a read.
static std::string ComputeFingerprint(const std::filesystem::path& path, int64_t size)
{
    return AssetCore::SnapshotFingerprint::ReadHash(path, size,
                                                    AssetCore::SnapshotFingerprint::kScanPrefixFormMaxFileBytes);
}

// Compute the content hash for an asset, reusing a cached snapshot hash
// when the disk fingerprint provably hasn't changed since the snapshot was
// written.
//
// The stat-confirm contract from AssetSourceSnapshot.h is honored here:
// before reusing the cached hash we confirm (Mtime, Size, FileId) all
// match what was just stat'd from disk. If any of those differ — or if
// the cached hash is empty — fall through to the full hash compute.
//
// This is the dominant warm-start savings of Phase 5: RegisterAsset is
// called per-asset on scan, drag-drop, and file-watcher events; each call
// previously rehashed the file unconditionally. With a valid snapshot,
// rehashing is now skipped for unchanged files.
//
// `last` is what the last session saved about the file, empty without it.
static std::string ComputeOrReuseHash(const std::filesystem::path& absPath, const FileSystem::FileFacts& current,
                                      const AssetCore::SnapshotFingerprint& last)
{
    if (!last.Hash.empty() && last.Mtime == current.WriteTime && last.Size == current.Size &&
        last.FileId == current.Id)
        return last.Hash;
    return ComputeFingerprint(absPath, current.Size);
}

// What the last session saved about the file at `canonicalRel`, empty without it. Call with the registry lock held.
static AssetCore::SnapshotFingerprint LastSessionFingerprintLocked(const AssetRegistry::SourceEntry& source,
                                                                   const std::string& canonicalRel)
{
    const auto it = source.SnapshotByPath.find(AssetPaths::FoldStorePathKey(canonicalRel));
    return it != source.SnapshotByPath.end() ? it->second : AssetCore::SnapshotFingerprint{};
}

// Saves the facts and the content hash of the file of a row. The next start finds a renamed file by them.
static void SaveFingerprintToCache(AssetDatabase::IAssetDbCache& cache, const GUID& guid,
                                   const std::filesystem::path& path, const FileSystem::FileFacts& facts,
                                   const AssetCore::SnapshotFingerprint& last)
{
    (void)cache.UpdateFileFingerprint(guid, facts.WriteTime, facts.Size, ComputeOrReuseHash(path, facts, last),
                                      facts.Id, nullptr);
}

// FNV-1a-64 of every byte of the file, from the game's mounted content else the disk, read in ranges of one packed
// part; nullopt when it cannot be read.
static std::optional<uint64_t> ComputeWholeFileHash(const std::filesystem::path& path)
{
    FileSystem::ContentFileReader reader(path);
    if (reader.Size() < 0)
        return std::nullopt;
    std::vector<uint8_t> chunk(static_cast<size_t>(std::min<uint64>(FileSystem::ContentFileReader::kPartBytes,
                                                                     static_cast<uint64>(reader.Size()))));
    uint64_t hash = Hashing::kFnv1a64OffsetBasis;
    for (uint64 offset = 0;;)
    {
        const int64 read = reader.ReadAt(offset, chunk.data(), chunk.size());
        if (read < 0)
            return std::nullopt;
        if (read == 0)
            return hash;
        hash = Hashing::Fnv1a64(chunk.data(), static_cast<size_t>(read), hash);
        offset += static_cast<uint64>(read);
    }
}

// The memo's whole-file hash when the memo describes the same file as the cache's `fingerprint`.
static std::optional<uint64_t> WholeFileHashForFingerprint(const AssetRegistry::SnapshotFingerprint& memo,
                                                           const AssetDatabase::IAssetDbCache::FileFingerprint& fingerprint)
{
    if (memo.Mtime != fingerprint.mtime || memo.Size != fingerprint.size || memo.FileId != fingerprint.fileId)
        return std::nullopt;
    return memo.WholeFileHash;
}

// Buffering sink for AssetParser::ExtractDependencies. Carries the root of
// the referrer's asset source and collects Emit()'d edges into a vector; the
// caller persists them via IAssetDbCache::ReplaceDependencies(GUID, vector<DepEdge>).
//
// One sink per call (per referrer, scoped to one ExtractDependencies
// invocation) — no thread-safety needed beyond what the caller's lock
// discipline already provides.
class BufferingDepEdgeSink final : public DepEdgeSink
{
public:
    explicit BufferingDepEdgeSink(std::filesystem::path sourceRoot) : DepEdgeSink(std::move(sourceRoot)) {}
    void Emit(DepEdge edge) override { m_Edges.push_back(std::move(edge)); }
    void ReportParseError(std::string error) override { m_ParseError = std::move(error); }
    std::vector<DepEdge>& Edges() { return m_Edges; }
    const std::vector<DepEdge>& Edges() const { return m_Edges; }
    std::string& ParseError() { return m_ParseError; }

private:
    std::vector<DepEdge> m_Edges;
    std::string m_ParseError;
};

// Try parser-driven format-aware dep extraction.
// Returns:
//   - true if the parser implements ExtractDependencies (it claimed responsibility);
//     `outEdges` contains its emissions (possibly empty if the asset has no outgoing refs).
//   - false if the parser uses the default no-op base impl;
//     the caller should fall back to AssetDependencyExtractor's syntactic scan.
// `outParseError` gets the parser's error when the file does not parse, else it is empty.
static bool TryExtractParserDepEdges(ParserRegistry* parserRegistry,
                                     const GUID& referrerGuid,
                                     const AssetMetadata& metadata,
                                     const std::filesystem::path& sourceRoot,
                                     std::vector<DepEdge>& outEdges,
                                     std::string& outParseError)
{
    outEdges.clear();
    outParseError.clear();
    if (!parserRegistry)
        return false;
    auto parser = parserRegistry->FindParser(metadata.Path);
    if (!parser)
        return false;
    BufferingDepEdgeSink sink(sourceRoot);
    if (!parser->ExtractDependencies(referrerGuid, metadata, sink))
        return false;
    outEdges = std::move(sink.Edges());
    outParseError = std::move(sink.ParseError());
    return true;
}

static std::string BuildRegistrySourceScopedKey(std::string_view sourceAlias, std::string_view canonicalRelativePath)
{
    if (sourceAlias.empty() || canonicalRelativePath.empty())
        return {};
    // Slash-normalize first. canonicalRelativePath has the letters of the disk or of the caller.
    const std::string slashNormalized = AssetDatabase::AssetStore_TextJsonl::NormalizeCanonicalPath(
        std::string(sourceAlias) + "/" + std::string(canonicalRelativePath));
    // Apply NFC + Unicode case fold so the same logical asset on any
    // platform produces the same key — this is the input to GUID::Derive
    // for derived-identity sources, and we want cross-platform GUID
    // stability there. m_PathToGuid stays platform-native; the JSONL
    // store's index keys fold too (FoldStorePathKey), matching this.
    return AssetPaths::NormalizeForRegistryKey(slashNormalized);
}

// Deterministic GUID for a path under a derived-identity source. Mirrors the
// expression GetOrCreateAssetGUID / RegisterAsset(path, alias) use so every
// derive site produces an identical GUID. Returns Null on bad inputs so callers
// can fall back to their stored-identity behaviour.
static GUID DeriveSourceScopedGuid(const GUID& namespaceGuid,
                                   std::string_view sourceAlias,
                                   std::string_view canonicalRelativePath)
{
    if (namespaceGuid.IsNull())
        return GUID::Null();
    const std::string key = BuildRegistrySourceScopedKey(sourceAlias, canonicalRelativePath);
    if (key.empty())
        return GUID::Null();
    return GUID::Derive(namespaceGuid, key);
}

static bool HasFileOfRow(const AssetRegistry::SourceEntry& source, const std::string& rowPath)
{
    const std::filesystem::path file = source.Root / PathFromUtf8(rowPath);
    std::filesystem::path extendedPath;
    std::error_code ec;
    return std::filesystem::is_regular_file(FileSystem::SystemPathOf(file, extendedPath), ec);
}

// SEAM 4 (stored-identity packages): deterministic fallback identity for a
// file that appears under a MUTABLE stored-identity source with no store row
// — e.g. a file Explorer-copied into an extracted package's Assets/ that has
// not been republished into the package's .assetmanifest yet. Deriving from
// the source-scoped key (instead of GUID::Generate) keeps the identity stable
// across sessions AND across a later republish: PublishPackageAssetManifest
// emits this same derived GUID verbatim, so references authored against the
// fallback remain valid once the file is folded into the published manifest.
// Full decision table: Engine/Include/Assets/Packages/PackageMounts.h.
static GUID MintStoredSourceFallbackGuid(AssetRegistry::SourceEntry& src,
                                         const std::string& canonicalRel)
{
    GUID derived = DeriveSourceScopedGuid(src.NamespaceGuid, src.Alias, canonicalRel);
    if (derived.IsNull())
        return GUID::Generate();
    // A renamed file keeps the GUID that its first path derives. A new file at that path gets the next free one.
    for (AssetDatabase::AssetRecord row{};
         src.HasStore() && src.Store->TryGetAsset(derived, row) &&
         AssetPaths::FoldStorePathKey(row.path) != AssetPaths::FoldStorePathKey(canonicalRel) &&
         HasFileOfRow(src, row.path);)
        derived = GUID::Derive(derived, canonicalRel);

    // Advisory throttle: one Info per source per session, Trace afterwards —
    // a bulk Explorer copy would otherwise flood the log with one line per file.
    const bool firstThisSession = !src.StoredFallbackLogged.exchange(true, std::memory_order_relaxed);
    if (firstThisSession)
    {
        Logger::Log::Info("AssetRegistry: '{}' is not in source '{}''s stored identity; registered with a "
                          "derived fallback GUID. Publish the package to give new files their place in its manifest. "
                          "(Further additions this session log at Trace.)",
                          canonicalRel, src.Alias);
    }
    else
    {
        Logger::Log::Trace("AssetRegistry: '{}' not in source '{}''s stored identity; derived fallback GUID.",
                           canonicalRel, src.Alias);
    }
    return derived;
}

// Resolve a source's DB + derived-cache paths from its descriptor (shared by
// RegisterSource and RebindSource). Absolute-izes relative inputs, defaults
// the cache dir next to the DB, and ensures the cache dir exists.
static void ResolveSourceDbPaths(const AssetSourceDesc& source, AssetRegistry::SourceEntry& entry)
{
    std::error_code ec;
    if (source.AuthoritativeDbFile.empty())
    {
        entry.DbFile.clear();
        entry.CacheDbFile.clear();
        return;
    }
    std::filesystem::path dbFile = source.AuthoritativeDbFile;
    if (!dbFile.is_absolute())
        dbFile = std::filesystem::absolute(dbFile, ec).lexically_normal();
    entry.DbFile = dbFile;

    std::filesystem::path cacheDir = source.CacheRoot;
    if (cacheDir.empty())
        cacheDir = dbFile.parent_path();
    if (!cacheDir.is_absolute())
        cacheDir = std::filesystem::absolute(cacheDir, ec).lexically_normal();
    entry.CacheDbFile = cacheDir / "AssetDbCache.sqlite";

    std::filesystem::create_directories(FileSystem::ExtendedLengthPath(cacheDir), ec);
}

static int64_t FileTimeToInt64(const std::filesystem::file_time_type& t)
{
    return static_cast<int64_t>(t.time_since_epoch().count());
}

static std::filesystem::file_time_type Int64ToFileTime(int64_t t)
{
    using clock = std::filesystem::file_time_type;
    return clock(clock::duration(t));
}

// The scan's size and write time of the file at path, with a zero one read from the disk, and the file's identity.
static FileSystem::FileFacts ScannedFileFacts(const std::filesystem::path& path, int64_t size, int64_t writeTime)
{
    if (size == 0 || writeTime == 0)
    {
        if (std::optional<FileSystem::FileFacts> onDisk = FileSystem::ReadFileFacts(path))
        {
            if (size != 0)
                onDisk->Size = size;
            if (writeTime != 0)
                onDisk->WriteTime = writeTime;
            return std::move(*onDisk);
        }
    }
    return {size, writeTime, ReadFileIdentity(path).ToString()};
}

// Under the registry's writer lock.
static void RememberGaps(AssetRegistry::SourceEntry& source, const AssetScanGaps& gaps)
{
    const auto keyOf = [&source](const std::filesystem::path& folder)
    {
        std::string name;
        // The root is not below itself, and its key is empty.
        if (!AssetRegistry::TryComputeCanonicalRelativePath(source.Root, folder, name))
            name.clear();
        return AssetPaths::FoldStorePathKey(name);
    };
    for (const std::filesystem::path& folder : gaps.UnreadFolders)
        source.UnreadFolders.insert(keyOf(folder));
    for (const std::filesystem::path& folder : gaps.PartlyReadFolders)
        source.PartlyReadFolders.insert(keyOf(folder));
}

static void RememberFoldersOf(AssetRegistry::SourceEntry& source,
                              const std::vector<AssetDatabase::AssetRecord>& rowsWithoutAnswer)
{
    for (const AssetDatabase::AssetRecord& row : rowsWithoutAnswer)
        source.PartlyReadFolders.insert(AssetPaths::FoldStorePathKey(AssetPaths::StorePathParentDir(row.path)));
}

// Takes out of `compared` each file that can be the new path of a row without an answer: the same file id, or the same
// size and content. It keeps its mark and is compared again when the row answers. A healed file has its partner.
static void KeepMarksOfPossiblePartners(const AssetDatabase::IAssetDbCache& cache,
                                        const std::vector<AssetDatabase::AssetRecord>& rowsWithoutAnswer,
                                        const std::vector<AssetDatabase::ReconcileHeal>& heals,
                                        std::vector<AssetDatabase::IAssetDbCache::UnpairedFile>& compared)
{
    if (rowsWithoutAnswer.empty() || compared.empty())
        return;
    const auto contentKey = [](int64_t size, const std::string& hash) { return std::to_string(size) + "|" + hash; };
    FastHashSet<std::string> fileIds;
    FastHashSet<std::string> contents;
    for (const AssetDatabase::AssetRecord& row : rowsWithoutAnswer)
    {
        AssetDatabase::IAssetDbCache::FileFingerprint fingerprint;
        if (!cache.TryGetFileFingerprint(row.guid, fingerprint))
            continue;
        if (!fingerprint.fileId.empty())
            fileIds.insert(fingerprint.fileId);
        contents.insert(contentKey(fingerprint.size, fingerprint.contentHash));
    }
    FastHashSet<GUID> healed;
    for (const AssetDatabase::ReconcileHeal& heal : heals)
        healed.insert(heal.To);
    std::erase_if(compared,
                  [&](const AssetDatabase::IAssetDbCache::UnpairedFile& file)
                  {
                      const bool isPossible =
                          fileIds.contains(file.FileId) || contents.contains(contentKey(file.Size, file.ContentHash));
                      return isPossible && !healed.contains(file.Guid);
                  });
}

} // namespace

AssetDatabase::AssetDbCacheFactory AssetRegistry::s_CacheFactory;

void AssetRegistry::SetAssetDbCacheFactory(AssetDatabase::AssetDbCacheFactory factory)
{
    s_CacheFactory = std::move(factory);
}

AssetRegistry::AssetRegistry() = default;

AssetRegistry::~AssetRegistry()
{
    if (m_Initialized)
    {
        Shutdown();
    }
}

// ------------------------------------------------------------------
// Source lookup helpers
// ------------------------------------------------------------------

AssetRegistry::SourceEntry* AssetRegistry::FindSourceByAlias(std::string_view alias)
{
    const std::string normalized = NormalizeRegistryAssetSourceAlias(alias);
    for (auto& src : m_Sources)
    {
        if (src->Alias == normalized)
            return src.get();
    }
    return nullptr;
}

void AssetRegistry::SetGuidRemapCallback(GuidRemapCallback callback)
{
    std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
    m_GuidRemapCallback = std::move(callback);
}

void AssetRegistry::RefreshProjectRedirectFlagLocked()
{
    AssetDatabase::IAssetStore* store = ProjectStore();
    SetRedirectFlag(m_ProjectHasRedirects, store && !store->EnumerateRedirects().empty());
}

std::atomic<bool>& AssetRegistry::RedirectFlagOf(const SourceEntry& source)
{
    return &source == m_ProjectSource.get() ? m_ProjectHasRedirects : m_OtherSourceHasRedirects;
}

void AssetRegistry::RefreshRedirectFlagLocked(const SourceEntry& source)
{
    if (&source == m_ProjectSource.get())
        RefreshProjectRedirectFlagLocked();
    else
        RefreshOtherSourceRedirectFlagLocked();
}

void AssetRegistry::SetRedirectFlag(std::atomic<bool>& flag, bool hasRedirects)
{
    flag.store(hasRedirects, std::memory_order_relaxed);
    m_MetaValueChanges.fetch_add(1u, std::memory_order_release);
}

void AssetRegistry::RefreshOtherSourceRedirectFlagLocked()
{
    const AssetDatabase::IAssetStore* projectStore = ProjectStore();
    const bool any = std::any_of(m_Sources.begin(), m_Sources.end(),
                                 [projectStore](const SharedPtr<SourceEntry>& source)
                                 {
                                     const AssetDatabase::IAssetStore* store = source ? source->Store.get() : nullptr;
                                     return store && store != projectStore && !store->EnumerateRedirects().empty();
                                 });
    SetRedirectFlag(m_OtherSourceHasRedirects, any);
}

SharedPtr<AssetRegistry::SourceEntry> AssetRegistry::ProjectSourcePinned() const
{
    // Block A.2 pin point. Copy the SharedPtr under shared_lock so the
    // local return value owns its own refcount independent of the
    // registry's m_ProjectSource. After this returns, the caller can
    // release any locks and keep using the SourceEntry — its lifetime is
    // bound to the returned SharedPtr's scope, not the registry's.
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    return m_ProjectSource;
}

SharedPtr<AssetRegistry::SourceEntry> AssetRegistry::PinSourceLocked(const SourceEntry* found) const
{
    if (!found)
        return nullptr;
    for (const auto& src : m_Sources)
    {
        if (src.get() == found)
            return src;
    }
    return nullptr;
}

const AssetRegistry::SourceEntry* AssetRegistry::FindSourceByAlias(std::string_view alias) const
{
    const std::string normalized = NormalizeRegistryAssetSourceAlias(alias);
    for (const auto& src : m_Sources)
    {
        if (src->Alias == normalized)
            return src.get();
    }
    return nullptr;
}

AssetRegistry::SourceEntry* AssetRegistry::FindSourceForPath(const std::filesystem::path& absPath)
{
    if (absPath.empty())
        return nullptr;
    // E4: one normalization of the query path, then a prefix compare per
    // source against the precomputed RootPrefixKey. No syscalls — the old
    // shape ran TryMakeCanonicalRelativePath (2× fs::absolute) per source.
    // m_Sources is sorted by priority descending; first match wins.
    const std::string pathKey = AssetPath(absPath).Key();
    for (auto& src : m_Sources)
    {
        if (PathKeyHasRootPrefix(pathKey, src->RootPrefixKey))
            return src.get();
    }
    return nullptr;
}

const AssetRegistry::SourceEntry* AssetRegistry::FindSourceForPath(const std::filesystem::path& absPath) const
{
    return const_cast<AssetRegistry*>(this)->FindSourceForPath(absPath);
}

std::optional<std::filesystem::path> AssetRegistry::TryResolveIntoSource(const std::filesystem::path& path) const
{
    // A relative path joins the project root, so its spelling is under a source root.
    if (path.empty() || path.is_relative())
        return std::nullopt;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        if (FindSourceForPath(path))
            return std::nullopt;
    }
    std::filesystem::path resolved = FileSystem::PathAsOnDisk(path).lexically_normal();
    const std::string resolvedKey = AssetPath(resolved).Key();
    std::filesystem::path linkedRoot;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        if (FindSourceForPath(resolved))
            return resolved;
        // A source root spelled through a symbolic link holds the resolved path under its canonical key.
        for (const auto& source : m_Sources)
        {
            if (PathKeyHasRootPrefix(resolvedKey, source->CanonicalRootPrefixKey))
            {
                linkedRoot = source->Root;
                break;
            }
        }
    }
    if (linkedRoot.empty())
        return std::nullopt;
    const std::filesystem::path linkedTarget = FileSystem::PathAsOnDisk(linkedRoot).lexically_normal();
    std::filesystem::path spelled = linkedRoot / resolved.lexically_relative(linkedTarget);
    // A link moved after the mount spells the path outside its root: give no answer, so that a caller does not recurse.
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    if (!FindSourceForPath(spelled))
        return std::nullopt;
    return spelled;
}

bool AssetRegistry::IsInsideAssetSource(const std::filesystem::path& path) const
{
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        if (FindSourceForPath(path))
            return true;
    }
    return IsOnAssetSourceDrive(path) && TryResolveIntoSource(path).has_value();
}

// The key of the root of `path`: on Windows its drive (for a share, its server), elsewhere "/". Empty for no root.
static std::string RootPathKey(const std::filesystem::path& path)
{
    return AssetPath(path.root_path()).Key();
}

bool AssetRegistry::IsOnAssetSourceDrive(const std::filesystem::path& path) const
{
    const std::string rootKey = RootPathKey(path);
    if (rootKey.empty())
        return false;
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    for (const auto& source : m_Sources)
    {
        if (rootKey == RootPathKey(PathFromMapKey(source->RootPrefixKey)) ||
            rootKey == RootPathKey(PathFromMapKey(source->CanonicalRootPrefixKey)))
            return true;
    }
    return false;
}

void AssetRegistry::WarnFileOutsideProject(const std::filesystem::path& asset, const std::filesystem::path& file) const
{
    const std::string assetText = PathToUtf8(asset);
    // A file on no source's drive keeps its spelling: the warning reads no other drive or machine.
    const std::string fileText = PathToUtf8(IsOnAssetSourceDrive(file) ? FileSystem::PathAsOnDisk(file) : file);
    {
        std::lock_guard<std::mutex> lock(m_OutsideFileWarnMutex);
        if (!m_OutsideFilesWarned.insert(assetText + '\n' + fileText).second)
            return;
    }
    Logger::Log::Warning("'{0}' names '{1}', which is outside the project: an export ships only files "
                         "inside the project. Move '{1}' into the project's Assets folder and name it from '{0}' by "
                         "its new place.",
                         assetText, fileText);
}

void AssetRegistry::WarnNonUtf8DependencyPath(const std::filesystem::path& asset,
                                              std::string_view fieldLocator) const
{
    const std::string assetText = PathToUtf8(asset);
    const bool printableLocator =
        !fieldLocator.empty() && IsValidUtf8(fieldLocator) && !ContainsControlCharacter(fieldLocator);
    const std::string_view locatorKey = printableLocator ? fieldLocator : std::string_view{};
    // NUL cannot appear in a path, keeping these keys distinct from WarnFileOutsideProject's '\n'-joined pairs.
    std::string dedupeKey;
    dedupeKey.reserve(assetText.size() + 1u + locatorKey.size());
    dedupeKey.append(assetText);
    dedupeKey.push_back('\0');
    dedupeKey.append(locatorKey);
    {
        std::lock_guard<std::mutex> lock(m_OutsideFileWarnMutex);
        if (!m_OutsideFilesWarned.insert(std::move(dedupeKey)).second)
            return;
    }
    if (printableLocator)
    {
        Logger::Log::Warning(
            "'{}' ({}): a dependency path is not UTF-8 text, so an export does not ship the file it names. "
            "Save the file as UTF-8 text.",
            assetText, fieldLocator);
    }
    else
    {
        Logger::Log::Warning(
            "'{}': a dependency path is not UTF-8 text, so an export does not ship the file it names. "
            "Save the file as UTF-8 text.",
            assetText);
    }
}

bool AssetRegistry::TryBuildSourceScopedKeyForPath(const std::filesystem::path& absPath,
                                                    std::string& outKey,
                                                    GUID& outNamespaceGuid,
                                                    std::string* outCanonicalRel) const
{
    outKey.clear();
    outNamespaceGuid = GUID::Null();
    if (outCanonicalRel)
        outCanonicalRel->clear();
    if (absPath.empty())
        return false;

    // E4: prefix compare against the precomputed root keys; the source-
    // relative path is the suffix past the prefix (both sides are keys, so
    // the suffix is already canonical).
    const std::string pathKey = AssetPath(absPath).Key();
    for (const auto& src : m_Sources)
    {
        if (!src->DerivedIdentity)
            continue;
        if (!PathKeyHasRootPrefix(pathKey, src->RootPrefixKey))
            continue;
        outKey = BuildRegistrySourceScopedKey(src->Alias, pathKey.substr(src->RootPrefixKey.size()));
        outNamespaceGuid = src->NamespaceGuid;
        if (outCanonicalRel)
            (void)AssetPaths::TryMakeCanonicalRelativePath(src->Root, absPath, *outCanonicalRel);
        return true;
    }
    return false;
}

// The path that the row of `file` has in the table of `source`, with the letters of `file`. False for a source whose rows
// do not follow its files.
static bool TryMakeRowPath(const AssetRegistry::SourceEntry& source, const std::filesystem::path& file,
                           std::string& outRowPath)
{
    return (source.DerivedIdentity || (!source.IsImmutable && !source.IsReadOnly)) &&
           AssetPaths::TryMakeCanonicalRelativePath(source.Root, file, outRowPath);
}

// A start skips a file that did not change, and leaves its row under the GUID that the file had before its last rename.
// Gives that row the GUID that the file has now. True when a row changed. The project's cache has the files that each
// asset made, also an asset of a package.
static bool GiveRowGuidOfFile(AssetRegistry::SourceEntry& source, AssetDatabase::IAssetDbCache* projectCache,
                              const std::filesystem::path& file, const GUID& guid)
{
    std::string rowPath;
    if (!source.DerivedIdentity || !source.HasStore() || !TryMakeRowPath(source, file, rowPath))
        return false;
    struct MovedRow
    {
        AssetDatabase::AssetRecord Row;
        // Has the cache's edges and made files while each row leaves its GUID: two files can change their GUIDs.
        GUID Between;
        std::optional<AssetDatabase::IAssetDbCache::FileFingerprint> File;
    };
    std::vector<MovedRow> moved;
    GUID owner = guid;
    for (std::optional<GUID> holder = source.Store->LookupGuidByPath(rowPath); holder && *holder != owner;)
    {
        std::optional<AssetDatabase::AssetRecord> row = source.Store->TakeAsset(*holder);
        if (!row)
            break;
        row->guid = owner;
        moved.push_back({std::move(*row), GUID::Generate(), std::nullopt});
        MovedRow& step = moved.back();
        if (projectCache)
            (void)projectCache->RedirectProvenance(*holder, step.Between, nullptr);
        if (source.Cache)
        {
            AssetDatabase::IAssetDbCache::FileFingerprint facts;
            if (source.Cache->TryGetFileFingerprint(*holder, facts))
                step.File = std::move(facts);
            (void)source.Cache->RemoveRedirectedAsset(*holder, step.Between, nullptr);
        }
        // The row that has this GUID still is the one of another file, which got its name from an earlier rename too.
        AssetDatabase::AssetRecord next{};
        if (!source.Store->TryGetAsset(owner, next))
            break;
        holder = owner;
        owner = DeriveSourceScopedGuid(source.NamespaceGuid, source.Alias, next.path);
    }
    for (const auto& [row, between, facts] : moved)
    {
        (void)source.Store->UpsertAsset(row, nullptr);
        if (projectCache)
            (void)projectCache->RedirectProvenance(between, row.guid, nullptr);
        if (!source.Cache)
            continue;
        (void)source.Cache->RemoveRedirectedAsset(between, row.guid, nullptr);
        (void)source.Cache->UpsertAsset(row, nullptr);
        if (facts)
            (void)source.Cache->UpdateFileFingerprint(row.guid, facts->mtime, facts->size, facts->contentHash,
                                                      facts->fileId, nullptr);
    }
    if (moved.empty())
        return false;
    source.StoreDirty.store(true, std::memory_order_relaxed);
    return true;
}

// Writes, corrects or removes the note that a rename took the file of `row` away from its published path. True when
// `row` changed.
static bool NoteRename(const AssetRegistry::SourceEntry& source, AssetDatabase::AssetRecord& row)
{
    const auto published = source.PublishedPaths.find(row.guid);
    if (published == source.PublishedPaths.end())
        return false;
    if (AssetPaths::FoldStorePathKey(published->second) == AssetPaths::FoldStorePathKey(row.path))
        return row.kv.erase(AssetRegistry::kRenamedFromKvKey) > 0;
    std::string& note = row.kv[AssetRegistry::kRenamedFromKvKey];
    if (note == published->second)
        return false;
    note = published->second;
    return true;
}

// Whether the file at `path` is the one that this machine last saw for the asset. False when it never saw one. Version
// control writes an unchanged file as a new one, so the content decides when the facts differ.
static bool IsLastFileOfAsset(const AssetRegistry::SourceEntry& source, const GUID& guid, const std::string& path)
{
    const std::filesystem::path file = source.Root / PathFromUtf8(path);
    const std::optional<FileSystem::FileFacts> facts = FileSystem::ReadFileFacts(file);
    AssetDatabase::IAssetDbCache::FileFingerprint last;
    if (!facts || !source.Cache || !source.Cache->TryGetFileFingerprint(guid, last))
        return false;
    if (*facts == FileSystem::FileFacts{last.size, last.mtime, last.fileId})
        return true;
    return facts->Size == last.size && !last.contentHash.empty() &&
           ComputeFingerprint(file, facts->Size) == last.contentHash;
}

// Whether a person gave the file of `row` its path. The start that finds a file that was renamed while no editor was
// open writes no note, so `renamed` has its GUID.
static bool IsRenamedByPerson(const AssetRegistry::SourceEntry& source, const AssetDatabase::IAssetStore& manifest,
                              const AssetDatabase::AssetRecord& row, const std::string& publishedPath,
                              const std::vector<GUID>& renamed, bool isNewVersion)
{
    if (row.kv.contains(AssetRegistry::kRenamedFromKvKey))
        return true;
    if (std::find(renamed.begin(), renamed.end(), row.guid) == renamed.end())
        return false;
    // The scan followed the file by its identity on disk. A new version can rename two files with one content the other
    // way round than its manifest does, and the manifest tells which is which.
    const std::optional<GUID> owner = manifest.LookupGuidByPath(row.path);
    return !(isNewVersion && owner && *owner != row.guid && IsLastFileOfAsset(source, row.guid, publishedPath));
}

// Whether the row of a published file keeps its path when the manifest gives the file another one. `isRenamed`: a
// person chose the path. `isNewVersion`: the table was written for another version of the package.
static bool KeepsPathInMerge(const AssetRegistry::SourceEntry& source, const AssetDatabase::IAssetStore& manifest,
                             const AssetDatabase::IAssetStore& store, const AssetDatabase::AssetRecord& row,
                             const std::string& publishedPath, const std::vector<GUID>& renamed, bool isRenamed,
                             bool isNewVersion)
{
    const std::optional<GUID> owner = manifest.LookupGuidByPath(row.path);
    const bool isTaken = owner && *owner != row.guid;
    if (!HasFileOfRow(source, publishedPath))
        return isRenamed || !isTaken;
    if (!isRenamed)
        return false;
    // A new version writes its files at their published paths, also over one that a person renamed. In the same version
    // both files can be others too, after an edit or a pull.
    const std::optional<GUID> holder = store.LookupGuidByPath(publishedPath);
    if (isTaken && isNewVersion && HasFileOfRow(source, row.path) && !IsLastFileOfAsset(source, row.guid, row.path) &&
        !(holder && IsLastFileOfAsset(source, *holder, publishedPath)))
        return false;
    if (HasFileOfRow(source, row.path))
        return true;
    // The file of the person is gone. The published path can have another renamed file, which goes first.
    AssetDatabase::AssetRecord other{};
    AssetDatabase::AssetRecord published{};
    if (!holder || !store.TryGetAsset(*holder, other))
        return false;
    const bool isPublished = manifest.TryGetAsset(*holder, published);
    const bool isOtherRenamed =
        isPublished ? IsRenamedByPerson(source, manifest, other, published.path, renamed, isNewVersion)
                    : other.kv.contains(AssetRegistry::kRenamedFromKvKey);
    // The lookup folds letters and a disk can tell them apart. Two rows could ask each other without an end.
    if (!isOtherRenamed || !HasFileOfRow(source, other.path))
        return false;
    return !isPublished || KeepsPathInMerge(source, manifest, store, other, published.path, renamed,
                                            /*isRenamed=*/true, isNewVersion);
}

// True when the redirect chain from `from` passes through `guid`.
static bool RedirectChainReaches(const AssetDatabase::IAssetStore& store, const GUID& from, const GUID& guid)
{
    GUID current = from;
    for (int depth = 0; depth < AssetDatabase::kMaxRedirectChainDepth; ++depth)
    {
        const std::optional<GUID> next = store.ResolveRedirect(current);
        if (!next || *next == current)
            return false;
        if (*next == guid)
            return true;
        current = *next;
    }
    return false;
}

static Vector<String> SubassetDeriveKeysIn(const AssetDatabase::AssetRecord& row)
{
    const auto it = row.kv.find(kSubassetDeriveKeysKvKey);
    return it != row.kv.end() ? SplitSubassetDeriveKeys(it->second) : Vector<String>{};
}

static Vector<String> SubassetDeriveKeysOf(const AssetDatabase::IAssetStore& store, const GUID& guid)
{
    AssetDatabase::AssetRecord row{};
    return store.TryGetAsset(guid, row) ? SubassetDeriveKeysIn(row) : Vector<String>{};
}

// The row of the first file that the redirects of `guid` lead to: a rename from before the package had a manifest.
static std::optional<AssetDatabase::AssetRecord> FindRowOfRenamedFile(const AssetRegistry::SourceEntry& source,
                                                                      const GUID& guid)
{
    std::optional<AssetDatabase::AssetRecord> found;
    (void)AssetDatabase::ChaseRedirectChain(
        *source.Store, guid, AssetDatabase::RedirectTargetCheck::FirstResidentRecord,
        [&](const GUID& next)
        {
            AssetDatabase::AssetRecord row{};
            if (!source.Store->TryGetAsset(next, row) || !HasFileOfRow(source, row.path))
                return false;
            found = std::move(row);
            return true;
        });
    return found;
}

// Ends the redirect of the asset of `row` and those of its parts. The manifest can lack the parts, and a row of the
// renamed file has them then, also when that file is gone.
static void RemoveRedirectsOf(const AssetRegistry::SourceEntry& source, const AssetDatabase::AssetRecord& row)
{
    AssetDatabase::IAssetStore& store = *source.Store;
    Vector<String> subassetKeys = SubassetDeriveKeysIn(row);
    (void)AssetDatabase::ChaseRedirectChain(
        store, row.guid, AssetDatabase::RedirectTargetCheck::FirstResidentRecord,
        [&](const GUID& next)
        {
            const Vector<String> keys = SubassetDeriveKeysOf(store, next);
            subassetKeys.insert(subassetKeys.end(), keys.begin(), keys.end());
            return false;
        });
    (void)store.RemoveRedirect(row.guid, nullptr);
    for (const String& key : subassetKeys)
        (void)store.RemoveRedirect(GUID::Derive(row.guid, key), nullptr);
}

// Leads the GUIDs behind `from` to `to`, with those of the parts of the file. A GUID that has a row names that asset.
static void LeadRedirectsBehind(AssetDatabase::IAssetStore& store, const GUID& from, const GUID& to,
                                const Vector<String>& subassetKeys)
{
    std::optional<GUID> next = store.ResolveRedirect(from);
    for (int depth = 0; next && *next != from && *next != to && depth < AssetDatabase::kMaxRedirectChainDepth; ++depth)
    {
        const GUID behind = *next;
        next = store.ResolveRedirect(behind);
        if (AssetDatabase::AssetRecord row{}; store.TryGetAsset(behind, row))
            continue;
        (void)store.AddRedirect(behind, to, nullptr);
        for (const String& key : subassetKeys)
            (void)store.AddRedirect(GUID::Derive(behind, key), GUID::Derive(to, key), nullptr);
    }
}

// A redirect of a published GUID is from a rename before the package had its manifest. The asset keeps it only while it
// has no file and the redirect finds one. Else a save would write a GUID that no other computer has.
static void EndRedirectsOfPublishedRows(AssetRegistry::SourceEntry& source)
{
    AssetDatabase::IAssetStore& store = *source.Store;
    for (const AssetDatabase::RedirectRecord& redirect : store.EnumerateRedirects())
    {
        AssetDatabase::AssetRecord row{};
        if (!source.PublishedPaths.contains(redirect.from) || !store.TryGetAsset(redirect.from, row))
            continue;
        const bool hasFile = HasFileOfRow(source, row.path);
        if (!hasFile && FindRowOfRenamedFile(source, row.guid))
            continue;
        RemoveRedirectsOf(source, row);
        source.StoreDirty.store(true, std::memory_order_relaxed);
        // Scenes can have the GUID of the new name. When it leads to another file or names an asset, it stays.
        if (AssetDatabase::AssetRecord other{};
            !hasFile || source.PublishedPaths.contains(redirect.to) || store.TryGetAsset(redirect.to, other) ||
            FindRowOfRenamedFile(source, redirect.to))
            continue;
        (void)store.AddRedirect(redirect.to, row.guid, nullptr);
        for (const String& key : SubassetDeriveKeysIn(row))
            (void)store.AddRedirect(GUID::Derive(redirect.to, key), GUID::Derive(row.guid, key), nullptr);
    }
}

// Names the version of the package in its table: the number of the package, and a digest of the published names for a
// package that a person changes without a new number. Two versions are the same when their texts are equal.
static std::string MakePublishedVersion(const AssetRegistry::SourceEntry& source)
{
    uint64_t digest = 0; // A sum, because the paths have no order.
    for (const auto& [guid, path] : source.PublishedPaths)
        digest += Hashing::Fnv1a64(path, Hashing::Fnv1a64(guid.ToString()));
    return std::format("{}+{:016x}", source.IdentityManifestVersion, digest);
}

// The rows of `manifest` that name a file.
static std::vector<AssetDatabase::AssetRecord> ReadPublishedRows(const AssetDatabase::IAssetStore& manifest)
{
    std::vector<AssetDatabase::AssetRecord> rows = manifest.EnumerateAssets();
    std::erase_if(rows, [](const AssetDatabase::AssetRecord& rec)
                  { return rec.guid.IsNull() || rec.path.empty() || rec.missing; });
    return rows;
}

// Keeps the published paths for the session, and the version of the package in its table.
static void SetPublishedPaths(AssetRegistry::SourceEntry& source,
                              const std::vector<AssetDatabase::AssetRecord>& publishedRows)
{
    source.PublishedPaths.clear();
    for (const AssetDatabase::AssetRecord& rec : publishedRows)
        source.PublishedPaths.insert_or_assign(rec.guid, rec.path);
    if (source.Store->SetContentVersion(MakePublishedVersion(source)))
        source.StoreDirty.store(true, std::memory_order_relaxed);
}

// The GUIDs that name a file by themselves, with those of its parts: each published one that has its file, and one from
// before a rename that another file has now. A part has no row, so a redirect from such a GUID would show the part of
// another file.
static std::unordered_set<GUID> CollectOwnGuids(const AssetRegistry::SourceEntry& source,
                                                const AssetDatabase::IAssetStore& manifest,
                                                const std::vector<AssetDatabase::RedirectRecord>& redirects)
{
    std::unordered_set<GUID> own;
    const auto add = [&](const GUID& guid, const GUID& publishedGuid)
    {
        own.insert(guid);
        for (const String& key : SubassetDeriveKeysOf(manifest, publishedGuid))
            own.insert(GUID::Derive(guid, key));
        // The author can publish a model that no editor has loaded, and its row in the manifest has no parts then.
        for (const String& key : SubassetDeriveKeysOf(*source.Store, guid))
            own.insert(GUID::Derive(guid, key));
    };
    AssetDatabase::AssetRecord row{};
    for (const auto& [guid, path] : source.PublishedPaths)
    {
        // An asset without its file can have a redirect to the file that took the name of another published one.
        if (!source.Store->TryGetAsset(guid, row) || !row.missing)
            add(guid, guid);
    }
    for (const AssetDatabase::RedirectRecord& redirect : redirects)
    {
        if (source.Store->TryGetAsset(redirect.from, row) && HasFileOfRow(source, row.path))
            add(redirect.from, redirect.to);
    }
    return own;
}

// Leads the GUIDs from before a rename to the published ones, as `manifest` does.
static void TakePublishedRedirects(AssetRegistry::SourceEntry& source, const AssetDatabase::IAssetStore& manifest)
{
    AssetDatabase::IAssetStore& store = *source.Store;
    const std::vector<AssetDatabase::RedirectRecord> published = manifest.EnumerateRedirects();
    const std::vector<AssetDatabase::RedirectRecord> present = store.EnumerateRedirects();
    if (published.empty() && present.empty())
        return;
    const std::unordered_set<GUID> own = CollectOwnGuids(source, manifest, published);
    std::vector<AssetDatabase::RedirectRecord> turned;
    bool isChanged = false;
    for (const AssetDatabase::RedirectRecord& redirect : present)
    {
        if (!own.contains(redirect.from))
            continue;
        isChanged |= store.RemoveRedirect(redirect.from);
        // A part has no row that says whose it is, so its redirect turns with the one of its file.
        if (source.PublishedPaths.contains(redirect.from))
            turned.push_back({redirect.to, redirect.from});
    }
    const auto add = [&](const AssetDatabase::RedirectRecord& redirect)
    {
        if (!own.contains(redirect.from) && store.ResolveRedirect(redirect.from) != redirect.to &&
            !RedirectChainReaches(store, redirect.to, redirect.from))
            isChanged |= store.AddRedirect(redirect.from, redirect.to);
    };
    for (const AssetDatabase::RedirectRecord& redirect : published)
        add(redirect);
    // A rename from before the first manifest led the GUID of the file to the one that its new path derives. Scenes can
    // have that one too. When an asset has that GUID, it keeps it, and so do its parts.
    AssetDatabase::AssetRecord row{};
    for (const AssetDatabase::RedirectRecord& redirect : turned)
    {
        if (store.ResolveRedirect(redirect.from) || store.TryGetAsset(redirect.from, row))
            continue;
        add(redirect);
        for (const String& key : SubassetDeriveKeysOf(store, redirect.to))
            add({GUID::Derive(redirect.from, key), GUID::Derive(redirect.to, key)});
    }
    if (isChanged)
        source.StoreDirty.store(true, std::memory_order_relaxed);
}

// Gives the published files the paths of `manifest` and returns how many rows changed. `outConflicts` counts the rows
// whose GUID gave way to a published one. DrainDisplacedIdentities leads their GUIDs to the published ones.
static size_t MergePublishedRows(AssetRegistry::SourceEntry& source, const AssetDatabase::IAssetStore& manifest,
                                 const std::vector<GUID>& renamed, size_t& outConflicts)
{
    AssetDatabase::IAssetStore& store = *source.Store;
    std::vector<AssetDatabase::AssetRecord> published = ReadPublishedRows(manifest);
    const std::string tableVersion = store.GetContentVersion();
    SetPublishedPaths(source, published);
    const bool isNewVersion = !tableVersion.empty() && tableVersion != store.GetContentVersion();

    std::vector<AssetDatabase::AssetRecord> moved;
    std::vector<AssetDatabase::AssetRecord> added;
    std::unordered_set<GUID> movedGuids;
    const auto takePublishedPath = [&](AssetDatabase::AssetRecord row, const std::string& path, bool isRenamed)
    {
        if (isRenamed && HasFileOfRow(source, row.path))
            Logger::Log::Warning("AssetRegistry: an update of source '{}' has written over the renamed file '{}'. "
                                 "References to it find '{}' now. If you need its old content, take it from version "
                                 "control.",
                                 source.Alias, row.path, path);
        row.path = path;
        (void)NoteRename(source, row);
        movedGuids.insert(row.guid);
        moved.push_back(std::move(row));
    };
    size_t merged = 0;
    size_t renamedFiles = 0;
    for (AssetDatabase::AssetRecord& rec : published)
    {
        AssetDatabase::AssetRecord row{};
        if (!store.TryGetAsset(rec.guid, row))
        {
            added.push_back(std::move(rec));
            continue;
        }
        if (AssetPaths::FoldStorePathKey(row.path) == AssetPaths::FoldStorePathKey(rec.path))
        {
            if (NoteRename(source, row))
            {
                (void)store.UpsertAsset(row, nullptr);
                ++merged;
            }
            continue;
        }
        const bool isRenamed = IsRenamedByPerson(source, manifest, row, rec.path, renamed, isNewVersion);
        if (KeepsPathInMerge(source, manifest, store, row, rec.path, renamed, isRenamed, isNewVersion))
        {
            renamedFiles += isRenamed ? 1 : 0;
            // An editor without the note can have renamed the file, or it was renamed on another computer.
            if ((isRenamed || HasFileOfRow(source, row.path)) && NoteRename(source, row))
            {
                (void)store.UpsertAsset(row, nullptr);
                ++merged;
            }
            if (!store.LookupGuidByPath(rec.path) && HasFileOfRow(source, rec.path))
                Logger::Log::Info("AssetRegistry: '{}' was renamed in source '{}' and keeps its references. The '{}' "
                                  "that the package has brought gets a GUID of its own.",
                                  row.path, source.Alias, rec.path);
            continue;
        }
        takePublishedPath(std::move(row), rec.path, isRenamed);
    }
    // A published row at one of these paths takes its published path too. Else its GUID would lead to the other file
    // for good.
    for (size_t index = 0; index < moved.size(); ++index)
    {
        const std::optional<GUID> holder = store.LookupGuidByPath(moved[index].path);
        AssetDatabase::AssetRecord row{};
        if (!holder || movedGuids.contains(*holder) || !store.TryGetAsset(*holder, row))
            continue;
        if (const auto path = source.PublishedPaths.find(*holder); path != source.PublishedPaths.end())
        {
            const bool isRenamed = row.kv.contains(AssetRegistry::kRenamedFromKvKey);
            takePublishedPath(std::move(row), path->second, isRenamed);
        }
    }

    // Two files can change their names with each other, so each row leaves its path before one takes it.
    for (const AssetDatabase::AssetRecord& row : moved)
        (void)store.RemoveAsset(row.guid, nullptr);
    const auto place = [&](AssetDatabase::AssetRecord& row)
    {
        const std::optional<GUID> holderGuid = store.LookupGuidByPath(row.path);
        if (AssetDatabase::AssetRecord holder{}; holderGuid && store.TryGetAsset(*holderGuid, holder))
        {
            if (row.type == AssetType::Unknown)
            {
                row.type = holder.type;
                row.typeId = holder.typeId;
            }
            ++outConflicts;
        }
        row.missing = !HasFileOfRow(source, row.path);
        // An asset without its file stays with the one that a rename led it to. The GUID of `holder` will lead to this
        // asset, so a way through it would come back here.
        if (!row.missing || (holderGuid && RedirectChainReaches(store, row.guid, *holderGuid)))
            RemoveRedirectsOf(source, row);
        (void)store.UpsertAsset(row, nullptr);
        ++merged;
    };
    for (AssetDatabase::AssetRecord& row : moved)
        place(row);
    for (AssetDatabase::AssetRecord& row : added)
    {
        // A person renamed the file before the package had this manifest, and a start gave it the GUID of its new path.
        // A file that the manifest names, by its GUID or its path, is another one.
        const std::optional<AssetDatabase::AssetRecord> file = FindRowOfRenamedFile(source, row.guid);
        const bool isRenamed = file && !source.PublishedPaths.contains(file->guid) &&
                               !manifest.LookupGuidByPath(file->path) && !HasFileOfRow(source, row.path);
        if (isRenamed)
        {
            row.path = file->path;
            (void)NoteRename(source, row);
            ++renamedFiles;
        }
        const std::optional<GUID> holder = store.LookupGuidByPath(row.path);
        // A person gave the name of a file that is gone to another published file.
        if (holder && source.PublishedPaths.contains(*holder))
            continue;
        // The settings that this copy of the package has for the file stay.
        if (AssetDatabase::AssetRecord local{}; holder && store.TryGetAsset(*holder, local))
        {
            local.kv.erase(AssetRegistry::kRenamedFromKvKey);
            for (const auto& [key, value] : local.kv)
                row.kv.insert_or_assign(key, value);
        }
        place(row);
        // The file can have a name that another file had before. The redirects behind it belong to that one then.
        if (isRenamed && !FindRowOfRenamedFile(source, file->guid))
            LeadRedirectsBehind(store, file->guid, row.guid, SubassetDeriveKeysOf(store, row.guid));
    }

    if (tableVersion.empty() && renamedFiles > 0)
        Logger::Log::Info("AssetRegistry: the asset database of source '{}' does not say for which version of the "
                          "package it was written. The {} files that a person renamed keep their names.",
                          source.Alias, renamedFiles);
    return merged;
}

// ------------------------------------------------------------------
// Source store helpers
// ------------------------------------------------------------------

namespace
{
// The warm-start snapshot lives beside the derived cache and shares its
// lifetime: both are safe to delete, and neither is meaningful without the
// other (see SetupSourceStore's fresh-cache handling).
std::filesystem::path SourceSnapshotFilePath(const std::filesystem::path& cacheDbFile)
{
    return cacheDbFile.parent_path() / "watcher.snapshot.bin";
}
} // namespace

bool AssetRegistry::SetupSourceStore(SourceEntry& entry)
{
    if (entry.DbFile.empty())
        return true; // No DB configured; derived-only source.

    std::error_code ec;
    if (!entry.DbFile.parent_path().empty())
    {
        std::filesystem::create_directories(FileSystem::ExtendedLengthPath(entry.DbFile.parent_path()), ec);
        ec.clear();
    }
    if (!entry.CacheDbFile.parent_path().empty())
    {
        std::filesystem::create_directories(FileSystem::ExtendedLengthPath(entry.CacheDbFile.parent_path()), ec);
        ec.clear();
    }

    std::filesystem::path extendedDbFile;
    const bool dbExisted = std::filesystem::exists(FileSystem::SystemPathOf(entry.DbFile, extendedDbFile), ec);

    auto store = GameEngine::MakeUnique<AssetDatabase::AssetStore_TextJsonl>(m_JobSystem);
    // A store file other processes can reach gets an advisory lock beside it
    // before anything can write through it (see AssetSourceDesc).
    if (entry.StoreIsSharedAcrossProcesses)
        store->SetCrossProcessWriteLockFile(std::filesystem::path(entry.DbFile) += ".lock");
    {
        // F.1: time the JSONL load — at 50K records this is suspected to
        // dominate init residual.
        using fclock = std::chrono::high_resolution_clock;
        using fmsd = std::chrono::duration<double, std::milli>;
        const auto fT0 = fclock::now();
        std::string err;
        if (!store->LoadFromFile(entry.DbFile, &err))
        {
            Logger::Log::Error("AssetRegistry: failed to load asset database '{}': {}", PathToUtf8(entry.DbFile), err);
            return false;
        }
        const auto fT1 = fclock::now();
        const size_t recCount = store->CountAssets();
        if (recCount >= 1000)
        {
            Logger::Log::Info("[F.1 init-prof] alias={} jsonl-load={:.1f}ms records={}",
                              entry.Alias, fmsd(fT1 - fT0).count(), recCount);
        }

        const auto conflicts = store->GetLoadConflicts();
        if (!conflicts.empty())
        {
            Logger::Log::Error("AssetRegistry: detected {} conflicts while loading '{}'",
                               conflicts.size(), PathToUtf8(entry.DbFile));
            for (const auto& c : conflicts)
            {
                Logger::Log::Error("  {}", c);
            }
        }
    }

    // Captured from the concrete store before the IAssetStore move below;
    // feeds the E1 recovery pass once the cache is open.
    const std::vector<AssetDatabase::AssetRecord> quarantinedRecords =
        store->GetLoadQuarantinedRecords();

    // Read-only mounts (e.g. a shipped .assetmanifest package) never write back,
    // so they don't need the derived SQLite cache. Skipping the open means a
    // packaged Player initializes no SQL engine and drops no AssetDbCache.sqlite.
    UniquePtr<AssetDatabase::IAssetDbCache> cache;
    if (dbExisted && !entry.IsReadOnly && s_CacheFactory)
    {
        cache = s_CacheFactory();
        if (cache)
        {
            std::string err;
            if (!cache->Open(entry.CacheDbFile, &err))
            {
                Logger::Log::Warning("AssetDbCache: failed to open '{}': {} (continuing without cache)",
                                     PathToUtf8(entry.CacheDbFile), err);
                cache.reset();
            }
        }
    }

    entry.Store = std::move(store);
    entry.Cache = std::move(cache);
    entry.StoreDirty.store(false, std::memory_order_relaxed);
    FinishSourceStoreLoad(entry);

    // E1 recovery: the JSONL load quarantined absolute-path records
    // (canonical-relative contract violations — macOS and build-dir paths
    // leaked into the project .assetdb by legacy writers). They never
    // entered the live store, so nothing hydrates, re-fingerprints, or
    // journals them; this pass re-admits the ones that resolve under this
    // source's own root (path repaired, GUID + kv preserved) and scrubs
    // the rest from the derived cache. Dropping is journal-silent — the
    // polluted-but-tracked file stays byte-identical instead of gaining a
    // tombstone per row every session.
    if (!quarantinedRecords.empty())
    {
        if (entry.IsReadOnly)
        {
            // Read-only mounts are never rewritten; an absolute path in a
            // shipped manifest is a packaging bug to fix at build time. The
            // quarantined records simply don't resolve on this mount.
            Logger::Log::Warning("AssetRegistry: store for '{}' contains {} absolute-path records; "
                                 "quarantined (read-only mount, file left untouched)",
                                 entry.Alias, quarantinedRecords.size());
        }
        else
        {
            size_t repaired = 0;
            size_t dropped = 0;
            if (AssetDatabase::RecoverQuarantinedStoreRecords(entry.Root, quarantinedRecords,
                                                              *entry.Store, entry.Cache.get(),
                                                              repaired, dropped))
            {
                entry.StoreDirty.store(true, std::memory_order_relaxed);
            }
            Logger::Log::Info("AssetRegistry: quarantined {} leaked absolute-path records from '{}' "
                              "({} repaired to canonical-relative)",
                              dropped, entry.Alias, repaired);
        }
    }

    // Duplicate-identity migration for whatever the journal replay evicted.
    DrainDisplacedIdentities(entry);

    // (Conflict report is now computed on demand by GetAssetDatabaseConflicts —
    // no cached state on the registry.)

    // Phase 5 step 2b: load the warm-start snapshot if one exists. The
    // snapshot was written during the previous Shutdown (Phase 5 step 2a)
    // and lives next to the cache db. Records are stashed in
    // entry.SnapshotByPath so the reconcile / scan path can use them to
    // skip stat'ing files whose fingerprints already match disk.
    //
    // Snapshot misses, missing files, mount-root mismatches, and corrupt
    // headers are all logged at Trace and degrade gracefully — the worst
    // outcome is that this session does a full stat-every-file scan, the
    // same behavior as before Phase 5.
    entry.SnapshotByPath.clear();
    entry.SnapshotDirMtimeByPath.clear();
    entry.SnapshotNamesFilesTheStoreLacks = false;
    if (!entry.CacheDbFile.empty())
    {
        const std::filesystem::path snapshotFile = SourceSnapshotFilePath(entry.CacheDbFile);
        std::error_code snapshotEc;

        // The snapshot and the cache are one unit of derived state, but they
        // are two files, so deleting only AssetDbCache.sqlite -- the documented
        // always-safe unit -- used to leave the snapshot behind. That snapshot
        // then told this session's scan to skip every unchanged file, and a
        // skipped file is never fingerprinted, so the fresh cache could never
        // refill: absentees became permanently unmatchable and the derived
        // indices stayed empty. Nothing self-invalidates it (the load checks
        // only mount root and ignore-rules signature; the cache mutation
        // counter gates snapshot WRITING at shutdown, not its validity), so a
        // rebuilt schema takes the snapshot with it and this session does one
        // honest full scan.
        if (entry.Cache && entry.Cache->WasSchemaReset() &&
            std::filesystem::exists(snapshotFile, snapshotEc))
        {
            std::error_code removeEc;
            std::filesystem::remove(snapshotFile, removeEc);
            Logger::Log::Info(
                "AssetRegistry: source '{}' rebuilt its asset cache, so the warm-start snapshot "
                "was discarded too; this session does a full scan to repopulate derived data",
                entry.Alias);
        }

        if (std::filesystem::exists(snapshotFile, snapshotEc))
        {
            std::filesystem::path snapshotMountRoot;
            uint64_t snapshotIgnoreSig = 0;
            std::vector<AssetDatabase::AssetSourceSnapshotRecord> records;
            std::vector<AssetDatabase::AssetSourceSnapshotDirectory> directories;
            std::string err;
            if (AssetDatabase::AssetSourceSnapshot::Load(snapshotFile, m_JobSystem, snapshotMountRoot,
                                                         snapshotIgnoreSig, records, directories, &err))
            {
                // Belt-and-braces: the format already encodes a hash of the
                // mount root, but a paranoid string compare guards against
                // hash collisions and is essentially free. Compared as keys,
                // not as paths: "is this snapshot for this mount" is an
                // identity question, and a snapshot written by another
                // machine (or an earlier spelling of the root) still names
                // the same mount.
                const bool mountMatches =
                    !snapshotMountRoot.empty() &&
                    AssetPaths::NormalizeForRegistryKey(snapshotMountRoot) ==
                        AssetPaths::NormalizeForRegistryKey(entry.Root);
                // Compare the snapshot's recorded ignore-rules signature
                // against the active rules. A mismatch means .assetignore
                // changed since the snapshot was written — paths that were
                // ignored may now be visible (and vice versa), so cached
                // fingerprints could be stale w.r.t. what scan will index.
                // Treat as invalid; a fresh scan replaces the snapshot.
                const uint64_t currentIgnoreSig = entry.IgnoreRules.Signature();
                const bool ignoreSigMatches = (snapshotIgnoreSig == 0) || (snapshotIgnoreSig == currentIgnoreSig);

                if (!mountMatches)
                {
                    Logger::Log::Trace("AssetRegistry: snapshot for '{}' had mismatched mount root ('{}' vs '{}')",
                                       entry.Alias, PathToUtf8(snapshotMountRoot), PathToUtf8(entry.Root));
                }
                else if (!ignoreSigMatches)
                {
                    Logger::Log::Trace("AssetRegistry: snapshot for '{}' has stale ignore-rules signature "
                                       "(snapshot={}, current={}); discarding",
                                       entry.Alias, snapshotIgnoreSig, currentIgnoreSig);
                }
                else
                {
                    // The snapshot is written from the store at shutdown. A store replaced outside the editor
                    // (a version-control checkout) can lack files that the snapshot names, or name them without
                    // their letters.
                    FastHashMap<std::string, std::string> rowPaths; // by their keys
                    rowPaths.reserve(records.size());
                    if (entry.Store)
                        entry.Store->IterateAssets(
                            [&rowPaths](const AssetDatabase::AssetRecord& row)
                            { rowPaths.insert_or_assign(AssetPaths::FoldStorePathKey(row.path), row.path); });
                    size_t filesNotInStore = 0;
                    entry.SnapshotByPath.reserve(records.size());
                    for (auto& r : records)
                    {
                        if (r.CanonicalPath.empty())
                            continue;
                        SnapshotFingerprint fp;
                        fp.Mtime = r.Mtime;
                        fp.Size = r.Size;
                        fp.FileId = std::move(r.FileId);
                        // Without a cache a new hash has no place, so the scan does not try.
                        fp.WasNotRead = entry.Cache && r.Hash.empty();
                        fp.Hash = std::move(r.Hash);
                        fp.WholeFileHash = r.WholeFileHash;
                        std::string key = AssetPaths::FoldStorePathKey(r.CanonicalPath);
                        if (const auto row = rowPaths.find(key); row != rowPaths.end())
                            fp.RowPathAtLoad = row->second;
                        if (!AssetPaths::RowKeepsItsPath(fp.RowPathAtLoad, r.CanonicalPath))
                            ++filesNotInStore;
                        entry.SnapshotByPath.emplace(std::move(key), std::move(fp));
                    }
                    // The scan skips a folder that did not change. Keep the folder list only when the store holds
                    // every file of the snapshot; otherwise the scan walks every folder and registers the files the
                    // store lacks. The fingerprints stay, so these files keep their hashes.
                    entry.SnapshotNamesFilesTheStoreLacks = filesNotInStore > 0;
                    if (filesNotInStore > 0)
                    {
                        Logger::Log::Info("AssetRegistry: the asset database of '{}' has no record with the name of {} "
                                          "file(s) of the last session; this session scans every folder.",
                                          entry.Alias, filesNotInStore);
                    }
                    else
                    {
                        entry.SnapshotDirMtimeByPath.reserve(directories.size());
                        for (auto& d : directories)
                        {
                            if (d.CanonicalPath.empty())
                                continue;
                            entry.SnapshotDirMtimeByPath.emplace(std::move(d.CanonicalPath), d.Mtime);
                        }
                    }
                    // Shutdown compares this count to detect a session that changed nothing.
                    if (entry.Cache)
                        entry.SnapshotLoadTimeMutationCount = entry.Cache->GetMutationCount();
                    Logger::Log::Trace("AssetRegistry: loaded snapshot for '{}' ({} records, {} dirs)",
                                       entry.Alias, entry.SnapshotByPath.size(),
                                       entry.SnapshotDirMtimeByPath.size());
                }
            }
            else
            {
                Logger::Log::Trace("AssetRegistry: skipping snapshot for '{}' at '{}': {}",
                                   entry.Alias, PathToUtf8(snapshotFile), err);
            }
        }
    }

    return true;
}

size_t AssetRegistry::DrainDisplacedIdentities(SourceEntry& entry)
{
    // The store evicts a row when another GUID takes its path key, in any
    // spelling (AssetStore_TextJsonl::UpsertAsset, and journal replay). A
    // journal can hold two rows for one file: a pre-fold pair ("Models/X.gltf"
    // and "models/x.gltf"), or a row from before identity was derived from the
    // path. The evicted GUID other than the scheme's own is a retired identity
    // persisted content may still bind, so it is redirected onto the survivor
    // rather than dropped, cascading through its subasset derive keys.
    //
    // Drained at each place that evicts: the mount, because replay sees a journal
    // that already carries the pair; the scan tail, because the scan's registration
    // writes the row that displaces the other; and a claim by a source, which writes
    // the row of the derived GUID.
    if (!entry.HasStore())
        return 0;

    const std::vector<AssetDatabase::AssetRecord> displaced = entry.Store->TakeDisplacedRecords();
    if (displaced.empty())
        return 0;

    if (entry.IsReadOnly)
    {
        // A read-only mount is never rewritten; duplicate rows in a shipped
        // manifest are a packaging bug to fix where the manifest is generated.
        Logger::Log::Warning("AssetRegistry: store for '{}' holds {} duplicate-identity records; "
                             "left unmerged (read-only mount, file untouched)",
                             entry.Alias, displaced.size());
        return 0;
    }

    // A redirect is owed to every displaced identity except the one the
    // mount's scheme gives the path: one path key is one file, so any other
    // GUID that held it is a retired identity for that file. Spelling is not
    // the signal. On a derived-identity source the scheme's GUID is the path's
    // derived GUID, and a displaced row holding it is left to the reconcile,
    // which owns that identity; a stored-identity source has no scheme GUID to
    // compare, so every displaced identity is owed.
    std::vector<AssetDatabase::AssetRecord> owed;
    owed.reserve(displaced.size());
    std::vector<GUID> foreign;
    for (const AssetDatabase::AssetRecord& old : displaced)
    {
        if (entry.DerivedIdentity)
        {
            const GUID derived = DeriveSourceScopedGuid(entry.NamespaceGuid, entry.Alias, old.path);
            if (old.guid == derived)
                continue;
            // TryRenameAssetPath keeps the earlier GUID in the row and adds this redirect, so such a row is the
            // engine's own. Read before the merge, which adds the redirect of every other row.
            if (entry.Store->ResolveRedirect(old.guid) != derived)
                foreign.push_back(old.guid);
        }
        owed.push_back(old);
        owed.back().kv.erase(kRenamedFromKvKey);
    }

    size_t redirected = 0;
    size_t subassetRedirects = 0;
    if (AssetDatabase::MergeDisplacedStoreRecords(owed, *entry.Store, entry.Cache.get(),
                                                  redirected, subassetRedirects))
    {
        entry.StoreDirty.store(true, std::memory_order_relaxed);
    }
    if (redirected > 0)
    {
        Logger::Log::Info("AssetRegistry: retired {} duplicate identities in '{}' onto the rows "
                          "that own their paths ({} subasset cascade redirects)",
                          redirected, entry.Alias, subassetRedirects);
    }
    // The merge skips a row whose path no row owns now; such a row gets no redirect.
    const auto retiredForeign = std::count_if(foreign.begin(), foreign.end(), [&entry](const GUID& guid) {
        return entry.Store->ResolveRedirect(guid).has_value();
    });
    if (retiredForeign > 0)
    {
        Logger::Log::Warning("AssetRegistry: retired identities that are not derived from the paths of their files, "
                             "in '{}': {}. References to them still find the files. If a tool wrote these rows, "
                             "change it to write the derived identity: see 'Derive an identity in a tool' in "
                             "docs/assets/asset-identity.mdx",
                             entry.Alias, retiredForeign);
    }
    return redirected;
}

void AssetRegistry::ReconcileDerivedSourceAfterScan(const std::filesystem::path& scanDirectory,
                                                    const AssetScanGaps& gaps)
{
    if (scanDirectory.empty())
        return;

    // Pin the source whose root IS the scanned directory. Partial
    // (sub-directory) scans match no source root, so these passes only ever
    // run against a full-mount scan — never a partial view of the tree.
    SharedPtr<SourceEntry> scanned;
    {
        const std::filesystem::path normDir = AssetPaths::NormalizePathForMap(scanDirectory);
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        for (const auto& src : m_Sources)
        {
            if (src->HasStore() && AssetPaths::NormalizePathForMap(src->Root) == normDir)
            {
                scanned = src;
                break;
            }
        }
    }
    if (!scanned)
        return;
    if (!gaps.IsEmpty())
    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        RememberGaps(*scanned, gaps);
    }

    // The mount-time duplicate-identity migration's other half. The scan's
    // registration of a file whose journal row holds another GUID writes the
    // scheme's row over it and evicts the old one; retiring that identity here,
    // before anything resolves against it, is what keeps references to it
    // alive. Runs ahead of the Derived-only reconcile below.
    if (DrainDisplacedIdentities(*scanned) > 0)
    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        SetRedirectFlag(RedirectFlagOf(*scanned), true);
    }

    SharedPtr<SourceEntry> pinned;
    if (scanned->DerivedIdentity && !scanned->IsReadOnly && scanned->Cache)
        pinned = scanned;
    if (!pinned)
        return;

    // Missing observations land in the per-machine cache. Rename heals are
    // identity movement and DO write the journaled store: a redirect
    // old→new, migrated kv, and the ghost record's removal.
    AssetDatabase::ReconcileGhostRetention retention{};
    // The new path of a ghost can be in a gap.
    if (gaps.IsEmpty())
    {
        retention.MaxMissingSessions = pinned->GhostRetentionSessions;
        retention.CollectNeverHealable = pinned->CollectNeverHealableGhosts;
    }

    AssetDatabase::ReconcileStats stats;
    std::vector<AssetDatabase::ReconcileHeal> heals;
    std::vector<GUID> collectedGhosts;
    const auto reconT0 = std::chrono::high_resolution_clock::now();
    // From the cache and not from this scan: a file that a stopped scan registered has a store row by now, and
    // no later scan reports it as new.
    std::vector<AssetDatabase::IAssetDbCache::UnpairedFile> unpairedFiles = pinned->Cache->EnumerateUnpairedFiles();
    const bool storeDirty = AssetDatabase::StartupReconcileAssetDatabase(
        pinned->Root, pinned->IgnoreRules, *pinned->Store, pinned->Cache.get(),
        AssetDatabase::ReconcileIdentityScheme::Derived,
        // The derived scheme reads no file snapshot, and loads write SnapshotByPath while this runs.
        /*snapshotByPath*/ nullptr,
        pinned->SnapshotDirMtimeByPath.empty() ? nullptr : &pinned->SnapshotDirMtimeByPath,
        &unpairedFiles, /*hasGaps*/ !gaps.IsEmpty(), retention, stats, &heals, &collectedGhosts);
    std::erase_if(unpairedFiles, [&stats](const AssetDatabase::IAssetDbCache::UnpairedFile& file)
                  { return stats.HeldFiles.contains(file.Guid); });
    KeepMarksOfPossiblePartners(*pinned->Cache, stats.WithoutAnswer, heals, unpairedFiles);
    (void)pinned->Cache->MarkFilesPaired(unpairedFiles);
    if (!stats.WithoutAnswer.empty())
    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        RememberFoldersOf(*pinned, stats.WithoutAnswer);
    }
    const double reconMs =
        std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - reconT0).count();
    pinned->LastReconcileExistenceChecks = stats.ExistenceChecks;

    // F.3a-symmetric split for the derived pass: it runs at the scan tail,
    // outside the mount the init-prof line times, so it prints its own.
    // Threshold mirrors the F.1/F.3a 1000-record gate.
    if (const size_t reconRecords = pinned->Store->CountAssets(); reconRecords >= 1000)
    {
        Logger::Log::Info(
            "[recon-prof] alias={} scheme=derived records={} reconcile={:.1f}ms exist-checks={} "
            "redirected={} heals-completed={} subasset-redirects={} stale-removed={} "
            "ambiguous={} suggested={}",
            pinned->Alias, reconRecords, reconMs, stats.ExistenceChecks,
            stats.Redirected, stats.HealsCompleted, stats.SubassetRedirects,
            stats.StaleRedirectsRemoved, stats.Ambiguous, stats.Suggested);
    }

    if (storeDirty)
        pinned->StoreDirty.store(true, std::memory_order_relaxed);

    if (!heals.empty())
    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);

        // Redirects landed in this source's store; arm the resolve seam.
        SetRedirectFlag(RedirectFlagOf(*pinned), true);

        // Healed ghosts were resident in-memory: PopulateHotCachesFromSource
        // loads every journal record whose (cache-resting) missing flag it
        // cannot see. Drop them so lookups chase the redirect instead of a
        // stale record at a path that no longer exists.
        for (const auto& heal : heals)
        {
            if (const AssetMetadata* meta = FindAssetLocked(heal.From))
            {
                const std::string pathKey = meta->Path.Key();
                m_AssetSourceOwner.erase(pathKey);
                ErasePathMappingLocked(pathKey);
                RecordPathChangeLocked(pathKey);
            }
            UnindexResidentGuidLocked(heal.From);
            if (EraseAssetEntryLocked(heal.From))
                ApplyAssetCountDelta(-1);
        }
    }

    if (!collectedGhosts.empty())
    {
        {
            std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
            // A collected ghost's record is gone from the journal, but it was
            // resident: PopulateHotCachesFromSource loads every record whose
            // (cache-resting) missing flag it cannot see. Leaving the entry
            // would keep a lookup resolving a path that has neither a file nor
            // a record behind it.
            for (const GUID& ghost : collectedGhosts)
            {
                if (const AssetMetadata* meta = FindAssetLocked(ghost))
                {
                    const std::string pathKey = meta->Path.Key();
                    m_AssetSourceOwner.erase(pathKey);
                    ErasePathMappingLocked(pathKey);
                    RecordPathChangeLocked(pathKey);
                }
                UnindexResidentGuidLocked(ghost);
                if (EraseAssetEntryLocked(ghost))
                    ApplyAssetCountDelta(-1);
            }
        }

        // Outside the lock: UnregisterProvenance takes the writer itself. The
        // reconcile pass already dropped the cache row, so this is the
        // in-memory provenance maps catching up (the cache delete it repeats
        // is a no-op).
        for (const GUID& ghost : collectedGhosts)
            UnregisterProvenance(ghost);
    }

    // Stale-redirect removals may have emptied the table; re-derive the
    // fast-path flag (a removal-only run would otherwise leave it stale-true).
    if (stats.StaleRedirectsRemoved > 0 || stats.SubassetRedirectsRemoved > 0)
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        RefreshRedirectFlagLocked(*pinned);
    }

    if (stats.Redirected > 0 || stats.HealsCompleted > 0)
    {
        Logger::Log::Info(
            "AssetRegistry: derived reconcile on '{}' healed {} offline renames via redirects "
            "({} interrupted heals completed, {} subasset cascades)",
            pinned->Alias, stats.Redirected, stats.HealsCompleted, stats.SubassetRedirects);
    }
    if (stats.Ambiguous > 0)
    {
        Logger::Log::Warning(
            "AssetRegistry: {} ambiguous rename matches during derived reconcile on '{}' — "
            "left as missing",
            stats.Ambiguous, pinned->Alias);
    }
    if (stats.Suggested > 0)
    {
        Logger::Log::Warning(
            "AssetRegistry: {} rename suggestion(s) recorded during derived reconcile on '{}' — "
            "dir+ext evidence only, left unhealed pending confirmation",
            stats.Suggested, pinned->Alias);
    }

    // Ghost surfacing: the count a session would otherwise only discover by
    // opening a missing-assets view. What survives this run is also next
    // start's syscall bill — a standing ghost is exempt from the dir-mtime
    // gate by construction and gets re-checked every session.
    if (stats.MissingObserved > 0)
    {
        const size_t resolved = stats.Redirected + stats.HealsCompleted + stats.GhostsCollected;
        Logger::Log::Info(
            "AssetRegistry: '{}' saw {} missing asset(s) — {} healed, {} collected, {} retained "
            "(still referenced or awaiting a rename decision); {} remain and will be re-checked "
            "next start",
            pinned->Alias, stats.MissingObserved, stats.Redirected + stats.HealsCompleted,
            stats.GhostsCollected, stats.GhostsRetained,
            stats.MissingObserved > resolved ? stats.MissingObserved - resolved : 0);
    }
    if (stats.StaleSuggestionsPurged > 0)
    {
        Logger::Log::Info(
            "AssetRegistry: purged {} rename suggestion(s) on '{}' whose subject is no longer missing",
            stats.StaleSuggestionsPurged, pinned->Alias);
    }
}

bool AssetRegistry::MergeIdentityManifest(SourceEntry& entry, const std::vector<GUID>& renamed)
{
    if (entry.IdentityManifestFile.empty())
        return true;
    std::error_code ec;
    if (!std::filesystem::exists(entry.IdentityManifestFile, ec))
    {
        Logger::Log::Warning("AssetRegistry: identity manifest '{}' for source '{}' does not exist; "
                             "mounting with the local store only",
                             PathToUtf8(entry.IdentityManifestFile), entry.Alias);
        return true;
    }
    AssetDatabase::AssetStore_TextJsonl manifest(m_JobSystem);
    std::string err;
    if (!manifest.LoadFromFile(entry.IdentityManifestFile, &err))
    {
        // GUIDs of another kind would break each stored reference to the package.
        Logger::Log::Error("AssetRegistry: failed to load identity manifest '{}' for source '{}': {}",
                           PathToUtf8(entry.IdentityManifestFile), entry.Alias, err);
        return false;
    }

    size_t conflicts = 0;
    const size_t merged = MergePublishedRows(entry, manifest, renamed, conflicts);
    if (merged > 0)
    {
        entry.StoreDirty.store(true, std::memory_order_relaxed);
        Logger::Log::Info("AssetRegistry: merged {} identity records from manifest '{}' into source '{}'", merged,
                          PathToUtf8(entry.IdentityManifestFile), entry.Alias);
    }
    if (conflicts > 0)
    {
        Logger::Log::Warning("AssetRegistry: source '{}' had {} local rows whose GUID diverged from "
                             "the published manifest '{}'; published identity wins",
                             entry.Alias, conflicts, PathToUtf8(entry.IdentityManifestFile));
        (void)DrainDisplacedIdentities(entry);
    }
    EndRedirectsOfPublishedRows(entry);
    TakePublishedRedirects(entry, manifest);
    return true;
}

bool AssetRegistry::ReconcileSourceStore(SourceEntry& entry)
{
    if (!entry.HasStore() || entry.DerivedIdentity)
        return true; // Only reconcile stored-identity sources.

    // A mount whose manifest IS its store treats that manifest as authoritative,
    // whether or not it accepts metadata writes. Reconcile-against-disk is both
    // contract-violating and meaningless there: the manifest is truth, not the
    // on-disk filesystem, and the prune / legacy-path / rename-detection passes
    // below would rewrite a published package's identity contract from a
    // directory walk. Skipping also avoids setting storeDirty=true permanently
    // (which would make every TickPersistence pass attempt + skip a flush
    // forever).
    if (entry.IsImmutable || entry.IsReadOnly)
        return true;

    bool anyDirty = false;

    // The reconciler operates through IAssetStore — no concrete-store assumptions.
    // Sources that don't need reconciliation are filtered upstream by the
    // HasStore / DerivedIdentity / IsReadOnly checks at the head of this function.
    AssetDatabase::IAssetStore& store = *entry.Store;

    // F.3b: warm-start skip for one-time migration / cleanup helpers.
    // PruneIgnoredStoreRecords + NormalizeLegacyStorePathsIfNeeded each
    // call EnumerateAssets and iterate every record (~75ms each at 50K).
    // When the snapshot was loaded successfully (entry.SnapshotByPath
    // non-empty), the previous session already ran these and persisted
    // a clean store; the ignore-rules signature also matched at snapshot
    // load (else SnapshotByPath would be empty), so no records have
    // become newly ignored. Skip the redundant work.
    //
    // The inner StartupReconcileAssetDatabase below still runs — that's
    // what catches between-session structural changes (moves, deletes,
    // adds in dirty subtrees).
    const bool isWarmStart = !entry.SnapshotByPath.empty();

    if (!isWarmStart)
    {
        // Prune ignored records.
        {
            size_t removed = 0;
            if (AssetDatabase::PruneIgnoredStoreRecords(entry.IgnoreRules, store, entry.Cache.get(), removed))
                anyDirty = true;
            if (removed > 0)
                Logger::Log::Info("AssetRegistry: pruned {} ignored records from '{}'", removed, PathToUtf8(entry.DbFile));
        }

        // Normalize legacy "Assets/..." prefixed paths.
        {
            size_t fixed = 0, conflicts = 0;
            if (AssetDatabase::NormalizeLegacyStorePathsIfNeeded(entry.Root, store, entry.Cache.get(), fixed, conflicts))
                anyDirty = true;
            if (fixed > 0)
                Logger::Log::Info("AssetRegistry: normalized {} legacy paths in '{}'", fixed, PathToUtf8(entry.DbFile));
        }

        // Re-prune after normalization.
        {
            size_t removed = 0;
            if (AssetDatabase::PruneIgnoredStoreRecords(entry.IgnoreRules, store, entry.Cache.get(), removed))
                anyDirty = true;
        }
    }

    // (Absolute-path handling lives in SetupSourceStore — the JSONL load
    // quarantines contract-violating records for every store, including
    // derived-identity sources this function never sees, and the recovery
    // pass is gated on the quarantine being non-empty rather than the
    // warm-start heuristic.)

    // Startup reconciliation (rename detection via fingerprints), then the merge of the manifest. The merge must know
    // which files a person renamed while the editor was closed: a new version of the package can have come since then.
    {
        AssetDatabase::ReconcileStats stats;
        const auto reconT0 = std::chrono::high_resolution_clock::now();
        if (AssetDatabase::StartupReconcileAssetDatabase(entry.Root, entry.IgnoreRules, store,
                                          entry.Cache.get(),
                                          AssetDatabase::ReconcileIdentityScheme::Stored,
                                          entry.SnapshotByPath.empty() ? nullptr : &entry.SnapshotByPath,
                                          entry.SnapshotDirMtimeByPath.empty() ? nullptr : &entry.SnapshotDirMtimeByPath,
                                          /*unpairedFiles*/ nullptr, /*hasGaps*/ false,
                                          // Retention is Derived-only: a stored GUID is
                                          // authoritative and unrecreatable, so collecting
                                          // its record would destroy identity no path can
                                          // mint again.
                                          AssetDatabase::ReconcileGhostRetention{}, stats,
                                          /*outHeals*/ nullptr, /*outCollectedGhosts*/ nullptr))
            anyDirty = true;
        const double reconMs = std::chrono::duration<double, std::milli>(
                                   std::chrono::high_resolution_clock::now() - reconT0)
                                   .count();
        entry.LastReconcileHashesReused = stats.HashesReused;
        entry.LastReconcileExistenceChecks = stats.ExistenceChecks;
        RememberFoldersOf(entry, stats.WithoutAnswer);

        // recon-prof: isolates the StartupReconcile call from the F.3a
        // "reconcile=" split, which spans all of ReconcileSourceStore
        // (prune/normalize/type-fixup included on cold starts). Threshold
        // mirrors the F.1/F.3a 1000-record gate.
        if (const size_t reconRecords = store.CountAssets(); reconRecords >= 1000)
        {
            Logger::Log::Info(
                "[recon-prof] alias={} scheme=stored records={} reconcile={:.1f}ms exist-checks={} "
                "moved={} hashes-reused={} ambiguous={} suggested={}",
                entry.Alias, reconRecords, reconMs, stats.ExistenceChecks,
                stats.Moved, stats.HashesReused, stats.Ambiguous, stats.Suggested);
        }
        if (stats.Moved > 0)
            Logger::Log::Info("AssetRegistry: reconciled {} moved assets on startup", stats.Moved);
        if (stats.Suggested > 0)
            Logger::Log::Warning(
                "AssetRegistry: {} rename suggestion(s) recorded on '{}' — dir+ext evidence only, "
                "left unhealed pending confirmation",
                stats.Suggested, entry.Alias);
        if (stats.Ambiguous > 0)
            Logger::Log::Warning("AssetRegistry: {} ambiguous move matches during startup reconciliation", stats.Ambiguous);
        if (stats.HashesReused > 0)
            Logger::Log::Info("AssetRegistry: warm-start reuse — skipped hash compute for {} files via snapshot",
                              stats.HashesReused);
        if (!MergeIdentityManifest(entry, stats.RenamedFiles))
            return false;
        // Not before the merge: it asks the cache for the last file of an asset, and would find the one from now.
        if (entry.Cache)
            AssetDatabase::SaveFilesOfRecords(entry.Root, store, *entry.Cache, stats.ReplacedFiles);
    }

    // F.3b: Type fix-up — upgrades Unknown/invalid AssetTypes by parser
    // sniffing or extension inference. Once upgraded and persisted, the
    // store carries the correct type forever; warm-start can skip the
    // 50K-record sweep.
    if (!isWarmStart)
    {
        size_t upgraded = 0;
        const std::vector<AssetDatabase::AssetRecord> records = entry.Store->EnumerateAssets();
        for (const auto& rec : records)
        {
            if (rec.guid.IsNull() || rec.path.empty())
                continue;
            const bool storedValid = IsRecognizedAssetType(rec.type);
            const bool storedUnknown = (!storedValid) || (rec.type == AssetType::Unknown);
            if (!storedUnknown)
                continue;
            const std::string ext = GetCompoundExtensionFromPath(rec.path);
            const AssetType inferred =
                ClassifyNormalizedPath(m_ParserRegistry, entry.Root / PathFromUtf8(rec.path));
            if (inferred == AssetType::Unknown)
                continue;
            const bool allowUpgrade =
                (rec.type == AssetType::Unknown) ||
                (!IsRecognizedAssetType(rec.type)) ||
                ((ToLowerAscii(ext) == ".xml" || ToLowerAscii(ext) == ".uxml" || ToLowerAscii(ext) == ".xaml") &&
                 rec.type == AssetType::XML && inferred == AssetType::UILayout);
            if (allowUpgrade && rec.type != inferred)
            {
                AssetDatabase::AssetRecord updated = rec;
                updated.type = inferred;
                updated.typeId = AssetTypeToString(inferred);
                (void)entry.Store->UpsertAsset(updated, nullptr);
                if (entry.Cache)
                    (void)entry.Cache->UpsertAsset(updated, nullptr);
                ++upgraded;
            }
        }
        if (upgraded > 0)
        {
            Logger::Log::Info("AssetRegistry: upgraded {} asset types from extension inference", upgraded);
            anyDirty = true;
        }
    }

    if (anyDirty)
        entry.StoreDirty.store(true, std::memory_order_relaxed);

    return true;
}

// Gives `row` the path of its file, and the name and the extension that come from it.
static void SetPathOfRow(AssetMetadata& row, const std::filesystem::path& file)
{
    row.Path = AssetPath::Absolute(file);
    row.Name = RegistryAssetName(row.Path);
    row.Extension = GetCompoundExtensionFromPath(row.Path.Shown());
}

AssetMetadata AssetRegistry::MakeRowMetadata(const AssetDatabase::AssetRecord& row, const GUID& guid,
                                             const std::filesystem::path& spelledPath) const
{
    AssetMetadata md{};
    md.Guid = guid;
    SetPathOfRow(md, spelledPath);
    md.Type = (IsRecognizedAssetType(row.type) && row.type != AssetType::Unknown)
                  ? row.type
                  : m_TypeRegistry.GetAssetTypeFromExtension(md.Extension);
    md.TypeId = !row.typeId.empty() ? row.typeId : AssetTypeToString(md.Type);
    return md;
}

void AssetRegistry::PopulateHotCachesFromSource(SourceEntry& entry, Vector<AssetMetadata>& outRecords)
{
    if (!entry.HasStore())
        return;

    const std::vector<AssetDatabase::AssetRecord> storeRecords = entry.Store->EnumerateAssets();
    outRecords.reserve(outRecords.size() + storeRecords.size());

    // B.2 warm-replay fast path: when the snapshot is loaded and covers
    // this record, use snapshot fields for LastModified+FileSize and skip
    // both the per-record stat and the per-record cache UpsertAsset/
    // SetKeyValue. The cache file persists between sessions so its data
    // is already correct; re-writing it on every Initialize was pure
    // overhead. The slow path still runs for records not in the snapshot
    // (cache-blind first session, partially-stale snapshot).
    const bool haveSnapshot = !entry.SnapshotByPath.empty();

    // Built on the first stored-identity record whose manifest path names no
    // file — see AssetPaths::BuildFoldedPathIndex. A case-insensitive
    // filesystem resolves the folded path itself, so neither the index nor the
    // per-record stat that would trigger it runs there.
    const bool matchFoldedPaths = FileSystem::IsCaseSensitive();
    std::optional<std::unordered_map<std::string, std::filesystem::path>> foldedPaths;

    for (const auto& rec : storeRecords)
    {
        if (rec.guid.IsNull() || rec.path.empty() || rec.missing)
            continue;

        // Snapshot lookup gates the per-record stat / cache write later.
        const SnapshotFingerprint* snapFp = nullptr;
        if (haveSnapshot)
        {
            auto it = entry.SnapshotByPath.find(AssetPaths::FoldStorePathKey(rec.path));
            if (it != entry.SnapshotByPath.end())
                snapFp = &it->second;
        }

        GUID guid = rec.guid;
        // Derived-identity source: identity is a function of the canonical path,
        // not whatever GUID happens to be stored, so re-derive on load — the
        // .assetdb is a pure derived cache. Runs for the project source (now
        // DerivedIdentity=true); skipped for DerivedIdentity=false sources such
        // as the package mount, where the stored guid is loaded verbatim.
        if (entry.DerivedIdentity)
        {
            const GUID derived = DeriveSourceScopedGuid(entry.NamespaceGuid, entry.Alias, rec.path);
            if (!derived.IsNull())
                guid = derived;
        }
        std::filesystem::path spelledPath = entry.Root / PathFromUtf8(rec.path);
        // Stored identity only: a package manifest can have its paths in lower
        // case, so on a case-sensitive filesystem they must be matched back to
        // the real on-disk spelling. A derived-identity source
        // owns its own paths at their real case — a miss there is a genuinely
        // absent file, and must stay one.
        if (matchFoldedPaths && !entry.DerivedIdentity)
        {
            std::error_code caseEc;
            if (!std::filesystem::exists(spelledPath, caseEc))
            {
                if (!foldedPaths)
                    foldedPaths = AssetPaths::BuildFoldedPathIndex(entry.Root);
                auto realIt = foldedPaths->find(ToLowerAscii(
                    PathToUtf8(PathFromUtf8(rec.path))));
                if (realIt != foldedPaths->end())
                    spelledPath = realIt->second;
            }
        }
        AssetMetadata md = MakeRowMetadata(rec, guid, spelledPath);
        if (snapFp)
        {
            md.LastModified = Int64ToFileTime(snapFp->Mtime);
            md.FileSize = static_cast<size_t>(snapFp->Size);
        }

        const bool snapshotCovered = (snapFp != nullptr);

        if (!snapshotCovered)
        {
            std::error_code ec;
            if (std::filesystem::exists(md.Path, ec) && std::filesystem::is_regular_file(md.Path, ec))
            {
                std::error_code ec2;
                md.LastModified = std::filesystem::last_write_time(md.Path, ec2);
                std::error_code ec3;
                md.FileSize = std::filesystem::file_size(md.Path, ec3);
            }
        }
        // A rename can leave a row at a path that the file left, under the GUID of an earlier path. The snapshot is
        // written from the rows, so only the disk tells whether such a row still has a file.
        else if (std::error_code ec; md.Guid != rec.guid && !std::filesystem::exists(md.Path, ec))
        {
            md.LastModified = {};
        }

        // Warm derived cache. Skipped on the snapshot-covered fast path:
        // the cache file was written at the previous Shutdown and persists
        // between sessions, so its rows already reflect the same record.
        if (entry.Cache && !snapshotCovered)
        {
            AssetDatabase::AssetRecord cacheRec = rec;
            // Key the warm cache by the resolved identity (== rec.guid for
            // stored-identity sources, == the re-derived GUID for derived ones)
            // so the derived cache and the hot caches agree.
            cacheRec.guid = md.Guid;
            cacheRec.type = md.Type;
            cacheRec.typeId = md.TypeId;
            // Mirror, not upsert: this loop reads the journal, and the journal
            // has no answer about this machine's disk. Under derived identity
            // a ghost's journal flag is false by design (§5-A), so writing it
            // would clear the cache tombstone that IS the ghost — and the
            // dir-mtime gate, which only re-checks records believed present,
            // would then keep the existence loop from ever re-marking it.
            (void)entry.Cache->MirrorJournalRecord(cacheRec, nullptr);
            for (const auto& kv : rec.kv)
            {
                (void)entry.Cache->SetKeyValue(md.Guid, kv.first, kv.second, nullptr);
            }
        }
        // E3: stage instead of writing the registry maps — the caller
        // splices under a short writer section (RegisterSource) or commits
        // in place under its already-held lock (RebindSource).
        outRecords.push_back(std::move(md));
    }
}

// ------------------------------------------------------------------
// Infrastructure-only Initialize
// ------------------------------------------------------------------

bool AssetRegistry::Initialize(JobSystem::WorkStealingThreadPool* jobSystem)
{
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        if (m_Initialized)
        {
            Logger::Log::Warning("AssetRegistry already initialized");
            return true;
        }
    }

    Logger::Log::Info("Initializing Asset Registry (infrastructure) with {} job system",
                      jobSystem ? "async" : "sync");

    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        m_JobSystem = jobSystem;

        if (!m_TypeRegistry.Initialize())
        {
            Logger::Log::Error("Failed to initialize asset type registry");
            return false;
        }

        if (m_JobSystem)
        {
            m_AsyncCoordinator = GameEngine::MakeUnique<AsyncRegistryCoordinator>(*this, *m_JobSystem);
        }

        m_Initialized = true;
    }

    Logger::Log::Info("Asset Registry infrastructure initialized");
    return true;
}

// ------------------------------------------------------------------
// RegisterSource
// ------------------------------------------------------------------

bool AssetRegistry::RegisterSource(const AssetSourceDesc& source)
{
    ForgetSubassetContainers();
    const std::string normalizedAlias = NormalizeRegistryAssetSourceAlias(source.Alias);
    if (normalizedAlias.empty() || !IsValidRegistryAssetSourceAlias(normalizedAlias))
    {
        Logger::Log::Warning("AssetRegistry::RegisterSource: invalid alias '{}'", source.Alias);
        return false;
    }

    std::error_code ec;
    // The root is a path the registry OPENS files from, so it keeps the on-disk
    // spelling; only its key (RootPrefixKey, below) is folded.
    const std::filesystem::path root = AssetPaths::NormalizeMountRoot(source.Root);
    if (root.empty())
    {
        Logger::Log::Warning("AssetRegistry::RegisterSource: empty root for alias '{}'", normalizedAlias);
        return false;
    }
    const std::string rootPrefixKey = MakeRootPrefixKey(root);

    // Ensure root directory exists.
    const std::filesystem::path extendedRoot = FileSystem::ExtendedLengthPath(root);
    if (!std::filesystem::exists(extendedRoot, ec))
    {
        ec.clear();
        const bool created = std::filesystem::create_directories(extendedRoot, ec);
        if (ec)
        {
            Logger::Log::Warning("AssetRegistry::RegisterSource: could not create source directory '{}' for alias '{}': {}",
                                 PathToUtf8(root), normalizedAlias, ec.message());
        }
        else if (created)
        {
            Logger::Log::Info("AssetRegistry: created source directory: {}", PathToUtf8(root));
        }
    }

    // Validate DerivedIdentity=false requires DB.
    if (!source.DerivedIdentity && source.AuthoritativeDbFile.empty())
    {
        Logger::Log::Error("AssetRegistry::RegisterSource: DerivedIdentity=false requires AuthoritativeDbFile for alias '{}'",
                           normalizedAlias);
        return false;
    }

    // Resolved after the directory exists so the whole path canonicalizes.
    const std::string canonicalRootPrefixKey = MakeCanonicalRootPrefixKey(root);

    // E3: the writer lock used to be held across JSONL load + reconcile +
    // populate (~0.5-1.5s registry freeze per 100k-record mount). Now the
    // alias is RESERVED under a short writer section, the heavy staging
    // work runs off-lock into local structures, and a second short writer
    // section splices the result in.
    //
    // Concurrency semantics during the staging window: the source is not
    // yet visible, so registrations targeting paths under the new root
    // resolve against the pre-mount source set (exactly as they did before
    // the mount started). At splice time the staged records win —
    // CommitMetadataToMapsLocked evicts conflicting path mappings — and
    // the post-mount startup scan reconciles anything else.
    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);

        // Reject duplicate alias (registered or mid-staging).
        for (const auto& existing : m_Sources)
        {
            if (existing->Alias == normalizedAlias)
            {
                Logger::Log::Warning("AssetRegistry::RegisterSource: alias '{}' is already registered", normalizedAlias);
                return false;
            }
        }
        // E5 overlap policy: sources flagged RejectOverlappingRoots (all
        // package mounts) refuse to nest with any existing source root, in
        // either direction. Roots nest as spelled (the keys every path map
        // and FindSourceForPath use) or as resolved through symlinks (a root
        // reached through a link that lands inside another root). The legacy
        // project/editor same-root overlap keeps working — both sides
        // default to false.
        for (const auto& existing : m_Sources)
        {
            // An entry without its resolved key would silently opt out of the
            // symlink half of the check: PathKeyHasRootPrefix never matches an
            // empty prefix.
            assert(!existing->CanonicalRootPrefixKey.empty() &&
                   "every SourceEntry publishes CanonicalRootPrefixKey beside RootPrefixKey");
            const bool nestAsSpelled = RootPrefixKeysNest(rootPrefixKey, existing->RootPrefixKey);
            const bool nestResolved =
                RootPrefixKeysNest(canonicalRootPrefixKey, existing->CanonicalRootPrefixKey);
            if (!(nestAsSpelled || nestResolved) ||
                !(source.RejectOverlappingRoots || existing->RejectOverlappingRoots))
                continue;
            if (nestAsSpelled)
            {
                Logger::Log::Error(
                    "AssetRegistry::RegisterSource: root '{}' of source '{}' overlaps existing "
                    "source '{}' at '{}' and one of them rejects overlapping roots",
                    PathToUtf8(root), normalizedAlias, existing->Alias, PathToUtf8(existing->Root));
            }
            else
            {
                Logger::Log::Error(
                    "AssetRegistry::RegisterSource: root '{}' of source '{}' resolves through a "
                    "symlink to '{}', which overlaps existing source '{}' at '{}' (resolves to '{}'), "
                    "and one of them rejects overlapping roots; mount a directory outside every "
                    "registered root",
                    PathToUtf8(root), normalizedAlias, canonicalRootPrefixKey, existing->Alias,
                    PathToUtf8(existing->Root), existing->CanonicalRootPrefixKey);
            }
            return false;
        }

        if (!m_PendingSourceAliases.insert(normalizedAlias).second)
        {
            Logger::Log::Warning("AssetRegistry::RegisterSource: alias '{}' is already being registered", normalizedAlias);
            return false;
        }
    }

    {
        // Build SourceEntry. Block A.2: SharedPtr so callers can pin
        // lifetime across lock-release windows via ProjectSourcePinned().
        auto entry = std::make_shared<SourceEntry>();
        entry->Alias = normalizedAlias;
        entry->Root = root;
        entry->RootPrefixKey = rootPrefixKey;
        entry->CanonicalRootPrefixKey = canonicalRootPrefixKey;
        entry->NamespaceGuid = BuildRegistryAssetSourceNamespaceGuid(normalizedAlias);
        entry->Priority = source.Priority;
        entry->DerivedIdentity = source.DerivedIdentity;
        // Copy the lifecycle flags onto the entry; each is wired to runtime
        // behaviour as documented on the AssetSourceDesc fields (the package
        // mount uses them for the read-only/immutable packaged-Player shape).
        // (RegisterFileWatcher is intentionally NOT copied — the registry
        // doesn't act on it; AssetManager reads it directly from the desc.)
        entry->RequiresScan = source.RequiresScan;
        entry->IsImmutable = source.IsImmutable;
        entry->AcceptsMetadataWrites = source.AcceptsMetadataWrites;
        entry->StoreIsSharedAcrossProcesses = source.StoreIsSharedAcrossProcesses;
        entry->InfersTextureImportSettings = source.InfersTextureImportSettings;
        entry->CooksDerivedArtifactsOnMiss = source.CooksDerivedArtifactsOnMiss;
        entry->IsReadOnly = source.IsReadOnly;
        entry->TracksTombstones = source.TracksTombstones;
        entry->AggressiveTombstoneCleanup = source.AggressiveTombstoneCleanup;
        entry->RejectOverlappingRoots = source.RejectOverlappingRoots;
        entry->GhostRetentionSessions = source.GhostRetentionSessions;
        entry->CollectNeverHealableGhosts = source.CollectNeverHealableGhosts;
        entry->InterfaceFolders = source.InterfaceFolders;

        // Compute DB paths.
        ResolveSourceDbPaths(source, *entry);
        if (!source.IdentityManifestFile.empty())
        {
            std::filesystem::path manifestFile = source.IdentityManifestFile;
            if (!manifestFile.is_absolute())
                manifestFile = std::filesystem::absolute(manifestFile, ec).lexically_normal();
            entry->IdentityManifestFile = manifestFile;
            entry->IdentityManifestVersion = source.IdentityManifestVersion;
        }

        // Load ignore rules.
        entry->IgnoreRules = AssetIgnoreRules::LoadForAssetRoot(root);

        // F.3a: time the three init helpers separately so we can attack
        // whichever dominates 50K's residual ~778ms.
        using fclock = std::chrono::high_resolution_clock;
        using fmsd = std::chrono::duration<double, std::milli>;
        const auto fT0 = fclock::now();

        // E3 staging, all OFF the registry lock: load DB, reconcile, and
        // build the hot-cache records into a local vector. GUID derives use
        // the new entry's own namespace — self-contained.
        bool setupOk = SetupSourceStore(*entry);
        const auto fT1 = fclock::now();

        if (setupOk && !entry->DerivedIdentity && entry->HasStore())
        {
            setupOk = ReconcileSourceStore(*entry);
        }
        const auto fT2 = fclock::now();

        Vector<AssetMetadata> stagedRecords;
        if (setupOk)
        {
            PopulateHotCachesFromSource(*entry, stagedRecords);
        }
        const auto fT3 = fclock::now();

        // F.3a: log only when there's enough work to be interesting.
        // Threshold mirrors the F.1 instrumentation's 1000-record gate.
        if (setupOk && entry->Store)
        {
            const size_t recCount = entry->Store->CountAssets();
            if (recCount >= 1000)
            {
                Logger::Log::Info(
                    "[F.3a init-prof] alias={} records={} setup-store={:.1f}ms reconcile={:.1f}ms populate={:.1f}ms",
                    normalizedAlias, recCount,
                    fmsd(fT1 - fT0).count(),
                    fmsd(fT2 - fT1).count(),
                    fmsd(fT3 - fT2).count());
            }
        }

        // S10: build the mount overlay OFF-lock — the source's complete
        // record set in its own maps — so the writer section below only has
        // to publish a pointer. Readers stall for O(1) instead of O(records).
        const size_t stagedCount = stagedRecords.size();
        auto overlay = MakeUnique<MountOverlay>();
        overlay->SourceAlias = normalizedAlias;
        overlay->Assets.reserve(stagedCount);
        overlay->PathToGuid.reserve(stagedCount);
        for (AssetMetadata& md : stagedRecords)
        {
            // Duplicate paths within one store keep last-wins order, matching
            // the order the old splice committed them.
            overlay->PathToGuid[md.Path.Key()] = md.Guid;
            overlay->Assets[md.Guid] = std::move(md);
        }
        stagedRecords.clear();

        // Publish under one short writer section: the source entry and its
        // full record set become visible to readers ATOMICALLY here.
        double publishMs = 0.0;
        {
            const auto sT0 = fclock::now();
            std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
            m_PendingSourceAliases.erase(normalizedAlias);

            if (!setupOk)
            {
                Logger::Log::Error("AssetRegistry::RegisterSource: failed to set up store for alias '{}'", normalizedAlias);
                return false;
            }
            if (!m_Initialized)
            {
                // Shutdown raced the staging window; drop everything.
                return false;
            }

            if (!overlay->Assets.empty())
            {
                // S12: published overlay records enter the counted union.
                ApplyAssetCountDelta(static_cast<ptrdiff_t>(overlay->Assets.size()));
                m_MountOverlays.push_back(std::move(overlay));
            }

            // Insert sorted by priority descending.
            auto insertPos = std::find_if(m_Sources.begin(), m_Sources.end(),
                                           [&](const SharedPtr<SourceEntry>& s) { return s->Priority < source.Priority; });
            m_Sources.insert(insertPos, entry);

            // Update project source cache.
            if (normalizedAlias == "project")
            {
                m_ProjectSource = entry;
                RefreshProjectRedirectFlagLocked();
            }
            else
            {
                RefreshOtherSourceRedirectFlagLocked();
            }
            publishMs = fmsd(fclock::now() - sT0).count();
        }

        // Drain the overlay into the global maps in time-boxed writer
        // sections. Complete before this function returns, so post-return
        // state is exactly the pre-S10 splice's; readers interleave between
        // sections instead of stalling for the whole commit.
        const auto dT0 = fclock::now();
        const DrainStats drainStats = DrainMountOverlay(normalizedAlias);
        const double drainMs = fmsd(fclock::now() - dT0).count();

        if (stagedCount >= 1000)
        {
            Logger::Log::Info("[S10 splice-prof] alias={} records={} publish={:.2f}ms drain={:.2f}ms "
                              "sections={} max-section={:.2f}ms sections>1ms={}",
                              normalizedAlias, stagedCount, publishMs, drainMs,
                              drainStats.Sections, drainStats.MaxSectionMs, drainStats.SectionsOverMs);
        }
    }

    // If the DB didn't exist yet, write initial file. SetupSourceStore decided
    // not to open the SQLite cache for the same reason (the .assetdb wasn't
    // there at SetupSourceStore time). Now that the file exists, open the
    // cache too — otherwise the first session pays a "cache-blind" penalty
    // where every UpsertAsset / UpdateFileFingerprint / ReplaceDependencies
    // call silently no-ops, including the dep-graph edges parsers emit.
    //
    // This must happen BEFORE the startup scan is submitted: the scan's
    // RegistryUpdateTask reads entry->Cache when it persists fingerprints,
    // and on a fresh project a scan that outruns the lazy open registers
    // every found asset with no fingerprint at all — the warm-start
    // snapshot written at Shutdown then comes out empty and the next
    // session pays a full cold rehash.
    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        auto* entry = FindSourceByAlias(normalizedAlias);
        // F.1: skip the write-initial-DB path for read-only sources
        // (Package mount). They're loaded read-only from a manifest;
        // creating the file when missing would clobber the contract.
        if (entry && entry->HasStore() && !entry->DerivedIdentity && !entry->IsReadOnly)
        {
            std::error_code ec2;
            std::filesystem::path extendedDbFile;
            if (!std::filesystem::exists(FileSystem::SystemPathOf(entry->DbFile, extendedDbFile), ec2))
            {
                (void)entry->Store->SaveToFile(entry->DbFile, nullptr);
            }
            // Lazily open the cache now that the .assetdb is present, even on
            // first-session/fresh-project flows.
            if (!entry->Cache && !entry->CacheDbFile.empty() && s_CacheFactory)
            {
                auto cache = s_CacheFactory();
                if (cache)
                {
                    std::string err;
                    if (cache->Open(entry->CacheDbFile, &err) && cache->EnsureSchema(&err))
                    {
                        entry->Cache = std::move(cache);
                    }
                    else if (!err.empty())
                    {
                        Logger::Log::Warning("AssetDbCache: lazy open of '{}' failed: {} (continuing without cache)",
                                             PathToUtf8(entry->CacheDbFile), err);
                    }
                }
            }
        }
    }

    // Start directory scan (outside lock).
    // F.1: skip the auto-scan for sources with RequiresScan=false (e.g.
    // Package mounts, which enumerate from a manifest rather than walking
    // the filesystem).
    if (!source.RequiresScan)
    {
        Logger::Log::Trace("AssetRegistry: source '{}' has RequiresScan=false; skipping startup scan",
                           normalizedAlias);
    }
    else if (m_JobSystem)
    {
        auto scanFuture = ScanDirectoryAsync(root, true);
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        auto* entry = FindSourceByAlias(normalizedAlias);
        if (entry)
            StoreStartupScan(*entry, std::move(scanFuture));
    }
    else
    {
        ScanDirectory(root, true);
    }

    Logger::Log::Info("AssetRegistry: mounted source '{}' at '{}'", normalizedAlias, PathToUtf8(root));
    return true;
}

AssetRegistry::DrainStats AssetRegistry::DrainMountOverlay(std::string_view alias)
{
    // Bound each writer section so the worst reader stall a drain can cause
    // is the budget plus one record's commit (including any shard-bounded
    // map-growth event), independent of how many records the mount staged.
    // 300µs leaves headroom under the ~1ms bar for scheduling noise.
    constexpr auto kSpliceDrainBudget = std::chrono::microseconds(300);

    DrainStats stats;
    for (;;)
    {
        {
            std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
            if (!m_Initialized)
                return stats; // Shutdown discarded the overlays.

            // Re-find each section: UnregisterSource/RebindSource may have
            // discarded the overlay (and the vector may have reallocated)
            // between sections.
            MountOverlay* overlay = nullptr;
            for (const auto& candidate : m_MountOverlays)
            {
                if (candidate->SourceAlias == alias)
                {
                    overlay = candidate.get();
                    break;
                }
            }
            if (!overlay)
                return stats;

            const auto sectionStart = std::chrono::steady_clock::now();
            const auto deadline = sectionStart + kSpliceDrainBudget;
            ptrdiff_t sectionDelta = 0;
            while (!overlay->Assets.empty())
            {
                auto it = overlay->Assets.begin();
                AssetMetadata md = std::move(it->second);
                const GUID guid = it->first;
                const std::string mdKey = md.Path.Key();
                if (auto pIt = overlay->PathToGuid.find(mdKey);
                    pIt != overlay->PathToGuid.end() && pIt->second == guid)
                {
                    overlay->PathToGuid.erase(pIt);
                }
                overlay->Assets.erase(guid);
                // Republishes store-loaded records, so no
                // RetireStaleAliasesOnRegistrationLocked here: an interrupted
                // heal's ghost record still carries the redirect the completion
                // sweep finishes the heal with (InterruptedHealIsCompletedNextSession).
                sectionDelta += CommitToGlobalMapsLocked(std::move(md)).OccupancyDelta - 1; // -1: left the overlay
                if (!m_PathClaims.empty())
                    m_PathClaims.erase(mdKey);
                if (std::chrono::steady_clock::now() >= deadline)
                    break;
            }
            ApplyAssetCountDelta(sectionDelta);

            ++stats.Sections;
            const double sectionMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sectionStart)
                    .count();
            stats.MaxSectionMs = std::max(stats.MaxSectionMs, sectionMs);
            if (sectionMs > 1.0)
                ++stats.SectionsOverMs;

            if (overlay->Assets.empty())
            {
                // Residual PathToGuid entries (bindings whose asset was
                // erased mid-window) carry no backing record; drop them with
                // the overlay.
                DiscardOverlayForAliasLocked(alias);
                return stats;
            }
        }
        // Lock released: give readers a guaranteed window before the next
        // section. A single bare yield is NOT enough — SRWLOCK blocks new
        // shared acquisitions while a writer waits, and this loop
        // re-requesting the writer lock back-to-back starves readers for the
        // whole drain (measured: reader stall == total drain time). Pause
        // for one budget length (~50% duty cycle) so any waiting reader gets
        // through; yield-spin rather than sleep_for because the default
        // Windows timer granularity (15.6 ms) would turn a 500 µs pause into
        // milliseconds per section and balloon mount wall time.
        const auto resumeAt = std::chrono::steady_clock::now() + kSpliceDrainBudget;
        while (std::chrono::steady_clock::now() < resumeAt)
            std::this_thread::yield();
    }
}

bool AssetRegistry::IsStartupScanRunning(std::string_view sourceAlias) const
{
    const std::string normalizedAlias = NormalizeRegistryAssetSourceAlias(sourceAlias);
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const SourceEntry* source = FindSourceByAlias(normalizedAlias);
    return source && source->StartupScanFuture.valid() &&
           source->StartupScanFuture.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
}

void AssetRegistry::WaitForStartupScan(std::string_view sourceAlias)
{
    std::vector<std::pair<SharedPtr<SourceEntry>, std::future<AssetScanResult>>> scans;
    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        if (!m_Initialized)
            return;

        const std::string normalizedAlias =
            sourceAlias.empty() ? std::string{} : NormalizeRegistryAssetSourceAlias(sourceAlias);

        for (auto& src : m_Sources)
        {
            if (!normalizedAlias.empty() && src->Alias != normalizedAlias)
                continue;
            if (src->StartupScanFuture.valid())
                scans.emplace_back(src, std::move(src->StartupScanFuture));
        }
    }

    for (auto& [source, scan] : scans)
        TakeStartupScanResult(*source, std::move(scan));
}

// ------------------------------------------------------------------
// UnregisterSource
// ------------------------------------------------------------------

bool AssetRegistry::IsSourceFlushInProgress(std::string_view sourceAlias) const
{
    const std::string normalized = NormalizeRegistryAssetSourceAlias(sourceAlias);
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    if (m_ProjectSource && m_ProjectSource->Alias == normalized)
        return m_ProjectSource->FlushInProgress.load(std::memory_order_acquire);
    for (const auto& src : m_Sources)
    {
        if (src->Alias == normalized)
            return src->FlushInProgress.load(std::memory_order_acquire);
    }
    return false;
}

bool AssetRegistry::UnregisterSource(std::string_view sourceAlias)
{
    ForgetSubassetContainers();
    const std::string normalized = NormalizeRegistryAssetSourceAlias(sourceAlias);
    if (normalized.empty())
        return false;

    // S11 shape (mirrors RegisterSource): the scan wait and the store flush
    // — the I/O — run OFF the registry lock via a pinned entry; the source
    // itself is removed in one short writer section (atomic to readers);
    // its records are evicted afterwards in paced, budget-boxed sections.
    // By return, everything is gone. During the eviction window the source
    // no longer resolves while its remaining records drain out — the same
    // transient a file-deleted-but-not-yet-unregistered asset already
    // presents, and the shape a streaming unmount needs (no frame hitch).
    SharedPtr<SourceEntry> pinned;
    std::future<AssetScanResult> scanFuture;
    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        auto it = std::find_if(m_Sources.begin(), m_Sources.end(),
                               [&](const SharedPtr<SourceEntry>& s) { return s->Alias == normalized; });
        if (it == m_Sources.end())
            return false;
        // Guard the alias against a concurrent RegisterSource/RebindSource
        // while we work off-lock.
        if (!m_PendingSourceAliases.insert(normalized).second)
        {
            Logger::Log::Warning("AssetRegistry::UnregisterSource: alias '{}' has a mount operation in flight",
                                 normalized);
            return false;
        }
        pinned = *it;
        if (pinned->StartupScanFuture.valid())
            scanFuture = std::move(pinned->StartupScanFuture);
    }

    // Off-lock: wait for the startup scan, then flush the store under the
    // source's one-writer claim, so an in-flight async flush is waited out
    // rather than raced.
    if (scanFuture.valid())
    {
        try { (void)scanFuture.get(); } catch (...) {}
    }
    {
        const FlushClaim claim{pinned->FlushInProgress, pinned->Alias, "UnregisterSource"};
        // A read-only mount is never written, as in Shutdown. It never goes
        // dirty, but unmount must not be the one path that writes its
        // database.
        if (pinned->HasStore() && pinned->StoreDirty.load(std::memory_order_relaxed) &&
            !pinned->IsReadOnly)
            SaveSourceStoreAtClose(*pinned, "unmount");
    }

    // Short writer section: remove the source atomically. A mount still
    // draining its overlay is discarded wholesale (its undrained records
    // never reach the global maps); pending path claims drop with it.
    FastHashSet<GUID> ownedGuids;
    std::filesystem::path removedRoot;
    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        auto it = std::find_if(m_Sources.begin(), m_Sources.end(),
                               [&](const SharedPtr<SourceEntry>& s) { return s.get() == pinned.get(); });
        m_PendingSourceAliases.erase(normalized);
        if (it == m_Sources.end())
            return false; // raced a Shutdown; nothing left to do
        removedRoot = pinned->Root;

        DiscardOverlayForAliasLocked(normalized);
        PurgeClaimsUnderPrefixLocked(pinned->RootPrefixKey);
        ownedGuids = std::move(pinned->ResidentGuids);
        pinned->ResidentGuids.clear();

        // Resetting our SharedPtr drops the registry's co-ownership; any
        // caller that pinned the entry via ProjectSourcePinned() keeps it
        // alive until they release.
        if (normalized == "project")
        {
            m_ProjectSource.reset();
            m_ProjectHasRedirects.store(false, std::memory_order_relaxed);
        }
        m_Sources.erase(it);
        RefreshOtherSourceRedirectFlagLocked();
    }

    const size_t removedAssetCount = ownedGuids.size();
    const DrainStats evictStats = EvictSourceRecordsPaced(std::move(ownedGuids), {});
    if (removedAssetCount >= 1000)
    {
        Logger::Log::Info("[S11 unmount-prof] alias={} records={} evict-sections={} evict-max-section={:.2f}ms evict>1ms={}",
                          normalized, removedAssetCount,
                          evictStats.Sections, evictStats.MaxSectionMs, evictStats.SectionsOverMs);
    }

    Logger::Log::Info("AssetRegistry: removed source '{}' mounted at '{}' (evicted {} hot-cache entries)",
                      normalized,
                      PathToUtf8(removedRoot),
                      removedAssetCount);
    return true;
}

// ------------------------------------------------------------------
// RebindSource
// ------------------------------------------------------------------

bool AssetRegistry::RebindSource(std::string_view sourceAlias, const AssetSourceDesc& newDesc)
{
    ForgetSubassetContainers();
    const std::string normalized = NormalizeRegistryAssetSourceAlias(sourceAlias);
    if (normalized.empty())
        return false;

    // S11 shape (mirrors RegisterSource): the heavy I/O — old-store flush,
    // new JSONL/manifest load, reconcile, per-record populate — runs OFF the
    // registry lock; the source flips to its replacement incarnation in ONE
    // short writer section (old entry swapped out of m_Sources, new entry +
    // its complete record set published atomically via the overlay); records
    // the new DB no longer contains are evicted in paced sections and the
    // overlay drains before return. Readers never stall longer than one
    // budget-boxed section. [was: the entire rebind under the writer lock —
    // 23.6 s reader stall at 100k records.]
    SharedPtr<SourceEntry> oldEntry;
    std::future<AssetScanResult> scanFuture;
    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        SourceEntry* entry = FindSourceByAlias(normalized);
        if (!entry)
        {
            Logger::Log::Error("AssetRegistry::RebindSource: unknown alias '{}'", normalized);
            return false;
        }
        // Guard the alias against concurrent Register/Unregister/Rebind
        // while the staging work runs off-lock.
        if (!m_PendingSourceAliases.insert(normalized).second)
        {
            Logger::Log::Warning("AssetRegistry::RebindSource: alias '{}' has a mount operation in flight",
                                 normalized);
            return false;
        }
        for (const auto& src : m_Sources)
        {
            if (src.get() == entry)
            {
                oldEntry = src;
                break;
            }
        }
        if (oldEntry->StartupScanFuture.valid())
            scanFuture = std::move(oldEntry->StartupScanFuture);
    }

    // Off-lock: wait for the startup scan, then flush the old store under the
    // source's one-writer claim. The old store serves lookups until the flip
    // below, so identity resolution does not degrade while the new one stages.
    if (scanFuture.valid())
    {
        try { (void)scanFuture.get(); } catch (...) {}
    }
    {
        const FlushClaim claim{oldEntry->FlushInProgress, oldEntry->Alias, "RebindSource"};
        // Same IsReadOnly gate as UnregisterSource/Shutdown: read-only mounts
        // skip persistent writes (moot in practice — they never go dirty).
        if (oldEntry->HasStore() && oldEntry->StoreDirty.load(std::memory_order_relaxed) &&
            !oldEntry->IsReadOnly)
            SaveSourceStoreAtClose(*oldEntry, "rebind");
    }

    const std::filesystem::path oldRoot = oldEntry->Root;
    const std::string oldRootPrefixKey = oldEntry->RootPrefixKey;

    // Off-lock: build the replacement incarnation. Identity model, priority,
    // namespace, and lifecycle flags carry over from the original
    // registration (rebind moves the root/DB only); root-derived state comes
    // from the new descriptor.
    auto newEntry = std::make_shared<SourceEntry>();
    newEntry->Alias = normalized;
    newEntry->Root = AssetPaths::NormalizeMountRoot(newDesc.Root);
    newEntry->RootPrefixKey = MakeRootPrefixKey(newEntry->Root);
    newEntry->NamespaceGuid = oldEntry->NamespaceGuid;
    newEntry->Priority = oldEntry->Priority;
    newEntry->DerivedIdentity = oldEntry->DerivedIdentity.load();
    newEntry->RequiresScan = oldEntry->RequiresScan;
    newEntry->IsImmutable = oldEntry->IsImmutable;
    newEntry->AcceptsMetadataWrites = oldEntry->AcceptsMetadataWrites;
    newEntry->StoreIsSharedAcrossProcesses = oldEntry->StoreIsSharedAcrossProcesses;
    newEntry->InfersTextureImportSettings = oldEntry->InfersTextureImportSettings;
    newEntry->CooksDerivedArtifactsOnMiss = oldEntry->CooksDerivedArtifactsOnMiss;
    newEntry->IsReadOnly = oldEntry->IsReadOnly;
    newEntry->TracksTombstones = oldEntry->TracksTombstones;
    newEntry->AggressiveTombstoneCleanup = oldEntry->AggressiveTombstoneCleanup;
    newEntry->RejectOverlappingRoots = oldEntry->RejectOverlappingRoots;
    newEntry->GhostRetentionSessions = oldEntry->GhostRetentionSessions;
    newEntry->CollectNeverHealableGhosts = oldEntry->CollectNeverHealableGhosts;
    newEntry->InterfaceFolders = oldEntry->InterfaceFolders;
    newEntry->IdentityManifestFile = oldEntry->IdentityManifestFile;
    newEntry->IdentityManifestVersion = oldEntry->IdentityManifestVersion;

    std::error_code ec;
    if (!std::filesystem::exists(newEntry->Root, ec))
    {
        std::filesystem::create_directories(newEntry->Root, ec);
    }
    newEntry->CanonicalRootPrefixKey = MakeCanonicalRootPrefixKey(newEntry->Root);
    ResolveSourceDbPaths(newDesc, *newEntry);
    newEntry->IgnoreRules = AssetIgnoreRules::LoadForAssetRoot(newEntry->Root);
    {
        std::lock_guard<std::mutex> logLock(m_MissingAssetLogMutex);
        m_IgnoredFolderWarnings.clear();
        m_IgnoredFolderByParent.clear();
        m_UnsupportedAssetWarnings.clear();
        m_UnusedTwinWarnings.clear();
    }

    bool setupOk = SetupSourceStore(*newEntry);
    if (setupOk && !newEntry->DerivedIdentity && newEntry->HasStore())
    {
        setupOk = ReconcileSourceStore(*newEntry);
    }
    Vector<AssetMetadata> stagedRecords;
    if (setupOk)
    {
        PopulateHotCachesFromSource(*newEntry, stagedRecords);
    }

    auto overlay = MakeUnique<MountOverlay>();
    overlay->SourceAlias = normalized;
    overlay->Assets.reserve(stagedRecords.size());
    overlay->PathToGuid.reserve(stagedRecords.size());
    for (AssetMetadata& md : stagedRecords)
    {
        overlay->PathToGuid[md.Path.Key()] = md.Guid;
        overlay->Assets[md.Guid] = std::move(md);
    }
    stagedRecords.clear();

    // Atomic flip: swap the entry and publish the new record set in one
    // short writer section.
    FastHashSet<GUID> oldGuids;
    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        m_PendingSourceAliases.erase(normalized);

        if (!setupOk)
        {
            // Old incarnation stays mounted and fully functional (its store
            // was flushed but never closed) — a strictly better failure mode
            // than the old half-rebound entry.
            Logger::Log::Error("AssetRegistry::RebindSource: failed to set up store for alias '{}'", normalized);
            return false;
        }
        if (!m_Initialized)
            return false;

        auto it = std::find_if(m_Sources.begin(), m_Sources.end(),
                               [&](const SharedPtr<SourceEntry>& s) { return s.get() == oldEntry.get(); });
        if (it == m_Sources.end())
            return false; // concurrently unregistered / shutdown

        *it = newEntry; // same priority — sort order preserved

        DiscardOverlayForAliasLocked(normalized); // defensive; none can be pending
        oldGuids = std::move(oldEntry->ResidentGuids);
        oldEntry->ResidentGuids.clear();
        if (!overlay->Assets.empty())
        {
            // S12: published overlay records enter the counted union.
            ApplyAssetCountDelta(static_cast<ptrdiff_t>(overlay->Assets.size()));
            m_MountOverlays.push_back(std::move(overlay));
        }
        PurgeClaimsUnderPrefixLocked(oldRootPrefixKey);

        if (normalized == "project")
        {
            m_ProjectSource = newEntry;
            RefreshProjectRedirectFlagLocked();
            m_LastPaths.clear(); // an asset of the next project can have the same GUID
        }
        else
        {
            RefreshOtherSourceRedirectFlagLocked();
        }
    }

    // Paced: evict records the new DB no longer carries (GUIDs present in
    // the published overlay are skipped — the drain refreshes those in
    // place, so shared-identity rebinds never expose a resolution gap),
    // then drain the new set into the global maps.
    const size_t evictCandidates = oldGuids.size();
    const DrainStats evictStats = EvictSourceRecordsPaced(std::move(oldGuids), normalized);
    const DrainStats drainStats = DrainMountOverlay(normalized);
    if (evictCandidates >= 1000)
    {
        Logger::Log::Info("[S11 rebind-prof] alias={} old-records={} evict-sections={} evict-max-section={:.2f}ms "
                          "evict>1ms={} drain-sections={} drain-max-section={:.2f}ms drain>1ms={}",
                          normalized, evictCandidates,
                          evictStats.Sections, evictStats.MaxSectionMs, evictStats.SectionsOverMs,
                          drainStats.Sections, drainStats.MaxSectionMs, drainStats.SectionsOverMs);
    }

    // The old incarnation's store/cache close when the last pin releases
    // (the Shutdown in-place keep-alive pattern); content was flushed above.
    const std::filesystem::path reboundRoot = newEntry->Root;

    // Start directory scan, mirroring RegisterSource's RequiresScan gate.
    // Package mounts and other manifest-driven sources skip the scan on
    // rebind too — the new root's manifest is read by SetupSourceStore.
    bool reboundRequiresScan = true;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        const SourceEntry* reboundEntry = FindSourceByAlias(normalized);
        if (reboundEntry)
            reboundRequiresScan = reboundEntry->RequiresScan;
    }

    if (!reboundRequiresScan)
    {
        Logger::Log::Trace("AssetRegistry: source '{}' has RequiresScan=false; skipping rebind scan",
                           normalized);
    }
    else if (m_JobSystem)
    {
        auto rebindScanFuture = ScanDirectoryAsync(reboundRoot, true);
        std::unique_lock<std::shared_mutex> wl(m_RegistryMutex);
        if (SourceEntry* rebound = FindSourceByAlias(normalized))
            StoreStartupScan(*rebound, std::move(rebindScanFuture));
    }
    else
    {
        ScanDirectory(reboundRoot, true);
    }

    Logger::Log::Info("AssetRegistry: remounted source '{}' from '{}' to '{}'",
                      normalized,
                      PathToUtf8(oldRoot),
                      PathToUtf8(reboundRoot));
    return true;
}

// ------------------------------------------------------------------
// TryGetCacheRoot (guid + path overloads)
// ------------------------------------------------------------------
//
// cacheDbFile lives at <ProjectRoot>/.Cache/AssetDatabase/AssetDbCache.sqlite
// by editor convention. Two parent_path()'s climbs from the .sqlite file
// up to the .Cache/ parent — the project-wide root that AssetDatabase/,
// Shaders/, MeshBvh/, etc. all sit under as siblings.

namespace
{
std::optional<std::filesystem::path> CacheRootFromDbFile(const std::filesystem::path& cacheDbFile)
{
    if (cacheDbFile.empty())
        return std::nullopt;
    auto parent = cacheDbFile.parent_path();          // .Cache/AssetDatabase/
    auto grandparent = parent.parent_path();          // .Cache/
    return grandparent.empty() ? parent : grandparent;
}
}

std::optional<std::filesystem::path>
AssetRegistry::TryGetCacheRoot(const GUID& guid) const
{
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const AssetMetadata* meta = FindAssetLocked(guid);
    if (!meta || meta->Path.empty())
        return std::nullopt;

    const auto owner = m_AssetSourceOwner.find(meta->Path.Key());
    const SourceEntry* src = owner != m_AssetSourceOwner.end()
        ? FindSourceByAlias(owner->second) : FindSourceForPath(meta->Path);
    if (!src)
        return std::nullopt;
    return CacheRootFromDbFile(src->CacheDbFile);
}

std::optional<std::filesystem::path>
AssetRegistry::TryGetCacheRoot(const std::filesystem::path& absPath) const
{
    if (absPath.empty())
        return std::nullopt;

    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const auto owner = m_AssetSourceOwner.find(AssetPath(absPath).Key());
    const SourceEntry* src = owner != m_AssetSourceOwner.end()
        ? FindSourceByAlias(owner->second) : FindSourceForPath(absPath);
    if (!src)
        return std::nullopt;
    return CacheRootFromDbFile(src->CacheDbFile);
}

bool AssetRegistry::AcceptsDerivedRecords(const std::filesystem::path& absPath) const
{
    if (absPath.empty())
        return false;

    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const auto owner = m_AssetSourceOwner.find(AssetPath(absPath).Key());
    const SourceEntry* src = owner != m_AssetSourceOwner.end()
        ? FindSourceByAlias(owner->second) : FindSourceForPath(absPath);
    return src && !src->IsImmutable && !src->IsReadOnly;
}

// The SnapshotByPath key of absPath when the file is under the project source; false for any other file.
// The key does not need the fingerprint cache: without it, the records stay in memory for the session.
static bool TryMakeProjectSnapshotKey(const AssetRegistry::SourceEntry* project, const std::filesystem::path& assetRoot,
                                      const std::filesystem::path& absPath, std::string& outKey)
{
    std::string canonicalRel;
    if (!project || absPath.is_relative() ||
        !AssetPaths::TryMakeCanonicalRelativePath(assetRoot, absPath, canonicalRel) || canonicalRel.empty())
        return false;
    outKey = AssetPaths::FoldStorePathKey(canonicalRel);
    return true;
}

std::optional<AssetRegistry::WholeFileRecord> AssetRegistry::FindWholeFileRecord(
    const std::filesystem::path& absPath) const
{
    const SharedPtr<SourceEntry> project = ProjectSourcePinned();
    std::string key;
    if (!TryMakeProjectSnapshotKey(project.get(), GetAssetRoot(), absPath, key))
        return std::nullopt;
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const auto it = project->SnapshotByPath.find(key);
    if (it == project->SnapshotByPath.end())
        return std::nullopt;
    const SnapshotFingerprint& recorded = it->second;
    return WholeFileRecord{{recorded.Size, recorded.Mtime, recorded.FileId}, recorded.WholeFileHash, recorded.Hash};
}

void AssetRegistry::RecordWholeFileHash(const GUID& guid, const std::filesystem::path& absPath,
                                        const FileSystem::FileFacts& facts, uint64_t wholeFileHash,
                                        std::string fingerprint) const
{
    const SharedPtr<SourceEntry> project = ProjectSourcePinned();
    std::string key;
    if (!TryMakeProjectSnapshotKey(project.get(), GetAssetRoot(), absPath, key))
        return;
    std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
    const auto [it, added] = project->SnapshotByPath.try_emplace(key);
    SnapshotFingerprint& record = it->second;
    const FileSystem::FileFacts replacedFacts{record.Size, record.Mtime, record.FileId};
    // Only a cache takes the refreshed rows, at shutdown.
    if (project->Cache && !added && !guid.IsNull() && replacedFacts != facts)
        project->RefreshedFingerprintRows.push_back({guid, facts, fingerprint, replacedFacts});
    record.Size = facts.Size;
    record.Mtime = facts.WriteTime;
    record.FileId = facts.Id;
    record.Hash = std::move(fingerprint);
    record.WholeFileHash = wholeFileHash;
    project->SnapshotGainedWholeFileHashes = true;
}

std::optional<uint64_t> AssetRegistry::TryGetWholeFileHash(const std::filesystem::path& absPath) const
{
    // Only the project source keeps whole-file records; any other file is hashed on each call.
    std::string key;
    if (!TryMakeProjectSnapshotKey(ProjectSourcePinned().get(), GetAssetRoot(), absPath, key))
        return ComputeWholeFileHash(absPath);

    // A file that the disk does not have can be in the packed file: hashed on each call, as the memo keys on the
    // disk's facts.
    const std::optional<FileSystem::FileFacts> facts = FileSystem::ReadFileFacts(absPath);
    if (!facts)
        return ComputeWholeFileHash(absPath);
    const std::optional<WholeFileRecord> recorded = FindWholeFileRecord(absPath);
    if (recorded && recorded->WholeFileHash && recorded->Facts == *facts)
        return recorded->WholeFileHash;

    const std::optional<uint64_t> wholeFileHash = ComputeWholeFileHash(absPath);
    if (!wholeFileHash)
        return std::nullopt;
    // The scan may have skipped this file (same size and time, or an unchanged folder), so the
    // registry's fingerprint can be stale: take it again the way RegisterAsset does.
    const bool stale = recorded && recorded->Facts != *facts;
    std::string fingerprint = recorded ? recorded->Fingerprint : std::string{};
    if (stale)
        fingerprint = ComputeFingerprint(absPath, facts->Size);
    RecordWholeFileHash(stale ? GetAssetGUID(absPath) : GUID::Null(), absPath, *facts, *wholeFileHash,
                        std::move(fingerprint));
    return wholeFileHash;
}

DerivedArtifactPolicy AssetRegistry::GetDerivedArtifactPolicy(const GUID& guid) const
{
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const AssetMetadata* meta = FindAssetLocked(guid);
    if (!meta || meta->Path.empty())
        return {};

    const auto owner = m_AssetSourceOwner.find(meta->Path.Key());
    const SourceEntry* source = owner != m_AssetSourceOwner.end()
        ? FindSourceByAlias(owner->second)
        : FindSourceForPath(meta->Path);
    if (!source)
        return {};
    return {source->InfersTextureImportSettings, source->CooksDerivedArtifactsOnMiss};
}

// ------------------------------------------------------------------
// GetAssetsForSource
// ------------------------------------------------------------------

std::vector<GUID> AssetRegistry::GetAssetsForSource(std::string_view sourceAlias) const
{
    const std::string normalized = NormalizeRegistryAssetSourceAlias(sourceAlias);
    std::vector<GUID> result;

    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const SourceEntry* src = FindSourceByAlias(normalized);
    if (!src)
        return result;

    ForEachAssetLocked([&](const GUID& guid, const AssetMetadata& md)
    {
        const std::string pathKey = md.Path.Key();
        // Ownership-aware: if an asset has explicit source ownership, only
        // include it when the owner matches.  This prevents project rebind
        // from ejecting editor-owned assets when both mounts share a root.
        auto ownerIt = m_AssetSourceOwner.find(pathKey);
        if (ownerIt != m_AssetSourceOwner.end())
        {
            if (ownerIt->second == normalized)
                result.push_back(guid);
            return;
        }

        // No explicit owner -- fall back to path membership.
        if (PathKeyHasRootPrefix(pathKey, src->RootPrefixKey))
            result.push_back(guid);
    });
    return result;
}

std::vector<GUID> AssetRegistry::FindUnrecordedAssetsOfSource(std::string_view sourceAlias,
                                                              std::span<const AssetInMemory> inMemory) const
{
    const std::string normalized = NormalizeRegistryAssetSourceAlias(sourceAlias);
    std::vector<GUID> result;

    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const SourceEntry* src = FindSourceByAlias(normalized);
    if (!src)
        return result;

    for (const AssetInMemory& asset : inMemory)
    {
        // A relative path would be read against the working directory, which can lie in the source.
        if (!asset.File.is_absolute() || FindAssetPrimaryLocked(asset.Guid))
            continue;
        if (PathKeyHasRootPrefix(AssetPath(asset.File).Key(), src->RootPrefixKey))
            result.push_back(asset.Guid);
    }
    return result;
}

// ------------------------------------------------------------------
// GetRegisteredSources
// ------------------------------------------------------------------

std::vector<AssetSourceDesc> AssetRegistry::GetRegisteredSources() const
{
    std::vector<AssetSourceDesc> out;
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    out.reserve(m_Sources.size());
    for (const auto& src : m_Sources)
    {
        AssetSourceDesc desc{};
        desc.Alias = src->Alias;
        desc.Root = src->Root;
        desc.DerivedIdentity = src->DerivedIdentity;
        desc.AuthoritativeDbFile = src->DbFile;
        desc.CacheRoot = src->CacheDbFile.empty() ? std::filesystem::path{} : src->CacheDbFile.parent_path();
        desc.IdentityManifestFile = src->IdentityManifestFile;
        desc.IdentityManifestVersion = src->IdentityManifestVersion;
        desc.Priority = src->Priority;
        // Lifecycle flags round-trip so callers (e.g. package publishing) can
        // reason about mutability. RegisterFileWatcher is not stored on the
        // entry (AssetManager-only concern) and stays at its default here.
        desc.RequiresScan = src->RequiresScan;
        desc.IsImmutable = src->IsImmutable;
        desc.AcceptsMetadataWrites = src->AcceptsMetadataWrites;
        desc.StoreIsSharedAcrossProcesses = src->StoreIsSharedAcrossProcesses;
        desc.InfersTextureImportSettings = src->InfersTextureImportSettings;
        desc.CooksDerivedArtifactsOnMiss = src->CooksDerivedArtifactsOnMiss;
        desc.IsReadOnly = src->IsReadOnly;
        desc.TracksTombstones = src->TracksTombstones;
        desc.AggressiveTombstoneCleanup = src->AggressiveTombstoneCleanup;
        desc.RejectOverlappingRoots = src->RejectOverlappingRoots;
        desc.GhostRetentionSessions = src->GhostRetentionSessions;
        desc.CollectNeverHealableGhosts = src->CollectNeverHealableGhosts;
        desc.InterfaceFolders = src->InterfaceFolders;
        out.push_back(std::move(desc));
    }
    return out;
}

bool AssetRegistry::VisitSourceStoreRecords(
    std::string_view sourceAlias,
    const std::function<void(const AssetDatabase::AssetRecord&)>& visitor) const
{
    if (!visitor)
        return false;

    // Copy the records out under the shared lock (EnumerateAssets snapshots
    // internally under the store's own mutex), then run the visitor lock-free
    // so it may call back into the registry.
    std::vector<AssetDatabase::AssetRecord> records;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        const SourceEntry* src = FindSourceByAlias(sourceAlias);
        if (!src || !src->HasStore())
            return false;
        records = src->Store->EnumerateAssets();
    }
    for (const AssetDatabase::AssetRecord& rec : records)
        visitor(rec);
    return true;
}

std::vector<std::string> AssetRegistry::FindFilesWithoutRecord(std::string_view sourceAlias,
                                                               const std::filesystem::path& folder) const
{
    AssetIgnoreRules rules;
    std::optional<AssetIgnoreRules> projectRules;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        const SourceEntry* src = FindSourceByAlias(sourceAlias);
        if (!src || !src->HasStore())
            return {};
        rules = src->IgnoreRules;
        // The scan of each source skips what the project skips.
        if (src->RequiresScan)
            projectRules = ProjectIgnoreRules();
    }
    std::vector<std::string> paths;
    for (const std::filesystem::path& file : ListAssetFiles(folder, rules))
    {
        if (std::string path; AssetPaths::TryMakeCanonicalRelativePath(folder, file, path) &&
                              !(projectRules && projectRules->ShouldIgnoreCanonicalRelativePath(path)))
            paths.push_back(std::move(path));
    }

    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const SourceEntry* src = FindSourceByAlias(sourceAlias);
    if (!src || !src->HasStore())
        return {};
    std::erase_if(paths,
                  [&store = *src->Store](const std::string& path)
                  {
                      const std::optional<GUID> guid = store.LookupGuidByPath(path);
                      AssetDatabase::AssetRecord record{};
                      return guid && store.TryGetAsset(*guid, record) && !record.missing;
                  });
    return paths;
}

// The manifest of a package of the engine is the table of its source, so the publish is a save of that table.
static bool SaveManifestInItsStore(AssetRegistry::SourceEntry& source, const AssetDatabase::IAssetStore& manifest,
                                   std::string* outError)
{
    AssetDatabase::IAssetStore& store = *source.Store;
    AssetDatabase::AssetRecord other;
    for (const AssetDatabase::AssetRecord& row : store.EnumerateAssets())
    {
        if (!manifest.TryGetAsset(row.guid, other))
            (void)store.RemoveAsset(row.guid);
    }
    for (const AssetDatabase::AssetRecord& row : manifest.EnumerateAssets())
    {
        if (!store.TryGetAsset(row.guid, other) || !(other == row))
            (void)store.UpsertAsset(row);
    }
    store.RewriteFileOnNextSave();
    if (SaveSourceStore(source, AssetDatabase::StoreSaveWait::WaitForPeers, outError))
        return true;
    // The table in memory has the new rows and stays marked as unsaved.
    if (outError)
        *outError += ". The editor tries again with its next save.";
    return false;
}

bool AssetRegistry::HasPublishedPaths(std::string_view sourceAlias, const AssetDatabase::IAssetStore& manifest) const
{
    const std::vector<AssetDatabase::AssetRecord> rows = ReadPublishedRows(manifest);
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const SourceEntry* src = FindSourceByAlias(sourceAlias);
    return src && src->PublishedPaths.size() == rows.size() &&
           std::ranges::all_of(rows,
                               [src](const AssetDatabase::AssetRecord& rec)
                               {
                                   const auto it = src->PublishedPaths.find(rec.guid);
                                   return it != src->PublishedPaths.end() && it->second == rec.path;
                               });
}

bool AssetRegistry::SavePublishedManifest(std::string_view sourceAlias, AssetDatabase::IAssetStore& manifest,
                                          const std::filesystem::path& file, const std::string& packageVersion,
                                          std::string* outError)
{
    SharedPtr<SourceEntry> source;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        source = PinSourceLocked(FindSourceByAlias(sourceAlias));
    }
    if (source && source->HasStore() && source->DbFile == file)
    {
        const FlushClaim claim{source->FlushInProgress, source->Alias, "SavePublishedManifest"};
        return SaveManifestInItsStore(*source, manifest, outError);
    }
    if (!manifest.SaveToFile(file, outError))
        return false;
    if (!source || !source->HasStore())
        return true;

    std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
    if (source->DerivedIdentity)
    {
        // The first publish. The files keep the GUIDs that they have now, as after a start with this manifest, so each
        // row gets the GUID of its file before the source stops to derive them.
        for (const AssetDatabase::AssetRecord& row : source->Store->EnumerateAssets())
        {
            const std::filesystem::path rowFile = source->Root / PathFromUtf8(row.path);
            if (const GUID* guid = FindGuidAtPathLocked(rowFile);
                guid && GiveRowGuidOfFile(*source, ProjectCache(), rowFile, *guid))
                ForgetProvenanceLocked();
        }
        source->DerivedIdentity = false;
        source->IdentityManifestFile = file;
    }
    source->IdentityManifestVersion = packageVersion;
    SetPublishedPaths(*source, ReadPublishedRows(manifest));
    TakePublishedRedirects(*source, manifest);
    RefreshRedirectFlagLocked(*source);
    // The manifest has the paths of now, so a note of an earlier rename is wrong. A rename since the publish read the
    // rows gets its note here.
    for (AssetDatabase::AssetRecord& row : source->Store->EnumerateAssets())
    {
        if (!NoteRename(*source, row))
            continue;
        (void)source->Store->UpsertAsset(row, nullptr);
        source->StoreDirty.store(true, std::memory_order_relaxed);
    }
    return true;
}

std::vector<AssetDatabase::RedirectRecord> AssetRegistry::ListSourceRedirects(std::string_view sourceAlias) const
{
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const SourceEntry* src = FindSourceByAlias(sourceAlias);
    return src && src->HasStore() ? src->Store->EnumerateRedirects() : std::vector<AssetDatabase::RedirectRecord>{};
}

std::vector<AssetDatabase::FolderShipRuleRecord> AssetRegistry::ListSourceFolderShipRules(
    std::string_view sourceAlias) const
{
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const SourceEntry* src = FindSourceByAlias(sourceAlias);
    if (!src || !src->HasStore())
        return {};
    return src->Store->ListFolderShipRules();
}

std::vector<std::string> AssetRegistry::ListSourceUnreadableFolderShipRules(std::string_view sourceAlias) const
{
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const SourceEntry* src = FindSourceByAlias(sourceAlias);
    if (!src || !src->HasStore())
        return {};
    return src->Store->ListUnreadableFolderShipRules();
}

bool AssetRegistry::TryFindSourceOf(const std::filesystem::path& path, std::string& outAlias,
                                    std::string& outRelativePath) const
{
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const SourceEntry* src = FindSourceForPath(path);
    if (!src || !AssetPaths::TryMakeCanonicalRelativePath(src->Root, path, outRelativePath))
        return false;
    outAlias = src->Alias;
    return true;
}

std::string AssetRegistry::GetPathInSource(const std::filesystem::path& path) const
{
    std::string alias;
    std::string relativePath;
    if (TryFindSourceOf(path, alias, relativePath))
        return relativePath;
    // A path that is written with the target of a link names a file of the source too.
    const std::optional<std::filesystem::path> resolved = TryResolveIntoSource(path);
    return resolved && TryFindSourceOf(*resolved, alias, relativePath) ? relativePath : std::string();
}

bool AssetRegistry::SetSourceFolderShipRule(std::string_view sourceAlias, const std::string& folder,
                                            const std::string& ship)
{
    return WriteSourceFolderShipRule(sourceAlias, folder, &ship);
}

bool AssetRegistry::ClearSourceFolderShipRule(std::string_view sourceAlias, const std::string& folder)
{
    return WriteSourceFolderShipRule(sourceAlias, folder, nullptr);
}

GUID AssetRegistry::DeriveGuidForSourcePath(std::string_view sourceAlias,
                                            std::string_view relativePath)
{
    if (sourceAlias.empty() || relativePath.empty())
        return GUID::Null();
    return DeriveSourceScopedGuid(BuildRegistryAssetSourceNamespaceGuid(sourceAlias),
                                  sourceAlias, relativePath);
}

// ------------------------------------------------------------------
// GetAssetRoot / GetSourceRoot
// ------------------------------------------------------------------

bool AssetRegistry::IsAssetPathAvailable(const std::filesystem::path& absolutePath) const
{
    // A folder is available too: a folder resolve that misses its preferred source asks here through
    // ResolveRelativeAssetPath.
    if (FileSystem::ContentOrDiskHasEntry(absolutePath))
        return true;
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const auto* guid = FindPathGuidLocked(AssetPath(absolutePath).Key());
    const auto* source = FindSourceForPath(absolutePath);
    return guid && source && source->IsReadOnly;
}

void AssetPathSyntax::WarnRefusedColonPath(const std::filesystem::path& assetPath)
{
    // Job threads resolve paths, so the set is locked. Only a refused path gets here.
    static std::mutex warnedMutex;
    static FlatSet<std::filesystem::path::string_type> warned;
    // Code can build a new bad path each frame: the set and the log stop here.
    constexpr size_t kMostWarnings = 256;
    bool isLast = false;
    {
        std::lock_guard<std::mutex> lock(warnedMutex);
        if (warned.Size() >= kMostWarnings || !warned.Insert(assetPath.native()))
            return;
        isLast = warned.Size() == kMostWarnings;
    }
    Logger::Log::Warning("Asset path '{}' names no file: a ':' is allowed only after a source name, as in "
                         "'editor:UI/theme.css'. Remove the other ':' from the path and from the file or folder name.",
                         PathToUtf8(assetPath));
    if (isLast)
        Logger::Log::Warning("{} asset paths with a wrong ':' are named in the log. Later ones are refused without a message.",
                             kMostWarnings);
}

std::filesystem::path AssetRegistry::ResolveRelativeAssetPath(const std::filesystem::path& relativePath) const
{
    if (relativePath.is_relative() && AssetPathSyntax::WarnIfColonAfterPrefix(relativePath))
        return {};

    // Copy the roots under the lock and probe the filesystem outside it.
    std::vector<std::filesystem::path> roots;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        roots.reserve(m_Sources.size() + 1);
        if (m_ProjectSource)
            roots.push_back(m_ProjectSource->Root);
        for (const auto& source : m_Sources)
        {
            if (source != m_ProjectSource)
                roots.push_back(source->Root);
        }
    }

    for (const std::filesystem::path& root : roots)
    {
        if (root.empty())
            continue;
        std::filesystem::path candidate = (root / relativePath).lexically_normal();
        if (IsAssetPathAvailable(candidate))
            return candidate;
    }
    return {};
}

std::filesystem::path AssetRegistry::GetAssetRoot() const
{
    // Reads m_ProjectSource under shared_lock and copies the path before
    // releasing. Returning by value means the caller's path is independent
    // of the SourceEntry's lifetime — no UAF if the registry is shut down
    // or the project source rebinds while the caller still holds the path.
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    return m_ProjectSource ? m_ProjectSource->Root : std::filesystem::path{};
}

std::filesystem::path AssetRegistry::GetSourceRoot(std::string_view sourceAlias) const
{
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const SourceEntry* src = FindSourceByAlias(sourceAlias);
    return src ? src->Root : std::filesystem::path{};
}

std::string AssetRegistry::GetAssetSourceOwnerAlias(const std::filesystem::path& path) const
{
    if (path.empty())
        return {};

    // Lock for the entire ProjectRoot() deref + map lookup.
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const AssetPath normPath = AssetPath::Absolute(
        path.is_relative() ? (ProjectRoot() / path) : path);
    auto ownerIt = m_AssetSourceOwner.find(normPath.Key());
    if (ownerIt == m_AssetSourceOwner.end())
        return {};
    return ownerIt->second;
}

// The first elements of `path`, as many as `root` has: the root as `path` spells it.
static std::filesystem::path RootAsSpelledIn(const std::filesystem::path& path, const std::filesystem::path& root)
{
    size_t count = 0;
    for (const std::filesystem::path& element : root.lexically_normal())
        count += element.empty() ? 0 : 1;
    std::filesystem::path spelled;
    for (const std::filesystem::path& element : path)
    {
        if (count == 0)
            break;
        if (element.empty())
            continue;
        spelled /= element;
        --count;
    }
    return spelled;
}

std::filesystem::path AssetRegistry::GetSourceRootOf(const std::filesystem::path& path) const
{
    if (path.empty())
        return {};

    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const std::filesystem::path absPath = (path.is_relative() ? (ProjectRoot() / path) : path).lexically_normal();
    const std::string pathKey = AssetPath(absPath).Key();
    // An owner whose source is gone gives way to the source that holds the path.
    const SourceEntry* source = nullptr;
    const auto ownerIt = m_AssetSourceOwner.find(pathKey);
    if (ownerIt != m_AssetSourceOwner.end())
        source = FindSourceByAlias(ownerIt->second);
    if (!source)
        source = FindSourceForPath(absPath);
    if (!source)
        return {};
    // The caller can spell the root in other letters, and a containment test is lexical: the root is given as the path
    // spells it.
    if (!PathKeyHasRootPrefix(pathKey, source->RootPrefixKey))
        return source->Root;
    return RootAsSpelledIn(absPath, source->Root);
}

// ------------------------------------------------------------------
// GetIgnoreRulesSnapshot (updated for per-source rules)
// ------------------------------------------------------------------

AssetIgnoreRules AssetRegistry::GetIgnoreRulesSnapshot() const
{
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    // Return the project source's ignore rules for backward compatibility.
    if (m_ProjectSource)
        return m_ProjectSource->IgnoreRules;
    // Fallback: return first source's rules or default.
    if (!m_Sources.empty())
        return m_Sources.front()->IgnoreRules;
    return AssetIgnoreRules{};
}

// ------------------------------------------------------------------
// Convenience Initialize overload
// ------------------------------------------------------------------

bool AssetRegistry::Initialize(const std::filesystem::path& assetRoot,
                               JobSystem::WorkStealingThreadPool* jobSystem,
                               const std::filesystem::path& authoritativeDbFile,
                               const std::filesystem::path& cacheRoot)
{
    // Convenience overload: infrastructure init + register a "project" source.
    if (!Initialize(jobSystem))
        return false;

    // Compute default DB paths for the project source.
    const AssetDatabase::AssetDatabasePaths dbPaths =
        AssetDatabase::GetDefaultPathsForAssetRoot(assetRoot, authoritativeDbFile, cacheRoot);

    AssetSourceDesc projectDesc{};
    projectDesc.Alias = "project";
    projectDesc.Root = assetRoot;
    projectDesc.DerivedIdentity = false;
    projectDesc.AuthoritativeDbFile = dbPaths.authoritativeFile;
    projectDesc.CacheRoot = dbPaths.cacheRoot;
    projectDesc.Priority = 100;

    if (!RegisterSource(projectDesc))
    {
        Logger::Log::Error("AssetRegistry: failed to register project source at '{}'", PathToUtf8(assetRoot));
        return false;
    }

    return true;
}

// Writes the rows that TryGetWholeFileHash refreshed to the cache. A row is skipped when the cache row does not have
// the facts it replaced: a later scan or registration wrote a newer row.
static void WriteRefreshedFingerprintRows(AssetRegistry::SourceEntry& entry)
{
    if (!entry.Cache)
        return;
    for (const AssetRegistry::SourceEntry::RefreshedFingerprintRow& row : entry.RefreshedFingerprintRows)
    {
        AssetDatabase::IAssetDbCache::FileFingerprint current;
        if (entry.Cache->TryGetFileFingerprint(row.Guid, current) && current.valid &&
            FileSystem::FileFacts{current.size, current.mtime, current.fileId} != row.ReplacedFacts)
            continue;
        (void)entry.Cache->UpdateFileFingerprint(row.Guid, row.Facts.WriteTime, row.Facts.Size, row.Fingerprint,
                                                 row.Facts.Id, nullptr);
    }
    entry.RefreshedFingerprintRows.clear();
}

void AssetRegistry::Shutdown()
{
    // Stop the in-flight startup scans, then join them before tearing down.
    // A cancelled scan returns at its next file or chunk boundary instead of
    // hashing and registering the rest of its tree; batches it registered
    // stay registered and are flushed below.
    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        if (!m_Initialized)
            return;

        if (m_AsyncCoordinator)
            m_AsyncCoordinator->CancelScans();

        // Collect all scan futures so we can wait outside the lock.
        std::vector<std::pair<SharedPtr<SourceEntry>, std::future<AssetScanResult>>> scans;
        for (auto& src : m_Sources)
        {
            if (src->StartupScanFuture.valid())
                scans.emplace_back(src, std::move(src->StartupScanFuture));
        }
        writeLock.unlock();

        for (auto& [source, scan] : scans)
            TakeStartupScanResult(*source, std::move(scan));
    }

    // Block A.2: collect SharedPtr<SourceEntry> co-owners so the entries
    // outlive any pinned callers that grabbed them via ProjectSourcePinned()
    // before Shutdown ran. The actual flush + snapshot write happens
    // below — IN-PLACE on each SourceEntry, holding the registry's
    // unique_lock for the duration. This matters because moving store/
    // cache out of the SourceEntry (the previous pattern) would null the
    // UniquePtrs that pinned callers still expect to dereference.
    std::vector<SharedPtr<SourceEntry>> toFlush;
    // Declared before the claims, so each source outlives its claim.
    std::vector<SharedPtr<SourceEntry>> claimedSources;
    std::vector<FlushClaim> claims;

    {
        // One writer per store: shutdown writes each source under its claim, and waits for a background save that
        // holds it. No path waits for a claim while it holds the registry's lock (the tick only tries the claim).
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        for (;;)
        {
            if (!m_Initialized)
                return;
            std::vector<SharedPtr<SourceEntry>> unclaimed;
            for (auto& src : m_Sources)
            {
                if (src->Store && std::find(claimedSources.begin(), claimedSources.end(), src) == claimedSources.end())
                    unclaimed.push_back(src);
            }
            if (unclaimed.empty())
                break;
            writeLock.unlock();
            for (auto& src : unclaimed)
            {
                claims.emplace_back(src->FlushInProgress, src->Alias, "Shutdown");
                claimedSources.push_back(std::move(src));
            }
            writeLock.lock();
        }

        Logger::Log::Info("Shutting down Asset Registry");

        // Capture each source's SharedPtr (co-ownership) so its store +
        // cache survive at least until our in-place flush completes,
        // even if pinned callers are still holding their own SharedPtr.
        for (auto& src : m_Sources)
        {
            if (src->Store)
                toFlush.push_back(src);
        }

        // Flush + write snapshot for each captured source under the same
        // unique_lock. Holding the lock blocks new callers from acquiring
        // shared_lock to call ProjectSourcePinned(), but pinned callers
        // who already returned can keep using their SharedPtr — they go
        // through the cache's own internal mutex, which is independent.
        for (auto& sfPtr : toFlush)
        {
            auto& entry = *sfPtr;
            WriteRefreshedFingerprintRows(entry);
            // Read-only mounts skip persistent writes (no flush, no snapshot).
            const bool dirty = entry.StoreDirty.load(std::memory_order_relaxed);
            const bool writes = dirty && entry.Store && !entry.DbFile.empty() && !entry.IsReadOnly;
            if (writes)
                SaveSourceStoreAtClose(entry, "shutdown");

            // Shutdown skips the snapshot write when a snapshot loaded, the store is clean,
            // the cache did not change since load, and the store holds every file that the
            // snapshot names. The snapshot of an incomplete scan names no folder, and
            // each start walks the whole tree until a later snapshot does. A source without
            // subfolders has no such list either, so it writes its snapshot at each close.
            const bool snapshotCanSkip =
                !entry.SnapshotByPath.empty() &&
                !entry.SnapshotDirMtimeByPath.empty() &&
                !dirty &&
                !entry.SnapshotGainedWholeFileHashes &&
                !entry.SnapshotNamesFilesTheStoreLacks &&
                entry.Cache &&
                entry.Cache->GetMutationCount() == entry.SnapshotLoadTimeMutationCount;

            if (!snapshotCanSkip &&
                entry.Cache && entry.Store && !entry.CacheDbFile.empty() && !entry.IsReadOnly)
            {
                const std::filesystem::path snapshotFile = SourceSnapshotFilePath(entry.CacheDbFile);

                // F.1: fine-grained timing — find which sub-step of the
                // snapshot write dominates 50K shutdown (Phase C measured
                // 731ms total). Logs at Info for the bench to pick up.
                using fclock = std::chrono::high_resolution_clock;
                using fmsd = std::chrono::duration<double, std::milli>;
                const auto fT0 = fclock::now();

                std::vector<AssetDatabase::AssetSourceSnapshotRecord> records;
                const auto assetRecords = entry.Store->EnumerateAssets();
                records.reserve(assetRecords.size());
                // F.2: batch SQLite fingerprint lookup. Per-record
                // TryGetFileFingerprint cost ~17μs of prepare/finalize
                // overhead; at 50K records that was 854ms of shutdown.
                // Single SELECT + in-memory map is ~50ms for the same
                // data.
                const auto fingerprintMap = entry.Cache->EnumerateAllFingerprints();
                const auto fT1 = fclock::now();

                // Fingerprints are joined to store rows by GUID first, then
                // by path. The path fallback covers identity churn: when two
                // racing first-registrations of one path minted different
                // GUIDs, the surviving store row and the cache's fingerprint
                // row can disagree on GUID while still describing the same
                // file — and the snapshot itself is path-keyed, so a
                // path-matched fingerprint is exactly as trustworthy (the
                // stat-confirm contract re-validates it on load either way).
                std::unordered_map<std::string_view, const AssetDatabase::IAssetDbCache::FileFingerprint*>
                    fingerprintByPath;
                fingerprintByPath.reserve(fingerprintMap.size());
                for (const auto& [fpGuid, fp] : fingerprintMap)
                {
                    if (fp.valid && !fp.path.empty())
                        fingerprintByPath.emplace(fp.path, &fp);
                }

                for (const auto& ar : assetRecords)
                {
                    if (ar.guid.IsNull() || ar.path.empty())
                        continue;
                    const AssetDatabase::IAssetDbCache::FileFingerprint* fpPtr = nullptr;
                    if (auto fpIt = fingerprintMap.find(ar.guid);
                        fpIt != fingerprintMap.end() && fpIt->second.valid)
                    {
                        fpPtr = &fpIt->second;
                    }
                    else if (auto pathIt = fingerprintByPath.find(ar.path);
                             pathIt != fingerprintByPath.end())
                    {
                        fpPtr = pathIt->second;
                    }
                    if (!fpPtr)
                        continue;
                    const auto& fp = *fpPtr;
                    AssetDatabase::AssetSourceSnapshotRecord r;
                    r.CanonicalPath = ar.path;
                    r.Mtime = fp.mtime;
                    r.Size = fp.size;
                    r.FileId = fp.fileId;
                    r.Hash = fp.contentHash;
                    r.Guid = ar.guid.ToString();
                    r.TypeId = ar.typeId;
                    if (const auto memo = entry.SnapshotByPath.find(AssetPaths::FoldStorePathKey(ar.path));
                        memo != entry.SnapshotByPath.end())
                        r.WholeFileHash = WholeFileHashForFingerprint(memo->second, fp);
                    records.push_back(std::move(r));
                }
                const auto fT2 = fclock::now();

                // The next scan and reconcile skip a folder whose time is the same as here. A file edited in place
                // leaves that time as it is: the file watchers and the check at the load find that change.
                //
                // A startup scan that was cancelled or that failed did not compare each row with the disk, so the
                // unchanged time of a folder does not prove that its files are still there: that snapshot records no
                // folders, and the next scan walks the whole tree while still skipping the files recorded here.
                std::vector<AssetDatabase::AssetSourceSnapshotDirectory> directories;
                if (!entry.StartupScanIncomplete.load(std::memory_order_relaxed))
                    directories = CollectFolderTimes(entry, records);

                const auto fT3 = fclock::now();
                std::string err;
                const bool saveOk = AssetDatabase::AssetSourceSnapshot::Save(snapshotFile, entry.Root,
                                                              entry.IgnoreRules.Signature(),
                                                              records, directories, &err);
                const auto fT4 = fclock::now();

                if (records.size() >= 1000)
                {
                    Logger::Log::Info(
                        "[F.1 shutdown-prof] alias={} records={} enumerate={:.1f}ms fingerprint-loop={:.1f}ms dir-stats={:.1f}ms binary-save={:.1f}ms",
                        entry.Alias, records.size(),
                        fmsd(fT1 - fT0).count(),
                        fmsd(fT2 - fT1).count(),
                        fmsd(fT3 - fT2).count(),
                        fmsd(fT4 - fT3).count());
                }

                if (!saveOk)
                {
                    Logger::Log::Warning("AssetRegistry: failed to write snapshot for '{}' at '{}': {}",
                                         entry.Alias, PathToUtf8(snapshotFile), err);
                }
                else
                {
                    Logger::Log::Trace("AssetRegistry: wrote snapshot for '{}' ({} records)",
                                       entry.Alias, records.size());
                }
            }
        }
        // The claims cover the writes only.
        claims.clear();

        m_Sources.clear();
        m_ProjectSource.reset();
        m_ProjectHasRedirects.store(false, std::memory_order_relaxed);
        m_OtherSourceHasRedirects.store(false, std::memory_order_relaxed);
        m_Initialized = false;
        m_AsyncCoordinator.reset();
        m_JobSystem = nullptr;
        m_TypeRegistry.Shutdown();
        for (auto& shard : m_AssetShards)
            shard.clear();
        for (auto& shard : m_PathShards)
            shard.clear();
        m_AssetSourceOwner.clear();
        m_MountOverlays.clear();
        m_PathClaims.clear();
        m_AssetsAtBackupNames.clear();
        m_LastPaths.clear();
        m_GuidRemaps.clear();
        m_HasGuidRemaps.store(false, std::memory_order_relaxed);
        m_DependencyParseErrors.clear();
        m_AssetCount.store(0, std::memory_order_relaxed);
        m_MetaValueChanges.fetch_add(1u, std::memory_order_relaxed);
    }
    {
        const auto lock = LockSessionMetaValues();
        m_SessionMetaValues.Clear();
    }
    {
        std::lock_guard<std::mutex> logLock(m_MissingAssetLogMutex);
        m_UnsupportedAssetWarnings.clear();
        m_UnusedTwinWarnings.clear();
    }

    // Drop our co-ownership of the captured entries. If any pinned callers
    // still hold SharedPtrs from ProjectSourcePinned(), the SourceEntry
    // (and its store/cache) survives until they release.
    toFlush.clear();
}

Vector<String> AssetRegistry::GetAssetDatabaseConflicts() const
{
    // Computed on demand from the project source's store. Walks the
    // pinned project source through IAssetStore::GetLoadConflicts —
    // editor-facing diagnostic surface that doesn't need cached state
    // on the registry. JSONL is the only backend that emits conflicts
    // today; other backends return an empty list via the default vtable.
    auto pinned = ProjectSourcePinned();
    if (!pinned || !pinned->Store)
        return {};
    const auto conflicts = pinned->Store->GetLoadConflicts();
    Vector<String> out;
    out.reserve(conflicts.size());
    for (const auto& c : conflicts)
        out.push_back(c);
    return out;
}

void AssetRegistry::SetParserRegistry(ParserRegistry* parserRegistry)
{
    m_ParserRegistry = parserRegistry;
}

AssetType AssetRegistry::ClassifyAssetType(const std::filesystem::path& path) const
{
    if (path.empty())
    {
        return AssetType::Unknown;
    }

    ParserRegistry* parserRegistry = nullptr;
    std::filesystem::path assetRoot;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        parserRegistry = m_ParserRegistry;
        assetRoot = ProjectRoot();
    }

    const AssetPath normPath = AssetPath::Absolute(
        path.is_relative() ? (assetRoot / path) : path);
    return ClassifyNormalizedPath(parserRegistry, normPath);
}

AssetType AssetRegistry::ClassifyNormalizedPath(ParserRegistry* parserRegistry,
                                                const std::filesystem::path& normPath) const
{
    // A parser can sniff the file. A parser that reads several types (the binary parser) gives Unknown, and the
    // extension table names the type.
    if (parserRegistry)
    {
        if (auto parser = parserRegistry->FindParser(normPath))
        {
            if (const AssetType parsed = parser->GetAssetType(); parsed != AssetType::Unknown)
                return parsed;
        }
    }

    // The compound extension, so .humanoidrig.json, .profile.json and .retargetmap.json resolve to their registered
    // types and not to .json.
    return m_TypeRegistry.GetAssetTypeFromExtension(
        GetCompoundExtensionFromPath(PathToUtf8(normPath)));
}

std::optional<AssetIgnoreRules::IgnoredFolder> AssetRegistry::FindIgnoredFolderCached(
    const AssetIgnoreRules& rules, std::string_view canonicalRel, const std::filesystem::path& projectRoot)
{
    const size_t lastSlash = canonicalRel.find_last_of('/');
    const std::string parent(canonicalRel.substr(0, lastSlash == std::string_view::npos ? 0 : lastSlash));
    {
        std::lock_guard<std::mutex> logLock(m_MissingAssetLogMutex);
        const auto cached = m_IgnoredFolderByParent.find(parent);
        if (cached != m_IgnoredFolderByParent.end())
            return cached->second;
    }
    std::optional<AssetIgnoreRules::IgnoredFolder> ignoredFolder = rules.FindIgnoredFolder(canonicalRel, projectRoot);
    std::lock_guard<std::mutex> logLock(m_MissingAssetLogMutex);
    m_IgnoredFolderByParent.emplace(parent, ignoredFolder);
    return ignoredFolder;
}

void AssetRegistry::SaveFileFingerprint(const SourceEntry& source, const GUID& guid, const std::string& canonicalRel,
                                        const std::filesystem::path& path, const FileSystem::FileFacts& facts) const
{
    AssetCore::SnapshotFingerprint last;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        last = LastSessionFingerprintLocked(source, canonicalRel);
    }
    SaveFingerprintToCache(*source.Cache, guid, path, facts, last);
}

void AssetRegistry::WarnUnsupportedAssetOnce(const std::filesystem::path& path,
                                             std::string_view name,
                                             std::string_view extension)
{
    const std::string_view unsupportedAudio = Audio::FindUnsupportedAudioExtensionFormat(extension);
    const std::string_view unsupportedTexture =
        unsupportedAudio.empty() ? FindUnsupportedTextureExtensionFormat(extension) : std::string_view{};
    if (unsupportedAudio.empty() && unsupportedTexture.empty())
        return;

    const std::string key = AssetPath(path).Key();
    {
        std::lock_guard<std::mutex> logLock(m_MissingAssetLogMutex);
        if (!m_UnsupportedAssetWarnings.insert(key).second)
            return;
    }

    if (!unsupportedAudio.empty())
        Logger::Log::Warning("{}", Audio::FormatUnsupportedAudioMessage(name, path, unsupportedAudio));
    else
        Logger::Log::Warning("{}", FormatUnsupportedTextureMessage(name, path, unsupportedTexture));
}

// `used` and `file` have one key and other letters. True when `used` is there as another file than `file`, which can be
// missing.
static bool IsTwinInUse(const AssetPath& used, const AssetPath& file)
{
    return FileSystem::ReadFileFacts(used).has_value() && !FileSystem::IsSameItem(used, file);
}

AssetPath AssetRegistry::FindUsedTwin(const std::filesystem::path& file) const
{
    AssetPath asked;
    AssetPath used;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        asked = AssetPath::Absolute(file.is_relative() ? ProjectRoot() / file : file);
        GUID guid;
        if (const GUID* bound = FindPathGuidLocked(asked.Key()))
        {
            guid = *bound;
        }
        else if (const SourceEntry* source = FindSourceForPath(asked))
        {
            // Where the disk tells letter case apart, the path maps do too. A row and a derived GUID never do.
            std::string relative;
            if (!AssetPaths::TryMakeCanonicalRelativePath(source->Root, asked, relative))
                return {};
            if (source->HasStore())
                guid = source->Store->LookupGuidByPath(relative).value_or(GUID::Null());
            if (guid.IsNull() && source->DerivedIdentity)
                guid = DeriveSourceScopedGuid(source->NamespaceGuid, source->Alias, relative);
        }
        const AssetMetadata* asset = FindAssetLocked(guid);
        if (!asset || asset->Path.OnDisk().native() == asked.OnDisk().native())
            return {};
        // A renamed asset keeps the GUID that its old name derives.
        if (AssetPaths::FoldStorePathKey(asset->Path.Shown()) != AssetPaths::FoldStorePathKey(asked.Shown()))
            return {};
        used = asset->Path;
    }
    return IsTwinInUse(used, asked) ? used : AssetPath();
}

bool AssetRegistry::RefuseUnusedTwin(const std::filesystem::path& file)
{
    const AssetPath asked = AssetPath::Absolute(file.is_relative() ? GetAssetRoot() / file : file);
    const AssetPath used = FindUsedTwin(asked);
    if (used.empty() || !FileSystem::ReadFileFacts(asked))
        return false;
    WarnUnusedTwinOnce(asked, used);
    return true;
}

void AssetRegistry::WarnUnusedTwinOnce(const AssetPath& unused, const AssetPath& used)
{
    {
        std::lock_guard<std::mutex> logLock(m_MissingAssetLogMutex);
        if (!m_UnusedTwinWarnings.insert(unused.Shown() + '|' + used.Shown()).second)
            return;
    }
    Logger::Log::Warning("'{}' is not used as an asset, because the project uses '{}'. The two differ only in letters "
                         "that count as the same, such as 'a' and 'A' or 'ß' and 'ss'. Give '{}' another name to use "
                         "both files.",
                         unused.Shown(), used.Shown(), PathToUtf8(unused.OnDisk().filename()));
}

// The GUID of the row of a file that is there. The row that went when the file was away comes back: version control
// removes a file, and can write it again some seconds later.
static std::optional<GUID> FindRowOfFile(AssetRegistry::SourceEntry& source, const std::string& canonicalRel)
{
    if (const std::optional<GUID> row = source.Store->LookupGuidByPath(canonicalRel))
        return row;
    const std::optional<GUID> restored = source.Store->RestoreRemovedAsset(canonicalRel);
    if (restored)
        source.StoreDirty.store(true, std::memory_order_relaxed);
    return restored;
}

// Gives `row` the path `rel`, unless the row keeps its own.
static void SetRowPath(AssetDatabase::AssetRecord& row, const std::string& rel)
{
    if (!AssetPaths::RowKeepsItsPath(row.path, rel))
        row.path = rel;
}

bool AssetRegistry::RegisterAsset(const std::filesystem::path& path)
{
    // GetAssetRoot() takes a brief shared_lock + returns a copy, so the
    // path is safe to use without holding the registry lock.
    const std::filesystem::path projectRoot = GetAssetRoot();
    AssetPath normPath = AssetPath::Absolute(path.is_relative() ? (projectRoot / path) : path);
    const std::string normKey = normPath.Key();

    // Fast path: if the asset is already registered at this path, skip all
    // filesystem syscalls (exists/is_directory/canonical-relative/mtime/hash)
    // and the full idempotent-update flow. Callers routinely re-register
    // known assets (during drag-drop, thumbnail preview, file-watcher events)
    // where this repeats per-call work that's a no-op in practice. In Debug
    // builds the filesystem syscalls alone dominate RegisterAsset latency.
    //
    // Edge cases where the slow path still matters (asset previously missing,
    // type changed, store/cache out of sync) are now handled when the file
    // watcher or explicit invalidation signals the change.
    bool hasOtherLetters = false;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        if (const GUID* bound = FindPathGuidLocked(normKey))
        {
            const AssetMetadata* asset = FindAssetLocked(*bound);
            if (!asset || asset->Path.OnDisk().native() == normPath.OnDisk().native())
                return true;
            hasOtherLetters = true;
        }
        // F.1: reject mutations to immutable sources (e.g. Package mounts).
        // Trace (not Warning) — RegisterAsset is called speculatively by
        // probe-style code (drag-drop hover, "is this path an asset?"
        // lookups, file-watcher fan-out). A user-visible warning per probe
        // would flood the log; a Trace lets investigators find it without
        // cluttering normal sessions.
        if (const SourceEntry* src = FindSourceForPath(normPath); src && src->IsImmutable)
        {
            Logger::Log::Trace("AssetRegistry::RegisterAsset: source '{}' is immutable; "
                               "rejecting registration of '{}'",
                               src->Alias, PathToUtf8(normPath));
            return false;
        }
    }

    if (hasOtherLetters)
        return !RefuseUnusedTwin(normPath);

    // The file calls take the extended form past the 260 characters of a plain Windows path.
    std::filesystem::path extendedPath;
    const std::filesystem::path& systemPath = FileSystem::SystemPathOf(normPath, extendedPath);
    if (!std::filesystem::exists(systemPath))
    {
        // Episodic: renderers and retry loops re-probe the same missing path
        // every frame; the first miss is the actionable ERROR, repeats are
        // noise. The episode clears when the file appears (below).
        std::lock_guard<std::mutex> logLock(m_MissingAssetLogMutex);
        if (m_MissingAssetLogEpisodes.insert(normKey).second)
        {
            Logger::Log::Error("Asset file does not exist: {} (repeat misses "
                               "for this path are suppressed until it appears)",
                               PathToUtf8(normPath));
        }
        return false;
    }

    // Recovery transition: the path sat in a missing-file episode and just
    // appeared — close the episode so a later disappearance logs again.
    {
        std::lock_guard<std::mutex> logLock(m_MissingAssetLogMutex);
        if (m_MissingAssetLogEpisodes.erase(normKey) > 0)
        {
            Logger::Log::Info("Asset file appeared: {} (missing-file episode cleared)",
                              PathToUtf8(normPath));
        }
    }

    // A path that reaches a source root through a symbolic link registers under
    // its resolved spelling, so both spellings name one asset.
    if (const std::optional<std::filesystem::path> resolved = TryResolveIntoSource(normPath))
        return RegisterAsset(*resolved);
    // The caller can have other letters than the disk. The row, the name and the store take those of the disk.
    normPath = normPath.WithNameOnDisk();

    // Directories are not assets; skip to avoid file_size() and other file-only operations.
    if (std::filesystem::is_directory(systemPath))
    {
        Logger::Log::Trace("Skipping directory (not an asset): {}", PathToUtf8(normPath));
        return false;
    }

    // Skip ignored assets (derived/tool/build folders, etc.) to avoid polluting the project database.
    // Only apply ignore rules for assets that live under the configured project asset root.
    {
        std::string canonicalRel;
        if (AssetPaths::TryMakeCanonicalRelativePath(projectRoot, normPath, canonicalRel) && !canonicalRel.empty())
        {
            AssetIgnoreRules rules;
            {
                std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
                rules = ProjectIgnoreRules();
            }
            const std::optional<AssetIgnoreRules::IgnoredFolder> ignoredFolder =
                FindIgnoredFolderCached(rules, canonicalRel, projectRoot);
            if (ignoredFolder)
            {
                // A user sees the folder on disk, so the first skipped file says why.
                const std::string folder = PathToUtf8(ignoredFolder->Folder);
                std::lock_guard<std::mutex> logLock(m_MissingAssetLogMutex);
                if (m_IgnoredFolderWarnings.insert(folder).second)
                    Logger::Log::Warning("Files in {} are not registered as assets: {}. Rename or move the folder "
                                         "to register them.",
                                         folder, ignoredFolder->Reason);
                return false;
            }
            if (rules.ShouldIgnoreCanonicalRelativePath(canonicalRel))
            {
                Logger::Log::Trace("Skipping ignored asset file: {}", PathToUtf8(normPath));
                return false;
            }
        }
    }

    if (RefuseUnusedTwin(normPath))
        return false;

    // Check if already registered
    if (IsAssetRegistered(normPath))
    {
        // Idempotent update: ensure store/cache are kept in sync (e.g. asset was previously missing
        // and reappeared, or type/extension changed).
        const GUID existingGuid = GetAssetGUID(normPath);
        (void)TryUpdateFilesystemMetadata(normPath);

        // Only persist assets that live under the configured asset root (project assets).
        // Mounted editor assets are tracked in-memory only to avoid polluting the project database.
        std::string canonicalRel;
        const bool persistent = AssetPaths::TryMakeCanonicalRelativePath(projectRoot, normPath, canonicalRel);
        if (!persistent)
        {
            // Best-effort: ensure the non-persistent store/cache sees this record when configured.
            SourceEntry* npSrc = nullptr;
            AssetDatabase::IAssetStore* npStore = nullptr;
            AssetDatabase::IAssetDbCache* npCache = nullptr;
            {
                std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
                npSrc = FindSourceForPath(normPath);
                if (npSrc && npSrc != m_ProjectSource.get() && npSrc->HasStore())
                {
                    npStore = npSrc->Store.get();
                    npCache = npSrc->Cache.get();
                }
                else
                {
                    npSrc = nullptr;
                }
            }
            if (npStore)
            {
                std::string sourceCanonicalRel;
                if (TryMakeRowPath(*npSrc, normPath, sourceCanonicalRel))
                {
                    AssetMetadata md{};
                    if (TryGetAssetMetadata(existingGuid, md))
                    {
                        AssetDatabase::AssetObservation obs{};
                        obs.guid = existingGuid;
                        obs.path = sourceCanonicalRel;
                        obs.type = md.Type;
                        obs.typeId = md.TypeId;

                        // Skip the dirty-mark when nothing actually changed.
                        AssetDatabase::AssetRecord rec{};
                        if (npStore->MergeObservation(obs, rec, nullptr) ==
                            AssetDatabase::StoreMergeResult::Changed)
                        {
                            npSrc->StoreDirty.store(true, std::memory_order_relaxed);
                            if (npCache)
                            {
                                (void)npCache->UpsertAsset(rec, nullptr);
                            }
                        }
                        if (const std::optional<FileSystem::FileFacts> onDisk =
                                npCache ? FileSystem::ReadFileFacts(normPath) : std::nullopt)
                            SaveFileFingerprint(*npSrc, existingGuid, sourceCanonicalRel, normPath, *onDisk);
                    }
                }
            }

            Logger::Log::Trace("Asset already registered (non-persistent): {}", PathToUtf8(normPath));
            return true;
        }

        // canonicalRel already computed above when persistent==true.
        //
        // Block A.2/A.3 audit follow-up: pin the project source for the
        // duration of this idempotent-update block. Previously this code
        // called ProjectStore()/ProjectCache() without any lock — those raw
        // accessors deref m_ProjectSource and have an implicit "caller holds
        // the registry lock" contract. Pinning replaces the lock-based
        // lifetime guarantee with the SharedPtr's refcount; the store and
        // cache have their own internal mutexes for concurrent operations.
        SharedPtr<SourceEntry> pinned = ProjectSourcePinned();
        AssetDatabase::AssetRecord rec{};
        AssetDatabase::IAssetStore* pinnedStore = pinned ? pinned->Store.get() : nullptr;
        AssetDatabase::IAssetDbCache* pinnedCache = pinned ? pinned->Cache.get() : nullptr;

        if (pinnedStore)
        {
            AssetDatabase::AssetObservation obs{};
            obs.guid = existingGuid;
            obs.path = canonicalRel;
            // typeId left empty: the store derives it from the type it accepts,
            // so the two can't disagree.
            obs.type = ClassifyAssetType(normPath);

            // Only mark dirty if something actually changed. Without this, every
            // re-registration (file watcher events, repeated RegisterAsset calls
            // during previews/thumbnails) marks the store dirty and triggers an
            // O(N) flush on the throttle interval — even though no user data
            // changed.
            if (pinnedStore->MergeObservation(obs, rec, nullptr) == AssetDatabase::StoreMergeResult::Changed)
            {
                pinned->StoreDirty.store(true, std::memory_order_relaxed);
            }
        }

        if (pinnedCache)
        {
            (void)pinnedCache->UpsertAsset(rec, nullptr);

            if (const std::optional<FileSystem::FileFacts> onDisk = FileSystem::ReadFileFacts(normPath))
            {
                SaveFileFingerprint(*pinned, existingGuid, canonicalRel, normPath, *onDisk);
            }
        }

        Logger::Log::Trace("Asset already registered: {}", PathToUtf8(normPath));
        return true;
    }

    SourceEntry* npSrc = nullptr;
    AssetDatabase::IAssetStore* npStore = nullptr;
    AssetDatabase::IAssetDbCache* npCache = nullptr;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        npSrc = FindSourceForPath(normPath);
        if (npSrc && npSrc != m_ProjectSource.get() && npSrc->HasStore())
        {
            npStore = npSrc->Store.get();
            npCache = npSrc->Cache.get();
        }
        else
        {
            npSrc = nullptr;
        }
    }

    AssetMetadata metadata;
    SetPathOfRow(metadata, normPath);

    // Classify asset type (parser sniffing when available, otherwise extension mapping).
    metadata.Type = ClassifyAssetType(normPath);
    metadata.TypeId = AssetTypeToString(metadata.Type);

    metadata.LastModified = std::filesystem::last_write_time(systemPath);
    metadata.FileSize = std::filesystem::file_size(systemPath);
    if (metadata.Type == AssetType::Unknown)
        WarnUnsupportedAssetOnce(normPath, metadata.Name, metadata.Extension);

    // Resolve or create the GUID from the authoritative store / derived path id.
    std::string canonicalRel;
    const bool persistent = AssetPaths::TryMakeCanonicalRelativePath(projectRoot, normPath, canonicalRel);

    GUID guid = GUID::Null();
    AssetDatabase::AssetRecord rec{};

    std::string nonPersistentKey;
    GUID nonPersistentNs = GUID::Null();
    std::string nonPersistentCanonicalRel;
    // SEAM 4: true when the owning source is a MUTABLE stored-identity mount
    // (extracted package) — identity then comes from its store with a derived
    // fallback, instead of the derived-source key below.
    bool storedMutableOwner = false;
    const bool haveNonPersistentKey = [&]() {
        if (persistent)
            return false;
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        if (TryBuildSourceScopedKeyForPath(normPath, nonPersistentKey, nonPersistentNs, &nonPersistentCanonicalRel))
            return true;
        if (npSrc && !npSrc->DerivedIdentity && !npSrc->IsImmutable && !npSrc->IsReadOnly)
            storedMutableOwner =
                AssetPaths::TryMakeCanonicalRelativePath(npSrc->Root, normPath, nonPersistentCanonicalRel);
        return false;
    }();

    // Pin the project source for the entire persistent-write block. Without
    // this pin, ProjectStore() / ProjectCache() return raw pointers that race
    // a concurrent Shutdown — Shutdown's m_ProjectSource.reset() can null
    // the SourceEntry while we're mid-call into store/cache, dereferencing a
    // dangling mutex. Pinning bumps the SourceEntry's refcount so the
    // store/cache UniquePtrs (and their mutexes) stay alive for the scope.
    SharedPtr<SourceEntry> pinnedSource;
    AssetDatabase::IAssetStore* pinnedStore = nullptr;
    AssetDatabase::IAssetDbCache* pinnedCache = nullptr;
    if (persistent)
    {
        pinnedSource = ProjectSourcePinned();
        if (pinnedSource)
        {
            pinnedStore = pinnedSource->Store.get();
            pinnedCache = pinnedSource->Cache.get();
        }
    }

    // Persistent (project) assets: use authoritative store to preserve identity.
    if (persistent && pinnedStore && !canonicalRel.empty())
        guid = FindRowOfFile(*pinnedSource, canonicalRel).value_or(GUID::Null());

    bool guidWasMinted = false;
    if (guid.IsNull())
    {
        if (persistent)
        {
            // Derived-identity project source: the GUID is a deterministic
            // function of the canonical path, not a random mint, so it
            // reproduces the same GUID on every machine with no DB. Runs for the
            // project source (DerivedIdentity=true); the package mount is
            // DerivedIdentity=false and resolves stored GUIDs from the manifest.
            GUID derived = GUID::Null();
            if (pinnedSource && pinnedSource->DerivedIdentity && !canonicalRel.empty())
            {
                derived = DeriveSourceScopedGuid(pinnedSource->NamespaceGuid,
                                                 pinnedSource->Alias, canonicalRel);
            }
            guidWasMinted = derived.IsNull();
            guid = derived.IsNull() ? GUID::Generate() : derived;
        }
        else
        {
            // Non-persistent (mounted) assets: deterministically derive identity from a stable root-relative key.
            if (haveNonPersistentKey && !nonPersistentNs.IsNull() && !nonPersistentKey.empty())
            {
                guid = GUID::Derive(nonPersistentNs, nonPersistentKey);
            }
            else if (storedMutableOwner && npStore)
            {
                // SEAM 4 mutable stored-identity source (extracted package):
                // adopt the store row's GUID when the path is published or
                // previously persisted; otherwise mint the deterministic
                // derived fallback (decision table in PackageMounts.h).
                if (auto g = npStore->LookupGuidByPath(nonPersistentCanonicalRel); g && !g->IsNull())
                    guid = *g;
                else
                    guid = MintStoredSourceFallbackGuid(*npSrc, nonPersistentCanonicalRel);
            }
            else
            {
                // Fallback: still register in-memory, but do not persist outside-root assets.
                guid = GUID::Generate();
                guidWasMinted = true;
            }
        }
    }

    metadata.Guid = guid;

    // S10 atomic claim: a randomly-minted GUID is arbitrated through the
    // claim table BEFORE any store/cache write. Racing first registrations
    // of this path (the startup scan's GetOrCreateAssetGUID staging, another
    // RegisterAsset) converge on one winner here, so the store only ever
    // sees a single GUID per path and its last-writer-wins arbitration never
    // drops a row the maps still reference — the dual-mint window behind the
    // PinnedSource flake family.
    if (guidWasMinted)
    {
        std::unique_lock<std::shared_mutex> claimLock(m_RegistryMutex);
        if (!m_Initialized)
            return false;
        const GUID winner = ClaimPathGuidLocked(normKey, guid);
        if (winner != guid)
        {
            guid = winner;
            metadata.Guid = winner;
        }
    }

    AssetDatabase::AssetObservation obs{};
    obs.guid = guid;
    obs.path = canonicalRel;
    obs.type = metadata.Type;
    obs.typeId = metadata.TypeId;

    // Stands in for the merged row where there is no store to merge against;
    // the cache writes below mirror whichever this ends up holding.
    rec.guid = guid;
    rec.path = canonicalRel;
    rec.type = metadata.Type;
    rec.typeId = metadata.TypeId;
    rec.missing = false;

    // The row of an asset that a rename took away from this path; the merge gives the row this path.
    std::string renamedRowPath;
    if (persistent && pinnedStore)
    {
        if (AssetDatabase::AssetRecord row{}; pinnedStore->TryGetAsset(guid, row))
            renamedRowPath = std::move(row.path);

        // Merged, not overwritten: this path reaches a file another registrar
        // may already have classified, and a scan that cannot classify it must
        // not erase that answer. The merged row is what the cache mirrors.
        (void)pinnedStore->MergeObservation(obs, rec, nullptr);
        pinnedSource->StoreDirty.store(true, std::memory_order_relaxed);

        // Write-time identity confirm, mirroring RegisterAssetMetadataBatch's
        // pass-4 re-check: a concurrent registrar of the same path (startup
        // scan batch) can land between the LookupGuidByPath above and this
        // upsert. The store arbitrates path ownership last-writer-wins and
        // drops the loser's row, so re-read the surviving GUID and adopt it —
        // the cache writes below and the map commit must key the row that
        // actually exists in the store.
        if (!pinnedSource->DerivedIdentity && !canonicalRel.empty())
        {
            if (auto winner = pinnedStore->LookupGuidByPath(canonicalRel);
                winner && !winner->IsNull() && *winner != guid)
            {
                guid = *winner;
                metadata.Guid = guid;
                rec.guid = guid;
            }
        }
    }

    if (persistent && pinnedCache)
    {
        (void)pinnedCache->UpsertAsset(rec, nullptr);

        SaveFileFingerprint(*pinnedSource, guid, canonicalRel, normPath,
                            ScannedFileFacts(normPath, static_cast<int64_t>(metadata.FileSize),
                                             FileTimeToInt64(metadata.LastModified)));
    }

    // Optional: persist non-persistent assets into the separate local store/cache (Editor/local), never into the project DB.
    if (!persistent && npStore &&
        ((haveNonPersistentKey && !nonPersistentKey.empty()) || storedMutableOwner) &&
        !nonPersistentCanonicalRel.empty())
    {
        AssetDatabase::AssetObservation npObs = obs;
        npObs.path = nonPersistentCanonicalRel;

        AssetDatabase::AssetRecord nprec{};
        (void)npStore->MergeObservation(npObs, nprec, nullptr);
        npSrc->StoreDirty.store(true, std::memory_order_relaxed);
        if (npCache)
        {
            (void)npCache->UpsertAsset(nprec, nullptr);
            SaveFileFingerprint(*npSrc, guid, nonPersistentCanonicalRel, normPath,
                                ScannedFileFacts(normPath, static_cast<int64_t>(metadata.FileSize),
                                                 FileTimeToInt64(metadata.LastModified)));
        }
    }

    std::vector<MovedGuid> moved;
    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        // A path bound to our GUID, or to a GUID that the remaps lead to from ours,
        // is an idempotent re-register. Any other binding is a rebind (relink or
        // reconcile) that landed while we resolved: the maps converge on our GUID.
        if (const GUID* existingBinding = FindPathGuidLocked(normKey))
        {
            m_PathClaims.erase(normKey);
            if (*existingBinding == metadata.Guid || ChaseSessionAliasLocked(metadata.Guid) == *existingBinding)
                return true;
            ptrdiff_t occupancyDelta = 0;
            const GUID staleGuid = *existingBinding;
            if (const AssetMetadata* stale = FindAssetLocked(staleGuid);
                stale && stale->Path == normPath)
            {
                UnindexResidentGuidLocked(staleGuid);
                if (EraseAssetEntryLocked(staleGuid))
                    --occupancyDelta;
            }
            if (AssetShard(metadata.Guid).insert_or_assign(metadata.Guid, metadata).second)
                ++occupancyDelta;
            BindPathLocked(normKey, metadata.Guid);
            IndexResidentGuidLocked(metadata.Guid, normPath);
            ApplyAssetCountDelta(occupancyDelta);
            RetireStaleAliasesOnRegistrationLocked(metadata.Guid);
            return true;
        }

        // Derive-collision guard (DerivedIdentity sources only). Under derived
        // identity the GUID is a hash of the path, so an occupied GUID for a
        // DISTINCT canonical path means one of two things. A file re-created at
        // a path whose derived GUID rode along with an earlier rename is the
        // benign shape — healed below by migrating the renamed asset onto its
        // own path-derived GUID. Anything else (two live paths whose canonical
        // forms hash equal) is a hard correctness failure — proceeding would
        // silently overwrite the first's metadata. (The same-path
        // re-registration case is an update and already returned above via the
        // m_PathToGuid hit, so this never fires on a legitimate re-register.)
        // Active for the project source (DerivedIdentity=true).
        //
        // Refuse the genuine collision loudly; never assert here. The condition
        // is data-driven (on-disk state and registration history), and this
        // runs on the file-watcher thread while m_RegistryMutex is held
        // exclusive — a debug abort's modal dialog would park every thread
        // that touches the registry on this lock forever.
        if (persistent && pinnedSource && pinnedSource->DerivedIdentity)
        {
            // Primary probe: a GUID whose only reachability is an S10c alias
            // (the E5 reassign already migrated the renamed asset) is free —
            // this registration shadows the alias, exactly as the alias
            // machinery intends; an alias-chasing lookup would report that
            // shape as occupied and refuse a healthy registration.
            if (const AssetMetadata* existing = FindAssetPrimaryLocked(metadata.Guid);
                existing &&
                !existing->Path.empty() &&
                existing->Path != normPath)
            {
                // Rename-kept identity: a live rename left this GUID on the
                // renamed asset (now at another path), so the path that
                // actually derives it can't register. Migrate that asset onto
                // its own path-derived GUID and continue; the
                // RetireStaleAliasesOnRegistrationLocked below then retires
                // the rename redirect — the path speaks for itself again.
                if (!TryHealRenameKeptIdentityLocked(metadata.Guid, *existing, *pinnedSource,
                                                     projectRoot, renamedRowPath, moved))
                {
                    Logger::Log::Error(
                        "AssetRegistry: derive collision under derived-identity source '{}' — "
                        "distinct paths derive the same GUID {}: existing='{}' new='{}'. "
                        "Asset identity is corrupt; rename one of the files.",
                        pinnedSource->Alias,
                        metadata.Guid.ToString(),
                        PathToUtf8(existing->Path),
                        PathToUtf8(normPath));
                    return false;
                }
            }
        }

        if (AssetShard(metadata.Guid).insert_or_assign(metadata.Guid, metadata).second)
            ApplyAssetCountDelta(1);
        BindPathLocked(normKey, metadata.Guid);
        IndexResidentGuidLocked(metadata.Guid, normPath);
        m_PathClaims.erase(normKey);
        RetireStaleAliasesOnRegistrationLocked(metadata.Guid);
    }

    // E5-symmetric: notify the manager about the heal's remap AFTER the maps
    // are consistent and OUTSIDE the writer lock, so it can atomically re-key
    // its loaded/in-flight maps before anything loads the registrant's GUID.
    if (!moved.empty())
    {
        GuidRemapCallback callback;
        {
            std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
            callback = m_GuidRemapCallback;
        }
        if (callback)
        {
            for (const MovedGuid& asset : moved)
                callback(asset.From, asset.To, asset.Path);
        }
    }

    Logger::Log::Trace("Registered asset: {} ({})", metadata.Name, metadata.Guid.ToString());
    return true;
}

// ------------------------------------------------------------------
// RegisterAsset with explicit source ownership
// ------------------------------------------------------------------

bool AssetRegistry::RegisterAsset(const std::filesystem::path& path, std::string_view preferredSourceAlias)
{
    const std::string normalizedAlias = NormalizeRegistryAssetSourceAlias(preferredSourceAlias);

    // Empty or invalid alias: fall back to the base overload.
    if (normalizedAlias.empty() || !IsValidRegistryAssetSourceAlias(normalizedAlias))
    {
        return RegisterAsset(path);
    }

    if (const std::optional<std::filesystem::path> resolved = TryResolveIntoSource(path))
        return RegisterAsset(*resolved, preferredSourceAlias);

    const std::filesystem::path projectRoot = GetAssetRoot();
    const AssetPath normPath = AssetPath::Absolute(path.is_relative() ? (projectRoot / path) : path);
    const std::string normKey = normPath.Key();

    bool isNewFile = false;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        isNewFile = FindPathGuidLocked(normKey) == nullptr;
    }

    // Ensure the asset is registered (may create it with a project GUID first).
    if (!RegisterAsset(path))
        return false;

    std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);

    // Find the preferred source.
    SourceEntry* src = FindSourceByAlias(normalizedAlias);
    if (!src)
    {
        // Unknown source -- just record ownership with current GUID.
        m_AssetSourceOwner[normKey] = normalizedAlias;
        if (const GUID* boundForOwner = FindPathGuidLocked(normKey))
            MoveResidentGuidToOwnerLocked(*boundForOwner, normalizedAlias);
        return true;
    }

    // For stored-identity sources (e.g. "project"), keep the current GUID and
    // just record ownership.
    if (!src->DerivedIdentity)
    {
        m_AssetSourceOwner[normKey] = normalizedAlias;
        if (const GUID* boundForOwner = FindPathGuidLocked(normKey))
            MoveResidentGuidToOwnerLocked(*boundForOwner, normalizedAlias);
        return true;
    }

    // Derived-identity source: compute the deterministic GUID.
    std::string canonicalRel;
    if (!AssetPaths::TryMakeCanonicalRelativePath(src->Root, normPath, canonicalRel))
    {
        // Path not under this source's root -- keep current GUID.
        m_AssetSourceOwner[normKey] = normalizedAlias;
        if (const GUID* boundForOwner = FindPathGuidLocked(normKey))
            MoveResidentGuidToOwnerLocked(*boundForOwner, normalizedAlias);
        return true;
    }

    const std::string key = BuildRegistrySourceScopedKey(normalizedAlias, canonicalRel);
    if (key.empty() || src->NamespaceGuid.IsNull())
    {
        m_AssetSourceOwner[normKey] = normalizedAlias;
        if (const GUID* boundForOwner = FindPathGuidLocked(normKey))
            MoveResidentGuidToOwnerLocked(*boundForOwner, normalizedAlias);
        return true;
    }

    const GUID derivedGuid = GUID::Derive(src->NamespaceGuid, key);
    GUID remapOld = GUID::Null();

    if (const GUID* boundGuid = FindPathGuidLocked(normKey))
    {
        const GUID existingGuid = *boundGuid;

        // A new file has the GUID of its row, which a rename in another session or on another machine kept. Only a claim
        // of a registered asset moves it to the derived GUID.
        const bool isGuidOfRow =
            isNewFile && src->HasStore() && src->Store->LookupGuidByPath(canonicalRel) == existingGuid;
        if (existingGuid == derivedGuid || isGuidOfRow)
        {
            m_AssetSourceOwner[normKey] = normalizedAlias;
            MoveResidentGuidToOwnerLocked(existingGuid, normalizedAlias);
            return true;
        }

        // Remap: the asset was registered under a different GUID (typically the
        // project's stored identity).  Move the metadata to the derived GUID so
        // every downstream consumer (loaded-asset cache, UIHotReload bindings,
        // file-watcher events) agrees on a single stable identity.
        if (const AssetMetadata* existingMd = FindAssetLocked(existingGuid))
        {
            AssetMetadata md = *existingMd;
            md.Guid = derivedGuid;
            ptrdiff_t occupancyDelta = 0;
            UnindexResidentGuidLocked(existingGuid);
            if (EraseAssetEntryLocked(existingGuid))
                --occupancyDelta;
            ErasePathMappingLocked(normKey);
            if (AssetShard(derivedGuid).insert_or_assign(derivedGuid, md).second)
                ++occupancyDelta;
            ApplyAssetCountDelta(occupancyDelta);
            BindPathLocked(normKey, derivedGuid);
            // S10c: record the alias in the SAME writer section as the map
            // rewrite, so a caller holding the pre-remap GUID never observes
            // an unresolvable window (the overlapping-source load-null race).
            // Drop any inverse alias first — alternating re-claims between
            // two overlapping sources must not form a lookup cycle.
            m_GuidRemaps.erase(derivedGuid);
            m_GuidRemaps[existingGuid] = derivedGuid;
            SetRedirectFlag(m_HasGuidRemaps, true);

            // Persist into the source's local store / cache if configured.
            if (src->HasStore())
            {
                AssetDatabase::AssetRecord rec{};
                rec.guid = derivedGuid;
                rec.path = canonicalRel;
                rec.type = md.Type;
                rec.typeId = md.TypeId;
                rec.missing = false;
                (void)src->Store->UpsertAsset(rec, nullptr);
                src->StoreDirty.store(true, std::memory_order_relaxed);
                if (src->Cache)
                {
                    (void)src->Cache->UpsertAsset(rec, nullptr);
                }
                // The new row took the path from the row of the old GUID, which has the import settings.
                if (DrainDisplacedIdentities(*src) > 0)
                    SetRedirectFlag(RedirectFlagOf(*src), true);
            }

            Logger::Log::Info(
                "AssetRegistry: reassigned '{}' from {} to derived {} (source '{}')",
                PathToUtf8(normPath),
                existingGuid.ToString(),
                derivedGuid.ToString(),
                normalizedAlias);
            remapOld = existingGuid;
        }
    }

    m_AssetSourceOwner[normKey] = normalizedAlias;
    if (const GUID* boundForOwner = FindPathGuidLocked(normKey))
        MoveResidentGuidToOwnerLocked(*boundForOwner, normalizedAlias);

    // E5: notify the manager AFTER the maps are consistent and OUTSIDE the
    // writer lock, so it can atomically re-key its loaded/in-flight maps.
    if (!remapOld.IsNull())
    {
        writeLock.unlock();
        GuidRemapCallback callback;
        {
            std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
            callback = m_GuidRemapCallback;
        }
        if (callback)
        {
            callback(remapOld, derivedGuid, normPath);
        }
    }
    return true;
}

AssetRegistry::LockedRef<AssetDatabase::IAssetStore>
AssetRegistry::ProjectStoreLocked() const
{
    std::shared_lock<std::shared_mutex> lock(m_RegistryMutex);
    AssetDatabase::IAssetStore* ptr = m_ProjectSource ? m_ProjectSource->Store.get() : nullptr;
    return LockedRef<AssetDatabase::IAssetStore>(std::move(lock), ptr);
}

AssetRegistry::LockedRef<AssetDatabase::IAssetDbCache>
AssetRegistry::ProjectCacheLocked() const
{
    std::shared_lock<std::shared_mutex> lock(m_RegistryMutex);
    AssetDatabase::IAssetDbCache* ptr = m_ProjectSource ? m_ProjectSource->Cache.get() : nullptr;
    return LockedRef<AssetDatabase::IAssetDbCache>(std::move(lock), ptr);
}

size_t AssetRegistry::GetSnapshotRecordCount(std::string_view sourceAlias) const
{
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const auto* entry = FindSourceByAlias(sourceAlias);
    if (!entry)
        return 0;
    return entry->SnapshotByPath.size();
}

size_t AssetRegistry::GetLastReconcileHashesReused(std::string_view sourceAlias) const
{
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const auto* entry = FindSourceByAlias(sourceAlias);
    if (!entry)
        return 0;
    return entry->LastReconcileHashesReused;
}

bool AssetRegistry::TryComputeCanonicalRelativePath(const std::filesystem::path& assetRoot,
                                                    const std::filesystem::path& assetPath,
                                                    std::string& outCanonical)
{
    return AssetPaths::TryMakeCanonicalRelativePath(assetRoot, assetPath, outCanonical);
}

std::unordered_map<std::string, AssetRegistry::SnapshotFingerprint>
AssetRegistry::CopySnapshotByPathForRoot(const std::filesystem::path& directory) const
{
    const std::filesystem::path normDir = AssetPaths::NormalizePathForMap(directory);
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    for (const auto& src : m_Sources)
    {
        if (AssetPaths::NormalizePathForMap(src->Root) == normDir && !src->SnapshotByPath.empty())
        {
            // Single copy under shared lock; callers can use it lock-free.
            return src->SnapshotByPath;
        }
    }
    return {};
}

std::unordered_map<std::string, int64_t>
AssetRegistry::CopyDirectoryMtimesByPathForRoot(const std::filesystem::path& directory) const
{
    const std::filesystem::path normDir = AssetPaths::NormalizePathForMap(directory);
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    for (const auto& src : m_Sources)
    {
        if (AssetPaths::NormalizePathForMap(src->Root) == normDir && !src->SnapshotDirMtimeByPath.empty())
        {
            return src->SnapshotDirMtimeByPath;
        }
    }
    return {};
}

Result<GUID, AssetError> AssetRegistry::RegisterAssetByPath(const std::filesystem::path& path)
{
    // Wrapper around the bool RegisterAsset + GUID resolution sequence so
    // callers handle the failure shape via Result instead of having to
    // inspect a bool plus a possibly-null GUID. Used by paste-path / drag-drop /
    // CLI cook flows where the caller wants a single Try-step API.
    if (!RegisterAsset(path))
        return AssetError::MountUnavailable;

    const GUID guid = GetAssetGUID(path);
    if (guid.IsNull())
        return AssetError::Missing;

    return guid;
}

// ------------------------------------------------------------------
// S10 overlay-aware accessors (contracts in AssetRegistry.h).
// ------------------------------------------------------------------

// Chain cap for the session's remap aliases, shared by the chase and the two record lookups.
// Each source over one folder adds at most one hop. The chase logs a chain longer than the cap.
static constexpr int kGuidRemapMaxChase = 4;

const GUID* AssetRegistry::FindPathGuidLocked(std::string_view pathKey) const
{
    // Overlays win path conflicts: a just-published mount's binding shadows
    // any pre-mount binding for the same path, matching the eviction order
    // its drain will commit.
    if (!m_MountOverlays.empty())
    {
        for (const auto& overlay : m_MountOverlays)
        {
            if (auto it = overlay->PathToGuid.find(pathKey); it != overlay->PathToGuid.end())
                return &it->second;
        }
    }
    const PathShardMap& shard = PathShard(pathKey);
    auto it = shard.find(pathKey);
    return (it != shard.end()) ? &it->second : nullptr;
}

const GUID* AssetRegistry::FindGuidAtPathLocked(const std::filesystem::path& path) const
{
    std::array<char, kPathMapKeyBufferSize> buffer;
    // The stack key equals AssetPath(path).Key() for every path that it accepts.
    if (const std::string_view key = AssetPaths::TryWriteNormalPathKey(path, !FileSystem::IsCaseSensitive(), buffer);
        !key.empty())
        return FindPathGuidLocked(key);
    return FindPathGuidLocked(AssetPath(path.is_relative() ? (ProjectRoot() / path) : path).Key());
}

const AssetMetadata* AssetRegistry::FindAssetLocked(const GUID& guid) const
{
    // ChaseSessionAliasLocked's walk, inline: it returns the record of the probe that finds it,
    // so a direct hit costs one probe, and it finds nothing past kGuidRemapMaxChase.
    GUID current = guid;
    for (int depth = 0; depth < kGuidRemapMaxChase; ++depth)
    {
        const AssetShardMap& shard = AssetShard(current);
        if (auto it = shard.find(current); it != shard.end())
            return &it->second;
        for (const auto& overlay : m_MountOverlays)
        {
            if (auto ovIt = overlay->Assets.find(current); ovIt != overlay->Assets.end())
                return &ovIt->second;
        }
        if (m_GuidRemaps.empty())
            return nullptr;
        auto remapIt = m_GuidRemaps.find(current);
        if (remapIt == m_GuidRemaps.end() || remapIt->second == current)
            return nullptr;
        current = remapIt->second;
    }
    return nullptr;
}

GUID AssetRegistry::ChaseSessionAliasLocked(const GUID& guid) const
{
    if (m_GuidRemaps.empty())
        return guid;
    GUID current = guid;
    for (int depth = 0; depth < kGuidRemapMaxChase; ++depth)
    {
        if (FindAssetPrimaryLocked(current))
            return current;
        auto remapIt = m_GuidRemaps.find(current);
        if (remapIt == m_GuidRemaps.end() || remapIt->second == current)
            return current;
        current = remapIt->second;
    }
    // A longer chain stops short of its newest GUID, so a commit can evict that GUID's binding.
    if (const auto remapIt = m_GuidRemaps.find(current);
        !FindAssetPrimaryLocked(current) && remapIt != m_GuidRemaps.end() && remapIt->second != current)
        Logger::Log::Warning("AssetRegistry: the remap chain from {} is longer than {} steps and stops at {}",
                             guid.ToString(), kGuidRemapMaxChase, current.ToString());
    return current;
}

const AssetMetadata* AssetRegistry::FindAssetPrimaryLocked(const GUID& guid) const
{
    const AssetShardMap& shard = AssetShard(guid);
    if (auto it = shard.find(guid); it != shard.end())
        return &it->second;
    for (const auto& overlay : m_MountOverlays)
    {
        if (auto ovIt = overlay->Assets.find(guid); ovIt != overlay->Assets.end())
            return &ovIt->second;
    }
    return nullptr;
}

AssetMetadata* AssetRegistry::FindAssetMutableLocked(const GUID& guid)
{
    // The walk of FindAssetLocked, for a record that the caller can change.
    GUID current = guid;
    for (int depth = 0; depth < kGuidRemapMaxChase; ++depth)
    {
        AssetShardMap& shard = AssetShard(current);
        if (auto it = shard.find(current); it != shard.end())
            return &it->second;
        for (const auto& overlay : m_MountOverlays)
        {
            if (auto ovIt = overlay->Assets.find(current); ovIt != overlay->Assets.end())
                return &ovIt->second;
        }
        if (m_GuidRemaps.empty())
            return nullptr;
        auto remapIt = m_GuidRemaps.find(current);
        if (remapIt == m_GuidRemaps.end() || remapIt->second == current)
            return nullptr;
        current = remapIt->second;
    }
    return nullptr;
}

void AssetRegistry::BindPathLocked(const std::string& pathKey, const GUID& guid)
{
    GUID& bound = PathShard(pathKey)[pathKey];
    if (bound == guid)
        return;
    bound = guid;
    m_MetaValueChanges.fetch_add(1u, std::memory_order_relaxed);
}

bool AssetRegistry::ErasePathMappingLocked(std::string_view pathKey)
{
    m_AssetsAtBackupNames.erase(pathKey);
    // Erase from every layer: a conflicted path can be bound in an overlay
    // AND (shadowed) in the global map; unregistering it must not let the
    // shadowed binding resurface.
    bool erased = false;
    for (const auto& overlay : m_MountOverlays)
    {
        if (auto it = overlay->PathToGuid.find(pathKey); it != overlay->PathToGuid.end())
        {
            overlay->PathToGuid.erase(it);
            erased = true;
        }
    }
    PathShardMap& shard = PathShard(pathKey);
    if (auto it = shard.find(pathKey); it != shard.end())
    {
        shard.erase(it);
        erased = true;
    }
    return erased;
}

bool AssetRegistry::EraseAssetEntryLocked(const GUID& guid)
{
    bool erased = AssetShard(guid).erase(guid) > 0;
    for (auto overlay = m_MountOverlays.begin(); !erased && overlay != m_MountOverlays.end(); ++overlay)
        erased = (*overlay)->Assets.erase(guid) > 0;
    // A rebind or a remap erases one record and inserts another, so the asset count can stay the same.
    if (erased)
        m_MetaValueChanges.fetch_add(1u, std::memory_order_relaxed);
    return erased;
}

GUID AssetRegistry::ClaimPathGuidLocked(const std::string& pathKey, const GUID& candidate)
{
    if (const GUID* registered = FindPathGuidLocked(pathKey))
        return *registered;
    if (auto it = m_PathClaims.find(pathKey); it != m_PathClaims.end())
        return it->second;
    m_PathClaims.emplace(pathKey, candidate);
    return candidate;
}

void AssetRegistry::DiscardOverlayForAliasLocked(std::string_view alias)
{
    std::erase_if(m_MountOverlays, [&](const UniquePtr<MountOverlay>& overlay)
                  {
                      if (overlay->SourceAlias != alias)
                          return false;
                      // S12: dropped overlay records leave the counted union.
                      ApplyAssetCountDelta(-static_cast<ptrdiff_t>(overlay->Assets.size()));
                      return true;
                  });
}

// ------------------------------------------------------------------
// S11 per-source resident-GUID index (contracts in AssetRegistry.h).
// ------------------------------------------------------------------

void AssetRegistry::IndexResidentGuidLocked(const GUID& guid, const AssetPath& path)
{
    // Attribution mirrors the eviction rule exactly: an explicit owner alias
    // wins; otherwise the highest-priority source whose root contains the
    // path. Records outside every source (and ownerless) are not indexed —
    // no unmount ever targeted them.
    SourceEntry* attributed = nullptr;
    auto ownerIt = m_AssetSourceOwner.find(path.Key());
    if (ownerIt != m_AssetSourceOwner.end())
        attributed = FindSourceByAlias(ownerIt->second);
    else
        attributed = FindSourceForPath(path);
    if (attributed)
        attributed->ResidentGuids.insert(guid);
}

void AssetRegistry::UnindexResidentGuidLocked(const GUID& guid)
{
    // Search the (few) sources' sets directly instead of re-deriving
    // attribution: a source mounted/unmounted or an owner recorded between
    // insert and erase would otherwise strand a stale membership.
    for (const auto& src : m_Sources)
    {
        if (src->ResidentGuids.erase(guid) > 0)
            return;
    }
}

void AssetRegistry::MoveResidentGuidToOwnerLocked(const GUID& guid, std::string_view ownerAlias)
{
    UnindexResidentGuidLocked(guid);
    if (SourceEntry* owner = FindSourceByAlias(ownerAlias))
        owner->ResidentGuids.insert(guid);
}

AssetRegistry::DrainStats AssetRegistry::EvictSourceRecordsPaced(FastHashSet<GUID>&& guids,
                                                                 std::string_view overlaySkipAlias)
{
    DrainStats stats;
    if (guids.empty())
        return stats;

    constexpr auto kEvictSectionBudget = std::chrono::microseconds(300);

    auto it = guids.begin();
    for (;;)
    {
        {
            std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
            if (!m_Initialized)
                return stats; // Shutdown cleared the maps wholesale.

            // Re-find the skip overlay each section (drains/discards move it).
            const MountOverlay* skipOverlay = nullptr;
            if (!overlaySkipAlias.empty())
            {
                for (const auto& candidate : m_MountOverlays)
                {
                    if (candidate->SourceAlias == overlaySkipAlias)
                    {
                        skipOverlay = candidate.get();
                        break;
                    }
                }
            }

            const auto sectionStart = std::chrono::steady_clock::now();
            const auto deadline = sectionStart + kEvictSectionBudget;
            ptrdiff_t sectionDelta = 0;
            while (it != guids.end())
            {
                // Deadline FIRST, so skip-heavy passes (a shared-identity
                // rebind skips every overlay-resident GUID) stay budget-boxed
                // too — a loop-bottom check after `continue` paths measured
                // as one unbounded 26 ms section at 100k.
                if (std::chrono::steady_clock::now() >= deadline)
                    break;

                const GUID guid = *it;
                ++it;

                // Shared-identity rebind: the replacement record is already
                // published in the overlay; its drain refreshes the global
                // record in place. Evicting here would open a resolution gap
                // for a GUID that never actually left the source.
                if (skipOverlay && skipOverlay->Assets.find(guid) != skipOverlay->Assets.end())
                    continue;

                AssetShardMap& shard = AssetShard(guid);
                auto recIt = shard.find(guid);
                if (recIt == shard.end())
                    continue; // already gone (renamed away, unregistered)

                const std::string pathKey = recIt->second.Path.Key();
                m_AssetSourceOwner.erase(pathKey);
                PathShardMap& pathShard = PathShard(pathKey);
                if (auto bindIt = pathShard.find(pathKey);
                    bindIt != pathShard.end() && bindIt->second == guid)
                {
                    pathShard.erase(bindIt);
                    RecordPathChangeLocked(pathKey);
                }
                shard.erase(guid);
                --sectionDelta;
                UnindexResidentGuidLocked(guid); // no-op for moved-out sets; safety for stragglers
            }
            ApplyAssetCountDelta(sectionDelta);

            ++stats.Sections;
            const double sectionMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sectionStart)
                    .count();
            stats.MaxSectionMs = std::max(stats.MaxSectionMs, sectionMs);
            if (sectionMs > 1.0)
                ++stats.SectionsOverMs;

            if (it == guids.end())
                return stats;
        }
        // Same reader-window pacing as DrainMountOverlay: SRWLOCK parks new
        // shared acquisitions while a writer waits, so back-to-back
        // re-acquisition would starve readers for the whole eviction.
        const auto resumeAt = std::chrono::steady_clock::now() + kEvictSectionBudget;
        while (std::chrono::steady_clock::now() < resumeAt)
            std::this_thread::yield();
    }
}

void AssetRegistry::PurgeClaimsUnderPrefixLocked(std::string_view rootPrefixKey)
{
    if (rootPrefixKey.empty() || m_PathClaims.empty())
        return;
    std::vector<std::string> toErase;
    for (const auto& [key, guid] : m_PathClaims)
    {
        if (PathKeyHasRootPrefix(key, rootPrefixKey))
            toErase.push_back(key);
    }
    for (const auto& key : toErase)
        m_PathClaims.erase(key);
}

void AssetRegistry::RetireStaleAliasesOnRegistrationLocked(const GUID& guid)
{
    if (guid.IsNull())
        return;
    // The session alias is consulted only after the primary probe misses, so
    // this registration shadows it already; erasing it keeps the alias from
    // resurfacing — and answering with the migrated asset — once the
    // registration is unregistered again.
    if (!m_GuidRemaps.empty())
    {
        m_GuidRemaps.erase(guid);
        m_HasGuidRemaps.store(!m_GuidRemaps.empty(), std::memory_order_relaxed);
    }

    // A lookup takes a live record of the GUID itself first, so the new file
    // answers for its GUID. Registration means the path speaks for itself
    // again — remove the source's outgoing redirect, so that it does not
    // answer again once this file goes. When the chased target has NO live record
    // the redirect is kept: that shape is load-bearing (live-rename residue
    // and derived→stable identity redirects resolve old references forward),
    // and the lookup falls through to the live source record anyway.
    SourceEntry* const source = FindSourceWithRedirectLocked(guid);
    if (!source)
        return;
    AssetDatabase::IAssetStore* const store = source->Store.get();
    const AssetDatabase::RedirectChain chain = AssetDatabase::ChaseRedirectChain(
        *store, guid, AssetDatabase::RedirectTargetCheck::ResidentRecord,
        [this](const GUID& target) { return FindAssetLocked(target) != nullptr; });
    if (!chain.TargetAccepted)
        return;
    // A renamed file keeps the GUID of its row, and the redirect of the rename leads to the GUID of its path. A start
    // needs that redirect, so it stays when the file registers again.
    if (const AssetMetadata* registered = FindAssetPrimaryLocked(guid))
    {
        const GUID derived = DerivedGuidOfRecordPathLocked(*registered);
        if (derived != guid && RedirectChainReaches(*store, guid, derived))
            return;
    }

    // The container's cascades die with it: the chain-final target record
    // carries the container's journaled derive keys (kv-migrated by the heal),
    // and each Derive(guid, key) redirect shadows the re-registered container's
    // own subasset identities exactly like the container redirect shadowed its
    // file.
    std::vector<GUID> victims{guid};
    AssetDatabase::AssetRecord targetRec{};
    if (store->TryGetAsset(chain.Final, targetRec))
    {
        if (auto it = targetRec.kv.find(kSubassetDeriveKeysKvKey); it != targetRec.kv.end())
        {
            for (const String& key : SplitSubassetDeriveKeys(it->second))
                victims.push_back(GUID::Derive(guid, key));
        }
    }

    // The rename direction outlives the removal: references that reached this
    // GUID inherit its chain-final target rather than binding to the unrelated
    // file that just claimed the GUID.
    const size_t retargeted = AssetDatabase::RetargetIncomingRedirects(*store, victims);
    size_t removed = 0;
    for (const GUID& victim : victims)
    {
        if (store->RemoveRedirect(victim, nullptr))
            ++removed;
    }
    if (retargeted == 0 && removed == 0)
        return;

    RefreshRedirectFlagLocked(*source);
    source->StoreDirty.store(true, std::memory_order_relaxed);
    Logger::Log::Info(
        "AssetRegistry: removed stale redirect from {} - the GUID re-registered and speaks for "
        "itself again; {} incoming hop(s) retargeted to {}",
        guid.ToString(), retargeted, chain.Final.ToString());
}

std::optional<GUID> AssetRegistry::FindGuidOfDeletedFileLocked(SourceEntry& source, const std::string& rowPath,
                                                               const GUID& moved) const
{
    if (!source.DerivedIdentity)
    {
        // A published file keeps its GUID under each name. For another one, the merge of the manifest gives the name
        // its published GUID at the next start. A file without settings can be the temporary file of a save, so it
        // takes that GUID now, with the settings of the file that it replaces.
        const std::optional<GUID> row = source.Store->LookupGuidByPath(rowPath);
        if (!row || !source.PublishedPaths.contains(*row) || source.PublishedPaths.contains(moved))
            return std::nullopt;
        AssetDatabase::AssetRecord own{};
        const bool hasSettings =
            source.Store->TryGetAsset(moved, own) &&
            std::any_of(own.kv.begin(), own.kv.end(),
                        [](const auto& entry) { return entry.first != kSubassetDeriveKeysKvKey; });
        return hasSettings ? std::nullopt : row;
    }
    const GUID derived = DeriveSourceScopedGuid(source.NamespaceGuid, source.Alias, rowPath);
    if (AssetDatabase::AssetRecord row{};
        !derived.IsNull() && derived != moved && source.Store->TryGetAsset(derived, row) &&
        AssetPaths::FoldStorePathKey(row.path) == AssetPaths::FoldStorePathKey(rowPath))
        return derived;
    // A temporary file or a backup gets the name of the deleted file.
    return IsFileOfNoAssetLocked(moved) ? FindRowOfFile(source, rowPath) : std::nullopt;
}

void AssetRegistry::AddRenameRedirectsLocked(SourceEntry& source, const GUID& from, const GUID& to,
                                             const Vector<String>& subassetKeys)
{
    AssetDatabase::IAssetStore& store = *source.Store;
    if (RedirectChainReaches(store, to, from))
        RemoveOwnRedirectsLocked(source, to, subassetKeys);
    (void)store.AddRedirect(from, to, nullptr);
    // A reference to a part of the file has the GUID that the file's GUID and the key of the part derive.
    for (const String& key : subassetKeys)
        (void)store.AddRedirect(GUID::Derive(from, key), GUID::Derive(to, key), nullptr);
    SetRedirectFlag(RedirectFlagOf(source), true);
    source.StoreDirty.store(true, std::memory_order_relaxed);
}

void AssetRegistry::RemoveOwnRedirectsLocked(SourceEntry& source, const GUID& guid, const Vector<String>& subassetKeys)
{
    AssetDatabase::IAssetStore& store = *source.Store;
    if (!store.ResolveRedirect(guid).has_value())
        return;
    (void)store.RemoveRedirect(guid, nullptr);
    for (const String& key : subassetKeys)
        (void)store.RemoveRedirect(GUID::Derive(guid, key), nullptr);
    RefreshRedirectFlagLocked(source);
    source.StoreDirty.store(true, std::memory_order_relaxed);
}

bool AssetRegistry::TryHealRenameKeptIdentityLocked(const GUID& collidingGuid,
                                                    const AssetMetadata& holder,
                                                    SourceEntry& source,
                                                    const std::filesystem::path& projectRoot,
                                                    const std::string& holderRowPath,
                                                    std::vector<MovedGuid>& outMoved)
{
    // The asset that an earlier rename took away from the holder's path can still have the GUID of that path, and then
    // moves on before the holder.
    std::vector<GuidChange> changes;
    for (const AssetMetadata* asset = &holder; asset; asset = FindAssetPrimaryLocked(changes.back().To))
    {
        GuidChange change;
        change.From = changes.empty() ? collidingGuid : changes.back().To;
        change.Asset = *asset;
        if (!AssetPaths::TryMakeCanonicalRelativePath(projectRoot, asset->Path, change.Path))
            return false;
        change.To = DeriveSourceScopedGuid(source.NamespaceGuid, source.Alias, change.Path);
        change.RowPath = holderRowPath;
        if (AssetDatabase::AssetRecord row{};
            !changes.empty() && source.HasStore() && source.Store->TryGetAsset(change.From, row))
            change.RowPath = std::move(row.path);
        changes.push_back(std::move(change));
        // Equal derives for distinct paths (case-only siblings on Linux) are a genuine collision — refuse upstream.
        const GUID& next = changes.back().To;
        if (next.IsNull() || std::any_of(changes.begin(), changes.end(),
                                         [&next](const GuidChange& step) { return step.From == next; }))
            return false;
    }

    for (auto change = changes.rbegin(); change != changes.rend(); ++change)
    {
        ChangeGuidLocked(source, *change);
        Logger::Log::Info(
            "AssetRegistry: rename-kept identity {} released for re-registration; the renamed "
            "asset at '{}' now owns its path-derived GUID {}",
            change->From.ToString(), PathToUtf8(change->Asset.Path), change->To.ToString());
        outMoved.push_back({change->From, change->To, change->Asset.Path});
    }
    return true;
}

void AssetRegistry::ChangeGuidLocked(SourceEntry& source, const GuidChange& change)
{
    AssetMetadata md = change.Asset;
    md.Guid = change.To;
    const std::string pathKey = md.Path.Key();

    ptrdiff_t occupancyDelta = 0;
    UnindexResidentGuidLocked(change.From);
    if (EraseAssetEntryLocked(change.From))
        --occupancyDelta;
    if (AssetShard(change.To).insert_or_assign(change.To, md).second)
        ++occupancyDelta;
    ApplyAssetCountDelta(occupancyDelta);
    BindPathLocked(pathKey, change.To);
    for (auto& [leftPath, asset] : m_AssetsAtBackupNames)
    {
        if (asset == change.From)
            asset = change.To;
    }
    // A scan can hold the path under the old GUID.
    RecordPathChangeLocked(pathKey);
    IndexResidentGuidLocked(change.To, md.Path);

    // No session alias from the old GUID: the registrant claims it as
    // a primary in the same writer section, which retires any alias it
    // carries. An alias FROM the migrated asset's new identity would be
    // stale the moment it becomes a primary.
    m_GuidRemaps.erase(change.To);
    m_HasGuidRemaps.store(!m_GuidRemaps.empty(), std::memory_order_relaxed);

    // Store: the migrated asset's row moves to its path-derived identity,
    // carrying its kv whole (subasset derive keys included — the stale-redirect
    // clearing reads them from the chain-final record, and the offline heal's
    // completion sweep expects them there). The old GUID's row can already
    // describe the registrant's path (MergeObservation ran before the writer
    // section); the migrated asset's kv leaves it.
    if (source.HasStore())
    {
        AssetDatabase::AssetRecord oldRec{};
        const bool hadOldRec = source.Store->TryGetAsset(change.From, oldRec);

        AssetDatabase::AssetRecord newRec{};
        newRec.guid = change.To;
        newRec.path = change.RowPath;
        SetRowPath(newRec, change.Path);
        newRec.type = md.Type;
        newRec.typeId = md.TypeId;
        newRec.missing = false;
        if (hadOldRec)
            newRec.kv = oldRec.kv;
        // The store notes a row that loses its path as a second GUID of that file, and the next scan would give this
        // asset the files that the next owner of the old GUID made. So the row leaves the path first.
        const bool isAtPath =
            hadOldRec && AssetPaths::FoldStorePathKey(oldRec.path) == AssetPaths::FoldStorePathKey(newRec.path);
        if (isAtPath)
            (void)source.Store->TakeAsset(change.From);
        (void)source.Store->UpsertAsset(newRec, nullptr);
        if (source.Cache)
        {
            (void)source.Cache->UpsertAsset(newRec, nullptr);
            // The files that the migrated asset made follow it; the registrant has made none yet.
            if (source.Cache->RedirectProvenance(change.From, change.To, nullptr) > 0)
                ForgetProvenanceLocked();
        }

        if (hadOldRec && !isAtPath && !oldRec.kv.empty())
        {
            oldRec.kv.clear();
            (void)source.Store->UpsertAsset(oldRec, nullptr);
            if (source.Cache)
                (void)source.Cache->UpsertAsset(oldRec, nullptr);
        }
        source.StoreDirty.store(true, std::memory_order_relaxed);
    }
}

void AssetRegistry::CommitMetadataToMapsLocked(const AssetMetadata& md)
{
    // S10: a record touched while it still sits in a published-but-undrained
    // overlay is drained early — extract the overlay's version, land it in
    // the global maps, then apply the incoming update on top so the refresh
    // semantics below see it as an existing record. S12: the overlay erase
    // and both commits fold into ONE counter application so lock-free
    // readers never see an intra-record dip.
    ptrdiff_t occupancyDelta = 0;
    if (!m_MountOverlays.empty())
    {
        for (const auto& overlay : m_MountOverlays)
        {
            auto ovIt = overlay->Assets.find(md.Guid);
            if (ovIt == overlay->Assets.end())
                continue;
            AssetMetadata promoted = std::move(ovIt->second);
            const std::string promotedKey = promoted.Path.Key();
            if (auto pIt = overlay->PathToGuid.find(promotedKey);
                pIt != overlay->PathToGuid.end() && pIt->second == md.Guid)
            {
                overlay->PathToGuid.erase(pIt);
            }
            overlay->Assets.erase(md.Guid);
            --occupancyDelta;
            occupancyDelta += CommitToGlobalMapsLocked(std::move(promoted)).OccupancyDelta;
            break;
        }
    }
    const GlobalMapsCommit commit = CommitToGlobalMapsLocked(md);
    occupancyDelta += commit.OccupancyDelta;
    ApplyAssetCountDelta(occupancyDelta);
    // S10 claim consumption: the path's identity is now committed; any
    // pending first-mint claim for it is settled.
    if (!m_PathClaims.empty())
        m_PathClaims.erase(md.Path.Key());
    // Retire by the committed GUID: a record that carries a superseded GUID commits under the GUID
    // its remaps lead to, and the aliases to that GUID must stay.
    RetireStaleAliasesOnRegistrationLocked(commit.Guid);
}

AssetRegistry::GlobalMapsCommit AssetRegistry::CommitToGlobalMapsLocked(AssetMetadata md)
{
    // Update in-memory maps. If the asset is already registered, refresh its
    // metadata (especially derived dependencies computed by async tasks).

    // A caller can register a changed copy of a record, with the answer of that record.
    md.HasKnownFile = false;

    // A scan resolves GUIDs outside the writer lock, so a record can carry a GUID that a
    // remap replaced since then. When the remaps lead to the GUID bound at the record's
    // path, the record commits under that GUID, so the eviction below keeps the remap.
    if (m_GuidRemaps.find(md.Guid) != m_GuidRemaps.end())
    {
        const std::string staleKey = md.Path.Key();
        PathShardMap& staleShard = PathShard(staleKey);
        auto itStale = staleShard.find(staleKey);
        if (itStale != staleShard.end() && ChaseSessionAliasLocked(md.Guid) == itStale->second)
            md.Guid = itStale->second;
    }

    // Mutation ordering note: the shards are FastHashMap (open addressing) —
    // every insert/erase invalidates ALL iterators and references into that
    // shard, not just the affected element. Do all preliminary erases first,
    // then re-find the target before reading through it.
    ptrdiff_t occupancyDelta = 0;
    const GUID mdGuid = md.Guid;
    const std::string mdKey = md.Path.Key();
    AssetShardMap& guidShard = AssetShard(mdGuid);
    auto itExisting = guidShard.find(mdGuid);
    const bool wasExisting = (itExisting != guidShard.end());

    // Remove old path mapping if it's changing for an existing GUID.
    bool pathChanged = false;
    if (wasExisting)
    {
        const AssetPath oldPath = itExisting->second.Path;
        if (!oldPath.empty() && oldPath != md.Path)
        {
            pathChanged = true;
            const std::string oldKey = oldPath.Key();
            PathShardMap& oldShard = PathShard(oldKey);
            auto itP = oldShard.find(oldKey);
            if (itP != oldShard.end() && itP->second == md.Guid)
            {
                oldShard.erase(itP);
                m_AssetsAtBackupNames.erase(oldKey);
            }
        }
    }

    // If destination path is already mapped to a DIFFERENT GUID, evict it.
    {
        PathShardMap& destShard = PathShard(mdKey);
        auto itPath = destShard.find(mdKey);
        if (itPath != destShard.end() && itPath->second != md.Guid)
        {
            const GUID other = itPath->second;
            Logger::Log::Warning("AssetRegistry: RegisterAssetMetadata path '{}' is already registered ({}); overriding mapping",
                                 PathToUtf8(md.Path), other.ToString());
            UnindexResidentGuidLocked(other);
            if (AssetShard(other).erase(other) > 0) // may invalidate itExisting (same shard case)
                --occupancyDelta;
            destShard.erase(itPath);
        }
    }

    // S11: index attribution follows the (possibly new) path. Resolve before
    // md's fields are moved out below.
    if (!wasExisting || pathChanged)
    {
        if (pathChanged)
            UnindexResidentGuidLocked(mdGuid);
        IndexResidentGuidLocked(mdGuid, md.Path);
    }

    // Apply the metadata write last, after all erases settle.
    if (wasExisting)
    {
        // Re-find: the evicted GUID's erase above may have invalidated the
        // iterator we captured at the top of the function.
        auto it = guidShard.find(mdGuid);
        if (it != guidShard.end())
        {
            AssetMetadata& existing = it->second;
            existing.Path = std::move(md.Path);
            existing.Name = std::move(md.Name);
            existing.Extension = std::move(md.Extension);
            // Same rule the store merges by: a registrar that could not classify
            // the asset reports no answer, and must not erase one that could.
            // A scan chunk landing after a typed RegisterAssetMetadata otherwise
            // downgrades the resident record to Unknown.
            if (IsClassificationKnown(md.Type, md.TypeId) ||
                !IsClassificationKnown(existing.Type, existing.TypeId))
            {
                existing.Type = md.Type;
                existing.TypeId = std::move(md.TypeId);
            }
            existing.LastModified = md.LastModified;
            existing.FileSize = md.FileSize;
            existing.HasKnownFile = false;
            if (md.DependenciesExtracted)
            {
                existing.Dependencies = std::move(md.Dependencies);
                existing.DependencyPaths = std::move(md.DependencyPaths);
                existing.DependenciesExtracted = true;
            }
        }
        else
        {
            // Defensive: should not happen since we never erased md.Guid itself.
            guidShard[mdGuid] = std::move(md);
            ++occupancyDelta;
        }
    }
    else
    {
        guidShard[mdGuid] = std::move(md);
        ++occupancyDelta;
    }
    BindPathLocked(mdKey, mdGuid);
    return {occupancyDelta, mdGuid};
}

bool AssetRegistry::RegisterAssetMetadata(const AssetMetadata& metadata)
{
    if (metadata.Guid.IsNull())
    {
        Logger::Log::Error("Cannot register asset with null GUID: {}", PathToUtf8(metadata.Path));
        return false;
    }

    const std::filesystem::path projectRoot = GetAssetRoot();
    const std::filesystem::path& given = metadata.Path.OnDisk();
    const AssetPath normPath = AssetPath::Absolute(given.is_relative() ? projectRoot / given : given);

    // F.1 (defense-in-depth): if the path falls under an immutable source,
    // refuse the registration. RegisterAsset's gate already covers the
    // direct path; this gate covers the scan-completion fan-in
    // (RegistryUpdateTask) which currently can't reach Package mounts due
    // to RequiresScan=false but should fail safe if someone wires a
    // direct-feed path later.
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        if (const SourceEntry* src = FindSourceForPath(normPath); src && src->IsImmutable)
        {
            Logger::Log::Trace("AssetRegistry::RegisterAssetMetadata: source '{}' is immutable; "
                               "rejecting metadata registration of '{}'",
                               src->Alias, PathToUtf8(normPath));
            return false;
        }
    }

    // IMPORTANT: Avoid calling ClassifyAssetType() while holding m_RegistryMutex.
    // ClassifyAssetType() takes a shared lock on the same mutex, and std::shared_mutex is not re-entrant.
    AssetType inferredTypeForMetadata = metadata.Type;
    if (!IsRecognizedAssetType(inferredTypeForMetadata))
    {
        inferredTypeForMetadata = AssetType::Unknown;
    }
    if (inferredTypeForMetadata == AssetType::Unknown)
    {
        inferredTypeForMetadata = ClassifyAssetType(normPath);
    }

    // Upsert into the authoritative store/cache. Resolve the persisted type BEFORE taking the
    // registry lock because ClassifyAssetType acquires the same shared_mutex (not re-entrant).
    //
    // Ownership routing contract (mirrors RegisterAsset): only paths under the
    // project root persist into the project store. Anything else belongs to
    // the source that owns it — or to no store at all. Falling back to the raw
    // absolute path here is what used to leak editor-mount and foreign-machine
    // records into the project .assetdb.
    std::string canonicalRel;
    const bool persistent = AssetPaths::TryMakeCanonicalRelativePath(projectRoot, normPath, canonicalRel);

    AssetType typeToPersist = metadata.Type;
    if (!IsRecognizedAssetType(typeToPersist))
    {
        typeToPersist = AssetType::Unknown;
    }
    if (typeToPersist == AssetType::Unknown)
    {
        const AssetType inferred = ClassifyAssetType(normPath);
        if (inferred != AssetType::Unknown)
        {
            typeToPersist = inferred;
        }
    }

    // Hold a shared lock across ProjectStore()/ProjectCache() use so the project source cannot
    // be destroyed out from under this worker (UnregisterSource/RebindSource take the unique lock
    // before resetting m_ProjectSource or the store unique_ptr). The store has its own mutex for
    // concurrent upserts; the shared lock only guarantees the store pointer stays valid.
    if (persistent)
    {
        std::shared_lock<std::shared_mutex> sourceLock(m_RegistryMutex);
        SourceEntry* projectSrc = m_ProjectSource.get();
        AssetDatabase::IAssetStore* store = projectSrc ? projectSrc->Store.get() : nullptr;
        AssetDatabase::IAssetDbCache* cache = projectSrc ? projectSrc->Cache.get() : nullptr;

        if (store)
        {
            AssetDatabase::AssetObservation obs{};
            obs.guid = metadata.Guid;
            obs.path = canonicalRel;
            obs.type = typeToPersist;
            obs.typeId = metadata.TypeId;

            // The scan re-registers every project asset the warm snapshot
            // doesn't cover; a merge that changed nothing must not dirty the
            // source, or an untouched project forces a full store flush every
            // cold session. The cache below still refreshes the fingerprint.
            AssetDatabase::AssetRecord rec{};
            if (store->MergeObservation(obs, rec, nullptr) == AssetDatabase::StoreMergeResult::Changed)
            {
                projectSrc->StoreDirty.store(true, std::memory_order_relaxed);
            }

            if (cache)
            {
                (void)cache->UpsertAsset(rec, nullptr);

                // The scan's metadata can be older than this task: a zero size or time is read from the disk now.
                SaveFingerprintToCache(*cache, metadata.Guid, normPath,
                                       ScannedFileFacts(normPath, static_cast<int64_t>(metadata.FileSize),
                                                        FileTimeToInt64(metadata.LastModified)),
                                       LastSessionFingerprintLocked(*projectSrc, canonicalRel));
            }
        }
    }
    else
    {
        // Route to the owning source's store. Same shared-lock-for-pointer-
        // validity pattern as the project branch above: the lock keeps the
        // SourceEntry (and its store/cache) alive; the store's own mutex
        // handles concurrent upserts.
        std::shared_lock<std::shared_mutex> sourceLock(m_RegistryMutex);
        SourceEntry* owner = FindSourceForPath(normPath);
        // Re-check immutability: the gate at the top of this function ran
        // under an earlier lock scope, and a source registered in between
        // could now own this path.
        const bool ownerRoutable = owner && owner != m_ProjectSource.get() &&
                                   owner->HasStore() && !owner->IsImmutable && !owner->IsReadOnly;
        std::string ownerRel;
        if (ownerRoutable && AssetPaths::TryMakeCanonicalRelativePath(owner->Root, normPath, ownerRel))
        {
            AssetDatabase::AssetObservation obs{};
            obs.guid = metadata.Guid;
            obs.path = ownerRel;
            obs.type = typeToPersist;
            obs.typeId = metadata.TypeId;

            // The scan re-registers every mounted asset each session; a merge
            // that changed nothing must not dirty the source, or an untouched
            // mount forces a full store flush every startup.
            AssetDatabase::AssetRecord rec{};
            const AssetDatabase::StoreMergeResult result = owner->Store->MergeObservation(obs, rec, nullptr);
            if (result == AssetDatabase::StoreMergeResult::Changed)
                owner->StoreDirty.store(true, std::memory_order_relaxed);
            if (result != AssetDatabase::StoreMergeResult::Failed && owner->Cache)
            {
                (void)owner->Cache->UpsertAsset(rec, nullptr);
                SaveFingerprintToCache(*owner->Cache, metadata.Guid, normPath,
                                       ScannedFileFacts(normPath, static_cast<int64_t>(metadata.FileSize),
                                                        FileTimeToInt64(metadata.LastModified)),
                                       LastSessionFingerprintLocked(*owner, ownerRel));
            }
        }
        else
        {
            Logger::Log::Trace("AssetRegistry::RegisterAssetMetadata: '{}' is outside the project root "
                               "and has no writable owning store; registering in-memory only",
                               PathToUtf8(normPath));
        }
    }

    std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);

    if (!m_Initialized)
    {
        // Prevent late async tasks from repopulating the registry during/after shutdown.
        return false;
    }

    AssetMetadata md = metadata;
    md.Path = normPath;
    if (md.Name.empty())
    {
        md.Name = RegistryAssetName(normPath);
    }
    if (md.Extension.empty())
    {
        md.Extension = GetCompoundExtensionFromPath(PathToUtf8(normPath));
    }
    if (!IsRecognizedAssetType(md.Type) || md.Type == AssetType::Unknown)
    {
        if (inferredTypeForMetadata != AssetType::Unknown)
        {
            md.Type = inferredTypeForMetadata;
        }
    }
    if (md.TypeId.empty())
    {
        md.TypeId = AssetTypeToString(md.Type);
    }

    CommitMetadataToMapsLocked(md);

    // Persist derived dependencies into the OWNING source's cache DB for
    // fast reference queries. E6d: the old unconditional ProjectCache()
    // write leaked dep edges for non-project GUIDs (editor mount, packages)
    // into the project SQLite cache; route to the owner or skip.
    if (md.DependenciesExtracted)
    {
        AssetDatabase::IAssetDbCache* depCache = nullptr;
        if (persistent)
        {
            depCache = ProjectCache();
        }
        else if (SourceEntry* owner = FindSourceForPath(md.Path);
                 owner && owner != m_ProjectSource.get())
        {
            depCache = owner->Cache.get();
        }
        if (depCache)
        {
            (void)depCache->ReplaceDependencies(md.Guid, md.Dependencies, nullptr);
        }
    }

    Logger::Log::Trace("Registered asset metadata: {} ({})", metadata.Name, metadata.Guid.ToString());
    return true;
}

AssetRegistry::ScanRead::ScanRead(ScanRead&& other) noexcept
    : m_Registry(std::exchange(other.m_Registry, nullptr)), m_Mark(other.m_Mark)
{
}

void AssetRegistry::ScanRead::End()
{
    if (AssetRegistry* registry = std::exchange(m_Registry, nullptr))
        registry->EndScanRead();
}

AssetRegistry::ScanRead AssetRegistry::BeginScanRead()
{
    std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
    ++m_OpenScanReads;
    return ScanRead(*this, m_PathChangeCount);
}

void AssetRegistry::EndScanRead()
{
    std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
    assert(m_OpenScanReads > 0);
    if (--m_OpenScanReads == 0)
    {
        m_PathChangesDuringScanReads.clear();
        m_FileFactChangesDuringScanReads.clear();
    }
}

// Requires the writer lock. Records the change only while a scan read is open: no commit can hold older facts otherwise.
void AssetRegistry::RecordPathChangeLocked(std::string_view pathKey)
{
    if (m_OpenScanReads > 0)
        m_PathChangesDuringScanReads[std::string(pathKey)] = ++m_PathChangeCount;
}

bool AssetRegistry::IsPathChangedAfterLocked(std::string_view pathKey, std::optional<uint64_t> scanReadMark) const
{
    if (!scanReadMark || m_PathChangesDuringScanReads.empty())
        return false;
    const auto it = m_PathChangesDuringScanReads.find(pathKey);
    return it != m_PathChangesDuringScanReads.end() && it->second > *scanReadMark;
}

// The change number orders the write after every scan read that opened before it, without a compare of file times:
// a file's time can go back.
void AssetRegistry::WriteFileFactsLocked(AssetMetadata& record, std::filesystem::file_time_type lastModified,
                                         size_t fileSize)
{
    record.LastModified = lastModified;
    record.FileSize = fileSize;
    record.HasKnownFile = false;
    if (m_OpenScanReads > 0)
        m_FileFactChangesDuringScanReads[record.Path.Key()] = ++m_PathChangeCount;
}

void AssetRegistry::KeepLaterFileFactsLocked(AssetMetadata& scanned, std::string_view pathKey,
                                             std::optional<uint64_t> scanReadMark) const
{
    if (!scanReadMark || m_FileFactChangesDuringScanReads.empty())
        return;
    const auto it = m_FileFactChangesDuringScanReads.find(pathKey);
    if (it == m_FileFactChangesDuringScanReads.end() || it->second <= *scanReadMark)
        return;
    const GUID* bound = FindPathGuidLocked(pathKey);
    const AssetMetadata* resident = bound ? FindAssetLocked(*bound) : nullptr;
    if (!resident)
        return;
    scanned.LastModified = resident->LastModified;
    scanned.FileSize = resident->FileSize;
}

// Call with no registry lock held. The same durable state as TryUnregisterAssetByPath writes for a
// source that keeps tombstones, or the removal for one that does not. The dirty flag is set after each store
// change: a save that clears it earlier leaves that change out of the file.
void AssetRegistry::RewriteUnregisterTombstone(SourceEntry& source, const GUID& guid, const std::string& rel)
{
    AssetDatabase::IAssetStore& store = *source.Store;
    if (!source.TracksTombstones)
    {
        (void)store.RemoveAsset(guid, nullptr);
        source.StoreDirty.store(true, std::memory_order_relaxed);
        if (source.Cache)
            (void)source.Cache->RemoveAsset(guid, nullptr);
        return;
    }
    AssetDatabase::AssetRecord rec{};
    if (!store.TryGetAsset(guid, rec))
        return;
    SetRowPath(rec, rel);
    rec.missing = !source.DerivedIdentity;
    if (!source.DerivedIdentity)
    {
        (void)store.MarkMissing(guid, true, nullptr);
        source.StoreDirty.store(true, std::memory_order_relaxed);
    }
    if (source.Cache)
        (void)source.Cache->SetAssetMissing(rec, true, source.Cache->GetSessionCounter(), nullptr);
}

namespace
{
// The write that the maps call for a GUID, copied under the registry's reader lock.
struct RecordWriteFromMaps
{
    enum class Kind : uint8_t
    {
        Nothing,   // the GUID is live outside the source, or another record holds the path
        Live,      // the live record at Rel with its type
        Tombstone, // the unregister's tombstone at the removed path
    };
    Kind What = Kind::Nothing;
    std::string Rel;
    AssetType Type = AssetType::Unknown;
    String TypeId;
    bool operator==(const RecordWriteFromMaps&) const = default;
};
} // namespace

// Call with no registry lock held. Each pass copies the write under the reader lock and does it with no lock held. A
// pass that copies the last write again stops; a new write needs a rename, register or removal of this GUID or path
// during the write before it, so the loop ends at the first write that no such change overtakes.
void AssetRegistry::RewriteRecordFromMaps(SourceEntry& source, const GUID& guid, const AssetPath& path,
                                          const std::string& rel, bool persistent,
                                          const std::filesystem::path& projectRoot)
{
    // A cap for a GUID that other threads change during each write; the warning names the path.
    constexpr int kMaxWrites = 8;
    std::optional<RecordWriteFromMaps> written;
    for (int writes = 0;; ++writes)
    {
        RecordWriteFromMaps write;
        {
            std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
            if (const AssetMetadata* live = FindAssetLocked(guid))
            {
                (void)AssetPaths::TryMakeCanonicalRelativePath(persistent ? projectRoot : source.Root, live->Path,
                                                               write.Rel);
                if (!write.Rel.empty())
                {
                    write.What = RecordWriteFromMaps::Kind::Live;
                    write.Type = live->Type;
                    write.TypeId = live->TypeId;
                }
            }
            else if (FindPathGuidLocked(path.Key()) == nullptr)
                write.What = RecordWriteFromMaps::Kind::Tombstone;
        }
        if (written == write)
            return;
        if (writes == kMaxWrites)
        {
            Logger::Log::Warning("AssetRegistry: the record of '{}' changed during each of {} writes; the asset "
                                 "database can hold an older record of it until the next scan",
                                 PathToUtf8(path), kMaxWrites);
            return;
        }
        if (write.What == RecordWriteFromMaps::Kind::Tombstone)
            RewriteUnregisterTombstone(source, guid, rel);
        else if (write.What == RecordWriteFromMaps::Kind::Live)
        {
            AssetDatabase::AssetObservation obs{};
            obs.guid = guid;
            obs.path = write.Rel;
            obs.type = write.Type;
            obs.typeId = write.TypeId;
            AssetDatabase::AssetRecord rec{};
            const AssetDatabase::StoreMergeResult result = source.Store->MergeObservation(obs, rec, nullptr);
            if (result == AssetDatabase::StoreMergeResult::Changed)
                source.StoreDirty.store(true, std::memory_order_relaxed);
            if (result != AssetDatabase::StoreMergeResult::Failed && source.Cache)
                (void)source.Cache->UpsertAsset(rec, nullptr);
        }
        written = std::move(write);
    }
}

// Gives `entry` the facts and the content hash of the scanned file.
static void SetScannedFingerprint(AssetDatabase::IAssetDbCache::AssetUpsertBatchEntry& entry, const AssetMetadata& file,
                                  const AssetCore::SnapshotFingerprint& last)
{
    FileSystem::FileFacts facts =
        ScannedFileFacts(file.Path, static_cast<int64_t>(file.FileSize), FileTimeToInt64(file.LastModified));
    entry.HasFingerprint = true;
    entry.Mtime = facts.WriteTime;
    entry.Size = facts.Size;
    entry.ContentHash = ComputeOrReuseHash(file.Path, facts, last);
    entry.FileId = std::move(facts.Id);
}

size_t AssetRegistry::RegisterAssetMetadataBatch(
    Vector<AssetMetadata>&& batch,
    std::optional<uint64_t> scanReadMark)
{
    if (batch.empty())
        return 0;

    const std::filesystem::path projectRoot = GetAssetRoot();

    struct StagedEntry
    {
        AssetMetadata Md;                 // Path made absolute
        std::string CanonicalRel;         // project-relative when Persistent
        bool Persistent = false;
        bool Skip = false;
        // Its path changed after pass 3's check: pass 4 wrote the record, and pass 5 does not commit it.
        bool ChangedDuringWrites = false;
        AssetType InferredType = AssetType::Unknown;
        AssetCore::SnapshotFingerprint LastSession; // of the entry's file, for its hash
        // S5 ownership routing: pinned owning source for non-project entries.
        SharedPtr<SourceEntry> Owner;
        std::string OwnerRel;
    };

    std::vector<StagedEntry> staged;
    staged.reserve(batch.size());

    // Pass 1 (no lock): normalize paths + lexical project membership.
    for (AssetMetadata& metadata : batch)
    {
        if (metadata.Guid.IsNull() || metadata.Path.empty())
            continue;
        StagedEntry e;
        e.Md = std::move(metadata);
        const std::filesystem::path& scanned = e.Md.Path.OnDisk();
        e.Md.Path = AssetPath::Absolute(scanned.is_relative() ? projectRoot / scanned : scanned);
        e.Persistent = AssetPaths::TryMakeCanonicalRelativePath(projectRoot, e.Md.Path, e.CanonicalRel);
        staged.push_back(std::move(e));
    }
    if (staged.empty())
        return 0;

    // Pass 2 (no lock): type classification. ClassifyAssetType takes its own
    // shared lock and may sniff file contents — keep it out of ours.
    for (StagedEntry& e : staged)
    {
        AssetType t = e.Md.Type;
        if (!IsRecognizedAssetType(t))
            t = AssetType::Unknown;
        if (t == AssetType::Unknown)
            t = ClassifyAssetType(e.Md.Path);
        e.InferredType = t;
        if (e.InferredType == AssetType::Unknown)
        {
            if (!e.Md.Extension.empty())
                WarnUnsupportedAssetOnce(e.Md.Path, e.Md.Name, e.Md.Extension);
            else
                WarnUnsupportedAssetOnce(e.Md.Path, e.Md.Name, GetCompoundExtensionFromPath(PathToUtf8(e.Md.Path)));
        }
    }

    // Pass 3 (one shared lock): immutable-source gate, snapshot fingerprint
    // copies, and owner pinning. Pinned SharedPtrs keep each source's store
    // and cache alive through the off-lock persist pass below.
    SharedPtr<SourceEntry> projectPin;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        projectPin = m_ProjectSource;
        for (StagedEntry& e : staged)
        {
            // The registry removed or bound this path again after the scan read it: that change stands.
            if (IsPathChangedAfterLocked(e.Md.Path.Key(), scanReadMark))
            {
                e.Skip = true;
                continue;
            }
            // Pass 4 writes the size and time to the derived cache, which the next start reads them from.
            if (!m_FileFactChangesDuringScanReads.empty())
                KeepLaterFileFactsLocked(e.Md, e.Md.Path.Key(), scanReadMark);
            if (const SourceEntry* src = FindSourceForPath(e.Md.Path); src && src->IsImmutable)
            {
                Logger::Log::Trace("AssetRegistry::RegisterAssetMetadataBatch: source '{}' is immutable; "
                                   "rejecting metadata registration of '{}'",
                                   src->Alias, PathToUtf8(e.Md.Path));
                e.Skip = true;
                continue;
            }

            if (e.Persistent)
            {
                if (projectPin)
                    e.LastSession = LastSessionFingerprintLocked(*projectPin, e.CanonicalRel);
                continue;
            }

            // Owner routing mirrors RegisterAssetMetadata: the first source
            // containing the path (priority order) owns it; route only when
            // it is a writable non-project store.
            const std::string pathKey = e.Md.Path.Key();
            for (const auto& srcPtr : m_Sources)
            {
                if (!PathKeyHasRootPrefix(pathKey, srcPtr->RootPrefixKey))
                    continue;
                if (srcPtr.get() != m_ProjectSource.get() && srcPtr->HasStore() &&
                    !srcPtr->IsImmutable && !srcPtr->IsReadOnly)
                {
                    e.Owner = srcPtr;
                    (void)AssetPaths::TryMakeCanonicalRelativePath(srcPtr->Root, e.Md.Path, e.OwnerRel);
                    e.LastSession = LastSessionFingerprintLocked(*srcPtr, e.OwnerRel);
                }
                break; // first containing source decides, routable or not
            }
        }
    }

    if (m_BeforeBatchStoreWritesForTest)
        m_BeforeBatchStoreWritesForTest();

    // What this scan chunk observed about an entry, for the store to merge onto
    // its row. Same shape as the single-asset path.
    const auto observe = [](const StagedEntry& e, const std::string& rel)
    {
        AssetDatabase::AssetObservation obs{};
        obs.guid = e.Md.Guid;
        obs.path = rel;
        obs.type = e.InferredType;
        obs.typeId = e.Md.TypeId;
        return obs;
    };
    // The row of a file that is there keeps that file, so the scan passes over the other one.
    auto isUnusedTwin = [this, held = AssetDatabase::AssetRecord{}](
                                  const StagedEntry& e, const SourceEntry& source, const std::string& rel,
                                  const std::optional<GUID>& row) mutable
    {
        if (!row || !source.Store->TryGetAsset(*row, held) || held.path == rel)
            return false;
        const AssetPath used = AssetPath::Absolute(source.Root / PathFromUtf8(held.path));
        if (!IsTwinInUse(used, e.Md.Path))
            return false;
        WarnUnusedTwinOnce(e.Md.Path, used);
        return true;
    };

    // Pass 4 (no registry lock): store upserts + fingerprint hashing, with
    // the derived-cache rows collected into one transaction per cache.
    if (projectPin && projectPin->Store)
    {
        AssetDatabase::IAssetStore& store = *projectPin->Store;
        std::vector<AssetDatabase::IAssetDbCache::AssetUpsertBatchEntry> cacheBatch;
        bool anyStoreWrite = false;

        for (StagedEntry& e : staged)
        {
            if (e.Skip || !e.Persistent)
                continue;

            // Identity re-check at write time (stored-identity sources).
            // The GUID was resolved when the chunk was staged; another
            // pipeline (startup scan vs explicit scan vs a direct
            // RegisterAsset) may have claimed this path in the store since —
            // both racers would otherwise mint different random GUIDs and
            // write duplicate rows for one path. Adopt the store's identity
            // so concurrent registrars converge, shrinking the race back to
            // the old serial fan-in's per-file window. Derived-identity
            // sources are immune (the GUID is a function of the path).
            std::unique_lock<std::mutex> rowLock(m_ScannedRowMutex);
            const std::optional<GUID> row = FindRowOfFile(*projectPin, e.CanonicalRel);
            e.Skip = isUnusedTwin(e, *projectPin, e.CanonicalRel, row);
            if (e.Skip)
                continue;
            if (!projectPin->DerivedIdentity && row)
                e.Md.Guid = *row;

            // The scan re-registers every project asset the warm snapshot
            // doesn't cover; a merge that changed nothing must not dirty the
            // source, or an untouched project forces a full store flush every
            // cold session. The cache batch below still refreshes fingerprints.
            AssetDatabase::AssetRecord rec{};
            if (store.MergeObservation(observe(e, e.CanonicalRel), rec, nullptr) ==
                AssetDatabase::StoreMergeResult::Changed)
            {
                anyStoreWrite = true;
            }
            rowLock.unlock();

            if (projectPin->Cache)
            {
                AssetDatabase::IAssetDbCache::AssetUpsertBatchEntry ce;
                ce.Record = rec;
                SetScannedFingerprint(ce, e.Md, e.LastSession);
                // Derived rename-heal candidate: a path the store had no
                // record for before this batch. Advisory only — the write
                // decision is the store's, taken under its own lock.
                ce.Unpaired = projectPin->DerivedIdentity && !row;
                cacheBatch.push_back(std::move(ce));
            }
        }

        if (anyStoreWrite)
            projectPin->StoreDirty.store(true, std::memory_order_relaxed);
        if (projectPin->Cache && !cacheBatch.empty())
        {
            // A failed batch rolls back every row's fingerprint and unpaired
            // mark in the transaction, which silently degrades the next
            // session's warm-start snapshot and leaves a rename without its
            // heal — worth a warning, never worth a throw.
            std::string upsertErr;
            if (!projectPin->Cache->UpsertAssetBatch(cacheBatch, &upsertErr))
            {
                Logger::Log::Warning("AssetRegistry: derived-cache batch upsert of {} rows failed: {}",
                                     cacheBatch.size(), upsertErr);
            }
        }
    }

    // Owner-routed entries: store upserts per entry (change-gated, matching
    // the single-asset path), cache rows batched per owning source.
    {
        std::vector<std::pair<SourceEntry*, std::vector<AssetDatabase::IAssetDbCache::AssetUpsertBatchEntry>>>
            ownerCacheBatches;
        for (StagedEntry& e : staged)
        {
            if (e.Skip || e.Persistent || !e.Owner || e.OwnerRel.empty())
                continue;

            AssetDatabase::IAssetStore& store = *e.Owner->Store;

            // Same write-time identity re-check as the project branch above
            // (only meaningful for stored-identity owners; derived GUIDs are
            // deterministic).
            std::unique_lock<std::mutex> rowLock(m_ScannedRowMutex);
            const std::optional<GUID> row = store.LookupGuidByPath(e.OwnerRel);
            e.Skip = isUnusedTwin(e, *e.Owner, e.OwnerRel, row);
            if (e.Skip)
                continue;
            if (!e.Owner->DerivedIdentity && row && !row->IsNull())
                e.Md.Guid = *row;
            // A merge that changed nothing must not dirty the source, or an untouched
            // mount forces a full store flush every startup. The cache gets the fingerprint also then.
            AssetDatabase::AssetRecord rec{};
            const AssetDatabase::StoreMergeResult result =
                store.MergeObservation(observe(e, e.OwnerRel), rec, nullptr);
            if (result == AssetDatabase::StoreMergeResult::Failed)
                continue;
            rowLock.unlock();

            if (result == AssetDatabase::StoreMergeResult::Changed)
                e.Owner->StoreDirty.store(true, std::memory_order_relaxed);
            if (e.Owner->Cache)
            {
                auto groupIt = std::find_if(ownerCacheBatches.begin(), ownerCacheBatches.end(),
                                            [&](const auto& g) { return g.first == e.Owner.get(); });
                if (groupIt == ownerCacheBatches.end())
                {
                    ownerCacheBatches.push_back({e.Owner.get(), {}});
                    groupIt = ownerCacheBatches.end() - 1;
                }
                AssetDatabase::IAssetDbCache::AssetUpsertBatchEntry ce;
                ce.Record = rec;
                SetScannedFingerprint(ce, e.Md, e.LastSession);
                ce.Unpaired = e.Owner->DerivedIdentity && !row;
                groupIt->second.push_back(std::move(ce));
            }
        }
        for (auto& [owner, entries] : ownerCacheBatches)
        {
            (void)owner->Cache->UpsertAssetBatch(entries, nullptr);
        }
    }

    // Pass 5 (one writer lock): commit the in-memory maps for the whole batch.
    size_t registered = 0;
    std::vector<std::tuple<GUID, Vector<GUID>, SharedPtr<SourceEntry>>> depWrites;
    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        if (!m_Initialized)
        {
            // Late async batch racing shutdown — mirror RegisterAssetMetadata.
            return 0;
        }

        for (StagedEntry& e : staged)
        {
            if (e.Skip)
                continue;
            // Pass 3's check, again under the writer lock: an unregister, a rename or a register can land while pass 4 writes.
            const std::string pathKey = e.Md.Path.Key();
            if (IsPathChangedAfterLocked(pathKey, scanReadMark))
            {
                e.ChangedDuringWrites = true;
                continue;
            }

            AssetMetadata md = std::move(e.Md);
            KeepLaterFileFactsLocked(md, pathKey, scanReadMark);
            // Same write-time identity confirm as pass 4, re-checked at map
            // commit time: a RegisterAsset on another thread can re-claim
            // this path in the store between our pass-4 upsert and this
            // commit. The store's surviving row is authoritative — committing
            // a dropped GUID would leave the maps pointing at a row that no
            // longer exists.
            if (e.Persistent && !e.CanonicalRel.empty() && projectPin &&
                projectPin->Store && !projectPin->DerivedIdentity)
            {
                if (auto winner = projectPin->Store->LookupGuidByPath(e.CanonicalRel);
                    winner && !winner->IsNull())
                {
                    md.Guid = *winner;
                }
            }
            if (md.Name.empty())
                md.Name = RegistryAssetName(md.Path);
            if (md.Extension.empty())
                md.Extension = GetCompoundExtensionFromPath(PathToUtf8(md.Path));
            if ((!IsRecognizedAssetType(md.Type) || md.Type == AssetType::Unknown) &&
                e.InferredType != AssetType::Unknown)
            {
                md.Type = e.InferredType;
            }
            if (md.TypeId.empty())
                md.TypeId = AssetTypeToString(md.Type);

            if (md.DependenciesExtracted)
            {
                // E6d routing: project entries → project cache; owner-routed
                // entries → the owning source's cache; otherwise skip.
                const SharedPtr<SourceEntry>& target = e.Persistent ? projectPin : e.Owner;
                if (target && target->Cache)
                    depWrites.emplace_back(md.Guid, md.Dependencies, target);
            }

            CommitMetadataToMapsLocked(md);
            ++registered;
        }
    }

    // Dependency edges land in the owning source's derived cache outside
    // the writer lock (SQLite I/O must not block registry readers). The
    // SharedPtr pin keeps each cache alive without the registry lock.
    for (const auto& [guid, deps, pin] : depWrites)
    {
        (void)pin->Cache->ReplaceDependencies(guid, deps, nullptr);
    }

    // A change of the path that landed while pass 4 wrote a record can have written the store before pass 4 did.
    // Write the GUID again as the maps hold it now: a live GUID at its path in this source, else the
    // unregister's tombstone, unless another record holds the path now.
    for (StagedEntry& e : staged)
    {
        if (!e.ChangedDuringWrites)
            continue;
        const SharedPtr<SourceEntry>& source = e.Persistent ? projectPin : e.Owner;
        const std::string& rel = e.Persistent ? e.CanonicalRel : e.OwnerRel;
        if (source && source->Store && !rel.empty())
            RewriteRecordFromMaps(*source, e.Md.Guid, e.Md.Path, rel, e.Persistent, projectRoot);
    }

    return registered;
}

void AssetRegistry::UnregisterAsset(const GUID& guid)
{
    std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
    const AssetMetadata* md = FindAssetLocked(guid);
    if (!md)
        return;

    // F.1: reject if the asset belongs to an immutable source (Package mount).
    if (const SourceEntry* src = FindSourceForPath(md->Path); src && src->IsImmutable)
    {
        Logger::Log::Warning("AssetRegistry::UnregisterAsset: source '{}' is immutable; "
                             "rejecting unregister of {}", src->Alias, guid.ToString());
        return;
    }

    // F.1: TracksTombstones=false sources just drop the entry without
    // marking-missing in the store. TracksTombstones=true (default)
    // preserves the in-memory entry being removed but lets MarkMissing
    // bookkeeping fire elsewhere as needed.
    std::string removedUnsupportedKey;
    {
        const std::string pathKey = md->Path.Key();
        if (!Audio::FindUnsupportedAudioExtensionFormat(md->Extension).empty() ||
            !FindUnsupportedTextureExtensionFormat(md->Extension).empty())
            removedUnsupportedKey = pathKey;
        m_AssetSourceOwner.erase(pathKey);
        ErasePathMappingLocked(pathKey);
        RecordPathChangeLocked(pathKey);
    }
    UnindexResidentGuidLocked(guid);
    if (EraseAssetEntryLocked(guid))
        ApplyAssetCountDelta(-1);
    writeLock.unlock();
    if (!removedUnsupportedKey.empty())
    {
        std::lock_guard<std::mutex> logLock(m_MissingAssetLogMutex);
        m_UnsupportedAssetWarnings.erase(removedUnsupportedKey);
    }
    Logger::Log::Debug("Unregistered asset: {}", guid.ToString());
}

bool AssetRegistry::TryGetAssetMetadata(const GUID& guid, AssetMetadata& outMetadata) const
{
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    return TryGetAssetMetadataLocked(guid, outMetadata);
}

bool AssetRegistry::TryGetAssetMetadataLocked(const GUID& guid, AssetMetadata& outMetadata) const
{
    GUID chainEnd;
    const AssetMetadata* md = FindAssetMetadataLocked(guid, chainEnd);
    if (!md)
        return false;
    outMetadata = *md;
    return true;
}

bool AssetRegistry::HasAssetMetadata(const GUID& guid) const
{
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    GUID chainEnd;
    return FindAssetMetadataLocked(guid, chainEnd) != nullptr;
}

AssetPath AssetRegistry::FindAssetPath(const GUID& guid) const
{
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    GUID chainEnd;
    const AssetMetadata* const record = FindAssetMetadataLocked(guid, chainEnd);
    return record ? record->Path : AssetPath();
}

std::filesystem::path AssetRegistry::FindLastKnownPath(const GUID& guid) const
{
    const SharedPtr<SourceEntry> project = ProjectSourcePinned();
    AssetDatabase::AssetRecord row;
    if (project && project->HasStore() && project->Store->TryGetAsset(guid, row) && !row.path.empty())
        return project->Root / PathFromUtf8(row.path);
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const auto last = m_LastPaths.find(guid);
    return last != m_LastPaths.end() && !FindAssetPrimaryLocked(guid) ? last->second.OnDisk() : std::filesystem::path();
}

bool AssetRegistry::HasAssetFile(const GUID& guid)
{
    GUID chainEnd;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        const AssetMetadata* record = FindAssetMetadataLocked(guid, chainEnd);
        if (!record)
            return false;
        if (record->HasKnownFile)
            return true;
    }
    // The question to the disk is under the lock, so a registration of the file cannot come between it and the answer.
    std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
    const AssetMetadata* found = FindAssetMetadataLocked(guid, chainEnd);
    AssetMetadata* record = found ? FindAssetMutableLocked(found->Guid) : nullptr;
    if (!record)
        return false;
    if (!record->HasKnownFile)
    {
        const SourceEntry* source = FindSourceForPath(record->Path);
        record->HasKnownFile = (source && source->IsImmutable) || FileSystem::ContentOrDiskHasFile(record->Path);
    }
    return record->HasKnownFile;
}

// False for the record of a table row that had no file at the start.
static bool HasFile(const AssetMetadata& md)
{
    return md.LastModified != std::filesystem::file_time_type{};
}

bool AssetRegistry::HasRedirects() const
{
    return m_ProjectHasRedirects.load(std::memory_order_relaxed) ||
           m_OtherSourceHasRedirects.load(std::memory_order_relaxed);
}

AssetRegistry::SourceEntry* AssetRegistry::FindSourceWithRedirectLocked(const GUID& guid) const
{
    if (const AssetDatabase::IAssetStore* const store = ProjectStore();
        store && m_ProjectHasRedirects.load(std::memory_order_relaxed) && store->ResolveRedirect(guid))
        return m_ProjectSource.get();
    if (!m_OtherSourceHasRedirects.load(std::memory_order_relaxed))
        return nullptr;
    for (const auto& source : m_Sources)
    {
        if (source && source != m_ProjectSource && source->HasStore() && source->Store->ResolveRedirect(guid))
            return source.get();
    }
    return nullptr;
}

const AssetMetadata* AssetRegistry::FindAssetMetadataLocked(const GUID& guid, GUID& outChainEnd) const
{
    // E6a: no store probes when no source has redirects.
    outChainEnd = guid;
    const AssetDatabase::IAssetStore* projectStore = ProjectStore();
    if (HasRedirects() && !guid.IsNull())
    {
        // The first GUID on the way that a file has as its own is the answer: the redirects behind it belong to
        // files that had its path before. When no file is there, the first record is the answer.
        const AssetMetadata* found = FindAssetPrimaryLocked(guid);
        if (found && HasFile(*found))
            return found;
        if (const SourceEntry* const source = FindSourceWithRedirectLocked(guid))
        {
            outChainEnd = AssetDatabase::ChaseRedirectChain(
                              *source->Store, guid, AssetDatabase::RedirectTargetCheck::FirstResidentRecord,
                              [&](const GUID& next)
                              {
                                  const AssetMetadata* record = FindAssetLocked(next);
                                  const bool hasFile = record && HasFile(*record);
                                  if (hasFile || !found)
                                      found = record;
                                  return hasFile;
                              })
                              .Final;
        }
        if (found)
            return found;
    }

    if (const AssetMetadata* md = FindAssetLocked(guid))
        return md;
    if (guid.IsNull())
        return nullptr;

    // A rename keeps the record under the redirect's source for the session, so the redirect's
    // target has no record of its own. The walk starts at the chain end: a chain can pass through
    // the record. The project store can exist without an m_Sources entry.
    if (const AssetMetadata* md = FindRedirectSourceRecordLocked(projectStore, outChainEnd))
        return md;
    for (const auto& source : m_Sources)
    {
        const AssetDatabase::IAssetStore* sourceStore = source ? source->Store.get() : nullptr;
        if (sourceStore == projectStore)
            continue;
        if (const AssetMetadata* md = FindRedirectSourceRecordLocked(sourceStore, outChainEnd))
            return md;
    }
    return nullptr;
}

const AssetMetadata* AssetRegistry::FindRedirectSourceRecordLocked(const AssetDatabase::IAssetStore* store,
                                                                   const GUID& target) const
{
    if (!store)
        return nullptr;
    // One live source is the answer, also a stable identity that no path derives. Of two or more, only
    // the one whose path derives `target` counts; the others are files that took a source's name later.
    // Only that case derives, and a derive builds its key on the heap. Both reads take no lock.
    const AssetMetadata* firstLive = nullptr;
    const AssetMetadata* atTarget = nullptr;
    bool severalLive = false;
    store->VisitRedirectSourcesTo(target,
                                  [&](const GUID& source)
                                  {
                                      const AssetMetadata* md = FindAssetLocked(source);
                                      if (!md || md == firstLive)
                                          return false;
                                      if (!firstLive)
                                      {
                                          firstLive = md;
                                          return false;
                                      }
                                      if (!severalLive && DerivedGuidOfRecordPathLocked(*firstLive) == target)
                                          atTarget = firstLive;
                                      else if (DerivedGuidOfRecordPathLocked(*md) == target)
                                          atTarget = md;
                                      severalLive = true;
                                      return atTarget != nullptr;
                                  });
    return severalLive ? atTarget : firstLive;
}

GUID AssetRegistry::DerivedGuidOfRecordPathLocked(const AssetMetadata& md) const
{
    // The first source that holds the path decides, as in GetOrCreateAssetGUID.
    const std::string pathKey = md.Path.Key();
    for (const auto& src : m_Sources)
    {
        if (!PathKeyHasRootPrefix(pathKey, src->RootPrefixKey))
            continue;
        if (!src->DerivedIdentity)
            return GUID::Null();
        return DeriveSourceScopedGuid(src->NamespaceGuid, src->Alias,
                                      std::string_view(pathKey).substr(src->RootPrefixKey.size()));
    }
    return GUID::Null();
}

bool AssetRegistry::TryGetAssetMetadata(const std::filesystem::path& path, AssetMetadata& outMetadata) const
{
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        if (const GUID* guid = FindGuidAtPathLocked(path))
        {
            const AssetMetadata* md = FindAssetLocked(*guid);
            if (!md)
                return false;
            outMetadata = *md; // copy to stable output
            return true;
        }
    }
    const std::optional<std::filesystem::path> resolved = TryResolveIntoSource(path);
    return resolved && TryGetAssetMetadata(*resolved, outMetadata);
}

GUID AssetRegistry::FindRegisteredGuid(const std::filesystem::path& path) const
{
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const GUID* guid = FindGuidAtPathLocked(path);
    return guid ? *guid : GUID::Null();
}

GUID AssetRegistry::GetAssetGUID(const std::filesystem::path& path) const
{
    if (const GUID guid = FindRegisteredGuid(path); !guid.IsNull())
        return guid;
    const std::optional<std::filesystem::path> resolved = TryResolveIntoSource(path);
    return resolved ? GetAssetGUID(*resolved) : GUID::Null();
}

GUID AssetRegistry::GetOrCreateAssetGUID(const std::filesystem::path& path)
{
    if (path.empty())
        return GUID::Null();

    // Fast path: already registered in-memory.
    const GUID existing = GetAssetGUID(path);
    if (!existing.IsNull())
        return existing;

    std::string pathKey;
    {
        // Hold the registry lock for the whole iteration so source entries (and their stores)
        // cannot be destroyed while we dereference them. The store's own mutex is independent
        // and lock order is always registry -> store, so no deadlock.
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        if (!m_Initialized)
            return GUID::Null();

        const std::filesystem::path projectRoot = m_ProjectSource ? m_ProjectSource->Root : std::filesystem::path{};
        const AssetPath normPath = AssetPath::Absolute(
            path.is_relative() ? (projectRoot.empty() ? path : (projectRoot / path)) : path);
        // E4: normalize once, prefix-compare per source (no per-source syscalls).
        pathKey = normPath.Key();

        // S10: a pending claim from a racing first registration IS this
        // path's identity — adopt it instead of minting a second GUID.
        // Safe to check before the source walk: claims are only ever minted
        // for paths whose durable lookups missed, and the store write that
        // follows a claim always writes the claim winner, so a claim can
        // never disagree with a store row. Early check also covers
        // outside-root paths.
        if (auto it = m_PathClaims.find(pathKey); it != m_PathClaims.end())
            return it->second;

        // Iterate sources in priority order (m_Sources is already sorted).
        for (const auto& src : m_Sources)
        {
            if (!PathKeyHasRootPrefix(pathKey, src->RootPrefixKey))
                continue;
            const std::string canonicalRel = pathKey.substr(src->RootPrefixKey.size());

            if (src->DerivedIdentity)
            {
                // Derived identity: deterministic GUID from namespace + key.
                const std::string key = BuildRegistrySourceScopedKey(src->Alias, canonicalRel);
                if (!key.empty() && !src->NamespaceGuid.IsNull())
                    return GUID::Derive(src->NamespaceGuid, key);
            }
            else
            {
                // Stored identity: lookup in authoritative store.
                AssetDatabase::IAssetStore* store = src->Store.get();
                if (store && !canonicalRel.empty())
                {
                    if (auto g = store->LookupGuidByPath(canonicalRel))
                        return *g;
                }
                // SEAM 4: mutable stored-identity packages derive a deterministic
                // fallback for store-missing files (decision table in
                // Assets/Packages/PackageMounts.h). The project source's random
                // mint (and the immutable-mount probe mint) drop to the claim
                // below.
                if (src.get() != m_ProjectSource.get() && !src->IsImmutable && !src->IsReadOnly &&
                    !canonicalRel.empty())
                {
                    return MintStoredSourceFallbackGuid(*src, canonicalRel);
                }
                break;
            }
        }
    }

    // A path that reaches a source root through a symbolic link mints under its resolved spelling.
    if (const std::optional<std::filesystem::path> resolved = TryResolveIntoSource(path))
        return GetOrCreateAssetGUID(*resolved);

    // S10 atomic claim: every random mint is arbitrated under the writer
    // lock, so concurrent first registrations of one path (direct
    // RegisterAsset, scan staging workers, dependency extraction) converge
    // on a single GUID — the store only ever sees the winner. Covers the
    // stored-identity project mint and the outside-root fallback.
    std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
    if (!m_Initialized)
        return GUID::Null();
    return ClaimPathGuidLocked(pathKey, GUID::Generate());
}

Vector<GUID> AssetRegistry::GetAssetsByType(AssetType type) const
{
    Vector<GUID> result;
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    ForEachAssetLocked([&](const GUID& guid, const AssetMetadata& metadata)
    {
        if (metadata.Type == type)
        {
            result.push_back(guid);
        }
    });
    return result;
}

Vector<GUID> AssetRegistry::GetProjectAssetsByType(AssetType type) const
{
    Vector<GUID> result;
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const SourceEntry* project = m_ProjectSource.get();
    if (!project)
        return result;
    ForEachAssetLocked([&](const GUID& guid, const AssetMetadata& metadata)
    {
        if (metadata.Type == type && FindSourceForPath(metadata.Path) == project)
            result.push_back(guid);
    });
    return result;
}

AssetIndexRecord ToAssetIndexRecord(const AssetMetadata& metadata)
{
    AssetIndexRecord record;
    record.Guid = metadata.Guid;
    record.Type = metadata.Type;
    record.TypeId = metadata.TypeId;
    record.Path = metadata.Path;
    record.Name = metadata.Name;
    record.Extension = metadata.Extension;
    record.LastModified = metadata.LastModified;
    record.FileSize = metadata.FileSize;
    return record;
}

Vector<AssetIndexRecord> AssetRegistry::GetAssetIndexSnapshot() const
{
    Vector<AssetIndexRecord> result;
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    result.reserve(m_AssetCount.load(std::memory_order_relaxed));
    ForEachAssetLocked([&](const GUID& guid, const AssetMetadata& metadata)
    {
        AssetIndexRecord record = ToAssetIndexRecord(metadata);
        // The map key is the identity; metadata.Guid is a copy of it that a
        // partially-populated row could leave null.
        record.Guid = guid;
        result.push_back(std::move(record));
    });
    return result;
}

// GetIgnoreRulesSnapshot -- see new implementation above (near legacy wrappers)

bool AssetRegistry::IsAssetRegistered(const GUID& guid) const
{
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    return FindAssetLocked(guid) != nullptr;
}

bool AssetRegistry::IsAssetRegistered(const std::filesystem::path& path) const
{
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        if (FindGuidAtPathLocked(path) != nullptr)
            return true;
    }
    const std::optional<std::filesystem::path> resolved = TryResolveIntoSource(path);
    return resolved && IsAssetRegistered(*resolved);
}

size_t AssetRegistry::GetAssetCount() const
{
    // S12: lock-free — see m_AssetCount's contract in the header. Exact at
    // every operation boundary; never blocks behind mount-family writers.
    return m_AssetCount.load(std::memory_order_relaxed);
}

std::vector<std::filesystem::path> AssetRegistry::GetRegisteredAssetPaths() const
{
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    std::vector<std::filesystem::path> out;
    out.reserve(m_AssetCount.load(std::memory_order_relaxed));
    ForEachAssetLocked([&](const GUID&, const AssetMetadata& metadata) { out.push_back(metadata.Path); });
    return out;
}

GUID AssetRegistry::ResolveSessionAlias(const GUID& guid) const
{
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    return ChaseSessionAliasLocked(guid);
}

GUID AssetRegistry::ResolveGuid(const GUID& guid) const
{
    if (guid.IsNull())
        return guid;

    // E6a: redirect-free registries resolve to identity without touching
    // the store.
    if (!HasRedirects())
        return guid;

    // The shared lock is held across the chase: the scene read calls this on a worker, and
    // UnregisterSource and RebindSource take the unique lock before they destroy the store.
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const SourceEntry* const source = FindSourceWithRedirectLocked(guid);
    if (!source)
        return guid;
    const GUID resolved =
        AssetDatabase::ChaseRedirectChain(*source->Store, guid, AssetDatabase::RedirectTargetCheck::None, {}).Final;
    if (resolved == guid)
        return guid;
    // A save writes the result. When the chain end finds another file than `guid` does, or none, the asset's own
    // GUID is the one that still finds it later.
    GUID chainEnd;
    const AssetMetadata* asset = FindAssetMetadataLocked(guid, chainEnd);
    const AssetMetadata* atEnd = asset ? FindAssetMetadataLocked(resolved, chainEnd) : nullptr;
    return asset && (!atEnd || atEnd->Path != asset->Path) ? asset->Guid : resolved;
}

GUID AssetRegistry::ResolveRecordGuid(const GUID& guid) const
{
    // The reverse step reads every source's store, not only the project's; the record lookup also
    // follows the session remaps.
    if (guid.IsNull() || (!HasRedirects() && !m_HasGuidRemaps.load(std::memory_order_relaxed)))
        return guid;
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    GUID chainEnd;
    const AssetMetadata* md = FindAssetMetadataLocked(guid, chainEnd);
    return md ? md->Guid : chainEnd;
}

GUID AssetRegistry::GetDerivedAssetGUID(const std::filesystem::path& path) const
{
    // The same derivation as the redirect of TryRenameAssetPath, with the caller's spelling of the path.
    const std::filesystem::path projectRoot = GetAssetRoot();
    std::string canonical;
    if (path.empty() || !AssetPaths::TryMakeCanonicalRelativePath(
                            projectRoot, path.is_relative() ? projectRoot / path : path, canonical))
        return GUID::Null();
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    if (!m_ProjectSource || !m_ProjectSource->DerivedIdentity)
        return GUID::Null();
    return DeriveSourceScopedGuid(m_ProjectSource->NamespaceGuid, m_ProjectSource->Alias, canonical);
}

std::vector<GUID> AssetRegistry::FindRedirectsTo(const GUID& resolvedGuid) const
{
    if (resolvedGuid.IsNull() || !HasRedirects())
        return {};

    // Pinned, and read without the lock: another thread can close the project meanwhile, and the stores live until
    // each one is read.
    std::vector<SharedPtr<SourceEntry>> sources;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        sources.push_back(m_ProjectSource);
        if (m_OtherSourceHasRedirects.load(std::memory_order_relaxed))
        {
            for (const auto& source : m_Sources)
            {
                if (source != m_ProjectSource)
                    sources.push_back(source);
            }
        }
    }
    std::vector<GUID> guids;
    for (const auto& source : sources)
    {
        if (!source || !source->HasStore())
            continue;
        const std::vector<GUID> fromSource = source->Store->FindRedirectSourcesTo(resolvedGuid);
        guids.insert(guids.end(), fromSource.begin(), fromSource.end());
    }
    return guids;
}

GUID AssetRegistry::ResolveByAlias(std::string_view aliasUrl) const
{
    const auto colonPos = aliasUrl.find(':');
    if (colonPos == std::string_view::npos || colonPos == 0)
        return GUID{};

    const std::string_view alias = aliasUrl.substr(0, colonPos);
    const std::string_view relPath = aliasUrl.substr(colonPos + 1);
    if (relPath.empty())
        return GUID{};

    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const SourceEntry* source = FindSourceByAlias(alias);
    if (!source)
        return GUID{};

    const std::optional<std::filesystem::path> relativePath = PathFromUtf8IfValid(relPath);
    if (!relativePath)
        return GUID{};

    // Probe with the normalized key that the maps use, so the case of an alias URL does not matter on Windows.
    const std::string pathKey = AssetPath(source->Root / *relativePath).Key();

    const GUID* bound = FindPathGuidLocked(pathKey);
    if (!bound)
        return GUID{};

    // Verify the asset is actually owned by the requested source. Prevents
    // returning a project-mount asset for a `editor:` URL when the same path
    // exists under both mounts.
    auto ownerIt = m_AssetSourceOwner.find(pathKey);
    if (ownerIt != m_AssetSourceOwner.end() && ownerIt->second != alias)
        return GUID{};

    return *bound;
}

Vector<GUID> AssetRegistry::RefreshDependencies(const GUID& assetGuid)
{
    // Null targets are path-form edges that resolved to nothing: not dependencies.
    const std::vector<DepEdge> edges = RefreshDependencyEdges(assetGuid);
    Vector<GUID> out;
    out.reserve(edges.size());
    for (const DepEdge& edge : edges)
        if (!edge.Target.IsNull())
            out.push_back(edge.Target);
    return out;
}

std::vector<DepEdge> AssetRegistry::RefreshDependencyEdges(const GUID& namedGuid)
{
    // A file can name the asset by a GUID that a redirect leads away from. The edges are under the GUID of the record.
    const GUID assetGuid = ResolveRecordGuid(namedGuid);
    // A parser that handles the format gives edges with a kind and a field locator. Other files go
    // through the syntactic GUID and path scanner, which gives targets only.
    AssetMetadata md;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        const AssetMetadata* found = FindAssetLocked(assetGuid);
        if (!found)
            return {};
        md = *found;
    }

    std::vector<DepEdge> parserEdges;
    std::string parseError;
    const bool parserHandled =
        TryExtractParserDepEdges(m_ParserRegistry, assetGuid, md, GetSourceRootOf(md.Path), parserEdges, parseError);

    AssetDependencyInfo info(assetGuid, md.Type);
    if (parserHandled)
    {
        // Resolve path-form parser edges to GUIDs. The dep graph's walkers
        // (GetDependencies, the build collector) consume GUID-form rows only —
        // an edge left as a bare TargetPath would persist but never
        // materialize downstream, silently dropping scene→material /
        // material→shader chains authored by path.
        const std::filesystem::path assetRoot = GetAssetRoot();
        for (DepEdge& e : parserEdges)
        {
            if (!e.Target.IsNull() || e.TargetPath.empty())
                continue;
            const std::optional<std::filesystem::path> targetPath = PathFromUtf8IfValid(e.TargetPath);
            if (!targetPath)
            {
                WarnNonUtf8DependencyPath(md.Path, e.FieldLocator);
                continue;
            }
            std::filesystem::path abs = *targetPath;
            std::error_code ec;
            // An export ships only files inside an asset source: an absolute path outside them is refused unread.
            if (abs.is_absolute() && !IsInsideAssetSource(abs))
            {
                WarnFileOutsideProject(md.Path, abs);
                continue;
            }
            if (abs.is_relative())
            {
                if (AssetPathSyntax::WarnIfColonAfterPrefix(abs))
                    continue;
                // The project root, then the referrer's own folder (a scene names a resource relative to its own
                // folder, as SceneIO's ResolveAuthoredAssetPath reads it), then the other mounts (an
                // editor-mount pipeline names editor-mount textures by path).
                std::filesystem::path candidate =
                    assetRoot.empty() ? std::filesystem::path{} : (assetRoot / abs).lexically_normal();
                if (candidate.empty() || !std::filesystem::exists(candidate, ec))
                {
                    candidate = (md.Path.OnDisk().parent_path() / abs).lexically_normal();
                    if (!std::filesystem::exists(candidate, ec))
                    {
                        std::filesystem::path acrossMounts = ResolveRelativeAssetPath(abs);
                        if (!acrossMounts.empty())
                            candidate = std::move(acrossMounts);
                    }
                }
                abs = std::move(candidate);
            }
            if (!std::filesystem::exists(abs, ec))
            {
                Logger::Log::Debug(
                    "AssetRegistry: dependency path '{}' of '{}' did not resolve to a file",
                    e.TargetPath, PathToUtf8(md.Path));
                continue;
            }
            // An export ships only files inside an asset source, so an edge to a file outside them is refused.
            if (!IsInsideAssetSource(abs))
            {
                WarnFileOutsideProject(md.Path, abs);
                continue;
            }
            const GUID g = GetOrCreateAssetGUID(abs);
            if (g.IsNull())
                continue;
            // An edge has a GUID or a path, and the cache does not store an edge that has both (IsValidDepEdge).
            e.Target = ResolveGuid(g);
            e.TargetPath.clear();
        }

        // Hydrate AssetDependencyInfo from parser edges so the
        // in-memory metadata cache stays consistent (DependencyPaths
        // is left empty: parser path refs were resolved above).
        info.Dependencies.reserve(parserEdges.size());
        for (const auto& e : parserEdges)
            info.Dependencies.push_back(e.Target);
    }
    else
    {
        info = AssetDependencyExtractor::ExtractDependencies(md);
        AssetDependencyExtractor::ResolveDependencyPathsToGuids(info, md, *this);
    }

    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        if (AssetMetadata* target = FindAssetMutableLocked(assetGuid))
        {
            target->Dependencies = info.Dependencies;
            target->DependencyPaths.clear();
            for (const auto& p : info.DependencyPaths)
                target->DependencyPaths.push_back(p);
            target->DependenciesExtracted = true;
            // The error is kept with the edges it explains: it holds until the next extraction of this asset.
            if (parseError.empty())
                m_DependencyParseErrors.erase(assetGuid);
            else
                m_DependencyParseErrors.insert_or_assign(assetGuid, std::move(parseError));
        }
    }
    // Persist to SQLite outside the exclusive lock to avoid blocking readers during I/O.
    {
        std::shared_lock<std::shared_mutex> cacheLock(m_RegistryMutex);
        if (auto* cache = ProjectCache())
        {
            if (parserHandled)
                (void)cache->ReplaceDependencies(assetGuid, parserEdges, nullptr);
            else
                (void)cache->ReplaceDependencies(assetGuid, info.Dependencies, nullptr);
        }
    }

    // Return the freshly extracted edges directly, so the result does not depend on the cache.
    if (parserHandled)
        return parserEdges;
    std::vector<DepEdge> edges;
    edges.reserve(info.Dependencies.size());
    for (const GUID& dep : info.Dependencies)
    {
        DepEdge edge;
        edge.Referrer = assetGuid;
        edge.Target = dep;
        edges.push_back(std::move(edge));
    }
    return edges;
}

std::string AssetRegistry::GetDependencyParseError(const GUID& namedGuid) const
{
    const GUID assetGuid = ResolveRecordGuid(namedGuid); // as in RefreshDependencyEdges
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const auto it = m_DependencyParseErrors.find(assetGuid);
    return it != m_DependencyParseErrors.end() ? it->second : std::string{};
}

Vector<GUID> AssetRegistry::GetDependencies(const GUID& namedGuid)
{
    const GUID assetGuid = ResolveRecordGuid(namedGuid); // as in RefreshDependencyEdges
    // Lazy dependency extraction: if the asset's dependencies were not extracted
    // during the startup scan (skipped for performance), extract them on first
    // query — and return that fresh result directly, so the answer never depends
    // on whether a SQLite cache is configured to round-trip it.
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        const AssetMetadata* found = FindAssetLocked(assetGuid);
        if (found && !found->DependenciesExtracted)
        {
            readLock.unlock();
            return RefreshDependencies(assetGuid);
        }
    }

    AssetDatabase::IAssetDbCache* cache = nullptr;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        cache = ProjectCache();
    }
    if (!cache)
    {
        // No cache DB (in-memory registries, some tests, cacheless mounts):
        // serve the extraction recorded on the metadata itself.
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        const AssetMetadata* found = FindAssetLocked(assetGuid);
        if (!found)
            return {};
        Vector<GUID> out;
        out.reserve(found->Dependencies.size());
        for (const GUID& dep : found->Dependencies)
            if (!dep.IsNull())
                out.push_back(dep);
        return out;
    }
    return cache->GetDependencies(assetGuid);
}

Vector<GUID> AssetRegistry::GetDependents(const GUID& assetGuid) const
{
    AssetDatabase::IAssetDbCache* cache = nullptr;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        cache = ProjectCache();
    }
    if (!cache)
    {
        return {};
    }
    Vector<GUID> out;
    cache->IterateDependents(assetGuid, [&out](const GUID& referrer) {
        out.push_back(referrer);
        return true;
    });
    return out;
}

GUID AssetRegistry::ResolvePathTarget(std::string_view canonicalRel) const
{
    if (canonicalRel.empty())
        return GUID::Null();

    const std::optional<std::filesystem::path> relativePath = PathFromUtf8IfValid(canonicalRel);
    if (!relativePath)
        return GUID::Null();

    // Iterate registered sources in priority order; first mount that has the
    // path registered wins. Mirrors GetOrCreateAssetGUID so dep edges authored
    // against either project or editor mount resolve correctly.
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    if (!m_Initialized)
        return GUID::Null();
    for (const auto& src : m_Sources)
    {
        if (!src)
            continue;
        if (const GUID* bound = FindPathGuidLocked(AssetPath(src->Root / *relativePath).Key()))
            return *bound;
    }
    return GUID::Null();
}

std::vector<DepEdge> AssetRegistry::GetResolvedDependencyEdges(const GUID& assetGuid) const
{
    AssetDatabase::IAssetDbCache* cache = nullptr;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        cache = ProjectCache();
    }
    if (!cache)
        return {};

    std::vector<DepEdge> edges = cache->GetDependencyEdges(assetGuid);
    // Upgrade path-form edges to GUID-form where the path resolves. Edges
    // that don't resolve are left unchanged — caller treats those as missing
    // references.
    for (DepEdge& edge : edges)
    {
        if (edge.Target.IsNull() && !edge.TargetPath.empty())
        {
            const GUID resolved = ResolvePathTarget(edge.TargetPath);
            if (!resolved.IsNull())
                edge.Target = resolved;
        }
    }
    return edges;
}

Vector<AssetRegistry::MissingAssetInfo> AssetRegistry::GetMissingAssets() const
{
    AssetDatabase::IAssetStore* store = nullptr;
    AssetDatabase::IAssetDbCache* cache = nullptr;
    std::filesystem::path assetRoot;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        store = ProjectStore();
        cache = ProjectCache();
        assetRoot = ProjectRoot();
    }

    Vector<MissingAssetInfo> out;
    if (!store)
        return out;

    // A tombstone rests in one of two places depending on the mount's identity
    // scheme: the journaled record flag under Stored identity, the per-machine
    // cache's ghost set under Derived, where the git-shared journal carries no
    // disk observations at all. Read both — a caller asking what is missing
    // means the question, not one residence's answer to it.
    //
    // Dedup is structural rather than a filter: the store record is the unit of
    // the result, so a record flagged in both residences yields exactly one
    // entry. A cache ghost row with no store record behind it is deliberately
    // not surfaced — it has no path or type to report and is residue from an
    // interrupted removal, not an asset the user lost.
    std::unordered_set<GUID> cacheMissing;
    if (cache)
    {
        const std::vector<GUID> ghosts = cache->EnumerateMissingAssets();
        cacheMissing.insert(ghosts.begin(), ghosts.end());
    }

    // AssetStore_TextJsonl implements EnumerateAssets; use interface.
    const std::vector<AssetDatabase::AssetRecord> records = store->EnumerateAssets();
    out.reserve(records.size());

    for (const auto& rec : records)
    {
        if (rec.guid.IsNull())
            continue;
        if (!rec.missing && cacheMissing.count(rec.guid) == 0)
            continue;

        MissingAssetInfo mi{};
        mi.guid = rec.guid;
        mi.type = rec.type;
        mi.lastKnownPath = AssetPath::Absolute(assetRoot / PathFromUtf8(rec.path));
        mi.dependentCount = cache ? cache->CountDependents(rec.guid) : 0;
        out.push_back(std::move(mi));
    }

    return out;
}

// ============================================================================
// Provenance: importer-time produced -> producer relationships.
// ============================================================================

namespace
{

// Lazy-populate the in-memory provenance cache from the project source's
// SQLite cache. Caller must hold m_RegistryMutex (writer lock for the
// populate, since both maps are mutated).
//
// Populates once per registry lifetime. Subsequent calls under the same
// lock are no-ops.
void PopulateProvenanceCacheLocked(
    AssetDatabase::IAssetDbCache* cache,
    HashMap<GUID, GUID>& producer,
    HashMap<GUID, Vector<GUID>>& produced,
    bool& populatedFlag)
{
    if (populatedFlag)
        return;
    populatedFlag = true; // Set early so a re-entrant call short-circuits.

    if (!cache)
        return;

    // EnumerateAllProvenance returns flat (produced, producer, importer_id)
    // rows. We need to populate two maps: 1:1 produced->producer and 1:N
    // producer->produced[]. The grouping is one pass over the row vector.
    auto rows = cache->EnumerateAllProvenance();
    producer.reserve(rows.size());
    for (const auto& row : rows)
    {
        if (row.Produced.IsNull() || row.Producer.IsNull())
            continue;
        producer.emplace(row.Produced, row.Producer);
        produced[row.Producer].push_back(row.Produced);
    }
}

// Remove `produced` from m_ProvenanceProduced[producer] vector. Used on
// re-register (when produced is reassigned to a new producer) and on
// unregister.
void EraseProducedFromProducerListLocked(
    HashMap<GUID, Vector<GUID>>& produced,
    const GUID& producer,
    const GUID& target)
{
    auto it = produced.find(producer);
    if (it == produced.end())
        return;
    auto& vec = it->second;
    vec.erase(std::remove(vec.begin(), vec.end(), target), vec.end());
    if (vec.empty())
        produced.erase(it);
}

} // namespace

bool AssetRegistry::RegisterProvenance(const GUID& produced,
                                       const GUID& producer,
                                       std::string_view importerId)
{
    if (produced.IsNull() || producer.IsNull() || produced == producer)
        return false;

    auto pinned = ProjectSourcePinned();
    if (!pinned || !pinned->Cache)
    {
        Logger::Log::Warning("AssetRegistry::RegisterProvenance: project source has no cache; "
                             "skipping provenance for {} <- {}",
                             produced.ToString(), producer.ToString());
        return false;
    }

    // Hold writer lock across both the SQLite mutation and the in-memory
    // map update so a concurrent reader can't observe a half-applied state.
    std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);

    // Validate both GUIDs are registered in this session.
    if (!FindAssetLocked(produced) || !FindAssetLocked(producer))
    {
        Logger::Log::Warning("AssetRegistry::RegisterProvenance: produced ({}) or producer ({}) "
                             "is not registered; rejecting",
                             produced.ToString(), producer.ToString());
        return false;
    }

    PopulateProvenanceCacheLocked(pinned->Cache.get(),
                                  m_ProvenanceProducer,
                                  m_ProvenanceProduced,
                                  m_ProvenanceCachePopulated);

    std::string err;
    if (!pinned->Cache->RegisterProvenance(produced, producer, importerId, &err))
    {
        Logger::Log::Warning("AssetRegistry::RegisterProvenance: SQLite write failed: {}", err);
        return false;
    }

    // Update in-memory maps. If `produced` was previously assigned to a
    // different producer, remove it from that producer's list first.
    auto existing = m_ProvenanceProducer.find(produced);
    if (existing != m_ProvenanceProducer.end() && existing->second != producer)
    {
        EraseProducedFromProducerListLocked(m_ProvenanceProduced, existing->second, produced);
    }
    m_ProvenanceProducer[produced] = producer;
    auto& vec = m_ProvenanceProduced[producer];
    if (std::find(vec.begin(), vec.end(), produced) == vec.end())
        vec.push_back(produced);

    return true;
}

void AssetRegistry::UnregisterProvenance(const GUID& produced)
{
    if (produced.IsNull())
        return;

    auto pinned = ProjectSourcePinned();
    if (!pinned || !pinned->Cache)
        return;

    std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
    PopulateProvenanceCacheLocked(pinned->Cache.get(),
                                  m_ProvenanceProducer,
                                  m_ProvenanceProduced,
                                  m_ProvenanceCachePopulated);

    (void)pinned->Cache->UnregisterProvenance(produced, nullptr);

    auto it = m_ProvenanceProducer.find(produced);
    if (it == m_ProvenanceProducer.end())
        return;
    const GUID producer = it->second;
    m_ProvenanceProducer.erase(it);
    EraseProducedFromProducerListLocked(m_ProvenanceProduced, producer, produced);
}

Vector<GUID> AssetRegistry::GetProducedAssets(const GUID& producer) const
{
    if (producer.IsNull())
        return {};

    auto pinned = ProjectSourcePinned();
    if (!pinned || !pinned->Cache)
        return {};

    // Lazy populate requires a writer lock — drop the const briefly so the
    // populate can run, then read under the same lock.
    std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
    PopulateProvenanceCacheLocked(pinned->Cache.get(),
                                  const_cast<HashMap<GUID, GUID>&>(m_ProvenanceProducer),
                                  const_cast<HashMap<GUID, Vector<GUID>>&>(m_ProvenanceProduced),
                                  const_cast<bool&>(m_ProvenanceCachePopulated));

    auto it = m_ProvenanceProduced.find(producer);
    if (it == m_ProvenanceProduced.end())
        return {};
    return Vector<GUID>(it->second.begin(), it->second.end());
}

GUID AssetRegistry::GetProducer(const GUID& produced) const
{
    if (produced.IsNull())
        return GUID::Null();

    auto pinned = ProjectSourcePinned();
    if (!pinned || !pinned->Cache)
        return GUID::Null();

    std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
    PopulateProvenanceCacheLocked(pinned->Cache.get(),
                                  const_cast<HashMap<GUID, GUID>&>(m_ProvenanceProducer),
                                  const_cast<HashMap<GUID, Vector<GUID>>&>(m_ProvenanceProduced),
                                  const_cast<bool&>(m_ProvenanceCachePopulated));

    auto it = m_ProvenanceProducer.find(produced);
    if (it == m_ProvenanceProducer.end())
        return GUID::Null();
    return it->second;
}

// ----------------------------------------------------------------------------
// Aggressive-tombstone-cleanup cascade.
//
// Given a recently-removed (or about-to-be-removed) GUID, walks its outgoing
// dep edges and recursively removes the rows of deleted files that nothing
// needs any more. A row is eligible for cleanup when:
//   - the registry holds no asset with its GUID or its path: a file that is
//     there keeps its row, also when nothing references it
//   - IterateDependents (GUID-form) finds no referrer in m_Assets
//     (i.e. every referrer is either tombstoned or never registered)
//   - IterateDependentsByPath (path-form) finds no referrer at all
//   - EnumerateProducedAssets is empty (no provenance children)
//
// Iterative + visited set so cycles are bounded. Acquires the writer lock
// per-iteration, so no file registers between the check and the removal;
// the cache mutex is taken transiently inside each cache call.
//
// Caller invariant: must NOT hold m_RegistryMutex on entry. The cleanup
// path itself does not call any registry method that would re-acquire it.
// ----------------------------------------------------------------------------
void AssetRegistry::CleanupOrphanedDependenciesCascade(const GUID& startGuid,
                                                       AssetDatabase::IAssetStore* store,
                                                       AssetDatabase::IAssetDbCache* cache)
{
    if (startGuid.IsNull() || !store || !cache)
        return;

    // Visited set bounds the walk on cycles.
    std::unordered_set<GUID> visited;
    std::vector<GUID> queue;
    queue.push_back(startGuid);

    while (!queue.empty())
    {
        const GUID guid = queue.back();
        queue.pop_back();
        if (!visited.insert(guid).second)
            continue;

        // Acquire writer lock for each step; eligibility check + mutation
        // atomically under the same lock so concurrent RegisterAsset can't
        // race with us.
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);

        AssetDatabase::AssetRecord rec{};
        if (!store->TryGetAsset(guid, rec))
            continue; // nothing to clean

        // The file is there. After a rename and a restart its row still has the GUID from before the rename, and the
        // registry has the asset under another one, so the path decides too.
        if (FindAssetLocked(guid) != nullptr || FindGuidAtPathLocked(PathFromUtf8(rec.path)) != nullptr)
            continue;

        // Eligibility check 1: GUID-form referrers. Stream + early-exit on
        // first live referrer (in m_Assets). Tombstones / orphan edges have
        // referrers that aren't in m_Assets, so they don't count.
        bool hasLiveReferrer = false;
        cache->IterateDependents(guid, [&](const GUID& referrer) {
            if (FindAssetLocked(referrer) != nullptr)
            {
                hasLiveReferrer = true;
                return false; // stop
            }
            return true;
        });
        if (hasLiveReferrer)
            continue;

        // Eligibility check 2: path-form referrers. Any match disqualifies.
        if (!rec.path.empty())
        {
            bool hasPathReferrer = false;
            cache->IterateDependentsByPath(rec.path, [&](const GUID&) {
                hasPathReferrer = true;
                return false; // stop on first hit
            });
            if (hasPathReferrer)
                continue;
        }

        // Eligibility check 3: provenance children. Don't auto-remove a
        // producer that still has produced sidecars.
        if (!cache->EnumerateProducedAssets(guid).empty())
            continue;

        // Eligible. Capture outgoing edges BEFORE removal so we can recurse
        // on them. cache->RemoveAsset clears both edge directions in the
        // deps table atomically, so the cleared outgoing list is gone after
        // the call returns — the captured copy is what we recurse on.
        std::vector<GUID> outgoing = cache->GetDependencies(guid);

        // Remove from authoritative store + cache (deps both directions
        // drop atomically inside cache->RemoveAsset) + provenance.
        (void)store->RemoveAsset(guid, nullptr);
        (void)cache->RemoveAsset(guid, nullptr);

        // Provenance row drops alongside the SQLite asset row (mirrors the
        // existing deregistration hook). Inline rather than calling
        // UnregisterProvenance — we already hold the writer lock, and the
        // wrapper would try to re-acquire it. The in-memory map cleanup
        // skips PopulateProvenanceCacheLocked: if the cache wasn't yet
        // populated, the maps are empty (no-op find), and the SQLite delete
        // alone is correct — next Populate reads the post-deletion state.
        auto producerIt = m_ProvenanceProducer.find(guid);
        if (producerIt != m_ProvenanceProducer.end())
        {
            const GUID producerOfRemoved = producerIt->second;
            m_ProvenanceProducer.erase(producerIt);
            auto producedListIt = m_ProvenanceProduced.find(producerOfRemoved);
            if (producedListIt != m_ProvenanceProduced.end())
            {
                auto& vec = producedListIt->second;
                vec.erase(std::remove(vec.begin(), vec.end(), guid), vec.end());
                if (vec.empty())
                    m_ProvenanceProduced.erase(producedListIt);
            }
        }
        (void)cache->UnregisterProvenance(guid, nullptr);

        writeLock.unlock();

        // Queue outgoing GUIDs for re-evaluation. Each is a potential orphan
        // now that one of its referrers (us) is gone.
        for (const GUID& o : outgoing)
        {
            if (!o.IsNull() && visited.find(o) == visited.end())
                queue.push_back(o);
        }
    }
}

bool AssetRegistry::AddRedirect(const GUID& from, const GUID& to)
{
    if (from.IsNull() || to.IsNull() || from == to)
    {
        return false;
    }

    AssetDatabase::IAssetStore* store = nullptr;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        store = ProjectStore();
    }
    if (!store)
        return false;
    if (!store->AddRedirect(from, to, nullptr))
        return false;
    SetRedirectFlag(m_ProjectHasRedirects, true);
    if (auto pinnedDirty = ProjectSourcePinned())
        pinnedDirty->StoreDirty.store(true, std::memory_order_relaxed);
    return true;
}

bool AssetRegistry::RemoveRedirect(const GUID& from)
{
    if (from.IsNull())
        return false;
    AssetDatabase::IAssetStore* store = nullptr;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        store = ProjectStore();
    }
    if (!store)
        return false;
    const bool ok = store->RemoveRedirect(from, nullptr);
    if (ok)
    {
        {
            std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
            RefreshProjectRedirectFlagLocked();
        }
        if (auto pinnedDirty = ProjectSourcePinned())
            pinnedDirty->StoreDirty.store(true, std::memory_order_relaxed);
    }
    return ok;
}

namespace
{
static bool FixupTextFileReplaceGuid(const std::filesystem::path& path,
                                    const GUID& from,
                                    const GUID& to,
                                    bool& outChanged)
{
    outChanged = false;

    std::string content;
    if (!ReadFileTextShared(path, content))
        return false;

    // GUID pattern: 8-4-4-4-12 with optional dashes; case-insensitive.
    static const std::regex guidPattern(R"(\b[0-9a-fA-F]{8}-?[0-9a-fA-F]{4}-?[0-9a-fA-F]{4}-?[0-9a-fA-F]{4}-?[0-9a-fA-F]{12}\b)");

    std::string out;
    out.reserve(content.size());

    size_t last = 0;
    for (std::sregex_iterator it(content.begin(), content.end(), guidPattern), end; it != end; ++it)
    {
        const auto& m = *it;
        const size_t pos = static_cast<size_t>(m.position());
        const size_t len = static_cast<size_t>(m.length());

        out.append(content, last, pos - last);

        const std::string matched = m.str();
        GUID g(matched);
        if (g == from)
        {
            const bool hadDash = matched.find('-') != std::string::npos;
            bool anyUpper = false;
            for (char c : matched)
            {
                if (c >= 'A' && c <= 'F')
                {
                    anyUpper = true;
                    break;
                }
            }

            const std::string repl = hadDash ? to.ToString() : to.ToCompactString();
            if (anyUpper)
                out.append(ToUpperAscii(repl));
            else
                out.append(repl);
            outChanged = true;
        }
        else
        {
            out.append(matched);
        }

        last = pos + len;
    }

    out.append(content, last, std::string::npos);

    if (!outChanged)
    {
        return true;
    }

    // A new file takes the place of the old one, so a write that fails keeps the user's file whole.
    return FileSystem::ReplaceFileContents(path, out);
}
} // namespace

size_t AssetRegistry::ExtractPendingDependencies()
{
    std::vector<GUID> pending;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        const SourceEntry* project = m_ProjectSource.get();
        if (!project)
            return 0;

        // Project-owned assets only. RefreshDependencies writes its edges to
        // the PROJECT cache whatever mount the asset came from, so extracting
        // an editor-mount or package asset here would file its edges under a
        // GUID that cache does not own — the same leak the batch registration
        // path routes around at RegisterAssetMetadataBatch. That is a
        // pre-existing hole in RefreshDependencies and not this call's to fix;
        // what this call must not do is widen it to every mounted asset. The
        // project cache is also the only index the redirect sweep reads, so
        // these are exactly the assets whose edges it needs.
        ForEachAssetLocked([this, project, &pending](const GUID& guid, const AssetMetadata& md)
                           {
                               if (guid.IsNull() || md.DependenciesExtracted)
                                   return;
                               if (FindSourceForPath(md.Path) != project)
                                   return;
                               pending.push_back(guid);
                           });
    }

    // Collect first, extract second: RefreshDependencies takes the registry
    // lock itself (and the writer lock, to stamp the record), so it cannot run
    // inside the walk.
    for (const GUID& guid : pending)
        (void)RefreshDependencies(guid);
    return pending.size();
}

size_t AssetRegistry::FixUpRedirects()
{
    AssetDatabase::IAssetStore* store = nullptr;
    AssetDatabase::IAssetDbCache* cache = nullptr;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        store = ProjectStore();
        cache = ProjectCache();
    }
    if (!store || !cache)
    {
        return 0;
    }

    const std::vector<AssetDatabase::RedirectRecord> redirects = store->EnumerateRedirects();
    if (redirects.empty())
    {
        return 0;
    }

    // #1008: an empty index is not the answer "nothing references this". The
    // reverse dependency index has no lazy-populate path of its own — only a
    // forward query extracts, and the startup scan writes no edges at all — so
    // on a project nobody has run a reference query against, every source
    // below reads unreferenced and every hop retires without a referrer being
    // rewritten. Warm the index first and the emptiness means what the branch
    // assumes. This is a menu action over a project the user is looking at, so
    // paying the extraction here is affordable; the startup retention pass,
    // the class's other member, cannot pay it and keeps its own cold-cache
    // guard instead.
    if (const size_t extracted = ExtractPendingDependencies(); extracted > 0)
    {
        Logger::Log::Info("AssetRegistry::FixUpRedirects: extracted dependencies for {} asset(s) "
                          "before sweeping — the reverse index is built on demand, so an empty "
                          "referrer set is only evidence once every asset has been read",
                          extracted);
    }

    // Every target is captured before the first mutation. The sweep removes
    // hops as it goes, so a target resolved from inside the loop would chase a
    // graph this same loop has already shortened: once A -> B is dropped, a
    // later X -> A resolves to A, and X's referrers get rewritten on disk to a
    // GUID that no longer forwards anywhere. Which redirects land on that
    // outcome depends only on enumeration order.
    //
    // The chain-final target must have a store record. This sweep reads and
    // writes the project store, and the store is also the only liveness signal
    // that covers GUIDs which are not currently registered, so the store's
    // records are the right authority here rather than the resident map. A
    // recordless chain-final target means the redirect is load-bearing residue
    // (live-rename residue, derived -> stable identity): rewriting referrers to
    // it and then dropping the hop would strand exactly the references the hop
    // exists to forward. Skipping leaves such a redirect untouched. A cyclic
    // chain reports no redirection and is skipped for the same reason - cycles
    // are reported, never repaired.
    struct RedirectFixUp
    {
        GUID From;
        GUID ChainFinal;
    };
    std::vector<RedirectFixUp> fixUps;
    fixUps.reserve(redirects.size());
    std::vector<GUID> sources;
    sources.reserve(redirects.size());
    for (const auto& rr : redirects)
    {
        if (rr.from.IsNull() || rr.to.IsNull() || rr.from == rr.to)
            continue;

        const AssetDatabase::RedirectChain chain = AssetDatabase::ChaseRedirectChain(
            *store, rr.from, AssetDatabase::RedirectTargetCheck::StoreRecord, {});
        if (!chain.TargetAccepted)
            continue;

        fixUps.push_back(RedirectFixUp{rr.from, chain.Final});
        sources.push_back(rr.from);
    }

    // Collapse every chain to a single hop before the first removal. A hop this
    // sweep leaves in place (a referrer it could not rewrite) would otherwise be
    // left pointing at a GUID whose own hop the sweep removed, which turns a
    // reference that resolved correctly before the sweep into a dangling one.
    // Retargeting only shortens chains, so it cannot move a target captured
    // above.
    if (AssetDatabase::RetargetIncomingRedirects(*store, sources) > 0)
    {
        // A sweep that retargets but removes nothing still changed the store,
        // and StoreDirty is what gates the flush.
        if (auto pinnedDirty = ProjectSourcePinned())
            pinnedDirty->StoreDirty.store(true, std::memory_order_relaxed);
    }

    size_t modifiedFiles = 0;

    for (const auto& [from, chainFinal] : fixUps)
    {
        // Provenance redirect runs UNCONDITIONALLY before the dep-dependents
        // check, because provenance is independent of the dep graph. A
        // redirect that no dep edges reference could still have provenance
        // rows pointing at the source (the produced asset's parent was renamed,
        // or vice versa). Rewriting here ensures the provenance row tracks
        // the redirect target; the in-memory cache reshuffle below mirrors
        // it. Empty result is fine — RedirectProvenance returns 0 when no
        // rows match, no harm.
        //
        // Hold the writer lock across BOTH the SQLite rewrite and the
        // in-memory reshuffle — a concurrent RegisterProvenance between
        // the two would observe inconsistent state otherwise. (Cache
        // mutex order is registry-then-cache; RedirectProvenance takes
        // the cache mutex internally, no deadlock concern.)
        {
            std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
            const size_t provRowsChanged = cache->RedirectProvenance(from, chainFinal, nullptr);
            if (provRowsChanged > 0 && m_ProvenanceCachePopulated)
            {
                // Produced-side: move the (source, producer) entry to key chainFinal,
                // and rewrite vectors in m_ProvenanceProduced that name the source.
                auto producedIt = m_ProvenanceProducer.find(from);
                if (producedIt != m_ProvenanceProducer.end())
                {
                    const GUID producer = producedIt->second;
                    m_ProvenanceProducer.erase(producedIt);
                    m_ProvenanceProducer[chainFinal] = producer;
                    auto vecIt = m_ProvenanceProduced.find(producer);
                    if (vecIt != m_ProvenanceProduced.end())
                    {
                        for (GUID& g : vecIt->second)
                        {
                            if (g == from)
                                g = chainFinal;
                        }
                    }
                }

                // Producer-side: rewrite values in m_ProvenanceProducer matching the
                // source and rename the key in m_ProvenanceProduced.
                for (auto& [produced, producer] : m_ProvenanceProducer)
                {
                    if (producer == from)
                        producer = chainFinal;
                }
                auto producerKeyIt = m_ProvenanceProduced.find(from);
                if (producerKeyIt != m_ProvenanceProduced.end())
                {
                    // Extract the vector and erase from m_ProvenanceProduced
                    // BEFORE touching m_ProvenanceProduced[chainFinal]. operator[]
                    // can trigger a rehash on insertion, which would invalidate
                    // producerKeyIt; dereferencing or erasing through the
                    // invalidated iterator is UB. Move-then-erase first; insert
                    // at the new key second.
                    Vector<GUID> producedList = std::move(producerKeyIt->second);
                    m_ProvenanceProduced.erase(producerKeyIt);
                    auto& mergeTarget = m_ProvenanceProduced[chainFinal];
                    for (const GUID& g : producedList)
                    {
                        if (std::find(mergeTarget.begin(), mergeTarget.end(), g) == mergeTarget.end())
                            mergeTarget.push_back(g);
                    }
                }
            }
        }

        // This sweep's removal discriminator is the dep graph: a hop goes when
        // nothing references the source any more. It is deliberately not the
        // discriminator the registration and reconciler paths use - those
        // remove a hop when its SOURCE has a live record again, which says
        // nothing about who still points at it. The two are separate contracts
        // and are not interchangeable.
        //
        // The discriminator is only sound because the index was warmed above
        // (#1008): the reverse index is built on demand, so without that an
        // empty result here means "nobody asked", not "nobody refers".
        //
        // Collect every dependent in one pass; the rewrite loop needs the
        // full set so we can flag anySkipped accurately.
        std::vector<GUID> dependents;
        cache->IterateDependents(from, [&dependents](const GUID& g) {
            dependents.push_back(g);
            return true;
        });
        if (dependents.empty())
        {
            (void)store->RemoveRedirect(from, nullptr);
            if (auto pinnedDirty = ProjectSourcePinned())
                pinnedDirty->StoreDirty.store(true, std::memory_order_relaxed);
            continue;
        }

        bool anySkipped = false;
        for (const GUID& dep : dependents)
        {
            AssetMetadata md{};
            if (!TryGetAssetMetadata(dep, md))
            {
                anySkipped = true;
                continue;
            }

            // Only attempt fix-up for text-based assets (best-effort).
            const std::string ext = ToLowerAscii(md.Extension);

            if (!IsTextBasedAssetType(md.Type) || ext == ".spv")
            {
                anySkipped = true;
                continue;
            }

            std::error_code ec;
            if (!std::filesystem::exists(md.Path, ec) || !std::filesystem::is_regular_file(md.Path, ec))
            {
                anySkipped = true;
                continue;
            }

            bool changed = false;
            if (!FixupTextFileReplaceGuid(md.Path, from, chainFinal, changed))
            {
                anySkipped = true;
                continue;
            }

            if (changed)
                ++modifiedFiles;
            // Also for a file without the GUID: it names the asset by path, and the path can give the target of the
            // redirect now. So the check below counts only the files that still need the redirect.
            (void)RefreshDependencyEdges(md.Guid);
        }

        // If we successfully updated all applicable dependents, remove redirect when no longer referenced.
        if (cache->CountDependents(from) == 0 && !anySkipped)
        {
            (void)store->RemoveRedirect(from, nullptr);
            if (auto pinnedDirty = ProjectSourcePinned())
                pinnedDirty->StoreDirty.store(true, std::memory_order_relaxed);
        }
    }

    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        RefreshProjectRedirectFlagLocked();
    }
    return modifiedFiles;
}

void AssetRegistry::ForgetProvenanceLocked()
{
    m_ProvenanceProducer.clear();
    m_ProvenanceProduced.clear();
    m_ProvenanceCachePopulated = false;
}

bool AssetRegistry::TryRenameAssetPath(const std::filesystem::path& oldPath,
                                       const std::filesystem::path& newPath)
{
    if (oldPath.empty() || newPath.empty())
    {
        return false;
    }
    if (oldPath == newPath)
    {
        return true;
    }

    const std::filesystem::path projectRoot = GetAssetRoot();
    const AssetPath normOld = AssetPath::Absolute(
        oldPath.is_relative() ? (projectRoot / oldPath) : oldPath);
    const AssetPath normNew = AssetPath::Absolute(
        newPath.is_relative() ? (projectRoot / newPath) : newPath);

    bool replacesFileOfNoAsset = false;
    // F.1: reject if either endpoint falls under an immutable source.
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        if (const SourceEntry* srcOld = FindSourceForPath(normOld); srcOld && srcOld->IsImmutable)
        {
            Logger::Log::Warning("AssetRegistry::TryRenameAssetPath: source '{}' is immutable; "
                                 "rejecting rename from '{}'", srcOld->Alias, PathToUtf8(normOld));
            return false;
        }
        if (const SourceEntry* srcNew = FindSourceForPath(normNew); srcNew && srcNew->IsImmutable)
        {
            Logger::Log::Warning("AssetRegistry::TryRenameAssetPath: source '{}' is immutable; "
                                 "rejecting rename to '{}'", srcNew->Alias, PathToUtf8(normNew));
            return false;
        }
        const GUID* const moved = FindPathGuidLocked(normOld.Key());
        const GUID* const replaced = FindPathGuidLocked(normNew.Key());
        replacesFileOfNoAsset = moved && replaced && *moved != *replaced && !IsFileOfNoAssetLocked(*moved) &&
                                IsFileOfNoAssetLocked(*replaced);
    }
    if (!FindUsedTwin(normOld).empty())
        return false;
    if (RefuseUnusedTwin(normNew))
    {
        (void)TryUnregisterAssetByPath(normOld);
        return false;
    }
    // A save replaces the backup of the save before it. The backup is no asset, so the moved asset keeps its identity.
    if (replacesFileOfNoAsset)
        (void)TryUnregisterAssetByPath(normNew);

    // Only perform project-store updates for assets that live under the configured asset root.
    // If a file moves between persistent and non-persistent source roots, let the caller handle it as unregister+register.
    std::string canonicalOld;
    std::string canonicalNew;
    const bool oldPersistent = AssetPaths::TryMakeCanonicalRelativePath(projectRoot, normOld, canonicalOld);
    const bool newPersistent = AssetPaths::TryMakeCanonicalRelativePath(projectRoot, normNew, canonicalNew);
    if (oldPersistent != newPersistent)
    {
        return false;
    }

    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);

        const GUID* oldBinding = FindPathGuidLocked(normOld.Key());
        if (!oldBinding)
        {
            return false;
        }

        const GUID guid = *oldBinding;

        // Rename onto an already-registered destination (safe-save: write a
        // temp file, then rename it over the target) is a content replacement,
        // not an identity move. The destination keeps its GUID — consumers and
        // the reload path see the same asset with new bytes — and the source
        // entry is unregistered: its path just ceased to exist. Rebinding the
        // source entry onto the destination path instead would strand a
        // derived-identity entry at a path that derives a different GUID, so
        // the next registration of the source path (the following safe-save
        // cycle) would hit the derive-collision guard and be refused.
        if (const GUID* newBinding = FindPathGuidLocked(normNew.Key());
            newBinding && *newBinding != guid)
        {
            const GUID targetGuid = *newBinding;
            writeLock.unlock();
            Logger::Log::Debug(
                "AssetRegistry: rename '{}' -> '{}' replaces registered asset {}; "
                "keeping the target's identity and unregistering source entry {}",
                PathToUtf8(normOld), PathToUtf8(normNew), targetGuid.ToString(), guid.ToString());
            // Takes registry locks itself. Watcher events are delivered
            // serially, so the source path can't be re-registered between the
            // check above and this call in practice; a lost race self-heals on
            // the path's next Created/Modified event.
            (void)TryUnregisterAssetByPath(normOld);
            return true;
        }

        if (SourceEntry* const oldSource = oldPersistent ? m_ProjectSource.get() : FindSourceForPath(normOld);
            oldSource && GiveRowGuidOfFile(*oldSource, ProjectCache(), normOld, guid))
            ForgetProvenanceLocked();

        // The destination is not registered right now, but the authoritative
        // store may still own the destination path's derived GUID — e.g. an
        // external safe-save whose temp lingered after a failed replace: the
        // real file's Deleted outlived the watcher hold and consumed the
        // registration before the rename finally landed. Riding the source
        // GUID here would migrate the asset onto a temp-derived identity
        // (fresh GUID for the real path, original GUID dangling). Restore the
        // destination's own identity instead: a fresh registration re-derives
        // it deterministically and resurrects the store record.
        const auto findNewSource = [&]
        { return newPersistent ? m_ProjectSource.get() : FindSourceForPath(normNew); };
        SourceEntry* const source = findNewSource();
        std::string rowPath = canonicalNew;
        const bool hasRow =
            source && source->HasStore() && (newPersistent || TryMakeRowPath(*source, normNew, rowPath));
        if (const std::optional<GUID> owner =
                hasRow ? FindGuidOfDeletedFileLocked(*source, rowPath, guid) : std::nullopt;
            owner && *owner != guid) // After a rename of only the letters, the row of the new path is the row of this asset.
        {
            writeLock.unlock();
            Logger::Log::Debug(
                "AssetRegistry: rename '{}' -> '{}' lands on a path whose identity {} the "
                "store still owns; restoring it and unregistering source entry {}",
                PathToUtf8(normOld), PathToUtf8(normNew), owner->ToString(), guid.ToString());
            (void)TryUnregisterAssetByPath(normOld);
            if (!RegisterAsset(newPath))
                return false;
            // The moved asset takes the destination's GUID; its own GUID leads there, so that a
            // reference by it still finds the asset.
            writeLock.lock();
            if (SourceEntry* const current = findNewSource(); current && current->HasStore())
                AddRenameRedirectsLocked(*current, guid, *owner, SubassetDeriveKeysOf(*current->Store, guid));
            return true;
        }

        // The asset keeps its GUID until the editor closes. The next start gives the file the GUID that its new path
        // derives, so the table of its source gets a redirect to that one.
        GUID newDerived;
        GUID oldDerived;
        if (hasRow && source->DerivedIdentity)
        {
            newDerived = DeriveSourceScopedGuid(source->NamespaceGuid, source->Alias, rowPath);
            if (std::string oldRowPath; TryMakeRowPath(*source, normOld, oldRowPath))
                oldDerived = DeriveSourceScopedGuid(source->NamespaceGuid, source->Alias, oldRowPath);
        }

        // Remove old mapping first to avoid transient duplicate mapping to the same GUID.
        ErasePathMappingLocked(normOld.Key());
        RecordPathChangeLocked(normOld.Key());

        const std::string newKey = normNew.Key();
        BindPathLocked(newKey, guid);
        // A scan can hold the new path under the GUID that the path derives.
        RecordPathChangeLocked(newKey);

        // S11: a rename can cross source roots; re-attribute the index
        // membership from the old path's source to the new path's.
        UnindexResidentGuidLocked(guid);
        IndexResidentGuidLocked(guid, normNew);

        AssetMetadata* metaPtr = FindAssetMutableLocked(guid);
        if (!metaPtr)
        {
            return false;
        }

        AssetMetadata& metadata = *metaPtr;
        SetPathOfRow(metadata, normNew);
        metadata.HasKnownFile = false;
        // ClassifyAssetType locks the registry, so under the lock the classification takes no lock.
        const AssetType newType = ClassifyNormalizedPath(m_ParserRegistry, normNew);
        if (newType == AssetType::Unknown && metadata.Type != AssetType::Unknown)
        {
            erase_if(m_AssetsAtBackupNames, [&guid](const auto& entry) { return entry.second == guid; });
            m_AssetsAtBackupNames.insert_or_assign(normOld.Key(), guid);
        }
        metadata.Type = newType;
        metadata.TypeId = AssetTypeToString(newType);

        // Best-effort filesystem stats update (may fail for non-regular files).
        std::error_code ec;
        if (std::filesystem::exists(normNew, ec) && std::filesystem::is_regular_file(normNew, ec))
        {
            std::error_code ec2;
            const auto newMtime = std::filesystem::last_write_time(normNew, ec2);
            std::error_code ec3;
            const auto newSize = std::filesystem::file_size(normNew, ec3);
            // When both stats fail, nothing was read: a change number would drop a scan's good size and time.
            if (!ec2 || !ec3)
                WriteFileFactsLocked(metadata, ec2 ? metadata.LastModified : newMtime,
                                     ec3 ? metadata.FileSize : static_cast<size_t>(newSize));
        }

        // The row comes before the redirect: a save can write the table between the two, and after a crash there the
        // next start repairs a row without its redirect.
        if (hasRow)
        {
            AssetDatabase::AssetRecord rec{};
            // A deleted file gives its name away and not its settings, so its row goes before this one takes the path.
            if (const std::optional<GUID> holder = source->Store->LookupGuidByPath(rowPath);
                holder && *holder != guid && source->Store->TryGetAsset(*holder, rec) && rec.missing)
                (void)source->Store->RemoveAsset(*holder, nullptr);
            rec = {};
            if (!source->Store->TryGetAsset(guid, rec))
                rec.guid = guid;
            rec.path = rowPath;
            rec.type = metadata.Type;
            rec.typeId = metadata.TypeId;
            rec.missing = false;
            (void)NoteRename(*source, rec);
            (void)source->Store->UpsertAsset(rec, nullptr);
            source->StoreDirty.store(true, std::memory_order_relaxed);
            if (source->Cache)
                (void)source->Cache->UpsertAsset(rec, nullptr);
        }

        if (!newDerived.IsNull())
        {
            const Vector<String> subassetKeys = SubassetDeriveKeysOf(*source->Store, guid);
            // A scene that was saved since the last rename has the GUID of the old path, which leads to the asset's own
            // GUID, so it follows each later rename. One that has a redirect carries references to the asset that had
            // the path before.
            if (!oldDerived.IsNull() && oldDerived != guid && oldDerived != newDerived &&
                !source->Store->ResolveRedirect(oldDerived))
                AddRenameRedirectsLocked(*source, oldDerived, guid, subassetKeys);
            // A move back to the path that derives this asset's GUID ends the redirect of the move away, and its
            // cascades. Hops into the GUID stay: they lead to this asset again. The redirects of the new path's GUID
            // stay too: they carry references to the asset that left the path.
            if (newDerived == guid)
                RemoveOwnRedirectsLocked(*source, guid, subassetKeys);
            else
                AddRenameRedirectsLocked(*source, guid, newDerived, subassetKeys);
        }
    }

    return true;
}

void AssetRegistry::EraseAssetRecordLocked(const GUID& guid, const AssetPath& path)
{
    const std::string pathKey = path.Key();
    m_AssetSourceOwner.erase(pathKey);
    ErasePathMappingLocked(pathKey);
    RecordPathChangeLocked(pathKey);
    UnindexResidentGuidLocked(guid);
    if (EraseAssetEntryLocked(guid))
        ApplyAssetCountDelta(-1);
}

std::filesystem::path AssetRegistry::FindBackupOf(const std::filesystem::path& path,
                                                  const std::filesystem::path& previousName) const
{
    const std::string key = AssetPath(path).Key();
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    const auto left = m_AssetsAtBackupNames.find(key);
    if (left == m_AssetsAtBackupNames.end() || FindPathGuidLocked(key))
        return {};
    const AssetMetadata* const asset = FindAssetPrimaryLocked(left->second);
    if (!asset || asset->Type != AssetType::Unknown)
        return {};
    if (!previousName.empty())
    {
        const GUID* const taker = FindPathGuidLocked(AssetPath(previousName).Key());
        if (taker && !IsFileOfNoAssetLocked(*taker))
            return {};
    }
    return asset->Path;
}

bool AssetRegistry::IsFileOfNoAssetLocked(const GUID& guid) const
{
    const AssetMetadata* const file = FindAssetPrimaryLocked(guid);
    if (!file || file->Type != AssetType::Unknown || DerivedGuidOfRecordPathLocked(*file) != guid)
        return false;
    // A data file such as "level.dat" has no type of its own, and code loads it by its GUID.
    if (m_ParserRegistry && m_ParserRegistry->HasParserForExtension(file->Extension))
        return false;
    const SourceEntry* const source = FindSourceForPath(file->Path);
    if (!source || !source->Store)
        return true;
    AssetDatabase::AssetRecord row{};
    return (!source->Store->TryGetAsset(guid, row) || row.kv.empty()) &&
           source->Store->FindRedirectSourcesTo(guid).empty();
}

bool AssetRegistry::TryUnregisterAssetByPath(const std::filesystem::path& path)
{
    if (path.empty())
    {
        return false;
    }

    const std::filesystem::path projectRoot = GetAssetRoot();
    AssetPath normPath = AssetPath::Absolute(path.is_relative() ? (projectRoot / path) : path);
    if (!FindUsedTwin(normPath).empty())
        return false;

    GUID guid = GUID::Null();
    AssetMetadata metadataCopy{};
    bool haveMetadata = false;

    AssetDatabase::IAssetStore* store = nullptr;
    AssetDatabase::IAssetDbCache* cache = nullptr;
    std::filesystem::path assetRoot;

    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        // F.1: reject if path is in an immutable source.
        if (const SourceEntry* src = FindSourceForPath(normPath); src && src->IsImmutable)
        {
            Logger::Log::Warning("AssetRegistry::TryUnregisterAssetByPath: source '{}' is "
                                 "immutable; rejecting unregister of '{}'",
                                 src->Alias, PathToUtf8(normPath));
            return false;
        }
        const GUID* bound = FindPathGuidLocked(normPath.Key());
        if (!bound)
        {
            return false;
        }

        guid = *bound;
        if (guid.IsNull())
        {
            return false;
        }

        if (const AssetMetadata* meta = FindAssetLocked(guid))
        {
            metadataCopy = *meta;
            haveMetadata = true;
            normPath = meta->Path; // the caller can have other letters
        }

        EraseAssetRecordLocked(guid, normPath);
        m_LastPaths.insert_or_assign(guid, normPath);

        // Store/cache pointers for post-unlock durable update.
        store = ProjectStore();
        cache = ProjectCache();
        assetRoot = ProjectRoot();
    }

    // Only project assets (under assetRoot) participate in authoritative tombstones.
    // Mounted editor assets are tracked in-memory only to avoid polluting the project database.
    std::string canonicalRel;
    const bool persistent = AssetPaths::TryMakeCanonicalRelativePath(assetRoot, normPath, canonicalRel);
    if (!persistent)
    {
        // Best-effort: mark missing in non-persistent store to preserve metadata/identity (Editor/local DB).
        SourceEntry* npSrc = nullptr;
        AssetDatabase::IAssetStore* npStore = nullptr;
        AssetDatabase::IAssetDbCache* npCache = nullptr;
        bool npTracksTombstones = true;
        bool npDerivedIdentity = false;
        {
            std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
            npSrc = FindSourceForPath(normPath);
            if (npSrc && npSrc != m_ProjectSource.get() && npSrc->HasStore())
            {
                npStore = npSrc->Store.get();
                npCache = npSrc->Cache.get();
                npTracksTombstones = npSrc->TracksTombstones;
                npDerivedIdentity = npSrc->DerivedIdentity;
            }
            else
            {
                npSrc = nullptr;
            }
        }
        // F.1: TracksTombstones=false → just remove the record outright
        // (transient/scratch mounts don't preserve identity for missing).
        if (npStore && !npTracksTombstones)
        {
            (void)npStore->RemoveAsset(guid, nullptr);
            if (npCache)
                (void)npCache->RemoveAsset(guid, nullptr);
            // Provenance lives only in the project source's cache by
            // design (H1 simplification — non-project sources are typically
            // read-only Package mounts and can't host writable rows). This
            // is the non-project deregistration path, so a provenance row
            // for `guid` shouldn't exist. Still call UnregisterProvenance
            // defensively — it's a no-op when no row exists and a one-time
            // map-clean if some future code path lands a project-source row
            // referencing a non-project GUID.
            UnregisterProvenance(guid);
            if (npSrc)
                npSrc->StoreDirty.store(true, std::memory_order_relaxed);
            return true;
        }
        if (npStore)
        {
            std::string sourceCanonicalRel;
            AssetDatabase::AssetRecord rec{};
            {
                std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
                if (TryMakeRowPath(*npSrc, normPath, sourceCanonicalRel))
                {
                    if (!npStore->TryGetAsset(guid, rec))
                    {
                        rec.guid = guid;
                        rec.type = haveMetadata ? metadataCopy.Type : AssetType::Unknown;
                        rec.typeId = haveMetadata && !metadataCopy.TypeId.empty() ? metadataCopy.TypeId : AssetTypeToString(rec.type);
                    }
                    SetRowPath(rec, sourceCanonicalRel);
                    // Residence follows the identity scheme, exactly as the
                    // reconcile pass does it: a derived mount's journal holds
                    // identity and user metadata only, so the tombstone rests
                    // in the per-machine cache and this delete leaves the
                    // git-shared file alone.
                    rec.missing = !npDerivedIdentity;
                    if (npDerivedIdentity)
                    {
                        // Keep the identity record (creating it if the delete
                        // beat registration) and clear any flag a pre-residence
                        // session journaled. Both calls suppress themselves
                        // when nothing changes.
                        (void)npStore->UpsertAsset(rec, nullptr);
                        (void)npStore->MarkMissing(guid, false, nullptr);
                    }
                    else if (!npStore->MarkMissing(guid, true, nullptr))
                    {
                        (void)npStore->UpsertAsset(rec, nullptr);
                    }
                    npSrc->StoreDirty.store(true, std::memory_order_relaxed);
                }
            }
            if (npCache && !sourceCanonicalRel.empty())
            {
                (void)npCache->SetAssetMissing(rec, true, npCache->GetSessionCounter(), nullptr);
            }
        }
        return true;
    }

    // Another program moved the asset: its row names another path now, so the row stays (JoinDatabaseFile).
    if (AssetDatabase::AssetRecord row{};
        store && store->TryGetAsset(guid, row) &&
        AssetPaths::FoldStorePathKey(row.path) != AssetPaths::FoldStorePathKey(canonicalRel))
        return true;

    // Mark missing in the authoritative store so GUID identity is preserved (tombstone semantics).
    if (store)
    {
        // F.1: TracksTombstones=false → remove the record instead of marking
        // missing. The default project source has TracksTombstones=true so
        // this branch typically only fires on unusual configurations.
        bool projectTracksTombstones = true;
        bool projectAggressiveCleanup = true;
        bool projectDerivedIdentity = false;
        {
            auto pinned = ProjectSourcePinned();
            if (pinned)
            {
                projectTracksTombstones = pinned->TracksTombstones;
                projectAggressiveCleanup = pinned->AggressiveTombstoneCleanup;
                projectDerivedIdentity = pinned->DerivedIdentity;
            }
        }

        if (!projectTracksTombstones)
        {
            (void)store->RemoveAsset(guid, nullptr);
            if (cache)
                (void)cache->RemoveAsset(guid, nullptr);
            // Provenance row drops alongside the SQLite asset row. Use the
            // registry wrapper (not direct cache) so the in-memory cache
            // maps stay consistent. No registry lock is held in this path,
            // so the wrapper's own lock acquisition is safe.
            UnregisterProvenance(guid);
            // Cascade: this asset's outgoing deps may now be orphaned.
            if (cache && projectAggressiveCleanup)
            {
                auto outgoing = cache->GetDependencies(guid);
                for (const GUID& o : outgoing)
                    CleanupOrphanedDependenciesCascade(o, store, cache);
            }
            // Set the flag after the last store change: a save that clears it earlier leaves that change out of
            // the file.
            if (auto pinnedDirty = ProjectSourcePinned())
                pinnedDirty->StoreDirty.store(true, std::memory_order_relaxed);
            return true;
        }

        // AggressiveTombstoneCleanup: when nothing live depends on this asset
        // and it has no path-form referrers / no produced sidecars, real
        // removal beats tombstoning — hygiene over time. Falls through to
        // the tombstone path if any check says "still referenced".
        //
        // The eligibility check + cleanup mutation are wrapped in a single
        // writer-lock acquisition to close a TOCTOU race: a concurrent
        // RegisterAsset between check and mutation could install a new
        // referrer we'd then silently miss. Matches the cascade's invariant.
        //
        // Pin the project source BEFORE the writer lock so we can mark it
        // dirty after the lock is released — ProjectSourcePinned() itself
        // takes a shared_lock on the same mutex, which would self-deadlock
        // if called while we hold the writer.
        if (projectAggressiveCleanup && cache)
        {
            auto projectPin = ProjectSourcePinned();

            std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);

            // Stream GUID-form referrers; stop on first live one (in m_Assets).
            bool eligible = true;
            cache->IterateDependents(guid, [&](const GUID& referrer) {
                if (FindAssetLocked(referrer) != nullptr)
                {
                    eligible = false;
                    return false; // stop
                }
                return true;
            });
            if (eligible && !canonicalRel.empty())
            {
                // Any path-form referrer disqualifies.
                cache->IterateDependentsByPath(canonicalRel, [&](const GUID&) {
                    eligible = false;
                    return false; // stop on first hit
                });
            }
            if (eligible && !cache->EnumerateProducedAssets(guid).empty())
                eligible = false;

            if (eligible)
            {
                // Capture outgoing for cascade BEFORE removal. cache->RemoveAsset
                // clears both edge directions in the deps table atomically.
                auto outgoing = cache->GetDependencies(guid);
                (void)store->RemoveAsset(guid, nullptr);
                (void)cache->RemoveAsset(guid, nullptr);

                // Inline provenance cleanup (mirror of the cascade): we hold
                // the writer lock and can't call UnregisterProvenance, which
                // would try to re-acquire it. Skipping PopulateProvenanceCache-
                // Locked is safe — see cascade for the rationale.
                auto producerIt = m_ProvenanceProducer.find(guid);
                if (producerIt != m_ProvenanceProducer.end())
                {
                    const GUID producerOfRemoved = producerIt->second;
                    m_ProvenanceProducer.erase(producerIt);
                    auto producedListIt = m_ProvenanceProduced.find(producerOfRemoved);
                    if (producedListIt != m_ProvenanceProduced.end())
                    {
                        auto& vec = producedListIt->second;
                        vec.erase(std::remove(vec.begin(), vec.end(), guid), vec.end());
                        if (vec.empty())
                            m_ProvenanceProduced.erase(producedListIt);
                    }
                }
                (void)cache->UnregisterProvenance(guid, nullptr);

                writeLock.unlock();

                for (const GUID& o : outgoing)
                    CleanupOrphanedDependenciesCascade(o, store, cache);

                // Set the flag after the cascade's removals: a save that clears it earlier leaves them out of the
                // file. The pin taken before the registry lock keeps the source alive here.
                if (projectPin)
                    projectPin->StoreDirty.store(true, std::memory_order_relaxed);
                return true;
            }
        }

        AssetDatabase::AssetRecord rec{};
        if (!store->TryGetAsset(guid, rec))
        {
            rec.guid = guid;
            rec.path = canonicalRel;
            rec.type = haveMetadata ? metadataCopy.Type : AssetType::Unknown;
            rec.typeId = haveMetadata && !metadataCopy.TypeId.empty() ? metadataCopy.TypeId : AssetTypeToString(rec.type);
        }

        // Where the missing flag then rests follows the identity scheme,
        // exactly as the reconcile pass does it. A derived mount's journal
        // holds identity and user-authored metadata only — a per-machine disk
        // observation like "this file is gone" belongs in the per-machine
        // cache, so a delete leaves the git-shared .assetdb alone.
        rec.missing = !projectDerivedIdentity;

        if (projectDerivedIdentity)
        {
            // Keep the identity record (creating it if the delete beat
            // registration) and clear any flag a pre-residence session
            // journaled. Both calls suppress themselves when nothing changes,
            // so the steady state writes nothing.
            (void)store->UpsertAsset(rec, nullptr);
            (void)store->MarkMissing(guid, false, nullptr);
        }
        // Prefer MarkMissing if record exists; otherwise upsert a tombstone record.
        else if (!store->MarkMissing(guid, true, nullptr))
        {
            (void)store->UpsertAsset(rec, nullptr);
        }

        if (auto pinnedDirty = ProjectSourcePinned())
            pinnedDirty->StoreDirty.store(true, std::memory_order_relaxed);

        if (cache)
        {
            // The stamp starts the ghost's retention clock at the session the
            // delete happened, so a live delete and an offline one age alike.
            (void)cache->SetAssetMissing(rec, true, cache->GetSessionCounter(), nullptr);
        }
        // No cache on a derived mount (the SQLite cache opens only once the
        // .assetdb exists) means the observation has nowhere to rest, so the
        // record keeps its identity but carries no flag until a session that
        // HAS a cache runs the reconcile pass and re-derives it from disk.
        // Same degradation the derived reconcile pass takes on a null cache,
        // and the same reason: a flag whose residence depended on whether a
        // cache happened to be open would land per-machine state in the
        // git-shared journal exactly on a fresh clone.
    }

    return true;
}

bool AssetRegistry::TryUpdateFilesystemMetadata(const std::filesystem::path& path)
{
    if (path.empty())
    {
        return false;
    }

    const std::filesystem::path projectRoot = GetAssetRoot();
    const AssetPath normPath = AssetPath::Absolute(
        path.is_relative() ? (projectRoot / path) : path);

    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        const GUID* bound = FindPathGuidLocked(normPath.Key());
        if (!bound)
        {
            return false;
        }

        AssetMetadata* metaPtr = FindAssetMutableLocked(*bound);
        if (!metaPtr)
        {
            return false;
        }

        AssetMetadata& metadata = *metaPtr;

        // The file calls take the extended form past the 260 characters of a plain Windows path.
        std::filesystem::path extendedPath;
        const std::filesystem::path& systemPath = FileSystem::SystemPathOf(normPath, extendedPath);
        std::error_code ec;
        if (!std::filesystem::exists(systemPath, ec))
        {
            return false;
        }
        if (!std::filesystem::is_regular_file(systemPath, ec))
        {
            return false;
        }

        std::error_code ec2;
        const auto newMtime = std::filesystem::last_write_time(systemPath, ec2);
        std::error_code ec3;
        const auto newSize = std::filesystem::file_size(systemPath, ec3);

        // Content changed since the last stat → any lazily-extracted dependency
        // edges are stale. Drop the extracted flag so the next GetDependencies
        // re-extracts; without this, a same-session edit (editor save of a
        // .material/.scene) kept serving the first extraction's edge set forever.
        if (!ec2 && !ec3 &&
            (metadata.LastModified != newMtime || metadata.FileSize != static_cast<size_t>(newSize)))
        {
            metadata.DependenciesExtracted = false;
        }
        // When both stats fail, nothing was read: a change number would drop a scan's good size and time.
        if (!ec2 || !ec3)
            WriteFileFactsLocked(metadata, ec2 ? metadata.LastModified : newMtime,
                                 ec3 ? metadata.FileSize : static_cast<size_t>(newSize));
    }

    return true;
}

AssetScanResult AssetRegistry::ScanDirectory(const std::filesystem::path& directory, bool recursive)
{
    Logger::Log::Debug("Scanning directory: {}", PathToUtf8(directory));
    {
        std::lock_guard<std::mutex> logLock(m_MissingAssetLogMutex);
        m_IgnoredFolderByParent.clear();
    }

    // Use ignore rules rooted at the directory being scanned. If scanning the primary asset root,
    // include any <AssetRoot>/.assetignore overrides; otherwise fall back to defaults.
    AssetIgnoreRules rules = AssetIgnoreRules::CreateDefault();
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        if (AssetPaths::NormalizePathForMap(directory) == AssetPaths::NormalizePathForMap(ProjectRoot()))
        {
            rules = ProjectIgnoreRules();
        }
    }

    std::vector<std::filesystem::path> files;
    const auto take = [&](std::filesystem::path& path, const std::filesystem::directory_entry&, bool isFolder)
    {
        if (isFolder)
            return recursive ? AssetWalkStep::Continue : AssetWalkStep::SkipFolder;
        files.push_back(std::move(path));
        return AssetWalkStep::Continue;
    };
    AssetScanGaps gaps;
    gaps.UnreadFolders = WalkAssetTree(directory, rules, take);
    size_t registered = 0;
    for (const std::filesystem::path& file : files)
    {
        try
        {
            registered += RegisterAsset(file) ? 1 : 0;
        }
        catch (const std::filesystem::filesystem_error& e)
        {
            // The file gives no answer, or it went away just now. It hides no other file.
            gaps.PartlyReadFolders.push_back(file.parent_path());
            Logger::Log::Error("Error scanning directory {}: {}", PathToUtf8(directory), e.what());
        }
    }

    // Same tail contract as the async pipeline (RegistryUpdateTask): a
    // full-mount scan of a derived source reconciles before control returns.
    // This synchronous path registers per-file (RegisterAsset), which marks no
    // file as unpaired: it heals only the renames that a stopped startup scan
    // left.
    ReconcileDerivedSourceAfterScan(directory, gaps);
    return {.Status = gaps.IsEmpty() ? AssetScanStatus::Complete : AssetScanStatus::Partial,
            .RegisteredCount = registered};
}

AssetRegistry::IgnoreRulesChange AssetRegistry::ReloadProjectIgnoreRules(IgnoreFileEdit edit)
{
    std::lock_guard<std::mutex> reloadLock(m_IgnoreRulesReloadMutex);
    IgnoreRulesChange change;
    // Only the project's file is applied: an open scans another root with the built-in rules
    // (ScanDirectory) or the project's (the async scan), so its own file sets none of its records.
    SharedPtr<SourceEntry> entry;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        entry = m_ProjectSource;
    }
    if (!entry)
        return change;

    AssetIgnoreRules rules;
    const AssetIgnoreFileState state = AssetIgnoreRules::LoadIgnoreFile(entry->Root, rules);
    // A save that replaces the file can leave it missing or held for a moment: only the file's
    // removal returns the project to the built-in rules.
    if (state == AssetIgnoreFileState::Missing && edit != IgnoreFileEdit::Removed)
        return change;
    if (state == AssetIgnoreFileState::Unreadable || state == AssetIgnoreFileState::Utf16)
    {
        AssetIgnoreRules::WarnIgnoreFileNotRead(entry->Root, state, "the current ignore rules stay");
        return change;
    }

    // The records that leave are found under the shared lock; a frame-thread reader waits only
    // for the erasure. No registry lock is held across the walk below.
    AssetIgnoreRules oldRules;
    std::vector<IgnoreRulesAsset> leaving;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        if (entry->IgnoreRules.Signature() == rules.Signature())
            return change;
        oldRules = entry->IgnoreRules;
        for (const GUID& guid : entry->ResidentGuids)
        {
            const AssetMetadata* meta = FindAssetLocked(guid);
            if (!meta)
                continue;
            std::filesystem::path assetPath = meta->Path;
            if (assetPath.is_relative())
                assetPath = entry->Root / assetPath;
            if (rules.ShouldIgnoreFile(assetPath, entry->Root))
                leaving.push_back({guid, assetPath});
        }
    }
    {
        // A registration on another thread that read the old rules before this swap keeps its
        // record until the next reload or open.
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        entry->IgnoreRules = rules;
        // The warm-start snapshot was taken under the old rules.
        entry->SnapshotByPath.clear();
        entry->SnapshotDirMtimeByPath.clear();
        for (const IgnoreRulesAsset& asset : leaving)
        {
            // Skip a record that another thread moved or removed after the shared read.
            const AssetPath normPath = AssetPath::Absolute(asset.Path);
            const GUID* bound = FindPathGuidLocked(normPath.Key());
            if (!bound || *bound != asset.Guid)
                continue;
            EraseAssetRecordLocked(asset.Guid, normPath);
            change.Removed.push_back(asset);
        }
    }
    {
        std::lock_guard<std::mutex> logLock(m_MissingAssetLogMutex);
        m_IgnoredFolderWarnings.clear();
        m_IgnoredFolderByParent.clear();
        m_UnsupportedAssetWarnings.clear();
        m_UnusedTwinWarnings.clear();
    }

    // The open-time prune removes the records from the store and the cache.
    if (entry->HasStore())
    {
        size_t pruned = 0;
        if (AssetDatabase::PruneIgnoredStoreRecords(rules, *entry->Store, entry->Cache.get(), pruned))
            entry->StoreDirty.store(true, std::memory_order_relaxed);
    }

    // The scan's own walk, with the new rules, registers each file that the old rules ignored. Any
    // other file that is not registered, such as one that a save writes now, waits for its own event.
    for (const std::filesystem::path& file : ListAssetFiles(entry->Root, rules))
    {
        if (oldRules.ShouldIgnoreFile(file, entry->Root) && !IsAssetRegistered(file) && RegisterAsset(file))
            change.Added.push_back({GetAssetGUID(file), file});
    }
    Logger::Log::Info("AssetRegistry: '{}' changed: assets that left the registry: {}; assets that came in: {}.",
                      PathToUtf8(entry->Root / ".assetignore"), change.Removed.size(), change.Added.size());
    return change;
}

std::future<AssetScanResult> AssetRegistry::ScanDirectoryAsync(const std::filesystem::path& directory, bool recursive)
{
    AsyncRegistryCoordinator* coordinator = nullptr;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        coordinator = m_AsyncCoordinator.get();
    }

    if (!coordinator)
    {
        Logger::Log::Warning("No async coordinator available, falling back to synchronous scan");

        // Fallback to synchronous operation
        std::promise<AssetScanResult> promise;
        promise.set_value(ScanDirectory(directory, recursive));
        return promise.get_future();
    }

    return coordinator->ScanDirectoryAsync(directory, recursive);
}

bool AssetRegistry::SaveToFile(const std::filesystem::path& path)
{
    // Any path: the save drains the store's changes, so it waits for a flush in flight and holds the claim to the end.
    const SharedPtr<SourceEntry> project = ProjectSourcePinned();
    std::optional<FlushClaim> claim;
    if (project)
        claim.emplace(project->FlushInProgress, project->Alias, "SaveToFile");

    // The store and its file come from the claimed entry, so the claim and the store belong to one source.
    AssetDatabase::IAssetStore* store = nullptr;
    std::filesystem::path defaultPath;
    if (project)
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        store = project->Store.get();
        defaultPath = project->DbFile;
    }
    const std::filesystem::path filePath = path.empty() ? defaultPath : path;

    if (!store)
    {
        Logger::Log::Warning("AssetRegistry::SaveToFile: no asset store configured");
        return false;
    }

    // Only a write of the authoritative file clears the dirty flag.
    const bool authoritative = path.empty() || filePath == defaultPath;
    std::string err;
    const bool isSaved = authoritative
                             ? SaveSourceStore(*project, AssetDatabase::StoreSaveWait::NonBlocking, &err)
                             : store->SaveToFile(filePath, &err);
    if (!isSaved)
    {
        Logger::Log::Error("AssetRegistry::SaveToFile: failed to write '{}': {}", PathToUtf8(filePath), err);
        return false;
    }

    if (authoritative)
    {
        std::lock_guard<std::mutex> lk(project->StoreFlushMutex);
        project->LastStoreFlush = std::chrono::steady_clock::now();
    }

    return true;
}

void AssetRegistry::SubmitSourceStoreSync(const SharedPtr<SourceEntry>& source)
{
    // Only one thread proceeds when several ticks see the source before a save starts.
    bool expected = false;
    if (!source->FlushInProgress.compare_exchange_strong(expected, true))
        return;
    // The guard owns the claim from here. A job that the pool destroys unrun releases it.
    FlushClaim claim{source->FlushInProgress};
    if (m_JobSystem)
    {
        m_JobSystem->Submit(StoreSyncJob{source, std::move(claim)});
        return;
    }
    SyncSourceStore(*source);
}

void AssetRegistry::TickPersistence()
{
    const auto now = std::chrono::steady_clock::now();
    LookAtProjectDbFile(now);

    bool anyDirty = false;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        if (m_ProjectSource && m_ProjectSource->StoreDirty.load(std::memory_order_relaxed))
        {
            anyDirty = true;
        }
    }
    if (!anyDirty)
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        for (const auto& src : m_Sources)
        {
            if (src->StoreDirty.load(std::memory_order_relaxed))
            {
                anyDirty = true;
                break;
            }
        }
    }
    if (!anyDirty)
        return;

    // Avoid flushing the full authoritative DB while the startup scan is still in-flight.
    // The flush is O(N) over the entire store and can cause multi-second stalls on the main thread,
    // which defeats the goal of async startup scanning.
    //
    // Additionally, even when the scan just finished, skip ONE tick so the first frame after completion
    // doesn't pay the full flush cost (tests measure worst-case Update() time during scanning).
    SharedPtr<SourceEntry> scannedProject;
    std::future<AssetScanResult> finishedStartupScan;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        if (m_ProjectSource && m_ProjectSource->StartupScanFuture.valid())
        {
            using namespace std::chrono_literals;
            const auto status = m_ProjectSource->StartupScanFuture.wait_for(0ms);
            if (status != std::future_status::ready)
            {
                return;
            }
        }
    }
    {
        // If the scan is finished, consume and clear the future so subsequent ticks can flush normally.
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        if (m_ProjectSource && m_ProjectSource->StartupScanFuture.valid())
        {
            scannedProject = m_ProjectSource;
            finishedStartupScan = std::move(m_ProjectSource->StartupScanFuture);
        }
    }
    if (finishedStartupScan.valid())
    {
        TakeStartupScanResult(*scannedProject, std::move(finishedStartupScan));
        // Skip flushing on the completion tick to keep main thread responsive.
        return;
    }

    // Throttle flush frequency; SaveToFile() is deterministic but can be expensive on large projects.
    const auto takeFlushTurn = [now](SourceEntry& source)
    {
        constexpr auto kMinFlushInterval = std::chrono::milliseconds(750);
        const std::lock_guard<std::mutex> lock(source.StoreFlushMutex);
        if (now - source.LastStoreFlush < kMinFlushInterval)
            return false;
        source.LastStoreFlush = now;
        return true;
    };

    // Project store flush. IsReadOnly sources skip persistent writes
    // entirely (CI / headless / shared-volume scenarios).
    if (const SharedPtr<SourceEntry> project = ProjectSourcePinned();
        project && project->StoreDirty.load(std::memory_order_relaxed) &&
        !project->FlushInProgress.load(std::memory_order_acquire) && !project->IsReadOnly && project->HasStore() &&
        !project->DbFile.empty() && !MustSourceStoreFileRest(*project) && takeFlushTurn(*project))
        SubmitSourceStoreSync(project);

    // Flush all non-project sources that are dirty.
    std::vector<std::string> dirtyNonProjectAliases;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        dirtyNonProjectAliases.reserve(m_Sources.size());
        for (const auto& src : m_Sources)
        {
            if (src.get() == m_ProjectSource.get())
                continue;
            if (!src->StoreDirty.load(std::memory_order_relaxed))
                continue;
            if (src->FlushInProgress.load(std::memory_order_acquire))
                continue;
            if (src->IsReadOnly)
                continue; // Read-only mounts skip persistent writes.
            // E6b: suspend flushes while this source's startup scan is in
            // flight — the project store is already scan-gated above, but a
            // bulk import into a non-project mount used to trigger a full
            // sorted store rewrite every 750ms once appends exceeded the
            // compaction threshold.
            if (src->StartupScanFuture.valid() &&
                src->StartupScanFuture.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                continue;
            dirtyNonProjectAliases.push_back(src->Alias);
        }
    }
    for (const std::string& alias : dirtyNonProjectAliases)
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        SourceEntry* src = FindSourceByAlias(alias);
        if (!src || src == m_ProjectSource.get())
            continue;
        if (!src->StoreDirty.load(std::memory_order_relaxed))
            continue;
        if (src->HasStore() && !src->DbFile.empty() && takeFlushTurn(*src))
            SubmitSourceStoreSync(PinSourceLocked(src));
    }
}

bool AssetRegistry::LoadFromFile(const std::filesystem::path& path)
{
    const std::filesystem::path filePath = path.empty() ? ProjectDbFile() : path;

    auto newStore = GameEngine::MakeUnique<AssetDatabase::AssetStore_TextJsonl>(m_JobSystem);
    std::string err;
    if (!newStore->LoadFromFile(filePath, &err))
    {
        Logger::Log::Error("AssetRegistry::LoadFromFile: failed to read '{}': {}", PathToUtf8(filePath), err);
        return false;
    }

    bool legacyPathsDirty = false;
    {
        std::filesystem::path assetRoot;
        AssetDatabase::IAssetDbCache* cache = nullptr;
        {
            std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
            assetRoot = ProjectRoot();
            cache = ProjectCache();
        }

        size_t fixed = 0;
        size_t conflicts = 0;
        legacyPathsDirty = AssetDatabase::NormalizeLegacyStorePathsIfNeeded(assetRoot, *newStore, cache, fixed, conflicts);
        if (fixed > 0)
        {
            Logger::Log::Info("AssetRegistry: normalized {} legacy 'Assets/'-prefixed paths while loading '{}'",
                              fixed, PathToUtf8(filePath));
        }
        if (conflicts > 0)
        {
            Logger::Log::Warning("AssetRegistry: skipped {} legacy path normalizations due to existing path collisions while loading '{}'",
                                 conflicts, PathToUtf8(filePath));
        }
    }

    // Type fix-up on load: give a stored Unknown or invalid type the type that ClassifyNormalizedPath finds.
    bool typesDirty = false;
    {
        size_t upgraded = 0;
        AssetDatabase::IAssetDbCache* cachePtr = nullptr;
        std::filesystem::path assetRoot;
        {
            std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
            cachePtr = ProjectCache();
            assetRoot = ProjectRoot();
        }

        const std::vector<AssetDatabase::AssetRecord> recs = newStore->EnumerateAssets();
        for (const auto& rec : recs)
        {
            if (rec.guid.IsNull() || rec.path.empty())
                continue;

            // Only upgrade rows whose stored type is Unknown or unrecognized
            // (parser-/extension-derived classification is more authoritative
            // than a stale legacy value). Recognized types are skipped
            // unconditionally — including XML — so the parser's claim never
            // overrides a deliberate user-set type.
            const bool storedValid = IsRecognizedAssetType(rec.type);
            const bool storedUnknown = (!storedValid) || (rec.type == AssetType::Unknown);
            if (!storedUnknown)
                continue;

            const AssetType inferred =
                ClassifyNormalizedPath(m_ParserRegistry, assetRoot / PathFromUtf8(rec.path));
            if (inferred == AssetType::Unknown)
                continue;

            if (rec.type != inferred)
            {
                AssetDatabase::AssetRecord updated = rec;
                updated.type = inferred;
                updated.typeId = AssetTypeToString(inferred);
                (void)newStore->UpsertAsset(updated, nullptr);
                if (cachePtr)
                {
                    (void)cachePtr->UpsertAsset(updated, nullptr);
                }
                ++upgraded;
            }
        }
        if (upgraded > 0)
        {
            Logger::Log::Info("AssetRegistry: upgraded {} asset types while loading '{}'", upgraded, PathToUtf8(filePath));
            typesDirty = true;
        }
    }

    // Prune ignored records (defaults + <AssetRoot>/.assetignore) so a previously polluted DB
    // can't keep reloading junk records after ignore rules change.
    bool ignoredRecordsDirty = false;
    {
        AssetIgnoreRules rules;
        AssetDatabase::IAssetDbCache* cachePtr = nullptr;
        {
            std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
            rules = ProjectIgnoreRules();
            cachePtr = ProjectCache();
        }

        size_t removed = 0;
        ignoredRecordsDirty = AssetDatabase::PruneIgnoredStoreRecords(rules, *newStore, cachePtr, removed);
        if (removed > 0)
        {
            Logger::Log::Info("AssetRegistry: pruned {} ignored records while loading '{}'", removed, PathToUtf8(filePath));
        }
    }

    const std::vector<AssetDatabase::AssetRecord> records = newStore->EnumerateAssets();

    {
        std::unique_lock<std::shared_mutex> writeLock(m_RegistryMutex);
        if (!m_Initialized)
        {
            Logger::Log::Warning("AssetRegistry::LoadFromFile called while not initialized");
            return false;
        }

        // Update the project source entry if it exists.
        if (m_ProjectSource)
        {
            m_ProjectSource->Store = std::move(newStore);
            m_ProjectSource->DbFile = filePath;
            m_ProjectSource->StoreDirty.store(legacyPathsDirty || typesDirty || ignoredRecordsDirty, std::memory_order_relaxed);
        }

        // Legacy full-reload replaces the registry state wholesale; pending
        // overlays, claims, remap aliases, the per-source resident indices,
        // and the occupancy counter go with it (rebuilt by the insert loop
        // below).
        for (auto& shard : m_AssetShards)
            shard.clear();
        for (auto& shard : m_PathShards)
            shard.clear();
        m_MountOverlays.clear();
        m_PathClaims.clear();
        m_AssetsAtBackupNames.clear();
        m_LastPaths.clear();
        m_GuidRemaps.clear();
        m_HasGuidRemaps.store(false, std::memory_order_relaxed);
        for (const auto& src : m_Sources)
            src->ResidentGuids.clear();
        m_AssetCount.store(0, std::memory_order_relaxed);
        m_MetaValueChanges.fetch_add(1u, std::memory_order_relaxed);

        for (const auto& rec : records)
        {
            if (rec.guid.IsNull() || rec.path.empty() || rec.missing)
                continue;

            AssetMetadata md{};
            md.Guid = rec.guid;
            SetPathOfRow(md, ProjectRoot() / PathFromUtf8(rec.path));
            md.Type = (IsRecognizedAssetType(rec.type) && rec.type != AssetType::Unknown)
                          ? rec.type
                          : m_TypeRegistry.GetAssetTypeFromExtension(md.Extension);

            std::error_code ec;
            if (std::filesystem::exists(md.Path, ec) && std::filesystem::is_regular_file(md.Path, ec))
            {
                std::error_code ec2;
                md.LastModified = std::filesystem::last_write_time(md.Path, ec2);
                std::error_code ec3;
                md.FileSize = std::filesystem::file_size(md.Path, ec3);
            }

            const std::string mdKey = md.Path.Key();
            if (AssetShard(md.Guid).insert_or_assign(md.Guid, md).second)
                ApplyAssetCountDelta(1);
            BindPathLocked(mdKey, md.Guid);
            IndexResidentGuidLocked(md.Guid, md.Path);

            if (ProjectCache())
            {
                AssetDatabase::AssetRecord cacheRec = rec;
                cacheRec.type = md.Type;
                cacheRec.typeId = md.TypeId;
                (void)ProjectCache()->UpsertAsset(cacheRec, nullptr);
                for (const auto& kv : rec.kv)
                {
                    (void)ProjectCache()->SetKeyValue(rec.guid, kv.first, kv.second, nullptr);
                }
            }
        }
    }

    return true;
}

// kv rows are store state, so a mount states whether it takes them with its own
// flag rather than borrowing the structural one: a published package freezes its
// asset set (IsImmutable) and still owns the import settings of the files that
// set contains. A cache entry and shipped content take neither, and a mount with
// no store has nowhere to write.
static bool SourceAcceptsMetaWrites(const AssetRegistry::SourceEntry* source)
{
    return source && source->HasStore() && source->AcceptsMetadataWrites && !source->IsReadOnly;
}

// A refused metadata write is a dead end the caller cannot fix by retrying, so
// say why and how, once per source: the material-bind auto-tagger reaches this
// on every bind of a texture it cannot tag. Call with the registry lock held.
static void LogMetaWriteRefusalLocked(AssetRegistry::SourceEntry* source,
                                      const std::filesystem::path& assetPath)
{
    if (!source || source->MetaWriteRefusalLogged.exchange(true, std::memory_order_relaxed))
        return;
    if (!source->HasStore())
    {
        Logger::Log::Warning(
            "AssetRegistry: source '{}' publishes no .assetmanifest, so it has no metadata store; "
            "import settings for '{}' cannot be saved. Publish the package's manifest to author them.",
            source->Alias, PathToUtf8(assetPath));
        return;
    }
    Logger::Log::Warning(
        "AssetRegistry: source '{}' is mounted read-only (a package cache entry or shipped content); "
        "import settings for '{}' cannot be saved here. Edit them in the package's own repository "
        "and republish it.",
        source->Alias, PathToUtf8(assetPath));
}

AssetImportSettingsOrigin AssetRegistry::GetImportSettingsOrigin(
    const std::filesystem::path& assetPath) const
{
    AssetImportSettingsOrigin origin;
    if (assetPath.empty())
        return origin;

    std::filesystem::path assetRoot;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        if (!ProjectStore())
            return origin;
        assetRoot = ProjectRoot();
    }

    const AssetPath normPath = AssetPath::Absolute(
        assetPath.is_relative() ? (assetRoot / assetPath) : assetPath);

    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);

    // A path under the project root is the project's whatever else overlaps it,
    // and the project store is writable.
    std::string canonicalRel;
    if (AssetPaths::TryMakeCanonicalRelativePath(assetRoot, normPath, canonicalRel))
    {
        origin.SourceAlias = m_ProjectSource ? m_ProjectSource->Alias
                                             : std::string(kAssetSourceAliasProject);
        origin.Writable = true;
        return origin;
    }

    const SourceEntry* found = FindSourceForPath(normPath);
    if (!found)
    {
        readLock.unlock();
        const std::optional<std::filesystem::path> resolved = TryResolveIntoSource(assetPath);
        return resolved ? GetImportSettingsOrigin(*resolved) : origin;
    }

    origin.SourceAlias = found->Alias;
    origin.Writable = found != m_ProjectSource.get() && SourceAcceptsMetaWrites(found);
    return origin;
}

namespace
{

// Sets `key` to `*value`, or removes it when `value` is null, in the store and then in its cache mirror.
bool WriteKeyValue(AssetDatabase::IAssetStore& store, AssetDatabase::IAssetDbCache* cache, const GUID& guid,
                   const std::string& key, const std::string* value)
{
    if (!(value ? store.SetKeyValue(guid, key, *value, nullptr) : store.RemoveKeyValue(guid, key, nullptr)))
        return false;
    if (cache)
        (void)(value ? cache->SetKeyValue(guid, key, *value, nullptr) : cache->RemoveKeyValue(guid, key, nullptr));
    return true;
}

} // namespace

#if GE_DEBUG_INSTRUMENTATION
namespace
{
// SetAssetMetaReadCountsForTest's counts for this thread; null outside a counting test.
thread_local AssetMetaReadCounts* t_MetaReadCounts = nullptr;
} // namespace

void SetAssetMetaReadCountsForTest(AssetMetaReadCounts* counts)
{
    t_MetaReadCounts = counts;
}
#endif

bool AssetRegistry::TryGetMetaValue(const std::filesystem::path& assetPath,
                                    const std::string& key,
                                    std::string& outValue) const
{
    return FindMetaValue(assetPath, key, outValue, /*resolvesLinks=*/true).value_or(false);
}

std::optional<bool> AssetRegistry::TryGetMetaValueWithoutDisk(const std::filesystem::path& assetPath,
                                                              const std::string& key, std::string& outValue) const
{
    return FindMetaValue(assetPath, key, outValue, /*resolvesLinks=*/false);
}

std::optional<bool> AssetRegistry::FindMetaValue(const std::filesystem::path& assetPath, const std::string& key,
                                                 std::string& outValue, bool resolvesLinks) const
{
    outValue.clear();
    if (assetPath.empty() || key.empty())
    {
        return false;
    }
#if GE_DEBUG_INSTRUMENTATION
    if (t_MetaReadCounts)
        ++t_MetaReadCounts->StoredLookups;
#endif

    AssetDatabase::IAssetStore* store = nullptr;
    std::filesystem::path assetRoot;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        store = ProjectStore();
        assetRoot = ProjectRoot();
    }

    if (!store)
    {
        return false;
    }

    const AssetPath normPath = AssetPath::Absolute(
        assetPath.is_relative() ? (assetRoot / assetPath) : assetPath);

    std::string canonicalRel;
    if (!AssetPaths::TryMakeCanonicalRelativePath(assetRoot, normPath, canonicalRel))
    {
        // Non-project assets may have kv persistence in the non-persistent store (Editor/local).
        const SourceEntry* npSrc = nullptr;
        AssetDatabase::IAssetStore* npStore = nullptr;
        std::filesystem::path npRoot;
        {
            std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
            npSrc = FindSourceForPath(normPath);
            if (npSrc && npSrc != m_ProjectSource.get() && npSrc->HasStore())
            {
                npStore = npSrc->Store.get();
                npRoot = npSrc->Root;
            }
            else
            {
                npSrc = nullptr;
            }
        }
        if (!npStore)
        {
            // A path under no source root is known only through the disk: TryResolveIntoSource walks its links.
            if (!resolvesLinks && !assetPath.is_relative())
            {
                std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
                if (!FindSourceForPath(assetPath))
                    return std::nullopt;
            }
            const std::optional<std::filesystem::path> resolved = TryResolveIntoSource(assetPath);
            return resolved && TryGetMetaValue(*resolved, key, outValue);
        }
        std::string npCanonicalRel;
        if (npRoot.empty() || !AssetPaths::TryMakeCanonicalRelativePath(npRoot, normPath, npCanonicalRel) || npCanonicalRel.empty())
            return false;

        const std::optional<GUID> guid = npStore->LookupGuidByPath(npCanonicalRel);
        if (!guid)
            return false;
        return npStore->TryGetKeyValue(*guid, key, outValue);
    }

    const std::optional<GUID> guid = store->LookupGuidByPath(canonicalRel);
    if (!guid)
    {
        return false;
    }

    return store->TryGetKeyValue(*guid, key, outValue);
}

AssetRegistry::DerivedValueHome AssetRegistry::FindDerivedValueHome(const GUID& guid) const
{
    DerivedValueHome home;
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    GUID chainEnd;
    const AssetMetadata* metadata = FindAssetMetadataLocked(guid, chainEnd);
    if (!metadata || metadata->Path.empty())
        return home;
    const auto owner = m_AssetSourceOwner.find(metadata->Path.Key());
    const SourceEntry* source = owner != m_AssetSourceOwner.end()
        ? FindSourceByAlias(owner->second) : FindSourceForPath(metadata->Path);
    home.Asset = metadata->Guid;
    home.Source = PinSourceLocked(source);
    if (home.Source)
    {
        home.Cache = home.Source->Cache.get();
        home.Store = home.Source->Store.get();
    }
    return home;
}

bool AssetRegistry::SetDerivedValue(const GUID& guid, const std::string& key, const std::string& value)
{
    const DerivedValueHome home = FindDerivedValueHome(guid);
    if (!home.Cache)
        return false;
    // A read costs less than a write, and most files are the same as in the last session.
    std::string recorded;
    return (home.Cache->TryGetKeyValue(home.Asset, key, recorded) && recorded == value) ||
           home.Cache->SetKeyValue(home.Asset, key, value, nullptr);
}

bool AssetRegistry::TryGetDerivedValue(const GUID& guid, const std::string& key, std::string& outValue) const
{
    outValue.clear();
    const DerivedValueHome home = FindDerivedValueHome(guid);
    if (home.Cache)
        return home.Cache->TryGetKeyValue(home.Asset, key, outValue);
    return home.Store && home.Store->TryGetKeyValue(home.Asset, key, outValue);
}

bool AssetRegistry::SetMetaValue(const std::filesystem::path& assetPath,
                                 const std::string& key,
                                 const std::string& value)
{
    return WriteMetaValue(assetPath, key, &value);
}

bool AssetRegistry::RemoveMetaValue(const std::filesystem::path& assetPath, const std::string& key)
{
    return WriteMetaValue(assetPath, key, nullptr);
}

bool AssetRegistry::WriteSourceFolderShipRule(std::string_view sourceAlias, const std::string& folder,
                                              const std::string* ship)
{
    // The store's own mutex guards the write. The shared lock keeps the source mounted during it.
    std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
    SourceEntry* src = FindSourceByAlias(sourceAlias);
    if (!SourceAcceptsMetaWrites(src))
    {
        if (src)
        {
            const std::optional<std::filesystem::path> folderPath = PathFromUtf8IfValid(folder);
            LogMetaWriteRefusalLocked(src, folderPath ? (src->Root / *folderPath) : src->Root);
        }
        return false;
    }
    std::string error;
    if (!ship)
        src->Store->ClearFolderShipRule(folder);
    else if (!src->Store->SetFolderShipRule(folder, *ship, &error))
    {
        Logger::Log::Error("Ship rules: the asset database of '{}' did not take the rule of folder '{}': {}",
                           sourceAlias, folder, error);
        return false;
    }
    src->StoreDirty.store(true, std::memory_order_relaxed);
    return true;
}

bool AssetRegistry::WriteMetaValue(const std::filesystem::path& assetPath,
                                   const std::string& key,
                                   const std::string* value)
{
    if (assetPath.empty() || key.empty())
    {
        return false;
    }

    // Resolve a linked spelling once, before the calls below look the path up.
    if (const std::optional<std::filesystem::path> resolved = TryResolveIntoSource(assetPath))
        return WriteMetaValue(*resolved, key, value);

    // Ensure the asset has an identity in the store.
    if (!RegisterAsset(assetPath))
    {
        return false;
    }

    const GUID guid = GetAssetGUID(assetPath);
    if (guid.IsNull())
    {
        return false;
    }

    AssetDatabase::IAssetStore* store = nullptr;
    AssetDatabase::IAssetDbCache* cache = nullptr;
    std::filesystem::path assetRoot;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        store = ProjectStore();
        cache = ProjectCache();
        assetRoot = ProjectRoot();
    }

    if (!store)
    {
        return false;
    }

    // Route kv persistence to the project store for project assets, otherwise to the non-persistent store when configured.
    const AssetPath normPath = AssetPath::Absolute(assetPath.is_relative() ? (assetRoot / assetPath) : assetPath);
    std::string canonicalRel;
    if (!AssetPaths::TryMakeCanonicalRelativePath(assetRoot, normPath, canonicalRel))
    {
        // Pinned: the entry is used after the lock releases, so hold its
        // SharedPtr co-owner — a concurrent unmount must not destroy it.
        SharedPtr<SourceEntry> npSrc;
        AssetDatabase::IAssetStore* npStore = nullptr;
        AssetDatabase::IAssetDbCache* npCache = nullptr;
        std::filesystem::path npRoot;
        {
            std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
            SourceEntry* found = FindSourceForPath(normPath);
            if (found && found != m_ProjectSource.get() && SourceAcceptsMetaWrites(found))
            {
                npSrc = PinSourceLocked(found);
            }
            if (!npSrc)
            {
                LogMetaWriteRefusalLocked(found, normPath);
                return false;
            }
            npStore = npSrc->Store.get();
            npCache = npSrc->Cache.get();
            npRoot = npSrc->Root;
        }
        if (!npStore)
            return false;
        // Ensure the record exists in the non-persistent store before setting kv.
        AssetMetadata md{};
        std::string npCanonicalRel;
        if (npRoot.empty() || !TryGetAssetMetadata(guid, md) ||
            !AssetPaths::TryMakeCanonicalRelativePath(npRoot, md.Path, npCanonicalRel))
            return false;

        AssetDatabase::AssetRecord rec{};
        if (!npStore->TryGetAsset(guid, rec))
        {
            rec.guid = guid;
        }
        SetRowPath(rec, npCanonicalRel);
        rec.type = md.Type;
        rec.typeId = md.TypeId;
        rec.missing = false;
        (void)npStore->UpsertAsset(rec, nullptr);

        if (!WriteKeyValue(*npStore, npCache, guid, key, value))
            return false;
        npSrc->StoreDirty.store(true, std::memory_order_relaxed);
        m_MetaValueChanges.fetch_add(1u, std::memory_order_relaxed);
        ForgetSessionMetaValue(guid, key);
        return true;
    }

    if (!WriteKeyValue(*store, cache, guid, key, value))
    {
        return false;
    }
    if (auto pinnedDirty = ProjectSourcePinned())
        pinnedDirty->StoreDirty.store(true, std::memory_order_relaxed);
    m_MetaValueChanges.fetch_add(1u, std::memory_order_relaxed);
    ForgetSessionMetaValue(guid, key);

    return true;
}

void AssetRegistry::SetSessionMetaValue(const GUID& guid, const std::string& key, const std::string& value)
{
    if (guid.IsNull() || key.empty())
        return;
    const GUID resolved = ResolveGuid(guid);
    const auto lock = LockSessionMetaValues();
    m_SessionMetaValues.GetOrInsert(resolved).InsertOrAssign(key, value);
}

bool AssetRegistry::TryGetSessionOrStoredMetaValue(const std::filesystem::path& assetPath, const std::string& key,
                                                   std::string& outValue) const
{
    if (FindSessionMetaValue(assetPath, key, outValue, /*resolvesLinks=*/true).value_or(false))
        return true;
    return TryGetMetaValue(assetPath, key, outValue);
}

std::optional<bool> AssetRegistry::TryGetSessionOrStoredMetaValueWithoutDisk(const std::filesystem::path& assetPath,
                                                                             const std::string& key,
                                                                             std::string& outValue) const
{
    const std::optional<bool> session = FindSessionMetaValue(assetPath, key, outValue, /*resolvesLinks=*/false);
    if (!session || *session)
        return session;
    return TryGetMetaValueWithoutDisk(assetPath, key, outValue);
}

std::optional<bool> AssetRegistry::FindSessionMetaValue(const std::filesystem::path& assetPath, const std::string& key,
                                                        std::string& outValue, bool resolvesLinks) const
{
    {
        const auto lock = LockSessionMetaValues();
        if (m_SessionMetaValues.Empty())
            return false;
    }
#if GE_DEBUG_INSTRUMENTATION
    if (t_MetaReadCounts)
        ++t_MetaReadCounts->PathLookups;
#endif
    // GetAssetGUID resolves a path the registry does not hold through its links on the disk.
    const GUID registered = resolvesLinks ? GetAssetGUID(assetPath) : FindRegisteredGuid(assetPath);
    if (registered.IsNull() && !resolvesLinks)
        return std::nullopt;
    const GUID guid = ResolveGuid(registered);
    const auto lock = LockSessionMetaValues();
    const auto* values = m_SessionMetaValues.Find(guid);
    const std::string* value = values ? values->Find(key) : nullptr;
    if (!value)
        return false;
    outValue = *value;
    return true;
}

void AssetRegistry::ForgetSessionMetaValue(const GUID& guid, const std::string& key)
{
    const GUID resolved = ResolveGuid(guid);
    const auto lock = LockSessionMetaValues();
    auto* values = m_SessionMetaValues.Find(resolved);
    if (!values)
        return;
    values->Erase(key);
    if (values->Empty())
        m_SessionMetaValues.Erase(resolved);
}

std::unique_lock<std::mutex> AssetRegistry::LockSessionMetaValues() const
{
#if GE_DEBUG_INSTRUMENTATION
    if (t_MetaReadCounts)
        ++t_MetaReadCounts->SessionLockTakes;
#endif
    return std::unique_lock(m_SessionMetaMutex);
}

bool AssetRegistry::RegisterSubassetDeriveKeys(const std::filesystem::path& assetPath,
                                               const Vector<String>& keys)
{
    if (assetPath.empty())
        return false;
    for (const String& key : keys)
    {
        if (key.empty() || key.find('\n') != String::npos)
        {
            Logger::Log::Warning(
                "AssetRegistry::RegisterSubassetDeriveKeys: rejecting malformed derive key for '{}'",
                PathToUtf8(assetPath));
            return false;
        }
    }

    const std::filesystem::path assetRoot = GetAssetRoot();
    const AssetPath normPath = AssetPath::Absolute(
        assetPath.is_relative() ? (assetRoot / assetPath) : assetPath);

    AssetDatabase::IAssetStore* store = nullptr;
    AssetDatabase::IAssetDbCache* cache = nullptr;
    // Block A.2 pin: the entry is used after the lock releases, so hold its
    // SharedPtr co-owner — a concurrent unmount must not destroy it under us.
    SharedPtr<SourceEntry> src;
    {
        std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        SourceEntry* found = FindSourceForPath(normPath);
        // A shipped package mount must never be journaled into; loaders run in
        // the Player too, so the writability gate lives here, not per caller.
        if (!found || !found->HasStore() || found->IsImmutable || found->IsReadOnly)
            return false;
        src = PinSourceLocked(found);
        if (!src)
            return false;
        store = src->Store.get();
        cache = src->Cache.get();
    }

    // Loader context: the container is already registered. A GUID-less path
    // (memory-only load, foreign mount) journals nothing.
    const GUID guid = GetAssetGUID(normPath);
    if (guid.IsNull())
        return false;

    // The journal is a union: load routes work out different lists, so a load only adds the keys
    // the row lacks. A row that gains a key is stored sorted, so copies of a project that met the
    // keys in different orders save the same row; a row that gains none is not rewritten.
    String previous;
    const bool hadRow = store->TryGetKeyValue(guid, kSubassetDeriveKeysKvKey, previous);
    Vector<String> journaled = hadRow ? SplitSubassetDeriveKeys(previous) : Vector<String>{};
    Vector<String> added;
    for (const String& key : keys)
    {
        if (std::find(journaled.begin(), journaled.end(), key) == journaled.end())
        {
            journaled.push_back(key);
            added.push_back(key);
        }
    }
    if (journaled.empty())
        return true; // no subassets, no row: nothing to journal or clear.

    if (!added.empty())
    {
        std::sort(journaled.begin(), journaled.end());
        const String joined = JoinSubassetDeriveKeys(journaled);
        if (!store->SetKeyValue(guid, kSubassetDeriveKeysKvKey, joined, nullptr))
            return false;
        if (cache)
            (void)cache->SetKeyValue(guid, kSubassetDeriveKeysKvKey, joined, nullptr);
        src->StoreDirty.store(true, std::memory_order_relaxed);

        std::lock_guard indexLock(m_SubassetContainerMutex);
        if (m_SubassetContainersBuilt)
        {
            for (const String& key : added)
                m_SubassetContainers[GUID::Derive(guid, key)] = guid;
        }
    }

    // Subasset analog of the stale-redirect-on-registration rule: when this
    // container GUID speaks for itself (no outgoing container redirect), a
    // redirect sourced at one of ITS derived subasset identities is a stale
    // shadow from an earlier heal of this GUID — remove it. A live-renamed
    // container keeps its outgoing redirect, so its cascades stay load-bearing.
    if (!store->ResolveRedirect(guid).has_value())
    {
        std::vector<GUID> victims;
        victims.reserve(journaled.size());
        for (const String& key : journaled)
            victims.push_back(GUID::Derive(guid, key));

        // Cascade redirects are ordinary redirects: hops that reached a
        // subasset identity inherit its chain-final target so the rename
        // direction outlives the removal, exactly as at container level.
        const size_t retargeted = AssetDatabase::RetargetIncomingRedirects(*store, victims);
        bool removedAny = false;
        for (const GUID& victim : victims)
        {
            if (store->RemoveRedirect(victim, nullptr))
                removedAny = true;
        }
        if (removedAny || retargeted > 0)
        {
            src->StoreDirty.store(true, std::memory_order_relaxed);
            {
                std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
                RefreshRedirectFlagLocked(*src);
            }
            Logger::Log::Info(
                "AssetRegistry: cleared stale subasset redirects for reborn container {} ('{}'); "
                "{} incoming hop(s) retargeted",
                guid.ToString(), PathToUtf8(normPath), retargeted);
        }
    }

    return true;
}

GUID AssetRegistry::FindSubassetContainer(const GUID& subasset) const
{
    if (subasset.IsNull())
        return GUID::Null();
    std::lock_guard indexLock(m_SubassetContainerMutex);
    if (!m_SubassetContainersBuilt)
    {
        // Containers journal only into the project store (RegisterSubassetDeriveKeys refuses
        // immutable and read-only mounts), so that is the one journal to read.
        if (SharedPtr<SourceEntry> project = ProjectSourcePinned(); project && project->HasStore())
        {
            project->Store->IterateAssets([this](const AssetDatabase::AssetRecord& rec)
            {
                if (auto it = rec.kv.find(kSubassetDeriveKeysKvKey); it != rec.kv.end())
                {
                    for (const String& key : SplitSubassetDeriveKeys(it->second))
                        m_SubassetContainers[GUID::Derive(rec.guid, key)] = rec.guid;
                }
            });
        }
        m_SubassetContainersBuilt = true;
    }
    const auto it = m_SubassetContainers.find(subasset);
    return it != m_SubassetContainers.end() ? it->second : GUID::Null();
}

void AssetRegistry::ForgetSubassetContainers()
{
    std::lock_guard indexLock(m_SubassetContainerMutex);
    m_SubassetContainers.clear();
    m_SubassetContainersBuilt = false;
}

} // namespace GameEngine
