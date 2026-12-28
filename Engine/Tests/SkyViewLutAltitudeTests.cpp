// The sky-view LUT's altitude bands (Rendering/Sky/SkyViewLutAltitude.h): the LUT rebakes only when
// the camera crosses from one band into another, and band 0 bakes at the ground. The transmittance
// LUT's key: the planet's radius and atmosphere height.

#include <gtest/gtest.h>

#include "Rendering/Sky/SkyViewLutAltitude.h"

#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Sky/SkyPlanet.h"
#include "Rendering/Sky/SkyRenderer.h"
#include "SkyEyeFrameReference.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::WorldPosition;
using GameEngine::Rendering::HorizonDipRadians;
using GameEngine::Rendering::RaiseByHorizonDip;
using GameEngine::Rendering::ResolveSkyPlanetEye;
using GameEngine::Rendering::ResolveSkyViewLutEye;
using GameEngine::Rendering::ResolveSurfaceSkyViewLutEye;
using GameEngine::Rendering::SkyLightingBakeAltitude;
using GameEngine::Rendering::SkyPlanet;
using GameEngine::Rendering::SkyPlanetEye;
using GameEngine::Rendering::SkyHorizonDirection;
using GameEngine::Rendering::SkyRenderer;
using GameEngine::Rendering::SkyViewLutAltitudeBand;
using GameEngine::Rendering::SkyViewLutBandAltitude;
using GameEngine::Rendering::SkyViewLutEye;
using GameEngine::Rendering::SkyViewLutEyePosition;

namespace {

constexpr float kPlanetRadius = 600.0e3f; // the P-600 probe scene
constexpr float kSurfaceEyeUpStep = 0.0043633f; // sin(0.25 degrees), the surface eye's snap step

SkyPlanet SphericalPlanet()
{
    SkyPlanet planet;
    planet.Center = WorldPosition{};
    planet.Radius = kPlanetRadius;
    planet.Spherical = true;
    return planet;
}

// The sky's eye at a 32-bit world point.
SkyPlanetEye PlanetEyeAt(const Vector3& point, const SkyPlanet& planet)
{
    return ResolveSkyPlanetEye(WorldPosition::FromVector3(point), planet);
}

Vector3 Direction(const Vector3& v)
{
    const double length = std::sqrt(static_cast<double>(v.x) * v.x + static_cast<double>(v.y) * v.y +
                                    static_cast<double>(v.z) * v.z);
    return Vector3(static_cast<float>(v.x / length), static_cast<float>(v.y / length), static_cast<float>(v.z / length));
}

} // namespace

// The sky's up at four eyes on a planet: the LUT's eye is above the ground under the eye, at the
// band's altitude, so its up is the eye's local up and never world +Y.
TEST(SkyViewLutAltitude, OnAPlanetTheLutEyeIsAboveTheGroundUnderTheEye)
{
    const SkyPlanet planet = SphericalPlanet();
    const Vector3 corner = Direction(Vector3(1.0f, 1.0f, 1.0f));
    struct Eye
    {
        const char* Name;
        Vector3 Up;
        float Altitude;
    };
    const Eye eyes[] = {
        {"pole", Vector3(0.0f, 1.0f, 0.0f), 1.7f},
        {"equator", Vector3(1.0f, 0.0f, 0.0f), 1.7f},
        {"cube corner", corner, 1.7f},
        {"100 km above the pole", Vector3(0.0f, 1.0f, 0.0f), 100.0e3f},
    };
    for (const Eye& eye : eyes)
    {
        const Vector3 position = eye.Up * (kPlanetRadius + eye.Altitude);
        EXPECT_NEAR(PlanetEyeAt(position, planet).Altitude, eye.Altitude, 0.05f) << eye.Name;

        const uint32_t band = SkyViewLutAltitudeBand(PlanetEyeAt(position, planet).Altitude);
        const Vector3 lutEye = SkyViewLutEyePosition(position, planet, band);
        const Vector3 lutUp = Direction(lutEye);
        EXPECT_NEAR(lutUp.x, eye.Up.x, 1e-6f) << eye.Name;
        EXPECT_NEAR(lutUp.y, eye.Up.y, 1e-6f) << eye.Name;
        EXPECT_NEAR(lutUp.z, eye.Up.z, 1e-6f) << eye.Name;
        EXPECT_NEAR(PlanetEyeAt(lutEye, planet).Altitude, SkyViewLutBandAltitude(band), 0.1f) << eye.Name;
    }
}

// A 2 km planet with Earth's share of air (31.45 m): the band altitudes are Earth's, scaled by the
// atmosphere's height over Earth's, so each band bakes at the same share of the air as on Earth.
TEST(SkyViewLutAltitude, OnASmallPlanetTheLutEyeAltitudeScalesWithTheAtmosphere)
{
    SkyPlanet planet = SphericalPlanet();
    planet.Radius = 2000.0f;
    planet.AtmosphereHeight = 31.45f;
    const Vector3 up(0.0f, 1.0f, 0.0f);
    const Vector3 eye = up * (planet.Radius + 1.7f);
    for (const uint32_t band : {4u, 12u, 30u})
    {
        const Vector3 lutEye = SkyViewLutEyePosition(eye, planet, band);
        EXPECT_NEAR(PlanetEyeAt(lutEye, planet).Altitude,
                    SkyViewLutBandAltitude(band) * planet.AtmosphereScale(), 1e-3f)
            << "band " << band;
    }
    // Band 4 bakes 1 km up on Earth, so 1 km times 31.45 / 100000 here.
    EXPECT_NEAR(PlanetEyeAt(SkyViewLutEyePosition(eye, planet, 4u), planet).Altitude, 0.3145f, 1e-3f);
}

// The transmittance LUT depends on the atmosphere height as well as the radius: a new height at the
// same radius makes the baked LUT stale.
TEST(SkyViewLutAltitude, TheTransmittanceLutIsStaleAfterTheAtmosphereHeightChanges)
{
    SkyRenderer sky;
    SkyPlanet planet = SphericalPlanet();
    const GameEngine::Rendering::SkyAerosol aerosol = GameEngine::Rendering::SkyAerosol::CrispDay();
    sky.MarkTransmittanceComputed(planet, aerosol);
    EXPECT_TRUE(sky.IsTransmittanceCurrentFor(planet, aerosol));

    planet.AtmosphereHeight = 0.5f * SkyPlanet::kEarthAtmosphereHeightMeters;
    EXPECT_FALSE(sky.IsTransmittanceCurrentFor(planet, aerosol));

    sky.MarkTransmittanceComputed(planet, aerosol);
    EXPECT_TRUE(sky.IsTransmittanceCurrentFor(planet, aerosol));
}

