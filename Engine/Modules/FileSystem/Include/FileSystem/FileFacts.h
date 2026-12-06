#pragma once

#include <cstdint>
#include <string>

namespace GameEngine::FileSystem
{
/**
 * @brief The facts that tell whether a file changed: its size, its write time and its identity. The
 * asset registry records them with each fingerprint and hash; equal facts mean an unchanged file, so
 * an edit that keeps all three is not seen. ReadFileFacts (FileSystem/FileIdentity.h) reads them.
 */
struct FileFacts
{
    int64_t Size = 0;
    /// Ticks of std::filesystem::file_time_type since its epoch.
    int64_t WriteTime = 0;
    /// FileIdentity::ToString of the file; empty when the identity cannot be read.
    std::string Id;

    bool operator==(const FileFacts& other) const = default;
};
} // namespace GameEngine::FileSystem
