#pragma once

#include "AssetDatabase/IAssetStore.h"
#include "FileSystem/FileFacts.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <chrono>
#include <mutex>
#include <optional>

namespace JobSystem
{
class WorkStealingThreadPool;
}

namespace GameEngine::AssetDatabase
{

// Authoritative store backed by a single JSON Lines file (one record per line).
//
// File format v2 (current):
//   First non-comment line is a header record:
//     {"format":"assetdb","version":2}
//   Followed by asset and redirect records, in any mix of upsert and delete
//   shapes (replayed in file order; last write wins per guid / per
//   redirect_from):
//     Asset upsert:    {"guid":"...","path":"...","type":"Texture","missing":false,"kv":{...}}
//     Asset delete:    {"guid":"...","deleted":true}
//     Redirect upsert: {"redirect_from":"...","redirect_to":"..."}
//     Redirect delete: {"redirect_from":"...","redirect_to":""}
//     Folder ship rule set:   {"folder_rule":"Data/Dev","ship":"never"}
//     Folder ship rule clear: {"folder_rule":"Data/Dev","ship":""}
//   A change to a folder ship rule makes the next save a snapshot.
//
// SaveToFile flushes the unsaved changes as delta-append records when the file
// is already v2 and the post-write append count is under the compaction
// threshold. Otherwise it rewrites the whole file as a fresh v2 snapshot
// (sorted by GUID, canonical key order). A save with nothing to write leaves
// the store's own v2 file untouched when it loaded without conflicts.
// A row that comes back takes its removal line out of the file again, and a save
// that only removes rows does not rewrite a v2 file that loaded without
// conflicts. So a file that goes and comes back leaves the bytes as they were,
// and version control sees no change.
// LoadFromFile reads either v1 (pre-version-header) or v2 files transparently.
// It fails for a file of a higher version, and a save of the store's own file
// does not write over one. A store that writes its first file, or saves to
// another path, does not look: ask IsFileOfNewerVersion before.
//
// The store's own file is the one that it last read or wrote. Another program
// can change it: version control, a second editor, a tool. A save never writes
// over rows that the store has not read: it joins the file first
// (JoinFileChanges). A file with merge markers is read and never written. A
// file with a line that is no row is neither read nor written until a person
// corrects it. Only a last line without an end can come from a save that
// stopped: a load drops it, and the next save writes the file whole.
//
// Record paths are canonical-relative to the store's mount root — never
// absolute. UpsertAsset rejects absolute paths; LoadFromFile quarantines
// them (GetLoadQuarantinedRecords) instead of admitting them to the live
// maps, so the contract holds on both the write and read boundaries.
//
// Path IDENTITY is case-folded (AssetPaths::FoldStorePathKey): a row keeps the
// spelling it was written with, but one file is one row and one GUID whatever
// case a query or a historical journal line uses. A row displaced by another
// GUID taking its path key, in any spelling, is reported through
// TakeDisplacedRecords so the mount can redirect its GUID forward instead of
// dropping it.
class AssetStore_TextJsonl final : public IAssetStore
{
  public:
    /// @param parsePool The pool a load parses a large file's lines on
    ///        (ParallelFor; the replay into the maps stays on the calling
    ///        thread): LoadFromFile and the re-read of a cross-process store
    ///        under its write lock. Null parses on the calling thread; pass the
    ///        engine's pool for any store that loads a file a project can grow.
    explicit AssetStore_TextJsonl(JobSystem::WorkStealingThreadPool* parsePool);
    ~AssetStore_TextJsonl() override = default;

    /// The version that a save writes into the format line, and the highest one that a load takes. An engine in use
    /// knows a newer file by this line alone, so a later version keeps the names in it and a whole number. When it goes
    /// up, the first save must write an older file whole, because an added row leaves the format line as it is.
    static constexpr int kFormatVersion = 2;
    /// True for a store file that a newer version of the engine wrote. Reads the whole file: a merge can leave the
    /// format line of the newer version below other lines.
    static bool IsFileOfNewerVersion(const std::filesystem::path& filePath);
    /// Says that a newer version of the engine wrote the file, and what to do.
    static std::string DescribeNewerVersion(const std::filesystem::path& filePath);

