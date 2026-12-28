// NavigationSurface: what one surface bakes from (terrain, static collider shapes, mesh renderers
// as their NavigationSource policy admits them), without a physics world, as mesh tiles or grid
// cells; how it reports its bake and its sources; how it is listed and saved.
#include "NavigationSourceCollector.h"
#include "NavigationTestSurfaces.h"

#include "EngineLogCapture.h"

#include "Components/Navigation/NavigationAgent.h"
#include "Components/Navigation/NavigationSource.h"
#include "Components/Navigation/NavigationSurface.h"
#include "PathfindingECS/Navigation.h"
#include "PathfindingECS/NavigationScriptApi.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/NavigationSurfaceRuntime.h"
#include "PathfindingECS/Systems/NavigationWorldHooks.h"

#include "Assets/ModelAsset.h"
#include "Components/Hierarchy.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "Components/Transform.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Pathfinding/DetourNavMap.h"
#include "Pathfinding/GridMap.h"
#include "Pathfinding/NavigationWorld.h"
#include "PhysicsECS/Components/BoxColliderShape.h"
#include "PhysicsECS/Components/CapsuleColliderShape.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "PhysicsECS/Components/SphereColliderShape.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "Scene/SceneIO.h"
#include "TerrainECS/TerrainService.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::PathfindingECS;

namespace
{

namespace TE = GameEngine::TerrainECS;
using Components::NavigationBakePhase;
using Components::NavigationSourcePolicy;
using Components::NavigationSurface;
using Components::NavigationSurfaceMode;

constexpr float32 kDegreesToRadians = 3.14159265358979323846f / 180.0f;

Components::WorldTransform Placed(float32 x, float32 y, float32 z, float32 scaleX = 1.0f, float32 scaleY = 1.0f,
                                  float32 scaleZ = 1.0f)
{
    Components::WorldTransform transform{};
    transform.Basis[0].x = scaleX;
    transform.Basis[1].y = scaleY;
    transform.Basis[2].z = scaleZ;
    transform.Position = Mathematics::WorldPosition{x, y, z};
    transform.Version = 1u; // resolved, as TransformHierarchySystem leaves it
    return transform;
}

// The policy ListBakeSources lists for `entity` as a source of `kind`, or none when it is not listed.
std::optional<NavigationSourcePolicy> PolicyListedFor(const std::vector<Navigation::BakeSource>& sources,
                                                      ECS::Entity& entity, Navigation::BakeSourceKind kind)
{
    for (const Navigation::BakeSource& source : sources)
        if (source.Entity == entity.GetHandle() && source.Kind == kind)
            return source.Policy;
    return std::nullopt;
}

// A level floor of half size `half` metres at y = 0, as a recipe generates a paving chunk.
Mesh MakeFloorQuad(float32 half)
{
    Mesh mesh;
    const Mathematics::Vector2 corners[] = {{-half, -half}, {half, -half}, {half, half}, {-half, half}};
    for (const auto& corner : corners)
    {
        Vertex vertex{};
        vertex.Position[0] = corner.x;
        vertex.Position[2] = corner.y;
        vertex.Normal[1] = 1.0f;
        mesh.Vertices.push_back(vertex);
    }
    mesh.Indices = {0, 2, 1, 0, 3, 2};
    mesh.MinBounds[0] = mesh.MinBounds[2] = -half;
    mesh.MaxBounds[0] = mesh.MaxBounds[2] = half;
    return mesh;
}

class NavigationSurfaceTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        // No PhysicsWorldService: the editor's edit mode has none, and the bake must not need one.
        ASSERT_EQ(PhysicsECS::PhysicsWorldService::TryGet(), nullptr);
        TE::TerrainService::Initialize();
        NavigationService::Initialize();
        world = std::make_unique<ECS::World>();
        RegisterNavigationWorldHooks(*world);
    }

    void TearDown() override
    {
        world.reset();
        ECS::ComponentRegistry::Clear();
        NavigationService::Shutdown();
        TE::TerrainService::Shutdown();
    }

    // A mesh surface over the box of half size `extent` around (0, 0, 0).
    ECS::Entity CreateMeshSurface(float32 extent, float32 cellSize = 0.5f)
    {
        auto entity = world->Create();
        NavigationSurface surface{};
        surface.CellSize = cellSize;
        surface.FitBounds = false;
        surface.Extent = {extent, 50.0f, extent};
        entity.Set(surface);
        world->ProcessCommands();
        return entity;
    }

    // A box collider on a body of `motionType`, `halfX` x `halfY` x `halfZ` metres about (x, y, z).
    ECS::Entity CreateBoxCollider(Physics::MotionType motionType, float32 x, float32 y, float32 z, float32 halfX,
                                  float32 halfY, float32 halfZ)
    {
        auto entity = world->Create();
        Components::PhysicsBody body{};
        body.motionType = motionType;
        entity.Set(body);
        entity.Set(Components::PhysicsCollider{});
        Components::BoxColliderShape box{};
        box.halfExtentsX = halfX;
        box.halfExtentsY = halfY;
        box.halfExtentsZ = halfZ;
        entity.Set(box);
        entity.Set(Components::Transform{});
        entity.Set(Placed(x, y, z));
        world->ProcessCommands();
        return entity;
    }

    // A primitive mesh renderer with no collider: the unit cube (or the primitive `guid`) scaled to
    // `scaleX` x `scaleY` x `scaleZ` metres about (x, y, z).
    ECS::Entity CreateCubeMesh(float32 x, float32 y, float32 z, float32 scaleX, float32 scaleY, float32 scaleZ,
                               GUID guid = Engine::Renderer::PrimitiveGenerator::CubeGuid())
    {
        auto entity = world->Create();
        entity.Set(Engine::Renderer::PrimitiveGenerator::MakePrimitiveMeshRenderer(
            nullptr, guid, Engine::Renderer::PrimitiveGenerator::DefaultMaterialGuid()));
        entity.Set(Components::Transform{});
        entity.Set(Placed(x, y, z, scaleX, scaleY, scaleZ));
        world->ProcessCommands();
        return entity;
    }

    void SetPolicy(ECS::Entity& entity, NavigationSourcePolicy policy)
    {
        entity.Set(Components::NavigationSource{policy});
        world->ProcessCommands();
    }

    // A renderer with no model that draws a 4 m floor registered under `key`, as a recipe chunk or
    // an HLOD proxy draws one; `keepCpuMesh` is the registration's retainCpuMesh.
    ECS::Entity CreateGeneratedFloor(const Rendering::MeshGPUKey& key, bool keepCpuMesh)
    {
        auto entity = world->Create();
        Components::MeshRenderer renderer{};
        renderer.meshGpuHandleId = static_cast<uint64>(meshes.RegisterSubmesh(key, MakeFloorQuad(2.0f), keepCpuMesh));
        entity.Set(renderer);
        entity.Set(Components::Transform{});
        entity.Set(Placed(0.0f, 0.0f, 0.0f));
        world->ProcessCommands();
        return entity;
    }

    // The policy the gather bakes `entity`'s mesh under, or none when it reads no mesh of it.
    std::optional<NavigationSourcePolicy> PolicyGatheredFor(ECS::Entity& entity)
    {
        const NavigationStaticGeometry geometry =
            GatherNavigationStaticGeometry(*world, &meshes, Mathematics::WorldPosition{});
        std::vector<Navigation::BakeSource> sources;
        for (const auto& item : geometry.Items)
            sources.push_back(item.Source);
        return PolicyListedFor(sources, entity, Navigation::BakeSourceKind::Mesh);
    }

    void SetParent(ECS::Entity& child, ECS::Entity& parent)
    {
        child.Set(Components::Parent{parent.GetHandle()});
        world->ProcessCommands();
    }

    void Rebake(ECS::Entity& surface)
    {
        ASSERT_TRUE(Navigation::RequestBake(*world, surface.GetHandle()));
        BakeAll();
        ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(SurfaceOf(surface));
    }

    // A flat terrain `size` metres square centred on the origin whose heights come from
    // `heightAt(x)` along X (world metres in, metres out), scaled by `heightScale`.
    template <typename HeightAt>
    ECS::Entity CreateTerrain(float32 size, float32 heightScale, uint32 samples, HeightAt heightAt)
    {
        Terrain::TerrainConfig config{};
        config.HeightmapWidth = config.HeightmapHeight = samples;
        config.WorldSizeX = config.WorldSizeZ = size;
        config.HeightScale = heightScale;
        config.LODLevels = 2;
        const auto handle = TE::TerrainService::Get().CreateTerrain(config);
        auto* data = TE::TerrainService::Get().GetTerrainData(handle);
        EXPECT_NE(data, nullptr);
        for (uint32 z = 0; z < samples; ++z)
            for (uint32 x = 0; x < samples; ++x)
            {
                const float32 worldX = -0.5f * size + size * static_cast<float32>(x) / static_cast<float32>(samples - 1);
                data->Heightfield.SetSample(x, z, heightAt(worldX) / heightScale);
            }
        data->MarkFullDirty();
        TE::TerrainService::Get().RebuildQuadtree(handle);

        auto entity = world->Create();
        Components::Terrain terrain{};
        terrain.SizeX = terrain.SizeZ = size;
        terrain.HeightScale = heightScale;
        terrain.BaseSource = Components::TerrainBaseSource::Flat;
        terrain.TerrainDataHandle = handle.Index;
        terrain.TerrainDataGeneration = handle.Generation;
        entity.Set(terrain);
        entity.Set(Components::Transform{});
        entity.Set(Placed(0.0f, 0.0f, 0.0f));
        world->ProcessCommands();
        return entity;
    }

    // Updates NavigationSurfaceSystem until no surface is baking or waiting, at most `updates` times.
    void BakeAll(uint32 updates = 16)
    {
        NavigationSurfaceSystem system;
        for (uint32 i = 0; i < updates; ++i)
        {
            system.Update(*world, 1.0f / 60.0f);
            world->ProcessCommands();
            bool busy = false;
            world->Query<ECS::Read<NavigationSurface>>().Each([&](const NavigationSurface& surface) {
                busy = busy || surface.BakePhase == NavigationBakePhase::Baking ||
                       surface.BakePhase == NavigationBakePhase::Waiting;
            });
            if (!busy)
                return;
        }
    }

    Pathfinding::PathStatus FindPath(ECS::Entity& surfaceEntity, float32 fromX, float32 fromY, float32 fromZ,
                                     float32 toX, float32 toY, float32 toZ, float32* outEndY = nullptr,
                                     std::vector<Mathematics::WorldPosition>* outCorners = nullptr)
    {
        auto& navigation = NavigationService::Get();
        Pathfinding::PathRequest request;
        request.Start.X = fromX;
        request.Start.Y = fromY;
        request.Start.Z = fromZ;
        request.End.X = toX;
        request.End.Y = toY;
        request.End.Z = toZ;
        request.AgentRadius = 0.5f;
        request.AgentHeight = 1.8f;
        Pathfinding::PathHandle path;
        const auto status = navigation.FindPath(Testing::SurfaceMap(*world, surfaceEntity), request, path);
        if (outEndY && path.IsValid())
        {
            const uint32 count = navigation.GetPathBuffer().GetPointCount(path);
            if (count > 0)
                *outEndY = static_cast<float32>(navigation.GetPathBuffer().GetPoint(path, count - 1).Y);
        }
        if (outCorners && path.IsValid())
            for (uint32 i = 0; i < navigation.GetPathBuffer().GetPointCount(path); ++i)
                outCorners->push_back(navigation.GetPathBuffer().GetPoint(path, i));
        if (path.IsValid())
            navigation.GetPathBuffer().FreePath(path);
        return status;
    }

    const NavigationSurface& SurfaceOf(ECS::Entity& entity) { return *entity.Get<NavigationSurface>(); }

    // Metres along the path's corners.
    static float32 PathLength(const std::vector<Mathematics::WorldPosition>& corners)
    {
        float32 length = 0.0f;
        for (size_t i = 1; i < corners.size(); ++i)
            length += static_cast<float32>(std::hypot(corners[i].X - corners[i - 1].X, corners[i].Y - corners[i - 1].Y,
                                 corners[i].Z - corners[i - 1].Z));
        return length;
    }

    std::unique_ptr<ECS::World> world;
    // No device: a registration keeps its CPU copy and uploads nothing.
    Rendering::MeshGPURegistry meshes;
};

} // namespace

