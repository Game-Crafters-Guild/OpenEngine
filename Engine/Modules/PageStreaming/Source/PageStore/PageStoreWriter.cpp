#include "PageStreaming/PageStore/PageStoreWriter.h"

#include "PageCodec.h"
#include "NonInheritedFile.h"
#include "PageStoreSerialization.h"

#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Types/ByteBuffer.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <system_error>

namespace GameEngine::PageStreaming
{
namespace
{

bool Seek(std::FILE* file, uint64 offset)
{
#ifdef _WIN32
    return _fseeki64(file, static_cast<__int64>(offset), SEEK_SET) == 0;
#else
    return fseeko(file, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
}

// The text of a failed open of `opened`, the store's file or folder that `openedRole` names: what, the store, the
// system's reason and, when `opened` is longer than the system opens, its length, the limit and the fix.
std::string OpenFailure(std::string_view what, const std::filesystem::path& store, std::string_view openedRole,
                        const std::filesystem::path& opened, const std::error_code& error)
{
    std::string text = std::string(what) + " at " + PathToUtf8(store) + ": " + error.message();
    const std::string pastLimit = FileSystem::LengthPastTheSystemLimit(opened);
    if (!pastLimit.empty())
        text += "; the path of " + std::string(openedRole) + " is " + pastLimit +
                ": shorten the path of the folder that holds the store";
    return text;
}

} // namespace

PageStoreWriter::~PageStoreWriter()
{
    Abandon();
}

std::string PageStoreWriter::Create(const std::filesystem::path& target, PageStoreLayout layout)
{
    Abandon();
    if (layout.Levels.empty() || layout.Entries.empty())
        return "the page store has no levels";
    m_End = layout.DataOffset();
    std::error_code ec;
    const std::filesystem::path folder = target.parent_path();
    if (!folder.empty())
        std::filesystem::create_directories(FileSystem::ExtendedLengthPath(folder), ec);
    if (ec)
        return OpenFailure("the folder of the page store could not be created", target, "its folder", folder, ec);
    m_Target = target;
    m_Temp = FileSystem::MakeTemporarySiblingPath(target);
    m_File = OpenNonInheritedFile(m_Temp, NonInheritedFileMode::CreateReadWrite, ec);
    if (!m_File)
        return OpenFailure("the page store could not be created", target, "its temporary file", m_Temp, ec);
    m_Layout = std::move(layout);
    m_Failed = false;
    return {};
}

std::string PageStoreWriter::OpenForPatch(const std::filesystem::path& existing, const std::filesystem::path& target,
                                          PageStoreLayout layout)
{
    Abandon();
    m_Target = target;
    m_Temp = FileSystem::MakeTemporarySiblingPath(target);
    std::error_code ec;
    std::filesystem::path extendedExisting;
    std::filesystem::path extendedTemp;
    const std::filesystem::path& systemExisting = FileSystem::SystemPathOf(existing, extendedExisting);
    const std::uintmax_t keptBytes = std::filesystem::file_size(systemExisting, ec);
    if (!ec)
        std::filesystem::rename(systemExisting, FileSystem::SystemPathOf(m_Temp, extendedTemp), ec);
    if (ec)
        return "the previous page store could not be moved aside for patching: " + ec.message();
    m_Existing = existing;
    m_KeptBytes = keptBytes;
    m_File = OpenNonInheritedFile(m_Temp, NonInheritedFileMode::OpenReadWrite, ec);
    if (!m_File)
        return OpenFailure("the previous page store could not be opened for patching", target, "its temporary file",
                           m_Temp, ec);
    m_End = layout.TotalBytes();
    m_Layout = std::move(layout);
    m_Failed = false;
    if (!MovePagesUnderHead())
    {
        Abandon();
        return "the page store could not move its pages for a larger index (is the disk full?)";
    }
    return {};
}

std::string PageStoreWriter::AddPresentPages(std::span<const PageAddress> added)
{
    if (!m_File)
        return "no page store is being written";
    std::optional<PageStoreLayout> grown = PageStreaming::AddPresentPages(m_Layout, added);
    if (!grown)
    {
        Abandon();
        return "a page to add is outside the page store's levels";
    }
    m_Layout = std::move(*grown);
    if (!MovePagesUnderHead())
    {
        Abandon();
        return "the page store could not move its pages for a larger index (is the disk full?)";
    }
    return {};
}

bool PageStoreWriter::MovePagesUnderHead()
{
    // A layout with more present pages has a longer index: the pages its head now covers move to
    // the end of the store.
    const uint64 dataOffset = m_Layout.DataOffset();
    m_End = std::max(m_End, dataOffset);
    std::vector<uint8> bytes;
    for (PageIndexEntry& entry : m_Layout.Entries)
    {
        if (entry.Offset == 0 || entry.Offset >= dataOffset)
            continue;
        bytes.resize(m_Layout.StoredBytes(entry));
        if (!ReadAt(entry.Offset, bytes.data(), bytes.size()) || !WriteAt(m_End, bytes.data(), bytes.size()))
            return false;
        entry.Offset = m_End;
        m_End += bytes.size();
    }
    return true;
}

bool PageStoreWriter::WritePage(const PageAddress& address, const EncodedPage& page)
{
    const std::optional<std::size_t> index = m_Layout.PresentIndex(address);
    const bool wide = (page.Flags & kPageWideWords) != 0;
    if (!index || page.Bytes.size() != PageStoredBytes(m_Layout.Header.Format, wide) ||
        (wide && m_Layout.Header.Format != PageFieldFormat::HeightSteps))
        return false;
    PageIndexEntry& entry = m_Layout.Entries[*index];
    // A page keeps its slot while its size does; a new page, or one whose size changed, goes at the
    // end of the store (a patch leaves the old slot's bytes unused).
    std::lock_guard lock(m_FileMutex);
    const bool sameStored = entry.Offset != 0 && entry.Flags == page.Flags && entry.Hash == page.Hash &&
                            entry.MinWord == page.MinWord && entry.MaxWord == page.MaxWord;
    if (entry.Offset == 0 || m_Layout.StoredBytes(entry) != page.Bytes.size())
    {
        entry.Offset = m_End;
        m_End += page.Bytes.size();
    }
    entry.Flags = page.Flags;
    entry.Hash = page.Hash;
    entry.MinWord = page.MinWord;
    entry.MaxWord = page.MaxWord;
    if (!WriteAtLocked(entry.Offset, page.Bytes.data(), page.Bytes.size()))
        return false;
    if (m_TrackUncommitted && !sameStored)
        m_Uncommitted.push_back(address);
    return true;
}

void PageStoreWriter::TrackUncommitted(bool track)
{
    std::lock_guard lock(m_FileMutex);
    m_TrackUncommitted = track;
    if (!track)
        m_Uncommitted.clear();
}

void PageStoreWriter::TakeUncommitted(std::vector<PageAddress>& out)
{
    std::lock_guard lock(m_FileMutex);
    out.swap(m_Uncommitted);
    m_Uncommitted.clear();
}

bool PageStoreWriter::ReadPage(const PageAddress& address, ByteBuffer& outBytes, PageIndexEntry& outEntry) const
{
    outBytes = {};
    outEntry = {};
    const PageIndexEntry* entry = m_Layout.FindPresent(address);
    if (!entry)
        return false;
    // A WritePage on another thread changes the entry under the same lock.
    std::lock_guard lock(m_FileMutex);
    outEntry = *entry;
    if (outEntry.Offset == 0)
        return false;
    ByteBuffer bytes(m_Layout.StoredBytes(outEntry));
    if (!ReadAtLocked(outEntry.Offset, bytes.Data(), bytes.Size()))
        return false;
    outBytes = std::move(bytes);
    return true;
}

std::string PageStoreWriter::Finish()
{
    if (!m_File)
        return "no page store is being written";
    for (const PageIndexEntry& entry : m_Layout.Entries)
        if (entry.Offset == 0)
        {
            Abandon();
            return "the page store was finished with a present page never written";
        }
    const std::vector<uint8> head = SerializePageStoreHead(m_Layout);
    const bool written = !m_Failed && WriteAt(0, head.data(), head.size()) && std::fflush(m_File) == 0;
    const bool closed = std::fclose(m_File) == 0;
    m_File = nullptr;
    if (!written || !closed)
    {
        Abandon();
        return "the page store could not be written to " + PathToUtf8(m_Target) + " (is the disk full?)";
    }
    std::string reason;
    const bool isPublished = FileSystem::PublishFile(m_Temp, m_Target, &reason);
    m_Temp.clear(); // PublishFile removed it, or keeps it because it has the only pages
    if (!isPublished)
    {
        Abandon();
        return "the page store could not be put in place at " + PathToUtf8(m_Target) + ": " + reason;
    }
    m_Existing.clear();
    {
        std::lock_guard lock(m_FileMutex);
        m_Uncommitted.clear();
    }
    return {};
}

void PageStoreWriter::Abandon()
{
    {
        std::lock_guard lock(m_FileMutex);
        m_Uncommitted.clear();
    }
    if (m_File)
    {
        std::fclose(m_File);
        m_File = nullptr;
    }
    if (!m_Temp.empty())
    {
        if (!m_Existing.empty())
        {
            PutBackKeptStore();
        }
        else
        {
            std::error_code ec;
            std::filesystem::path extendedTemp;
            std::filesystem::remove(FileSystem::SystemPathOf(m_Temp, extendedTemp), ec);
        }
        m_Temp.clear();
    }
    m_Existing.clear();
    m_KeptBytes = 0;
}

void PageStoreWriter::PutBackKeptStore()
{
    // Only appended bytes follow the old store: they are cut before the old store goes back.
    std::error_code ec;
    std::filesystem::path extendedTemp;
    const std::filesystem::path& systemTemp = FileSystem::SystemPathOf(m_Temp, extendedTemp);
    const std::uintmax_t bytes = std::filesystem::file_size(systemTemp, ec);
    if (!ec && bytes != m_KeptBytes)
        std::filesystem::resize_file(systemTemp, m_KeptBytes, ec);
    std::string reason;
    if (ec)
    {
        reason = FileSystem::SystemReason(ec);
        std::filesystem::remove(systemTemp, ec);
    }
    // PublishFile decides what stays of the file that it gets: after a refusal it can be the only whole store.
    else if (FileSystem::PublishFile(m_Temp, m_Existing, &reason))
    {
        return;
    }
    Logger::Log::Warning("Page stores: the store {} could not be put back after a failed patch: {}. The next bake "
                         "builds it again.",
                         PathToUtf8(m_Existing), reason);
}

bool PageStoreWriter::WriteAt(uint64 offset, const void* data, std::size_t bytes)
{
    std::lock_guard lock(m_FileMutex);
    return WriteAtLocked(offset, data, bytes);
}

bool PageStoreWriter::WriteAtLocked(uint64 offset, const void* data, std::size_t bytes)
{
    // A write over the old store's bytes makes the moved-aside file a mix of the old store and the new one.
    if (offset < m_KeptBytes && !m_Existing.empty())
        m_Existing.clear();
    const bool ok = m_File && Seek(m_File, offset) && std::fwrite(data, 1, bytes, m_File) == bytes;
    m_Failed = m_Failed || !ok;
    return ok;
}

bool PageStoreWriter::ReadAt(uint64 offset, void* data, std::size_t bytes)
{
    std::lock_guard lock(m_FileMutex);
    return ReadAtLocked(offset, data, bytes);
}

bool PageStoreWriter::ReadAtLocked(uint64 offset, void* data, std::size_t bytes) const
{
    return m_File && Seek(m_File, offset) && std::fread(data, 1, bytes, m_File) == bytes;
}

} // namespace GameEngine::PageStreaming
