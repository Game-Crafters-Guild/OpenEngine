// HierarchicalBitSet: the lowest set bit across each boundary of its levels, the set count, the
// trim at the end, growth and clear.

#include <gtest/gtest.h>

#include "Types/HierarchicalBitSet.h"

#include <cstdint>

using GameEngine::HierarchicalBitSet;

namespace
{

constexpr uint32_t kWordBits = 64u;
constexpr uint32_t kLevelOneBits = kWordBits * kWordBits;
constexpr uint32_t kLevelTwoBits = kLevelOneBits * kWordBits;
constexpr uint32_t kTwentyFourBits = 1u << 24;

HierarchicalBitSet MakeClear(uint32_t bits)
{
    HierarchicalBitSet set;
    set.Reserve(bits);
    for (uint32_t bit = 0; bit < bits; ++bit)
        set.PushBack();
    return set;
}

// Sets `high` then `low` (the low bit set last), and expects `low` first, then `high`.
void ExpectLowestFirstAcross(HierarchicalBitSet& set, uint32_t low, uint32_t high)
{
    set.Set(high);
    set.Set(low);
    ASSERT_EQ(set.GetSetCount(), 2u);
    EXPECT_EQ(set.FindLowestSet(), low);
    set.Reset(low);
    EXPECT_EQ(set.FindLowestSet(), high);
    set.Reset(high);
    EXPECT_EQ(set.FindLowestSet(), HierarchicalBitSet::kNone);
    EXPECT_EQ(set.GetSetCount(), 0u);
}

} // namespace

TEST(HierarchicalBitSet, LowestFirstAcrossAWordBoundary)
{
    HierarchicalBitSet set = MakeClear(3u * kWordBits);
    ExpectLowestFirstAcross(set, kWordBits - 1u, kWordBits);
    ExpectLowestFirstAcross(set, kWordBits, 2u * kWordBits);
}

TEST(HierarchicalBitSet, LowestFirstAcrossTheFirstSummaryLevel)
{
    HierarchicalBitSet set = MakeClear(2u * kLevelOneBits + 1u);
    ExpectLowestFirstAcross(set, kLevelOneBits - 1u, kLevelOneBits);
    ExpectLowestFirstAcross(set, kLevelOneBits, 2u * kLevelOneBits);
}

TEST(HierarchicalBitSet, LowestFirstAcrossTheSecondSummaryLevel)
{
    HierarchicalBitSet set = MakeClear(kLevelTwoBits + kWordBits);
    ExpectLowestFirstAcross(set, kLevelTwoBits - 1u, kLevelTwoBits);
}

TEST(HierarchicalBitSet, LastBitOfTwentyFourBitsIsFound)
{
    HierarchicalBitSet set = MakeClear(kTwentyFourBits);
    ExpectLowestFirstAcross(set, kTwentyFourBits - kWordBits - 1u, kTwentyFourBits - 1u);
}

// A bit set before the set grows a level stays the lowest set bit after the growth.
TEST(HierarchicalBitSet, GrowthKeepsASetBitFound)
{
    HierarchicalBitSet set = MakeClear(3u);
    set.Set(1u);
    for (uint32_t bit = 3u; bit < kLevelOneBits + 1u; ++bit)
        set.PushBack();
    EXPECT_EQ(set.FindLowestSet(), 1u);
    set.Reset(1u);
    set.Set(kLevelOneBits);
    EXPECT_EQ(set.FindLowestSet(), kLevelOneBits);
}

// The trim stops at the last clear bit, inside a word, and lowers the set count.
TEST(HierarchicalBitSet, TrimTrailingSetStopsAtTheLastClearBit)
{
    HierarchicalBitSet set = MakeClear(kWordBits + 5u);
    set.Set(2u);
    for (uint32_t bit = kWordBits + 2u; bit < kWordBits + 5u; ++bit)
        set.Set(bit);
    EXPECT_EQ(set.TrimTrailingSet(), kWordBits + 2u);
    EXPECT_EQ(set.GetSize(), kWordBits + 2u);
    EXPECT_EQ(set.GetSetCount(), 1u);
    EXPECT_EQ(set.FindLowestSet(), 2u);
    set.PushBack();
    EXPECT_FALSE(set.IsSet(kWordBits + 2u)) << "a bit pushed after a trim is clear";
}

TEST(HierarchicalBitSet, TrimTrailingSetKeepsAClearLastBit)
{
    HierarchicalBitSet set = MakeClear(10u);
    set.Set(3u);
    EXPECT_EQ(set.TrimTrailingSet(), 10u);
    EXPECT_EQ(set.GetSetCount(), 1u);
}

TEST(HierarchicalBitSet, TrimTrailingSetOfEverySetBitEmptiesTheSet)
{
    HierarchicalBitSet set = MakeClear(2u * kWordBits + 2u);
    for (uint32_t bit = 0; bit < 2u * kWordBits + 2u; ++bit)
        set.Set(bit);
    EXPECT_EQ(set.TrimTrailingSet(), 0u);
    EXPECT_EQ(set.GetSetCount(), 0u);
    EXPECT_EQ(set.FindLowestSet(), HierarchicalBitSet::kNone);
}

// Whole words trimmed away leave no summary bit, so a bit set after the set grows back is found.
TEST(HierarchicalBitSet, TrimTrailingSetClearsTheSummaryOfTrimmedWords)
{
    HierarchicalBitSet set = MakeClear(4u * kWordBits);
    for (uint32_t bit = 2u * kWordBits; bit < 4u * kWordBits; ++bit)
        set.Set(bit);
    EXPECT_EQ(set.TrimTrailingSet(), 2u * kWordBits);
    for (uint32_t bit = 2u * kWordBits; bit < 4u * kWordBits; ++bit)
        set.PushBack();
    set.Set(3u * kWordBits + 8u);
    EXPECT_EQ(set.FindLowestSet(), 3u * kWordBits + 8u);
}

// A trim that empties a whole first-level summary word clears its bit in the level above.
TEST(HierarchicalBitSet, TrimTrailingSetClearsEveryLevelAboveATrimmedSummaryWord)
{
    HierarchicalBitSet set = MakeClear(3u * kLevelOneBits);
    for (uint32_t bit = kLevelOneBits; bit < 3u * kLevelOneBits; ++bit)
        set.Set(bit);
    EXPECT_EQ(set.TrimTrailingSet(), kLevelOneBits);
    for (uint32_t bit = kLevelOneBits; bit < 3u * kLevelOneBits; ++bit)
        set.PushBack();
    set.Set(2u * kLevelOneBits + 8u);
    EXPECT_EQ(set.FindLowestSet(), 2u * kLevelOneBits + 8u);
}

TEST(HierarchicalBitSet, ClearRemovesEveryBit)
{
    HierarchicalBitSet set = MakeClear(kLevelOneBits + 1u);
    set.Set(5u);
    set.Set(kLevelOneBits);
    set.Clear();
    EXPECT_EQ(set.GetSize(), 0u);
    EXPECT_EQ(set.GetSetCount(), 0u);
    EXPECT_EQ(set.FindLowestSet(), HierarchicalBitSet::kNone);
    for (uint32_t bit = 0; bit < 8u; ++bit)
        set.PushBack();
    EXPECT_FALSE(set.IsSet(5u)) << "a bit set before the clear came back set";
    set.Set(6u);
    EXPECT_EQ(set.FindLowestSet(), 6u);
}