// The editor's edit mode has no physics world, and neither does a test: the bake reads the
// collider shapes themselves.
TEST_F(NavigationSurfaceTest, BakeWithoutAPhysicsWorldReachesBaked)
{
    CreateBoxCollider(Physics::MotionType::Static, 0.0f, -0.5f, 0.0f, 20.0f, 0.5f, 20.0f);
    auto surface = CreateMeshSurface(16.0f);

    BakeAll();

    EXPECT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(SurfaceOf(surface));
    EXPECT_GT(SurfaceOf(surface).BakedWalkable, 0u);
    EXPECT_EQ(FindPath(surface, -12.0f, 0.0f, -12.0f, 12.0f, 0.0f, 12.0f), Pathfinding::PathStatus::Complete);
}

// A moving body is not part of the surface: only Static bodies' colliders are baked.
TEST_F(NavigationSurfaceTest, DynamicAndKinematicCollidersAreNotBaked)
{
    CreateBoxCollider(Physics::MotionType::Dynamic, 0.0f, -0.5f, 0.0f, 20.0f, 0.5f, 20.0f);
    CreateBoxCollider(Physics::MotionType::Kinematic, 0.0f, -0.5f, 0.0f, 20.0f, 0.5f, 20.0f);
    auto surface = CreateMeshSurface(16.0f);

    BakeAll();

    EXPECT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Failed);
    EXPECT_EQ(SurfaceOf(surface).BakeFailure, Components::NavigationBakeFailure::NoGeometry);
}

