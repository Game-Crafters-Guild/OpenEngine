#pragma once

#include "Types/Fnv1a.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <format>
#include <iterator>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace GameEngine
{

/// A std::string about to be destroyed: a view into it dangles once the full expression ends. Every
/// helper here that returns a view into its argument deletes the overload for this argument, so
/// `Split(ReadFile(path), '\n')` does not compile; name the string first. A std::string_view made
/// from a temporary still compiles and dangles the same way.
template <class Text>
concept TemporaryString = std::same_as<std::remove_cvref_t<Text>, std::string> && !std::is_lvalue_reference_v<Text>;

// The text in a fixed char buffer up to its first null byte, or the whole buffer
// when it holds none. Component string fields are such buffers, and a raw component
// write (GE_ECSABI_SetComponentBytes) can fill every byte, so never read one as a C string.
template <std::size_t Capacity>
[[nodiscard]] std::string_view FixedStringView(const char (&chars)[Capacity])
{
    const void* terminator = std::memchr(chars, '\0', Capacity);
    const std::size_t length =
        terminator ? static_cast<std::size_t>(static_cast<const char*>(terminator) - chars) : Capacity;
    return std::string_view(chars, length);
}

/// U+00A0 in UTF-8. Text wraps only at ordinary spaces, so put this between a number and its unit
/// to keep the two on one line.
inline constexpr char kNoBreakSpace[] = "\xC2\xA0";

/// `value` in decimal with a comma between each group of three digits: "4,194,304". For counts a
/// person reads (samples, bytes), where an ungrouped "4194304" has to be counted by eye.
inline std::string FormatGroupedInteger(unsigned long long value)
{
    const std::string digits = std::to_string(value);
    std::string text;
    text.reserve(digits.size() + digits.size() / 3);
    for (std::size_t i = 0; i < digits.size(); ++i)
    {
        if (i != 0 && (digits.size() - i) % 3 == 0)
            text += ',';
        text += digits[i];
    }
    return text;
}

/// Each of `parts` as std::format prints it with "{}", one after the other, in a char array that ends in a
/// null byte. A name built here for one frame asks for no memory. Text past Capacity - 1 bytes asserts in a
/// debug build and is cut in a release build: a cut name can name another resource, so size the capacity.
template <std::size_t Capacity, typename... Parts>
    requires(Capacity > 0)
[[nodiscard]] std::array<char, Capacity> FormatFixedName(const Parts&... parts)
{
    std::array<char, Capacity> name{};
    char* out = name.data();
    char* const last = name.data() + Capacity - 1;
    const auto append = [&](const auto& part)
    {
        const auto written = std::format_to_n(out, last - out, "{}", part);
        assert(written.size <= last - out && "FormatFixedName: the text does not fit; raise the capacity");
        out = written.out;
    };
    (append(parts), ...);
    *out = '\0';
    return name;
}

/// `count` with its digits grouped as FormatGroupedInteger groups them, followed by the noun that
/// agrees with it: "1 entity", "0 entities", "1,024 entities". English plurals are irregular, so
/// the caller spells both forms.
inline std::string FormatCount(std::size_t count, std::string_view singular, std::string_view plural)
{
    std::string text = FormatGroupedInteger(count);
    text += ' ';
    text += count == 1 ? singular : plural;
    return text;
}

/// `bytes` in mebibytes for a person to read: one decimal below 10 MiB ("4.5 MiB"), whole above
/// ("773 MiB"), where a tenth of a mebibyte no longer tells a reader anything.
inline std::string FormatMebibytes(unsigned long long bytes)
{
    const double mebibytes = static_cast<double>(bytes) / (1024.0 * 1024.0);
    char text[32];
    std::snprintf(text, sizeof(text), mebibytes < 10.0 ? "%.1f MiB" : "%.0f MiB", mebibytes);
    return text;
}

namespace Detail
{

/// `c` with the ASCII letters A to Z lowered to a to z; every other byte is kept, in any C locale.
constexpr char ToLowerAsciiLetter(char c)
{
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

/// `c` with the ASCII letters a to z raised to A to Z; every other byte is kept, in any C locale.
constexpr char ToUpperAsciiLetter(char c)
{
    return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
}

} // namespace Detail

/// `sv` with its ASCII letters A to Z lowered to a to z; every other byte is kept, in any C locale.
inline std::string ToLowerAscii(std::string_view sv)
{
    std::string s(sv);
    std::ranges::transform(s, s.begin(), Detail::ToLowerAsciiLetter);
    return s;
}

/// `text` with the ASCII letters A to Z lowered to a to z; every other wide unit is kept.
inline std::wstring ToLowerAscii(std::wstring_view text)
{
    std::wstring lowered(text);
    for (wchar_t& unit : lowered)
    {
        if (unit >= L'A' && unit <= L'Z')
            unit = static_cast<wchar_t>(unit + (L'a' - L'A'));
    }
    return lowered;
}

/// `sv` with the ASCII letters a to z raised to A to Z; every other byte is kept.
inline std::string ToUpperAscii(std::string_view sv)
{
    std::string s(sv);
    std::ranges::transform(s, s.begin(), Detail::ToUpperAsciiLetter);
    return s;
}

/// `text` with its first byte raised from a to z to A to Z; every other byte is kept: "notLoaded" gives "NotLoaded".
inline std::string CapitalizeFirstAscii(std::string_view text)
{
    std::string capitalized(text);
    if (!capitalized.empty())
        capitalized[0] = Detail::ToUpperAsciiLetter(capitalized[0]);
    return capitalized;
}

/// The fields of `text` between each `delimiter`, as views into `text`: "a,,b" gives "a", "" and
/// "b", and "a," gives "a" and "". Empty fields are kept; an empty `text` gives no fields. The views
/// live as long as the text they point into.
inline std::vector<std::string_view> Split(std::string_view text, char delimiter)
{
    std::vector<std::string_view> fields;
    if (text.empty())
        return fields;
    std::size_t start = 0;
    for (std::size_t at = text.find(delimiter); at != std::string_view::npos; at = text.find(delimiter, start))
    {
        fields.push_back(text.substr(start, at - start));
        start = at + 1;
    }
    fields.push_back(text.substr(start));
    return fields;
}

template <TemporaryString Text>
std::vector<std::string_view> Split(Text&& text, char delimiter) = delete;

/// The fields of `text` between each byte that is one of `delimiters`, as views that live as long as the text.
/// Empty fields are kept, so a leading delimiter gives an empty first field: SplitAtAnyOf("_a-b", "_-") gives
/// "", "a" and "b". An empty `text` gives no fields, and an empty `delimiters` gives `text` as one field.
inline std::vector<std::string_view> SplitAtAnyOf(std::string_view text, std::string_view delimiters)
{
    std::vector<std::string_view> fields;
    if (text.empty())
        return fields;
    std::size_t start = 0;
    for (std::size_t at = text.find_first_of(delimiters); at != std::string_view::npos;
         at = text.find_first_of(delimiters, start))
    {
        fields.push_back(text.substr(start, at - start));
        start = at + 1;
    }
    fields.push_back(text.substr(start));
    return fields;
}

template <TemporaryString Text>
std::vector<std::string_view> SplitAtAnyOf(Text&& text, std::string_view delimiters) = delete;

/// `text` without the bytes of `characters` at either end, as a view that lives as long as `text`:
/// TrimAnyOfView(" \ta b\r", " \t\r") gives "a b". Each byte is compared by value, so the locale does not change
/// the result. An empty `characters` gives `text`; a text made only of those bytes gives the empty view at the
/// end of `text`.
inline std::string_view TrimAnyOfView(std::string_view text, std::string_view characters)
{
    const std::size_t first = text.find_first_not_of(characters);
    if (first == std::string_view::npos)
        return text.substr(text.size());
    const std::size_t last = text.find_last_not_of(characters);
    return text.substr(first, last - first + 1);
}

template <TemporaryString Text>
std::string_view TrimAnyOfView(Text&& text, std::string_view characters) = delete;

/// Append the parts to an existing string with a separator between adjacent parts.
/// The parts and separator must not refer to the destination's storage.
template <std::ranges::input_range Range>
    requires std::convertible_to<std::ranges::range_reference_t<const Range&>, std::string_view>
void AppendJoined(std::string& text, const Range& parts, std::string_view separator)
{
    bool first = true;
    for (const auto& part : parts)
    {
        if (!first)
            text += separator;
        text += std::string_view(part);
        first = false;
    }
}

/// The elements of `parts` (anything that converts to std::string_view) with `separator` between
/// each pair: Join({"a", "b"}, ", ") is "a, b". An empty range gives an empty string.
template <std::ranges::input_range Range>
    requires std::convertible_to<std::ranges::range_reference_t<const Range&>, std::string_view>
std::string Join(const Range& parts, std::string_view separator)
{
    std::string text;
    GameEngine::AppendJoined(text, parts, separator);
    return text;
}

/// The elements of `parts` with `separator` between each pair and `lastSeparator` before the last one, as a
/// sentence lists them: Join({"a", "b", "c"}, ", ", " and ") is "a, b and c", and two elements give "a and b".
template <std::ranges::forward_range Range>
    requires std::convertible_to<std::ranges::range_reference_t<const Range&>, std::string_view>
std::string Join(const Range& parts, std::string_view separator, std::string_view lastSeparator)
{
    std::string text;
    const auto count = std::ranges::distance(parts);
    std::ranges::range_difference_t<const Range> index = 0;
    for (const auto& part : parts)
    {
        if (index > 0)
            text += index + 1 == count ? lastSeparator : separator;
        text += std::string_view(part);
        ++index;
    }
    return text;
}

/// `text` with every occurrence of `from` replaced by `to`, scanning left to right; a replacement
/// is not scanned again, so ReplaceAll("aa", "a", "aa") is "aaaa". An empty `from` changes nothing.
inline std::string ReplaceAll(std::string text, std::string_view from, std::string_view to)
{
    if (from.empty())
        return text;
    for (std::size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size()))
        text.replace(at, from.size(), to);
    return text;
}

/// The number of times `needle` occurs in `haystack`, scanning left to right without overlap:
/// CountOccurrences("aaaa", "aa") is 2. An empty `needle` counts 0.
inline std::size_t CountOccurrences(std::string_view haystack, std::string_view needle)
{
    if (needle.empty())
        return 0;
    std::size_t count = 0;
    for (std::size_t at = haystack.find(needle); at != std::string_view::npos;
         at = haystack.find(needle, at + needle.size()))
        ++count;
    return count;
}

// Case-insensitive substring check. Avoids allocating lowered copies.
inline bool ContainsIgnoreCase(std::string_view haystack, std::string_view needle)
{
    if (needle.empty())
        return true;
    if (needle.size() > haystack.size())
        return false;
    return !std::ranges::search(haystack, needle, {}, Detail::ToLowerAsciiLetter, Detail::ToLowerAsciiLetter).empty();
}

// Case-insensitive prefix check (ASCII letters only, as ToLowerAscii).
inline bool StartsWithIgnoreCase(std::string_view haystack, std::string_view prefix)
{
    if (prefix.size() > haystack.size())
        return false;
    for (size_t i = 0; i < prefix.size(); ++i)
    {
        if (Detail::ToLowerAsciiLetter(haystack[i]) != Detail::ToLowerAsciiLetter(prefix[i]))
            return false;
    }
    return true;
}

// Case-insensitive suffix check (ASCII letters only, as ToLowerAscii).
inline bool EndsWithIgnoreCase(std::string_view haystack, std::string_view suffix)
{
    if (suffix.size() > haystack.size())
        return false;
    const size_t off = haystack.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i)
    {
        if (Detail::ToLowerAsciiLetter(haystack[off + i]) != Detail::ToLowerAsciiLetter(suffix[i]))
            return false;
    }
    return true;
}

