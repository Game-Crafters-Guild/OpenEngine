#include <gtest/gtest.h>

#include "Scene/DefaultSceneEntities.h"
#include "Components/Rendering/WindVolume.h"

#include "Assets/AssetRegistry.h"
#include "Assets/MaterialAsset.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Components/Name.h"
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/PostProcessEffects/HeightFogEffect.h"
#include "Components/Rendering/PostProcessVolume.h"
#include "Components/Rendering/ReflectionProbe.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Rendering/SkySunPath.h"
#include "Components/TemplateGroundPlaceholder.h"
#include "Components/Transform.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityIcon.h"
#include "Editor/Hierarchy/HierarchyOrdering.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/RenderServices.h"
#include "PhysicsECS/Components/PlaneColliderShape.h"
#include "UI/UIElement.h"
#include "Wind/WindSettings.h"

#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "NewSceneLightExpectations.h"
#include "StagedTestPaths.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

using namespace GameEngine;

TEST(DefaultSceneEntities, WindHasItsOwnGlobalVolumeIndependentOfTheSky)
{
    ECS::World world;
    Editor::SeedDefaultSceneEntities(world, nullptr);
    int count = 0;
    ECS::EntityHandle windEntity;
    world.Query<ECS::Read<Components::WindVolume>>().Each(
        [&](ECS::EntityHandle entity, const Components::WindVolume& wind)
        {
            ++count;
            windEntity = entity;
            EXPECT_TRUE(wind.IsGlobal);
            EXPECT_FLOAT_EQ(wind.Speed, Wind::kVegetationReferenceSpeed);
            EXPECT_NEAR(wind.DirectionX, std::cos(Editor::kSceneWindAngleRadians), 1.0e-5f);
            EXPECT_NEAR(wind.DirectionZ, std::sin(Editor::kSceneWindAngleRadians), 1.0e-5f);
            EXPECT_FLOAT_EQ(wind.GustScale, Editor::kSceneGustSizeMeters);
            EXPECT_FLOAT_EQ(wind.GustSeed, Editor::kSceneGustSeed);
            EXPECT_FLOAT_EQ(wind.GustFrequency, Editor::kSceneGustFrequency);
            EXPECT_NEAR(wind.Speed * wind.GustFrequency / Components::WindVolume{}.GustFrequency,
                        18.0f, 1.0e-5f);
        });
    ASSERT_EQ(count, 1);
    EXPECT_EQ(world.GetComponent<Components::SkyEnvironment>(windEntity), nullptr);
}

// A new scene takes its ambient from the sky. A reflection probe the camera stands in replaces the sky as the
// view's diffuse and specular environment (ReflectionProbeSystem), so a capture probe seeded into every new scene
// would define its global lighting from one capture point, and anything placed at that point would darken it all.
TEST(DefaultSceneEntities, ANewSceneTakesItsAmbientFromTheSky)
{
    ECS::World world;
    Editor::SeedDefaultSceneEntities(world, nullptr);

    int skies = 0;
    world.Query<ECS::Read<Components::SkyEnvironment>>().Each(
        [&](ECS::EntityHandle, const Components::SkyEnvironment&) { ++skies; });
    int probes = 0;
    world.Query<ECS::Read<Components::ReflectionProbe>>().Each(
        [&](ECS::EntityHandle, const Components::ReflectionProbe&) { ++probes; });

    EXPECT_EQ(skies, 1) << "positive control: the default scene seeds its sky";
    EXPECT_EQ(probes, 0) << "a new scene seeds no reflection probe; its ambient is the sky's";
}

// A new scene's sun stands low in the south-west in the late afternoon, over the left shoulder of the default camera
// (0, 3, -10) looking +Z: vertical faces are sunlit and long shadows fall to the right, away from the camera.
TEST(DefaultSceneEntities, ANewScenesSunStandsLowInTheSouthWest)
{
    ECS::World world;
    Editor::SeedDefaultSceneEntities(world, nullptr);

    int skies = 0;
    world.Query<ECS::Read<Components::SkyEnvironment>>().Each(
        [&](ECS::EntityHandle, const Components::SkyEnvironment& sky)
        {
            ++skies;
            const Rendering::SolarFrame frame =
                Rendering::MakeSolarFrame(Components::SkySunPath::PathAngles(sky));
            const Rendering::SolarPosition sun = Rendering::SolarPositionAtHour(frame, sky.TimeOfDayHours);
            EXPECT_GT(sun.ElevationDegrees, 12.0f) << "above the red light of a sunset";
            EXPECT_LT(sun.ElevationDegrees, 25.0f);
            EXPECT_GT(sun.AzimuthDegrees, 180.0f) << "west of south";
            EXPECT_LT(sun.AzimuthDegrees, 270.0f) << "south of west: behind the camera";
        });
    EXPECT_EQ(skies, 1);
}

