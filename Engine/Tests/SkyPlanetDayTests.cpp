// On a spherical planet the sky reads its time of day at the ground under the main camera: the hour
// its day keys read, the night blend and the sun state follow the sun's height above that ground
// (Rendering::SkyPlanetEye::Up), not above world +Y. The flat planet keeps world +Y.

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>

#include "Components/Rendering/Light.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Rendering/SkySunPath.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Sky/SolarPath.h"
#include "Types/Color.h"
#include "SkySunAnchorHarness.h"
#include "TestCameraEye.h"

using namespace GameEngine;
using Mathematics::Vector3;

namespace
{
constexpr float kPi = Mathematics::Pi;
// A 2 km planet centered at the world origin.
constexpr float kPlanetRadius = 2000.0f;
// An eye 1.7 m over the planet's reference sphere.
constexpr float kSurfaceDistance = kPlanetRadius + 1.7f;
// Three radii from the center, as the camera at (0, 0, -6000).
constexpr float kSpaceDistance = 3.0f * kPlanetRadius;
// Ten radii from the center: the horizon lies acos(1 / 10), about 84 degrees, under the level.
constexpr float kFarSpaceDistance = 10.0f * kPlanetRadius;
constexpr float kHourTolerance = 0.01f;
// A hundredth of a degree, in radians.
constexpr float kAngleTolerance = 0.01f * kPi / 180.0f;
constexpr float kNightGroundBrightness = 0.1f;
constexpr float kNoonGroundBrightness = 0.9f;

// A sky, a directional Sun, `planetCount` spherical terrains at the origin (radius kPlanetRadius, then
// larger) and a Game view at `cameraPosition` unless it is null. Ground Brightness reads
// kNightGroundBrightness at midnight and kNoonGroundBrightness at noon: it shows the dome's hour.
struct PlanetSkyRig
{
    SkySunAnchorHarness Rig;
    ECS::EntityHandle Sun;

    PlanetSkyRig(const Vector3* cameraPosition, int planetCount, bool skyFollowsSun)
    {
        Sun = Rig.AddDirectional(100000.0f, Components::LightUnit::Lux);
        Components::SkyEnvironment sky{};
        sky.GroundBrightnessKeys =
            Components::MakeSkyScalarCurve(kNightGroundBrightness, 0.5f, kNoonGroundBrightness, 0.5f);
        if (skyFollowsSun)
        {
            sky.SunLight = Sun;
            sky.TimeOfDayDrivesSunLight = false;
        }
        Rig.SetSky(sky);
        for (int i = 0; i < planetCount; ++i)
        {
            Components::Terrain terrain{};
            terrain.Domain = Components::TerrainDomain::Spherical;
            terrain.PlanetRadius = kPlanetRadius * static_cast<float>(i + 1);
            const ECS::EntityHandle planet = Rig.World.CreateEntity();
            Rig.World.AddComponentImmediate(planet, terrain);
            Rig.World.AddComponentImmediate(planet, Components::WorldTransform{});
        }
        if (cameraPosition)
        {
            const Rendering::CameraId camera = Rig.Services.Views().AllocateCamera("Game View");
            Rendering::CameraData data{};
            data.cameraPos.x = cameraPosition->x;
            data.cameraPos.y = cameraPosition->y;
            data.cameraPos.z = cameraPosition->z;
            Rig.Services.Views().SetCameraData(camera, ::GameEngine::Tests::TestCameraWithEye(data),
                                               Rendering::CameraRanges{});
            Rig.Services.Views().AllocateView("Game View", camera, Rendering::ViewPurpose::Game);
        }
    }

