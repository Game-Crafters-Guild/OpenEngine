#include "UnsavedStoreChanges.h"

#include "AssetCore/GUID.h"
#include "AssetDatabase/IAssetStore.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Platform/Capabilities.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <fstream>
#include <functional>
#include <system_error>
#include <utility>

namespace GameEngine
{

namespace
{
constexpr const char* kExtension = ".assetdb";

// Alone in its folder, so the ignore file beside the files hides nothing else from git.
std::filesystem::path FolderOf(const std::filesystem::path& storeFile)
{
    return storeFile.parent_path() / ".Editor" / "AssetDatabase";
}

// Where a start cannot walk the folder, each session uses one name, and the start finds the file by it.
std::string NameOfOwnFile()
{
    const std::string id = Platform::SupportsSynchronousDirectoryWalk() ? "-" + GUID::Generate().ToString() : "";
    return "Unsaved" + id + kExtension;
}

std::filesystem::path LockOf(std::filesystem::path file)
{
    return file += ".lock";
}

bool Delete(const std::filesystem::path& file, std::error_code& outFailure)
{
    std::filesystem::path extended;
    std::filesystem::remove(FileSystem::SystemPathOf(file, extended), outFailure);
    return !outFailure;
}
} // namespace

UnsavedStoreChanges::UnsavedStoreChanges(const std::filesystem::path& storeFile)
    : m_StoreFile(storeFile)
{
    m_Own.File = FolderOf(storeFile) / NameOfOwnFile();
}

bool UnsavedStoreChanges::LockFile(KeptFile& kept)
{
    if (kept.Lock)
        return true;
    std::filesystem::path extended;
    const std::filesystem::path lockFile = LockOf(kept.File);
    auto lock = MakeShared<FileSystem::ScopedFileLock>(FileSystem::SystemPathOf(lockFile, extended),
                                                       FileSystem::ScopedFileLock::Mode::Exclusive, /*wait*/ false);
    if (lock->HeldByAnotherHolder())
        return false;
    if (!lock->IsLocked() && !std::exchange(m_HasToldThatNothingLocks, true))
        Logger::Log::Warning("AssetRegistry: the system gives no lock for '{}': {}. Two editors that have this project "
                             "open at the same time can take the unsaved changes of each other. Use one editor.",
                             PathToUtf8(kept.File), lock->FailureReason());
    kept.Lock = std::move(lock);
    return true;
}

bool UnsavedStoreChanges::DeleteFile(KeptFile& kept)
{
    // The lock goes last, so no other session finds a file without a lock that is still in use.
    std::error_code failure;
    if (!Delete(kept.File, failure))
    {
        if (!std::exchange(m_HasToldThatAFileStays, true))
            Logger::Log::Warning("AssetRegistry: '{}' could not be deleted: {}. Its changes are in '{}'. The project "
                                 "tries again; the file can also be deleted by hand.",
                                 PathToUtf8(kept.File), FileSystem::SystemReason(failure), PathToUtf8(m_StoreFile));
        // An empty file brings no change back. This needs no right on the folder.
        std::filesystem::path extended;
        std::ofstream(FileSystem::SystemPathOf(kept.File, extended), std::ios::binary | std::ios::trunc);
        return false;
    }
    kept.Lock.reset();
    std::error_code ignored;
    (void)Delete(LockOf(kept.File), ignored);
    return true;
}

bool UnsavedStoreChanges::DeleteEarlierFiles()
{
    std::erase_if(m_Earlier, [this](KeptFile& kept) { return DeleteFile(kept); });
    return m_Earlier.empty();
}

bool UnsavedStoreChanges::TakeOver(AssetDatabase::IAssetStore& store)
{
    const std::filesystem::path folder = FolderOf(m_StoreFile);
    if (!FileSystem::IsNameTaken(folder))
        return false;

    std::vector<KeptFile> found;
    const std::vector<std::filesystem::path> files = Platform::SupportsSynchronousDirectoryWalk()
                                                         ? FileSystem::ListFilesUnder(folder)
                                                         : std::vector{m_Own.File};
    for (const std::filesystem::path& file : files)
    {
        KeptFile kept;
        kept.File = file;
        if (file.extension() != kExtension || !FileSystem::IsNameTaken(file) || !LockFile(kept))
            continue; // no file, or another program that has the project open holds the lock
        std::error_code ec;
        std::filesystem::path extended;
        kept.Written = std::filesystem::last_write_time(FileSystem::SystemPathOf(file, extended), ec);
        if (FileSystem::IsNameTaken(kept.File))
            found.push_back(std::move(kept));
        else
            (void)DeleteFile(kept); // its session deleted it in this moment
    }

    // A change joins only where the row still has the form that it changed. So the last session comes first.
    std::ranges::sort(found, std::ranges::greater{}, &KeptFile::Written);
    bool hasTaken = false;
    for (KeptFile& kept : found)
    {
        std::string error;
        if (!store.ReadUnsavedChanges(kept.File, &error))
        {
            Logger::Log::Error("AssetRegistry: the changes of an earlier session in '{}' could not be read: {}. The "
                               "file stays, and the next start of the project tries again.",
                               PathToUtf8(kept.File), error);
            continue;
        }
        Logger::Log::Info("AssetRegistry: took over the changes in '{}' that an earlier session could not save",
                          PathToUtf8(kept.File));
        hasTaken = true;
        if (kept.File != m_Own.File)
            m_Earlier.push_back(std::move(kept));
        else
            m_HasOwnFile = true;
    }
    return hasTaken;
}

bool UnsavedStoreChanges::Keep(const AssetDatabase::IAssetStore& store, std::string* outError)
{
    const uint64 revision = store.GetUnsavedRevision();
    if (m_KeptRevision == revision && FileSystem::IsNameTaken(m_Own.File))
        return true;

    // Git ignores the folder, also in a project that has .Editor under version control.
    const std::filesystem::path folder = m_Own.File.parent_path();
    const std::filesystem::path ignore = folder / ".gitignore";
    std::error_code ec;
    std::filesystem::create_directories(FileSystem::ExtendedLengthPath(folder), ec);
    if (!FileSystem::IsNameTaken(ignore) && !FileSystem::ReplaceFileContents(ignore, "*\n", outError))
        return false;
    (void)LockFile(m_Own); // no other session has this name
    m_HasOwnFile = true;
    if (!store.WriteUnsavedChanges(m_Own.File, outError))
        return false;
    m_KeptRevision = revision;
    (void)DeleteEarlierFiles(); // the own file has their changes too
    return true;
}

bool UnsavedStoreChanges::Forget()
{
    m_KeptRevision.reset();
    if (m_HasOwnFile && DeleteFile(m_Own))
        m_HasOwnFile = false;
    const bool isDone = DeleteEarlierFiles() && !m_HasOwnFile;
    if (isDone)
        m_HasToldThatAFileStays = false;
    return isDone;
}

void UnsavedStoreChanges::Release()
{
    m_Own.Lock.reset();
    m_Earlier.clear();
}

} // namespace GameEngine
