#include "FileSystem/FileOpenRecorder.h"

#include "SharedFileReadInternal.h"

#include "Types/FlatMap.h"
#include "Types/PathUtils.h"

#include <atomic>
#include <filesystem>
#include <mutex>
#include <system_error>
#include <utility>

namespace GameEngine
{

namespace
{
// The files of the record that is on. A record id holds the record's generation in its high 32 bits
// and the file's index + 1 in its low 32 bits, so a reader from an ended record adds nothing.
struct Record
{
    std::mutex Mutex;
    uint32 Generation = 0;
    FlatMap<std::string, uint32> IndexByPath;
    std::vector<RecordedFileOpen> Files;
};

std::atomic<bool> g_RecordOn{false};
Record g_Record;
} // namespace

void FileOpenRecorder::Start()
{
    std::lock_guard lock(g_Record.Mutex);
    ++g_Record.Generation;
    g_Record.IndexByPath.Clear();
    g_Record.Files.clear();
    g_RecordOn.store(true, std::memory_order_relaxed);
}

std::vector<RecordedFileOpen> FileOpenRecorder::Stop()
{
    std::vector<RecordedFileOpen> files;
    std::lock_guard lock(g_Record.Mutex);
    if (!g_RecordOn.load(std::memory_order_relaxed))
        return files;
    g_RecordOn.store(false, std::memory_order_relaxed);
    files.reserve(g_Record.Files.size());
    for (const auto& [path, index] : g_Record.IndexByPath)
        files.push_back(std::move(g_Record.Files[index]));
    g_Record.IndexByPath.Clear();
    g_Record.Files.clear();
    return files;
}

uint64 RecordFileOpen(const std::filesystem::path& path)
{
    if (!g_RecordOn.load(std::memory_order_relaxed))
        return 0;
    // A relative path is taken from the working folder at the open, as the open takes it.
    std::error_code absoluteError;
    const std::filesystem::path absolute = std::filesystem::absolute(path, absoluteError);
    std::string key = PathToUtf8(absoluteError ? path : absolute);
    std::lock_guard lock(g_Record.Mutex);
    if (!g_RecordOn.load(std::memory_order_relaxed))
        return 0;
    uint32 index = 0;
    if (const uint32* found = g_Record.IndexByPath.Find(key))
    {
        index = *found;
    }
    else
    {
        index = static_cast<uint32>(g_Record.Files.size());
        g_Record.IndexByPath.InsertOrAssign(key, index);
        g_Record.Files.push_back(RecordedFileOpen{std::move(key), 0, 0});
    }
    ++g_Record.Files[index].Opens;
    return (static_cast<uint64>(g_Record.Generation) << 32) | (static_cast<uint64>(index) + 1);
}

void RecordFileBytes(uint64 recordId, uint64 bytes)
{
    if (!g_RecordOn.load(std::memory_order_relaxed))
        return;
    std::lock_guard lock(g_Record.Mutex);
    const uint64 index = (recordId & 0xFFFFFFFFull) - 1;
    if (!g_RecordOn.load(std::memory_order_relaxed) || (recordId >> 32) != g_Record.Generation ||
        index >= g_Record.Files.size())
        return;
    g_Record.Files[index].BytesRead += bytes;
}

} // namespace GameEngine
