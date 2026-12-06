// A panel search with a filter, laid out over the editor's own stylesheets. The filter dropdown is
// invisible while the search is at rest, so the hint keeps the room of a search without a filter;
// the search makes room for the dropdown while it shows it. The typed text ends where the hint ends.

#include <gtest/gtest.h>

#include "Input/KeyCodes.h"
#include "InspectorLayoutFixture.h"
#include "UI/Controls/TextField.h"
#include "UI/PanelSearchBar.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"

#include <memory>
#include <string>

using GameEngine::UIElement;
using InspectorLayoutTesting::FindByClass;
using InspectorLayoutTesting::InspectorLayoutFixture;

namespace
{

constexpr char kFilterFieldId[] = "search-with-filter-field";
constexpr char kPlainFieldId[] = "search-without-filter-field";
// A narrow pane, where 20px of the field is a third of its hint.
constexpr float kPaneWidthPx = 160.0f;
constexpr float kPaneHeightPx = 40.0f;
// The filter dropdown's room beside the clear action (theme/widgets.css, .has-search-filter).
constexpr float kFilterRoomPx = 20.0f;
constexpr float kTolerancePx = 0.01f;
constexpr int kSettleFrames = 3;
constexpr float kFrameSeconds = 1.0f / 60.0f;

std::unique_ptr<UIElement> MakePane(GameEngine::PanelSearchBarBuilt built)
{
    auto pane = std::make_unique<UIElement>();
    pane->Style().Set(GameEngine::Style::Width, GameEngine::StyleLength::Px(kPaneWidthPx));
    pane->Style().Set(GameEngine::Style::Height, GameEngine::StyleLength::Px(kPaneHeightPx));
    pane->AddChild(std::move(built.Root));
    return pane;
}

// Two panes side by side: one search with a filter, as the Hierarchy builds it, and one without.
struct TwoSearches
{
    InspectorLayoutFixture Fixture;
    GameEngine::TextField* FilterField = nullptr;
    GameEngine::TextField* PlainField = nullptr;

    bool Build()
    {
        GameEngine::PanelSearchBarBuilt withFilter =
            GameEngine::BuildPanelSearchBar(kFilterFieldId, {}, {}, {{"all", "All fields"}, {"name", "Name"}});
        GameEngine::PanelSearchBarBuilt withoutFilter = GameEngine::BuildPanelSearchBar(kPlainFieldId);
        FilterField = withFilter.FieldPtr;
        PlainField = withoutFilter.FieldPtr;
        auto row = std::make_unique<UIElement>();
        row->Style().Set(GameEngine::Style::FlexDir, GameEngine::FlexDirection::Row);
        row->AddChild(MakePane(std::move(withFilter)));
        row->AddChild(MakePane(std::move(withoutFilter)));
        Fixture.ExtraSheets = {"Assets/UI/theme/views.css", "Assets/UI/theme/widgets.css",
                               std::string(GE_UI_MODULE_SOURCE_DIR) +
                                   "/Assets/UI/controls/FieldPlaceholder/FieldPlaceholder.css"};
        return Fixture.Build(std::move(row));
    }

    void Settle()
    {
        for (int i = 0; i < kSettleFrames; ++i)
            Fixture.Ui->Update(kFrameSeconds, /*interactive=*/true);
    }
};

// The room right of the hint, inside the field: the space the field keeps for its trailing actions.
float RoomRightOfHint(GameEngine::TextField& field)
{
    const UIElement* hint = FindByClass(&field, "field-placeholder");
    EXPECT_NE(hint, nullptr) << "the search shows no hint";
    if (!hint)
        return 0.0f;
    EXPECT_GT(hint->GetLayoutWidth(), 0.0f) << "the hint did not lay out; this test is vacuous";
    return field.GetWindowRect().Right() - hint->GetWindowRect().Right();
}

// The room right of the typed text, inside the field: the field's end padding.
float RoomRightOfText(const GameEngine::TextField& field)
{
    return field.GetLayoutPadding().Right;
}

} // namespace

