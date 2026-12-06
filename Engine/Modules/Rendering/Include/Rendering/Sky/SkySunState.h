#pragma once

#include "Mathematics/Angle.h"

namespace GameEngine {
namespace Mathematics {
struct Vector3;
}
namespace Rendering {

struct SolarFrame;

/// Where the sun and the moon stand this frame over the ground under the main camera, in radians
/// (world +Y up on the flat planet). The sky system writes it beside the sky settings. The defaults
/// are the sky with no sky environment: the sun overhead and a full moon underfoot.
struct SkySunState
{
    /// The sun's elevation above the geometric horizon, in [-pi / 2, pi / 2].
    Mathematics::Radians SunElevation = 1.5707963f;
    /// The sun's compass bearing on the site, in [0, 2 pi): 0 = north, pi / 2 = east.
    Mathematics::Radians SunAzimuth = 0.0f;
    /// The sun's elevation above the apparent horizon at the main camera's altitude: SunElevation
    /// plus the horizon's dip at that altitude, acos(R / (R + h)) for the sky's planet radius R.
    /// Equal to SunElevation at or below the planet surface.
    Mathematics::Radians SunApparentElevation = 1.5707963f;
    /// The moon's elevation above the geometric horizon, in [-pi / 2, pi / 2].
    Mathematics::Radians MoonElevation = -1.5707963f;
    /// The moon's illuminance as a fraction of a full moon's, from the phase law
    /// (MoonPhaseIlluminanceFraction): 1 at full moon, 0 at new moon.
    float MoonPhaseFraction = 1.0f;
    /// The angle between the moon and the sun on the sky, in [0, pi].
    Mathematics::Radians MoonSunSeparation = 3.1415927f;
};

/// The sun state for the unit `sunDir` and `moonDir` in the horizon frame (SkyHorizonDirection), the
/// moon at `moonArcPosition` (0 new, 0.5 full) on `frame`'s site, for a camera `cameraAltitudeMeters`
/// above a planet of `planetRadiusMeters`.
SkySunState ComputeSkySunState(const SolarFrame& frame,
                               const Mathematics::Vector3& sunDir,
                               const Mathematics::Vector3& moonDir,
                               float moonArcPosition,
                               float cameraAltitudeMeters,
                               float planetRadiusMeters);

} // namespace Rendering
} // namespace GameEngine
