#pragma once

#include "PageStreaming/CpuPage/CpuPageDirectory.h"
#include "PageStreaming/PageCache.h"
#include "PageStreaming/PageLoader.h"
#include "PageStreaming/PageSampleRect.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace GameEngine::FileSystem
{
class FileReadQueue;
}

namespace GameEngine::PageStreaming
{

/// The synchronous CPU fetch's share of a frame (design page-streaming D3): CPU window pages are
/// fetched on the main thread only while less than this has passed since the frame's Update began.
inline constexpr std::chrono::microseconds kCpuSyncFetchDeadline{500};

/// The clock the synchronous fetch's deadline is read from.
using PageFetchClock = std::function<std::chrono::steady_clock::time_point()>;

/// What the residency may spend, for every field of every terrain in the process together.
struct PageResidencyBudget
{
    /// The one CPU budget of loaded page bytes (design D5: 64 MiB desktop, 32 MiB Steam Deck), each
    /// page counted by its PageSource::PayloadBytes. The placeable pages, this frame's CPU window pages
    /// and the CPU pinned levels are kept past it; the least recently wanted others go first.
    uint64 CpuBytes = 64ull * 1024ull * 1024ull;
    uint32 UploadsPerFrame = 64;          ///< new cache assignments a frame, all streams together
    uint32 UploadsPerFrameTeleport = 128; ///< the same after a teleport
    uint32 LoadsInFlight = 64;            ///< page reads and evaluations outstanding, all streams together
    /// CPU window pages fetched synchronously a frame, under kCpuSyncFetchDeadline (0: none; they
    /// then load like any other page and land at a later Update).
    uint32 CpuSyncFetchPages = 0;
};

/// Where a page stands for a caller that waits for it on the CPU.
enum class PageLoadState : uint8
{
    Idle,     ///< not there, and no load of any page runs, or its stream is gone
    UnderWay, ///< its load or its next try is due, or loads of other pages run before it
    OnCpu,
    Absent, ///< the source has no such page
};

struct PageLoadProgress
{
    PageLoadState State = PageLoadState::Idle;
    /// The loads of the page that failed since it was last on the CPU.
    uint32 FailedLoads = 0;

    /// Whether the page can still come for a reader that asked for it: it is not there, its source has one, and no load
    /// of it has failed.
    bool HoldsReader() const
    {
        return FailedLoads == 0u && (State == PageLoadState::Idle || State == PageLoadState::UnderWay);
    }
};

/// The one page residency of a process: every field of every terrain streams through it under one
/// budget (design D5 and #3042). Each terrain's field is a stream with its own source; the streams
/// of one field (every terrain's height, say) share that field's physical cache (PageCache), whose
/// slots are the field's budget for the profile (design D5), whatever the number of terrains.
///
/// Each frame a stream's owner states the pages its level rule wants (Request). Update then:
/// - drains the loads that finished (a failed read is logged once with its reason and retried with
///   a backoff; a page absent from its source is fetched again only when a change of one of its
///   planes' PageStoreAccess can have made it readable: a Commit that names it, or a whole store);
/// - orders every stream's wanted pages in one order, pinned first, then nearest, then coarsest, then
///   by stream id and page (equal inputs give equal pages, whatever order the streams were configured in),
///   and keeps of each field only as many as its cache has slots (what it can place), so the
///   terrains of a field divide its slots by that order;
/// - starts loads up to the loads-in-flight budget: the fields that want loads divide the loads the CPU
///   pages do not hold, and each starts up to its share first; then the rest, in the same order. Each
///   field reloads its refreshed pages (Refresh) before its wanted pages, which it loads in the one order:
///   a pinned page goes first inside its own field's share, not before another field's share;
/// - gives the per-frame upload cap to the placeable loaded pages in that order;
/// - trims the CPU pages to their budget (the larger of PageResidencyBudget::CpuBytes and the
///   placeable pages' bytes), least recently wanted first, never a placeable page. The trim runs only
///   when there is a page to drop, so it is an event, not a per-frame cost.
/// - fetches the pages a stream's CPU readers keep (RequestCpu, design D3): the top page
///   synchronously when it is missing, so every walk down the pyramid ends on a page from the
///   first Update on; then the missing CPU window pages of the streams with one face synchronously,
///   nearest first and in turn across streams in stream id order, under the budget's page cap: the first while less
///   than kCpuSyncFetchDeadline has passed since the Update began, each later one only when the time
///   passed plus the last fetch's cost is under it (the clock is read before each fetch, so a fetch
///   that costs more than the last can still end past the deadline); the other CPU window pages
///   (every window page of a stream over faces, whose page bodies wait for them), then the pages of
///   RequestCpuOnWorkers, then the CPU pinned levels' pages coarsest first, load like the wanted pages
///   with at most a quarter of the loads in flight, so the CPU never holds most of the queue the drawn
///   pages wait on.
/// A page is fetched once for both sides: its bytes stay on the CPU past its upload, for the CPU
/// readers (CpuPages) and for a later upload of the same page, until the trim drops them; a stream
/// over planes keeps them only until their upload. Every count it reports is edge-triggered, and a
/// parked camera allocates nothing and, once its pages are resident and settled, walks no page.
///
/// Main-thread only, except the load completions, which arrive on job threads and are queued under
/// a lock until the next Update.
class PageResidencyManager
{
public:
    /// `reads`: the file read queue whose pool runs the loads (PageFetcher), or null for inline loads.
    PageResidencyManager(FileSystem::FileReadQueue* reads, const PageResidencyBudget& budget,
                         PageFetchClock clock = &std::chrono::steady_clock::now);
    ~PageResidencyManager();

