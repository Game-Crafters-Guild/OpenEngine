#pragma once

#include "FileSystem/FileReadQueue.h"
#include "FileSystem/SharedFileRead.h"
#include "Types/Types.h"

#include <filesystem>
#include <future>
#include <optional>
#include <string>

namespace GameEngine::PageStreaming
{

/// Reads byte ranges of one file, one range ahead. With a FileReadQueue the read runs on the queue;
/// without one it runs inside Request. Take blocks: never call it on a compute worker of the pool.
class SourceRangeReader
{
public:
    SourceRangeReader(const std::filesystem::path& file, FileSystem::FileReadQueue* reads);

    /// False when the file cannot be opened (for the synchronous form; a queued read reports its own).
    bool IsOpen() const;

    /// Starts reading `bytes` bytes at `offset`. At most one range is outstanding: Take it first. The
    /// reader can be destroyed with a range outstanding: the queued read keeps what it uses.
    void Request(uint64 offset, uint64 bytes);

    /// Waits for the outstanding range and moves its bytes into `out`. False when the read failed
    /// or nothing was requested.
    bool Take(ByteBuffer& out);

    /// The reason the last failed Take failed, or empty.
    const std::string& LastError() const;

private:
    std::filesystem::path m_File;
    FileSystem::FileReadQueue* m_Reads = nullptr;
    // The queue's pool, for Take's assert: Take can run after the queue is destroyed.
    [[maybe_unused]] ::JobSystem::WorkStealingThreadPool* m_Pool = nullptr;
    SharedFileReader m_Reader; // the synchronous form
    std::optional<std::future<FileSystem::FileReadResult>> m_Pending;
    std::string m_LastError;
};

} // namespace GameEngine::PageStreaming