// The transmittance LUT depends on aerosol scattering and absorption as well as planet geometry:
// switching presets or custom AOD makes the baked transmittance LUT stale until rebaked.
TEST(SkyViewLutAltitude, TheTransmittanceLutIsStaleAfterTheAerosolChanges)
{
    using GameEngine::Rendering::ResolveSkyAerosol;
    using GameEngine::Rendering::SkyAerosol;
    using GameEngine::Rendering::SkyAerosolPreset;

    SkyRenderer sky;
    const SkyPlanet planet{};
    const SkyAerosol crisp = ResolveSkyAerosol(SkyAerosolPreset::CrispDay, 0.0f);
    const SkyAerosol hazy = ResolveSkyAerosol(SkyAerosolPreset::Hazy, 0.0f);
    const SkyAerosol custom = ResolveSkyAerosol(SkyAerosolPreset::Custom, 0.35f);

    sky.MarkTransmittanceComputed(planet, crisp);
    EXPECT_TRUE(sky.IsTransmittanceCurrentFor(planet, crisp));
    EXPECT_FALSE(sky.IsTransmittanceCurrentFor(planet, hazy));
    EXPECT_FALSE(sky.IsTransmittanceCurrentFor(planet, custom));

    sky.MarkTransmittanceComputed(planet, hazy);
    EXPECT_TRUE(sky.IsTransmittanceCurrentFor(planet, hazy));
    EXPECT_FALSE(sky.IsTransmittanceCurrentFor(planet, crisp));
    EXPECT_FALSE(sky.IsTransmittanceCurrentFor(planet, custom));

    sky.MarkTransmittanceComputed(planet, custom);
    EXPECT_TRUE(sky.IsTransmittanceCurrentFor(planet, custom));
}

// On the flat planet the altitude is the eye's height over the surface plane (y = Center.Y + Radius, the world's
// y = 0), wherever the eye stands, and the LUT bakes at (0, band altitude, 0).
TEST(SkyViewLutAltitude, OnTheFlatPlanetTheAltitudeIsTheHeightOverTheSurfacePlane)
{
    const SkyPlanet flat;
    EXPECT_FALSE(flat.Spherical);
    EXPECT_EQ(flat.Center.Y, -static_cast<double>(SkyPlanet::kEarthRadiusMeters));
    EXPECT_EQ(flat.Radius, 6360.0e3f);

    const Vector3 eyes[] = {Vector3(0.0f, 1.7f, 0.0f), Vector3(12000.0f, 350.0f, -8000.0f),
                            Vector3(-250.0e3f, 20.0e3f, 90.0e3f)};
    for (const Vector3& eye : eyes)
    {
        const float altitude = PlanetEyeAt(eye, flat).Altitude;
        EXPECT_EQ(altitude, eye.y) << eye.x;

        const uint32_t band = SkyViewLutAltitudeBand(altitude);
        const Vector3 lutEye = SkyViewLutEyePosition(eye, flat, band);
        EXPECT_EQ(lutEye.x, 0.0f);
        EXPECT_EQ(lutEye.y, SkyViewLutBandAltitude(band));
        EXPECT_EQ(lutEye.z, 0.0f);
    }
}

namespace {

void ExpectSameVector(const Vector3& far, const Vector3& origin, const char* what, double east, double north)
{
    EXPECT_EQ(far.x, origin.x) << what << " at (" << east << ", " << north << ")";
    EXPECT_EQ(far.y, origin.y) << what << " at (" << east << ", " << north << ")";
    EXPECT_EQ(far.z, origin.z) << what << " at (" << east << ", " << north << ")";
}

void ExpectSameLutEye(const SkyViewLutEye& far, const SkyViewLutEye& origin, const char* what, double east,
                      double north)
{
    EXPECT_EQ(far.Band, origin.Band) << what << " at (" << east << ", " << north << ")";
    EXPECT_EQ(far.Altitude, origin.Altitude) << what << " at (" << east << ", " << north << ")";
    ExpectSameVector(far.Position, origin.Position, what, east, north);
}

} // namespace

// A flat world far from the origin has the sky eye of the same height at the origin, to the bit: the altitude, the up,
// the draw's eye, the horizon dip, the camera LUT's band and eye and the surface LUT's eye. Poses: 125 km on one axis
// and on two, 300 km, and the pose of the first report (300,000.5, 7, 299,985.5).
TEST(SkyViewLutAltitude, AFarFlatEyeHasTheSkyEyeOfTheSameHeightAtTheOrigin)
{
    const SkyPlanet flat;
    // The far points on the ground: their x and z; each eye stands over them.
    const WorldPosition farGround[] = {WorldPosition{125.0e3, 0.0, 0.0}, WorldPosition{125.0e3, 0.0, 125.0e3},
                                       WorldPosition{0.0, 0.0, -300.0e3}, WorldPosition{300000.5, 0.0, 299985.5}};
    for (const float height : {1.7f, 2.0f, 7.0f, 350.0f, 20.0e3f})
    {
        for (const WorldPosition& ground : farGround)
        {
            const double east = ground.X;
            const double north = ground.Z;
            const WorldPosition origin{0.0, height, 0.0};
            const WorldPosition far{east, height, north};
            const SkyPlanetEye originEye = ResolveSkyPlanetEye(origin, flat);
            const SkyPlanetEye farEye = ResolveSkyPlanetEye(far, flat);
            EXPECT_EQ(farEye.Altitude, originEye.Altitude) << "altitude at (" << east << ", " << north << ")";
            EXPECT_EQ(farEye.Altitude, height);
            ExpectSameVector(farEye.Up, originEye.Up, "up", east, north);
            ExpectSameVector(farEye.SkyFramePosition, originEye.SkyFramePosition, "draw eye", east, north);
            EXPECT_EQ(HorizonDipRadians(farEye.Altitude, flat.Radius), HorizonDipRadians(originEye.Altitude, flat.Radius))
                << "horizon dip at (" << east << ", " << north << ")";

            const Vector3 originCamera = origin - WorldPosition{};
            const Vector3 farCamera = far - WorldPosition{};
            ExpectSameLutEye(ResolveSkyViewLutEye(farCamera, flat), ResolveSkyViewLutEye(originCamera, flat),
                             "camera LUT eye", east, north);
            for (const float bake : {0.0f, 16.0f})
                ExpectSameLutEye(ResolveSurfaceSkyViewLutEye(farCamera, flat, bake),
                                 ResolveSurfaceSkyViewLutEye(originCamera, flat, bake), "surface LUT eye", east, north);
        }
    }
}

