// The display number formats, all locale-independent.

#include "Types/FormatNumber.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>

using GameEngine::AppendHexBytes;
using GameEngine::FormatFixed;
using GameEngine::FormatFixedPlaces;
using GameEngine::FormatGroupedWholeNumber;
using GameEngine::FormatHex;
using GameEngine::FormatMeters;
using GameEngine::FormatPercentApart;

TEST(FormatNumberTests, FormatFixedTrimsTrailingZerosAndNeverReadsMinusZero)
{
    EXPECT_EQ(FormatFixed(12.5, 3), "12.5");
    EXPECT_EQ(FormatFixed(3.0, 2), "3");
    EXPECT_EQ(FormatFixed(1.23456, 2), "1.23");
    EXPECT_EQ(FormatFixed(-4.25, 3), "-4.25");
    EXPECT_EQ(FormatFixed(1500.0, 0), "1500");
    EXPECT_EQ(FormatFixed(-0.0001, 3), "0");
    EXPECT_EQ(FormatFixed(std::numeric_limits<double>::infinity(), 3), "inf");
}

TEST(FormatNumberTests, FormatFixedPlacesKeepsTrailingZerosAndNeverReadsMinusZero)
{
    EXPECT_EQ(FormatFixedPlaces(12.5, 2), "12.50");
    EXPECT_EQ(FormatFixedPlaces(3.0, 1), "3.0");
    EXPECT_EQ(FormatFixedPlaces(1.23456, 2), "1.23");
    EXPECT_EQ(FormatFixedPlaces(1500.0, 0), "1500");
    EXPECT_EQ(FormatFixedPlaces(-4.25, 3), "-4.250");
    EXPECT_EQ(FormatFixedPlaces(-0.0001, 2), "0.00");
    EXPECT_EQ(FormatFixedPlaces(-std::numeric_limits<double>::infinity(), 2), "-inf");
}

// One decimal as a rule; a value whose one-decimal text equals the limit's gets one more digit, up to three.
TEST(FormatNumberTests, FormatPercentApartNeverReadsAsTheLimit)
{
    EXPECT_EQ(FormatPercentApart(0.056, 0.03), "5.6%");
    EXPECT_EQ(FormatPercentApart(0.0304, 0.03), "3.04%");
    EXPECT_EQ(FormatPercentApart(0.8996, 0.9), "89.96%");
    EXPECT_EQ(FormatPercentApart(0.81, 0.9), "81%");
    EXPECT_EQ(FormatPercentApart(0.03, 0.03), "3%") << "a value equal to the limit reads as it";
}

TEST(FormatNumberTests, FormatMetersGivesTheLengthToItsDecimalsAndTheUnit)
{
    EXPECT_EQ(FormatMeters(12.5, 1), "12.5 m");
    EXPECT_EQ(FormatMeters(4.0414, 2), "4.04 m");
    EXPECT_EQ(FormatMeters(2.5, 2), "2.5 m");
    EXPECT_EQ(FormatMeters(10.0, 1), "10 m");
    EXPECT_EQ(FormatMeters(61.97, 1), "62 m");
    EXPECT_EQ(FormatMeters(-0.01, 1), "0 m");
}

TEST(FormatNumberTests, FormatByteSizeGivesTheLargestUnitThatFits)
{
    constexpr std::uint64_t kKilobyte = 1024;
    constexpr std::uint64_t kMegabyte = kKilobyte * 1024;
    constexpr std::uint64_t kGigabyte = kMegabyte * 1024;
    EXPECT_EQ(GameEngine::FormatByteSize(0), "0 B");
    EXPECT_EQ(GameEngine::FormatByteSize(kKilobyte - 1), "1023 B");
    EXPECT_EQ(GameEngine::FormatByteSize(kKilobyte), "1 KB");
    EXPECT_EQ(GameEngine::FormatByteSize(64 * kKilobyte), "64 KB");
    EXPECT_EQ(GameEngine::FormatByteSize(5 * kMegabyte), "5 MB");
    EXPECT_EQ(GameEngine::FormatByteSize(kMegabyte + kMegabyte / 2), "1.5 MB");
    EXPECT_EQ(GameEngine::FormatByteSize(2 * kGigabyte), "2 GB");
}

