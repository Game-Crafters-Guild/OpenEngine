#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "Engine/Rendering/OceanDepthCacheBaker.h"
#include "Mathematics/Vector2.h"
#include "SplineECS/SplineService.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"
#include "PagedTiledTerrain.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>

using namespace GameEngine;
namespace
{

// The finest ground height at world (x, z).
bool SampleGround(const GameEngine::TerrainECS::SurfaceHeightQuery& query, GameEngine::float32 worldX,
                  GameEngine::float32 worldZ, GameEngine::float32& outY)
{
    GameEngine::TerrainECS::SurfaceHeightSample sample;
    if (!query.SampleHeight(GameEngine::Mathematics::WorldPosition{worldX, 0.0, worldZ},
                            GameEngine::TerrainECS::SurfaceHeightPolicy::RequireFinest, sample))
        return false;
    outY = sample.Height;
    return true;
}

// The paged terrain tests' height scale: heights within +/- 40 m.
constexpr GameEngine::float32 kTiledHeightScale = 20.0f;

class OceanSceneTerrainBake : public testing::Test
{
protected:
    ECS::World World;

    static void SetUpTestSuite()
    {
        auto& engine = EngineCore::GetInstance();
        ScriptsConfig scripts;
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        engine.SetScriptsConfig(scripts);
        ApplicationConfig config;
        config.WorkspaceDirectory = (std::filesystem::temp_directory_path() /
            ("ocean-terrain-bake-" + GUID::Generate().ToString())).string();
        std::filesystem::create_directories(config.WorkspaceDirectory);
        ASSERT_TRUE(engine.Initialize(config));
    }

    static void TearDownTestSuite() { EngineCore::GetInstance().Shutdown(); }

    void SetUp() override
    {
        if (!TerrainECS::TerrainService::TryGet())
            TerrainECS::TerrainService::Initialize();
        if (!SplineECS::SplineService::TryGet())
            SplineECS::SplineService::Initialize();
    }

    void TearDown() override
    {
        World.Clear();
        TerrainECS::TerrainService::Shutdown();
        SplineECS::SplineService::Shutdown();
    }

    static Components::WorldTransform At(float x, float y, float z)
    {
        Components::WorldTransform transform;
        transform.Position = Mathematics::WorldPosition{x, y, z};
        return transform;
    }

    TerrainECS::TerrainData* AddTerrain(float sizeX, float sizeZ, float x = 0,
                                      float y = 0, float z = 0)
    {
        Terrain::TerrainConfig config;
        config.HeightmapWidth = config.HeightmapHeight = 65;
        config.WorldSizeX = sizeX;
        config.WorldSizeZ = sizeZ;
        config.HeightScale = 20;
        config.LODLevels = 4;
        auto& service = TerrainECS::TerrainService::Get();
        const auto handle = service.CreateTerrain(config);
        Components::Terrain terrain;
        terrain.SizeX = sizeX;
        terrain.SizeZ = sizeZ;
        terrain.HeightScale = config.HeightScale;
        terrain.BaseSource = Components::TerrainBaseSource::Flat;
        terrain.TerrainDataHandle = handle.Index;
        terrain.TerrainDataGeneration = handle.Generation;
        auto entity = World.CreateEntity();
        World.AddComponentImmediate(entity, terrain);
        World.AddComponentImmediate(entity, At(x, y, z));
        return service.GetTerrainData(handle);
    }

    void AddTerrainEntity(const Components::Terrain& terrain)
    {
        auto entity = World.CreateEntity();
        World.AddComponentImmediate(entity, terrain);
        World.AddComponentImmediate(entity, Components::WorldTransform{});
    }