// Near the origin the flat planet's eye is the height over the plane. At (0, 1.7, 0) the plane and the sphere of radius
// R under the origin agree to the bit; at (1,000, 2, 0) the plane reads 2 m, +Y and a draw eye over the center.
TEST(SkyViewLutAltitude, NearTheOriginTheFlatEyeIsTheHeightOverThePlane)
{
    const SkyPlanet flat;
    const SkyPlanetEye atOrigin = ResolveSkyPlanetEye(WorldPosition{0.0, 1.7f, 0.0}, flat);
    const double sphereDistance = static_cast<double>(1.7f) - flat.Center.Y;
    EXPECT_EQ(atOrigin.Altitude, static_cast<float>(sphereDistance - flat.Radius));
    EXPECT_EQ(atOrigin.Altitude, 1.7f);
    ExpectSameVector(atOrigin.Up, Vector3(0.0f, 1.0f, 0.0f), "up", 0.0, 0.0);
    ExpectSameVector(atOrigin.SkyFramePosition, Vector3(0.0f, 1.7f, 0.0f), "draw eye", 0.0, 0.0);

    const SkyPlanetEye nearby = ResolveSkyPlanetEye(WorldPosition{1000.0, 2.0, 0.0}, flat);
    EXPECT_EQ(nearby.Altitude, 2.0f);
    ExpectSameVector(nearby.Up, Vector3(0.0f, 1.0f, 0.0f), "up", 1000.0, 0.0);
    ExpectSameVector(nearby.SkyFramePosition, Vector3(0.0f, 2.0f, 0.0f), "draw eye", 1000.0, 0.0);
}

TEST(SkyViewLutAltitude, ACameraMovingInsideABandKeepsItsBand)
{
    EXPECT_EQ(SkyViewLutAltitudeBand(-50.0f), 0u);
    EXPECT_EQ(SkyViewLutAltitudeBand(0.0f), 0u);
    EXPECT_EQ(SkyViewLutAltitudeBand(249.0f), 0u);
    EXPECT_EQ(SkyViewLutAltitudeBand(250.0f), 1u);
    EXPECT_EQ(SkyViewLutAltitudeBand(999.0f), 3u);
    EXPECT_EQ(SkyViewLutAltitudeBand(1000.0f), 4u);
    EXPECT_EQ(SkyViewLutAltitudeBand(1180.0f), 4u);
    EXPECT_EQ(SkyViewLutAltitudeBand(1190.0f), 5u);
    EXPECT_FLOAT_EQ(SkyViewLutBandAltitude(0u), 0.0f);
}

TEST(SkyViewLutAltitude, AClimbToTheTopOfTheAtmosphereCrossesThirtyBands)
{
    EXPECT_EQ(SkyViewLutAltitudeBand(100000.0f), 30u);
    for (uint32_t band = 0; band <= 30u; ++band)
    {
        EXPECT_EQ(SkyViewLutAltitudeBand(SkyViewLutBandAltitude(band)), band) << "lower edge of band " << band;
        EXPECT_LT(SkyViewLutBandAltitude(band), SkyViewLutBandAltitude(band + 1u)) << "band " << band;
    }
}

// The ground's up on a planet is the direction the LUT's eye stands along; the flat planet's is +Y
// wherever the eye is, and so is the up at a planet's center.
TEST(SkyViewLutAltitude, TheGroundsUpIsTheLutEyesDirection)
{
    const SkyPlanet planet = SphericalPlanet();
    const Vector3 eye(-3.0e5f, 4.0e5f, 9.0e5f);
    const Vector3 up = PlanetEyeAt(eye, planet).Up;
    const Vector3 lutUp = Direction(SkyViewLutEyePosition(eye, planet, 0u));
    EXPECT_NEAR(up.x, lutUp.x, 1e-6f);
    EXPECT_NEAR(up.y, lutUp.y, 1e-6f);
    EXPECT_NEAR(up.z, lutUp.z, 1e-6f);

    const Vector3 plusY(0.0f, 1.0f, 0.0f);
    for (const Vector3& anywhere : {eye, Vector3(0.0f, -6.0e6f, 0.0f)})
    {
        const Vector3 flatUp = PlanetEyeAt(anywhere, SkyPlanet{}).Up;
        EXPECT_EQ(flatUp.x, plusY.x);
        EXPECT_EQ(flatUp.y, plusY.y);
        EXPECT_EQ(flatUp.z, plusY.z);
    }
    EXPECT_EQ(PlanetEyeAt(planet.Center - WorldPosition{}, planet).Up.y, 1.0f) << "the planet's center";
}

// An eye 1.7 m over a planet of Earth radius, off the X and Y axes, where the 32-bit eye lies about 0.1 m higher:
// the altitude is the exact height within 1 mm, the horizon dip within 1e-7 rad of the double reference, and the
// up is the eye's direction from the center.
TEST(SkyViewLutAltitude, ThePlanetEyeOnAnEarthSizedPlanetKeepsTheExactHeight)
{
    constexpr double kEarthRadius = 6371000.0;
    constexpr double kEyeHeight = 1.7;
    SkyPlanet earth;
    earth.Center = WorldPosition{};
    earth.Radius = static_cast<float>(kEarthRadius);
    earth.Spherical = true;
    const double distance = kEarthRadius + kEyeHeight;
    const WorldPosition eye{0.6 * distance, 0.8 * distance, 0.0};

    const SkyPlanetEye planetEye = ResolveSkyPlanetEye(eye, earth);
    EXPECT_NEAR(planetEye.Altitude, kEyeHeight, 1.0e-3);
    EXPECT_NEAR(HorizonDipRadians(planetEye.Altitude, earth.Radius), std::acos(kEarthRadius / distance), 1.0e-7);
    EXPECT_NEAR(planetEye.Up.x, 0.6f, 1.0e-7f);
    EXPECT_NEAR(planetEye.Up.y, 0.8f, 1.0e-7f);
    EXPECT_EQ(planetEye.Up.z, 0.0f);
    const Vector3 rounded = eye - WorldPosition{};
    EXPECT_EQ(planetEye.SkyFramePosition.x, rounded.x) << "a spherical planet's draw eye is the eye rounded once";
    EXPECT_EQ(planetEye.SkyFramePosition.y, rounded.y);
    EXPECT_EQ(planetEye.SkyFramePosition.z, rounded.z);
}

