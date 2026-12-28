#include "FileSystem/FileReadQueue.h"

#include "FileSystem/Content/ContentArchive.h"
#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "JobSystem/JobChannel.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Platform/Thread.h"
#include "SharedFileReadInternal.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <deque>
#include <exception>
#include <mutex>
#include <optional>
#include <utility>

namespace GameEngine::FileSystem
{
namespace
{

// Reads at once: two, the measured knee of small-file reads on NVMe. Change it only on a throughput
// measurement.
constexpr uint32 kReadsAtOnce = 2;

// The order in which the levels are read: the order of the job system's lanes.
constexpr std::array kReadOrder{::JobSystem::JobPriority::Awaited, ::JobSystem::JobPriority::Normal,
                                ::JobSystem::JobPriority::Background};

// The caller owns the reads and the result slots; a queued batch only points to them.
struct QueuedBatch
{
    std::span<const FileRead> Reads;
    std::span<FileReadResult> Results;
    ::JobSystem::JobPriority Priority = ::JobSystem::JobPriority::Background;
    std::shared_ptr<const std::atomic<bool>> Cancel;
    std::function<void()> Continuation;
};

// A SaveWindow read: its tries, and the wait after a try that does not complete or gets no byte.
constexpr int kSaveWindowTries = 5;
constexpr std::chrono::milliseconds kSaveWindowWait{10};

using ReadHook = std::function<void(const FileRead&)>;

// The test hooks of a queue (FileReadQueue::SetBeforeReadHookForTests, SetAfterOpenHookForTests,
// SetAfterReadHookForTests).
struct ReadHooks
{
    ReadHook BeforeEachTry;
    ReadHook AfterOpen;
    std::function<void(const FileRead&, const FileReadResult&)> AfterEachTry;
};

FileReadResult Fail(std::string error)
{
    FileReadResult result;
    result.Error = std::move(error);
    return result;
}

// Absent when no file is at the path, else Failed with `reason`.
FileReadResult NotRead(const std::filesystem::path& path, std::string reason)
{
    if (IsNameTaken(path))
        return Fail(std::move(reason));
    FileReadResult result;
    result.Status = FileReadStatus::Absent;
    result.Error = "no file is at " + PathToUtf8(path);
    return result;
}

// How the read of a range of an open file ended.
enum class RangeRead : uint8
{
    Whole,
    EndedEarly, // the file has fewer bytes than its size at the open
    Refused,    // by the system
};

// Reads `bytes` bytes from `reader` into `result`: into its Bytes, or folded into its Digest through one heap
// buffer of at most kFoldBytes. The buffer is not on the stack: a web blocking thread has a small stack.
// `result` holds the reason for a file that ends early.
RangeRead ReadInto(SharedFileReader& reader, const FileRead& read, uint64 bytes, FileReadResult& result)
{
#ifdef __EMSCRIPTEN__
    // Each read of a file waits two times for the storage's worker, so the web takes few large ones.
    constexpr std::size_t kFoldBytes = 1024 * 1024;
#else
    constexpr std::size_t kFoldBytes = 64 * 1024;
#endif
    const bool digest = read.Want == ReadWant::Fnv1a64;
    ByteBuffer fold;
    if (digest)
        fold = ByteBuffer(static_cast<std::size_t>(std::min<uint64>(bytes, kFoldBytes)));
    else
        result.Bytes = ByteBuffer(static_cast<std::size_t>(bytes));
    uint64 hash = Hashing::kFnv1a64OffsetBasis;
    uint64 done = 0;
    while (done < bytes)
    {
        const uint64 want = digest ? std::min<uint64>(bytes - done, kFoldBytes) : bytes - done;
        uint8* into = digest ? fold.Data() : result.Bytes.Data() + done;
        const int64 got = reader.Read(into, want);
        if (got < 0)
            return RangeRead::Refused;
        if (got == 0)
        {
            result = Fail("Short read: " + PathToUtf8(*read.Path) + " ended during the read");
            return RangeRead::EndedEarly;
        }
        if (digest)
            hash = Hashing::Fnv1a64(fold.Data(), static_cast<std::size_t>(got), hash);
        done += static_cast<uint64>(got);
    }
    if (digest)
        result.Digest = hash;
    return RangeRead::Whole;
}

// Unchanged with the facts it compared when the file's facts equal `facts`, else nullopt.
std::optional<FileReadResult> UnchangedIfFactsEqual(const std::filesystem::path& path, const FileFacts& facts)
{
    std::optional<FileFacts> current = ReadFileFacts(path);
    if (!current || *current != facts)
        return std::nullopt;
    FileReadResult result;
    result.Status = FileReadStatus::Unchanged;
    result.Facts = std::move(*current);
    return result;
}

// The read of `packed`, a file that a packed file of the game's mounted content holds, with the packed file's facts,
// none for a read whose caller found the file (FileRead::Packed). A digest is folded from the range in memory.
FileReadResult ReadPacked(const FileRead& read, const ContentSources::PackedFile& packed, uint64& outRangeBytes)
{
    ByteBuffer bytes;
    FileFacts facts;
    std::string error;
    // A range of no bytes gives the facts alone.
    if (read.SkipIfFactsEqual && packed.Archive->ReadRange(packed.Index, 0, 0, bytes, facts, error) &&
        facts == *read.SkipIfFactsEqual)
    {
        FileReadResult result;
        result.Status = FileReadStatus::Unchanged;
        result.Facts = std::move(facts);
        return result;
    }
    const bool done = read.Packed != nullptr
                          ? packed.Archive->ReadRange(packed.Index, read.Offset, read.Bytes, bytes, error)
                          : packed.Archive->ReadRange(packed.Index, read.Offset, read.Bytes, bytes, facts, error);
    if (!done)
        return Fail(std::move(error));
    FileReadResult result;
    outRangeBytes = bytes.Size();
    if (read.Want == ReadWant::Fnv1a64)
        result.Digest = Hashing::Fnv1a64(bytes.Data(), bytes.Size(), Hashing::kFnv1a64OffsetBasis);
    else
        result.Bytes = std::move(bytes);
    result.Status = FileReadStatus::Complete;
    result.Facts = std::move(facts);
    return result;
}

// One open of the file on the disk: open, read, take the facts of the file it held, close. The handle lives only in
// this call. `outRangeBytes` is the size of the range the read got. nullopt when the system refused to read the file.
std::optional<FileReadResult> OpenAndRead(const FileRead& read, const ReadHook& afterOpen, uint64& outRangeBytes)
{
    const std::filesystem::path& path = *read.Path;
    SharedFileReader reader;
    if (!reader.Open(path))
        return NotRead(path, "the file " + PathToUtf8(path) + " could not be opened");
    // A digest keeps no bytes to check later: a write that changes the file's size, write time or id between the
    // open and the last byte fails the try. A write that keeps the size and lands in the same write-time tick is
    // not seen, as for a record of a whole-file hash.
    const std::optional<FileFacts> factsAtOpen =
        read.Want == ReadWant::Fnv1a64 ? reader.Facts() : std::optional<FileFacts>();
    const int64 size = reader.Size();
    // kToEnd takes the size the file has when it opens.
    const uint64 bytes = read.Bytes == FileRead::kToEnd && size >= 0 && read.Offset <= static_cast<uint64>(size)
                             ? static_cast<uint64>(size) - read.Offset
                             : read.Bytes;
    if (size < 0 || bytes > static_cast<uint64>(size) || read.Offset > static_cast<uint64>(size) - bytes)
        return Fail(read.Bytes == FileRead::kToEnd
                        ? "Short read: " + PathToUtf8(path) + " has no bytes from byte " + std::to_string(read.Offset) + " to its end"
                        : "Short read: " + PathToUtf8(path) + " has no bytes " + std::to_string(read.Offset) + " to " +
                              std::to_string(read.Offset + bytes));
    // A file that was just opened is at byte 0.
    if (read.Offset != 0 && !reader.SeekTo(read.Offset))
        return std::nullopt;
    if (afterOpen)
        afterOpen(read);
    FileReadResult result;
    const RangeRead ended = ReadInto(reader, read, bytes, result);
    if (ended == RangeRead::Refused)
        return std::nullopt;
    if (ended == RangeRead::EndedEarly)
        return result;
    outRangeBytes = bytes;
    // After the last byte: a file that grew during the read has a larger size than the bytes.
    std::optional<FileFacts> facts = reader.Facts();
    if (!facts)
        return std::nullopt;
    if (read.Want == ReadWant::Fnv1a64 && factsAtOpen != facts)
        return Fail("the file " + PathToUtf8(path) + " changed during its digest");
    result.Status = FileReadStatus::Complete;
    result.Facts = std::move(*facts);
    return result;
}

FileReadResult ReadFromDisk(const FileRead& read, const ReadHook& afterOpen, uint64& outRangeBytes)
{
    if (read.SkipIfFactsEqual)
        if (std::optional<FileReadResult> unchanged = UnchangedIfFactsEqual(*read.Path, *read.SkipIfFactsEqual))
            return std::move(*unchanged);
    for (int opens = 0; opens < kOpensOfARead; ++opens)
        if (std::optional<FileReadResult> result = OpenAndRead(read, afterOpen, outRangeBytes))
            return std::move(*result);
    return Fail("the file " + PathToUtf8(*read.Path) + " could not be read");
}

// One try: a packed file's read, else the disk's. A file under the mounted content that no source has and the disk
// lacks too ends with the content's own error, which says what to do. `outRangeBytes` is the size of the range read.
FileReadResult ReadRange(const FileRead& read, const ReadHook& afterOpen, uint64& outRangeBytes)
{
    outRangeBytes = 0;
    if (read.Packed != nullptr)
        return ReadPacked(read, *read.Packed, outRangeBytes);
    const ContentSources& content = MountedContent();
    ContentSources::PackedFile packed;
    const ContentSources::Found found = content.Find(*read.Path, packed);
    if (found == ContentSources::Found::Archive)
        return ReadPacked(read, packed, outRangeBytes);
    FileReadResult result = ReadFromDisk(read, afterOpen, outRangeBytes);
    if (found == ContentSources::Found::Nowhere && result.Status == FileReadStatus::Absent)
        result.Error = content.MessageFor(ContentSources::Read::Missing, *read.Path);
    return result;
}

FileReadResult TryRead(const FileRead& read, const ReadHooks& hooks, uint64& outRangeBytes)
{
    if (hooks.BeforeEachTry)
        hooks.BeforeEachTry(read);
    FileReadResult result = ReadRange(read, hooks.AfterOpen, outRangeBytes);
    if (hooks.AfterEachTry)
        hooks.AfterEachTry(read, result);
    return result;
}

bool IsRaised(const std::atomic<bool>* cancel)
{
    return cancel != nullptr && cancel->load(std::memory_order_acquire);
}

// The wait before the next try of a SaveWindow read; false when `cancel` (may be null) is raised before or
// during the wait.
bool WaitForNextTry(const std::atomic<bool>* cancel)
{
    if (IsRaised(cancel))
        return false;
    Platform::SleepPrecise(kSaveWindowWait);
    return !IsRaised(cancel);
}

FileReadResult Cancelled()
{
    FileReadResult result;
    result.Status = FileReadStatus::Cancelled;
    return result;
}

// Complete and Unchanged end a SaveWindow read; the other outcomes are tried again.
bool EndsTheRead(FileReadStatus status)
{
    return status == FileReadStatus::Complete || status == FileReadStatus::Unchanged;
}

// The read's retry rule around its tries (FileRead::Retry). A raised `cancel` ends it Cancelled between tries.
FileReadResult ReadWithRetry(const FileRead& read, const ReadHooks& hooks, const std::atomic<bool>* cancel)
{
    uint64 rangeBytes = 0;
    FileReadResult result = TryRead(read, hooks, rangeBytes);
    if (read.Retry == ReadRetry::None)
        return result;
    for (int tries = 1; tries < kSaveWindowTries && !EndsTheRead(result.Status); ++tries)
    {
        if (!WaitForNextTry(cancel))
            return Cancelled();
        result = TryRead(read, hooks, rangeBytes);
    }
    if (result.Status != FileReadStatus::Complete || rangeBytes != 0)
        return result;
    // A save that truncates, then writes, shows an empty file for a moment.
    if (!WaitForNextTry(cancel))
        return Cancelled();
    result = TryRead(read, hooks, rangeBytes);
    if (result.Status == FileReadStatus::Complete && rangeBytes == 0)
        return Fail("the file " + PathToUtf8(*read.Path) + " is empty");
    return result;
}

// A read that throws ends Failed with the exception's text and is not tried again, so its batch still
// reaches its continuation.
FileReadResult ReadCatching(const FileRead& read, const ReadHooks& hooks, const std::atomic<bool>* cancel)
{
    try
    {
        return ReadWithRetry(read, hooks, cancel);
    }
    catch (const std::exception& exception)
    {
        return Fail("the read of " + PathToUtf8(*read.Path) + " threw: " + exception.what());
    }
    catch (...)
    {
        return Fail("the read of " + PathToUtf8(*read.Path) + " threw an exception that is not a std::exception");
    }
}

// Runs the continuation once on the job system at the batch's priority; EnqueueWork never drops it.
void Publish(::JobSystem::WorkStealingThreadPool& jobSystem, QueuedBatch& batch)
{
    jobSystem.EnqueueWork([continuation = std::move(batch.Continuation)]() { continuation(); }, batch.Priority);
}

} // namespace

struct FileReadQueue::State
{
    explicit State(::JobSystem::WorkStealingThreadPool& jobSystem)
        : Pool(jobSystem)
    {
    }

