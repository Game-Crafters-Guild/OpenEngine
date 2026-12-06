#include <gtest/gtest.h>

#include "Input/KeyCodes.h"
#include "UI/Controls/DoubleField.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/TextField.h"

#include <algorithm>
#include <cstddef>
#include <string>

using namespace GameEngine;

namespace {

// A world position 300 km out that a 32-bit float cannot hold: the float spacing there is 31 mm.
constexpr double kFarPosition = 300000.1234;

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

} // namespace

TEST(DoubleFieldTests, EditingShowsTheExactDouble)
{
    DoubleField field;
    field.SetValueWithoutNotify(kFarPosition);
    field.OnFocusChanged(true);
    EXPECT_EQ(ShownText(field), "300000.1234");
    field.OnFocusChanged(false);
    EXPECT_EQ(field.GetValue(), kFarPosition);
}

TEST(DoubleFieldTests, TypedTextCommitsWithoutRoundingToFloat)
{
    DoubleField field;
    field.OnFocusChanged(true);
    TextInput* editor = FindEditor(field);
    ASSERT_NE(editor, nullptr);
    editor->OnKey(Input::kKeyCode_End, 0, nullptr);
    while (!editor->GetValue().empty())
        editor->OnKey(Input::kKeyCode_Backspace, 0, nullptr);
    for (const char c : std::string("300000.1234"))
        editor->OnChar(static_cast<unsigned int>(c));
    field.OnFocusChanged(false);
    EXPECT_EQ(field.GetValue(), kFarPosition);
    EXPECT_NE(static_cast<double>(static_cast<float>(kFarPosition)), kFarPosition);
}

TEST(DoubleFieldTests, ParsingKeepsTheDouble)
{
    double parsed = 0.0;
    ASSERT_TRUE(DoubleField::TryParseFloat("300000.1234", parsed));
    EXPECT_EQ(parsed, kFarPosition);
    ASSERT_TRUE(DoubleField::TryParseFloat("300.0001234k", parsed));
    EXPECT_NEAR(parsed, kFarPosition, 1e-6);
}

// The display form shows the significant digits of the field's type: 15 for a double, 7 for a float.
TEST(DoubleFieldTests, DisplayShowsFifteenSignificantDigits)
{
    EXPECT_EQ(FormatFixedAdaptive(kFarPosition), "300 000.1234");
    EXPECT_EQ(FormatFixedAdaptive(static_cast<float>(kFarPosition)), "300 000.1");
    EXPECT_EQ(FormatFixedAdaptive(static_cast<double>(0.1f)), "0.1");
}

// The integer part groups by thousands with or without a fraction, so two rows show one number style.
TEST(DoubleFieldTests, DisplayGroupsTheIntegerPartBeforeAFraction)
{
    EXPECT_EQ(FormatFixedAdaptive(300000.0001), "300 000.0001");
    EXPECT_EQ(FormatFixedAdaptive(-299000.0003), "-299 000.0003");
    EXPECT_EQ(FormatFixedAdaptive(300000.0), "300 000");
    EXPECT_EQ(FormatFixedAdaptive(999.25), "999.25");
}

// Text in the grouped display form, typed or pasted, reads the same number.
TEST(DoubleFieldTests, GroupedTextParsesToTheSameNumber)
{
    double parsed = 0.0;
    ASSERT_TRUE(DoubleField::TryParseFloat(FormatFixedAdaptive(300000.0001), parsed));
    EXPECT_EQ(parsed, 300000.0001);
    ASSERT_TRUE(DoubleField::TryParseFloat("-299 000.0003", parsed));
    EXPECT_EQ(parsed, -299000.0003);
    ASSERT_TRUE(DoubleField::TryParseFloat("1 234 567", parsed));
    EXPECT_EQ(parsed, 1234567.0);
    EXPECT_FALSE(DoubleField::TryParseFloat("30 00", parsed));
}