    bool LoadFromFile(const std::filesystem::path& filePath, std::string* outError) override;
    // The wait default repeats the interface's deliberately: a caller holding
    // this type concretely would not see the base declaration's, and the two
    // must never disagree.
    bool SaveToFile(const std::filesystem::path& filePath, std::string* outError,
                    StoreSaveWait wait = StoreSaveWait::NonBlocking) override;

    bool IsFileChanged(const std::filesystem::path& filePath) override;
    StoreFileLook JoinFileChanges(const std::filesystem::path& filePath) override;
    StoreFileChanges TakeFileChanges() override;
    bool WriteUnsavedChanges(const std::filesystem::path& filePath, std::string* outError) const override;
    bool ReadUnsavedChanges(const std::filesystem::path& filePath, std::string* outError) override;
    uint64 GetUnsavedRevision() const override;

    /// Serialize every write of this store against other PROCESSES on an
    /// advisory lock at @p lockFile, for a store file more than one process can
    /// reach — an engine package's manifest is written by every editor and
    /// developer Player built from the same checkout. Without it two appends can
    /// land inside one another; a torn line is file damage, not a lost update.
    ///
    /// Whether a contended save waits is the caller's call (StoreSaveWait): the
    /// flush on a job worker fails rather than park it and retries next tick,
    /// while shutdown, unmount and rebind — which have no next tick — wait the
    /// peer out. Either way nothing is drained before the lock is held, so a
    /// refused save keeps its deltas.
    ///
    /// Holding it, the join and the write of a save are one step for the other
    /// processes, so no row that a peer commits between the two is lost. A
    /// damaged file is refused, not rewritten: a peer can still repair it.
    ///
    /// Set once at setup, before the store is handed to anything that can write
    /// it: it is read unsynchronized on every save.
    void SetCrossProcessWriteLockFile(std::filesystem::path lockFile);

    bool UpsertAsset(const AssetRecord& record, std::string* outError) override;
    bool RemoveAsset(const GUID& guid, std::string* outError) override;
    std::optional<GUID> RestoreRemovedAsset(const std::string& canonicalPath) override;
    std::optional<AssetRecord> TakeAsset(const GUID& guid) override;
    bool MarkMissing(const GUID& guid, bool missing, std::string* outError) override;
    StoreMergeResult MergeObservation(const AssetObservation& observation,
                                      AssetRecord& outMerged,
                                      std::string* outError) override;

    bool TryGetAsset(const GUID& guid, AssetRecord& outRecord) const override;
    std::optional<GUID> LookupGuidByPath(const std::string& canonicalPath) const override;
    std::vector<AssetRecord> EnumerateAssets() const override;
    void IterateAssets(const std::function<void(const AssetRecord&)>& visit) const override;
    size_t CountAssets() const override;

    bool SetKeyValue(const GUID& guid, const std::string& key, const std::string& value, std::string* outError) override;
    bool TryGetKeyValue(const GUID& guid, const std::string& key, std::string& outValue) const override;
    bool RemoveKeyValue(const GUID& guid, const std::string& key, std::string* outError) override;

    bool AddRedirect(const GUID& from, const GUID& to, std::string* outError) override;
    bool RemoveRedirect(const GUID& from, std::string* outError) override;
    std::optional<GUID> ResolveRedirect(const GUID& from) const override;
    std::vector<RedirectRecord> EnumerateRedirects() const override;
    bool VisitRedirectSourcesTo(const GUID& target, FunctionRef<bool(const GUID&)> visit) const override;

    bool SetFolderShipRule(const std::string& folder, const std::string& ship, std::string* outError) override;
    void ClearFolderShipRule(const std::string& folder) override;
    std::vector<FolderShipRuleRecord> ListFolderShipRules() const override;
    std::vector<std::string> ListUnreadableFolderShipRules() const override;

