// Auto exposure's lights meter (IncidentLightMeter.h): the light the shaded directional lights and the
// sky give the most directly lit ground the camera sees, read as an incident meter reads it.

#include <gtest/gtest.h>

#include "Components/Rendering/Light.h"
#include "Components/Rendering/LightPhotometry.h"
#include "Components/Rendering/PostProcessVolume.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Rendering/SkySunPath.h"
#include "Engine/Rendering/Exposure.h"
#include "Engine/Rendering/IncidentLightMeter.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Sky/SkySettings.h"
#include "Rendering/Sky/SkySunState.h"
#include "TestCameraEye.h"

#include <cmath>
#include <memory>
#include <numbers>
#include <optional>
#include <span>
#include <vector>

using namespace GameEngine;
using Engine::Renderer::IncidentEnvironment;
using Engine::Renderer::IncidentLight;
using Engine::Renderer::IncidentLightEv100;
using Engine::Renderer::IncidentGround;
using Engine::Renderer::MeasureIncidentLight;

namespace
{
constexpr float kOverheadSunLux = 100000.0f;

float DegreesSine(float degrees)
{
    return std::sin(degrees * std::numbers::pi_v<float> / 180.0f);
}

// The directional lights a world submits, as the renderer finalizes them: each Finalize submits
// them to a fresh RenderServices and returns its strongest-first list, the span the meter reads.
class FinalizedLights
{
  public:
    // A white directional light of `lux` shining down at `elevationDegrees` below the horizon toward
    // +Z (directionWS is the shine direction, as extraction leaves it). Returns its index for At.
    size_t Add(float lux, float elevationDegrees)
    {
        Engine::Renderer::ExtractedLight light{};
        light.type = Components::LightType::Directional;
        light.intensity = Components::LightIntensityToUnitless(lux, Components::LightUnit::Lux);
        light.SortId = static_cast<uint32_t>(m_Submitted.size() + 1);
        Aim(light, elevationDegrees);
        m_Submitted.push_back(light);
        return m_Submitted.size() - 1;
    }
    Engine::Renderer::ExtractedLight& At(size_t index) { return m_Submitted[index]; }
    static void Aim(Engine::Renderer::ExtractedLight& light, float elevationDegrees)
    {
        const float radians = elevationDegrees * std::numbers::pi_v<float> / 180.0f;
        light.directionWS[0] = 0.0f;
        light.directionWS[1] = -std::sin(radians);
        light.directionWS[2] = std::cos(radians);
    }
    // Points the light so it shines along the unit `shine`.
    static void AimAlong(Engine::Renderer::ExtractedLight& light, const Mathematics::Vector3& shine)
    {
        light.directionWS[0] = shine.x;
        light.directionWS[1] = shine.y;
        light.directionWS[2] = shine.z;
    }
    std::span<const Engine::Renderer::ExtractedLight> Finalize()
    {
        m_Services = std::make_unique<Engine::Renderer::RenderServices>();
        for (const Engine::Renderer::ExtractedLight& light : m_Submitted)
            m_Services->SubmitLight(0u, light);
        m_Services->FinalizeWorldLights(0u);
        return m_Services->GetWorldLights(0u);
    }

  private:
    std::vector<Engine::Renderer::ExtractedLight> m_Submitted;
    std::unique_ptr<Engine::Renderer::RenderServices> m_Services;
};

// The EV the meter reads from `lights` under `environment` on `ground`; fails the test when there is
// no reading.
float ReadEv(FinalizedLights& lights, const IncidentEnvironment& environment = {}, const IncidentGround& ground = {})
{
    const std::optional<IncidentLight> light = MeasureIncidentLight(lights.Finalize(), environment, ground);
    EXPECT_TRUE(light.has_value());
    return light ? IncidentLightEv100(*light) : 0.0f;
}

// A Scene View of world 0 whose camera stands `cameraY` meters up world +Y; returns the view.
Rendering::ViewId AddSceneView(Engine::Renderer::RenderServices& services, const char* name, float cameraY)
{
    const Rendering::CameraId camera = services.Views().AllocateCamera(name);
    Rendering::CameraData data{};
    data.cameraPos.y = cameraY;
    services.Views().SetCameraData(camera, ::GameEngine::Tests::TestCameraWithEye(data), Rendering::CameraRanges{});
    return services.Views().AllocateView(name, camera, Rendering::ViewPurpose::EditorScene);
}
} // namespace

