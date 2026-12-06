// The Scene script API through its generated table, as a C# script calls it, on a headless engine's primary
// world: the nearest hit and every hit in meters from any origin, exact far out, a large mesh hit exactly on the
// first ray, the render layer mask, the terrain switch, and the inputs the calls refuse.
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Rendering/RenderLayerMask.h"
#include "Scene/MeshBvhCache.h"
#include "Scene/SceneTlas.h"
#include "Scripting/ScriptingABI.h"
#include "Scripting/ScriptsConfig.h"
#include "TerrainECS/TerrainService.h"
#include "scripting/Scene.script.gen.h"

#include "PendingBvhGrid.h"

#include <cstdint>
#include <limits>
#include <memory>

#include <gtest/gtest.h>

using namespace GameEngine;
using Scene::Script::SceneHit;
using Scene::Script::SceneHitKind;

namespace
{
constexpr std::uint8_t kIncludeTerrain = 1u;
constexpr std::uint32_t kAllRenderLayers = Scene::Script::kAllRenderLayers;
constexpr float kTolerance = 1.0e-3f;
// Far enough from the world origin that a ray which drops the origin misses every cube.
constexpr double kOriginX = 5000.0;
const Mathematics::WorldPosition kOrigin{kOriginX, 0.0, -5.0};
// 300 km out on X and Z, off the sector grid, where one 32-bit step is 31.25 mm.
const Mathematics::WorldPosition kFarOrigin{300000.012, 0.0, 299999.987};
// A far hit lies this close, in meters, to where it lies exactly.
constexpr double kFarTolerance = 1.0e-4;
const Mathematics::Vector3 kForward(0.0f, 0.0f, 1.0f);
const Mathematics::Vector3 kBackward(0.0f, 0.0f, -1.0f);
const Mathematics::Vector3 kDown(0.0f, -1.0f, 0.0f);

class SceneScriptApplication final : public Application
{
  public:
    using Application::Application;
};

const GE_Scene_Table_v1& Table()
{
    const void* table = nullptr;
    uint32_t size = 0;
    EXPECT_EQ(GE_Scene_GetInterface(GE_Scene_Hash, &table, &size), GE_Result_Ok);
    EXPECT_EQ(size, sizeof(GE_Scene_Table_v1));
    return *static_cast<const GE_Scene_Table_v1*>(table);
}

// A cast through the table, as Scene.RayCast makes it.
bool ScriptRayCast(const Mathematics::WorldPosition& origin, Mathematics::Vector3 direction, SceneHit& hit,
                   float maxDistance = 1000.0f, std::uint32_t renderLayers = kAllRenderLayers,
                   std::uint8_t includeTerrain = kIncludeTerrain)
{
    std::uint8_t found = 0;
    EXPECT_EQ(Table().RayCast(&origin, &direction, &hit, maxDistance, renderLayers, includeTerrain, &found), GE_Result_Ok);
    return found != 0;
}

// A cast through the table, as Scene.RayCastAll makes it; the number of hits.
std::int32_t ScriptRayCastAll(const Mathematics::WorldPosition& origin, Mathematics::Vector3 direction, SceneHit* hits,
                              std::int32_t capacity, float maxDistance = 1000.0f,
                              std::uint32_t renderLayers = kAllRenderLayers)
{
    std::int32_t count = -1;
    EXPECT_EQ(Table().RayCastAll(&origin, &direction, hits, capacity, maxDistance, renderLayers, kIncludeTerrain, &count),
              GE_Result_Ok);
    return count;
}

class SceneScriptApiTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        ScriptsConfig scripts{};
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        EngineCore::GetInstance().SetScriptsConfig(scripts);
        ApplicationConfig config{};
        config.Name = "SceneScriptApiTest";
        config.AssetDirectory = ".";
        config.WorkspaceDirectory = ".";
        config.Headless = true;
        m_Application = std::make_unique<SceneScriptApplication>(config);
        ASSERT_TRUE(m_Application->Initialize());
        m_World = EngineCore::GetInstance().EnsurePrimaryWorld();
        ASSERT_NE(m_World, nullptr);
    }

    void TearDown() override
    {
        if (m_Grid)
        {
            (void)Scene::MeshBvhCache::Instance().GetOrBuild(m_GridGuid, 0, m_Grid->GetMesh(0));
            Scene::MeshBvhCache::Instance().InvalidateAsset(m_GridGuid);
        }
        if (m_World != nullptr)
            Scene::ReleaseSceneTlas(*m_World);
        if (m_OwnsTerrainService)
            TerrainECS::TerrainService::Shutdown();
        if (m_Application)
            m_Application->Shutdown();
        m_Application.reset();
    }

    // A built-in unit cube at `center`, drawn on `layers`.
    ECS::EntityHandle AddCube(const Mathematics::WorldPosition& center, Rendering::RenderLayerMask layers = {})
    {
        const ECS::EntityHandle cube = m_World->CreateEntity();
        Components::WorldTransform transform{};
        transform.Position = center;
        m_World->AddComponentImmediate(cube, transform);
        Components::MeshRenderer renderer{};
        renderer.modelAssetGuid.Set(Engine::Renderer::PrimitiveGenerator::CubeGuid());
        renderer.RenderLayers = layers;
        m_World->AddComponentImmediate(cube, renderer);
        Components::LocalBounds bounds{};
        bounds.Box.halfExtents = Mathematics::Vector3(0.5f, 0.5f, 0.5f);
        m_World->AddComponentImmediate(cube, bounds);
        return cube;
    }

    // A cube on the +Z axis of the test origin, `z` meters ahead of it.
    ECS::EntityHandle AddCubeAhead(float z, Rendering::RenderLayerMask layers = {})
    {
        return AddCube(Mathematics::WorldPosition{kOriginX, 0.0, kOrigin.Z + z}, layers);
    }

    // The grid model of the pending-BVH tests (about 179k triangles, heights within 0.5 m of y = 0), centered
    // on the world origin, with a fresh guid so its picking data is not ready.
    ECS::EntityHandle AddGrid()
    {
        m_Grid = MakeShared<ModelAsset>(m_GridGuid, "scene_script_grid.glb");
        m_Grid->SetMeshesForTest({PendingBvhGrid::MakeGrid()});
        EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(m_GridGuid, m_Grid);
        const ECS::EntityHandle grid = m_World->CreateEntity();
        Components::MeshRenderer renderer{};
        renderer.modelAssetGuid.Set(m_GridGuid);
        m_World->AddComponentImmediate(grid, renderer);
        m_World->AddComponentImmediate(grid, Components::WorldTransform{});
        Components::LocalBounds bounds{};
        bounds.Box.halfExtents =
            Mathematics::Vector3(PendingBvhGrid::kGridSize * 0.5f, 0.5f, PendingBvhGrid::kGridSize * 0.5f);
        m_World->AddComponentImmediate(grid, bounds);
        return grid;
    }

    // A flat planar terrain of 64 m by 64 m at y = 0, centered on the world origin.
    ECS::EntityHandle AddTerrain()
    {
        if (!TerrainECS::TerrainService::IsInitialized())
        {
            TerrainECS::TerrainService::Initialize();
            m_OwnsTerrainService = true;
        }
        constexpr float kSize = 64.0f;
        constexpr float kHeightScale = 16.0f;
        constexpr float kSamplesPerMeter = 1.0f;
        const auto config = Terrain::TerrainConfig::FromSamplesPerMeter(kSize, kSize, kHeightScale, kSamplesPerMeter);
        const TerrainECS::TerrainHandle handle = TerrainECS::TerrainService::Get().CreateTerrain(config);
        Components::Terrain terrain{};
        terrain.SizeX = kSize;
        terrain.SizeZ = kSize;
        terrain.HeightScale = kHeightScale;
        terrain.Domain = Components::TerrainDomain::Planar;
        terrain.TerrainDataHandle = handle.Index;
        terrain.TerrainDataGeneration = handle.Generation;
        const ECS::EntityHandle entity = m_World->CreateEntity();
        m_World->AddComponentImmediate(entity, terrain);
        m_World->AddComponentImmediate(entity, Components::WorldTransform{});
        return entity;
    }

    std::unique_ptr<SceneScriptApplication> m_Application;
    ECS::World* m_World = nullptr;
    const GUID m_GridGuid = GUID::Generate();
    SharedPtr<ModelAsset> m_Grid;
    bool m_OwnsTerrainService = false;
};

} // namespace

