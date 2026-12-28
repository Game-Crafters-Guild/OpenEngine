// A row disabled through its control: the control and every element inside it take the disabled
// state, so a composite control (an enum field around its dropdown, an asset field) draws its own
// disabled look, and enabling the row again restores it.

#include <gtest/gtest.h>

#include "InspectorLayoutFixture.h"
#include "Inspectors/InspectorUIHelpers.h"

#include "UI/AssetField.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/EnumField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/Controls/Vector3Field.h"
#include "UI/UIElement.h"

#include <memory>

using GameEngine::DisplayMode;
using GameEngine::EnumEntry;
using GameEngine::UIElement;
using InspectorLayoutTesting::FindByClass;
using InspectorLayoutTesting::InspectorLayoutFixture;

namespace
{
enum class Mode
{
    First,
    Second,
};

constexpr EnumEntry<Mode> kModes[] = {
    {Mode::First, "First"},
    {Mode::Second, "Second"},
};
} // namespace

TEST(InspectorDisabledRow, AnEnumRowDisabledThroughItsControlDrawsTheDisabledDropdown)
{
    auto root = std::make_unique<UIElement>();
    auto* field = GameEngine::InspectorUI::AddEnumRow(root.get(), "Mode", kModes, Mode::First);
    ASSERT_NE(field, nullptr);
    GameEngine::InspectorUI::DisableRowOfControl(field, "Read-only here");

    InspectorLayoutFixture fixture;
    fixture.ExtraSheets = {GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Dropdown.css"};
    if (!fixture.Build(std::move(root)))
        GTEST_SKIP() << fixture.Diagnostic;

    GameEngine::Dropdown* dropdown = field->GetDropdown();
    UIElement* chevron = FindByClass(dropdown, "dropdown-chevron");
    ASSERT_NE(chevron, nullptr);
    EXPECT_FALSE(dropdown->IsEnabled());
    EXPECT_EQ(chevron->GetResolvedStyle().Layout.DisplayMode, DisplayMode::None)
        << "a disabled dropdown drops its chevron (Dropdown.css)";

    GameEngine::InspectorUI::SetRowOfControlEnabled(field, true);
    fixture.Ui->Update(1.0f / 60.0f, true);
    EXPECT_TRUE(dropdown->IsEnabled());
    EXPECT_NE(chevron->GetResolvedStyle().Layout.DisplayMode, DisplayMode::None);
}

// A disabled row's dropdown shows its value in the color of the disabled text field beside it, so
// two read-only rows of one section read as one state.
TEST(InspectorDisabledRow, ADisabledRowsDropdownValueTakesTheDisabledTextFieldsColor)
{
    auto root = std::make_unique<UIElement>();
    GameEngine::Dropdown* dropdown =
        GameEngine::InspectorUI::AddDropdownRow(root.get(), "Status", {{"0", "Requested"}, {"1", "Complete"}}, 0);
    GameEngine::TextField* field = GameEngine::InspectorUI::AddTextRow(root.get(), "Tags", "forest, river");
    ASSERT_NE(dropdown, nullptr);
    ASSERT_NE(field, nullptr);
    GameEngine::InspectorUI::DisableRowOfControl(dropdown);
    GameEngine::InspectorUI::DisableRowOfControl(field);

    InspectorLayoutFixture fixture;
    fixture.ExtraSheets = {GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Dropdown.css"};
    if (!fixture.Build(std::move(root)))
        GTEST_SKIP() << fixture.Diagnostic;

    UIElement* value = FindByClass(dropdown, "dropdown-header-label");
    GameEngine::TextInput* text = nullptr;
    for (const auto& child : field->GetChildren())
        text = text ? text : dynamic_cast<GameEngine::TextInput*>(child.get());
    ASSERT_NE(value, nullptr);
    ASSERT_NE(text, nullptr);
    EXPECT_EQ(value->GetResolvedStyle().Visual.Color, text->GetResolvedStyle().Visual.Color)
        << "a disabled row's dropdown value and text field value differ (Dropdown.css, inspector.css)";
}

// Only a disabled row hands its dropdown the disabled text color: a dropdown disabled alone in an
// enabled row keeps the control's own dim color.
TEST(InspectorDisabledRow, ADropdownDisabledInAnEnabledRowKeepsItsOwnDimColor)
{
    auto root = std::make_unique<UIElement>();
    GameEngine::Dropdown* dropdown =
        GameEngine::InspectorUI::AddDropdownRow(root.get(), "Status", {{"0", "Requested"}, {"1", "Complete"}}, 0);
    GameEngine::TextField* field = GameEngine::InspectorUI::AddTextRow(root.get(), "Tags", "forest, river");
    ASSERT_NE(dropdown, nullptr);
    ASSERT_NE(field, nullptr);
    dropdown->SetEnabled(false);
    GameEngine::InspectorUI::DisableRowOfControl(field);

    InspectorLayoutFixture fixture;
    fixture.ExtraSheets = {GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Dropdown.css"};
    if (!fixture.Build(std::move(root)))
        GTEST_SKIP() << fixture.Diagnostic;

    UIElement* value = FindByClass(dropdown, "dropdown-header-label");
    GameEngine::TextInput* text = nullptr;
    for (const auto& child : field->GetChildren())
        text = text ? text : dynamic_cast<GameEngine::TextInput*>(child.get());
    ASSERT_NE(value, nullptr);
    ASSERT_NE(text, nullptr);
    EXPECT_NE(value->GetResolvedStyle().Visual.Color, text->GetResolvedStyle().Visual.Color)
        << "a dropdown in an enabled row takes the disabled row's color (inspector.css)";
}

// A Transform row that a component drives draws as a disabled field: its value boxes lose their box, its value and
// label take the disabled row's text color, and an axis letter does not light under the pointer.
TEST(InspectorDisabledRow, ADisabledTransformRowDrawsAsADisabledFieldAndItsAxisLetterDoesNotLight)
{
    auto root = std::make_unique<UIElement>();
    root->AddClass("inspector-section");
    root->AddClass("inspector-section-transform");
    auto row = std::make_unique<UIElement>();
    row->AddClass("inspector-transform-trs-row");
    auto label = std::make_unique<GameEngine::Label>();
    label->AddClass("inspector-field-label");
    label->SetText("Local Position");
    auto vector = std::make_unique<GameEngine::Vector3Field>();
    vector->AddClass("inspector-vector3");
    UIElement* labelPtr = label.get();
    UIElement* vectorPtr = vector.get();
    UIElement* rowPtr = row.get();
    row->AddChild(std::move(label));
    row->AddChild(std::move(vector));
    root->AddChild(std::move(row));
    GameEngine::TextField* reference = GameEngine::InspectorUI::AddTextRow(root.get(), "Tags", "forest, river");
    ASSERT_NE(reference, nullptr);
    GameEngine::InspectorUI::DisableRowOfControl(reference);
    GameEngine::InspectorUI::DisableRow(rowPtr, "Driven");

    InspectorLayoutFixture fixture;
    fixture.ExtraSheets = {GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/FloatField.css"};
    if (!fixture.Build(std::move(root)))
        GTEST_SKIP() << fixture.Diagnostic;

    GameEngine::TextInput* text = nullptr;
    for (const auto& child : reference->GetChildren())
        text = text ? text : dynamic_cast<GameEngine::TextInput*>(child.get());
    UIElement* input = FindByClass(vectorPtr, "float-field-input");
    UIElement* axis = FindByClass(vectorPtr, "vector3-label-x");
    ASSERT_NE(text, nullptr);
    ASSERT_NE(input, nullptr);
    ASSERT_NE(axis, nullptr);
    const uint32_t disabledText = text->GetResolvedStyle().Visual.Color;
    EXPECT_EQ(input->GetResolvedStyle().Visual.Color, disabledText) << "a driven value reads as editable";
    EXPECT_EQ(labelPtr->GetResolvedStyle().Visual.Color, disabledText) << "a driven row's label reads as editable";
    EXPECT_EQ(input->GetResolvedStyle().Visual.BackgroundColor >> 24, 0u) << "a driven value keeps its box (ARGB)";

    const uint32_t restingAxis = axis->GetResolvedStyle().Visual.Color;
    fixture.Ui->OnMouseMove(axis->GetLayoutX() + axis->GetLayoutWidth() * 0.5f,
                            axis->GetLayoutY() + axis->GetLayoutHeight() * 0.5f);
    fixture.Ui->Update(1.0f / 60.0f, true);
    ASSERT_EQ(fixture.Ui->GetHoveredElement(), axis) << "premise: the pointer rests on the axis letter";
    EXPECT_EQ(axis->GetResolvedStyle().Visual.Color, restingAxis) << "a driven axis letter lights under the pointer";
}

// An asset field in a disabled row draws as the disabled dropdown does: dim text and no picker
// button. Its empty text names what an empty value draws.
TEST(InspectorDisabledRow, AnAssetRowDisabledDrawsDimTextAndNoPicker)
{
    auto root = std::make_unique<UIElement>();
    GameEngine::AssetField* field = GameEngine::InspectorUI::AddAssetFieldRow(
        root.get(), "Material", GameEngine::GUID::Null(), {GameEngine::AssetType::Material}, nullptr, {});
    ASSERT_NE(field, nullptr);
    field->SetEmptyText("The road's material");

    InspectorLayoutFixture fixture;
    fixture.ExtraSheets = {"Assets/UI/controls/AssetField.css"};
    if (!fixture.Build(std::move(root)))
        GTEST_SKIP() << fixture.Diagnostic;

    auto* name = dynamic_cast<GameEngine::Label*>(FindByClass(field, "asset-field-name"));
    UIElement* picker = FindByClass(field, "asset-field-pick");
    ASSERT_NE(name, nullptr);
    ASSERT_NE(picker, nullptr);
    EXPECT_EQ(name->GetText(), "The road's material");
    const uint32_t enabledColor = name->GetResolvedStyle().Visual.Color;
    EXPECT_NE(picker->GetResolvedStyle().Layout.DisplayMode, DisplayMode::None);

    GameEngine::InspectorUI::DisableRowOfControl(field, "Read-only here");
    fixture.Ui->Update(1.0f / 60.0f, true);
    EXPECT_EQ(picker->GetResolvedStyle().Layout.DisplayMode, DisplayMode::None)
        << "a disabled asset field drops its picker button (AssetField.css)";
    EXPECT_NE(name->GetResolvedStyle().Visual.Color, enabledColor);
}
