// The Add Component picker draws a component's icon by the inspector icon class that its registered
// traits name, or the generic glyph when it has none. A selected list row and a selected grid card
// draw that icon in their text color.

#include <gtest/gtest.h>

#include "Editor/Entities/EditorComponentTraits.h"
#include "InspectorLayoutFixture.h"
#include "Inspectors/ComponentIconClass.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/SearchDialog.h"
#include "UI/UIElement.h"

#include <memory>
#include <span>
#include <vector>

namespace
{
using GameEngine::ECS::ComponentTypeId;
namespace ed = GameEngine::Editor;

// Type ids no engine component has.
constexpr ComponentTypeId kWithTraits = 0xC1C0;
constexpr ComponentTypeId kWithoutTraits = 0xC1C1;

// The search dialog's root while it shows, as SearchDialog opens it.
std::unique_ptr<GameEngine::UIElement> MakeOpenSearchDialog()
{
    auto dialog = std::make_unique<GameEngine::UIElement>();
    dialog->AddClass("search-dialog");
    dialog->AddClass("open");
    return dialog;
}

// A result's icon element after BindSearchResultIcon binds a component's icon class to it.
std::unique_ptr<GameEngine::UIElement> MakeComponentIcon()
{
    auto icon = std::make_unique<GameEngine::UIElement>();
    icon->AddClass("search-result-icon");
    icon->AddClass("inspector-section-icon");
    icon->AddClass("inspector-section-icon-navigation-surface");
    return icon;
}
} // namespace

TEST(ComponentPickerIcon, IsTheRegisteredIconClassOrTheGenericGlyph)
{
    ed::EditorComponentTraits traits;
    traits.InspectorIconClass = "inspector-section-icon-navigation-surface";
    ed::EditorComponentTraitsRegistry::Get().Register(kWithTraits, std::move(traits));

    const GameEngine::SearchIcon registered =
        ed::ComponentPickerIcon(std::span<const ComponentTypeId>(&kWithTraits, 1), "Navigation");
    EXPECT_EQ(registered.CssClass, "inspector-section-icon-navigation-surface");
    EXPECT_FALSE(registered.HasImage()) << "an image path would draw over the class's icon";

    const GameEngine::SearchIcon generic =
        ed::ComponentPickerIcon(std::span<const ComponentTypeId>(&kWithoutTraits, 1), "Navigation");
    EXPECT_EQ(generic.CssClass, "inspector-section-icon-default");
    EXPECT_FALSE(generic.HasImage());
}

// On the selected row of a search dialog a component icon is drawn in the row's text color: the
// resting icon tint does not read on the selection's accent background. Unselected rows keep the
// resting tint. The rows are built as SearchDialog builds them, over the editor's sheets.
TEST(ComponentPickerIcon, TheSelectedRowDrawsItsIconInTheTextColor)
{
    using GameEngine::Label;
    using GameEngine::UIElement;
    auto root = std::make_unique<UIElement>();
    auto dialog = MakeOpenSearchDialog();
    std::vector<UIElement*> icons;
    std::vector<Label*> labels;
    for (const bool selected : {true, false})
    {
        auto row = std::make_unique<UIElement>();
        row->AddClass("search-result-row");
        if (selected)
            row->AddClass("selected");
        auto icon = MakeComponentIcon();
        icons.push_back(icon.get());
        auto label = std::make_unique<Label>();
        label->AddClass("search-result-label");
        label->SetText("Navigation Surface");
        labels.push_back(label.get());
        row->AddChild(std::move(icon));
        row->AddChild(std::move(label));
        dialog->AddChild(std::move(row));
    }
    root->AddChild(std::move(dialog));

    InspectorLayoutTesting::InspectorLayoutFixture fixture;
    fixture.ExtraSheets = {GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/SearchDialog.css"};
    if (!fixture.Build(std::move(root)))
        GTEST_SKIP() << fixture.Diagnostic;

    const uint32_t selectedText = labels[0]->GetResolvedStyle().Visual.Color;
    const uint32_t restingTint = icons[1]->GetResolvedStyle().Visual.BackgroundImage.Tint;
    ASSERT_NE(restingTint, selectedText) << "the resting tint is the text color; this test is vacuous";
    EXPECT_EQ(icons[0]->GetResolvedStyle().Visual.BackgroundImage.Tint, selectedText)
        << "the selected row's icon keeps the resting tint on the selection color";
}

// On the selected card of a search dialog's grid, a component icon is drawn in the card's text color;
// unselected cards keep the resting tint. The cards are built as GridView pools them and SearchDialog
// binds them, over the editor's sheets.
TEST(ComponentPickerIcon, TheSelectedGridCardDrawsItsIconInTheTextColor)
{
    using GameEngine::Label;
    using GameEngine::UIElement;
    auto root = std::make_unique<UIElement>();
    auto dialog = MakeOpenSearchDialog();
    auto grid = std::make_unique<UIElement>();
    grid->AddClass("search-dialog-grid-results");
    grid->AddClass("active");
    std::vector<UIElement*> icons;
    std::vector<Label*> labels;
    for (const bool selected : {true, false})
    {
        auto card = std::make_unique<UIElement>();
        card->AddClass("grid-cell");
        card->AddClass("search-result-grid-card");
        if (selected)
            card->AddClass("selected");
        auto icon = MakeComponentIcon();
        icon->AddClass("thumb");
        icon->AddClass("search-result-grid-thumbnail");
        icons.push_back(icon.get());
        auto label = std::make_unique<Label>();
        label->AddClass("grid-title");
        label->AddClass("search-result-grid-label");
        label->SetText("Navigation Surface");
        labels.push_back(label.get());
        card->AddChild(std::move(icon));
        card->AddChild(std::move(label));
        grid->AddChild(std::move(card));
    }
    dialog->AddChild(std::move(grid));
    root->AddChild(std::move(dialog));

    InspectorLayoutTesting::InspectorLayoutFixture fixture;
    fixture.ExtraSheets = {"Assets/UI/theme/views.css", GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/SearchDialog.css"};
    if (!fixture.Build(std::move(root)))
        GTEST_SKIP() << fixture.Diagnostic;

    const uint32_t selectedText = labels[0]->GetResolvedStyle().Visual.Color;
    const uint32_t restingTint = icons[1]->GetResolvedStyle().Visual.BackgroundImage.Tint;
    ASSERT_NE(restingTint, selectedText) << "the resting tint is the text color; this test is vacuous";
    EXPECT_EQ(icons[0]->GetResolvedStyle().Visual.BackgroundImage.Tint, selectedText)
        << "the selected card's icon keeps the resting tint on the selection color";
}
