#include "AssetSource/AssetSourceStoreFile.h"

#include "UnsavedStoreChanges.h"

#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <chrono>
#include <filesystem>
#include <mutex>

namespace GameEngine
{

namespace
{
using AssetDatabase::StoreFileLook;
using AssetDatabase::StoreFileState;
using AssetDatabase::StoreSaveWait;

// A periodic save waits this long after a write of another program. Version control writes the table first and the
// files after it, so an earlier save would write what the half-done change looks like.
constexpr auto kFileRest = std::chrono::seconds(1);

// Only the project follows the rows that others write while it is open.
bool IsProject(const AssetRegistry::SourceEntry& source)
{
    return source.Alias == kAssetSourceAliasProject;
}

// The table of the project or of a package inside it. A file that processes share is only read inside a save, under
// their lock.
bool HasOwnFile(const AssetRegistry::SourceEntry& source)
{
    return !source.StoreIsSharedAcrossProcesses;
}

bool MustAPersonCorrect(StoreFileState state)
{
    return state == StoreFileState::Conflicted || state == StoreFileState::BrokenLine ||
           state == StoreFileState::NewerVersion;
}

UnsavedStoreChanges& UnsavedChangesOf(AssetRegistry::SourceEntry& source)
{
    if (!source.UnsavedChanges)
        source.UnsavedChanges = MakeShared<UnsavedStoreChanges>(source.DbFile);
    return *source.UnsavedChanges;
}

bool MustAPersonCorrectFile(AssetRegistry::SourceEntry& source)
{
    const std::lock_guard<std::mutex> lock(source.StoreFlushMutex);
    return MustAPersonCorrect(source.DbFileState);
}

void NoteLook(AssetRegistry::SourceEntry& source, const StoreFileLook& look)
{
    StoreFileState before{};
    bool isAnotherLine = false;
    {
        const std::lock_guard<std::mutex> lock(source.StoreFlushMutex);
        before = source.DbFileState;
        isAnotherLine = source.DbFileBrokenLine != look.BrokenLine;
        if (look.Changed)
            source.LastDbFileChange = std::chrono::steady_clock::now();
        // A file that could not be read says nothing new. The next look reads it again.
        if (look.State != StoreFileState::Busy)
        {
            source.DbFileState = look.State;
            source.DbFileBrokenLine = look.BrokenLine;
        }
    }
    if (look.Changed)
        source.HasJoinedRows.store(true, std::memory_order_release);

    if (look.State == StoreFileState::Conflicted && before != StoreFileState::Conflicted)
        Logger::Log::Error("Delete the merge markers in {0} and keep the lines of both sides. When a guid has more than "
                           "one line in the file, keep only the line whose path is where the file is now. Then git "
                           "add {0}.\n"
                           "'{1}' has merge markers. The project uses the rows of both sides, and saves no import "
                           "settings and no new assets until the markers are gone. Then it saves them by itself.",
                           PathToUtf8(source.DbFile.filename()), PathToUtf8(source.DbFile));
    else if (look.State == StoreFileState::BrokenLine && isAnotherLine)
        Logger::Log::Error("Correct {0}, {1}.\n"
                           "'{2}' is not complete. The project keeps the rows that it has, and saves no import "
                           "settings and no new assets until the line is right. Then it reads the file and saves them "
                           "by itself.",
                           PathToUtf8(source.DbFile.filename()), look.BrokenLine, PathToUtf8(source.DbFile));
    else if (look.State == StoreFileState::NewerVersion && before != StoreFileState::NewerVersion)
        Logger::Log::Error("{}\n"
                           "The open project uses the rows from before, and saves no import settings and no new assets "
                           "to the file. Do not save a scene or export the game: a scene can name the wrong file.",
                           AssetDatabase::AssetStore_TextJsonl::DescribeNewerVersion(source.DbFile));
    else if (look.State == StoreFileState::Read && MustAPersonCorrect(before))
        Logger::Log::Info("'{}' is right again, so the project saves to it", PathToUtf8(source.DbFile));
}
} // namespace

bool SaveSourceStore(AssetRegistry::SourceEntry& source, StoreSaveWait wait, std::string* outError)
{
    // Clear the flag when the write starts: a change that lands after the store takes its rows sets it again.
    source.StoreDirty.store(false, std::memory_order_relaxed);
    const bool isSaved = source.Store->SaveToFile(source.DbFile, outError, wait);
    if (IsProject(source))
        source.HasJoinedRows.store(true, std::memory_order_release); // the save joins too
    else
        (void)source.Store->TakeFileChanges(); // nobody follows them
    if (!isSaved)
    {
        source.StoreDirty.store(true, std::memory_order_relaxed);
        return false;
    }
    if (source.UnsavedChanges && !source.UnsavedChanges->Forget())
        source.StoreDirty.store(true, std::memory_order_relaxed); // the next save tries again
    return true;
}

void SaveSourceStoreAtClose(AssetRegistry::SourceEntry& source, std::string_view when)
{
    // No later tick can save again, so this save waits for a peer that holds the store's write lock.
    std::string error;
    if (SaveSourceStore(source, StoreSaveWait::WaitForPeers, &error))
    {
        if (source.UnsavedChanges)
            source.UnsavedChanges->Release();
        return;
    }

    std::string unsavedError;
    if (HasOwnFile(source) && UnsavedChangesOf(source).Keep(*source.Store, &unsavedError))
        Logger::Log::Warning("AssetRegistry: '{}' was not saved on {}: {}. The changes of this session are in '{}'. "
                             "The project reads them when it opens again.",
                             PathToUtf8(source.DbFile), when, error, PathToUtf8(source.UnsavedChanges->File()));
    else
        Logger::Log::Warning("AssetRegistry: failed to flush '{}' on {}: {}{}{}", PathToUtf8(source.DbFile), when,
                             error, unsavedError.empty() ? "" : "; ", unsavedError);
    if (source.UnsavedChanges)
        source.UnsavedChanges->Release();
}

void FinishSourceStoreLoad(AssetRegistry::SourceEntry& source)
{
    if (!HasOwnFile(source) || source.IsReadOnly)
        return;
    JoinSourceStoreFile(source);
    if (UnsavedChangesOf(source).TakeOver(*source.Store))
        source.StoreDirty.store(true, std::memory_order_relaxed);
}

void JoinSourceStoreFile(AssetRegistry::SourceEntry& source)
{
    NoteLook(source, source.Store->JoinFileChanges(source.DbFile));
}

void SyncSourceStore(AssetRegistry::SourceEntry& source)
{
    if (HasOwnFile(source))
        JoinSourceStoreFile(source);
    if (!source.StoreDirty.load(std::memory_order_relaxed) || MustSourceStoreFileRest(source))
        return;
    // Never park a job worker on another process's write lock: the next tick tries again.
    std::string error;
    if (MustAPersonCorrectFile(source) || !SaveSourceStore(source, StoreSaveWait::NonBlocking, &error))
    {
        std::string unsavedError;
        if (HasOwnFile(source) && !UnsavedChangesOf(source).Keep(*source.Store, &unsavedError))
            error += (error.empty() ? "" : "; ") + unsavedError;
    }
    if (!error.empty() && error != source.LastSyncError)
        Logger::Log::Warning("AssetRegistry: the save of '{}' waits for the next try: {}", PathToUtf8(source.DbFile),
                             error);
    source.LastSyncError = std::move(error);
}

bool MustSourceStoreFileRest(AssetRegistry::SourceEntry& source)
{
    const std::lock_guard<std::mutex> lock(source.StoreFlushMutex);
    return std::chrono::steady_clock::now() - source.LastDbFileChange < kFileRest;
}

} // namespace GameEngine
