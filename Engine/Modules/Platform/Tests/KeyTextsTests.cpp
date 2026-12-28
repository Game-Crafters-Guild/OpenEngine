#include "KeyTexts.h"
#include "Platform/KeyStroke.h"
#include "Platform/Window.h"

#include <GLFW/glfw3.h>
#include <gtest/gtest.h>

#include <string>

namespace
{
using GameEngine::Platform::KeyTexts;
using GameEngine::Platform::Window;

// Two keys of a layout; the other keys print nothing.
struct TwoKeys
{
    const char* W;
    const char* E;

    const char* operator()(int place) const { return place == GLFW_KEY_W ? W : place == GLFW_KEY_E ? E : nullptr; }
};
constexpr TwoKeys kUs{"w", "e"};
constexpr TwoKeys kFrench{"z", "e"};

TEST(KeyTextsTests, TheFirstPressOfAKeyThatPrintsSomethingElseFindsANewLayout)
{
    KeyTexts texts;
    EXPECT_FALSE(texts.Follow(GLFW_KEY_W, kUs)) << "no text was made for another layout yet";
    EXPECT_FALSE(texts.Follow(GLFW_KEY_W, kUs));
    EXPECT_FALSE(texts.Follow(GLFW_KEY_E, kFrench)) << "E prints the same on both";
    EXPECT_FALSE(texts.Follow(GLFW_KEY_ENTER, kFrench)) << "the layout does not decide what Enter prints";
    EXPECT_TRUE(texts.Follow(GLFW_KEY_W, kFrench));
    EXPECT_FALSE(texts.Follow(GLFW_KEY_W, kFrench)) << "one change is told one time";
    EXPECT_TRUE(texts.Follow(GLFW_KEY_W, kUs));
}

// The texts of the editor are made before the first press, when PrintedText reads the layout.
TEST(KeyTextsTests, AKeyThatPrintsNothingReadsTheLayoutToo)
{
    KeyTexts texts;
    EXPECT_FALSE(texts.Follow(0, kUs));
    EXPECT_TRUE(texts.Follow(GLFW_KEY_W, kFrench));
}

// The editor asks before its first events. A Wayland desktop tells the layout with them, and never without a keyboard.
TEST(KeyTextsTests, AKeyCanBeAskedForBeforeTheSystemTellsTheLayout)
{
    ASSERT_TRUE(Window::Initialize());
    const std::string text = GameEngine::Platform::PrintedKeyText(GLFW_KEY_S);
    const bool isWayland = glfwGetPlatform() == GLFW_PLATFORM_WAYLAND;
    const bool hasLayout = glfwGetKeyName(GLFW_KEY_S, 0) != nullptr;
    Window::Terminate();

    EXPECT_TRUE(text.empty() || text == "s") << text;
    if (!isWayland)
        GTEST_SKIP() << "only a Wayland desktop tells the layout after the start";
    if (hasLayout)
        GTEST_SKIP() << "this desktop has told the layout already; run it in a session without a keyboard";
}
} // namespace
