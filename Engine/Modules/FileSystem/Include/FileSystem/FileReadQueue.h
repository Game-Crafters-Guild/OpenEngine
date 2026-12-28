#pragma once

#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/FileFacts.h"
#include "Types/ByteBuffer.h"
#include "Types/Types.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace JobSystem
{
class JobChannel;
class WorkStealingThreadPool;
enum class JobPriority : std::uint8_t;
} // namespace JobSystem

namespace GameEngine::FileSystem
{

/// When a read tries its file again.
enum class ReadRetry : uint8
{
    None,       ///< one try; a try opens the file once more when the system refuses to read it (SharedFileRead.h)
    SaveWindow, ///< for a file that a save can replace during the read: a try that does not complete is tried
                ///< again, at most 5 tries 10 ms apart; a complete try that gets no byte (an empty file) gets one
                ///< more try after 10 ms, then the read fails
};

/// What a read gives back for its range.
enum class ReadWant : uint8
{
    Bytes,   ///< the bytes, in FileReadResult::Bytes
    Fnv1a64, ///< their FNV-1a-64 hash from kFnv1a64OffsetBasis (Types/Fnv1a.h), in FileReadResult::Digest; the read
             ///< folds the bytes through one fixed buffer and keeps no copy of them
};

/// One read: `Bytes` bytes of the file at `*Path`, from byte `Offset`, or, when `Bytes` is kToEnd, every byte
/// from `Offset` to the end of the file, with the size the file has when the read opens it. The caller owns the path.
/// The path can hold another file than at the caller's last read: a caller that took `Offset` out of the file compares
/// the facts.
struct FileRead
{
    static constexpr uint64 kToEnd = ~uint64{0};

    const std::filesystem::path* Path = nullptr;
    uint64 Offset = 0;
    uint64 Bytes = 0;
    ReadRetry Retry = ReadRetry::None;
    ReadWant Want = ReadWant::Bytes;
    /// When set, the read first reads the file's facts (ReadFileFacts); equal facts end it Unchanged and the
    /// file is not opened for reading.
    std::optional<FileFacts> SkipIfFactsEqual;
    /// The file as an archive of the mounted content holds it, found by the caller, or null: the read then looks up
    /// `*Path`. The caller keeps it in place as it keeps the path; its Archive keeps the archive open across a
    /// MountContent. A Complete read of it gives no Facts, so it makes no text.
    const ContentSources::PackedFile* Packed = nullptr;
};

/// How one read of a batch ended.
enum class FileReadStatus : uint8
{
    Complete,  ///< every byte of the range was read
    Unchanged, ///< not read: the file's facts equal FileRead::SkipIfFactsEqual
    Absent,    ///< no file is at the path
    Failed,    ///< the file did not open, or the range goes past its end ("Short read"), or the read failed or threw,
               ///< or a SaveWindow read got no byte
    Cancelled, ///< not read: the batch was cancelled before the read or between two tries of a SaveWindow read,
               ///< or the queue or the job system stopped first
};

/// The outcome of one FileRead: its bytes (or their digest) when Complete, else why there are none.
struct FileReadResult
{
    FileReadStatus Status = FileReadStatus::Failed;
    /// The bytes of the range when Complete and the read wants Bytes; empty for a digest.
    ByteBuffer Bytes;
    /// The hash of the range when Complete and the read wants Fnv1a64.
    std::optional<uint64> Digest;
    /// The facts of the file the read held, read after its last byte: a file that grew during the read has a
    /// larger Size than the range. Set when Complete (not for a FileRead::Packed read), and when Unchanged (the facts
    /// it compared).
    FileFacts Facts;
    std::string Error;
};

/// Reads ranges of files on the job system's "File reads" channel, two batches at once, so a read that waits
/// on the disk holds a blocking thread and never a compute worker. A read opens, reads and closes its file in
/// one job. One per process, constructed after the job system and destroyed before it.
class FileReadQueue
{
  public:
    explicit FileReadQueue(::JobSystem::WorkStealingThreadPool& jobSystem);
    ~FileReadQueue();
    FileReadQueue(const FileReadQueue&) = delete;
    FileReadQueue& operator=(const FileReadQueue&) = delete;

    /// The job system the reads and their continuations run on.
    ::JobSystem::WorkStealingThreadPool& Pool() const;

    /// Queues the batch `reads` at `priority` (Awaited, then Normal, then Background; FIFO within one) and writes
    /// the outcome of reads[i] to results[i] (the same size). `continuation` runs once, on the job system at
    /// `priority`, after every result is written. The caller keeps `reads`, their paths and `results` in place
    /// until then. A set `cancel` (may be null), the job system's shutdown or the queue's destructor completes
    /// each read not yet started Cancelled; a set `cancel` also ends a SaveWindow read Cancelled between tries.
    void Submit(std::span<const FileRead> reads, std::span<FileReadResult> results, ::JobSystem::JobPriority priority,
                std::shared_ptr<const std::atomic<bool>> cancel, std::function<void()> continuation);

    /// Runs the batch `reads` on the calling thread and writes the outcome of reads[i] to results[i] (the same
    /// size), beside the two batches that the queue reads at once: for a thread that must have the bytes before it
    /// can go on. The queue's destructor, the job system's shutdown and a set `cancel` (may be null) act as in Submit.
    void ReadOnThisThread(std::span<const FileRead> reads, std::span<FileReadResult> results,
                          const std::atomic<bool>* cancel);

    /// Test hook: run `hook` on the read job just before each try of each read of a batch. Set it before
    /// the first Submit. Pass an empty function to clear it.
    void SetBeforeReadHookForTests(std::function<void(const FileRead&)> hook);

    /// Test hook: run `hook` on the read job at each open of a file, after the read takes its size and before it
    /// reads the first byte. Set it before the first Submit. Pass an empty function to clear it.
    void SetAfterOpenHookForTests(std::function<void(const FileRead&)> hook);

    /// Test hook: run `hook` on the read job after each try of each read of a batch, with the try's result
    /// (its bytes are the buffer the result keeps). Set it before the first Submit. Pass an empty function to clear it.
    void SetAfterReadHookForTests(std::function<void(const FileRead&, const FileReadResult&)> hook);

  private:
    struct State;

    std::shared_ptr<State> m_State;
    std::unique_ptr<::JobSystem::JobChannel> m_Channel; // "File reads"
};

} // namespace GameEngine::FileSystem
