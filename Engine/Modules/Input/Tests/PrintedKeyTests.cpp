#include "Input/KeyCodes.h"
#include "Platform/KeyStroke.h"

#include <gtest/gtest.h>

#include <string_view>

namespace
{
using namespace GameEngine;
using namespace GameEngine::Input;
using Platform::PrintedKey;
using Platform::PrintedKeyOfLayout;
using Platform::PrintedKeyTextOfLayout;
using Platform::PrintedTextOfLayout;

struct LayoutKey
{
    const char* Layout;
    int Place;
    std::string_view Text;
    int Printed;
};

TEST(PrintedKeyTests, EachLayoutPrintsItsLettersAndSigns)
{
    constexpr LayoutKey kKeys[] = {
        {"US", kKeyCode_Z, "z", kKeyCode_Z},
        {"German", kKeyCode_Y, "z", kKeyCode_Z},
        {"German", kKeyCode_Slash, "-", kKeyCode_Minus},
        {"French", kKeyCode_Q, "a", kKeyCode_A},
        {"French", kKeyCode_Semicolon, "m", kKeyCode_M},
        {"French", kKeyCode_M, ",", kKeyCode_Comma},
        {"Dvorak", kKeyCode_Q, "'", kKeyCode_Apostrophe},
        {"Dvorak, from a browser with Shift", kKeyCode_X, "Q", kKeyCode_Q},
    };
    for (const LayoutKey& key : kKeys)
        EXPECT_EQ(PrintedKey(key.Place, key.Text), key.Printed) << key.Layout << " prints " << key.Text;
}

TEST(PrintedKeyTests, AKeyWithoutALetterOfTheEngineKeepsItsPlace)
{
    constexpr LayoutKey kKeys[] = {
        {"Russian", kKeyCode_Z, "\xD1\x8F", kKeyCode_Z},
        {"German", kKeyCode_LeftBracket, "\xC3\xBC", kKeyCode_LeftBracket},
        {"German, a dead key", kKeyCode_GraveAccent, "^", kKeyCode_GraveAccent},
        {"French, the digit row", kKeyCode_1, "&", kKeyCode_1},
        {"French, the digit row", kKeyCode_6, "-", kKeyCode_6},
        {"the numeric keypad", kKeyCode_NumPadSubtract, "-", kKeyCode_NumPadSubtract},
        {"a key that types nothing", kKeyCode_Escape, "", kKeyCode_Escape},
        {"a browser's name of such a key", kKeyCode_Enter, "Enter", kKeyCode_Enter},
    };
    for (const LayoutKey& key : kKeys)
        EXPECT_EQ(PrintedKey(key.Place, key.Text), key.Printed) << key.Layout << ", " << key.Text;
}

TEST(PrintedKeyTests, ALettersKeyPrintsASignOnlyWhenAnotherKeyHasTheLetter)
{
    // Two keys of a layout: the one that goes down, and another one.
    struct TwoKeys
    {
        const char* Layout;
        int Place;
        const char* Text;
        int OtherPlace;
        const char* OtherText;
        int Printed;
    };
    constexpr TwoKeys kLayouts[] = {
        {"Hebrew", kKeyCode_W, "'", kKeyCode_E, "\xD7\xA7", kKeyCode_W},
        {"Hebrew", kKeyCode_Q, "/", kKeyCode_E, "\xD7\xA7", kKeyCode_Q},
        {"Sinhala", kKeyCode_Z, "'", kKeyCode_X, "\xE0\xB6\x9F", kKeyCode_Z},
        {"Greek", kKeyCode_Q, ";", kKeyCode_E, "\xCE\xB5", kKeyCode_Q},
        {"French", kKeyCode_M, ",", kKeyCode_Semicolon, "m", kKeyCode_Comma},
        {"Dvorak", kKeyCode_Q, "'", kKeyCode_X, "q", kKeyCode_Apostrophe},
        {"Hebrew, a sign's key", kKeyCode_Slash, ".", kKeyCode_E, "\xD7\xA7", kKeyCode_Period},
        {"German", kKeyCode_Y, "z", kKeyCode_Z, "y", kKeyCode_Z},
    };
    for (const TwoKeys& layout : kLayouts)
    {
        const auto textAt = [&layout](int place) -> const char*
        { return place == layout.Place ? layout.Text : place == layout.OtherPlace ? layout.OtherText : nullptr; };
        EXPECT_EQ(PrintedKeyOfLayout(layout.Place, textAt), layout.Printed) << layout.Layout << " prints " << layout.Text;
    }
}

// Two keys of a layout and the text that names the first one. An empty text leaves the key its US name.
struct NamedKey
{
    const char* Layout;
    int Key;
    const char* Text;
    int OtherPlace;
    const char* OtherText;
    const char* Name;