    std::string GetContentVersion() const override;
    bool SetContentVersion(const std::string& version) override;
    void RewriteFileOnNextSave() override;

    // Conflict / diagnostics
    std::vector<std::string> GetLoadConflicts() const override;
    bool HasLoadConflicts() const;

    // Records whose path violated the canonical-relative store contract
    // (absolute path) in the last LoadFromFile. Quarantined at load: they
    // never enter the live maps (not enumerable, not path-resolvable) and
    // are never journaled — no tombstones, so a polluted-but-tracked file
    // stays byte-identical across sessions. They remain in the on-disk
    // journal until the next compaction rewrites it. The mount path
    // (AssetRegistry::SetupSourceStore) consumes this list to repair
    // under-root rows and scrub stale derived-cache entries.
    std::vector<AssetRecord> GetLoadQuarantinedRecords() const;

    // Drains the records evicted since the last drain because another GUID
    // claimed their path key under a different SPELLING of it — "Models/X.gltf"
    // and "models/x.gltf" are one file, and one row is now its identity.
    // Accumulated by both journal replay and runtime writes.
    //
    // The evicted GUID may still be referenced by persisted content, so the
    // mount consumes this list (MergeDisplacedStoreRecords) to journal a
    // redirect onto the surviving identity — cascading through the record's
    // subassets.deriveKeys — rather than leaving the reference dangling.
    // Draining rather than peeking keeps the pass idempotent across the
    // several points a mount drains it.
    std::vector<AssetRecord> TakeDisplacedRecords() override;

    // Utility: normalize canonical relative paths stored in the authoritative file.
    static std::string NormalizeCanonicalPath(std::string s);

  private:
    // Lands a whole record in the live maps: path-uniqueness arbitration,
    // re-journal suppression, dirty marking. Requires m_Mutex, which is what
    // lets MergeObservation read and write a row without a concurrent writer
    // slipping between the two.
    StoreMergeResult CommitRecordLocked(const AssetRecord& record, std::string* outError);

    // The changes of this store that its file does not hold: the row, redirect or rule as the file has it, taken
    // before the first change. An empty value: the file has none.
    struct UnsavedChanges
    {
        FastHashMap<GUID, std::optional<AssetRecord>> Assets;
        FastHashMap<GUID, std::optional<GUID>> Redirects; // by redirect_from guid
        FlatMap<std::string, std::optional<FolderShipRuleRecord>> FolderShipRules; // by folded folder
        std::optional<std::string> ContentVersion;

        bool Empty() const
        {
            return Assets.empty() && Redirects.empty() && FolderShipRules.Empty() && !ContentVersion;
        }
        size_t Count() const { return Assets.size() + Redirects.size() + FolderShipRules.Size(); }
    };
    // The unsaved changes that one save writes (see the .cpp).
    class DrainedChanges;

    // The file that this store last read or wrote, and how it was then.
    struct SeenFile
    {
        std::filesystem::path Path;                 // empty: no file read or written yet
        std::optional<FileSystem::FileFacts> Facts; // empty: the file did not exist
        StoreFileState State = StoreFileState::Read;
        // 2: a save can append. 1: a file without a header. 0: no usable file, so the next save writes it whole.
        int FormatVersion = 0;
        // The file has a byte order mark, or lines that are no rows or that a version-1 load did not take. The next save
        // writes it whole.
        bool HasLoadConflicts = false;
        // The first line that is no row, as StoreFileLook::BrokenLine. Empty: each line is right.
        std::string BrokenLine;
        // The file does not end with a line end, so an append writes one first.
        bool LacksLastLineEnd = false;
        // The file is known to be another one than the facts say.
        bool IsReplaced = false;
        // Set while equal facts prove nothing: the disk has a clock of whole seconds, so two files of one second have
        // the same time. The Fnv1a64 of the text, compared at NextContentCompare and for the last time after
        // CompareContentUntil.
        std::optional<uint64> ContentHash;
        std::chrono::steady_clock::time_point NextContentCompare{};
        std::chrono::steady_clock::time_point CompareContentUntil{};
    };
    enum class ContentCompare : uint8
    {
        AtInterval,
        Now,
    };

