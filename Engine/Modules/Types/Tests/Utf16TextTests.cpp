#include "Types/Utf16Text.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr char16_t kReplacement = 0xFFFD;

// The units of all of `utf8` in a buffer that holds every unit: no character can take more units than bytes.
std::u16string ConvertWhole(std::string_view utf8)
{
    std::u16string units(utf8.size(), u'\0');
    const Utf16Conversion done = Utf8ToUtf16Into(utf8, std::span<char16_t>(units));
    EXPECT_EQ(done.BytesRead, utf8.size()) << "the buffer holds every unit";
    units.resize(done.UnitsWritten);
    return units;
}

} // namespace

// "aЖ日😀": letters of one, two, three and four bytes. The letter above U+FFFF becomes a surrogate pair.
TEST(Utf16TextTests, EachLetterBecomesItsUtf16Units)
{
    EXPECT_EQ(ConvertWhole("a\xD0\x96\xE6\x97\xA5\xF0\x9F\x98\x80"), u"aЖ日\U0001F600");
    EXPECT_EQ(ConvertWhole("\xF4\x8F\xBF\xBF"), u"\U0010FFFF");
    EXPECT_EQ(ConvertWhole(""), u"");
}

// Every buffer size from 0 to past the text's units. The conversion stops before the first letter whose units do not
// fit, so it reads whole letters only, and it never writes one half of a surrogate pair.
TEST(Utf16TextTests, TheConversionStopsBeforeALetterWhoseUnitsDoNotFit)
{
    const std::string_view text = "a\xD0\x96\xE6\x97\xA5\xF0\x9F\x98\x80z";
    const std::u16string whole = u"aЖ日\U0001F600z";
    // The bytes read when the buffer holds `size` units: the pair of U+1F600 needs units 3 and 4 together.
    const std::array<std::size_t, 7> expectedBytes{0, 1, 3, 6, 6, 10, 11};

    for (std::size_t size = 0; size < expectedBytes.size(); ++size)
    {
        std::vector<char16_t> units(size, u'\0');
        const Utf16Conversion done = Utf8ToUtf16Into(text, std::span<char16_t>(units));
        EXPECT_EQ(done.BytesRead, expectedBytes[size]) << "buffer of " << size << " units";
        ASSERT_LE(done.UnitsWritten, size);
        EXPECT_EQ(std::u16string(units.data(), done.UnitsWritten), whole.substr(0, done.UnitsWritten))
            << "buffer of " << size << " units";
        EXPECT_EQ(std::u16string(units.data(), done.UnitsWritten), ConvertWhole(text.substr(0, done.BytesRead)));
    }
}

// The ill-formed inputs and the units that MultiByteToWideChar(CP_UTF8, 0) gives for them on Windows 11. A byte that
// starts no sequence is one part. A lead byte takes the continuation byte after it, and the part grows over more
// continuation bytes only while it starts a well-formed sequence.
TEST(Utf16TextTests, EachIllFormedPartBecomesOneReplacementCharacter)
{
    struct Case
    {
        std::string_view Utf8;
        std::u16string_view Units;
    };
    const Case cases[] = {
        {"a\xC0\x80" "b", u"a��b"},            // overlong, from a byte that starts no sequence
        {"a\xE0\x80\x80" "b", u"a��b"},        // overlong of three bytes
        {"a\xE0\x9F\xBF" "b", u"a��b"},
        {"a\xED\xA0\x80" "b", u"a��b"},        // a surrogate half
        {"a\xF0\x80\x80\x80" "b", u"a���b"}, // overlong of four bytes
        {"a\xF4\x90\x80\x80" "b", u"a���b"}, // past U+10FFFF
        {"a\xF5\x80\x80\x80" "b", u"a����b"},
        {"a\xFF" "b", u"a�b"},
        {"a\x80\x80" "b", u"a��b"},             // continuation bytes with no lead byte
        {"a\xE6\x97" "b", u"a�b"},                   // a letter that ASCII cuts
        {"a\xF0\x9F\x98" "b", u"a�b"},
        {"a\xE1\x80\xC2\x80" "b", u"a�\u0080b"},     // a letter that the next lead byte cuts
        {"abc\xE6", u"abc�"},                        // a lead byte at the end
        {"a\xF0\x9F\x98", u"a�"},
    };
    for (const Case& test : cases)
        EXPECT_EQ(ConvertWhole(test.Utf8), test.Units) << ::testing::PrintToString(std::string(test.Utf8));
}

// Long ill-formed inputs of a console sink, with the count of U+FFFD that Windows gives for each.
TEST(Utf16TextTests, LongIllFormedRunsGiveOneReplacementCharacterForEachPart)
{
    struct Case
    {
        std::string Utf8;
        std::size_t Replacements;
    };
    std::string highBytes;
    for (int repeat = 0; repeat < 200; ++repeat)
        for (int byte = 0xF5; byte <= 0xFF; ++byte)
            highBytes += static_cast<char>(byte);
    const Case cases[] = {
        {std::string(3000, '\x80'), 3000},
        {std::string(10, 'x') + std::string(1030, '\x80') + "tail", 1030},
        {std::string(1018, 'a') + '\xF0' + std::string(20, 'b'), 1},
        {highBytes, 2200},
        {"\xF0\x9F\x98" + std::string(2000, 'z'), 1},
    };
    for (const Case& test : cases)
    {
        const std::u16string units = ConvertWhole(test.Utf8);
        EXPECT_EQ(static_cast<std::size_t>(std::count(units.begin(), units.end(), kReplacement)), test.Replacements);
        EXPECT_EQ(units.size() - test.Replacements,
                  static_cast<std::size_t>(std::count_if(test.Utf8.begin(), test.Utf8.end(),
                                                         [](char byte) { return byte >= 'a' && byte <= 'z'; })))
            << "every ASCII letter stays";
    }
}

TEST(Utf16TextTests, ANulByteStays)
{
    EXPECT_EQ(ConvertWhole(std::string_view("before\0after", 12)), std::u16string_view(u"before\0after", 12));
}

// A repair keeps well-formed text and puts one U+FFFD in the place of each ill-formed part, as the conversion does.
TEST(Utf16TextTests, ARepairReplacesEachIllFormedPartOnce)
{
    const std::string_view wellFormed = "Caf\xC3\xA9 \xF0\x9F\x98\x80";
    EXPECT_EQ(ReplaceIllFormedUtf8(wellFormed), wellFormed);
    EXPECT_EQ(ReplaceIllFormedUtf8("caf\xE9"), "caf\xEF\xBF\xBD") << "a code page 1252 letter is one part";
    EXPECT_EQ(ReplaceIllFormedUtf8("a\xE2\x82" "b"), "a\xEF\xBF\xBD" "b") << "a cut sequence is one part";
    EXPECT_EQ(ReplaceIllFormedUtf8("\xED\xA0\x80"), "\xEF\xBF\xBD\xEF\xBF\xBD")
        << "a surrogate half in UTF-8 is two parts, as MultiByteToWideChar finds it";
    EXPECT_EQ(ReplaceIllFormedUtf8(std::string_view("a\0b", 3)), std::string_view("a\0b", 3));
}