// The terrain is read from its CPU heightfield, the array physics builds its collider from.
TEST_F(NavigationSurfaceTest, TerrainIsBakedFromItsHeightfield)
{
    CreateTerrain(64.0f, 16.0f, 65, [](float32) { return 6.0f; });
    auto entity = world->Create();
    entity.Set(NavigationSurface{}); // fitted to the terrain
    world->ProcessCommands();

    BakeAll();

    ASSERT_EQ(SurfaceOf(entity).BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(SurfaceOf(entity));
    float32 endY = 0.0f;
    EXPECT_EQ(FindPath(entity, -28.0f, 6.0f, -28.0f, 28.0f, 6.0f, 28.0f, &endY), Pathfinding::PathStatus::Complete);
    EXPECT_NEAR(endY, 6.0f, 0.3f);
}

// A grid baked on a terrain stores each cell's height as an offset from the grid origin's height, on the
// terrain and on a 0.5 m box that stands on it.
TEST_F(NavigationSurfaceTest, AGridOnATerrainStoresEachCellsHeightAboveItsOrigin)
{
    CreateTerrain(64.0f, 16.0f, 65, [](float32) { return 6.0f; });
    CreateCubeMesh(0.0f, 6.25f, 0.0f, 4.0f, 0.5f, 4.0f);
    auto entity = world->Create();
    NavigationSurface surface{}; // fitted to the terrain
    surface.Mode = NavigationSurfaceMode::Grid;
    surface.CellSize = 1.0f;
    entity.Set(surface);
    world->ProcessCommands();

    BakeAll();

    ASSERT_EQ(SurfaceOf(entity).BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(SurfaceOf(entity));
    const auto* grid = ResolveNavigationSurfaceGrid(*world, SurfaceOf(entity));
    ASSERT_NE(grid, nullptr);
    const float64 originY = grid->GetSettings().Origin.Y;
    ASSERT_GT(std::abs(originY), 1.0) << "the grid's origin height must not be zero for this test";
    EXPECT_NEAR(originY + grid->GetCellLocalHeight(10, 10), 6.0, 0.01);

    uint32 boxCellX = 0, boxCellZ = 0;
    ASSERT_TRUE(grid->LocalToCell(grid->GetSettings().ToLocal({0.0, 6.5, 0.0}), boxCellX, boxCellZ));
    EXPECT_FALSE(grid->IsCellBlocked(boxCellX, boxCellZ));
    EXPECT_NEAR(originY + grid->GetCellLocalHeight(boxCellX, boxCellZ), 6.5, 0.01) << "the box's top";
}

// A fitted surface spans the heights the terrain holds, not its nominal band above the
// transform, and a valley below the transform is walkable.
TEST_F(NavigationSurfaceTest, AValleyBelowTheTerrainsTransformIsBaked)
{
    CreateTerrain(64.0f, 16.0f, 65, [](float32 x) { return -6.0f * std::max(0.0f, 1.0f - std::abs(x) / 20.0f); });
    auto entity = world->Create();
    entity.Set(NavigationSurface{}); // fitted to the terrain
    world->ProcessCommands();

    Mathematics::WorldPosition min, max;
    ASSERT_TRUE(Navigation::SurfaceBounds(*world, entity.GetHandle(), min, max));
    EXPECT_NEAR(min.Y, -6.0, 0.01);
    EXPECT_NEAR(max.Y, 0.0, 0.01);

    BakeAll();

    ASSERT_EQ(SurfaceOf(entity).BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(SurfaceOf(entity));
    float32 endY = 0.0f;
    EXPECT_EQ(FindPath(entity, -28.0f, 0.0f, -28.0f, 0.0f, -6.0f, 0.0f, &endY), Pathfinding::PathStatus::Complete);
    EXPECT_NEAR(endY, -6.0f, 0.3f);
    EXPECT_EQ(FindPath(entity, -28.0f, 0.0f, 0.0f, 28.0f, 0.0f, 0.0f, &endY), Pathfinding::PathStatus::Complete);
    EXPECT_NEAR(endY, 0.0f, 0.3f);
}

// A terrain whose heightfield has not been built holds the bake, and the notice says so.
TEST_F(NavigationSurfaceTest, TerrainWithoutItsHeightfieldWaits)
{
    auto terrain = world->Create();
    Components::Terrain component{};
    component.SizeX = component.SizeZ = 64.0f;
    terrain.Set(component);
    terrain.Set(Components::Transform{});
    terrain.Set(Placed(0.0f, 0.0f, 0.0f));
    world->ProcessCommands();
    auto surface = CreateMeshSurface(16.0f);

    BakeAll(2);

    EXPECT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Waiting);
    EXPECT_EQ(Navigation::FormatBakeStatus(SurfaceOf(surface)), "Waiting for: the terrain's heightfield to be built");
}

// A surface on a planet is refused even with geometry inside its bounds, and a surface on a planar
// terrain in the same world still bakes.
TEST_F(NavigationSurfaceTest, ASurfaceOnAPlanetIsRefusedAndAPlanarTerrainStillBakes)
{
    auto planet = world->Create();
    Components::Terrain component{};
    component.Domain = Components::TerrainDomain::Spherical;
    component.PlanetRadius = 2000.0f;
    component.HeightScale = 20.0f;
    planet.Set(component);
    planet.Set(Components::Transform{});
    planet.Set(Placed(0.0f, 0.0f, 0.0f));
    CreateTerrain(64.0f, 16.0f, 65, [](float32) { return 6.0f; });
    CreateCubeMesh(0.0f, 2000.0f, 0.0f, 4.0f, 1.0f, 4.0f);
    auto onPlanet = CreateMeshSurface(16.0f);
    onPlanet.Set(Components::Transform{});
    onPlanet.Set(Placed(0.0f, 2000.0f, 0.0f));
    auto onPlanar = world->Create();
    onPlanar.Set(NavigationSurface{}); // fitted to the planar terrain
    world->ProcessCommands();

    BakeAll();

    EXPECT_EQ(SurfaceOf(onPlanet).BakePhase, NavigationBakePhase::Failed);
    EXPECT_EQ(Navigation::FormatBakeStatus(SurfaceOf(onPlanet)),
              "Failed: navigation is not supported on a planet. Move this surface onto a flat terrain, or "
              "remove it.");
    EXPECT_EQ(SurfaceOf(onPlanar).BakePhase, NavigationBakePhase::Baked)
        << Navigation::FormatBakeStatus(SurfaceOf(onPlanar));
}

// In a world with a planet, a surface 6 km from its center bakes the mesh inside it, and with nothing
// inside it fails for want of geometry. On P-2 (radius 2000 m, relief amplitude 50 m: ground up to
// 2075 m) a surface whose bounds reach down to 2060 m is refused, and one whose bounds stop at 2100 m bakes.
TEST_F(NavigationSurfaceTest, ASurfaceOffAPlanetBakesItsGeometryAndOneThatReachesThePlanetIsRefused)
{
    auto planet = world->Create();
    Components::Terrain component{};
    component.Domain = Components::TerrainDomain::Spherical;
    component.PlanetRadius = 2000.0f;
    component.HeightScale = 20.0f;
    planet.Set(component);
    planet.Set(Components::TerrainPlanetRelief{50.0f, 6.0f, 4u});
    planet.Set(Components::Transform{});
    planet.Set(Placed(0.0f, 0.0f, 0.0f));
    CreateCubeMesh(-6000.0f, 0.0f, 0.0f, 4.0f, 1.0f, 4.0f);
    CreateCubeMesh(0.0f, 2110.0f, 0.0f, 4.0f, 1.0f, 4.0f);
    CreateCubeMesh(0.0f, 2150.0f, 50.0f, 4.0f, 1.0f, 4.0f);
    auto station = CreateMeshSurface(16.0f);
    station.Set(Components::Transform{});
    station.Set(Placed(-6000.0f, 0.0f, 0.0f));
    auto empty = CreateMeshSurface(16.0f);
    empty.Set(Components::Transform{});
    empty.Set(Placed(0.0f, 0.0f, 6000.0f));
    auto reaching = CreateMeshSurface(16.0f); // extent 50 m on Y: its bounds reach down to 2060 m
    reaching.Set(Components::Transform{});
    reaching.Set(Placed(0.0f, 2110.0f, 0.0f));
    auto above = CreateMeshSurface(16.0f); // its bounds stop at 2100 m
    above.Set(Components::Transform{});
    above.Set(Placed(0.0f, 2150.0f, 50.0f));
    world->ProcessCommands();

    BakeAll();

    EXPECT_EQ(SurfaceOf(station).BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(SurfaceOf(station));
    EXPECT_EQ(SurfaceOf(empty).BakePhase, NavigationBakePhase::Failed);
    EXPECT_EQ(SurfaceOf(empty).BakeFailure, Components::NavigationBakeFailure::NoGeometry);
    EXPECT_EQ(SurfaceOf(reaching).BakePhase, NavigationBakePhase::Failed);
    EXPECT_EQ(SurfaceOf(reaching).BakeFailure, Components::NavigationBakeFailure::SphericalTerrain);
    EXPECT_EQ(SurfaceOf(above).BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(SurfaceOf(above));
}

// The same P-2 planet with its entity at (8192, 0, -4096): the relief test measures from the entity, so a surface
// whose bounds reach down to 2060 m over the planet's ground is refused and one that stops at 2100 m bakes.
TEST_F(NavigationSurfaceTest, ASurfaceThatReachesAPlanetAwayFromTheOriginIsRefused)
{
    constexpr float32 kX = 8192.0f;
    constexpr float32 kZ = -4096.0f;
    auto planet = world->Create();
    Components::Terrain component{};
    component.Domain = Components::TerrainDomain::Spherical;
    component.PlanetRadius = 2000.0f;
    component.HeightScale = 20.0f;
    planet.Set(component);
    planet.Set(Components::TerrainPlanetRelief{50.0f, 6.0f, 4u});
    planet.Set(Components::Transform{});
    planet.Set(Placed(kX, 0.0f, kZ));
    CreateCubeMesh(kX, 2110.0f, kZ, 4.0f, 1.0f, 4.0f);
    CreateCubeMesh(kX, 2150.0f, kZ + 50.0f, 4.0f, 1.0f, 4.0f);
    auto reaching = CreateMeshSurface(16.0f); // extent 50 m on Y: its bounds reach down to 2060 m
    reaching.Set(Components::Transform{});
    reaching.Set(Placed(kX, 2110.0f, kZ));
    auto above = CreateMeshSurface(16.0f); // its bounds stop at 2100 m
    above.Set(Components::Transform{});
    above.Set(Placed(kX, 2150.0f, kZ + 50.0f));
    world->ProcessCommands();

    BakeAll();

    EXPECT_EQ(SurfaceOf(reaching).BakePhase, NavigationBakePhase::Failed) << Navigation::FormatBakeStatus(SurfaceOf(reaching));
    EXPECT_EQ(SurfaceOf(reaching).BakeFailure, Components::NavigationBakeFailure::SphericalTerrain);
    EXPECT_EQ(SurfaceOf(above).BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(SurfaceOf(above));
}

// A trigger volume is not ground: a static trigger collider is left out of the bake.
TEST_F(NavigationSurfaceTest, TriggerCollidersAreNotBaked)
{
    auto trigger = CreateBoxCollider(Physics::MotionType::Static, 0.0f, -0.5f, 0.0f, 20.0f, 0.5f, 20.0f);
    world->GetComponentForWrite<Components::PhysicsCollider>(trigger.GetHandle())->isTrigger = true;
    world->ProcessCommands();
    auto surface = CreateMeshSurface(16.0f);

    BakeAll();

    EXPECT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Failed);
    EXPECT_EQ(SurfaceOf(surface).BakeFailure, Components::NavigationBakeFailure::NoGeometry);
}

// A bake with a new cell size replaces the mesh's Detour data: the surface's crowd is shut down
// instead of keeping a pointer into freed memory, and its next start steers on the new data.
TEST_F(NavigationSurfaceTest, RebakeWithANewCellSizeMovesTheCrowdToTheNewMesh)
{
    CreateBoxCollider(Physics::MotionType::Static, 0.0f, -0.5f, 0.0f, 20.0f, 0.5f, 20.0f);
    auto surface = CreateMeshSurface(16.0f);
    BakeAll();
    const Pathfinding::NavMapHandle map = ResolveNavigationSurfaceMap(*world, SurfaceOf(surface));
    const auto* crowd = NavigationService::Get().StartCrowd(map, 1);
    ASSERT_NE(crowd, nullptr);
    const uint32 firstStart = crowd->GetGeneration();

    world->GetComponentForWrite<NavigationSurface>(surface.GetHandle())->CellSize = 0.25f;
    ASSERT_TRUE(Navigation::RequestBake(*world, surface.GetHandle()));
    BakeAll(64);

    ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(SurfaceOf(surface));
    const auto* mesh = ResolveNavigationSurfaceMesh(*world, SurfaceOf(surface));
    ASSERT_NE(mesh, nullptr);
    EXPECT_EQ(mesh->GetSettings().CellSize, 0.25f);
    ASSERT_TRUE(ResolveNavigationSurfaceMap(*world, SurfaceOf(surface)) == map);
    EXPECT_EQ(NavigationService::Get().GetCrowd(map), nullptr) << "the crowd still steers on the old mesh";
    crowd = NavigationService::Get().StartCrowd(map, 1);
    ASSERT_NE(crowd, nullptr);
    EXPECT_NE(crowd->GetGeneration(), firstStart);
}

// A game sizing its own progress bar before a bake reads the count the bake makes, in both modes.
TEST_F(NavigationSurfaceTest, BakeUnitCountIsWhatTheBakeMakes)
{
    CreateBoxCollider(Physics::MotionType::Static, 0.0f, -0.5f, 0.0f, 40.0f, 0.5f, 40.0f);
    auto entity = world->Create();
    NavigationSurface authored{};
    authored.FitBounds = false;
    authored.Extent = {37.0f, 5.0f, 23.0f}; // 74 x 46 m: 3 x 2 mesh tiles, 74 x 46 grid cells
    entity.Set(authored);
    world->ProcessCommands();

    for (const auto& [mode, cellSize] : {std::pair{NavigationSurfaceMode::Mesh, 0.5f}, std::pair{NavigationSurfaceMode::Grid, 1.0f}})
    {
        auto* surface = world->GetComponentForWrite<NavigationSurface>(entity.GetHandle());
        surface->Mode = mode;
        surface->CellSize = cellSize;
        ASSERT_TRUE(Navigation::RequestBake(*world, entity.GetHandle()));
        BakeAll(64);
        ASSERT_EQ(SurfaceOf(entity).BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(SurfaceOf(entity));

        Mathematics::WorldPosition min, max;
        ASSERT_TRUE(Navigation::SurfaceBounds(*world, entity.GetHandle(), min, max));
        EXPECT_EQ(Navigation::BakeUnitCount(SurfaceOf(entity), min, max), SurfaceOf(entity).BakeTotal)
            << (mode == NavigationSurfaceMode::Grid ? "grid" : "mesh");
    }
}

// SurfaceBounds gives a surface's corners where they are: 300 km out a 32-bit corner is up to 15.6 mm off.
TEST_F(NavigationSurfaceTest, SurfaceBoundsKeepsTheCornersOfASurface300KilometersOut)
{
    constexpr float64 kFar = 300000.01;
    constexpr float64 kMicrometer = 1.0e-6;
    auto entity = world->Create();
    NavigationSurface authored{};
    authored.FitBounds = false;
    authored.Center = {1.0f, 2.0f, 3.0f};
    authored.Extent = {48.0f, 5.0f, 16.0f};
    entity.Set(authored);
    entity.Set(Components::Transform{});
    Components::WorldTransform placed{};
    placed.Position = Mathematics::WorldPosition{kFar, 0.0, -kFar};
    placed.Version = 1u;
    entity.Set(placed);
    world->ProcessCommands();

    Mathematics::WorldPosition min, max;
    ASSERT_TRUE(Navigation::SurfaceBounds(*world, entity.GetHandle(), min, max));
    EXPECT_NEAR(min.X, kFar + 1.0 - 48.0, kMicrometer);
    EXPECT_NEAR(max.X, kFar + 1.0 + 48.0, kMicrometer);
    EXPECT_NEAR(min.Y, -3.0, kMicrometer);
    EXPECT_NEAR(max.Y, 7.0, kMicrometer);
    EXPECT_NEAR(min.Z, -kFar + 3.0 - 16.0, kMicrometer);
    EXPECT_NEAR(max.Z, -kFar + 3.0 + 16.0, kMicrometer);
}

// A primitive has no model asset behind it; the bake generates its mesh from its GUID.
TEST_F(NavigationSurfaceTest, PrimitiveMeshRendererIsBaked)
{
    auto slab = world->Create();
    slab.Set(Engine::Renderer::PrimitiveGenerator::MakePrimitiveMeshRenderer(
        nullptr, Engine::Renderer::PrimitiveGenerator::CubeGuid(),
        Engine::Renderer::PrimitiveGenerator::DefaultMaterialGuid()));
    slab.Set(Components::Transform{});
    // The unit cube scaled to a 40 x 1 x 40 m slab whose top is at y = 2.
    slab.Set(Placed(0.0f, 1.5f, 0.0f, 40.0f, 1.0f, 40.0f));
    world->ProcessCommands();
    auto surface = CreateMeshSurface(16.0f);

    BakeAll();

    ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(SurfaceOf(surface));
    float32 endY = 0.0f;
    EXPECT_EQ(FindPath(surface, -12.0f, 2.0f, -12.0f, 12.0f, 2.0f, 12.0f, &endY), Pathfinding::PathStatus::Complete);
    EXPECT_NEAR(endY, 2.0f, 0.3f);
}

// A flower card with no collider standing across a walled corridor blocks it while the bake reads
// its mesh. Excluded, it leaves the bake as it was without it: wherever it stands and whatever it
// shows.
TEST_F(NavigationSurfaceTest, ExcludedDecorationDoesNotChangeTheBake)
{
    Testing::CreateGroundPlane(*world);
    // A 4 m wide corridor along X between two 3 m walls that run past the surface's ends.
    CreateBoxCollider(Physics::MotionType::Static, 0.0f, 1.5f, -2.5f, 20.0f, 1.5f, 0.5f);
    CreateBoxCollider(Physics::MotionType::Static, 0.0f, 1.5f, 2.5f, 20.0f, 1.5f, 0.5f);
    auto surface = CreateMeshSurface(16.0f);
    BakeAll();
    ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(SurfaceOf(surface));
    const uint32 polygonsWithout = SurfaceOf(surface).BakedWalkable;
    ASSERT_EQ(FindPath(surface, -10.0f, 0.0f, 0.0f, 10.0f, 0.0f, 0.0f), Pathfinding::PathStatus::Complete);

    // A card 1 m tall and 0.2 m thick across the corridor's whole width.
    auto card = CreateCubeMesh(0.0f, 0.5f, 0.0f, 0.2f, 1.0f, 4.0f);
    Rebake(surface);
    ASSERT_NE(FindPath(surface, -10.0f, 0.0f, 0.0f, 10.0f, 0.0f, 0.0f), Pathfinding::PathStatus::Complete)
        << "the card must block the corridor while it is baked, or the exclusion below proves nothing";

    SetPolicy(card, NavigationSourcePolicy::Exclude);
    Rebake(surface);
    EXPECT_EQ(SurfaceOf(surface).BakedWalkable, polygonsWithout);
    EXPECT_EQ(FindPath(surface, -10.0f, 0.0f, 0.0f, 10.0f, 0.0f, 0.0f), Pathfinding::PathStatus::Complete);

    // Moved along the corridor and shown as a sphere instead.
    card.Set(Placed(4.0f, 0.5f, 0.0f, 1.0f, 1.0f, 4.0f));
    card.Set(Engine::Renderer::PrimitiveGenerator::MakePrimitiveMeshRenderer(
        nullptr, Engine::Renderer::PrimitiveGenerator::SphereGuid(),
        Engine::Renderer::PrimitiveGenerator::DefaultMaterialGuid()));
    world->ProcessCommands();
    Rebake(surface);
    EXPECT_EQ(SurfaceOf(surface).BakedWalkable, polygonsWithout);
    EXPECT_EQ(FindPath(surface, -10.0f, 0.0f, 0.0f, 10.0f, 0.0f, 0.0f), Pathfinding::PathStatus::Complete);
}

// A tree excluded on its root: the crown child inherits the exclusion, so agents walk under it,
// while the trunk's Static collider keeps its own rule and stays an obstacle.
TEST_F(NavigationSurfaceTest, ExcludedTreeKeepsItsTrunkColliderAndFreesTheGroundUnderItsCrown)
{
    Testing::CreateGroundPlane(*world);
    // The trunk: a 0.6 m square, 4 m tall Static box collider, and its excluded mesh.
    auto tree = CreateBoxCollider(Physics::MotionType::Static, 0.0f, 2.0f, 0.0f, 0.3f, 2.0f, 0.3f);
    tree.Set(Engine::Renderer::PrimitiveGenerator::MakePrimitiveMeshRenderer(
        nullptr, Engine::Renderer::PrimitiveGenerator::CubeGuid(),
        Engine::Renderer::PrimitiveGenerator::DefaultMaterialGuid()));
    SetPolicy(tree, NavigationSourcePolicy::Exclude);
    // The crown: 6 m across from 1.2 m to 2.2 m up, lower than Agent Height (1.8 m) above the ground.
    auto crown = CreateCubeMesh(0.0f, 1.7f, 0.0f, 6.0f, 1.0f, 6.0f);
    SetParent(crown, tree);
    auto surface = CreateMeshSurface(16.0f);

    BakeAll();

    ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(SurfaceOf(surface));
    std::vector<Mathematics::WorldPosition> underCrown;
    EXPECT_EQ(FindPath(surface, -10.0f, 0.0f, -10.0f, 2.0f, 0.0f, 2.0f, nullptr, &underCrown),
              Pathfinding::PathStatus::Complete);
    ASSERT_FALSE(underCrown.empty());
    EXPECT_NEAR(underCrown.back().X, 2.0f, 0.3f);
    EXPECT_NEAR(underCrown.back().Y, 0.0f, 0.3f);
    EXPECT_NEAR(underCrown.back().Z, 2.0f, 0.3f);

    // Straight past the trunk is 3 m; the path bends around it.
    std::vector<Mathematics::WorldPosition> pastTrunk;
    ASSERT_EQ(FindPath(surface, -1.5f, 0.0f, 0.0f, 1.5f, 0.0f, 0.0f, nullptr, &pastTrunk), Pathfinding::PathStatus::Complete);
    EXPECT_GT(PathLength(pastTrunk), 3.2f);
}

// A platform a ruin's root excludes with the rest of its dressing: the platform authors Include, so
// it is walkable ground, and the excluded rubble over it does not take the space under it away.
TEST_F(NavigationSurfaceTest, IncludedPlatformUnderAnExcludedRootIsWalkable)
{
    auto ruin = world->Create();
    ruin.Set(Components::Transform{});
    ruin.Set(Placed(0.0f, 0.0f, 0.0f));
    SetPolicy(ruin, NavigationSourcePolicy::Exclude);
    // The platform is the only ground: a 40 x 1 x 40 m slab whose top is at y = 2.
    auto platform = CreateCubeMesh(0.0f, 1.5f, 0.0f, 40.0f, 1.0f, 40.0f);
    SetParent(platform, ruin);
    SetPolicy(platform, NavigationSourcePolicy::Include);
    // Rubble 0.5 m above the platform's top: it would leave no headroom under it.
    auto rubble = CreateCubeMesh(0.0f, 3.0f, 0.0f, 4.0f, 1.0f, 4.0f);
    SetParent(rubble, ruin);
    auto surface = CreateMeshSurface(16.0f);

    BakeAll();

    ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(SurfaceOf(surface));
    std::vector<Mathematics::WorldPosition> corners;
    EXPECT_EQ(FindPath(surface, -12.0f, 2.0f, -12.0f, 0.0f, 2.0f, 0.0f, nullptr, &corners),
              Pathfinding::PathStatus::Complete);
    ASSERT_FALSE(corners.empty());
    EXPECT_NEAR(corners.back().X, 0.0f, 0.3f);
    EXPECT_NEAR(corners.back().Y, 2.0f, 0.3f);
    EXPECT_NEAR(corners.back().Z, 0.0f, 0.3f);
}

// The sources list names every entity the bake reads inside the bounds, its kind and the policy
// that admitted it; an excluded mesh and a source outside the bounds are not listed.
TEST_F(NavigationSurfaceTest, BakeSourcesNameEachSourceAndThePolicyThatAdmittedIt)
{
    auto ground = Testing::CreateGroundPlane(*world);
    auto rock = CreateCubeMesh(2.0f, 0.5f, 2.0f, 1.0f, 1.0f, 1.0f);
    // A moving platform Auto leaves out and Include brings in.
    auto lift = CreateCubeMesh(-4.0f, 0.5f, 0.0f, 2.0f, 1.0f, 2.0f);
    Components::PhysicsBody kinematic{};
    kinematic.motionType = Physics::MotionType::Kinematic;
    lift.Set(kinematic);
    SetPolicy(lift, NavigationSourcePolicy::Include);
    auto flowers = CreateCubeMesh(0.0f, 0.5f, -3.0f, 1.0f, 1.0f, 1.0f);
    SetPolicy(flowers, NavigationSourcePolicy::Exclude);
    // A wall with its own mesh: one collider source and one mesh source.
    auto wall = CreateBoxCollider(Physics::MotionType::Static, 5.0f, 1.0f, 0.0f, 0.5f, 1.0f, 3.0f);
    wall.Set(Engine::Renderer::PrimitiveGenerator::MakePrimitiveMeshRenderer(
        nullptr, Engine::Renderer::PrimitiveGenerator::CubeGuid(),
        Engine::Renderer::PrimitiveGenerator::DefaultMaterialGuid()));
    world->ProcessCommands();
    CreateCubeMesh(100.0f, 0.5f, 100.0f, 1.0f, 1.0f, 1.0f);
    auto surface = CreateMeshSurface(16.0f);

    std::vector<Navigation::BakeSource> sources;
    ASSERT_TRUE(Navigation::ListBakeSources(*world, surface.GetHandle(), sources));

    using Navigation::BakeSourceKind;
    EXPECT_EQ(sources.size(), 5u);
    EXPECT_EQ(PolicyListedFor(sources, ground, BakeSourceKind::Collider), NavigationSourcePolicy::Auto);
    EXPECT_EQ(PolicyListedFor(sources, rock, BakeSourceKind::Mesh), NavigationSourcePolicy::Auto);
    EXPECT_EQ(PolicyListedFor(sources, lift, BakeSourceKind::Mesh), NavigationSourcePolicy::Include);
    EXPECT_EQ(PolicyListedFor(sources, flowers, BakeSourceKind::Mesh), std::nullopt);
    EXPECT_EQ(PolicyListedFor(sources, wall, BakeSourceKind::Collider), NavigationSourcePolicy::Auto);
    EXPECT_EQ(PolicyListedFor(sources, wall, BakeSourceKind::Mesh), NavigationSourcePolicy::Auto);
    EXPECT_FALSE(Navigation::ListBakeSources(*world, rock.GetHandle(), sources));
    EXPECT_TRUE(sources.empty());
}

// Under Auto a mesh moves with any parent that moves on its own, so it is not baked: the lid of a
// crate on a Dynamic body and the arm of a character with a navigation agent stay out, while the
// pebble under a rock that does not move is baked.
TEST_F(NavigationSurfaceTest, AutoLeavesOutAMeshWhoseParentMoves)
{
    Testing::CreateGroundPlane(*world);
    auto crate = CreateCubeMesh(3.0f, 0.5f, 0.0f, 1.0f, 1.0f, 1.0f);
    Components::PhysicsBody dynamic{};
    dynamic.motionType = Physics::MotionType::Dynamic;
    crate.Set(dynamic);
    auto lid = CreateCubeMesh(3.0f, 1.05f, 0.0f, 1.0f, 0.1f, 1.0f);
    SetParent(lid, crate);
    auto character = CreateCubeMesh(-3.0f, 0.9f, 0.0f, 0.5f, 1.8f, 0.5f);
    character.Set(Components::NavigationAgent{});
    auto arm = CreateCubeMesh(-2.6f, 1.2f, 0.0f, 0.6f, 0.15f, 0.15f);
    SetParent(arm, character);
    auto rock = CreateCubeMesh(0.0f, 0.5f, 3.0f, 1.0f, 1.0f, 1.0f);
    auto pebble = CreateCubeMesh(0.0f, 1.1f, 3.0f, 0.2f, 0.2f, 0.2f);
    SetParent(pebble, rock);
    world->ProcessCommands();
    auto surface = CreateMeshSurface(16.0f);

    std::vector<Navigation::BakeSource> sources;
    ASSERT_TRUE(Navigation::ListBakeSources(*world, surface.GetHandle(), sources));

    using Navigation::BakeSourceKind;
    EXPECT_EQ(PolicyListedFor(sources, crate, BakeSourceKind::Mesh), std::nullopt);
    EXPECT_EQ(PolicyListedFor(sources, lid, BakeSourceKind::Mesh), std::nullopt);
    EXPECT_EQ(PolicyListedFor(sources, character, BakeSourceKind::Mesh), std::nullopt);
    EXPECT_EQ(PolicyListedFor(sources, arm, BakeSourceKind::Mesh), std::nullopt);
    EXPECT_EQ(PolicyListedFor(sources, rock, BakeSourceKind::Mesh), NavigationSourcePolicy::Auto);
    EXPECT_EQ(PolicyListedFor(sources, pebble, BakeSourceKind::Mesh), NavigationSourcePolicy::Auto);
}

// Include on a kinematic deck bakes the deck and the railing that inherits it where they stand. The
// crew (navigation agents) and a loose barrel (a Dynamic body) under it move on their own and stay
// out; a barrel that sets Include itself is baked.
TEST_F(NavigationSurfaceTest, InheritedIncludeLeavesOutAChildThatMovesOnItsOwn)
{
    auto deck = CreateCubeMesh(0.0f, 0.5f, 0.0f, 8.0f, 1.0f, 4.0f);
    Components::PhysicsBody kinematic{};
    kinematic.motionType = Physics::MotionType::Kinematic;
    deck.Set(kinematic);
    SetPolicy(deck, NavigationSourcePolicy::Include);
    auto railing = CreateCubeMesh(0.0f, 1.5f, 1.9f, 8.0f, 1.0f, 0.1f);
    SetParent(railing, deck);
    auto crew = CreateCubeMesh(-2.0f, 1.9f, 0.0f, 0.5f, 1.8f, 0.5f);
    crew.Set(Components::NavigationAgent{});
    SetParent(crew, deck);
    Components::PhysicsBody dynamic{};
    dynamic.motionType = Physics::MotionType::Dynamic;
    auto looseBarrel = CreateCubeMesh(2.0f, 1.5f, 0.0f, 0.6f, 1.0f, 0.6f);
    looseBarrel.Set(dynamic);
    SetParent(looseBarrel, deck);
    auto includedBarrel = CreateCubeMesh(3.0f, 1.5f, 0.0f, 0.6f, 1.0f, 0.6f);
    includedBarrel.Set(dynamic);
    SetParent(includedBarrel, deck);
    SetPolicy(includedBarrel, NavigationSourcePolicy::Include);
    auto surface = CreateMeshSurface(16.0f);

    std::vector<Navigation::BakeSource> sources;
    ASSERT_TRUE(Navigation::ListBakeSources(*world, surface.GetHandle(), sources));

    using Navigation::BakeSourceKind;
    EXPECT_EQ(PolicyListedFor(sources, deck, BakeSourceKind::Mesh), NavigationSourcePolicy::Include);
    EXPECT_EQ(PolicyListedFor(sources, railing, BakeSourceKind::Mesh), NavigationSourcePolicy::Include);
    EXPECT_EQ(PolicyListedFor(sources, crew, BakeSourceKind::Mesh), std::nullopt);
    EXPECT_EQ(PolicyListedFor(sources, looseBarrel, BakeSourceKind::Mesh), std::nullopt);
    EXPECT_EQ(PolicyListedFor(sources, includedBarrel, BakeSourceKind::Mesh), NavigationSourcePolicy::Include);
}

// A spline chunk has no model asset: the bake reads the CPU copy the mesh registry keeps for it,
// under the NavigationSource policy of the entity that authored it.
TEST_F(NavigationSurfaceTest, GeneratedMeshIsBakedUnderItsAuthorsPolicy)
{
    auto road = world->Create();
    road.Set(Components::Transform{});
    road.Set(Placed(0.0f, 0.0f, 0.0f));
    auto chunk = CreateGeneratedFloor({GUID::Derive(GUID::Null(), "test/spline-paving/1"), 0u}, true);
    SetParent(chunk, road);

    EXPECT_EQ(PolicyGatheredFor(chunk), NavigationSourcePolicy::Auto);
    SetPolicy(road, NavigationSourcePolicy::Exclude);
    EXPECT_EQ(PolicyGatheredFor(chunk), std::nullopt);
}

// An HLOD proxy draws a generated mesh whose CPU copy the registry does not keep, and it stands for
// member meshes the bake reads already: it is not a source.
TEST_F(NavigationSurfaceTest, GeneratedMeshWithoutAKeptCpuCopyIsNotBaked)
{
    auto proxy = CreateGeneratedFloor({GUID::Derive(GUID::Null(), "test/hlod/1"), 0u}, false);

    EXPECT_EQ(PolicyGatheredFor(proxy), std::nullopt);
}

// A recipe retires a chunk's mesh before the chunk entity goes. The handle's generation then finds
// no entry, so the bake reads only the meshes a recipe has built and not retired.
TEST_F(NavigationSurfaceTest, RetiredGeneratedMeshIsNotBaked)
{
    const Rendering::MeshGPUKey key{GUID::Derive(GUID::Null(), "test/spline-paving/2"), 0u};
    auto chunk = CreateGeneratedFloor(key, true);
    ASSERT_EQ(PolicyGatheredFor(chunk), NavigationSourcePolicy::Auto);

    ASSERT_TRUE(meshes.UnregisterSubmesh(key));
    EXPECT_EQ(PolicyGatheredFor(chunk), std::nullopt);
}

// A generated mesh does not change while it is referenced. The snapshot, which the update runs, copies none of its
// vertices: the build reads it in place, kept alive by the snapshot after the registry lets it go.
TEST_F(NavigationSurfaceTest, TheSnapshotReferencesAGeneratedMeshForTheBuildToReadInPlace)
{
    const Rendering::MeshGPUKey key{GUID::Derive(GUID::Null(), "test/spline-paving/3"), 0u};
    CreateGeneratedFloor(key, true);

    const NavigationGeometrySources sources = SnapshotNavigationGeometrySources(*world, &meshes);
    ASSERT_EQ(sources.Instances.size(), 1u);
    ASSERT_EQ(sources.Meshes.size(), 1u);
    EXPECT_NE(sources.Meshes[0].InPlace, nullptr) << "the snapshot copied a generated mesh";
    EXPECT_EQ(sources.Meshes[0].Triangles.VertexCount(), 0u);

    ASSERT_TRUE(meshes.UnregisterSubmesh(key));
    const NavigationStaticGeometry geometry =
        BuildNavigationStaticGeometry(sources, Mathematics::WorldPosition{}, nullptr, nullptr);
    ASSERT_EQ(geometry.Items.size(), 1u);
    EXPECT_EQ(geometry.Triangles.VertexCount(), 4u);
    EXPECT_FLOAT_EQ(geometry.Bounds.min.x, -2.0f);
    EXPECT_FLOAT_EQ(geometry.Bounds.max.z, 2.0f);
}

// A primitive's mesh is kept for the process. The snapshot neither generates nor copies it: every renderer of the cube
// references the one kept mesh, which the build reads in place.
TEST_F(NavigationSurfaceTest, TheSnapshotReferencesThePrimitivesKeptMesh)
{
    using Engine::Renderer::PrimitiveGenerator;
    CreateCubeMesh(4.0f, 0.5f, 0.0f, 1.0f, 1.0f, 1.0f);
    CreateCubeMesh(-4.0f, 0.5f, 0.0f, 1.0f, 1.0f, 1.0f);

    const NavigationGeometrySources sources = SnapshotNavigationGeometrySources(*world, &meshes);
    ASSERT_EQ(sources.Instances.size(), 2u);
    ASSERT_EQ(sources.Meshes.size(), 1u) << "the cube is one mesh for both of its renderers";
    ASSERT_EQ(sources.Meshes[0].InPlace, PrimitiveGenerator::CachedMeshByGuid(PrimitiveGenerator::CubeGuid()))
        << "the snapshot generated or copied the primitive's mesh";
    EXPECT_EQ(sources.Meshes[0].Triangles.VertexCount(), 0u);

    const NavigationStaticGeometry geometry =
        BuildNavigationStaticGeometry(sources, Mathematics::WorldPosition{}, nullptr, nullptr);
    ASSERT_EQ(geometry.Items.size(), 2u);
    EXPECT_EQ(geometry.Triangles.VertexCount(), 2u * sources.Meshes[0].InPlace->Vertices.size());
    EXPECT_FLOAT_EQ(geometry.Bounds.min.x, -4.5f);
    EXPECT_FLOAT_EQ(geometry.Bounds.max.x, 4.5f);
}

// 32 m tiles at the default 0.5 m cell: a 100 m surface is 4 x 4 tiles, and a corner-to-corner
// path crosses six tile edges.
TEST_F(NavigationSurfaceTest, PathAcrossTileBordersIsComplete)
{
    Testing::CreateGroundPlane(*world);
    auto surface = CreateMeshSurface(50.0f);

    BakeAll();

    ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(SurfaceOf(surface));
    EXPECT_EQ(SurfaceOf(surface).BakeTotal, 16u);
    EXPECT_EQ(ResolveNavigationSurfaceMesh(*world, SurfaceOf(surface))->GetTileCount(), 16u);
    EXPECT_EQ(FindPath(surface, -45.0f, 0.0f, -45.0f, 45.0f, 0.0f, 45.0f), Pathfinding::PathStatus::Complete);
}

// At the defaults (0.5 m mesh cell, 1 m grid cell, 0.4 m step, 45 degrees) an agent walks up a 30
// degree slope and not a 50 degree one, on the mesh and on the grid: Max Slope governs slopes
// (#1930: the grid used to block slopes from about 12 degrees, and both kinds stopped at 21.8 degrees
// while the climb between cells was the step alone).
TEST_F(NavigationSurfaceTest, SlopeLimitHoldsOnMeshAndGrid)
{
    // x in [-32, 0): 30 degrees up; [0, 32]: 50 degrees up.
    const float32 moderate = std::tan(30.0f * kDegreesToRadians);
    const float32 steep = std::tan(50.0f * kDegreesToRadians);
    const auto heightAt = [=](float32 x) {
        return (std::min(x, 0.0f) + 32.0f) * moderate + std::max(x, 0.0f) * steep;
    };
    CreateTerrain(64.0f, 64.0f, 129, heightAt);
    auto mesh = world->Create();
    mesh.Set(NavigationSurface{});
    auto grid = world->Create();
    NavigationSurface gridSurface{};
    gridSurface.Mode = NavigationSurfaceMode::Grid;
    gridSurface.CellSize = 1.0f;
    grid.Set(gridSurface);
    world->ProcessCommands();

    BakeAll();

    ASSERT_EQ(SurfaceOf(mesh).BakePhase, NavigationBakePhase::Baked);
    ASSERT_EQ(SurfaceOf(grid).BakePhase, NavigationBakePhase::Baked);
    for (auto* surface : {&mesh, &grid})
    {
        const char* kind = surface == &mesh ? "mesh" : "grid";
        float32 endY = 0.0f;
        EXPECT_EQ(FindPath(*surface, -26.5f, heightAt(-26.5f), 0.5f, -4.5f, heightAt(-4.5f), 0.5f, &endY),
                  Pathfinding::PathStatus::Complete)
            << "up the 30 degree slope on the " << kind;
        EXPECT_NEAR(endY, heightAt(-4.5f), 0.6f) << kind;
        EXPECT_NE(FindPath(*surface, -26.5f, heightAt(-26.5f), 0.5f, 16.5f, heightAt(16.5f), 0.5f),
                  Pathfinding::PathStatus::Complete)
            << "up the 50 degree slope on the " << kind;
    }
}

// Max Slope does not turn a wall into a slope: a 1 m block is a step taller than an agent climbs,
// so its top is not reached from the ground.
TEST_F(NavigationSurfaceTest, StepHeightStillGovernsSteps)
{
    Testing::CreateGroundPlane(*world);
    CreateBoxCollider(Physics::MotionType::Static, 0.0f, 0.5f, 0.0f, 4.0f, 0.5f, 4.0f);
    auto surface = CreateMeshSurface(16.0f);

    BakeAll();

    ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked);
    EXPECT_EQ(FindPath(surface, -12.0f, 0.0f, 0.0f, -8.0f, 0.0f, 0.0f), Pathfinding::PathStatus::Complete);
    EXPECT_NE(FindPath(surface, -12.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f), Pathfinding::PathStatus::Complete);
}

namespace
{

// A static box collider of half size (halfX, halfY, halfZ) about (x, y, z), turned `yawDegrees`
// about +Y: its local X axis lies along (cos, 0, -sin) in the world.
void CreateStaticBox(ECS::World& world, float32 x, float32 y, float32 z, float32 halfX, float32 halfY, float32 halfZ,
                     float32 yawDegrees = 0.0f)
{
    Testing::CreateTurnedBox(world, x, y, z, halfX, halfY, halfZ, std::cos(yawDegrees * kDegreesToRadians),
                             std::sin(yawDegrees * kDegreesToRadians));
}

// #4045: the issue's scene. An 8 x 8 grid of 1 m cells over x, z in [-4, 4] on a floor box whose
// top is y = 0, and a wall `height` tall and twice `halfThickness` thick across z in [-3, 3],
// centred at `wallX` and turned `yawDegrees`. The issue's wall is 0.4 m thick and 4 m tall.
ECS::Entity CreateWallScene(ECS::World& world, float32 wallX, float32 height = 4.0f, float32 halfThickness = 0.2f,
                            float32 yawDegrees = 0.0f)
{
    CreateStaticBox(world, 0.0f, -0.5f, 0.0f, 4.0f, 0.5f, 4.0f);
    CreateStaticBox(world, wallX, 0.5f * height, 0.0f, halfThickness, 0.5f * height, 3.0f, yawDegrees);
    auto entity = world.Create();
    NavigationSurface surface{};
    surface.Mode = NavigationSurfaceMode::Grid;
    surface.CellSize = 1.0f;
    surface.FitBounds = false;
    surface.Extent = {4.0f, 10.0f, 4.0f};
    entity.Set(surface);
    world.ProcessCommands();
    return entity;
}

// The blocked cells of a baked grid surface, as (x, z) pairs.
std::vector<std::pair<uint32, uint32>> BlockedCells(ECS::World& world, ECS::Entity& entity)
{
    std::vector<std::pair<uint32, uint32>> blocked;
    const auto* grid = ResolveNavigationSurfaceGrid(world, *entity.Get<NavigationSurface>());
    if (!grid)
        return blocked;
    for (uint32 z = 0; z < grid->GetSettings().Depth; ++z)
        for (uint32 x = 0; x < grid->GetSettings().Width; ++x)
            if (grid->IsCellBlocked(x, z))
                blocked.emplace_back(x, z);
    return blocked;
}

} // namespace

// #4045: a wall between two columns of cell centres is solid. The bake used to sample the ground at
// cell centres only, so a wall that covered no centre baked as open floor and a path ran through it.
// Every cell the wall's footprint overlaps is blocked: x in [-1, 1] (columns 3 and 4), z in [-3, 3]
// (rows 1 to 6).
TEST_F(NavigationSurfaceTest, GridBlocksAWallBetweenCellCentres)
{
    auto surface = CreateWallScene(*world, 0.0f);

    BakeAll();

    ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(SurfaceOf(surface));
    std::vector<std::pair<uint32, uint32>> expected;
    for (uint32 z = 1; z <= 6; ++z)
        for (uint32 x = 3; x <= 4; ++x)
            expected.emplace_back(x, z);
    EXPECT_EQ(BlockedCells(*world, surface), expected);

    const auto* grid = ResolveNavigationSurfaceGrid(*world, SurfaceOf(surface));
    ASSERT_NE(grid, nullptr);
    Mathematics::WorldPosition hitPoint;
    EXPECT_TRUE(grid->Raycast({-2.5f, 0.0f, 0.5f}, {2.5f, 0.0f, 0.5f}, hitPoint));

    auto& navigation = NavigationService::Get();
    Pathfinding::PathRequest request;
    request.Start.X = -2.5f;
    request.Start.Z = 0.5f;
    request.End.X = 2.5f;
    request.End.Z = 0.5f;
    request.AgentRadius = 0.4f;
    Pathfinding::PathHandle path;
    ASSERT_EQ(navigation.FindPath(Testing::SurfaceMap(*world, surface), request, path), Pathfinding::PathStatus::Complete);
    // The only way across is round an end of the wall, past z = -3 or z = 3.
    float32 farthestZ = 0.0f;
    for (uint32 i = 0; i < navigation.GetPathBuffer().GetPointCount(path); ++i)
        farthestZ = std::max(farthestZ, static_cast<float32>(std::abs(navigation.GetPathBuffer().GetPoint(path, i).Z)));
    navigation.GetPathBuffer().FreePath(path);
    EXPECT_GT(farthestZ, 3.0f);
}

// #4045's control: a wall on a column of cell centres was already blocked, its top read as ground
// 4 m above its neighbours, which the slope pass blocks with them: 3 columns x 8 rows.
TEST_F(NavigationSurfaceTest, GridWallOnCellCentresBakesAsBefore)
{
    auto surface = CreateWallScene(*world, 0.5f);

    BakeAll();

    ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(SurfaceOf(surface));
    EXPECT_EQ(BlockedCells(*world, surface).size(), 24u);
}

// A wall an agent climbs on the grid (lower than the climb between neighbouring cells,
// max(Step Height, cell size x tan(Max Slope)): 1 m at the defaults) is walkable wherever it
// stands; moving it half a cell must not block it.
TEST_F(NavigationSurfaceTest, GridLowWallBakesTheSameOnOrBetweenCellCentres)
{
    for (const float32 wallX : {0.0f, 0.5f})
    {
        world = std::make_unique<ECS::World>();
        RegisterNavigationWorldHooks(*world);
        auto surface = CreateWallScene(*world, wallX, 0.6f, 0.1f);

        BakeAll();

        ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked) << wallX;
        EXPECT_TRUE(BlockedCells(*world, surface).empty()) << "0.6 m wall at x = " << wallX;
    }
}

// Stairs within Max Slope stay walkable wherever the cell centres fall on the treads: ten 0.25 m
// risers of static boxes at 33 and 40 degrees, from the floor to a landing at 2.5 m.
TEST_F(NavigationSurfaceTest, GridStairsWithinMaxSlopeAreWalkable)
{
    for (const float32 degrees : {33.0f, 40.0f})
    {
        world = std::make_unique<ECS::World>();
        RegisterNavigationWorldHooks(*world);
        constexpr float32 kRiser = 0.25f;
        constexpr uint32 kSteps = 10;
        const float32 tread = kRiser / std::tan(degrees * kDegreesToRadians);
        CreateStaticBox(*world, 0.0f, -0.5f, 0.0f, 4.0f, 0.5f, 4.0f);
        for (uint32 step = 1; step <= kSteps; ++step)
        {
            const float32 front = -2.0f + static_cast<float32>(step - 1) * tread;
            const float32 top = static_cast<float32>(step) * kRiser;
            CreateStaticBox(*world, 0.5f * (front + 4.0f), 0.5f * top, 0.0f, 0.5f * (4.0f - front), 0.5f * top, 2.0f);
        }
        auto surface = world->Create();
        NavigationSurface grid{};
        grid.Mode = NavigationSurfaceMode::Grid;
        grid.CellSize = 1.0f;
        grid.FitBounds = false;
        grid.Extent = {4.0f, 10.0f, 4.0f};
        surface.Set(grid);
        world->ProcessCommands();

        BakeAll();

        ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked) << degrees;
        EXPECT_EQ(FindPath(surface, -3.5f, 0.0f, 0.5f, 3.5f, kSteps * kRiser, 0.5f), Pathfinding::PathStatus::Complete)
            << degrees << " degree stairs";
    }
}

// #4045: a narrow barrier at an angle to the grid blocks every cell its footprint overlaps, at two
// offsets: the issue's wall turned 30 degrees.
TEST_F(NavigationSurfaceTest, GridBlocksARotatedWall)
{
    constexpr float32 kYaw = 30.0f;
    const float32 c = std::cos(kYaw * kDegreesToRadians), s = std::sin(kYaw * kDegreesToRadians);
    for (const float32 wallX : {0.0f, 0.3f})
    {
        world = std::make_unique<ECS::World>();
        RegisterNavigationWorldHooks(*world);
        auto surface = CreateWallScene(*world, wallX, 4.0f, 0.2f, kYaw);

        BakeAll();

        ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked) << wallX;
        const auto blocked = BlockedCells(*world, surface);
        // The cells under the footprint, sampled every centimetre away from the cell borders.
        std::vector<std::pair<uint32, uint32>> missing;
        for (float32 lx = -0.195f; lx < 0.2f; lx += 0.01f)
            for (float32 lz = -2.995f; lz < 3.0f; lz += 0.01f)
            {
                const float32 x = wallX + c * lx + s * lz + 4.0f, z = -s * lx + c * lz + 4.0f;
                if (std::abs(x - std::round(x)) < 1.0e-3f || std::abs(z - std::round(z)) < 1.0e-3f)
                    continue;
                const std::pair<uint32, uint32> cell{static_cast<uint32>(x), static_cast<uint32>(z)};
                if (std::find(blocked.begin(), blocked.end(), cell) == blocked.end() &&
                    std::find(missing.begin(), missing.end(), cell) == missing.end())
                    missing.push_back(cell);
            }
        EXPECT_TRUE(missing.empty()) << missing.size() << " cells under the wall at x = " << wallX << " are open";
        const auto* grid = ResolveNavigationSurfaceGrid(*world, SurfaceOf(surface));
        Mathematics::WorldPosition hitPoint;
        EXPECT_TRUE(grid->Raycast({-2.5f, 0.0f, 0.5f}, {2.5f, 0.0f, 0.5f}, hitPoint)) << wallX;
    }
}

// The grid a bake makes is the one the cell-by-cell bake made: the same blocked cells and the same
// world heights, read in the grid's frame. The digests pin it on square and hex cells.
TEST_F(NavigationSurfaceTest, GridBakeOfABoxFieldMatchesTheCellByCellBake)
{
    for (const auto& [gridType, digest, topology] :
         {std::tuple{Pathfinding::GridType::Square, uint64{11851768633130687918ull}, uint32{7827}},
          std::tuple{Pathfinding::GridType::Hex, uint64{5193838842198001186ull}, uint32{7679}}})
    {
        world = std::make_unique<ECS::World>();
        RegisterNavigationWorldHooks(*world);
        auto surface = Testing::CreateBoxFieldGridSurface(*world, gridType);

        BakeAll();

        ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(SurfaceOf(surface));
        const auto* grid = ResolveNavigationSurfaceGrid(*world, SurfaceOf(surface));
        ASSERT_NE(grid, nullptr);
        EXPECT_EQ(Testing::GridDigest(*grid), digest) << static_cast<int>(gridType);
        EXPECT_EQ(grid->GetTopologyVersion(), topology) << static_cast<int>(gridType);
    }
}

// The triangle test accepts a point slightly outside a triangle, in proportion to its size, and the
// bake tries every cell centre it can accept, even one outside the triangle's bounds: a 5 km floor
// whose edge stops 1 mm short of a cell grounds that cell's centre 26 mm away, and not the next one.
TEST_F(NavigationSurfaceTest, GridBakeGroundsACellCentreTheTriangleTestAcceptsOutsideItsBounds)
{
    CreateBoxCollider(Physics::MotionType::Static, -2500.001f, -0.5f, 0.0f, 2500.0f, 0.5f, 2500.0f);
    auto surface = world->Create();
    NavigationSurface authored{};
    authored.Mode = NavigationSurfaceMode::Grid;
    authored.CellSize = 0.05f;
    authored.FitBounds = false;
    authored.Extent = {1.0f, 2.0f, 0.25f};
    surface.Set(authored);
    world->ProcessCommands();

    BakeAll();

    ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(SurfaceOf(surface));
    const auto* grid = ResolveNavigationSurfaceGrid(*world, SurfaceOf(surface));
    ASSERT_NE(grid, nullptr);
    // Cell 19 lies on the floor, cell 20 (centre x = 0.025) just past its edge at x = -0.001.
    EXPECT_FALSE(grid->IsCellBlocked(19, 5));
    EXPECT_FALSE(grid->IsCellBlocked(20, 5)) << "a centre the triangle test accepts was never tried";
    EXPECT_DOUBLE_EQ(grid->GetSettings().Origin.Y + grid->GetCellLocalHeight(20, 5), 0.0);
    EXPECT_TRUE(grid->IsCellBlocked(21, 5));
}

// The notice text the inspector shows, one line per phase.
TEST_F(NavigationSurfaceTest, BakeStatusReadsAsTheInspectorShowsIt)
{
    NavigationSurface surface{};
    EXPECT_EQ(Navigation::FormatBakeStatus(surface), "Not baked");

    surface.BakePhase = NavigationBakePhase::Waiting;
    surface.BlockingPoint = {1500.6, 12.0, 300.6};
    EXPECT_EQ(Navigation::FormatBakeStatus(surface), "Waiting for: terrain height near X 1501, Z 301 to load");

    surface.BakePhase = NavigationBakePhase::Baking;
    surface.BakeDone = 212;
    surface.BakeTotal = 1024;
    EXPECT_EQ(Navigation::FormatBakeStatus(surface), "Baking: 212 of 1,024 tiles");
    // A grid bakes as one job: only its size is shown.
    surface.Mode = NavigationSurfaceMode::Grid;
    EXPECT_EQ(Navigation::FormatBakeStatus(surface), "Baking: 1,024 cells");
    surface.Mode = NavigationSurfaceMode::Mesh;

    surface.BakePhase = NavigationBakePhase::Baked;
    surface.BakedWalkable = 1948;
    surface.BakedBytes = 512u * 1024u;
    surface.BakeVersion = 12;
    EXPECT_EQ(Navigation::FormatBakeStatus(surface), "Baked: 1,024 tiles, 1,948 polygons, 0.5 MiB, version 12");
    surface.SettingsChanged = true;
    EXPECT_EQ(Navigation::FormatBakeStatus(surface),
              "Out of date: the settings changed since the last bake (1,024 tiles). Bake to apply.");
    // Switching Mode before the next bake: the numbers count the mesh's tiles, and say so.
    surface.Mode = NavigationSurfaceMode::Grid;
    EXPECT_EQ(Navigation::FormatBakeStatus(surface),
              "Out of date: the settings changed since the last bake (Mesh, 1,024 tiles). Bake to apply.");

    surface.BakePhase = NavigationBakePhase::Failed;
    surface.BakeFailure = Components::NavigationBakeFailure::NoGeometry;
    EXPECT_EQ(Navigation::FormatBakeStatus(surface),
              "Failed: no geometry inside the bounds; the bake reads the terrain, static collider shapes and mesh "
              "renderers");
}

// Settings that Recast takes no configuration of fail the bake with a cause of their own, not as too large.
TEST_F(NavigationSurfaceTest, AMeshSurfaceWithANaNAgentHeightFailsWithRefusedSettings)
{
    CreateBoxCollider(Physics::MotionType::Static, 0.0f, -0.5f, 0.0f, 8.0f, 0.5f, 8.0f);
    auto surface = CreateMeshSurface(16.0f);
    surface.GetForWrite<NavigationSurface>()->AgentHeight = std::numeric_limits<float32>::quiet_NaN();

    BakeAll();

    EXPECT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Failed);
    EXPECT_EQ(SurfaceOf(surface).BakeFailure, Components::NavigationBakeFailure::RefusedSettings);
    EXPECT_EQ(Navigation::FormatBakeStatus(SurfaceOf(surface)),
              "Failed: a setting is out of range (the log says which): check Cell Size, Agent Radius, Agent "
              "Height, Step Height and Max Slope");
}