// An eye that is a 32-bit value keeps the up and the height of its point, to the bit: the eye equals the double
// reference, on a spherical planet from its center and on the flat planet over its surface plane.
TEST(SkyViewLutAltitude, AnEyeThatIsA32BitValueKeepsTheUpAndHeightOfItsPoint)
{
    const Vector3 eyes[] = {Vector3(0.0f, 2.0f, 0.0f), Vector3(12.37f, 6.21f, -19.83f),
                            Vector3(-300.5f, 41.0f, 1024.25f)};
    const SkyPlanet sphere = SphericalPlanet();
    const SkyPlanet flat;
    for (const Vector3& eye : eyes)
    {
        const double x = static_cast<double>(eye.x) - sphere.Center.X;
        const double y = static_cast<double>(eye.y) - sphere.Center.Y;
        const double z = static_cast<double>(eye.z) - sphere.Center.Z;
        const double length = std::sqrt(x * x + y * y + z * z);
        const SkyPlanetEye onSphere = PlanetEyeAt(eye, sphere);
        EXPECT_EQ(onSphere.Up.x, static_cast<float>(x / length)) << eye.x;
        EXPECT_EQ(onSphere.Up.y, static_cast<float>(y / length)) << eye.x;
        EXPECT_EQ(onSphere.Up.z, static_cast<float>(z / length)) << eye.x;
        EXPECT_EQ(onSphere.Altitude, static_cast<float>(length - sphere.Radius)) << eye.x;

        const SkyPlanetEye onFlat = PlanetEyeAt(eye, flat);
        EXPECT_EQ(onFlat.Up.x, 0.0f) << eye.x;
        EXPECT_EQ(onFlat.Up.y, 1.0f) << eye.x;
        EXPECT_EQ(onFlat.Up.z, 0.0f) << eye.x;
        EXPECT_EQ(onFlat.Altitude, static_cast<float>(static_cast<double>(eye.y) - flat.Center.Y - flat.Radius))
            << eye.x;
    }
}

// The horizon frame is the LUT's: around +Y a direction is itself to the bit, so the flat planet's sun
// is unchanged; around another up the y component is the height above that ground, and east and north
// follow the LUT (north toward +Z, or toward +X where the up is near the Z axis).
TEST(SkyViewLutAltitude, TheHorizonFrameIsTheLuts)
{
    const Vector3 plusY(0.0f, 1.0f, 0.0f);
    const Vector3 sun = Direction(Vector3(0.3f, -0.5f, 0.8f));
    const Vector3 flat = SkyHorizonDirection(sun, plusY);
    EXPECT_EQ(flat.x, sun.x);
    EXPECT_EQ(flat.y, sun.y);
    EXPECT_EQ(flat.z, sun.z);

    const Vector3 minusY(0.0f, -1.0f, 0.0f);
    const Vector3 underMinusY = SkyHorizonDirection(plusY, minusY);
    EXPECT_NEAR(underMinusY.y, -1.0f, 1e-6f) << "world +Y is straight under the -Y side's ground";

    const Vector3 minusZ(0.0f, 0.0f, -1.0f);
    const Vector3 east = SkyHorizonDirection(Vector3(0.0f, -1.0f, 0.0f), minusZ);
    EXPECT_NEAR(east.x, 1.0f, 1e-6f) << "around -Z east is -Y";
    const Vector3 north = SkyHorizonDirection(Vector3(1.0f, 0.0f, 0.0f), minusZ);
    EXPECT_NEAR(north.z, 1.0f, 1e-6f) << "around -Z north is +X";
    const Vector3 zenith = SkyHorizonDirection(minusZ, minusZ);
    EXPECT_NEAR(zenith.y, 1.0f, 1e-6f);
}

// The horizon's dip grows with height from 0 at the surface (acos(R / (R + h))), and a direction raised
// by it keeps its bearing, stops at the zenith, and is unchanged at dip 0.
TEST(SkyViewLutAltitude, TheHorizonDipRaisesADirectionAtItsBearing)
{
    EXPECT_EQ(HorizonDipRadians(0.0f, 2000.0f), 0.0f);
    EXPECT_EQ(HorizonDipRadians(-5.0f, 2000.0f), 0.0f);
    EXPECT_NEAR(HorizonDipRadians(4000.0f, 2000.0f), std::acos(1.0f / 3.0f), 1e-6f);
    EXPECT_LT(HorizonDipRadians(10.0f, 2000.0f), HorizonDipRadians(20.0f, 2000.0f));

    const Vector3 lowSouthWest = Direction(Vector3(-0.6f, 0.1f, -0.8f));
    const Vector3 same = RaiseByHorizonDip(lowSouthWest, 0.0f);
    EXPECT_EQ(same.x, lowSouthWest.x);
    EXPECT_EQ(same.y, lowSouthWest.y);
    EXPECT_EQ(same.z, lowSouthWest.z);

    const float dip = 0.5f;
    const Vector3 raised = RaiseByHorizonDip(lowSouthWest, dip);
    EXPECT_NEAR(std::asin(raised.y), std::asin(lowSouthWest.y) + dip, 1e-5f);
    EXPECT_NEAR(std::atan2(raised.x, raised.z), std::atan2(lowSouthWest.x, lowSouthWest.z), 1e-5f) << "the bearing";
    EXPECT_NEAR(raised.Length(), 1.0f, 1e-5f);

    EXPECT_NEAR(RaiseByHorizonDip(lowSouthWest, 3.0f).y, 1.0f, 1e-6f) << "at most the zenith";
    EXPECT_NEAR(RaiseByHorizonDip(Vector3(0.0f, -1.0f, 0.0f), dip).y, std::sin(-0.5f * 3.14159265f + dip), 1e-5f)
        << "a direction straight down has no bearing and rises all the same";
}

