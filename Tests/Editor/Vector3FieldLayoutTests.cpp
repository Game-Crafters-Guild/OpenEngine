// The X, Y and Z boxes of a Vector3 field, laid out over the real editor stylesheets: in an Inspector row at the
// Inspector's widths, and on a graph node at the lowest zoom. The parts never lie over each other, and each box shows
// its whole value or a value that ends in an ellipsis.

#include <gtest/gtest.h>

#include "InspectorLayoutFixture.h"
#include "Inspectors/InspectorComponent/InspectorComponentSection.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Inspectors/MaterialInspectorSections.h"
#include "Inspectors/Vector3Row.h"

#include "Graph/GraphCanvas.h"
#include "Graph/GraphModel.h"
#include "Graph/GraphNode/GraphNodeMetrics.h"
#include "Graph/GraphNode/GraphNodePool.h"
#include "Graph/GraphPortedNode.h"
#include "Mathematics/Rect.h"
#include "Rendering/Text/FontAtlas.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Foldout.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/NumberDisplayFit.h"
#include "UI/Controls/TextField.h"
#include "UI/Controls/Vector3Field.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <string>

using namespace GameEngine;
using InspectorLayoutTesting::EditorSheets;
using InspectorLayoutTesting::FindByClass;
using InspectorLayoutTesting::InspectorLayoutFixture;

