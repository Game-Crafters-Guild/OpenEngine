// The two columns of an Inspector property row over the editor's theme: below the step (about 308 px) a control
// takes its own line under a whole label that hugs it; at and above it the label column takes 45% of the row. Wider
// row shapes stack at their own step; every control stays inside its column at every width.

#include <gtest/gtest.h>

#include "Assets/AudioAsset.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Terrain/TerrainGrass.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "InspectorLayoutFixture.h"
#include "InspectorRegistry.h"
#include "Inspectors/AudioInspector.h"
#include "Inspectors/InspectorColorSwatchRow.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Inspectors/LightInspector.h"
#include "Inspectors/MeshRendererInspector.h"
#include "Inspectors/Physics/PhysicsBodyInspector.h"
#include "Inspectors/Physics/PhysicsColliderInspector.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "Scripting/ScriptsConfig.h"
#include "Terrain/TerrainInspector.h"
#include "UI/InspectorSection.h"
#include "UIElementSearch.h"

#include "UI/AssetField.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Foldout.h"
#include "UI/Controls/IntField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Slider.h"
#include "UI/Controls/Toggle.h"
#include "UI/ResolvedStyle.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include "Input/KeyCodes.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;
using InspectorLayoutTesting::FindByClass;
using InspectorLayoutTesting::InspectorLayoutFixture;