TEST_F(SceneScriptApiTest, RayCastFindsTheNearestDrawnCubeInMetersOnTheMaskLayers)
{
    const Rendering::RenderLayerMask layerOne{1u << 1};
    const ECS::EntityHandle nearCube = AddCubeAhead(10.0f, layerOne);
    const ECS::EntityHandle farCube = AddCubeAhead(20.0f);

    SceneHit hit;
    ASSERT_TRUE(ScriptRayCast(kOrigin, Mathematics::Vector3(0.0f, 0.0f, 2.0f), hit)) << "a direction of length 2";
    EXPECT_EQ(hit.Entity, nearCube);
    EXPECT_EQ(hit.Kind, SceneHitKind::Primitive);
    EXPECT_NEAR(hit.Distance, 9.5f, kTolerance) << "meters, not units of the direction's length";
    EXPECT_NEAR(hit.Point.X, kOriginX, kTolerance);
    EXPECT_NEAR(hit.Point.Z, kOrigin.Z + 9.5, kTolerance);
    EXPECT_NEAR(hit.Normal.z, -1.0f, kTolerance);

    SceneHit masked;
    ASSERT_TRUE(ScriptRayCast(kOrigin, kForward, masked, 1000.0f, 1u)) << "the mask of layer 0 passes the layer 1 cube";
    EXPECT_EQ(masked.Entity, farCube);
    EXPECT_NEAR(masked.Distance, 19.5f, kTolerance);

    SceneHit miss;
    EXPECT_FALSE(ScriptRayCast(kOrigin, kBackward, miss)) << "nothing behind the origin";
    EXPECT_EQ(miss.Entity, ECS::EntityHandle{});
    EXPECT_FALSE(ScriptRayCast(kOrigin, kForward, miss, 5.0f)) << "beyond maxDistance";
}