// The inspector and settings value-box rules select this class, so a double row looks like a float row.
TEST(DoubleFieldTests, TheEditorHasTheValueBoxClass)
{
    DoubleField field;
    TextInput* editor = FindEditor(field);
    ASSERT_NE(editor, nullptr);
    EXPECT_TRUE(editor->HasClass("float-field-input"));
}

// A click opens the editing text, which is longer than the display text far from the origin: the whole of it is
// selected, so typing replaces the value.
TEST(DoubleFieldTests, FocusSelectsTheWholeEditingText)
{
    DoubleField field;
    field.SetValueWithoutNotify(300001.0635854117);
    ASSERT_NE(ShownText(field).size(), std::string("300001.0635854117").size());
    field.OnFocusChanged(true);
    TextInput* editor = FindEditor(field);
    ASSERT_NE(editor, nullptr);
    ASSERT_EQ(editor->GetValue(), "300001.0635854117");
    EXPECT_EQ(std::min(editor->GetSelectionStart(), editor->GetSelectionEnd()), 0);
    EXPECT_EQ(std::max(editor->GetSelectionStart(), editor->GetSelectionEnd()), static_cast<int>(editor->GetValue().size()));
}

// A value that is not finite never commits: a suffix product past a double, an expression, or a word.
TEST(DoubleFieldTests, TextThatIsNotFiniteIsRefused)
{
    for (const char* text : {"1e300T", "-1e300T", "nanT", "infT", "inf", "-inf", "1e308*10"})
    {
        double parsed = -7.0;
        EXPECT_FALSE(DoubleField::TryParseFloat(text, parsed)) << text;
        EXPECT_EQ(parsed, -7.0) << text;
    }
}

// Past the suffix range the display is scientific and short, and it parses back to the same value.
TEST(DoubleFieldTests, PastTheSuffixRangeTheDisplayIsScientific)
{
    constexpr std::size_t kLongestDisplay = 12;
    for (const double value : {1e15, -2.5e20, 1e300})
    {
        DoubleField field;
        field.SetValueWithoutNotify(value);
        const std::string shown = ShownText(field);
        EXPECT_LE(shown.size(), kLongestDisplay) << shown;
        double parsed = 0.0;
        ASSERT_TRUE(DoubleField::TryParseFloat(shown, parsed)) << shown;
        EXPECT_EQ(parsed, value) << shown;
    }
    DoubleField field;
    field.SetValueWithoutNotify(1e300);
    EXPECT_EQ(ShownText(field), "1e+300");
}

// A focus that does not select all keeps the caret: the field does not select the editing text.
TEST(DoubleFieldTests, FocusWithoutSelectAllKeepsTheCaret)
{
    DoubleField field;
    field.SetSelectsAllOnMouseFocus(false);
    field.SetValueWithoutNotify(300001.0635854117);
    field.OnFocusChanged(true);
    TextInput* editor = FindEditor(field);
    ASSERT_NE(editor, nullptr);
    const int first = std::min(editor->GetSelectionStart(), editor->GetSelectionEnd());
    const int last = std::max(editor->GetSelectionStart(), editor->GetSelectionEnd());
    EXPECT_FALSE(first == 0 && last == static_cast<int>(editor->GetValue().size()));
}

// A typed text that the field refuses keeps the value the edit started from, although "1e300" parsed on the way.
TEST(DoubleFieldTests, ARefusedTypedTextKeepsTheStartValue)
{
    DoubleField field;
    field.SetValue(2.5);
    field.OnFocusChanged(true);
    TextInput* editor = FindEditor(field);
    ASSERT_NE(editor, nullptr);
    editor->OnKey(Input::kKeyCode_End, 0, nullptr);
    while (!editor->GetValue().empty())
        editor->OnKey(Input::kKeyCode_Backspace, 0, nullptr);
    for (const char c : std::string("1e300T"))
        editor->OnChar(static_cast<unsigned int>(c));
    editor->OnKey(Input::kKeyCode_Enter, 0, nullptr);
    field.OnFocusChanged(false);
    EXPECT_EQ(field.GetValue(), 2.5);
}
