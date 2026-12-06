#include "Types/LittleEndianReader.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

#include <gtest/gtest.h>

using GameEngine::LittleEndianReader;

TEST(LittleEndianReader, ReadsValuesLowByteFirstUpToTheLastByte)
{
    const std::array<std::uint8_t, 7> bytes = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
    LittleEndianReader reader(bytes);
    std::uint32_t word = 0;
    std::uint16_t half = 0;
    std::uint8_t last = 0;
    ASSERT_TRUE(reader.Read(word));
    ASSERT_TRUE(reader.Read(half));
    ASSERT_TRUE(reader.Read(last));
    EXPECT_EQ(word, 0x04030201u);
    EXPECT_EQ(half, 0x0605u);
    EXPECT_EQ(last, 0x07u);
    EXPECT_EQ(reader.Offset(), bytes.size());
    EXPECT_TRUE(reader.AtEnd());
}

TEST(LittleEndianReader, ReadsAnEightByteValueLowByteFirst)
{
    const std::array<std::uint8_t, 8> bytes = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x88};
    LittleEndianReader reader(bytes);
    std::uint64_t value = 0;
    ASSERT_TRUE(reader.Read(value));
    EXPECT_EQ(value, 0x8807060504030201ull);
    EXPECT_TRUE(reader.AtEnd());
}

TEST(LittleEndianReader, AReadOneBytePastTheEndIsRefusedAndMovesNothing)
{
    const std::array<std::uint8_t, 3> bytes = {0xAA, 0xBB, 0xCC};
    LittleEndianReader reader(bytes);
    std::uint32_t word = 7;
    EXPECT_FALSE(reader.Read(word));
    EXPECT_EQ(word, 7u);
    const std::uint8_t* run = nullptr;
    EXPECT_FALSE(reader.Take(4, run));
    EXPECT_EQ(run, nullptr);
    EXPECT_EQ(reader.Offset(), 0u);
    ASSERT_TRUE(reader.Take(3, run));
    EXPECT_EQ(run, bytes.data());
    std::uint8_t past = 0;
    EXPECT_FALSE(reader.Read(past));
    EXPECT_TRUE(reader.AtEnd());
}

TEST(LittleEndianReader, ACountThatWouldWrapPastTheEndIsRefused)
{
    const std::array<std::uint8_t, 4> bytes = {1, 2, 3, 4};
    LittleEndianReader reader(bytes);
    const std::uint8_t* run = nullptr;
    ASSERT_TRUE(reader.Take(1, run));
    // Offset 1 plus this count wraps to 0, so a check written as a sum would let it through.
    EXPECT_FALSE(reader.Take(std::numeric_limits<std::size_t>::max(), run));
    EXPECT_EQ(reader.Offset(), 1u);
}

TEST(LittleEndianReader, AnEmptySpanReadsNothing)
{
    LittleEndianReader reader(std::span<const std::uint8_t>{});
    EXPECT_TRUE(reader.AtEnd());
    std::uint8_t value = 0;
    EXPECT_FALSE(reader.Read(value));
    const std::uint8_t* run = nullptr;
    EXPECT_FALSE(reader.Take(1, run));
    EXPECT_TRUE(reader.Take(0, run));
    EXPECT_EQ(reader.Offset(), 0u);
}
