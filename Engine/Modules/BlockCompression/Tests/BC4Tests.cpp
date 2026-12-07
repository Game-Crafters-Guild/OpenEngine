// The exact-endpoint BC4 encode against its decode. The page store's bytes are pinned by
// PageStoreTest.ABc5PageEncodesToTheRecordedBytes in Tests/PageStoreTests.cpp.

#include <gtest/gtest.h>

#include "BlockCompression/BC4.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <random>

using namespace GameEngine;
using namespace GameEngine::BlockCompression;

namespace
{

using Values = std::array<uint8, kBC4BlockValues>;

Values EncodeAndDecode(const Values& values)
{
    std::array<uint8, kBC4BlockBytes> block{};
    EncodeBC4BlockExactEndpoints(values, block);
    Values decoded{};
    DecodeBC4Block(block, decoded);
    return decoded;
}

} // namespace

// The lowest and the highest value of a block decode exactly, so a 0 or a 255 never moves; one value
// decodes exactly everywhere.
TEST(BC4ExactEndpoints, TheExtremesOfEveryBlockDecodeExactly)
{
    std::mt19937 random(4242);
    for (uint32 trial = 0; trial < 4096; ++trial)
    {
        Values values{};
        for (uint8& value : values)
            value = static_cast<uint8>(random());
        values[random() % kBC4BlockValues] = trial % 2 == 0 ? 0u : 255u;
        const Values decoded = EncodeAndDecode(values);
        for (uint32 i = 0; i < kBC4BlockValues; ++i)
        {
            const bool extreme = values[i] == *std::min_element(values.begin(), values.end()) ||
                                 values[i] == *std::max_element(values.begin(), values.end());
            if (extreme)
            {
                ASSERT_EQ(decoded[i], values[i]) << "trial " << trial << ", value " << i;
            }
        }
    }
    Values constant{};
    constant.fill(141u);
    EXPECT_EQ(EncodeAndDecode(constant), constant);
}

// Every value decodes within half a palette step of its source, (highest - lowest) / 14, plus the
// half byte of the palette's rounding.
TEST(BC4ExactEndpoints, EveryValueDecodesWithinHalfAPaletteStep)
{
    std::mt19937 random(977);
    for (uint32 trial = 0; trial < 4096; ++trial)
    {
        Values values{};
        const uint32 lowest = random() % 256u;
        const uint32 span = random() % (256u - lowest);
        for (uint8& value : values)
            value = static_cast<uint8>(lowest + (span == 0 ? 0u : random() % (span + 1u)));
        const auto [low, high] = std::minmax_element(values.begin(), values.end());
        const double bound = static_cast<double>(*high - *low) / 14.0 + 0.5;
        const Values decoded = EncodeAndDecode(values);
        for (uint32 i = 0; i < kBC4BlockValues; ++i)
            ASSERT_LE(std::abs(static_cast<int>(decoded[i]) - static_cast<int>(values[i])), bound)
                << "trial " << trial << ", value " << i;
    }
}
