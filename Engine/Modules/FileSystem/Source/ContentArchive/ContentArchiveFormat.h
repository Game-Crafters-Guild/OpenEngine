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
inline constexpr std::uint32_t kVersion = 2;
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
/// How a part is stored. Only "as is" exists, where the decoded bytes equal the stored bytes;
/// other values are refused.
inline constexpr std::uint8_t kStoredAsIs = 0;
/// The most decoded bytes one file may hold, 2^31 - 1. ReadFile returns a file in one allocation,
/// and a 32-bit build (the web) makes a vector of at most 2^31 - 1 bytes.
inline constexpr std::uint64_t kMaxFileBytes = (std::uint64_t{1} << 31) - 1;
/// The most parts one file may name. A part may be named more than once.
inline constexpr std::uint32_t kMaxFileParts = 1u << 16;
/// The most bytes an index may hold, 64 MiB. The reader checks the header's index size against it before
/// it allocates the index, so a corrupt header cannot make it load the whole file.
inline constexpr std::uint64_t kMaxIndexBytes = std::uint64_t{1} << 26;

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
