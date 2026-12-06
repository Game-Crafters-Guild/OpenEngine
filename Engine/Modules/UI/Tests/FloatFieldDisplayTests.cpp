#include <gtest/gtest.h>

#include "Input/KeyCodes.h"
#include "Rendering/Text/FontAtlas.h"
#include "Rendering/Text/TextLayout.h"
#include "Types/StringId.h"
#include "Types/StringUtils.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/IntField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/NumberDisplayFit.h"
#include "UI/Controls/TextField.h"
#include "UI/Controls/Vector3Field.h"
#include "UI/StyleProperties.h"
#include "UI/UIManager.h"
#include "UI/UIScaleSettings.h"
#include "SharedHeadlessDevice.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <memory>
#include <string>

using namespace GameEngine;

namespace GameEngine {
// Reads the counts of the text measures and the choices that the number fields' display fit made.
struct NumberDisplayFitTestAccess
{
    static uint64 TextMeasureCount() { return NumberDisplayFit::TextMeasureCount(); }
    static uint64 ChoiceCount() { return NumberDisplayFit::ChoiceCount(); }
};
} // namespace GameEngine

namespace {

using GameEngine::operator""_sid;

constexpr float kLowest = std::numeric_limits<float>::lowest();
constexpr float kFrameSeconds = 1.0f / 60.0f;
// A room this much wider than a text holds it whatever the snap of the mask to whole pixels takes (half a pixel).
constexpr float kRoomSparePx = 0.75f;

TextInput* FindEditor(UIElement& field)
{
    for (const auto& child : field.GetChildren())
    {
        if (auto* editor = dynamic_cast<TextInput*>(child.get()))
            return editor;
    }
    return nullptr;
}

std::string ShownText(UIElement& field)
{
    TextInput* editor = FindEditor(field);
    return editor ? editor->GetValue() : std::string();
}

// Deletes the text with the keys a person uses.
void ClearText(TextInput& editor)
{
    editor.OnKey(Input::kKeyCode_End, 0, nullptr);
    for (int i = 0; i < 64 && !editor.GetValue().empty(); ++i)
        editor.OnKey(Input::kKeyCode_Backspace, 0, nullptr);
}

void Type(TextInput& editor, const std::string& text)
{
    for (const char c : text)
        editor.OnChar(static_cast<unsigned int>(c));
}

enum class HostWrite
{
    SetValue,
    SetValueWithoutNotify
};

void WriteAsHost(FloatField& field, float value, HostWrite write)
{
    if (write == HostWrite::SetValue)
        field.SetValue(value);
    else
        field.SetValueWithoutNotify(value);
}

enum class EditEnd
{
    Escape,
    RefusedText
};

// Ends the edit with Escape, or with a text past the float range and Enter.
void EndEdit(TextInput& editor, EditEnd end)
{
    if (end == EditEnd::Escape)
    {
        editor.OnKey(Input::kKeyCode_Escape, 0, nullptr);
        return;
    }
    ClearText(editor);
    Type(editor, "1e39");
    editor.OnKey(Input::kKeyCode_Enter, 0, nullptr);
}

std::string CaseName(HostWrite write, EditEnd end)
{
    return std::string(write == HostWrite::SetValue ? "SetValue" : "SetValueWithoutNotify") + ", " +
           (end == EditEnd::Escape ? "Escape" : "refused text");
}

// How an edit ends after a host wrote the typed value back from the field's ValueChanging.
enum class WriteBackEnd
{
    Escape,
    RefusedText,
    Enter,
    Blur
};

// The refused text is "abc" after the typed text: no prefix of it parses, so the host does not write it back. The
// blur is the caller's last step for every case, so the blur case does nothing here.
void EndWriteBackEdit(TextInput& editor, WriteBackEnd end)
{
    if (end == WriteBackEnd::RefusedText)
        Type(editor, "abc");
    if (end == WriteBackEnd::Escape)
        editor.OnKey(Input::kKeyCode_Escape, 0, nullptr);
    else if (end != WriteBackEnd::Blur)
        editor.OnKey(Input::kKeyCode_Enter, 0, nullptr);
}

const char* WriteBackEndName(WriteBackEnd end)
{
    switch (end)
    {
    case WriteBackEnd::Escape:
        return "Escape";
    case WriteBackEnd::RefusedText:
        return "refused text";
    case WriteBackEnd::Enter:
        return "Enter";
    case WriteBackEnd::Blur:
        return "blur";
    }
    return "";
}

// The right edge of the glyph quads of `text` from its start, as the number fields' fit measures it.
float FitWidth(Rendering::Text::FontAtlas& font, const std::string& text, float pixelSize, float letterSpacingPx)
{
    constexpr uint32_t kShapeColor = 0xFF000000u;
    Rendering::Text::FontAtlas::ShapeResult shaped;
    font.ShapeText(text, pixelSize, shaped, kShapeColor, letterSpacingPx);
    float right = 0.0f;
    for (const Rendering::Text::FontAtlas::GlyphPlacement& glyph : shaped.glyphs)
        right = std::max(right, glyph.x + glyph.width);
    return right;
}

FloatField* FindXAxisField(Vector3Field& vector)
{
    for (const auto& child : vector.GetChildren())
    {
        if (child->HasClass("vector3-component-x"))
            return dynamic_cast<FloatField*>(child.get());
    }
    return nullptr;
}

// One number field laid out with the default font, so it fits its text to its editor's box. The widths are logical px.
template <typename TField>
struct LaidOutField
{
    static constexpr uint32_t kViewportPx = 400;

    UIManager Ui;
    TField* Field = nullptr;
    TextInput* Editor = nullptr;
    Rendering::Text::FontAtlas* Font = nullptr;
    float ContentScale = 1.0f;

    explicit LaidOutField(Rendering::IDevice* device) : Ui(device) {}

    // False when no font is staged: the field cannot fit its text.
    bool Build(float contentScale)
    {
        ContentScale = contentScale;
        SetViewport(kViewportPx);
        if (contentScale != 1.0f)
            Ui.SetScaleSettings({UI::UIScaleMode::Height, static_cast<float>(kViewportPx), static_cast<float>(kViewportPx)});
        auto root = std::make_unique<UIElement>();
        auto owned = std::make_unique<TField>();
        Field = owned.get();
        root->AddChild(std::move(owned));
        Ui.SetRoot(std::move(root));
        Editor = FindEditor(*Field);
        Ui.Update(kFrameSeconds, /*interactive=*/false);
        Font = Ui.GetDefaultFontAtlas();
        return Font && Editor;
    }

    // The viewport in logical px; the layout solves again at the next update.
    void SetViewport(uint32_t logicalPx)
    {
        const auto devicePx = static_cast<uint32_t>(static_cast<float>(logicalPx) * ContentScale);
        Ui.SetLayoutSizeOverride(devicePx, devicePx);
    }

