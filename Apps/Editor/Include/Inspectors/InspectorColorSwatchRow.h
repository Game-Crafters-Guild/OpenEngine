#pragma once

#include "Inspectors/InspectorUIHelpers.h"
#include "Types/Color.h"
#include "Types/ColorUtils.h"
#include "Types/FormatNumber.h"
#include "UI/Controls/Label.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>

namespace GameEngine::InspectorUI
{

/// The inspector's color chip: one size and border for every color row, whatever owns the
/// value behind it. Callers hand it sRGB-encoded ARGB — the picker and the CSS palette both
/// speak sRGB bytes, so a linear value is encoded on the way in.
inline constexpr float kColorSwatchSizePx = 20.0f;
inline constexpr float kColorSwatchBorderRadiusPx = 3.0f;
inline constexpr std::uint32_t kColorSwatchBorderArgb = 0xFF555555u;

inline void StyleColorSwatch(UIElement* swatch, std::uint32_t argb)
{
    if (!swatch)
        return;
    swatch->Style()
        .Set(Style::Width, StyleLength::Px(kColorSwatchSizePx))
        .Set(Style::Height, StyleLength::Px(kColorSwatchSizePx))
        .Set(Style::MinWidth, StyleLength::Px(kColorSwatchSizePx))
        .Set(Style::MinHeight, StyleLength::Px(kColorSwatchSizePx))
        .Set(Style::BorderRadius,
             CornerRadiiTLTRBRBL{kColorSwatchBorderRadiusPx, kColorSwatchBorderRadiusPx,
                                 kColorSwatchBorderRadiusPx, kColorSwatchBorderRadiusPx})
        .Set(Style::BorderWidth, Box4{1.0f, 1.0f, 1.0f, 1.0f})
        .Set(Style::BorderColor,
             BorderColorsTRBL{kColorSwatchBorderArgb, kColorSwatchBorderArgb,
                              kColorSwatchBorderArgb, kColorSwatchBorderArgb})
        .Set(Style::BackgroundColor, argb)
        .Set(Style::Cursor, CursorStyle::Pointer);
}

/// What the color picker and the chip show for an HDR linear color: a unit color and an intensity that
/// multiplies it back.
struct ColorPickerState
{
    std::uint32_t Argb = 0xFFFFFFFFu;
    float Intensity = 1.0f;
};

/// The maximum intensity of a color whose component renders any brightness. A smaller maximum is for a component
/// that renders no more than that: a row lowers a brighter value to its maximum at the next pick.
inline constexpr float kNoMaxIntensity = std::numeric_limits<float>::max();

/// The picker state of an HDR linear color: the color divided by an intensity, encoded to sRGB bytes with its
/// alpha, and that intensity. The intensity is the brightest RGB channel, clamped to [1, maxIntensity]; a
/// maxIntensity of 1 keeps every channel within 0 to 1.
inline ColorPickerState HdrColorToPickerState(const ColorLinear& color, float maxIntensity)
{
    const float intensity = std::clamp(std::max({color.r, color.g, color.b}), 1.0f, maxIntensity);
    const ColorSRGB unit = ColorLinear(color.r / intensity, color.g / intensity, color.b / intensity, color.a).ToSRGB();
    return {ColorUtils::PackArgbRounded(unit.r, unit.g, unit.b, unit.a), intensity};
}

/// The HDR linear color a picker state stands for, alpha included; the inverse of HdrColorToPickerState.
inline ColorLinear PickerStateToHdrColor(std::uint32_t argb, float intensity, float maxIntensity)
{
    const float resolved = std::clamp(intensity, 1.0f, maxIntensity);
    const ColorLinear unit = ColorUtils::ArgbToLinear(argb);
    return {unit.r * resolved, unit.g * resolved, unit.b * resolved, unit.a};
}

/// How every inspector prints a color beside its chip.
inline std::string FormatColorRgb(float r, float g, float b)
{
    return "(" + FormatFixedPlaces(r, 2) + ", " + FormatFixedPlaces(g, 2) + ", " +
           FormatFixedPlaces(b, 2) + ")";
}

struct ColorSwatchRow
{
    Label* Name = nullptr;
    UIElement* Swatch = nullptr;
    Label* Value = nullptr;
};

/// A labeled color row: chip plus its value text. Both halves are click targets for the
/// picker — the caller registers the handler, because what an edit commits to (and how it
/// undoes) belongs to whoever owns the value, not to the row.
inline ColorSwatchRow AddColorSwatchRow(UIElement* parent, const std::string& labelText,
                                        const char* tooltip, std::uint32_t argb,
                                        const std::string& valueText)
{
    ColorSwatchRow row;
    if (!parent)
        return row;

    UIElement* rowElement = InspectorUI::AddRow(parent);
    row.Name = InspectorUI::AddLabel(rowElement, labelText, tooltip);
    if (row.Name)
        row.Name->AddClass("inspector-label-no-drag");

    UIElement* field = InspectorUI::AddFieldContainer(rowElement);
    if (!field)
        return row;
    field->AddClass("inspector-color-swatch-field");

    auto swatch = std::make_unique<UIElement>();
    row.Swatch = swatch.get();
    StyleColorSwatch(row.Swatch, argb);
    field->AddChild(std::move(swatch));

    auto value = std::make_unique<Label>();
    row.Value = value.get();
    row.Value->AddClass("inspector-text");
    row.Value->AddClass("inspector-color-swatch-value");
    row.Value->SetText(valueText);
    row.Value->Style().Set(Style::Cursor, CursorStyle::Pointer);
    field->AddChild(std::move(value));

    return row;
}

} // namespace GameEngine::InspectorUI
