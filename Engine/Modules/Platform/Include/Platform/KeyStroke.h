#pragma once

#include "Types/FunctionRef.h"

#include <string>
#include <string_view>

namespace GameEngine
{
template <typename... Args>
class Event;
} // namespace GameEngine

namespace GameEngine::Platform
{

/// One key of the keyboard in a key event. Both members are key codes (Input/KeyCodes.h).
struct KeyStroke
{
    /// A key whose layout prints what its place says, as on a US keyboard.
    constexpr KeyStroke(int key) : Place(key), Printed(key) {}
    constexpr KeyStroke(int place, int printed) : Place(place), Printed(printed) {}

    /// The key's place, by its name on a US keyboard. The same on every layout.
    int Place;
    /// The key that the user's layout prints there: on a German keyboard, Z at the place Y. PrintedKeyOfLayout gives it.
    int Printed;
};

/// Whether the layout decides what the key at `place` prints. It does for letters and signs. The digit row, the numeric
/// keypad and the keys that type nothing keep their place on every layout.
bool LayoutPrintsKey(int place);

/// The key code of what the key at `place` prints, from the text of that key alone.
/// @param place A key code.
/// @param text  What the key types with no modifier, in UTF-8.
/// @return The code of that letter or sign. `place` when the engine has no key for the text, such as a Cyrillic letter
///         or an umlaut, and for a key that LayoutPrintsKey denies.
int PrintedKey(int place, std::string_view text);

/// PrintedKey for a host that can ask the layout for each key. A letter's key that prints a sign keeps its letter when
/// no other key prints that letter: W on a Hebrew keyboard prints ', and without this rule no key would give Ctrl+W.
/// @param textAt What the key at a place types with no modifier, in UTF-8. Null for nothing.
int PrintedKeyOfLayout(int place, FunctionRef<const char*(int place)> textAt);

/// The text that names the key at KeyStroke::Place, in UTF-8: what the layout prints there, such as "z" at the place W of
/// a French keyboard. Empty where the US name of the place is the right one: for a key that LayoutPrintsKey denies, for a
/// letter that is not Latin, and for a letter's key that PrintedKeyOfLayout gives its own letter.
/// @param textAt As in PrintedKeyOfLayout.
std::string PrintedTextOfLayout(int place, FunctionRef<const char*(int place)> textAt);

/// The text that names the key of KeyStroke::Printed. It is empty when a key prints that letter or sign, because the US
/// name says it. When none does, `printed` is a place, and the text is that of PrintedTextOfLayout.
std::string PrintedKeyTextOfLayout(int printed, FunctionRef<const char*(int place)> textAt);

/// PrintedTextOfLayout and PrintedKeyTextOfLayout for the user's layout. Empty before the first window exists, while a
/// Wayland desktop has told no layout (without a keyboard it never does), and in a browser, which does not tell what a
/// key prints before a press. Main thread only.
std::string PrintedText(int place);
std::string PrintedKeyText(int printed);

/// Raised when the user's keyboard layout is another one than the layout that PrintedText and PrintedKeyText told: a text
/// that names a key is then made again. The first press of a key that prints something else finds it, before the window
/// handles that press. Never raised in a browser. Main thread only.
Event<>& KeyboardLayoutChanged();

} // namespace GameEngine::Platform
