#include "PageStreaming/PageLoader.h"

#include "PageStreaming/GeneratedHeightPageProvider.h"
#include "PageStreaming/PageStore/PageStoreAccess.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "PageStreaming/PageStore/PageStoreReader.h"

#include "Bc5PageCodec.h"

#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/ObjectPool.h"
#include "Types/ByteBuffer.h"

#include <algorithm>
#include <cassert>
#include <mutex>
#include <string_view>
#include <utility>

namespace GameEngine::PageStreaming
{
namespace
{

struct FetchState;

// One fetch in flight. Its outcome is written once, by the first End or Take.
struct PendingPageFetch
{
    std::shared_ptr<FetchState> State; // keeps the fetcher's state alive while the fetch is in flight
    PageSource Source;                 // the fetch's source, copied at Fetch
    PageAddress Address;
    std::shared_ptr<std::atomic<bool>> Cancel;
    PageFetchTag Tag;
    PageFetchOutcome Outcome;
    FileSystem::FileRead Read;             // a store page read on its store's read queue
    FileSystem::FileReadResult ReadResult; // written by the queue before its continuation runs
    std::atomic<bool> Ended{false};
    std::atomic<uint32> Holders{0};
};

// The fetches of one fetcher, kept alive by the fetcher and by every fetch in flight.
struct FetchState
{
    std::mutex Mutex;
    std::vector<PendingPageFetch*> Ended;  // under Mutex: the fetches whose last holder let go
    std::vector<PendingPageFetch*> Taking; // the owner's thread: swapped with Ended by Finished
    // New and Delete run on the owner's thread. The pool destroys the fetches nobody took.
    Memory::ObjectPool<PendingPageFetch> Fetches{"PageStreaming.PageFetches"};
};

bool IsSet(const std::shared_ptr<std::atomic<bool>>& cancel)
{
    return cancel && cancel->load(std::memory_order_acquire);
}

// One reference to a fetch in flight, held by each callback that can end it. It is one pointer, so a
// callback that holds only this fits in std::function's own storage. The last holder to go queues the
// fetch for Finished, ended as cancelled if nothing ended it (a fetch job dropped without running).
class PageFetchHolder
{
public:
    explicit PageFetchHolder(PendingPageFetch& fetch) noexcept
        : m_Fetch(&fetch)
    {
        m_Fetch->Holders.fetch_add(1, std::memory_order_relaxed);
    }

    PageFetchHolder(const PageFetchHolder& other) noexcept
        : m_Fetch(other.m_Fetch)
    {
        m_Fetch->Holders.fetch_add(1, std::memory_order_relaxed);
    }

    PageFetchHolder& operator=(const PageFetchHolder&) = delete;

    ~PageFetchHolder()
    {
        if (m_Fetch->Holders.fetch_sub(1, std::memory_order_acq_rel) != 1)
            return;
        End("the page fetch was cancelled", false);
        // A queued fetch holds no state: the state may go with the fetcher, and its pool with the fetch.
        const std::shared_ptr<FetchState> state = std::move(m_Fetch->State);
        std::lock_guard lock(state->Mutex);
        state->Ended.push_back(m_Fetch);
    }

    PendingPageFetch& Fetch() const { return *m_Fetch; }

    void End(std::string_view error, bool absent) const
    {
        if (m_Fetch->Ended.exchange(true))
            return;
        m_Fetch->Outcome.Error = error;
        m_Fetch->Outcome.Absent = absent;
    }

