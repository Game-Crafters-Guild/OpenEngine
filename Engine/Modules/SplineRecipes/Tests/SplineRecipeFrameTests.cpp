// The frame a recipe builds in: far from the origin a recipe builds in its placer's anchor frame, so its
// vertices, pieces and conformed samples keep their precision, and a move under a 32-bit step builds it
// again; inside the band the built bytes stay the 32-bit world values.

#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplineExtrude.h"
#include "Components/Spline/SplineFence.h"
#include "Components/Spline/SplinePlacement.h"
#include "Components/Spline/SplineWall.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/RenderExtractionSystem.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/RenderServices.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "PageStreaming/PageSampleRect.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "Scene/SceneTlas.h"
#include "Scripting/ScriptsConfig.h"
#include "SharedHeadlessDevice.h"
#include "SplineECS/SplineService.h"
#include "SplineRecipes/RecipeBuildStates.h"
#include "SplineRecipes/RecipeControllers.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "SplineSurfaceConformInternal.h"
#include "TerrainECS/TerrainService.h"
#include "Types/Fnv1a.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::SplineRecipes
{
namespace
{

using Mathematics::Vector3;
using Mathematics::WorldPosition;

constexpr float32 kFrameSeconds = 0.3f;
constexpr uint32 kMaxUpdates = 12;
// 300 km out on X and Z, off the sector grid, where one 32-bit step is 31.25 mm.
const WorldPosition kFarPlacer{300000.012, 2.0, 299999.987};
const WorldPosition kOriginPlacer{0.0, 2.0, 0.0};
constexpr float32 kYawRadians = 0.5235988f;
// The row's bounds: a vertex or a piece within 0.25 mm, a normal within 1e-4 rad, a conformed sample within 1 mm.
constexpr float64 kPointToleranceMeters = 0.25e-3;
constexpr float64 kNormalToleranceRadians = 1.0e-4;
constexpr float64 kConformToleranceMeters = 1.0e-3;

class SplineRecipeFrameTests : public ::testing::Test
{
protected:
    // The builds load their materials through the engine's asset manager.
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (engine.IsInitialized())
            return;
        ScriptsConfig scriptsConfig{};
        scriptsConfig.disableClr = true;
        scriptsConfig.enableHotReload = false;
        scriptsConfig.enableAsyncHotReload = false;
        scriptsConfig.enableAutoProjectGeneration = false;
        engine.SetScriptsConfig(scriptsConfig);
        ApplicationConfig config{};
        config.AssetDirectory = ".";
        config.WorkspaceDirectory = ".";
        config.EnableEditor = true;
        ASSERT_TRUE(engine.Initialize(config));
    }

    void SetUp() override
    {
        Rendering::IDevice* device = SharedHeadlessDevice();
        if (!device)
            GTEST_SKIP() << "no Vulkan device available";
        ASSERT_TRUE(m_RenderServices.Initialize(device));
        m_OwnsSplines = !SplineECS::SplineService::IsInitialized();
        if (m_OwnsSplines)
            SplineECS::SplineService::Initialize();
        m_OwnsTerrain = !TerrainECS::TerrainService::IsInitialized();
        if (m_OwnsTerrain)
            TerrainECS::TerrainService::Initialize();
    }

    void TearDown() override
    {
        m_Controllers.ReleaseSceneScoped(m_World, &m_RenderServices);
        if (m_OwnsTerrain)
            TerrainECS::TerrainService::Shutdown();
        if (m_OwnsSplines)
            SplineECS::SplineService::Shutdown();
    }

    // A placer at `position` turned by `yawRadians` about +Y, its spline through `points` (entity-local).
    ECS::EntityHandle CreatePlacer(const WorldPosition& position, float32 yawRadians, Spline::SplineType type,
                                   const std::vector<Vector3>& points)
    {
        auto& splines = SplineECS::SplineService::Get();
        const auto handle = splines.CreateSpline(type, false);
        auto* data = splines.GetSplineData(handle);
        for (const Vector3& point : points)
            data->AddPoint(point, 1.0f);
        splines.RebuildCache(handle);

        const ECS::EntityHandle entity = m_World.CreateEntity();
        Components::SplineComponent spline{};
        spline.SplineDataIndex = handle.Index();
        spline.SplineDataGeneration = handle.Generation();
        m_World.AddComponentImmediate(entity, spline);
        const Components::Transform pose = Components::Transform::FromTRS(
            position, Mathematics::Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), yawRadians), Vector3(1.0f, 1.0f, 1.0f));
        Components::WorldTransform world{};
        world.Position = pose.Position;
        world.Basis = pose.Basis;
        world.Version = 1u;
        m_World.AddComponentImmediate(entity, world);
        return entity;
    }

    // A curved path that rises and falls, with the recipe's profile and no ground read.
    ECS::EntityHandle CreatePath(const WorldPosition& position, float32 yawRadians)
    {
        const ECS::EntityHandle entity =
            CreatePlacer(position, yawRadians, Spline::SplineType::CatmullRom,
                         {Vector3(-6.0f, 0.0f, 0.5f), Vector3(6.0f, 1.0f, 3.0f), Vector3(18.0f, 0.5f, -2.0f),
                          Vector3(30.0f, 2.0f, 1.0f)});
        Components::SplineExtrude recipe{};
        recipe.ConformMode = Components::SplinePlacementConform::None;
        m_World.AddComponentImmediate(entity, recipe);
        return entity;
    }

    // A straight fence 24 m along the placer's +X, of a post and a span of `mesh`.
    ECS::EntityHandle CreateFence(const WorldPosition& position, float32 yawRadians, const GUID& mesh,
                                  Components::SplinePlacementConform conform)
    {
        const ECS::EntityHandle entity = CreatePlacer(position, yawRadians, Spline::SplineType::Linear,
                                                      {Vector3(0.0f, 0.0f, 0.0f), Vector3(24.0f, 0.0f, 0.0f)});
        Components::SplineFence fence{};
        fence.Parts[0].Kind = Components::SplineFencePartKind::Post;
        fence.Parts[0].Mesh.Set(mesh);
        fence.Parts[1].Kind = Components::SplineFencePartKind::Span;
        fence.Parts[1].Mesh.Set(mesh);
        fence.ConformMode = conform;
        fence.ConformTarget = Components::SplineConformTarget::Scene;
        m_World.AddComponentImmediate(entity, fence);
        return entity;
    }

    // A resident model of one cube mesh with `halfExtent`, under a new GUID.
    static GUID RegisterCubeModel(float32 halfExtent)
    {
        const GUID guid = GUID::Generate();
        auto model = std::make_shared<ModelAsset>(guid, "cube.fbx");
        Vector<Mesh> meshes;
        meshes.push_back(Engine::Renderer::PrimitiveGenerator::GenerateCube(halfExtent));
        model->SetMeshesForTest(std::move(meshes));
        EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(guid, model);
        return guid;
    }

    void Update()
    {
        m_Controllers.Update(m_World, &m_RenderServices, nullptr, kFrameSeconds);
        m_World.ProcessCommands();
    }

    void UpdateUntilBuilt(ECS::EntityHandle recipe)
    {
        for (uint32 i = 0; i < kMaxUpdates && StateOf(recipe) != BuildState::Built; ++i)
            Update();
    }

    BuildState StateOf(ECS::EntityHandle recipe) { return m_Controllers.BuildStates().StateOf(m_World, recipe).State; }

    // The chunk meshes under `parent`, in name order.
    std::vector<const Mesh*> ChunkMeshesUnder(ECS::EntityHandle parent)
    {
        std::vector<const Mesh*> meshes;
        const Rendering::MeshGPURegistry& registry = m_RenderServices.GetMeshGPURegistry();
        m_World.Query<ECS::Read<Components::MeshRenderer>, ECS::Read<Components::Parent>>().Each(
            [&](ECS::EntityHandle, const Components::MeshRenderer& renderer, const Components::Parent& link)
            {
                const auto* entry =
                    link.Entity == parent ? registry.Find(Rendering::MeshGPUHandle(renderer.meshGpuHandleId)) : nullptr;
                if (entry && entry->cpuMesh)
                    meshes.push_back(entry->cpuMesh.get());
            });
        std::sort(meshes.begin(), meshes.end(), [](const Mesh* a, const Mesh* b) { return a->Name < b->Name; });
        return meshes;
    }

    // The parent-local poses of the pieces under `placer` whose label starts with `label` ("Post ", "Tile "), in
    // label order.
    std::vector<Components::Transform> PiecesUnder(ECS::EntityHandle placer, std::string_view label)
    {
        std::vector<std::pair<std::string, Components::Transform>> pieces;
        m_World.Query<ECS::Read<Components::Name>, ECS::Read<Components::Parent>, ECS::Read<Components::Transform>>().Each(
            [&](ECS::EntityHandle, const Components::Name& name, const Components::Parent& link,
                const Components::Transform& local)
            {
                if (link.Entity == placer && std::string(name.View()).starts_with(label))
                    pieces.emplace_back(std::string(name.View()), local);
            });
        std::sort(pieces.begin(), pieces.end(), [](const auto& a, const auto& b)
                  { return a.first.size() != b.first.size() ? a.first.size() < b.first.size() : a.first < b.first; });
        std::vector<Components::Transform> poses;
        for (const auto& [name, pose] : pieces)
            poses.push_back(pose);
        return poses;
    }

    ECS::World m_World;
    Engine::Renderer::RenderServices m_RenderServices;
    RecipeControllers m_Controllers{m_RenderServices.GetMeshGPURegistry()};
    bool m_OwnsSplines = false;
    bool m_OwnsTerrain = false;
};

