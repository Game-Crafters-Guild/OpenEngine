#pragma once

#include "Types/Types.h"

#include <span>

namespace GameEngine::BlockCompression
{

/// Bytes of one BC4 block of 4 x 4 values. A BC5 block is two BC4 blocks, one a channel.
inline constexpr uint32 kBC4BlockBytes = 8;
/// Values of one BC4 block.
inline constexpr uint32 kBC4BlockValues = 16;

/// Encodes 16 values, row-major, as one BC4 block whose endpoints are the highest and the lowest
/// value. Each value takes the nearest palette entry, the lowest index on a tie, so the extremes
/// decode exactly and the same values always give the same block.
void EncodeBC4BlockExactEndpoints(std::span<const uint8, kBC4BlockValues> values,
                                  std::span<uint8, kBC4BlockBytes> block);

/// Decodes one BC4 block to its 16 values, row-major, with each interpolated palette entry
/// rounded to the nearest byte.
void DecodeBC4Block(std::span<const uint8, kBC4BlockBytes> block, std::span<uint8, kBC4BlockValues> values);

} // namespace GameEngine::BlockCompression
