// The editor's accent sheet (UI/UIAccentStyleHelper.cpp) redefines the accent tokens when the user picks an accent
// color. The active tool's fill is the accent at half strength: the sheet writes it as a literal, so its red, green
// and blue must follow the picked accent.

#include <gtest/gtest.h>

#include "UI/Parsers/CSSParser.h"
#include "UI/ResolvedStyle.h"
#include "UI/UIAccentStyleHelper.h"
#include "UI/UIElement.h"
#include "UI/UIStyle.h"

#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

using namespace GameEngine;

TEST(EditorAccentColorStylesheet, TheActiveToolFillIsThePickedAccentAtHalfStrength)
{
    constexpr uint32_t kRgbMask = 0x00FFFFFFu;
    constexpr uint32_t kPickedGreen = 0xFF20A040u;
    const uint32_t halfAlpha = static_cast<uint32_t>(std::lround(0.5 * 255.0));

    for (const uint32_t picked : {UI::AccentStyleHelper::kDefaultAccentColor, kPickedGreen})
    {
        const std::shared_ptr<Stylesheet> sheet = UI::AccentStyleHelper::BuildAccentColorStylesheet(picked);
        ASSERT_NE(sheet, nullptr);
        UIElement root;
        const std::vector<const Stylesheet*> sheets{sheet.get()};
        const ResolvedStyle style = UIParsing::CSSParser::ComputeStyleFor(
            root, sheets, UIParsing::ElementState{}, static_cast<const ResolvedStyle*>(nullptr));

        const std::optional<uint32_t> fill = style.GetCustomColor(HashStringId("--ui_color_accent_tool_active"));
        ASSERT_TRUE(fill.has_value()) << "the accent sheet does not define --ui_color_accent_tool_active";
        EXPECT_EQ(*fill & kRgbMask, picked & kRgbMask) << std::hex << "picked accent 0x" << picked;
        EXPECT_EQ(*fill >> 24, halfAlpha) << std::hex << "picked accent 0x" << picked;
    }
}