// Case-insensitive equality: true when ToLowerAscii(a) equals ToLowerAscii(b). Builds no string.
inline bool EqualsIgnoreCase(std::string_view a, std::string_view b)
{
    return a.size() == b.size() && StartsWithIgnoreCase(a, b);
}

namespace Hashing
{

/// Fnv1a64 of `text` with the ASCII letters A to Z lowered to a to z: the value of
/// Fnv1a64(ToLowerAscii(text), seed), with no copy. The hash that matches EqualsIgnoreCase.
constexpr std::uint64_t Fnv1a64IgnoreCase(std::string_view text,
                                          std::uint64_t seed = kFnv1a64OffsetBasis) noexcept
{
    std::uint64_t hash = seed;
    for (const char character : text)
    {
        hash ^= static_cast<unsigned char>(Detail::ToLowerAsciiLetter(character));
        hash *= kFnv1a64Prime;
    }
    return hash;
}

} // namespace Hashing

/// True when ToLowerAscii(a) sorts before ToLowerAscii(b), bytes compared unsigned as std::string does.
/// Builds no string.
inline bool LessIgnoreCase(std::string_view a, std::string_view b)
{
    const std::size_t common = std::min(a.size(), b.size());
    for (std::size_t i = 0; i < common; ++i)
    {
        const auto left = static_cast<unsigned char>(Detail::ToLowerAsciiLetter(a[i]));
        const auto right = static_cast<unsigned char>(Detail::ToLowerAsciiLetter(b[i]));
        if (left != right)
            return left < right;
    }
    return a.size() < b.size();
}

