// Which sun the sky's air is lit from. The sky takes its sun's direction from the same light it takes
// the sun's brightness from (SkySunIlluminance::FollowedSunLight): the linked light while the sky does
// not drive it, else the scene's brightest directional light. With no light to follow, the sky places
// its own sun from its hour. The air, the sky light and the ground then share one sun.
//
// Directions are toward the sun, in the engine's left-handed world: +Y up, +Z forward.

#include <gtest/gtest.h>

#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "Components/Rendering/Light.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Rendering/SkySunPath.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Sky/SolarPath.h"
#include "Scene/SceneIO.h"
#include "SkySunAnchorHarness.h"
#include "TestCameraEye.h"

using namespace GameEngine;
using Mathematics::Vector3;

namespace
{
constexpr float kDirectionTolerance = 1e-5f;
// A 2 km planet at the world origin, seen from three radii on -Z.
constexpr float kPlanetRadius = 2000.0f;

// A directional light of `lux` that shines away from the unit `towardSun`, with the world pose the
// hierarchy gives it.
ECS::EntityHandle AddPosedSun(SkySunAnchorHarness& rig, float lux, const Vector3& towardSun)
{
    const ECS::EntityHandle light = rig.AddDirectional(lux, Components::LightUnit::Lux);
    const Components::Transform pose = Components::Transform::FromTRS(
        Mathematics::WorldPosition{}, RotationFromPlusZ(towardSun * -1.0f), Vector3(1.0f, 1.0f, 1.0f));
    rig.World.AddComponentImmediate(light, pose);
    Components::WorldTransform world{};
    world.Basis = pose.Basis;
    world.Version = 1u;
    rig.World.AddComponentImmediate(light, world);
    return light;
}

// A sky with no linked light, at noon on the equator: its own sun stands at the zenith.
void AddUnlinkedNoonSky(SkySunAnchorHarness& rig)
{
    Components::SkyEnvironment sky{};
    sky.TimeOfDayHours = 12.0f;
    sky.Latitude = 0.0f;
    rig.SetSky(sky);
}

Vector3 SkySunDirection(SkySunAnchorHarness& rig)
{
    rig.System.Update(rig.World, 0.0f);
    const Rendering::SkySettings& settings = rig.Services.GetFeature<Engine::Renderer::SkyRenderFeature>()->GetSettings();
    return Vector3(settings.scatteringSunDir[0], settings.scatteringSunDir[1], settings.scatteringSunDir[2]);
}

Vector3 OwnSunAtHour(const Components::SkyEnvironment& sky, float hours)
{
    return Rendering::SolarDirectionAtHour(Rendering::MakeSolarFrame(Components::SkySunPath::PathAngles(sky)), hours);
}

void ExpectSameDirection(const Vector3& actual, const Vector3& expected, const char* what)
{
    EXPECT_NEAR(actual.x, expected.x, kDirectionTolerance) << what;
    EXPECT_NEAR(actual.y, expected.y, kDirectionTolerance) << what;
    EXPECT_NEAR(actual.z, expected.z, kDirectionTolerance) << what;
}

std::string ReadFileBytes(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}
} // namespace

// The defect of issue 6675: one directional light and no link. The air must be lit from the light, not
// from the sky's own noon sun at the zenith.
TEST(SkySunFollow, AnUnlinkedSkyFollowsTheScenesOneDirectionalLight)
{
    SkySunAnchorHarness rig;
    const Vector3 towardSun = Vector3(0.3f, 0.5f, -0.8f).Normalize();
    AddPosedSun(rig, 100000.0f, towardSun);
    AddUnlinkedNoonSky(rig);
    ExpectSameDirection(SkySunDirection(rig), towardSun, "the sky's sun is the light's");
}

