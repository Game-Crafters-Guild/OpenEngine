#include "Rendering/Sky/SkySunState.h"

#include "Mathematics/Vector3.h"
#include "Rendering/Sky/SkySystem.h"
#include "Rendering/Sky/SkyViewLutAltitude.h"
#include "Rendering/Sky/SolarPath.h"

#include <algorithm>
#include <cmath>

namespace GameEngine {
namespace Rendering {
namespace {

constexpr float kTwoPi = 6.2831853f;

Mathematics::Radians ElevationOf(const Mathematics::Vector3& direction)
{
    return std::asin(std::clamp(direction[1], -1.0f, 1.0f));
}

} // namespace

SkySunState ComputeSkySunState(const SolarFrame& frame,
                               const Mathematics::Vector3& sunDir,
                               const Mathematics::Vector3& moonDir,
                               float moonArcPosition,
                               float cameraAltitudeMeters,
                               float planetRadiusMeters)
{
    SkySunState state;
    state.SunElevation = ElevationOf(sunDir);
    float azimuth = SolarBearingRadians(frame, sunDir);
    if (azimuth < 0.0f)
        azimuth += kTwoPi;
    state.SunAzimuth = azimuth < kTwoPi ? azimuth : 0.0f;
    state.SunApparentElevation =
        state.SunElevation + HorizonDipRadians(cameraAltitudeMeters, planetRadiusMeters);
    state.MoonElevation = ElevationOf(moonDir);
    state.MoonPhaseFraction = MoonPhaseIlluminanceFraction(moonArcPosition);
    const float cosSeparation = sunDir[0] * moonDir[0] + sunDir[1] * moonDir[1] + sunDir[2] * moonDir[2];
    state.MoonSunSeparation = std::acos(std::clamp(cosSeparation, -1.0f, 1.0f));
    return state;
}

} // namespace Rendering
} // namespace GameEngine
