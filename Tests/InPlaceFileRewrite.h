#pragma once

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>

namespace GameEngine::TestUtils
{

// Writes bytes of the file's size over it in place and gives back its write time: the file keeps its
// size, write time and file id.
inline void RewriteKeepingSizeTimeAndId(const std::filesystem::path& path, std::span<const uint8_t> bytes)
{
    ASSERT_EQ(std::filesystem::file_size(path), bytes.size());
    const std::filesystem::file_time_type writeTime = std::filesystem::last_write_time(path);
    {
        std::fstream out(path, std::ios::binary | std::ios::in | std::ios::out);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        ASSERT_TRUE(out.good());
    }
    std::filesystem::last_write_time(path, writeTime);
}

} // namespace GameEngine::TestUtils
