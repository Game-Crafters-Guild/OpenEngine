#pragma once

#include "Mathematics/Vector3.h"
#include "Rendering/Core/Handle.h"
#include "Rendering/Sky/SkyAerosol.h"
#include "Rendering/Sky/SkyPlanet.h"
#include "Types/Color.h"

#include <cstdint>

namespace GameEngine {
namespace Rendering {

// How the sky-view LUT (and therefore the on-screen sky + IBL bake) handles the
// region below the horizon. The mode is baked INTO the LUT — flipping it re-bakes.
//   ContinueHorizon - fold below-horizon texels up to the grazing horizon so the
//                     atmospheric color continues smoothly downward (no ground).
//   PlanetGround    - march the ray to the planet and shade a lit Lambertian floor
//                     that tracks the sun.
//   StylizedGround  - leave the raw march (~black) below; the on-screen composite
//                     paints the stylized ground over it.
enum class SkyBelowHorizonMode : uint32_t
{
    ContinueHorizon = 0,
    PlanetGround    = 1,
    StylizedGround  = 2,
};

// The sun's apparent angular RADIUS from Earth: half its ~0.533 degree apparent diameter, radians.
inline constexpr float kSunAngularRadiusRad = 0.004651f;

/// The planet floor's default reflectance, neutral: typical land (grass about 0.25, bare soil 0.17,
/// concrete 0.3 to 0.45). The sky's ground albedo keys, its settings and its default atmosphere
/// all start from it.
inline constexpr float kDefaultGroundAlbedo = 0.3f;

// High-level sky configuration for a frame.
// For now we keep this tightly focused on a primary sun and exposure; we
// will extend it with more detailed atmospheric parameters as we move to
// a full Hillaire-style model.
struct SkySettings
{
    // Hours in [0, 24). With the auto sun, the hour that places it; with a sun set by hand or a
    // followed light, the hour the dome's keys read (on a planet, over the ground under the camera).
    float timeOfDayHours = 12.0f;
    // Hours in [0, 24). The hour the sky dome's day keys read this frame: the followed light's hour,
    // the preview hour, or the local solar hour over the ground under the main camera on a planet.
    float dayKeyHours = 12.0f;
    // True when the sky follows a light (SkySunIlluminance::FollowedSunLight): timeOfDayHours is then
    // that light's hour, not the component's.
    bool sunFollowsLight = false;
    // Exposure in photographic "stops"; scene multiplier is 2^exposureEV.
    float exposureEV = 0.0f;
    float padding0 = 0.0f;

    // Continuous sun direction used for atmosphere scattering LUT generation.
    Mathematics::Vector3 scatteringSunDir = { 0.0f, 1.0f, 0.0f };
    float paddingScatteringSunDir = 0.0f;

    // Primary blended light direction used by disk/lighting presentation.
    Mathematics::Vector3 primarySunDir = { 0.0f, 1.0f, 0.0f };
    float padding1 = 0.0f;

    /// Colour of the primary celestial source ABOVE the atmosphere: the sun's white scaled by the
    /// authored stylistic tint (SkyEnvironment::SunTintKeys, white by default) crossfading to the
    /// moon's own untinted colour at night. The sky passes apply the atmosphere's own extinction
    /// themselves — the sky-view LUT multiplies the transmittance into its in-scatter source term
    /// per march step, the sun disc multiplies it along the view ray — so this value stays
    /// un-attenuated or sunset reddening is applied twice.
    ColorLinear primarySunColor{1.0f, 1.0f, 1.0f};
    /// The same source AFTER that extinction: the colour a GROUND-level surface is lit by, so warm
    /// and dim at low elevation, unchanged overhead (the light's authored illuminance is already a
    /// ground value, so the extinction is taken relative to the zenith path), near-black below the
    /// horizon. Drives the linked directional light and the fog sun; never a sky-shader input.
    ColorLinear primarySunGroundColor{1.0f, 1.0f, 1.0f};
    float primarySunIntensity = 10.0f;
    /// The sun's own source, colour above the atmosphere and intensity on primarySunIntensity's
    /// scale, without the handover to the moon: the sky-view LUT's sun term.
    ColorLinear sunSourceColor{1.0f, 1.0f, 1.0f};
    float sunSourceIntensity = 10.0f;
    bool showSunDisk = true;
    /// Stylistic multiplier on the DRAWN sun disk radius (CPU clamps from
    /// SkyEnvironment::SunSize; 1 = kSunAngularRadiusRad, the physical radius). Scales the disk
    /// only — the sun's irradiance, the linked directional light and the glare source width
    /// are all independent of it.
    float sunSize = 1.0f;

