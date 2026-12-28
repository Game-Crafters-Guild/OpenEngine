// The registry follows the rows that the store of the project joined from its file. Another program wrote them:
// version control, a second editor or a tool. A row of the file wins over what a file event says.

#include "Assets/AssetRegistry.h"

#include "AssetCore/PathNormalization.h"
#include "AssetCore/SubassetDeriveKeys.h"
#include "AssetDatabase/IAssetDbCache.h"
#include "AssetDatabase/IAssetStore.h"
#include "AssetDatabase/RedirectChain.h"
#include "AssetSource/AssetSourceStoreFile.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace GameEngine
{

namespace
{
using AssetDatabase::AssetRecord;
using AssetDatabase::StoreFileChanges;

// The file lies outside the watched folder, so a frame looks at it for a write that comes with no file event.
constexpr auto kDbFileLookInterval = std::chrono::milliseconds(500);

struct FileState
{
    bool Exists = false;
    std::filesystem::file_time_type LastModified{};
    size_t Size = 0;
};

FileState ReadFileState(const std::filesystem::path& path)
{
    FileState state;
    if (path.empty())
        return state;
    std::error_code ec;
    std::filesystem::path extended;
    const std::filesystem::path& systemPath = FileSystem::SystemPathOf(path, extended);
    state.Exists = std::filesystem::is_regular_file(systemPath, ec);
    if (state.Exists)
    {
        state.LastModified = std::filesystem::last_write_time(systemPath, ec);
        const uintmax_t size = std::filesystem::file_size(systemPath, ec);
        state.Size = ec ? 0 : static_cast<size_t>(size);
    }
    return state;
}

// The journaled derive keys are no setting of the user: a load of the asset writes them.
bool HaveSameSettings(const AssetRecord& a, const AssetRecord& b)
{
    const auto holds = [](const AssetRecord& row, const AssetRecord& other)
    {
        return std::ranges::all_of(row.kv,
                                   [&other](const auto& entry)
                                   {
                                       const auto it = other.kv.find(entry.first);
                                       return entry.first == kSubassetDeriveKeysKvKey ||
                                              (it != other.kv.end() && it->second == entry.second);
                                   });
    };
    return holds(a, b) && holds(b, a);
}
} // namespace

// One pass: which asset each changed row is, then the maps under one writer lock, so no reader finds an asset missing
// between its old and its new record.
class AssetRegistry::JoinedRowsFollower
{
  public:
    struct ReplacedGuid
    {
        GUID Old;
        GUID New;
        AssetPath Path;
    };

    JoinedRowsFollower(AssetRegistry& registry, SourceEntry& project)
        : m_Registry(registry), m_Project(project), m_Store(*project.Store)
    {
    }

    void Follow(const StoreFileChanges& changes)
    {
        ReadRows(changes);
        {
            const std::shared_lock<std::shared_mutex> readLock(m_Registry.m_RegistryMutex);
            FindHeldAssetsLocked();
        }
        for (Row& row : m_Rows)
            ChooseStep(row);
        {
            const std::unique_lock<std::shared_mutex> writeLock(m_Registry.m_RegistryMutex);
            RebindLocked();
        }
        MirrorToCache();
        for (const Row& row : m_Rows)
            Report(row);
    }

    DatabaseFileChange Change;
    std::vector<ReplacedGuid> ReplacedGuids;
    // Files that can be without a row now. Such a file is a new asset.
    std::vector<std::filesystem::path> FilesWithoutRow;

  private:
    enum class Step : uint8
    {
        Keep,    // the record stays as it is
        Bind,    // the record comes to the path of the row, under BindAs
        Release, // the record goes: no row has its GUID
    };

    struct Row
    {
        GUID Guid;
        std::optional<AssetRecord> Before;
        std::optional<AssetRecord> After;
        bool WasInFile = false; // as StoreFileChanges::Row::WasInFile, in one of the joins
        AssetPath Path; // of After, else of Before
        FileState File;
        // The record that the registry holds for this asset: its GUID, null when there is none, and its path.
        GUID HeldAs = GUID::Null();
        AssetPath HeldPath;
        // Where the asset was when its file went away. Empty for an asset with a record.
        AssetPath LastPath;
        // The GUID that the asset has in the registry from here on; null when only a registration can choose it.
        GUID BindAs = GUID::Null();
        Step Next = Step::Keep;
    };

    void ReadRows(const StoreFileChanges& changes)
    {
        FastHashMap<GUID, size_t> indexOf;
        for (const StoreFileChanges::Row& changed : changes.Rows)
        {
            const GUID guid = changed.Before ? changed.Before->guid : changed.After->guid;
            const auto [index, isFirst] = indexOf.try_emplace(guid, m_Rows.size());
            if (isFirst)
                m_Rows.push_back({.Guid = guid, .Before = changed.Before});
            m_Rows[index->second].WasInFile |= changed.WasInFile;
        }
        for (Row& row : m_Rows)
        {
            // The store's row of now: several joins can have changed it.
            AssetRecord now;
            if (m_Store.TryGetAsset(row.Guid, now))
                row.After = std::move(now);
            if (!row.After && !row.Before)
                continue; // two joins brought the row and took it away
            row.Path = PathOf(row.After ? *row.After : *row.Before);
            row.File = ReadFileState(row.Path);
            row.BindAs = row.Guid;
        }
    }

    bool HasRow(const GUID& guid) const
    {
        AssetRecord row;
        return m_Store.TryGetAsset(guid, row);
    }

    AssetPath PathOf(const AssetRecord& row) const
    {
        return AssetPath::Absolute(m_Project.Root / PathFromUtf8(row.path));
    }

    // The asset of a row is the record at the path that the row had. The GUID of the row does not find it: a start gives
    // a renamed file the GUID of its path, and then another file can have the GUID that the row keeps.
    void FindHeldAssetsLocked()
    {
        FastHashMap<GUID, Row*> rowOf;
        FastHashSet<GUID> released;
        for (Row& row : m_Rows)
        {
            rowOf.try_emplace(row.Guid, &row);
            if (!row.Before)
                continue;
            AssetPath before = PathOf(*row.Before);
            const GUID* atPath = m_Registry.FindPathGuidLocked(before.Key());
            if (!atPath)
                continue;
            row.HeldAs = *atPath;
            row.HeldPath = std::move(before);
            if (!row.After || row.After->path != row.Before->path)
                released.insert(row.HeldAs);
        }
        for (Row& row : m_Rows)
        {
            if (!row.After && !row.HeldAs.IsNull())
                HandOverLocked(row, rowOf);
        }
        for (Row& row : m_Rows)
        {
            const AssetMetadata* holder = row.After ? m_Registry.FindAssetPrimaryLocked(row.Guid) : nullptr;
            if (!holder || released.contains(row.Guid) || !row.HeldAs.IsNull())
                continue;
            std::string relative;
            const std::optional<GUID> rowThere =
                AssetPaths::TryMakeCanonicalRelativePath(m_Project.Root, holder->Path, relative)
                    ? m_Store.LookupGuidByPath(relative)
                    : std::nullopt;
            if (!rowThere || *rowThere == row.Guid)
            {
                row.HeldAs = row.Guid;
                row.HeldPath = holder->Path;
            }
        }
        for (Row& row : m_Rows)
        {
            if (row.After && row.HeldAs.IsNull())
                row.LastPath = FindLastPathLocked(row);
        }
        ChooseGuidsLocked(released);
    }

    // Where the asset of `row` was when its file went away, before the row came: a removal of many files reaches the
    // registry long before the table does. Empty when the row has that path, and when another asset has it, or has the
    // GUID.
    AssetPath FindLastPathLocked(const Row& row) const
    {
        AssetPath last;
        if (row.Before && row.Before->path != row.After->path)
            last = PathOf(*row.Before);
        else if (const auto it = m_Registry.m_LastPaths.find(row.Guid);
                 it != m_Registry.m_LastPaths.end() && !m_Registry.FindAssetPrimaryLocked(row.Guid))
            last = it->second;
        if (last.empty())
            return {};
        const bool isFree = last != row.Path && !m_Registry.FindPathGuidLocked(last.Key());
        return isFree ? last : AssetPath{};
    }

    // An asset gets the GUID of its row. When another file has that GUID, the asset gets the GUID of its path, as a
    // start of the editor gives it, and the other file keeps what refers to it.
    void ChooseGuidsLocked(const FastHashSet<GUID>& released)
    {
        FastHashSet<GUID> pathGuids;
        const auto isTaken = [&](const Row& row, const GUID& guid)
        {
            const AssetMetadata* holder = m_Registry.FindAssetPrimaryLocked(guid);
            return pathGuids.contains(guid) ||
                   (holder && guid != row.HeldAs && holder->Path != row.Path && !released.contains(guid));
        };
        // A GUID of a path can be the one of another row, so each choice can cause the next one.
        for (bool hasChanged = true; hasChanged;)
        {
            hasChanged = false;
            for (Row& row : m_Rows)
            {
                if (!row.After || row.BindAs != row.Guid || !isTaken(row, row.Guid))
                    continue;
                const GUID ofPath = DeriveGuidForSourcePath(m_Project.Alias, row.After->path);
                row.BindAs = isTaken(row, ofPath) ? GUID::Null() : ofPath;
                pathGuids.insert(ofPath);
                hasChanged = true;
            }
        }
    }

    // The row of `gone` is not in the table any more. A redirect that links two GUIDs, in either direction, says that they
    // are the same file. Without one, the row that is new at the path is this file only when no table held the GUID of
    // `gone`: an event can register a file before the table comes. Else it is another file, and `gone` leads to nothing.
    void HandOverLocked(Row& gone, const FastHashMap<GUID, Row*>& rowOf)
    {
        const AssetDatabase::RedirectChain chain = AssetDatabase::ChaseRedirectChain(
            m_Store, gone.Guid, AssetDatabase::RedirectTargetCheck::StoreRecord, {});
        const std::optional<GUID> next =
            chain.TargetAccepted ? chain.Final : m_Store.LookupGuidByPath(gone.Before->path);
        if (!next || (!chain.TargetAccepted && gone.WasInFile && !LeadsTo(*next, gone.HeldAs)))
            return;
        const auto it = rowOf.find(*next);
        Row* taker = it != rowOf.end() && it->second->HeldAs.IsNull() ? it->second : nullptr;
        if (!taker && !chain.TargetAccepted)
            return;
        if (!taker)
        {
            NoteNewGuid(gone.HeldAs, *next);
            return;
        }
        taker->HeldAs = std::exchange(gone.HeldAs, GUID::Null());
        taker->HeldPath = std::move(gone.HeldPath);
    }

    bool LeadsTo(const GUID& from, const GUID& to) const
    {
        return AssetDatabase::ChaseRedirectChain(m_Store, from, AssetDatabase::RedirectTargetCheck::None, {}).Final == to;
    }

    // What holds `held` finds the asset under `now` from here on, unless a row of another asset has `held`.
    void NoteNewGuid(const GUID& held, const GUID& now)
    {
        if (held != now && !HasRow(held))
            m_NewGuidOf.try_emplace(held, now);
    }

    // The path derives the GUID, so the file there is this asset also when no row says so.
    bool IsNaturalPath(const GUID& guid, const std::filesystem::path& path) const
    {
        std::string relative;
        return AssetPaths::TryMakeCanonicalRelativePath(m_Project.Root, path, relative) &&
               DeriveGuidForSourcePath(m_Project.Alias, relative) == guid;
    }

    void ChooseStep(Row& row)
    {
        if (!row.After)
        {
            if (row.HeldAs.IsNull())
                return; // no asset, or the row that took its place binds it
            row.Next = Step::Release;
            if (!row.File.Exists)
                return;
            if (m_Store.LookupGuidByPath(row.Before->path))
                return; // another row has the file now
            // No row names the file: it is a new asset, as a start of the editor sees it.
            if (IsNaturalPath(row.HeldAs, row.Path))
            {
                if (HasRow(row.HeldAs))
                {
                    row.Next = Step::Keep; // the row is of the file that had this name before
                    return;
                }
                // The path derives the same GUID again, so the record stays and only the settings go.
                row.Next = Step::Keep;
                row.Guid = row.HeldAs;
                row.BindAs = row.HeldAs;
                row.After = row.Before;
                row.After->guid = row.HeldAs;
                row.After->kv.clear();
                (void)m_Store.UpsertAsset(*row.After, nullptr);
                m_Project.StoreDirty.store(true, std::memory_order_relaxed);
                return;
            }
            FilesWithoutRow.push_back(row.Path);
            return;
        }

        const bool isSamePath = row.Before && row.Before->path == row.After->path;
        const bool isSameType = row.Before && row.Before->typeId == row.After->typeId;
        if (isSamePath && (row.HeldAs.IsNull() || (row.HeldPath == row.Path && isSameType)))
            return;
        if (row.BindAs.IsNull())
        {
            row.Next = row.HeldAs.IsNull() ? Step::Keep : Step::Release;
            if (row.File.Exists)
                FilesWithoutRow.push_back(row.Path);
            return;
        }
        if (row.HeldAs.IsNull())
        {
            // The event of the file registers it later: the store gives it the GUID of the row.
            row.Next = row.File.Exists ? Step::Bind : Step::Keep;
            return;
        }
        NoteNewGuid(row.HeldAs, row.BindAs);
        // Also when the file is not there yet: another file can have the old name by then.
        row.Next = Step::Bind;
        // While the new file is not there, the other program is not ready, so the old file is no new asset yet.
        if (row.File.Exists && row.HeldPath != row.Path && ReadFileState(row.HeldPath).Exists)
            FilesWithoutRow.push_back(row.HeldPath);
    }

    void RebindLocked()
    {
        std::vector<AssetMetadata> held(m_Rows.size());
        for (size_t i = 0; i < m_Rows.size(); ++i)
        {
            const Row& row = m_Rows[i];
            if (row.Next == Step::Keep || row.HeldAs.IsNull())
                continue;
            const AssetMetadata* record = m_Registry.FindAssetPrimaryLocked(row.HeldAs);
            if (!record)
                continue;
            held[i] = *record;
            m_Registry.EraseAssetRecordLocked(row.HeldAs, held[i].Path);
            if (row.Next == Step::Release)
                m_Registry.m_LastPaths.insert_or_assign(row.HeldAs, row.HeldPath);
        }
        for (size_t i = 0; i < m_Rows.size(); ++i)
        {
            if (m_Rows[i].Next == Step::Bind)
                BindLocked(m_Rows[i], std::move(held[i]));
        }

        for (const auto& [oldGuid, newGuid] : m_NewGuidOf)
        {
            const AssetMetadata* record = m_Registry.FindAssetPrimaryLocked(newGuid);
            if (!record || m_Registry.FindAssetPrimaryLocked(oldGuid))
                continue;
            m_Registry.m_GuidRemaps.erase(newGuid);
            m_Registry.m_GuidRemaps[oldGuid] = newGuid;
            ReplacedGuids.push_back({oldGuid, newGuid, record->Path});
        }
        m_Registry.m_HasGuidRemaps.store(!m_Registry.m_GuidRemaps.empty(), std::memory_order_relaxed);
        if (!ReplacedGuids.empty())
        {
            // The cache moves these rows below. The next reader fills the maps from it.
            m_Registry.m_ProvenanceProducer.clear();
            m_Registry.m_ProvenanceProduced.clear();
            m_Registry.m_ProvenanceCachePopulated = false;
        }
        m_Registry.RefreshProjectRedirectFlagLocked();
        m_Registry.m_MetaValueChanges.fetch_add(1u, std::memory_order_relaxed);
    }

    void BindLocked(const Row& row, AssetMetadata held)
    {
        const std::string pathKey = row.Path.Key();
        if (const GUID* bound = m_Registry.FindPathGuidLocked(pathKey); bound && *bound != row.BindAs)
        {
            // An event registered the file before the row came. The row says which asset it is.
            const GUID other = *bound;
            m_Registry.EraseAssetRecordLocked(other, row.Path);
            if (!HasRow(other))
                m_NewGuidOf.try_emplace(other, row.BindAs);
        }
        AssetMetadata record = m_Registry.MakeRowMetadata(*row.After, row.BindAs, row.Path);
        record.LastModified = row.File.Exists ? row.File.LastModified : held.LastModified;
        record.FileSize = row.File.Exists ? row.File.Size : held.FileSize;
        record.Dependencies = std::move(held.Dependencies);
        record.DependencyPaths = std::move(held.DependencyPaths);
        record.DependenciesExtracted = held.DependenciesExtracted;
        m_Registry.CommitMetadataToMapsLocked(record);
        // A scan in progress can hold the path under the GUID that the path derives.
        m_Registry.RecordPathChangeLocked(pathKey);
    }

    void MirrorToCache() const
    {
        AssetDatabase::IAssetDbCache* cache = m_Project.Cache.get();
        if (!cache)
            return;
        for (const ReplacedGuid& replaced : ReplacedGuids)
            (void)cache->RedirectProvenance(replaced.Old, replaced.New, nullptr);
        for (const Row& row : m_Rows)
        {
            if (row.After)
                continue;
            if (const auto replaced = m_NewGuidOf.find(row.Guid); replaced != m_NewGuidOf.end())
            {
                (void)cache->RemoveRedirectedAsset(row.Guid, replaced->second, nullptr);
                continue;
            }
            (void)cache->RemoveAsset(row.Guid, nullptr);
            m_Registry.UnregisterProvenance(row.Guid);
            if (row.HeldAs != row.Guid && !row.HeldAs.IsNull())
                m_Registry.UnregisterProvenance(row.HeldAs);
        }
        for (const Row& row : m_Rows)
        {
            if (!row.After)
                continue;
            // An upsert says that the file is there. The mirror of a row does not.
            (void)(row.File.Exists ? cache->UpsertAsset(*row.After, nullptr)
                                   : cache->MirrorJournalRecord(*row.After, nullptr));
            for (const auto& [key, value] : row.After->kv)
                (void)cache->SetKeyValue(row.Guid, key, value, nullptr);
            if (!row.Before)
                continue;
            for (const auto& [key, value] : row.Before->kv)
            {
                if (!row.After->kv.contains(key))
                    (void)cache->RemoveKeyValue(row.Guid, key, nullptr);
            }
        }
    }

    void Report(const Row& row)
    {
        if (!row.LastPath.empty())
            Change.Returned.push_back({row.BindAs, row.Path, row.LastPath, row.Guid});
        switch (row.Next)
        {
        case Step::Release:
            if (!m_NewGuidOf.contains(row.HeldAs))
                Change.Removed.push_back({row.HeldAs, row.HeldPath, {}});
            break;
        case Step::Bind:
            if (row.HeldAs.IsNull())
                Change.Added.push_back({row.BindAs, row.Path, {}});
            else if (row.HeldPath != row.Path)
                Change.Moved.push_back({row.BindAs, row.Path, row.HeldPath, row.HeldAs});
            else
                Change.Modified.push_back({row.BindAs, row.Path, {}});
            break;
        case Step::Keep:
            if (row.Before && row.After && !HaveSameSettings(*row.Before, *row.After))
            {
                if (const GUID guid = m_Registry.GetAssetGUID(row.Path); !guid.IsNull())
                    Change.Modified.push_back({guid, row.Path, {}});
            }
            break;
        }
    }

    AssetRegistry& m_Registry;
    SourceEntry& m_Project;
    AssetDatabase::IAssetStore& m_Store;
    std::vector<Row> m_Rows;
    // The GUID that the registry held an asset under, and the GUID that its row has now.
    FastHashMap<GUID, GUID> m_NewGuidOf;
};

void AssetRegistry::LookAtProjectDbFile(std::chrono::steady_clock::time_point now)
{
    const SharedPtr<SourceEntry> project = ProjectSourcePinned();
    if (!project || !project->HasStore() || project->DbFile.empty() || project->IsReadOnly ||
        now < project->NextDbFileLook)
        return;
    project->NextDbFileLook = now + kDbFileLookInterval;
    if (project->Store->IsFileChanged(project->DbFile))
        SubmitSourceStoreSync(project);
}

AssetRegistry::DatabaseFileChange AssetRegistry::JoinDatabaseFile()
{
    const SharedPtr<SourceEntry> project = ProjectSourcePinned();
    if (!project || !project->HasStore() || project->IsReadOnly)
        return {};
    JoinSourceStoreFile(*project);
    // Always through the lock of a follow: another thread can be in the middle of one.
    return FollowJoinedRows(*project);
}

AssetRegistry::DatabaseFileChange AssetRegistry::TakeDatabaseFileChange()
{
    const SharedPtr<SourceEntry> project = ProjectSourcePinned();
    if (!project || !project->HasStore() || !project->HasJoinedRows.load(std::memory_order_acquire))
        return {};
    return FollowJoinedRows(*project);
}

AssetRegistry::DatabaseFileChange AssetRegistry::FollowJoinedRows(SourceEntry& project)
{
    JoinedRowsFollower follower(*this, project);
    {
        const std::lock_guard<std::mutex> followLock(project.JoinedRowsMutex);
        project.HasJoinedRows.store(false, std::memory_order_release);
        const StoreFileChanges changes = project.Store->TakeFileChanges();
        // After a merge two rows of the file can name one path. The row that lost it leaves its settings and a redirect.
        (void)DrainDisplacedIdentities(project);
        if (changes.Empty())
            return {};
        follower.Follow(changes);
    }
    ForgetSubassetContainers();

    // Outside the locks: the callback and a registration tell other systems.
    GuidRemapCallback callback;
    {
        const std::shared_lock<std::shared_mutex> readLock(m_RegistryMutex);
        callback = m_GuidRemapCallback;
    }
    for (const JoinedRowsFollower::ReplacedGuid& replaced : follower.ReplacedGuids)
    {
        if (callback)
            callback(replaced.Old, replaced.New, replaced.Path);
    }

    DatabaseFileChange change = std::move(follower.Change);
    for (const std::filesystem::path& file : follower.FilesWithoutRow)
    {
        if (!IsAssetRegistered(file) && RegisterAsset(file))
            change.Added.push_back({GetAssetGUID(file), file, {}});
    }
    Logger::Log::Info("AssetRegistry: another program changed '{}': {} assets removed, {} moved, {} added, {} with "
                      "other settings",
                      PathToUtf8(project.DbFile), change.Removed.size(), change.Moved.size() + change.Returned.size(),
                      change.Added.size(), change.Modified.size());
    return change;
}

} // namespace GameEngine