    PageResidencyManager(const PageResidencyManager&) = delete;
    PageResidencyManager& operator=(const PageResidencyManager&) = delete;

    /// Starts (or restarts, emptying it) field `field`'s physical cache of `slotCount` slots, the renderer's frames
    /// in flight and the arrival fade window. Its streams keep their loaded pages. A restart also empties the field's
    /// arrival window (PageCache::Arrivals) and OpenWaits: each wanted page waits again from the next Update.
    void ConfigureField(uint32 field, uint32 slotCount, uint32 framesInFlight, float32 fadeSeconds);

    /// Starts (or restarts, dropping its pages) stream `stream` over `source` (its planes on one
    /// lattice), its pages held in field `field`'s cache (configured first). A restart cancels the
    /// old source's outstanding loads; their samples never land.
    void Configure(uint32 stream, uint32 field, PageSource source);

    /// Ends stream `stream`, releases its pages from its field's cache and cancels its outstanding
    /// loads. They still count against the loads-in-flight budget until they resolve.
    void Forget(uint32 stream);

    /// The pages stream `stream` wants this frame (closed under parents: the level rule's set).
    void Request(uint32 stream, std::span<const PageWant> wanted);

    /// Keeps level `firstPinnedLevel` and coarser for stream `stream`'s CPU readers until the next Configure,
    /// and `windowPages` (nearest first; a repeated page keeps its first place) until the next Update.
    /// A stream over planes has no CPU readers: the call asserts and does nothing. A stream over six
    /// faces (a planet) pins no level (`firstPinnedLevel` past its coarsest). The first call builds the
    /// stream's CPU directory (CpuPages): an entry only for a page the CPU holds or knows is absent.
    void RequestCpu(uint32 stream, uint32 firstPinnedLevel, std::span<const PageAddress> windowPages);
    /// Adds `pages` to stream `stream`'s CPU window of this frame, after the pages of its RequestCpu. They load on
    /// workers only: for a reader that waits for them, so that the frame does not.
    void RequestCpuOnWorkers(uint32 stream, std::span<const PageAddress> pages);

    /// Fetches page `address` of stream `stream` now, on the calling thread, when it is not on the
    /// CPU, not in flight and not waiting for a retry: a reader that cannot wait for an Update (a
    /// pick) pays one page's read and decode. Returns whether the page is then on the CPU. Main
    /// thread, between Updates.
    bool FetchCpuPage(uint32 stream, const PageAddress& address);