    // The width of `text` as the renderer measures it, at the device font size, in logical px.
    float Measure(const std::string& text) const
    {
        const ResolvedStyle& style = Editor->GetResolvedStyle();
        const float pixelSize = std::max(1.0f, style.Visual.FontSize * ContentScale);
        return FitWidth(*Font, text, pixelSize, style.Visual.LetterSpacing * ContentScale) / ContentScale;
    }

    float BorderWidth() const
    {
        const ResolvedStyle& style = Editor->GetResolvedStyle();
        return style.Layout.BorderWidth.Left + style.Layout.BorderWidth.Right;
    }

    // The editor's width for a fit room `room` px wide: the text starts after the left border and padding, the
    // renderer masks it at the inner edge of the right border, and the fit keeps its clearance before that edge.
    void SetTextRoom(float room)
    {
        const ResolvedStyle& style = Editor->GetResolvedStyle();
        Editor->Style().Set(Style::Width, StyleLength::Px(style.Layout.Padding.Left + BorderWidth() + room +
                                                          NumberDisplayFit::RightClearance(style.Layout.Padding.Right)));
    }

    // The text the field shows at rest for `value` after a layout pass.
    template <typename TValue>
    std::string Show(TValue value)
    {
        Field->SetValueWithoutNotify(value);
        Ui.Update(kFrameSeconds, /*interactive=*/false);
        return ShownText(*Field);
    }

    std::string Ellipsis() const { return std::string(Rendering::Text::TextLayout::EllipsisText(*Font)); }

    // Rests the pointer on the editor for a second of frames, past the hover delay, and returns the text of the
    // manager's own tooltip, or "" when it shows none. The pointer first leaves the field, so each call starts a hover.
    std::string HoverText()
    {
        constexpr float kAwayPx = static_cast<float>(kViewportPx) - 1.0f;
        Ui.OnMouseMove(kAwayPx, kAwayPx);
        Ui.Update(kFrameSeconds, /*interactive=*/true);
        Ui.OnMouseMove(Editor->GetLayoutX() + Editor->GetLayoutWidth() * 0.5f,
                       Editor->GetLayoutY() + Editor->GetLayoutHeight() * 0.5f);
        constexpr int kFrames = 60;
        for (int frame = 0; frame < kFrames; ++frame)
            Ui.Update(kFrameSeconds, /*interactive=*/true);
        UIElement* root = Ui.GetRootElement();
        const UIElement* bubble = root->FindById("ui-tooltip"_sid);
        const auto* text = dynamic_cast<const Label*>(root->FindById("ui-tooltip-text"_sid));
        if (!bubble || !text || bubble->GetLayoutX() < 0.0f || bubble->GetLayoutY() < 0.0f)
            return {};
        return text->GetText();
    }
};

bool EndsWith(const std::string& text, const std::string& end)
{
    return text.size() >= end.size() && text.compare(text.size() - end.size(), end.size(), end) == 0;
}

} // namespace

// An optional limit that is off is stored at the float limits. The field shows
// one word for it, never the 39 digits of the lowest float.
TEST(FloatFieldDisplayTests, ValuesAtTheFloatLimitsShowNone)
{
    for (const float value : {std::numeric_limits<float>::lowest(), std::numeric_limits<float>::max(),
                              -std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity()})
    {
        FloatField field;
        field.SetValueWithoutNotify(value);
        EXPECT_EQ(ShownText(field), "None") << value;
        EXPECT_EQ(field.GetValue(), value);
    }
}

TEST(FloatFieldDisplayTests, FixedDecimalPlacesAlsoShowNoneAtTheFloatLimits)
{
    FloatField field;
    field.SetFixedDecimalPlaces(2);
    field.SetValueWithoutNotify(std::numeric_limits<float>::lowest());
    EXPECT_EQ(ShownText(field), "None");
}

// Editing shows the exact value, so a focus and a blur never change it.
TEST(FloatFieldDisplayTests, EditingAnUnboundedValueShowsTheExactNumber)
{
    FloatField field;
    field.SetValueWithoutNotify(std::numeric_limits<float>::lowest());
    field.OnFocusChanged(true);
    float parsed = 0.0f;
    ASSERT_TRUE(FloatField::TryParseFloat(ShownText(field), parsed)) << ShownText(field);
    EXPECT_EQ(parsed, std::numeric_limits<float>::lowest());
    field.OnFocusChanged(false);
    EXPECT_EQ(ShownText(field), "None");
    EXPECT_EQ(field.GetValue(), std::numeric_limits<float>::lowest());
}

TEST(FloatFieldDisplayTests, LargeFiniteValuesStillShowANumber)
{
    FloatField field;
    field.SetValueWithoutNotify(1.0e30f);
    EXPECT_NE(ShownText(field), "None");
}

// The short form takes its tier from the rounded digits: a value that rounds to 1000 of one tier shows as 1 of the
// next tier, and above "T" in the scientific form. A field with no laid-out width shows two decimals.
TEST(FloatFieldDisplayTests, AShortFormThatRoundsToAThousandShowsTheNextTier)
{
    const struct
    {
        float Value;
        const char* Shown;
    } cases[] = {
        {999499.0f, "999.5K"},  {999999.0f, "1M"}, {-999999.0f, "-1M"}, {999999900.0f, "1B"},
        {999999900000.0f, "1T"}, {999997e9f, "1e+15"}, {-999997e9f, "-1e+15"}, {1e15f, "1e+15"},
    };
    for (const auto& c : cases)
    {
        FloatField field;
        field.SetValueWithoutNotify(c.Value);
        EXPECT_EQ(ShownText(field), c.Shown) << c.Value;
    }
}

