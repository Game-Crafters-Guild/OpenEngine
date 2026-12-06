#pragma once

#include "Types/Color.h"

namespace GameEngine {
namespace Rendering {

// The constants of the simple sun and moon model the sky system runs (SkySystem.h), on its own so a
// component that derives a default from them does not take in the model's functions.
struct SkySystemConfig
{
    // If true, when the sun is sufficiently below the horizon we switch the primary light to the moon.
    bool useMoonWhenSunBelowHorizon = true;

    // Legacy midpoint for sun/moon handoff; the actual lighting cross-fade spans a band
    // around this value so primary color does not pop at sunset.
    float sunBelowHorizonDotThreshold = -0.05f;

    // A full moon's illuminance as a fraction of a clear sun's, both on a surface facing them high in
    // the sky: 0.25 lx against 100 000 lx (Krisciunas and Schaefer 1991, PASP 103:1033: V = -12.73,
    // about 0.27 lx above the atmosphere). The same fraction sets the moon's light, its in-scatter in
    // the sky and its disc; the phase scales all three (MoonPhaseIlluminanceFraction).
    float moonLightIlluminanceScale = 2.5e-6f;
    // The color of the moon's light at unit luminance, linear Rec.709. A look value: cooler than the disc's
    // color (GE_MOON_TINT, Includes/moon_disc.glsl) at the same luminance, so the night is blue in its light.
    // sky_view_lut.comp carries the same values as GE_MOON_LIGHT_TINT.
    ColorLinear moonColor{0.758952f, 0.997480f, 1.734748f};
};

} // namespace Rendering
} // namespace GameEngine
