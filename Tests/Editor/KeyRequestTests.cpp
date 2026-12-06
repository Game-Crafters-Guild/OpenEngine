// The input request readers of the debug server: the "mods" field of send_key and send_scroll,
// and the key names that send_key takes.
#include <gtest/gtest.h>

#include "DebugServer/KeyRequest.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"

using namespace GameEngine;
using nlohmann::json;

// "mods" is one name, an array of names or a raw mask; names ignore case and an unknown name adds nothing.
TEST(KeyRequestTests, KeyModifiersReadANameAnArrayOrAMask)
{
    EXPECT_EQ(Editor::ReadKeyModifiers(json::parse(R"({})")), 0);
    EXPECT_EQ(Editor::ReadKeyModifiers(json::parse(R"({"mods": "Ctrl"})")), Input::kModControl);
    EXPECT_EQ(Editor::ReadKeyModifiers(json::parse(R"({"mods": ["shift", "cmd", "hyper"]})")),
              Input::kModShift | Input::kModSuper);
    EXPECT_EQ(Editor::ReadKeyModifiers(json::parse(R"({"mods": 5})")), 5);
    EXPECT_EQ(Editor::ReadKeyModifiers(json::parse(R"({"mods": "hyper"})")), 0);
}

// send_key names every modifier key and function key; names ignore case and a bare modifier
// name is its left key.
TEST(KeyRequestTests, KeyNamesNameTheModifierAndFunctionKeys)
{
    EXPECT_EQ(Editor::KeyCodeForName("Shift"), Input::kKeyCode_LeftShift);
    EXPECT_EQ(Editor::KeyCodeForName("RightShift"), Input::kKeyCode_RightShift);
    EXPECT_EQ(Editor::KeyCodeForName("ctrl"), Input::kKeyCode_LeftControl);
    EXPECT_EQ(Editor::KeyCodeForName("RightControl"), Input::kKeyCode_RightControl);
    EXPECT_EQ(Editor::KeyCodeForName("Alt"), Input::kKeyCode_LeftAlt);
    EXPECT_EQ(Editor::KeyCodeForName("RightAlt"), Input::kKeyCode_RightAlt);
    EXPECT_EQ(Editor::KeyCodeForName("Super"), Input::kKeyCode_LeftSuper);
    EXPECT_EQ(Editor::KeyCodeForName("RightSuper"), Input::kKeyCode_RightSuper);
    EXPECT_EQ(Editor::KeyCodeForName("F1"), Input::kKeyCode_F1);
    EXPECT_EQ(Editor::KeyCodeForName("f12"), Input::kKeyCode_F12);
    EXPECT_EQ(Editor::KeyCodeForName("Tab"), Input::kKeyCode_Tab);
    EXPECT_EQ(Editor::KeyCodeForName("w"), 'W');
    EXPECT_EQ(Editor::KeyCodeForName("F13"), -1);
}