// A laid-out box too narrow for "999.6K" tries the short form at two, one and zero decimals. The tier follows the
// digits at the precision that fits: 999 960 rounds to 1000 at one decimal, 999 600 at zero, and 999.7e12 at zero to
// "1e+15", which is wider than the box. A cut of a scientific form would drop its exponent, so it shows the ellipsis
// alone.
TEST(FloatFieldDisplayTests, ANarrowBoxTakesTheTierAfterRoundingAtEachPrecision)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";

    constexpr uint32_t kViewportPx = 400;
    UIManager ui(device);
    ui.SetLayoutSizeOverride(kViewportPx, kViewportPx);
    auto root = std::make_unique<UIElement>();
    auto owned = std::make_unique<FloatField>();
    FloatField* field = owned.get();
    root->AddChild(std::move(owned));
    ui.SetRoot(std::move(root));
    TextInput* editor = FindEditor(*field);
    ASSERT_NE(editor, nullptr);
    ui.Update(kFrameSeconds, /*interactive=*/false);
    Rendering::Text::FontAtlas* font = ui.GetDefaultFontAtlas();
    ASSERT_NE(font, nullptr) << "no staged font: the field cannot fit its text";

    // The box width lies halfway between "1M" and the narrowest wider form of the cases: the full digits and the short
    // form at one and two decimals.
    const ResolvedStyle& style = editor->GetResolvedStyle();
    const float fontPx = std::max(1.0f, style.Visual.FontSize);
    const auto measure = [font, fontPx, &style](const char* text)
    { return FitWidth(*font, text, fontPx, style.Visual.LetterSpacing); };
    const float oneMillion = measure("1M");
    const float narrowestWider = std::min({measure("999600"), measure("999.6K"), measure("999.7T")});
    ASSERT_LT(oneMillion, narrowestWider);
    // The fit's room: from the left border and padding to the right border, less the clearance the fit keeps.
    const float padding = style.Layout.Padding.Left + style.Layout.BorderWidth.Left +
                          style.Layout.BorderWidth.Right + NumberDisplayFit::RightClearance(style.Layout.Padding.Right);
    editor->Style().Set(Style::Width, StyleLength::Px(padding + (oneMillion + narrowestWider) * 0.5f));

    const std::string cutNextTier(Rendering::Text::TextLayout::EllipsisText(*font));
    const struct
    {
        float Value;
        std::string Shown;
    } cases[] = {{999960.0f, "1M"}, {999600.0f, "1M"}, {-999600.0f, "-1M"}, {999.7e12f, cutNextTier}};
    for (const auto& c : cases)
    {
        field->SetValueWithoutNotify(c.Value);
        ui.Update(kFrameSeconds, /*interactive=*/false);
        EXPECT_EQ(ShownText(*field), c.Shown) << c.Value;
    }
}

// A box too narrow for even the shortest form shows the start of that form and an ellipsis, so a cut value never
// reads as a whole one. A value with no short form ends in the ellipsis too; a value that fits shows whole.
TEST(FloatFieldDisplayTests, ATextThatDoesNotFitItsBoxEndsInAnEllipsis)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";

    constexpr uint32_t kViewportPx = 400;
    UIManager ui(device);
    ui.SetLayoutSizeOverride(kViewportPx, kViewportPx);
    auto root = std::make_unique<UIElement>();
    auto owned = std::make_unique<FloatField>();
    FloatField* field = owned.get();
    root->AddChild(std::move(owned));
    ui.SetRoot(std::move(root));
    TextInput* editor = FindEditor(*field);
    ASSERT_NE(editor, nullptr);
    ui.Update(kFrameSeconds, /*interactive=*/false);
    Rendering::Text::FontAtlas* font = ui.GetDefaultFontAtlas();
    ASSERT_NE(font, nullptr) << "no staged font: the field cannot fit its text";

    const ResolvedStyle& style = editor->GetResolvedStyle();
    const float fontPx = std::max(1.0f, style.Visual.FontSize);
    const auto measure = [font, fontPx, &style](const std::string& text)
    { return FitWidth(*font, text, fontPx, style.Visual.LetterSpacing); };
    const std::string ellipsis = font->HasGlyph(0x2026u) ? "\xE2\x80\xA6" : "...";
    // The text width lies halfway between "-1" with the ellipsis and the narrower of "-12" with it and "-12K".
    const float shortCut = measure("-1" + ellipsis);
    const float longer = std::min(measure("-12" + ellipsis), measure("-12K"));
    ASSERT_LT(shortCut, longer);
    const float textWidth = (shortCut + longer) * 0.5f;
    const float padding = style.Layout.Padding.Left + style.Layout.BorderWidth.Left +
                          style.Layout.BorderWidth.Right + NumberDisplayFit::RightClearance(style.Layout.Padding.Right);
    editor->Style().Set(Style::Width, StyleLength::Px(padding + textWidth));

    field->SetValueWithoutNotify(-12345.68f);
    ui.Update(kFrameSeconds, /*interactive=*/false);
    EXPECT_EQ(ShownText(*field), "-1" + ellipsis) << "the shortest form \"-12K\" does not fit, so it is cut and says so";

    field->SetValueWithoutNotify(-0.001f);
    ui.Update(kFrameSeconds, /*interactive=*/false);
    const std::string small = ShownText(*field);
    ASSERT_GE(small.size(), ellipsis.size());
    EXPECT_EQ(small.substr(small.size() - ellipsis.size()), ellipsis) << "a value with no short form shows its cut: " << small;
    // The fit accepts what the renderer paints whole, with its clearance to the inner edge of the right border.
    EXPECT_LE(measure(small), textWidth) << small;

    field->SetValueWithoutNotify(0.5f);
    ui.Update(kFrameSeconds, /*interactive=*/false);
    EXPECT_EQ(ShownText(*field), "0.5") << "a value that fits shows whole";
}

// The fit counts the box's border: a box narrower than a text by less than its border does not show the text whole.
TEST(FloatFieldDisplayTests, ABoxNarrowerThanItsTextByLessThanItsBorderCutsTheText)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";
    LaidOutField<FloatField> fixture(device);
    ASSERT_TRUE(fixture.Build(1.0f)) << "no staged font: the field cannot fit its text";
    constexpr float kSideBorderPx = 2.0f;
    fixture.Editor->Style().Set(Style::BorderLeftWidth, kSideBorderPx);
    fixture.Editor->Style().Set(Style::BorderRightWidth, kSideBorderPx);
    fixture.Ui.Update(kFrameSeconds, /*interactive=*/false);
    const float border = fixture.BorderWidth();
    ASSERT_EQ(border, 2.0f * kSideBorderPx) << "the value box did not take its border";

    // The room is short of the text by half the border: a fit that left out the border would see half of it to spare.
    fixture.SetTextRoom(fixture.Measure("0.5") - border * 0.5f);
    const std::string shown = fixture.Show(0.5f);
    EXPECT_NE(shown, "0.5");
    EXPECT_TRUE(EndsWith(shown, fixture.Ellipsis())) << shown;
}