    void Take(PageFetchOutcome outcome) const
    {
        if (!m_Fetch->Ended.exchange(true))
            m_Fetch->Outcome = std::move(outcome);
    }

private:
    PendingPageFetch* m_Fetch;
};

// The page of `holder`'s fetch, from any source, on the calling thread.
void RunFetch(const PageFetchHolder& holder)
{
    PendingPageFetch& fetch = holder.Fetch();
    if (IsSet(fetch.Cancel))
    {
        holder.End("the stream was restarted", false);
        return;
    }
    holder.Take(FetchPage(fetch.Source, fetch.Address));
}

// Decodes the stored bytes of a store page that the store's read queue read, on a Background job.
void DecodeStoreRead(const PageFetchHolder& holder)
{
    PendingPageFetch& fetch = holder.Fetch();
    const FileSystem::FileReadResult& read = fetch.ReadResult;
    if (read.Status == FileSystem::FileReadStatus::Cancelled)
    {
        holder.End(IsSet(fetch.Cancel) ? "the stream was restarted" : "the page fetch was cancelled", false);
        return;
    }
    auto payload = std::make_shared<std::vector<uint8>>();
    if (read.Status != FileSystem::FileReadStatus::Complete ||
        !fetch.Source.Store->DecodePayload(fetch.Address, read.Bytes, *payload))
    {
        holder.End("the page store could not be read", false);
        return;
    }
    PageFetchOutcome outcome;
    outcome.Address = fetch.Address;
    outcome.Bytes = std::move(payload);
    holder.Take(std::move(outcome));
}

// Queues the read of a store page on `reads`; the continuation decodes it. An absent page ends here,
// before any read, as FetchPage decides it.
void QueueStoreRead(const PageFetchHolder& holder, FileSystem::FileReadQueue& reads)
{
    PendingPageFetch& fetch = holder.Fetch();
    const PageStoreReader& store = *fetch.Source.Store;
    const PageIndexEntry* entry = store.Layout().FindPresent(fetch.Address);
    if (!entry)
    {
        holder.End({}, true);
        return;
    }
    // The fetch holds the store, so the store's path stays in place until the continuation runs.
    fetch.Read = FileSystem::FileRead{&store.File(), store.BaseOffset() + entry->Offset, store.Layout().StoredBytes(*entry)};
    reads.Submit({&fetch.Read, 1}, {&fetch.ReadResult, 1}, JobSystem::JobPriority::Background, fetch.Cancel,
                 [holder]() { DecodeStoreRead(holder); });
}

// Page `address` of every plane of `source`, the planes' bytes one after the other. A single plane's
// bytes are returned as read.
PageFetchOutcome FetchPlanes(const PageSource& source, const PageAddress& address)
{
    if (source.Planes.size() == 1u)
        return source.Planes.front()->Fetch(address);
    PageFetchOutcome outcome;
    outcome.Address = address;
    auto payload = std::make_shared<std::vector<uint8>>();
    payload->reserve(source.PayloadBytes());
    for (const std::shared_ptr<const PageStoreAccess>& plane : source.Planes)
    {
        PageFetchOutcome own = plane->Fetch(address);
        if (!own.Bytes)
        {
            own.Address = address;
            return own;
        }
        payload->insert(payload->end(), own.Bytes->begin(), own.Bytes->end());
    }
    outcome.Bytes = std::move(payload);
    return outcome;
}

// Page `address` of `planes`, generated on the calling thread: a plane of texels is filled in its
// place in the payload; a Bc5 plane is filled as its two channels, then encoded to its blocks here.
PageFetchOutcome FetchGeneratedPlanes(const GeneratedPagePlanes& planes, uint32 payloadBytes, const PageAddress& address)
{
    PageFetchOutcome outcome;
    outcome.Address = address;
    auto payload = std::make_shared<std::vector<uint8>>(payloadBytes);
    std::vector<std::vector<uint8>> unencoded(planes.Formats.size());
    std::vector<std::span<uint8>> spans;
    spans.reserve(planes.Formats.size());
    std::size_t offset = 0;
    for (std::size_t plane = 0; plane < planes.Formats.size(); ++plane)
    {
        const PageFieldFormat format = planes.Formats[plane];
        const uint32 stride = PageStrideTexels(format);
        const std::size_t texelBytes = static_cast<std::size_t>(stride) * stride * PageTexelBytes(format);
        if (IsBlockFormat(format))
        {
            unencoded[plane].resize(texelBytes);
            spans.push_back(unencoded[plane]);
        }
        else
            spans.emplace_back(payload->data() + offset, texelBytes);
        offset += PagePayloadBytes(format);
    }
    if (!planes.Fill(address, spans))
    {
        outcome.Absent = true; // outside the generated pyramid
        return outcome;
    }
    const Bc5PageCodec codec;
    EncodedPage encoded;
    offset = 0;
    for (std::size_t plane = 0; plane < planes.Formats.size(); ++plane)
    {
        const PageFieldFormat format = planes.Formats[plane];
        if (IsBlockFormat(format))
        {
            assert(format == PageFieldFormat::Bc5 && "a generated block plane is Bc5");
            codec.Encode(address.Level, unencoded[plane], PageFootprint{}, encoded);
            std::copy(encoded.Bytes.begin(), encoded.Bytes.end(), payload->begin() + static_cast<std::ptrdiff_t>(offset));
        }
        offset += PagePayloadBytes(format);
    }
    outcome.Bytes = std::move(payload);
    return outcome;
}

} // namespace

struct PageFetcher::Shared : FetchState
{
};

PageFetcher::PageFetcher(FileSystem::FileReadQueue* reads, uint32 loadsInFlight)
    : m_Reads(reads)
    , m_Shared(std::make_shared<Shared>())
{
    m_Shared->Ended.reserve(loadsInFlight);
    m_Shared->Taking.reserve(loadsInFlight);
}

PageFetcher::~PageFetcher() = default;

void PageFetcher::Fetch(const PageSource& source, const PageAddress& address,
                        std::shared_ptr<std::atomic<bool>> cancel, const PageFetchTag& tag)
{
    PendingPageFetch& fetch = *m_Shared->Fetches.New();
    fetch.State = m_Shared;
    fetch.Address = address;
    fetch.Cancel = std::move(cancel);
    fetch.Tag = tag;
    fetch.Outcome.Address = address;
    const PageFetchHolder holder(fetch);
    fetch.Source = source;
    if (!m_Reads)
        RunFetch(holder);
    else if (source.Store)
        QueueStoreRead(holder, *m_Reads);
    else
        m_Reads->Pool().Submit([holder]() { RunFetch(holder); }, JobSystem::JobPriority::Background);
}

void PageFetcher::Finished(std::vector<FinishedPageFetch>& finished)
{
    finished.clear();
    FetchState& state = *m_Shared;
    {
        std::lock_guard lock(state.Mutex);
        state.Taking.swap(state.Ended);
    }
    for (PendingPageFetch* fetch : state.Taking)
    {
        finished.push_back(FinishedPageFetch{fetch->Tag, std::move(fetch->Outcome)});
        state.Fetches.Delete(fetch);
    }
    state.Taking.clear();
}

uint32 PageSource::PayloadBytes() const
{
    assert((Store || Generated || !Planes.empty() || GeneratedPlanes) &&
           "a page source has a store, a generated provider, planes or generated planes");
    uint32 bytes = 0;
    if (GeneratedPlanes)
    {
        for (PageFieldFormat format : GeneratedPlanes->Formats)
            bytes += PagePayloadBytes(format);
        return bytes;
    }
    if (Planes.empty())
        return PagePayloadBytes(Store ? Store->Layout().Header.Format : PageFieldFormat::HeightSteps);
    for (const std::shared_ptr<const PageStoreAccess>& plane : Planes)
        bytes += PagePayloadBytes(plane->Format());
    return bytes;
}

uint64 PageSource::PlanesVersion() const
{
    uint64 version = 0;
    for (const std::shared_ptr<const PageStoreAccess>& plane : Planes)
        version += plane->Version();
    return version;
}

uint64 NextPageFetchRetryFrame(uint64 frameIndex, uint32 failedAttempts)
{
    constexpr uint32 kMaxRetryFrames = 64;
    return frameIndex + std::min(kMaxRetryFrames, 1u << std::min(failedAttempts, 6u));
}

PageFetchOutcome FetchPage(const PageSource& source, const PageAddress& address)
{
    if (!source.Planes.empty())
        return FetchPlanes(source, address);
    if (source.GeneratedPlanes)
        return FetchGeneratedPlanes(*source.GeneratedPlanes, source.PayloadBytes(), address);
    PageFetchOutcome outcome;
    outcome.Address = address;
    if (source.Store && !source.Store->Layout().FindPresent(address))
    {
        outcome.Absent = true;
        return outcome;
    }
    auto payload = std::make_shared<std::vector<uint8>>();
    if (source.Generated)
    {
        payload->resize(source.PayloadBytes());
        if (source.Generated->FillPage(address, HeightSamples(*payload)))
            outcome.Bytes = std::move(payload);
        else
            outcome.Absent = true; // outside the generated pyramid
        return outcome;
    }
    ByteBuffer stored;
    if (source.Store && source.Store->ReadPageBytes(address, stored) &&
        source.Store->DecodePayload(address, stored, *payload))
        outcome.Bytes = std::move(payload);
    else
        outcome.Error = "the page store could not be read";
    return outcome;
}

} // namespace GameEngine::PageStreaming