    /// Stream `stream`'s pages over level-0 samples `level0Rect` of face `face` changed in place (the owner applies it
    /// at upload). Each resident page of that face that reads the rect (at GeneratedPagePlanes::MarginSamples, else the
    /// apron) reloads before its field's wanted loads; its slot keeps the old content until PageCache::Rewrite.
    void Refresh(uint32 stream, uint8 face, const PageSampleRect& level0Rect);
    /// Stream `stream`, over planes, reads the planes of `source` from now on: another plane set on the same
    /// lattice. Its resident pages keep their slots and their old content until each reloads with the new
    /// planes and is rewritten (Refresh). The loads of the old planes never land.
    void ChangePlanes(uint32 stream, PageSource source);
    /// Stream `stream`, over generated planes, reads `source` from now on: the planes of the same lattice
    /// made from other inputs. The old source's loads never land. The resident pages keep their slots and
    /// content: the owner Refreshes the samples the new inputs changed.
    void ChangeGeneratedPlanes(uint32 stream, PageSource source);
    /// True while a resident page of stream `stream` waits for its rewrite (Refresh, ChangePlanes).
    bool Refreshing(uint32 stream) const;

    /// One frame for every stream. `teleport` raises the upload cap for the frames after a jump.
    void Update(uint64 frameIndex, float32 deltaSeconds, bool teleport);

    /// Field `field`'s physical cache: every stream's assignments, uploads and transitions this
    /// frame, each page tagged with its stream, and the field's page pool counts (PageCache::Counts).
    /// The field must be configured (ConfigureField); a reader that can run before that uses FindFieldCache.
    const PageCache& FieldCache(uint32 field) const;
    /// Field `field`'s physical cache, or null before ConfigureField(field).
    const PageCache* FindFieldCache(uint32 field) const;
    /// The wanted pages of field `field`'s streams that have no slot after the last Update, and the oldest of their
    /// waits. Computed on each call: read it as FieldCache, on the thread that calls Update.
    PageOpenWaits OpenWaits(uint32 field) const;
    /// Records each wanted page's wait for a slot (OpenWaits, PageCache::Arrivals) while `record` is true. Off by
    /// default: a game that reads no wait pays for none. On empties each field's window; each wanted page with no slot
    /// waits from the next Update (a lower bound for one wanted before). Off drops the waits; the windows stay.
    void RecordWaits(bool record);
    bool RecordsWaits() const { return m_RecordWaits; }
    /// The first Update that recorded waits since RecordWaits(true); none while off or before that Update.
    std::optional<uint64> WaitsRecordedSince() const { return m_WaitsRecordedSince; }
    /// The loaded bytes of a page of stream `stream` on the CPU (its source's PayloadBytes; a height
    /// page's heights through HeightSamples), or null.
    const std::vector<uint8>* Bytes(uint32 stream, const PageAddress& address) const;
    /// Stream `stream`'s CPU page directory, the one way a CPU reader looks a page up (empty when
    /// the stream is not configured or its source has no levels). Call RequestCpu first: a read
    /// before the stream's first RequestCpu asserts, and gets an empty directory without asserts.
    CpuPageDirectory CpuPages(uint32 stream) const;
    /// The pages of RequestCpu that the last Update kept for stream `stream`, each once, nearest first (empty
    /// when the stream is not configured). Not the pages of RequestCpuOnWorkers. Valid until the next Update.
    std::span<const PageAddress> CpuWindow(uint32 stream) const;

    /// Where the load of page `address` of stream `stream` stands, for a caller that waits for a page that CpuPages
    /// calls Missing.
    PageLoadProgress LoadProgress(uint32 stream, const PageAddress& address) const;

    uint32 LoadsStartedThisFrame() const { return m_LoadsStarted; }
    /// The pages stream `stream`'s loads have made since its Configure: every finished load that returned
    /// bytes, landed or dropped (a fill costs its time either way). Monotonic; 0 for a stream not configured.
    uint64 PagesProduced(uint32 stream) const;
    /// Pages the last Update's passes walked, its field caches' included (get_terrain_stats).
    uint32 PageVisitsThisFrame() const { return m_Visits; }
    uint64 CpuBytes() const { return m_CpuBytes; }

private:
    struct LoadedPage
    {
        std::shared_ptr<const std::vector<uint8>> Bytes;
        uint64 LastWantedFrame = 0;
    };

    // A page whose load failed: when it may be tried again.
    struct LoadFailure
    {
        uint64 RetryAtFrame = 0;
        uint32 Attempts = 0;
    };

