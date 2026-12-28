#pragma once

#include "FileSystem/ScopedFileLock.h"
#include "Types/Types.h"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace GameEngine
{

namespace AssetDatabase
{
class IAssetStore;
}

/**
 * The files with the changes that the file of a store does not take, so that neither a close nor a crash loses them.
 * Two programs can have one project open, so each session writes a file of its own and holds the lock beside it. A
 * session takes over only the files of sessions that have ended. All functions require the FlushInProgress claim of the
 * source.
 */
class UnsavedStoreChanges
{
  public:
    explicit UnsavedStoreChanges(const std::filesystem::path& storeFile);

    /// Joins the changes of the sessions that have ended, the last one first. True when `store` got some.
    bool TakeOver(AssetDatabase::IAssetStore& store);

    /// Writes what `store` has not saved, when it changed since the last call. False with the reason in `outError`.
    bool Keep(const AssetDatabase::IAssetStore& store, std::string* outError);

    /// Deletes the files after a save took their changes. False while a file stays: call again at the next save.
    bool Forget();

    /// The session ends: a later one can take over what is left.
    void Release();

    const std::filesystem::path& File() const { return m_Own.File; }

  private:
    struct KeptFile
    {
        std::filesystem::path File;
        std::filesystem::file_time_type Written;
        SharedPtr<FileSystem::ScopedFileLock> Lock;
    };

    /// False when another session has the lock. A system without locks tells of no other session.
    bool LockFile(KeptFile& kept);
    bool DeleteFile(KeptFile& kept);
    bool DeleteEarlierFiles();

    std::filesystem::path m_StoreFile;
    KeptFile m_Own;
    std::vector<KeptFile> m_Earlier;          // taken over, and not deleted yet
    std::optional<uint64> m_KeptRevision;     // IAssetStore::GetUnsavedRevision of the changes in m_Own
    bool m_HasOwnFile = false;                // m_Own is on the disk, perhaps emptied because a deletion failed
    bool m_HasToldThatAFileStays = false;
    bool m_HasToldThatNothingLocks = false;
};

} // namespace GameEngine