TEST(FormatNumberTests, FormatDecimalByteSizeCountsInThousands)
{
    EXPECT_EQ(GameEngine::FormatDecimalByteSize(999), "999 B");
    EXPECT_EQ(GameEngine::FormatDecimalByteSize(1000), "1 KB");
    EXPECT_EQ(GameEngine::FormatDecimalByteSize(7'500'000), "7.5 MB");
    EXPECT_EQ(GameEngine::FormatDecimalByteSize(10'000'000), "10 MB");
    EXPECT_EQ(GameEngine::FormatDecimalByteSize(128'000'000), "128 MB");
    EXPECT_EQ(GameEngine::FormatDecimalByteSize(999'999), "1 MB") << "the rounded value reaches 1000";
    EXPECT_EQ(GameEngine::FormatDecimalByteSize(2'000'000'000), "2 GB");
}

TEST(FormatNumberTests, FormatByteSizeGivesTheNextUnitWhenTheRoundedValueReaches1024)
{
    constexpr std::uint64_t kKilobyte = 1024;
    constexpr std::uint64_t kMegabyte = kKilobyte * 1024;
    constexpr std::uint64_t kGigabyte = kMegabyte * 1024;
    EXPECT_EQ(GameEngine::FormatByteSize(kMegabyte - kKilobyte), "1023 KB");
    EXPECT_EQ(GameEngine::FormatByteSize(kMegabyte - 1), "1 MB");
    EXPECT_EQ(GameEngine::FormatByteSize(kGigabyte - kMegabyte), "1023 MB");
    EXPECT_EQ(GameEngine::FormatByteSize(kGigabyte - 1), "1 GB");
}

TEST(FormatNumberTests, ATotalOfShownSizesFormatsAsTheSumOfTheirTexts)
{
    constexpr std::uint64_t kTenPointSixSixMegabytes = 11177820;
    constexpr std::uint64_t kMegabyte = 1024 * 1024;
    ASSERT_EQ(GameEngine::FormatByteSize(kTenPointSixSixMegabytes), "10.7 MB");
    EXPECT_EQ(GameEngine::FormatByteSize(GameEngine::ShownByteSize(kTenPointSixSixMegabytes) * 2), "21.4 MB")
        << "two rows of 10.7 MB total 21.4 MB, not the 21.3 MB of their bytes";
    EXPECT_EQ(GameEngine::FormatByteSize(GameEngine::ShownByteSize(43 * 1024 + 300) * 3), "129 KB");
    EXPECT_EQ(GameEngine::ShownByteSize(640), 640u) << "bytes below a kilobyte show whole";
    EXPECT_EQ(GameEngine::ShownByteSize(kMegabyte - 1), kMegabyte) << "a size shown as \"1 MB\" counts as 1 MB";
}

TEST(FormatNumberTests, ShownByteSizeIsTheSizeItsTextShowsInEachUnit)
{
    constexpr std::uint64_t kKilobyte = 1024;
    constexpr std::uint64_t kMegabyte = kKilobyte * 1024;
    constexpr std::uint64_t kGigabyte = kMegabyte * 1024;
    constexpr std::uint64_t kTenPointSixEightGigabytes = 10 * kGigabyte + 700 * kMegabyte;
    EXPECT_EQ(GameEngine::ShownByteSize(0), 0u);
    EXPECT_EQ(GameEngine::ShownByteSize(64 * kKilobyte), 64 * kKilobyte);
    EXPECT_EQ(GameEngine::ShownByteSize(kMegabyte + kMegabyte / 2), kMegabyte + kMegabyte / 2);
    EXPECT_EQ(GameEngine::ShownByteSize(2 * kGigabyte + kGigabyte / 2), 2 * kGigabyte + kGigabyte / 2);
    ASSERT_EQ(GameEngine::FormatByteSize(kTenPointSixEightGigabytes), "10.7 GB");
    EXPECT_EQ(GameEngine::ShownByteSize(kTenPointSixEightGigabytes), 11'489'037'517u) << "10.7 GB to the nearest byte";
}

TEST(FormatNumberTests, FormatGroupedWholeNumberRoundsToWholeAndGroupsTheDigits)
{
    EXPECT_EQ(FormatGroupedWholeNumber(1048576.0), "1,048,576");
    EXPECT_EQ(FormatGroupedWholeNumber(2000000.4), "2,000,000");
    EXPECT_EQ(FormatGroupedWholeNumber(250880.5), "250,881");
    EXPECT_EQ(FormatGroupedWholeNumber(999.6), "1,000");
    EXPECT_EQ(FormatGroupedWholeNumber(100.0), "100");
    EXPECT_EQ(FormatGroupedWholeNumber(-2500.6), "-2,501");
    EXPECT_EQ(FormatGroupedWholeNumber(-0.4), "0");
    EXPECT_EQ(FormatGroupedWholeNumber(1e15), "1e+15");
    EXPECT_EQ(FormatGroupedWholeNumber(std::numeric_limits<double>::infinity()), "inf");
    EXPECT_EQ(FormatGroupedWholeNumber(std::numeric_limits<double>::quiet_NaN()), "nan");
}

TEST(FormatNumberTests, AppendHexBytesAppendsTwoLowercaseDigitsPerByte)
{
    const std::uint8_t bytes[] = {0x00, 0x0a, 0x7f, 0xff};
    std::string text = "id:";
    AppendHexBytes(text, bytes);
    EXPECT_EQ(text, "id:000a7fff");
}

TEST(FormatNumberTests, FormatHexWritesLowercaseDigitsPaddedToTheMinimumCount)
{
    EXPECT_EQ(FormatHex(0), "0");
    EXPECT_EQ(FormatHex(0xab), "ab");
    EXPECT_EQ(FormatHex(0xab, 4), "00ab");
    EXPECT_EQ(FormatHex(0, 8), "00000000");
    EXPECT_EQ(FormatHex(0x12345, 2), "12345");
    EXPECT_EQ(FormatHex(std::numeric_limits<std::uint64_t>::max()), "ffffffffffffffff");
}

TEST(FormatNumberTests, InsertThousandsSpacesGroupsTheIntegerPartFromFiveDigits)
{
    EXPECT_EQ(GameEngine::InsertThousandsSpaces("1234.5"), "1234.5");
    EXPECT_EQ(GameEngine::InsertThousandsSpaces("12345.5"), "12 345.5");
    EXPECT_EQ(GameEngine::InsertThousandsSpaces("-300000.0001"), "-300 000.0001");
    EXPECT_EQ(GameEngine::InsertThousandsSpaces("50000000"), "50 000 000");
    EXPECT_EQ(GameEngine::InsertThousandsSpaces("12345e3"), "12 345e3");
}
