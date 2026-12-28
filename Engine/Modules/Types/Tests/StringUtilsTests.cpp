#include <gtest/gtest.h>

#include "Memory/AllocationCountScope.h"
#include "Types/StringUtils.h"

#include <cctype>
#include <clocale>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

template <class Text>
concept CanSplit = requires(Text&& text) { Split(std::forward<Text>(text), ','); };

template <class Text>
concept CanSplitAtAnyOf = requires(Text&& text) { SplitAtAnyOf(std::forward<Text>(text), ",;"); };

template <class Delimiter>
concept CanSplitAt = requires(std::string_view text, Delimiter delimiter) { Split(text, delimiter); };

template <class Text>
concept CanTrimToView = requires(Text&& text) { TrimWhitespaceView(std::forward<Text>(text)); };

template <class Text>
concept CanTrimAnyOfToView = requires(Text&& text) { TrimAnyOfView(std::forward<Text>(text), " "); };

// A view into a temporary std::string dangles once the full expression ends, so the helpers that
// return views refuse one at compile time; a named string, a view and a literal are accepted.
static_assert(CanSplit<const std::string&> && CanSplit<std::string&> && CanSplit<std::string_view> && CanSplit<const char*>);
static_assert(!CanSplit<std::string> && !CanSplit<std::string&&> && !CanSplit<const std::string&&>);
static_assert(CanSplitAtAnyOf<const std::string&> && CanSplitAtAnyOf<std::string_view> && CanSplitAtAnyOf<const char*>);
static_assert(!CanSplitAtAnyOf<std::string> && !CanSplitAtAnyOf<std::string&&> && !CanSplitAtAnyOf<const std::string&&>);
// Split ends a field at one delimiter byte and refuses a string, which a reader can take as one whole
// separator. SplitAtAnyOf takes a set of delimiter bytes.
static_assert(CanSplitAt<char> && !CanSplitAt<std::string_view> && !CanSplitAt<const char*>);
static_assert(CanTrimToView<const std::string&> && CanTrimToView<std::string_view> && CanTrimToView<const char*>);
static_assert(!CanTrimToView<std::string> && !CanTrimToView<std::string&&>);
static_assert(CanTrimAnyOfToView<const std::string&> && CanTrimAnyOfToView<std::string_view> &&
              CanTrimAnyOfToView<const char*>);
static_assert(!CanTrimAnyOfToView<std::string> && !CanTrimAnyOfToView<std::string&&>);

std::vector<std::uint8_t> Bytes(std::string_view text)
{
    return std::vector<std::uint8_t>(text.begin(), text.end());
}

} // namespace

TEST(StringUtilsTests, FormatCountTakesTheSingularOnlyForOne)
{
    EXPECT_EQ(FormatCount(1, "entity", "entities"), "1 entity");
    EXPECT_EQ(FormatCount(0, "entity", "entities"), "0 entities");
    EXPECT_EQ(FormatCount(3, "entity", "entities"), "3 entities");
}

TEST(StringUtilsTests, FormatCountPutsACommaBetweenEachThreeDigits)
{
    EXPECT_EQ(FormatCount(999, "placement", "placements"), "999 placements");
    EXPECT_EQ(FormatCount(1000, "placement", "placements"), "1,000 placements");
    EXPECT_EQ(FormatCount(4194304, "sample", "samples"), "4,194,304 samples");
}

TEST(StringUtilsTests, FormatGroupedIntegerPutsACommaBetweenEachThreeDigits)
{
    EXPECT_EQ(FormatGroupedInteger(0), "0");
    EXPECT_EQ(FormatGroupedInteger(999), "999");
    EXPECT_EQ(FormatGroupedInteger(1000), "1,000");
    EXPECT_EQ(FormatGroupedInteger(4194304), "4,194,304");
    EXPECT_EQ(FormatGroupedInteger(18446744073709551615ull), "18,446,744,073,709,551,615");
}

TEST(StringUtilsTests, FormatFixedNameJoinsItsPartsWithoutRequests)
{
    uint64_t requests;
    {
        const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
        const auto joined = FormatFixedName<64>("Pipeline.HZB.View", 42u, std::string_view(".Mip"), 7);
        const auto exact = FormatFixedName<8>("SSRHiZ", 7u);
        requests = allocations.Count();
        EXPECT_STREQ(joined.data(), "Pipeline.HZB.View42.Mip7");
        EXPECT_STREQ(exact.data(), "SSRHiZ7");
    }
    EXPECT_EQ(requests, 0u);
}

// A name that does not fit asserts in a debug build; a release build cuts it at the capacity.
TEST(StringUtilsDeathTest, FormatFixedNameAssertsWhenTheTextDoesNotFit)
{
    EXPECT_DEBUG_DEATH(
        {
            const auto cut = FormatFixedName<8>("SSRHiZ", ".SPDFinalize");
            EXPECT_STREQ(cut.data(), "SSRHiZ.");
        },
        "FormatFixedName: the text does not fit");
}

