// Foldout header controls: badge kinds apply exclusive tone classes and colors over defaults.css
// and Foldout.css without altering default neutral callers, and title tooltips target the title label.

#include "UI/Controls/Foldout.h"
#include "DefaultStylesheet.h"
#include "UI/Controls/Label.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/ResolvedStyle.h"
#include "UI/UIElement.h"
#include "UI/UIStyle.h"
#include "Core/ApplicationPaths.h"

#include <cstdint>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using GameEngine::UIParsing::CSSParser;
using GameEngine::UIParsing::ElementState;

namespace
{

Label* FindHeaderChildByClass(const Foldout& foldout, const std::string& className)
{
    UIElement* header = foldout.GetHeader();
    if (!header)
        return nullptr;
    for (const auto& child : header->GetChildren())
    {
        if (child->HasClass(className))
            return dynamic_cast<Label*>(child.get());
    }
    return nullptr;
}

std::string ReadStagedFoldoutCss()
{
    std::ifstream input(ApplicationPaths::GetExecutableDirectory() / "Assets" / "UI" / "controls" / "Foldout.css",
                        std::ios::binary);
    if (!input)
        return {};
    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

ResolvedStyle ResolveElementStyle(const UIElement& element, const std::vector<const Stylesheet*>& sheets,
                                  const ResolvedStyle& rootStyle)
{
    return CSSParser::ComputeStyleFor(element, sheets, ElementState{}, &rootStyle);
}

bool LoadModuleSheets(Stylesheet& outFoldoutSheet, StylesheetHandle& outDefaults)
{
    outDefaults = UI::GetDefaultStylesheet();
    if (!outDefaults)
        return false;
    const std::string cssText = ReadStagedFoldoutCss();
    if (cssText.empty())
        return false;
    if (!CSSParser::ParseStylesFromString(cssText, outFoldoutSheet))
        return false;
    outFoldoutSheet.Origin = StyleOrigin::Control;
    return true;
}

} // namespace

TEST(FoldoutTests, DefaultHeaderBadgeKeepsNeutralClassAndColors)
{
    Stylesheet foldoutSheet{};
    StylesheetHandle defaults;
    ASSERT_TRUE(LoadModuleSheets(foldoutSheet, defaults)) << "controls/Foldout.css is not staged next to the test exe";

    const std::vector<const Stylesheet*> sheets{defaults.get(), &foldoutSheet};
    UIElement root;
    const ResolvedStyle rootStyle =
        CSSParser::ComputeStyleFor(root, sheets, ElementState{}, static_cast<const ResolvedStyle*>(nullptr));

    auto foldoutOwned = std::make_unique<Foldout>();
    Foldout* foldout = foldoutOwned.get();
    root.AddChild(std::move(foldoutOwned));

    foldout->SetTitle("Base Height");
    foldout->SetHeaderBadge("Generating", "Building terrain");

    Label* title = FindHeaderChildByClass(*foldout, "foldout-title");
    Label* badge = FindHeaderChildByClass(*foldout, "foldout-badge");
    ASSERT_NE(title, nullptr);
    ASSERT_NE(badge, nullptr);

    EXPECT_EQ(badge->GetText(), "Generating");
    EXPECT_EQ(badge->GetTooltip(), "Building terrain");
    EXPECT_TRUE(title->HasClass("foldout-title-badged"));
    EXPECT_FALSE(badge->HasClass("hidden"));
    EXPECT_FALSE(badge->HasClass("foldout-badge-info"));
    EXPECT_FALSE(badge->HasClass("foldout-badge-success"));
    EXPECT_FALSE(badge->HasClass("foldout-badge-warning"));

    const ResolvedStyle style = ResolveElementStyle(*badge, sheets, rootStyle);
    EXPECT_EQ(style.Visual.Color, 0xFF000000u);
    EXPECT_EQ(style.Visual.BackgroundColor, 0xFF808080u);
}

TEST(FoldoutTests, HeaderBadgeKindsApplyExclusiveVariantClassAndColors)
{
    Stylesheet foldoutSheet{};
    StylesheetHandle defaults;
    ASSERT_TRUE(LoadModuleSheets(foldoutSheet, defaults)) << "controls/Foldout.css is not staged next to the test exe";

    const std::vector<const Stylesheet*> sheets{defaults.get(), &foldoutSheet};
    UIElement root;
    const ResolvedStyle rootStyle =
        CSSParser::ComputeStyleFor(root, sheets, ElementState{}, static_cast<const ResolvedStyle*>(nullptr));

    auto foldoutOwned = std::make_unique<Foldout>();
    Foldout* foldout = foldoutOwned.get();
    root.AddChild(std::move(foldoutOwned));

    foldout->SetHeaderBadge("LOD0 only", "Full resolution", Foldout::BadgeKind::Neutral);
    Label* badge = FindHeaderChildByClass(*foldout, "foldout-badge");
    Label* title = FindHeaderChildByClass(*foldout, "foldout-title");
    ASSERT_NE(badge, nullptr);
    ASSERT_NE(title, nullptr);
    const ResolvedStyle neutralStyle = ResolveElementStyle(*badge, sheets, rootStyle);

    foldout->SetHeaderBadge("generated", "Generated LODs", Foldout::BadgeKind::Info);
    EXPECT_TRUE(badge->HasClass("foldout-badge-info"));
    EXPECT_FALSE(badge->HasClass("foldout-badge-success"));
    EXPECT_FALSE(badge->HasClass("foldout-badge-warning"));
    const ResolvedStyle infoStyle = ResolveElementStyle(*badge, sheets, rootStyle);
    EXPECT_NE(infoStyle.Visual.BackgroundColor, neutralStyle.Visual.BackgroundColor);
    EXPECT_NE(infoStyle.Visual.Color, neutralStyle.Visual.Color);

    foldout->SetHeaderBadge("authored", "Artist LODs", Foldout::BadgeKind::Success);
    EXPECT_FALSE(badge->HasClass("foldout-badge-info"));
    EXPECT_TRUE(badge->HasClass("foldout-badge-success"));
    EXPECT_FALSE(badge->HasClass("foldout-badge-warning"));
    const ResolvedStyle successStyle = ResolveElementStyle(*badge, sheets, rootStyle);
    EXPECT_NE(successStyle.Visual.BackgroundColor, neutralStyle.Visual.BackgroundColor);
    EXPECT_NE(successStyle.Visual.BackgroundColor, infoStyle.Visual.BackgroundColor);

    foldout->SetHeaderBadge("authored: LOD0 only", "Dropped levels", Foldout::BadgeKind::Warning);
    EXPECT_FALSE(badge->HasClass("foldout-badge-info"));
    EXPECT_FALSE(badge->HasClass("foldout-badge-success"));
    EXPECT_TRUE(badge->HasClass("foldout-badge-warning"));
    const ResolvedStyle warningStyle = ResolveElementStyle(*badge, sheets, rootStyle);
    EXPECT_NE(warningStyle.Visual.BackgroundColor, neutralStyle.Visual.BackgroundColor);
    EXPECT_NE(warningStyle.Visual.BackgroundColor, infoStyle.Visual.BackgroundColor);
    EXPECT_NE(warningStyle.Visual.BackgroundColor, successStyle.Visual.BackgroundColor);

    foldout->SetHeaderBadge("LOD0 only", "Neutral again", Foldout::BadgeKind::Neutral);
    EXPECT_FALSE(badge->HasClass("foldout-badge-info"));
    EXPECT_FALSE(badge->HasClass("foldout-badge-success"));
    EXPECT_FALSE(badge->HasClass("foldout-badge-warning"));
    const ResolvedStyle resetStyle = ResolveElementStyle(*badge, sheets, rootStyle);
    EXPECT_EQ(resetStyle.Visual.BackgroundColor, neutralStyle.Visual.BackgroundColor);
    EXPECT_EQ(resetStyle.Visual.Color, neutralStyle.Visual.Color);

    foldout->SetHeaderBadge("", "");
    EXPECT_TRUE(badge->HasClass("hidden"));
    EXPECT_FALSE(title->HasClass("foldout-title-badged"));
}

TEST(FoldoutTests, TitleTooltipAppliesToTitleLabelIndependently)
{
    Foldout foldout;
    const std::string fullName = "SM_Prop_Industrial_Generator_MainHousing_LODGroup";
    foldout.SetTitle(fullName);
    foldout.SetTitleTooltip(fullName);
    foldout.SetHeaderBadge("generated", "Generated LODs", Foldout::BadgeKind::Info);

    Label* title = FindHeaderChildByClass(foldout, "foldout-title");
    Label* badge = FindHeaderChildByClass(foldout, "foldout-badge");
    ASSERT_NE(title, nullptr);
    ASSERT_NE(badge, nullptr);

    EXPECT_EQ(title->GetTooltip(), fullName);
    EXPECT_EQ(badge->GetTooltip(), "Generated LODs");
    EXPECT_TRUE(foldout.GetHeader()->GetTooltip().empty());

    foldout.SetTitleTooltip("");
    EXPECT_TRUE(title->GetTooltip().empty());
}