// A new scene has an afternoon sky with clouds, a light color grade, and a faint bloom. ShippedTemplateSceneTests holds
// the project templates to the same values.
TEST(DefaultSceneEntities, ANewSceneHasAnAfternoonSkyWithClouds)
{
    ECS::World world;
    Editor::SeedDefaultSceneEntities(world, nullptr);
    GlobalVolumeTests::ExpectTheLightOfANewScene(world);

    const Components::VolumetricClouds clouds = Editor::MakeNewSceneClouds();
    EXPECT_TRUE(clouds.Enabled);
    EXPECT_FALSE(clouds.CastShadows) << "no passing cloud darkens the objects of a new scene";
}

// A new scene's global volume carries the default height fog, so a new scene shows the same horizon haze as the
// project templates.
TEST(DefaultSceneEntities, ANewSceneHasTheDefaultHorizonFog)
{
    ECS::World world;
    Editor::SeedDefaultSceneEntities(world, nullptr);

    const Components::HeightFogEffect defaultFog{};
    int fogs = 0;
    world.Query<ECS::Read<Components::PostProcessVolume>, ECS::Read<Components::HeightFogEffect>>().Each(
        [&](ECS::EntityHandle, const Components::PostProcessVolume& volume, const Components::HeightFogEffect& fog)
        {
            ++fogs;
            EXPECT_TRUE(volume.IsGlobal);
            EXPECT_TRUE(fog.Enabled);
            EXPECT_EQ(fog.ColorMode, defaultFog.ColorMode);
            EXPECT_FLOAT_EQ(fog.MinDistance, defaultFog.MinDistance);
            EXPECT_FLOAT_EQ(fog.MaxDistance, defaultFog.MaxDistance);
            EXPECT_FLOAT_EQ(fog.SkyFillEnd, defaultFog.SkyFillEnd);
        });
    EXPECT_EQ(fogs, 1) << "the global post-process volume carries the height fog";
}

// A new scene's global volume carries ambient occlusion at the component defaults, so contact shadows show without a
// step from the user.
TEST(DefaultSceneEntities, ANewScenesGlobalVolumeHasAmbientOcclusion)
{
    ECS::World world;
    Editor::SeedDefaultSceneEntities(world, nullptr);
    GlobalVolumeTests::ExpectTheGlobalVolumeHasDefaultOcclusion(world);
}

// The Main Camera sees, and the ground reaches, as far as the default height fog takes to cover the
// ground, so a new scene's ground ends inside the horizon haze.
TEST(DefaultSceneEntities, TheGroundAndTheFarClipReachTheFogsFullStrength)
{
    Engine::Renderer::RenderServices renderServices;
    ECS::World world;
    Editor::SeedDefaultSceneEntities(world, &renderServices);
    const float fogDistance = Components::HeightFogEffect{}.MaxDistance;

    int cameras = 0;
    world.Query<ECS::Read<Components::Camera>>().Each(
        [&](ECS::EntityHandle, const Components::Camera& camera)
        {
            ++cameras;
            EXPECT_GE(camera.FarZ, fogDistance);
        });
    EXPECT_EQ(cameras, 1);

    int planes = 0;
    world.Query<ECS::Read<Components::PlaneColliderShape>, ECS::Read<Components::LocalBounds>,
                ECS::Read<Components::Transform>>().Each(
        [&](ECS::EntityHandle, const Components::PlaneColliderShape&, const Components::LocalBounds& bounds,
            const Components::Transform& transform)
        {
            ++planes;
            EXPECT_GE(bounds.Box.halfExtents.x * transform.GetScale().x, fogDistance);
            EXPECT_GE(bounds.Box.halfExtents.z * transform.GetScale().z, fogDistance);
        });
    EXPECT_EQ(planes, 1);
}