// A grid Cell Size that is not a positive finite number fails the bake before the grid is built, with
// the cause of refused settings, not as too large.
TEST_F(NavigationSurfaceTest, AGridSurfaceWithAnInfiniteCellSizeFailsTheBake)
{
    CreateBoxCollider(Physics::MotionType::Static, 0.0f, -0.5f, 0.0f, 8.0f, 0.5f, 8.0f);
    auto surface = CreateMeshSurface(16.0f, std::numeric_limits<float32>::infinity());
    surface.GetForWrite<NavigationSurface>()->Mode = NavigationSurfaceMode::Grid;

    BakeAll();

    EXPECT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Failed);
    EXPECT_EQ(SurfaceOf(surface).BakeFailure, Components::NavigationBakeFailure::RefusedSettings);
    EXPECT_EQ(Navigation::FormatBakeStatus(SurfaceOf(surface)), "Failed: Cell Size must be a positive finite number");
}

TEST_F(NavigationSurfaceTest, AGridSurfaceWithANaNCellSizeFailsTheBake)
{
    CreateBoxCollider(Physics::MotionType::Static, 0.0f, -0.5f, 0.0f, 8.0f, 0.5f, 8.0f);
    auto surface = CreateMeshSurface(16.0f, std::numeric_limits<float32>::quiet_NaN());
    surface.GetForWrite<NavigationSurface>()->Mode = NavigationSurfaceMode::Grid;

    BakeAll();

    EXPECT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Failed);
    EXPECT_EQ(SurfaceOf(surface).BakeFailure, Components::NavigationBakeFailure::RefusedSettings);
}