    // Turns the Sun so the sun stands toward the unit `towardSun` (it shines along minus it), runs one
    // frame and returns the sky the frame published.
    const Engine::Renderer::SkyRenderFeature& RunWithSunToward(const Vector3& towardSun)
    {
        const Components::Transform pose = Components::Transform::FromTRS(
            Mathematics::WorldPosition{}, RotationFromPlusZ(towardSun * -1.0f), Vector3(1.0f, 1.0f, 1.0f));
        Rig.World.AddComponentImmediate(Sun, pose);
        Components::WorldTransform world{};
        world.Basis = pose.Basis;
        world.Version = 1u;
        Rig.World.AddComponentImmediate(Sun, world);
        Rig.System.Update(Rig.World, 0.0f);
        return *Rig.Services.GetFeature<Engine::Renderer::SkyRenderFeature>();
    }

    // Runs one frame with the sky's own sun at `hours` and returns the sky the frame published.
    const Engine::Renderer::SkyRenderFeature& RunAtHour(float hours)
    {
        Components::SkyEnvironment sky = Rig.Sky();
        sky.TimeOfDayHours = hours;
        Rig.SetSky(sky);
        Rig.System.Update(Rig.World, 0.0f);
        return *Rig.Services.GetFeature<Engine::Renderer::SkyRenderFeature>();
    }
};

// East on the ground under `up`, as the sky's horizon frame names it (north toward +Z, or toward +X
// where the up is near the Z axis). A sun level with the ground there rises; toward north it would
// stand on the celestial pole of the latitude-0 path, which has no hour.
Vector3 EastDirection(const Vector3& up)
{
    const Vector3 north = std::abs(up.z) > 0.98f ? Vector3(1.0f, 0.0f, 0.0f) : Vector3(0.0f, 0.0f, 1.0f);
    return Vector3::Cross(up, north).Normalize();
}

// Hours from `hours` to the nearest midnight, across the wrap at 24.
float HoursFromMidnight(float hours)
{
    return std::min(hours, 24.0f - hours);
}

struct Pose
{
    const char* Name;
    Vector3 Camera;
};

// The camera on the surface and in space over the +Y, -Y, +X and -Z sides. The world +Y rule holds only
// on the +Y side.
const Pose kPoses[] = {
    {"surface +Y", Vector3(0.0f, kSurfaceDistance, 0.0f)},
    {"surface -Y", Vector3(0.0f, -kSurfaceDistance, 0.0f)},
    {"surface +X", Vector3(kSurfaceDistance, 0.0f, 0.0f)},
    {"space +Y", Vector3(0.0f, kSpaceDistance, 0.0f)},
    {"space -Y", Vector3(0.0f, -kSpaceDistance, 0.0f)},
    {"space +X", Vector3(kSpaceDistance, 0.0f, 0.0f)},
    {"space -Z", Vector3(0.0f, 0.0f, -kSpaceDistance)},
};
} // namespace

// A sky that follows the Sun reads the sun's height above the ground under the camera: noon at that
// ground's zenith, dawn or dusk on its horizon, night 30 degrees under it, on every side of the planet
// and from space.
TEST(SkyPlanetDay, AFollowedSunReadsItsHeightAboveTheGroundUnderTheCamera)
{
    for (const Pose& pose : kPoses)
    {
        PlanetSkyRig rig(&pose.Camera, 1, true);
        const Vector3 up = pose.Camera.Normalize();
        const Vector3 east = EastDirection(up);

        const Engine::Renderer::SkyRenderFeature& zenith = rig.RunWithSunToward(up);
        EXPECT_NEAR(zenith.GetSettings().timeOfDayHours, 12.0f, kHourTolerance) << pose.Name;
        EXPECT_NEAR(zenith.GetSettings().groundBrightness, kNoonGroundBrightness, 1e-4f) << pose.Name;
        EXPECT_EQ(zenith.GetSettings().nightSkyBlend, 0.0f) << pose.Name;
        EXPECT_NEAR(zenith.GetSunState().SunElevation, 0.5f * kPi, kAngleTolerance) << pose.Name;

        const Engine::Renderer::SkyRenderFeature& horizon = rig.RunWithSunToward(east);
        EXPECT_NEAR(std::abs(horizon.GetSettings().timeOfDayHours - 12.0f), 6.0f, kHourTolerance) << pose.Name;
        EXPECT_NEAR(horizon.GetSettings().nightSkyBlend, 0.0f, 1e-5f) << pose.Name;
        EXPECT_NEAR(horizon.GetSunState().SunElevation, 0.0f, kAngleTolerance) << pose.Name;

        const Vector3 below = (up * -0.5f + east * 0.8660254f).Normalize();
        const Engine::Renderer::SkyRenderFeature& night = rig.RunWithSunToward(below);
        EXPECT_GT(std::abs(night.GetSettings().timeOfDayHours - 12.0f), 6.0f + kHourTolerance) << pose.Name;
        EXPECT_EQ(night.GetSettings().nightSkyBlend, 1.0f) << pose.Name;
        EXPECT_NEAR(night.GetSunState().SunElevation, -kPi / 6.0f, kAngleTolerance) << pose.Name;
    }
}