// The sky is drawn from the camera's band: the eye is the band's eye above the ground under the camera.
TEST(SkyViewLutAltitude, TheSkyEyeIsTheCameraBandEye)
{
    const SkyPlanet planet = SphericalPlanet();
    for (const float altitude : {1.7f, 500.0f, 10.0e3f, 100.0e3f})
    {
        const Vector3 camera = Vector3(0.0f, 1.0f, 0.0f) * (kPlanetRadius + altitude);
        const SkyViewLutEye eye = ResolveSkyViewLutEye(camera, planet);
        const uint32_t band = SkyViewLutAltitudeBand(PlanetEyeAt(camera, planet).Altitude);
        EXPECT_EQ(eye.Band, band) << altitude << " m";
        const Vector3 expected = SkyViewLutEyePosition(camera, planet, band);
        EXPECT_EQ(eye.Position.x, expected.x) << altitude << " m";
        EXPECT_EQ(eye.Position.y, expected.y) << altitude << " m";
        EXPECT_EQ(eye.Position.z, expected.z) << altitude << " m";
    }
}

// The lighting is baked from the ground under the camera: in band 0 the surface eye is the camera's
// sky eye; above band 0 it stays on the ground within one snap step (0.25 degrees) of the point under
// the camera, the same eye at every height, so a climb never changes the lighting.
TEST(SkyViewLutAltitude, TheSurfaceEyeIsOnTheGroundUnderTheCamera)
{
    const SkyPlanet planet = SphericalPlanet();
    const Vector3 up = Direction(Vector3(1.0f, 2.0f, -0.5f));
    const SkyViewLutEye ground = ResolveSurfaceSkyViewLutEye(up * (kPlanetRadius + 249.0f), planet, 0.0f);
    EXPECT_EQ(ground.Band, 0u);
    const SkyViewLutEye sky = ResolveSkyViewLutEye(up * (kPlanetRadius + 249.0f), planet);
    EXPECT_EQ(sky.Band, 0u);
    EXPECT_EQ(ground.Position.x, sky.Position.x);
    EXPECT_EQ(ground.Position.y, sky.Position.y);
    EXPECT_EQ(ground.Position.z, sky.Position.z);

    const SkyViewLutEye low = ResolveSurfaceSkyViewLutEye(up * (kPlanetRadius + 251.0f), planet, 0.0f);
    const float stepCos = std::cos(0.25f * 3.14159265f / 180.0f);
    EXPECT_GE(Vector3::Dot(Direction(low.Position), up), stepCos);
    for (const float altitude : {251.0f, 500.0f, 10.0e3f, 100.0e3f})
    {
        const SkyViewLutEye eye = ResolveSurfaceSkyViewLutEye(up * (kPlanetRadius + altitude), planet, 0.0f);
        EXPECT_EQ(eye.Band, 0u) << altitude << " m";
        EXPECT_NEAR(PlanetEyeAt(eye.Position, planet).Altitude, 0.0f, 0.1f) << altitude << " m";
        EXPECT_EQ(eye.Position.x, low.Position.x) << altitude << " m";
        EXPECT_EQ(eye.Position.y, low.Position.y) << altitude << " m";
        EXPECT_EQ(eye.Position.z, low.Position.z) << altitude << " m";
    }
}

// The surface eye, and so the surface LUT's digest and its bake, changes once per snap step of a
// sideways move at 100 km, not once per frame: 100 frames over 26 km (10 steps of 2.6 km on this
// planet) change the eye at most once per step on each of the three snapped axes.
TEST(SkyViewLutAltitude, ASidewaysSweepAboveBandZeroChangesTheSurfaceEyeOncePerStep)
{
    const SkyPlanet planet = SphericalPlanet();
    const Vector3 start = Direction(Vector3(1.0f, 2.0f, -0.5f));
    const Vector3 east = Direction(Vector3::Cross(Vector3(0.0f, 1.0f, 0.0f), start));
    const float stepMeters = kSurfaceEyeUpStep * kPlanetRadius;
    uint32_t changes = 0u;
    Vector3 previous = ResolveSurfaceSkyViewLutEye(start * (kPlanetRadius + 100.0e3f), planet, 0.0f).Position;
    for (int frame = 1; frame <= 100; ++frame)
    {
        const float distance = 10.0f * stepMeters * static_cast<float>(frame) / 100.0f;
        const Vector3 ground = Direction(start * kPlanetRadius + east * distance);
        const Vector3 position = ResolveSurfaceSkyViewLutEye(ground * (kPlanetRadius + 100.0e3f), planet, 0.0f).Position;
        if (position.x != previous.x || position.y != previous.y || position.z != previous.z)
            ++changes;
        previous = position;
    }
    EXPECT_GE(changes, 1u);
    EXPECT_LE(changes, 30u);
}

// The surface eye stands at the bake height of the ground under the camera: (0, height, 0) on the flat
// planet; on a sphere along the snapped up, or at the camera's eye when that is at the bake height.
TEST(SkyViewLutAltitude, TheSurfaceEyeStandsOnTheGroundUnderTheCameraAtItsBakeHeight)
{
    constexpr float kStep = GameEngine::Rendering::kSkyLightingBakeStepMeters;
    constexpr float kLakeMeters = 1838.0f; // the Showcase lake
    const float lakeBake = SkyLightingBakeAltitude(kLakeMeters, 0.0f);
    EXPECT_EQ(lakeBake, std::round(kLakeMeters / kStep) * kStep);
    EXPECT_LE(std::fabs(lakeBake - kLakeMeters), 0.5f * kStep);
    const SkyPlanet flat;
    for (const Vector3& camera : {Vector3(-7300.0f, 1973.22f, -600.0f), Vector3(-7880.0f, 2500.0f, -2960.0f),
                                  Vector3(-250.0e3f, 100.0e3f, 90.0e3f)})
    {
        const SkyViewLutEye eye = ResolveSurfaceSkyViewLutEye(camera, flat, lakeBake);
        EXPECT_EQ(eye.Altitude, lakeBake) << camera.y << " m";
        EXPECT_EQ(eye.Position.x, 0.0f) << camera.y << " m";
        EXPECT_EQ(eye.Position.y, lakeBake) << camera.y << " m";
        EXPECT_EQ(eye.Position.z, 0.0f) << camera.y << " m";
        const SkyViewLutEye seaLevel = ResolveSurfaceSkyViewLutEye(camera, flat, SkyLightingBakeAltitude(0.0f, 0.0f));
        EXPECT_EQ(seaLevel.Altitude, 0.0f) << camera.y << " m";
        EXPECT_EQ(seaLevel.Position.x, 0.0f) << camera.y << " m";
        EXPECT_EQ(seaLevel.Position.y, 0.0f) << camera.y << " m";
        EXPECT_EQ(seaLevel.Position.z, 0.0f) << camera.y << " m";
    }

    const SkyPlanet planet = SphericalPlanet();
    const Vector3 up = Direction(Vector3(1.0f, 2.0f, -0.5f));
    constexpr float kMountainMeters = 3452.0f; // the P-600 dome
    const float mountainBake = SkyLightingBakeAltitude(kMountainMeters, 0.0f);
    const Vector3 high = up * (kPlanetRadius + 100.0e3f);
    const SkyViewLutEye ground = ResolveSurfaceSkyViewLutEye(high, planet, 0.0f);
    const SkyViewLutEye mountain = ResolveSurfaceSkyViewLutEye(high, planet, mountainBake);
    EXPECT_EQ(mountain.Altitude, mountainBake);
    EXPECT_NEAR(PlanetEyeAt(mountain.Position, planet).Altitude, mountainBake, 0.1f);
    EXPECT_GE(Vector3::Dot(Direction(mountain.Position), Direction(ground.Position)), 1.0f - 1.0e-6f)
        << "the eye leaves the snapped up";
    const Vector3 overSea = up * (kPlanetRadius + 100.0f);
    const SkyViewLutEye atBake = ResolveSurfaceSkyViewLutEye(overSea, planet, 0.0f);
    const SkyViewLutEye cameraEye = ResolveSkyViewLutEye(overSea, planet);
    EXPECT_EQ(atBake.Altitude, cameraEye.Altitude);
    EXPECT_EQ(atBake.Position.x, cameraEye.Position.x);
    EXPECT_EQ(atBake.Position.y, cameraEye.Position.y);
    EXPECT_EQ(atBake.Position.z, cameraEye.Position.z);
}

