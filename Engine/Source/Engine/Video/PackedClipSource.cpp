#include "Engine/Video/PackedClipSource.h"

#include "FileSystem/Content/ContentSources.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <cctype>

namespace GameEngine::Video
{

namespace
{
std::atomic<PackedClipReadCounts*> g_WatchedReads{nullptr};
} // namespace

std::shared_ptr<PackedClipSource> PackedClipSource::OpenIfPacked(const std::string& path)
{
    const std::filesystem::path file = PathFromUtf8(path);
    if (FileSystem::MountedContent().Find(file) != FileSystem::ContentSources::Found::Archive)
        return nullptr;
    return std::make_shared<PackedClipSource>(file);
}

PackedClipSource::PackedClipSource(const std::filesystem::path& path)
    : m_Reader(path)
{
    const std::string extension = LowerCaseExtension(path);
    if (extension.size() > 1 &&
        std::all_of(extension.begin() + 1, extension.end(), [](unsigned char c) { return std::isalnum(c) != 0; }))
        m_Extension = extension.substr(1);
    if (PackedClipReadCounts* counts = WatchedPackedClipReads())
        ++counts->LiveSources;
}

PackedClipSource::~PackedClipSource()
{
    if (PackedClipReadCounts* counts = WatchedPackedClipReads())
        --counts->LiveSources;
}

int64 PackedClipSource::ReadAt(uint64 offset, void* out, uint64 bytes)
{
    if (Failed())
        return -1;
    const int64 read = m_Reader.ReadAt(offset, out, bytes);
    if (read < 0)
    {
        m_Failed.store(true, std::memory_order_release);
        return -1;
    }
    if (PackedClipReadCounts* counts = WatchedPackedClipReads())
        counts->BytesRead += static_cast<uint64>(read);
    return read;
}

int64 PackedClipSource::ReadInBlocks(uint64 offset, uint64 bytes, std::span<uint8> block,
                                     const std::function<bool()>& wanted,
                                     const std::function<void(const uint8* bytes, uint64 count)>& give)
{
    uint64 given = 0;
    while (given < bytes && wanted())
    {
        const int64 read = ReadAt(offset + given, block.data(), std::min<uint64>(bytes - given, block.size()));
        if (read <= 0)
            return -1;
        give(block.data(), static_cast<uint64>(read));
        given += static_cast<uint64>(read);
    }
    return static_cast<int64>(given);
}

PackedClipReadCounts* WatchedPackedClipReads()
{
    return g_WatchedReads.load(std::memory_order_acquire);
}

void WatchPackedClipReadsForTests(PackedClipReadCounts* counts)
{
    g_WatchedReads.store(counts, std::memory_order_release);
}

} // namespace GameEngine::Video