// The sky's own sun is placed by the authored hour on the planet's top. At latitude 0 its noon sun
// stands straight over the top, so a camera on the far side sees it straight under its ground: its
// keys read midnight, the stars come out, and the sun state reads the sun at the nadir.
TEST(SkyPlanetDay, TheSkysOwnNoonIsMidnightOnTheFarSide)
{
    const Vector3 farSide(0.0f, -kSurfaceDistance, 0.0f);
    PlanetSkyRig rig(&farSide, 1, false);
    Components::SkyEnvironment equator = rig.Rig.Sky();
    equator.Latitude = 0.0f;
    rig.Rig.SetSky(equator);
    const Engine::Renderer::SkyRenderFeature& sky = rig.RunAtHour(12.0f);
    EXPECT_EQ(sky.GetSettings().timeOfDayHours, 12.0f) << "the authored hour still places the sun";
    EXPECT_NEAR(sky.GetSettings().groundBrightness, kNightGroundBrightness, 1e-4f);
    EXPECT_EQ(sky.GetSettings().nightSkyBlend, 1.0f);
    EXPECT_NEAR(sky.GetSunState().SunElevation, -0.5f * kPi, kAngleTolerance);
}

// Two planets in one scene share the world origin as their center. The eye stands 1.7 m over the inner planet and
// far under the outer one, so the nearest surface picks the inner planet: its far side reads night.
TEST(SkyPlanetDay, TwoPlanetsGiveTheGroundUnderTheCameraOneUp)
{
    const Vector3 farSide(0.0f, -kSurfaceDistance, 0.0f);
    PlanetSkyRig rig(&farSide, 2, true);
    const Engine::Renderer::SkyRenderFeature& sky = rig.RunWithSunToward(Vector3(0.0f, 1.0f, 0.0f));
    EXPECT_TRUE(sky.GetSettings().planet.Spherical);
    EXPECT_EQ(sky.GetSettings().planet.Radius, kPlanetRadius) << "the eye stands on the inner planet's ground";
    EXPECT_NEAR(HoursFromMidnight(sky.GetSettings().timeOfDayHours), 0.0f, kHourTolerance);
    EXPECT_EQ(sky.GetSettings().nightSkyBlend, 1.0f);
}

// With no camera the sky reads its time of day at the top of the planet, where the sky-view LUT's eye
// stands without one: there the world +Y rule and the ground's rule agree.
TEST(SkyPlanetDay, WithoutACameraTheSkyReadsThePlanetsTop)
{
    PlanetSkyRig rig(nullptr, 1, true);
    const Engine::Renderer::SkyRenderFeature& level = rig.RunWithSunToward(Vector3(1.0f, 0.0f, 0.0f));
    EXPECT_NEAR(std::abs(level.GetSettings().timeOfDayHours - 12.0f), 6.0f, kHourTolerance);
    EXPECT_NEAR(level.GetSettings().nightSkyBlend, 0.0f, 1e-5f);
    const Engine::Renderer::SkyRenderFeature& under = rig.RunWithSunToward(Vector3(0.0f, -1.0f, 0.0f));
    EXPECT_NEAR(HoursFromMidnight(under.GetSettings().timeOfDayHours), 0.0f, kHourTolerance);
    EXPECT_EQ(under.GetSettings().nightSkyBlend, 1.0f);
}

