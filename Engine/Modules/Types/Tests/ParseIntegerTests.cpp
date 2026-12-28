#include <Types/FormatNumber.h>
#include <Types/ParseNumber.h>

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using GameEngine::AppendHexBytes;
using GameEngine::ParseHexBytes;
using GameEngine::ParseInt;
using GameEngine::ParseUnsigned;

TEST(ParseIntegerTests, ParseIntReadsAWholeDecimalInteger)
{
    EXPECT_EQ(ParseInt("0"), 0);
    EXPECT_EQ(ParseInt("42"), 42);
    EXPECT_EQ(ParseInt("-17"), -17);
    EXPECT_EQ(ParseInt("9223372036854775807"), std::numeric_limits<int64_t>::max());
    EXPECT_EQ(ParseInt("-9223372036854775808"), std::numeric_limits<int64_t>::min());
}

TEST(ParseIntegerTests, ParseIntRefusesAnythingButTheNumber)
{
    for (const char* text : {"", "-", "+1", " 1", "1 ", "12abc", "0x10", "1.5", "9223372036854775808"})
        EXPECT_FALSE(ParseInt(text).has_value()) << "'" << text << "'";
}

TEST(ParseIntegerTests, ParseUnsignedReadsDigitsOnly)
{
    EXPECT_EQ(ParseUnsigned("0"), 0u);
    EXPECT_EQ(ParseUnsigned("18446744073709551615"), std::numeric_limits<uint64_t>::max());
    for (const char* text : {"", "-1", "+1", " 7", "7 ", "18446744073709551616", "1e3"})
        EXPECT_FALSE(ParseUnsigned(text).has_value()) << "'" << text << "'";
}

TEST(ParseIntegerTests, ParseUnsignedReadsHexDigitsOfEitherCaseInBase16)
{
    EXPECT_EQ(ParseUnsigned("4c", 16), 0x4Cu);
    EXPECT_EQ(ParseUnsigned("4C", 16), 0x4Cu);
    EXPECT_EQ(ParseUnsigned("aBcDeF", 16), 0xABCDEFu);
    EXPECT_EQ(ParseUnsigned("ffffffffffffffff", 16), std::numeric_limits<uint64_t>::max());
    for (const char* text : {"", "0x4c", "4g", "-1"})
        EXPECT_FALSE(ParseUnsigned(text, 16).has_value()) << "'" << text << "'";
}

TEST(ParseIntegerTests, ParseHexBytesReadsBackWhatAppendHexBytesWrites)
{
    const std::vector<std::uint8_t> bytes = {0x00, 0x0a, 0x7f, 0xff};
    std::string text;
    AppendHexBytes(text, bytes);
    std::vector<std::uint8_t> read;
    ASSERT_TRUE(ParseHexBytes(text, read));
    EXPECT_EQ(read, bytes);
    ASSERT_TRUE(ParseHexBytes("7FfF", read));
    EXPECT_EQ(read, (std::vector<std::uint8_t>{0x7f, 0xff}));
    ASSERT_TRUE(ParseHexBytes("", read));
    EXPECT_TRUE(read.empty());
}

TEST(ParseIntegerTests, ParseHexBytesRefusesAnOddCountAndABadDigit)
{
    std::vector<std::uint8_t> read;
    for (const char* text : {"0", "00f", "00zz", "0x0a", " 0a0", "-1", "+1"})
        EXPECT_FALSE(ParseHexBytes(text, read)) << "'" << text << "'";
}