TEST(StringUtilsTests, FormatMebibytesKeepsADecimalOnlyBelowTen)
{
    EXPECT_EQ(FormatMebibytes(0), "0.0 MiB");
    EXPECT_EQ(FormatMebibytes(4718592), "4.5 MiB");
    EXPECT_EQ(FormatMebibytes(16777216), "16 MiB");
    EXPECT_EQ(FormatMebibytes(810549248), "773 MiB");
}

TEST(StringUtilsTests, EqualsIgnoreCaseMatchesTheSameTextInAnyCase)
{
    EXPECT_TRUE(EqualsIgnoreCase("off", "OFF"));
    EXPECT_TRUE(EqualsIgnoreCase("False", "fALSE"));
    EXPECT_TRUE(EqualsIgnoreCase("", ""));
}

TEST(StringUtilsTests, EqualsIgnoreCaseRejectsPrefixesAndOtherText)
{
    EXPECT_FALSE(EqualsIgnoreCase("of", "off")) << "a prefix is not equal";
    EXPECT_FALSE(EqualsIgnoreCase("offset", "off")) << "neither is a longer text";
    EXPECT_FALSE(EqualsIgnoreCase("no", "on"));
    EXPECT_FALSE(EqualsIgnoreCase("", "0"));
}

static_assert(Hashing::Fnv1a64IgnoreCase("FooBar") == 0x85944171f73967e8ull);

TEST(StringUtilsTests, Fnv1a64IgnoreCaseHashesTheLowerAsciiText)
{
    // '@', '[', '`' and '{' sit just outside A to Z and a to z; a byte over 127 next to a letter keeps its value.
    const std::uint64_t seed = Hashing::Fnv1a64("Prefix:");
    for (const std::string_view text :
         {std::string_view{}, std::string_view{"data-role"}, std::string_view{"Data-ROLE"},
          std::string_view{"@AZ[`az{"}, std::string_view{"Caf\xC3\x89"}, std::string_view{"Z\xC9" "a\xFF" "B"}})
    {
        EXPECT_EQ(Hashing::Fnv1a64IgnoreCase(text), Hashing::Fnv1a64(ToLowerAscii(text))) << text;
        EXPECT_EQ(Hashing::Fnv1a64IgnoreCase(text, seed), Hashing::Fnv1a64(ToLowerAscii(text), seed)) << text;
    }
}

TEST(StringUtilsTests, Fnv1a64IgnoreCaseKeepsItsValuesAndChains)
{
    EXPECT_EQ(Hashing::Fnv1a64IgnoreCase("Data-Role"), 0xbf04f99db3609348ull);
    EXPECT_EQ(Hashing::Fnv1a64IgnoreCase("-TABLE", Hashing::Fnv1a64IgnoreCase("Caf\xC3\x89")), 0x07e2e02dc091ca40ull)
        << "a call seeded with the hash of a head hashes the joined text";
}

TEST(StringUtilsTests, TheCaseFunctionsChangeOnlyTheAsciiLettersInALatin1Locale)
{
    // std::tolower and std::toupper change 0xC4 and 0xE4 in a Latin-1 locale; the ASCII fold keeps them.
    const std::string text = "Ab_Z\xC4\xE9";
    EXPECT_EQ(ToLowerAscii(text), "ab_z\xC4\xE9");
    const std::string previous = std::setlocale(LC_CTYPE, nullptr);
    bool latin1 = false;
    for (const char* name : {"en_US.ISO8859-1", "en_US.ISO-8859-1", ".1252"})
        if (!latin1 && std::setlocale(LC_CTYPE, name) != nullptr)
            latin1 = true;
    const std::string lowered = ToLowerAscii(text);
    const std::string raised = ToUpperAscii(text);
    const std::string capitalized = CapitalizeFirstAscii("\xE4x");
    const bool equal = EqualsIgnoreCase("\xC4", "\xE4");
    const bool startsWith = StartsWithIgnoreCase("\xC4x", "\xE4");
    const bool endsWith = EndsWithIgnoreCase("x\xC4", "\xE4");
    const bool contains = ContainsIgnoreCase("x\xC4y", "\xE4");
    const std::string snakeCase = ToUpperSnakeCase("a\xE4");
    const std::string words = IdentifierToWords("\xE4x");
    std::setlocale(LC_CTYPE, previous.c_str());
    if (!latin1)
        GTEST_SKIP() << "this machine has no Latin-1 locale";
    EXPECT_EQ(lowered, "ab_z\xC4\xE9");
    EXPECT_EQ(raised, "AB_Z\xC4\xE9");
    EXPECT_EQ(capitalized, "\xE4x");
    EXPECT_FALSE(equal);
    EXPECT_FALSE(startsWith);
    EXPECT_FALSE(endsWith);
    EXPECT_FALSE(contains);
    EXPECT_EQ(snakeCase, "A\xE4");
    EXPECT_EQ(words, "\xE4x");
}