// The flat planet keeps world +Y wherever the camera stands: the hour is the one the sun path reads
// from the light's direction, to the bit.
TEST(SkyPlanetDay, TheFlatPlanetKeepsWorldUpWhereverTheCameraStands)
{
    const Vector3 farAway(50000.0f, -3000.0f, 20000.0f);
    PlanetSkyRig rig(&farAway, 0, true);
    const Vector3 towardSun = Vector3(0.3f, 0.5f, -0.8f).Normalize();
    const Engine::Renderer::SkyRenderFeature& sky = rig.RunWithSunToward(towardSun);
    EXPECT_FALSE(sky.GetSettings().planet.Spherical);
    const Rendering::SolarFrame frame = Rendering::MakeSolarFrame(Components::SkySunPath::PathAngles(rig.Rig.Sky()));
    const Components::WorldTransform* light = rig.Rig.World.GetComponent<Components::WorldTransform>(rig.Sun);
    const Vector3 lightSun = (Vector3(light->Basis[2]) * -1.0f).NormalizeOr(Vector3(0.0f, 1.0f, 0.0f));
    EXPECT_EQ(sky.GetSettings().timeOfDayHours, Rendering::SolarHourFromDirection(frame, lightSun));
    EXPECT_EQ(sky.GetSettings().nightSkyBlend, 0.0f);
    EXPECT_FLOAT_EQ(sky.GetSunState().SunElevation, std::asin(lightSun.y));
}

// A flat world far from the origin reads the sun of the origin, to the bit: a sun 2 degrees over the level gives the
// same elevation, the same horizon dip of the eye's 2 m over the ground, the same hour and the same night blend at
// 125 km on one axis and on two and at 300 km as at the origin.
TEST(SkyPlanetDay, AFlatWorldFarFromTheOriginReadsTheSunOfTheOrigin)
{
    const Vector3 towardSun = Vector3(0.0f, std::sin(2.0f * kPi / 180.0f), std::cos(2.0f * kPi / 180.0f));
    const Vector3 origin(0.0f, 2.0f, 0.0f);
    PlanetSkyRig originRig(&origin, 0, true);
    const Engine::Renderer::SkyRenderFeature& atOrigin = originRig.RunWithSunToward(towardSun);
    const Rendering::SkySunState originSun = atOrigin.GetSunState();
    const float originHours = atOrigin.GetSettings().timeOfDayHours;
    const float originNight = atOrigin.GetSettings().nightSkyBlend;
    EXPECT_GT(originSun.SunApparentElevation, originSun.SunElevation) << "the eye 2 m up sees a horizon dip";

    for (const Vector3& far : {Vector3(125.0e3f, 2.0f, 0.0f), Vector3(125.0e3f, 2.0f, 125.0e3f),
                               Vector3(0.0f, 2.0f, -300.0e3f)})
    {
        PlanetSkyRig farRig(&far, 0, true);
        const Engine::Renderer::SkyRenderFeature& sky = farRig.RunWithSunToward(towardSun);
        EXPECT_FALSE(sky.GetSettings().planet.Spherical);
        EXPECT_EQ(sky.GetSunState().SunElevation, originSun.SunElevation) << far.x << ", " << far.z;
        EXPECT_EQ(sky.GetSunState().SunApparentElevation, originSun.SunApparentElevation) << far.x << ", " << far.z;
        EXPECT_EQ(sky.GetSettings().timeOfDayHours, originHours) << far.x << ", " << far.z;
        EXPECT_EQ(sky.GetSettings().nightSkyBlend, originNight) << far.x << ", " << far.z;
    }
}