// A mesh surface refuses the same Cell Size as a grid one, before its tile count is taken.
TEST_F(NavigationSurfaceTest, AMeshSurfaceWithANaNCellSizeFailsTheBake)
{
    CreateBoxCollider(Physics::MotionType::Static, 0.0f, -0.5f, 0.0f, 8.0f, 0.5f, 8.0f);
    auto surface = CreateMeshSurface(16.0f, std::numeric_limits<float32>::quiet_NaN());

    BakeAll();

    EXPECT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Failed);
    EXPECT_EQ(SurfaceOf(surface).BakeFailure, Components::NavigationBakeFailure::RefusedSettings);
}

// A positive Cell Size too small for one chart stays too large, with the advice to raise it.
TEST_F(NavigationSurfaceTest, AMeshSurfaceWithATinyCellSizeIsTooLarge)
{
    CreateBoxCollider(Physics::MotionType::Static, 0.0f, -0.5f, 0.0f, 8.0f, 0.5f, 8.0f);
    auto surface = CreateMeshSurface(16.0f, 1.0e-4f);

    BakeAll();

    EXPECT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Failed);
    EXPECT_EQ(SurfaceOf(surface).BakeFailure, Components::NavigationBakeFailure::TooLarge);
}

// A mesh surface is one chart: 64 x 64 tiles, 2,048 m on a side at a 0.5 m cell. A wider one is
// refused before any tile is built, and the notice names the limit and the fix.
TEST_F(NavigationSurfaceTest, AMeshSurfaceWiderThanOneChartIsRefused)
{
    CreateBoxCollider(Physics::MotionType::Static, 0.0f, -0.5f, 0.0f, 1100.0f, 0.5f, 20.0f);
    auto surface = CreateMeshSurface(1100.0f);

    BakeAll();

    EXPECT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Failed);
    EXPECT_EQ(SurfaceOf(surface).BakeFailure, Components::NavigationBakeFailure::TooLarge);
    EXPECT_EQ(Navigation::FormatBakeStatus(SurfaceOf(surface)),
              "Failed: the bounds need 4,761 tiles and a mesh surface spans at most 64 x 64 tiles (2,048 m on a side "
              "at this Cell Size): shrink the bounds or raise Cell Size");
}

