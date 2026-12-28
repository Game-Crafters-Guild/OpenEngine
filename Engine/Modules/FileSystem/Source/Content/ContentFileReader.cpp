#include "FileSystem/Content/ContentFileReader.h"

#include "../ContentArchive/ContentArchiveFormat.h"
#include "FileSystem/Content/ContentArchive.h"
#include "Logger/Logger.h"
#include "Types/ByteBuffer.h"

#include <algorithm>
#include <string>

namespace GameEngine::FileSystem
{

static_assert(ContentFileReader::kPartBytes == ContentArchiveFormat::kPartBytes);

ContentFileReader::ContentFileReader(const std::filesystem::path& path)
{
    if (MountedContent().Find(path, m_Packed) != ContentSources::Found::Archive)
    {
        m_Packed.Archive = nullptr;
        if (m_Disk.Open(path))
            m_Size = m_Disk.Size();
        return;
    }
    // A range of no bytes gives the file's facts, its size among them.
    ByteBuffer none;
    FileFacts facts;
    std::string error;
    if (m_Packed.Archive->ReadRange(m_Packed.Index, 0, 0, none, facts, error))
        m_Size = facts.Size;
    else
        Logger::Log::Error("Game content: {}", error);
}

int64 ContentFileReader::ReadAt(uint64 offset, void* out, uint64 bytes)
{
    if (m_Size < 0)
        return -1;
    if (offset >= static_cast<uint64>(m_Size))
        return 0;
    bytes = std::min(bytes, static_cast<uint64>(m_Size) - offset);
    if (!m_Packed.Archive)
        return m_Disk.ReadAt(offset, out, bytes);
    std::string error;
    if (!m_Packed.Archive->ReadRangeInto(m_Packed.Index, offset,
                                         {static_cast<uint8*>(out), static_cast<std::size_t>(bytes)}, error))
    {
        Logger::Log::Error("Game content: {}", error);
        return -1;
    }
    return static_cast<int64>(bytes);
}

} // namespace GameEngine::FileSystem
