// An open Dropdown or MaskField inside the Inspector's ScrollView must not inherit the Inspector's
// `.inspector-scroll-content` padding onto its own popup `.scroll-content`, and a MaskField option list
// must not show a horizontal scrollbar for long option labels.

#include <gtest/gtest.h>

#include "InspectorLayoutFixture.h"
#include "Inspectors/InspectorUIHelpers.h"

#include "UI/Controls/Dropdown.h"
#include "UI/Controls/MaskField.h"
#include "UI/Controls/ScrollView.h"
#include "UI/Controls/Scrollbar.h"
#include "UI/Internal/DropdownAccess.h"
#include "UI/Internal/MaskFieldAccess.h"
#include "UI/UIElement.h"

#include <memory>
#include <string>
#include <vector>

using GameEngine::Dropdown;
using GameEngine::DropdownAccess;
using GameEngine::MaskField;
using GameEngine::MaskFieldAccess;
using GameEngine::MaskOption;
using GameEngine::Scrollbar;
using GameEngine::ScrollView;
using GameEngine::UIElement;
using InspectorLayoutTesting::InspectorLayoutFixture;

TEST(InspectorDropdownPopupLayout, ADropdownInsideInspectorScrollViewInheritsNoContentPadding)
{
    auto panel = std::make_unique<UIElement>();
    panel->AddClass("inspector-panel");
    panel->AddClass("search-bars-at-top");

    auto inspectorScrollOwned = std::make_unique<ScrollView>();
    ScrollView* inspectorScroll = inspectorScrollOwned.get();
    inspectorScroll->AddClass("inspector-scrollview");
    inspectorScroll->GetViewport()->AddClass("inspector-scroll-content");
    inspectorScroll->GetHorizontalScrollbar()->AddClass("inspector-scroll-horizontal-bar");

    Dropdown* dropdown = GameEngine::InspectorUI::AddDropdownRow(
        inspectorScroll->GetViewport(), "Sensor Format",
        {{"0", "Custom"}, {"1", "Standard 8 mm"}, {"2", "Full Frame 35 mm"}}, 0);
    ASSERT_NE(dropdown, nullptr);
    panel->AddChild(std::move(inspectorScrollOwned));

    InspectorLayoutFixture fixture;
    fixture.ExtraSheets = {
        "Assets/UI/theme/widgets.css",
        "Assets/UI/theme/views.css",
        GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Dropdown.css",
    };
    if (!fixture.Build(std::move(panel)))
        GTEST_SKIP() << fixture.Diagnostic;

    dropdown->OpenMenuUi();
    for (int frame = 0; frame < 6; ++frame)
        fixture.Ui->Update(1.0f / 60.0f, /*interactive=*/true);

    ASSERT_TRUE(dropdown->IsMenuOpen());

    const auto& inspectorContentPad = inspectorScroll->GetViewport()->GetResolvedStyle().Layout.Padding;
    EXPECT_FLOAT_EQ(inspectorContentPad.Top, 4.0f);
    EXPECT_FLOAT_EQ(inspectorContentPad.Left, 8.0f);
    EXPECT_FLOAT_EQ(inspectorContentPad.Right, 8.0f);
    EXPECT_FLOAT_EQ(inspectorContentPad.Bottom, 8.0f);
    EXPECT_EQ(inspectorScroll->GetHorizontalScrollbar()->GetResolvedStyle().Layout.DisplayMode,
              GameEngine::DisplayMode::None);

    ScrollView* popupScroll = DropdownAccess::ItemsScrollView(*dropdown);
    ASSERT_NE(popupScroll, nullptr);
    ASSERT_NE(popupScroll->GetViewport(), nullptr);
    const auto& popupContentPad = popupScroll->GetViewport()->GetResolvedStyle().Layout.Padding;
    EXPECT_FLOAT_EQ(popupContentPad.Top, 0.0f) << "popup scroll-content inherited Inspector padding-top";
    EXPECT_FLOAT_EQ(popupContentPad.Right, 0.0f) << "popup scroll-content inherited Inspector padding-right";
    EXPECT_FLOAT_EQ(popupContentPad.Bottom, 0.0f) << "popup scroll-content inherited Inspector padding-bottom";
    EXPECT_FLOAT_EQ(popupContentPad.Left, 0.0f) << "popup scroll-content inherited Inspector padding-left";
}