// A new scene's ground is the engine's grid ground, the material the Basic 3D template's ground uses,
// so a new scene and the template read as one look. The material samples the engine's grid texture and
// repeats its 1 m grid cell once per meter of the plane.
TEST(DefaultSceneEntities, TheGroundIsTheEnginesGridGround)
{
    Engine::Renderer::RenderServices renderServices;
    ECS::World world;
    Editor::SeedDefaultSceneEntities(world, &renderServices);
    const GUID gridGround =
        AssetRegistry::DeriveGuidForSourcePath(kAssetSourceAliasEditor, "Materials/GroundGrid.material");
    MaterialAsset material(gridGround, TestPaths::StagedEngineAssetsDir() / "Materials/GroundGrid.material");
    ASSERT_TRUE(material.Load()) << material.GetPath().Shown();
    const auto tiling = material.GetDocument().textureTransforms.find("albedoMap");
    ASSERT_NE(tiling, material.GetDocument().textureTransforms.end());
    const auto albedo = material.GetDocument().textures.find("albedoMap");
    ASSERT_NE(albedo, material.GetDocument().textures.end());
    EXPECT_EQ(GUID(albedo->second.c_str()),
              AssetRegistry::DeriveGuidForSourcePath(kAssetSourceAliasEditor, "Textures/GroundGrid.png"));

    int planes = 0;
    world.Query<ECS::Read<Components::PlaneColliderShape>, ECS::Read<Components::MeshRenderer>,
                ECS::Read<Components::Transform>>().Each(
        [&](ECS::EntityHandle, const Components::PlaneColliderShape&, const Components::MeshRenderer& renderer,
            const Components::Transform& transform)
        {
            ++planes;
            EXPECT_EQ(renderer.materialAssetGuid.ToGuid(), gridGround);
            EXPECT_FLOAT_EQ(tiling->second[0], transform.GetScale().x) << "one grid cell per meter";
            EXPECT_FLOAT_EQ(tiling->second[5], transform.GetScale().z) << "one grid cell per meter";
        });
    EXPECT_EQ(planes, 1);
}

// The grid's square cells look the same after a quarter turn, so a paving that uses the grid ground bends
// it around a seam instead of crossfading it.
TEST(DefaultSceneEntities, TheGridGroundTagsItsPatternSquare)
{
    const GUID gridGround =
        AssetRegistry::DeriveGuidForSourcePath(kAssetSourceAliasEditor, "Materials/GroundGrid.material");
    MaterialAsset material(gridGround, TestPaths::StagedEngineAssetsDir() / "Materials/GroundGrid.material");
    ASSERT_TRUE(material.Load()) << material.GetPath().Shown();
    EXPECT_EQ(material.GetDocument().patternSymmetry, MaterialPatternSymmetry::Square);
}

// A new scene's ground is the Ground primitive, cut into cells of at most 50 m at its scale: a
// texture coordinate interpolated across a larger triangle makes the grid lines jump as the camera
// moves.
TEST(DefaultSceneEntities, TheGroundIsCutIntoSmallCells)
{
    // 50 m, with room for the float rounding of the generated vertex positions.
    constexpr float kMaxCellMeters = 50.0f * 1.001f;
    using PG = Engine::Renderer::PrimitiveGenerator;
    Engine::Renderer::RenderServices renderServices;
    ECS::World world;
    Editor::SeedDefaultSceneEntities(world, &renderServices);

    // The longest triangle edge of the ground mesh along each axis, in mesh units.
    const Mesh mesh = PG::GenerateByGuid(PG::GroundGuid());
    ASSERT_FALSE(mesh.Indices.empty());
    float longestX = 0.0f;
    float longestZ = 0.0f;
    for (size_t i = 0; i < mesh.Indices.size(); i += 3)
    {
        for (size_t k = 0; k < 3; ++k)
        {
            const float* a = mesh.Vertices[mesh.Indices[i + k]].Position;
            const float* b = mesh.Vertices[mesh.Indices[i + (k + 1) % 3]].Position;
            longestX = std::max(longestX, std::abs(b[0] - a[0]));
            longestZ = std::max(longestZ, std::abs(b[2] - a[2]));
        }
    }

    int grounds = 0;
    world.Query<ECS::Read<Components::PlaneColliderShape>, ECS::Read<Components::MeshRenderer>,
                ECS::Read<Components::Transform>>().Each(
        [&](ECS::EntityHandle, const Components::PlaneColliderShape&, const Components::MeshRenderer& renderer,
            const Components::Transform& transform)
        {
            ++grounds;
            EXPECT_EQ(renderer.modelAssetGuid.ToGuid(), PG::GroundGuid());
            EXPECT_LE(longestX * transform.GetScale().x, kMaxCellMeters);
            EXPECT_LE(longestZ * transform.GetScale().z, kMaxCellMeters);
        });
    EXPECT_EQ(grounds, 1);
}

