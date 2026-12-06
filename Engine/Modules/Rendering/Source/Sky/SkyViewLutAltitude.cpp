#include "Rendering/Sky/SkyViewLutAltitude.h"

#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Sky/SkyPlanet.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace GameEngine {
namespace Rendering {
namespace {

constexpr float kLinearBandMeters = 250.0f;
constexpr float kLogStartMeters = 1000.0f;
constexpr uint32_t kLinearBandCount = 4u; // kLogStartMeters / kLinearBandMeters
constexpr float kBandsPerOctave = 4.0f;
// The LUT's north turns from +Z to +X where the up is this close to the Z axis (sky_view_lut.comp).
constexpr float kNorthSwitchUpZ = 0.98f;

// The zenith, as an elevation.
constexpr float kHalfPi = 0.5f * std::numbers::pi_v<float>;
// Under this horizontal length a direction has no bearing: it points straight up or straight down.
constexpr float kBearinglessLength = 1.0e-6f;

// The world's up: the up of the flat planet, and the up at a spherical planet's center.
constexpr Mathematics::Vector3 kWorldUp(0.0f, 1.0f, 0.0f);

// The offset of a world position from the planet's center, in double: a few meters over a large
// planet keep their altitude to the millimeter.
Mathematics::Vector3F64 OffsetFromCenter(const Mathematics::WorldPosition& position, const SkyPlanet& planet)
{
    return position.ExactOffsetFrom(planet.Center);
}

// The unit direction of an offset from the planet's center, rounded once; kWorldUp at the center.
Mathematics::Vector3 RadialOf(const Mathematics::Vector3F64& offset)
{
    const double length = offset.Length();
    if (!(length > 0.0))
        return kWorldUp;
    return static_cast<Mathematics::Vector3>(offset / length);
}

// Meters above the planet's surface of the point at an offset from its center, rounded once.
float AltitudeOf(const Mathematics::Vector3F64& offset, const SkyPlanet& planet)
{
    return static_cast<float>(offset.Length() - planet.Radius);
}

// sin(0.25 degrees): a step of the sun's angle under its own disc radius (0.27 degrees), which the
// sky's hue does not show. On a 600 km planet it is 2.6 km of ground; on Earth, 28 km.
constexpr double kSurfaceEyeUpStep = 0.0043633;

} // namespace

SkyPlanetEye ResolveSkyPlanetEye(const Mathematics::WorldPosition& eye, const SkyPlanet& planet)
{
    SkyPlanetEye planetEye;
    if (!planet.Spherical)
    {
        // The flat planet's surface is the plane y = Center.Y + Radius under every x and z. In the sky's frame the eye
        // stands over the center, so the draw's 32-bit radius is the one of the same height at the origin.
        planetEye.Up = kWorldUp;
        planetEye.Altitude = static_cast<float>(eye.Y - planet.Center.Y - planet.Radius);
        planetEye.SkyFramePosition = Mathematics::Vector3(
            static_cast<float>(planet.Center.X), static_cast<float>(eye.Y), static_cast<float>(planet.Center.Z));
        return planetEye;
    }
    const Mathematics::Vector3F64 offset = OffsetFromCenter(eye, planet);
    planetEye.Up = RadialOf(offset);
    planetEye.Altitude = AltitudeOf(offset, planet);
    planetEye.SkyFramePosition = eye - Mathematics::WorldPosition{};
    return planetEye;
}

Mathematics::Vector3 SkyViewLutEyePosition(const Mathematics::Vector3& eye, const SkyPlanet& planet, uint32_t band)
{
    const float altitude = SkyViewLutBandAltitude(band) * planet.AtmosphereScale();
    if (!planet.Spherical)
        return Mathematics::Vector3(0.0f, altitude, 0.0f);

    const Mathematics::Vector3F64 offset = OffsetFromCenter(Mathematics::WorldPosition::FromVector3(eye), planet);
    const double length = offset.Length();
    if (!(length > 0.0))
        return Mathematics::Vector3(static_cast<float>(planet.Center.X),
                                    static_cast<float>(planet.Center.Y) + planet.Radius + altitude,
                                    static_cast<float>(planet.Center.Z));
    const double scale = (static_cast<double>(planet.Radius) + altitude) / length;
    return static_cast<Mathematics::Vector3>(planet.Center.ExactOffsetFrom(Mathematics::WorldPosition{}) +
                                             offset * scale);
}

Mathematics::Vector3 SkyHorizonDirection(const Mathematics::Vector3& direction, const Mathematics::Vector3& up)
{
    const Mathematics::Vector3 northReference =
        std::abs(up[2]) > kNorthSwitchUpZ ? Mathematics::Vector3(1.0f, 0.0f, 0.0f) : Mathematics::Vector3(0.0f, 0.0f, 1.0f);
    const Mathematics::Vector3 east = Mathematics::Vector3::Cross(up, northReference).Normalize();
    const Mathematics::Vector3 north = Mathematics::Vector3::Cross(east, up).Normalize();
    return Mathematics::Vector3(Mathematics::Vector3::Dot(direction, east), Mathematics::Vector3::Dot(direction, up),
                                Mathematics::Vector3::Dot(direction, north));
}

Mathematics::Radians HorizonDipRadians(float altitudeMeters, float planetRadiusMeters)
{
    if (!(altitudeMeters > 0.0f) || !(planetRadiusMeters > 0.0f))
        return 0.0f;
    // In double: R / (R + h) is within 1e-6 of 1 a few meters up, where a float acos steps by a few
    // hundredths of a degree.
    const double radius = planetRadiusMeters;
    return static_cast<float>(std::acos(radius / (radius + altitudeMeters)));
}

Mathematics::Vector3 RaiseByHorizonDip(const Mathematics::Vector3& horizonDirection, Mathematics::Radians dip)
{
    if (!(dip > 0.0f))
        return horizonDirection;
    const float raised = std::min(kHalfPi, std::asin(std::clamp(horizonDirection[1], -1.0f, 1.0f)) + dip);
    const float across = std::sqrt(horizonDirection[0] * horizonDirection[0] + horizonDirection[2] * horizonDirection[2]);
    const float cosRaised = std::cos(raised);
    if (!(across > kBearinglessLength))
        return Mathematics::Vector3(cosRaised, std::sin(raised), 0.0f);
    return Mathematics::Vector3(horizonDirection[0] / across * cosRaised, std::sin(raised),
                                horizonDirection[2] / across * cosRaised);
}

uint32_t SkyViewLutAltitudeBand(float altitudeMeters)
{
    if (!(altitudeMeters > 0.0f))
        return 0u;
    if (altitudeMeters < kLogStartMeters)
        return static_cast<uint32_t>(altitudeMeters / kLinearBandMeters);
    uint32_t band = kLinearBandCount +
                    static_cast<uint32_t>(std::floor(kBandsPerOctave * std::log2(altitudeMeters / kLogStartMeters)));
    // The logarithm rounds either way at a band's lower edge; the edge belongs to its band.
    if (SkyViewLutBandAltitude(band) > altitudeMeters)
        --band;
    else if (SkyViewLutBandAltitude(band + 1u) <= altitudeMeters)
        ++band;
    return band;
}

float SkyViewLutBandAltitude(uint32_t band)
{
    if (band < kLinearBandCount)
        return static_cast<float>(band) * kLinearBandMeters;
    return kLogStartMeters * std::exp2(static_cast<float>(band - kLinearBandCount) / kBandsPerOctave);
}

SkyViewLutEye ResolveSkyViewLutEye(const Mathematics::Vector3& camera, const SkyPlanet& planet)
{
    SkyViewLutEye eye;
    const float altitude = ResolveSkyPlanetEye(Mathematics::WorldPosition::FromVector3(camera), planet).Altitude;
    eye.Band = SkyViewLutAltitudeBand(altitude / planet.AtmosphereScale());
    eye.Altitude = SkyViewLutBandAltitude(eye.Band);
    eye.Position = SkyViewLutEyePosition(camera, planet, eye.Band);
    return eye;
}

float SkyLightingBakeAltitude(float groundAltitudeMeters, float previousBakeAltitudeMeters)
{
    const float reach = 0.5f * kSkyLightingBakeStepMeters + kSkyLightingBakeMarginMeters;
    if (std::fabs(groundAltitudeMeters - previousBakeAltitudeMeters) <= reach)
        return previousBakeAltitudeMeters;
    const float rounded = std::round(groundAltitudeMeters / kSkyLightingBakeStepMeters) * kSkyLightingBakeStepMeters;
    return rounded > 0.0f ? rounded : 0.0f;
}

SkyViewLutEye ResolveSurfaceSkyViewLutEye(const Mathematics::Vector3& camera, const SkyPlanet& planet,
                                          float bakeAltitudeMeters)
{
    SkyViewLutEye eye = ResolveSkyViewLutEye(camera, planet);
    if (eye.Altitude == bakeAltitudeMeters)
        return eye;
    eye.Band = SkyViewLutAltitudeBand(bakeAltitudeMeters);
    eye.Altitude = bakeAltitudeMeters;
    if (!planet.Spherical)
    {
        eye.Position = Mathematics::Vector3(0.0f, bakeAltitudeMeters * planet.AtmosphereScale(), 0.0f);
        return eye;
    }
    // Snap the local up to a grid of kSurfaceEyeUpStep per component: the eye moves in steps of the
    // sun's angle, so a sideways move inside a step keeps the same eye and the same bake.
    const Mathematics::Vector3F64 offset = OffsetFromCenter(Mathematics::WorldPosition::FromVector3(camera), planet);
    const double length = offset.Length();
    const double snappedX = std::round(offset.X / length / kSurfaceEyeUpStep) * kSurfaceEyeUpStep;
    const double snappedY = std::round(offset.Y / length / kSurfaceEyeUpStep) * kSurfaceEyeUpStep;
    const double snappedZ = std::round(offset.Z / length / kSurfaceEyeUpStep) * kSurfaceEyeUpStep;
    const double snappedLength = std::sqrt(snappedX * snappedX + snappedY * snappedY + snappedZ * snappedZ);
    const double scale =
        (static_cast<double>(planet.Radius) + static_cast<double>(bakeAltitudeMeters) * planet.AtmosphereScale()) /
        snappedLength;
    eye.Position = Mathematics::Vector3(static_cast<float>(planet.Center.X + snappedX * scale),
                                        static_cast<float>(planet.Center.Y + snappedY * scale),
                                        static_cast<float>(planet.Center.Z + snappedZ * scale));
    return eye;
}

float SkyLightViewPlanetShare(SkyLightWorld world, float heightOverGroundMeters)
{
    // A NaN height fails the comparison and takes the plain light.
    if (world != SkyLightWorld::Sphere || !(heightOverGroundMeters > kSkyLightPlanetShareFromMeters))
        return 0.0f;
    if (heightOverGroundMeters >= kSkyLightPlanetShareToMeters)
        return 1.0f;
    return Math::SmoothStep(kSkyLightPlanetShareFromMeters, kSkyLightPlanetShareToMeters, heightOverGroundMeters);
}

SkyLightViewVariant SkyLightViewVariantOf(float share)
{
    return share > 0.0f ? SkyLightViewVariant::Planet : SkyLightViewVariant::Plain;
}

float StepSkyLightViewShare(float previous, float target, float elapsedSeconds)
{
    // A negative or NaN time fails the comparison and moves nothing.
    const float elapsed = elapsedSeconds > 0.0f ? elapsedSeconds : 0.0f;
    const float step = std::min(elapsed / kSkyLightShareChangeSeconds, kSkyLightShareMaxFrameStep);
    return Math::MoveTowards(previous, target, step);
}

bool IsSkyLightCut(bool newScene, float movedMeters, double elapsedSeconds)
{
    return newScene || movedMeters > kSkyLightViewCutMeters || elapsedSeconds > kSkyLightViewCutSeconds;
}

float StepSkyLightingBakeAltitude(float current, float target, double elapsedSeconds)
{
    // A negative or NaN time fails the comparison and moves nothing.
    const double elapsed = elapsedSeconds > 0.0 ? elapsedSeconds : 0.0;
    const double step = std::min(elapsed * kSkyLightingBakeMetersPerSecond, double{kSkyLightingBakeMaxStepMeters});
    return Math::MoveTowards(current, target, static_cast<float>(step));
}

} // namespace Rendering
} // namespace GameEngine
