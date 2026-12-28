// An absolutely positioned child takes no part in its parent's size, and its insets and
// percentages are of the parent's padding box (CSS Positioned Layout 3: the containing block of an
// absolutely positioned box is the padding box of its nearest positioned ancestor). The card is a
// game HUD's card: sized by its content, with padding and a border, and three absolute children.

#include "IsolatedUIFixture.h"

#include "Mathematics/Rect.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"

#include <string>

#include <gtest/gtest.h>

using GameEngine::UITesting::IsolatedUIFixture;
using namespace GameEngine;

namespace
{

// The card and a twin with no absolute children: by CSS the twin's size is the card's size.
constexpr char kCardXml[] = R"(<uielement id="root">
  <uielement id="card" class="card">
    <uielement id="below" class="child below"/>
    <uielement id="percent" class="child percent"/>
    <uielement id="left" class="child left"/>
    <label text="Your table"/>
    <label text="Open"/>
  </uielement>
  <uielement id="twin" class="card twin">
    <label text="Your table"/>
    <label text="Open"/>
  </uielement>
</uielement>)";

constexpr char kCardCss[] = R"(
#root { width: 1280px; height: 720px; }
.card { position: absolute; left: 737px; top: 310px; display: flex; flex-direction: column; align-items: flex-start;
        padding: 9px 13px 10px 13px; border-width: 1px; border-style: solid; border-color: #808080;
        background-color: #202020; }
.twin { left: 100px; }
.child { position: absolute; width: 14px; height: 8px; background-color: #ff00ff; }
.left { left: -9px; top: 0; }
.below { left: 0; bottom: -9px; }
.percent { left: 20px; top: 100%; }
)";

constexpr float kBorder = 1.0f;

Mathematics::Rect PaddingBoxOf(const UIElement& box)
{
    const Mathematics::Rect borderBox{box.GetLayoutX(), box.GetLayoutY(), box.GetLayoutWidth(), box.GetLayoutHeight()};
    return borderBox.Inflated(-kBorder);
}

} // namespace

// The card is as large as its content, padding and border: its absolute children add nothing.
TEST(AbsoluteChildLayout, AnAbsoluteChildTakesNoPartInItsParentsSize)
{
    IsolatedUIFixture fixture;
    if (!fixture.Build(1.0f, kCardXml, kCardCss))
    {
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << fixture.Diagnostic();
        FAIL() << fixture.Diagnostic();
    }
    const UIElement* card = fixture.Element("card");
    const UIElement* twin = fixture.Element("twin");
    ASSERT_NE(card, nullptr);
    ASSERT_NE(twin, nullptr);
    ASSERT_GT(twin->GetLayoutHeight(), 0.0f);
    EXPECT_FLOAT_EQ(card->GetLayoutWidth(), twin->GetLayoutWidth());
    EXPECT_FLOAT_EQ(card->GetLayoutHeight(), twin->GetLayoutHeight());
}

// left: -9px and top: 0 are from the padding box's left and top edges.
TEST(AbsoluteChildLayout, ALeftInsetIsFromThePaddingBox)
{
    IsolatedUIFixture fixture;
    if (!fixture.Build(1.0f, kCardXml, kCardCss))
    {
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << fixture.Diagnostic();
        FAIL() << fixture.Diagnostic();
    }
    const UIElement* card = fixture.Element("card");
    ASSERT_NE(card, nullptr);
    const Mathematics::Rect padding = PaddingBoxOf(*card);
    const UIElement* child = fixture.Element("left");
    ASSERT_NE(child, nullptr);
    EXPECT_FLOAT_EQ(child->GetLayoutX(), padding.X - 9.0f);
    EXPECT_FLOAT_EQ(child->GetLayoutY(), padding.Y);
}

// left and right insets set an auto width: the containing block's width less both insets, not the content's width.
TEST(AbsoluteChildLayout, LeftAndRightInsetsSetAnAutoWidth)
{
    constexpr char kBarXml[] = R"(<uielement id="root"><uielement id="bar"><uielement class="glyph"/></uielement></uielement>)";
    constexpr char kBarCss[] = R"(
#root { width: 1280px; height: 720px; }
#bar { position: absolute; left: 23px; right: 8px; bottom: 8px; height: 22px; display: flex; flex-direction: row; }
.glyph { width: 16px; height: 16px; }
)";
    IsolatedUIFixture fixture;
    if (!fixture.Build(1.0f, kBarXml, kBarCss))
    {
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << fixture.Diagnostic();
        FAIL() << fixture.Diagnostic();
    }
    const UIElement* bar = fixture.Element("bar");
    ASSERT_NE(bar, nullptr);
    EXPECT_FLOAT_EQ(bar->GetLayoutWidth(), 1280.0f - 23.0f - 8.0f);
}