// A baked surface that is asked to bake again builds from the current geometry; the version counts
// every tile the bake put into the map.
TEST_F(NavigationSurfaceTest, RequestBakeBakesAgainAndCountsTheVersion)
{
    Testing::CreateGroundPlane(*world);
    auto surface = CreateMeshSurface(16.0f);
    BakeAll();
    ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked);
    const uint64 firstVersion = SurfaceOf(surface).BakeVersion;
    const auto firstMap = Testing::SurfaceMap(*world, surface);

    ASSERT_TRUE(Navigation::RequestBake(*world, surface.GetHandle()));
    BakeAll();

    EXPECT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked);
    EXPECT_EQ(SurfaceOf(surface).BakeVersion, firstVersion + SurfaceOf(surface).BakeTotal);
    EXPECT_EQ(Testing::SurfaceMap(*world, surface), firstMap) << "a re-bake must keep the handle agents are bound to";
}

// #3711: the component is offered in Add Component.
TEST_F(NavigationSurfaceTest, ComponentFactoryListsTheSurface)
{
    const auto types = ECS::ComponentFactory::RegisteredTypes();
    EXPECT_NE(std::find(types.begin(), types.end(), ECS::GetComponentTypeId<NavigationSurface>()), types.end());
}

// Every authored field survives a scene save and load; nothing the bake writes is saved.
TEST_F(NavigationSurfaceTest, SceneRoundTripKeepsTheAuthoredFields)
{
    auto entity = world->Create();
    NavigationSurface authored{};
    authored.Mode = NavigationSurfaceMode::Grid;
    authored.GridType = Pathfinding::GridType::Hex;
    authored.AgentRadius = 0.7f;
    authored.AgentHeight = 2.2f;
    authored.MaxSlope = 35.0f;
    authored.StepHeight = 0.3f;
    authored.CellSize = 1.5f;
    authored.FitBounds = false;
    authored.Center = {1.0f, 2.0f, 3.0f};
    authored.Extent = {40.0f, 5.0f, 30.0f};
    authored.BakeVersion = 9;
    entity.Set(authored);
    world->ProcessCommands();

    const auto path = std::filesystem::temp_directory_path() /
                      ("navigation-surface-roundtrip-" + std::to_string(world->GetWorldId()) + ".scene");
    struct FileCleanup
    {
        std::filesystem::path Path;
        ~FileCleanup()
        {
            std::error_code error;
            std::filesystem::remove(Path, error);
        }
    } cleanup{path};
    ASSERT_TRUE(Scene::WriteSceneFile(*world, path));
    // The grid type is written by its name, though Pathfinding::GridType is declared outside the
    // component headers.
    std::ostringstream saved;
    saved << std::ifstream(path).rdbuf();
    EXPECT_NE(saved.str().find("Hex"), std::string::npos) << saved.str();
    world->Clear();
    ASSERT_TRUE(Scene::ReadSceneInto(*world, path));

    ASSERT_EQ(world->Query<ECS::Read<NavigationSurface>>().Count(), 1u);
    world->Query<ECS::Read<NavigationSurface>>().Each([](const NavigationSurface& loaded) {
        EXPECT_EQ(loaded.Mode, NavigationSurfaceMode::Grid);
        EXPECT_EQ(loaded.GridType, Pathfinding::GridType::Hex);
        EXPECT_FLOAT_EQ(loaded.AgentRadius, 0.7f);
        EXPECT_FLOAT_EQ(loaded.AgentHeight, 2.2f);
        EXPECT_FLOAT_EQ(loaded.MaxSlope, 35.0f);
        EXPECT_FLOAT_EQ(loaded.StepHeight, 0.3f);
        EXPECT_FLOAT_EQ(loaded.CellSize, 1.5f);
        EXPECT_FALSE(loaded.FitBounds);
        EXPECT_FLOAT_EQ(loaded.Center.y, 2.0f);
        EXPECT_FLOAT_EQ(loaded.Extent.z, 30.0f);
        EXPECT_EQ(loaded.BakeVersion, 0u) << "bake state is runtime data and must not be saved";
    });
}