    // A wanted page's wait for a slot in its field's pool: the frame and the clock reading it began at.
    struct PageWait
    {
        PageAddress Address;
        bool Waiting = false; // false while the page holds a slot
        uint64 SinceFrame = 0;
        std::chrono::steady_clock::time_point Since;
        uint64 Rebuild = 0; // the last candidate rebuild that found the page wanted
    };

    struct Stream
    {
        PageSource Source;
        uint32 Field = 0;
        uint32 TopLevel = 0;
        uint32 PageBytes = 0; // every loaded page's bytes: the source's PayloadBytes
        uint64 Epoch = 0; // bumps on Configure, so a restarted stream ignores its old loads
        uint64 SourceVersion = 0; // the planes' Version sum at which its Absent pages were read
        std::vector<uint64> PlaneVersions; // each plane's Version that its Absent pages caught up with
        std::shared_ptr<std::atomic<bool>> Cancel = std::make_shared<std::atomic<bool>>(false);
        std::vector<PageWant> Wanted;
        bool WantedChanged = true;
        std::vector<PageWant> Placeable; // the wanted pages its field's cache can hold, in priority order
        // About the CPU budget's pages (a thousand height pages at 64 MiB), or the placeable pages when
        // they are more: an insert moves about that many entries and allocates nothing once the map has grown.
        FlatMap<PageAddress, LoadedPage> Loaded;
        FlatSet<PageAddress> InFlight; // at most PageResidencyBudget::LoadsInFlight pages
        // The in-flight pages that a commit wrote after their load began: their outcome is dropped.
        FlatSet<PageAddress> OutdatedLoads;
        std::unordered_set<PageAddress, PageAddressHash> Absent;
        // Resident pages to load and rewrite (Refresh), each with the union of the level-0 rects
        // refreshed under it since its last rewrite.
        FlatMap<PageAddress, PageSampleRect> Stale;
        std::unordered_map<PageAddress, LoadFailure, PageAddressHash> Failures;
        uint32 CpuPinnedLevel = ~0u;               // the CPU keeps every page of this level and coarser
        std::vector<PageAddress> CpuWindow;        // this frame's CPU window pages, nearest first
        std::size_t CpuWindowSyncPages = 0;        // the first pages of CpuWindow, which the main thread may read
        std::vector<PageAddress> KeptCpuWindow;    // the pages of RequestCpu the last Update kept
        std::vector<PageAddress> CpuPinnedPending; // CPU pinned pages not loaded yet, coarsest first
        // The CpuPageDirectory's entries: the Loaded and Absent pages. BuildCpuDirectory enters them at
        // the first RequestCpu and sets HasCpuDirectory; SetCpuEntry then follows Loaded and Absent.
        CpuPageEntries CpuDirectory;
        bool HasCpuDirectory = false;
        // The directory's change record: a ring of the latest pages SetCpuEntry wrote, change number
        // n at CpuChanges[n % CpuChanges.size()], sized once by Configure and never reallocated while
        // the stream lives, so a held directory reads it after any later change.
        std::vector<PageAddress> CpuChanges;
        uint64 CpuChangeCount = 0; // the number of the next change
        uint64 PagesProduced = 0;  // PagesProduced()
        std::vector<PageWait> Waits; // every wanted page's wait, sorted by address (RestartWaits)
    };

    // A wanted page of some stream, in the one order across streams.
    struct Candidate
    {
        uint32 Stream = 0;
        PageWant Want;
    };

