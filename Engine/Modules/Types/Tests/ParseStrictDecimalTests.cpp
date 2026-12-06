#include <Types/ParseNumber.h>
#include <Types/FormatNumber.h>

#include <cmath>
#include <format>
#include <limits>

#include <gtest/gtest.h>

using GameEngine::ParseNumberStatus;
using GameEngine::ParseStrictDecimal;

namespace {

double Parsed(std::string_view text)
{
    double value = 0.0;
    EXPECT_TRUE(ParseStrictDecimal(text, value)) << "expected '" << text << "' to parse";
    return value;
}

bool Rejects(std::string_view text)
{
    double value = -12345.0;
    const bool ok = ParseStrictDecimal(text, value);
    // A refusal must leave the caller's value alone.
    EXPECT_TRUE(ok || value == -12345.0);
    return !ok;
}

} // namespace

TEST(ParseStrictDecimal, ReadsPlainDecimals)
{
    EXPECT_DOUBLE_EQ(Parsed("0"), 0.0);
    EXPECT_DOUBLE_EQ(Parsed("1.45"), 1.45);
    EXPECT_DOUBLE_EQ(Parsed("-2.5"), -2.5);
    EXPECT_DOUBLE_EQ(Parsed(".5"), 0.5);
    EXPECT_DOUBLE_EQ(Parsed("1e3"), 1000.0);
    EXPECT_DOUBLE_EQ(Parsed("-1.5E-2"), -0.015);
}

TEST(ParseStrictDecimal, TrimsSurroundingSpace)
{
    EXPECT_DOUBLE_EQ(Parsed("  3.5  "), 3.5);
    EXPECT_DOUBLE_EQ(Parsed("\t-1\n"), -1.0);
}

// strtod_l takes these and from_chars does not. The whole point of this
// function is that the two platforms answer the same way.
TEST(ParseStrictDecimal, RefusesWhatOnlyOnePlatformWouldTake)
{
    EXPECT_TRUE(Rejects("0x10"));
    EXPECT_TRUE(Rejects("-0X1p3"));
    EXPECT_TRUE(Rejects("inf"));
    EXPECT_TRUE(Rejects("-inf"));
    EXPECT_TRUE(Rejects("nan"));
    EXPECT_TRUE(Rejects("INFINITY"));
}

TEST(ParseStrictDecimal, RefusesALeadingPlusItCannotConsume)
{
    // One '+' is consumed, so the number behind it still reads.
    EXPECT_DOUBLE_EQ(Parsed("+7"), 7.0);
    EXPECT_TRUE(Rejects("++7"));
    EXPECT_TRUE(Rejects("+"));
}

TEST(ParseStrictDecimal, RefusesAnythingLeftOverAfterTheNumber)
{
    EXPECT_TRUE(Rejects("1.5px"));
    EXPECT_TRUE(Rejects("1.5 2.5"));
    EXPECT_TRUE(Rejects("12,5"));
    EXPECT_TRUE(Rejects("5%"));
}

TEST(ParseStrictDecimal, RefusesEmptyAndNonNumeric)
{
    EXPECT_TRUE(Rejects(""));
    EXPECT_TRUE(Rejects("   "));
    EXPECT_TRUE(Rejects("abc"));
    EXPECT_TRUE(Rejects("-"));
}

TEST(ParseStrictDecimal, RefusesAnOverflowRatherThanReturningInfinity)
{
    EXPECT_TRUE(Rejects("1e400"));
    EXPECT_TRUE(Rejects("-1e400"));
}

TEST(ParseStrictDecimalFloat, ReadsAStrictDecimalThatAFloatHolds)
{
    float value = 0.0f;
    ASSERT_TRUE(GameEngine::ParseStrictDecimalFloat(" -2.5 ", value));
    EXPECT_EQ(-2.5f, value);
    ASSERT_TRUE(GameEngine::ParseStrictDecimalFloat("3.4028234663852886e38", value));
    EXPECT_EQ(std::numeric_limits<float>::max(), value);
}

TEST(ParseStrictDecimalFloat, RefusesWhatParseStrictDecimalRefusesAndPastTheFloatRange)
{
    for (const char* text : {"0x10", "inf", "nan", "1.5px", "", "3.5e38", "-1e39", "1e300", "3.4028236e38"})
    {
        float value = -12345.0f;
        EXPECT_FALSE(GameEngine::ParseStrictDecimalFloat(text, value)) << text;
        EXPECT_EQ(-12345.0f, value) << text;
    }
}

