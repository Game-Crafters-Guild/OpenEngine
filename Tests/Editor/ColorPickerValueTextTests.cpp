// The color picker shows the color it holds as text: the hex field, the alpha percentage and the
// HDR intensity. These strings are what a user reads and types back, so their format is pinned.

#include <gtest/gtest.h>

#include "Panels/ColorPicker.h"
#include "Types/StringId.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"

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
    ADD_FAILURE() << "no label or field with the id " << id;
    return {};
}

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
    EXPECT_EQ(TextOf(picker, "colorpicker-hdr-value"), "2.50");
}