// A form that drops a digit is a cut and ends in the ellipsis, so a box never shows another number with no sign
// ("2" for 2.25, "0.12" for 0.125). A cut ends after a digit, never after a sign or a decimal point.
TEST(FloatFieldDisplayTests, ADroppedDigitEndsInTheEllipsisAndACutEndsAfterADigit)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";
    LaidOutField<FloatField> fixture(device);
    ASSERT_TRUE(fixture.Build(1.0f)) << "no staged font: the field cannot fit its text";
    const std::string ellipsis = fixture.Ellipsis();

    // Room for "203.12…" but not for "203.1235": the dropped digits are marked.
    ASSERT_LT(fixture.Measure("203.12" + ellipsis), fixture.Measure("203.1235"));
    fixture.SetTextRoom((fixture.Measure("203.12" + ellipsis) + fixture.Measure("203.1235")) * 0.5f);
    EXPECT_EQ(fixture.Show(203.123456f), "203.12" + ellipsis);
    // Room for "0.1…" but not for "0.125": never "0.12" with no sign.
    ASSERT_LT(fixture.Measure("0.1" + ellipsis), fixture.Measure("0.125"));
    fixture.SetTextRoom((fixture.Measure("0.1" + ellipsis) + fixture.Measure("0.125")) * 0.5f);
    EXPECT_EQ(fixture.Show(0.125f), "0.1" + ellipsis);
    // Room for "2.…" and "2…" but not for "2.2…": the cut ends after the digit, not after the point.
    fixture.SetTextRoom((fixture.Measure("2." + ellipsis) + fixture.Measure("2.2" + ellipsis)) * 0.5f);
    EXPECT_EQ(fixture.Show(2.25f), "2" + ellipsis);
    // Room for "-0.…" but not for "-0.0…": "-0…", never "-0.…".
    fixture.SetTextRoom((fixture.Measure("-0." + ellipsis) + fixture.Measure("-0.0" + ellipsis)) * 0.5f);
    EXPECT_EQ(fixture.Show(-0.001f), "-0" + ellipsis);
    // Room for "-…" but not for "-0…": the ellipsis alone, never a cut after the sign.
    fixture.SetTextRoom((fixture.Measure("-" + ellipsis) + fixture.Measure("-0" + ellipsis)) * 0.5f);
    EXPECT_EQ(fixture.Show(-0.001f), ellipsis);
}

// In the scientific range the mantissa loses digits first and every form keeps the exponent. A box too narrow for
// the shortest form shows the ellipsis alone, as a plain value does when no digit fits: never a mantissa without its
// exponent and never a cut after the sign.
TEST(FloatFieldDisplayTests, AScientificValueKeepsItsExponentInEveryFormItShows)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";
    LaidOutField<FloatField> fixture(device);
    ASSERT_TRUE(fixture.Build(1.0f)) << "no staged font: the field cannot fit its text";

    const struct
    {
        float Value;
        const char* OneDecimal;
        const char* NoDecimal;
    } cases[] = {{1.234568e20f, "1.2e+20", "1e+20"}, {-4.567891e-7f, "-4.6e-7", "-5e-7"}};
    for (const auto& c : cases)
    {
        SCOPED_TRACE(c.OneDecimal);
        fixture.SetTextRoom(fixture.Measure(c.OneDecimal) + kRoomSparePx);
        EXPECT_EQ(fixture.Show(c.Value), c.OneDecimal);
        fixture.SetTextRoom(fixture.Measure(c.NoDecimal) + kRoomSparePx);
        EXPECT_EQ(fixture.Show(c.Value), c.NoDecimal);
        fixture.SetTextRoom(fixture.Measure(c.NoDecimal) - 1.0f);
        EXPECT_EQ(fixture.Show(c.Value), fixture.Ellipsis()) << "a cut never ends at a sign";
    }
}

// A field with fixed decimals cuts its text with an ellipsis too, and hover shows the whole text.
TEST(FloatFieldDisplayTests, AFieldWithFixedDecimalsEndsACutValueInAnEllipsis)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";
    LaidOutField<FloatField> fixture(device);
    ASSERT_TRUE(fixture.Build(1.0f)) << "no staged font: the field cannot fit its text";
    fixture.Field->SetFixedDecimalPlaces(3);

    fixture.SetTextRoom(fixture.Measure("12.500") + kRoomSparePx);
    EXPECT_EQ(fixture.Show(12.5f), "12.500");
    EXPECT_EQ(fixture.HoverText(), "") << "a whole text has no hover text";

    fixture.SetTextRoom(fixture.Measure("12.500") - 1.0f);
    const std::string cut = fixture.Show(12.5f);
    EXPECT_TRUE(cut.starts_with("12.")) << cut;
    EXPECT_TRUE(EndsWith(cut, fixture.Ellipsis())) << cut;
    EXPECT_EQ(fixture.HoverText(), "12.500");
}

// An integer field cuts a value that does not fit with an ellipsis, shows the whole value while focused, and its hover
// shows the whole value.
TEST(FloatFieldDisplayTests, AnIntegerFieldEndsACutValueInAnEllipsis)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";
    LaidOutField<IntField> fixture(device);
    ASSERT_TRUE(fixture.Build(1.0f)) << "no staged font: the field cannot fit its text";

    fixture.SetTextRoom(fixture.Measure("123456") - 1.0f);
    const std::string cut = fixture.Show(123456);
    EXPECT_TRUE(cut.starts_with("12")) << cut;
    EXPECT_TRUE(EndsWith(cut, fixture.Ellipsis())) << cut;
    EXPECT_EQ(fixture.HoverText(), "123456");

    fixture.Field->OnFocusChanged(true);
    EXPECT_EQ(ShownText(*fixture.Field), "123456") << "editing shows the whole value";
    EXPECT_EQ(fixture.HoverText(), "") << "the editing text has no hover text";
    fixture.Field->OnFocusChanged(false);
    EXPECT_EQ(ShownText(*fixture.Field), cut);

    fixture.SetTextRoom(fixture.Measure("123456") + kRoomSparePx);
    EXPECT_EQ(fixture.Show(123456), "123456");
    EXPECT_EQ(fixture.HoverText(), "");
}

// Hover over a short or cut form shows the exact value, as hover over a caption cut by text-overflow shows its text.
// A tooltip that the host gave the field answers first, and a whole text or the editing text has no hover text.
TEST(FloatFieldDisplayTests, AShortOrCutValueShowsTheExactValueOnHover)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";
    LaidOutField<FloatField> fixture(device);
    ASSERT_TRUE(fixture.Build(1.0f)) << "no staged font: the field cannot fit its text";
    constexpr float kValue = -12345.678f;
    const std::string whole = FormatFixedAdaptive(kValue);

    fixture.SetTextRoom(fixture.Measure(whole) + kRoomSparePx);
    EXPECT_EQ(fixture.Show(kValue), whole);
    EXPECT_EQ(fixture.HoverText(), "");

    fixture.SetTextRoom(fixture.Measure("-12K") + kRoomSparePx);
    EXPECT_EQ(fixture.Show(kValue), "-12K");
    EXPECT_EQ(fixture.HoverText(), "-12345.678");

    fixture.SetTextRoom(fixture.Measure("-12K") - 1.0f);
    EXPECT_TRUE(EndsWith(fixture.Show(kValue), fixture.Ellipsis()));
    EXPECT_EQ(fixture.HoverText(), "-12345.678");

    fixture.Field->OnFocusChanged(true);
    EXPECT_EQ(fixture.HoverText(), "") << "the editing text has no hover text";
    fixture.Field->OnFocusChanged(false);

    fixture.Field->SetTooltip("Center");
    EXPECT_EQ(fixture.HoverText(), "Center") << "the host's tooltip answers first";
}