// The bake height holds while the ground is within half a step plus the margin of it, in either
// direction, and then takes the ground's nearest step; a ground far from the last height takes its own
// step at once, and a ground under the sea level bakes at the sea level.
TEST(SkyViewLutAltitude, AGroundNearAStepEdgeChangesItsBakeHeightOnlyPastTheMargin)
{
    constexpr float kStep = GameEngine::Rendering::kSkyLightingBakeStepMeters;
    constexpr float kMargin = GameEngine::Rendering::kSkyLightingBakeMarginMeters;
    constexpr float kHeight = 10.0f * kStep;
    const float upperEdge = kHeight + 0.5f * kStep;
    const float lowerEdge = kHeight - 0.5f * kStep;
    EXPECT_EQ(SkyLightingBakeAltitude(kHeight + 0.4f * kStep, kHeight), kHeight);
    EXPECT_EQ(SkyLightingBakeAltitude(upperEdge + 0.5f * kMargin, kHeight), kHeight);
    const float above = upperEdge + 1.5f * kMargin;
    EXPECT_EQ(SkyLightingBakeAltitude(above, kHeight), std::round(above / kStep) * kStep);
    EXPECT_EQ(SkyLightingBakeAltitude(lowerEdge - 0.5f * kMargin, kHeight), kHeight);
    const float below = lowerEdge - 1.5f * kMargin;
    EXPECT_EQ(SkyLightingBakeAltitude(below, kHeight), std::round(below / kStep) * kStep);

    float height = kHeight;
    uint32_t changes = 0u;
    for (int frame = 0; frame < 200; ++frame)
    {
        const float hover = upperEdge + 0.9f * kMargin * std::sin(0.3f * static_cast<float>(frame));
        const float next = SkyLightingBakeAltitude(hover, height);
        changes += next != height ? 1u : 0u;
        height = next;
    }
    EXPECT_EQ(changes, 0u) << "a ground within the margin of the edge changed the bake height " << changes
                           << " times";

    EXPECT_EQ(SkyLightingBakeAltitude(1838.0f, 0.0f), std::round(1838.0f / kStep) * kStep);
    EXPECT_EQ(SkyLightingBakeAltitude(-40.0f, 3.0f * kStep), 0.0f);
    EXPECT_EQ(SkyLightingBakeAltitude(-40.0f, 0.0f), 0.0f);
}

// The CPU reference of GE_SkyEyeFrame (SkyEyeFrameReference.h) is level: north is the reference axis (+Z,
// or +X near the Z axis) made level; east is up x it.
TEST(SkyViewLutAltitude, TheEyeFrameIsLevelWithNorthTowardTheReferenceAxis)
{
    for (const Vector3& eyeUp : {Vector3(0.0f, 1.0f, 0.0f), Direction(Vector3(0.3f, 0.8f, 0.5f)),
                                 Direction(Vector3(0.0f, 0.17f, 0.985f))})
    {
        const Vector3 reference = std::fabs(eyeUp.z) > 0.98f ? Vector3(1.0f, 0.0f, 0.0f) : Vector3(0.0f, 0.0f, 1.0f);
        const Vector3 north = Direction(reference - eyeUp * Vector3::Dot(reference, eyeUp));
        const Vector3 east = Direction(Vector3::Cross(eyeUp, reference));
        const GameEngine::Tests::SkyEyeFrame frame = GameEngine::Tests::ResolveSkyEyeFrame(eyeUp);
        EXPECT_LT((frame.North - north).Length(), 1.0e-5f) << "north, up.z " << eyeUp.z;
        EXPECT_LT((frame.East - east).Length(), 1.0e-5f) << "east, up.z " << eyeUp.z;
        EXPECT_LT((frame.Up - eyeUp).Length(), 1.0e-6f) << "up, up.z " << eyeUp.z;
    }
}

// One rule tells a cut from a flight for a view's share and for the bake height: a first decision or another scene or
// planet, a move of more than kSkyLightViewCutMeters, or more than kSkyLightViewCutSeconds since the last decision.
TEST(SkyViewLutAltitude, ACutIsAFirstDecisionAFarMoveOrAPause)
{
    using GameEngine::Rendering::IsSkyLightCut;
    constexpr float kFar = GameEngine::Rendering::kSkyLightViewCutMeters;
    constexpr double kPause = GameEngine::Rendering::kSkyLightViewCutSeconds;
    EXPECT_TRUE(IsSkyLightCut(true, 0.0f, 0.0));
    EXPECT_TRUE(IsSkyLightCut(false, kFar + 1.0f, 0.0));
    EXPECT_TRUE(IsSkyLightCut(false, 0.0f, kPause + 0.01));
    EXPECT_FALSE(IsSkyLightCut(false, kFar, kPause));
    EXPECT_FALSE(IsSkyLightCut(false, 2.0f, 1.0 / 60.0));
}

