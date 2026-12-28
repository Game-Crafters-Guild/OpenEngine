#pragma once

#include "Rendering/Sky/SkyRenderer.h" // AtmosphereParametersGPU
#include "Rendering/Sky/SkySystem.h"   // SkySystemConfig, SkySystemState
#include "Types/Color.h"

namespace GameEngine {
namespace Rendering {

/// The atmosphere the sky LUTs bake on the flat scene's planet for `aerosol`, as the ground-level
/// evaluators below take it. Callers with no authored aerosol pass `SkyAerosol::CrispDay()`.
AtmosphereParametersGPU ScatteringAtmosphere(const SkyAerosol& aerosol);

/// Colour of the primary celestial source as it reaches the GROUND: `colorAboveAtmosphere`
/// attenuated by the extra air mass its light travels through at elevation `sourceUpDot` (the
/// zenith cosine of the direction toward the source: 1 = overhead, 0 = on the horizon, < 0 = below
/// it, where the path runs through the planet and the result falls to ~0).
///
/// Relative to the Crisp day (SkyAerosol::CrispDay()) zenith path: an overhead source on a Crisp
/// day comes through unchanged, hazier presets dim and warm it, cleaner air transmits more, and
/// lower elevations add slant-path extinction on top.
///
/// The extinction is the optical-depth integral `sky_transmittance_lut.comp` bakes — same
/// Rayleigh/Mie densities, Mie absorption and ozone, same 512-step midpoint quadrature — evaluated on the CPU at the planet
/// surface, because a directional light's colour is decided long before that LUT is sampled.
///
/// It is meaningful ABOVE the horizon, where it is the integral the LUT stores (the LUT maps mu
/// over the rays that leave the atmosphere, with the horizon on its edge column; same model, the
/// LUT's resolution and bilinear read are the difference).
///
/// BELOW the horizon the LUT's readers return 0 (the planet is in the way), while this evaluator
/// takes the chord straight through the planet: hundreds of kilometres of full-density air,
/// transmittance ~0 as well. The depth below the horizon is additionally floored at the grazing
/// value here: the chord is SHORTER than the grazing path for the first degree after a source sets,
/// so without the floor a setting sun brightens before it goes out.
///
/// (The dome does not use this: the sky-view and multiscatter marches read the LUT, with the
/// planet's shadow, at every sample.)
///
/// Ground consumers only. The sky's own passes attenuate for themselves — the sky-view LUT
/// multiplies the per-step transmittance into its in-scatter source term and the sun disc
/// multiplies the LUT along the view ray — so handing this colour to a sky shader would count the
/// extinction twice.
ColorLinear EvaluateGroundLevelSunColor(const AtmosphereParametersGPU& atmosphere,
                                        const ColorLinear& colorAboveAtmosphere,
                                        float sourceUpDot);

/// The factor that lifts an authored Crisp-day ground illuminance to the sky's top-of-atmosphere
/// irradiance: the reciprocal of the Rec.709 luminance of Crisp day's zenith transmittance from
/// the same optical-depth integral `sky_transmittance_lut.comp` bakes (about 1.21).
float SkySourceIlluminanceScale();

/// The two celestial bodies' ground-level colours, each extinguished at its OWN elevation, and how
/// far the primary light has handed over from the sun to the moon. Evaluated once per frame (each
/// colour is a transmittance integral); the mixes below derive the colours the frame consumes.
///
/// Mixing the two DIRECTIONS first and extinguishing once is the trap this exists to close. With
/// the default antipodal moon the blended direction flips sign at blend 0.5, so a single evaluation
/// jumps from "sun three degrees under the western horizon" to "moon four degrees over the eastern
/// one" in one step, and the light snaps back on from the wrong side of the sky with a source that
/// is still half white. Extinguishing each body where it actually is keeps the handoff continuous.
struct SkyBodyGroundColors
{
    /// The sun's ground colour: the sun tint extinguished at the sun's elevation, scene-linear.
    ColorLinear Sun{0.0f, 0.0f, 0.0f};
    /// The moon's ground colour: SkySystemConfig::moonColor extinguished at the moon's elevation.
    ColorLinear Moon{0.0f, 0.0f, 0.0f};
    /// The handover weight w in [0, 1]: state.primaryMoonBlend clamped, 0 when the config keeps the
    /// sun primary.
    float MoonBlend = 0.0f;
};

/// `sunTint` is the SUN's above-atmosphere colour: white for the physical sky, or the authored
/// stylistic tint. The moon's source is `config.moonColor` ALONE, untouched by the sun's tint: the
/// colour of the moon's light at unit luminance (its illuminance is applied by the caller).
SkyBodyGroundColors EvaluateBodyGroundColors(const AtmosphereParametersGPU& atmosphere,
                                             const SkySystemConfig& config,
                                             const SkySystemState& state,
                                             const ColorLinear& sunTint);

/// Ground-level colour of the PRIMARY light source across the sun/moon handoff (the sky's
/// primarySunGroundColor): the two bodies' ground colours mixed by colour, (1 - w) x sun + w x moon.
ColorLinear MixPrimaryGroundColor(const SkyBodyGroundColors& bodies);

/// Colour of a directional light that carries both bodies, as the sky drives a linked light: the
/// two ground colours mixed by the energy each delivers rather than by colour,
/// (1 - w) x sun + w x moonLightScale x moon. Both terms sit on the light's day scale, so
/// `moonLightScale` is the moon's illuminance as a fraction of the sun's (LinkedLightMoonScale) and
/// the light's Intensity stays the author's day value. By day (w == 0) this is the sun's ground
/// colour exactly; at full night (w == 1) the moon's times `moonLightScale`; between, each body
/// fades by its own share and neither is dimmed twice.
ColorLinear MixLinkedLightGroundColor(const SkyBodyGroundColors& bodies, float moonLightScale);

} // namespace Rendering
} // namespace GameEngine
