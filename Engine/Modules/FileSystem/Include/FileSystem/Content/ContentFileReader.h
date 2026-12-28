#pragma once

#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/SharedFileRead.h"

#include <filesystem>

namespace GameEngine::FileSystem
{

/// A file read by ranges: an entry of a packed file of the game's mounted content (MountedContent), else the file on
/// disk through SharedFileReader. A read is cut at the file's end, because a packed range past it fails. A packed range
/// decodes every part it meets.
class ContentFileReader
{
  public:
    /// The bytes of one part of a packed file: a whole file read in ranges of this size at offsets of its multiples
    /// decodes each part once.
    static constexpr uint64 kPartBytes = uint64{1} << 20;

    /// Opens `path`. A file that neither the mounted content nor the disk has logs nothing; a packed file whose size
    /// cannot be read logs one error.
    explicit ContentFileReader(const std::filesystem::path& path);

    /// The file's size in bytes; negative when it does not open.
    int64 Size() const { return m_Size; }

    /// Reads at most `bytes` bytes at `offset` into `out`: the count read, fewer at the file's end and 0 at or past
    /// it; -1 when the read fails (a packed read logs one error). A read from the disk or of a part stored as is
    /// allocates nothing.
    int64 ReadAt(uint64 offset, void* out, uint64 bytes);

    /// The packed file's entry this reader reads, or null when it reads the disk. It lives as long as the reader.
    const ContentSources::PackedFile* Packed() const { return m_Packed.Archive ? &m_Packed : nullptr; }

  private:
    ContentSources::PackedFile m_Packed;
    SharedFileReader m_Disk;
    int64 m_Size = -1;
};

} // namespace GameEngine::FileSystem