namespace {

constexpr float kGround = 1090.5f;
constexpr uint32_t kBakeEveryCalls = 8u; // the cubes' rebake throttle (ImageBasedLightingFeature::kIblRebakeIntervalFrames)

// The P-600 planet, whose terrain world is `worldId`.
GameEngine::Rendering::SkySettings PlanetSky(float ground, uint64_t worldId = 1u)
{
    GameEngine::Rendering::SkySettings settings;
    settings.planet = SphericalPlanet();
    settings.planet.AtmosphereHeight = 100.0e3f;
    settings.groundAltitudeUnderCamera = ground;
    settings.groundWorldId = worldId;
    return settings;
}

// A sky renderer's bake height over frames at `framesPerSecond`, with a main camera that does not move and cubes
// that bake the current height every `bakeEveryCalls` calls (0: never).
struct BakeHeightFrames
{
    explicit BakeHeightFrames(double framesPerSecond) : FrameSeconds(1.0 / framesPerSecond) {}

    double FrameSeconds;
    SkyRenderer Renderer;
    float Cubes = 0.0f;
    double Time = 0.0;
    uint32_t Calls = 0;

    float Track(const GameEngine::Rendering::SkySettings& sky, uint32_t bakeEveryCalls,
                const Vector3& camera = Vector3(0.0f, kPlanetRadius, 0.0f))
    {
        Time += FrameSeconds;
        const float height = Renderer.TrackSurfaceBakeAltitude(sky, camera, Time, Cubes);
        if (bakeEveryCalls != 0u && ++Calls % bakeEveryCalls == 0u)
            Cubes = height;
        return height;
    }

    // Settles on `ground`: the first call takes its step at once, and the cubes bake it.
    float Settle(float ground)
    {
        const float height = Track(PlanetSky(ground), 0u);
        Cubes = height;
        return height;
    }
};

// Seconds on the clock until the bake height reaches the step of `ground` after the ground jumps there from the
// settled height; the largest move of one bake in `largestMove`.
double SecondsToReach(BakeHeightFrames& frames, float ground, float& largestMove)
{
    const float target = SkyLightingBakeAltitude(ground, frames.Cubes);
    const double start = frames.Time;
    float last = frames.Cubes;
    largestMove = 0.0f;
    for (int call = 0; call < 20000; ++call)
    {
        const float height = frames.Track(PlanetSky(ground), kBakeEveryCalls);
        largestMove = std::max(largestMove, std::fabs(height - last));
        last = height;
        if (height == target)
            return frames.Time - start;
    }
    return -1.0;
}

} // namespace

// The bake height follows a jump of the ground on the clock: a 125 m cliff takes the same time at 30, 60 and 240
// frames a second (128 m at kSkyLightingBakeMetersPerSecond, plus up to two bake intervals), and no bake moves it
// by more than kSkyLightingBakeMaxStepMeters.
TEST(SkyViewLutAltitude, ABakeHeightWalkTakesTheSameTimeAtThirtySixtyAndTwoHundredFortyFramesASecond)
{
    using namespace GameEngine::Rendering;
    const double expected = 128.0 / kSkyLightingBakeMetersPerSecond;
    // Seconds: two bake intervals at 30 frames a second, the slowest of the three.
    constexpr double kSlack = 2.0 * 8.0 / 30.0;
    for (const double framesPerSecond : {30.0, 60.0, 240.0})
    {
        for (const float jump : {125.0f, -125.0f})
        {
            BakeHeightFrames frames(framesPerSecond);
            frames.Settle(kGround);
            float largestMove = 0.0f;
            const double seconds = SecondsToReach(frames, kGround + jump, largestMove);
            RecordProperty("SecondsAt" + std::to_string(static_cast<int>(framesPerSecond)) +
                               (jump > 0.0f ? "Up" : "Down"),
                           std::to_string(seconds));
            EXPECT_GE(seconds, expected - 0.01) << framesPerSecond << " frames a second, jump " << jump;
            EXPECT_LE(seconds, expected + kSlack) << framesPerSecond << " frames a second, jump " << jump;
            EXPECT_LE(largestMove, kSkyLightingBakeMaxStepMeters) << framesPerSecond << " frames a second";
        }
    }
}

// While the ground climbs at kSkyLightingBakeMetersPerSecond, the bake height trails it by at most the hold reach
// plus two bake intervals of travel: 44 m at 60 frames a second and 68 m at 30.
TEST(SkyViewLutAltitude, AGroundClimbingAtTheWalksSpeedLeavesTheBakeHeightWithinItsBound)
{
    using namespace GameEngine::Rendering;
    constexpr float kReach = 0.5f * kSkyLightingBakeStepMeters + kSkyLightingBakeMarginMeters;
    for (const double framesPerSecond : {30.0, 60.0})
    {
        BakeHeightFrames frames(framesPerSecond);
        float ground = kGround;
        frames.Settle(ground);
        const double interval = std::max(kSkyLightingBakeStepSeconds, kBakeEveryCalls / framesPerSecond);
        const float bound = kReach + static_cast<float>(2.0 * interval * kSkyLightingBakeMetersPerSecond);
        float largestLag = 0.0f;
        for (int call = 0; call < static_cast<int>(10.0 * framesPerSecond); ++call)
        {
            ground += static_cast<float>(kSkyLightingBakeMetersPerSecond * frames.FrameSeconds);
            const float height = frames.Track(PlanetSky(ground), kBakeEveryCalls);
            largestLag = std::max(largestLag, ground - height);
        }
        RecordProperty("LagAt" + std::to_string(static_cast<int>(framesPerSecond)) + "FramesASecond",
                       std::to_string(largestLag));
        EXPECT_LE(largestLag, bound) << framesPerSecond << " frames a second: the bake height fell behind";
    }
}