/// True when `c` is an ASCII digit, 0 to 9. Every other byte gives false, a byte over 127 too, in any C locale.
constexpr bool IsAsciiDigit(char c)
{
    return c >= '0' && c <= '9';
}

/// True when `c` is an ASCII letter, A to Z or a to z. Every other byte gives false, a byte over 127 too, in any C locale.
constexpr bool IsAsciiLetter(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

/// True when `c` is an ASCII letter (A to Z, a to z) or an ASCII digit (0 to 9). Every other byte gives false,
/// a byte over 127 too, in any C locale.
constexpr bool IsAsciiAlphanumeric(char c)
{
    return IsAsciiDigit(c) || IsAsciiLetter(c);
}

/// True when `text` is an ASCII identifier: an ASCII letter or '_' first, then ASCII letters, digits and '_'.
/// An empty text, or a text with a byte over 127 at any position, gives false, in any C locale.
constexpr bool IsAsciiIdentifier(std::string_view text)
{
    if (text.empty() || !(IsAsciiLetter(text.front()) || text.front() == '_'))
        return false;
    return std::ranges::all_of(text, [](char c) { return IsAsciiAlphanumeric(c) || c == '_'; });
}

/// True when `character` is an ASCII control character: below 0x20, or 0x7F.
inline bool IsControlCharacter(char character)
{
    constexpr unsigned char kFirstPrintable = 0x20;
    constexpr unsigned char kDelete = 0x7F;
    const auto byte = static_cast<unsigned char>(character);
    return byte < kFirstPrintable || byte == kDelete;
}

/// True when `text` holds an ASCII control character (below 0x20, or 0x7F), a byte no
/// name or path a user authors contains.
inline bool ContainsControlCharacter(std::string_view text)
{
    return std::any_of(text.begin(), text.end(), IsControlCharacter);
}

/// `text` without its ASCII control characters, for text another program printed and a label
/// shows: such a byte can move the cursor or color the text. UTF-8 bytes are kept.
inline std::string RemoveControlCharacters(std::string_view text)
{
    std::string kept;
    kept.reserve(text.size());
    std::copy_if(text.begin(), text.end(), std::back_inserter(kept),
                 [](char character) { return !IsControlCharacter(character); });
    return kept;
}

/// True when `text` is well-formed UTF-8: each character in its shortest form, no UTF-16
/// surrogate half (U+D800 to U+DFFF) and nothing past U+10FFFF. Text in a single-byte code page,
/// such as "caf\x82" (code page 437) from an older zip tool, is not.
inline bool IsValidUtf8(std::string_view text)
{
    // The byte ranges are the well-formed sequences of the Unicode Standard's Table 3-7: the lead
    // byte gives the length and the range of the second byte; every later byte is 0x80 to 0xBF.
    std::size_t at = 0;
    while (at < text.size())
    {
        const auto lead = static_cast<unsigned char>(text[at]);
        if (lead < 0x80)
        {
            ++at;
            continue;
        }
        std::size_t length = 0;
        unsigned char secondLow = 0x80;
        unsigned char secondHigh = 0xBF;
        if (lead >= 0xC2 && lead <= 0xDF)
            length = 2;
        else if (lead == 0xE0)
        {
            length = 3;
            secondLow = 0xA0;
        }
        else if (lead == 0xED)
        {
            length = 3;
            secondHigh = 0x9F;
        }
        else if (lead >= 0xE1 && lead <= 0xEF)
            length = 3;
        else if (lead == 0xF0)
        {
            length = 4;
            secondLow = 0x90;
        }
        else if (lead == 0xF4)
        {
            length = 4;
            secondHigh = 0x8F;
        }
        else if (lead >= 0xF1 && lead <= 0xF3)
            length = 4;
        else
            return false;
        if (text.size() - at < length)
            return false;
        const auto second = static_cast<unsigned char>(text[at + 1]);
        if (second < secondLow || second > secondHigh)
            return false;
        for (std::size_t next = at + 2; next < at + length; ++next)
        {
            if ((static_cast<unsigned char>(text[next]) & 0xC0) != 0x80)
                return false;
        }
        at += length;
    }
    return true;
}

/// The number of characters (Unicode code points) in the UTF-8 `text`: every byte that is not a
/// continuation byte (10xxxxxx).
inline std::size_t Utf8CharacterCount(std::string_view text)
{
    return static_cast<std::size_t>(std::count_if(
        text.begin(), text.end(), [](char byte) { return (static_cast<unsigned char>(byte) & 0xC0) != 0x80; }));
}

/// The longest start of the UTF-8 `text` that has at most `maxBytes` bytes and ends between two
/// characters, so a cut never splits a character of two, three or four bytes.
inline std::string_view Utf8Prefix(std::string_view text, std::size_t maxBytes)
{
    if (text.size() <= maxBytes)
        return text;
    std::size_t length = maxBytes;
    while (length > 0 && (static_cast<unsigned char>(text[length]) & 0xC0) == 0x80)
        --length;
    return text.substr(0, length);
}

template <TemporaryString Text>
std::string_view Utf8Prefix(Text&& text, std::size_t maxBytes) = delete;

inline std::string TrimWhitespace(std::string s)
{
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start])))
        ++start;
    if (start > 0)
        s.erase(0, start);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
        s.pop_back();
    return s;
}

