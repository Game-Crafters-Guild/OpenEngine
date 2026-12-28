#pragma once

#include "Types/Types.h"

#include <filesystem>
#include <string_view>

namespace GameEngine
{

/// What a file held when a copy in memory was read from it or written to it, such as an asset or an open scene: the
/// size and the hash of its bytes, without the CR of its line ends. The write time of a file does not say that another
/// program changed it: a pull can come before the last save, and a branch switch there and back writes the same text
/// again, on Windows with the line ends that git is set to.
///
/// The backup of a scene has both numbers in its manifest, so a change of them is a change of that file format.
struct AssetFileContent
{
    uint64 Size = 0;
    uint64 Hash = 0; // Hashing::Fnv1a64
    /// There are no bytes, or the last line has no end, as after a copy that stopped. It follows from the bytes, and a
    /// content that a backup recorded does not have it, so the comparison leaves it out.
    bool EndsInTheMiddle = false;

    bool operator==(const AssetFileContent& other) const { return Size == other.Size && Hash == other.Hash; }
};

/// Stand for a file that is there and does not read now, also one that a save of a web page lost
/// (FileSystem::PublishFile), and for a file that is gone. No bytes have one of these contents: the hash of no bytes is
/// neither 0 nor 1.
inline constexpr AssetFileContent kUnreadableAssetFile{};
inline constexpr AssetFileContent kMissingAssetFile{.Size = 0, .Hash = 1};

[[nodiscard]] AssetFileContent AssetFileContentOf(std::string_view bytes);

/// The content of `file` now, or one of the two marks.
[[nodiscard]] AssetFileContent ReadAssetFileContent(const std::filesystem::path& file);

/// ReadAssetFileContent for a read that decides about a write of `file`. It waits for another program that holds the
/// file, as long as the write does (HeldFileWait::AsARename).
[[nodiscard]] AssetFileContent ReadAssetFileContentToReplace(const std::filesystem::path& file);

} // namespace GameEngine
