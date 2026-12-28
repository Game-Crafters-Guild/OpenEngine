#pragma once

#include "Mathematics/RectInt.h"

#include <optional>
#include <string>
#include <string_view>

namespace GameEngine::Platform
{

/// The value of the `--window` launch flag of the editor and the Player: the window's client area
/// in screen coordinates (pixels; points on macOS).
struct WindowGeometry
{
    /// The client size, and its top-left corner when HasPosition is true.
    Mathematics::RectInt Rect;
    /// False when the value gives only a size: the operating system places the window.
    bool HasPosition = false;
};

/// Parses `<width>x<height>[+<x>+<y>]`. The width and the height are positive; x and y can be
/// negative (`+-1920+0`). Nullopt for all other text.
std::optional<WindowGeometry> ParseWindowGeometry(std::string_view text);

/// The refusal message for a `--window` value that ParseWindowGeometry does not accept. It names
/// the value and the form.
std::string WindowGeometryRefusal(std::string_view value);

} // namespace GameEngine::Platform