inline std::string_view TrimWhitespaceView(std::string_view s)
{
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
        s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
        s.remove_suffix(1);
    return s;
}

template <TemporaryString Text>
std::string_view TrimWhitespaceView(Text&& s) = delete;

/// `text` without the whitespace around it and without one pair of matching quotes (" or ')
/// around what is left, trimmed again. A quote inside the text, or quotes that do not match, stay.
inline std::string_view UnquotedTextView(std::string_view text)
{
    text = TrimWhitespaceView(text);
    if (text.size() >= 2 && (text.front() == '"' || text.front() == '\'') && text.back() == text.front())
        text = TrimWhitespaceView(text.substr(1, text.size() - 2));
    return text;
}

template <TemporaryString Text>
std::string_view UnquotedTextView(Text&& text) = delete;

/// The first line of `text` that holds a byte other than '\r' or '\n', without its line end:
/// FirstLine("\r\nerror: no repo\r\nhint") gives "error: no repo". Text with no such line gives an empty view.
inline std::string_view FirstLine(std::string_view text)
{
    const std::size_t start = text.find_first_not_of("\r\n");
    if (start == std::string_view::npos)
        return text.substr(text.size());
    text.remove_prefix(start);
    return text.substr(0, text.find_first_of("\r\n"));
}

template <TemporaryString Text>
std::string_view FirstLine(Text&& text) = delete;

