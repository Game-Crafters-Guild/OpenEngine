#include "UIAccentStyleHelper.h"

#include "Types/ColorUtils.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/UIStyle.h"

#include <string>

namespace GameEngine
{
namespace UI
{
namespace AccentStyleHelper
{

uint32_t CalculateHoverColor(uint32_t argb)
{
    uint8_t a = (argb >> 24) & 0xFF;
    uint8_t r = (argb >> 16) & 0xFF;
    uint8_t g = (argb >> 8) & 0xFF;
    uint8_t b = argb & 0xFF;

    constexpr float kLightenFactor = 0.30f;
    r = static_cast<uint8_t>(r + static_cast<int>((255 - r) * kLightenFactor));
    g = static_cast<uint8_t>(g + static_cast<int>((255 - g) * kLightenFactor));
    b = static_cast<uint8_t>(b + static_cast<int>((255 - b) * kLightenFactor));

    return (static_cast<uint32_t>(a) << 24) |
           (static_cast<uint32_t>(r) << 16) |
           (static_cast<uint32_t>(g) << 8) |
           static_cast<uint32_t>(b);
}

uint32_t CalculatePressedColor(uint32_t argb)
{
    uint8_t a = (argb >> 24) & 0xFF;
    uint8_t r = (argb >> 16) & 0xFF;
    uint8_t g = (argb >> 8) & 0xFF;
    uint8_t b = argb & 0xFF;

    constexpr float kDarkenFactor = 0.25f;
    r = static_cast<uint8_t>(static_cast<int>(r * (1.0f - kDarkenFactor)));
    g = static_cast<uint8_t>(static_cast<int>(g * (1.0f - kDarkenFactor)));
    b = static_cast<uint8_t>(static_cast<int>(b * (1.0f - kDarkenFactor)));

    return (static_cast<uint32_t>(a) << 24) |
           (static_cast<uint32_t>(r) << 16) |
           (static_cast<uint32_t>(g) << 8) |
           static_cast<uint32_t>(b);
}

namespace
{
uint32_t ScaleRgb(uint32_t argb, float factor)
{
    const uint8_t a = (argb >> 24) & 0xFF;
    const uint8_t r = static_cast<uint8_t>(((argb >> 16) & 0xFF) * factor);
    const uint8_t g = static_cast<uint8_t>(((argb >> 8) & 0xFF) * factor);
    const uint8_t b = static_cast<uint8_t>((argb & 0xFF) * factor);
    return (static_cast<uint32_t>(a) << 24) |
           (static_cast<uint32_t>(r) << 16) |
           (static_cast<uint32_t>(g) << 8) |
           static_cast<uint32_t>(b);
}
}

uint32_t CalculatePickerColor(uint32_t argb)
{
    return ScaleRgb(argb, 0.675f);
}

uint32_t CalculatePickerHoverColor(uint32_t argb)
{
    return ScaleRgb(argb, 0.75f);
}

uint32_t CalculatePickerPressedColor(uint32_t argb)
{
    return ScaleRgb(argb, 0.60f);
}

std::string GenerateAccentColorCSS(uint32_t accentColor)
{
    using ColorUtils::FormatHexColor;
    using ColorUtils::HexColorForm;
    const std::string accentRgb = std::to_string((accentColor >> 16) & 0xFF) + ", " +
                                  std::to_string((accentColor >> 8) & 0xFF) + ", " +
                                  std::to_string(accentColor & 0xFF);
    const std::string accentHex = FormatHexColor(accentColor, HexColorForm::Rgb);

    // Only the :root token overrides are dynamic. Every accent-driven rule
    // lives in the static theme stylesheets and consumes these variables
    // (tokens.css declares the defaults), so changing the accent is a
    // variable redefinition, never a second copy of the rules.
    return ":root { "
           "--ui_color_accent: " + accentHex + "; "
           "--ui_color_accent_highlight: rgba(" + accentRgb + ", 0.3); "
           "--ui_color_accent_translucent: rgba(" + accentRgb + ", 0.2); "
           "--ui_color_accent_tool_active: rgba(" + accentRgb + ", 0.5); "
           "--ui_color_accent_blue: " + accentHex + "; "
           "--ui_color_accent_blue_hover: " + FormatHexColor(CalculateHoverColor(accentColor), HexColorForm::Rgb) + "; "
           "--ui_color_accent_blue_pressed: " + FormatHexColor(CalculatePressedColor(accentColor), HexColorForm::Rgb) + "; "
           "--ui_color_picker_accent: " + FormatHexColor(CalculatePickerColor(accentColor), HexColorForm::Rgb) + "; "
           "--ui_color_picker_accent_hover: " + FormatHexColor(CalculatePickerHoverColor(accentColor), HexColorForm::Rgb) + "; "
           "--ui_color_picker_accent_pressed: " + FormatHexColor(CalculatePickerPressedColor(accentColor), HexColorForm::Rgb) + "; "
           "}";
}

std::shared_ptr<Stylesheet> BuildAccentColorStylesheet(uint32_t accentColor)
{
    std::string cssText = GenerateAccentColorCSS(accentColor);
    auto sheet = std::make_shared<Stylesheet>();
    if (!UIParsing::CSSParser::ParseStylesFromString(cssText.c_str(), *sheet))
        return nullptr;
    return sheet;
}

} // namespace AccentStyleHelper
} // namespace UI
} // namespace GameEngine