// An overhead 100 000 lx sun reads EV100 15.3, the incident reading for a clear noon.
TEST(IncidentLightMeter, AnOverheadSunReadsItsFullIlluminance)
{
    EXPECT_NEAR(IncidentLightEv100({.DirectLux = kOverheadSunLux}), std::log2(kOverheadSunLux / 2.5f), 1e-4f);
}

// 10:00 at 40 degrees north on the equinox: the sun stands about 42 degrees up and a horizontal
// surface receives its lux times the sine of that elevation.
TEST(IncidentLightMeter, AMorningSunReadsTheSineOfItsElevation)
{
    Components::SkyEnvironment sky{};
    sky.TimeOfDayHours = 10.0f;
    sky.Latitude = 40.0f;
    const Rendering::SolarPosition sun = Rendering::SolarPositionAtHour(
        Rendering::MakeSolarFrame(Components::SkySunPath::PathAngles(sky)), sky.TimeOfDayHours);
    ASSERT_GT(sun.ElevationDegrees, 30.0f);
    ASSERT_LT(sun.ElevationDegrees, 50.0f);

    FinalizedLights lights;
    lights.Add(kOverheadSunLux, sun.ElevationDegrees);
    EXPECT_NEAR(ReadEv(lights), std::log2(kOverheadSunLux * DegreesSine(sun.ElevationDegrees) / 2.5f), 1e-3f);
}

// The sky adds to the direct light; with no direct light the sky alone sets the reading.
TEST(IncidentLightMeter, TheSkyAddsToTheSunAndStandsAloneWithoutIt)
{
    constexpr float kSkyLux = 15800.0f;
    const IncidentLight withSun{.DirectLux = kOverheadSunLux * DegreesSine(20.0f), .SkyLux = kSkyLux};
    EXPECT_NEAR(IncidentLightEv100(withSun), std::log2((kOverheadSunLux * DegreesSine(20.0f) + kSkyLux) / 2.5f),
                1e-4f);
    EXPECT_NEAR(IncidentLightEv100({.SkyLux = 8600.0f}), std::log2(8600.0f / 2.5f), 1e-4f);
}

// A scene with no sun and no sky has no daylight to read and falls back to a sunlit exterior's EV.
TEST(IncidentLightMeter, NoLightFallsBackToTheStatedEv)
{
    EXPECT_EQ(IncidentLightEv100(IncidentLight{}), Components::kDefaultManualExposureEv);
}

// The reading is not clamped: a moonlit ground (0.25 lx) reads EV100 -3.3, and Auto's Min EV decides
// how much of it a camera shows.
TEST(IncidentLightMeter, AMoonlitReadingIsNotClamped)
{
    EXPECT_NEAR(IncidentLightEv100({.SkyLux = 0.25f}), std::log2(0.25f / 2.5f), 1e-4f);
}

// The meter follows the sun's direction: a sun 30 degrees up delivers half its lux.
TEST(IncidentLightMeter, TheReadingFollowsTheWorldsSun)
{
    FinalizedLights lights;
    const size_t sun = lights.Add(kOverheadSunLux, 90.0f);
    EXPECT_NEAR(ReadEv(lights), std::log2(kOverheadSunLux / 2.5f), 1e-3f);

    FinalizedLights::Aim(lights.At(sun), 30.0f);
    EXPECT_NEAR(ReadEv(lights), std::log2(kOverheadSunLux * 0.5f / 2.5f), 1e-3f)
        << "a sun 30 degrees up delivers half its lux to a horizontal surface";
}

// Every directional light lights the ground: two suns and the sky add on a horizontal surface.
TEST(IncidentLightMeter, TwoDirectionalLightsAddTheirLightOnTheGround)
{
    FinalizedLights lights;
    lights.Add(kOverheadSunLux, 90.0f);
    lights.Add(50000.0f, 30.0f);
    IncidentEnvironment environment{};
    environment.Lit = true;
    environment.Lux = 10000.0f;
    EXPECT_NEAR(ReadEv(lights, environment), std::log2((kOverheadSunLux + 50000.0f * 0.5f + 10000.0f) / 2.5f), 0.01f);
}

// A directional light below the horizon lights no horizontal surface, however bright it is.
TEST(IncidentLightMeter, ALightBelowTheHorizonAddsNothing)
{
    FinalizedLights lights;
    lights.Add(kOverheadSunLux, 90.0f);
    lights.Add(120000.0f, -5.0f);
    EXPECT_NEAR(ReadEv(lights), std::log2(kOverheadSunLux / 2.5f), 0.01f);
}