namespace
{

// Inspector widths in logical px: 20% of a 1280, 1440 and 1920 px window (the default layout), and a wide panel.
constexpr std::array<uint32_t, 4> kInspectorWidths{255, 287, 383, 600};
// The Inspector widths around the step: from a 238 px row (an Inspector of about 308.2 px) the value column keeps
// its 123 px minimum beside the label (inspector.css, --inspector-value-min-width).
constexpr uint32_t kStackedWidth = 308;
constexpr uint32_t kSideBySideWidth = 309;
constexpr uint32_t kWidestWidth = 600;
// In the editor a component section's row is 70 px narrower than its Inspector: the scroll content's padding, the
// scrollbar and the section body's padding. The fixture pads its panel so that its rows are as wide.
constexpr float kPanelPaddingLeftPx = 8.0f;
constexpr float kPanelPaddingRightPx = 26.0f;
constexpr float kRowInsetPx = 70.0f;
// The gap between a row's label column and its value column (inspector.css, .inspector-row).
constexpr float kColumnGapPx = 8.0f;
// The shortest track a slider row shows its slider with (inspector.css, .inspector-slider-with-value). The Sky's
// hour slider has a 100 px track where its row holds the time of day whole (--inspector-time-of-day-slider-min-width),
// and at least a plain slider's whole width of track in the narrowest default Inspector (255 px).
constexpr float kMinimumTrackPx = 40.0f;
constexpr float kTimeOfDayTrackPx = 100.0f;
constexpr float kNarrowestHourTrackPx = 54.0f;
constexpr float kTolerancePx = 0.5f;
// Two value columns are one column when their edges are this close.
constexpr float kSameColumnPx = 1.0f;
// A stacked label is at most this far over its control, and the next row starts at least this much further away.
constexpr float kStackedLabelGapPx = 2.0f;
constexpr float kRowsApartPx = 8.0f;
// The label column at the 1920 px window's default Inspector (383 px): 45% of its 313 px row.
constexpr float kLabelColumnAt383Px = 140.85f;
// Tab presses enough to pass every stop of the panel at least once.
constexpr int kTabPresses = 20;
constexpr int kKeyActionPress = 1;
// The toggle row labels of the label table (the Sun, the Main Camera, the Ground and a Material) and the Sun's PCSS
// row (LightInspector, under the PCSS filter); the longest is "PCSS Receiver Plane Bias".
constexpr std::array<const char*, 11> kToggleLabels{
    "Use Color Temperature", "Focus Range Debug", "Stop World Drawing", "Receive Shadows",
    "Casts Shadows",         "Cast Shadows",      "Texture Grass",      "Double Sided",
    "Perspective",           "Sea Level",         "PCSS Receiver Plane Bias"};
// The toggle rows that the Audio, Physics Body and Physics Collider inspectors build.
constexpr std::array<const char*, 7> kInspectorToggleLabels{
    "Loop Preview", "allowVirtualization", "Allow Sleep", "Start Awake", "Continuous CCD", "Trigger",
    "Override Material"};
// The longest label of the label table, longer than a stacked row at 255 px.
constexpr const char* kLongestLabel = "Light Blend Height Over The Blade Tip";

// A slider row whose value column holds more than a plain slider row, the width in px that its value column needs
// beside the label, and its slider's shortest track (inspector.css: the named parts of each shape).
struct SliderShape
{
    const char* Name = nullptr;
    UIElement* Row = nullptr;
    UIElement* SliderRow = nullptr;
    Slider* Slider = nullptr;
    UIElement* Number = nullptr;
    float ColumnMinimumPx = 0.0f;
    float TrackMinimumPx = kMinimumTrackPx;
};

struct ColumnRows
{
    UIElement* Panel = nullptr;
    UIElement* PlainRow = nullptr;
    FloatField* PlainNumber = nullptr;
    UIElement* DropdownRow = nullptr;
    InspectorDrag::SliderWithFloatValueRow FloatSlider;
    InspectorDrag::SliderWithIntValueRow IntSlider;
    InspectorUI::ColorSwatchRow Color;
    InspectorDrag::SliderWithFloatValueRow UnitSlider;
    // The Sky's time-of-day row shape: a toggle, then a slider row of a slider and a number box.
    UIElement* ToggleSliderRow = nullptr;
    UIElement* ToggleSliderInner = nullptr;
    Slider* ToggleRowSlider = nullptr;
    FloatField* ToggleRowNumber = nullptr;
    // Root Fade's shape: a value, then a slider row of a two-thumb slider and a value.
    UIElement* RangeRow = nullptr;
    UIElement* RangeInner = nullptr;
    Slider* RangeSlider = nullptr;
    Label* RangeEnd = nullptr;
    // Compound controls and a long value.
    InspectorUI::Vector3RowParts<Vector3Field> Vector;
    AssetField* Asset = nullptr;
    Label* LongValue = nullptr;
    // The rows of a render pipeline foldout outside a section (the Render Pipeline and Material inspectors).
    UIElement* PipelinePlainRow = nullptr;
    InspectorDrag::SliderWithFloatValueRow PipelineSlider;
};

// The Sky's time-of-day row shape (SkyEnvironmentInspector): the toggle and a nested slider row in one value column.
void AddToggleSliderRow(UIElement* body, ColumnRows& rows)
{
    rows.ToggleSliderRow = InspectorUI::AddRow(body);
    InspectorUI::AddLabel(rows.ToggleSliderRow, "Time of Day");
    UIElement* field = InspectorUI::AddFieldContainer(rows.ToggleSliderRow);
    field->AddClass("inspector-slider-with-value");
    field->AddClass("inspector-toggle-slider-field");
    InspectorUI::AddToggle(field, false);
    rows.ToggleSliderInner = InspectorDrag::AddNestedSliderRow(field);
    rows.ToggleRowSlider = InspectorDrag::AddSliderRowSlider(rows.ToggleSliderInner, 12.0f, 0.0f, 24.0f, 0.0f, true);
    rows.ToggleRowNumber = InspectorDrag::AddSliderRowNumber(rows.ToggleSliderInner, 12.0f);
}

// Root Fade's shape (TerrainInspector): a value, then a nested slider row of a two-thumb slider and a value.
void AddRangeSliderRow(UIElement* body, ColumnRows& rows)
{
    rows.RangeRow = InspectorUI::AddRow(body);
    InspectorUI::AddLabel(rows.RangeRow, "Root Fade");
    UIElement* field = InspectorUI::AddFieldContainer(rows.RangeRow);
    field->AddClass("inspector-slider-with-value");
    field->AddClass("inspector-range-slider-field");
    InspectorUI::AddTextBlock(field, "0.10", "inspector-range-value");
    rows.RangeInner = InspectorDrag::AddNestedSliderRow(field);
    auto slider = std::make_unique<Slider>();
    rows.RangeSlider = slider.get();
    rows.RangeSlider->AddClass("property-slider");
    rows.RangeSlider->AddClass("inspector-slider-row-range");
    rows.RangeInner->AddChild(std::move(slider));
    rows.RangeEnd = InspectorUI::AddTextBlock(rows.RangeInner, "0.60", "inspector-range-value");
    rows.RangeEnd->AddClass("inspector-slider-row-trailing");
}

// An Inspector panel with one section that holds a plain number row, a dropdown, ranged float and int rows at their
// minimum, a color row, a slider row with a unit, the Sky's time-of-day row shape, Root Fade's shape, a vector row,
// an asset field and a readout with a long value; then a render pipeline foldout with a number row and a slider row.
std::unique_ptr<UIElement> BuildPanel(ColumnRows& rows)
{
    auto panel = std::make_unique<UIElement>();
    rows.Panel = panel.get();
    panel->AddClass("inspector-panel");
    panel->Style()
        .Set(Style::PaddingLeft, StyleLength::Px(kPanelPaddingLeftPx))
        .Set(Style::PaddingRight, StyleLength::Px(kPanelPaddingRightPx));
    auto section = std::make_unique<InspectorSection>("Rows");
    UIElement* body = section->GetContentRoot();

    rows.PlainRow = InspectorUI::AddRow(body);
    InspectorUI::AddLabel(rows.PlainRow, "Intensity");
    rows.PlainNumber = InspectorUI::AddFloat(InspectorUI::AddFieldContainer(rows.PlainRow), 1.5f);
    InspectorUI::AddDropdownRow(body, "Filter Quality", {{"hard", "Hard"}, {"pcss", "PCSS (Contact Hardening)"}}, 1);
    rows.DropdownRow = EditorTesting::FindLabelRow(*body, "Filter Quality");
    rows.FloatSlider = InspectorDrag::AddSliderWithFloatValueRow(body, "Strength", 0.0f, 0.0f, 1.0f);
    rows.IntSlider = InspectorDrag::AddSliderWithIntValueRow(body, "Steps", 1, 1, 8);
    rows.Color = InspectorUI::AddColorSwatchRow(body, "Color", nullptr, 0xFFFFFFFFu, "(1.00, 1.00, 1.00)");
    rows.UnitSlider = InspectorDrag::AddFloatSliderRow(
        body, "Height", 1.0f, 0.0f, 10.0f, [](float) {}, [](float) {}, nullptr, "m");
    AddToggleSliderRow(body, rows);
    AddRangeSliderRow(body, rows);
    rows.Vector = InspectorUI::AddVector3FieldRow(body, "Position", nullptr, "row-columns-position",
                                                  Rendering::Vector3(1.5f, 20.25f, -300.125f));
    rows.Asset = InspectorUI::AddAssetFieldRow(body, "Albedo", GUID{}, {AssetType::Texture}, nullptr, {});
    rows.LongValue = InspectorUI::AddReadoutRow(body, "Deformation Envelope", nullptr,
                                                "Not declared: no culling margin", nullptr);
    panel->AddChild(std::move(section));

    auto pipeline = std::make_unique<Foldout>();
    pipeline->SetTitle("Shadows");
    pipeline->AddClass("rp-foldout");
    pipeline->SetExpanded(true);
    UIElement* pipelineContent = pipeline->GetContentContainer();
    rows.PipelinePlainRow = InspectorUI::AddRow(pipelineContent);
    InspectorUI::AddLabel(rows.PipelinePlainRow, "Cascade Count");
    InspectorUI::AddFloat(InspectorUI::AddFieldContainer(rows.PipelinePlainRow), 4.0f);
    rows.PipelineSlider = InspectorDrag::AddSliderWithFloatValueRow(pipelineContent, "Split", 0.5f, 0.0f, 1.0f);
    panel->AddChild(std::move(pipeline));
    return panel;
}

// The editor's theme, the asset field's sheet that the field requests for its subtree, and the suffix's sheet that a
// number box with a unit requests.
void AddRowSheets(InspectorLayoutFixture& fixture)
{
    fixture.UseEditorTheme = true;
    fixture.ExtraSheets = {"Assets/UI/controls/AssetField.css",
                           GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/FieldSuffix/FieldSuffix.css"};
}

float Right(const UIElement& element)
{
    return element.GetLayoutX() + element.GetLayoutWidth();
}

float Bottom(const UIElement& element)
{
    return element.GetLayoutY() + element.GetLayoutHeight();
}

// The row's label cell, the label in it and its value column (the row's first .inspector-field child).
struct RowCells
{
    const UIElement* Label = nullptr;
    const UIElement* Text = nullptr;
    const UIElement* Value = nullptr;
};

RowCells CellsOf(UIElement& row)
{
    RowCells cells;
    for (const auto& child : row.GetChildren())
    {
        if (!cells.Label && child->HasClass("inspector-label-cell"))
            cells.Label = child.get();
        else if (!cells.Value && child->HasClass("inspector-field"))
            cells.Value = child.get();
    }
    if (cells.Label)
        for (const auto& child : cells.Label->GetChildren())
            if (child->HasClass("inspector-label"))
                cells.Text = child.get();
    return cells;
}

// The top of a row label's text: a label's padding is empty space.
float TextTop(const RowCells& cells)
{
    return cells.Text->GetLayoutY() + cells.Text->GetResolvedStyle().Layout.Padding.Top;
}

// The height of a label's text: its padding is empty space.
float TextHeight(const UIElement& label)
{
    const LayoutInputs& layout = label.GetResolvedStyle().Layout;
    return label.GetLayoutHeight() - layout.Padding.Top - layout.Padding.Bottom;
}

// The bottom of what a row shows: its value column, or its label's text when that is lower. A label's padding and a
// stacked row's padding are empty space.
float ContentBottom(UIElement& row)
{
    const RowCells cells = CellsOf(row);
    const float textBottom = Bottom(*cells.Text) - cells.Text->GetResolvedStyle().Layout.Padding.Bottom;
    return std::max(textBottom, Bottom(*cells.Value));
}

// The section's property rows whose value column has the plain minimum, by name. They take the two forms at one
// step. The vector row (Vector3Row) stacks by its own rule, so only its column is checked.
std::vector<std::pair<const char*, UIElement*>> PropertyRows(ColumnRows& rows)
{
    return {{"plain number", rows.PlainRow},
            {"dropdown", rows.DropdownRow},
            {"ranged float", rows.FloatSlider.Row},
            {"ranged int", rows.IntSlider.Row},
            {"color", rows.Color.Value ? rows.Color.Value->GetParent()->GetParent() : nullptr},
            {"asset field", rows.Asset ? rows.Asset->GetParent()->GetParent() : nullptr},
            {"long value", rows.LongValue ? rows.LongValue->GetParent()->GetParent() : nullptr}};
}

// The rows of the render pipeline foldout. Its content has its own padding, so its step is not the section's.
std::vector<std::pair<const char*, UIElement*>> PipelineRows(ColumnRows& rows)
{
    return {{"render pipeline number", rows.PipelinePlainRow}, {"render pipeline slider", rows.PipelineSlider.Row}};
}

// The slider row shapes, with the width that each one's value column needs beside the label: a plain slider row, one
// whose number box holds a unit, the Sky's time of day (its hour slider with 100 px of track) and Root Fade.
std::vector<SliderShape> SliderShapes(ColumnRows& rows)
{
    constexpr float kSlider = 54.0f;
    constexpr float kHourSlider = 114.0f;
    constexpr float kGap = 4.0f;
    constexpr float kNumberBox = 65.0f;
    constexpr float kSuffixedBox = 76.0f;
    constexpr float kToggle = 29.0f;
    constexpr float kRangeValue = 36.0f;
    constexpr float kRangeSlider = 72.0f;
    return {
        {"ranged float", rows.FloatSlider.Row, rows.FloatSlider.FieldContainer, rows.FloatSlider.Slider,
         rows.FloatSlider.ValueField, kSlider + kGap + kNumberBox},
        {"ranged int", rows.IntSlider.Row, rows.IntSlider.FieldContainer, rows.IntSlider.Slider,
         rows.IntSlider.ValueField, kSlider + kGap + kNumberBox},
        {"slider with a unit", rows.UnitSlider.Row, rows.UnitSlider.FieldContainer, rows.UnitSlider.Slider,
         rows.UnitSlider.ValueField, kSlider + kGap + kSuffixedBox},
        {"time of day", rows.ToggleSliderRow, rows.ToggleSliderInner, rows.ToggleRowSlider, rows.ToggleRowNumber,
         kToggle + kGap + kHourSlider + kGap + kNumberBox, kTimeOfDayTrackPx},
        {"two-thumb slider", rows.RangeRow, rows.RangeInner, rows.RangeSlider, rows.RangeEnd,
         kRangeValue + kGap + kRangeSlider + kGap + kRangeValue},
    };
}

// The widest Inspector at which a row with a value column of `columnMinimumPx` stacks: one px under the width where
// the 45% label, the gap and the column fit in the row.
uint32_t LastStackedWidth(float columnMinimumPx)
{
    const float share = InspectorUI::kDefaultInspectorLabelWidthPercent / 100.0f;
    const float rowAtStep = (columnMinimumPx + kColumnGapPx) / (1.0f - share);
    return static_cast<uint32_t>(rowAtStep + kRowInsetPx);
}

// The narrowest Inspector whose stacked row holds a value column of `columnMinimumPx`. A narrower Inspector (the dock
// allows 100 px) has rows narrower than the column, which then runs past the panel.
uint32_t FirstWidthThatHolds(float columnMinimumPx)
{
    return static_cast<uint32_t>(columnMinimumPx + kRowInsetPx + 1.0f);
}

// Below the step: the value column has its own line under the label, across the whole row, and the label cell has
// the whole row too. At and above it: one line, the label column 45% of the row, the value column the rest.
void ExpectTheRowForm(UIElement& row, bool stacked)
{
    const RowCells cells = CellsOf(row);
    ASSERT_NE(cells.Label, nullptr) << "the row has no label cell";
    ASSERT_NE(cells.Value, nullptr) << "the row has no value column";
    if (stacked)
    {
        EXPECT_GE(cells.Value->GetLayoutY() + kTolerancePx, Bottom(*cells.Label))
            << "the control is not on its own line under the label";
        EXPECT_NEAR(cells.Value->GetLayoutX(), row.GetLayoutX(), kTolerancePx) << "the control does not start the row";
        EXPECT_NEAR(Right(*cells.Value), Right(row), kTolerancePx) << "the control does not span the row";
        EXPECT_NEAR(cells.Label->GetLayoutWidth(), row.GetLayoutWidth(), kTolerancePx)
            << "the label does not have the whole row";
        return;
    }
    const float share = InspectorUI::kDefaultInspectorLabelWidthPercent / 100.0f;
    EXPECT_LT(cells.Value->GetLayoutY(), Bottom(*cells.Label)) << "the control is not beside the label";
    EXPECT_NEAR(cells.Label->GetLayoutWidth(), share * row.GetLayoutWidth(), kTolerancePx)
        << "the label column is " << cells.Label->GetLayoutWidth() << " px of a " << row.GetLayoutWidth() << " px row";
    EXPECT_NEAR(Right(*cells.Value), Right(row), kTolerancePx) << "the value column does not fill the row";
}

// Every row of `named` takes the stacked or the side-by-side form, and its control stays inside it.
void ExpectEveryRowForm(const std::vector<std::pair<const char*, UIElement*>>& named, bool stacked)
{
    for (const auto& [name, row] : named)
    {
        SCOPED_TRACE(name);
        ASSERT_NE(row, nullptr);
        ExpectTheRowForm(*row, stacked);
    }
}

// A slider row is one line of its number box's height that ends at its column's end. Its slider is on that line,
// inside the column with at least `trackMinimumPx` of track and its thumb whole, or off the line, and then the number
// box takes the whole column. Returns whether the slider is on the line.
bool ExpectAStepAndNotAStub(UIElement& fieldContainer, Slider& slider, UIElement& valueField,
                            float trackMinimumPx = kMinimumTrackPx)
{
    const float column = fieldContainer.GetLayoutX();
    EXPECT_NEAR(Right(valueField), Right(fieldContainer), kTolerancePx)
        << "the row ends " << Right(valueField) - Right(fieldContainer) << " px from the column's end";
    const UIElement* input = FindByClass(&valueField, "float-field-input");
    if (!input)
        input = FindByClass(&valueField, "int-field-input");
    EXPECT_NE(input, nullptr) << "the number box has no text input under the class its rules select";
    if (input)
        EXPECT_LE(Right(*input), Right(valueField) + kTolerancePx)
            << "the number's text input ends " << Right(*input) - Right(valueField) << " px past its box";
    EXPECT_NEAR(fieldContainer.GetLayoutHeight(), valueField.GetLayoutHeight(), kTolerancePx)
        << "the row is not one line of the number box's height";
    if (slider.GetLayoutY() >= Bottom(fieldContainer) - kTolerancePx)
    {
        EXPECT_NEAR(valueField.GetLayoutX(), column, kTolerancePx) << "without its slider the number box leaves room";
        return false;
    }

    const UIElement* thumb = FindByClass(&slider, "slider-thumb-high");
    EXPECT_NE(thumb, nullptr) << "the slider has no thumb under the class its rules select";
    if (!thumb)
        return true;
    const float glow = thumb->GetResolvedStyle().Visual.GlowRadius;
    EXPECT_GT(glow, 0.0f) << "the thumb has no glow; the slider's sheet did not apply";
    const float track = slider.GetLayoutWidth() - 2.0f * slider.GetTrackPaddingPx();
    EXPECT_GE(track + kTolerancePx, trackMinimumPx) << "the slider shows with a " << track << " px track";
    EXPECT_GE(slider.GetLayoutX() + kTolerancePx, column) << "the slider starts left of its column";
    EXPECT_GE(thumb->GetLayoutX() - glow + kTolerancePx, column)
        << "the thumb at the minimum is cut: its glow starts " << column - (thumb->GetLayoutX() - glow)
        << " px left of the column";
    EXPECT_LE(Right(slider), valueField.GetLayoutX() + kTolerancePx) << "the slider runs under the number box";
    return true;
}

// The slider of `shape` shows with at least its shortest track: it is on its row's line and inside the panel.
void ExpectTheSliderShows(const UIElement& panel, const SliderShape& shape)
{
    const Slider& slider = *shape.Slider;
    EXPECT_GT(slider.GetLayoutWidth(), 0.0f) << "the slider has no width";
    EXPECT_LT(slider.GetLayoutY(), Bottom(*shape.SliderRow) - kTolerancePx) << "the slider left its row";
    const float track = slider.GetLayoutWidth() - 2.0f * slider.GetTrackPaddingPx();
    EXPECT_GE(track + kTolerancePx, shape.TrackMinimumPx) << "the slider shows with a " << track << " px track";
    EXPECT_GE(slider.GetLayoutX() + kTolerancePx, panel.GetLayoutX()) << "the slider starts left of the panel";
    EXPECT_LE(Right(slider), Right(panel) + kTolerancePx)
        << "the slider ends " << Right(slider) - Right(panel) << " px past the panel";
    EXPECT_LE(Right(*shape.Number), Right(*shape.Row) + kTolerancePx)
        << "the value after the slider ends " << Right(*shape.Number) - Right(*shape.Row) << " px past its row";
}

// The x of the first digit inside a number field's text input: its left border and padding.
float DigitInset(const UIElement& input)
{
    const ResolvedStyle& style = input.GetResolvedStyle();
    return style.Layout.BorderWidth.Left + style.Layout.Padding.Left;
}

// The room for the digits inside a number field's text input.
float TextRoom(const UIElement& input)
{
    const ResolvedStyle& style = input.GetResolvedStyle();
    return input.GetLayoutWidth() - style.Layout.BorderWidth.Left - style.Layout.Padding.Left -
           style.Layout.Padding.Right - style.Layout.BorderWidth.Right;
}

// A panel with one section, padded as the editor pads an Inspector's section.
struct SectionPanel
{
    std::unique_ptr<UIElement> Panel;
    InspectorSection* Section = nullptr;
};

InspectorSection* AddSection(UIElement& panel, const char* title)
{
    auto section = std::make_unique<InspectorSection>(title);
    InspectorSection* raw = section.get();
    panel.AddChild(std::move(section));
    return raw;
}

SectionPanel MakeSectionPanel(const char* title)
{
    SectionPanel made;
    made.Panel = std::make_unique<UIElement>();
    made.Panel->AddClass("inspector-panel");
    made.Panel->Style()
        .Set(Style::PaddingLeft, StyleLength::Px(kPanelPaddingLeftPx))
        .Set(Style::PaddingRight, StyleLength::Px(kPanelPaddingRightPx));
    made.Section = AddSection(*made.Panel, title);
    return made;
}

// The Mesh Renderer inspector reads the engine's asset manager, so the engine starts once per process.
void StartEngine()
{
    EngineCore& engine = EngineCore::GetInstance();
    if (engine.IsInitialized())
        return;
    ScriptsConfig scripts{};
    scripts.disableClr = true;
    scripts.enableHotReload = false;
    scripts.enableAsyncHotReload = false;
    scripts.enableAutoProjectGeneration = false;
    engine.SetScriptsConfig(scripts);
    ApplicationConfig config{};
    config.AssetDirectory = ".";
    config.WorkspaceDirectory = ".";
    config.EnableEditor = true;
    ASSERT_TRUE(engine.Initialize(config));
}

// Appends every Inspector row under `element` that has a label cell and a value column.
void CollectRows(UIElement& element, std::vector<UIElement*>& rows)
{
    if (element.HasClass("inspector-row"))
    {
        const RowCells cells = CellsOf(element);
        if (cells.Label && cells.Value)
            rows.push_back(&element);
    }
    for (const auto& child : element.GetChildren())
        CollectRows(*child, rows);
}

// A toggle row and the text of its label.
struct NamedToggle
{
    std::string Text;
    Toggle* Switch = nullptr;
};

// Appends every row under `element` that holds a switch.
void CollectToggleRows(UIElement& element, std::vector<NamedToggle>& toggles)
{
    std::vector<UIElement*> rows;
    CollectRows(element, rows);
    for (UIElement* row : rows)
        if (Toggle* toggle = EditorTesting::FindFirst<Toggle>(*row))
            toggles.push_back({EditorTesting::FindFirst<Label>(*row)->GetText(), toggle});
}

// Builds the registered inspector of the component `T` of `entity` into a new section of `panel`.
template <typename T>
void AddComponentSection(UIElement& panel, const char* title, ECS::World& world, ECS::EntityHandle entity)
{
    InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<T>();
    ASSERT_NE(inspector, nullptr) << "no inspector for " << title;
    InspectorContext context{};
    context.Parent = AddSection(panel, title)->GetContentRoot();
    context.World = &world;
    context.Entity = entity;
    (*inspector)(context);
}

// The Physics Body and Physics Collider sections, each built by its inspector.
void AddPhysicsSections(UIElement& panel, ECS::World& world)
{
    RegisterPhysicsBodyInspector();
    RegisterPhysicsColliderInspectors();
    AddComponentSection<Components::PhysicsBody>(panel, "Physics Body", world,
                                                 world.Create(Components::PhysicsBody{}).GetHandle());
    AddComponentSection<Components::PhysicsCollider>(panel, "Physics Collider", world,
                                                     world.Create(Components::PhysicsCollider{}).GetHandle());
}

// The Audio inspector over an unloaded clip, in an asset's content as the Inspector panel hosts it
// (InspectorPanel: the .inspector-asset-content element and its 16 px inset).
void AddAudioInspector(UIElement& panel, AudioAsset& clip)
{
    constexpr float kAssetContentInsetPx = 16.0f;
    RegisterAudioInspector();
    InspectorFn* inspector = InspectorRegistry::Get().TryGetAssetInspector(AssetType::Audio);
    ASSERT_NE(inspector, nullptr);
    auto content = std::make_unique<UIElement>();
    content->AddClass("inspector-asset-content");
    content->Style()
        .Set(Style::Display, DisplayMode::Flex)
        .Set(Style::FlexDir, FlexDirection::Column)
        .Set(Style::PaddingLeft, StyleLength::Px(kAssetContentInsetPx))
        .Set(Style::PaddingRight, StyleLength::Px(kAssetContentInsetPx));
    InspectorContext context{};
    context.Parent = content.get();
    context.Object = &clip;
    (*inspector)(context);
    panel.AddChild(std::move(content));
}

} // namespace

TEST(InspectorRowColumnsLayout, AtAndAboveTheStepTheLabelColumnTakesItsShareOfTheRow)
{
    ColumnRows rows;
    InspectorLayoutFixture fixture;
    AddRowSheets(fixture);
    if (!fixture.Build(BuildPanel(rows)))
        GTEST_SKIP() << fixture.Diagnostic;

    for (const uint32_t width : {kSideBySideWidth, kInspectorWidths[2], kInspectorWidths[3]})
    {
        SCOPED_TRACE(width);
        fixture.SolveAtWidth(width);
        ASSERT_NEAR(rows.PlainRow->GetLayoutWidth(), static_cast<float>(width) - kRowInsetPx, kTolerancePx)
            << "the fixture's row is not the editor's";
        ExpectEveryRowForm(PropertyRows(rows), /*stacked=*/false);
        if (width != kSideBySideWidth)
            ExpectEveryRowForm(PipelineRows(rows), /*stacked=*/false);
        if (width == kInspectorWidths[2])
            EXPECT_NEAR(CellsOf(*rows.PlainRow).Label->GetLayoutWidth(), kLabelColumnAt383Px, kTolerancePx)
                << "the default share is not 45% of the row";
    }
}

// The default Inspectors of a 1280 and a 1440 px window are below the step: each control on its own line under a label
// that has the whole row, in a section and in a render pipeline foldout alike.
TEST(InspectorRowColumnsLayout, BelowTheStepEachControlTakesItsOwnLineUnderAWholeLabel)
{
    ColumnRows rows;
    InspectorLayoutFixture fixture;
    AddRowSheets(fixture);
    if (!fixture.Build(BuildPanel(rows)))
        GTEST_SKIP() << fixture.Diagnostic;

    for (const uint32_t width : {kInspectorWidths[0], kInspectorWidths[1], kStackedWidth})
    {
        SCOPED_TRACE(width);
        fixture.SolveAtWidth(width);
        ExpectEveryRowForm(PropertyRows(rows), /*stacked=*/true);
        if (width != kStackedWidth)
            ExpectEveryRowForm(PipelineRows(rows), /*stacked=*/true);
    }
}

// The rows change form at the step in one pixel, narrowing and widening alike.
TEST(InspectorRowColumnsLayout, TheRowsChangeFormExactlyAtTheStepInBothDirections)
{
    ColumnRows rows;
    InspectorLayoutFixture fixture;
    AddRowSheets(fixture);
    if (!fixture.Build(BuildPanel(rows)))
        GTEST_SKIP() << fixture.Diagnostic;

    for (const uint32_t width : {kSideBySideWidth, kStackedWidth, kSideBySideWidth, kStackedWidth})
    {
        SCOPED_TRACE(width);
        fixture.SolveAtWidth(width);
        ExpectEveryRowForm(PropertyRows(rows), /*stacked=*/width == kStackedWidth);
    }
}

// A slider row that needs more than the plain minimum (a unit, the Sky's toggle and hour slider, Root Fade's two
// values) stacks until its slider fits beside the label: stacked one pixel under its own step, side by side at it.
// At the default 383 px the Sky's time of day is stacked.
TEST(InspectorRowColumnsLayout, AWiderSliderRowStacksAtItsOwnStep)
{
    ColumnRows rows;
    InspectorLayoutFixture fixture;
    AddRowSheets(fixture);
    if (!fixture.Build(BuildPanel(rows)))
        GTEST_SKIP() << fixture.Diagnostic;

    for (const SliderShape& shape : SliderShapes(rows))
    {
        SCOPED_TRACE(shape.Name);
        const uint32_t lastStacked = LastStackedWidth(shape.ColumnMinimumPx);
        for (const uint32_t width : {lastStacked, lastStacked + 1, kInspectorWidths[2]})
        {
            SCOPED_TRACE(width);
            fixture.SolveAtWidth(width);
            ExpectTheRowForm(*shape.Row, /*stacked=*/width <= lastStacked);
        }
    }
}

// Every slider row shape shows its slider with a usable track inside the panel at every Inspector width, one pixel at
// a time, from the narrowest whose row holds the shape to a wide panel.
TEST(InspectorRowColumnsLayout, EverySliderRowShowsItsSliderAtEveryWidth)
{
    ColumnRows rows;
    InspectorLayoutFixture fixture;
    AddRowSheets(fixture);
    if (!fixture.Build(BuildPanel(rows)))
        GTEST_SKIP() << fixture.Diagnostic;

    const std::vector<SliderShape> shapes = SliderShapes(rows);
    uint32_t narrowest = kWidestWidth;
    for (const SliderShape& shape : shapes)
        narrowest = std::min(narrowest, FirstWidthThatHolds(shape.ColumnMinimumPx));
    for (uint32_t width = narrowest; width <= kWidestWidth; ++width)
    {
        fixture.SolveAtWidth(width);
        for (const SliderShape& shape : shapes)
        {
            if (width < FirstWidthThatHolds(shape.ColumnMinimumPx))
                continue;
            SCOPED_TRACE(width);
            SCOPED_TRACE(shape.Name);
            ExpectTheSliderShows(*rows.Panel, shape);
            if (::testing::Test::HasFailure())
                return;
        }
    }
}

// The Sky's day time stop (SkyEnvironmentInspector): a slider of four named stops, then the stop's name. Its value
// column holds both, so the row stacks until both fit beside the label, and the name stays inside its row.
TEST(InspectorRowColumnsLayout, AStopSliderRowStacksUntilItsStopNameFits)
{
    constexpr float kStopNameGapPx = 8.0f;
    constexpr float kStopNamePx = 64.0f;
    SectionPanel made = MakeSectionPanel("Sky Environment");
    UIElement* panel = made.Panel.get();
    SliderShape shape;
    shape.Name = "slider and a stop name";
    shape.Row = InspectorUI::AddRow(made.Section->GetContentRoot());
    InspectorUI::AddLabel(shape.Row, "Day time stop");
    shape.SliderRow = InspectorUI::AddFieldContainer(shape.Row);
    shape.SliderRow->AddClass("inspector-day-stop-field");
    shape.Slider = InspectorDrag::AddInspectorSlider(shape.SliderRow, 1.0f, 0.0f, 3.0f, 1.0f, false,
                                                     InspectorDrag::kInspectorWideSliderMinWidthPx);
    Label* name = InspectorUI::AddTextBlock(shape.SliderRow, "Midday", "inspector-day-stop-value");
    name->AddClass("inspector-value");
    shape.Number = name;
    shape.ColumnMinimumPx = InspectorDrag::kInspectorWideSliderMinWidthPx + kStopNameGapPx + kStopNamePx;

    InspectorLayoutFixture fixture;
    AddRowSheets(fixture);
    if (!fixture.Build(std::move(made.Panel)))
        GTEST_SKIP() << fixture.Diagnostic;
    const uint32_t lastStacked = LastStackedWidth(shape.ColumnMinimumPx);
    for (const uint32_t width : {lastStacked, lastStacked + 1})
    {
        SCOPED_TRACE(width);
        fixture.SolveAtWidth(width);
        ExpectTheRowForm(*shape.Row, /*stacked=*/width == lastStacked);
    }
    for (uint32_t width = FirstWidthThatHolds(shape.ColumnMinimumPx); width <= kWidestWidth; ++width)
    {
        SCOPED_TRACE(width);
        fixture.SolveAtWidth(width);
        ExpectTheSliderShows(*panel, shape);
        if (::testing::Test::HasFailure())
            return;
    }
}

// A slider row is one line inside its column at every width (stacked rows give it the whole row), and a number box
// with a unit holds the unit inside its box. The Sky's hour slider shows at every width: with a 100 px track from
// an Inspector of 287 px, and with a shorter track under it.
TEST(InspectorRowColumnsLayout, ASliderRowStaysOneLineInsideItsColumn)
{
    ColumnRows rows;
    InspectorLayoutFixture fixture;
    AddRowSheets(fixture);
    if (!fixture.Build(BuildPanel(rows)))
        GTEST_SKIP() << fixture.Diagnostic;
    const uint32_t hourSliderFrom = FirstWidthThatHolds(SliderShapes(rows)[3].ColumnMinimumPx);

    for (const uint32_t width : {kInspectorWidths[0], kInspectorWidths[1], kStackedWidth, kSideBySideWidth,
                                 kInspectorWidths[2], kInspectorWidths[3]})
    {
        SCOPED_TRACE(width);
        fixture.SolveAtWidth(width);
        EXPECT_TRUE(ExpectAStepAndNotAStub(*rows.FloatSlider.FieldContainer, *rows.FloatSlider.Slider,
                                           *rows.FloatSlider.ValueField));
        EXPECT_TRUE(ExpectAStepAndNotAStub(*rows.IntSlider.FieldContainer, *rows.IntSlider.Slider,
                                           *rows.IntSlider.ValueField));
        EXPECT_TRUE(ExpectAStepAndNotAStub(*rows.UnitSlider.FieldContainer, *rows.UnitSlider.Slider,
                                           *rows.UnitSlider.ValueField));
        const float hourTrackPx = width >= hourSliderFrom ? kTimeOfDayTrackPx : kNarrowestHourTrackPx;
        EXPECT_TRUE(ExpectAStepAndNotAStub(*rows.ToggleSliderInner, *rows.ToggleRowSlider, *rows.ToggleRowNumber,
                                           hourTrackPx))
            << "the hour slider left its row";
        const UIElement* unit = FindByClass(rows.UnitSlider.ValueField, "field-suffix-slot");
        ASSERT_NE(unit, nullptr) << "the number box shows no unit";
        EXPECT_LE(Right(*unit), Right(*rows.UnitSlider.ValueField) + kTolerancePx) << "the unit runs past its box";
        EXPECT_LE(Right(*rows.ToggleSliderInner), Right(*rows.ToggleSliderInner->GetParent()) + kTolerancePx)
            << "the toggle's slider row ends past its column";
    }
}

// A slider row's number starts where the number of a plain number row starts, and its box still holds "12.558".
TEST(InspectorRowColumnsLayout, ASliderRowNumberStartsWhereAPlainNumberStarts)
{
    ColumnRows rows;
    InspectorLayoutFixture fixture;
    AddRowSheets(fixture);
    if (!fixture.Build(BuildPanel(rows)))
        GTEST_SKIP() << fixture.Diagnostic;
    fixture.SolveAtWidth(kSideBySideWidth);

    const UIElement* plain = FindByClass(rows.PlainNumber, "float-field-input");
    const UIElement* floatNumber = FindByClass(rows.FloatSlider.ValueField, "float-field-input");
    const UIElement* intNumber = FindByClass(rows.IntSlider.ValueField, "int-field-input");
    ASSERT_NE(plain, nullptr) << "the plain field has no text input under the class its rules select";
    ASSERT_NE(floatNumber, nullptr) << "the float slider row has no text input under the class its rules select";
    ASSERT_NE(intNumber, nullptr) << "the int slider row has no text input under the class its rules select";
    ASSERT_GT(DigitInset(*plain), 0.0f) << "the plain field's text input has no padding; the sheets did not apply";

    EXPECT_FLOAT_EQ(DigitInset(*floatNumber), DigitInset(*plain)) << "the float slider row's digits start elsewhere";
    EXPECT_FLOAT_EQ(DigitInset(*intNumber), DigitInset(*plain)) << "the int slider row's digits start elsewhere";
    const float valueWidth = fixture.Ui->MeasureTextWidth(*floatNumber, "12.558");
    ASSERT_GT(valueWidth, 0.0f) << "the value measured to nothing; the fixture has no font";
    EXPECT_GE(TextRoom(*floatNumber), valueWidth) << "the slider row's number box cuts \"12.558\"";
}

// Compound controls (a vector, a color, an asset field) and a long value stay inside their value column at every
// width; the color's readout and the long value keep one line or wrap, never past the column.
TEST(InspectorRowColumnsLayout, CompoundControlsAndALongValueStayInsideTheirColumn)
{
    ColumnRows rows;
    InspectorLayoutFixture fixture;
    AddRowSheets(fixture);
    if (!fixture.Build(BuildPanel(rows)))
        GTEST_SKIP() << fixture.Diagnostic;
    ASSERT_NE(rows.Color.Value, nullptr);
    ASSERT_NE(rows.Asset, nullptr);
    ASSERT_NE(rows.LongValue, nullptr);
    ASSERT_NE(rows.Vector.Field, nullptr);

    fixture.SolveAtWidth(kInspectorWidths.back());
    const float oneLine = rows.Color.Value->GetLayoutHeight();
    ASSERT_GT(oneLine, 0.0f);
    for (const uint32_t width : {kInspectorWidths[0], kInspectorWidths[1], kStackedWidth, kSideBySideWidth,
                                 kInspectorWidths[2], kInspectorWidths[3]})
    {
        SCOPED_TRACE(width);
        fixture.SolveAtWidth(width);
        for (const auto& [name, control] : std::array<std::pair<const char*, const UIElement*>, 4>{
                 {{"color readout", rows.Color.Value},
                  {"vector", rows.Vector.Field},
                  {"asset field", rows.Asset},
                  {"long value", rows.LongValue}}})
        {
            SCOPED_TRACE(name);
            const UIElement* column = control->GetParent();
            ASSERT_NE(column, nullptr);
            EXPECT_GE(control->GetLayoutX() + kTolerancePx, column->GetLayoutX()) << "it starts left of its column";
            EXPECT_LE(Right(*control), Right(*column) + kTolerancePx)
                << "it ends " << Right(*control) - Right(*column) << " px past its column";
        }
        EXPECT_NEAR(rows.Color.Value->GetLayoutHeight(), oneLine, kTolerancePx) << "the color readout is not one line";
    }
}

// The grass's Root Color readout "Auto (from ground)" does not fit beside its swatch in its value column at 320 px.
// It ends in an ellipsis inside the column, as the Light's Color readout does (InspectorUI::AddColorSwatchRow).
TEST(InspectorRowColumnsLayout, TheRootColorReadoutEndsInAnEllipsisInsideItsColumn)
{
    constexpr uint32_t kCutWidth = 320;
    constexpr const char* kAutoCaption = "Auto (from ground)";
    StartEngine();
    RegisterTerrainInspector();
    auto panel = std::make_unique<UIElement>();
    panel->AddClass("inspector-panel");
    panel->Style()
        .Set(Style::PaddingLeft, StyleLength::Px(kPanelPaddingLeftPx))
        .Set(Style::PaddingRight, StyleLength::Px(kPanelPaddingRightPx));
    ECS::World world;
    AddComponentSection<Components::TerrainGrass>(*panel, "Terrain Grass", world,
                                                  world.Create(Components::TerrainGrass{}).GetHandle());
    UIElement* row = EditorTesting::FindLabelRow(*panel, "Root Color");
    ASSERT_NE(row, nullptr) << "the grass inspector has no Root Color row";
    Label* caption = EditorTesting::FindLabel(*row, kAutoCaption);
    ASSERT_NE(caption, nullptr) << "the Root Color row does not read \"" << kAutoCaption << "\"";

    InspectorLayoutFixture fixture;
    AddRowSheets(fixture);
    if (!fixture.Build(std::move(panel)))
        GTEST_SKIP() << fixture.Diagnostic;
    fixture.SolveAtWidth(kCutWidth);
    const UIElement* column = CellsOf(*row).Value;
    ASSERT_NE(column, nullptr);
    const float textWidth = fixture.Ui->MeasureTextWidth(*caption, kAutoCaption);
    ASSERT_GT(textWidth, Right(*column) - caption->GetLayoutX())
        << "the readout fits beside its swatch, so this test proves nothing";

    EXPECT_LE(Right(*caption), Right(*column) + kTolerancePx)
        << "the readout ends " << Right(*caption) - Right(*column) << " px past its column";
    EXPECT_EQ(caption->GetResolvedStyle().Visual.TextOverflow, TextOverflowMode::Ellipsis)
        << "the cut readout ends in no ellipsis";
}

// In one section, a row of each kind (a number, a dropdown, a toggle, a slider, a vector, a color and the Mesh
// Renderer's asset fields) has one value column: the same left edge and the same width, side by side. A vector row
// that cannot show its three short forms beside the label stacks by its own rule instead.
TEST(InspectorRowColumnsLayout, EveryKindOfRowSharesOneValueColumn)
{
    StartEngine();
    ECS::World world;
    const ECS::EntityHandle entity = world.Create(Components::MeshRenderer{}).GetHandle();
    RegisterMeshRendererInspector();
    InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::MeshRenderer>();
    ASSERT_NE(inspector, nullptr);

    SectionPanel made = MakeSectionPanel("Mesh Renderer");
    UIElement* body = made.Section->GetContentRoot();
    UIElement* number = InspectorUI::AddRow(body);
    InspectorUI::AddLabel(number, "Mesh ID");
    InspectorUI::AddFloat(InspectorUI::AddFieldContainer(number), 3.0f);
    InspectorContext context{};
    context.Parent = body;
    context.World = &world;
    context.Entity = entity;
    context.PingAsset = [](const std::filesystem::path&) {};
    (*inspector)(context);
    InspectorDrag::AddSliderWithFloatValueRow(body, "Strength", 0.5f, 0.0f, 1.0f);
    InspectorUI::AddVector3FieldRow(body, "Scale", nullptr, "row-columns-scale", Rendering::Vector3(1.0f, 2.0f, 3.0f));
    InspectorUI::AddColorSwatchRow(body, "Tint", nullptr, 0xFFFFFFFFu, "(1.00, 1.00, 1.00)");

    std::vector<UIElement*> sectionRows;
    CollectRows(*body, sectionRows);
    std::vector<std::string> kinds;
    for (UIElement* row : sectionRows)
    {
        if (EditorTesting::FindFirst<AssetField>(*row))
            kinds.push_back("asset field");
        else if (EditorTesting::FindFirst<Toggle>(*row))
            kinds.push_back("toggle");
        else if (EditorTesting::FindFirst<Dropdown>(*row))
            kinds.push_back("dropdown");
        else if (EditorTesting::FindFirst<Slider>(*row))
            kinds.push_back("slider");
        else if (EditorTesting::FindFirst<Vector3Field>(*row))
            kinds.push_back("vector");
        else if (FindByClass(row, "inspector-color-swatch-field"))
            kinds.push_back("color");
        else
            kinds.push_back("number");
    }
    for (const char* kind : {"number", "dropdown", "toggle", "slider", "vector", "color", "asset field"})
        ASSERT_NE(std::find(kinds.begin(), kinds.end(), kind), kinds.end()) << "the section has no " << kind << " row";

    InspectorLayoutFixture fixture;
    AddRowSheets(fixture);
    if (!fixture.Build(std::move(made.Panel)))
        GTEST_SKIP() << fixture.Diagnostic;
    for (const uint32_t width : {kInspectorWidths[2], kInspectorWidths[3]})
    {
        SCOPED_TRACE(width);
        fixture.SolveAtWidth(width);
        const RowCells reference = CellsOf(*number);
        for (size_t i = 0; i < sectionRows.size(); ++i)
        {
            SCOPED_TRACE(kinds[i]);
            SCOPED_TRACE(EditorTesting::FindFirst<Label>(*sectionRows[i])->GetText());
            const RowCells cells = CellsOf(*sectionRows[i]);
            // A vector row too narrow for its three short forms stacks by its own rule (Vector3Row).
            if (sectionRows[i]->HasClass("inspector-row-stacked"))
            {
                EXPECT_EQ(kinds[i], "vector") << "a row that is not a vector row stacks by the vector's rule";
                EXPECT_NE(width, kWidestWidth) << "the vector row stacks in a wide panel";
                continue;
            }
            EXPECT_NEAR(cells.Value->GetLayoutX(), reference.Value->GetLayoutX(), kSameColumnPx)
                << "the value column starts " << cells.Value->GetLayoutX() - reference.Value->GetLayoutX()
                << " px from the number's";
            EXPECT_NEAR(cells.Value->GetLayoutWidth(), reference.Value->GetLayoutWidth(), kSameColumnPx)
                << "the value column is " << cells.Value->GetLayoutWidth() << " px against the number's "
                << reference.Value->GetLayoutWidth();
        }
    }
}

// Every boolean row (the label table's, and the Audio, Physics Body and Physics Collider inspectors' own) never
// stacks: its label is whole beside the switch, and the switch sits at the row's end. A label longer than its row
// ("PCSS Receiver Plane Bias", 149 px, at 255 px) wraps beside the switch and never ends in an ellipsis.
TEST(InspectorRowColumnsLayout, AToggleRowKeepsItsWholeLabelBesideItsSwitchAtTheRowEnd)
{
    StartEngine();
    SectionPanel made = MakeSectionPanel("Toggles");
    UIElement* body = made.Section->GetContentRoot();
    for (const char* text : kToggleLabels)
        InspectorDrag::AddToggleRow(body, text, true, [](bool) {});
    ECS::World world;
    AddPhysicsSections(*made.Panel, world);
    AudioAsset clip(GUID::Generate(), std::filesystem::path("Audio/Preview.wav"));
    AddAudioInspector(*made.Panel, clip);

    std::vector<NamedToggle> toggles;
    CollectToggleRows(*made.Panel, toggles);
    for (const char* name : kInspectorToggleLabels)
        ASSERT_TRUE(std::any_of(toggles.begin(), toggles.end(),
                                [name](const NamedToggle& toggle) { return toggle.Text == name; }))
            << "\"" << name << "\" is not a toggle row";

    InspectorLayoutFixture fixture;
    AddRowSheets(fixture);
    if (!fixture.Build(std::move(made.Panel)))
        GTEST_SKIP() << fixture.Diagnostic;
    fixture.SolveAtWidth(kInspectorWidths[3]);
    const float oneLine = TextHeight(*CellsOf(*toggles.front().Switch->GetParent()->GetParent()).Text);
    ASSERT_GT(oneLine, 0.0f);
    for (const uint32_t width : {kInspectorWidths[0], kInspectorWidths[1], kStackedWidth, kSideBySideWidth,
                                 kInspectorWidths[2], kInspectorWidths[3]})
    {
        SCOPED_TRACE(width);
        fixture.SolveAtWidth(width);
        for (const NamedToggle& toggle : toggles)
        {
            SCOPED_TRACE(toggle.Text);
            UIElement* row = toggle.Switch->GetParent()->GetParent();
            const RowCells cells = CellsOf(*row);
            ASSERT_NE(cells.Text, nullptr);
            const float textWidth = fixture.Ui->MeasureTextWidth(*cells.Text, toggle.Text);
            ASSERT_GT(textWidth, 0.0f) << "the label measured to nothing; the fixture has no font";
            if (cells.Text->GetLayoutWidth() + kTolerancePx < textWidth)
            {
                const VisualStyle& label = cells.Text->GetResolvedStyle().Visual;
                EXPECT_NE(label.TextOverflow, TextOverflowMode::Ellipsis)
                    << "the label is cut: " << cells.Text->GetLayoutWidth() << " px for " << textWidth << " px of text";
                EXPECT_GE(TextHeight(*cells.Text) + kTolerancePx, 2.0f * oneLine)
                    << "the label is narrower than its text and does not wrap";
            }
            EXPECT_LT(toggle.Switch->GetLayoutY(), Bottom(*cells.Label)) << "the switch is under its label";
            EXPECT_GT(Bottom(*toggle.Switch), cells.Label->GetLayoutY()) << "the switch is over its label";
            EXPECT_NEAR(Right(*toggle.Switch), Right(*row), kTolerancePx)
                << "the switch ends " << Right(*row) - Right(*toggle.Switch) << " px before the row's end";
        }
    }
}

// The Physics Body and Physics Collider sections build their rows with the shared row builders: below the step a
// number row's label hugs its control and wraps, as in every other section; at the default 383 px the label column
// takes its share.
TEST(InspectorRowColumnsLayout, ThePhysicsSectionsTakeTheSharedRowForms)
{
    auto panel = std::make_unique<UIElement>();
    panel->AddClass("inspector-panel");
    panel->Style()
        .Set(Style::PaddingLeft, StyleLength::Px(kPanelPaddingLeftPx))
        .Set(Style::PaddingRight, StyleLength::Px(kPanelPaddingRightPx));
    ECS::World world;
    AddPhysicsSections(*panel, world);
    std::vector<UIElement*> rows;
    CollectRows(*panel, rows);
    std::erase_if(rows, [](UIElement* row) { return EditorTesting::FindFirst<Toggle>(*row) != nullptr; });
    ASSERT_FALSE(rows.empty()) << "the physics sections built no number row";

    InspectorLayoutFixture fixture;
    AddRowSheets(fixture);
    if (!fixture.Build(std::move(panel)))
        GTEST_SKIP() << fixture.Diagnostic;
    fixture.SolveAtWidth(kInspectorWidths[0]);
    for (UIElement* row : rows)
    {
        const RowCells cells = CellsOf(*row);
        SCOPED_TRACE(static_cast<const Label*>(cells.Text)->GetText());
        ExpectTheRowForm(*row, /*stacked=*/true);
        EXPECT_TRUE(row->HasClass("inspector-row-wrapped")) << "the stacked row has no mark of its form";
        const ResolvedStyle& label = cells.Text->GetResolvedStyle();
        EXPECT_EQ(label.Layout.Padding.Top, 0.0f) << "the stacked label keeps padding over its text";
        EXPECT_EQ(label.Visual.WhiteSpace, WhiteSpace::Normal) << "the stacked label does not wrap";
        EXPECT_NE(label.Visual.TextOverflow, TextOverflowMode::Ellipsis) << "the stacked label ends in an ellipsis";
        EXPECT_LE(cells.Value->GetLayoutY() - Bottom(*cells.Text), kStackedLabelGapPx + kTolerancePx)
            << "the label does not hug its control";
    }

    fixture.SolveAtWidth(kInspectorWidths[2]);
    for (UIElement* row : rows)
    {
        SCOPED_TRACE(static_cast<const Label*>(CellsOf(*row).Text)->GetText());
        ExpectTheRowForm(*row, /*stacked=*/false);
    }
}

// A stacked label is its text's height and hugs its control (0 to 2 px between them); the next row starts visibly
// further away. Beside its control the label keeps its padding.
TEST(InspectorRowColumnsLayout, AStackedLabelHugsItsControlAndTheRowsStandApart)
{
    ColumnRows rows;
    InspectorLayoutFixture fixture;
    AddRowSheets(fixture);
    if (!fixture.Build(BuildPanel(rows)))
        GTEST_SKIP() << fixture.Diagnostic;

    fixture.SolveAtWidth(kInspectorWidths[0]);
    const std::vector<std::pair<const char*, UIElement*>> named = PropertyRows(rows);
    for (size_t i = 0; i < named.size(); ++i)
    {
        SCOPED_TRACE(named[i].first);
        const RowCells cells = CellsOf(*named[i].second);
        ASSERT_NE(cells.Text, nullptr);
        const LayoutInputs& label = cells.Text->GetResolvedStyle().Layout;
        EXPECT_EQ(label.Padding.Top, 0.0f) << "the stacked label keeps padding over its text";
        EXPECT_EQ(label.Padding.Bottom, 0.0f) << "the stacked label keeps padding under its text";
        EXPECT_NEAR(cells.Label->GetLayoutHeight(), cells.Text->GetLayoutHeight(), kTolerancePx)
            << "the label cell is taller than its text";
        const float gap = cells.Value->GetLayoutY() - Bottom(*cells.Text);
        EXPECT_GE(gap, -kTolerancePx) << "the control runs over its label";
        EXPECT_LE(gap, kStackedLabelGapPx + kTolerancePx) << "the label is " << gap << " px over its control";
        if (i + 1 == named.size() || named[i + 1].second->GetParent() != named[i].second->GetParent())
            continue;
        const float apart = TextTop(CellsOf(*named[i + 1].second)) - ContentBottom(*named[i].second);
        EXPECT_GE(apart, gap + kRowsApartPx) << "the next label is " << apart << " px under this row's control";
    }

    fixture.SolveAtWidth(kInspectorWidths[2]);
    const LayoutInputs& beside = CellsOf(*rows.PlainRow).Text->GetResolvedStyle().Layout;
    EXPECT_GT(beside.Padding.Top, 0.0f) << "the label beside its control lost its padding";
}

// A toggle row keeps one line between stacked rows (the Sun's Color, Casts Shadows, Cascade Count). Its label text
// starts as far under the stacked control above it as a stacked label does, so it does not read as part of that row.
TEST(InspectorRowColumnsLayout, AOneLineRowBesideAStackedRowStandsApart)
{
    SectionPanel made = MakeSectionPanel("Light");
    UIElement* body = made.Section->GetContentRoot();
    UIElement* intensity = InspectorUI::AddRow(body);
    InspectorUI::AddLabel(intensity, "Intensity");
    InspectorUI::AddFloat(InspectorUI::AddFieldContainer(intensity), 3.0f);
    InspectorUI::AddColorSwatchRow(body, "Color", nullptr, 0xFFFFFFFFu, "(1.00, 1.00, 1.00)");
    InspectorDrag::AddToggleRow(body, "Casts Shadows", true, [](bool) {});
    UIElement* cascades = InspectorUI::AddRow(body);
    InspectorUI::AddLabel(cascades, "Cascade Count");
    InspectorUI::AddFloat(InspectorUI::AddFieldContainer(cascades), 4.0f);
    std::vector<UIElement*> sectionRows;
    CollectRows(*body, sectionRows);
    ASSERT_EQ(sectionRows.size(), 4u);

    InspectorLayoutFixture fixture;
    AddRowSheets(fixture);
    if (!fixture.Build(std::move(made.Panel)))
        GTEST_SKIP() << fixture.Diagnostic;
    fixture.SolveAtWidth(kInspectorWidths[0]);
    for (size_t i = 0; i + 1 < sectionRows.size(); ++i)
    {
        const bool aboveStacked = sectionRows[i]->HasClass("inspector-row-wrapped");
        const bool belowStacked = sectionRows[i + 1]->HasClass("inspector-row-wrapped");
        if (!aboveStacked && !belowStacked)
            continue;
        SCOPED_TRACE(EditorTesting::FindFirst<Label>(*sectionRows[i + 1])->GetText());
        const float apart = TextTop(CellsOf(*sectionRows[i + 1])) - ContentBottom(*sectionRows[i]);
        EXPECT_GE(apart, kStackedLabelGapPx + kRowsApartPx)
            << "the label's text is " << apart << " px under what the row above shows";
    }
    EXPECT_FALSE(sectionRows[2]->HasClass("inspector-row-wrapped")) << "the toggle row stacked";
}

// A row marks its form in the frame of the resize that changes it. That Update solves the layout, the marked rows
// restyle in its own post-layout pass and it solves once more (one retry); a resize that changes no form solves once.
// There is no late relayout and no second frame: the next frame at that width solves nothing, so no row runs its
// post-layout check or writes a class.
TEST(InspectorRowColumnsLayout, ARowMarksItsFormInTheResizeFrameAndThenIdles)
{
    ColumnRows rows;
    InspectorLayoutFixture fixture;
    AddRowSheets(fixture);
    fixture.ViewportW = kInspectorWidths[2];
    if (!fixture.Build(BuildPanel(rows)))
        GTEST_SKIP() << fixture.Diagnostic;
    fixture.Ui->SetUpdateProfilingEnabled(true);
    EXPECT_FALSE(rows.PlainRow->HasClass("inspector-row-wrapped")) << "the row is marked beside its control";

    struct Resize
    {
        uint32_t Width;
        bool Stacked;
        uint32_t Retries;
    };
    // To 255 the rows stack, to 287 they stay stacked, to 383 they go side by side.
    for (const Resize resize : {Resize{kInspectorWidths[0], true, 1u}, Resize{kInspectorWidths[1], true, 0u},
                                Resize{kInspectorWidths[2], false, 1u}})
    {
        SCOPED_TRACE(resize.Width);
        fixture.SolveAtWidth(resize.Width);
        UIManager::UpdateProfileFrame frame{};
        ASSERT_TRUE(fixture.Ui->GetLastUpdateProfileFrame(frame));
        EXPECT_NE(frame.SolveReasons, 0u) << "the resize did not solve the layout";
        EXPECT_EQ(frame.PostLayoutRetryCount, resize.Retries) << "the resize frame solved the layout again that often";
        EXPECT_EQ(frame.LateRelayoutCount, 0u) << "the class change asked for a late relayout";
        ExpectEveryRowForm(PropertyRows(rows), resize.Stacked);
        for (const auto& [name, row] : PropertyRows(rows))
        {
            SCOPED_TRACE(name);
            EXPECT_EQ(row->HasClass("inspector-row-wrapped"), resize.Stacked) << "the row's mark is not its form";
        }
        const RowCells plain = CellsOf(*rows.PlainRow);
        if (resize.Stacked)
            EXPECT_LE(plain.Value->GetLayoutY() - Bottom(*plain.Text), kStackedLabelGapPx + kTolerancePx)
                << "the frame shows the marked class without its layout";

        fixture.SolveAtWidth(resize.Width);
        UIManager::UpdateProfileFrame warm{};
        ASSERT_TRUE(fixture.Ui->GetLastUpdateProfileFrame(warm));
        EXPECT_EQ(warm.SolveReasons, 0u) << "a frame with nothing changed solves the layout";
        EXPECT_EQ(warm.PostLayoutRetryCount, 0u) << "a frame with nothing changed solves the layout again";
    }
}

// A stacked label longer than its row wraps to a second line with no ellipsis; beside its control it keeps one line
// and ends in an ellipsis.
TEST(InspectorRowColumnsLayout, AStackedLabelLongerThanItsRowWraps)
{
    SectionPanel made = MakeSectionPanel("Grass");
    UIElement* body = made.Section->GetContentRoot();
    UIElement* longRow = InspectorUI::AddRow(body);
    Label* longLabel = InspectorUI::AddLabel(longRow, kLongestLabel);
    InspectorUI::AddFloat(InspectorUI::AddFieldContainer(longRow), 0.25f);
    UIElement* shortRow = InspectorUI::AddRow(body);
    Label* shortLabel = InspectorUI::AddLabel(shortRow, "Height");
    InspectorUI::AddFloat(InspectorUI::AddFieldContainer(shortRow), 0.5f);

    InspectorLayoutFixture fixture;
    AddRowSheets(fixture);
    if (!fixture.Build(std::move(made.Panel)))
        GTEST_SKIP() << fixture.Diagnostic;

    fixture.SolveAtWidth(kInspectorWidths[0]);
    const float oneLine = shortLabel->GetLayoutHeight();
    ASSERT_GT(oneLine, 0.0f);
    const float textWidth = fixture.Ui->MeasureTextWidth(*longLabel, kLongestLabel);
    ASSERT_GT(textWidth, longRow->GetLayoutWidth()) << "the label fits its row; the case does not hold";
    const VisualStyle& stacked = longLabel->GetResolvedStyle().Visual;
    EXPECT_EQ(stacked.WhiteSpace, WhiteSpace::Normal) << "the stacked label does not wrap";
    EXPECT_NE(stacked.TextOverflow, TextOverflowMode::Ellipsis) << "the stacked label ends in an ellipsis";
    EXPECT_GE(longLabel->GetLayoutHeight() + kTolerancePx, 2.0f * oneLine) << "the label is not on two lines";
    EXPECT_LE(Right(*longLabel), Right(*longRow) + kTolerancePx) << "the label runs past its row";
    EXPECT_GE(CellsOf(*longRow).Value->GetLayoutY() + kTolerancePx, Bottom(*longLabel))
        << "the control runs over the label's second line";

    fixture.SolveAtWidth(kInspectorWidths[3]);
    fixture.SolveAtWidth(kInspectorWidths[2]);
    const VisualStyle& beside = longLabel->GetResolvedStyle().Visual;
    EXPECT_EQ(beside.WhiteSpace, WhiteSpace::NoWrap) << "the label beside its control wraps";
    EXPECT_EQ(beside.TextOverflow, TextOverflowMode::Ellipsis) << "the label beside its control has no ellipsis";
}

// The Light's Color row keeps its swatch and readout inside the value column on one line at every width, as the
// shared color row does.
TEST(InspectorRowColumnsLayout, TheLightColorRowKeepsItsReadoutInsideItsColumn)
{
    Components::Light light{};
    light.Type = Components::LightType::Ambient;
    light.Color[0] = 0.25f;
    light.Color[1] = 0.50f;
    light.Color[2] = 0.75f;
    ECS::World world;
    Editor::EditorChangeNotifications notifications;
    const ECS::EntityHandle entity = world.Create(light).GetHandle();
    RegisterLightInspector();
    InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::Light>();
    ASSERT_NE(inspector, nullptr);

    SectionPanel made = MakeSectionPanel("Light");
    InspectorContext context{};
    context.Parent = made.Section->GetContentRoot();
    context.World = &world;
    context.Entity = entity;
    context.ChangeNotifications = &notifications;
    (*inspector)(context);
    Label* readout = EditorTesting::FindLabel(*made.Section, "(0.25, 0.50, 0.75)");
    ASSERT_NE(readout, nullptr);

    InspectorLayoutFixture fixture;
    AddRowSheets(fixture);
    if (!fixture.Build(std::move(made.Panel)))
        GTEST_SKIP() << fixture.Diagnostic;
    const UIElement* column = readout->GetParent();
    ASSERT_NE(column, nullptr);
    fixture.SolveAtWidth(kInspectorWidths.back());
    const float oneLine = readout->GetLayoutHeight();
    ASSERT_GT(oneLine, 0.0f);
    for (const uint32_t width : {kInspectorWidths[0], kInspectorWidths[1], kStackedWidth, kSideBySideWidth,
                                 kInspectorWidths[2]})
    {
        SCOPED_TRACE(width);
        fixture.SolveAtWidth(width);
        EXPECT_LE(Right(*readout), Right(*column) + kTolerancePx)
            << "the readout ends " << Right(*readout) - Right(*column) << " px past its column";
        EXPECT_NEAR(readout->GetLayoutHeight(), oneLine, kTolerancePx) << "the readout is not one line";
    }
}

// The number box is the keyboard path to a slider row's value: Tab reaches each slider row's number box and never
// its slider, which the row can wrap out of view.
TEST(InspectorRowColumnsLayout, TabReachesTheNumberBoxAndNeverTheSlider)
{
    ColumnRows rows;
    InspectorLayoutFixture fixture;
    AddRowSheets(fixture);
    if (!fixture.Build(BuildPanel(rows)))
        GTEST_SKIP() << fixture.Diagnostic;
    fixture.SolveAtWidth(kInspectorWidths.back());

    const std::array<const UIElement*, 3> sliders{rows.FloatSlider.Slider, rows.IntSlider.Slider, rows.ToggleRowSlider};
    const std::array<const UIElement*, 3> numbers{rows.FloatSlider.ValueField, rows.IntSlider.ValueField,
                                                  rows.ToggleRowNumber};
    std::array<bool, 3> numberReached{};
    UIElement* root = fixture.Ui->GetRootElement();
    ASSERT_NE(root, nullptr);
    for (int press = 0; press < kTabPresses; ++press)
    {
        fixture.Ui->OnKey(Input::kKeyCode_Tab, kKeyActionPress, 0);
        fixture.SolveAtWidth(kInspectorWidths.back());
        const std::string& focusedId = fixture.Ui->GetFocusedElementId();
        const UIElement* focused = focusedId.empty() ? nullptr : root->FindById(HashStringId(focusedId));
        for (const UIElement* at = focused; at; at = at->GetParent())
        {
            for (size_t i = 0; i < sliders.size(); ++i)
            {
                EXPECT_NE(at, sliders[i]) << "Tab " << press + 1 << " lands on a slider";
                if (at == numbers[i])
                    numberReached[i] = true;
            }
        }
    }
    for (size_t i = 0; i < numbers.size(); ++i)
        EXPECT_TRUE(numberReached[i]) << "Tab never reaches the number box of slider row " << i;
}

// Rows built in the narrowest default Inspector and then shown in a wide one, with no rebuild in between: the rows
// leave the stacked form and the label column takes its share (UI module, a percent flex basis that follows its
// container).
TEST(InspectorRowColumnsLayout, TheRowsFollowAPanelThatWidensAfterTheRowsAreBuilt)
{
    ColumnRows rows;
    InspectorLayoutFixture fixture;
    AddRowSheets(fixture);
    fixture.ViewportW = kInspectorWidths.front();
    if (!fixture.Build(BuildPanel(rows)))
        GTEST_SKIP() << fixture.Diagnostic;

    fixture.SolveAtWidth(kInspectorWidths.front());
    ExpectEveryRowForm(PropertyRows(rows), /*stacked=*/true);
    fixture.SolveAtWidth(kInspectorWidths.back());
    ExpectEveryRowForm(PropertyRows(rows), /*stacked=*/false);
}
