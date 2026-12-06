// The wide inspector button that opens a picker under itself (Add Effect, Add Post FX, Add Rule):
// its width and place in the column, one picker per button, and a picker that opens again after
// Escape. The control's sheet is loaded as the editor loads it.
//
// BOUNDARY: a headless UI manager lays the tree out and dispatches the clicks; no frame renders.
#include <gtest/gtest.h>

#include "InspectorLayoutFixture.h"
#include "UI/Controls/InspectorPickerButton.h"
#include "UI/Controls/SearchDialog.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"

#include <memory>
#include <string>
#include <vector>

using GameEngine::ISearchProvider;
using GameEngine::SearchDialog;
using GameEngine::SearchResultItem;
using GameEngine::UIElement;
using GameEngine::EditorUI::InspectorPickerButton;
using InspectorLayoutTesting::InspectorLayoutFixture;

namespace
{

constexpr const char* kSheet = "Assets/UI/controls/InspectorPickerButton/InspectorPickerButton.css";

struct OneRowProvider final : ISearchProvider
{
    void BeginSearch(const std::string&, ResultSink sink) override
    {
        SearchResultItem item;
        item.Id = 1;
        item.Label = "Row";
        sink({item}, true);
    }
    void CancelSearch() override {}
};

std::vector<SearchDialog*> OpenPickers(UIElement* root)
{
    std::vector<SearchDialog*> pickers;
    for (const auto& child : root->GetChildren())
        if (auto* dialog = dynamic_cast<SearchDialog*>(child.get()); dialog && dialog->IsOpen())
            pickers.push_back(dialog);
    return pickers;
}

// A column of `widthPx` holding one picker button with `makeProvider`.
struct PickerColumn
{
    InspectorLayoutFixture Fixture;
    InspectorPickerButton* Button = nullptr;
    UIElement* Column = nullptr;

    bool Build(float widthPx, InspectorPickerButton::ProviderFactory makeProvider)
    {
        auto column = std::make_unique<UIElement>();
        column->Style().Set(GameEngine::Style::Width, GameEngine::StyleLength::Px(widthPx));
        auto button = std::make_unique<InspectorPickerButton>("Add Effect", "Add an effect.", std::move(makeProvider),
                                                              [](const SearchResultItem&, UIElement&) {});
        Button = button.get();
        Column = column.get();
        column->AddChild(std::move(button));
        Fixture.ExtraSheets = {kSheet};
        return Fixture.Build(std::move(column));
    }
};

std::shared_ptr<ISearchProvider> MakeOneRowProvider()
{
    return std::make_shared<OneRowProvider>();
}

} // namespace

// The button is 360 px wide and centered in a wide column, and no wider than a narrow column.
TEST(InspectorPickerButton, IsWideAndCenteredAndFitsANarrowColumn)
{
    PickerColumn wide;
    if (!wide.Build(800.0f, MakeOneRowProvider))
        GTEST_SKIP() << wide.Fixture.Diagnostic;
    EXPECT_FLOAT_EQ(wide.Button->GetLayoutWidth(), 360.0f);
    EXPECT_FLOAT_EQ(wide.Button->GetLayoutX() + wide.Button->GetLayoutWidth() * 0.5f, 400.0f) << "not centered";

    PickerColumn narrow;
    if (!narrow.Build(200.0f, MakeOneRowProvider))
        GTEST_SKIP() << narrow.Fixture.Diagnostic;
    EXPECT_LE(narrow.Button->GetLayoutWidth(), 200.0f) << "the button is wider than its column";
}

// A second click keeps the one open picker; Escape closes it, and the next click opens it again.
TEST(InspectorPickerButton, OpensOnePickerAndOpensAgainAfterEscape)
{
    PickerColumn column;
    if (!column.Build(800.0f, MakeOneRowProvider))
        GTEST_SKIP() << column.Fixture.Diagnostic;
    UIElement* window = column.Fixture.Ui->GetRootElement();

    column.Button->TriggerClick();
    column.Button->TriggerClick();
    ASSERT_EQ(OpenPickers(window).size(), 1u) << "a click does not open exactly one picker";

    EXPECT_TRUE(column.Fixture.Ui->DismissTopmostPopup()) << "Escape does not reach the picker";
    EXPECT_TRUE(OpenPickers(window).empty());

    column.Button->TriggerClick();
    EXPECT_EQ(OpenPickers(window).size(), 1u) << "the picker does not open again after Escape";
}

// A provider factory that returns no provider keeps the picker shut: the target is gone.
TEST(InspectorPickerButton, ANullProviderKeepsThePickerShut)
{
    PickerColumn column;
    if (!column.Build(800.0f, [] { return std::shared_ptr<ISearchProvider>{}; }))
        GTEST_SKIP() << column.Fixture.Diagnostic;

    column.Button->TriggerClick();
    EXPECT_TRUE(OpenPickers(column.Fixture.Ui->GetRootElement()).empty());
}