// bottom: -9px puts the child's bottom 9 px below the padding box's bottom edge.
TEST(AbsoluteChildLayout, ABottomInsetIsFromThePaddingBox)
{
    IsolatedUIFixture fixture;
    if (!fixture.Build(1.0f, kCardXml, kCardCss))
    {
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << fixture.Diagnostic();
        FAIL() << fixture.Diagnostic();
    }
    const UIElement* card = fixture.Element("card");
    ASSERT_NE(card, nullptr);
    const Mathematics::Rect padding = PaddingBoxOf(*card);
    const UIElement* child = fixture.Element("below");
    ASSERT_NE(child, nullptr);
    EXPECT_FLOAT_EQ(child->GetLayoutX(), padding.X);
    EXPECT_FLOAT_EQ(child->GetLayoutY() + child->GetLayoutHeight(), padding.Bottom() + 9.0f);
}

// top: 100% is the padding box's height down from its top edge.
TEST(AbsoluteChildLayout, APercentInsetIsOfThePaddingBox)
{
    IsolatedUIFixture fixture;
    if (!fixture.Build(1.0f, kCardXml, kCardCss))
    {
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << fixture.Diagnostic();
        FAIL() << fixture.Diagnostic();
    }
    const UIElement* card = fixture.Element("card");
    ASSERT_NE(card, nullptr);
    const Mathematics::Rect padding = PaddingBoxOf(*card);
    const UIElement* child = fixture.Element("percent");
    ASSERT_NE(child, nullptr);
    EXPECT_FLOAT_EQ(child->GetLayoutX(), padding.X + 20.0f);
    EXPECT_FLOAT_EQ(child->GetLayoutY(), padding.Bottom());
}

// A child that code places at its parent's height each frame does not grow the parent.
TEST(AbsoluteChildLayout, AChildPlacedFromCodeByItsParentsHeightDoesNotGrowTheParent)
{
    IsolatedUIFixture fixture;
    if (!fixture.Build(1.0f, kCardXml, kCardCss))
    {
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << fixture.Diagnostic();
        FAIL() << fixture.Diagnostic();
    }
    UIElement* card = fixture.Element("card");
    UIElement* below = fixture.Element("below");
    ASSERT_NE(card, nullptr);
    ASSERT_NE(below, nullptr);
    const UIElement* twin = fixture.Element("twin");
    ASSERT_NE(twin, nullptr);
    const float contentHeight = twin->GetLayoutHeight();
    constexpr int kFrames = 6;
    for (int frame = 0; frame < kFrames; ++frame)
    {
        below->Style()
            .Set(Style::PositionBottom, StyleLength::Auto())
            .Set(Style::PositionTop, StyleLength::Px(card->GetLayoutHeight() - 2.0f));
        fixture.StepFrame();
    }
    EXPECT_FLOAT_EQ(card->GetLayoutHeight(), contentHeight);
}

// The game's shell: a child of the card with no padding, as large as the card's padding box,
// carries the arrows; top: 100% and left: 100% put them on the shell's bottom and right edges.
TEST(AbsoluteChildLayout, ArrowsInAShellWithNoPaddingSitOnItsEdges)
{
    constexpr char kShellXml[] = R"(<uielement id="root">
  <uielement id="card" class="card">
    <uielement id="shell">
      <uielement id="arrow-down" class="arrow down"/>
      <uielement id="arrow-right" class="arrow right"/>
    </uielement>
    <label text="Your table"/>
    <label text="Open"/>
  </uielement>
</uielement>)";
    const std::string css = std::string(kCardCss) + R"(
#shell { position: absolute; left: 0; top: 0; width: 100%; height: 100%; padding: 0; }
.arrow { position: absolute; width: 14px; height: 8px; }
.down { left: 30px; top: 100%; }
.right { left: 100%; top: 20px; }
)";
    IsolatedUIFixture fixture;
    if (!fixture.Build(1.0f, kShellXml, css))
    {
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << fixture.Diagnostic();
        FAIL() << fixture.Diagnostic();
    }
    const UIElement* shell = fixture.Element("shell");
    const UIElement* down = fixture.Element("arrow-down");
    const UIElement* right = fixture.Element("arrow-right");
    ASSERT_NE(shell, nullptr);
    ASSERT_NE(down, nullptr);
    ASSERT_NE(right, nullptr);
    EXPECT_FLOAT_EQ(down->GetLayoutY(), shell->GetLayoutY() + shell->GetLayoutHeight());
    EXPECT_FLOAT_EQ(down->GetLayoutX(), shell->GetLayoutX() + 30.0f);
    EXPECT_FLOAT_EQ(right->GetLayoutX(), shell->GetLayoutX() + shell->GetLayoutWidth());
    EXPECT_FLOAT_EQ(right->GetLayoutY(), shell->GetLayoutY() + 20.0f);
}