    // Leaves the store as it is before its first load. Requires m_Mutex.
    void ResetLocked();
    // Requires m_FileMutex.
    bool LoadFromFileUnlocked(const std::filesystem::path& filePath, std::string* outError);
    // Requires m_FileMutex.
    StoreFileLook JoinFileChangesUnlocked(const std::filesystem::path& filePath, ContentCompare compare);
    // Applies the unsaved changes of this store to `file`, a store that holds the rows of a file. Requires m_Mutex of
    // this store and takes that of `file` for each change. `winner` gives a value that changed on both sides.
    enum class Winner
    {
        Own,
        File
    };
    void ReplayUnsavedChangesOnto(AssetStore_TextJsonl& file, Winner winner) const;
    // Takes the rows of `file` in place of the own ones and records what changed. Requires m_Mutex.
    void TakeRowsLocked(AssetStore_TextJsonl& file);
    bool IsOwnFile(const std::filesystem::path& filePath) const;
    // How the own file was when the store last read or wrote it. Requires m_Mutex.
    StoreFileLook SeenLookLocked(bool isChanged) const;
    // True when the own file is not the seen one.
    bool LookForChange(const std::filesystem::path& filePath, ContentCompare compare);
    static bool HasCoarseTime(const SeenFile& seen);
    static void KeepContentHashOnCoarseClock(SeenFile& seen, std::string_view text);
    // The file is the seen one after a write that left it `writtenSize` bytes long. Requires m_Mutex.
    void SetSeenFileAfterWriteLocked(const std::filesystem::path& filePath, int64_t writtenSize);

    // Removes the row and returns it. Requires m_Mutex.
    std::optional<AssetRecord> TakeAssetLocked(const GUID& guid);

    // Keep the saved form before the first change. Called before each change. Require m_Mutex.
    void KeepSavedAssetLocked(const GUID& guid);
    void KeepSavedRedirectLocked(const GUID& from);
    void DropFromRedirectIndexLocked(const GUID& from);
    void KeepSavedFolderShipRuleLocked(const std::string& key);
    // For a file that does not say what each row is, for example with a broken line: the rows that `changes` were made
    // against stand in for the ones of the file. A row that has an unsaved change here stays. Requires m_Mutex.
    void TakeSavedFormsLocked(const UnsavedChanges& changes);
    // Drops each unsaved change whose row is again as the file has it. Requires m_Mutex.
    void ForgetUndoneChangesLocked();

    // Held during a load, a join and a save, so the file and the seen facts change together. Taken before m_Mutex.
    mutable std::mutex m_FileMutex;

    // Mutable for thread-safe const queries with a shared mutex would be ideal, but
    // we keep it simple for now: AssetRegistry is the high-level concurrency boundary.
    mutable std::mutex m_Mutex;

    // No code keeps an iterator or a pointer into these tables across an insert or an erase.
    FastHashMap<GUID, AssetRecord> m_Assets;
    // Keyed by AssetPaths::FoldStorePathKey(record.path), not by the stored
    // spelling — see the class comment.
    FastHashMap<std::string, GUID> m_PathToGuid;
    // What RestoreRemovedAsset puts back: the last removed row of each GUID, and the last removed GUID of each folded
    // path. A row that was removed at another path since then is not the one of this path.
    FastHashMap<GUID, AssetRecord> m_RemovedRows;
    FastHashMap<std::string, GUID> m_RemovedPathToGuid;
    FastHashMap<GUID, GUID> m_Redirects;
    // The reverse of m_Redirects (target -> the GUIDs redirected straight to it). The first VisitRedirectSourcesTo
    // after the table was read builds it. After that AddRedirect and RemoveRedirect keep it in step: a folder that
    // moves adds one redirect for each file and asks after each. Guarded by m_Mutex like m_Redirects.
    mutable FastHashMap<GUID, std::vector<GUID>> m_RedirectSourcesByTarget;
    mutable bool m_RedirectIndexStale = true;
    bool m_RewritesFileOnNextSave = false; // guarded by m_Mutex
    // Keyed by AssetPaths::FoldStorePathKey of the folder.
    FlatMap<std::string, FolderShipRuleRecord> m_FolderShipRules;
    // Lines that name a folder ship rule but hold no valid one. Every snapshot writes them back and
    // keeps the list of the file it wrote. Guarded by m_Mutex.
    std::vector<std::string> m_UnreadableFolderShipRules;
    std::string m_ContentVersion; // guarded by m_Mutex

