#pragma once

#include "AssetCore/AssetReloadInvalidator.h"
#include "AssetCore/GUID.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <vector>

namespace GameEngine
{
class Asset;
class AssetEventDispatcher;
struct AssetLoadHandle;
} // namespace GameEngine

namespace GameEngine::Ocean
{

/// How OceanAssetCache takes the data of one kind of asset: `kType` (the asset type), `kNoun` (the log's name for
/// it), `kResidency` (how the cache's loads keep the asset in memory) and `Take` (the data of a loaded asset of that
/// type). OceanAssetCache.cpp defines it for each kind it serves: a data asset (DataAsset<TData>), the CPU copy of a
/// texture and the wave spectrum. The last two are made from the asset once per load.
template <typename TData>
struct OceanAssetKind;

/// How long an OceanAssetCache of a transient kind keeps an asset that no Find or Keep asks for, on the clock of the
/// time steps given to TakeChanges. An ocean at the edge of its active set does not read the same file again each
/// update.
inline constexpr std::chrono::milliseconds kAssetReleaseHoldMilliseconds{500};

/// The data of the ocean's assets of one kind, by asset id; the asset manager holds the assets. Find requests an asset
/// once and never waits for it; after a failed load, only a change of that id makes Find request it again. The event
/// handler only queues the id; TakeChanges marks the entry on the owner's thread. For a kind with transient residency,
/// TakeChanges also releases each asset that no Find or Keep asked for during kAssetReleaseHoldMilliseconds.
/// Only code inside the engine library can use the class: its members are in OceanAssetCache.cpp, and the engine
/// library exports no member of a class template.
template <typename TData>
class OceanAssetCache
{
  public:
    OceanAssetCache();
    ~OceanAssetCache();
    OceanAssetCache(const OceanAssetCache&) = delete;
    OceanAssetCache& operator=(const OceanAssetCache&) = delete;

    /// Listens for the asset system's reports of a change of an asset of this type. Without it, the
    /// cache keeps the data of the first load.
    void Subscribe(AssetEventDispatcher& dispatcher);

    /// Releases the entries unused for longer than the hold (transient kinds), marks the entries that the asset system
    /// reported changed since the last call, and takes the loads that ended. Call it once each update, before Find.
    /// deltaSeconds is the update's time step; a step that is not positive does not move the hold clock.
    void TakeChanges(float32 deltaSeconds);

    /// The data of the asset `guid`; null for a null id, while the asset loads, after a failed load and for an asset
    /// of another type. While a changed asset loads again, the last data stays.
    std::shared_ptr<const TData> Find(const GUID& guid);

    /// Asks for the asset `guid` as Find does, so that the hold keeps its entry, with no request, no load and no change
    /// taken: for an asset that a switched-off component names. Returns the data that the cache holds for `guid`, or
    /// null. An id that the cache does not hold stays absent.
    std::shared_ptr<const TData> Keep(const GUID& guid);

    /// The number of asset requests since the last call. Each request can make the asset manager read
    /// the file; a steady update makes none.
    uint32 TakeRequestCount();

    /// The number of times TakeChanges locked the change queue since the last call. An update with no
    /// reported change locks nothing.
    uint32 TakeChangeLockCount();

    /// The number of requested loads that the cache has not taken yet.
    uint32 GetLoadsInFlight() const { return m_LoadsInFlight; }

    /// True while the cache holds an entry that TakeChanges can release: an entry of a kind with transient residency.
    bool HoldsReleasableEntries() const;

  private:
    struct Entry
    {
        std::unique_ptr<AssetLoadHandle> Pending;
        std::shared_ptr<const TData> Data;
        bool Failed = false;
        // The asset system reported a change that Find has not handled yet.
        bool Changed = false;
        // Find or Keep asked for the asset since the last TakeChanges.
        bool Asked = false;
        // The hold clock at the first TakeChanges after the last Find or Keep of the asset.
        std::chrono::duration<float64> LastAsked{};
    };
    // Ids from the asset system's events. The handlers hold the queue and not the cache, so an event
    // after the cache is destroyed is safe.
    struct ChangeQueue
    {
        std::mutex Mutex;
        std::vector<GUID> Ids;
        // The number of queued ids. TakeChanges reads it before it locks, so an update with no change takes no lock.
        std::atomic<uint32> Count{0};
    };

    void ReleaseUnasked(float32 deltaSeconds);
    void Request(const GUID& guid, Entry& entry);
    void TakeResident(const GUID& guid, Entry& entry);
    void TakeFinishedLoad(const GUID& guid, Entry& entry);
    void Take(const GUID& guid, Entry& entry, const SharedPtr<Asset>& asset);

    FlatMap<GUID, Entry> m_Entries;
    std::shared_ptr<ChangeQueue> m_Changes = std::make_shared<ChangeQueue>();
    AssetReloadInvalidator m_ChangeNotice;
    // The ids that ReleaseUnasked takes out of the cache; kept to reuse its memory.
    std::vector<GUID> m_Unasked;
    // The sum of the time steps given to TakeChanges.
    std::chrono::duration<float64> m_HoldClock{};
    uint32 m_Requests = 0;
    uint32 m_ChangeLocks = 0;
    uint32 m_LoadsInFlight = 0;
};

} // namespace GameEngine::Ocean