    ::JobSystem::WorkStealingThreadPool& Pool;
    std::mutex Mutex;
    std::array<std::deque<QueuedBatch>, ::JobSystem::kJobPriorityCount> Levels; // under Mutex, by JobPriority
    ReadHooks Hooks;                                                             // under Mutex
    std::atomic<bool> Closed{false};

    bool Stopped() const { return Closed.load(std::memory_order_acquire) || Pool.IsShuttingDown(); }

    // One job per submitted batch, so a level is never empty here. The job reads the head of the first
    // non-empty level, which is not always the batch its Submit queued.
    void ReadOneBatch()
    {
        QueuedBatch batch;
        ReadHooks hooks;
        {
            std::lock_guard lock(Mutex);
            const auto level = std::ranges::find_if(kReadOrder, [this](::JobSystem::JobPriority priority)
                                                    { return !Levels[static_cast<std::size_t>(priority)].empty(); });
            assert(level != kReadOrder.end() && "every read job has a batch");
            std::deque<QueuedBatch>& queued = Levels[static_cast<std::size_t>(*level)];
            batch = std::move(queued.front());
            queued.pop_front();
            hooks = Hooks;
        }
        ReadAll(batch.Reads, batch.Results, hooks, batch.Cancel.get());
        Publish(Pool, batch);
    }