TEST(StringUtilsTests, TheCaseCompareOrdersAndMatchesAsTheLoweredTextDoes)
{
    // '_' is between 'Z' and 'a', so only a compare that lowers first puts "_x" before "Ax".
    EXPECT_TRUE(LessIgnoreCase("_x", "Ax"));
    EXPECT_FALSE(LessIgnoreCase("Ax", "_x"));
    EXPECT_TRUE(LessIgnoreCase("ab", "ABC"));
    EXPECT_FALSE(LessIgnoreCase("aB", "Ab"));
    EXPECT_TRUE(LessIgnoreCase("z", "\xC4")) << "bytes compare unsigned, as std::string does";
    EXPECT_TRUE(EqualsIgnoreCase("Program-\xC3\xA9", "pROGRAM-\xC3\xA9"));
    EXPECT_FALSE(EqualsIgnoreCase("\xC4", "\xE4"));
    EXPECT_FALSE(EqualsIgnoreCase("ab", "abc"));
}

// Every byte value: 0 to 9 only, the answer std::isdigit gives in the "C" locale.
TEST(StringUtilsTests, IsAsciiDigitTakesOnlyZeroToNine)
{
    ASSERT_STREQ(std::setlocale(LC_CTYPE, nullptr), "C");
    for (int byte = 0; byte <= 0xFF; ++byte)
    {
        const char c = static_cast<char>(byte);
        EXPECT_EQ(IsAsciiDigit(c), byte >= '0' && byte <= '9') << byte;
        EXPECT_EQ(IsAsciiDigit(c), std::isdigit(byte) != 0) << byte;
    }
}

