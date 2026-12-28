#include "PageStreaming/PageStore/PageStoreReader.h"

#include "PageCodec.h"
#include "PageStoreSerialization.h"

#include "FileSystem/Content/ContentFileReader.h"
#include "FileSystem/FileReadQueue.h"
#include "Logger/Logger.h"
#include "Types/ByteBuffer.h"
#include "Types/PathUtils.h"

#include <utility>

namespace GameEngine::PageStreaming
{

namespace
{

// Reads the layout of the store at `baseOffset` of the open `reader` of `file`. Empty, else the reason.
std::string ReadLayout(FileSystem::ContentFileReader& reader, const std::filesystem::path& file, PageFieldKind kind,
                       uint64 baseOffset, uint64 storeBytes, PageStoreLayout& out)
{
    const int64 fileBytes = reader.Size();
    if (fileBytes < 0)
        return "the page store " + PathToUtf8(file) + " could not be opened";
    if (baseOffset > static_cast<uint64>(fileBytes))
        return "the page store " + PathToUtf8(file) + " is shorter than its offset";
    uint64 available = static_cast<uint64>(fileBytes) - baseOffset;
    if (storeBytes != 0)
    {
        if (storeBytes > available)
            return "the page store in " + PathToUtf8(file) + " is truncated";
        available = storeBytes;
    }
    if (std::string reason = ReadPageStoreHead(reader, kind, baseOffset, available, out); !reason.empty())
        return reason + " (" + PathToUtf8(file) + ")";
    return {};
}

// True when the open file gives no byte. On the web a save replaced it after its open (SharedFileRead.h).
bool RefusesReads(FileSystem::ContentFileReader& reader, uint64 offset)
{
    uint8 first = 0;
    return reader.Size() >= 0 && reader.ReadAt(offset, &first, sizeof(first)) < 0;
}

} // namespace

PageStoreReader::PageStoreReader() = default;
PageStoreReader::~PageStoreReader() = default;

std::string PageStoreReader::Open(const std::filesystem::path& file, PageFieldKind kind, uint64 baseOffset,
                                  uint64 storeBytes)
{
    m_IsOpen = false;
    m_Layout = {};
    auto reader = std::make_unique<FileSystem::ContentFileReader>(file);
    PageStoreLayout layout;
    std::string reason = ReadLayout(*reader, file, kind, baseOffset, storeBytes, layout);
    if (!reason.empty() && RefusesReads(*reader, baseOffset))
    {
        reader = std::make_unique<FileSystem::ContentFileReader>(file);
        reason = ReadLayout(*reader, file, kind, baseOffset, storeBytes, layout);
        if (reason.empty())
            Logger::Log::Info("Page stores: {} was opened again, because a save replaced it during its open",
                              PathToUtf8(file));
    }
    if (!reason.empty())
        return reason;

    m_File = file;
    m_BaseOffset = baseOffset;
    m_Codec = MakePageCodec(layout.Header);
    m_Layout = std::move(layout);
    m_Reader = std::move(reader);
    m_IsOpen = true;
    return {};
}

FileSystem::FileRead PageStoreReader::PageRead(const PageIndexEntry& entry) const
{
    FileSystem::FileRead read{&m_File, m_BaseOffset + entry.Offset, m_Layout.StoredBytes(entry)};
    read.Packed = m_Reader->Packed();
    return read;
}

bool PageStoreReader::ReadPageBytes(const PageAddress& address, ByteBuffer& outBytes) const
{
    outBytes = {};
    const PageIndexEntry* entry = m_IsOpen ? m_Layout.FindPresent(address) : nullptr;
    if (!entry)
        return false;
    ByteBuffer bytes(m_Layout.StoredBytes(*entry));
    if (m_Reader->ReadAt(m_BaseOffset + entry->Offset, bytes.Data(), bytes.Size()) != static_cast<int64>(bytes.Size()))
        return false;
    outBytes = std::move(bytes);
    return true;
}

bool PageStoreReader::ReadPageSamples(const PageAddress& address, std::span<uint8> outSamples) const
{
    const uint32 stride = PageStrideTexels(m_Layout.Header.Format);
    ByteBuffer bytes;
    if (outSamples.size() != static_cast<std::size_t>(stride) * stride * PageTexelBytes(m_Layout.Header.Format) ||
        !ReadPageBytes(address, bytes))
        return false;
    m_Codec->Decode(address.Level, *m_Layout.FindPresent(address), bytes, outSamples);
    return true;
}

bool PageStoreReader::DecodePayload(const PageAddress& address, std::span<const uint8> stored,
                                    std::vector<uint8>& outPayload) const
{
    const PageIndexEntry* entry = m_IsOpen ? m_Layout.FindPresent(address) : nullptr;
    if (!entry || stored.size() != m_Layout.StoredBytes(*entry))
        return false;
    DecodePagePayload(*m_Codec, m_Layout.Header.Format, address.Level, *entry, stored, outPayload);
    return true;
}

} // namespace GameEngine::PageStreaming