inline std::string ToUpperSnakeCase(const std::string& name)
{
    std::string result;
    result.reserve(name.size() + 4);
    for (size_t i = 0; i < name.size(); ++i)
    {
        char c = name[i];
        if (std::isupper(static_cast<unsigned char>(c)) && i > 0
            && std::islower(static_cast<unsigned char>(name[i - 1])))
        {
            result += '_';
        }
        result += Detail::ToUpperAsciiLetter(c);
    }
    return result;
}

/// The name after its last "::" or "." qualifier: "GameEngine::Components::Light" reads "Light" and
/// "MyGame.Combat.HealthPool" reads "HealthPool". A name with no qualifier is returned as it is.
inline std::string_view UnqualifiedName(std::string_view qualifiedName)
{
    const size_t scope = qualifiedName.rfind("::");
    const size_t dot = qualifiedName.rfind('.');
    if (scope != std::string_view::npos && (dot == std::string_view::npos || scope > dot))
        return qualifiedName.substr(scope + 2);
    if (dot != std::string_view::npos)
        return qualifiedName.substr(dot + 1);
    return qualifiedName;
}

/// A code identifier as words for a label: "castsShadows" and "CastsShadows" read "Casts Shadows",
/// "initial_linear_velocity" reads "Initial Linear Velocity" and "m_SheetColumns" reads "Sheet
/// Columns". Acronym and digit runs stay together ("GPUSkin" reads "GPU Skin", "World3D" reads
/// "World 3D"), an acronym keeps the number that follows it ("MSM4" reads "MSM4") and a dimension
/// stays whole ("Grid5x5" reads "Grid 5x5"). Each word starts with a capital and keeps the case of the
/// rest. Text that already holds a space is returned as it is.
inline std::string IdentifierToWords(std::string_view identifier)
{
    if (identifier.find(' ') != std::string_view::npos)
        return std::string(identifier);
    if (identifier.substr(0, 2) == "m_")
        identifier.remove_prefix(2);
    while (!identifier.empty() && identifier.front() == '_')
        identifier.remove_prefix(1);
    while (!identifier.empty() && identifier.back() == '_')
        identifier.remove_suffix(1);

    std::string words;
    words.reserve(identifier.size() + 8);
    bool wordLedByDigit = false;
    for (size_t i = 0; i < identifier.size(); ++i)
    {
        const unsigned char c = static_cast<unsigned char>(identifier[i]);
        if (c == '_')
        {
            if (!words.empty() && words.back() != ' ')
                words += ' ';
            continue;
        }
        if (!words.empty() && words.back() != ' ' && i > 0)
        {
            const unsigned char previous = static_cast<unsigned char>(identifier[i - 1]);
            const bool nextIsLower =
                i + 1 < identifier.size() && std::islower(static_cast<unsigned char>(identifier[i + 1]));
            const bool afterLower = std::islower(previous) != 0;
            const bool endsAcronym = (std::isupper(previous) || std::isdigit(previous)) && nextIsLower;
            // A number starts a word after a lowercase word, not after an acronym ("MSM4") and not
            // inside a word that began with a number ("5x5").
            const bool startsNumber =
                std::isdigit(c) && !std::isdigit(previous) && !std::isupper(previous) && !wordLedByDigit;
            const bool wordStart = (std::isupper(c) && (afterLower || endsAcronym)) || startsNumber;
            if (wordStart)
                words += ' ';
        }
        const bool firstOfWord = words.empty() || words.back() == ' ';
        if (firstOfWord)
            wordLedByDigit = std::isdigit(c) != 0;
        words += firstOfWord ? Detail::ToUpperAsciiLetter(static_cast<char>(c)) : static_cast<char>(c);
    }
    return words;
}

