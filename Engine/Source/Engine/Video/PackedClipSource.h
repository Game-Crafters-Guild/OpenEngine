#pragma once

#include "FileSystem/Content/ContentFileReader.h"
#include "Types/Types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>

namespace GameEngine::Video
{

/// The bytes of a clip that is a file of the mounted packed file, read by position for a decoder. The decoder reads
/// from one thread at a time. The first read that fails sets Failed, and the reader logs one error that names the
/// clip; every later read then fails with no read and no line.
class PackedClipSource
{
  public:
    /// The clip at `path` (UTF-8) when the mounted content has it in a packed file; null for a clip that is not packed.
    /// The content is asked first: a packed clip is never read from the disk.
    static std::shared_ptr<PackedClipSource> OpenIfPacked(const std::string& path);

    explicit PackedClipSource(const std::filesystem::path& path);
    ~PackedClipSource();
    PackedClipSource(const PackedClipSource&) = delete;
    PackedClipSource& operator=(const PackedClipSource&) = delete;

    /// The clip's size in bytes; negative when it does not open.
    int64 Size() const { return m_Reader.Size(); }
    /// The clip's file name extension in lower case, with no dot: "mp4". Empty when it has none.
    const std::string& Extension() const { return m_Extension; }
    /// As ContentFileReader::ReadAt.
    int64 ReadAt(uint64 offset, void* out, uint64 bytes);
    /// Reads the `bytes` bytes at `offset` into `block`, one block at a time, and gives each block to `give`. Asks
    /// `wanted` before each block and stops when it says no, so that a request cancelled in the middle reads no more.
    /// Returns the bytes given; -1 when a read failed.
    int64 ReadInBlocks(uint64 offset, uint64 bytes, std::span<uint8> block, const std::function<bool()>& wanted,
                       const std::function<void(const uint8* bytes, uint64 count)>& give);
    /// True after a read failed: the decoder treats the clip as ended.
    bool Failed() const { return m_Failed.load(std::memory_order_acquire); }

  private:
    FileSystem::ContentFileReader m_Reader;
    std::string m_Extension;
    std::atomic<bool> m_Failed{false};
};

/// The counts of the packed clip reads of this process while a test watches them.
struct PackedClipReadCounts
{
    std::atomic<int64> LiveSources{0};       ///< PackedClipSource objects made, less those destroyed
    std::atomic<uint64> BytesRead{0};        ///< bytes that the sources gave
    std::atomic<uint64> LargestAnswer{0};    ///< most bytes given to one request of a decoder
    std::atomic<uint64> OffQueueRequests{0}; ///< macOS: requests that came on a queue that is not the clip's own

    void NoteAnswer(uint64 bytes)
    {
        uint64 largest = LargestAnswer.load();
        while (bytes > largest && !LargestAnswer.compare_exchange_weak(largest, bytes))
        {
        }
    }
};

/// The counts that the reads add to: null in a game, so that a game counts nothing.
PackedClipReadCounts* WatchedPackedClipReads();
/// Makes every packed clip read add to `counts` until the next call; null stops the counting. `counts` outlives every
/// player that was loaded while it was watched.
void WatchPackedClipReadsForTests(PackedClipReadCounts* counts);

} // namespace GameEngine::Video
