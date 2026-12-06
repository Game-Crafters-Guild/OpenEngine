#pragma once

// The block grid and decoded size of one block-compressed level, measured before its decode sizes any output.

#include "Types/Types.h"

#include <optional>

namespace GameEngine {

// One level of 4x4 blocks, blockBytes a block, decoded to texelBytes a texel. Empty for a zero size, when the
// payload does not hold the level's blocks, or when the decode is larger than maxBytes. No step wraps for any
// 32-bit width and height.
struct BlockLevelLayout
{
    uint32 BlocksWide = 0;
    uint32 BlocksHigh = 0;
    uint64 DecodedBytes = 0;
};
std::optional<BlockLevelLayout> MeasureBlockLevel(uint32 width, uint32 height, uint64 blockBytes, uint64 texelBytes,
                                                  uint64 payloadSize, uint64 maxBytes);

} // namespace GameEngine
