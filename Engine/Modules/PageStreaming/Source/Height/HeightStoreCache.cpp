#include "PageStreaming/Height/HeightStoreCache.h"

#include "HeightCookBands.h"
#include "PageStreaming/Height/HeightPageCooker.h"
#include "PageStreaming/Height/HeightStoreKey.h"
#include "PageStreaming/PageStore/PageStoreReader.h"

#include "FileSystem/FileSystem.h"
#include "FileSystem/ScopedFileLock.h"
#include "Logger/Logger.h"
#include "Platform/Thread.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace GameEngine::PageStreaming
{
namespace
{

constexpr const char* kStoreExtension = ".gepage";
constexpr const char* kCookLockExtension = ".cook.lock";
constexpr auto kCancelPollInterval = std::chrono::milliseconds(5);

struct CookGateKey
{
    std::string Directory;
    GUID Asset;

    bool operator==(const CookGateKey&) const = default;
};

struct CookGateEntry
{
    CookGateKey Key;
    std::weak_ptr<std::timed_mutex> Gate;
};

struct CookGateTable
{
    std::mutex Mutex;
    std::vector<CookGateEntry> Entries;
};

CookGateTable& GateTable()
{
    static CookGateTable table;
    return table;
}

std::shared_ptr<std::timed_mutex> FindOrCreateGate(const CookGateKey& key)
{
    CookGateTable& table = GateTable();
    std::lock_guard<std::mutex> lock(table.Mutex);
    std::shared_ptr<std::timed_mutex> found;
    for (std::size_t i = 0; i < table.Entries.size();)
    {
        std::shared_ptr<std::timed_mutex> live = table.Entries[i].Gate.lock();
        if (!live)
        {
            if (i + 1 < table.Entries.size())
                table.Entries[i] = std::move(table.Entries.back());
            table.Entries.pop_back();
            continue;
        }
        if (!found && table.Entries[i].Key == key)
            found = std::move(live);
        ++i;
    }
    if (found)
        return found;
    auto created = std::make_shared<std::timed_mutex>();
    table.Entries.push_back({key, created});
    return created;
}

// Holds one (normalized cache folder, asset) cook lock across HeightStoreCache instances in this
// process. Destruction unlocks m_Lock before dropping m_Gate without touching GateTable.
class CookGateGuard
{
public:
    CookGateGuard() noexcept = default;
    CookGateGuard(std::shared_ptr<std::timed_mutex> gate, std::unique_lock<std::timed_mutex> lock) noexcept
        : m_Gate(std::move(gate))
        , m_Lock(std::move(lock))
    {
    }

    CookGateGuard(const CookGateGuard&) = delete;
    CookGateGuard& operator=(const CookGateGuard&) = delete;
    CookGateGuard(CookGateGuard&&) noexcept = default;
    CookGateGuard& operator=(CookGateGuard&&) = delete;
    ~CookGateGuard() noexcept = default;

    explicit operator bool() const noexcept { return m_Lock.owns_lock(); }

private:
    // Declaration order matters: m_Lock unlocks *m_Gate before m_Gate releases the mutex.
    std::shared_ptr<std::timed_mutex> m_Gate;
    std::unique_lock<std::timed_mutex> m_Lock;
};

// The gate key of `directory`: its resolved path (PathAsOnDisk: links, "." and "..", the on-disk letter case) as
// UTF-8, with no trailing separator and no `\\?\` prefix, in lower case where a resolved path can keep the letter
// case as written (kResolvedPathLetterCase).
std::string NormalizedDirectoryKey(const std::filesystem::path& directory)
{
    const std::filesystem::path normalized = NormalizeDirectory(FileSystem::PathAsOnDisk(directory));
    std::string key = FileSystem::WithoutExtendedPrefix(PathToUtf8(normalized));
    if constexpr (kResolvedPathLetterCase == PathLetterCase::Ignored)
        key = ToLowerAscii(key);
    return key;
}

CookGateGuard AcquireCookGate(const CookGateKey& key, const std::atomic<bool>* cancel)
{
    if (Cancelled(cancel))
        return {};
    std::shared_ptr<std::timed_mutex> gate = FindOrCreateGate(key);
    std::unique_lock<std::timed_mutex> lock(*gate, std::defer_lock);
    if (cancel)
    {
        while (!lock.try_lock_for(kCancelPollInterval))
        {
            if (Cancelled(cancel))
                return {};
        }
        if (Cancelled(cancel))
            return {};
    }
    else
    {
        lock.lock();
    }
    return CookGateGuard(std::move(gate), std::move(lock));
}

std::filesystem::path CookLockFile(const std::filesystem::path& directory, const GUID& asset)
{
    return directory / (asset.ToString() + kCookLockExtension);
}

void LogWaitingForCookLock(const std::filesystem::path& lockFile)
{
    Logger::Log::Info("Terrain pages: another process is cooking this height store ({}). Waiting for it to finish.",
                      PathToUtf8(lockFile));
}

void LogCookLockUnavailable([[maybe_unused]] const std::string& reason)
{
#if !defined(__EMSCRIPTEN__)
    Logger::Log::Warning("Terrain pages: height store cook is proceeding without a cross-process lock ({}).", reason);
#endif
}

// Holds the per-asset cross-process cook lock in `directory` and leaves the sidecar on disk so
// concurrent handles lock the same file. Proceeds without it when the platform takes no locks or
// the lock file cannot be opened.
class CrossProcessCookLock
{
public:
    CrossProcessCookLock(const std::filesystem::path& directory, const GUID& asset, const std::atomic<bool>* cancel)
    {
        const std::filesystem::path lockFile = CookLockFile(directory, asset);
        if (!cancel)
        {
            m_Lock.emplace(lockFile, FileSystem::ScopedFileLock::Mode::Exclusive, /*wait=*/false);
            if (m_Lock->IsLocked())
                return;
            if (m_Lock->HeldByAnotherHolder())
            {
                LogWaitingForCookLock(lockFile);
                m_Lock.emplace(lockFile, FileSystem::ScopedFileLock::Mode::Exclusive, /*wait=*/true);
                if (m_Lock->IsLocked())
                    return;
            }
            LogCookLockUnavailable(m_Lock->FailureReason());
            m_Lock.reset();
            return;
        }
        bool loggedWait = false;
        for (;;)
        {
            if (Cancelled(cancel))
            {
                m_Cancelled = true;
                return;
            }
            m_Lock.emplace(lockFile, FileSystem::ScopedFileLock::Mode::Exclusive, /*wait=*/false);
            if (m_Lock->IsLocked())
            {
                if (Cancelled(cancel))
                {
                    m_Lock.reset();
                    m_Cancelled = true;
                }
                return;
            }
            if (!m_Lock->HeldByAnotherHolder())
            {
                LogCookLockUnavailable(m_Lock->FailureReason());
                m_Lock.reset();
                return;
            }
            if (!loggedWait)
            {
                LogWaitingForCookLock(lockFile);
                loggedWait = true;
            }
            m_Lock.reset();
            Platform::SleepPrecise(kCancelPollInterval);
        }
    }

    CrossProcessCookLock(const CrossProcessCookLock&) = delete;
    CrossProcessCookLock& operator=(const CrossProcessCookLock&) = delete;

    bool WasCancelled() const noexcept { return m_Cancelled; }

private:
    std::optional<FileSystem::ScopedFileLock> m_Lock;
    bool m_Cancelled = false;
};

// The asset's stores in the folder, under any key: <guid>-<16 hex digits>.gepage.
std::vector<std::filesystem::path> StoresOf(const std::filesystem::path& directory, const GUID& asset)
{
    const std::string prefix = asset.ToString() + "-";
    std::vector<std::filesystem::path> stores;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(directory, ec))
    {
        const std::string name = PathToUtf8(entry.path().filename());
        if (entry.path().extension() == kStoreExtension && name.starts_with(prefix))
            stores.push_back(entry.path());
    }
    return stores;
}

// A store already at `store` that opens and was cooked under `key`.
bool IsCurrentStore(const std::filesystem::path& store, uint64 key)
{
    std::error_code ec;
    if (!std::filesystem::exists(store, ec))
        return false;
    PageStoreReader reader;
    return reader.Open(store, PageFieldKind::Height).empty() && reader.Layout().Header.Key == key;
}

std::string ResolveIdentity(const std::filesystem::path& directory, const GUID& asset, const HeightCookSource& source,
                            FileSystem::FileReadQueue* reads, const std::atomic<bool>* cancel,
                            HeightCookProgress* progress, HeightSourceIdentity& out)
{
    const std::optional<HeightSourceIdentity> memo = ReadHeightSourceMemo(directory, asset, source.File);
    if (memo && memo->SamplesX == source.SamplesX && memo->SamplesZ == source.SamplesZ)
    {
        out = *memo;
        return {};
    }
    if (std::string reason = ScanHeightSource(source, reads, out, cancel, progress); !reason.empty())
        return reason;
    WriteHeightSourceMemo(directory, asset, source.File, out);
    return {};
}

} // namespace