    // The moon: the world-space direction toward it, and its source on primarySunIntensity's scale
    // (its illuminance for the phase, lifted to the top of the atmosphere as the sun's is). It
    // lights the sky-view LUT as its second source and sets the disc's radiance; 0 = no moon.
    Mathematics::Vector3 moonDirWS = { 0.0f, -1.0f, 0.0f };
    float moonIntensity = 0.0f;

    /// Apparent moon disk radius in radians (CPU sets from SkyEnvironment.MoonSize).
    float moonAngularRadius = 0.026f;
    bool showMoonDisk = true;
    float sunSize2D = 1.0f;
    float moonSize2D = 0.334f;
    float skyPan2D = 0.0f;
    float moonExposureEV = 1.29f;

    float moonArcPosition = 0.5f;
    bool fallingStarsEnabled = true;
    float fallingStarIntervalSeconds = 5.0f; // the mean time between two falling stars

    float nightSkyBlend = 0.0f;
    float skyTimeSeconds = 0.0f;
    /// The faintest star drawn, as a visual magnitude against a natural moonless sky.
    float starLimitingMagnitude = 7.25f;
    /// Artistic: the exponent on a star's energy relative to a magnitude 6.5 star (1 = physical).
    float starHighlightCompression = 0.775f;
    /// The twinkle's amplitude at airmass 10 (about 6 degrees up); none at the zenith.
    float starTwinkleAmount = 0.3f;
    /// Artistic: the brightest stars' soft glow, as a multiple of their light added around them (0 = none).
    float starGlow = 0.9f;
    /// Artistic: the twinkle's rate, a multiple of a slow twinkle (real scintillation is tens of hertz).
    float starTwinkleRate = 1.0f;
    /// Artistic: the core's size (1 = physical), the spikes' share of the glow, their length in glow
    /// radii, and the shape (0 = the round point, 1 = the sparkle).
    float starCoreScale = 0.75f;
    float starSpikes = 0.2f;
    float starSpikeLength = 0.6f;
    uint32_t starShape = 0;
    /// The observer: 0 = a dark-adapted eye (the glare, faint stars fading to white), 1 = a camera
    /// (the same stars without the glare, each in its catalog color).
    uint32_t starObserver = 0;
    float hdriIntensity = 1.0f;
    float skyboxRotationRadians = 0.0f;
    /// Linear multiplier on the image-based-lighting ambient + reflections
    /// (SkyEnvironment.IblIntensity); pushed to ImageBasedLightingFeature.
    float iblIntensity = 1.0f;
    /// IBL-only lower-hemisphere darkening (SkyEnvironment.IblLowerHemisphereDarkness):
    /// baked into the env capture, leaves the visible sky unchanged. 0 = off, 1 = black.
    float iblLowerHemisphereDarkness = 1.0f;
    /// SkyEnvironment.IblHeightCorrection: a flat planet's sky light follows each point's height. Without
    /// it a flat planet's environment block carries no table (SkyEnvironmentSource::SkyLightScale), and its
    /// colour passes draw without SkyLightFlatHeight, so their variants compile no height correction.
    bool iblHeightCorrection = false;

    /// Ambient gradient tint (scene-linear RGB) multiplied into the diffuse IBL irradiance
    /// only. Blended by world-normal.y (up=Sky, horizon=Equator, down=Ground). Mirrors
    /// SkyEnvironment.AmbientTint*. White = identity. Consumed at IBL sampling time via the
    /// EnvData UBO (NOT baked into the cubes), so editing it never triggers a re-bake.
    ColorLinear ambientTintSky{1.0f, 1.0f, 1.0f};
    ColorLinear ambientTintEquator{1.0f, 1.0f, 1.0f};
    ColorLinear ambientTintGround{1.0f, 1.0f, 1.0f};

