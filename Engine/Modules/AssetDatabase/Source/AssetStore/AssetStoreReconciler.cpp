#include "AssetDatabase/AssetStoreReconciler.h"

#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileSystem.h"

#include "AssetCore/AssetTreeWalk.h"
#include "AssetCore/PathNormalization.h"
#include "AssetCore/SnapshotFingerprint.h"
#include "AssetCore/SubassetDeriveKeys.h"
#include "AssetDatabase/AssetRecord.h"
#include "AssetDatabase/IAssetDbCache.h"
#include "AssetDatabase/IAssetStore.h"
#include "AssetDatabase/RedirectChain.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace GameEngine::AssetDatabase
{

namespace
{

static std::filesystem::path ReconcilerTrimTrailingSeparators(std::filesystem::path p)
{
    // std::filesystem::path::filename() may be empty when the path ends with a
    // trailing separator. Trim those so leaf checks (".../Assets") behave
    // consistently for inputs like "Assets/" or "C:\Foo\Assets\".
    std::filesystem::path prev;
    while (!p.empty() && p.filename().empty())
    {
        prev = p;
        p = p.parent_path();
        if (p == prev)
            break; // root reached
    }
    return p;
}

static bool IsAssetsLeafDirectory(const std::filesystem::path& p)
{
    if (p.empty())
        return false;
    const std::filesystem::path trimmed = ReconcilerTrimTrailingSeparators(p);
    if (trimmed.empty())
        return false;
    return ToLowerAscii(PathToUtf8(trimmed.filename())) == "assets";
}

static bool StartsWithAssetsSegment(std::string canonicalPath)
{
    canonicalPath = AssetPaths::CanonicalizeStorePath(std::move(canonicalPath));

    if (canonicalPath.starts_with("./"))
    {
        canonicalPath.erase(0, 2);
    }

    if (canonicalPath.size() < 6)
        return false;

    const std::string head = ToLowerAscii(canonicalPath.substr(0, 6));
    if (head != "assets")
        return false;

    if (canonicalPath.size() == 6)
        return true;

    return canonicalPath[6] == '/';
}

static std::string StripLeadingAssetsSegment(std::string canonicalPath)
{
    canonicalPath = AssetPaths::CanonicalizeStorePath(std::move(canonicalPath));

    while (canonicalPath.starts_with("./"))
    {
        canonicalPath.erase(0, 2);
    }

    if (!StartsWithAssetsSegment(canonicalPath))
        return canonicalPath;

    if (canonicalPath.size() <= 6)
        return std::string{};

    if (canonicalPath[6] == '/')
        return canonicalPath.substr(7);

    return canonicalPath.substr(6);
}

// True when the question for a file failed, for example below a folder that this user cannot enter: the file can be
// there. A name that is too long and a link that leads round in a loop are answers, because no file has such a path.
static bool GaveNoAnswer(std::filesystem::file_type kind, const std::error_code& error)
{
    return kind == std::filesystem::file_type::none && error != std::errc::filename_too_long &&
           error != std::errc::too_many_symbolic_link_levels;
}

/// A tier-4 pairing awaiting the end of the match loop (see the matcher).
struct PendingRenameSuggestion
{
    GUID MissingGuid;
    /// The candidate's registered GUID; null under the Stored scheme.
    GUID CandidateGuid;
    std::string CandidatePath;
};

// Enough log lines to see the shape of a bad reconcile without a 500-line wall
// when a whole tree moves; the count in the summary line carries the rest.
constexpr size_t kMaxSuggestionLogLines = 5;

// Persist the run's weak-evidence pairings and announce them. Rate limiting is
// per run rather than per wall-clock interval because this pass runs once per
// mount at startup: a clock-based gate would silently drop every suggestion
// after the first and report no total at all.
void RecordRenameSuggestions(const IAssetStore& store,
                             IAssetDbCache& cache,
                             const std::vector<PendingRenameSuggestion>& pending,
                             const std::unordered_set<std::string>& matchedGuids,
                             ReconcileStats& outStats)
{
    size_t logged = 0;
    for (const PendingRenameSuggestion& p : pending)
    {
        // A stronger tier claimed this absentee after the suggestion was
        // queued — it is healing, not waiting for review.
        if (matchedGuids.find(p.MissingGuid.ToString()) != matchedGuids.end())
            continue;

        AssetRecord missingRec{};
        if (!store.TryGetAsset(p.MissingGuid, missingRec))
            continue;

        IAssetDbCache::RenameSuggestion suggestion{};
        suggestion.MissingGuid = p.MissingGuid;
        suggestion.MissingPath = missingRec.path;
        suggestion.CandidateGuid = p.CandidateGuid;
        suggestion.CandidatePath = p.CandidatePath;
        suggestion.EvidenceTier = kRenameEvidenceTierDirExt;
        if (!cache.RecordRenameSuggestion(suggestion, nullptr))
            continue;

        ++outStats.Suggested;
        if (logged < kMaxSuggestionLogLines)
        {
            ++logged;
            Logger::Log::Warning(
                "AssetRegistry: possible rename '{}' ({}) -> '{}' — same folder and extension is "
                "the only evidence, so it was NOT healed and '{}' stays missing. Recorded as a "
                "suggestion; confirming it emits the redirect that 'Asset Database/Fix Up "
                "Redirects' then propagates to referencing assets.",
                missingRec.path, p.MissingGuid.ToString(), p.CandidatePath, missingRec.path);
        }
    }

    if (outStats.Suggested > logged)
    {
        Logger::Log::Warning(
            "AssetRegistry: {} further rename suggestion(s) recorded and not logged individually.",
            outStats.Suggested - logged);
    }
}

// Drop advisory pairings whose subject is no longer a missing record. A
// suggestion outlives its subject in ways neither of the two existing removal
// paths sees: the Stored scheme rebinds an absentee in a later session without
// routing through the cache's re-clear, and a candidate can itself vanish,
// leaving a row that points at nothing. `stillMissing` is this run's absentee
// set — scheme-neutral by construction, which a SQL predicate over the cache's
// own missing column would not be (Stored rests the flag in the journal). A
// record without an answer can be missing, so its suggestion waits.
void PurgeStaleRenameSuggestions(IAssetDbCache& cache,
                                 const std::vector<AssetRecord>& stillMissing,
                                 ReconcileStats& outStats)
{
    const std::vector<IAssetDbCache::RenameSuggestion> suggestions = cache.EnumerateRenameSuggestions();
    if (suggestions.empty())
        return;

    std::unordered_set<GUID> missingGuids;
    missingGuids.reserve(stillMissing.size());
    for (const AssetRecord& rec : stillMissing)
        missingGuids.insert(rec.guid);
    for (const AssetRecord& rec : outStats.WithoutAnswer)
        missingGuids.insert(rec.guid);

    for (const IAssetDbCache::RenameSuggestion& s : suggestions)
    {
        if (missingGuids.count(s.MissingGuid) != 0)
            continue;
        if (cache.RemoveRenameSuggestion(s.MissingGuid, nullptr))
            ++outStats.StaleSuggestionsPurged;
    }
}

// Enough log lines to name the ghosts a run collected without a wall of them
// when a long-dead folder finally ages out; the summary carries the count.
constexpr size_t kMaxCollectedGhostLogLines = 5;

/// Retention pass (Derived only). `absentees` is this run's missing set;
/// `matchedGuids` names the ones a heal already consumed. Returns true if the
/// STORE changed.
bool CollectGhostGarbage(IAssetStore& store,
                         IAssetDbCache& cache,
                         const ReconcileGhostRetention& retention,
                         const std::vector<AssetRecord>& absentees,
                         const std::unordered_set<std::string>& matchedGuids,
                         ReconcileStats& outStats,
                         std::vector<GUID>* outCollected)
{
    if (!retention.Armed() || absentees.empty())
        return false;

    // A cache built from scratch this session has empty derived indices, and
    // the two facts this pass destroys a record on are read from them. Neither
    // recovers in time: fingerprints repopulate only for files the scan
    // actually processes, and dependency edges are built LAZILY on first query
    // -- no scan path writes them at all. So every ghost would read
    // never-healable with zero dependents, and a referenced tombstone whose
    // references simply have not been queried yet would be collected. Wait for
    // a session whose indices mean something.
    if (cache.WasSchemaReset())
    {
        Logger::Log::Info(
            "AssetRegistry: ghost retention skipped this session - the asset cache was rebuilt "
            "from scratch, so dependency and fingerprint data carry no evidence yet");
        return false;
    }

    std::unordered_map<GUID, IAssetDbCache::GhostRow> ghostRows;
    for (const IAssetDbCache::GhostRow& row : cache.EnumerateGhostRows())
        ghostRows.emplace(row.Guid, row);
    if (ghostRows.empty())
        return false;

    // An outstanding suggestion is a rename hypothesis waiting on the user.
    // Collecting its subject would answer the question by destroying it, so a
    // suggested ghost is retained however old it is.
    std::unordered_set<GUID> suggested;
    for (const IAssetDbCache::RenameSuggestion& s : cache.EnumerateRenameSuggestions())
        suggested.insert(s.MissingGuid);

    const int64_t currentSession = cache.GetSessionCounter();
    bool dirty = false;
    size_t logged = 0;

    for (const AssetRecord& rec : absentees)
    {
        // Defence in depth rather than the ordering guarantee: a heal already
        // removed this ghost's cache row, so the lookup below would miss it
        // anyway. What actually keeps a healable ghost is that this pass runs
        // after the matcher.
        if (matchedGuids.count(rec.guid.ToString()) != 0)
            continue;
        auto rowIt = ghostRows.find(rec.guid);
        if (rowIt == ghostRows.end())
            continue;
        IAssetDbCache::GhostRow& row = rowIt->second;

        // Unstamped: the record was flagged before retention existed, or by a
        // path that had no session to stamp. Start its clock now — inventing
        // an age would collect a ghost this machine has never actually
        // watched sit missing.
        if (row.MissingSinceSession <= 0)
        {
            row.MissingSinceSession = currentSession;
            if (cache.SetAssetMissing(rec, true, currentSession, nullptr))
                ++outStats.GhostsStamped;
        }

        const int64_t age = currentSession - row.MissingSinceSession;
        const bool agedOut =
            retention.MaxMissingSessions > 0 &&
            age >= static_cast<int64_t>(retention.MaxMissingSessions);
        const bool neverHealable = retention.CollectNeverHealable && !row.HasFingerprint;
        if (!agedOut && !neverHealable)
            continue;

        // A deleted asset's references resolve to its tombstone rather than
        // to nothing, so anything still pointing at this ghost keeps it alive
        // regardless of age or healability — the same predicate the
        // live-delete path uses to choose tombstone over removal, minus its
        // liveness refinement (the registry's resident map is not reachable
        // from here), so this errs toward retaining.
        if (suggested.count(rec.guid) != 0 ||
            cache.CountDependents(rec.guid) > 0 ||
            (!rec.path.empty() && cache.CountDependentsByPath(rec.path) > 0) ||
            !cache.EnumerateProducedAssets(rec.guid).empty())
        {
            ++outStats.GhostsRetained;
            continue;
        }

        // Disposal is S2's ghost-removal shape: journal record, cache row
        // (which takes deps, kv mirror and any rename suggestion with it),
        // and the provenance row RemoveAsset deliberately leaves behind.
        (void)store.RemoveAsset(rec.guid, nullptr);
        (void)cache.RemoveAsset(rec.guid, nullptr);
        (void)cache.UnregisterProvenance(rec.guid, nullptr);
        dirty = true;
        ++outStats.GhostsCollected;
        if (outCollected)
            outCollected->push_back(rec.guid);

        if (logged < kMaxCollectedGhostLogLines)
        {
            ++logged;
            Logger::Log::Info(
                "AssetRegistry: collected ghost '{}' ({}) - missing for {} session(s){}, nothing "
                "references it",
                rec.path, rec.guid.ToString(), age,
                row.HasFingerprint ? "" : ", no fingerprint so no rename match was ever possible");
        }
    }

    if (outStats.GhostsCollected > logged)
    {
        Logger::Log::Info("AssetRegistry: {} further ghost(s) collected and not logged individually.",
                          outStats.GhostsCollected - logged);
    }

    return dirty;
}

// The absentees of one bucket that a file can still take, without those that `unpairedSince` puts into `session` or
// later. What one scan registered was there together, so two of its files with one content are twins and no rename.
static std::vector<GUID> UnmatchedAbsentees(const std::unordered_map<std::string, std::vector<GUID>>& buckets,
                                            const std::string& key, const std::unordered_set<std::string>& matched,
                                            const std::unordered_map<GUID, int64_t>& unpairedSince, int64_t session)
{
    std::vector<GUID> absentees;
    const auto bucket = buckets.find(key);
    if (bucket == buckets.end())
        return absentees;
    absentees.reserve(bucket->second.size());
    std::copy_if(bucket->second.begin(), bucket->second.end(), std::back_inserter(absentees),
                 [&](const GUID& guid)
                 {
                     const auto since = unpairedSince.find(guid);
                     return (since == unpairedSince.end() || since->second < session) &&
                            !matched.contains(guid.ToString());
                 });
    return absentees;
}

constexpr size_t kNoFile = std::numeric_limits<size_t>::max();

// The scan's limit: a file is found only when its hash has the form of the saved one.
constexpr int64_t kReconcileHashSizeLimit = AssetCore::SnapshotFingerprint::kScanPrefixFormMaxFileBytes;

struct RenamedFiles
{
    std::vector<size_t> FileOf; // For each record, the index of its file, or kNoFile.
    std::vector<bool> IsKnown;  // For each file, whether it has the id of the file that a record had.
};

// Finds the renamed files of `records`, whose missing flags are those of the last start. The first `replacedCount`
// files are those that the first records have at their paths now, and the others have no record. A path has one record,
// so a file that another record has is given only when that record leaves it too.
// Only the file id answers here. A copy tool, a sync service and version control give each file a new one, and then the
// record stays with its path: its file can have got the content of another one.
RenamedFiles FindRenamedFiles(const IAssetDbCache& cache, const std::vector<AssetRecord>& records,
                              const std::vector<FileAtPath>& files, size_t replacedCount)
{
    std::unordered_map<std::string_view, size_t> fileById;
    for (size_t file = 0; file < files.size(); ++file)
        fileById.emplace(files[file].Facts.Id, file);

    std::vector<size_t> found(records.size(), kNoFile);
    std::vector<size_t> written(records.size(), kNoFile); // the file with the id of the record's one and other content
    std::vector<bool> isKnown(files.size(), false);
    std::vector<bool> isTaken(files.size(), false);
    std::vector<bool> hasLostItsPath(replacedCount, false);
    for (size_t record = 0; record < records.size(); ++record)
    {
        IAssetDbCache::FileFingerprint saved;
        if (!cache.TryGetFileFingerprint(records[record].guid, saved) || saved.fileId.empty())
            continue;
        const auto it = fileById.find(saved.fileId);
        if (it == fileById.end() || isTaken[it->second])
            continue;
        const bool isReplaced = record < replacedCount;
        const bool isNewFile = it->second >= replacedCount;
        // The caller's match by file id finds a new file for a record without a file.
        if ((isReplaced && it->second == record) || (!isReplaced && isNewFile))
            continue;
        // A program can keep the old file of a save under another name, so the new name needs the same extension.
        const FileAtPath& file = files[it->second];
        if (LowerCaseExtension(PathFromUtf8(file.Path)) != LowerCaseExtension(PathFromUtf8(records[record].path)))
            continue;
        // A file system can give the id of a deleted file to a new one, so the size and the time must be the same too.
        // The id alone tells nothing about a record that had no file at the last start.
        if (file.Facts.Size != saved.size || file.Facts.WriteTime != saved.mtime)
        {
            if (!records[record].missing)
            {
                isKnown[it->second] = true;
                written[record] = it->second;
            }
            continue;
        }
        isKnown[it->second] = true;
        isTaken[it->second] = true;
        found[record] = it->second;
        if (!isNewFile)
            hasLostItsPath[it->second] = true;
    }
    // A record whose path has the file of another one now: a person renamed files, so the id alone is enough. Its file
    // was written too.
    for (size_t record = 0; record < replacedCount; ++record)
    {
        const size_t file = written[record];
        if (hasLostItsPath[record] && found[record] == kNoFile && file != kNoFile && !isTaken[file])
        {
            found[record] = file;
            isTaken[file] = true;
        }
    }
    for (bool isStable = false; !isStable;)
    {
        isStable = true;
        for (size_t& file : found)
        {
            if (file >= replacedCount || found[file] != kNoFile)
                continue;
            file = kNoFile;
            isStable = false;
        }
    }
    return {std::move(found), std::move(isKnown)};
}

void SaveFileOfRecord(IAssetDbCache& cache, const GUID& guid, const std::filesystem::path& assetRoot,
                      const FileAtPath& file)
{
    IAssetDbCache::FileFingerprint saved;
    const bool isUnwritten = cache.TryGetFileFingerprint(guid, saved) && !saved.contentHash.empty() &&
                             file.Facts.Size == saved.size && file.Facts.WriteTime == saved.mtime;
    const std::string hash = isUnwritten
                                 ? saved.contentHash
                                 : AssetCore::SnapshotFingerprint::ReadHash(assetRoot / PathFromUtf8(file.Path),
                                                                            file.Facts.Size, kReconcileHashSizeLimit);
    (void)cache.UpdateFileFingerprint(guid, file.Facts.WriteTime, file.Facts.Size, hash, file.Facts.Id, nullptr);
}

// Gives each of `records` that has a renamed file the path of that file. Returns whether one has.
bool FollowRenamedFiles(const std::filesystem::path& assetRoot, IAssetStore& store, IAssetDbCache& cache,
                        const std::vector<AssetRecord>& records, const std::vector<FileAtPath>& files,
                        size_t replacedCount, ReconcileStats& outStats)
{
    const auto [found, isKnown] = FindRenamedFiles(cache, records, files, replacedCount);
    // A known file is of a record that lost it, and the cache keeps that.
    for (size_t record = 0; record < replacedCount; ++record)
    {
        if (found[record] == kNoFile && !isKnown[record] && !files[record].IsWritten)
            outStats.ReplacedFiles.push_back(files[record]);
    }
    // Each record leaves its path before one takes it.
    for (size_t record = 0; record < records.size(); ++record)
    {
        if (found[record] != kNoFile)
            (void)store.RemoveAsset(records[record].guid, nullptr);
    }
    bool hasMoved = false;
    for (size_t record = 0; record < records.size(); ++record)
    {
        if (found[record] == kNoFile)
            continue;
        const FileAtPath& file = files[found[record]];
        AssetRecord moved = records[record];
        moved.path = file.Path;
        moved.missing = false;
        (void)store.UpsertAsset(moved, nullptr);
        (void)store.MarkMissing(moved.guid, false, nullptr);
        (void)cache.UpsertAsset(moved, nullptr);
        SaveFileOfRecord(cache, moved.guid, assetRoot, file);
        ++outStats.Moved;
        outStats.RenamedFiles.push_back(moved.guid);
        hasMoved = true;
    }
    return hasMoved;
}

} // namespace

void SaveFilesOfRecords(const std::filesystem::path& assetRoot, const IAssetStore& store, IAssetDbCache& cache,
                        const std::vector<FileAtPath>& files)
{
    for (const FileAtPath& file : files)
    {
        if (const std::optional<GUID> guid = store.LookupGuidByPath(file.Path))
            SaveFileOfRecord(cache, *guid, assetRoot, file);
    }
}

bool PruneIgnoredStoreRecords(const AssetIgnoreRules& rules,
                              IAssetStore& store,
                              IAssetDbCache* cache,
                              size_t& outRemoved)
{
    outRemoved = 0;
    bool dirty = false;

    const std::vector<AssetRecord> records = store.EnumerateAssets();
    for (const auto& rec : records)
    {
        if (rec.guid.IsNull() || rec.path.empty())
            continue;

        if (!rules.ShouldIgnoreCanonicalRelativePath(rec.path))
            continue;

        (void)store.RemoveAsset(rec.guid, nullptr);
        if (cache)
        {
            (void)cache->RemoveAsset(rec.guid, nullptr);
        }
        ++outRemoved;
        dirty = true;
    }

    return dirty;
}

bool RecoverQuarantinedStoreRecords(const std::filesystem::path& assetRoot,
                                    const std::vector<AssetRecord>& quarantined,
                                    IAssetStore& store,
                                    IAssetDbCache* cache,
                                    size_t& outRepaired,
                                    size_t& outDropped)
{
    outRepaired = 0;
    outDropped = 0;

    for (const auto& rec : quarantined)
    {
        if (rec.guid.IsNull())
            continue;

        std::string canonicalRel;
        if (AssetPaths::TryMakeCanonicalRelativePath(assetRoot, PathFromUtf8(rec.path), canonicalRel) &&
            !canonicalRel.empty())
        {
            // Under this source's own root: re-admit with the path repaired
            // to canonical-relative, preserving the GUID and any
            // user-authored kv — unless the relative key already belongs to
            // another GUID, in which case that record is the healthy one and
            // the quarantined row is a stale duplicate.
            const auto relOwner = store.LookupGuidByPath(canonicalRel);
            if (!relOwner || *relOwner == rec.guid)
            {
                AssetRecord updated = rec;
                updated.path = canonicalRel;
                (void)store.UpsertAsset(updated, nullptr);
                if (cache)
                {
                    (void)cache->UpsertAsset(updated, nullptr);
                }
                ++outRepaired;
                continue;
            }
        }

        // Not recoverable under this root: the record never entered the
        // store, so only the derived cache needs scrubbing. RemoveAsset
        // drops the asset row (fingerprint columns included), the kv
        // mirror, and both directions of dep edges; provenance has its own
        // lifecycle API and is dropped explicitly.
        if (cache)
        {
            (void)cache->RemoveAsset(rec.guid, nullptr);
            (void)cache->UnregisterProvenance(rec.guid, nullptr);
        }
        ++outDropped;
    }

    return outRepaired > 0;
}

bool MergeDisplacedStoreRecords(const std::vector<AssetRecord>& displaced,
                                IAssetStore& store,
                                IAssetDbCache* cache,
                                size_t& outRedirected,
                                size_t& outSubassetRedirects)
{
    outRedirected = 0;
    outSubassetRedirects = 0;

    bool dirty = false;
    for (const auto& old : displaced)
    {
        if (old.guid.IsNull() || old.path.empty())
            continue;

        // The survivor is whoever holds the path key now. LookupGuidByPath
        // folds, so the displaced row's own spelling finds it.
        const auto survivor = store.LookupGuidByPath(old.path);
        if (!survivor || survivor->IsNull() || *survivor == old.guid)
            continue;

        AssetRecord newRec{};
        if (!store.TryGetAsset(*survivor, newRec))
            continue;

        // Copy-if-absent: the survivor's own metadata always wins, but keys
        // only the retired row carried (derive keys, importer settings) must
        // not be lost with it.
        for (const auto& [key, value] : old.kv)
        {
            if (newRec.kv.find(key) != newRec.kv.end())
                continue;
            (void)store.SetKeyValue(*survivor, key, value, nullptr);
            if (cache)
                (void)cache->SetKeyValue(*survivor, key, value, nullptr);
        }

        // The displaced GUID has a row of its own at another path, so it names that asset now. It gets no
        // redirect, and its cache row stays.
        if (AssetRecord ownRec{}; store.TryGetAsset(old.guid, ownRec))
        {
            // The files that the displaced row's asset made follow it to the survivor, as below.
            if (cache)
                (void)cache->RedirectProvenance(old.guid, *survivor, nullptr);
            dirty = true;
            continue;
        }

        // Cascade before the container redirect — same ordering rationale as
        // the offline rename heal.
        if (auto itKeys = old.kv.find(kSubassetDeriveKeysKvKey); itKeys != old.kv.end())
        {
            for (const std::string& key : SplitSubassetDeriveKeys(itKeys->second))
            {
                if (store.AddRedirect(GUID::Derive(old.guid, key),
                                      GUID::Derive(*survivor, key), nullptr))
                {
                    ++outSubassetRedirects;
                }
            }
        }

        const bool redirected = store.AddRedirect(old.guid, *survivor, nullptr);
        if (cache)
        {
            (void)cache->RedirectProvenance(old.guid, *survivor, nullptr);
            // Both rows name one file, and a start that skips an unchanged file does not read it for the survivor.
            IAssetDbCache::FileFingerprint file;
            if (!cache->TryGetFileFingerprint(*survivor, file) && cache->TryGetFileFingerprint(old.guid, file) &&
                store.TryGetAsset(*survivor, newRec))
            {
                (void)cache->UpsertAsset(newRec, nullptr);
                (void)cache->UpdateFileFingerprint(*survivor, file.mtime, file.size, file.contentHash, file.fileId,
                                                   nullptr);
            }
            (void)cache->RemoveRedirectedAsset(old.guid, *survivor, nullptr);
        }

        // Dirty is unconditional on purpose: the displaced rows stay in the
        // journal until a flush compacts them, so a re-drain that adds no new
        // redirects must still request the flush that scrubs the dead rows.
        dirty = true;
        if (redirected)
        {
            ++outRedirected;
            Logger::Log::Info(
                "AssetDatabase: retired duplicate identity {} onto {} — '{}' and '{}' are one asset",
                old.guid.ToString(), survivor->ToString(), old.path, newRec.path);
        }
    }

    return dirty;
}

bool NormalizeLegacyStorePathsIfNeeded(const std::filesystem::path& assetRoot,
                                       IAssetStore& store,
                                       IAssetDbCache* cache,
                                       size_t& outFixed,
                                       size_t& outConflicts)
{
    outFixed = 0;
    outConflicts = 0;

    const std::filesystem::path root = ReconcilerTrimTrailingSeparators(assetRoot);
    if (!IsAssetsLeafDirectory(root))
        return false;

    bool dirty = false;
    const std::vector<AssetRecord> records = store.EnumerateAssets();

    for (const auto& rec : records)
    {
        if (rec.guid.IsNull() || rec.path.empty())
            continue;

        const std::string norm = AssetPaths::CanonicalizeStorePath(rec.path);
        if (!StartsWithAssetsSegment(norm))
            continue;

        const std::string stripped = StripLeadingAssetsSegment(norm);
        if (stripped.empty())
            continue;

        // If the legacy path would resolve to "<assetRoot>/Assets/..." under the current
        // assetRoot, normalize it unless that legacy resolution actually exists on disk.
        const std::filesystem::path absOld = root / PathFromUtf8(norm);

        std::error_code ec;
        std::filesystem::path extendedOld;
        const std::filesystem::path& systemOld = FileSystem::SystemPathOf(absOld, extendedOld);
        const bool oldExists =
            std::filesystem::exists(systemOld, ec) && std::filesystem::is_regular_file(systemOld, ec);

        // If the "old" path exists, do not rewrite; it may be a real nested
        // Assets/Assets/... layout (rare, but we should not break it).
        if (oldExists)
            continue;

        // Avoid collisions: don't rewrite if the stripped path already maps to a different GUID.
        if (auto other = store.LookupGuidByPath(stripped))
        {
            if (*other != rec.guid)
            {
                ++outConflicts;
                continue;
            }
        }

        AssetRecord updated = rec;
        updated.path = stripped;
        (void)store.UpsertAsset(updated, nullptr);
        if (cache)
        {
            (void)cache->UpsertAsset(updated, nullptr);
        }

        dirty = true;
        ++outFixed;
    }

    return dirty;
}

bool StartupReconcileAssetDatabase(const std::filesystem::path& assetRoot,
                                   const AssetIgnoreRules& rules,
                                   IAssetStore& store,
                                   IAssetDbCache* cache,
                                   ReconcileIdentityScheme scheme,
                                   const std::unordered_map<std::string, SnapshotFingerprint>* snapshotByPath,
                                   const std::unordered_map<std::string, int64_t>* snapshotDirMtimeByPath,
                                   const std::vector<IAssetDbCache::UnpairedFile>* unpairedFiles,
                                   bool hasGaps,
                                   const ReconcileGhostRetention& retention,
                                   ReconcileStats& outStats,
                                   std::vector<ReconcileHeal>* outHeals,
                                   std::vector<GUID>* outCollectedGhosts)
{
    outStats = ReconcileStats{};
    bool dirty = false;

    const bool derived = (scheme == ReconcileIdentityScheme::Derived);

    // Derived identity keeps its missing observations in the per-machine
    // cache; with no cache there is nowhere to read or write them (the
    // Player runs cache-less by design) — degrade to no marking at all,
    // never wrong marking.
    if (derived && !cache)
        return false;

    // Was-missing view: journaled record flag for stored identity, the
    // cache's ghost set for derived. One bulk query, O(ghosts) — served by
    // the cache's partial ghost index, not a scan of every record.
    std::unordered_set<GUID> cacheMissing;
    if (derived)
    {
        const std::vector<GUID> missingGuids = cache->EnumerateMissingAssets();
        cacheMissing.insert(missingGuids.begin(), missingGuids.end());
    }

    auto wasMissing = [&](const AssetRecord& rec) {
        return derived ? (cacheMissing.count(rec.guid) != 0) : rec.missing;
    };

    // C.3: per-record exists-walk gating via dir mtime. The snapshot's
    // recorded dir mtime is compared against the on-disk dir mtime; when
    // they match, the directory's contents haven't been added/removed/
    // renamed since the snapshot was written. Records in such dirs are
    // proven-existing without a per-record `std::filesystem::exists`
    // syscall.
    //
    // Move detection still works: a move (file from dir A to dir B)
    // changes BOTH A's and B's mtimes, so neither side's gate matches
    // and we fall through to the existing exists-check + missing-list
    // path that drives the move-matching logic later.
    //
    // Tradeoff (same as C.2): a between-session file-CONTENT edit that
    // doesn't change the parent dir's mtime goes undetected here. But
    // the existing behaviour of this loop only sets the missing flag
    // based on existence, not content — content-divergence isn't
    // detected here either way.
    const bool dirGatingEnabled = snapshotDirMtimeByPath && !snapshotDirMtimeByPath->empty();
    // canonical-rel dir -> mtime-matches-snapshot. Transparent hashing so the
    // per-record probe keys on a view into the record's path; only a memo miss
    // materializes the key string, once per directory.
    struct DirKeyHash
    {
        using is_transparent = void;
        size_t operator()(std::string_view s) const { return std::hash<std::string_view>{}(s); }
    };
    std::unordered_map<std::string, bool, DirKeyHash, std::equal_to<>> dirIsClean;

    auto isDirClean = [&](std::string_view dirRel) -> bool {
        if (!dirGatingEnabled || dirRel.empty())
            return false;
        auto cacheIt = dirIsClean.find(dirRel);
        if (cacheIt != dirIsClean.end())
            return cacheIt->second;

        std::string dirKey(dirRel);
        bool clean = false;
        auto snapIt = snapshotDirMtimeByPath->find(dirKey);
        if (snapIt != snapshotDirMtimeByPath->end())
        {
            const std::filesystem::path absDir =
                assetRoot / PathFromUtf8(dirKey);
            std::error_code mtEc;
            std::filesystem::path extendedDir;
            const auto mtime = std::filesystem::last_write_time(FileSystem::SystemPathOf(absDir, extendedDir), mtEc);
            if (!mtEc)
            {
                const int64_t curTicks = static_cast<int64_t>(mtime.time_since_epoch().count());
                clean = (snapIt->second == curTicks);
            }
        }
        dirIsClean.emplace(std::move(dirKey), clean);
        return clean;
    };

    // Pass 1 — select the records that still need a disk check, walking the
    // store's records in place. The dir-gate answers for the rest from the
    // snapshot and copies nothing, so a warm pass over clean directories
    // materializes no records at all.
    //
    // The visitor runs under the store's lock and must not re-enter it
    // (IAssetStore::IterateAssets), which is why the existence checks and
    // every store/cache mutation wait for pass 2. Those mutations are
    // per-GUID independent and the loop's other outputs are a count and an
    // OR, so deferring them changes no result.
    //
    // The dir-mtime stats inside isDirClean deliberately stay in the visitor:
    // memoization bounds them to one stat per unique parent directory, and
    // even the branch-switch worst case (every directory dirty, so every
    // lookup stats) holds the lock for less time than the full-store copy
    // this pass replaced.
    std::vector<AssetRecord> needsDiskCheck;
    if (!dirGatingEnabled)
    {
        // No snapshot to gate on: every record reaches the disk check, so
        // size the vector once rather than growing it per record.
        needsDiskCheck.reserve(store.CountAssets());
    }
    store.IterateAssets([&](const AssetRecord& rec) {
        if (rec.guid.IsNull() || rec.path.empty())
            return;

        // Dir-gating fast path: if the record's parent dir is clean and the
        // record was non-missing (store flag for stored identity, cache flag
        // for derived), trust the snapshot. Gating is tested first so a run
        // without a snapshot does no per-record work here at all.
        if (dirGatingEnabled && !wasMissing(rec) &&
            isDirClean(AssetPaths::StorePathParentDir(rec.path)))
        {
            return;
        }

        needsDiskCheck.push_back(rec);
    });

    // Pass 2 — the disk checks, and the missing-flag transitions they imply.
    std::vector<AssetRecord> missing;
    missing.reserve(needsDiskCheck.size());
    // The records whose path has another file than in the last session, and that file. The scheme is Stored.
    std::vector<AssetRecord> replaced;
    std::vector<FileAtPath> renameTargets;

    for (const AssetRecord& rec : needsDiskCheck)
    {
        const std::filesystem::path abs = assetRoot / PathFromUtf8(rec.path);
        std::error_code ec;
        std::filesystem::path extendedAbs;
        const std::filesystem::file_type kind =
            std::filesystem::status(FileSystem::SystemPathOf(abs, extendedAbs), ec).type();
        ++outStats.ExistenceChecks;

        if (GaveNoAnswer(kind, ec))
        {
            // Nothing below takes it for a present file or for an absentee.
            outStats.WithoutAnswer.push_back(rec);
            continue;
        }
        if (kind != std::filesystem::file_type::regular)
        {
            missing.push_back(rec);
            if (!wasMissing(rec))
            {
                if (derived)
                {
                    // Stamped once, here, at the false->true transition: this
                    // is the only place the Derived scheme learns a record
                    // just went missing, and re-stamping a standing ghost
                    // every session would keep its age at zero forever.
                    (void)cache->SetAssetMissing(rec, true, cache->GetSessionCounter(), nullptr);
                }
                else
                {
                    (void)store.MarkMissing(rec.guid, true, nullptr);
                    dirty = true;
                }
            }
        }
        else if (wasMissing(rec))
        {
            if (derived)
            {
                (void)cache->SetAssetMissing(rec, false, 0, nullptr);
            }
            else
            {
                (void)store.MarkMissing(rec.guid, false, nullptr);
                dirty = true;
            }
            // The file came back at its own path, so any weak-evidence guess
            // about where it went is now provably wrong. (The other way a
            // suggestion dies is the record itself being removed, which
            // IAssetDbCache::RemoveAsset covers.)
            if (cache)
                (void)cache->RemoveRenameSuggestion(rec.guid, nullptr);
        }
        else if (!derived && snapshotByPath)
        {
            const auto last = snapshotByPath->find(AssetPaths::FoldStorePathKey(rec.path));
            if (last != snapshotByPath->end() && !last->second.FileId.empty() &&
                ReadFileIdentity(abs).ToString() != last->second.FileId)
            {
                if (std::optional<FileSystem::FileFacts> facts = FileSystem::ReadFileFacts(abs))
                {
                    // The question by which the scan leaves a file out (IsScannedFileSnapshotCurrent).
                    const bool isWritten = facts->Size != last->second.Size || facts->WriteTime != last->second.Mtime;
                    replaced.push_back(rec);
                    renameTargets.push_back({rec.path, std::move(*facts), isWritten});
                }
            }
        }
    }

    // Stale-redirect sweep (derived): a redirect whose SOURCE record is live
    // and file-backed shadows that record — the registry's redirect-aware
    // lookups prefer the chased target whenever the target record exists.
    // Registration clears such a redirect the moment the source GUID
    // re-registers; this sweep clears residue those paths never revisit (a
    // snapshot-current file re-upserts nothing, so a pre-existing stale
    // redirect would otherwise shadow it forever). The target-record-exists
    // requirement is the completion sweep's discriminator, reused: a
    // recordless-target redirect is load-bearing (live-rename residue,
    // derived→stable identity) and is kept, and an absentee source is left
    // for the completion sweep / tier matcher below. Incoming hops are
    // retargeted to the chain-final target before a removal, so a reference
    // that reached the source through an older rename keeps following the
    // rename direction instead of binding to whatever reclaimed the GUID.
    if (derived)
    {
        const std::vector<RedirectRecord> redirects = store.EnumerateRedirects();
        if (!redirects.empty())
        {
            std::unordered_set<GUID> notLiveGuids;
            notLiveGuids.reserve(missing.size() + outStats.WithoutAnswer.size());
            for (const auto& rec : missing)
                notLiveGuids.insert(rec.guid);
            for (const auto& rec : outStats.WithoutAnswer)
                notLiveGuids.insert(rec.guid);

            for (const auto& rr : redirects)
            {
                AssetRecord sourceRec{};
                if (rr.from.IsNull() || !store.TryGetAsset(rr.from, sourceRec) ||
                    notLiveGuids.count(rr.from) != 0)
                {
                    continue;
                }

                // At startup the registry's resident map is not populated yet,
                // so store records are the only liveness signal available.
                const RedirectChain chain =
                    ChaseRedirectChain(store, rr.from, RedirectTargetCheck::StoreRecord, {});
                if (!chain.TargetAccepted)
                    continue;
                AssetRecord targetRec{};
                if (!store.TryGetAsset(chain.Final, targetRec))
                    continue;

                // The container's cascades die with it: the chain-final target
                // record carries the journaled derive keys (kv-migrated at
                // heal time), and each Derive(from, key) redirect shadows the
                // live source's own derived subasset identities exactly like
                // the container redirect shadowed its file. Cascade entries
                // themselves are never candidates here — their sources have no
                // records, so the source-liveness guard above skips them.
                std::vector<GUID> victims{rr.from};
                if (auto itKeys = targetRec.kv.find(kSubassetDeriveKeysKvKey);
                    itKeys != targetRec.kv.end())
                {
                    for (const std::string& key : SplitSubassetDeriveKeys(itKeys->second))
                        victims.push_back(GUID::Derive(rr.from, key));
                }

                // The rename direction outlives the removal: references that
                // reached this GUID inherit its chain-final target rather than
                // binding to the unrelated file that reclaimed the GUID.
                // Retargeting only shortens chains, so entries this run has
                // already rewritten still chase to the same place.
                const size_t retargeted = RetargetIncomingRedirects(store, victims);

                (void)store.RemoveRedirect(rr.from, nullptr);
                dirty = true;
                ++outStats.StaleRedirectsRemoved;
                for (size_t i = 1; i < victims.size(); ++i)
                {
                    if (store.RemoveRedirect(victims[i], nullptr))
                        ++outStats.SubassetRedirectsRemoved;
                }
                Logger::Log::Info(
                    "AssetRegistry: removed stale redirect {} -> {} - its source is live again at "
                    "'{}'; {} incoming hop(s) retargeted",
                    rr.from.ToString(), chain.Final.ToString(), sourceRec.path, retargeted);
            }
        }
    }

    outStats.MissingObserved = missing.size();

    // Suggestion hygiene runs ahead of the absentee fast-path on purpose: the
    // run that finds NOTHING missing is exactly the run where every standing
    // suggestion has lost its subject. Heals and collections drop their own
    // subjects' rows via IAssetDbCache::RemoveAsset, so this run's absentee
    // set is the right reference even though it is taken before both.
    if (cache)
        PurgeStaleRenameSuggestions(*cache, missing, outStats);

    // Fast-path: if there are no missing records (or no derived cache available),
    // there is nothing to reconcile. Avoid scanning/hash-computing every file on disk.
    //
    // IMPORTANT: This keeps Editor/Engine startup non-blocking for new projects where the
    // authoritative DB is empty (or has no missing tombstones).
    if ((missing.empty() && replaced.empty()) || !cache)
    {
        return dirty;
    }

    // Interrupted-heal completion (derived): an absentee whose redirect
    // points at an EXISTING record is a heal whose final step — ghost record
    // removal — was lost (the redirect commits before the removal). Finish
    // the removal and drop the ghost from this run's match set; its rename
    // target has been a registered record since the heal, so it can never
    // re-appear as a candidate.
    //
    // The target-record check discriminates against live-rename residue:
    // TryRenameAssetPath leaves {record old-guid @ new-path} plus a redirect
    // old→new-derived until the next re-registration displaces the record,
    // so that redirect's target has NO record by construction. In a genuine
    // interrupted heal the target record precedes the redirect in
    // store-mutation order, so any flushed state containing the redirect
    // contains the target record. Residue absentees fall through instead: a
    // deleted rename-target keeps its tombstone record, and a re-renamed one
    // stays matchable by the tier matcher below.
    if (derived)
    {
        std::vector<AssetRecord> unhealed;
        unhealed.reserve(missing.size());
        for (const auto& rec : missing)
        {
            const std::optional<GUID> target = store.ResolveRedirect(rec.guid);
            AssetRecord targetRec{};
            if (!target || target->IsNull() || *target == rec.guid ||
                !store.TryGetAsset(*target, targetRec))
            {
                unhealed.push_back(rec);
                continue;
            }
            // Torn-append recovery for cascades: within one flush the redirect
            // section drains from an unordered set, so a torn append can
            // persist the container redirect while losing cascade lines. The
            // target record precedes every redirect in the flush buffer and
            // carries the container's kv-migrated derive keys, so any state
            // that contains the container redirect can rebuild its cascades
            // here. Skip-if-identical keeps the common uninterrupted case
            // journal-quiet; a divergent cascade is re-pointed at the
            // container redirect's target (the source of truth).
            if (auto itKeys = targetRec.kv.find(kSubassetDeriveKeysKvKey);
                itKeys != targetRec.kv.end())
            {
                for (const std::string& key : SplitSubassetDeriveKeys(itKeys->second))
                {
                    const GUID from = GUID::Derive(rec.guid, key);
                    const GUID to = GUID::Derive(*target, key);
                    if (store.ResolveRedirect(from) == std::optional<GUID>(to))
                        continue;
                    if (store.AddRedirect(from, to, nullptr))
                    {
                        dirty = true;
                        ++outStats.SubassetRedirects;
                    }
                }
            }
            (void)cache->RedirectProvenance(rec.guid, *target, nullptr);
            (void)store.RemoveAsset(rec.guid, nullptr);
            (void)cache->RemoveRedirectedAsset(rec.guid, *target, nullptr);
            dirty = true;
            ++outStats.HealsCompleted;
            if (outHeals)
                outHeals->push_back(ReconcileHeal{rec.guid, *target});
            Logger::Log::Info(
                "AssetRegistry: completed interrupted rename heal {} -> {} (ghost record removed)",
                rec.guid.ToString(), target->ToString());
        }
        missing = std::move(unhealed);
        if (missing.empty())
        {
            return dirty;
        }
    }

    // New-file candidates for the rename matcher.
    struct NewFile
    {
        GUID guid; // Derived scheme only: the candidate's registered path-hash GUID.
        std::string canonicalRel;
        int64_t size = 0;
        int64_t mtime = 0;
        std::string fileId;
        std::string hash;
        bool gone = false;   // Derived scheme only: absent again since its scan.
        int64_t session = 0; // Derived scheme only: the session of that scan.
        GUID sameFile;       // The absentee with the same file id, when there is one.
        bool severalWithItsId = false;
    };
    // The session of each absentee that is an unpaired file.
    std::unordered_map<GUID, int64_t> unpairedSince;

    std::vector<NewFile> newFiles;
    if (derived)
    {
        // Derived identity never walks the disk: candidates are the unpaired
        // files of the cache, whose fingerprints were already computed for the
        // cache batch. No candidates, no matching — the absentees stay ghosts
        // (missing-marked in the cache) until a later scan surfaces their
        // rename targets.
        if (unpairedFiles)
        {
            std::unordered_set<GUID> absentGuids;
            absentGuids.reserve(missing.size());
            for (const AssetRecord& rec : missing)
                absentGuids.insert(rec.guid);

            newFiles.reserve(unpairedFiles->size());
            for (const IAssetDbCache::UnpairedFile& file : *unpairedFiles)
            {
                if (file.Guid.IsNull() || file.CanonicalRel.empty())
                    continue;
                NewFile nf{};
                nf.guid = file.Guid;
                nf.canonicalRel = file.CanonicalRel;
                nf.size = file.Size;
                nf.mtime = file.Mtime;
                nf.fileId = file.FileId;
                nf.hash = file.ContentHash;
                nf.gone = absentGuids.contains(file.Guid);
                nf.session = file.UnpairedSinceSession;
                if (nf.gone)
                    unpairedSince.emplace(nf.guid, nf.session);
                newFiles.push_back(std::move(nf));
            }
            // A file of a stopped scan can have a new path again. The gone ones go first, in the order of their scans:
            // each takes the absentee of its own rename, so the file at the last path finds one absentee.
            const auto present =
                std::stable_partition(newFiles.begin(), newFiles.end(), [](const NewFile& nf) { return nf.gone; });
            std::ranges::stable_sort(newFiles.begin(), present, {}, &NewFile::session);
        }
    }
    else
    {
        // A file in a folder that gives no list is a candidate in a later run. Its record stays missing until then,
        // except when another new file has its content: that file takes the record.
        const std::vector<std::filesystem::path> diskFiles = ListAssetFiles(assetRoot, rules);
        newFiles.reserve(diskFiles.size());
        for (const auto& p : diskFiles)
        {
            std::string canonicalRel;
            if (!AssetPaths::TryMakeCanonicalRelativePath(assetRoot, p, canonicalRel))
                continue;

            if (auto existingGuid = store.LookupGuidByPath(canonicalRel))
            {
                // File exists on disk at this canonical path — it's not missing.
                // Clear a stale missing flag if the exists check incorrectly marked it absent
                // (e.g. case-sensitive filesystem: stored lowercase path != real mixed-case path).
                AssetRecord existingRec{};
                if (store.TryGetAsset(*existingGuid, existingRec) && existingRec.missing)
                {
                    (void)store.MarkMissing(*existingGuid, false, nullptr);
                    dirty = true;
                }
                continue;
            }

            NewFile nf{};
            nf.canonicalRel = canonicalRel;
            if (std::optional<FileSystem::FileFacts> facts = FileSystem::ReadFileFacts(p))
            {
                nf.size = facts->Size;
                nf.mtime = facts->WriteTime;
                nf.fileId = std::move(facts->Id);
            }
            else
            {
                nf.fileId = ReadFileIdentity(p).ToString();
            }

            // Block D: warm-start delta scan. If the snapshot has an entry
            // for this canonical path AND its (mtime, size, fileId) matches
            // what we just stat'd, reuse the cached hash from the previous
            // session — saves the partial/sparse-hash I/O. Stat-confirm
            // contract documented in AssetSourceSnapshot.h.
            bool hashFromSnapshot = false;
            if (snapshotByPath && !snapshotByPath->empty())
            {
                auto it = snapshotByPath->find(AssetPaths::FoldStorePathKey(canonicalRel));
                if (it != snapshotByPath->end())
                {
                    const auto& snap = it->second;
                    const bool statMatches = (snap.Mtime == nf.mtime) &&
                                             (snap.Size  == nf.size)  &&
                                             (snap.FileId == nf.fileId);
                    if (statMatches && !snap.Hash.empty())
                    {
                        nf.hash = snap.Hash;
                        hashFromSnapshot = true;
                        ++outStats.HashesReused;
                    }
                }
            }

            if (!hashFromSnapshot)
            {
                nf.hash = AssetCore::SnapshotFingerprint::ReadHash(p, nf.size, kReconcileHashSizeLimit);
            }

            newFiles.push_back(std::move(nf));
        }
    }

    if (!replaced.empty())
    {
        const size_t replacedCount = replaced.size();
        for (const NewFile& nf : newFiles)
            renameTargets.push_back({nf.canonicalRel, {nf.size, nf.mtime, nf.fileId}});
        // The file of a missing record can be at a path that a replaced one leaves.
        replaced.insert(replaced.end(), missing.begin(), missing.end());
        if (FollowRenamedFiles(assetRoot, store, *cache, replaced, renameTargets, replacedCount, outStats))
        {
            dirty = true;
            std::erase_if(missing,
                          [&](const AssetRecord& rec)
                          {
                              AssetRecord now{};
                              return store.TryGetAsset(rec.guid, now) && !now.missing;
                          });
            std::erase_if(newFiles,
                          [&](const NewFile& nf) { return store.LookupGuidByPath(nf.canonicalRel).has_value(); });
        }
    }

    if (newFiles.empty())
    {
        // No candidates means no heal was possible this session, so every
        // surviving absentee is already a retention candidate. This is the
        // path a project full of standing ghosts takes every warm start.
        if (derived && CollectGhostGarbage(store, *cache, retention, missing, {}, outStats,
                                           outCollectedGhosts))
        {
            dirty = true;
        }
        return dirty;
    }

    // Build lookup maps from cached fingerprints for missing assets.
    std::unordered_map<std::string, std::vector<GUID>> missingByFileId;
    std::unordered_map<std::string, std::vector<GUID>> missingByHashSize;
    // Legacy fallback: size + extension for old cache entries without sparse hashes.
    // New registrations always have hashes (sparse for large files), but this handles
    // cache entries created before sparse hashing was introduced.
    std::unordered_map<std::string, std::vector<GUID>> missingBySizeExt;

    // Per-directory uniqueness tier for the "rename + edit within same folder"
    // case. file_id breaks across `git pull` (git creates fresh files, not
    // renames), and hash+size breaks when content is edited, so co-location is
    // all that is left: exactly one missing record and exactly one new file
    // sharing a parent dir and extension.
    //
    // That is a guess, not evidence — two unrelated .png edits in one folder
    // produce the same 1:1 shape as a genuine rename — so this tier SUGGESTS
    // and never heals. The tiers above it match bytes or OS file identity and
    // stay automatic.
    auto buildDirExtKey = [](std::string_view canonicalRel) -> std::string {
        const std::filesystem::path p = PathFromUtf8(canonicalRel);
        const std::string ext = LowerCaseExtension(p);
        std::string parent;
        if (p.has_parent_path())
            parent = PathToUtf8(p.parent_path());
        return parent + "|" + ext;
    };
    std::unordered_map<std::string, std::vector<GUID>> missingByDirExt;

    for (const auto& rec : missing)
    {
        IAssetDbCache::FileFingerprint fp;
        if (!cache->TryGetFileFingerprint(rec.guid, fp))
            continue;

        if (!fp.fileId.empty())
        {
            missingByFileId[fp.fileId].push_back(rec.guid);
        }

        if (!fp.contentHash.empty())
        {
            const std::string key = fp.contentHash + "|" + std::to_string(fp.size);
            missingByHashSize[key].push_back(rec.guid);
        }

        // For large files without hash, use size + extension as fallback.
        if (fp.contentHash.empty() && fp.size > kReconcileHashSizeLimit)
        {
            const std::string ext = LowerCaseExtension(PathFromUtf8(rec.path));
            const std::string key = std::to_string(fp.size) + "|" + ext;
            missingBySizeExt[key].push_back(rec.guid);
        }

        // Per-dir-ext index: same canonical-relative parent directory + same
        // file extension. Only used as the last fallback; populated for every
        // missing record that has a cache fingerprint row (the loop's guard
        // above skips records the cache never fingerprinted).
        missingByDirExt[buildDirExtKey(rec.path)].push_back(rec.guid);
    }

    // The file id says more than the content, so a renamed file is found before a copy of it.
    std::stable_partition(newFiles.begin(), newFiles.end(),
                          [&](const NewFile& nf) { return missingByFileId.contains(nf.fileId); });

    // Pre-count new files per (dir, ext) — symmetrical to missingByDirExt.
    // Only a (dir, ext) bucket with exactly one missing AND one new is
    // safe to bind via this fallback.
    std::unordered_map<std::string, size_t> newFilesByDirExt;
    for (const auto& nf : newFiles)
    {
        if (!nf.gone)
            ++newFilesByDirExt[buildDirExtKey(nf.canonicalRel)];
    }

    std::unordered_set<std::string> matchedGuids;
    matchedGuids.reserve(missing.size());

    // Tier-4 pairings, held until the loop ends: a stronger tier later in the
    // same run may still claim the absentee, and a suggestion about a record
    // that just healed is noise. Filtered against matchedGuids below.
    std::vector<PendingRenameSuggestion> pendingSuggestions;

    // The file id counts first, for all files: the content of a copy also finds the row of a renamed file. A file that
    // is there takes a row of any session, because a rename can also give it back an earlier name.
    for (NewFile& nf : newFiles)
    {
        const int64_t before = nf.gone ? nf.session : std::numeric_limits<int64_t>::max();
        const std::vector<GUID> sameId =
            UnmatchedAbsentees(missingByFileId, nf.fileId, matchedGuids, unpairedSince, before);
        nf.severalWithItsId = sameId.size() > 1;
        if (sameId.size() == 1)
        {
            nf.sameFile = sameId[0];
            matchedGuids.insert(nf.sameFile.ToString());
        }
    }

    for (const auto& nf : newFiles)
    {
        GUID match = nf.sameFile;
        bool ambiguous = nf.severalWithItsId;

        const bool isSameFile = !match.IsNull();

        if (match.IsNull() && !nf.hash.empty())
        {
            const std::string key = nf.hash + "|" + std::to_string(nf.size);
            const std::vector<GUID> candidates =
                UnmatchedAbsentees(missingByHashSize, key, matchedGuids, unpairedSince, nf.session);
            if (candidates.size() == 1)
            {
                match = candidates[0];
                ambiguous = false;
            }
            else if (candidates.size() > 1)
            {
                ambiguous = true;
            }
        }

        // Legacy fallback for large files: match by size + extension.
        // This handles old cache entries without sparse hashes, or rare cases where
        // hash computation failed (I/O errors). New files always have hashes.
        if (match.IsNull() && !ambiguous && nf.hash.empty() && nf.size > kReconcileHashSizeLimit)
        {
            const std::string ext = LowerCaseExtension(PathFromUtf8(nf.canonicalRel));
            const std::string key = std::to_string(nf.size) + "|" + ext;
            const std::vector<GUID> candidates =
                UnmatchedAbsentees(missingBySizeExt, key, matchedGuids, unpairedSince, nf.session);
            if (candidates.size() == 1)
                match = candidates[0];
            else if (candidates.size() > 1)
                ambiguous = true;
        }

        // The file with the id of that record can be in the gap. A file whose earlier path is held is held too: the
        // record can be the one of its first path.
        const bool isHeld = hasGaps && nf.sameFile.IsNull() && (ambiguous || !match.IsNull());
        if (isHeld || outStats.HeldFiles.contains(nf.sameFile))
            outStats.HeldFiles.insert(nf.guid);
        if (isHeld)
            continue;

        // Tier 4, suggestion-only: exactly one missing record and exactly one
        // new file in the same (parent dir, extension) bucket. `match` stays
        // null so no heal follows; the pairing is queued for the cache. The
        // absentee is deliberately NOT added to matchedGuids — it was never
        // consumed, so a later new file in this same run can still claim it on
        // file_id or hash evidence.
        if (match.IsNull() && !ambiguous && !nf.gone)
        {
            const std::string dirExtKey = buildDirExtKey(nf.canonicalRel);
            auto newCountIt = newFilesByDirExt.find(dirExtKey);
            if (newCountIt != newFilesByDirExt.end() &&
                newCountIt->second == 1)
            {
                const std::vector<GUID> candidates =
                    UnmatchedAbsentees(missingByDirExt, dirExtKey, matchedGuids, unpairedSince, nf.session);
                if (candidates.size() == 1)
                {
                    pendingSuggestions.push_back(
                        PendingRenameSuggestion{candidates[0], nf.guid, nf.canonicalRel});
                }
                // candidates.size() > 1 → not even a unique guess; suggest
                // nothing. The ambiguous counter stays reserved for tiers whose
                // evidence WAS strong enough to act on but hit several records;
                // this tier never had a claim to be blocked on.
            }
        }

        if (ambiguous)
        {
            ++outStats.Ambiguous;
            continue;
        }

        if (match.IsNull())
            continue;

        if (derived)
        {
            // Derived heal: the GUID cannot follow the file (it is the path
            // hash), so identity movement is a journaled redirect. Order is
            // load-bearing for interruption safety: (1) kv migration is
            // per-key copy-if-absent — re-entrant, existing keys on the new
            // record win; (2) the redirect commits after the kv copy, so a
            // run cut before it leaves the absentee unmatched and metadata
            // un-stranded; (3) ghost record removal is last — a run cut
            // between (2) and (3) is finished by the completion sweep above.
            //
            // Accepted residual: if a journal flush lands between the scan's
            // registration batch and this heal, and the process dies after the
            // heal and before any later flush, the heal is lost for good — the
            // heal removes the absentee's fingerprint from the cache, so the
            // absentee stays a cache-marked tombstone. No corruption. A process
            // that dies before the heal loses nothing: the mark of the unpaired
            // file stays in the cache.
            AssetRecord oldRec{};
            AssetRecord newRec{};
            if (!store.TryGetAsset(match, oldRec) ||
                nf.guid.IsNull() || !store.TryGetAsset(nf.guid, newRec))
            {
                continue;
            }

            for (const auto& [key, value] : oldRec.kv)
            {
                if (newRec.kv.find(key) != newRec.kv.end())
                    continue;
                (void)store.SetKeyValue(nf.guid, key, value, nullptr);
                (void)cache->SetKeyValue(nf.guid, key, value, nullptr);
            }
            // Subasset cascade: identities derived from the container GUID
            // (embedded clips, bridge materials) break with it and have no
            // files of their own for any fingerprint to match. The container's
            // journaled derive keys name every derived identity; re-derive
            // each against both GUIDs and redirect. Emitted before the
            // container redirect: a racing flush cut between the two strands
            // at worst cascade-without-container residue — subasset references
            // still heal (the new container exists) while the container stays
            // a tombstone (the accepted residual above). Note the flush's
            // section order only guarantees redirects-before-deletes; WITHIN
            // the redirect section, lines drain from an unordered set in
            // arbitrary order, so a torn append can keep the container
            // redirect and lose cascade lines — the completion sweep re-emits
            // them from the target record's kv-migrated keys, which precede
            // every redirect in the flush buffer.
            if (auto itKeys = oldRec.kv.find(kSubassetDeriveKeysKvKey); itKeys != oldRec.kv.end())
            {
                for (const std::string& key : SplitSubassetDeriveKeys(itKeys->second))
                {
                    if (store.AddRedirect(GUID::Derive(match, key), GUID::Derive(nf.guid, key), nullptr))
                        ++outStats.SubassetRedirects;
                }
            }
            (void)store.AddRedirect(match, nf.guid, nullptr);
            (void)cache->RedirectProvenance(match, nf.guid, nullptr);
            (void)store.RemoveAsset(match, nullptr);
            (void)cache->RemoveRedirectedAsset(match, nf.guid, nullptr);
            dirty = true;

            matchedGuids.insert(match.ToString());
            ++outStats.Redirected;
            if (outHeals)
                outHeals->push_back(ReconcileHeal{match, nf.guid});
            Logger::Log::Info(
                "AssetRegistry: offline rename healed via redirect {} -> {} ('{}' -> '{}')",
                match.ToString(), nf.guid.ToString(), oldRec.path, nf.canonicalRel);
            continue;
        }

        AssetRecord rec{};
        if (!store.TryGetAsset(match, rec))
        {
            rec.guid = match;
        }

        rec.path = nf.canonicalRel;
        rec.missing = false;
        (void)store.UpsertAsset(rec, nullptr);
        (void)store.MarkMissing(match, false, nullptr);
        dirty = true;

        // Update cache to reflect the new canonical path and fingerprint.
        (void)cache->UpsertAsset(rec, nullptr);
        (void)cache->UpdateFileFingerprint(match, nf.mtime, nf.size, nf.hash, nf.fileId, nullptr);

        matchedGuids.insert(match.ToString());
        ++outStats.Moved;
        if (isSameFile)
            outStats.RenamedFiles.push_back(match);
    }

    RecordRenameSuggestions(store, *cache, pendingSuggestions, matchedGuids, outStats);

    // Retention runs last: an absentee that healed this session is in
    // matchedGuids and is no longer a candidate, so a ghost is only ever
    // collected after its chance to heal has been taken.
    if (derived &&
        CollectGhostGarbage(store, *cache, retention, missing, matchedGuids, outStats,
                            outCollectedGhosts))
    {
        dirty = true;
    }

    return dirty;
}

} // namespace GameEngine::AssetDatabase
