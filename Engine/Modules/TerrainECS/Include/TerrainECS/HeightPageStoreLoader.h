#pragma once

#include "AssetCore/GUID.h"
#include "JobSystem/TaskHandle.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace JobSystem
{
class JobChannel;
}

namespace GameEngine::PageStreaming
{
class PageStoreReader;
struct HeightCookProgress;
}

namespace GameEngine::TerrainECS
{

/// Where a process finds the cooked height stores of its heightmaps.
struct HeightPageStoreLocation
{
    /// The editor's cache (<project>/.Cache/TerrainPages): a missing store is cooked there, in the
    /// background. Empty when the process does not cook (the Player, or no project workspace).
    std::filesystem::path CacheDirectory;
    /// The packaged terrain containers (<content>/Cooked/Terrain/<guid>.geterrain) the Player
    /// reads. Empty in the editor.
    std::filesystem::path PackagedDirectory;
};

/// The open height store of each heightmap a paged terrain asks for. In the editor a missing store
/// is cooked by a job on the engine pool's blocking threads (logged at its start and its end with the
/// size and the time); until it is open, Store answers null and the terrain keeps its texture. In the
/// Player the packaged container is opened once. A heightmap whose cook failed, or without a container, pages its
/// decoded samples for the session. Main thread, except the cook jobs, which hand their store over under a lock.
class HeightPageStoreLoader
{
public:
    HeightPageStoreLoader();
    ~HeightPageStoreLoader();

    HeightPageStoreLoader(const HeightPageStoreLoader&) = delete;
    HeightPageStoreLoader& operator=(const HeightPageStoreLoader&) = delete;

    /// Sets where stores are found or cooked. Cancels the cooks in progress and forgets every store.
    void SetLocation(HeightPageStoreLocation location);
    const HeightPageStoreLocation& Location() const { return m_Location; }

    /// The open store of heightmap `asset` at content version `contentVersion`, or null while it
    /// cooks or when it has none. Starts the cook on the first ask in the editor, named for
    /// `terrain` (the asking terrain entity's name) in CookStatuses.
    std::shared_ptr<const PageStreaming::PageStoreReader> Store(const GUID& asset, uint64 contentVersion,
                                                                std::string_view terrain);

    /// True when heightmap `asset`, asked for through Store, opens no store this session: a format the
    /// loader does not cook (a PNG), a cook that failed, no packaged container, or no location. Its terrain then
    /// pages its decoded samples.
    bool NeverOpensStore(const GUID& asset) const;

    /// True while a job cooks the store of heightmap `asset`, or waits to do so.
    bool IsCooking(const GUID& asset) const;

    /// A cook in progress: the terrain that asked for it and the share of its source rows read
    /// (0 to 1; each row is read twice, HeightCookProgress).
    struct CookStatus
    {
        std::string Terrain;
        float32 Fraction = 0.0f;
    };

    /// The cooks in progress into `out` (cleared first), by terrain name. Empty in the Player.
    void CookStatuses(std::vector<CookStatus>& out) const;

    /// What a cook job hands to the main thread: its open store, or a null reader when the cook failed.
    struct Cooked
    {
        GUID Asset;
        uint64 ContentVersion = 0;
        std::shared_ptr<const PageStreaming::PageStoreReader> Reader;
    };

private:
    struct Entry
    {
        uint64 ContentVersion = 0;
        std::string Terrain; ///< the terrain that asked first, for CookStatuses
        // The rows the cook job has read.
        std::shared_ptr<PageStreaming::HeightCookProgress> Progress;
        std::shared_ptr<const PageStreaming::PageStoreReader> Reader;
        std::shared_ptr<std::atomic<bool>> Cancel = std::make_shared<std::atomic<bool>>(false);
        // The cook job; done when it ends, whatever the outcome, or when it was cancelled before it started.
        JobSystem::TaskHandle Cook;
        bool Failed = false;
    };

    void StartCook(const GUID& asset, Entry& entry);
    // Cancels the cook of `entry` and waits until it has ended. Main thread only.
    static void StopCook(Entry& entry);
    void OpenPackaged(const GUID& asset, Entry& entry) const;
    void StopCooks();
    void AdoptCooked();

    HeightPageStoreLocation m_Location;
    FlatMap<GUID, Entry> m_Entries;
    // HeightStoreCache::Ensure blocks until its cook is done and waits on the jobs it fans onto the pool,
    // so a cook runs on the pool's blocking threads, never on a compute worker. Made at the first cook.
    std::unique_ptr<JobSystem::JobChannel> m_CookChannel;

    // Handed over by the cook jobs.
    std::shared_ptr<std::mutex> m_CookedMutex = std::make_shared<std::mutex>();
    std::shared_ptr<std::vector<Cooked>> m_Cooked = std::make_shared<std::vector<Cooked>>();
};

} // namespace GameEngine::TerrainECS