float64 AngleBetween(const float32* a, const float32* b)
{
    const Vector3 u(a[0], a[1], a[2]);
    const Vector3 v(b[0], b[1], b[2]);
    return std::atan2(static_cast<float64>(Vector3::Cross(u, v).Length()), static_cast<float64>(Vector3::Dot(u, v)));
}

float64 Distance(const float32* a, const float32* b)
{
    const float64 dx = static_cast<float64>(a[0]) - b[0];
    const float64 dy = static_cast<float64>(a[1]) - b[1];
    const float64 dz = static_cast<float64>(a[2]) - b[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

TEST_F(SplineRecipeFrameTests, AFarPathBuildsTheLocalVerticesAndNormalsOfTheSamePathAtTheOrigin)
{
    const ECS::EntityHandle far = CreatePath(kFarPlacer, kYawRadians);
    const ECS::EntityHandle origin = CreatePath(kOriginPlacer, kYawRadians);
    UpdateUntilBuilt(far);
    UpdateUntilBuilt(origin);
    ASSERT_EQ(StateOf(far), BuildState::Built);
    ASSERT_EQ(StateOf(origin), BuildState::Built);

    const std::vector<const Mesh*> farMeshes = ChunkMeshesUnder(far);
    const std::vector<const Mesh*> originMeshes = ChunkMeshesUnder(origin);
    ASSERT_FALSE(originMeshes.empty());
    ASSERT_EQ(farMeshes.size(), originMeshes.size());
    float64 worstPoint = 0.0;
    float64 worstNormal = 0.0;
    for (size_t chunk = 0; chunk < farMeshes.size(); ++chunk)
    {
        ASSERT_EQ(farMeshes[chunk]->Vertices.size(), originMeshes[chunk]->Vertices.size()) << "chunk " << chunk;
        for (size_t vertex = 0; vertex < farMeshes[chunk]->Vertices.size(); ++vertex)
        {
            const Vertex& a = farMeshes[chunk]->Vertices[vertex];
            const Vertex& b = originMeshes[chunk]->Vertices[vertex];
            worstPoint = std::max(worstPoint, Distance(a.Position, b.Position));
            worstNormal = std::max(worstNormal, AngleBetween(a.Normal, b.Normal));
        }
    }
    EXPECT_LE(worstPoint, kPointToleranceMeters) << "a local vertex of the far path is off the origin build";
    EXPECT_LE(worstNormal, kNormalToleranceRadians) << "a normal of the far path is off the origin build";
}

TEST_F(SplineRecipeFrameTests, AFarFencePlacesEachPostWhereTheSameFencePlacesItAtTheOrigin)
{
    const GUID cube = RegisterCubeModel(0.5f);
    const ECS::EntityHandle far = CreateFence(kFarPlacer, kYawRadians, cube, Components::SplinePlacementConform::None);
    const ECS::EntityHandle origin =
        CreateFence(kOriginPlacer, kYawRadians, cube, Components::SplinePlacementConform::None);
    UpdateUntilBuilt(far);
    UpdateUntilBuilt(origin);
    ASSERT_EQ(StateOf(far), BuildState::Built);
    ASSERT_EQ(StateOf(origin), BuildState::Built);

    const std::vector<Components::Transform> farPosts = PiecesUnder(far, "Post ");
    const std::vector<Components::Transform> originPosts = PiecesUnder(origin, "Post ");
    ASSERT_GE(originPosts.size(), 2u);
    ASSERT_EQ(farPosts.size(), originPosts.size());
    for (size_t post = 0; post < farPosts.size(); ++post)
    {
        const WorldPosition& a = farPosts[post].Position;
        const WorldPosition& b = originPosts[post].Position;
        const float64 off = std::sqrt((a.X - b.X) * (a.X - b.X) + (a.Y - b.Y) * (a.Y - b.Y) + (a.Z - b.Z) * (a.Z - b.Z));
        EXPECT_LE(off, kPointToleranceMeters) << "post " << post;
    }
}

TEST_F(SplineRecipeFrameTests, AFarPlacerMovedByTenMillimetersBuildsAgain)
{
    const ECS::EntityHandle path = CreatePath(WorldPosition{300000.0, 2.0, 300000.0}, 0.0f);
    UpdateUntilBuilt(path);
    ASSERT_EQ(StateOf(path), BuildState::Built);

    m_World.GetComponentForWrite<Components::WorldTransform>(path)->Position.X = 300000.010;
    Update();
    EXPECT_EQ(StateOf(path), BuildState::Pending) << "a 10 mm move left the rebuild key equal";
    UpdateUntilBuilt(path);
    EXPECT_EQ(StateOf(path), BuildState::Built);
}

// A cube turned 45 degrees about Z whose top face is a ramp up +X at `center`, registered for the conform ray.
// Returns the ramp's height at world x, read from the 32-bit basis the mesh is placed by.
struct Ramp
{
    WorldPosition Center;
    Mathematics::Matrix3x3 Basis;

    float64 HeightAt(float64 x) const
    {
        const float64 slope = static_cast<float64>(Basis[0].y) / Basis[0].x;
        const float64 topX = Center.X + 0.5 * Basis[1].x;
        const float64 topY = Center.Y + 0.5 * Basis[1].y;
        return topY + (x - topX) * slope;
    }
};

Ramp CreateRamp(ECS::World& world, const WorldPosition& center)
{
    constexpr float32 kSize = 100.0f;
    constexpr float32 kDepth = 40.0f;
    const float32 c = std::cos(0.25f * 3.14159265f);
    const float32 s = std::sin(0.25f * 3.14159265f);
    Components::WorldTransform xf{};
    xf.Basis[0] = glm::vec3(kSize * c, kSize * s, 0.0f);
    xf.Basis[1] = glm::vec3(-kSize * s, kSize * c, 0.0f);
    xf.Basis[2] = glm::vec3(0.0f, 0.0f, kDepth);
    xf.Position = center;
    xf.Version = 1u;

    const ECS::EntityHandle ramp = world.CreateEntity();
    Components::MeshRenderer renderer{};
    renderer.modelAssetGuid.Set(Engine::Renderer::PrimitiveGenerator::CubeGuid());
    world.AddComponentImmediate(ramp, renderer);
    Components::LocalBounds bounds{};
    bounds.Box.center = {0.0f, 0.0f, 0.0f};
    bounds.Box.halfExtents = {0.5f, 0.5f, 0.5f};
    world.AddComponentImmediate(ramp, bounds);
    world.AddComponentImmediate(ramp, xf);

    using Engine::Renderer::RenderExtractionSystem;
    RenderExtractionSystem::WorldRenderableRecord record{};
    record.entity = ramp;
    record.worldTransform.Position = xf.Position;
    record.worldTransform.Basis = xf.Basis;
    record.worldTransform.Version = 1u;
    record.hasBounds = true;
    record.bounds.Box.center = {0.0f, 0.0f, 0.0f};
    record.bounds.Box.halfExtents = {0.75f * kSize, 0.75f * kSize, kDepth};
    std::vector<RenderExtractionSystem::WorldRenderableRecord> records{record};
    Scene::GetSceneTlas(world).SyncFromRecords(records);
    return Ramp{xf.Position, xf.Basis};
}

// The recipes that conform their pieces or their base onto the ground with ConformRayDown.
enum class ConformedRecipe
{
    Fence,
    Placement,
    Wall
};

std::string ConformedRecipeName(const ::testing::TestParamInfo<ConformedRecipe>& info)
{
    switch (info.param)
    {
    case ConformedRecipe::Fence:
        return "Fence";
    case ConformedRecipe::Placement:
        return "Placement";
    case ConformedRecipe::Wall:
        return "Wall";
    }
    return "Unknown";
}

class SplineRecipeFrameRampTests : public SplineRecipeFrameTests, public ::testing::WithParamInterface<ConformedRecipe>
{
protected:
    // A recipe of the kind `GetParam()` names, 24 m along the placer's +X, conformed by height onto the scene.
    ECS::EntityHandle CreateConformedRecipe(const WorldPosition& position)
    {
        const GUID cube = RegisterCubeModel(0.5f);
        if (GetParam() == ConformedRecipe::Fence)
            return CreateFence(position, 0.0f, cube, Components::SplinePlacementConform::Height);
        const ECS::EntityHandle entity = CreatePlacer(position, 0.0f, Spline::SplineType::Linear,
                                                      {Vector3(0.0f, 0.0f, 0.0f), Vector3(24.0f, 0.0f, 0.0f)});
        if (GetParam() == ConformedRecipe::Placement)
        {
            Components::SplinePlacement placement{};
            placement.StraightPool[0].Set(cube);
            placement.ConformMode = Components::SplinePlacementConform::Height;
            placement.PlantMode = Components::SplinePlantMode::PivotPlane;
            m_World.AddComponentImmediate(entity, placement);
            return entity;
        }
        Components::SplineWall wall{};
        wall.Height = kWallHeight;
        wall.ConformMode = Components::SplinePlacementConform::Height;
        m_World.AddComponentImmediate(entity, wall);
        return entity;
    }

    // The world points of `recipe` that stand on the ground under it: the posts, the tiles at their pivot plane, or
    // the vertices of the wall's base.
    std::vector<WorldPosition> GroundedPointsOf(ECS::EntityHandle recipe, const Ramp& ramp)
    {
        const Components::WorldTransform& placer = *m_World.GetComponent<Components::WorldTransform>(recipe);
        std::vector<Components::Transform> poses;
        if (GetParam() == ConformedRecipe::Wall)
        {
            for (const Mesh* mesh : ChunkMeshesUnder(recipe))
            {
                for (const Vertex& vertex : mesh->Vertices)
                    poses.push_back(Components::Transform::FromTRS(
                        WorldPosition{vertex.Position[0], vertex.Position[1], vertex.Position[2]},
                        Mathematics::Quaternion::Identity(), Vector3(1.0f, 1.0f, 1.0f)));
            }
        }
        else
        {
            poses = PiecesUnder(recipe, GetParam() == ConformedRecipe::Fence ? "Post " : "Tile ");
        }
        std::vector<WorldPosition> points;
        for (const Components::Transform& pose : poses)
        {
            Components::WorldTransform world{};
            Components::ComposeWorldPose(placer, pose, world);
            // The wall's top stands kWallHeight above its base: only the base is on the ground.
            if (GetParam() != ConformedRecipe::Wall || world.Position.Y < ramp.HeightAt(world.Position.X) + 0.5 * kWallHeight)
                points.push_back(world.Position);
        }
        return points;
    }

    static constexpr float32 kWallHeight = 3.0f;
};

TEST_P(SplineRecipeFrameRampTests, AFarRecipeConformedOntoARampStandsOnTheRamp)
{
    // The top face spans 0 to 70.7 m behind the cube's center on X; the recipe covers 10 to 34 m behind it.
    const WorldPosition rampCenter{kFarPlacer.X + 34.0, kFarPlacer.Y - 70.71 + 34.0, kFarPlacer.Z};
    const Ramp ramp = CreateRamp(m_World, rampCenter);
    const ECS::EntityHandle recipe = CreateConformedRecipe(kFarPlacer);
    UpdateUntilBuilt(recipe);
    ASSERT_EQ(StateOf(recipe), BuildState::Built);

    const std::vector<WorldPosition> points = GroundedPointsOf(recipe, ramp);
    ASSERT_GE(points.size(), 2u);
    for (size_t index = 0; index < points.size(); ++index)
    {
        EXPECT_NEAR(points[index].Y, ramp.HeightAt(points[index].X), kConformToleranceMeters)
            << "point " << index << " at x = " << points[index].X << " is off the ramp under it";
    }
}

INSTANTIATE_TEST_SUITE_P(EveryConformedRecipe, SplineRecipeFrameRampTests,
                         ::testing::Values(ConformedRecipe::Fence, ConformedRecipe::Placement, ConformedRecipe::Wall),
                         ConformedRecipeName);

TEST_F(SplineRecipeFrameTests, AFarTerrainMovedByTenMillimetersChangesTheConformDigest)
{
    const ECS::EntityHandle terrain = m_World.CreateEntity();
    m_World.AddComponentImmediate(terrain, Components::Terrain{});
    Components::WorldTransform transform{};
    transform.Position = WorldPosition{300000.0, 0.0, 300000.0};
    m_World.AddComponentImmediate(terrain, transform);
    const uint64 before = ConformSurfaceRevision(m_World, nullptr, UnboundedConformRun());

    m_World.GetComponentForWrite<Components::WorldTransform>(terrain)->Position.X = 300000.010;
    EXPECT_NE(ConformSurfaceRevision(m_World, nullptr, UnboundedConformRun()), before)
        << "a 10 mm move of a far terrain left the digest of the ground equal";
}

// A conform ray from a run 700 m above a planet's ground meets the planet, so the planet's move is a change of the
// ground under the run. A planet that no ray of the run can reach is not.
TEST_F(SplineRecipeFrameTests, APlanetThatMovesUnderAHighRunChangesTheRunsTerrainSet)
{
    Components::Terrain planet{};
    planet.Domain = Components::TerrainDomain::Spherical;
    planet.PlanetRadius = 2000.0f;
    planet.HeightScale = 0.0f;
    const ECS::EntityHandle entity = m_World.CreateEntity();
    m_World.AddComponentImmediate(entity, planet);
    Components::WorldTransform transform{};
    transform.Position = WorldPosition{0.0, -2700.0, 0.0};
    m_World.AddComponentImmediate(entity, transform);
    const Mathematics::AABB reach{Vector3(-10.0f, 0.0f, -10.0f), Vector3(10.0f, 0.0f, 10.0f)};
    const uint64 before = ConformTerrainSetRevision(m_World, nullptr, reach);
    m_World.GetComponentForWrite<Components::WorldTransform>(entity)->Position.X = 50.0;
    EXPECT_NE(ConformTerrainSetRevision(m_World, nullptr, reach), before) << "the run does not see its planet move";

    m_World.GetComponentForWrite<Components::WorldTransform>(entity)->Position.Y = -5000.0;
    const uint64 away = ConformTerrainSetRevision(m_World, nullptr, reach);
    m_World.GetComponentForWrite<Components::WorldTransform>(entity)->Position.X = 100.0;
    EXPECT_EQ(ConformTerrainSetRevision(m_World, nullptr, reach), away) << "a planet out of reach changed the ground";

    // The same planet with relief as high as the gap: a run can stand on a mountain of it.
    Components::TerrainPlanetRelief relief{};
    relief.Amplitude = 1500.0f;
    m_World.AddComponentImmediate(entity, relief);
    const uint64 underMountains = ConformTerrainSetRevision(m_World, nullptr, reach);
    m_World.GetComponentForWrite<Components::WorldTransform>(entity)->Position.X = 150.0;
    EXPECT_NE(ConformTerrainSetRevision(m_World, nullptr, reach), underMountains)
        << "a run in reach of a planet's mountains does not see it move";
}

// With no terrain the digest of the ground is the planet layer version folded once into 0: the
// fold adds the 64-bit golden ratio, and the shifts of a zero digest add nothing.
TEST_F(SplineRecipeFrameTests, AWorldWithNoTerrainFoldsThePlanetLayerVersionOnce)
{
    // A planet layer write gives the layer a version above 0, so the fold reads a version.
    TerrainECS::TerrainService& terrainService = TerrainECS::TerrainService::Get();
    const std::vector<float32> deltas(4u, 1.0f);
    terrainService.WritePlanetPageLayer(ECS::EntityHandle(7, 1), PageStreaming::BuildPageStoreLevels(1025u, 1025u), 0u,
                                        PageStreaming::PageSampleRect{10u, 10u, 11u, 11u}, deltas);
    const uint64 version = terrainService.PlanetLayerVersion();
    ASSERT_GT(version, 0u) << "fixture must reach the case: a planet layer version above 0";
    EXPECT_EQ(ConformSurfaceRevision(m_World, nullptr, UnboundedConformRun()), version + 0x9E3779B97F4A7C15ull);
}

// Inside the band the frame is the world origin: the built bytes are the 32-bit world build's, and the literal
// is the digest of that build.
TEST_F(SplineRecipeFrameTests, APathInsideTheBandBuildsTheBytesOfTheWorldFrame)
{
    const ECS::EntityHandle path = CreatePath(WorldPosition{16000.37, 2.0, -9000.81}, kYawRadians);
    UpdateUntilBuilt(path);
    ASSERT_EQ(StateOf(path), BuildState::Built);
    const std::vector<const Mesh*> meshes = ChunkMeshesUnder(path);
    ASSERT_FALSE(meshes.empty());
    uint64 digest = Hashing::kFnv1a64OffsetBasis;
    for (const Mesh* mesh : meshes)
    {
        digest = Hashing::Fnv1a64(mesh->Vertices.data(), mesh->Vertices.size() * sizeof(Vertex), digest);
        digest = Hashing::Fnv1a64(mesh->Indices.data(), mesh->Indices.size() * sizeof(mesh->Indices[0]), digest);
    }
    EXPECT_EQ(digest, 9197622541294049550ull) << "digest " << digest;
}

} // namespace
} // namespace GameEngine::SplineRecipes