HeightStoreCache::HeightStoreCache(std::filesystem::path directory)
    : m_Directory(std::move(directory))
{
}

HeightStoreCache::Result HeightStoreCache::Ensure(const GUID& asset, const std::filesystem::path& source, uint32 samplesX,
                                                  uint32 samplesZ, JobSystem::WorkStealingThreadPool* pool,
                                                  FileSystem::FileReadQueue* reads, const std::atomic<bool>* cancel,
                                                  HeightCookProgress* progress) const
{
    Result result;
    if (Cancelled(cancel))
    {
        result.Error = kCookCancelledError;
        return result;
    }
    HeightCookRequest request;
    if (result.Error = ResolveHeightCookSource(source, samplesX, samplesZ, request.Source); !result.Error.empty())
        return result;
    std::error_code ec;
    std::filesystem::create_directories(m_Directory, ec);
    const CookGateGuard gate = AcquireCookGate({NormalizedDirectoryKey(m_Directory), asset}, cancel);
    if (!gate)
    {
        result.Error = kCookCancelledError;
        return result;
    }
    const CrossProcessCookLock fileLock(m_Directory, asset, cancel);
    if (fileLock.WasCancelled())
    {
        result.Error = kCookCancelledError;
        return result;
    }
    if (progress)
        progress->RowsTotal.store(2ull * request.Source.SamplesZ);
    if (result.Error = ResolveIdentity(m_Directory, asset, request.Source, reads, cancel, progress, request.Identity);
        !result.Error.empty())
        return result;
    if (progress)
        progress->RowsDone.store(request.Source.SamplesZ); // identified (or remembered): the build reads it again

    request.Key = ComputeHeightStoreKey(
        {request.Identity.ContentHash, request.Source.Format, request.Source.SamplesX, request.Source.SamplesZ});
    request.Output = HeightStoreFile(m_Directory, asset, request.Key);
    result.Store = request.Output;
    if (IsCurrentStore(request.Output, request.Key))
        return result;

    FileSystem::RemoveOrphanedTemporaryFiles(m_Directory, kStoreExtension);
    for (const std::filesystem::path& store : StoresOf(m_Directory, asset))
        if (store != request.Output)
        {
            request.Previous = store;
            break;
        }
    request.Pool = pool;
    request.Reads = reads;
    request.Cancel = cancel;
    request.Progress = progress;
    const HeightCookResult cook = CookHeightPageStore(request);
    if (!cook.Error.empty())
    {
        result.Error = cook.Error;
        return result;
    }
    result.Cooked = true;
    for (const std::filesystem::path& store : StoresOf(m_Directory, asset))
        if (store != request.Output)
            std::filesystem::remove(store, ec);
    return result;
}

} // namespace GameEngine::PageStreaming