// A light with Casts Light off adds nothing. (A disabled Light or an inactive entity is never
// extracted, so it never reaches the list.)
TEST(IncidentLightMeter, ALightThatCastsNoLightAddsNothing)
{
    FinalizedLights lights;
    lights.Add(kOverheadSunLux, 90.0f);
    lights.At(lights.Add(200000.0f, 90.0f)).castsLight = 0u;
    EXPECT_NEAR(ReadEv(lights), std::log2(kOverheadSunLux / 2.5f), 0.01f);
}

// The renderer shades the kMaxDirectionalLights strongest directionals and drops the rest; the meter
// reads what is drawn, so a fifth, weakest sun adds nothing.
TEST(IncidentLightMeter, ADirectionalPastTheRenderersCapAddsNothing)
{
    ASSERT_EQ(Engine::Renderer::kMaxDirectionalLights, 4u);
    FinalizedLights lights;
    lights.Add(40000.0f, 90.0f);
    lights.Add(30000.0f, 90.0f);
    lights.Add(20000.0f, 90.0f);
    lights.Add(10000.0f, 90.0f);
    lights.Add(5000.0f, 90.0f);
    EXPECT_NEAR(ReadEv(lights), std::log2(100000.0f / 2.5f), 0.01f);
}

// An environment that lights the scene before its first irradiance reading lands gives no reading,
// never a sun-only value.
TEST(IncidentLightMeter, AnEnvironmentWithoutAReadingGivesNoReading)
{
    FinalizedLights lights;
    lights.Add(kOverheadSunLux, 90.0f);
    IncidentEnvironment pending{};
    pending.Lit = true;
    EXPECT_FALSE(MeasureIncidentLight(lights.Finalize(), pending, IncidentGround{}).has_value());
}

// A reading of L lux from an environment at IBL intensity k adds k x L to the sun's term: the
// light the scene is lit with, not the cube's raw value.
TEST(IncidentLightMeter, TheEnvironmentAddsItsReadingTimesItsIntensity)
{
    FinalizedLights lights;
    lights.Add(kOverheadSunLux, 90.0f);
    IncidentEnvironment environment{};
    environment.Lit = true;
    environment.Lux = 20000.0f;
    environment.IblIntensity = 0.5f;
    EXPECT_NEAR(ReadEv(lights, environment), std::log2((kOverheadSunLux + 0.5f * 20000.0f) / 2.5f), 1e-3f);
}

// The metered luminance the resolve takes is an 18 % card under the reading's light: the resolve's
// key over it is exactly the exposure a Manual camera at that EV gives.
TEST(IncidentLightMeter, TheMeteredLuminanceGivesTheManualExposureAtTheReading)
{
    for (const float ev : {-3.0f, 4.0f, 12.0f, 15.3f})
    {
        const float scale = Rendering::kAutoExposureMiddleGrey / std::exp2(Rendering::MeteredLogLuminance(ev));
        EXPECT_NEAR(std::log2(scale), std::log2(Rendering::EvToLinearExposure(ev)), 1e-5f) << ev;
    }
}

// On a planet's surface the meter reads the level ground under the camera: a sun straight over it
// gives its full lux on the -Y, +X and -Z sides, and a weaker sun over world +Y adds nothing there.
TEST(IncidentLightMeter, OnAPlanetTheReadingFollowsTheSunOverTheGroundUnderTheCamera)
{
    const Mathematics::Vector3 ups[] = {Mathematics::Vector3(0.0f, -1.0f, 0.0f), Mathematics::Vector3(1.0f, 0.0f, 0.0f),
                                        Mathematics::Vector3(0.0f, 0.0f, -1.0f)};
    for (const Mathematics::Vector3& up : ups)
    {
        FinalizedLights overhead;
        FinalizedLights::AimAlong(overhead.At(overhead.Add(kOverheadSunLux, 90.0f)), up * -1.0f);
        overhead.Add(0.5f * kOverheadSunLux, 90.0f);
        EXPECT_NEAR(ReadEv(overhead, {}, IncidentGround{up, 0.0f}), std::log2(kOverheadSunLux / 2.5f), 1e-3f)
            << "up (" << up.x << ", " << up.y << ", " << up.z << ")";
    }
}

