#include "SourceRangeReader.h"

#include "FileSystem/FileReadQueue.h"
#include "JobSystem/TaskTypes.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Types/PathUtils.h"

#include <cassert>
#include <memory>

namespace GameEngine::PageStreaming
{
namespace
{

// One range on the read queue. The path, the read and its result stay here until the continuation
// runs, also when the reader is destroyed first. The promise is resolved once: with the read's result,
// or with a failed result when the queue drops the continuation.
struct QueuedRange
{
    std::filesystem::path File;
    FileSystem::FileRead Read;
    FileSystem::FileReadResult Result;
    std::promise<FileSystem::FileReadResult> Promise;
    bool Resolved = false; // not atomic: the destructor runs after Finish, when the last owner lets go

    void Resolve(FileSystem::FileReadResult result)
    {
        if (Resolved)
            return;
        Resolved = true;
        Promise.set_value(std::move(result));
    }

    // The queue's continuation: the read's bytes, or its status and reason.
    void Finish() { Resolve(std::move(Result)); }

    ~QueuedRange() { Resolve({}); }
};

} // namespace

SourceRangeReader::SourceRangeReader(const std::filesystem::path& file, FileSystem::FileReadQueue* reads)
    : m_File(file)
    , m_Reads(reads)
    , m_Pool(reads ? &reads->Pool() : nullptr)
{
    if (!m_Reads)
        m_Reader.Open(file);
}

bool SourceRangeReader::IsOpen() const
{
    return m_Reads || m_Reader.IsOpen();
}

void SourceRangeReader::Request(uint64 offset, uint64 bytes)
{
    if (!m_Reads)
    {
        std::promise<FileSystem::FileReadResult> ready;
        m_Pending = ready.get_future();
        FileSystem::FileReadResult result;
        result.Bytes = ByteBuffer(static_cast<std::size_t>(bytes));
        if (m_Reader.SeekTo(offset) && m_Reader.Read(result.Bytes.Data(), bytes) == static_cast<int64>(bytes))
            result.Status = FileSystem::FileReadStatus::Complete;
        ready.set_value(std::move(result));
        return;
    }

    auto range = std::make_shared<QueuedRange>();
    range->File = m_File;
    range->Read = FileSystem::FileRead{&range->File, offset, bytes};
    m_Pending = range->Promise.get_future();
    // Background, as the page reads: a cook is not on a frame path.
    m_Reads->Submit({&range->Read, 1}, {&range->Result, 1}, JobSystem::JobPriority::Background, nullptr,
                    [range]() { range->Finish(); });
}

bool SourceRangeReader::Take(ByteBuffer& out)
{
    assert(!JobSystem::WorkStealingThreadPool::IsComputeWorkerOf(m_Pool) &&
           "Take on a compute worker of the read queue's pool can wait for a continuation that never runs");
    if (!m_Pending)
        return false;
    FileSystem::FileReadResult result = m_Pending->get();
    m_Pending.reset();
    if (result.Status != FileSystem::FileReadStatus::Complete)
    {
        m_LastError = result.Error.empty() ? "the read of " + PathToUtf8(m_File) + " ended without its bytes"
                                           : std::move(result.Error);
        return false;
    }
    out = std::move(result.Bytes);
    return true;
}

const std::string& SourceRangeReader::LastError() const
{
    return m_LastError;
}

} // namespace GameEngine::PageStreaming
