#include "PageStreaming/PageStore/PageStoreAccess.h"

#include "PageCodec.h"

#include "PageStreaming/PageLoader.h"
#include "PageStreaming/PageStore/PageStoreReader.h"
#include "Types/ByteBuffer.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <mutex>

namespace GameEngine::PageStreaming
{

PageStoreAccess::PageStoreAccess(PageFieldKind kind, const PageStoreHeader& shape)
    : m_Kind(kind)
    , m_Shape(shape)
    , m_Levels(BuildPageStoreLevels(shape.SamplesX, shape.SamplesZ))
{
    m_Writer.TrackUncommitted(true);
}

PageStoreAccess::~PageStoreAccess() = default;

bool PageStoreAccess::MatchesShape(const PageStoreLayout& layout) const
{
    return layout.Header.Format == m_Shape.Format && layout.Header.FaceCount == m_Shape.FaceCount &&
           layout.Header.SamplesX == m_Shape.SamplesX && layout.Header.SamplesZ == m_Shape.SamplesZ;
}

PageFetchOutcome PageStoreAccess::Fetch(const PageAddress& address) const
{
    PageFetchOutcome outcome;
    outcome.Address = address;
    ByteBuffer stored;
    auto payload = std::make_shared<std::vector<uint8>>();
    std::shared_lock lock(m_Mutex);
    if (m_Writing)
    {
        PageIndexEntry entry;
        if (m_Writer.ReadPage(address, stored, entry))
        {
            DecodePagePayload(*m_WriterCodec, m_Shape.Format, address.Level, entry, stored, *payload);
            outcome.Bytes = std::move(payload);
        }
        else if (entry.Offset == 0)
            outcome.Absent = true;
        else
            outcome.Error = "the page store being baked could not be read";
        return outcome;
    }
    if (!m_Reader || !m_Reader->Layout().FindPresent(address))
    {
        outcome.Absent = true;
        return outcome;
    }
    if (m_Reader->ReadPageBytes(address, stored) && m_Reader->DecodePayload(address, stored, *payload))
        outcome.Bytes = std::move(payload);
    else
        outcome.Error = "the page store could not be read";
    return outcome;
}

void PageStoreAccess::AddChange(std::optional<std::vector<PageAddress>> pages)
{
    std::lock_guard lock(m_ChangesMutex);
    const uint64 version = m_Version.load(std::memory_order_relaxed) + 1u;
    m_Changes.push_back(ReadableChange{version, std::move(pages)});
    if (m_Changes.size() > kReadableChangesKept)
        m_Changes.pop_front();
    m_Version.store(version, std::memory_order_release);
}

uint64 PageStoreAccess::ReadableSince(uint64 since, std::vector<PageAddress>& outPages, bool& outWhole) const
{
    std::lock_guard lock(m_ChangesMutex);
    const uint64 version = m_Version.load(std::memory_order_relaxed);
    if (version == since)
        return version;
    if (m_Changes.empty() || m_Changes.front().Version > since + 1u)
        outWhole = true; // the changes after `since` are not all kept
    for (const ReadableChange& change : m_Changes)
    {
        if (change.Version <= since)
            continue;
        if (change.Pages)
            outPages.insert(outPages.end(), change.Pages->begin(), change.Pages->end());
        else
            outWhole = true;
    }
    return version;
}

std::string PageStoreAccess::PublishLocked(const std::filesystem::path& file)
{
    m_Reader.reset();
    auto reader = std::make_unique<PageStoreReader>();
    if (std::string error = reader->Open(file, m_Kind); !error.empty())
        return error;
    if (!MatchesShape(reader->Layout()))
        return "the page store " + PathToUtf8(file) + " is for another lattice";
    m_Reader = std::move(reader);
    AddChange(std::nullopt);
    return {};
}

std::string PageStoreAccess::Publish(const std::filesystem::path& file)
{
    std::unique_lock lock(m_Mutex);
    if (m_Writing)
        return "the page store " + PathToUtf8(m_File) + " is being written: finish it first";
    return PublishLocked(file);
}

std::string PageStoreAccess::Create(const std::filesystem::path& target, PageStoreLayout layout)
{
    if (!MatchesShape(layout))
        return "the page store " + PathToUtf8(target) + " is for another lattice";
    std::unique_lock lock(m_Mutex);
    m_Reader.reset();
    m_WriterCodec = MakePageCodec(layout.Header);
    m_File = target;
    std::string error = m_Writer.Create(target, std::move(layout));
    m_Writing = error.empty();
    return error;
}

std::string PageStoreAccess::OpenForPatch(const std::filesystem::path& file, PageStoreLayout layout)
{
    if (!MatchesShape(layout))
        return "the page store " + PathToUtf8(file) + " is for another lattice";
    std::unique_lock lock(m_Mutex);
    // The patch moves the pages of the file that the reader holds open.
    m_Reader.reset();
    m_WriterCodec = MakePageCodec(layout.Header);
    m_File = file;
    std::string error = m_Writer.OpenForPatch(file, file, std::move(layout));
    m_Writing = error.empty();
    if (!m_Writing)
    {
        m_Writer.Abandon();
        PublishLocked(file);
    }
    return error;
}

std::string PageStoreAccess::AddPresentPages(std::span<const PageAddress> added)
{
    std::unique_lock lock(m_Mutex);
    std::string error = m_Writer.AddPresentPages(added);
    m_Writing = m_Writing && error.empty();
    return error;
}

void PageStoreAccess::CommitPages(std::vector<PageAddress> pages)
{
    if (pages.empty())
        return;
    std::ranges::sort(pages);
    pages.erase(std::ranges::unique(pages).begin(), pages.end());
    AddChange(std::move(pages));
}

void PageStoreAccess::Commit()
{
    std::vector<PageAddress> pages;
    m_Writer.TakeUncommitted(pages);
    CommitPages(std::move(pages));
}

std::string PageStoreAccess::Finish()
{
    std::unique_lock lock(m_Mutex);
    m_Writing = false;
    std::vector<PageAddress> uncommitted;
    m_Writer.TakeUncommitted(uncommitted);
    if (std::string error = m_Writer.Finish(); !error.empty())
        return error;
    if (std::string error = PublishLocked(m_File); !error.empty())
        return error;
    CommitPages(std::move(uncommitted));
    return {};
}

void PageStoreAccess::Close()
{
    std::unique_lock lock(m_Mutex);
    m_Writer.Abandon();
    m_Writing = false;
    m_Reader.reset();
}

} // namespace GameEngine::PageStreaming