    /// Gradient sky (SkyEnvironment.Mode == Gradient). 0 = Physical atmosphere (default),
    /// 1 = stylized 3-color gradient. The gradient colors below are scene-linear radiance
    /// (the system has already folded in GradientSkyIntensity / the 203-nit reference white),
    /// blended by view-direction.y (up=Top, horizon=Horizon, down=Bottom) for BOTH the visible
    /// dome and the IBL capture, so the ambient/reflections derive from the same gradient.
    uint32_t skyMode = 0;
    ColorLinear gradientSkyTopColor{0.0f, 0.0f, 0.0f};
    ColorLinear gradientSkyHorizonColor{0.0f, 0.0f, 0.0f};
    ColorLinear gradientSkyBottomColor{0.0f, 0.0f, 0.0f};

    /// Matches `SkyEnvironment.GroundAlbedo`; used for the procedural sky below-horizon blend (`sky_render.frag`).
    ColorLinear groundAlbedo{kDefaultGroundAlbedo, kDefaultGroundAlbedo, kDefaultGroundAlbedo};
    /// Scene-linear below-horizon ground tint used at night.
    ColorLinear groundNightColor{0.025f, 0.025f, 0.035f};
    /// Multiplier on `groundAlbedo` for the below-horizon tint (legacy default 0.8).
    float groundBrightness = 0.8f;
    /// Selects the below-horizon LUT bake mode (continue horizon / lit planet ground / stylized ground).
    /// Mirrors `SkyEnvironment.BelowHorizonMode`; folded into the sky-view LUT + IBL digests.
    uint32_t belowHorizonMode = 0;
    /// How quickly the sky lerps to ground when looking below the horizon; higher = less dark LUT near the rim.
    float belowHorizonBlendSharpness = 2.0f;
    /// Strength of the dark sky-view LUT band below the horizon. 0 = remove it, 1 = current physically-derived darkness.
    float belowHorizonDarkness = 1.0f;
    /// Color used for the dark sky-view LUT band below the horizon.
    ColorLinear belowHorizonDarkColor{0.02f, 0.02f, 0.025f};
    /// PlanetGround floor haze: multiplier on the physical aerial-perspective extinction.
    /// 1 = crisp ground to the horizon; higher softens the ground/horizon transition.
    float groundHazeStrength = 1.0f;
    /// Tint mixed over the sky LUT in a band just under the horizon (replaces the default dark fringe).
    ColorLinear groundHorizonColor{0.04f, 0.05f, 0.07f};
    /// Rim tint at night; shaders mix with `groundHorizonColor` using `nightSkyBlend`. Default matches sRGB `#020305` (scene-linear).
    ColorLinear groundHorizonNightColor{0.000607054f, 0.000910581f, 0.001517635f};
    /// Procedural night sky gradient at the horizon (`sky_render` / Tier 2).
    ColorLinear nightSkyHorizonColor{0.12f, 0.035f, 0.19f};
    /// Day rim half-width in cosine space (larger = wider rim; typical 0.02–0.06).
    float groundHorizonCosWidth = 0.035f;
    /// Night rim half-width; shaders mix with `groundHorizonCosWidth` using `nightSkyBlend`.
    float groundHorizonNightCosWidth = 0.035f;

    /// The planet under the atmosphere: the flat scene's planet unless a spherical terrain sets it.
    SkyPlanet planet{};
    /// The atmosphere's aerosol scattering and absorption model (optical depth at 550 nm, Angstrom
    /// exponent, and single-scattering albedo). Defaults to CrispDay.
    SkyAerosol aerosol{};
    /// Meters: the height above the planet's surface of the ground under the main camera, which the
    /// lighting bakes near (SkyLightingBakeAltitude). 0 where no terrain is under the camera.
    float groundAltitudeUnderCamera = 0.0f;
    /// The world the sky system read that ground in (World::GetWorldId; 0 where no sky system wrote it). Another
    /// world is a cut for the lighting's bake height.
    uint64_t groundWorldId = 0;

    TextureHandle environmentTexture{};
};

} // namespace Rendering
} // namespace GameEngine