/// Where escaped XML text goes. `Text` is element content: `&`, `<` and `>` are escaped, quotes stay.
/// `Attribute` is an attribute value in either quote: `"` and `'` are escaped too.
enum class XmlEscapeMode
{
    Text,
    Attribute,
};

/// `text` with the characters XML reserves for `mode` replaced by their entities (`&amp;`, `&lt;`,
/// `&gt;`, and for `Attribute` also `&quot;` and `&apos;`). Every other byte is kept, line breaks too.
/// A control character other than tab, LF and CR makes the result invalid XML 1.0: a caller that
/// must refuse such text checks it with ContainsControlCharacter.
inline std::string EscapeXml(std::string_view text, XmlEscapeMode mode)
{
    const bool attribute = mode == XmlEscapeMode::Attribute;
    std::string escaped;
    escaped.reserve(text.size());
    for (const char character : text)
    {
        switch (character)
        {
        case '&': escaped += "&amp;"; break;
        case '<': escaped += "&lt;"; break;
        case '>': escaped += "&gt;"; break;
        case '"': escaped += attribute ? "&quot;" : "\""; break;
        case '\'': escaped += attribute ? "&apos;" : "'"; break;
        default: escaped += character; break;
        }
    }
    return escaped;
}

/// `text` as it goes between the quotes of a CMake argument, so CMake reads it back as written: a backslash, a
/// quote and a variable reference ("${", "$ENV{", "$CACHE{") stay text. A ';' and "$<" keep their CMake meaning.
inline std::string EscapeCMakeText(std::string_view text)
{
    std::string escaped = ReplaceAll(std::string(text), "\\", "\\\\");
    escaped = ReplaceAll(std::move(escaped), "\"", "\\\"");
    escaped = ReplaceAll(std::move(escaped), "${", "\\${");
    escaped = ReplaceAll(std::move(escaped), "$ENV{", "\\$ENV{");
    return ReplaceAll(std::move(escaped), "$CACHE{", "\\$CACHE{");
}

