#pragma once

#include "../Source/ContentArchive/ContentArchiveFormat.h"
#include "FileSystem/SharedFileRead.h"
#include "Types/ByteBuffer.h"
#include "Types/LittleEndianReader.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>

namespace FileSystemTests
{

/// The count of parts that the archive at `archiveFile` stores as one zstd frame (ContentArchiveFormat.h): the
/// header's part count at byte 16 and index offset at byte 20, then each part record's storage at its byte 24.
/// 0 when the file does not read or is shorter than a header.
inline std::size_t CompressedPartCount(const std::filesystem::path& archiveFile)
{
    namespace Format = GameEngine::FileSystem::ContentArchiveFormat;
    constexpr std::size_t kPartCountAt = 16;
    constexpr std::size_t kStorageInRecordAt = 24;
    GameEngine::ByteBuffer read;
    if (!GameEngine::ReadFileBytesShared(archiveFile, read) || read.Size() < Format::kHeaderBytes)
        return 0;
    const std::span<const std::uint8_t> image(read.Data(), read.Size());
    GameEngine::LittleEndianReader header(image.subspan(kPartCountAt));
    std::uint32_t parts = 0;
    std::uint64_t index = 0;
    if (!header.Read(parts) || !header.Read(index) || index > image.size())
        return 0;
    GameEngine::LittleEndianReader records(image.subspan(static_cast<std::size_t>(index)));
    std::size_t compressed = 0;
    const std::uint8_t* record = nullptr;
    for (std::uint32_t part = 0; part < parts && records.Take(Format::kPartRecordBytes, record); ++part)
    {
        if (record[kStorageInRecordAt] == Format::kStoredAsZstdFrame)
            ++compressed;
    }
    return compressed;
}

} // namespace FileSystemTests