// From orbit the meter reads the most directly lit ground in view: each light at its height plus the
// horizon's dip. Over the terminator a sun on the ground's horizon reads sin(dip) of its lux; once the
// point under the sun is in view it reads all of it; a sun far under the horizon in view reads none.
TEST(IncidentLightMeter, FromOrbitTheReadingIsTheMostDirectlyLitGroundInView)
{
    const Mathematics::Vector3 up(0.0f, 0.0f, -1.0f);
    // Three radii from the center: the horizon lies acos(1 / 3), about 70.5 degrees, under the level.
    const float dip = std::acos(1.0f / 3.0f);
    const IncidentGround orbit{up, dip};

    FinalizedLights terminator;
    FinalizedLights::AimAlong(terminator.At(terminator.Add(kOverheadSunLux, 90.0f)), Mathematics::Vector3(1.0f, 0.0f, 0.0f));
    EXPECT_NEAR(ReadEv(terminator, {}, orbit), std::log2(kOverheadSunLux * std::sin(dip) / 2.5f), 1e-3f);

    FinalizedLights dayInView;
    const Mathematics::Vector3 thirtyUp(-0.8660254f, 0.0f, -0.5f);
    FinalizedLights::AimAlong(dayInView.At(dayInView.Add(kOverheadSunLux, 90.0f)), thirtyUp * -1.0f);
    EXPECT_NEAR(ReadEv(dayInView, {}, orbit), std::log2(kOverheadSunLux / 2.5f), 1e-3f) << "30 + 70.5 > 90 degrees";

    FinalizedLights behindThePlanet;
    FinalizedLights::AimAlong(behindThePlanet.At(behindThePlanet.Add(kOverheadSunLux, 90.0f)), up);
    EXPECT_NEAR(ReadEv(behindThePlanet, {}, orbit), std::log2(1.0e-4f / 2.5f), 1e-4f) << "-90 + 70.5 < 0 degrees";
}

// A sun under the ground's horizon above a black sky (a planet's night side seen from space) is a dark
// night: the meter reads its darkest light, 0.0001 lx, not the sunlit fallback of a scene without light.
TEST(IncidentLightMeter, ASunUnderTheHorizonAboveABlackSkyReadsTheDarkestNight)
{
    const float darkestEv = std::log2(1.0e-4f / 2.5f);
    IncidentEnvironment blackSky{};
    blackSky.Lit = true;
    blackSky.Lux = 0.0f;

    FinalizedLights underSky;
    underSky.Add(kOverheadSunLux, -10.0f);
    EXPECT_NEAR(ReadEv(underSky, blackSky), darkestEv, 1e-4f);

    FinalizedLights alone;
    alone.Add(kOverheadSunLux, -10.0f);
    EXPECT_NEAR(ReadEv(alone), darkestEv, 1e-4f) << "a directional light alone is a source";

    FinalizedLights level;
    level.Add(kOverheadSunLux, 0.0f);
    EXPECT_NEAR(ReadEv(level, blackSky), darkestEv, 1e-4f) << "a sun on the horizon";
}

// A directional light that delivers no light is not a source: with no sky, a scene lit only by a
// light authored at 0 lux reads the stated EV of a scene with nothing to light it.
TEST(IncidentLightMeter, ALightThatDeliversNoLightIsNotASource)
{
    FinalizedLights unlit;
    unlit.Add(0.0f, 45.0f);
    EXPECT_EQ(ReadEv(unlit), Components::kDefaultManualExposureEv);
}

// The ground a camera meters on the active sky's planet: the up away from the center and the dip of
// the horizon it sees. World +Y and no dip on the flat planet and without a sky.
TEST(IncidentLightMeter, TheGroundIsTheOneUnderTheCameraOnTheSkysPlanet)
{
    const Mathematics::WorldPosition camera{0.0, 0.0, -6000.0};
    Engine::Renderer::RenderServices services;
    IncidentGround ground = Engine::Renderer::ReadIncidentGround(services, camera);
    EXPECT_EQ(ground.Up.y, 1.0f) << "no sky";
    EXPECT_EQ(ground.HorizonDip, 0.0f) << "no sky";

    auto& sky = services.EnsureFeature<Engine::Renderer::SkyRenderFeature>();
    sky.SetSettings(Rendering::SkySettings{}, Rendering::SkySunState{});
    ground = Engine::Renderer::ReadIncidentGround(services, camera);
    EXPECT_EQ(ground.Up.y, 1.0f) << "the flat planet";
    EXPECT_EQ(ground.HorizonDip, 0.0f) << "the flat planet";

    Rendering::SkySettings planet{};
    planet.planet.Center = Mathematics::WorldPosition{};
    planet.planet.Radius = 2000.0f;
    planet.planet.Spherical = true;
    sky.SetSettings(planet, Rendering::SkySunState{});
    ground = Engine::Renderer::ReadIncidentGround(services, camera);
    EXPECT_NEAR(ground.Up.x, 0.0f, 1e-6f);
    EXPECT_NEAR(ground.Up.y, 0.0f, 1e-6f);
    EXPECT_NEAR(ground.Up.z, -1.0f, 1e-6f) << "three radii out on -Z";
    EXPECT_NEAR(ground.HorizonDip, std::acos(1.0f / 3.0f), 1e-5f);
}

