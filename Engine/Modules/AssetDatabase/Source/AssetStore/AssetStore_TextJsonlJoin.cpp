// The join of an AssetStore_TextJsonl with its file after another program wrote it.

#include "AssetDatabase/AssetStore_TextJsonl.h"

#include "AssetCore/PathNormalization.h"
#include "AssetCore/SubassetDeriveKeys.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <utility>

namespace GameEngine::AssetDatabase
{

namespace
{
std::string ValueOf(const AssetRecord& row, const std::string& key)
{
    const auto it = row.kv.find(key);
    return it != row.kv.end() ? it->second : std::string();
}

void TellOfTwoValues(const std::string& what, const std::string& kept, const std::string& other)
{
    const auto quoted = [](const std::string& value) { return value.empty() ? "no value" : "'" + value + "'"; };
    Logger::Log::Warning("Two sides changed the {}. The project keeps {}. The other side had {}.", what, quoted(kept),
                         quoted(other));
}

void TellOfTwoSettings(const AssetRecord& row, const std::string& key, const std::string& kept,
                       const std::string& other)
{
    if (key != kSubassetDeriveKeysKvKey)
        TellOfTwoValues("import setting '" + key + "' of '" + row.path + "'", kept, other);
}

// The row of the file with what changed only here. `saved` is the row that both sides started from; without it both
// sides added the row, and the file's one gets only the keys that it lacks. A setting that changed on both sides is the
// own one, or the one of the file with `isNewerInFile`. The log names the other one.
AssetRecord JoinRows(const std::optional<AssetRecord>& saved, const AssetRecord& own, const AssetRecord& file,
                     bool isNewerInFile)
{
    AssetRecord joined = file;
    if (!saved)
    {
        for (const auto& [key, value] : own.kv)
        {
            const auto [inFile, isAdded] = joined.kv.try_emplace(key, value);
            if (!isAdded && inFile->second != value)
                TellOfTwoSettings(file, key, inFile->second, value);
        }
        return joined;
    }
    if (own.path != saved->path && file.path == saved->path)
        joined.path = own.path;
    // The flag says that no file is at the path of the row, so it does not move to another path.
    if (own.missing != saved->missing && file.path == saved->path)
        joined.missing = own.missing;
    if ((own.typeId != saved->typeId || own.type != saved->type) && file.typeId == saved->typeId)
    {
        joined.type = own.type;
        joined.typeId = own.typeId;
    }
    const auto isKeptByFile = [&](const std::string& key, const std::string& ownValue)
    {
        const std::string inFile = ValueOf(file, key);
        if (inFile == ValueOf(*saved, key) || inFile == ownValue)
            return false;
        TellOfTwoSettings(file, key, isNewerInFile ? inFile : ownValue, isNewerInFile ? ownValue : inFile);
        return isNewerInFile;
    };
    for (const auto& [key, value] : own.kv)
    {
        const auto before = saved->kv.find(key);
        if ((before == saved->kv.end() || before->second != value) && !isKeptByFile(key, value))
            joined.kv.insert_or_assign(key, value);
    }
    for (const auto& [key, value] : saved->kv)
    {
        if (!own.kv.contains(key) && !isKeptByFile(key, {}))
            joined.kv.erase(key);
    }
    return joined;
}
} // namespace

StoreFileLook AssetStore_TextJsonl::JoinFileChanges(const std::filesystem::path& filePath)
{
    // An unchanged file costs one file-system call and no wait for a save in progress.
    if (!IsOwnFile(filePath))
        return {};
    if (!LookForChange(filePath, ContentCompare::AtInterval))
    {
        std::lock_guard<std::mutex> lk(m_Mutex);
        return SeenLookLocked(false);
    }
    std::lock_guard<std::mutex> fileLock(m_FileMutex);
    return JoinFileChangesUnlocked(filePath, ContentCompare::AtInterval);
}

StoreFileLook AssetStore_TextJsonl::JoinFileChangesUnlocked(const std::filesystem::path& filePath,
                                                            ContentCompare compare)
{
    if (!LookForChange(filePath, compare))
    {
        std::lock_guard<std::mutex> lk(m_Mutex);
        return SeenLookLocked(false);
    }

    AssetStore_TextJsonl file(m_ParsePool);
    std::string error;
    const bool isLoaded = file.LoadFromFileUnlocked(filePath, &error);
    if (file.m_SeenFile.State == StoreFileState::NewerVersion)
    {
        std::lock_guard<std::mutex> lk(m_Mutex);
        m_SeenFile = std::move(file.m_SeenFile);
        return SeenLookLocked(true);
    }
    if (!isLoaded || file.m_SeenFile.State == StoreFileState::Busy)
        return {.State = StoreFileState::Busy, .Changed = true};

    std::lock_guard<std::mutex> lk(m_Mutex);
    // A cut last line is what a peer left that stopped in its save under the lock, or else what another program did.
    if (file.m_SeenFile.State == StoreFileState::BrokenLine ||
        (!file.m_CutLastLine.empty() && m_CrossProcessWriteLockFile.empty()))
    {
        // The row of the line is not gone. The unsaved changes join the file that the person corrected.
        m_SeenFile = std::move(file.m_SeenFile);
        m_SeenFile.State = StoreFileState::BrokenLine;
        return SeenLookLocked(true);
    }
    const bool isGone = !file.m_SeenFile.Facts;
    if (isGone || file.m_SeenFile.FormatVersion < 2)
    {
        // Nothing says that the rows are gone, so the store keeps them.
        m_SeenFile = std::move(file.m_SeenFile);
        m_SeenFile.State = isGone ? StoreFileState::Read : StoreFileState::Damaged;
        m_SeenFile.FormatVersion = 0;
        Logger::Log::Warning("[AssetStore] '{}' was {} by another program; the next save writes it whole from the {} "
                             "records held in memory",
                             PathToUtf8(filePath), isGone ? "removed" : "emptied", m_Assets.size());
        return SeenLookLocked(true);
    }

    ReplayUnsavedChangesOnto(file, Winner::Own);
    TakeRowsLocked(file);
    return SeenLookLocked(true);
}

void AssetStore_TextJsonl::ReplayUnsavedChangesOnto(AssetStore_TextJsonl& file, Winner winner) const
{
    // First the rows that keep the path of the file's row. Then a row that moved here finds each path that the file
    // gives to another row taken, also when that row moved here too and left the path.
    std::vector<std::pair<AssetRecord, std::optional<AssetRecord>>> moved; // the row, and the file's row to fall back to
    FastHashSet<GUID> dropped;
    for (const auto& [guid, saved] : m_Unsaved.Assets)
    {
        const auto own = m_Assets.find(guid);
        AssetRecord fileRow;
        const bool isInFile = file.TryGetAsset(guid, fileRow);
        if (own == m_Assets.end())
        {
            // Removed here. A row that the file changed since then speaks for a file that is there again.
            if (isInFile && saved == fileRow)
                file.RemoveAsset(guid, nullptr);
            continue;
        }
        if (!isInFile)
        {
            // A renamed file keeps its GUID, also when the file has lost the row since then.
            if (winner == Winner::File && saved && saved->path == own->second.path)
            {
                dropped.insert(guid);
                Logger::Log::Warning("The asset '{}' is not in the asset database any more, so the changes to it in a "
                                     "session that ended without a save are dropped.",
                                     saved->path);
            }
            else
            {
                moved.emplace_back(own->second, std::nullopt);
            }
            continue;
        }
        AssetRecord joined = JoinRows(saved, own->second, fileRow, winner == Winner::File);
        if (AssetPaths::FoldStorePathKey(joined.path) == AssetPaths::FoldStorePathKey(fileRow.path))
        {
            file.UpsertAsset(joined, nullptr);
            continue;
        }
        file.RemoveAsset(guid, nullptr);
        AssetRecord fallback = joined;
        fallback.path = fileRow.path;
        moved.emplace_back(std::move(joined), std::move(fallback));
    }
    // A path of the file's rows belongs to the file's row. What was registered there meanwhile gives way. A row that
    // goes back can take the path of a row that was asked before it, so all are asked again.
    for (bool isSettled = false; !isSettled;)
    {
        isSettled = true;
        for (auto& [row, fallback] : moved)
        {
            if (!fallback || !file.LookupGuidByPath(row.path))
                continue;
            file.UpsertAsset(*fallback, nullptr);
            fallback.reset();
            isSettled = false;
        }
    }
    for (const auto& [row, fallback] : moved)
    {
        if (!file.LookupGuidByPath(row.path))
            file.UpsertAsset(row, nullptr);
    }

    const auto leadsToDroppedRow = [&](GUID to)
    {
        for (size_t step = 0; step <= m_Redirects.size() && !dropped.contains(to); ++step)
        {
            const auto next = m_Redirects.find(to);
            if (next == m_Redirects.end())
                return false;
            to = next->second;
        }
        return dropped.contains(to);
    };
    for (const auto& [from, saved] : m_Unsaved.Redirects)
    {
        const auto own = m_Redirects.find(from);
        const std::optional<GUID> fileTarget = file.ResolveRedirect(from);
        if (own == m_Redirects.end())
        {
            if (fileTarget && fileTarget == saved)
                file.RemoveRedirect(from, nullptr);
            continue;
        }
        if (fileTarget != saved || leadsToDroppedRow(own->second))
            continue;
        // The redirect belongs to a rename here. It goes when the row of the file took the place of that rename.
        const auto ownRow = m_Assets.find(from);
        AssetRecord joinedRow;
        const bool isJoined = file.TryGetAsset(from, joinedRow);
        const bool isRenameKept = ownRow == m_Assets.end() ? !isJoined
                                                           : isJoined && joinedRow.path == ownRow->second.path;
        if (isRenameKept)
            file.AddRedirect(from, own->second, nullptr);
    }

    const std::vector<FolderShipRuleRecord> rulesOfFile = file.ListFolderShipRules();
    for (const auto& [key, saved] : m_Unsaved.FolderShipRules)
    {
        const auto inFile = std::ranges::find_if(rulesOfFile, [&key](const FolderShipRuleRecord& rule)
                                                 { return AssetPaths::FoldStorePathKey(rule.folder) == key; });
        const std::string shipInFile = inFile != rulesOfFile.end() ? inFile->ship : std::string();
        const FolderShipRuleRecord* const rule = m_FolderShipRules.Find(key);
        const std::string ownShip = rule ? rule->ship : std::string();
        if (shipInFile != (saved ? saved->ship : std::string()) && shipInFile != ownShip)
        {
            const bool isNewerInFile = winner == Winner::File;
            TellOfTwoValues("ship rule of the folder '" + key + "'", isNewerInFile ? shipInFile : ownShip,
                            isNewerInFile ? ownShip : shipInFile);
            if (isNewerInFile)
                continue;
        }
        if (rule)
            file.SetFolderShipRule(rule->folder, rule->ship, nullptr);
        else
            file.ClearFolderShipRule(key);
    }
    // The version of the file wins when it changed there: the rows of the file went through that one.
    if (m_Unsaved.ContentVersion && file.GetContentVersion() == *m_Unsaved.ContentVersion)
        (void)file.SetContentVersion(m_ContentVersion);
}

void AssetStore_TextJsonl::TakeRowsLocked(AssetStore_TextJsonl& file)
{
    file.ForgetUndoneChangesLocked();
    ++m_UnsavedRevision; // the file changed the saved rows

    for (const auto& [guid, row] : m_Assets)
    {
        const auto it = file.m_Assets.find(guid);
        if (it != file.m_Assets.end() && it->second == row)
            continue;
        const auto unsaved = m_Unsaved.Assets.find(guid);
        const bool wasInFile = unsaved == m_Unsaved.Assets.end() || unsaved->second.has_value();
        m_FileChanges.Rows.push_back({.Before = row,
                                      .After = it != file.m_Assets.end() ? std::optional(it->second) : std::nullopt,
                                      .WasInFile = wasInFile});
    }
    for (const auto& [guid, row] : file.m_Assets)
    {
        if (!m_Assets.contains(guid))
            m_FileChanges.Rows.push_back({.After = row});
    }
    for (const auto& [from, to] : m_Redirects)
    {
        const auto it = file.m_Redirects.find(from);
        const GUID now = it != file.m_Redirects.end() ? it->second : GUID::Null();
        if (now != to)
            m_FileChanges.Redirects.push_back({.From = from, .Before = to, .After = now});
    }
    for (const auto& [from, to] : file.m_Redirects)
    {
        if (!m_Redirects.contains(from))
            m_FileChanges.Redirects.push_back({.From = from, .After = to});
    }

    m_Assets = std::move(file.m_Assets);
    m_PathToGuid = std::move(file.m_PathToGuid);
    m_RemovedRows = std::move(file.m_RemovedRows); // the ones whose removal is not saved, as the file has them
    m_RemovedPathToGuid = std::move(file.m_RemovedPathToGuid);
    m_Redirects = std::move(file.m_Redirects);
    m_RedirectIndexStale = true;
    m_FolderShipRules = std::move(file.m_FolderShipRules);
    m_UnreadableFolderShipRules = std::move(file.m_UnreadableFolderShipRules);
    m_ContentVersion = std::move(file.m_ContentVersion);
    m_LoadConflicts = std::move(file.m_LoadConflicts);
    m_LoadQuarantined = std::move(file.m_LoadQuarantined);
    m_DisplacedRecords.insert(m_DisplacedRecords.end(), std::make_move_iterator(file.m_DisplacedRecords.begin()),
                              std::make_move_iterator(file.m_DisplacedRecords.end()));
    m_Unsaved = std::move(file.m_Unsaved);
    m_WrittenRemovals.clear();
    m_SeenFile = std::move(file.m_SeenFile);
    m_AppendsSinceCompaction = file.m_AppendsSinceCompaction;
    m_LastCompactionTime = file.m_LastCompactionTime;
}

StoreFileChanges AssetStore_TextJsonl::TakeFileChanges()
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    return std::exchange(m_FileChanges, {});
}

} // namespace GameEngine::AssetDatabase