// Starting a mesh or grid bake logs its Baking status before the Baked completion line, naming the
// same entity so elapsed bake time can be read from the log.
TEST_F(NavigationSurfaceTest, BakeLogsStartBeforeFinish)
{
    CreateBoxCollider(Physics::MotionType::Static, 0.0f, -0.5f, 0.0f, 40.0f, 0.5f, 40.0f);
    auto meshSurface = CreateMeshSurface(32.0f);

    auto gridSurface = world->Create();
    NavigationSurface gridAuthored{};
    gridAuthored.Mode = NavigationSurfaceMode::Grid;
    gridAuthored.CellSize = 1.0f;
    gridAuthored.FitBounds = false;
    gridAuthored.Extent = {4.0f, 5.0f, 4.0f};
    gridSurface.Set(gridAuthored);
    world->ProcessCommands();

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        BakeAll();
        Logger::Log::Flush();
    }

    ASSERT_EQ(SurfaceOf(meshSurface).BakePhase, NavigationBakePhase::Baked)
        << Navigation::FormatBakeStatus(SurfaceOf(meshSurface));
    ASSERT_EQ(SurfaceOf(gridSurface).BakePhase, NavigationBakePhase::Baked)
        << Navigation::FormatBakeStatus(SurfaceOf(gridSurface));

    const std::string meshPrefix =
        "[PathfindingECS] Navigation surface on entity " + meshSurface.GetHandle().ToString() + ": ";
    const size_t meshStart = TestLog::FindLogLineIndex(lines, meshPrefix + "Baking: 0 of 4 tiles");
    const size_t meshFinish = TestLog::FindLogLineIndex(lines, meshPrefix + "Baked: 4 tiles,");
    EXPECT_LT(meshStart, lines.size()) << "missing mesh bake start log";
    EXPECT_LT(meshFinish, lines.size()) << "missing mesh bake completion log";
    if (meshStart < lines.size() && meshFinish < lines.size())
        EXPECT_LT(meshStart, meshFinish);

    const std::string gridPrefix =
        "[PathfindingECS] Navigation surface on entity " + gridSurface.GetHandle().ToString() + ": ";
    const size_t gridStart = TestLog::FindLogLineIndex(lines, gridPrefix + "Baking: 64 cells");
    const size_t gridFinish = TestLog::FindLogLineIndex(lines, gridPrefix + "Baked: 64 cells,");
    EXPECT_LT(gridStart, lines.size()) << "missing grid bake start log";
    EXPECT_LT(gridFinish, lines.size()) << "missing grid bake completion log";
    if (gridStart < lines.size() && gridFinish < lines.size())
        EXPECT_LT(gridStart, gridFinish);
}

// #9835: a static box collider taller than an agent is solid, so ground inside its footprint is not
// walkable while its top stays walkable and paths route around it.
TEST_F(NavigationSurfaceTest, TallBoxColliderDoesNotBakeWalkableGroundInsideIt)
{
    Testing::CreateGroundPlane(*world);
    CreateBoxCollider(Physics::MotionType::Static, 0.0f, 1.5f, 0.0f, 6.0f, 1.5f, 4.0f);
    auto surface = CreateMeshSurface(24.0f);

    BakeAll();

    ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked)
        << Navigation::FormatBakeStatus(SurfaceOf(surface));
    const auto* mesh = ResolveNavigationSurfaceMesh(*world, SurfaceOf(surface));
    ASSERT_NE(mesh, nullptr);

    EXPECT_FALSE(mesh->IsPointNavigable({0.0, 0.0, 0.0}, 1.0f));
    EXPECT_FALSE(mesh->IsPointNavigable({-2.0, 0.0, 0.0}, 0.5f));
    EXPECT_FALSE(mesh->IsPointNavigable({2.0, 0.0, 0.0}, 0.5f));
    EXPECT_FALSE(mesh->IsPointNavigable({3.0, 0.0, 1.5}, 0.5f));
    EXPECT_FALSE(mesh->IsPointNavigable({-3.0, 0.0, -1.5}, 0.5f));
    std::vector<Mathematics::WorldPosition> interior;
    if (FindPath(surface, -1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, nullptr, &interior) == Pathfinding::PathStatus::Complete)
    {
        for (const auto& corner : interior)
            EXPECT_FALSE(std::abs(corner.X) < 5.5 && std::abs(corner.Z) < 3.5 && corner.Y < 2.5);
    }

    std::vector<Mathematics::WorldPosition> around;
    ASSERT_EQ(FindPath(surface, -10.0f, 0.0f, 0.0f, 10.0f, 0.0f, 0.0f, nullptr, &around),
              Pathfinding::PathStatus::Complete);
    EXPECT_GT(PathLength(around), 22.0f);
    for (const auto& corner : around)
        EXPECT_FALSE(std::abs(corner.X) < 5.5 && std::abs(corner.Z) < 3.5);

    EXPECT_TRUE(mesh->IsPointNavigable({0.0, 3.0, 0.0}, 0.5f));
    float32 topEndY = 0.0f;
    EXPECT_EQ(FindPath(surface, -2.0f, 3.0f, 0.0f, 2.0f, 3.0f, 0.0f, &topEndY), Pathfinding::PathStatus::Complete);
    EXPECT_NEAR(topEndY, 3.0f, 0.3f);
}

