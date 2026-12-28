#pragma once

#include "FileSystem/FileFacts.h"
#include "Types/Fnv1a.h"
#include "Types/Types.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <system_error>

namespace GameEngine
{
/**
 * @brief Filesystem identity of a file: the volume it lives on and its index
 *        within that volume (NTFS file index, POSIX device + inode).
 *
 * The identity survives renames and in-place rewrites of the same file and
 * changes when a path is replaced by a different file (a safe-save renames a
 * temp file over the target), so it tells a renamed file from a
 * deleted-then-created one where neither the path nor the timestamp can.
 */
struct FileIdentity
{
    uint64 Volume = 0;
    uint64 Index = 0;
    bool Valid = false;

    bool operator==(const FileIdentity& other) const = default;

    /// Persistent text form; asset fingerprints record and compare this string.
    std::string ToString() const;
};

/// Identity of the file at `path`; invalid when the file cannot be opened.
FileIdentity ReadFileIdentity(const std::filesystem::path& path);
} // namespace GameEngine

namespace GameEngine::FileSystem
{
/// Facts of the regular file at `path`, by one call (POSIX stat; on Windows, the file information of one
/// attributes-only handle); nullopt when no regular file is there. SharedFileReader::Facts gives equal facts. On the
/// web this puts a file that a save of the page lost back in its place first, as an open does (PublishFile).
std::optional<FileFacts> ReadFileFacts(const std::filesystem::path& path);

/// True when both paths lead to one file or one folder; a link counts as what it points at. False when one path leads
/// to nothing.
bool IsSameItem(const std::filesystem::path& first, const std::filesystem::path& second);

/// True when a rename of `from` to `to` would replace another item. A link and what it points at are two items; a new
/// letter case of the name of `from` is the same item. True also when an item at `to` cannot be opened, and when the
/// system cannot tell what is there.
bool RenameWouldReplace(const std::filesystem::path& from, const std::filesystem::path& to);

#ifndef _WIN32
/// Write time of the regular file at `path` as std::filesystem::last_write_time gives it, by one stat call that
/// follows a link, with no allocation. nullopt without `error` when something other than a regular file is there;
/// nullopt with `error` when stat fails.
std::optional<std::filesystem::file_time_type> ReadRegularFileWriteTime(const char* path, std::error_code& error);
#endif
} // namespace GameEngine::FileSystem

template <>
struct std::hash<GameEngine::FileIdentity>
{
    std::size_t operator()(const GameEngine::FileIdentity& identity) const noexcept
    {
        // Volume counts are tiny and indices dense; the odd multiplier spreads
        // the volume across the word so two volumes' index runs do not collide.
        constexpr std::uint64_t kVolumeSpread = GameEngine::Hashing::kGoldenRatio64;
        return std::hash<std::uint64_t>{}(identity.Index ^ (identity.Volume * kVolumeSpread));
    }
};
