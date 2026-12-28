// RadixSort: the order of a stable sort by the key, at each side of the size where the method changes and for keys that
// share digits. FloatSortKey: the order of the floats, with the zeros together and the NaNs at the ends.

#include <gtest/gtest.h>

#include "Types/RadixSort.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <random>
#include <vector>

using GameEngine::FloatSortKey;
using GameEngine::KeyedIndex;
using GameEngine::RadixSort;

namespace
{

// Sorts `count` entries with keys drawn from the bits of `keyMask` and compares them with a stable sort.
void ExpectTheOrderOfAStableSort(size_t count, uint32_t keyMask, std::mt19937& random)
{
    std::vector<KeyedIndex> entries;
    for (size_t index = 0; index < count; ++index)
        entries.push_back({.Key = static_cast<uint32_t>(random() & keyMask), .Index = static_cast<uint32_t>(index)});
    std::vector<KeyedIndex> expected = entries;
    std::stable_sort(expected.begin(), expected.end(),
                     [](const KeyedIndex& a, const KeyedIndex& b) { return a.Key < b.Key; });
    // The scratch holds more than the entries: the caller keeps the room of its largest sort.
    std::vector<KeyedIndex> scratch(count + 3);
    RadixSort(entries, scratch);
    EXPECT_EQ(entries, expected) << count << " entries, key mask " << std::hex << keyMask;
}

} // namespace

TEST(RadixSortTest, SortsByTheKeyAndKeepsTheOrderOfEqualKeys)
{
    std::mt19937 random(11u);
    // All digits, few distinct keys, one digit that moves entries (an odd and an even number of passes), and one key.
    for (const uint32_t keyMask : {0xFFFFFFFFu, 0x00000007u, 0x0000FF00u, 0xFF0000FFu, 0u})
        for (const size_t count : {0u, 1u, 2u, 3u, 63u, 64u, 65u, 66u, 255u, 256u, 257u, 5000u})
            ExpectTheOrderOfAStableSort(count, keyMask, random);
}

TEST(RadixSortTest, FloatKeysHaveTheOrderOfTheFloats)
{
    constexpr float kInfinity = std::numeric_limits<float>::infinity();
    constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
    const std::vector<float> ascending{-kInfinity, -std::numeric_limits<float>::max(), -2.0f, -1.0f,
                                       -std::numeric_limits<float>::min(), -std::numeric_limits<float>::denorm_min(), 0.0f,
                                       std::numeric_limits<float>::denorm_min(), std::numeric_limits<float>::min(), 1.0f, 2.0f,
                                       std::numeric_limits<float>::max(), kInfinity};
    for (size_t index = 1; index < ascending.size(); ++index)
        EXPECT_LT(FloatSortKey(ascending[index - 1]), FloatSortKey(ascending[index])) << "value " << index;
    EXPECT_EQ(FloatSortKey(-0.0f), FloatSortKey(0.0f));
    EXPECT_GT(FloatSortKey(kNaN), FloatSortKey(kInfinity));
    EXPECT_LT(FloatSortKey(-kNaN), FloatSortKey(-kInfinity));

    std::mt19937 random(12u);
    std::uniform_real_distribution<float> value(-1000.0f, 1000.0f);
    for (int pair = 0; pair < 10000; ++pair)
    {
        const float a = value(random);
        const float b = value(random);
        ASSERT_EQ(FloatSortKey(a) < FloatSortKey(b), a < b) << a << " and " << b;
    }
}