    std::vector<std::string> m_LoadConflicts;
    std::vector<AssetRecord> m_LoadQuarantined;
    std::vector<AssetRecord> m_DisplacedRecords;

    // Each mutating op keeps the saved form of what it changes here. SaveToFile
    // drains it: for each asset it emits either an upsert record (if still in
    // m_Assets) or a delete record (if absent), and likewise for redirects. The
    // drain is held by a scope object (DrainedChanges in the .cpp) that puts the
    // changes back on every exit but a successful write, a throw included, so the
    // next save still writes them. Guarded by m_Mutex.
    UnsavedChanges m_Unsaved;
    // The rows whose removal line this store wrote, each as the file has it before that line. A save that writes a row
    // or a redirect forgets them: a later line can depend on the removal. Guarded by m_Mutex.
    FastHashMap<GUID, AssetRecord> m_WrittenRemovals;
    uint64 m_UnsavedRevision = 0; // see GetUnsavedRevision; guarded by m_Mutex
    // What the joins changed since the last TakeFileChanges. Guarded by m_Mutex.
    StoreFileChanges m_FileChanges;
    SeenFile m_SeenFile; // guarded by m_Mutex
    // The last line of the file that LoadFromFile read, when it has no end and is no row.
    std::string m_CutLastLine;

    // Compaction triggers — when either fires, the next SaveToFile that writes
    // a row or a redirect rewrites the file as a fresh sorted snapshot instead
    // of appending. Keeps the on-disk file from growing unbounded between
    // compactions, and restores the canonical GUID-sorted ordering for
    // VCS-friendly diffs.
    static constexpr size_t kCompactionThreshold = 1000;
    static constexpr std::chrono::seconds kCompactionMaxAge{300}; // 5 minutes

    size_t m_AppendsSinceCompaction = 0;
    std::chrono::steady_clock::time_point m_LastCompactionTime{};

  public:
    // Test seam: lets tests reduce kCompactionThreshold to a small value so
    // they don't have to write 1000+ records to exercise the compaction
    // path. nullopt restores the default constant. Thread-safe; takes the
    // store mutex.
    void SetCompactionThresholdForTesting(std::optional<size_t> threshold);
    // Test seam mirroring the threshold override for the wall-clock trigger, so
    // a test can exercise age-driven compaction without sleeping for
    // kCompactionMaxAge. nullopt restores the default constant.
    void SetCompactionMaxAgeForTesting(std::optional<std::chrono::steady_clock::duration> maxAge);
    // Read-only diagnostic: how many appends have happened since the last
    // compaction (or since open if no compaction has happened yet). Useful
    // in tests to assert the dirty bookkeeping.
    size_t GetAppendsSinceCompactionForTesting() const;

  private:
    // Empty when this store's file is this process's alone (the common case).
    JobSystem::WorkStealingThreadPool* m_ParsePool = nullptr;
    std::filesystem::path m_CrossProcessWriteLockFile;
    // When set, overrides kCompactionThreshold for this store instance only.
    std::optional<size_t> m_CompactionThresholdOverride;
    // When set, overrides kCompactionMaxAge for this store instance only.
    std::optional<std::chrono::steady_clock::duration> m_CompactionMaxAgeOverride;
};

} // namespace GameEngine::AssetDatabase