// 300 km out the ray starts at the exact origin: the hit lies on the cube's face to a tenth of a millimeter,
// where a 32-bit origin is off by more than 1 cm.
TEST_F(SceneScriptApiTest, RayCastFromFarOutHitsTheCubeAtItsExactPlace)
{
    const ECS::EntityHandle cube = AddCube(Mathematics::WorldPosition{kFarOrigin.X, kFarOrigin.Y, kFarOrigin.Z + 10.0});

    SceneHit hit;
    ASSERT_TRUE(ScriptRayCast(kFarOrigin, kForward, hit));
    EXPECT_EQ(hit.Entity, cube);
    EXPECT_NEAR(hit.Point.X, kFarOrigin.X, kFarTolerance);
    EXPECT_NEAR(hit.Point.Z, kFarOrigin.Z + 9.5, kFarTolerance);
    EXPECT_NEAR(hit.Distance, 9.5f, kFarTolerance);
}

TEST_F(SceneScriptApiTest, RayCastAllWritesEveryDrawnCubeNearestFirstOnTheMaskLayersAndTheFullCount)
{
    const ECS::EntityHandle farCube = AddCubeAhead(15.0f);
    const ECS::EntityHandle nearCube = AddCubeAhead(5.0f);
    const ECS::EntityHandle middleCube = AddCubeAhead(10.0f);
    AddCubeAhead(7.5f, Rendering::RenderLayerMask{1u << 1});

    SceneHit hits[4];
    ASSERT_EQ(ScriptRayCastAll(kOrigin, kForward, hits, 4, 1000.0f, 1u), 3) << "each cube once; the layer 1 cube passed";
    EXPECT_EQ(hits[0].Entity, nearCube);
    EXPECT_EQ(hits[1].Entity, middleCube);
    EXPECT_EQ(hits[2].Entity, farCube);
    EXPECT_NEAR(hits[0].Distance, 4.5f, kTolerance);
    EXPECT_NEAR(hits[2].Point.Z, kOrigin.Z + 14.5, kTolerance);
    EXPECT_EQ(hits[2].Kind, SceneHitKind::Primitive);
    EXPECT_EQ(ScriptRayCastAll(kOrigin, kForward, hits, 4), 4) << "every layer by default";

    SceneHit two[2];
    EXPECT_EQ(ScriptRayCastAll(kOrigin, kForward, two, 2, 1000.0f, 1u), 3) << "the full count, never a silent truncation";
    EXPECT_EQ(two[0].Entity, nearCube);
    EXPECT_EQ(two[1].Entity, middleCube);
    EXPECT_EQ(ScriptRayCastAll(kOrigin, kForward, nullptr, 0, 1000.0f, 1u), 3) << "an empty buffer asks the count";
    EXPECT_EQ(ScriptRayCastAll(kOrigin, kForward, hits, 4, 12.0f, 1u), 2) << "within maxDistance";
}

TEST_F(SceneScriptApiTest, TheFirstRayAtALargeMeshHitsItsSurfaceNotWhatIsBehindIt)
{
    const ECS::EntityHandle grid = AddGrid();
    const ECS::EntityHandle cubeBelow = AddCube(Mathematics::WorldPosition{3.1, -5.0, -2.7});
    const Mathematics::WorldPosition above{3.1, 50.0, -2.7};

    SceneHit hit;
    ASSERT_TRUE(ScriptRayCast(above, kDown, hit));
    EXPECT_EQ(hit.Entity, grid) << "the first ray passed through the mesh";
    EXPECT_EQ(hit.Kind, SceneHitKind::Mesh);
    EXPECT_NEAR(hit.Point.Y, PendingBvhGrid::SurfaceHeight(3.1f, -2.7f), 0.01);

    Scene::MeshBvhCache::Instance().InvalidateAsset(m_GridGuid);
    SceneHit hits[2];
    ASSERT_EQ(ScriptRayCastAll(above, kDown, hits, 2), 2) << "the first ray after a reload sees the mesh";
    EXPECT_EQ(hits[0].Entity, grid);
    EXPECT_EQ(hits[1].Entity, cubeBelow);
}