/// `text` as one quoted CMake argument: EscapeCMakeText between quotes.
inline std::string QuoteCMakeArgument(std::string_view text)
{
    return "\"" + EscapeCMakeText(text) + "\"";
}

namespace Detail
{

inline constexpr std::string_view kBase64Alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
// A base64 symbol holds 6 bits.
inline constexpr int kBase64BitsPerSymbol = 6;
inline constexpr int kBase64BitsPerByte = 8;
inline constexpr std::uint32_t kBase64SixBitMask = 0x3F;

// The 6-bit value of a character of the base64 alphabet, or -1 for any other character.
constexpr int Base64Value(char character)
{
    constexpr int kLetterCount = 26;
    constexpr int kFirstDigitValue = 2 * kLetterCount;
    constexpr int kPlusValue = 62;
    constexpr int kSlashValue = 63;
    if (character >= 'A' && character <= 'Z')
        return character - 'A';
    if (character >= 'a' && character <= 'z')
        return character - 'a' + kLetterCount;
    if (character >= '0' && character <= '9')
        return character - '0' + kFirstDigitValue;
    if (character == '+')
        return kPlusValue;
    if (character == '/')
        return kSlashValue;
    return -1;
}

// The alphabet symbol of the 6 bits of `group` that start `shift` bits above its lowest bit.
inline char Base64Symbol(std::uint32_t group, int shift)
{
    return kBase64Alphabet[(group >> shift) & kBase64SixBitMask];
}

} // namespace Detail