// The ground's Hierarchy row shows the plane shape icon.
TEST(DefaultSceneEntities, TheGroundShowsThePlaneIcon)
{
    Engine::Renderer::RenderServices renderServices;
    ECS::World world;
    Editor::SeedDefaultSceneEntities(world, &renderServices);

    int grounds = 0;
    world.Query<ECS::Read<Components::PlaneColliderShape>, ECS::Read<Components::MeshRenderer>>().Each(
        [&](ECS::EntityHandle handle, const Components::PlaneColliderShape&, const Components::MeshRenderer&)
        {
            ++grounds;
            UIElement row{"GroundRow"};
            Editor::ApplyHierarchyEntityIconClasses(&world, &row, handle);
            EXPECT_TRUE(row.HasClass("hierarchy-entity-shape-plane"));
            EXPECT_FALSE(row.HasClass("hierarchy-entity-sprite"));
        });
    EXPECT_EQ(grounds, 1);
}

// The ground carries the template ground marker, so creating a terrain switches it off.
TEST(DefaultSceneEntities, TheGroundIsTheTemplateGroundPlaceholder)
{
    Engine::Renderer::RenderServices renderServices;
    ECS::World world;
    Editor::SeedDefaultSceneEntities(world, &renderServices);

    int placeholders = 0;
    world.Query<ECS::Read<Components::TemplateGroundPlaceholder>, ECS::Read<Components::PlaneColliderShape>>().Each(
        [&](const Components::TemplateGroundPlaceholder&, const Components::PlaneColliderShape&) { ++placeholders; });
    EXPECT_EQ(placeholders, 1);
}

TEST(DefaultSceneEntities, SeededPrimitiveBottomsRestOnThePlane)
{
    Engine::Renderer::RenderServices renderServices;
    ECS::World world;
    Editor::SeedDefaultSceneEntities(world, &renderServices);

    int planes = 0;
    float planeHeight = 0.0f;
    world.Query<ECS::Read<Components::PlaneColliderShape>, ECS::Read<Components::Transform>>().Each(
        [&](ECS::EntityHandle, const Components::PlaneColliderShape&, const Components::Transform& transform)
        {
            ++planes;
            planeHeight = (transform.GetPosition() - Mathematics::WorldPosition{}).y;
        });
    ASSERT_EQ(planes, 1);

    int primitives = 0;
    world.Query<ECS::Read<Components::MeshRenderer>, ECS::Read<Components::LocalBounds>,
                ECS::Read<Components::Transform>, ECS::Read<Components::Name>>().Each(
        [&](ECS::EntityHandle, const Components::MeshRenderer&, const Components::LocalBounds& bounds,
            const Components::Transform& transform, const Components::Name& name)
        {
            ++primitives;
            const float bottom = (transform.GetPosition() - Mathematics::WorldPosition{}).y +
                (bounds.Box.center.y - bounds.Box.halfExtents.y) * transform.GetScale().y;
            EXPECT_FLOAT_EQ(bottom, planeHeight) << name.value;
        });
    EXPECT_EQ(primitives, 3) << "the plane and both spheres must be seeded";
}

// The world gives the last free slot first, so the handles of the new objects run against the order of their creation.
TEST(DefaultSceneEntities, TheRowsStandInTheOrderOfTheirCreationInAWorldThatHadObjects)
{
    Engine::Renderer::RenderServices renderServices;
    const auto rowsOf = [&renderServices](ECS::World& world)
    {
        Editor::SeedDefaultSceneEntities(world, &renderServices);
        std::vector<std::string> names;
        for (const ECS::EntityHandle row : Editor::ChildrenInHierarchyOrder(world, {}))
            names.emplace_back(world.GetComponent<Components::Name>(row)->View());
        return names;
    };
    const std::vector<std::string> expected{
        "Directional Light", "Sky Environment", "Main Camera", "Post Process Volume",
        "Ground", "Sphere", "Mirror Sphere", "Wind"};
    ECS::World fresh;
    EXPECT_EQ(rowsOf(fresh), expected);

    ECS::World used;
    std::vector<ECS::EntityHandle> deleted(expected.size());
    for (ECS::EntityHandle& entity : deleted)
        entity = used.CreateEntity();
    for (const ECS::EntityHandle entity : deleted)
        used.DestroyEntityImmediate(entity);
    EXPECT_EQ(rowsOf(used), expected);
}
