#pragma once

#include "Types/Types.h"

#include <cstring>
#include <span>

namespace GameEngine::Ocean
{

// Reads the bytes of a saved ocean file in order, for the parsers of the ocean's binary formats.
// A read past the end fails and moves nothing.
struct OceanByteReader
{
    std::span<const uint8> Bytes;
    size_t Offset = 0;

    bool Read(void* dst, uint64 size)
    {
        if (size > Bytes.size() - Offset)
            return false;
        std::memcpy(dst, Bytes.data() + Offset, static_cast<size_t>(size));
        Offset += static_cast<size_t>(size);
        return true;
    }

    size_t Remaining() const { return Bytes.size() - Offset; }
};

} // namespace GameEngine::Ocean