// Yawed and pitched tall box colliders leave no walkable ground inside them while keeping their
// flat top and walkable sloped ramp top navigable.
TEST_F(NavigationSurfaceTest, RotatedAndTiltedTallBoxCollidersHaveNoWalkableInterior)
{
    Testing::CreateGroundPlane(*world);
    // 12 x 8 x 3 m box turned 35 degrees in yaw at z = -12.
    CreateStaticBox(*world, 0.0f, 1.5f, -12.0f, 6.0f, 1.5f, 4.0f, 35.0f);

    // 12 x 8 x 4 m box pitched 20 degrees about Z at z = +12: its low top edge meets y = 0 and its
    // uphill top climbs at 20 degrees (within Max Slope), leaving > 3 m of height above y = 0 inside.
    constexpr float32 kPitchRad = 20.0f * kDegreesToRadians;
    const float32 cosPitch = std::cos(kPitchRad);
    const float32 sinPitch = std::sin(kPitchRad);
    auto ramp = CreateBoxCollider(Physics::MotionType::Static, 0.0f, 0.17f, 12.0f, 6.0f, 2.0f, 4.0f);
    Components::WorldTransform rampPose{};
    rampPose.Basis[0] = glm::vec3(cosPitch, sinPitch, 0.0f);
    rampPose.Basis[1] = glm::vec3(-sinPitch, cosPitch, 0.0f);
    rampPose.Basis[2] = glm::vec3(0.0f, 0.0f, 1.0f);
    rampPose.Position = Mathematics::WorldPosition{0.0, 0.17, 12.0};
    rampPose.Version = 1u;
    ramp.Set(rampPose);
    world->ProcessCommands();

    auto surface = CreateMeshSurface(24.0f);
    BakeAll();

    ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked)
        << Navigation::FormatBakeStatus(SurfaceOf(surface));
    const auto* mesh = ResolveNavigationSurfaceMesh(*world, SurfaceOf(surface));
    ASSERT_NE(mesh, nullptr);

    // Yawed tall box: carved inside, walkable on top.
    EXPECT_FALSE(mesh->IsPointNavigable({0.0, 0.0, -12.0}, 0.5f));
    EXPECT_TRUE(mesh->IsPointNavigable({0.0, 3.0, -12.0}, 0.5f));
    float32 yawTopY = 0.0f;
    EXPECT_EQ(FindPath(surface, -1.5f, 3.0f, -12.0f, 1.5f, 3.0f, -12.0f, &yawTopY),
              Pathfinding::PathStatus::Complete);
    EXPECT_NEAR(yawTopY, 3.0f, 0.3f);

    // Pitched 20 degree ramp box: carved inside at (2.5, 0, 12), walkable up the sloped top face.
    EXPECT_FALSE(mesh->IsPointNavigable({2.5, 0.0, 12.0}, 0.5f));
    EXPECT_TRUE(mesh->IsPointNavigable({10.0, 0.0, 12.0}, 0.5f));
    const float32 rampTopAtX25 = 0.17f + ((2.5f + 2.0f * sinPitch) / cosPitch) * sinPitch + 2.0f * cosPitch;
    EXPECT_TRUE(mesh->IsPointNavigable({2.5, rampTopAtX25, 12.0}, 0.5f));
    float32 rampEndY = 0.0f;
    EXPECT_EQ(FindPath(surface, -10.0f, 0.0f, 12.0f, 2.5f, rampTopAtX25, 12.0f, &rampEndY),
              Pathfinding::PathStatus::Complete);
    EXPECT_NEAR(rampEndY, rampTopAtX25, 0.4f);
}

// Large static sphere and capsule colliders (horizontal and vertical) are solid volumes with no
// walkable ground baked inside them, while the ground outside remains navigable.
TEST_F(NavigationSurfaceTest, TallSphereAndCapsuleCollidersHaveNoWalkableInterior)
{
    Testing::CreateGroundPlane(*world);

    const auto addStaticBody = [](ECS::Entity& entity, float32 x, float32 y, float32 z) {
        Components::PhysicsBody body{};
        body.motionType = Physics::MotionType::Static;
        entity.Set(body);
        entity.Set(Components::PhysicsCollider{});
        entity.Set(Components::Transform{});
        entity.Set(Placed(x, y, z));
    };

    auto sphere = world->Create();
    addStaticBody(sphere, -14.0f, 0.0f, 0.0f);
    sphere.Set(Components::SphereColliderShape{4.0f});

    auto horizontalCapsule = world->Create();
    addStaticBody(horizontalCapsule, 0.0f, 0.0f, 14.0f);
    horizontalCapsule.Set(Components::CapsuleColliderShape{3.5f, 4.0f, 0u});

    auto verticalCapsule = world->Create();
    addStaticBody(verticalCapsule, 14.0f, 1.5f, 0.0f);
    verticalCapsule.Set(Components::CapsuleColliderShape{3.5f, 3.0f, 1u});

    world->ProcessCommands();
    auto surface = CreateMeshSurface(28.0f);

    BakeAll();

    ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked)
        << Navigation::FormatBakeStatus(SurfaceOf(surface));
    const auto* mesh = ResolveNavigationSurfaceMesh(*world, SurfaceOf(surface));
    ASSERT_NE(mesh, nullptr);

    EXPECT_FALSE(mesh->IsPointNavigable({-14.0, 0.0, 0.0}, 0.5f));
    EXPECT_TRUE(mesh->IsPointNavigable({-14.0, 0.0, 7.0}, 0.5f));

    EXPECT_FALSE(mesh->IsPointNavigable({0.0, 0.0, 14.0}, 0.5f));
    EXPECT_FALSE(mesh->IsPointNavigable({3.0, 0.0, 14.0}, 0.5f));
    EXPECT_TRUE(mesh->IsPointNavigable({0.0, 0.0, 21.0}, 0.5f));

    EXPECT_FALSE(mesh->IsPointNavigable({14.0, 0.0, 0.0}, 0.5f));
    EXPECT_TRUE(mesh->IsPointNavigable({14.0, 0.0, 7.0}, 0.5f));
}

// A floating solid box preserves walkable ground beneath it and its top surface above while carving
// geometry trapped inside its volume; non-uniformly scaled solid boxes carve their scaled volume.
TEST_F(NavigationSurfaceTest, FloatingBoxPreservesWalkableGroundBelowAndTopAbove)
{
    Testing::CreateGroundPlane(*world);
    // 12 x 8 x 3 m floating bridge spanning y in [3, 6] at z = -10, with a platform trapped inside at y = 3.5.
    CreateBoxCollider(Physics::MotionType::Static, 0.0f, 4.5f, -10.0f, 6.0f, 1.5f, 4.0f);
    CreateCubeMesh(0.0f, 3.45f, -10.0f, 10.0f, 0.1f, 6.0f);

    // Non-uniformly scaled unit box collider (12 x 3 x 8 m) sitting on y in [0, 3] at z = +10.
    auto scaled = CreateBoxCollider(Physics::MotionType::Static, 0.0f, 1.5f, 10.0f, 0.5f, 0.5f, 0.5f);
    scaled.Set(Placed(0.0f, 1.5f, 10.0f, 12.0f, 3.0f, 8.0f));
    world->ProcessCommands();

    auto surface = CreateMeshSurface(24.0f);
    BakeAll();

    ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked)
        << Navigation::FormatBakeStatus(SurfaceOf(surface));
    const auto* mesh = ResolveNavigationSurfaceMesh(*world, SurfaceOf(surface));
    ASSERT_NE(mesh, nullptr);

    // Ground beneath floating bridge is navigable and passable straight underneath.
    EXPECT_TRUE(mesh->IsPointNavigable({0.0, 0.0, -10.0}, 0.5f));
    std::vector<Mathematics::WorldPosition> underBridge;
    ASSERT_EQ(FindPath(surface, -10.0f, 0.0f, -10.0f, 10.0f, 0.0f, -10.0f, nullptr, &underBridge),
              Pathfinding::PathStatus::Complete);
    EXPECT_LT(PathLength(underBridge), 21.0f);

    // Bridge top is navigable; trapped interior platform is carved.
    EXPECT_TRUE(mesh->IsPointNavigable({0.0, 6.0, -10.0}, 0.5f));
    float32 bridgeTopY = 0.0f;
    EXPECT_EQ(FindPath(surface, -2.0f, 6.0f, -10.0f, 2.0f, 6.0f, -10.0f, &bridgeTopY),
              Pathfinding::PathStatus::Complete);
    EXPECT_NEAR(bridgeTopY, 6.0f, 0.3f);
    EXPECT_FALSE(mesh->IsPointNavigable({0.0, 3.5, -10.0}, 0.5f));

    // Non-uniformly scaled tall box: carved inside, walkable on top.
    EXPECT_FALSE(mesh->IsPointNavigable({0.0, 0.0, 10.0}, 0.5f));
    EXPECT_TRUE(mesh->IsPointNavigable({0.0, 3.0, 10.0}, 0.5f));
}

// Triggers, non-Static bodies and hollow MeshRenderers do not carve their interior; a Static solid
// collider still carves its interior when its entity carries NavigationSource::Exclude.
TEST_F(NavigationSurfaceTest, NonSolidOrMovingTallBoxesFollowColliderRules)
{
    Testing::CreateGroundPlane(*world);

    auto trigger = CreateBoxCollider(Physics::MotionType::Static, -14.0f, 1.5f, -10.0f, 6.0f, 1.5f, 4.0f);
    world->GetComponentForWrite<Components::PhysicsCollider>(trigger.GetHandle())->isTrigger = true;

    CreateBoxCollider(Physics::MotionType::Dynamic, 14.0f, 1.5f, -10.0f, 6.0f, 1.5f, 4.0f);

    // Hollow MeshRenderer without a collider (e.g. a room or tunnel shell) stays navigable inside.
    CreateCubeMesh(0.0f, 1.5f, -10.0f, 10.0f, 3.0f, 6.0f);

    auto excludedStatic = CreateBoxCollider(Physics::MotionType::Static, 0.0f, 1.5f, 10.0f, 6.0f, 1.5f, 4.0f);
    SetPolicy(excludedStatic, NavigationSourcePolicy::Exclude);
    world->ProcessCommands();

    auto surface = CreateMeshSurface(24.0f);
    BakeAll();

    ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked)
        << Navigation::FormatBakeStatus(SurfaceOf(surface));
    const auto* mesh = ResolveNavigationSurfaceMesh(*world, SurfaceOf(surface));
    ASSERT_NE(mesh, nullptr);

    EXPECT_TRUE(mesh->IsPointNavigable({-14.0, 0.0, -10.0}, 0.5f));
    EXPECT_TRUE(mesh->IsPointNavigable({14.0, 0.0, -10.0}, 0.5f));
    EXPECT_TRUE(mesh->IsPointNavigable({0.0, 0.0, -10.0}, 0.5f));
    EXPECT_FALSE(mesh->IsPointNavigable({0.0, 0.0, 10.0}, 0.5f));
    EXPECT_TRUE(mesh->IsPointNavigable({0.0, 3.0, 10.0}, 0.5f));
}

// A pillar taller than the heightfield span range carves cleanly (x86-64 cvttss2si wraps unclamped
// heights to INT_MIN while arm64 fcvtzs saturates), and a sphere sunk below y = 0 (center y = -15,
// radius = 20) still carves its cross-section at ground level.
TEST_F(NavigationSurfaceTest, ColliderTallerThanTheSpanRangeAndSunkSphereCarveCleanly)
{
    Testing::CreateGroundPlane(*world);

    // Tall vertical pillar whose top exceeds RC_SPAN_MAX_HEIGHT * ch and int32 voxel cast range.
    CreateBoxCollider(Physics::MotionType::Static, -12.0f, 2.5e8f, 0.0f, 4.0f, 2.5e8f, 4.0f);

    // Sphere sunk below ground level (y = -15, radius = 20) whose cross-section at y = 0 stays solid.
    auto deepSphere = world->Create();
    Components::PhysicsBody body{};
    body.motionType = Physics::MotionType::Static;
    deepSphere.Set(body);
    deepSphere.Set(Components::PhysicsCollider{});
    Components::SphereColliderShape sphere{};
    sphere.radius = 20.0f;
    deepSphere.Set(sphere);
    deepSphere.Set(Components::Transform{});
    deepSphere.Set(Placed(12.0f, -15.0f, 0.0f));
    world->ProcessCommands();

    auto surface = CreateMeshSurface(24.0f);
    BakeAll();

    ASSERT_EQ(SurfaceOf(surface).BakePhase, NavigationBakePhase::Baked)
        << Navigation::FormatBakeStatus(SurfaceOf(surface));
    const auto* mesh = ResolveNavigationSurfaceMesh(*world, SurfaceOf(surface));
    ASSERT_NE(mesh, nullptr);

    EXPECT_FALSE(mesh->IsPointNavigable({-12.0, 0.0, 0.0}, 0.5f));
    EXPECT_TRUE(mesh->IsPointNavigable({-20.0, 0.0, 0.0}, 0.5f));
    EXPECT_FALSE(mesh->IsPointNavigable({12.0, 0.0, 0.0}, 0.5f));
    EXPECT_TRUE(mesh->IsPointNavigable({-12.0, 0.0, 12.0}, 0.5f));
}