namespace
{

// Layout rounds to whole and half pixels.
constexpr float kTolerancePx = 0.5f;
// A text measure and a layout edge agree to within this.
constexpr float kMeasureEpsilonPx = 0.01f;
// A long negative value, a short one and a small negative one: the widest and the narrowest texts.
const Rendering::Vector3 kLongAndNegativeValue(-12345.678f, 0.5f, -0.001f);
// The parts of a Vector3 field from left to right; each part's class is on the element that the
// field lays out in that slot.
constexpr const char* kAxisParts[] = {"vector3-label-x", "vector3-component-x", "vector3-label-y",
                                      "vector3-component-y", "vector3-label-z", "vector3-component-z"};
constexpr const char* kAxisBoxes[] = {"vector3-component-x", "vector3-component-y", "vector3-component-z"};
// The Inspector's vertical scroll bar: the scroll view's viewport is this much narrower than the panel.
constexpr uint32_t kInspectorScrollBarPx = 18;
// The Inspector widths that a search for a change-over width looks between, in logical px.
constexpr uint32_t kNarrowestSearchedPx = 120;
constexpr uint32_t kWidestSearchedPx = 900;
const std::string kEllipsis = "\xE2\x80\xA6";

// The value box of a part: the axis label itself, or the text input inside an axis field.
UIElement* PartBox(Vector3Field& field, const char* partClass)
{
    UIElement* part = FindByClass(&field, partClass);
    if (!part || part->HasClass("vector3-label"))
        return part;
    return FindByClass(part, "float-field-input");
}

// Each part starts at or after the right edge of the part before it, and none passes `cellRight`.
void ExpectPartsFollowInsideTheCell(Vector3Field& field, float cellRight)
{
    float lastRight = field.GetLayoutX() - kTolerancePx;
    for (const char* partClass : kAxisParts)
    {
        UIElement* box = PartBox(field, partClass);
        ASSERT_NE(box, nullptr) << partClass << " is missing";
        EXPECT_GT(box->GetLayoutWidth(), 0.0f) << partClass << " has no width";
        EXPECT_GE(box->GetLayoutX(), lastRight - kTolerancePx) << partClass << " lies over the part before it";
        lastRight = box->GetLayoutX() + box->GetLayoutWidth();
        EXPECT_LE(lastRight, cellRight + kTolerancePx) << partClass << " passes the cell's right edge";
    }
}

// The room in which an axis box paints its text whole: from the content box's left edge to the right edge of the
// renderer's mask, the padding box snapped to whole pixels (scale 1).
float ContentWidth(const UIElement& box)
{
    const ResolvedStyle& style = box.GetResolvedStyle();
    const float contentLeft = box.GetLayoutX() + box.GetLayoutPadding().Left + style.Layout.BorderWidth.Left;
    const float maskRight = box.GetLayoutX() + box.GetLayoutWidth() - style.Layout.BorderWidth.Right;
    return std::round(maskRight) - contentLeft;
}

// The room the fit keeps free at the right of an axis box (its right padding gives 2 px).
float Clearance(const UIElement& box)
{
    return NumberDisplayFit::RightClearance(box.GetLayoutPadding().Right);
}

// How far an axis box's text starts left of its content box at rest (the fit's lead into the left padding).
float RestLead(const UIElement& box)
{
    const auto* input = dynamic_cast<const TextInput*>(&box);
    return input ? input->GetRestLeadPx() : 0.0f;
}

// The right edge of the glyph quads of `text` in the font the renderer resolves for `box`, as the number fields' fit
// measures it (scale 1).
float FitWidth(InspectorLayoutFixture& fixture, const UIElement& box, const std::string& text)
{
    Rendering::Text::FontAtlas* font = fixture.Ui->ResolveFontForStyle(box.GetResolvedStyle());
    if (!font)
        font = fixture.Ui->GetDefaultFontAtlas();
    const VisualStyle& visual = box.GetResolvedStyle().Visual;
    constexpr uint32_t kShapeColor = 0xFF000000u;
    Rendering::Text::FontAtlas::ShapeResult shaped;
    font->ShapeText(text, std::max(1.0f, visual.FontSize), shaped, kShapeColor, visual.LetterSpacing);
    float right = 0.0f;
    for (const Rendering::Text::FontAtlas::GlyphPlacement& glyph : shaped.glyphs)
        right = std::max(right, glyph.x + glyph.width);
    return right;
}

bool EndsInEllipsis(const std::string& text)
{
    return text.size() >= kEllipsis.size() && text.compare(text.size() - kEllipsis.size(), kEllipsis.size(), kEllipsis) == 0;
}

// The text an axis box shows.
std::string ShownText(Vector3Field& field, const char* axis)
{
    auto* box = dynamic_cast<TextInput*>(PartBox(field, axis));
    return box ? box->GetValue() : std::string();
}

// Each box's text fits inside the box; a text that is cut ends in an ellipsis, and with `wholeValues` none is cut. A
// box with no room for a character shows the ellipsis alone, the most it can say.
void ExpectEveryBoxShowsItsText(InspectorLayoutFixture& fixture, Vector3Field& field, bool wholeValues)
{
    for (const char* axis : kAxisBoxes)
    {
        const UIElement* box = PartBox(field, axis);
        ASSERT_NE(box, nullptr) << axis;
        const std::string text = ShownText(field, axis);
        if (!wholeValues && text == kEllipsis)
            continue;
        const float textWidth = FitWidth(fixture, *box, text);
        EXPECT_LE(textWidth, ContentWidth(*box) + RestLead(*box) - Clearance(*box) + kMeasureEpsilonPx)
            << axis << " shows \"" << text << "\" (" << textWidth << " px) in " << ContentWidth(*box) << " px";
        if (wholeValues)
            EXPECT_FALSE(EndsInEllipsis(text)) << axis << " cuts its value: " << text;
    }
}

// Where a Vector3 row lies: the body of an Inspector section, a component section (the particle stack's parameter
// rows), a material section in an asset view (the material's custom properties), or the Transform section.
enum class RowHost
{
    SectionBody,
    ComponentSection,
    MaterialSection,
    Transform,
};

// A Transform row as the Transform inspector builds it (AddTrsVector3Row): a caption label beside the field, in the
// Transform section, which the Inspector puts in the body of a component section (the inspector context's parent).
Vector3Field* AddTransformRow(UIElement& parent, std::unique_ptr<Vector3Field> field)
{
    auto section = std::make_unique<UIElement>();
    section->AddClass("inspector-section");
    section->AddClass("inspector-section-transform");
    auto row = std::make_unique<Vector3Row>();
    row->AddClass("inspector-transform-trs-row");
    auto label = std::make_unique<Label>();
    label->AddClass("inspector-field-label");
    label->SetText("Position");
    Label* labelRaw = label.get();
    Vector3Field* fieldRaw = field.get();
    row->AddChild(std::move(label));
    row->AddChild(std::move(field));
    row->Bind(labelRaw, fieldRaw, fieldRaw);
    section->AddChild(std::move(row));
    auto outer = std::make_unique<UIElement>();
    outer->AddClass("inspector-section");
    outer->AddClass("inspector-section-transform");
    auto body = std::make_unique<UIElement>();
    body->AddClass("inspector-section-body");
    body->AddChild(std::move(section));
    outer->AddChild(std::move(body));
    parent.AddChild(std::move(outer));
    return fieldRaw;
}

// A Vector3 row in `host` in an Inspector panel `inspectorWidth` px wide, with the editor Inspector's chain of
// classes, padding and scroll bar. `fieldClass` is the class the owning inspector adds to the field, or null for none
// (the Material inspector's plain value cell).
Vector3Field* LayOutInspectorRow(InspectorLayoutFixture& fixture, uint32_t inspectorWidth, const char* fieldClass,
                                 RowHost host = RowHost::SectionBody,
                                 const Rendering::Vector3& value = kLongAndNegativeValue)
{
    auto panel = std::make_unique<UIElement>();
    panel->AddClass("inspector-panel");
    auto content = std::make_unique<UIElement>();
    content->AddClass("inspector-scroll-content");
    auto field = std::make_unique<Vector3Field>();
    if (fieldClass)
        field->AddClass(fieldClass);
    field->SetValue(value);
    Vector3Field* raw = nullptr;
    switch (host)
    {
    case RowHost::SectionBody:
    {
        auto section = std::make_unique<UIElement>();
        section->AddClass("inspector-section");
        auto body = std::make_unique<UIElement>();
        body->AddClass("inspector-section-body");
        raw = InspectorUI::AddVector3Row(body.get(), "Center", nullptr, std::move(field)).Field;
        section->AddChild(std::move(body));
        content->AddChild(std::move(section));
        break;
    }
    case RowHost::ComponentSection:
    {
        Foldout* section = InspectorUI::AddComponentSection(content.get(), "Vector3FieldLayout/Stack", "Stack");
        raw = InspectorUI::AddVector3Row(section->GetContentContainer(), "Center", nullptr, std::move(field)).Field;
        break;
    }
    case RowHost::MaterialSection:
    {
        auto assetContent = std::make_unique<UIElement>();
        assetContent->AddClass("inspector-asset-content");
        std::unique_ptr<Foldout> section = Editor::MakeMaterialSection("Properties", true);
        raw = InspectorUI::AddVector3Row(section->GetContentContainer(), "Center", nullptr, std::move(field)).Field;
        assetContent->AddChild(std::move(section));
        content->AddChild(std::move(assetContent));
        break;
    }
    case RowHost::Transform:
        raw = AddTransformRow(*content, std::move(field));
        break;
    }
    panel->AddChild(std::move(content));

    fixture.ViewportW = inspectorWidth - kInspectorScrollBarPx;
    fixture.ExtraSheets = {"Assets/UI/theme/widgets.css", GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/FloatField.css",
                           GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Foldout.css"};
    return fixture.Build(std::move(panel)) ? raw : nullptr;
}

// The row at `inspectorWidth` in both cell forms: no part lies over another or passes the cell, and every box's text
// fits the box (`wholeValues`: whole; else a cut text ends in an ellipsis).
void ExpectInspectorRowAt(uint32_t inspectorWidth, bool wholeValues)
{
    for (const char* fieldClass : {static_cast<const char*>(nullptr), "inspector-vector3"})
    {
        SCOPED_TRACE(fieldClass ? fieldClass : "plain value cell");
        InspectorLayoutFixture fixture;
        Vector3Field* field = LayOutInspectorRow(fixture, inspectorWidth, fieldClass);
        if (!field)
            GTEST_SKIP() << fixture.Diagnostic;
        const UIElement* cell = field->GetParent();
        ExpectPartsFollowInsideTheCell(*field, cell->GetLayoutX() + cell->GetLayoutWidth());
        ExpectEveryBoxShowsItsText(fixture, *field, wholeValues);
    }
}

// The row that holds `field`: its parent in a Transform row, else the parent of its field cell.
const Vector3Row* RowOf(const Vector3Field& field)
{
    const UIElement* parent = field.GetParent();
    if (const auto* row = dynamic_cast<const Vector3Row*>(parent))
        return row;
    return dynamic_cast<const Vector3Row*>(parent ? parent->GetParent() : nullptr);
}

// The element beside the caption that holds `field`: the field itself in a Transform row, else its field cell.
const UIElement* FieldCellOf(const Vector3Field& field)
{
    const UIElement* parent = field.GetParent();
    return dynamic_cast<const Vector3Row*>(parent) ? &field : parent;
}

bool IsStacked(const Vector3Row& row)
{
    return row.HasClass("inspector-row-stacked");
}

// Stacked, the field lies under its caption across the row.
void ExpectFieldUnderItsCaption(const Vector3Row& row, const Vector3Field& field)
{
    const UIElement* caption = row.GetChildren().front().get();
    const UIElement* cell = FieldCellOf(field);
    EXPECT_GE(cell->GetLayoutY(), caption->GetLayoutY() + caption->GetLayoutHeight() - kTolerancePx)
        << "the field does not lie under its caption";
    EXPECT_NEAR(cell->GetLayoutWidth(),
                row.GetLayoutWidth() - row.GetLayoutPadding().Left - row.GetLayoutPadding().Right, 1.0f)
        << "the field does not take the row's width";
}

// The value of each axis box, in the order of kAxisBoxes.
float AxisValue(std::size_t axis)
{
    const float values[] = {kLongAndNegativeValue.x, kLongAndNegativeValue.y, kLongAndNegativeValue.z};
    return values[axis];
}

// True when `text`, as the fit measures it, fits the room in which the box paints its text whole, with the fit's
// clearance (scale 1).
bool BoxHoldsText(InspectorLayoutFixture& fixture, const UIElement& box, const std::string& text)
{
    return FitWidth(fixture, box, text) <= ContentWidth(box) + RestLead(box) - Clearance(box) + kMeasureEpsilonPx;
}

bool EveryBoxHoldsItsWholeValue(InspectorLayoutFixture& fixture, Vector3Field& field)
{
    for (std::size_t axis = 0; axis < std::size(kAxisBoxes); ++axis)
    {
        const UIElement* box = PartBox(field, kAxisBoxes[axis]);
        if (!box || !BoxHoldsText(fixture, *box, FormatFixedAdaptive(AxisValue(axis))))
            return false;
    }
    return true;
}

// True when no box shows a cut: every text is a whole or short form of its value, with no ellipsis.
bool NoBoxShowsACut(InspectorLayoutFixture& /*fixture*/, Vector3Field& field)
{
    for (const char* axis : kAxisBoxes)
    {
        if (EndsInEllipsis(ShownText(field, axis)))
            return false;
    }
    return true;
}

// True when the row keeps its field beside the caption and no box shows a cut.
bool RowIsBesideItsCaption(InspectorLayoutFixture& fixture, Vector3Field& field)
{
    const Vector3Row* row = RowOf(field);
    return row && !IsStacked(*row) && NoBoxShowsACut(fixture, field);
}

// True when the row keeps its field beside the caption, whatever its boxes show.
bool RowIsBeside(InspectorLayoutFixture& /*fixture*/, Vector3Field& field)
{
    const Vector3Row* row = RowOf(field);
    return row && !IsStacked(*row);
}

// True when `holds` is true for the row in `host` at `inspectorWidth` in both cell forms; a Transform row has one.
template <typename Predicate>
bool RowHoldsAt(uint32_t inspectorWidth, Predicate holds, RowHost host = RowHost::SectionBody,
                const Rendering::Vector3& value = kLongAndNegativeValue, EditorSheets* sheets = nullptr)
{
    for (const char* fieldClass : {static_cast<const char*>(nullptr), "inspector-vector3"})
    {
        if (host == RowHost::Transform && !fieldClass)
            continue;
        InspectorLayoutFixture fixture;
        fixture.ReuseSheets = sheets;
        Vector3Field* field = LayOutInspectorRow(fixture, inspectorWidth, fieldClass, host, value);
        if (!field || !holds(fixture, *field))
            return false;
    }
    return true;
}

// The narrowest Inspector width at which `holds` is true for the row in `host`, found by halving the searched widths;
// `holds` stays true at every wider width. Zero when it is not true at the widest searched width.
template <typename Predicate>
uint32_t NarrowestInspectorWhere(Predicate holds, RowHost host = RowHost::SectionBody,
                                 const Rendering::Vector3& value = kLongAndNegativeValue)
{
    EditorSheets sheets;
    if (!RowHoldsAt(kWidestSearchedPx, holds, host, value, &sheets))
        return 0;
    if (RowHoldsAt(kNarrowestSearchedPx, holds, host, value, &sheets))
        return kNarrowestSearchedPx;
    uint32_t fails = kNarrowestSearchedPx;
    uint32_t passes = kWidestSearchedPx;
    while (passes - fails > 1)
    {
        const uint32_t middle = fails + (passes - fails) / 2;
        if (RowHoldsAt(middle, holds, host, value, &sheets))
            passes = middle;
        else
            fails = middle;
    }
    return passes;
}

// The row at `inspectorWidth` in both cell forms is stacked as `stacked` says. Stacked, the field lies under its
// caption across the row.
void ExpectRowLayoutAt(uint32_t inspectorWidth, bool stacked)
{
    for (const char* fieldClass : {static_cast<const char*>(nullptr), "inspector-vector3"})
    {
        SCOPED_TRACE(fieldClass ? fieldClass : "plain value cell");
        InspectorLayoutFixture fixture;
        Vector3Field* field = LayOutInspectorRow(fixture, inspectorWidth, fieldClass);
        ASSERT_NE(field, nullptr) << fixture.Diagnostic;
        const Vector3Row* row = RowOf(*field);
        ASSERT_NE(row, nullptr);
        EXPECT_EQ(IsStacked(*row), stacked);
        if (stacked)
            ExpectFieldUnderItsCaption(*row, *field);
    }
}

// Lays the fixture's tree out again in an Inspector `inspectorWidth` px wide and returns whether `row` is stacked
// after one solve. The next solves must keep that state: a row that changes its state again flips.
bool StackedAfterOneSolve(InspectorLayoutFixture& fixture, const Vector3Row& row, uint32_t inspectorWidth)
{
    constexpr int kSolvesAfter = 3;
    fixture.SolveAtWidth(inspectorWidth - kInspectorScrollBarPx);
    const bool stacked = IsStacked(row);
    for (int solve = 0; solve < kSolvesAfter; ++solve)
    {
        fixture.SolveAtWidth(inspectorWidth - kInspectorScrollBarPx);
        EXPECT_EQ(IsStacked(row), stacked) << "the row flips at " << inspectorWidth << " px";
    }
    return stacked;
}

} // namespace

// The fixture lays the row out where the editor's Inspector does (read from the editor at 248 and 319 px: the row
// starts 36 px in and is 70 px narrower than the panel), so a width that a test gives holds in the editor.
TEST(Vector3FieldLayout, TheFixtureLaysTheRowOutAsTheEditorsInspectorDoes)
{
    for (const uint32_t width : {248u, 319u})
    {
        SCOPED_TRACE(width);
        InspectorLayoutFixture fixture;
        Vector3Field* field = LayOutInspectorRow(fixture, width, "inspector-vector3");
        if (!field)
            GTEST_SKIP() << fixture.Diagnostic;
        const UIElement* row = RowOf(*field);
        ASSERT_NE(row, nullptr);
        EXPECT_NEAR(row->GetLayoutX(), 36.0f, 1.0f);
        EXPECT_NEAR(row->GetLayoutWidth(), static_cast<float>(width) - 70.0f, 1.0f);
    }
}

// From the narrowest width whose boxes hold the measured texts of the three whole values, every box shows its value
// whole and no part lies over another; one pixel narrower, a box shows a shorter form. The width is found from the
// text measure and recorded in the test's XML.
TEST(Vector3FieldLayout, FromTheWholeValuesWidthEveryBoxShowsItsValueWhole)
{
    InspectorLayoutFixture probe;
    if (!LayOutInspectorRow(probe, kWidestSearchedPx, "inspector-vector3"))
        GTEST_SKIP() << probe.Diagnostic;
    const uint32_t wholeValues = NarrowestInspectorWhere(EveryBoxHoldsItsWholeValue);
    ASSERT_GT(wholeValues, kNarrowestSearchedPx) << "the whole values are not held at any searched width";
    RecordProperty("wholeValuesInspectorPx", static_cast<int>(wholeValues));
    ExpectInspectorRowAt(wholeValues, /*wholeValues=*/true);

    bool anyShorter = false;
    for (const uint32_t width : {wholeValues, wholeValues - 1})
    {
        InspectorLayoutFixture fixture;
        Vector3Field* field = LayOutInspectorRow(fixture, width, "inspector-vector3");
        ASSERT_NE(field, nullptr);
        for (std::size_t axis = 0; axis < std::size(kAxisBoxes); ++axis)
        {
            const bool whole = ShownText(*field, kAxisBoxes[axis]) == FormatFixedAdaptive(AxisValue(axis));
            if (width == wholeValues)
                EXPECT_TRUE(whole) << kAxisBoxes[axis] << " at " << width << ": " << ShownText(*field, kAxisBoxes[axis]);
            else
                anyShorter = anyShorter || !whole;
        }
    }
    EXPECT_TRUE(anyShorter) << "one pixel narrower, every box still shows its whole value";
}

// The row keeps its field beside the caption from the narrowest width that holds the caption and the field's constant
// need beside it; there no box shows a cut and no part lies over another. One pixel narrower the row puts the field
// under its caption, across the row. The width comes from the row's own decision and is recorded in the XML.
TEST(Vector3FieldLayout, TheRowStacksItsFieldUnderTheCaptionWhenTheBoxesCannotShowTheirValuesBesideIt)
{
    InspectorLayoutFixture probe;
    if (!LayOutInspectorRow(probe, kWidestSearchedPx, "inspector-vector3"))
        GTEST_SKIP() << probe.Diagnostic;
    const uint32_t beside = NarrowestInspectorWhere(RowIsBesideItsCaption);
    ASSERT_GT(beside, kNarrowestSearchedPx) << "the row is beside its caption at no searched width";
    RecordProperty("besideInspectorPx", static_cast<int>(beside));

    ExpectRowLayoutAt(beside, /*stacked=*/false);
    ExpectInspectorRowAt(beside, /*wholeValues=*/false);
    EXPECT_TRUE(RowHoldsAt(beside, NoBoxShowsACut)) << "beside its caption at " << beside << " px a box shows a cut";
    ExpectRowLayoutAt(beside - 1, /*stacked=*/true);
}

// Stacked, the row shows every value with no cut down to a width the test finds and records; below it a box shows a
// start of its value and the ellipsis. At 319 px the row is stacked and shows a K form of X, "0.5" and "-0.001"; at 248 px it
// is stacked and no part lies over another.
TEST(Vector3FieldLayout, StackedTheBoxesShowTheirValuesAcrossTheRow)
{
    InspectorLayoutFixture probe;
    if (!LayOutInspectorRow(probe, kWidestSearchedPx, "inspector-vector3"))
        GTEST_SKIP() << probe.Diagnostic;
    const uint32_t noCut = NarrowestInspectorWhere(NoBoxShowsACut);
    ASSERT_GT(noCut, 0u);
    RecordProperty("stackedNoCutInspectorPx", static_cast<int>(noCut));

    ExpectRowLayoutAt(319u, /*stacked=*/true);
    InspectorLayoutFixture fixture;
    Vector3Field* field = LayOutInspectorRow(fixture, 319u, "inspector-vector3");
    ASSERT_NE(field, nullptr);
    const std::string x = ShownText(*field, "vector3-component-x");
    EXPECT_TRUE(!x.empty() && x.back() == 'K' && !EndsInEllipsis(x)) << x;
    EXPECT_EQ(ShownText(*field, "vector3-component-y"), FormatFixedAdaptive(kLongAndNegativeValue.y));
    EXPECT_EQ(ShownText(*field, "vector3-component-z"), FormatFixedAdaptive(kLongAndNegativeValue.z));

    for (const uint32_t width : {noCut, 248u})
    {
        SCOPED_TRACE(width);
        ExpectRowLayoutAt(width, /*stacked=*/true);
        ExpectInspectorRowAt(width, /*wholeValues=*/false);
    }
    if (noCut > kNarrowestSearchedPx)
        EXPECT_FALSE(RowHoldsAt(noCut - 1, NoBoxShowsACut)) << "one pixel under the found width no box shows a cut";
}

// A whole value keeps the fit's clearance of 2 px inside the mask that the renderer snaps to whole pixels, at box
// widths that fall between pixels (the Z box of the row beside its caption at 403 px is 45.67 px) and at x positions
// that move the mask to the left of the layout's edge. A text on the border would read as a cut one.
TEST(Vector3FieldLayout, AWholeValueKeepsItsClearanceInsideTheMaskTheRendererSnaps)
{
    constexpr float kBoxWidthsPx[] = {45.0f, 45.671875f, 46.0f, 47.25f};
    constexpr float kOffsetsPx[] = {0.0f, 0.25f, 0.5f, 0.75f};
    const float values[] = {kLongAndNegativeValue.x, kLongAndNegativeValue.z};
    EditorSheets sheets;
    bool anyMaskSnapsLeft = false;
    for (const float boxPx : kBoxWidthsPx)
    {
        for (const float offset : kOffsetsPx)
        {
            for (const float value : values)
            {
                SCOPED_TRACE(std::to_string(boxPx) + " px at +" + std::to_string(offset) + ", " +
                             std::to_string(value));
                auto vector = std::make_unique<UIElement>();
                vector->AddClass("vector3-field");
                vector->AddClass("inspector-vector3");
                auto cell = std::make_unique<UIElement>();
                cell->AddClass("inspector-field");
                cell->Style().Set(Style::MarginLeft, StyleLength::Px(offset));
                auto field = std::make_unique<FloatField>();
                field->SetValue(value);
                FloatField* raw = field.get();
                cell->AddChild(std::move(field));
                vector->AddChild(std::move(cell));
                UIElement* editor = FindByClass(raw, "float-field-input");
                ASSERT_NE(editor, nullptr);
                editor->Style().Set(Style::Width, StyleLength::Px(boxPx));

                InspectorLayoutFixture fixture;
                fixture.ReuseSheets = &sheets;
                fixture.ExtraSheets = {"Assets/UI/theme/widgets.css",
                                       GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/FloatField.css"};
                if (!fixture.Build(std::move(vector)))
                    GTEST_SKIP() << fixture.Diagnostic;
                ASSERT_NEAR(editor->GetLayoutWidth(), boxPx, 1.0f / 64.0f) << "the layout rounded the box width";

                const ResolvedStyle& style = editor->GetResolvedStyle();
                const float maskRight =
                    editor->GetLayoutX() + editor->GetLayoutWidth() - style.Layout.BorderWidth.Right;
                anyMaskSnapsLeft = anyMaskSnapsLeft || std::round(maskRight) < maskRight;
                const std::string shown = dynamic_cast<TextInput*>(editor)->GetValue();
                EXPECT_TRUE(BoxHoldsText(fixture, *editor, shown))
                    << "\"" << shown << "\" (" << FitWidth(fixture, *editor, shown) << " px) leaves less than "
                    << NumberDisplayFit::kRightClearancePx << " px in a snapped room of " << ContentWidth(*editor)
                    << " px";
            }
        }
    }
    EXPECT_TRUE(anyMaskSnapsLeft) << "no x moved the mask to the left: the test checks nothing the snap changes";
}

// A stacked row lies under its caption in every host of a row, not only in an Inspector section's body: the particle
// stack's parameter rows are in a component section, and the material's custom properties in a material section.
TEST(Vector3FieldLayout, AStackedRowPutsItsFieldUnderTheCaptionOutsideASectionBody)
{
    constexpr uint32_t kNarrowInspectorPx = 300;
    const struct
    {
        RowHost Host;
        const char* FieldClass;
        const char* Name;
    } hosts[] = {{RowHost::ComponentSection, "inspector-vector3", "particle parameter row"},
                 {RowHost::MaterialSection, nullptr, "material custom property row"}};
    for (const auto& host : hosts)
    {
        SCOPED_TRACE(host.Name);
        InspectorLayoutFixture fixture;
        Vector3Field* field = LayOutInspectorRow(fixture, kNarrowInspectorPx, host.FieldClass, host.Host);
        if (!field)
            GTEST_SKIP() << fixture.Diagnostic;
        const Vector3Row* row = RowOf(*field);
        ASSERT_NE(row, nullptr);
        ASSERT_TRUE(IsStacked(*row)) << "the boxes fit beside the caption at " << kNarrowInspectorPx << " px";
        ExpectFieldUnderItsCaption(*row, *field);
        ExpectPartsFollowInsideTheCell(*field, field->GetLayoutX() + field->GetLayoutWidth());
    }
}

namespace
{
// The two kinds of row that the sweep and the value tests run: an Inspector label cell row and a Transform row.
struct RowKind
{
    RowHost Host;
    const char* Name;
};
constexpr RowKind kRowKinds[] = {{RowHost::SectionBody, "label cell row"}, {RowHost::Transform, "Transform row"}};
} // namespace

// The state of a row depends on the width alone: across its switch in one pixel steps, a row that comes from a wide
// Inspector and one that comes from a narrow one have the same state at each width after one solve, stacked under the
// switch and beside from it, and keep it for three more solves.
TEST(Vector3FieldLayout, AcrossTheSwitchTheStateIsTheSameFromAWideAndANarrowStart)
{
    constexpr uint32_t kWideInspectorPx = 600;
    constexpr uint32_t kNarrowInspectorPx = 300;
    constexpr uint32_t kStepsEachSidePx = 4;
    for (const RowKind& kind : kRowKinds)
    {
        SCOPED_TRACE(kind.Name);
        InspectorLayoutFixture probe;
        if (!LayOutInspectorRow(probe, kWideInspectorPx, "inspector-vector3", kind.Host))
            GTEST_SKIP() << probe.Diagnostic;
        const uint32_t beside = NarrowestInspectorWhere(RowIsBeside, kind.Host);
        ASSERT_GT(beside, kNarrowInspectorPx + kStepsEachSidePx) << "the row is beside at " << kNarrowInspectorPx;
        ASSERT_LT(beside + kStepsEachSidePx, kWideInspectorPx) << "the row is stacked at " << kWideInspectorPx;
        RecordProperty(kind.Host == RowHost::Transform ? "transformBesideInspectorPx" : "labelCellBesideInspectorPx",
                       static_cast<int>(beside));

        InspectorLayoutFixture fromWide;
        Vector3Field* wideField = LayOutInspectorRow(fromWide, kWideInspectorPx, "inspector-vector3", kind.Host);
        InspectorLayoutFixture fromNarrow;
        Vector3Field* narrowField = LayOutInspectorRow(fromNarrow, kNarrowInspectorPx, "inspector-vector3", kind.Host);
        ASSERT_TRUE(wideField && narrowField);
        const Vector3Row* wideRow = RowOf(*wideField);
        const Vector3Row* narrowRow = RowOf(*narrowField);
        ASSERT_TRUE(wideRow && narrowRow);
        for (uint32_t step = 0; step <= 2 * kStepsEachSidePx; ++step)
        {
            const uint32_t narrowing = beside + kStepsEachSidePx - step;
            const uint32_t widening = beside - kStepsEachSidePx + step;
            EXPECT_EQ(StackedAfterOneSolve(fromWide, *wideRow, narrowing), narrowing < beside)
                << "narrowed to " << narrowing << " px";
            EXPECT_EQ(StackedAfterOneSolve(fromNarrow, *narrowRow, widening), widening < beside)
                << "widened to " << widening << " px";
        }
    }
}

// No value moves a row: at one pixel under the switch (stacked) and at the switch (beside), a short value, a long one
// and a mixed axis leave the row in its state after one solve.
TEST(Vector3FieldLayout, AValueChangeAtAFixedWidthLeavesTheRowWhereItIs)
{
    constexpr uint32_t kWideInspectorPx = 600;
    const Rendering::Vector3 shortValue(0.5f, 0.5f, 0.5f);
    for (const RowKind& kind : kRowKinds)
    {
        SCOPED_TRACE(kind.Name);
        InspectorLayoutFixture probe;
        if (!LayOutInspectorRow(probe, kWideInspectorPx, "inspector-vector3", kind.Host))
            GTEST_SKIP() << probe.Diagnostic;
        const uint32_t beside = NarrowestInspectorWhere(RowIsBeside, kind.Host);
        for (const uint32_t width : {beside - 1, beside})
        {
            SCOPED_TRACE(width);
            const bool stacked = width < beside;
            InspectorLayoutFixture fixture;
            Vector3Field* field = LayOutInspectorRow(fixture, width, "inspector-vector3", kind.Host);
            ASSERT_NE(field, nullptr);
            const Vector3Row* row = RowOf(*field);
            ASSERT_NE(row, nullptr);
            ASSERT_EQ(IsStacked(*row), stacked);
            field->SetValue(shortValue);
            EXPECT_EQ(StackedAfterOneSolve(fixture, *row, width), stacked) << "a short value moved the row";
            field->SetValue(kLongAndNegativeValue);
            EXPECT_EQ(StackedAfterOneSolve(fixture, *row, width), stacked) << "a long value moved the row";
            auto* xAxis = dynamic_cast<FloatField*>(FindByClass(field, "vector3-component-x"));
            ASSERT_NE(xAxis, nullptr);
            xAxis->SetMixed();
            EXPECT_EQ(StackedAfterOneSolve(fixture, *row, width), stacked) << "a mixed axis moved the row";
        }
    }
}

// Each host switches where the one rule says: beside from the narrowest width that holds the caption by its own rule
// and the field's widest short forms, which show there with no cut. A row with short values switches at the same width,
// so the rows of one column switch together. A long value under 1000 has no short form: it is no reason to stack, and
// beside the caption at the switch it shows its leading digits and the cut mark.
TEST(Vector3FieldLayout, EveryHostSwitchesWhereItsWidestShortFormsFitAndALongValueUnderOneThousandShowsCut)
{
    constexpr uint32_t kWideInspectorPx = 600;
    // Short forms of the widest kinds: three digits and a suffix, and a scientific form on each side of 1.
    const Rendering::Vector3 widestValues(-888000.0f, -8e37f, -8e-38f);
    const Rendering::Vector3 shortValues(0.0f, 1.0f, 0.5f);
    // Values under 1000 with more digits than a box beside the caption holds at the switch.
    const Rendering::Vector3 longValues(-123.4567f, -987.6543f, 0.123457f);
    const struct
    {
        RowHost Host;
        const char* FieldClass;
        const char* Name;
    } hosts[] = {{RowHost::SectionBody, "inspector-vector3", "label cell row"},
                 {RowHost::Transform, "inspector-vector3", "Transform row"},
                 {RowHost::ComponentSection, "inspector-vector3", "particle parameter row"},
                 {RowHost::MaterialSection, nullptr, "material custom property row"}};
    for (const auto& host : hosts)
    {
        SCOPED_TRACE(host.Name);
        InspectorLayoutFixture probe;
        if (!LayOutInspectorRow(probe, kWideInspectorPx, host.FieldClass, host.Host))
            GTEST_SKIP() << probe.Diagnostic;
        const uint32_t besideWidest = NarrowestInspectorWhere(RowIsBeside, host.Host, widestValues);
        const uint32_t besideShort = NarrowestInspectorWhere(RowIsBeside, host.Host, shortValues);
        ASSERT_GT(besideWidest, kNarrowestSearchedPx);
        EXPECT_EQ(besideShort, besideWidest) << "the values moved the switch";

        InspectorLayoutFixture fixture;
        Vector3Field* field = LayOutInspectorRow(fixture, besideWidest, host.FieldClass, host.Host, widestValues);
        ASSERT_NE(field, nullptr);
        EXPECT_TRUE(NoBoxShowsACut(fixture, *field))
            << "beside at " << besideWidest << " px: " << ShownText(*field, "vector3-component-x") << ", "
            << ShownText(*field, "vector3-component-y") << ", " << ShownText(*field, "vector3-component-z");
        ExpectEveryBoxShowsItsText(fixture, *field, /*wholeValues=*/false);

        InspectorLayoutFixture longFixture;
        Vector3Field* longField = LayOutInspectorRow(longFixture, besideWidest, host.FieldClass, host.Host, longValues);
        ASSERT_NE(longField, nullptr);
        EXPECT_TRUE(RowIsBeside(longFixture, *longField)) << "a long value under 1000 stacked the row";
        const std::string x = ShownText(*longField, "vector3-component-x");
        EXPECT_TRUE(x.starts_with("-12") && EndsInEllipsis(x)) << "X shows \"" << x << "\"";
        ExpectEveryBoxShowsItsText(longFixture, *longField, /*wholeValues=*/false);
    }
}

// At the narrowest width a box gives up to 4 px of its left padding before a form becomes a cut, and a cut takes the
// same 4 px before it drops a digit: in an Inspector 248 px wide the stacked boxes show "-12K" for -12 345.678,
// "2.25" whole and "0.1…" for 0.125, with the fit's clearance at the right.
TEST(Vector3FieldLayout, AtTheNarrowestWidthABoxGivesItsLeftPaddingBeforeAFormIsCutOrACutDropsADigit)
{
    constexpr uint32_t kNarrowestInspectorPx = 248;
    const struct
    {
        Rendering::Vector3 Value;
        const char* Axis;
        std::string Shown;
    } cases[] = {{kLongAndNegativeValue, "vector3-component-x", "-12K"},
                 {Rendering::Vector3(12345.678f, 2.25f, 0.125f), "vector3-component-y", "2.25"},
                 {Rendering::Vector3(12345.678f, 2.25f, 0.125f), "vector3-component-z", "0.1" + kEllipsis}};
    for (const auto& c : cases)
    {
        SCOPED_TRACE(c.Shown);
        InspectorLayoutFixture fixture;
        Vector3Field* field =
            LayOutInspectorRow(fixture, kNarrowestInspectorPx, "inspector-vector3", RowHost::SectionBody, c.Value);
        if (!field)
            GTEST_SKIP() << fixture.Diagnostic;
        EXPECT_EQ(ShownText(*field, c.Axis), c.Shown);
        const UIElement* box = PartBox(*field, c.Axis);
        ASSERT_NE(box, nullptr);
        EXPECT_TRUE(BoxHoldsText(fixture, *box, ShownText(*field, c.Axis)));
        EXPECT_LE(RestLead(*box), NumberDisplayFit::kLeftPaddingGivenPx + kMeasureEpsilonPx);
    }
}

// Stacked, every Vector3 row lies on one grid: a Transform row and a label cell row of one width put their axis
// letters and their boxes at the same x and the same widths.
TEST(Vector3FieldLayout, StackedTransformAndLabelCellRowsShareOneGrid)
{
    constexpr uint32_t kNarrowInspectorPx = 300;
    InspectorLayoutFixture labelFixture;
    Vector3Field* labelField = LayOutInspectorRow(labelFixture, kNarrowInspectorPx, "inspector-vector3");
    if (!labelField)
        GTEST_SKIP() << labelFixture.Diagnostic;
    InspectorLayoutFixture transformFixture;
    Vector3Field* transformField =
        LayOutInspectorRow(transformFixture, kNarrowInspectorPx, "inspector-vector3", RowHost::Transform);
    ASSERT_NE(transformField, nullptr);
    ASSERT_TRUE(IsStacked(*RowOf(*labelField)));
    ASSERT_TRUE(IsStacked(*RowOf(*transformField)));
    for (const char* part : kAxisParts)
    {
        SCOPED_TRACE(part);
        const UIElement* labelPart = FindByClass(labelField, part);
        const UIElement* transformPart = FindByClass(transformField, part);
        ASSERT_TRUE(labelPart && transformPart);
        EXPECT_NEAR(transformPart->GetLayoutX(), labelPart->GetLayoutX(), kTolerancePx);
        EXPECT_NEAR(transformPart->GetLayoutWidth(), labelPart->GetLayoutWidth(), kTolerancePx);
    }
}

// A Vec3 constant node at the canvas's lowest zoom. The graph sheet gives every value box its
// zoom-scaled inset and no vertical padding; the shared Vector3 rule must not replace them.
TEST(Vector3FieldLayout, OnAGraphNodeAtTheLowestZoomTheBoxesKeepTheGraphInsetAndFit)
{
    UIRegistration::RegisterBuiltInControls();
    constexpr float kZoom = GraphCanvas::kMinZoom;
    auto layer = std::make_unique<UIElement>();
    layer->AddClass("graph-node-layer");
    layer->AddClass("graph-z0");
    layer->Style().SetCustom(HashStringId("--length-scale"), std::to_string(kZoom));
    GraphNodePool pool(layer.get(), nullptr);
    GraphPortedNode* node = pool.Acquire();
    ASSERT_NE(node, nullptr);
    Graph::Node model;
    model.Id = "vec3-0";
    model.TypeId = "Vec3Constant";
    model.Parameters["x"] = kLongAndNegativeValue.x;
    model.Parameters["y"] = kLongAndNegativeValue.y;
    model.Parameters["z"] = kLongAndNegativeValue.z;
    node->BindModel(model, Graph::kKindIdMaterial, GraphNodeVisualState{false, false, false, false, false});
    node->SetGraphRect({0.0f, 0.0f, GraphNodeMetrics::kNodeWidth * kZoom, GraphNodeMetrics::kNodeHeight * kZoom});
    auto* field = dynamic_cast<Vector3Field*>(FindByClass(node, "vector3-field"));
    ASSERT_NE(field, nullptr) << "the Vec3 constant node shows no Vector3 field";

    InspectorLayoutFixture fixture;
    fixture.ExtraSheets = {"Assets/UI/theme/widgets.css", "Assets/UI/theme/node-graph.css",
                           GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/FloatField.css"};
    if (!fixture.Build(std::move(layer)))
        GTEST_SKIP() << fixture.Diagnostic;

    const float inset = GraphNodeMetrics::kValueBoxInsetGraph * kZoom;
    for (const char* axis : kAxisBoxes)
    {
        const UIElement* box = PartBox(*field, axis);
        ASSERT_NE(box, nullptr) << axis;
        const ResolvedStyle& style = box->GetResolvedStyle();
        EXPECT_NEAR(style.Layout.Padding.Left, inset, 0.01f) << axis << " lost the graph's zoom-scaled inset";
        EXPECT_NEAR(style.Layout.Padding.Right, inset, 0.01f) << axis << " lost the graph's zoom-scaled inset";
        EXPECT_EQ(style.Layout.Padding.Top, 0.0f) << axis << " pads vertically past the port row";
        EXPECT_EQ(style.Layout.Padding.Bottom, 0.0f) << axis << " pads vertically past the port row";
    }
    ExpectPartsFollowInsideTheCell(*field, field->GetLayoutX() + field->GetLayoutWidth());
    // A node's chips do not wrap: a value too wide for its chip ends in an ellipsis.
    ExpectEveryBoxShowsItsText(fixture, *field, /*wholeValues=*/false);
}

// On a graph node the Vector3 padding rule ties with the graph's value-box rule; the sheet that theme.css loads later
// wins, so the graph sheet must load after the widgets sheet.
TEST(Vector3FieldLayout, TheGraphSheetLoadsAfterTheWidgetsSheet)
{
    const std::string theme = InspectorLayoutTesting::ReadEditorFile("Assets/UI/theme.css");
    ASSERT_FALSE(theme.empty()) << "theme.css did not read";
    const size_t widgets = theme.find("@import \"theme/widgets.css\";");
    const size_t graph = theme.find("@import \"theme/node-graph.css\";");
    ASSERT_NE(widgets, std::string::npos) << "theme.css does not import the widgets sheet";
    ASSERT_NE(graph, std::string::npos) << "theme.css does not import the graph sheet";
    EXPECT_GT(graph, widgets) << "the graph sheet loads before the widgets sheet, so a node takes the inspector's padding";
}