    Ocean::OceanDepthCacheAsset Bake(const Ocean::OceanDepthCacheBakeDesc& desc,
                                     uint32 expectedSources = 1)
    {
        Ocean::OceanDepthCacheAsset cache;
        Engine::Renderer::OceanSceneDepthBakeStats stats;
        Engine::Renderer::OceanSceneDepthBakeOptions options;
        std::string error;
        EXPECT_TRUE(Engine::Renderer::BakeOceanDepthCacheFromSceneMeshes(
            World, desc, options, cache, &stats, &error)) << error;
        EXPECT_EQ(stats.TerrainSources, expectedSources);
        EXPECT_EQ(stats.MeshSources, 0u);
        EXPECT_EQ(stats.SkippedTerrain, 0u);
        return cache;
    }
};

TEST_F(OceanSceneTerrainBake, CenteredComposedTerrainCoversNegativeWorldCoordinates)
{
    auto* data = AddTerrain(576, 576);
    ASSERT_NE(data, nullptr);
    TerrainECS::FillHeightfieldBaseRegion(data->Heightfield, Components::TerrainBaseSource::Flat,
                                         nullptr, 0, 0, 64, 64);
    data->MarkFullDirty();

    // Compose an ordinary global floor and a lower basin in the southwest using
    // the actual modifier owner, rather than supplying an already-correct bake source.
    Components::TerrainModifierVolume global;
    global.Shape = Components::TerrainVolumeShape::Global;
    Components::TerrainFlattenEffect floor;
    floor.UseVolumeHeight = false;
    floor.TargetHeight = 4;
    floor.Blend = Components::TerrainModifierBlend::Set;
    auto base = World.CreateEntity();
    World.AddComponentImmediate(base, global);
    World.AddComponentImmediate(base, floor);
    World.AddComponentImmediate(base, At(0, 0, 0));

    Components::TerrainModifierVolume circle;
    circle.Radius = 36;
    circle.Falloff = 0;
    circle.Priority = 1;
    floor.TargetHeight = 1;
    auto basin = World.CreateEntity();
    World.AddComponentImmediate(basin, circle);
    World.AddComponentImmediate(basin, floor);
    World.AddComponentImmediate(basin, At(-120, 0, -160));
    TerrainECS::TerrainModifierSystem modifiers;
    modifiers.Update(World, 1.f / 60);

    const auto query = TerrainECS::ResolveSurfaceHeightQuery(World, Mathematics::WorldPosition{-120.0, 0.0, -160.0});
    float height = 0;
    ASSERT_TRUE(SampleGround(query, -120, -160, height));
    ASSERT_NEAR(height, 1, 1e-4f);
    ASSERT_TRUE(SampleGround(query, 120, 160, height));
    ASSERT_NEAR(height, 4, 1e-4f);

    // The affected scene's real cache rectangle lies wholly inside [-288,288]^2.
    Ocean::OceanDepthCacheBakeDesc desc{1024, 1024, -224, -272, 432, 496, 10, 60000};
    const auto cache = Bake(desc);
    ASSERT_TRUE(cache.IsValid());
    const auto& depths = cache.GetDepths();
    EXPECT_EQ(std::count(depths.begin(), depths.end(), desc.DeepWaterDepth), 0);
    EXPECT_NEAR(*std::min_element(depths.begin(), depths.end()), 6, 1e-4f);
    EXPECT_NEAR(*std::max_element(depths.begin(), depths.end()), 9, 1e-4f);
    float depth = 0;
    ASSERT_TRUE(cache.SampleDepth(-120, -160, depth));
    EXPECT_NEAR(depth, 9, 1e-4f);
    ASSERT_TRUE(cache.SampleDepth(120, 160, depth));
    EXPECT_NEAR(depth, 6, 1e-4f);
}

TEST_F(OceanSceneTerrainBake, TranslatedRectangularTerrainPreservesHeightfieldCoordinates)
{
    auto* data = AddTerrain(96, 64, -32, 7, 11);
    ASSERT_NE(data, nullptr);
    for (uint32 z = 0; z < 65; ++z)
        for (uint32 x = 0; x < 65; ++x)
            data->Heightfield.SetSample(x, z, .1f + .2f * x / 64 + .35f * z / 64);

    // Include a border outside every side; it must remain the no-source sentinel.
    Ocean::OceanDepthCacheBakeDesc desc{100, 68, -82, -23, 100, 68, 32, 60000};
    const auto cache = Bake(desc);
    ASSERT_TRUE(cache.IsValid());
    unsigned mismatch = 0;
    for (uint32 z = 0; z < desc.Height; ++z)
        for (uint32 x = 0; x < desc.Width; ++x)
        {
            const float wx = desc.OriginX + (x + .5f) * desc.SizeX / desc.Width;
            const float wz = desc.OriginZ + (z + .5f) * desc.SizeZ / desc.Height;
            const bool inside = wx >= -80 && wx <= 16 && wz >= -21 && wz <= 43;
            const float expected = inside ? 32 - (7 + 20 *
                (.1f + .2f * (wx + 80) / 96 + .35f * (wz + 21) / 64)) : desc.DeepWaterDepth;
            mismatch += std::abs(cache.GetDepths()[z * desc.Width + x] - expected) > 1e-4f;
        }
    EXPECT_EQ(mismatch, 0u);
}

// A MeshRenderer bakes at its world position: the entity's world transform moves the model's
// local quad (y = -3 over x, z in [0, 2]) under the cache rectangle and lowers it 2 m.
TEST_F(OceanSceneTerrainBake, AMeshRendererBakesAtItsWorldTransform)
{
    Mesh quad;
    quad.Vertices.resize(4);
    const Mathematics::Vector2 corners[4] = {{0, 0}, {2, 0}, {2, 2}, {0, 2}};
    for (uint32 i = 0; i < 4; ++i)
    {
        quad.Vertices[i].Position[0] = corners[i].x;
        quad.Vertices[i].Position[1] = -3;
        quad.Vertices[i].Position[2] = corners[i].y;
    }
    quad.Indices = {0, 1, 2, 0, 2, 3};
    auto model = std::make_shared<ModelAsset>(GUID::Generate(), std::filesystem::path("quad.gltf"));
    model->SetMeshesForTest({quad});
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(model->GetGUID(), model);

    Components::MeshRenderer renderer;
    renderer.modelAssetGuid.Set(model->GetGUID());
    const auto entity = World.CreateEntity();
    World.AddComponentImmediate(entity, renderer);
    World.AddComponentImmediate(entity, At(10, -2, 20));

    const Ocean::OceanDepthCacheBakeDesc desc{2, 2, 10, 20, 2, 2, 1, 60000};
    Ocean::OceanDepthCacheAsset cache;
    Engine::Renderer::OceanSceneDepthBakeStats stats;
    std::string error;
    ASSERT_TRUE(Engine::Renderer::BakeOceanDepthCacheFromSceneMeshes(
        World, desc, Engine::Renderer::OceanSceneDepthBakeOptions{}, cache, &stats, &error)) << error;
    EXPECT_EQ(stats.MeshSources, 1u);
    for (const float depth : cache.GetDepths())
        EXPECT_NEAR(depth, 6, 1e-4f);
}

// A paged tiled terrain is baked at its finest height away from every CPU window and where its tile is
// not resident: the bake fetches the finest pages under its area (the generated pages' level 0 is the
// tile fill).
TEST_F(OceanSceneTerrainBake, APagedTiledTerrainBakesItsFinestHeightWhereItsTileIsNotResident)
{
    auto& service = TerrainECS::TerrainService::Get();
    TerrainECS::Test::PagedTiledTerrain paged =
        TerrainECS::Test::CreatePagedTiledTerrain(service, 2048.0f, 1024.0f, kTiledHeightScale);
    paged.Request.GpuPages = false; // only the CPU window wants level 0, and it is far from the bake
    const Ocean::OceanDepthCacheBakeDesc desc{16, 16, 1500, 300, 64, 64, 100, 60000};
    std::vector<float> expected(desc.Width * desc.Height);
    TerrainECS::TerrainTileData* tile = service.LoadTile(paged.Tiled, {1, 0});
    ASSERT_NE(tile, nullptr);
    tile->LodState = TerrainECS::TileLodState::Full;
    const TerrainECS::TiledTerrainData& tiled = *service.GetTiledTerrainData(paged.Tiled);
    const float tileSize = tiled.Config.TileWorldSize;
    for (uint32 z = 0; z < desc.Height; ++z)
        for (uint32 x = 0; x < desc.Width; ++x)
        {
            const float wx = desc.OriginX + (x + .5f) * desc.SizeX / desc.Width;
            const float wz = desc.OriginZ + (z + .5f) * desc.SizeZ / desc.Height;
            const float u = (wx - tiled.Corner().Float32X() - tileSize) / tileSize;
            const float v = (wz - tiled.Corner().Float32Z()) / tileSize;
            expected[z * desc.Width + x] = desc.SeaLevel - tile->Heightfield().SampleBilinear(u, v) * kTiledHeightScale;
        }
    service.UnloadTile(paged.Tiled, {1, 0});
    const Mathematics::Vector3 camera(200, 50, 200);
    ASSERT_TRUE(TerrainECS::Test::StreamPagesUntilTheCameraPageLands(service, paged, camera));
    AddTerrainEntity(paged.Component);

    const auto cache = Bake(desc);
    ASSERT_TRUE(cache.IsValid());
    unsigned mismatch = 0;
    for (std::size_t texel = 0; texel < expected.size(); ++texel)
        mismatch += std::abs(cache.GetDepths()[texel] - expected[texel]) > 0.01f;
    EXPECT_EQ(mismatch, 0u);
}

// A tiled terrain whose pages have no source yet (its height store still cooking) fails the bake and
// reports the texels it could not answer, rather than baking deep water there.
TEST_F(OceanSceneTerrainBake, ATiledTerrainWithNoPageSourceFailsTheBakeAndReportsItsTexels)
{
    auto& service = TerrainECS::TerrainService::Get();
    const TerrainECS::Test::PagedTiledTerrain paged =
        TerrainECS::Test::CreatePagedTiledTerrain(service, 2048.0f, 1024.0f, kTiledHeightScale);
    AddTerrainEntity(paged.Component);
    const Ocean::OceanDepthCacheBakeDesc desc{16, 16, 1500, 300, 64, 64, 100, 60000};
    Ocean::OceanDepthCacheAsset cache;
    Engine::Renderer::OceanSceneDepthBakeStats stats;
    std::string error;
    EXPECT_FALSE(Engine::Renderer::BakeOceanDepthCacheFromSceneMeshes(
        World, desc, Engine::Renderer::OceanSceneDepthBakeOptions{}, cache, &stats, &error));
    EXPECT_EQ(stats.TerrainSources, 1u);
    EXPECT_EQ(stats.UnsampledTerrainTexels, desc.Width * desc.Height);
    EXPECT_NE(error.find("still cooking"), std::string::npos) << error;
}
} // namespace

int main(int argc, char** argv)
{
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