// The float range ends half a unit in the last place above the largest float: text just below it reads the
// largest float, with either sign, and text from it on is refused.
TEST(ParseStrictDecimalFloat, TheRangeEndsHalfAUnitAboveTheLargestFloat)
{
    constexpr double kFirstOverflow = static_cast<double>(std::numeric_limits<float>::max()) + 0x1p103;
    const double lastAccepted = std::nextafter(kFirstOverflow, 0.0);
    for (const double value : {lastAccepted, -lastAccepted})
    {
        float parsed = 0.0f;
        ASSERT_TRUE(GameEngine::ParseStrictDecimalFloat(std::format("{}", value), parsed)) << value;
        EXPECT_EQ(std::fabs(parsed), std::numeric_limits<float>::max());
        EXPECT_TRUE(GameEngine::RoundsToFiniteFloat(value));
    }
    float limitText = 0.0f;
    ASSERT_TRUE(GameEngine::ParseStrictDecimalFloat("-3.4028235e+38", limitText));
    EXPECT_EQ(limitText, std::numeric_limits<float>::lowest());
    for (const double value : {kFirstOverflow, -kFirstOverflow})
    {
        float parsed = -7.0f;
        EXPECT_FALSE(GameEngine::ParseStrictDecimalFloat(std::format("{}", value), parsed)) << value;
        EXPECT_EQ(parsed, -7.0f);
        EXPECT_FALSE(GameEngine::RoundsToFiniteFloat(value));
    }
}

TEST(ParseNumber, ReportsAValuePastTheRangeApartFromANonNumber)
{
    float floatValue = 0.0f;
    double doubleValue = 0.0;
    std::size_t consumed = 0;
    for (const char* text : {"1e39", "-1e39", "1e-46"})
        EXPECT_EQ(ParseNumberStatus::OutOfRange, GameEngine::ParseFloat(text, floatValue, consumed)) << text;
    for (const char* text : {"1e400", "-1e400", "1e-400"})
        EXPECT_EQ(ParseNumberStatus::OutOfRange, GameEngine::ParseDouble(text, doubleValue, consumed)) << text;
    for (const char* text : {"", "abc", "-", "e5"})
    {
        EXPECT_EQ(ParseNumberStatus::NoNumber, GameEngine::ParseFloat(text, floatValue, consumed)) << text;
        EXPECT_EQ(ParseNumberStatus::NoNumber, GameEngine::ParseDouble(text, doubleValue, consumed)) << text;
    }
    ASSERT_EQ(ParseNumberStatus::Ok, GameEngine::ParseDouble("2.5px", doubleValue, consumed));
    EXPECT_EQ(2.5, doubleValue);
    EXPECT_EQ(3u, consumed);
}

TEST(ParseNumber, AcceptsSubnormals)
{
    float floatValue = 0.0f;
    double doubleValue = 0.0;
    std::size_t consumed = 0;
    ASSERT_EQ(ParseNumberStatus::Ok, GameEngine::ParseFloat("1e-45", floatValue, consumed));
    EXPECT_EQ(std::numeric_limits<float>::denorm_min(), floatValue);
    ASSERT_EQ(ParseNumberStatus::Ok, GameEngine::ParseDouble("-5e-324", doubleValue, consumed));
    EXPECT_EQ(-std::numeric_limits<double>::denorm_min(), doubleValue);
    EXPECT_EQ(std::numeric_limits<float>::denorm_min(), GameEngine::ParseFloat("1e-45"));
    EXPECT_EQ(std::numeric_limits<double>::denorm_min(), GameEngine::ParseDouble("5e-324"));
}

TEST(ParseNumber, RemoveThousandsSpacesTakesOnlyWellFormedGroups)
{
    EXPECT_EQ(GameEngine::RemoveThousandsSpaces("-300 000.0001"), "-300000.0001");
    EXPECT_EQ(GameEngine::RemoveThousandsSpaces(" 1 234 567 "), "1234567");
    EXPECT_EQ(GameEngine::RemoveThousandsSpaces("30 00"), "30 00");
    EXPECT_EQ(GameEngine::RemoveThousandsSpaces("1 2345"), "1 2345");
    EXPECT_EQ(GameEngine::RemoveThousandsSpaces("12.5"), "12.5");
    EXPECT_EQ(GameEngine::RemoveThousandsSpaces(GameEngine::InsertThousandsSpaces("-299000.0003")), "-299000.0003");
}
