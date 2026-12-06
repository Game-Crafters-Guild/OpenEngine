// A segmented button, read from the staged sheets, with the fill transition off. A selected accent segment keeps
// --ui_color_accent_tool_active at rest, under the pointer and pressed. A selected plain segment keeps the gray
// look, and an accent segment that is not selected keeps the plain look.

#include "DefaultStylesheet.h"
#include "IsolatedUIFixture.h"

#include "UI/Parsers/CSSParser.h"
#include "UI/ResolvedStyle.h"
#include "UI/UIElement.h"
#include "UI/UIStyle.h"

#include "Core/ApplicationPaths.h"

#include <cmath>
#include <cstdint>
#include <fstream>
#include <gtest/gtest.h>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

using GameEngine::ApplicationPaths;
using GameEngine::HashStringId;
using GameEngine::ResolvedStyle;
using GameEngine::Stylesheet;
using GameEngine::StylesheetHandle;
using GameEngine::UIElement;
using GameEngine::UI::GetDefaultStylesheet;
using GameEngine::UIParsing::CSSParser;
using GameEngine::UIParsing::ElementState;
using GameEngine::UITesting::IsolatedUIFixture;

namespace
{

std::string ReadShippedCss(const std::string& relative)
{
    std::ifstream in(ApplicationPaths::GetExecutableDirectory() / "Assets" / "UI" / relative, std::ios::binary);
    if (!in)
        return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

constexpr char kXml[] = R"(<uielement id="root">
  <button id="accent-selected" class="segmented-button segmented-button-accent segmented-button-selected" text="Raise"/>
  <button id="gray-selected" class="segmented-button segmented-button-selected" text="Lower"/>
  <button id="accent-plain" class="segmented-button segmented-button-accent" text="Paint"/>
  <button id="plain" class="segmented-button" text="Plain"/>
  <uielement id="accent" class="ref-accent"/>
  <uielement id="gray" class="ref-gray"/>
  <uielement id="plain-hover" class="ref-plain-hover"/>
</uielement>)";

constexpr char kTestCss[] = R"(
#root { display: flex; flex-direction: column; align-items: flex-start; width: 300px; height: 300px; }
.segmented-button { flex: 0 0 auto; width: 80px; transition: none; }
.ref-accent { background-color: var(--ui_color_accent_tool_active); }
.ref-gray { background-color: rgba(255, 255, 255, 0.16); }
.ref-plain-hover { background-color: rgba(255, 255, 255, 0.08); }
)";

uint32_t Fill(const IsolatedUIFixture& fx, const std::string& id)
{
    const auto* style = fx.Style(id);
    return style ? style->Visual.BackgroundColor : 0u;
}

void PointAt(IsolatedUIFixture& fx, const std::string& id)
{
    auto* element = fx.Element(id);
    ASSERT_NE(element, nullptr) << id;
    fx.Manager().OnMouseMove(element->GetLayoutX() + element->GetLayoutWidth() * 0.5f,
                             element->GetLayoutY() + element->GetLayoutHeight() * 0.5f);
    fx.Settle();
}

} // namespace

TEST(ShippedSegmentedButtonStateTests, TheAccentModifierKeepsItsFillAtRestUnderThePointerAndPressed)
{
    std::string css;
    for (const char* sheet : {"theme/tokens.css", "controls/Button.css"})
    {
        const std::string text = ReadShippedCss(sheet);
        ASSERT_FALSE(text.empty()) << "shipped stylesheet not staged next to the test exe: " << sheet;
        css += text;
        css += '\n';
    }
    css += kTestCss;

    IsolatedUIFixture fx;
    if (!fx.Build(1.0f, kXml, css))
    {
        if (!fx.DeviceAvailable())
            GTEST_SKIP() << fx.Diagnostic();
        FAIL() << fx.Diagnostic();
    }
    ASSERT_NE(Fill(fx, "accent"), 0u) << "the active tool's fill does not resolve";

    EXPECT_EQ(Fill(fx, "accent-selected"), Fill(fx, "accent")) << "at rest";
    EXPECT_EQ(Fill(fx, "gray-selected"), Fill(fx, "gray")) << "a selected segment without the modifier";
    EXPECT_EQ(Fill(fx, "accent-plain"), Fill(fx, "plain")) << "an accent segment that is not selected";

    PointAt(fx, "plain");
    ASSERT_EQ(Fill(fx, "plain"), Fill(fx, "plain-hover")) << "the pointer does not hover a segment";

    PointAt(fx, "accent-selected");
    EXPECT_EQ(Fill(fx, "accent-selected"), Fill(fx, "accent")) << "under the pointer";
    fx.Manager().OnMouseButton(0, true);
    fx.Settle();
    EXPECT_EQ(Fill(fx, "accent-selected"), Fill(fx, "accent")) << "pressed";
    fx.Manager().OnMouseButton(0, false);
    fx.Settle();
}

namespace
{

// The root's resolved style under one sheet, with no other sheet in the cascade.
ResolvedStyle RootStyleUnder(const Stylesheet& sheet)
{
    UIElement root;
    const std::vector<const Stylesheet*> sheets{&sheet};
    return CSSParser::ComputeStyleFor(root, sheets, ElementState{}, static_cast<const ResolvedStyle*>(nullptr));
}

// The active tool's fill is the accent at half strength. The style system has no function that sets the alpha of a
// token's color, so each sheet writes the fill as a literal: its red, green and blue must stay the accent's.
void ExpectTheActiveToolFillIsTheAccentAtHalfStrength(const Stylesheet& sheet, const char* sheetName)
{
    const ResolvedStyle style = RootStyleUnder(sheet);
    const std::optional<uint32_t> accent = style.GetCustomColor(HashStringId("--ui_color_accent"));
    const std::optional<uint32_t> fill = style.GetCustomColor(HashStringId("--ui_color_accent_tool_active"));
    ASSERT_TRUE(accent.has_value()) << sheetName << " does not define --ui_color_accent";
    ASSERT_TRUE(fill.has_value()) << sheetName << " does not define --ui_color_accent_tool_active";

    constexpr uint32_t kRgbMask = 0x00FFFFFFu;
    const uint32_t halfAlpha = static_cast<uint32_t>(std::lround(0.5 * 255.0));
    EXPECT_EQ(*fill & kRgbMask, *accent & kRgbMask) << sheetName << ": the fill's color is not the accent's";
    EXPECT_EQ(*fill >> 24, halfAlpha) << sheetName << ": the fill's alpha is not 0.5";
}

} // namespace

TEST(ShippedSegmentedButtonStateTests, TheActiveToolFillIsTheAccentAtHalfStrengthInTheDefaultsAndTheEditorTokens)
{
    const StylesheetHandle defaults = GetDefaultStylesheet();
    ASSERT_NE(defaults, nullptr);
    ExpectTheActiveToolFillIsTheAccentAtHalfStrength(*defaults, "defaults.css");

    const std::string tokensCss = ReadShippedCss("theme/tokens.css");
    ASSERT_FALSE(tokensCss.empty()) << "theme/tokens.css is not staged next to the test exe";
    Stylesheet tokens{};
    ASSERT_TRUE(CSSParser::ParseStylesFromString(tokensCss, tokens));
    ExpectTheActiveToolFillIsTheAccentAtHalfStrength(tokens, "theme/tokens.css");
}
