#include "PageStreaming/PageResidency.h"

#include "PageStreaming/Height/HeightPageLayer.h"

#include "PageStreaming/GeneratedHeightPageProvider.h"
#include "PageStreaming/PageLoader.h"
#include "PageStreaming/PageStore/PageStoreAccess.h"
#include "PageStreaming/PageStore/PageStoreReader.h"

#include "Logger/Logger.h"

#include <algorithm>
#include <cassert>
#include <iterator>
#include <limits>

namespace GameEngine::PageStreaming
{
namespace
{

// The changes a stream's CPU page directory records (48 KB of addresses): many frames of landings
// for a reader that reads the record every frame.
constexpr std::size_t kCpuChangeRecordLength = 4096;

// `value` limited to the range of a uint32.
uint32 ClampToUint32(int64 value)
{
    return static_cast<uint32>(std::clamp<int64>(value, 0, std::numeric_limits<uint32>::max()));
}

// The level-0 samples page `page` owns, clamped to `level0`.
PageSampleRect PageOwnedLevel0Rect(const PageAddress& page, const PageStoreLevel& level0)
{
    const uint64 firstX = (uint64{page.X} * kPageOwnedSamples) << page.Level;
    const uint64 firstZ = (uint64{page.Z} * kPageOwnedSamples) << page.Level;
    const uint64 lastX = ((uint64{page.X + 1u} * kPageOwnedSamples) << page.Level) - 1u;
    const uint64 lastZ = ((uint64{page.Z + 1u} * kPageOwnedSamples) << page.Level) - 1u;
    return PageSampleRect{static_cast<uint32>(std::min<uint64>(firstX, level0.SamplesX - 1u)),
                          static_cast<uint32>(std::min<uint64>(firstZ, level0.SamplesZ - 1u)),
                          static_cast<uint32>(std::min<uint64>(lastX, level0.SamplesX - 1u)),
                          static_cast<uint32>(std::min<uint64>(lastZ, level0.SamplesZ - 1u))};
}

std::span<const PageStoreLevel> LevelsOf(const PageSource& source)
{
    if (source.Store)
        return source.Store->Layout().Levels;
    if (!source.Planes.empty())
        return source.Planes.front()->Levels();
    if (source.GeneratedPlanes)
        return source.GeneratedPlanes->Levels;
    if (source.Generated)
        return source.Generated->Levels();
    return {};
}

// True when every plane of `source` has the faces and the levels of its first plane.
[[maybe_unused]] bool PlanesShareLattice(const PageSource& source)
{
    for (const std::shared_ptr<const PageStoreAccess>& plane : source.Planes)
    {
        const std::span<const PageStoreLevel> own = plane->Levels();
        const std::span<const PageStoreLevel> first = source.Planes.front()->Levels();
        if (plane->FaceCount() != source.Planes.front()->FaceCount() || own.size() != first.size())
            return false;
        for (std::size_t level = 0; level < own.size(); ++level)
            if (own[level].SamplesX != first[level].SamplesX || own[level].SamplesZ != first[level].SamplesZ)
                return false;
    }
    return true;
}

uint32 FaceCountOf(const PageSource& source)
{
    if (source.Store)
        return source.Store->Layout().Header.FaceCount;
    if (!source.Planes.empty())
        return source.Planes.front()->FaceCount();
    if (source.GeneratedPlanes)
        return source.GeneratedPlanes->FaceCount;
    return source.Generated ? source.Generated->FaceCount() : 1u;
}

uint32 TopLevelOf(const PageSource& source)
{
    const std::span<const PageStoreLevel> levels = LevelsOf(source);
    return levels.empty() ? 0u : static_cast<uint32>(levels.size()) - 1u;
}

// True when `address` names a page of `source`'s pyramid.
bool PageInPyramid(const PageSource& source, const PageAddress& address)
{
    const std::span<const PageStoreLevel> levels = LevelsOf(source);
    return address.Face < FaceCountOf(source) && address.Level < levels.size() &&
           address.X < levels[address.Level].PagesX && address.Z < levels[address.Level].PagesZ;
}

// A page's sort key in its stream: face, level, column and row, so equal pages sort together.
uint64 PageKey(const PageAddress& address)
{
    return (static_cast<uint64>(address.Face) << 56) | (static_cast<uint64>(address.Level) << 48) |
           (static_cast<uint64>(address.X) << 24) | static_cast<uint64>(address.Z);
}

// The one order of wanted pages: pinned first, then nearest, then coarsest (a parent's footprint
// holds its child's, so it is never farther, and the level breaks the tie). Pages equal in the three
// go by stream, then by page, so the walk order of the streams never decides.
bool LoadsBefore(const PageWant& a, const PageWant& b)
{
    if (a.Pinned != b.Pinned)
        return a.Pinned;
    if (a.Distance != b.Distance)
        return a.Distance < b.Distance;
    if (a.Address.Level != b.Address.Level)
        return a.Address.Level > b.Address.Level;
    if (a.Stream != b.Stream)
        return a.Stream < b.Stream;
    return a.Address < b.Address;
}

} // namespace

PageResidencyManager::PageResidencyManager(FileSystem::FileReadQueue* reads, const PageResidencyBudget& budget,
                                           PageFetchClock clock)
    : m_Budget(budget)
    , m_Clock(std::move(clock))
    , m_Fetcher(reads, budget.LoadsInFlight)
{
    m_Drained.reserve(budget.LoadsInFlight); // every load in flight can end between two Updates
}

PageResidencyManager::~PageResidencyManager()
{
    for (auto& [id, state] : m_Streams)
        state->Cancel->store(true);
}

void PageResidencyManager::ConfigureField(uint32 field, uint32 slotCount, uint32 framesInFlight, float32 fadeSeconds)
{
    m_Fields[field].Configure(slotCount, framesInFlight, fadeSeconds);
    m_FieldLoads.GetOrInsert(field); // a restart keeps its loads in flight: they end as the others do
    // An empty pool with an empty window: each page its streams want waits again from the next rebuild.
    for (auto& [id, state] : m_Streams)
        if (state->Field == field)
            state->Waits.clear();
    m_CandidatesStale = true; // what each field can place changed
}

void PageResidencyManager::RecordWaits(bool record)
{
    if (record == m_RecordWaits)
        return;
    m_RecordWaits = record;
    m_StartWaits = record;
    m_WaitsRecordedSince.reset();
    // Off holds no wait and no memory for one. On empties each field's window; the next Update starts the waits.
    for (auto& [id, state] : m_Streams)
        state->Waits = std::vector<PageWait>{};
    m_Waits = std::vector<PageWait>{};
    m_NewWaits = std::vector<PageWait>{};
    if (record)
        for (auto& [field, cache] : m_Fields)
            cache.ResetArrivals();
}

void PageResidencyManager::Configure(uint32 stream, uint32 field, PageSource source)
{
    assert(m_Fields.count(field) && "a stream's field is configured before the stream");
    assert(PlanesShareLattice(source) && "a stream's planes are on one lattice");
    Forget(stream);
    Stream& state = *m_Streams.InsertOrAssign(stream, std::make_unique<Stream>());
    state.Source = std::move(source);
    state.Field = field;
    state.TopLevel = TopLevelOf(state.Source);
    state.PageBytes = state.Source.PayloadBytes();
    state.Epoch = m_NextEpoch++;
    state.SourceVersion = state.Source.PlanesVersion();
    state.PlaneVersions.clear();
    for (const std::shared_ptr<const PageStoreAccess>& plane : state.Source.Planes)
        state.PlaneVersions.push_back(plane->Version());
    // The CPU directory is built by the stream's first RequestCpu: a stream with no CPU reader holds none.
    state.CpuDirectory.Clear();
    state.HasCpuDirectory = false;
    state.CpuChanges.assign(kCpuChangeRecordLength, PageAddress{});
    state.KeptCpuWindow.clear(); // the old source's window
}

void PageResidencyManager::Forget(uint32 stream)
{
    const std::unique_ptr<Stream>* found = m_Streams.Find(stream);
    if (found == nullptr)
        return;
    const Stream& state = **found;
    // Its outstanding loads resolve as cancelled and are counted out of the budget as they drain.
    state.Cancel->store(true);
    m_CpuBytes -= static_cast<uint64>(state.Loaded.Size()) * state.PageBytes;
    if (const auto field = m_Fields.find(state.Field); field != m_Fields.end())
        field->second.ReleaseStream(stream);
    m_Streams.Erase(stream);
    m_CandidatesStale = true; // the candidate list names the forgotten stream
}

void PageResidencyManager::Request(uint32 stream, std::span<const PageWant> wanted)
{
    const std::unique_ptr<Stream>* found = m_Streams.Find(stream);
    assert(found != nullptr && "Request on a stream that was not configured");
    if (found == nullptr)
        return;
    Stream& state = **found;
    m_Stamped.assign(wanted.begin(), wanted.end());
    for (PageWant& want : m_Stamped)
    {
        want.Stream = stream;
        want.Top = want.Address.Level >= state.TopLevel;
    }
    if (m_Stamped == state.Wanted)
        return;
    state.Wanted.swap(m_Stamped);
    state.WantedChanged = true;
}

void PageResidencyManager::RequestCpu(uint32 stream, uint32 firstPinnedLevel, std::span<const PageAddress> windowPages)
{
    const std::unique_ptr<Stream>* found = m_Streams.Find(stream);
    assert(found != nullptr && "RequestCpu on a stream that was not configured");
    if (found == nullptr)
        return;
    Stream& state = **found;
    // A CPU read runs on the frame thread, and a read of a store being baked waits on the bake.
    assert(state.Source.Planes.empty() && "RequestCpu on a stream over a PageStoreAccess: read its pages through Request, on workers");
    if (!state.Source.Planes.empty())
        return;
    // The readers (SurfaceHeightQuery) walk the pyramid through the directory: an entry only for a page
    // the CPU holds or knows is absent. A stream over faces pins no level; its page bodies read by address.
    [[maybe_unused]] const bool multiFace = FaceCountOf(state.Source) > 1u;
    assert((!multiFace || firstPinnedLevel >= LevelsOf(state.Source).size()) && "a stream over faces pins no CPU level");
    if (!state.HasCpuDirectory)
        BuildCpuDirectory(state);
    if (state.CpuPinnedLevel != firstPinnedLevel)
    {
        // The top page is fetched synchronously by the Update; the rest of the pinned levels,
        // coarsest first, load like the wanted pages.
        state.CpuPinnedLevel = firstPinnedLevel;
        state.CpuPinnedPending.clear();
        const std::span<const PageStoreLevel> levels = LevelsOf(state.Source);
        for (uint32 level = static_cast<uint32>(levels.size()); level-- > firstPinnedLevel;)
            for (uint32 z = 0; z < levels[level].PagesZ; ++z)
                for (uint32 x = 0; x < levels[level].PagesX; ++x)
                    state.CpuPinnedPending.push_back(PageAddress{0, static_cast<uint8>(level), x, z});
    }
    state.CpuWindow.assign(windowPages.begin(), windowPages.end());
    DropRepeatedWindowPages(state.CpuWindow);
    state.CpuWindowSyncPages = state.CpuWindow.size();
}

void PageResidencyManager::RequestCpuOnWorkers(uint32 stream, std::span<const PageAddress> pages)
{
    if (pages.empty())
        return;
    const std::unique_ptr<Stream>* found = m_Streams.Find(stream);
    assert(found != nullptr && (*found)->HasCpuDirectory && "RequestCpuOnWorkers before the stream's RequestCpu");
    if (found == nullptr || !(*found)->HasCpuDirectory)
        return;
    std::vector<PageAddress>& window = (*found)->CpuWindow;
    window.insert(window.end(), pages.begin(), pages.end());
    DropRepeatedWindowPages(window);
}

void PageResidencyManager::DropRepeatedWindowPages(std::vector<PageAddress>& window)
{
    m_CpuOrder.clear();
    for (uint32 place = 0; place < window.size(); ++place)
        m_CpuOrder.emplace_back(PageKey(window[place]), place);
    std::sort(m_CpuOrder.begin(), m_CpuOrder.end());
    m_CpuFirst.clear();
    for (std::size_t index = 0; index < m_CpuOrder.size(); ++index)
        if (index == 0 || m_CpuOrder[index].first != m_CpuOrder[index - 1].first)
            m_CpuFirst.push_back(m_CpuOrder[index].second);
    std::sort(m_CpuFirst.begin(), m_CpuFirst.end());
    // A first place is never before its new place, so the pages move down in order.
    for (std::size_t kept = 0; kept < m_CpuFirst.size(); ++kept)
        window[kept] = window[m_CpuFirst[kept]];
    window.resize(m_CpuFirst.size());
}

CpuPageDirectory PageResidencyManager::CpuPages(uint32 stream) const
{
    const std::unique_ptr<Stream>* found = m_Streams.Find(stream);
    if (found == nullptr)
        return CpuPageDirectory{};
    // A read before the first RequestCpu gets an empty directory: every page is Missing.
    assert(((*found)->HasCpuDirectory || LevelsOf((*found)->Source).empty()) &&
           "CpuPages before the stream's first RequestCpu: request the CPU pages first");
    return DirectoryOf(**found);
}

std::span<const PageAddress> PageResidencyManager::CpuWindow(uint32 stream) const
{
    const std::unique_ptr<Stream>* found = m_Streams.Find(stream);
    return found == nullptr ? std::span<const PageAddress>{} : std::span<const PageAddress>((*found)->KeptCpuWindow);
}

CpuPageDirectory PageResidencyManager::DirectoryOf(const Stream& stream)
{
    if (!stream.HasCpuDirectory)
        return CpuPageDirectory{nullptr, 0u, stream.CpuChanges, nullptr, stream.PageBytes};
    return CpuPageDirectory{&stream.CpuDirectory, stream.Epoch, stream.CpuChanges, &stream.CpuChangeCount,
                            stream.PageBytes};
}

void PageResidencyManager::BuildCpuDirectory(Stream& stream)
{
    // A source with no levels has no page: its directory stays empty.
    stream.HasCpuDirectory = !LevelsOf(stream.Source).empty();
    stream.CpuDirectory.Clear();
    stream.CpuDirectory.Reserve(stream.Loaded.Size() + stream.Absent.size());
    for (const auto& [address, page] : stream.Loaded)
        stream.CpuDirectory.InsertOrAssign(CpuPageDirectory::Key(address), ResidentEntry(page.Bytes->data()));
    for (const PageAddress& address : stream.Absent)
        stream.CpuDirectory.InsertOrAssign(CpuPageDirectory::Key(address), CpuPageEntry::Absent);
}

void PageResidencyManager::SetCpuEntry(Stream& stream, const PageAddress& address, CpuPageEntry entry)
{
    if (!stream.HasCpuDirectory)
        return; // no CPU reader yet: BuildCpuDirectory takes the loaded pages when one asks
    const bool inPyramid = PageInPyramid(stream.Source, address);
    assert(inPyramid && "a page outside its stream's pyramid");
    if (!inPyramid)
        return;
    // A Missing page has no entry.
    if (entry == CpuPageEntry::Missing)
        stream.CpuDirectory.Erase(CpuPageDirectory::Key(address));
    else
        stream.CpuDirectory.InsertOrAssign(CpuPageDirectory::Key(address), entry);
    // The ring overwrites its oldest change: a reader further behind than the ring answers anew.
    stream.CpuChanges[stream.CpuChangeCount % stream.CpuChanges.size()] = address;
    ++stream.CpuChangeCount;
}

const PageCache& PageResidencyManager::FieldCache(uint32 field) const
{
    return m_Fields.at(field);
}

const PageCache* PageResidencyManager::FindFieldCache(uint32 field) const
{
    const auto it = m_Fields.find(field);
    return it == m_Fields.end() ? nullptr : &it->second;
}

PageLoadProgress PageResidencyManager::LoadProgress(uint32 stream, const PageAddress& address) const
{
    const std::unique_ptr<Stream>* found = m_Streams.Find(stream);
    if (found == nullptr)
        return {};
    const Stream& pages = **found;
    if (pages.Loaded.Contains(address))
        return {PageLoadState::OnCpu};
    if (pages.Absent.contains(address))
        return {PageLoadState::Absent};
    if (const auto failure = pages.Failures.find(address); failure != pages.Failures.end())
        return {PageLoadState::UnderWay, failure->second.Attempts};
    // A page that waits behind the loads of other pages has its turn while any load runs.
    return {m_InFlightCount != 0u ? PageLoadState::UnderWay : PageLoadState::Idle};
}

const std::vector<uint8>* PageResidencyManager::Bytes(uint32 stream, const PageAddress& address) const
{
    const std::unique_ptr<Stream>* found = m_Streams.Find(stream);
    if (found == nullptr)
        return nullptr;
    const LoadedPage* page = (*found)->Loaded.Find(address);
    return page ? page->Bytes.get() : nullptr;
}

void PageResidencyManager::DrainCompletions(uint64 frameIndex)
{
    m_Fetcher.Finished(m_Drained);
    m_LoadsChanged = m_LoadsChanged || !m_Drained.empty();
    for (FinishedPageFetch& done : m_Drained)
    {
        --m_InFlightCount; // every load started is counted out once, its stream alive or not
        if (done.Tag.Cpu)
            --m_CpuInFlightCount;
        else
            --m_FieldLoads.Find(done.Tag.Field)->InFlight; // fields are never removed
        const std::unique_ptr<Stream>* found = m_Streams.Find(done.Tag.Stream);
        if (found == nullptr)
            continue; // a load of a stream since forgotten
        Stream& stream = **found;
        if (done.Outcome.Bytes)
            ++stream.PagesProduced;
        if (stream.Epoch != done.Tag.Epoch)
            continue; // a load of a stream since restarted
        stream.InFlight.Erase(done.Outcome.Address);
        // A commit wrote the page after its load began: the page is fetched again.
        if (stream.OutdatedLoads.Erase(done.Outcome.Address))
            continue;
        // Absent at an older version of a store being baked: the page is fetched again.
        if (done.Outcome.Absent && done.Tag.SourceVersion != stream.SourceVersion)
            continue;
        Land(stream, frameIndex, done.Outcome);
    }
}

void PageResidencyManager::Land(Stream& stream, uint64 frameIndex, PageFetchOutcome& outcome)
{
    if (outcome.Bytes)
    {
        const bool inserted = !stream.Loaded.Contains(outcome.Address);
        LoadedPage& page = stream.Loaded.GetOrInsert(outcome.Address);
        page = LoadedPage{std::move(outcome.Bytes), std::max(page.LastWantedFrame, frameIndex)};
        assert(page.Bytes->size() == stream.PageBytes && "a loaded page holds its source's page bytes");
        SetCpuEntry(stream, outcome.Address, ResidentEntry(page.Bytes->data()));
        stream.Failures.erase(outcome.Address);
        m_ChangedFields.Insert(stream.Field);
        if (inserted)
            m_CpuBytes += stream.PageBytes;
        return;
    }
    if (outcome.Absent)
    {
        stream.Absent.insert(outcome.Address);
        SetCpuEntry(stream, outcome.Address, CpuPageEntry::Absent);
        return;
    }
    LoadFailure& failure = stream.Failures[outcome.Address];
    if (failure.Attempts == 0)
        Logger::Log::Warning("Terrain page (level {}, {}, {}) did not load: {}. It is retried.", outcome.Address.Level,
                             outcome.Address.X, outcome.Address.Z, outcome.Error);
    failure.RetryAtFrame = NextPageFetchRetryFrame(frameIndex, failure.Attempts);
    m_NextRetryFrame = std::min(m_NextRetryFrame, failure.RetryAtFrame);
    ++failure.Attempts;
}

bool PageResidencyManager::NeedsLoad(const Stream& stream, const PageAddress& address, uint64 frameIndex) const
{
    if (stream.Loaded.Contains(address) || stream.InFlight.Contains(address) || stream.Absent.count(address))
        return false;
    const auto failed = stream.Failures.find(address);
    return failed == stream.Failures.end() || frameIndex >= failed->second.RetryAtFrame;
}

void PageResidencyManager::RetryAbsentPages()
{
    for (auto& [id, state] : m_Streams)
    {
        Stream& stream = *state;
        if (stream.Source.Planes.empty() || stream.Source.PlanesVersion() == stream.SourceVersion)
            continue;
        m_CommittedPages.clear();
        bool whole = false;
        uint64 reached = 0;
        for (std::size_t plane = 0; plane < stream.Source.Planes.size(); ++plane)
        {
            uint64& version = stream.PlaneVersions[plane];
            version = stream.Source.Planes[plane]->ReadableSince(version, m_CommittedPages, whole);
            reached += version;
        }
        stream.SourceVersion = reached;
        std::ranges::sort(m_CommittedPages);
        m_CommittedPages.erase(std::ranges::unique(m_CommittedPages).begin(), m_CommittedPages.end());
        const std::size_t absent = stream.Absent.size();
        if (whole)
            stream.Absent.clear();
        else if (!m_CommittedPages.empty())
        {
            m_Visits += static_cast<uint32>(m_CommittedPages.size());
            for (const PageAddress& page : m_CommittedPages)
                stream.Absent.erase(page);
        }
        // A commit wrote these pages with new or changed bytes: each resident one reloads.
        // A publication changes no page, so `whole` refreshes none.
        MarkCommittedPagesStale(id, stream);
        DropOutdatedLoads(id, stream);
        m_LoadsChanged = m_LoadsChanged || stream.Absent.size() != absent;
    }
}

void PageResidencyManager::DropOutdatedLoads(uint32 streamId, Stream& stream)
{
    if (m_CommittedPages.empty())
        return;
    const PageCache& cache = m_Fields.at(stream.Field);
    m_Visits += static_cast<uint32>(m_CommittedPages.size());
    std::size_t dropped = 0;
    for (const PageAddress& page : m_CommittedPages)
    {
        if (stream.InFlight.Contains(page))
            stream.OutdatedLoads.Insert(page);
        // A plane stream has no CPU readers: a loaded page that is not resident waits for its upload only.
        if (cache.SlotOf(CachedPage{streamId, page}) == kNoResidentSlot && stream.Loaded.Erase(page))
            ++dropped;
    }
    m_CpuBytes -= static_cast<uint64>(dropped) * stream.PageBytes;
    m_LoadsChanged = m_LoadsChanged || dropped != 0;
}

void PageResidencyManager::DropUploadedPlaneBytes()
{
    // The owner copied them after that Update. A page released or refreshed since loads again.
    for (const CachedPage& page : m_UploadedPlanePages)
    {
        const std::unique_ptr<Stream>* found = m_Streams.Find(page.Stream);
        if (found != nullptr && (*found)->Loaded.Erase(page.Address))
            m_CpuBytes -= (*found)->PageBytes;
    }
    m_UploadedPlanePages.clear();
}

void PageResidencyManager::ListUploadedPlanePages()
{
    for (const auto& [field, cache] : m_Fields)
        for (const PageUploadRequest& upload : cache.Uploads())
            if (const PageSource& source = StreamAt(upload.Page.Stream).Source; !source.Planes.empty() || source.GeneratedPlanes)
                m_UploadedPlanePages.push_back(upload.Page);
}

void PageResidencyManager::FetchNow(Stream& stream, uint64 frameIndex, const PageAddress& address)
{
    assert(stream.Source.Planes.empty() && "a store being baked is read on workers: a read here waits on the bake");
    PageFetchOutcome outcome = FetchPage(stream.Source, address);
    if (outcome.Bytes)
        ++stream.PagesProduced;
    Land(stream, frameIndex, outcome);
}

uint64 PageResidencyManager::PagesProduced(uint32 stream) const
{
    const std::unique_ptr<Stream>* found = m_Streams.Find(stream);
    return found == nullptr ? 0u : (*found)->PagesProduced;
}

bool PageResidencyManager::FetchCpuPage(uint32 streamId, const PageAddress& address)
{
    const std::unique_ptr<Stream>* found = m_Streams.Find(streamId);
    if (found == nullptr)
        return false;
    Stream& stream = **found;
    if (NeedsLoad(stream, address, m_FrameIndex))
        FetchNow(stream, m_FrameIndex, address);
    return stream.Loaded.Contains(address);
}

void PageResidencyManager::FetchCpuNow(uint64 frameIndex, std::chrono::steady_clock::time_point start)
{
    // The top pages of every stream with CPU readers, whatever the clock says: every walk ends on one.
    std::size_t longest = 0;
    for (auto& [id, state] : m_Streams)
    {
        Stream& stream = *state;
        if (stream.CpuPinnedLevel == ~0u)
            continue;
        const std::span<const PageStoreLevel> levels = LevelsOf(stream.Source);
        if (stream.CpuPinnedLevel < levels.size())
            for (uint32 z = 0; z < levels.back().PagesZ; ++z)
                for (uint32 x = 0; x < levels.back().PagesX; ++x)
                {
                    const PageAddress address{0, static_cast<uint8>(stream.TopLevel), x, z};
                    if (NeedsLoad(stream, address, frameIndex))
                        FetchNow(stream, frameIndex, address);
                }
        for (const PageAddress& address : stream.CpuWindow)
            if (LoadedPage* page = stream.Loaded.Find(address))
                page->LastWantedFrame = frameIndex;
        if (FaceCountOf(stream.Source) == 1u)
            longest = std::max(longest, stream.CpuWindowSyncPages);
    }
    // Planar streams take turns in stream order, one window page each, under the deadline: a fetch starts
    // only when the last fetch's cost still ends under it. A planet's window pages load on workers; its
    // page bodies wait for them, so the frame does not.
    uint32 fetched = 0;
    std::chrono::steady_clock::time_point lastStart{};
    for (std::size_t rank = 0; rank < longest; ++rank)
        for (auto& [id, state] : m_Streams)
        {
            Stream& stream = *state;
            if (rank >= stream.CpuWindowSyncPages || FaceCountOf(stream.Source) != 1u ||
                !NeedsLoad(stream, stream.CpuWindow[rank], frameIndex))
                continue;
            const std::chrono::steady_clock::time_point now = m_Clock();
            const std::chrono::steady_clock::duration lastCost =
                fetched == 0 ? std::chrono::steady_clock::duration::zero() : now - lastStart;
            if (fetched >= m_Budget.CpuSyncFetchPages || now - start + lastCost >= kCpuSyncFetchDeadline)
                return;
            lastStart = now;
            FetchNow(stream, frameIndex, stream.CpuWindow[rank]);
            ++fetched;
        }
}

bool PageResidencyManager::StartCpuLoads(uint32 streamId, Stream& stream, std::span<const PageAddress> pages,
                                         uint64 frameIndex)
{
    const uint32 share = std::max(1u, m_Budget.LoadsInFlight / 4u);
    for (const PageAddress& address : pages)
    {
        if (m_CpuInFlightCount >= share || m_InFlightCount >= m_Budget.LoadsInFlight)
            return false;
        if (NeedsLoad(stream, address, frameIndex))
            StartLoad(streamId, stream, address, true);
    }
    return true;
}

void PageResidencyManager::StartCpuWindowLoads(uint64 frameIndex)
{
    // A reader can ask for hundreds of pages, and a body waits for its page: the cameras and bodies of every stream
    // go first.
    for (auto& [id, state] : m_Streams)
        if (!StartCpuLoads(id, *state, std::span(state->CpuWindow).first(state->CpuWindowSyncPages), frameIndex))
            return;
    for (auto& [id, state] : m_Streams)
        if (!StartCpuLoads(id, *state, std::span(state->CpuWindow).subspan(state->CpuWindowSyncPages), frameIndex))
            return;
}

void PageResidencyManager::StartCpuPinnedLoads(uint64 frameIndex)
{
    for (auto& [id, state] : m_Streams)
    {
        Stream& stream = *state;
        std::erase_if(stream.CpuPinnedPending, [&stream](const PageAddress& address) {
            return stream.Loaded.Contains(address) || stream.Absent.count(address) != 0;
        });
        if (!StartCpuLoads(id, stream, stream.CpuPinnedPending, frameIndex))
            return;
    }
}

void PageResidencyManager::RebuildCandidates(uint64 lastFrame)
{
    bool changed = m_CandidatesStale;
    m_CandidatesStale = false;
    for (auto& [id, state] : m_Streams)
    {
        changed = changed || state->WantedChanged;
        state->WantedChanged = false;
    }
    if (m_StartWaits)
        StartWaits(); // also on a parked camera
    if (!changed)
        return; // a parked camera: the order stands
    ++m_Rebuilds;
    m_LoadsChanged = true;
    for (const auto& [field, cache] : m_Fields)
        m_ChangedFields.Insert(field);
    m_Candidates.clear();
    for (auto& [field, wanted] : m_FieldWanted)
        wanted = 0;
    for (auto& [id, state] : m_Streams)
    {
        Stream& stream = *state;
        m_FieldWanted.GetOrInsert(stream.Field) += static_cast<uint32>(stream.Wanted.size());
        // The trim drops the least recently placeable pages first: these were placeable at the last Update.
        m_Visits += static_cast<uint32>(stream.Placeable.size() + stream.Wanted.size());
        for (const PageWant& want : stream.Placeable)
            if (LoadedPage* page = stream.Loaded.Find(want.Address))
                page->LastWantedFrame = lastFrame;
        stream.Placeable.clear();
        for (const PageWant& want : stream.Wanted)
            m_Candidates.push_back(Candidate{id, want});
        RestartWaits(stream);
    }
    std::sort(m_Candidates.begin(), m_Candidates.end(),
              [](const Candidate& a, const Candidate& b) { return LoadsBefore(a.Want, b.Want); });
    // Each field places as many pages as its cache has slots, its streams taking them in the one order.
    for (auto& [field, taken] : m_FieldPlaced)
        taken = 0;
    std::size_t kept = 0;
    for (const Candidate& candidate : m_Candidates)
    {
        Stream& stream = StreamAt(candidate.Stream);
        uint32& taken = m_FieldPlaced.GetOrInsert(stream.Field);
        if (taken >= m_Fields.at(stream.Field).SlotCount())
            continue;
        ++taken;
        stream.Placeable.push_back(candidate.Want);
        m_Candidates[kept++] = candidate;
    }
    m_Candidates.resize(kept);
}

void PageResidencyManager::StartWaits()
{
    m_StartWaits = false;
    m_WaitsRecordedSince = m_FrameIndex;
    ++m_Rebuilds;
    for (auto& [id, state] : m_Streams)
        RestartWaits(*state);
}

void PageResidencyManager::RestartWaits(Stream& stream)
{
    if (!m_RecordWaits)
        return;
    PageCache& cache = m_Fields.at(stream.Field);
    m_NewWaits.clear();
    for (const PageWant& want : stream.Wanted)
    {
        if (PageWait* kept = FindWait(stream.Waits, want.Address))
            kept->Rebuild = m_Rebuilds;
        else
            m_NewWaits.push_back(PageWait{want.Address, cache.SlotOf(want.Page()) == kNoResidentSlot, m_FrameIndex,
                                          m_FrameStart, m_Rebuilds});
    }
    // One pass drops the waits of the pages this rebuild did not find wanted and keeps the rest in address order.
    // A dropped page that had no slot ends its wait with no arrival.
    std::size_t live = 0;
    uint32 dropped = 0;
    for (const PageWait& wait : stream.Waits)
    {
        if (wait.Rebuild == m_Rebuilds)
            stream.Waits[live++] = wait;
        else if (wait.Waiting)
            ++dropped;
    }
    stream.Waits.resize(live);
    cache.AddDroppedWaits(dropped);
    if (m_NewWaits.empty())
        return;
    std::ranges::sort(m_NewWaits, {}, &PageWait::Address);
    m_Waits.clear();
    std::ranges::merge(stream.Waits, m_NewWaits, std::back_inserter(m_Waits), {}, &PageWait::Address,
                       &PageWait::Address);
    stream.Waits.swap(m_Waits);
}

void PageResidencyManager::CountArrivals(PageCache& cache)
{
    if (!m_RecordWaits)
        return;
    for (const CachedPage& page : cache.Transitions())
    {
        const std::unique_ptr<Stream>* owner = m_Streams.Find(page.Stream);
        PageWait* wait = owner == nullptr ? nullptr : FindWait((*owner)->Waits, page.Address);
        if (wait == nullptr)
            continue; // a page its stream does not want
        const bool holdsSlot = cache.SlotOf(page) != kNoResidentSlot;
        if (holdsSlot && wait->Waiting)
        {
            const auto waited = std::chrono::duration_cast<std::chrono::microseconds>(m_FrameStart - wait->Since);
            cache.AddArrival(PageArrival{ClampToUint32(static_cast<int64>(m_FrameIndex - wait->SinceFrame)),
                                         ClampToUint32(waited.count())});
            wait->Waiting = false;
        }
        else if (!holdsSlot && !wait->Waiting)
            *wait = PageWait{page.Address, true, m_FrameIndex, m_FrameStart};
    }
}

PageOpenWaits PageResidencyManager::OpenWaits(uint32 field) const
{
    PageOpenWaits open;
    uint64 oldestFrame = m_FrameIndex;
    std::chrono::steady_clock::time_point oldestStart = m_FrameStart;
    for (const auto& [id, state] : m_Streams)
    {
        if (state->Field != field)
            continue;
        for (const PageWait& wait : state->Waits)
        {
            if (!wait.Waiting)
                continue;
            ++open.Pages;
            oldestFrame = std::min(oldestFrame, wait.SinceFrame);
            oldestStart = std::min(oldestStart, wait.Since);
        }
    }
    const auto waited = std::chrono::duration_cast<std::chrono::microseconds>(m_FrameStart - oldestStart);
    open.Oldest = PageArrival{ClampToUint32(static_cast<int64>(m_FrameIndex - oldestFrame)), ClampToUint32(waited.count())};
    return open;
}

PageResidencyManager::PageWait* PageResidencyManager::FindWait(std::vector<PageWait>& waits, const PageAddress& address)
{
    const auto at = std::ranges::lower_bound(waits, address, {}, &PageWait::Address);
    return at != waits.end() && at->Address == address ? &*at : nullptr;
}

void PageResidencyManager::StartLoad(uint32 streamId, Stream& stream, const PageAddress& address, bool cpu)
{
    stream.InFlight.Insert(address);
    ++m_InFlightCount;
    FieldLoads& loads = *m_FieldLoads.Find(stream.Field);
    loads.LoadStarted = true;
    if (cpu)
        ++m_CpuInFlightCount;
    else
        ++loads.InFlight;
    ++m_LoadsStarted;
    m_Fetcher.Fetch(stream.Source, address, stream.Cancel,
                    PageFetchTag{streamId, stream.Field, stream.Epoch, stream.SourceVersion, cpu});
}

void PageResidencyManager::Refresh(uint32 streamId, uint8 face, const PageSampleRect& level0Rect)
{
    const std::unique_ptr<Stream>* found = m_Streams.Find(streamId);
    if (found == nullptr)
        return;
    MarkStale(streamId, **found, face, level0Rect);
}

void PageResidencyManager::ChangePlanes(uint32 streamId, PageSource source)
{
    const std::unique_ptr<Stream>* found = m_Streams.Find(streamId);
    assert(found != nullptr && "ChangePlanes on a stream that was not configured");
    if (found == nullptr)
        return;
    Stream& stream = **found;
    assert(!stream.Source.Planes.empty() && !source.Planes.empty() && PlanesShareLattice(source) &&
           "ChangePlanes keeps a stream over planes");
    ReplaceSource(stream, std::move(source));
    const PageStoreLevel& level0 = LevelsOf(stream.Source).front();
    MarkStale(streamId, stream, std::nullopt,
              PageSampleRect{0u, 0u, level0.SamplesX - 1u, level0.SamplesZ - 1u});
}

void PageResidencyManager::ChangeGeneratedPlanes(uint32 streamId, PageSource source)
{
    const std::unique_ptr<Stream>* found = m_Streams.Find(streamId);
    assert(found != nullptr && "ChangeGeneratedPlanes on a stream that was not configured");
    if (found == nullptr)
        return;
    assert((*found)->Source.GeneratedPlanes && source.GeneratedPlanes &&
           "ChangeGeneratedPlanes keeps a stream over generated planes");
    ReplaceSource(**found, std::move(source));
}

void PageResidencyManager::ReplaceSource(Stream& stream, PageSource source)
{
    assert(LevelsOf(source).size() == LevelsOf(stream.Source).size() &&
           FaceCountOf(source) == FaceCountOf(stream.Source) && "a stream changes its source on its lattice");
    // The old source's loads end cancelled and, of an older epoch, never land.
    stream.Cancel->store(true);
    stream.Cancel = std::make_shared<std::atomic<bool>>(false);
    stream.Epoch = m_NextEpoch++;
    stream.InFlight.Clear();
    stream.OutdatedLoads.Clear();
    m_CpuBytes -= static_cast<uint64>(stream.Loaded.Size()) * stream.PageBytes;
    stream.Loaded.Clear();
    stream.Absent.clear();
    stream.Failures.clear();
    stream.Source = std::move(source);
    stream.PageBytes = stream.Source.PayloadBytes();
    stream.SourceVersion = stream.Source.PlanesVersion();
    stream.PlaneVersions.clear();
    for (const std::shared_ptr<const PageStoreAccess>& plane : stream.Source.Planes)
        stream.PlaneVersions.push_back(plane->Version());
    m_LoadsChanged = true;
}

bool PageResidencyManager::Refreshing(uint32 streamId) const
{
    const std::unique_ptr<Stream>* found = m_Streams.Find(streamId);
    return found != nullptr && !(*found)->Stale.Empty();
}

void PageResidencyManager::MarkStale(uint32 streamId, Stream& stream, std::optional<uint8> face,
                                     const PageSampleRect& level0Rect)
{
    const uint32 margin = stream.Source.GeneratedPlanes ? stream.Source.GeneratedPlanes->MarginSamples : kPageApronSamples;
    for (const CachedPage& page : m_Fields.at(stream.Field).Resident())
    {
        if (page.Stream != streamId || (face && page.Address.Face != *face) ||
            !PageReadsLevel0Rect(page.Address, level0Rect, margin))
            continue;
        if (PageSampleRect* stale = stream.Stale.Find(page.Address))
            *stale = Union(*stale, level0Rect);
        else
            stream.Stale.InsertOrAssign(page.Address, level0Rect);
    }
}

void PageResidencyManager::MarkCommittedPagesStale(uint32 streamId, Stream& stream)
{
    if (m_CommittedPages.empty())
        return;
    const std::span<const PageStoreLevel> levels = LevelsOf(stream.Source);
    if (levels.empty())
        return;
    const PageCache& cache = m_Fields.at(stream.Field);
    const PageStoreLevel& level0 = levels.front();
    m_Visits += static_cast<uint32>(m_CommittedPages.size());
    for (const PageAddress& page : m_CommittedPages)
    {
        if (cache.SlotOf(CachedPage{streamId, page}) == kNoResidentSlot)
            continue;
        const PageSampleRect footprint = PageOwnedLevel0Rect(page, level0);
        if (PageSampleRect* stale = stream.Stale.Find(page))
            *stale = Union(*stale, footprint);
        else
            stream.Stale.InsertOrAssign(page, footprint);
    }
}

void PageResidencyManager::StartLoads(uint64 frameIndex)
{
    if (m_InFlightCount >= m_Budget.LoadsInFlight)
        return; // no load can start: the next load to end runs the passes
    // A candidate needs a load only after the order, a load, a residency change or a retry's frame.
    for (const auto& [field, cache] : m_Fields)
        m_LoadsChanged = m_LoadsChanged || !cache.Transitions().empty();
    const bool candidatesMayLoad = m_LoadsChanged || frameIndex >= m_NextRetryFrame;
    FindFieldsWaitingForReloads();
    if (candidatesMayLoad)
    {
        m_LoadsChanged = false; // a pass cut short by the budget runs again at the next completion
        m_NextRetryFrame = ~0ull;
        FindFieldsWaitingForLoads(frameIndex);
    }
    // Each field's share first, then what the shares leave. A refreshed page shows its old content until it is
    // rewritten: each field reloads those before its wanted pages.
    const bool shared = ShareLoads();
    for (const bool withinShares : {true, false})
    {
        if (withinShares && !shared)
            continue;
        if (!StartStaleReloads(withinShares))
            return;
        if (candidatesMayLoad)
            StartWantedLoads(frameIndex, withinShares);
    }
}

void PageResidencyManager::FindFieldsWaitingForReloads()
{
    for (auto& [field, loads] : m_FieldLoads)
        loads.RefreshedPageWaits = false;
    for (const auto& [id, state] : m_Streams)
    {
        const Stream& stream = *state;
        FieldLoads& loads = *m_FieldLoads.Find(stream.Field);
        for (const auto& [address, level0Rect] : stream.Stale)
        {
            if (loads.RefreshedPageWaits)
                break;
            loads.RefreshedPageWaits = !stream.Loaded.Contains(address) && !stream.InFlight.Contains(address);
        }
    }
}

void PageResidencyManager::FindFieldsWaitingForLoads(uint64 frameIndex)
{
    uint32 fieldsWithCandidates = 0;
    uint32 fieldsMayWantLoads = 0;
    for (auto& [field, loads] : m_FieldLoads)
    {
        const uint32* placed = m_FieldPlaced.Find(field);
        loads.WantedPageWaits = placed != nullptr && *placed != 0;
        fieldsWithCandidates += loads.WantedPageWaits ? 1u : 0u;
        fieldsMayWantLoads += loads.WantedPageWaits || loads.RefreshedPageWaits ? 1u : 0u;
    }
    // With fewer than three fields that may want loads the marks stay unwalked: one field has no share, and of two,
    // a field that needs no load leaves its unused share to the second pass, which starts the same loads.
    if (fieldsMayWantLoads < 3)
        return;
    for (auto& [field, loads] : m_FieldLoads)
        loads.WantedPageWaits = false;
    uint32 waiting = 0;
    for (const Candidate& candidate : m_Candidates)
    {
        if (waiting == fieldsWithCandidates)
            return;
        const Stream& stream = StreamAt(candidate.Stream);
        FieldLoads& loads = *m_FieldLoads.Find(stream.Field);
        if (loads.WantedPageWaits)
            continue;
        ++m_Visits;
        if (WantedPageNeedsLoad(stream, candidate.Want, frameIndex))
        {
            loads.WantedPageWaits = true;
            ++waiting;
        }
    }
}

bool PageResidencyManager::ShareLoads()
{
    // A field wants loads while a wanted page of it waits for one or a refreshed page of it waits for a reload.
    uint32 fieldsWanting = 0;
    for (auto& [field, loads] : m_FieldLoads)
    {
        loads.Share = loads.WantedPageWaits || loads.RefreshedPageWaits ? 1u : 0u;
        fieldsWanting += loads.Share;
    }
    // An equal share each, rounded down. With one field, or fewer loads than fields, none: the one order alone.
    const uint32 sharedLoads = m_Budget.LoadsInFlight - std::min(m_CpuInFlightCount, m_Budget.LoadsInFlight);
    const uint32 share = fieldsWanting < 2 ? 0u : sharedLoads / fieldsWanting;
    for (auto& [field, loads] : m_FieldLoads)
        loads.Share *= share;
    return share != 0;
}

bool PageResidencyManager::StartStaleReloads(bool withinShares)
{
    for (auto& [id, state] : m_Streams)
    {
        Stream& stream = *state;
        const FieldLoads& loads = *m_FieldLoads.Find(stream.Field);
        for (const auto& [address, level0Rect] : stream.Stale)
        {
            if (m_InFlightCount >= m_Budget.LoadsInFlight)
                return false;
            if (withinShares && loads.InFlight >= loads.Share)
                break;
            if (!stream.Loaded.Contains(address) && !stream.InFlight.Contains(address))
                StartLoad(id, stream, address, false);
        }
    }
    return true;
}

void PageResidencyManager::StartWantedLoads(uint64 frameIndex, bool withinShares)
{
    for (const Candidate& candidate : m_Candidates)
    {
        if (m_InFlightCount >= m_Budget.LoadsInFlight)
            return;
        Stream& stream = StreamAt(candidate.Stream);
        if (const FieldLoads& loads = *m_FieldLoads.Find(stream.Field); withinShares && loads.InFlight >= loads.Share)
            continue;
        ++m_Visits;
        if (WantedPageNeedsLoad(stream, candidate.Want, frameIndex))
            StartLoad(candidate.Stream, stream, candidate.Want.Address, false);
    }
}

bool PageResidencyManager::WantedPageNeedsLoad(const Stream& stream, const PageWant& want, uint64 frameIndex)
{
    if (stream.Loaded.Contains(want.Address))
        return false;
    if (m_Fields.at(stream.Field).SlotOf(want.Page()) != kNoResidentSlot)
        return false; // resident: its samples were uploaded and trimmed since
    if (NeedsLoad(stream, want.Address, frameIndex))
        return true;
    if (const auto failed = stream.Failures.find(want.Address);
        failed != stream.Failures.end() && frameIndex < failed->second.RetryAtFrame)
        m_NextRetryFrame = std::min(m_NextRetryFrame, failed->second.RetryAtFrame);
    return false;
}

bool PageResidencyManager::FieldChanged(uint32 field, const PageCache& cache) const
{
    return m_ChangedFields.Contains(field) || cache.DeferredThisFrame() != 0 || !cache.Transitions().empty();
}

void PageResidencyManager::AssignLoaded(uint64 frameIndex, float32 deltaSeconds, bool teleport)
{
    // The upload cap goes to the loaded, placeable, not yet resident pages in the one order. A field
    // whose pages did not change since an Update that placed them all has none of them.
    uint32 uploads = teleport ? m_Budget.UploadsPerFrameTeleport : m_Budget.UploadsPerFrame;
    for (auto& [field, allowance] : m_Allowance)
        allowance = 0;
    const bool anyChanged =
        std::ranges::any_of(m_Fields, [this](const auto& entry) { return FieldChanged(entry.first, entry.second); });
    for (const Candidate& candidate : m_Candidates)
    {
        if (uploads == 0 || !anyChanged)
            break;
        ++m_Visits;
        const Stream& stream = StreamAt(candidate.Stream);
        if (stream.Loaded.Contains(candidate.Want.Address) &&
            m_Fields.at(stream.Field).SlotOf(candidate.Want.Page()) == kNoResidentSlot)
        {
            ++m_Allowance.GetOrInsert(stream.Field);
            --uploads;
        }
    }
    for (auto& [field, cache] : m_Fields)
    {
        // A field whose load started counts its withheld pages again: their causes moved.
        FieldLoads& loads = *m_FieldLoads.Find(field);
        const bool changed = FieldChanged(field, cache);
        if (changed || loads.LoadStarted)
            GatherLoadedPlaceable(field, cache, frameIndex);
        loads.LoadStarted = false;
        if (!changed)
        {
            cache.Tick(frameIndex, deltaSeconds);
            CountArrivals(cache);
            RewriteRefreshed(field, cache);
            continue;
        }
        const uint32* allowance = m_Allowance.Find(field);
        cache.Update(frameIndex, deltaSeconds, m_LoadedPlaceable, allowance == nullptr ? 0u : *allowance);
        CountArrivals(cache);
        RewriteRefreshed(field, cache);
    }
    m_ChangedFields.Clear();
}

void PageResidencyManager::GatherLoadedPlaceable(uint32 field, PageCache& cache, uint64 frameIndex)
{
    m_LoadedPlaceable.clear();
    uint32 placeable = 0;
    uint32 noLoadStarted = 0;
    for (const auto& [id, state] : m_Streams)
    {
        const Stream& stream = *state;
        if (stream.Field != field)
            continue;
        placeable += static_cast<uint32>(stream.Placeable.size());
        m_Visits += static_cast<uint32>(stream.Placeable.size());
        for (const PageWant& want : stream.Placeable)
        {
            if (stream.Loaded.Contains(want.Address) || cache.SlotOf(want.Page()) != kNoResidentSlot)
                m_LoadedPlaceable.push_back(want);
            else if (NeedsLoad(stream, want.Address, frameIndex))
                // StartLoads ran, and a due retry runs the candidate pass: only a spent budget leaves such a page.
                ++noLoadStarted;
        }
    }
    // The wanted pages past the field's slots, and the placeable ones not loaded, never reach its cache.
    const uint32* fieldWanted = m_FieldWanted.Find(field);
    const uint32 wanted = fieldWanted == nullptr ? 0u : *fieldWanted;
    const uint32 notLoaded = placeable - static_cast<uint32>(m_LoadedPlaceable.size());
    cache.CountWithheld(wanted - placeable, notLoaded - noLoadStarted, noLoadStarted);
}

void PageResidencyManager::RewriteRefreshed(uint32 field, PageCache& cache)
{
    for (auto& entry : m_Streams)
    {
        const uint32 id = entry.first;
        Stream& stream = *entry.second;
        if (stream.Field != field)
            continue;
        // A page released meanwhile is dropped (a later assign loads it afresh); a loaded one is
        // rewritten; the rest wait for their load.
        stream.Stale.EraseIf([id, &stream, &cache](const PageAddress& address, const PageSampleRect& level0Rect) {
            const CachedPage cached{id, address};
            return cache.SlotOf(cached) == kNoResidentSlot ||
                   (stream.Loaded.Contains(address) && cache.Rewrite(cached, level0Rect));
        });
    }
}

void PageResidencyManager::TrimCpuPages(uint64 frameIndex)
{
    // Kept past the budget: the placeable pages (to upload, or uploaded and wanted again), this
    // frame's CPU window pages (wanted at this frame) and the CPU pinned levels.
    if (m_CpuBytes <= m_Budget.CpuBytes)
        return;
    m_TrimOrder.clear();
    for (auto& [id, state] : m_Streams)
    {
        Stream& stream = *state;
        // A placeable page is wanted at this frame, as a CPU window page is.
        for (const PageWant& want : stream.Placeable)
            if (LoadedPage* page = stream.Loaded.Find(want.Address))
                page->LastWantedFrame = frameIndex;
        for (const auto& [address, page] : stream.Loaded)
            if (page.LastWantedFrame < frameIndex && address.Level < stream.CpuPinnedLevel)
                m_TrimOrder.push_back(TrimCandidate{page.LastWantedFrame, id, address});
    }
    std::sort(m_TrimOrder.begin(), m_TrimOrder.end(), &PageResidencyManager::TrimsBefore);
    for (const TrimCandidate& candidate : m_TrimOrder)
    {
        if (m_CpuBytes <= m_Budget.CpuBytes)
            break;
        Stream& stream = StreamAt(candidate.Stream);
        stream.Loaded.Erase(candidate.Address);
        SetCpuEntry(stream, candidate.Address, CpuPageEntry::Missing);
        m_CpuBytes -= stream.PageBytes;
    }
}

bool PageResidencyManager::TrimsBefore(const TrimCandidate& a, const TrimCandidate& b)
{
    if (a.LastWantedFrame != b.LastWantedFrame)
        return a.LastWantedFrame < b.LastWantedFrame;
    if (a.Stream != b.Stream)
        return a.Stream < b.Stream;
    return a.Address < b.Address;
}

PageResidencyManager::Stream& PageResidencyManager::StreamAt(uint32 id)
{
    std::unique_ptr<Stream>* found = m_Streams.Find(id);
    assert(found != nullptr && "a stream that is not configured");
    return **found;
}

void PageResidencyManager::Update(uint64 frameIndex, float32 deltaSeconds, bool teleport)
{
    const std::chrono::steady_clock::time_point start = m_Clock();
    const uint64 lastFrame = m_FrameIndex;
    m_FrameIndex = frameIndex;
    m_FrameStart = start;
    m_LoadsStarted = 0;
    m_Visits = 0;
    RetryAbsentPages();
    DropUploadedPlaneBytes();
    DrainCompletions(frameIndex);
    FetchCpuNow(frameIndex, start);
    RebuildCandidates(lastFrame);
    StartCpuWindowLoads(frameIndex);
    StartLoads(frameIndex);
    StartCpuPinnedLoads(frameIndex);
    AssignLoaded(frameIndex, deltaSeconds, teleport);
    ListUploadedPlanePages();
    TrimCpuPages(frameIndex);
    for (auto& [id, state] : m_Streams)
    {
        // Each frame states its windows; the ones this Update kept stay readable until the next.
        state->KeptCpuWindow.swap(state->CpuWindow);
        state->KeptCpuWindow.resize(state->CpuWindowSyncPages);
        state->CpuWindow.clear();
        state->CpuWindowSyncPages = 0;
    }
    for (const auto& [field, cache] : m_Fields)
        m_Visits += cache.PageVisitsThisFrame();
}

} // namespace GameEngine::PageStreaming
