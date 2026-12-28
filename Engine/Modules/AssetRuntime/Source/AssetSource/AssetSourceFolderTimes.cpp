#include "AssetSource/AssetSourceStoreFile.h"

#include "AssetCore/AssetTreeWalk.h"
#include "AssetCore/PathNormalization.h"
#include "AssetDatabase/IAssetDbCache.h"
#include "AssetDatabase/IAssetStore.h"
#include "FileSystem/FileSystem.h"
#include "Types/PathUtils.h"
#include "Types/Types.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace GameEngine
{

namespace
{
using AssetDatabase::AssetSourceSnapshotDirectory;
using AssetDatabase::AssetSourceSnapshotRecord;

// A file time is stamped from a clock that advances in steps: up to 15.625 ms on Windows, one
// kernel tick on Linux. Two changes in one step get the same time.
constexpr std::chrono::milliseconds kFileClockStep{16};

// The snapshot stores this time for a folder that its time cannot prove unchanged. No stat returns
// it, so the next scan and reconcile see the folder as changed.
constexpr int64_t kUnprovenDirectoryMtime = std::numeric_limits<int64_t>::min();

FastHashSet<std::string> FoldersOfRecords(const std::vector<AssetSourceSnapshotRecord>& records)
{
    FastHashSet<std::string> names;
    for (const AssetSourceSnapshotRecord& record : records)
    {
        std::filesystem::path path = PathFromUtf8(record.CanonicalPath);
        while (path.has_parent_path())
        {
            std::filesystem::path parent = path.parent_path();
            if (parent.empty() || parent == path)
                break;
            std::string name = PathToUtf8(parent);
            if (name.empty() || name == ".")
                break;
            names.insert(std::move(name));
            path = std::move(parent);
        }
    }
    return names;
}

// What the source knows of its files. The keys are paths in the form of FoldStorePathKey.
struct KnownFiles
{
    // The files that a start need not look at. A file that could not be read has a record without a hash, and only a
    // walk of its folder tries it again.
    FastHashSet<std::string> Recorded;
    // For each folder, the files that have a row. A row that is marked as missing is not here: each start asks for it.
    FastHashMap<std::string, std::vector<std::string>> RowsOfFolder;
};

KnownFiles CollectKnownFiles(const AssetRegistry::SourceEntry& source,
                             const std::vector<AssetSourceSnapshotRecord>& records)
{
    KnownFiles files;
    files.Recorded.reserve(records.size());
    for (const AssetSourceSnapshotRecord& record : records)
        if (!record.Hash.empty())
            files.Recorded.insert(AssetPaths::FoldStorePathKey(record.CanonicalPath));
    // A source that derives its GUIDs has the mark in its cache, and the others in the row.
    FastHashSet<GUID> missing;
    if (source.DerivedIdentity && source.Cache)
        for (const GUID& guid : source.Cache->EnumerateMissingAssets())
            missing.insert(guid);
    source.Store->IterateAssets(
        [&source, &files, &missing](const AssetDatabase::AssetRecord& row)
        {
            const bool isMarked = source.DerivedIdentity ? missing.contains(row.guid) : row.missing;
            if (isMarked)
                return;
            std::string key = AssetPaths::FoldStorePathKey(row.path);
            std::vector<std::string>& rows = files.RowsOfFolder[std::string(AssetPaths::StorePathParentDir(key))];
            rows.push_back(std::move(key));
        });
    return files;
}

// The folders of the files that the last snapshot has and `recorded` lacks. A checkout can replace the table by one
// without the row of a file that stays, so the time of such a folder proves nothing.
FastHashSet<std::string> FoldersOfLostFiles(const AssetRegistry::SourceEntry& source,
                                            const FastHashSet<std::string>& recorded)
{
    FastHashSet<std::string> folders;
    for (const auto& [path, fingerprint] : source.SnapshotByPath)
        if (!recorded.contains(path))
            folders.emplace(AssetPaths::StorePathParentDir(path));
    return folders;
}

// Adds to `children` the folders in `folder` that the scan would enter. True when `known` and the folder have the same
// files, so a start can skip this folder. For a file that the scan would take a row is not enough: it can have no
// fingerprint, and only a walk makes one.
bool ReadFolder(const AssetRegistry::SourceEntry& source, const std::filesystem::path& folder, const std::string& name,
                const KnownFiles& known, std::vector<std::string>& children)
{
    bool hasEachRecord = true;
    FastHashSet<std::string> present;
    const auto take = [&](std::filesystem::path& path, const std::filesystem::directory_entry&, bool isFolder)
    {
        std::string entryName;
        if (!AssetRegistry::TryComputeCanonicalRelativePath(source.Root, path, entryName))
            hasEachRecord = false;
        else if (isFolder)
            children.push_back(std::move(entryName));
        else
        {
            std::string key = AssetPaths::FoldStorePathKey(entryName);
            hasEachRecord = hasEachRecord && known.Recorded.contains(key);
            present.insert(std::move(key));
        }
        return AssetWalkStep::Continue;
    };
    const std::error_code error = ReadAssetFolder(source.Root, folder, source.IgnoreRules, take);
    if (error || !hasEachRecord)
        return false;
    // A file that was deleted or moved just before the close, or that no watcher reported, still has its row.
    const auto rows = known.RowsOfFolder.find(AssetPaths::FoldStorePathKey(name));
    return rows == known.RowsOfFolder.end() ||
           std::ranges::all_of(rows->second, [&present](const std::string& row) { return present.contains(row); });
}

// True when a scan or a reconcile of this session compared `folder` with the disk. A file that was replaced in another
// folder still has its record, so the records alone prove nothing there.
bool IsCompared(const AssetRegistry::SourceEntry& source, std::string_view folder)
{
    if (source.UnreadFolders.empty() && source.PartlyReadFolders.empty())
        return true;
    const std::string key = AssetPaths::FoldStorePathKey(folder);
    if (source.PartlyReadFolders.contains(key))
        return false;
    // No scan went below an unread folder. The root has the empty key.
    for (std::string_view above = key;; above = AssetPaths::StorePathParentDir(above))
    {
        if (source.UnreadFolders.contains(std::string(above)))
            return false;
        if (above.empty())
            return true;
    }
}
} // namespace

std::vector<AssetSourceSnapshotDirectory> CollectFolderTimes(const AssetRegistry::SourceEntry& source,
                                                             const std::vector<AssetSourceSnapshotRecord>& records)
{
    const auto& lastTimes = source.SnapshotDirMtimeByPath;
    FastHashSet<std::string> known = FoldersOfRecords(records);
    for (const auto& [name, time] : lastTimes)
        known.insert(name);

    // A folder time proves "unchanged" only when it is one clock step older than these stats:
    // a later change then gets a later time. A change in the step of a newer time keeps that
    // time, so such a folder is stored as unproven and the next start walks it.
    const auto provenBefore = std::filesystem::file_time_type::clock::now() - kFileClockStep;
    std::vector<std::string> pending(known.begin(), known.end());
    std::ranges::sort(pending, std::greater{}); // A folder is taken before the folders in it.
    FastHashSet<std::string> notEntered;
    const KnownFiles files = CollectKnownFiles(source, records);
    const FastHashSet<std::string> foldersOfLostFiles = FoldersOfLostFiles(source, files.Recorded);
    std::vector<std::string> children;
    std::vector<AssetSourceSnapshotDirectory> folders;
    folders.reserve(pending.size());
    while (!pending.empty())
    {
        std::string name = std::move(pending.back());
        pending.pop_back();
        const std::filesystem::path folder = source.Root / PathFromUtf8(name);
        std::error_code error;
        std::filesystem::path extendedFolder;
        std::filesystem::directory_entry entry;
        entry.assign(FileSystem::SystemPathOf(folder, extendedFolder), error); // Keeps the path after an error.
        const std::filesystem::file_type kind = entry.symlink_status(error).type();
        // The scan enters no link and nothing below one. The kind `none` is a folder that is there and gives no answer:
        // it stays in the list as unproven, because its parent can count as unchanged.
        const bool canEnter = kind == std::filesystem::file_type::directory || kind == std::filesystem::file_type::none;
        if (!canEnter || notEntered.contains(std::string(AssetPaths::StorePathParentDir(name))))
        {
            notEntered.insert(std::move(name));
            continue;
        }
        const auto writeTime = entry.last_write_time(error);
        int64_t time = !error && writeTime <= provenBefore
                           ? static_cast<int64_t>(writeTime.time_since_epoch().count())
                           : kUnprovenDirectoryMtime;

        // A folder of the same time has the files and the folders that it had at the last close, and the last list
        // names these folders. The time is read before the folder: what comes in between gives it another time.
        const auto last = lastTimes.find(name);
        if (time == kUnprovenDirectoryMtime || last == lastTimes.end() || last->second != time ||
            foldersOfLostFiles.contains(AssetPaths::FoldStorePathKey(name)))
        {
            children.clear();
            const bool hasEachRecord = ReadFolder(source, folder, name, files, children);
            if (!hasEachRecord || !IsCompared(source, name))
                time = kUnprovenDirectoryMtime;
            for (std::string& child : children)
                if (known.insert(child).second)
                    pending.push_back(std::move(child));
        }
        folders.push_back({std::move(name), time});
    }
    return folders;
}

} // namespace GameEngine