// On a planet, from space, as in the scene P-2: the halo is lit from the light the ground is lit from.
TEST(SkySunFollow, AnUnlinkedSkyOnAPlanetFollowsTheLightFromSpace)
{
    SkySunAnchorHarness rig;
    const Vector3 towardSun = Vector3(0.0f, 0.883f, -0.469f).Normalize();
    AddPosedSun(rig, 100000.0f, towardSun);
    AddUnlinkedNoonSky(rig);
    Components::Terrain terrain{};
    terrain.Domain = Components::TerrainDomain::Spherical;
    terrain.PlanetRadius = kPlanetRadius;
    const ECS::EntityHandle planet = rig.World.CreateEntity();
    rig.World.AddComponentImmediate(planet, terrain);
    rig.World.AddComponentImmediate(planet, Components::WorldTransform{});
    const Rendering::CameraId camera = rig.Services.Views().AllocateCamera("Game View");
    Rendering::CameraData data{};
    data.cameraPos.z = -3.0f * kPlanetRadius;
    rig.Services.Views().SetCameraData(camera, ::GameEngine::Tests::TestCameraWithEye(data), Rendering::CameraRanges{});
    rig.Services.Views().AllocateView("Game View", camera, Rendering::ViewPurpose::Game);

    ExpectSameDirection(SkySunDirection(rig), towardSun, "the halo's sun is the ground's");
    EXPECT_TRUE(rig.Services.GetFeature<Engine::Renderer::SkyRenderFeature>()->GetSettings().planet.Spherical);
}

// With several directional lights the sky follows the brightest: the light it already takes the sun's
// brightness from, never a direction from one light and a brightness from another.
TEST(SkySunFollow, AnUnlinkedSkyFollowsTheBrightestOfSeveralDirectionalLights)
{
    SkySunAnchorHarness rig;
    AddPosedSun(rig, 5000.0f, Vector3(-0.6f, 0.3f, 0.2f).Normalize());
    const Vector3 brightest = Vector3(0.2f, 0.4f, 0.9f).Normalize();
    AddPosedSun(rig, 100000.0f, brightest);
    AddPosedSun(rig, 800.0f, Vector3(0.0f, 0.9f, -0.3f).Normalize());
    AddUnlinkedNoonSky(rig);
    ExpectSameDirection(SkySunDirection(rig), brightest, "the sky's sun is the brightest light's");
}

// With no directional light the sky places its own sun from its hour.
TEST(SkySunFollow, ASceneWithNoDirectionalLightKeepsTheSkysOwnSun)
{
    SkySunAnchorHarness rig;
    AddUnlinkedNoonSky(rig);
    Components::SkyEnvironment sky = rig.Sky();
    sky.TimeOfDayHours = 9.0f;
    rig.SetSky(sky);
    ExpectSameDirection(SkySunDirection(rig), OwnSunAtHour(sky, 9.0f), "the sky's own sun at 09:00");
}

// A directional light that emits nothing is not a sun to follow.
TEST(SkySunFollow, ADirectionalLightThatCastsNoLightKeepsTheSkysOwnSun)
{
    SkySunAnchorHarness rig;
    const ECS::EntityHandle dark = AddPosedSun(rig, 100000.0f, Vector3(0.3f, 0.5f, -0.8f).Normalize());
    Components::Light light = *rig.World.GetComponent<Components::Light>(dark);
    light.CastsLight = false;
    rig.World.AddComponentImmediate(dark, light);
    AddUnlinkedNoonSky(rig);
    ExpectSameDirection(SkySunDirection(rig), OwnSunAtHour(rig.Sky(), 12.0f), "the sky's own noon sun");
}

// A linked light the sky follows wins over a brighter one.
TEST(SkySunFollow, ALinkedLightWinsOverABrighterOne)
{
    SkySunAnchorHarness rig;
    const Vector3 linkedSun = Vector3(-0.5f, 0.6f, 0.2f).Normalize();
    const ECS::EntityHandle linked = AddPosedSun(rig, 2000.0f, linkedSun);
    AddPosedSun(rig, 100000.0f, Vector3(0.3f, 0.5f, -0.8f).Normalize());
    AddUnlinkedNoonSky(rig);
    Components::SkyEnvironment sky = rig.Sky();
    sky.SunLight = linked;
    sky.TimeOfDayDrivesSunLight = false;
    rig.SetSky(sky);
    ExpectSameDirection(SkySunDirection(rig), linkedSun, "the linked light's sun");
}

