#include "Platform/KeyStroke.h"

#include <GLFW/glfw3.h>

namespace GameEngine::Platform
{
namespace
{
// The code of a sign is its ASCII code. The code of a letter is that of its capital.
constexpr std::string_view kSigns = "',-./;=[\\]`";

bool IsLetter(int code)
{
    return code >= 'A' && code <= 'Z';
}

bool IsSign(int code)
{
    return code > 0 && code < 128 && kSigns.find(static_cast<char>(code)) != std::string_view::npos;
}

bool AnotherKeyPrints(int letter, FunctionRef<const char*(int place)> textAt)
{
    for (int place = 1; place <= GLFW_KEY_WORLD_2; ++place)
    {
        if (place == letter || !LayoutPrintsKey(place))
            continue;
        const char* text = textAt(place);
        if (text && PrintedKey(place, text) == letter)
            return true;
    }
    return false;
}

// Whether `text` is one character from `first` to `last`. All three have the same count of UTF-8 bytes, whose order is
// that of the characters.
bool IsCharacterIn(std::string_view text, std::string_view first, std::string_view last)
{
    return text.size() == first.size() && text >= first && text <= last;
}

// The signs that stand among the letters of Latin-1: U+00D7 and U+00F7.
bool IsLatin1Operator(std::string_view text)
{
    return text == "\xC3\x97" || text == "\xC3\xB7";
}

// A to Z, U+00C0 to U+024F and U+1E00 to U+1EFF: the Latin letters that the editor's fonts have.
bool IsLatinLetter(std::string_view text)
{
    return IsCharacterIn(text, "A", "Z") || IsCharacterIn(text, "a", "z") ||
           (IsCharacterIn(text, "\xC3\x80", "\xC9\x8F") && !IsLatin1Operator(text)) ||
           IsCharacterIn(text, "\xE1\xB8\x80", "\xE1\xBB\xBF");
}

// The ASCII characters, U+00A1 to U+00BF and the accents of dead keys, U+02B0 to U+02FF.
bool IsSignOrDigit(std::string_view text)
{
    return !IsLatinLetter(text) && (IsCharacterIn(text, "!", "~") || IsCharacterIn(text, "\xC2\xA1", "\xC2\xBF") ||
                                    IsLatin1Operator(text) || IsCharacterIn(text, "\xCA\xB0", "\xCB\xBF"));
}
} // namespace

bool LayoutPrintsKey(int place)
{
    return IsLetter(place) || IsSign(place) || place == GLFW_KEY_WORLD_1 || place == GLFW_KEY_WORLD_2;
}

int PrintedKey(int place, std::string_view text)
{
    if (text.size() != 1 || !LayoutPrintsKey(place))
        return place;
    const char typed = text.front();
    const int code = typed >= 'a' && typed <= 'z' ? typed - 'a' + 'A' : typed;
    return IsLetter(code) || IsSign(code) ? code : place;
}

int PrintedKeyOfLayout(int place, FunctionRef<const char*(int place)> textAt)
{
    const char* text = LayoutPrintsKey(place) ? textAt(place) : nullptr;
    const int printed = text ? PrintedKey(place, text) : place;
    // Only this case asks for the other keys, so a usual press reads one name.
    if (IsLetter(place) && IsSign(printed) && !AnotherKeyPrints(place, textAt))
        return place;
    return printed;
}

std::string PrintedTextOfLayout(int place, FunctionRef<const char*(int place)> textAt)
{
    const char* const keyText = LayoutPrintsKey(place) ? textAt(place) : nullptr;
    const std::string text = keyText ? keyText : "";
    if (IsLatinLetter(text))
        return text;
    // A letter's key that keeps its letter as its code keeps it as its name.
    const bool isNamedByPlace = IsLetter(place) && PrintedKeyOfLayout(place, textAt) == place;
    return IsSignOrDigit(text) && !isNamedByPlace ? text : std::string{};
}

std::string PrintedKeyTextOfLayout(int printed, FunctionRef<const char*(int place)> textAt)
{
    if (!LayoutPrintsKey(printed) || AnotherKeyPrints(printed, textAt))
        return {};
    return PrintedTextOfLayout(printed, textAt);
}

} // namespace GameEngine::Platform
