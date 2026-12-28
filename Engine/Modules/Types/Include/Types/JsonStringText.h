#pragma once

#include "Types/Utf16Text.h"

#include <charconv>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace GameEngine
{

/// Text decoded from a JSON string, and whether a part of it became U+FFFD.
struct DecodedJsonText
{
    std::string Text;
    bool Replaced = false;
};

namespace Detail
{

inline constexpr std::size_t kJsonEscapeDigits = 4; // the hex digits of a \uXXXX escape
inline constexpr char32_t kFirstHighSurrogate = 0xD800;
inline constexpr char32_t kFirstLowSurrogate = 0xDC00;
inline constexpr char32_t kLastSurrogate = 0xDFFF;

// The UTF-16 unit of the \u escape whose hex digits start at `at` in `escaped`, or nothing when four digits do not
// follow.
inline std::optional<char32_t> JsonEscapeUnit(std::string_view escaped, std::size_t at)
{
    if (escaped.size() < at + kJsonEscapeDigits)
        return std::nullopt;
    const char* first = escaped.data() + at;
    const char* last = first + kJsonEscapeDigits;
    unsigned int unit = 0;
    const auto [end, error] = std::from_chars(first, last, unit, 16);
    if (error != std::errc{} || end != last)
        return std::nullopt;
    return static_cast<char32_t>(unit);
}

// Appends the UTF-8 bytes of `codePoint`, a Unicode scalar value.
inline void AppendUtf8(std::string& text, char32_t codePoint)
{
    if (codePoint < 0x80) {
        text += static_cast<char>(codePoint);
    } else if (codePoint < 0x800) {
        text += static_cast<char>(0xC0 | (codePoint >> 6));
        text += static_cast<char>(0x80 | (codePoint & 0x3F));
    } else if (codePoint < 0x10000) {
        text += static_cast<char>(0xE0 | (codePoint >> 12));
        text += static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
        text += static_cast<char>(0x80 | (codePoint & 0x3F));
    } else {
        text += static_cast<char>(0xF0 | (codePoint >> 18));
        text += static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F));
        text += static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
        text += static_cast<char>(0x80 | (codePoint & 0x3F));
    }
}

} // namespace Detail

/// The text of `escaped`, a JSON string between its quotes as the file holds it: cgltf keeps a glTF file's names and
/// URIs so. A surrogate pair is one character. A lone surrogate, a \u0000 (it would end a C string) and each ill-formed
/// UTF-8 part become U+FFFD; an escape JSON does not have gives its character.
inline DecodedJsonText DecodeJsonStringText(std::string_view escaped)
{
    DecodedJsonText decoded;
    decoded.Text.reserve(escaped.size());
    for (std::size_t at = 0; at < escaped.size(); ++at) {
        if (escaped[at] != '\\' || at + 1 == escaped.size()) {
            decoded.Text += escaped[at];
            continue;
        }
        const char kind = escaped[++at];
        switch (kind) {
            case 'b': decoded.Text += '\b'; break;
            case 'f': decoded.Text += '\f'; break;
            case 'n': decoded.Text += '\n'; break;
            case 'r': decoded.Text += '\r'; break;
            case 't': decoded.Text += '\t'; break;
            case 'u': {
                std::optional<char32_t> unit = Detail::JsonEscapeUnit(escaped, at + 1);
                if (!unit) {
                    decoded.Text += "\\u";
                    break;
                }
                at += Detail::kJsonEscapeDigits;
                const bool high = *unit >= Detail::kFirstHighSurrogate && *unit < Detail::kFirstLowSurrogate;
                const std::optional<char32_t> next = high && escaped.substr(at + 1, 2) == "\\u"
                                                         ? Detail::JsonEscapeUnit(escaped, at + 3)
                                                         : std::nullopt;
                if (next && *next >= Detail::kFirstLowSurrogate && *next <= Detail::kLastSurrogate) {
                    unit = static_cast<char32_t>(Detail::kFirstSupplementaryCodePoint +
                                                 ((*unit - Detail::kFirstHighSurrogate) << 10) +
                                                 (*next - Detail::kFirstLowSurrogate));
                    at += 2 + Detail::kJsonEscapeDigits;
                }
                if (*unit == 0 || (*unit >= Detail::kFirstHighSurrogate && *unit <= Detail::kLastSurrogate)) {
                    unit = Detail::kUtf16ReplacementCharacter;
                    decoded.Replaced = true;
                }
                Detail::AppendUtf8(decoded.Text, *unit);
                break;
            }
            default: decoded.Text += kind; break; // \" \\ \/
        }
    }
    if (!IsValidUtf8(decoded.Text)) {
        decoded.Text = ReplaceIllFormedUtf8(decoded.Text);
        decoded.Replaced = true;
    }
    return decoded;
}

} // namespace GameEngine
