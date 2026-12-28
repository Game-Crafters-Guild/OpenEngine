#pragma once

#include "AssetDatabase/AssetRecord.h"
#include "Types/FunctionRef.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace GameEngine::AssetDatabase
{

// What a save should do when another PROCESS holds this store's write lock.
// Only a store that has one (AssetStore_TextJsonl::SetCrossProcessWriteLockFile)
// can be contended; for every other store both answers are the same.
enum class StoreSaveWait : uint8
{
    // Fail with an error rather than park the calling thread. For the flush that
    // runs on a job worker: the caller keeps the deltas and retries next tick.
    NonBlocking,
    // Wait the peer out. For a caller that has no next tick — shutdown, unmount,
    // rebind — where a refused save is an edit thrown away. Bounded by the
    // peer's own save, and a dead peer's lock is released by the OS.
    WaitForPeers,
};

// The store's file, as the store found it when it last looked.
enum class StoreFileState : uint8
{
    // The store holds every row of the file, or the file does not exist.
    Read,
    // The file is empty or has no format header. The store did not take its rows.
    Damaged,
    // A line of the file is no row (StoreFileLook::BrokenLine). The store keeps the rows that it has, or at its load
    // the rows of the other lines, and does not write until a person corrects the line. A cut last line that a save
    // left is healed instead: at a load, and in a file that processes share.
    BrokenLine,
    // Version control left merge markers in the file. The store holds the rows of both sides and does not write.
    Conflicted,
    // A newer version of the engine wrote the file, so a row can mean something else than here. The store takes no row
    // of it, keeps the rows that it has, and does not write.
    NewerVersion,
    // The file could not be read, or it changed during the read. The next look reads it again.
    Busy,
};

struct StoreFileLook
{
    StoreFileState State = StoreFileState::Read;
    // Of the state BrokenLine: the first such line and what is wrong, as "line 12 (what is wrong)".
    std::string BrokenLine;
    // Another program wrote or removed the file since the store last read or wrote it.
    bool Changed = false;
};

// What JoinFileChanges changed in the store: each row and redirect as it was and as it is now.
struct StoreFileChanges
{
    struct Row
    {
        std::optional<AssetRecord> Before;
        std::optional<AssetRecord> After;
        bool WasInFile = false; // the file held a row with this GUID, so a saved scene can name it
    };
    struct Redirect
    {
        GUID From = GUID::Null();
        GUID Before = GUID::Null(); // null: no redirect
        GUID After = GUID::Null();  // null: no redirect
    };

    std::vector<Row> Rows;
    std::vector<Redirect> Redirects;

    bool Empty() const { return Rows.empty() && Redirects.empty(); }
};

// Authoritative persistence for asset identity + user-authored metadata.
// This is designed to be git-friendly (text format, deterministic output).
class IAssetStore
{
  public:
    virtual ~IAssetStore() = default;

    virtual bool LoadFromFile(const std::filesystem::path& filePath, std::string* outError = nullptr) = 0;
    virtual bool SaveToFile(const std::filesystem::path& filePath, std::string* outError = nullptr,
                            StoreSaveWait wait = StoreSaveWait::NonBlocking) = 0;

    // Another program can write the store's file while the store is open: version control, a second editor, a tool.
    // True when the file at `filePath`, the store's own, is not as this store last read or wrote it. One file-system
    // call; on a disk with a clock of whole seconds also a read of the file for two seconds after each write.
    virtual bool IsFileChanged(const std::filesystem::path& filePath) = 0;
    // Reads the file when IsFileChanged and joins it row by row with the changes of this store that are not saved.
    // The file wins, except for a value that changed only here.
    virtual StoreFileLook JoinFileChanges(const std::filesystem::path& filePath) = 0;
    // Drains what the joins changed since the last call. SaveToFile joins too.
    virtual StoreFileChanges TakeFileChanges() = 0;

    // For a file that cannot be saved: writes the unsaved changes, each with the saved row that it changed, to
    // `filePath`. ReadUnsavedChanges joins them with the rows of a later session, each where the row still has the value
    // that it changed. A newer value stays, and a row that is gone comes back only for a renamed file. The log names
    // each change that is dropped. While the file has a broken line, no value is newer.
    virtual bool WriteUnsavedChanges(const std::filesystem::path& filePath, std::string* outError = nullptr) const = 0;
    virtual bool ReadUnsavedChanges(const std::filesystem::path& filePath, std::string* outError = nullptr) = 0;
    // Another number after each change that WriteUnsavedChanges writes.
    virtual uint64 GetUnsavedRevision() const = 0;

    // Upsert/remove records. UpsertAsset writes the record whole — use it only
    // where the caller owns every field (replay, reconciliation, tools).
    virtual bool UpsertAsset(const AssetRecord& record, std::string* outError = nullptr) = 0;
    virtual bool RemoveAsset(const GUID& guid, std::string* outError = nullptr) = 0;
    // For a file that is at `canonicalPath` again: puts back the row that RemoveAsset took from there last, with its
    // GUID and settings, also after a save. A table that another program writes replaces the removed rows. Returns the
    // GUID, or nothing when no such row is known, the path has a row, or the GUID has or had a later one elsewhere.
    virtual std::optional<GUID> RestoreRemovedAsset(const std::string& canonicalPath) = 0;
    // Removes the row of a file that gets another GUID, and returns it. RestoreRemovedAsset does not know it: a new file
    // at the path is another asset.
    virtual std::optional<AssetRecord> TakeAsset(const GUID& guid) = 0;
    virtual bool MarkMissing(const GUID& guid, bool missing, std::string* outError = nullptr) = 0;

    // Fold one registrar's observation onto the stored row under this store's
    // lock, clear the missing tombstone, and report the row as it now stands.
    // Registration paths use this rather than read-merge-upsert: concurrent
    // registrars of one asset (a directory scan and a caller registering the
    // same file) otherwise resolve last-writer-wins on stale snapshots, and the
    // one that could not classify the asset wins as often as the one that
    // could. The path of the row stays when RowKeepsItsPath says so; a rename
    // writes its letters with UpsertAsset.
    virtual StoreMergeResult MergeObservation(const AssetObservation& observation,
                                              AssetRecord& outMerged,
                                              std::string* outError = nullptr) = 0;

    // Queries.
    virtual bool TryGetAsset(const GUID& guid, AssetRecord& outRecord) const = 0;
    // Path identity is case-insensitive (AssetPaths::FoldStorePathKey), so a
    // query resolves the one row for that file whatever case it is spelled in
    // — matching the identity policy GUID::Derive callsites already apply.
    virtual std::optional<GUID> LookupGuidByPath(const std::string& canonicalPath) const = 0;
    virtual std::vector<AssetRecord> EnumerateAssets() const = 0;
    // Visit every record in place. Preferred over EnumerateAssets for a
    // caller that walks the records once and discards them: no record is
    // copied, so a 50K-record store costs a traversal instead of a deep
    // copy of every path string and kv map.
    //
    // Reentrancy: `visit` runs under the lock guarding the store's records
    // (a non-recursive mutex in AssetStore_TextJsonl), so it must not call
    // back into the store — mutations self-deadlock, and reads do too.
    // Capture what is needed and act after IterateAssets returns. Keep the
    // visitor cheap for the same reason: it extends the lock hold.
    //
    // Callers that mutate the store while walking it, or that need the
    // records to outlive the call, keep EnumerateAssets.
    virtual void IterateAssets(const std::function<void(const AssetRecord&)>& visit) const = 0;
    // Record count without materializing the full record vector (E6c —
    // EnumerateAssets copies every record just to be .size()'d otherwise).
    virtual size_t CountAssets() const = 0;

    // Key/value metadata helpers.
    virtual bool SetKeyValue(const GUID& guid, const std::string& key, const std::string& value, std::string* outError = nullptr) = 0;
    virtual bool TryGetKeyValue(const GUID& guid, const std::string& key, std::string& outValue) const = 0;
    // Removes `key` from the asset's kv. True when the asset has a record, also when it had no such key.
    virtual bool RemoveKeyValue(const GUID& guid, const std::string& key, std::string* outError = nullptr) = 0;

    // Redirects (optional, Unreal-style).
    virtual bool AddRedirect(const GUID& from, const GUID& to, std::string* outError = nullptr) = 0;
    virtual bool RemoveRedirect(const GUID& from, std::string* outError = nullptr) = 0;
    virtual std::optional<GUID> ResolveRedirect(const GUID& from) const = 0;
    virtual std::vector<RedirectRecord> EnumerateRedirects() const = 0;
    /// Calls `visit` for each GUID whose redirect chain leads to `target` until `visit` returns true.
    /// `visit` runs under the store's lock and must not call the store.
    /// @return true when `visit` stopped the walk.
    virtual bool VisitRedirectSourcesTo(const GUID& target, FunctionRef<bool(const GUID&)> visit) const = 0;
    // The GUIDs that VisitRedirectSourcesTo visits, as a list.
    std::vector<GUID> FindRedirectSourcesTo(const GUID& target) const
    {
        std::vector<GUID> sources;
        VisitRedirectSourcesTo(target,
                               [&sources](const GUID& source)
                               {
                                   sources.push_back(source);
                                   return false;
                               });
        return sources;
    }

    // Folder ship rules: one per folder, keyed by its root-relative path with case folded.
    // Scans and repairs of asset records never read or remove them. A set fails for an empty rule
    // text and for a folder that is not under the root (rooted, or with a ".." segment).
    virtual bool SetFolderShipRule(const std::string& folder, const std::string& ship,
                                   std::string* outError = nullptr) = 0;
    // Removes the rule of `folder`. A folder with no rule is no change, so a clear cannot fail.
    virtual void ClearFolderShipRule(const std::string& folder) = 0;
    virtual std::vector<FolderShipRuleRecord> ListFolderShipRules() const = 0;
    // The stored lines that name a folder ship rule but hold no valid one, as written. A save keeps them.
    virtual std::vector<std::string> ListUnreadableFolderShipRules() const = 0;

    // Conflicts encountered when this store last loaded from disk (e.g.
    // duplicate GUIDs across rows, malformed records). Default-empty for
    // stores that don't track parse-time conflicts; the JSONL backend
    // overrides to return the conflicts it accumulated during LoadFromFile.
    virtual std::vector<std::string> GetLoadConflicts() const { return {}; }

    // Drains the records this store evicted because another GUID claimed their
    // path key, in any spelling: one file that ended up with two rows. The
    // mount decides which are owed a redirect (AssetRegistry::
    // DrainDisplacedIdentities) and consumes those (MergeDisplacedStoreRecords)
    // to redirect each retired GUID onto the row that owns the path now, so
    // references authored against it keep resolving. Default-empty for stores
    // that do not arbitrate path keys.
    virtual std::vector<AssetRecord> TakeDisplacedRecords() { return {}; }

    // The version of the content that the owner of this store last compared the rows with: for the table of a package,
    // which version of the package. The store only keeps the text. Empty when no owner wrote one, when the file holds
    // no readable one, and when a merge left two.
    virtual std::string GetContentVersion() const = 0;
    // False when `version` is the present one. A save writes it with the rows. WriteUnsavedChanges leaves it out: the
    // owner then compares the rows again at the next start.
    virtual bool SetContentVersion(const std::string& version) = 0;

    // The next save that has changes writes the whole file with its rows sorted, and adds no lines to the old one.
    virtual void RewriteFileOnNextSave() = 0;
};

} // namespace GameEngine::AssetDatabase