TEST_F(SceneScriptApiTest, TheTerrainIsHitWhateverTheMaskAndOnlyWhenIncluded)
{
    const ECS::EntityHandle terrain = AddTerrain();
    const Mathematics::WorldPosition above{0.0, 100.0, 0.0};

    SceneHit hit;
    ASSERT_TRUE(ScriptRayCast(above, kDown, hit, 1000.0f, 0u)) << "a mask of no render layer";
    EXPECT_EQ(hit.Entity, terrain);
    EXPECT_EQ(hit.Kind, SceneHitKind::Terrain);
    EXPECT_NEAR(hit.Distance, 100.0f, 0.1f);

    SceneHit none;
    EXPECT_FALSE(ScriptRayCast(above, kDown, none, 1000.0f, kAllRenderLayers, 0u)) << "includeTerrain false";
}

TEST_F(SceneScriptApiTest, RefusedInputsReturnFalseWithTheHitAtItsDefaultsOrZeroWithTheSpanUntouched)
{
    AddCubeAhead(10.0f);
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float infinity = std::numeric_limits<float>::infinity();
    const Mathematics::WorldPosition nanOrigin{kOriginX, std::numeric_limits<double>::quiet_NaN(), kOrigin.Z};
    const Mathematics::WorldPosition beyondFloat{1.0e300, 0.0, 0.0};
    const Mathematics::WorldPosition beyondSectors{1.0e13, 0.0, 0.0};
    const ECS::EntityHandle sentinel = ECS::EntityHandle::FromBits(0x0000000700000003ull);

    struct Refused
    {
        Mathematics::WorldPosition Origin;
        Mathematics::Vector3 Direction;
        float MaxDistance;
        const char* What;
    };
    const Refused cases[] = {
        {kOrigin, Mathematics::Vector3(0.0f, 0.0f, 0.0f), 1000.0f, "a zero direction"},
        {kOrigin, Mathematics::Vector3(0.0f, 0.0f, 1.0e-20f), 1000.0f, "a direction too short to normalize"},
        {kOrigin, Mathematics::Vector3(0.0f, 0.0f, 1.0e20f), 1000.0f, "a direction too long to normalize"},
        {kOrigin, Mathematics::Vector3(0.0f, nan, 1.0f), 1000.0f, "a NaN direction"},
        {nanOrigin, kForward, 1000.0f, "a NaN origin"},
        {beyondFloat, kForward, 1000.0f, "an origin beyond float"},
        {beyondSectors, kForward, 1000.0f, "an origin outside the sector range"},
        {kOrigin, kForward, 0.0f, "no reach"},
        {kOrigin, kForward, nan, "a NaN reach"},
        {kOrigin, kForward, infinity, "an infinite reach"},
    };
    for (const Refused& refused : cases)
    {
        SceneHit hit;
        hit.Entity = sentinel;
        EXPECT_FALSE(ScriptRayCast(refused.Origin, refused.Direction, hit, refused.MaxDistance)) << refused.What;
        EXPECT_EQ(hit.Entity, ECS::EntityHandle{}) << refused.What << ": the thunk resets the hit";
        SceneHit hits[1];
        hits[0].Entity = sentinel;
        EXPECT_EQ(ScriptRayCastAll(refused.Origin, refused.Direction, hits, 1, refused.MaxDistance), 0) << refused.What;
        EXPECT_EQ(hits[0].Entity, sentinel) << refused.What;
        SceneHit direct;
        direct.Entity = sentinel;
        EXPECT_FALSE(Scene::Script::RayCast(*m_World, refused.Origin, refused.Direction, direct, refused.MaxDistance))
            << refused.What;
        EXPECT_EQ(direct.Entity, ECS::EntityHandle{}) << refused.What << ": the native call resets the hit";
    }
    SceneHit miss;
    miss.Entity = sentinel;
    EXPECT_FALSE(Scene::Script::RayCast(*m_World, kOrigin, kBackward, miss)) << "nothing behind the origin";
    EXPECT_EQ(miss.Entity, ECS::EntityHandle{}) << "a native miss resets the hit";
}