// Every byte value: A to Z and a to z only, the answer std::isalpha gives in the "C" locale.
TEST(StringUtilsTests, IsAsciiLetterTakesOnlyTheAsciiLetters)
{
    ASSERT_STREQ(std::setlocale(LC_CTYPE, nullptr), "C");
    for (int byte = 0; byte <= 0xFF; ++byte)
    {
        const char c = static_cast<char>(byte);
        EXPECT_EQ(IsAsciiLetter(c), (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z')) << byte;
        EXPECT_EQ(IsAsciiLetter(c), std::isalpha(byte) != 0) << byte;
    }
}

// Every byte value: the ASCII letters and digits only, the answer std::isalnum gives in the "C" locale.
TEST(StringUtilsTests, IsAsciiAlphanumericTakesOnlyAsciiLettersAndDigits)
{
    ASSERT_STREQ(std::setlocale(LC_CTYPE, nullptr), "C");
    for (int byte = 0; byte <= 0xFF; ++byte)
    {
        const char c = static_cast<char>(byte);
        const bool letter = (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z');
        EXPECT_EQ(IsAsciiAlphanumeric(c), letter || (byte >= '0' && byte <= '9')) << byte;
        EXPECT_EQ(IsAsciiAlphanumeric(c), std::isalnum(byte) != 0) << byte;
    }
}

// An identifier starts with an ASCII letter or '_' and goes on with ASCII letters, digits and '_'; every byte value
// is tried as the first byte and as a later byte.
TEST(StringUtilsTests, IsAsciiIdentifierTakesALetterOrUnderscoreThenLettersDigitsAndUnderscores)
{
    EXPECT_FALSE(IsAsciiIdentifier(""));
    EXPECT_FALSE(IsAsciiIdentifier("2wind"));
    EXPECT_TRUE(IsAsciiIdentifier("_wind2"));
    EXPECT_TRUE(IsAsciiIdentifier("windStrength"));
    for (int byte = 0; byte <= 0xFF; ++byte)
    {
        const char c = static_cast<char>(byte);
        const bool letter = (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z');
        const bool digit = byte >= '0' && byte <= '9';
        EXPECT_EQ(IsAsciiIdentifier(std::string(1, c) + "a"), letter || byte == '_') << byte;
        EXPECT_EQ(IsAsciiIdentifier(std::string("a") + c), letter || digit || byte == '_') << byte;
    }
}

// Every byte value at each end: the trim takes the bytes that std::isspace takes in the "C" locale (tab to
// carriage return, and space) and keeps every other byte, a byte over 127 too.
TEST(StringUtilsTests, TrimWhitespaceTakesOnlyTheSpaceBytesOfTheCLocale)
{
    ASSERT_STREQ(std::setlocale(LC_CTYPE, nullptr), "C");
    for (int byte = 0; byte <= 0xFF; ++byte)
    {
        const bool space = byte == ' ' || (byte >= '\t' && byte <= '\r');
        ASSERT_EQ(space, std::isspace(byte) != 0) << byte;
        const std::string end(1, static_cast<char>(byte));
        const std::string padded = end + "x" + end;
        const std::string expected = space ? "x" : padded;
        EXPECT_EQ(TrimWhitespace(padded), expected) << byte;
        EXPECT_EQ(TrimWhitespaceView(padded), expected) << byte;
    }
    EXPECT_EQ(TrimWhitespace(" \t\r\n"), "");
    EXPECT_EQ(TrimWhitespaceView(" \t\r\n"), "");
}

TEST(StringUtilsTests, ContainsControlCharacterFindsBytesBelowSpaceAndDelete)
{
    EXPECT_TRUE(ContainsControlCharacter(std::string("a\0b", 3)));
    EXPECT_TRUE(ContainsControlCharacter("tab\there"));
    EXPECT_TRUE(ContainsControlCharacter("del\x7F"));
    EXPECT_FALSE(ContainsControlCharacter("Textures/Bloom/lens Dirt1.png"));
    EXPECT_FALSE(ContainsControlCharacter("caf\xC3\xA9.png")) << "UTF-8 bytes are not control characters";
    EXPECT_FALSE(ContainsControlCharacter(""));
}

TEST(StringUtilsTests, RemoveControlCharactersKeepsPrintableAndUtf8Bytes)
{
    EXPECT_EQ(RemoveControlCharacters("\x1B[31m2.1.300\x1B[0m (Claude Code)\r"), "[31m2.1.300[0m (Claude Code)");
    EXPECT_EQ(RemoveControlCharacters(std::string("a\0b\x7F", 4)), "ab");
    EXPECT_EQ(RemoveControlCharacters("caf\xC3\xA9 \xE5\xB7\xA5"), "caf\xC3\xA9 \xE5\xB7\xA5");
    EXPECT_EQ(RemoveControlCharacters(""), "");
}

TEST(StringUtilsTests, IsValidUtf8TakesWellFormedTextOnly)
{
    EXPECT_TRUE(IsValidUtf8(""));
    EXPECT_TRUE(IsValidUtf8("readme.txt"));
    EXPECT_TRUE(IsValidUtf8("caf\xC3\xA9/\xE6\x97\xA5\xE6\x9C\xAC/\xF0\x9F\x98\x80.png")) << "two, three and four bytes";
    EXPECT_TRUE(IsValidUtf8("\xF4\x8F\xBF\xBF")) << "U+10FFFF";
    EXPECT_FALSE(IsValidUtf8("caf\x82.txt")) << "code page 437";
    EXPECT_FALSE(IsValidUtf8("\xC0\xAF")) << "overlong '/'";
    EXPECT_FALSE(IsValidUtf8("\xE0\x80\xAF")) << "overlong '/'";
    EXPECT_FALSE(IsValidUtf8("a\x80" "b")) << "lone continuation byte";
    EXPECT_FALSE(IsValidUtf8("caf\xC3")) << "truncated at the end";
    EXPECT_FALSE(IsValidUtf8("\xE6\x97.txt")) << "truncated before ASCII";
    EXPECT_FALSE(IsValidUtf8("\xED\xA0\x80")) << "surrogate half";
    EXPECT_FALSE(IsValidUtf8("\xF4\x90\x80\x80")) << "past U+10FFFF";
}

// Every compiler reads the sources as UTF-8 and stores narrow literals as UTF-8: a universal
// character name in a narrow literal and a typed character in a u8 literal hold the same bytes as
// the UTF-8 escapes on the right, on any system code page.
TEST(StringUtilsTests, ALiteralHoldsUtf8BytesOnAnySystemCodePage)
{
    EXPECT_EQ(std::string_view("caf\u00E9"), std::string_view("caf\xC3\xA9")) << "a narrow literal";
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(u8"café/日本")), std::string_view("caf\xC3\xA9/\xE6\x97\xA5\xE6\x9C\xAC"))
        << "a u8 literal";
}

// Reflected inspector rows and options are labelled from their identifiers.
TEST(StringUtilsTests, IdentifierToWordsReadsIdentifiersAsWords)
{
    struct Case
    {
        const char* Identifier;
        const char* Words;
    };
    const Case cases[] = {
        {"PrewarmSeconds", "Prewarm Seconds"},
        {"castsShadows", "Casts Shadows"},
        {"m_Value", "Value"},
        {"value_", "Value"},
        {"variable_name", "Variable Name"},
        {"GPUSkin", "GPU Skin"},
        {"URLPath", "URL Path"},
        {"CastsShadows", "Casts Shadows"},
        {"initial_linear_velocity", "Initial Linear Velocity"},
        {"m_SheetColumns", "Sheet Columns"},
        {"_private_", "Private"},
        {"trailing_", "Trailing"},
        {"HDRColor", "HDR Color"},
        // An acronym keeps its number, a dimension stays whole, a two-letter acronym before a
        // capital word splits from it once.
        {"MSM4", "MSM4"},
        {"HDR10", "HDR10"},
        {"Grid5x5", "Grid 5x5"},
        {"Grid3x3", "Grid 3x3"},
        {"FidelityFXFast", "Fidelity FX Fast"},
        {"SSAO", "SSAO"},
        {"World3D", "World 3D"},
        {"Cascaded2", "Cascaded 2"},
        {"Mip0Bias", "Mip 0 Bias"},
        {"Cascade16Count", "Cascade 16 Count"},
        {"FaceCameraYAlongVelocity", "Face Camera Y Along Velocity"},
        // A dimension keeps its letter and splits from the word before it (#4778).
        {"AnimatedSprite2D", "Animated Sprite 2D"},
        {"ParticleEmitter3D", "Particle Emitter 3D"},
        {"Is2D", "Is 2D"},
        {"3D", "3D"},
        {"Texture2DArray", "Texture 2D Array"},
        // A run of capitals is one acronym, and a capitalized word after it splits from it.
        {"LOD2", "LOD2"},
        {"LODBias", "LOD Bias"},
        {"HDROutput", "HDR Output"},
        {"DDGIVolume", "DDGI Volume"},
        {"IBLIntensity", "IBL Intensity"},
        {"UIDocument", "UI Document"},
        {"x", "X"},
        {"Already Words", "Already Words"},
        {"", ""},
    };
    for (const Case& c : cases)
        EXPECT_EQ(IdentifierToWords(c.Identifier), c.Words) << c.Identifier;
}

// Component and type names are shown and keyed without their namespace or managed qualifier.
TEST(StringUtilsTests, UnqualifiedNameKeepsTheNameAfterTheLastQualifier)
{
    EXPECT_EQ(UnqualifiedName("GameEngine::Components::Light"), "Light");
    EXPECT_EQ(UnqualifiedName("MyGame.Combat.HealthPool"), "HealthPool");
    EXPECT_EQ(UnqualifiedName("Light"), "Light");
    EXPECT_EQ(UnqualifiedName(""), "");
}

TEST(StringUtilsTests, ToLowerAsciiWideLowersOnlyAsciiLettersAndKeepsOtherUnits)
{
    constexpr wchar_t kHighSurrogate = static_cast<wchar_t>(0xD800u);
    constexpr wchar_t kLowSurrogate = static_cast<wchar_t>(0xDC00u);
    constexpr wchar_t kReplacementCharacter = static_cast<wchar_t>(0xFFFDu);
    constexpr wchar_t kLatinCapitalEAcute = static_cast<wchar_t>(0x00C9u);
    constexpr wchar_t kNonAsciiLowByteA = static_cast<wchar_t>(0x0141u);
    constexpr wchar_t kNonAsciiLowByteZ = static_cast<wchar_t>(0x025Au);
    constexpr wchar_t kNonAsciiHighByteA = static_cast<wchar_t>(0x4100u);
    constexpr wchar_t kNonAsciiBothBytesAZ = static_cast<wchar_t>(0x415Au);

    std::wstring input = L"AZ-az_09/@[`{";
    input += kHighSurrogate;
    input += L"Mid";
    input += kLowSurrogate;
    input += kReplacementCharacter;
    input += kLatinCapitalEAcute;
    input += kNonAsciiLowByteA;
    input += kNonAsciiLowByteZ;
    input += kNonAsciiHighByteA;
    input += kNonAsciiBothBytesAZ;

    std::wstring expected = L"az-az_09/@[`{";
    expected += kHighSurrogate;
    expected += L"mid";
    expected += kLowSurrogate;
    expected += kReplacementCharacter;
    expected += kLatinCapitalEAcute;
    expected += kNonAsciiLowByteA;
    expected += kNonAsciiLowByteZ;
    expected += kNonAsciiHighByteA;
    expected += kNonAsciiBothBytesAZ;

    EXPECT_EQ(ToLowerAscii(input), expected);
    EXPECT_EQ(ToLowerAscii(L"ABCDEFGHIJKLMNOPQRSTUVWXYZ"), L"abcdefghijklmnopqrstuvwxyz");
    EXPECT_EQ(ToLowerAscii(std::wstring_view{}), L"");
}

TEST(StringUtilsTests, ToUpperAsciiRaisesOnlyAsciiLetters)
{
    EXPECT_EQ(ToUpperAscii("abc-Def_9"), "ABC-DEF_9");
    EXPECT_EQ(ToUpperAscii(""), "");
}

TEST(StringUtilsTests, CapitalizeFirstAsciiRaisesOnlyTheFirstLetter)
{
    EXPECT_EQ(CapitalizeFirstAscii("notLoaded"), "NotLoaded");
    EXPECT_EQ(CapitalizeFirstAscii("9lives"), "9lives");
    EXPECT_EQ(CapitalizeFirstAscii(""), "");
}

TEST(StringUtilsTests, SplitKeepsEmptyFieldsAndGivesNoneForEmptyText)
{
    using Fields = std::vector<std::string_view>;
    EXPECT_EQ(Split("a,b,c", ','), (Fields{"a", "b", "c"}));
    EXPECT_EQ(Split("a,,b", ','), (Fields{"a", "", "b"}));
    EXPECT_EQ(Split("a,", ','), (Fields{"a", ""}));
    EXPECT_EQ(Split(",a", ','), (Fields{"", "a"}));
    EXPECT_EQ(Split(",", ','), (Fields{"", ""}));
    EXPECT_EQ(Split("abc", ','), (Fields{"abc"}));
    EXPECT_TRUE(Split("", ',').empty());
}

TEST(StringUtilsTests, SplitGivesViewsIntoTheText)
{
    const std::string text = "ab,cd";
    const std::vector<std::string_view> fields = Split(text, ',');
    ASSERT_EQ(fields.size(), 2u);
    EXPECT_EQ(fields[0].data(), text.data());
    EXPECT_EQ(fields[1].data(), text.data() + 3);
}

TEST(StringUtilsTests, SplitAtAnyOfEndsAFieldAtEachByteOfTheSet)
{
    using Fields = std::vector<std::string_view>;
    EXPECT_EQ(SplitAtAnyOf("a_b-c.d", "_-."), (Fields{"a", "b", "c", "d"}));
    EXPECT_EQ(SplitAtAnyOf("a_-b", "_-."), (Fields{"a", "", "b"}));
    EXPECT_EQ(SplitAtAnyOf("a.", "_-."), (Fields{"a", ""}));
    EXPECT_EQ(SplitAtAnyOf("abc", "_-."), (Fields{"abc"}));
    EXPECT_EQ(SplitAtAnyOf("_a", "_"), (Fields{"", "a"}));
    EXPECT_EQ(SplitAtAnyOf("abc", ""), (Fields{"abc"}));
    EXPECT_TRUE(SplitAtAnyOf("", "_-.").empty());
}

// Every byte value at each end, a zero byte and each byte over 127 included: the trim takes only the bytes of its set.
TEST(StringUtilsTests, TrimAnyOfViewTakesOnlyTheBytesOfItsSet)
{
    constexpr std::string_view kSet = " \t\r";
    for (int byte = 0; byte <= 0xFF; ++byte)
    {
        const std::string end(1, static_cast<char>(byte));
        const std::string padded = end + "x" + end;
        const bool inSet = kSet.find(static_cast<char>(byte)) != std::string_view::npos;
        EXPECT_EQ(TrimAnyOfView(padded, kSet), inSet ? std::string_view("x") : std::string_view(padded)) << byte;
    }
    EXPECT_EQ(TrimAnyOfView("\t a b \r", kSet), "a b");
    EXPECT_EQ(TrimAnyOfView("", kSet), "");
    EXPECT_EQ(TrimAnyOfView(" \r\t \r", kSet), "");
    EXPECT_EQ(TrimAnyOfView(" a\t", ""), " a\t");
}

TEST(StringUtilsTests, TrimAnyOfViewGivesAViewIntoTheText)
{
    const std::string text = "  ab ";
    const std::string_view trimmed = TrimAnyOfView(text, " ");
    EXPECT_EQ(trimmed, "ab");
    EXPECT_EQ(trimmed.data(), text.data() + 2);
    EXPECT_EQ(TrimAnyOfView(text, " ab").data(), text.data() + text.size());
}

TEST(StringUtilsTests, FirstLineSkipsEmptyLinesAndEndsAtEitherLineEndByte)
{
    EXPECT_EQ(FirstLine("fatal: bad\r\nhint: more"), "fatal: bad");
    EXPECT_EQ(FirstLine("one\rtwo"), "one");
    EXPECT_EQ(FirstLine("\n\r\n  indented\nnext"), "  indented");
    EXPECT_EQ(FirstLine("no line end"), "no line end");
    EXPECT_EQ(FirstLine("\r\n\n"), "");
    EXPECT_EQ(FirstLine(""), "");
    const std::string text = "\nab\n";
    EXPECT_EQ(FirstLine(text).data(), text.data() + 1);
}

TEST(StringUtilsTests, AppendJoinedKeepsThePrefixAndReusesTheString)
{
    std::string label = "Color spaces: ";
    const size_t prefix = label.size();
    const std::vector<std::string> spaces{"extended linear display space", "", "wide gamut"};
    AppendJoined(label, std::vector<std::string>{}, ", ");
    EXPECT_EQ(label, "Color spaces: ");
    AppendJoined(label, spaces, ", ");
    EXPECT_EQ(label, "Color spaces: extended linear display space, , wide gamut");

    label.resize(prefix);
    uint64_t requests;
    {
        Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
        AppendJoined(label, spaces, ", ");
        requests = allocations.Count();
    }
    EXPECT_EQ(requests, 0u);
    EXPECT_EQ(label, "Color spaces: extended linear display space, , wide gamut");
}

TEST(StringUtilsTests, JoinPutsTheSeparatorBetweenEachPair)
{
    EXPECT_EQ(Join(std::vector<std::string>{"a", "b", "c"}, ", "), "a, b, c");
    EXPECT_EQ(Join(std::vector<std::string_view>{"only"}, ", "), "only");
    EXPECT_EQ(Join(std::vector<std::string>{}, ", "), "");
    EXPECT_EQ(Join(std::vector<std::string>{"", "b"}, ";"), ";b");
}

TEST(StringUtilsTests, JoinPutsTheLastSeparatorBeforeTheLastElement)
{
    EXPECT_EQ(Join(std::vector<std::string>{}, ", ", " and "), "");
    EXPECT_EQ(Join(std::vector<std::string_view>{"a"}, ", ", " and "), "a");
    EXPECT_EQ(Join(std::vector<std::string>{"a", "b"}, ", ", " and "), "a and b");
    EXPECT_EQ(Join(std::vector<std::string>{"a", "b", "c"}, ", ", " or "), "a, b or c");
}

TEST(StringUtilsTests, ReplaceAllReplacesEveryOccurrenceOnce)
{
    EXPECT_EQ(ReplaceAll("@NAME@ and @NAME@", "@NAME@", "Game"), "Game and Game");
    EXPECT_EQ(ReplaceAll("aa", "a", "aa"), "aaaa") << "a replacement is not scanned again";
    EXPECT_EQ(ReplaceAll("abc", "", "x"), "abc") << "an empty pattern changes nothing";
    EXPECT_EQ(ReplaceAll("abc", "d", "x"), "abc");
    EXPECT_EQ(ReplaceAll("a.b.c", ".", ""), "abc");
}

TEST(StringUtilsTests, CountOccurrencesCountsWithoutOverlap)
{
    EXPECT_EQ(CountOccurrences("abc", "d"), 0u);
    EXPECT_EQ(CountOccurrences("abc", "b"), 1u);
    EXPECT_EQ(CountOccurrences("<path/><path/><path/>", "<path"), 3u);
    EXPECT_EQ(CountOccurrences("aaaa", "aa"), 2u) << "a match does not overlap the one before it";
    EXPECT_EQ(CountOccurrences("abc", ""), 0u) << "an empty needle counts nothing";
}

TEST(StringUtilsTests, EscapeXmlTextEscapesTheMarkupCharactersAndKeepsQuotes)
{
    EXPECT_EQ(EscapeXml("a & b < c > d", XmlEscapeMode::Text), "a &amp; b &lt; c &gt; d");
    EXPECT_EQ(EscapeXml("say \"it's\"", XmlEscapeMode::Text), "say \"it's\"");
    EXPECT_EQ(EscapeXml("plain text\nnext line", XmlEscapeMode::Text), "plain text\nnext line");
    EXPECT_EQ(EscapeXml("", XmlEscapeMode::Text), "");
}

TEST(StringUtilsTests, EscapeXmlAttributeEscapesBothQuotesToo)
{
    EXPECT_EQ(EscapeXml("&<>\"'", XmlEscapeMode::Attribute), "&amp;&lt;&gt;&quot;&apos;");
    EXPECT_EQ(EscapeXml("C:/Users/name/Scripts/**/*.cs", XmlEscapeMode::Attribute), "C:/Users/name/Scripts/**/*.cs");
    EXPECT_EQ(EscapeXml("", XmlEscapeMode::Attribute), "");
}

TEST(StringUtilsTests, Base64EncodeGivesTheRfc4648Vectors)
{
    EXPECT_EQ(Base64Encode(Bytes("")), "");
    EXPECT_EQ(Base64Encode(Bytes("f")), "Zg==");
    EXPECT_EQ(Base64Encode(Bytes("fo")), "Zm8=");
    EXPECT_EQ(Base64Encode(Bytes("foo")), "Zm9v");
    EXPECT_EQ(Base64Encode(Bytes("foob")), "Zm9vYg==");
    EXPECT_EQ(Base64Encode(Bytes("fooba")), "Zm9vYmE=");
    EXPECT_EQ(Base64Encode(Bytes("foobar")), "Zm9vYmFy");
    EXPECT_EQ(Base64Encode(std::vector<std::uint8_t>{0xFB, 0xFF, 0xBF}), "+/+/") << "the last two characters of the alphabet";
}

TEST(StringUtilsTests, Base64DecodeReadsTheRfc4648VectorsAndWrappedText)
{
    EXPECT_EQ(Base64Decode(""), Bytes(""));
    EXPECT_EQ(Base64Decode("Zg=="), Bytes("f"));
    EXPECT_EQ(Base64Decode("Zm8="), Bytes("fo"));
    EXPECT_EQ(Base64Decode("Zm9v"), Bytes("foo"));
    EXPECT_EQ(Base64Decode("Zm9vYg=="), Bytes("foob"));
    EXPECT_EQ(Base64Decode("Zm9vYmE="), Bytes("fooba"));
    EXPECT_EQ(Base64Decode("Zm9vYmFy"), Bytes("foobar"));
    EXPECT_EQ(Base64Decode("Zm9v\r\nYmFy\n"), Bytes("foobar")) << "line breaks of wrapped text are skipped";
    EXPECT_EQ(Base64Decode("+/+/"), (std::vector<std::uint8_t>{0xFB, 0xFF, 0xBF}));

    std::vector<std::uint8_t> everyByte(256);
    for (std::size_t value = 0; value < everyByte.size(); ++value)
        everyByte[value] = static_cast<std::uint8_t>(value);
    EXPECT_EQ(Base64Decode(Base64Encode(everyByte)), everyByte);
}

TEST(StringUtilsTests, Base64DecodeRefusesTextThatIsNotBase64)
{
    EXPECT_FALSE(Base64Decode("Zm9v*mFy").has_value());
    EXPECT_FALSE(Base64Decode("Zm9v-_").has_value()) << "the URL-safe alphabet is not read";
    EXPECT_FALSE(Base64Decode("Z").has_value()) << "one symbol left over is 6 bits, never a byte";
    EXPECT_FALSE(Base64Decode("Zg==Zg==").has_value()) << "no symbol comes after the padding";
}

// The count is in characters, not bytes: a character of two, three or four bytes counts once.
TEST(StringUtilsTests, Utf8CharacterCountCountsCharactersNotBytes)
{
    EXPECT_EQ(Utf8CharacterCount(""), 0u);
    EXPECT_EQ(Utf8CharacterCount("Maps"), 4u);
    EXPECT_EQ(Utf8CharacterCount("caf\xC3\xA9"), 4u) << "two bytes";
    EXPECT_EQ(Utf8CharacterCount("a\xE2\x80\xA6z"), 3u) << "three bytes";
    EXPECT_EQ(Utf8CharacterCount("\xF0\x9F\x8C\xB2!"), 2u) << "four bytes";
}

// The prefix ends before a character that does not fit, so it never ends inside a character.
TEST(StringUtilsTests, Utf8PrefixEndsBetweenTwoCharacters)
{
    EXPECT_EQ(Utf8Prefix("Blade", 9), "Blade") << "text that fits stays whole";
    EXPECT_EQ(Utf8Prefix("Blade", 3), "Bla");
    EXPECT_EQ(Utf8Prefix("caf\xC3\xA9", 4), "caf") << "two bytes";
    EXPECT_EQ(Utf8Prefix("a\xE2\x80\xA6z", 3), "a") << "three bytes";
    EXPECT_EQ(Utf8Prefix("\xF0\x9F\x8C\xB2!", 4), "\xF0\x9F\x8C\xB2") << "four bytes end at the limit";
    EXPECT_EQ(Utf8Prefix("\xF0\x9F\x8C\xB2!", 2), "") << "no whole character fits";
}

// The text loses the whitespace and one pair of matching quotes around it, and keeps every quote and
// space inside it; text that is only whitespace, quoted or not, gives an empty view.
TEST(StringUtilsTests, UnquotedTextLosesTheQuotesAndSpacesAroundIt)
{
    EXPECT_EQ(UnquotedTextView("  \"C:\\Program Files\\Tools\\claude.exe\"\r\n"), "C:\\Program Files\\Tools\\claude.exe");
    EXPECT_EQ(UnquotedTextView("'/opt/my tools/claude'"), "/opt/my tools/claude");
    EXPECT_EQ(UnquotedTextView("\" /opt/tools/claude \""), "/opt/tools/claude") << "the spaces inside the quotes go too";
    EXPECT_EQ(UnquotedTextView("claude"), "claude");
    EXPECT_EQ(UnquotedTextView("\"C:/a\"b\""), "C:/a\"b") << "only the outer pair goes";
    EXPECT_EQ(UnquotedTextView("\"C:/tools/claude.exe'"), "\"C:/tools/claude.exe'") << "quotes that do not match stay";
    EXPECT_EQ(UnquotedTextView("\""), "\"");
    EXPECT_EQ(UnquotedTextView("\"\""), "");
    EXPECT_EQ(UnquotedTextView("  "), "");
    EXPECT_EQ(UnquotedTextView("\"  \""), "") << "an empty result is what lets a path setting fall back to its default";
}