// A linked light that Time of Day drives is not followed: the sky places its sun from the hour and turns
// the light to it, so the sky never reads back the direction it writes.
TEST(SkySunFollow, ADrivenLinkIsNotFollowed)
{
    SkySunAnchorHarness rig;
    const ECS::EntityHandle linked = AddPosedSun(rig, 100000.0f, Vector3(0.3f, 0.5f, -0.8f).Normalize());
    AddUnlinkedNoonSky(rig);
    Components::SkyEnvironment sky = rig.Sky();
    sky.SunLight = linked;
    sky.TimeOfDayDrivesSunLight = true;
    sky.TimeOfDayHours = 9.0f;
    rig.SetSky(sky);
    ExpectSameDirection(SkySunDirection(rig), OwnSunAtHour(sky, 9.0f), "the sky's own sun at 09:00");
}

// The sky follows a light it is not linked to without a write: the light, the sky and the saved scene
// stay as loaded, so the sky adds no change to a scene that is opened and saved without an edit.
TEST(SkySunFollow, FollowingAnUnlinkedLightWritesNothing)
{
    // One file name in three folders: the saved scene's name comes from its file name.
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "SkySunFollow";
    const std::filesystem::path authoredPath = root / "authored" / "Follow.scene";
    const std::filesystem::path openedPath = root / "opened" / "Follow.scene";
    const std::filesystem::path resavedPath = root / "resaved" / "Follow.scene";
    for (const std::filesystem::path& path : {authoredPath, openedPath, resavedPath})
        std::filesystem::create_directories(path.parent_path());
    {
        SkySunAnchorHarness authored;
        AddPosedSun(authored, 100000.0f, Vector3(0.3f, 0.5f, -0.8f).Normalize());
        AddUnlinkedNoonSky(authored);
        ASSERT_TRUE(Scene::WriteSceneFile(authored.World, authoredPath));
    }

    SkySunAnchorHarness loaded;
    ASSERT_TRUE(Scene::ReadSceneInto(loaded.World, authoredPath));
    ECS::EntityHandle sun{};
    loaded.World.Query<ECS::Read<Components::Light>>().Each(
        [&sun](ECS::EntityHandle e, const Components::Light&) { sun = e; });
    loaded.World.Query<ECS::Read<Components::SkyEnvironment>>().Each(
        [&loaded](ECS::EntityHandle e, const Components::SkyEnvironment&) { loaded.SkyEntity = e; });
    ASSERT_TRUE(loaded.World.IsValid(sun));
    ASSERT_FALSE(loaded.World.IsValid(loaded.Sky().SunLight));
    const Components::Transform* pose = loaded.World.GetComponent<Components::Transform>(sun);
    ASSERT_NE(pose, nullptr);
    Components::WorldTransform world{};
    world.Basis = pose->Basis;
    world.Version = 1u;
    loaded.World.AddComponentImmediate(sun, world);

    ASSERT_TRUE(Scene::WriteSceneFile(loaded.World, openedPath));
    const Components::Transform poseBefore = *pose;
    const Components::Light lightBefore = *loaded.World.GetComponent<Components::Light>(sun);
    const Components::SkyEnvironment skyBefore = loaded.Sky();
    loaded.System.Update(loaded.World, 0.0f);
    loaded.System.Update(loaded.World, 0.0f);

    const Components::Transform* poseAfter = loaded.World.GetComponent<Components::Transform>(sun);
    EXPECT_EQ(std::memcmp(&poseBefore.Basis, &poseAfter->Basis, sizeof(poseBefore.Basis)), 0);
    const Components::Light* lightAfter = loaded.World.GetComponent<Components::Light>(sun);
    EXPECT_EQ(lightAfter->Intensity, lightBefore.Intensity);
    EXPECT_EQ(std::memcmp(lightAfter->Color, lightBefore.Color, sizeof(lightBefore.Color)), 0);
    EXPECT_FALSE(loaded.World.IsValid(loaded.Sky().SunLight));
    EXPECT_EQ(loaded.Sky().TimeOfDayHours, skyBefore.TimeOfDayHours);
    EXPECT_EQ(loaded.Sky().AutoSunMoon, skyBefore.AutoSunMoon);

    ASSERT_TRUE(Scene::WriteSceneFile(loaded.World, resavedPath));
    EXPECT_EQ(ReadFileBytes(resavedPath), ReadFileBytes(openedPath));
    std::filesystem::remove_all(root);
}