TEST(PanelSearchBarLayout, AtRestTheHintOfASearchWithAFilterKeepsTheRoomOfASearchWithout)
{
    TwoSearches searches;
    if (!searches.Build())
    {
        if (searches.Fixture.Diagnostic == "no Vulkan device")
            GTEST_SKIP() << searches.Fixture.Diagnostic;
        FAIL() << searches.Fixture.Diagnostic;
    }
    ASSERT_NE(searches.FilterField, nullptr);
    ASSERT_NE(searches.PlainField, nullptr);

    EXPECT_NEAR(RoomRightOfHint(*searches.FilterField), RoomRightOfHint(*searches.PlainField), kTolerancePx)
        << "the hint gives up room to a filter dropdown that does not show";
    EXPECT_NEAR(RoomRightOfText(*searches.FilterField), RoomRightOfHint(*searches.FilterField), kTolerancePx)
        << "the typed text does not end where the hint ends";
}

TEST(PanelSearchBarLayout, AFocusedSearchMakesRoomForItsFilter)
{
    TwoSearches searches;
    if (!searches.Build())
    {
        if (searches.Fixture.Diagnostic == "no Vulkan device")
            GTEST_SKIP() << searches.Fixture.Diagnostic;
        FAIL() << searches.Fixture.Diagnostic;
    }
    ASSERT_NE(searches.FilterField, nullptr);
    const float roomAtRest = RoomRightOfHint(*searches.FilterField);

    searches.Fixture.Ui->SetFocusById(kFilterFieldId);
    searches.Settle();
    ASSERT_TRUE(searches.FilterField->GetParent()->HasClass("active")) << "the focus did not reach the search";
    const UIElement* filter = FindByClass(searches.FilterField->GetParent(), "search-field-with-filter-dropdown");
    ASSERT_NE(filter, nullptr);
    EXPECT_EQ(filter->GetResolvedStyle().Visual.LocalOpacity, 1.0f) << "the focused search does not show its filter";

    EXPECT_NEAR(RoomRightOfHint(*searches.FilterField), roomAtRest + kFilterRoomPx, kTolerancePx)
        << "the hint runs under the filter dropdown";
    EXPECT_NEAR(RoomRightOfText(*searches.FilterField), roomAtRest + kFilterRoomPx, kTolerancePx)
        << "the typed text runs under the filter dropdown";
}

// A letter typed and deleted while focused: the search drops its active state with its query, but
// the focus stays inside and the filter still shows, so the hint and the text keep the filter's room.
TEST(PanelSearchBarLayout, AQueryDeletedWhileFocusedKeepsTheRoomForTheFilter)
{
    TwoSearches searches;
    if (!searches.Build())
    {
        if (searches.Fixture.Diagnostic == "no Vulkan device")
            GTEST_SKIP() << searches.Fixture.Diagnostic;
        FAIL() << searches.Fixture.Diagnostic;
    }
    ASSERT_NE(searches.FilterField, nullptr);
    const float roomAtRest = RoomRightOfHint(*searches.FilterField);

    searches.Fixture.Ui->SetFocusById(kFilterFieldId);
    searches.Settle();
    ASSERT_TRUE(searches.FilterField->OnChar('C'));
    ASSERT_TRUE(searches.FilterField->OnKey(GameEngine::Input::kKeyCode_Backspace, 0, nullptr));
    searches.Settle();
    ASSERT_EQ(searches.FilterField->GetValue(), "");
    ASSERT_FALSE(searches.FilterField->GetParent()->HasClass("active"))
        << "the search kept its active state, so this test proves no more than the focused one";
    const UIElement* filter = FindByClass(searches.FilterField->GetParent(), "search-field-with-filter-dropdown");
    ASSERT_NE(filter, nullptr);
    EXPECT_EQ(filter->GetResolvedStyle().Visual.LocalOpacity, 1.0f) << "the focused search does not show its filter";

    EXPECT_NEAR(RoomRightOfHint(*searches.FilterField), roomAtRest + kFilterRoomPx, kTolerancePx)
        << "the hint runs under the filter dropdown";
    EXPECT_NEAR(RoomRightOfText(*searches.FilterField), roomAtRest + kFilterRoomPx, kTolerancePx)
        << "the typed text runs under the filter dropdown";
}