// Each view meters the ground under its own camera: on one planet a view over the day side reads the
// sun and a view over the night side reads the darkest night, whichever view the sky follows.
TEST(IncidentLightMeter, EachViewMetersTheGroundUnderItsOwnCamera)
{
    Engine::Renderer::RenderServices services;
    Rendering::SkySettings planet{};
    planet.planet.Center = Mathematics::WorldPosition{};
    planet.planet.Radius = 2000.0f;
    planet.planet.Spherical = true;
    services.EnsureFeature<Engine::Renderer::SkyRenderFeature>().SetSettings(planet, Rendering::SkySunState{});

    Engine::Renderer::ExtractedLight sun{};
    sun.type = Components::LightType::Directional;
    sun.intensity = Components::LightIntensityToUnitless(kOverheadSunLux, Components::LightUnit::Lux);
    sun.SortId = 1u;
    FinalizedLights::AimAlong(sun, Mathematics::Vector3(0.0f, -1.0f, 0.0f));
    services.SubmitLight(0u, sun);
    services.FinalizeWorldLights(0u);

    const Rendering::ViewId daySide = AddSceneView(services, "day side", 2001.7f);
    const Rendering::ViewId nightSide = AddSceneView(services, "night side", -2001.7f);

    const std::optional<IncidentLight> day =
        Engine::Renderer::MeasureViewIncidentLight(services, *services.Views().FindViewDesc(daySide));
    const std::optional<IncidentLight> night =
        Engine::Renderer::MeasureViewIncidentLight(services, *services.Views().FindViewDesc(nightSide));
    ASSERT_TRUE(day.has_value());
    ASSERT_TRUE(night.has_value());
    EXPECT_NEAR(IncidentLightEv100(*day), std::log2(kOverheadSunLux / 2.5f), 1e-3f);
    EXPECT_NEAR(IncidentLightEv100(*night), std::log2(1.0e-4f / 2.5f), 1e-4f);
}

// An eye 1.7 m over a planet of Earth radius, where the 32-bit eye lies 0.2 m lower, meters a sun on the level of
// the ground under it at the sine of the horizon dip of the exact height. At this height a dip 1e-7 rad off moves
// the reading by 2e-4 EV.
TEST(IncidentLightMeter, AnEyeOnAnEarthSizedPlanetMetersTheHorizonOfItsExactHeight)
{
    constexpr double kEarthRadius = 6371000.0;
    constexpr double kEyeHeight = 1.7;
    Engine::Renderer::RenderServices services;
    Rendering::SkySettings earth{};
    earth.planet.Center = Mathematics::WorldPosition{};
    earth.planet.Radius = static_cast<float>(kEarthRadius);
    earth.planet.Spherical = true;
    services.EnsureFeature<Engine::Renderer::SkyRenderFeature>().SetSettings(earth, Rendering::SkySunState{});

    Engine::Renderer::ExtractedLight sun{};
    sun.type = Components::LightType::Directional;
    sun.intensity = Components::LightIntensityToUnitless(kOverheadSunLux, Components::LightUnit::Lux);
    sun.SortId = 1u;
    FinalizedLights::AimAlong(sun, Mathematics::Vector3(1.0f, 0.0f, 0.0f));
    services.SubmitLight(0u, sun);
    services.FinalizeWorldLights(0u);

    const Rendering::CameraId camera = services.Views().AllocateCamera("ground");
    Rendering::CameraData data{};
    Engine::Renderer::SetCameraEye(data, Mathematics::WorldPosition{0.0, kEarthRadius + kEyeHeight, 0.0});
    services.Views().SetCameraData(camera, data, Rendering::CameraRanges{});
    const Rendering::ViewId view = services.Views().AllocateView("ground", camera, Rendering::ViewPurpose::EditorScene);

    const std::optional<IncidentLight> light =
        Engine::Renderer::MeasureViewIncidentLight(services, *services.Views().FindViewDesc(view));
    ASSERT_TRUE(light.has_value());
    const double dip = std::acos(kEarthRadius / (kEarthRadius + kEyeHeight));
    EXPECT_NEAR(IncidentLightEv100(*light), std::log2(kOverheadSunLux * std::sin(dip) / 2.5), 2e-4);
}