    const char* TextAt(int place) const { return place == Key ? Text : place == OtherPlace ? OtherText : nullptr; }
};

// W is on the letter keys of a Hebrew and a Russian keyboard too, and the editor's fonts have no Hebrew letter.
TEST(PrintedKeyTests, AKeyIsNamedByALatinLetterOrASignAndElseByItsPlace)
{
    constexpr NamedKey kKeys[] = {
        {"US", kKeyCode_W, "w", kKeyCode_E, "e", "w"},
        {"French", kKeyCode_W, "z", kKeyCode_Z, "w", "z"},
        {"French", kKeyCode_Semicolon, "m", kKeyCode_M, ",", "m"},
        {"French", kKeyCode_M, ",", kKeyCode_Semicolon, "m", ","},
        {"French, the digit row", kKeyCode_1, "&", kKeyCode_2, "\xC3\xA9", ""},
        {"German", kKeyCode_LeftBracket, "\xC3\xBC", kKeyCode_E, "e", "\xC3\xBC"},
        {"German", kKeyCode_RightBracket, "+", kKeyCode_E, "e", "+"},
        {"German, a dead key", kKeyCode_GraveAccent, "^", kKeyCode_E, "e", "^"},
        {"Spanish, a dead key", kKeyCode_Apostrophe, "\xC2\xB4", kKeyCode_E, "e", "\xC2\xB4"},
        {"Vietnamese", kKeyCode_LeftBracket, "\xC6\xB0", kKeyCode_E, "e", "\xC6\xB0"},
        {"Dvorak", kKeyCode_Q, "'", kKeyCode_X, "q", "'"},
        {"Hebrew", kKeyCode_W, "'", kKeyCode_E, "\xD7\xA7", ""},
        {"Hebrew", kKeyCode_E, "\xD7\xA7", kKeyCode_W, "'", ""},
        {"Hebrew, a sign's key", kKeyCode_Slash, ".", kKeyCode_E, "\xD7\xA7", "."},
        {"Russian", kKeyCode_W, "\xD1\x86", kKeyCode_E, "\xD1\x83", ""},
        {"Russian, a sign's key with a letter", kKeyCode_LeftBracket, "\xD1\x85", kKeyCode_E, "\xD1\x83", ""},
        {"Thai", kKeyCode_W, "\xE0\xB9\x84", kKeyCode_E, "\xE0\xB8\xB3", ""},
        {"a key that types nothing", kKeyCode_Escape, "x", kKeyCode_E, "e", ""},
    };
    for (const NamedKey& key : kKeys)
        EXPECT_EQ(PrintedTextOfLayout(key.Key, [&key](int place) { return key.TextAt(place); }), key.Name)
            << key.Layout << ", the key " << key.Key;
}

// The code of a shortcut with Ctrl is the letter that a key prints, and the place of a key that prints no letter or sign
// of the engine.
TEST(PrintedKeyTests, AKeyWithControlIsNamedByItsPlaceOnlyWhenNoKeyPrintsItsCode)
{
    constexpr NamedKey kKeys[] = {
        {"US", kKeyCode_S, "s", kKeyCode_E, "e", "s"},
        {"German, Ctrl+Z", kKeyCode_Z, "y", kKeyCode_Y, "z", ""},
        {"German, Ctrl and the key with an umlaut", kKeyCode_LeftBracket, "\xC3\xBC", kKeyCode_E, "e", "\xC3\xBC"},
        {"German, Ctrl and the key beside the left Shift", kKeyCode_World2, "<", kKeyCode_E, "e", "<"},
        {"French, Ctrl and the comma", kKeyCode_Comma, ";", kKeyCode_M, ",", ""},
        {"Hebrew, Ctrl+W", kKeyCode_W, "'", kKeyCode_E, "\xD7\xA7", ""},
        {"Ctrl+F5", kKeyCode_F5, "x", kKeyCode_E, "e", ""},
    };
    for (const NamedKey& key : kKeys)
        EXPECT_EQ(PrintedKeyTextOfLayout(key.Key, [&key](int place) { return key.TextAt(place); }), key.Name) << key.Layout;
}
} // namespace
