// When a path of the editor's own windows may ask the operating system for the focus or the foreground.

#include "Startup/WindowForegroundRule.h"

#include <gtest/gtest.h>

namespace
{
using GameEngine::Editor::Startup::WindowForegroundRule;

constexpr bool kEditorWindowFocused = true;
constexpr bool kNoEditorWindowFocused = false;

TEST(WindowForegroundRuleTests, WithoutTheFlagEveryPathMayAskWhetherOrNotTheEditorHasTheFocus)
{
    const WindowForegroundRule rule(false);
    EXPECT_TRUE(rule.MayAskForForeground(kNoEditorWindowFocused));
    EXPECT_TRUE(rule.MayAskForForeground(kEditorWindowFocused));
    EXPECT_TRUE(WindowForegroundRule().MayAskForForeground(kNoEditorWindowFocused))
        << "a rule made before the command line is read always asks";
}

TEST(WindowForegroundRuleTests, AnUnfocusedStartAsksOnlyWhileAWindowOfTheEditorHasTheFocus)
{
    const WindowForegroundRule rule(true);
    EXPECT_FALSE(rule.MayAskForForeground(kNoEditorWindowFocused)) << "the program in use keeps the keyboard focus";
    EXPECT_TRUE(rule.MayAskForForeground(kEditorWindowFocused)) << "a person works in the editor";
}
} // namespace