/// `bytes` as base64 text (RFC 4648, alphabet with `+` and `/`): `=` pads the last group to four
/// characters, and the text has no line breaks.
inline std::string Base64Encode(std::span<const std::uint8_t> bytes)
{
    using Detail::Base64Symbol;
    constexpr int kBitsPerSymbol = Detail::kBase64BitsPerSymbol;
    constexpr int kBitsPerByte = Detail::kBase64BitsPerByte;
    constexpr std::size_t kBytesPerGroup = 3;
    constexpr std::size_t kSymbolsPerGroup = 4;
    std::string text;
    text.reserve((bytes.size() + kBytesPerGroup - 1) / kBytesPerGroup * kSymbolsPerGroup);
    std::size_t at = 0;
    for (; at + kBytesPerGroup <= bytes.size(); at += kBytesPerGroup)
    {
        const std::uint32_t group =
            (std::uint32_t{bytes[at]} << (2 * kBitsPerByte)) | (std::uint32_t{bytes[at + 1]} << kBitsPerByte) | bytes[at + 2];
        text += Base64Symbol(group, 3 * kBitsPerSymbol);
        text += Base64Symbol(group, 2 * kBitsPerSymbol);
        text += Base64Symbol(group, kBitsPerSymbol);
        text += Base64Symbol(group, 0);
    }
    const std::size_t left = bytes.size() - at;
    if (left == 0)
        return text;
    std::uint32_t group = std::uint32_t{bytes[at]} << (2 * kBitsPerByte);
    if (left == 2)
        group |= std::uint32_t{bytes[at + 1]} << kBitsPerByte;
    text += Base64Symbol(group, 3 * kBitsPerSymbol);
    text += Base64Symbol(group, 2 * kBitsPerSymbol);
    text += left == 2 ? Base64Symbol(group, kBitsPerSymbol) : '=';
    text += '=';
    return text;
}

/// The bytes that base64 `text` (RFC 4648, alphabet with `+` and `/`) holds. White space (space,
/// tab, CR, LF) is skipped, and `=` ends the symbols (its count is not checked). std::nullopt for any
/// other character, for a symbol after `=`, and for a symbol count that leaves one over.
inline std::optional<std::vector<std::uint8_t>> Base64Decode(std::string_view text)
{
    constexpr int kBitsPerSymbol = Detail::kBase64BitsPerSymbol;
    constexpr int kBitsPerByte = Detail::kBase64BitsPerByte;
    constexpr std::size_t kSymbolsPerGroup = 4;
    constexpr std::size_t kBytesPerGroup = 3;
    std::vector<std::uint8_t> bytes;
    bytes.reserve(text.size() / kSymbolsPerGroup * kBytesPerGroup);
    std::uint32_t bits = 0;
    int bitCount = 0;
    std::size_t symbolCount = 0;
    bool padded = false;
    for (const char character : text)
    {
        if (character == ' ' || character == '\t' || character == '\r' || character == '\n')
            continue;
        if (character == '=')
        {
            padded = true;
            continue;
        }
        const int value = Detail::Base64Value(character);
        if (value < 0 || padded)
            return std::nullopt;
        ++symbolCount;
        bits = (bits << kBitsPerSymbol) | static_cast<std::uint32_t>(value);
        bitCount += kBitsPerSymbol;
        if (bitCount >= kBitsPerByte)
        {
            bitCount -= kBitsPerByte;
            bytes.push_back(static_cast<std::uint8_t>(bits >> bitCount));
        }
    }
    if (symbolCount % kSymbolsPerGroup == 1)
        return std::nullopt;
    return bytes;
}

} // namespace GameEngine