// At a content scale of 2 the fit compares device pixels, as the renderer masks them: a text that passes its room by
// half a device pixel to one device pixel is cut.
TEST(FloatFieldDisplayTests, AtAContentScaleOfTwoTheFitComparesDevicePixels)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";
    constexpr float kScale = 2.0f;
    LaidOutField<FloatField> fixture(device);
    ASSERT_TRUE(fixture.Build(kScale)) << "no staged font: the field cannot fit its text";
    ASSERT_FLOAT_EQ(fixture.Ui.GetContentScale(), kScale);

    // A whole number, which has no shorter form, whose text ends more than half a device pixel past a whole device
    // pixel: a room of that whole width is too narrow by 0.5 to 1 device px.
    const float candidates[] = {3.0f, 5.0f, 7.0f, 8.0f, 12.0f, 42.0f, 99.0f, 123.0f, 256.0f, 512.0f, 777.0f, 999.0f};
    float value = 0.0f;
    float deviceWidth = 0.0f;
    for (const float candidate : candidates)
    {
        const float width = fixture.Measure(FormatFixedAdaptive(candidate)) * kScale;
        const float fraction = width - std::floor(width);
        if (fraction > 0.55f && fraction < 0.95f)
        {
            value = candidate;
            deviceWidth = width;
            break;
        }
    }
    ASSERT_GT(deviceWidth, 0.0f) << "no candidate text ends between half and a whole device pixel";
    fixture.SetTextRoom(std::floor(deviceWidth) / kScale);
    const std::string shown = fixture.Show(value);

    const ResolvedStyle& style = fixture.Editor->GetResolvedStyle();
    const float roomDevice = (fixture.Editor->GetLayoutWidth() - style.Layout.Padding.Left - fixture.BorderWidth() -
                              NumberDisplayFit::RightClearance(style.Layout.Padding.Right)) *
                             kScale;
    const float pastBox = deviceWidth - roomDevice;
    ASSERT_GT(pastBox, 0.5f) << "the box rounded wider than planned";
    ASSERT_LE(pastBox, 1.0f) << "the box rounded narrower than planned";
    EXPECT_NE(shown, FormatFixedAdaptive(value)) << "the text passes its room by " << pastBox << " device px";
    EXPECT_TRUE(EndsWith(shown, fixture.Ellipsis())) << shown;
}

// At a content scale of 1.25 a box's edges fall between device pixels, and the renderer masks the text at the padding
// box snapped to whole device pixels. A whole number whose ink fits the room of the unsnapped mask, with the fit's
// clearance, but not the room of the snapped mask, is cut: the fit compares against the snapped mask.
TEST(FloatFieldDisplayTests, AtAContentScaleOfOneAndAQuarterTheFitComparesTheSnappedMask)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";
    constexpr float kScale = 1.25f;
    LaidOutField<FloatField> fixture(device);
    ASSERT_TRUE(fixture.Build(kScale)) << "no staged font: the field cannot fit its text";
    ASSERT_FLOAT_EQ(fixture.Ui.GetContentScale(), kScale);
    // A value box with a clearance at the right and no left padding to give: the room is the snapped mask's alone.
    constexpr float kValueBoxPaddingPx = 8.0f;
    fixture.Editor->Style().Set(Style::PaddingRight, StyleLength::Px(kValueBoxPaddingPx));
    fixture.Editor->Style().Set(Style::PaddingLeft, StyleLength::Px(0.0f));
    fixture.Ui.Update(kFrameSeconds, /*interactive=*/false);
    const float clearanceDevicePx =
        NumberDisplayFit::RightClearance(fixture.Editor->GetResolvedStyle().Layout.Padding.Right) * kScale;
    ASSERT_GT(clearanceDevicePx, 0.0f) << "the value box did not take its right padding";

    // Each candidate's room is its ink and a little more, in device px; the layout puts the mask's edge where it
    // falls. The first case whose snapped mask leaves too little room, and whose unsnapped mask leaves enough, is the
    // case under test.
    const float candidates[] = {3.0f, 5.0f, 7.0f, 8.0f, 12.0f, 42.0f, 99.0f, 123.0f, 256.0f, 512.0f, 777.0f, 999.0f};
    const float sparesDevicePx[] = {0.1f, 0.2f, 0.3f, 0.4f};
    for (const float candidate : candidates)
    {
        const std::string whole = FormatFixedAdaptive(candidate);
        const float inkDevice = fixture.Measure(whole) * kScale;
        for (const float spare : sparesDevicePx)
        {
            fixture.SetTextRoom((inkDevice + spare) / kScale);
            const std::string shown = fixture.Show(candidate);
            const ResolvedStyle& style = fixture.Editor->GetResolvedStyle();
            const float x = fixture.Editor->GetLayoutX();
            const float contentLeft =
                (x + fixture.Editor->GetLayoutPadding().Left + style.Layout.BorderWidth.Left) * kScale;
            const float maskRight = (x + fixture.Editor->GetLayoutWidth() - style.Layout.BorderWidth.Right) * kScale;
            const float unsnappedRoom = maskRight - contentLeft - clearanceDevicePx;
            const float snappedRoom = std::round(maskRight) - contentLeft - clearanceDevicePx;
            if (inkDevice > unsnappedRoom || inkDevice <= snappedRoom)
                continue;
            SCOPED_TRACE(whole);
            EXPECT_NE(shown, whole) << "the ink ends " << (inkDevice - snappedRoom)
                                    << " device px past the snapped room";
            EXPECT_TRUE(EndsWith(shown, fixture.Ellipsis())) << shown;
            return;
        }
    }
    FAIL() << "no candidate's ink fits the unsnapped room and not the snapped room";
}

// A whole value keeps the fit's clearance of 2 px to the box border: a box whose mask ends less than that past the
// text shows a shorter form, so a whole value never touches the border, where it would read as a cut one.
TEST(FloatFieldDisplayTests, AWholeValueKeepsItsClearanceToTheBorder)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";
    LaidOutField<FloatField> fixture(device);
    ASSERT_TRUE(fixture.Build(1.0f)) << "no staged font: the field cannot fit its text";
    // A value box pads its text on the right, as the Inspector's boxes do (8 px); the clearance comes from that padding.
    constexpr float kValueBoxPaddingPx = 8.0f;
    fixture.Editor->Style().Set(Style::PaddingRight, StyleLength::Px(kValueBoxPaddingPx));
    fixture.Ui.Update(kFrameSeconds, /*interactive=*/false);
    constexpr float kValue = -12345.678f;
    const std::string whole = FormatFixedAdaptive(kValue);
    const ResolvedStyle& style = fixture.Editor->GetResolvedStyle();
    const float frame = style.Layout.Padding.Left + fixture.BorderWidth();
    const float ink = fixture.Measure(whole);
    const float clearance = NumberDisplayFit::RightClearance(style.Layout.Padding.Right);
    ASSERT_EQ(clearance, NumberDisplayFit::kRightClearancePx) << "the value box did not take its right padding";

    // The mask ends 1 px past the ink: the text would touch the border, so the box shows a short form.
    fixture.Editor->Style().Set(Style::Width, StyleLength::Px(std::ceil(frame + ink) + 1.0f));
    EXPECT_NE(fixture.Show(kValue), whole);
    // The mask ends the clearance past the ink and more: the value shows whole.
    fixture.Editor->Style().Set(Style::Width, StyleLength::Px(std::ceil(frame + ink + clearance) + 1.0f));
    EXPECT_EQ(fixture.Show(kValue), whole);
}

