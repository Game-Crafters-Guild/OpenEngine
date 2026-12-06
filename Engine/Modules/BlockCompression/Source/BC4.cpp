#include "BlockCompression/BC4.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <limits>

namespace GameEngine::BlockCompression
{
namespace
{

constexpr uint32 kIndexBits = 3u;
constexpr uint32 kPaletteSize = 8u;
constexpr uint32 kEndpointBytes = 2u;

using Palette = std::array<uint8, kPaletteSize>;

// The palette of a BC4 block's two endpoint bytes, each interpolated entry rounded to nearest:
// six interpolated entries when the first endpoint is the larger, else four and then 0 and 255.
Palette MakePalette(uint8 first, uint8 second)
{
    Palette palette{first, second};
    if (first > second)
    {
        for (uint32 k = 2; k < kPaletteSize; ++k)
            palette[k] = static_cast<uint8>(((8u - k) * first + (k - 1u) * second + 3u) / 7u);
        return palette;
    }
    for (uint32 k = 2; k < 6u; ++k)
        palette[k] = static_cast<uint8>(((6u - k) * first + (k - 1u) * second + 2u) / 5u);
    palette[6] = 0u;
    palette[7] = 255u;
    return palette;
}

} // namespace

void EncodeBC4BlockExactEndpoints(std::span<const uint8, kBC4BlockValues> values,
                                  std::span<uint8, kBC4BlockBytes> block)
{
    const auto [lowest, highest] = std::minmax_element(values.begin(), values.end());
    // Highest first selects the eight-entry palette; equal endpoints give a palette whose first
    // entry is the one value, which every index 0 names.
    block[0] = *highest;
    block[1] = *lowest;
    const Palette palette = MakePalette(block[0], block[1]);
    uint64 indices = 0;
    for (uint32 i = 0; i < kBC4BlockValues; ++i)
    {
        uint32 best = 0;
        int32 bestDistance = std::numeric_limits<int32>::max();
        for (uint32 k = 0; k < kPaletteSize; ++k)
        {
            const int32 distance = std::abs(static_cast<int32>(values[i]) - static_cast<int32>(palette[k]));
            if (distance < bestDistance)
            {
                best = k;
                bestDistance = distance;
            }
        }
        indices |= static_cast<uint64>(best) << (kIndexBits * i);
    }
    for (uint32 b = 0; b < kBC4BlockBytes - kEndpointBytes; ++b)
        block[kEndpointBytes + b] = static_cast<uint8>(indices >> (8u * b));
}

void DecodeBC4Block(std::span<const uint8, kBC4BlockBytes> block, std::span<uint8, kBC4BlockValues> values)
{
    const Palette palette = MakePalette(block[0], block[1]);
    uint64 indices = 0;
    for (uint32 b = 0; b < kBC4BlockBytes - kEndpointBytes; ++b)
        indices |= static_cast<uint64>(block[kEndpointBytes + b]) << (8u * b);
    for (uint32 i = 0; i < kBC4BlockValues; ++i)
        values[i] = palette[(indices >> (kIndexBits * i)) & (kPaletteSize - 1u)];
}

} // namespace GameEngine::BlockCompression