    // Clears the absent pages that a change of a plane's Version can have made readable
    // (PageStoreAccess::ReadableSince).
    void RetryAbsentPages();
    // Drops the bytes of the plane streams' pages the last Update uploaded; then lists this Update's.
    void DropUploadedPlaneBytes();
    void ListUploadedPlanePages();
    void DrainCompletions(uint64 frameIndex);
    void Land(Stream& stream, uint64 frameIndex, PageFetchOutcome& outcome);
    static CpuPageDirectory DirectoryOf(const Stream& stream);
    static void SetCpuEntry(Stream& stream, const PageAddress& address, CpuPageEntry entry);
    // Enters the stream's loaded and absent pages in its CPU directory.
    static void BuildCpuDirectory(Stream& stream);
    bool NeedsLoad(const Stream& stream, const PageAddress& address, uint64 frameIndex) const;
    void FetchNow(Stream& stream, uint64 frameIndex, const PageAddress& address);
    void FetchCpuNow(uint64 frameIndex, std::chrono::steady_clock::time_point start);
    void StartCpuWindowLoads(uint64 frameIndex);
    void StartCpuPinnedLoads(uint64 frameIndex);
    // Starts the loads that `pages` of `stream` need. False when the CPU's share of the loads is in flight.
    bool StartCpuLoads(uint32 streamId, Stream& stream, std::span<const PageAddress> pages, uint64 frameIndex);
    // Leaves each page of `window` once, at its first place.
    void DropRepeatedWindowPages(std::vector<PageAddress>& window);
    void RebuildCandidates(uint64 lastFrame);
    // Keeps the wait of each page `stream` still wants and adds one for each newly wanted page, waiting from this
    // Update when it has no slot. A page it does not want has no wait. CountArrivals ends and restarts kept waits.
    void RestartWaits(Stream& stream);
    // Adds an arrival to `cache` for each waiting page it gave a slot this frame; a wanted page that lost its slot
    // waits again from this Update.
    void CountArrivals(PageCache& cache);
    // The first Update since RecordWaits(true): each wanted page with no slot waits from this frame.
    void StartWaits();
    // The wait of page `address` in `waits` (sorted by address), or null.
    static PageWait* FindWait(std::vector<PageWait>& waits, const PageAddress& address);
    void StartLoads(uint64 frameIndex);
    // Marks each field with a refreshed page that is neither loaded nor in flight (FieldLoads::RefreshedPageWaits).
    void FindFieldsWaitingForReloads();
    // Marks each field with a wanted page that needs a load now (FieldLoads::WantedPageWaits). With fewer than three
    // fields that may want loads, it marks each field that has candidates, without the walk.
    void FindFieldsWaitingForLoads(uint64 frameIndex);
    // Divides the loads in flight that the CPU pages do not hold among the fields that want loads (FieldLoads::Share).
    // False when no field has a share: fewer than two fields want loads, or fewer loads than fields.
    bool ShareLoads();
    // Starts the refreshed pages' reloads, each field's up to its share when `withinShares`. False when the budget is
    // spent.
    bool StartStaleReloads(bool withinShares);
    // Starts the wanted pages' loads in the one order, each field's up to its share when `withinShares`.
    void StartWantedLoads(uint64 frameIndex, bool withinShares);
    // True when wanted page `want` of `stream` has no bytes and no slot and may load now; else notes a retry's frame.
    bool WantedPageNeedsLoad(const Stream& stream, const PageWant& want, uint64 frameIndex);
    void StartLoad(uint32 streamId, Stream& stream, const PageAddress& address, bool cpu);
    // True when field `field`'s placeable pages loaded or changed residency since its cache's last
    // Update, or that Update left one without a slot: its cache then updates, else it ticks.
    bool FieldChanged(uint32 field, const PageCache& cache) const;
    void AssignLoaded(uint64 frameIndex, float32 deltaSeconds, bool teleport);
    // Gathers field `field`'s loaded or resident placeable pages (m_LoadedPlaceable) and counts in `cache` its wanted
    // pages that do not reach it: over-asked, not loaded, or with no load started (PageWentWithout).
    void GatherLoadedPlaceable(uint32 field, PageCache& cache, uint64 frameIndex);
    void RewriteRefreshed(uint32 field, PageCache& cache);
    void ReplaceSource(Stream& stream, PageSource source);
    // Marks to reload and rewrite (Refresh, ChangePlanes) each resident page of `stream` that reads
    // `level0Rect`, of face `face` only when set.
    void MarkStale(uint32 streamId, Stream& stream, std::optional<uint8> face, const PageSampleRect& level0Rect);
    // Marks to reload and rewrite each resident page of `stream` in m_CommittedPages.
    void MarkCommittedPagesStale(uint32 streamId, Stream& stream);
    // Fetches again each page of `stream` in m_CommittedPages that is not resident and was read before
    // the commit: a load in flight is dropped as it ends, a loaded page now.
    void DropOutdatedLoads(uint32 streamId, Stream& stream);
    void TrimCpuPages(uint64 frameIndex);
    // Configured stream `id`: a stream the caller knows is configured.
    Stream& StreamAt(uint32 id);