// The fit keeps its last choice: a layout pass that changes neither the box nor the value measures no text. The count
// of measures is read through a test-only friend of NumberDisplayFit.
TEST(FloatFieldDisplayTests, ALayoutPassWithTheSameBoxAndValueMeasuresNoText)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";
    LaidOutField<FloatField> fixture(device);
    ASSERT_TRUE(fixture.Build(1.0f)) << "no staged font: the field cannot fit its text";

    fixture.SetTextRoom(fixture.Measure("-12K") - 1.0f);
    const uint64 beforeFit = NumberDisplayFitTestAccess::TextMeasureCount();
    const std::string cut = fixture.Show(-12345.678f);
    const uint64 afterFit = NumberDisplayFitTestAccess::TextMeasureCount();
    ASSERT_GT(afterFit, beforeFit) << "the first fit measured no text";

    // Two layout solves of a new viewport: the editor keeps its width and the value stays. A choice is the only step
    // that formats the forms and sets the hover text, so no choice means nothing was formatted or assigned.
    const uint64 choicesAfterFit = NumberDisplayFitTestAccess::ChoiceCount();
    fixture.SetViewport(LaidOutField<FloatField>::kViewportPx + 20);
    fixture.Ui.Update(kFrameSeconds, /*interactive=*/false);
    fixture.SetViewport(LaidOutField<FloatField>::kViewportPx);
    fixture.Ui.Update(kFrameSeconds, /*interactive=*/false);
    EXPECT_EQ(NumberDisplayFitTestAccess::TextMeasureCount(), afterFit);
    EXPECT_EQ(NumberDisplayFitTestAccess::ChoiceCount(), choicesAfterFit);
    EXPECT_EQ(ShownText(*fixture.Field), cut);
}

// The fit's cache key holds what the renderer's font resolver reads: a change of font weight chooses again, even when
// the resolver gives the same font.
TEST(FloatFieldDisplayTests, AChangeOfFontWeightChoosesTheTextAgain)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";
    LaidOutField<FloatField> fixture(device);
    ASSERT_TRUE(fixture.Build(1.0f)) << "no staged font: the field cannot fit its text";
    fixture.SetTextRoom(fixture.Measure("-12K") - 1.0f);
    fixture.Show(-12345.678f);

    const uint64 before = NumberDisplayFitTestAccess::ChoiceCount();
    constexpr int kBoldWeight = 700;
    fixture.Editor->Style().Set(Style::FontWeight, kBoldWeight);
    // A new viewport makes the layout solve again, so the field runs its fit with the new style.
    fixture.SetViewport(LaidOutField<FloatField>::kViewportPx + 20);
    fixture.Ui.Update(kFrameSeconds, /*interactive=*/false);
    EXPECT_GT(NumberDisplayFitTestAccess::ChoiceCount(), before);
}

// A mixed field keeps its dash through a layout pass in a narrow box and gives no hover text: the float field and the
// integer field.
TEST(FloatFieldDisplayTests, AMixedFieldKeepsItsDashAndGivesNoHoverText)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";
    LaidOutField<FloatField> floatFixture(device);
    ASSERT_TRUE(floatFixture.Build(1.0f)) << "no staged font: the field cannot fit its text";
    floatFixture.SetTextRoom(floatFixture.Measure("-12K") - 1.0f);
    floatFixture.Field->SetValueWithoutNotify(-12345.678f);
    floatFixture.Field->SetMixed();
    const std::string dash = ShownText(*floatFixture.Field);
    floatFixture.Ui.Update(kFrameSeconds, /*interactive=*/false);
    EXPECT_EQ(ShownText(*floatFixture.Field), dash) << "the float field lost its dash in a layout pass";
    EXPECT_EQ(floatFixture.HoverText(), "");

    LaidOutField<IntField> intFixture(device);
    ASSERT_TRUE(intFixture.Build(1.0f)) << "no staged font: the field cannot fit its text";
    intFixture.SetTextRoom(intFixture.Measure("123456") - 1.0f);
    intFixture.Field->SetValueWithoutNotify(123456);
    intFixture.Field->SetMixed();
    intFixture.Ui.Update(kFrameSeconds, /*interactive=*/false);
    EXPECT_EQ(ShownText(*intFixture.Field), dash) << "the integer field lost its dash in a layout pass";
    EXPECT_EQ(intFixture.HoverText(), "");
}

// After layout, a value that six decimals show as 0 takes the scientific form, as it does before layout.
TEST(FloatFieldDisplayTests, AfterLayoutAValueBelowSixDecimalsShowsTheScientificForm)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";

    constexpr uint32_t kViewportPx = 400;
    UIManager ui(device);
    ui.SetLayoutSizeOverride(kViewportPx, kViewportPx);
    auto root = std::make_unique<UIElement>();
    auto owned = std::make_unique<FloatField>();
    FloatField* field = owned.get();
    root->AddChild(std::move(owned));
    ui.SetRoot(std::move(root));
    TextInput* editor = FindEditor(*field);
    ASSERT_NE(editor, nullptr);

    const struct
    {
        float Value;
        const char* Shown;
    } cases[] = {{1e-7f, "1e-7"}, {-1e-7f, "-1e-7"}, {0.25f, "0.25"}};
    for (const auto& c : cases)
    {
        field->SetValueWithoutNotify(c.Value);
        ui.Update(kFrameSeconds, /*interactive=*/false);
        ASSERT_NE(ui.GetDefaultFontAtlas(), nullptr) << "no staged font: the field cannot fit its text";
        ASSERT_GT(editor->GetLayoutWidth(), 0.0f) << "the field has no laid-out width";
        EXPECT_EQ(ShownText(*field), c.Shown) << c.Value;
    }
}

// A field with a None value goes back to None when the person clears the text.
TEST(FloatFieldDisplayTests, ClearingTheTextCommitsTheNoneValue)
{
    FloatField field;
    field.SetNoneValue(kLowest, FloatField::kNoneText);
    field.SetValue(3.0f);
    field.OnFocusChanged(true);
    TextInput* editor = FindEditor(field);
    ASSERT_NE(editor, nullptr);
    ClearText(*editor);
    editor->OnKey(Input::kKeyCode_Enter, 0, nullptr);
    EXPECT_EQ(field.GetValue(), kLowest);
    field.OnFocusChanged(false);
    EXPECT_EQ(ShownText(field), "None");
}

