#pragma once

#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <concepts>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>

namespace GameEngine
{

/// The part of a conversion that Utf8ToUtf16Into did: the bytes of its input that it read and the units it wrote.
struct Utf16Conversion
{
    std::size_t BytesRead = 0;
    std::size_t UnitsWritten = 0;
};

namespace Detail
{

inline constexpr char32_t kUtf16ReplacementCharacter = 0xFFFD;
inline constexpr char32_t kFirstSupplementaryCodePoint = 0x10000;
inline constexpr unsigned char kFirstUtf8Lead = 0xC2;
inline constexpr unsigned char kLastUtf8Lead = 0xF4;

inline bool IsUtf8Continuation(char byte)
{
    return (static_cast<unsigned char>(byte) & 0xC0) == 0x80;
}

// The length of the sequence that `lead` starts, from its high bits: 1 for ASCII, 2 to 4 for a lead byte, and 0 for a
// continuation byte or 0xF8 to 0xFF. IsValidUtf8 decides whether the sequence is well-formed.
inline std::size_t Utf8SequenceLength(char lead)
{
    const auto byte = static_cast<unsigned char>(lead);
    if (byte < 0x80)
        return 1;
    if (byte < 0xC0)
        return 0;
    if (byte < 0xE0)
        return 2;
    if (byte < 0xF0)
        return 3;
    return byte < 0xF8 ? 4 : 0;
}

// The code point of a well-formed sequence of two to four bytes.
inline char32_t DecodeUtf8Sequence(std::string_view sequence)
{
    constexpr unsigned char kLeadPayload[] = {0, 0, 0x1F, 0x0F, 0x07};
    char32_t codePoint = static_cast<unsigned char>(sequence[0]) & kLeadPayload[sequence.size()];
    for (std::size_t at = 1; at < sequence.size(); ++at)
        codePoint = (codePoint << 6) | (static_cast<unsigned char>(sequence[at]) & 0x3F);
    return codePoint;
}

// The bytes of the ill-formed part at the start of `utf8`, as MultiByteToWideChar(CP_UTF8, 0) finds it: one byte that
// starts no sequence, or a lead byte with the continuation byte after it, and more continuation bytes while the part
// starts a well-formed sequence of `length` bytes. The end of `utf8` ends the text.
inline std::size_t Utf8IllFormedPartLength(std::string_view utf8, std::size_t length)
{
    const auto lead = static_cast<unsigned char>(utf8[0]);
    if (lead < kFirstUtf8Lead || lead > kLastUtf8Lead || utf8.size() < 2 || !IsUtf8Continuation(utf8[1]))
        return 1;
    // Each byte after the second takes 0x80 to 0xBF, so two bytes start a well-formed sequence exactly when they
    // make one with 0x80 in each later place.
    const char start[4] = {utf8[0], utf8[1], '\x80', '\x80'};
    if (!IsValidUtf8(std::string_view(start, length)))
        return 2;
    std::size_t part = 2;
    while (part < length && part < utf8.size() && IsUtf8Continuation(utf8[part]))
        ++part;
    return part;
}

} // namespace Detail

/// `utf8` with each ill-formed part replaced by one U+FFFD, the parts that Utf8ToUtf16Into replaces. Well-formed text
/// comes back unchanged. Use it for text a file names that must be UTF-8, such as a name written into JSON.
inline std::string ReplaceIllFormedUtf8(std::string_view utf8)
{
    constexpr std::string_view kReplacementCharacter = "\xEF\xBF\xBD";
    std::string repaired;
    repaired.reserve(utf8.size());
    std::size_t at = 0;
    while (at < utf8.size())
    {
        const std::string_view rest = utf8.substr(at);
        const std::size_t length = Detail::Utf8SequenceLength(rest[0]);
        if (length == 1 || (length > 1 && IsValidUtf8(rest.substr(0, length))))
        {
            repaired.append(rest.substr(0, length));
            at += length;
            continue;
        }
        repaired.append(kReplacementCharacter);
        at += Detail::Utf8IllFormedPartLength(rest, length);
    }
    return repaired;
}

/// Converts the longest start of the UTF-8 `utf8` whose UTF-16 units fit in `units`, with no allocation. It stops
/// before a character whose units do not fit, so BytesRead < utf8.size() only when `units` has no room for the next
/// character. A character above U+FFFF takes a surrogate pair, and a NUL byte stays. Each ill-formed part becomes one
/// U+FFFD, as MultiByteToWideChar(CP_UTF8, 0) makes it (Detail::Utf8IllFormedPartLength gives the parts).
/// `Unit` is char16_t, or wchar_t where wchar_t has 16 bits (Windows).
template <typename Unit>
    requires std::same_as<Unit, char16_t> || (std::same_as<Unit, wchar_t> && sizeof(wchar_t) == sizeof(char16_t))
Utf16Conversion Utf8ToUtf16Into(std::string_view utf8, std::span<Unit> units)
{
    Utf16Conversion done;
    while (done.BytesRead < utf8.size())
    {
        const std::string_view rest = utf8.substr(done.BytesRead);
        const std::size_t length = Detail::Utf8SequenceLength(rest[0]);
        char32_t codePoint = Detail::kUtf16ReplacementCharacter;
        std::size_t read = length;
        if (length == 1)
            codePoint = static_cast<unsigned char>(rest[0]);
        else if (length > 1 && IsValidUtf8(rest.substr(0, length)))
            codePoint = Detail::DecodeUtf8Sequence(rest.substr(0, length));
        else
            read = Detail::Utf8IllFormedPartLength(rest, length);

        const std::size_t room = units.size() - done.UnitsWritten;
        if (codePoint < Detail::kFirstSupplementaryCodePoint)
        {
            if (room < 1)
                break;
            units[done.UnitsWritten++] = static_cast<Unit>(codePoint);
        }
        else
        {
            if (room < 2)
                break;
            const char32_t offset = codePoint - Detail::kFirstSupplementaryCodePoint;
            units[done.UnitsWritten++] = static_cast<Unit>(Detail::kHighSurrogateFirst + (offset >> 10));
            units[done.UnitsWritten++] = static_cast<Unit>(Detail::kLowSurrogateFirst + (offset & 0x3FF));
        }
        done.BytesRead += read;
    }
    return done;
}

} // namespace GameEngine
