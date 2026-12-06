#pragma once

#include <cstdint>

namespace GameEngine
{

/// A run of bytes in a file or a buffer: `Bytes` bytes from `Offset`.
struct ByteRun
{
    std::uint64_t Offset = 0;
    std::uint64_t Bytes = 0;
};

} // namespace GameEngine