TEST(FloatFieldDisplayTests, TypingTheWordNoneCommitsTheNoneValue)
{
    FloatField field;
    field.SetNoneValue(kLowest, FloatField::kNoneText);
    field.SetValue(3.0f);
    field.OnFocusChanged(true);
    TextInput* editor = FindEditor(field);
    ASSERT_NE(editor, nullptr);
    editor->SetValue("");
    Type(*editor, "none");
    editor->OnKey(Input::kKeyCode_Enter, 0, nullptr);
    EXPECT_EQ(field.GetValue(), kLowest);
}

// The edit starts from empty text, not from the 39 digits of the lowest float.
TEST(FloatFieldDisplayTests, EditingANoneValueStartsFromEmptyText)
{
    FloatField field;
    field.SetNoneValue(kLowest, FloatField::kNoneText);
    field.SetValueWithoutNotify(kLowest);
    field.OnFocusChanged(true);
    EXPECT_EQ(ShownText(field), "");
    TextInput* editor = FindEditor(field);
    ASSERT_NE(editor, nullptr);
    Type(*editor, "5");
    editor->OnKey(Input::kKeyCode_Enter, 0, nullptr);
    EXPECT_EQ(field.GetValue(), 5.0f);
}

// A None value inside the range shows its own text, and clearing the text commits it.
TEST(FloatFieldDisplayTests, ANoneValueShowsItsOwnText)
{
    FloatField field;
    field.SetNoneValue(0.0f, "Auto (3 cm)");
    field.SetValueWithoutNotify(0.0f);
    EXPECT_EQ(ShownText(field), "Auto (3 cm)");
    field.SetValueWithoutNotify(0.5f);
    EXPECT_EQ(ShownText(field), "0.5");
    field.OnFocusChanged(true);
    TextInput* editor = FindEditor(field);
    ASSERT_NE(editor, nullptr);
    ClearText(*editor);
    editor->OnKey(Input::kKeyCode_Enter, 0, nullptr);
    EXPECT_EQ(field.GetValue(), 0.0f);
    field.OnFocusChanged(false);
    EXPECT_EQ(ShownText(field), "Auto (3 cm)");
}

// A field with no None value keeps its value when the person types the word.
TEST(FloatFieldDisplayTests, AFieldWithoutANoneValueRefusesTheWord)
{
    FloatField field;
    field.SetValue(3.0f);
    field.OnFocusChanged(true);
    TextInput* editor = FindEditor(field);
    ASSERT_NE(editor, nullptr);
    editor->SetValue("");
    Type(*editor, "None");
    editor->OnKey(Input::kKeyCode_Enter, 0, nullptr);
    EXPECT_EQ(field.GetValue(), 3.0f);
}

// Text past a float's largest finite value, or text that is not a number, is refused on every parse path.
TEST(FloatFieldDisplayTests, TextPastTheFloatRangeOrNotFiniteIsRefused)
{
    for (const char* text : {"1e39", "-1e39", "1e30T", "nanT", "inf", "-inf"})
    {
        float parsed = -7.0f;
        EXPECT_FALSE(FloatField::TryParseFloat(text, parsed)) << text;
        EXPECT_EQ(parsed, -7.0f) << text;
    }
    float parsed = 0.0f;
    ASSERT_TRUE(FloatField::TryParseFloat("3.4e38", parsed));
    EXPECT_EQ(parsed, 3.4e38f);
}

// Text that rounds to the largest float commits it. From half a unit in the last place above it, text rounds to
// infinity and is refused, with either sign.
TEST(FloatFieldDisplayTests, TheFloatRangeEndsHalfAUnitAboveTheLargestFloat)
{
    constexpr double kFirstOverflow = static_cast<double>(std::numeric_limits<float>::max()) + 0x1p103;
    const double lastAccepted = std::nextafter(kFirstOverflow, 0.0);
    for (const double value : {lastAccepted, -lastAccepted})
    {
        float parsed = 0.0f;
        ASSERT_TRUE(FloatField::TryParseFloat(std::format("{}", value), parsed)) << value;
        EXPECT_EQ(std::fabs(parsed), std::numeric_limits<float>::max());
    }
    for (const double value : {kFirstOverflow, -kFirstOverflow})
    {
        float parsed = -7.0f;
        EXPECT_FALSE(FloatField::TryParseFloat(std::format("{}", value), parsed)) << value;
        EXPECT_EQ(parsed, -7.0f);
    }
}

// A typed text that the field refuses keeps the value the edit started from, although its partial texts ("1",
// "1e3", "3.5e3") parsed while the person typed. The box shows the start value again.
TEST(FloatFieldDisplayTests, ARefusedTypedTextKeepsTheStartValue)
{
    for (const char* text : {"1e39", "3.5e38", "-1e39"})
    {
        FloatField field;
        field.SetValue(5.0f);
        field.OnFocusChanged(true);
        TextInput* editor = FindEditor(field);
        ASSERT_NE(editor, nullptr);
        ClearText(*editor);
        Type(*editor, text);
        editor->OnKey(Input::kKeyCode_Enter, 0, nullptr);
        EXPECT_EQ(field.GetValue(), 5.0f) << text;
        field.OnFocusChanged(false);
        EXPECT_EQ(field.GetValue(), 5.0f) << text;
        EXPECT_EQ(ShownText(field), "5") << text;
    }
}

// A value the host sets while the field has the focus is the new start: a refused text after it keeps that value.
TEST(FloatFieldDisplayTests, ARefusedTextAfterAHostWriteKeepsTheHostValue)
{
    FloatField field;
    field.SetValue(5.0f);
    field.OnFocusChanged(true);
    field.SetValueWithoutNotify(9.0f);
    TextInput* editor = FindEditor(field);
    ASSERT_NE(editor, nullptr);
    ClearText(*editor);
    Type(*editor, "1e39");
    editor->OnKey(Input::kKeyCode_Enter, 0, nullptr);
    EXPECT_EQ(field.GetValue(), 9.0f);
    field.OnFocusChanged(false);
    EXPECT_EQ(field.GetValue(), 9.0f);
}

// A value the host sets with SetValue while the field has the focus is the new start: a refused text keeps it.
TEST(FloatFieldDisplayTests, ARefusedTextAfterAHostSetValueKeepsTheHostValue)
{
    FloatField field;
    field.SetValue(5.0f);
    field.OnFocusChanged(true);
    field.SetValue(9.0f);
    TextInput* editor = FindEditor(field);
    ASSERT_NE(editor, nullptr);
    ClearText(*editor);
    Type(*editor, "1e39");
    editor->OnKey(Input::kKeyCode_Enter, 0, nullptr);
    EXPECT_EQ(field.GetValue(), 9.0f);
    field.OnFocusChanged(false);
    EXPECT_EQ(field.GetValue(), 9.0f);
}

