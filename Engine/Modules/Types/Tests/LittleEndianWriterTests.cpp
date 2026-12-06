#include "Types/LittleEndianReader.h"
#include "Types/LittleEndianWriter.h"

#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

using GameEngine::LittleEndianReader;
using GameEngine::LittleEndianWriter;

TEST(LittleEndianWriter, AppendsEachWidthLowByteFirstAndTheReaderReadsItBack)
{
    std::vector<std::uint8_t> bytes = {0xAA};
    LittleEndianWriter writer(bytes);
    writer.Write<std::uint8_t>(0x01);
    writer.Write<std::uint16_t>(0x0302);
    writer.Write<std::uint32_t>(0x07060504u);
    writer.Write<std::uint64_t>(0x8F0E0D0C0B0A0908ull);
    const std::vector<std::uint8_t> expected = {0xAA, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
                                                0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x8F};
    EXPECT_EQ(bytes, expected);

    LittleEndianReader reader(bytes);
    std::uint8_t first = 0, byte = 0;
    std::uint16_t half = 0;
    std::uint32_t word = 0;
    std::uint64_t wide = 0;
    ASSERT_TRUE(reader.Read(first) && reader.Read(byte) && reader.Read(half) && reader.Read(word) && reader.Read(wide));
    EXPECT_EQ(byte, 0x01u);
    EXPECT_EQ(half, 0x0302u);
    EXPECT_EQ(word, 0x07060504u);
    EXPECT_EQ(wide, 0x8F0E0D0C0B0A0908ull);
    EXPECT_TRUE(reader.AtEnd());
}
