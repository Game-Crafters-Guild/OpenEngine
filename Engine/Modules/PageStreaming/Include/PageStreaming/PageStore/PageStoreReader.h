#pragma once

#include "PageStreaming/PageStore/PageStoreFormat.h"

#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace GameEngine
{
class ByteBuffer;
}

namespace GameEngine::FileSystem
{
class ContentFileReader;
struct FileRead;
}

namespace GameEngine::PageStreaming
{

class PageCodec;

/// Reads one page store: a .gepage file, or one field of a terrain container (.geterrain) at the
/// field's offset: the entry of the mounted content's packed file when it has one, else the file on disk.
/// The layout is read and validated once at Open. Pages are read by position, so every page call may
/// run on any thread at once. A PageFetcher with a file read queue reads pages on that queue as PageRead
/// gives them; a loose file removed after Open fails those reads.
class PageStoreReader
{
public:
    PageStoreReader();
    ~PageStoreReader();

    PageStoreReader(const PageStoreReader&) = delete;
    PageStoreReader& operator=(const PageStoreReader&) = delete;

    /// Opens the `kind` store at `baseOffset` of `file`, occupying the rest of the file or
    /// `storeBytes` when non-zero. Returns an empty string, else the reason (the reader stays
    /// closed); a store whose format and filter are not `kind`'s is refused.
    std::string Open(const std::filesystem::path& file, PageFieldKind kind, uint64 baseOffset = 0,
                     uint64 storeBytes = 0);

    bool IsOpen() const { return m_IsOpen; }
    const PageStoreLayout& Layout() const { return m_Layout; }
    const std::filesystem::path& File() const { return m_File; }
    /// Where the store starts in File(); a page's file position is BaseOffset() + its entry's Offset.
    uint64 BaseOffset() const { return m_BaseOffset; }

    /// The file read queue's read of the stored bytes of `entry`, a present page of Layout(): File() at the page's
    /// position, with the packed file's entry that the store reads, so the queue does not look up the path. The
    /// store keeps both in place while it lives.
    FileSystem::FileRead PageRead(const PageIndexEntry& entry) const;

    /// Reads a present page's stored bytes. False, with `outBytes` empty, when the page is absent
    /// or the read fails.
    bool ReadPageBytes(const PageAddress& address, ByteBuffer& outBytes) const;

    /// Reads and decodes a present page into its samples with the store's codec: PageStrideTexels(format)^2
    /// samples of PageTexelBytes(format) bytes, row-major, apron included. False when the page is
    /// absent, `outSamples` is not the page's size, or the read fails.
    bool ReadPageSamples(const PageAddress& address, std::span<uint8> outSamples) const;

    /// A present page's loaded bytes from its stored bytes `stored`: PagePayloadBytes(format) bytes,
    /// the codec's samples, or a block format's blocks as stored. False when the page is absent or
    /// `stored` is not its stored size.
    bool DecodePayload(const PageAddress& address, std::span<const uint8> stored, std::vector<uint8>& outPayload) const;

private:
    std::filesystem::path m_File;
    uint64 m_BaseOffset = 0;
    PageStoreLayout m_Layout;
    bool m_IsOpen = false;
    std::unique_ptr<FileSystem::ContentFileReader> m_Reader;
    std::unique_ptr<PageCodec> m_Codec;
};

} // namespace GameEngine::PageStreaming