    // Reads each file of `reads` on this thread; a stop or a raised `cancel` ends each read not yet started Cancelled.
    void ReadAll(std::span<const FileRead> reads, std::span<FileReadResult> results, const ReadHooks& hooks,
                 const std::atomic<bool>* cancel) const
    {
        for (std::size_t index = 0; index < reads.size(); ++index)
            results[index] = Stopped() || IsRaised(cancel) ? Cancelled() : ReadCatching(reads[index], hooks, cancel);
    }
};

FileReadQueue::FileReadQueue(::JobSystem::WorkStealingThreadPool& jobSystem)
    : m_State(std::make_shared<State>(jobSystem))
    , m_Channel(std::make_unique<::JobSystem::JobChannel>(
          jobSystem, ::JobSystem::JobChannelDesc{.Name = "File reads", .MaxRunning = kReadsAtOnce}))
{
}

FileReadQueue::~FileReadQueue()
{
    // The channel's destructor hands its queued jobs to the blocking threads; each one then completes its
    // batch Cancelled without a read.
    m_State->Closed.store(true, std::memory_order_release);
}

::JobSystem::WorkStealingThreadPool& FileReadQueue::Pool() const
{
    return m_State->Pool;
}

void FileReadQueue::Submit(std::span<const FileRead> reads, std::span<FileReadResult> results,
                           ::JobSystem::JobPriority priority, std::shared_ptr<const std::atomic<bool>> cancel,
                           std::function<void()> continuation)
{
    assert(reads.size() == results.size() && "one result slot per read");
    {
        std::lock_guard lock(m_State->Mutex);
        m_State->Levels[static_cast<std::size_t>(priority)].push_back(
            QueuedBatch{reads, results, priority, std::move(cancel), std::move(continuation)});
    }
    // Outside the mutex: an inline job system, or a Submit after the shutdown gate, runs the job here.
    m_Channel->Enqueue([state = m_State]() { state->ReadOneBatch(); });
}

void FileReadQueue::ReadOnThisThread(std::span<const FileRead> reads, std::span<FileReadResult> results,
                                     const std::atomic<bool>* cancel)
{
    assert(reads.size() == results.size() && "one result slot per read");
    ReadHooks hooks;
    {
        std::lock_guard lock(m_State->Mutex);
        hooks = m_State->Hooks;
    }
    m_State->ReadAll(reads, results, hooks, cancel);
}

void FileReadQueue::SetBeforeReadHookForTests(std::function<void(const FileRead&)> hook)
{
    std::lock_guard lock(m_State->Mutex);
    m_State->Hooks.BeforeEachTry = std::move(hook);
}

void FileReadQueue::SetAfterOpenHookForTests(std::function<void(const FileRead&)> hook)
{
    std::lock_guard lock(m_State->Mutex);
    m_State->Hooks.AfterOpen = std::move(hook);
}

void FileReadQueue::SetAfterReadHookForTests(std::function<void(const FileRead&, const FileReadResult&)> hook)
{
    std::lock_guard lock(m_State->Mutex);
    m_State->Hooks.AfterEachTry = std::move(hook);
}

} // namespace GameEngine::FileSystem