// A host write after the first key of an edit is the new start for Escape and for a refused text alike.
TEST(FloatFieldDisplayTests, AfterAHostWriteDuringAnEditEscapeAndARefusedTextRestoreTheHostValue)
{
    for (const HostWrite write : {HostWrite::SetValue, HostWrite::SetValueWithoutNotify})
    {
        for (const EditEnd end : {EditEnd::Escape, EditEnd::RefusedText})
        {
            FloatField field;
            field.SetValue(5.0f);
            field.OnFocusChanged(true);
            TextInput* editor = FindEditor(field);
            ASSERT_NE(editor, nullptr);
            ClearText(*editor);
            Type(*editor, "12");
            ASSERT_EQ(field.GetValue(), 12.0f);
            WriteAsHost(field, 9.0f, write);
            EndEdit(*editor, end);
            EXPECT_EQ(field.GetValue(), 9.0f) << CaseName(write, end);
            EXPECT_EQ(ShownText(field), "9") << CaseName(write, end);
            field.OnFocusChanged(false);
            EXPECT_EQ(field.GetValue(), 9.0f) << CaseName(write, end);
        }
    }
}

// A host write before the first key of an edit is the start for Escape too.
TEST(FloatFieldDisplayTests, EscapeAfterAHostWriteBeforeTheFirstKeyRestoresTheHostValue)
{
    FloatField field;
    field.SetValue(5.0f);
    field.OnFocusChanged(true);
    field.SetValue(9.0f);
    TextInput* editor = FindEditor(field);
    ASSERT_NE(editor, nullptr);
    ClearText(*editor);
    Type(*editor, "12");
    EndEdit(*editor, EditEnd::Escape);
    EXPECT_EQ(field.GetValue(), 9.0f);
    EXPECT_EQ(ShownText(field), "9");
    field.OnFocusChanged(false);
    EXPECT_EQ(field.GetValue(), 9.0f);
}

// A commit while the field keeps the focus is the new start: a refused text after it keeps the committed value.
TEST(FloatFieldDisplayTests, ARefusedTextAfterACommitKeepsTheCommittedValue)
{
    FloatField field;
    field.SetValue(5.0f);
    field.OnFocusChanged(true);
    TextInput* editor = FindEditor(field);
    ASSERT_NE(editor, nullptr);
    ClearText(*editor);
    Type(*editor, "7");
    editor->OnKey(Input::kKeyCode_Enter, 0, nullptr);
    ASSERT_EQ(field.GetValue(), 7.0f);
    ClearText(*editor);
    Type(*editor, "1e39");
    editor->OnKey(Input::kKeyCode_Enter, 0, nullptr);
    EXPECT_EQ(field.GetValue(), 7.0f);
    field.OnFocusChanged(false);
    EXPECT_EQ(field.GetValue(), 7.0f);
    EXPECT_EQ(ShownText(field), "7");
}

// A host write from inside the field's own ValueChanging follows the edit: it is not a new start. Escape and a refused
// text give the value from before the edit; Enter and blur commit the typed value. Each end commits once.
TEST(FloatFieldDisplayTests, AWriteBackFromValueChangingIsNotANewStart)
{
    for (const WriteBackEnd end :
         {WriteBackEnd::Escape, WriteBackEnd::RefusedText, WriteBackEnd::Enter, WriteBackEnd::Blur})
    {
        FloatField field;
        field.SetValue(5.0f);
        field.SetOnValueChanging([&field](float value) { field.SetValueWithoutNotify(value); });
        int commits = 0;
        field.SetOnValueChanged([&commits](float) { ++commits; });
        field.OnFocusChanged(true);
        TextInput* editor = FindEditor(field);
        ASSERT_NE(editor, nullptr);
        editor->SelectAll();
        Type(*editor, "12");
        ASSERT_EQ(field.GetValue(), 12.0f);
        EndWriteBackEdit(*editor, end);
        const bool keepsTheTypedValue = end == WriteBackEnd::Enter || end == WriteBackEnd::Blur;
        const float expected = keepsTheTypedValue ? 12.0f : 5.0f;
        EXPECT_EQ(field.GetValue(), expected) << WriteBackEndName(end);
        EXPECT_EQ(ShownText(field), keepsTheTypedValue ? "12" : "5") << WriteBackEndName(end);
        field.OnFocusChanged(false);
        EXPECT_EQ(field.GetValue(), expected) << WriteBackEndName(end);
        EXPECT_EQ(commits, 1) << WriteBackEndName(end);
    }
}

// The linked write-back of a three-axis row, as the Transform inspector's Linked Scale Values does: the host writes the
// typed X into all three axes from ValueChanging. Escape and a refused text give X its value from before the edit.
TEST(FloatFieldDisplayTests, ALinkedWriteBackIntoAVector3FieldIsNotANewStart)
{
    for (const WriteBackEnd end : {WriteBackEnd::Escape, WriteBackEnd::RefusedText})
    {
        Vector3Field vector;
        vector.SetValue(Rendering::Vector3(1.0f, 1.0f, 1.0f));
        vector.SetOnValueChanging([&vector](Rendering::Vector3 value)
                                  { vector.SetValue(Rendering::Vector3(value.x, value.x, value.x)); });
        FloatField* x = FindXAxisField(vector);
        ASSERT_NE(x, nullptr);
        TextInput* editor = FindEditor(*x);
        ASSERT_NE(editor, nullptr);
        x->OnFocusChanged(true);
        editor->SelectAll();
        Type(*editor, "2");
        ASSERT_EQ(vector.GetValue().y, 2.0f);
        EndWriteBackEdit(*editor, end);
        EXPECT_EQ(x->GetValue(), 1.0f) << WriteBackEndName(end);
        EXPECT_EQ(ShownText(*x), "1") << WriteBackEndName(end);
        x->OnFocusChanged(false);
        EXPECT_EQ(x->GetValue(), 1.0f) << WriteBackEndName(end);
        EXPECT_EQ(vector.GetValue().x, 1.0f) << WriteBackEndName(end);
    }
}

// A text field whose host writes an upper-case copy back from ValueChanging: Escape gives the text from before the
// edit. A text field refuses no text, so only Escape applies.
TEST(FloatFieldDisplayTests, AWriteBackIntoATextFieldIsNotANewStart)
{
    TextField field;
    field.SetValue("abc");
    field.SetOnValueChanging([&field](const std::string& text) { field.SetValueWithoutNotify(ToUpperAscii(text)); });
    field.OnFocusChanged(true);
    TextInput* editor = FindEditor(field);
    ASSERT_NE(editor, nullptr);
    editor->OnKey(Input::kKeyCode_End, 0, nullptr);
    Type(*editor, "d");
    ASSERT_EQ(field.GetValue(), "ABCD");
    editor->OnKey(Input::kKeyCode_Escape, 0, nullptr);
    EXPECT_EQ(field.GetValue(), "abc");
    EXPECT_EQ(ShownText(field), "abc");
    field.OnFocusChanged(false);
    EXPECT_EQ(field.GetValue(), "abc");
}
