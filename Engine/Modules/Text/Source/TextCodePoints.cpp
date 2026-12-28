#include "FontAtlas_Internal.h"

#include <utf8proc.h>

namespace GameEngine::Rendering::Text::Detail
{

namespace
{
constexpr char32_t kReplacementCharacter = 0xFFFD;

// Default_Ignorable_Code_Point holds these ranges whole, reserved code points included
// (DerivedCoreProperties.txt), as HarfBuzz does. utf8proc flags only the assigned ones.
bool IsInDefaultIgnorableRange(char32_t codePoint)
{
    return (codePoint >= 0x2060 && codePoint <= 0x206F) || (codePoint >= 0xFFF0 && codePoint <= 0xFFF8) ||
           (codePoint >= 0xE0000 && codePoint <= 0xE0FFF);
}

// HarfBuzz keeps the Hangul fillers and shorthand format controls visible so faces can
// provide regular glyphs for them (hb-unicode.hh, is_default_ignorable).
bool IsVisibleDefaultIgnorableException(char32_t codePoint)
{
    return codePoint == 0x115F || codePoint == 0x1160 || codePoint == 0x3164 || codePoint == 0xFFA0 ||
           (codePoint >= 0x1BCA0 && codePoint <= 0x1BCA3);
}
} // namespace

DecodedCodePoint DecodeCodePointUtf8(std::string_view utf8, size_t byteOffset)
{
    if (byteOffset >= utf8.size())
        return {kReplacementCharacter, 0};
    const auto* data = reinterpret_cast<const utf8proc_uint8_t*>(utf8.data()) + byteOffset;
    utf8proc_int32_t value = -1;
    const utf8proc_ssize_t length =
        utf8proc_iterate(data, static_cast<utf8proc_ssize_t>(utf8.size() - byteOffset), &value);
    if (length <= 0 || value < 0)
        return {kReplacementCharacter, 1};
    return {static_cast<char32_t>(value), static_cast<size_t>(length)};
}

bool IsDefaultIgnorableCodePoint(char32_t codePoint)
{
    return utf8proc_get_property(static_cast<utf8proc_int32_t>(codePoint))->ignorable ||
           IsInDefaultIgnorableRange(codePoint);
}

bool IsHiddenByShaperCodePoint(char32_t codePoint)
{
    return IsDefaultIgnorableCodePoint(codePoint) && !IsVisibleDefaultIgnorableException(codePoint);
}

bool IsInvisibleCodePoint(char32_t codePoint)
{
    if (codePoint == U'\t' || codePoint == U'\n' || codePoint == U'\r' || IsDefaultIgnorableCodePoint(codePoint))
        return true;
    const utf8proc_property_t* property = utf8proc_get_property(static_cast<utf8proc_int32_t>(codePoint));
    return property->category == UTF8PROC_CATEGORY_ZL || property->category == UTF8PROC_CATEGORY_ZP;
}

} // namespace GameEngine::Rendering::Text::Detail