    PageResidencyBudget m_Budget;
    PageFetchClock m_Clock;
    // In stream id order, so every walk of the streams takes them in one order. A Stream lives on the heap:
    // a CpuPageDirectory points at its stream's CpuDirectory and CpuChangeCount.
    FlatMap<uint32, std::unique_ptr<Stream>> m_Streams;
    std::unordered_map<uint32, PageCache> m_Fields;
    std::vector<PageWant> m_Stamped; // the request being compared, its pages tagged (reused)
    PageFetcher m_Fetcher;
    std::vector<FinishedPageFetch> m_Drained; // reused each frame
    std::vector<Candidate> m_Candidates;   // every stream's placeable pages, in the one order
    FlatMap<uint32, uint32> m_Allowance;   // per field: assignments its cache may make this frame
    FlatMap<uint32, uint32> m_FieldPlaced; // per field: pages placed while rebuilding the order
    FlatMap<uint32, uint32> m_FieldWanted; // per field: its streams' wanted pages at the last rebuild
    // A field's part of the loads in flight (StartLoads).
    struct FieldLoads
    {
        uint32 InFlight = 0; // its streams' loads in flight, the CPU pages' apart
        uint32 Share = 0;    // this Update: the loads in flight it may hold before the other fields' loads
        // At the last candidate pass, a wanted page of it may need a load: found by the walk with three or more
        // fields that may want loads, else the field has candidates.
        bool WantedPageWaits = false;
        bool RefreshedPageWaits = false; // this Update: a refreshed page of it is neither loaded nor in flight
        bool LoadStarted = false;     // a load of it started since AssignLoaded last counted its withheld pages
    };
    FlatMap<uint32, FieldLoads> m_FieldLoads; // per configured field
    std::vector<PageWant> m_LoadedPlaceable;        // reused per field each frame
    // A loaded page the trim may drop, least recently wanted first.
    struct TrimCandidate
    {
        uint64 LastWantedFrame = 0;
        uint32 Stream = 0;
        PageAddress Address;
    };
    // Least recently wanted first; equally recent pages by stream, then by page.
    static bool TrimsBefore(const TrimCandidate& a, const TrimCandidate& b);

    std::vector<TrimCandidate> m_TrimOrder;                 // reused by the trim
    std::vector<CachedPage> m_UploadedPlanePages;           // the plane streams' uploads of the last Update
    std::vector<PageAddress> m_CommittedPages;              // reused by RetryAbsentPages
    std::vector<std::pair<uint64, uint32>> m_CpuOrder;      // reused by DropRepeatedWindowPages: (page key, place)
    std::vector<uint32> m_CpuFirst;                         // reused by DropRepeatedWindowPages: the first places
    bool m_CandidatesStale = false; // a stream was forgotten or restarted
    bool m_LoadsChanged = true;     // the candidate pass of StartLoads can start a load
    uint64 m_NextRetryFrame = ~0ull; // the first frame a failed candidate may load again
    FlatSet<uint32> m_ChangedFields; // fields whose placeable pages loaded or changed
    uint32 m_Visits = 0;
    uint64 m_CpuBytes = 0;
    uint64 m_FrameIndex = 0; // the last Update's frame
    std::chrono::steady_clock::time_point m_FrameStart; // the clock at the last Update's start
    std::vector<PageWait> m_Waits;                      // reused by RestartWaits to merge in the new waits
    std::vector<PageWait> m_NewWaits;                   // reused by RestartWaits: the waits of newly wanted pages
    uint64 m_Rebuilds = 0;                              // the passes that found the wanted pages (RestartWaits)
    bool m_RecordWaits = false;                         // RecordWaits
    bool m_StartWaits = false;                          // RecordWaits(true) ran since the last Update
    std::optional<uint64> m_WaitsRecordedSince;         // the first Update since RecordWaits(true)
    uint32 m_InFlightCount = 0;
    uint32 m_CpuInFlightCount = 0; // the loads in flight started for the CPU pages
    uint32 m_LoadsStarted = 0;
    uint64 m_NextEpoch = 1;
};

} // namespace GameEngine::PageStreaming
