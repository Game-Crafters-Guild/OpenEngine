#pragma once

#include "Mathematics/Angle.h"
#include "Mathematics/Vector3.h"

#include <cstdint>

namespace GameEngine {
namespace Mathematics {
struct WorldPosition;
}
namespace Rendering {
struct SkyPlanet;

// The sky's planet geometry: a point's height and up, the LUT's horizon frame, the LUT's altitude bands (250 m wide
// to 1 km, then a quarter octave each, in Earth's atmosphere after SkyPlanet::AtmosphereScale; band 0 at or below
// the surface), the lighting's bake height, and the height rule of a sphere's planet light (SkyLightViewPlanetShare).

/// The eye a sky-view LUT is baked from: its altitude band, its height over the surface in meters (in
/// Earth's atmosphere) and its world position.
struct SkyViewLutEye
{
    uint32_t Band = 0u;
    float Altitude = 0.0f;
    Mathematics::Vector3 Position{};
};

/// The sky's eye on its planet: the one source of the sky's up, altitude and draw eye for every reader. Each value is
/// computed in double from the exact eye and rounds once, so an eye a few meters over an Earth-size planet keeps its
/// height to the millimeter. The flat planet lies under the eye at every x and z, so no value depends on them.
struct SkyPlanetEye
{
    /// The unit up of the sky at the eye, along the line of SkyViewLutEyePosition: on a spherical planet the
    /// direction from the planet's center to the eye (+Y at the center); on the flat planet +Y.
    Mathematics::Vector3 Up{0.0f, 1.0f, 0.0f};
    /// The eye's height above the planet's surface, in meters: on the flat planet above the plane
    /// y = Center.Y + Radius. Negative below the surface.
    float Altitude = 0.0f;
    /// The eye in the sky's 32-bit frame, where the atmosphere's planet center is the center rounded once
    /// (SkyRenderer::FillDefaultAtmosphere): on a spherical planet the eye rounded once; on the flat planet the
    /// point at the eye's height straight over the center, so the draw sees the planet under the eye.
    Mathematics::Vector3 SkyFramePosition{};
};

/// The eye at the exact world position `eye` (CameraEye) on `planet`. A 32-bit point gives its exact
/// value through Mathematics::WorldPosition::FromVector3.
SkyPlanetEye ResolveSkyPlanetEye(const Mathematics::WorldPosition& eye, const SkyPlanet& planet);

/// The world position the sky-view LUT is baked from for an eye at `eye` in `band`: on the flat
/// planet (0, band altitude, 0), so the LUT's up is +Y; on a spherical planet the point at the band
/// altitude, times the atmosphere scale, above the surface under the eye.
Mathematics::Vector3 SkyViewLutEyePosition(const Mathematics::Vector3& eye, const SkyPlanet& planet, uint32_t band);

/// The world `direction` in the LUT's horizon frame around the unit `up` (sky_view_lut.comp): x east,
/// y up, z north; north is +Z, or +X where `up` is within 0.98 of the Z axis. Around +Y it is `direction`.
Mathematics::Vector3 SkyHorizonDirection(const Mathematics::Vector3& direction, const Mathematics::Vector3& up);

/// How far the horizon of a sphere of `planetRadiusMeters` lies below the level for an eye
/// `altitudeMeters` above it: acos(R / (R + h)). 0 at or below the surface.
Mathematics::Radians HorizonDipRadians(float altitudeMeters, float planetRadiusMeters);

/// The unit `horizonDirection` (SkyHorizonDirection) raised by `dip` at the same bearing, at most to
/// the zenith: the most directly lit ground an eye with that horizon dip sees. Unchanged at dip 0.
Mathematics::Vector3 RaiseByHorizonDip(const Mathematics::Vector3& horizonDirection, Mathematics::Radians dip);

/// The band a camera at `altitudeMeters` above the planet surface is in.
uint32_t SkyViewLutAltitudeBand(float altitudeMeters);

/// The altitude the sky-view LUT is baked at for `band`: the band's lower edge, so band 0 bakes at
/// the ground.
float SkyViewLutBandAltitude(uint32_t band);

/// The eye of the sky-view LUT the sky is drawn from, for a camera at `camera`: the camera's band.
SkyViewLutEye ResolveSkyViewLutEye(const Mathematics::Vector3& camera, const SkyPlanet& planet);

/// Meters, in Earth's atmosphere: the lighting bakes at a multiple of this step. The mirror test in
/// SkyAtmosphereLutReferenceTests sets it: at a gap of half a step plus the margin, the sky light
/// stays within 3 % at every sun angle it checks. The horizon at the sea level sets the limit.
inline constexpr float kSkyLightingBakeStepMeters = 16.0f;
/// Meters, in Earth's atmosphere: the ground moves this far past half a step before the bake height
/// changes, so a ground near a step's edge does not rebake the lighting back and forth.
inline constexpr float kSkyLightingBakeMarginMeters = 12.0f;

/// Meters (after SkyPlanet::AtmosphereScale): the previous bake height while the ground is within half
/// a step plus the margin of it, else the ground rounded to a whole step. Never below the surface.
float SkyLightingBakeAltitude(float groundAltitudeMeters, float previousBakeAltitudeMeters);

/// The lighting's bake eye: at `bakeAltitudeMeters` over the ground under the camera, or the camera's eye
/// when it is at that height. Flat planet: (0, bake height, 0). Sphere: the up snaps to about 0.25 degrees.
SkyViewLutEye ResolveSurfaceSkyViewLutEye(const Mathematics::Vector3& camera, const SkyPlanet& planet,
                                          float bakeAltitudeMeters);

/// The kind of world whose sky light a view draws: no planet, a flat planet, or a spherical planet.
enum class SkyLightWorld : uint8_t
{
    None,
    Flat,
    Sphere,
};

/// The sky light a view of a spherical planet draws with. Plain: the lighting cubes as they baked over the
/// ground under the main camera. Planet: each point's own sun angle and height (MaterialKeyword::SkyLightSphere).
enum class SkyLightViewVariant : uint8_t
{
    Plain,
    Planet,
};

/// Meters over the ground under a view's camera: at and under this height the view draws the plain light only.
inline constexpr float kSkyLightPlanetShareFromMeters = 125.0f;
/// Meters over the ground under a view's camera: at and over this height the view draws the planet light only.
inline constexpr float kSkyLightPlanetShareToMeters = 250.0f;

/// The share of the planet light in one view's sky light, from 0 (the plain light) to 1 (the planet light), for a
/// camera `heightOverGroundMeters` over the ground under it: a smoothstep from kSkyLightPlanetShareFromMeters to
/// kSkyLightPlanetShareToMeters, the same up and down. Only a sphere takes a share over 0; a NaN height takes 0.
float SkyLightViewPlanetShare(SkyLightWorld world, float heightOverGroundMeters);

/// The variant a view with planet light share `share` draws with: the plain light only at a share of 0.
SkyLightViewVariant SkyLightViewVariantOf(float share);

/// Seconds: a view's drawn share moves from 0 to 1 in no less than this time, so a one-frame change of the ground
/// under its camera (a cliff, a finer ground page) is spread over the frames that follow.
inline constexpr float kSkyLightShareChangeSeconds = 0.5f;
/// The most a view's drawn share moves in one frame, at any frame rate: at 8 frames a second a full hand-over takes
/// 1 s, and a frame of it moves the far ground's light by at most 0.6 display level at the P-600 test pose.
inline constexpr float kSkyLightShareMaxFrameStep = 0.125f;
/// Meters: a camera that moves further than this between two decisions is a cut (IsSkyLightCut). A flight covers
/// it in one frame only at 15 km/s at 60 frames a second.
inline constexpr float kSkyLightViewCutMeters = 250.0f;
/// Seconds: a camera not decided for longer than this is a cut (IsSkyLightCut).
inline constexpr double kSkyLightViewCutSeconds = 1.0;

/// True when a camera's sky light takes its target at once instead of at a limited rate: a first decision or another
/// scene or planet (`newScene`), a move of more than kSkyLightViewCutMeters since the last decision, or more than
/// kSkyLightViewCutSeconds since it. A view's share and the lighting's bake height read this one rule.
bool IsSkyLightCut(bool newScene, float movedMeters, double elapsedSeconds);

/// The share a view draws this frame: `previous` moved toward the height rule's `target` by at most
/// `elapsedSeconds / kSkyLightShareChangeSeconds` and at most kSkyLightShareMaxFrameStep; `target` itself once it is
/// within that step, so a hovering view settles on its height's share exactly.
float StepSkyLightViewShare(float previous, float target, float elapsedSeconds);

/// Meters a second of a 100 km atmosphere, on the animation clock: how fast the lighting's bake height follows the
/// ground under the camera. In world meters it is this times SkyPlanet::AtmosphereScale (9 m/s with 10 km of air).
/// The same at every frame rate where the cubes bake every 0.267 s or sooner.
inline constexpr float kSkyLightingBakeMetersPerSecond = 90.0f;
/// Seconds on the animation clock: the shortest time between two moves of the bake height (the cubes' bake interval
/// at 60 frames a second), so a high frame rate does not bake the cubes more often.
inline constexpr double kSkyLightingBakeStepSeconds = 0.133;
/// Meters of a 100 km atmosphere (in world meters, this times SkyPlanet::AtmosphereScale): the largest move of the
/// bake height in one bake of the cubes. At the P-600 test pose it changes the far ground's light by 0.33 level.
inline constexpr float kSkyLightingBakeMaxStepMeters = 24.0f;
/// Calls of the bake height's tracker (one a frame): it waits at most this many for the cubes to bake its current
/// height, then moves on, so a scene whose cubes do not bake from the sky (a reflection probe lights it) moves too.
inline constexpr uint32_t kSkyLightingBakeHoldCalls = 32;

/// Meters: `current` moved toward `target` by kSkyLightingBakeMetersPerSecond for `elapsedSeconds`, at most
/// kSkyLightingBakeMaxStepMeters.
float StepSkyLightingBakeAltitude(float current, float target, double elapsedSeconds);

} // namespace Rendering
} // namespace GameEngine