TEST(InspectorDropdownPopupLayout, AMaskFieldInsideInspectorScrollViewHasNoHorizontalScrollbarOrPadding)
{
    auto panel = std::make_unique<UIElement>();
    panel->AddClass("inspector-panel");
    panel->AddClass("search-bars-at-top");

    auto inspectorScrollOwned = std::make_unique<ScrollView>();
    ScrollView* inspectorScroll = inspectorScrollOwned.get();
    inspectorScroll->AddClass("inspector-scrollview");
    inspectorScroll->GetViewport()->AddClass("inspector-scroll-content");
    inspectorScroll->GetHorizontalScrollbar()->AddClass("inspector-scroll-horizontal-bar");

    const std::vector<MaskOption> options = {
        {1u << 0, "Default"},
        {1u << 1, std::string(180, 'W')},
        {1u << 2, "Shadows"},
    };
    MaskField* field = GameEngine::InspectorUI::AddMaskRow(
        inspectorScroll->GetViewport(), "Render Layers", options, 1u);
    ASSERT_NE(field, nullptr);
    panel->AddChild(std::move(inspectorScrollOwned));

    InspectorLayoutFixture fixture;
    fixture.ViewportW = 360;
    fixture.ViewportH = 400;
    fixture.ExtraSheets = {
        "Assets/UI/theme/widgets.css",
        "Assets/UI/theme/views.css",
        GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Dropdown.css",
        GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/MaskField.css",
    };
    if (!fixture.Build(std::move(panel)))
        GTEST_SKIP() << fixture.Diagnostic;

    MaskFieldAccess::OpenPopup(*field);
    for (int frame = 0; frame < 6; ++frame)
        fixture.Ui->Update(1.0f / 60.0f, /*interactive=*/true);

    ASSERT_TRUE(field->IsPopupOpen());

    ScrollView* optionList = MaskFieldAccess::OptionList(*field);
    ASSERT_NE(optionList, nullptr);
    ASSERT_NE(optionList->GetViewport(), nullptr);
    const auto& optionContentPad = optionList->GetViewport()->GetResolvedStyle().Layout.Padding;
    EXPECT_FLOAT_EQ(optionContentPad.Top, 0.0f) << "MaskField option list inherited Inspector padding-top";
    EXPECT_FLOAT_EQ(optionContentPad.Right, 0.0f) << "MaskField option list inherited Inspector padding-right";
    EXPECT_FLOAT_EQ(optionContentPad.Bottom, 0.0f) << "MaskField option list inherited Inspector padding-bottom";
    EXPECT_FLOAT_EQ(optionContentPad.Left, 0.0f) << "MaskField option list inherited Inspector padding-left";

    const auto* horizontalBar = dynamic_cast<const Scrollbar*>(optionList->GetHorizontalScrollbar());
    ASSERT_NE(horizontalBar, nullptr);
    const auto& optionListStyle = optionList->GetResolvedStyle();
    EXPECT_EQ(optionListStyle.Layout.OverflowX, GameEngine::Overflow::Hidden)
        << "MaskField option list must disable horizontal overflow";
    EXPECT_EQ(optionListStyle.GetCustomNumber(GameEngine::HashStringId("--ui_scrollview_measure_horizontal")),
              std::optional<float>(0.0f))
        << "MaskField option list must disable horizontal label measurement";
    EXPECT_TRUE(horizontalBar->IsHidden())
        << "MaskField option list showed a horizontal scrollbar for a long option label";
    EXPECT_LE(optionList->GetContentWidth(), optionList->GetViewportWidth() + 0.5f)
        << "MaskField option list measured horizontal label overflow instead of eliding";
}
