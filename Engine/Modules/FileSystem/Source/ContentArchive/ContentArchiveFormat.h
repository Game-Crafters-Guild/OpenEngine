#pragma once

#include "FileSystem/FileSystem.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

// A .gepak file is little-endian: the header, the stored parts, then the index. Every path in it passes
// IsContainedRelativePath.
namespace GameEngine::FileSystem::ContentArchiveFormat
{

inline constexpr char kMagic[8] = {'G', 'E', 'P', 'A', 'K', '\0', '\0', '\0'};
/// Goes up when the writer may write a file that a reader of the older number cannot read.
inline constexpr std::uint32_t kVersion = 3;
/// The header: magic, u32 version, u32 file count, u32 part count, u64 index offset, u64 index
/// bytes, u64 FNV-1a 64 of the index bytes, the archive identity, the base identity.
inline constexpr std::size_t kHeaderBytes = 76;
/// Reserved for patch archives: this archive's identity and the identity of the base it applies
/// over. Both must be zero.
inline constexpr std::size_t kIdentityBytes = 16;
static_assert(sizeof(kMagic) + 3 * sizeof(std::uint32_t) + 3 * sizeof(std::uint64_t) + 2 * kIdentityBytes ==
              kHeaderBytes);
/// A part record: u64 offset, u64 stored bytes, u64 decoded bytes, u8 storage. The index holds the part
/// records, then the file records sorted by ToLowerAscii of the path.
inline constexpr std::size_t kPartRecordBytes = 25;
/// The smallest file record: u32 path bytes, the path, u32 flags, u64 bytes, u32 part count, then a u32
/// part number per part, with an empty path and no parts.
inline constexpr std::size_t kMinFileRecordBytes = 20;
/// How a part is stored: as is, where the decoded bytes equal the stored bytes, or as one zstd frame with its
/// content checksum, which decodes to the decoded bytes. Other values are refused.
inline constexpr std::uint8_t kStoredAsIs = 0;
inline constexpr std::uint8_t kStoredAsZstdFrame = 1;
/// The most bytes one read gives, 2^31 - 1. ReadFile and ReadRange return their bytes in one allocation, and a 32-bit
/// build (the web) makes a vector of at most 2^31 - 1 bytes. The writer bounds a file it may compress by this size.
inline constexpr std::uint64_t kMaxReadBytes = (std::uint64_t{1} << 31) - 1;
/// The most decoded bytes one file may hold, 64 GiB. Only a file added stored as is may hold more than kMaxReadBytes;
/// a game reads such a file by ranges.
inline constexpr std::uint64_t kMaxFileBytes = std::uint64_t{1} << 36;
/// The most parts one file may name. A part may be named more than once.
inline constexpr std::uint32_t kMaxFileParts = 1u << 16;
/// The most decoded bytes of a part the writer writes, 1 MiB. The writer cuts a longer part into parts of this size,
/// the last one shorter: a range read decodes at most the parts it meets, and the writer and the reader hold one part.
/// The reader refuses a compressed part that decodes to more; a part stored as is may be longer.
inline constexpr std::size_t kPartBytes = std::size_t{1} << 20;
// The writer cuts a file of kMaxFileBytes into exactly kMaxFileParts parts.
static_assert(kMaxFileBytes == std::uint64_t{kMaxFileParts} * kPartBytes);
static_assert(kMaxReadBytes < kMaxFileBytes);
/// The most bytes an index may hold, 64 MiB. The reader checks the header's index size against it before
/// it allocates the index, so a corrupt header cannot make it load the whole file.
inline constexpr std::uint64_t kMaxIndexBytes = std::uint64_t{1} << 26;
/// The writer keeps a part's zstd frame when the frame saves at least 1/kFrameSavingShare of the part's bytes.
inline constexpr std::uint64_t kFrameSavingShare = 8;

/// True when a zstd frame of `frameBytes` saves at least one eighth of a part of `partBytes`, so the writer stores
/// the frame; else the writer stores the part as is. A part of no bytes is stored as is.
constexpr bool FrameIsKept(std::uint64_t partBytes, std::uint64_t frameBytes)
{
    const std::uint64_t leastSaving =
        partBytes / kFrameSavingShare + (partBytes % kFrameSavingShare == 0 ? 0 : 1);
    return frameBytes < partBytes && partBytes - frameBytes >= leastSaving;
}

/// The system's `reason` for a failed write of `file`, and the fix, which ends in `retry`. When the path of `file`
/// is longer than the system opens, the fix states the length of `pathName` and asks for a shorter folder.
inline std::string WriteFailure(const std::filesystem::path& file,
                                const std::string& reason,
                                std::string_view pathName,
                                std::string_view retry)
{
    const std::string pastLimit = LengthPastTheSystemLimit(file);
    if (pastLimit.empty())
        return reason + "; correct that, then " + std::string(retry);
    return reason + "; " + std::string(pathName) + " is " + pastLimit + ": use a folder with a shorter path, then " +
           std::string(retry);
}

} // namespace GameEngine::FileSystem::ContentArchiveFormat
