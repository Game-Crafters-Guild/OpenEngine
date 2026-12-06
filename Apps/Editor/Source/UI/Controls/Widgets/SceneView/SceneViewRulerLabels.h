#pragma once

#include <optional>
#include <string>

namespace GameEngine
{

// The text of the 2D Scene View rulers (SceneViewRulerOverlay).

// A world value for a ruler label: a whole number bare, else with the decimals its magnitude needs (12.5, 1.25,
// 0.125), trailing zeros trimmed.
std::string RulerLabel(float value);

// The corner readout: the pixel-perfect scale ("2x") when `pixelPerfectScale` holds one, else the pixels a world unit
// spans with a fixed count of decimals for each count of whole digits ("0.25 px", "9.40 px", "13.0 px", "250 px").
std::string MagnificationLabel(float worldPerPixel, std::optional<int> pixelPerfectScale);

} // namespace GameEngine