// An eye 1.7 m over a planet of Earth radius, on its +Y axis, where the 32-bit eye lies 0.2 m lower: the sun on
// the level of the ground reads the horizon dip of the exact height, within 1e-7 rad (0.5 mm of height).
TEST(SkyPlanetDay, AnEyeOnAnEarthSizedPlanetReadsTheHorizonDipOfItsExactHeight)
{
    constexpr double kEarthRadius = 6371000.0;
    constexpr double kEyeHeight = 1.7;
    PlanetSkyRig rig(nullptr, 0, true);
    Components::Terrain earth{};
    earth.Domain = Components::TerrainDomain::Spherical;
    earth.PlanetRadius = static_cast<float>(kEarthRadius);
    const ECS::EntityHandle planet = rig.Rig.World.CreateEntity();
    rig.Rig.World.AddComponentImmediate(planet, earth);
    rig.Rig.World.AddComponentImmediate(planet, Components::WorldTransform{});
    const Rendering::CameraId camera = rig.Rig.Services.Views().AllocateCamera("Game View");
    Rendering::CameraData data{};
    Engine::Renderer::SetCameraEye(data, Mathematics::WorldPosition{0.0, kEarthRadius + kEyeHeight, 0.0});
    rig.Rig.Services.Views().SetCameraData(camera, data, Rendering::CameraRanges{});
    rig.Rig.Services.Views().AllocateView("Game View", camera, Rendering::ViewPurpose::Game);

    const Rendering::SkySunState state = rig.RunWithSunToward(EastDirection(Vector3(0.0f, 1.0f, 0.0f))).GetSunState();
    const double dip = std::acos(kEarthRadius / (kEarthRadius + kEyeHeight));
    EXPECT_NEAR(state.SunApparentElevation - state.SunElevation, dip, 1e-7);
}

namespace
{
constexpr float kDawnTintGreen = 0.4f;

// Writes `color` into a day key, whose field holds the red, green and blue values in that order.
void WriteKeyColor(const ColorLinear& color, float (&key)[3])
{
    key[0] = color.r;
    key[1] = color.g;
    key[2] = color.b;
}

// The green of the sun's tint with Dawn and Sunset keys of (1, kDawnTintGreen, 0.1), for a camera
// `distance` from the center over the +X side and the sun on the east horizon of the ground under it.
float DawnTintGreen(float distance)
{
    const Vector3 up(1.0f, 0.0f, 0.0f);
    const Vector3 camera = up * distance;
    PlanetSkyRig rig(&camera, 1, true);
    Components::SkyEnvironment tinted = rig.Rig.Sky();
    const ColorLinear dawn(1.0f, kDawnTintGreen, 0.1f);
    WriteKeyColor(dawn, tinted.SunTintKeys.Dawn);
    WriteKeyColor(dawn, tinted.SunTintKeys.Sunset);
    rig.Rig.SetSky(tinted);
    return rig.RunWithSunToward(EastDirection(up)).GetSettings().sunSourceColor.g;
}
} // namespace

// The Sun Tint keys read the sun over the horizon the camera sees. On the ground at dawn the sun takes
// the dawn tint (within the 2.4 degree dip at eye height); ten radii up over the same ground most of the
// lit side is in view, so the sun keeps the day's tint and the whole planet does not turn dawn-colored.
TEST(SkyPlanetDay, TheSunTintFollowsTheHorizonTheCameraSees)
{
    EXPECT_LT(DawnTintGreen(kSurfaceDistance), kDawnTintGreen + 0.05f) << "on the ground at dawn";
    EXPECT_GT(DawnTintGreen(kFarSpaceDistance), 0.9f) << "ten radii up over ground at dawn";
}
