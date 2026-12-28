// The color picker shows the color it holds as text: the hex field, the alpha percentage and the
// HDR intensity. These strings are what a user reads and types back, so their format is pinned, and so
// is what a typed intensity does to the slider beside it.

#include <gtest/gtest.h>

#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Panels/ColorPicker.h"
#include "Types/StringId.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Slider.h"
#include "UI/Controls/TextField.h"
#include "UIElementSearch.h"

#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

std::string TextOf(ColorPicker& picker, const char* id)
{
    UIElement* element = picker.FindById(HashStringId(id));
    if (auto* label = dynamic_cast<Label*>(element))
        return label->GetText();
    if (auto* field = dynamic_cast<TextField*>(element))
        return field->GetValue();
    if (auto* number = dynamic_cast<FloatField*>(element))
        return EditorTesting::FindFirst<TextInput>(*number)->GetValue();
    ADD_FAILURE() << "no label or field with the id " << id;
    return {};
}

// A picker on an opaque color, with its intensity field and the slider under it.
struct IntensityFixture
{
    ColorPicker Picker;
    FloatField* Field = nullptr;
    Slider* IntensitySlider = nullptr;
    std::vector<float> Reported;

    IntensityFixture()
    {
        Field = dynamic_cast<FloatField*>(Picker.FindById(HashStringId("colorpicker-hdr-value")));
        std::vector<Slider*> sliders;
        EditorTesting::CollectAll<Slider>(Picker, sliders);
        // The alpha slider comes first.
        if (sliders.size() == 2)
            IntensitySlider = sliders[1];
        Picker.SetOnChange([this](const ColorPickerValue& value) { Reported.push_back(value.intensity); });
    }

    // Replaces the text of the field, without the Enter that ends the edit.
    void Type(const std::string& text)
    {
        Field->OnFocusChanged(true);
        auto* input = EditorTesting::FindFirst<TextInput>(*Field);
        input->OnKey(Input::kKeyCode_A, Input::kModControl, nullptr);
        for (const char letter : text)
            input->OnChar(static_cast<unsigned char>(letter));
    }

    void Press(int key) { EditorTesting::FindFirst<TextInput>(*Field)->OnKey(key, 0, nullptr); }
};

} // namespace

TEST(ColorPickerValueTextTests, TheValueTextShowsTheColorThePickerHolds)
{
    ColorPicker picker;
    ColorPickerValue value;
    value.hsv = ColorHSV{200.0f, 0.5f, 0.75f, 0.25f};
    value.intensity = 2.5f;
    picker.SetValue(value);

    EXPECT_EQ(TextOf(picker, "colorpicker-hex"), "#3F5F9FBF");
    EXPECT_EQ(TextOf(picker, "colorpicker-alpha-value"), "25%");
    EXPECT_EQ(TextOf(picker, "colorpicker-hdr-value"), "2.5");
}

// A color can be far brighter than the usual range of the intensity slider.
TEST(ColorPickerValueTextTests, ABrightColorKeepsItsIntensityWhenAnotherColorIsPicked)
{
    constexpr float kDaylight = 2500.0f;
    IntensityFixture fixture;
    ASSERT_NE(fixture.Field, nullptr);
    ColorPickerValue value;
    value.hsv = ColorHSV{200.0f, 0.5f, 0.75f, 1.0f};
    value.intensity = kDaylight;
    fixture.Picker.SetValue(value);
    EXPECT_FLOAT_EQ(fixture.Picker.GetValue().intensity, kDaylight) << "opening the picker lowered the intensity";
    // Its text is 2.5K while the field has no width.
    EXPECT_FLOAT_EQ(fixture.Field->GetValue(), kDaylight);

    fixture.Picker.SetColorFromArgb(0xFFFF0000u);
    EXPECT_FLOAT_EQ(fixture.Picker.GetValue().intensity, kDaylight) << "a picked color lowered the intensity";
}

TEST(ColorPickerValueTextTests, ATypedIntensityMovesTheEndOfTheSliderOutAndNeverIn)
{
    IntensityFixture fixture;
    ASSERT_NE(fixture.Field, nullptr);
    ASSERT_NE(fixture.IntensitySlider, nullptr);
    const float usualEnd = fixture.IntensitySlider->GetMax();
    ASSERT_LT(usualEnd, 146.0f);

    fixture.Type("146");
    EXPECT_FLOAT_EQ(fixture.Picker.GetValue().intensity, 146.0f) << "typing does not preview";
    EXPECT_FLOAT_EQ(fixture.IntensitySlider->GetMax(), usualEnd) << "the end moved before the number was finished";
    fixture.Press(Input::kKeyCode_Enter);
    EXPECT_FLOAT_EQ(fixture.Picker.GetValue().intensity, 146.0f);
    EXPECT_FLOAT_EQ(fixture.IntensitySlider->GetMax(), 146.0f);
    EXPECT_FLOAT_EQ(fixture.IntensitySlider->GetValue(), 146.0f);
    ASSERT_FALSE(fixture.Reported.empty());
    EXPECT_FLOAT_EQ(fixture.Reported.back(), 146.0f);

    fixture.Type("3");
    fixture.Press(Input::kKeyCode_Enter);
    EXPECT_FLOAT_EQ(fixture.IntensitySlider->GetValue(), 3.0f);
    EXPECT_FLOAT_EQ(fixture.IntensitySlider->GetMax(), 146.0f);
}

TEST(ColorPickerValueTextTests, EscapePutsTheIntensityFromBeforeTheTypingBack)
{
    IntensityFixture fixture;
    ASSERT_NE(fixture.Field, nullptr);
    ASSERT_NE(fixture.IntensitySlider, nullptr);
    fixture.Type("25");
    fixture.Press(Input::kKeyCode_Escape);
    EXPECT_FLOAT_EQ(fixture.Picker.GetValue().intensity, 1.0f);
    EXPECT_FLOAT_EQ(fixture.IntensitySlider->GetValue(), 1.0f);
    ASSERT_FALSE(fixture.Reported.empty());
    EXPECT_FLOAT_EQ(fixture.Reported.back(), 1.0f) << "the owner of the color keeps a previewed brightness";
}

TEST(ColorPickerValueTextTests, DraggingTheIntensitySliderWritesTheField)
{
    IntensityFixture fixture;
    ASSERT_NE(fixture.Field, nullptr);
    ASSERT_NE(fixture.IntensitySlider, nullptr);
    fixture.IntensitySlider->SetValue(4.5f);
    EXPECT_FLOAT_EQ(fixture.Picker.GetValue().intensity, 4.5f);
    EXPECT_EQ(TextOf(fixture.Picker, "colorpicker-hdr-value"), "4.5");
}