// At 8 frames a second the cubes bake once a second, and each bake moves the bake height by at most
// kSkyLightingBakeMaxStepMeters: a 125 m cliff (128 m of target) takes 6 moves, each under the 1-level bar.
TEST(SkyViewLutAltitude, AtEightFramesASecondEachBakeMovesTheBakeHeightByTheCappedStep)
{
    using namespace GameEngine::Rendering;
    BakeHeightFrames frames(8.0);
    frames.Settle(kGround);
    const float target = SkyLightingBakeAltitude(kGround + 125.0f, frames.Cubes);
    float last = frames.Cubes;
    std::vector<float> moves;
    for (int call = 0; call < 200 && last != target; ++call)
    {
        const float height = frames.Track(PlanetSky(kGround + 125.0f), kBakeEveryCalls);
        if (height != last)
            moves.push_back(std::fabs(height - last));
        last = height;
    }
    ASSERT_FALSE(moves.empty()) << "the bake height did not move";
    // The first move comes two frames after the jump, at 0.25 s of travel; the moves between take the capped step.
    for (size_t move = 1; move + 1 < moves.size(); ++move)
        EXPECT_FLOAT_EQ(moves[move], kSkyLightingBakeMaxStepMeters) << "move " << move << " is not the capped step";
    for (const float move : moves)
        EXPECT_LE(move, kSkyLightingBakeMaxStepMeters);
    EXPECT_EQ(moves.size(), 6u) << "128 m did not take 6 moves of at most 24 m";
}

// The bake height waits for the cubes: while they do not hold its current height it stays, and after
// kSkyLightingBakeHoldCalls calls it moves on, so a scene whose cubes never bake from the sky does not hold it.
TEST(SkyViewLutAltitude, TheBakeHeightWaitsForTheCubesUntilTheHoldTimesOut)
{
    using namespace GameEngine::Rendering;
    constexpr uint32_t kHold = kSkyLightingBakeHoldCalls;
    BakeHeightFrames frames(60.0);
    const float start = frames.Settle(kGround);
    float first = start;
    for (int call = 0; call < 60 && first == start; ++call)
        first = frames.Track(PlanetSky(kGround + 125.0f), 0u);
    ASSERT_GT(first, start) << "the cubes held the height and it did not move";
    for (uint32_t call = 1u; call < kHold; ++call)
        ASSERT_EQ(frames.Track(PlanetSky(kGround + 125.0f), 0u), first)
            << "the height moved before the cubes baked it, call " << call;
    EXPECT_GT(frames.Track(PlanetSky(kGround + 125.0f), 0u), first) << "the hold did not time out";
}

// A cut takes the ground's bake height at once: a camera that moves more than kSkyLightViewCutMeters, a pause of
// more than kSkyLightViewCutSeconds, and a renderer with no cubes to wait for.
TEST(SkyViewLutAltitude, ACutOrNoCubesTakesTheBakeHeightAtOnce)
{
    using namespace GameEngine::Rendering;
    constexpr float kFar = kSkyLightViewCutMeters;
    BakeHeightFrames frames(60.0);
    frames.Settle(kGround);
    const float target = SkyLightingBakeAltitude(kGround + 125.0f, frames.Cubes);
    EXPECT_EQ(frames.Track(PlanetSky(kGround + 125.0f), 0u, Vector3(kFar + 1.0f, kPlanetRadius, 0.0f)), target)
        << "a far move";

    frames.Cubes = target;
    frames.Time += kSkyLightViewCutSeconds + 0.1;
    EXPECT_EQ(frames.Track(PlanetSky(kGround), 0u, Vector3(kFar + 1.0f, kPlanetRadius, 0.0f)),
              SkyLightingBakeAltitude(kGround, target))
        << "a pause";

    SkyRenderer noCubes;
    noCubes.TrackSurfaceBakeAltitude(PlanetSky(kGround), Vector3(0.0f, kPlanetRadius, 0.0f), 0.0, std::nullopt);
    EXPECT_EQ(noCubes.TrackSurfaceBakeAltitude(PlanetSky(kGround + 125.0f), Vector3(0.0f, kPlanetRadius, 0.0f), 0.1,
                                               std::nullopt),
              SkyLightingBakeAltitude(kGround + 125.0f, 1088.0f))
        << "no cubes to wait for";
}

// Another scene or another planet under a camera that does not move is a cut: the bake height takes the new
// ground's step at once instead of walking from the old ground. Cases: another terrain world with the same planet
// (a scene loaded with the camera near its old place), another radius, and the terrain turned off.
TEST(SkyViewLutAltitude, AnotherSceneOrPlanetTakesTheBakeHeightAtOnce)
{
    using namespace GameEngine::Rendering;
    BakeHeightFrames frames(60.0);
    frames.Settle(kGround);
    EXPECT_EQ(frames.Track(PlanetSky(kGround + 400.0f, 2u), kBakeEveryCalls),
              SkyLightingBakeAltitude(kGround + 400.0f, frames.Cubes))
        << "another world";

    GameEngine::Rendering::SkySettings otherRadius = PlanetSky(kGround - 400.0f, 2u);
    otherRadius.planet.Radius = 0.5f * kPlanetRadius;
    EXPECT_EQ(frames.Track(otherRadius, kBakeEveryCalls), SkyLightingBakeAltitude(kGround - 400.0f, 1488.0f))
        << "another radius";

    GameEngine::Rendering::SkySettings flat = PlanetSky(0.0f, 2u);
    flat.planet = SkyPlanet{};
    EXPECT_EQ(frames.Track(flat, kBakeEveryCalls), 0.0f) << "the terrain turned off";
}

// In the same world, a planet that changes only its atmosphere's height (an automatic atmosphere over a raised crest)
// or only its center is another planet: the bake height takes the new ground's step at once.
TEST(SkyViewLutAltitude, AnotherAtmosphereHeightOrCenterTakesTheBakeHeightAtOnce)
{
    using namespace GameEngine::Rendering;
    BakeHeightFrames thicker(60.0);
    thicker.Settle(kGround);
    GameEngine::Rendering::SkySettings doubled = PlanetSky(kGround + 400.0f);
    doubled.planet.AtmosphereHeight *= 2.0f;
    EXPECT_EQ(thicker.Track(doubled, kBakeEveryCalls),
              SkyLightingBakeAltitude((kGround + 400.0f) / doubled.planet.AtmosphereScale(), thicker.Cubes))
        << "another atmosphere height";

    BakeHeightFrames moved(60.0);
    moved.Settle(kGround);
    GameEngine::Rendering::SkySettings otherCenter = PlanetSky(kGround + 400.0f);
    otherCenter.planet.Center = otherCenter.planet.Center + Vector3(1000.0f, 0.0f, 0.0f);
    EXPECT_EQ(moved.Track(otherCenter, kBakeEveryCalls), SkyLightingBakeAltitude(kGround + 400.0f, moved.Cubes))
        << "another center";
}
