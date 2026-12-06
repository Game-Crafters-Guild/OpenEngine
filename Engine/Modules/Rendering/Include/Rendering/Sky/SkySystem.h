#pragma once

#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector3.h"
#include "Rendering/Sky/SkySettings.h"
#include "Rendering/Sky/SkySystemConfig.h"
#include "Rendering/Sky/SolarPath.h"

#include <cmath>

namespace GameEngine {
namespace Rendering {

struct SkySystemState
{
    Mathematics::Vector3 sunDirWS = { 0.0f, 1.0f, 0.0f };
    Mathematics::Vector3 moonDirWS = { 0.0f, -1.0f, 0.0f };
    /// 0 = full sun primary lighting, 1 = full moon; smoothly ramped near sunset.
    float primaryMoonBlend = 0.0f;
};

inline float Smoothstep01(float edge0, float edge1, float x)
{
    if (edge1 <= edge0)
        return (x >= edge1) ? 1.0f : 0.0f;
    float t = Math::Clamp01((x - edge0) / (edge1 - edge0));
    return t * t * (3.0f - 2.0f * t);
}

/// Places the sun and the moon for the hour in `settings.timeOfDayHours`.
///
/// The sun rides its daily circle in `solarFrame` (see SolarPath.h):
///   sun(t) = SolarDirection(frame, cos(theta), sin(theta)),  theta = (t/24 - 0.25) * 2pi
/// so 06:00 is the eastern end of the celestial equator, 12:00 is solar noon and 18:00 the western
/// end. At latitude 0 on the equinox with north 0 the frame is exactly east = +X, meridian = +Y,
/// declination 0, and this is the great circle through the zenith.
///
/// The moon rides the SAME circle (the sun's declination), 2pi * moonArcPosition of hour angle behind
/// the sun, as the real moon trails it eastward through the month: at 0.25 it is due south at sunset
/// (the evening first quarter), and a growing moonArcPosition (AutoMoonArc) makes it rise later each
/// day. It has no declination of its own. The disc is lit toward the sun's direction, so its phase
/// follows from where the two sit.
// The handover band's spans in the sun's up component, below and above sunBelowHorizonDotThreshold.
inline constexpr float kMoonBlendSpanBelow = 0.12f;
inline constexpr float kMoonBlendSpanAbove = 0.07f;

// The up component of the sun's direction at and above which the primary light is the sun's alone:
// the handover band's upper edge, 0.02 (1.15 degrees) with the default config.
inline float SunOnlyUpDot(const SkySystemConfig& config)
{
    return config.sunBelowHorizonDotThreshold + kMoonBlendSpanAbove;
}

// How far the primary light has handed over from the sun to the moon, for a sun whose direction has
// `sunUpDot` as its up component: 0 while the sun is well up, 1 once it is below the twilight floor
// (the band's lower edge), smooth between. Always 0 when the config keeps the sun primary.
inline float PrimaryMoonBlend(const SkySystemConfig& config, float sunUpDot)
{
    if (!config.useMoonWhenSunBelowHorizon)
        return 0.0f;
    const float edgeMoonFull = config.sunBelowHorizonDotThreshold - kMoonBlendSpanBelow;
    return 1.0f - Smoothstep01(edgeMoonFull, SunOnlyUpDot(config), sunUpDot);
}

// The moon's illuminance as a fraction of its full-moon value, for the moon at `moonArcPosition` on
// its cycle (0 new, 0.5 full): Krisciunas and Schaefer's phase law (1991, PASP 103:1033),
// 10^(-0.4 (0.026 a + 4e-9 a^4)) for the phase angle a in degrees, the sun-moon angle seen from the
// moon, 180 - elongation. A quarter moon gives 0.091, a new moon nothing.
inline float MoonPhaseIlluminanceFraction(float moonArcPosition)
{
    float cycle = moonArcPosition - std::floor(moonArcPosition);
    const float phaseAngleDeg = std::abs(cycle - 0.5f) * 360.0f;
    const float magnitudes = 0.026f * phaseAngleDeg + 4e-9f * phaseAngleDeg * phaseAngleDeg * phaseAngleDeg * phaseAngleDeg;
    return phaseAngleDeg >= 179.0f ? 0.0f : std::pow(10.0f, -0.4f * magnitudes);
}

// The default moon's illuminance as a fraction of a clear sun's at full moon: moonLightIlluminanceScale,
// or 0 when the moon is hidden, so a hidden moon does not keep lighting the scene. The sky scales it to
// its Moonlight, the phase and the light it drives.
inline float LinkedLightMoonScale(const SkySystemConfig& config, bool showMoon)
{
    return showMoon ? config.moonLightIlluminanceScale : 0.0f;
}

inline void ComputeSimpleSunMoon(const SkySettings& settings,
                                 const SkySystemConfig& config,
                                 const SolarFrame& solarFrame,
                                 SkySystemState& outState)
{
    constexpr float kTwoPi = 2.0f * 3.14159265f;

    const float theta = SolarHourAngleRadians(settings.timeOfDayHours);
    outState.sunDirWS = SolarDirection(solarFrame, std::cos(theta), std::sin(theta));

    // The moon runs `cycle` of a turn behind the sun on the same circle.
    float cycle = settings.moonArcPosition;
    cycle = cycle - std::floor(cycle);
    const float moonTheta = theta - cycle * kTwoPi;
    outState.moonDirWS = SolarDirection(solarFrame, std::cos(moonTheta), std::sin(moonTheta));

    outState.primaryMoonBlend = PrimaryMoonBlend(config, outState.sunDirWS[1]);
}

// Helper that updates SkySettings primary sun direction/color/intensity based on the computed state.
// The caller can then use primarySunDir both for the sky shaders and to drive the main directional light.
//
// `sunTint` scales the SUN's share of the source colour only; the moon's share stays
// `config.moonColor` untouched. The tint is art direction for the sun; the moon's light has its own
// colour, config.moonColor. Pass white for no tint.
//
// `moonSourceIntensity` is the moon's own source on the same scale as primarySunIntensity: its
// illuminance for the phase, lifted to the top of the atmosphere as the sun's is. It follows the
// sky's Moonlight rather than the sun, so dimming the sun leaves the night sky where it is.
//
// The sky-view LUT lights the sky with both bodies at once, each at its own direction and source
// (sunSourceColor / sunSourceIntensity, moonDirWS / moonIntensity); the primary light's crossfade
// below is what the presentation and the linked directional light take.
inline void ApplySimpleLightingToSkySettings(const SkySystemState& state,
                                             const SkySystemConfig& config,
                                             const ColorLinear& sunTint,
                                             float moonSourceIntensity,
                                             SkySettings& ioSky)
{
    const float kSunIntensity = ioSky.primarySunIntensity > 0.0f ? ioSky.primarySunIntensity : 40.0f;

    const float w = config.useMoonWhenSunBelowHorizon ? state.primaryMoonBlend : 0.0f;

    Mathematics::Vector3 blendedDir = {
        state.sunDirWS[0] * (1.0f - w) + state.moonDirWS[0] * w,
        state.sunDirWS[1] * (1.0f - w) + state.moonDirWS[1] * w,
        state.sunDirWS[2] * (1.0f - w) + state.moonDirWS[2] * w,
    };
    // A moon opposite the sun — the default arc position — makes the midpoint of this lerp the
    // zero vector, and the zenith fallback would aim the primary light straight down from the
    // zenith for those frames. Snap to whichever body the blend already favors instead.
    constexpr float kDegenerateBlendLengthSq = 1e-4f;
    const float blendedLengthSq = blendedDir[0] * blendedDir[0] + blendedDir[1] * blendedDir[1] +
                                  blendedDir[2] * blendedDir[2];
    if (blendedLengthSq < kDegenerateBlendLengthSq)
    {
        blendedDir = (w < 0.5f) ? state.sunDirWS : state.moonDirWS;
    }
    ioSky.primarySunDir = blendedDir.NormalizeOr(Mathematics::Vector3(0.0f, 1.0f, 0.0f));

    ioSky.sunSourceIntensity = kSunIntensity;
    ioSky.sunSourceColor = sunTint;
    ioSky.moonIntensity = moonSourceIntensity;
    ioSky.primarySunIntensity = kSunIntensity * (1.0f - w) + moonSourceIntensity * w;

    ioSky.primarySunColor = ColorLinear((1.0f - w) * sunTint.r + w * config.moonColor.r,
                                        (1.0f - w) * sunTint.g + w * config.moonColor.g,
                                        (1.0f - w) * sunTint.b + w * config.moonColor.b);
}

} // namespace Rendering
} // namespace GameEngine
