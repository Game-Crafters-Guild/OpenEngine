// The terrain in both scene raycast entry points. Scene View selection casts through
// RaycastSceneAll (it needs the whole front-to-back stack for click-through), and a single hit
// through RaycastScene. On both, IncludeTerrain decides whether the terrain is tested, the two
// agree about what the ray hit, and a mesh flush with the terrain answers before it.

#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "PageStreaming/GeneratedHeightPageProvider.h"
#include "PagedTiledTerrain.h"
#include "Scene/SceneRaycast.h"
#include "Scene/SceneTlas.h"
#include "Scene/TerrainPicking.h"
#include "TerrainECS/TerrainPages.h"
#include "TerrainECS/TerrainService.h"

#include <gtest/gtest.h>

#include <cmath>
#include <memory>
#include <vector>

using GameEngine::EngineCore;
using GameEngine::ApplicationConfig;
using GameEngine::ECS::World;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::WorldPosition;
using GameEngine::Mathematics::WorldRay;
using GameEngine::TerrainECS::TerrainService;
using GameEngine::TerrainECS::Test::CreatePagedTiledTerrain;
using GameEngine::TerrainECS::Test::FlatHeightsWithNoFinestPageInTheEast;
using GameEngine::TerrainECS::Test::PagedTiledTerrain;
using GameEngine::TerrainECS::Test::StreamPagesUntilTheCameraPageLands;
using GameEngine::Scene::PickableKind;
using GameEngine::Scene::PickHit;
using GameEngine::Scene::PickOptions;
using GameEngine::Scene::RaycastScene;
using GameEngine::Scene::RaycastSceneAll;

namespace Components = GameEngine::Components;
namespace PageStreaming = GameEngine::PageStreaming;

namespace
{
constexpr float kTerrainSize = 64.0f;
constexpr float kHeightScale = 16.0f;
const Vector3 kDown(0.0f, -1.0f, 0.0f);

// A world holding one planar terrain centred at the origin, flat at y = 0 (CreateTerrain
// zero-fills the heightfield). The engine is initialized because the picking entry points
// reach AssetManager to attach their BVH-invalidation hook.
class SceneRaycastTerrainInclusionTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
    }

    void SetUp() override
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();

        const auto config = GameEngine::Terrain::TerrainConfig::FromSamplesPerMeter(
            kTerrainSize, kTerrainSize, kHeightScale, /*samplesPerMeter*/ 1.0f);
        const GameEngine::TerrainECS::TerrainHandle handle =
            TerrainService::Get().CreateTerrain(config);

        Components::Terrain terrain{};
        terrain.SizeX = kTerrainSize;
        terrain.SizeZ = kTerrainSize;
        terrain.HeightScale = kHeightScale;
        terrain.Domain = Components::TerrainDomain::Planar;
        terrain.TerrainDataHandle = handle.Index;
        terrain.TerrainDataGeneration = handle.Generation;

        m_Terrain = m_World.CreateEntity();
        m_World.AddComponentImmediate(m_Terrain, terrain);
        m_World.AddComponentImmediate(m_Terrain, Components::WorldTransform{});
    }

    void TearDown() override
    {
        GameEngine::Scene::ReleaseSceneTlas(m_World);
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
    }

    // A built-in cube at `center`, scaled per axis by `scale`.
    GameEngine::ECS::EntityHandle CreateCube(const Vector3& center, const Vector3& scale)
    {
        const GameEngine::ECS::EntityHandle cube = m_World.CreateEntity();
        Components::MeshRenderer renderer{};
        renderer.modelAssetGuid.Set(GameEngine::Engine::Renderer::PrimitiveGenerator::CubeGuid());
        m_World.AddComponentImmediate(cube, renderer);
        Components::WorldTransform transform{};
        transform.Basis[0].x = scale.x;
        transform.Basis[1].y = scale.y;
        transform.Basis[2].z = scale.z;
        transform.Position = WorldPosition::FromVector3(center);
        m_World.AddComponentImmediate(cube, transform);
        Components::LocalBounds bounds{};
        bounds.Box.halfExtents = Vector3(0.5f, 0.5f, 0.5f);
        m_World.AddComponentImmediate(cube, bounds);
        return cube;
    }

    // A ray straight down onto the terrain's center.
    static WorldRay DownAtCentre() { return WorldRay{WorldPosition{0.0, 100.0, 0.0}, kDown}; }

    World m_World;
    GameEngine::ECS::EntityHandle m_Terrain{};
};
} // namespace

// The fixture's terrain is hit through RaycastScene, the control for the RaycastSceneAll tests.
TEST_F(SceneRaycastTerrainInclusionTests, RaycastSceneHitsTheTerrain)
{
    const auto result = RaycastScene(DownAtCentre(), m_World, PickOptions{});
    ASSERT_TRUE(result.Hit);
    EXPECT_EQ(result.Best.Kind, PickableKind::Terrain);
    EXPECT_EQ(result.Best.Entity, m_Terrain);
    EXPECT_NEAR(result.Best.Point.Y, 0.0f, 0.1f);
}

// The selection path's entry point hits the terrain.
TEST_F(SceneRaycastTerrainInclusionTests, RaycastSceneAllHitsTheTerrain)
{
    std::vector<PickHit> hits;
    RaycastSceneAll(DownAtCentre(), m_World, hits, PickOptions{});

    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0].Kind, PickableKind::Terrain);
    EXPECT_EQ(hits[0].Entity, m_Terrain);
    EXPECT_NEAR(hits[0].Point.Y, 0.0f, 0.1f);
    EXPECT_NEAR(hits[0].Distance, 100.0f, 0.2f);
}

// IncludeTerrain is what decides, so a caller that wants meshes only still gets meshes only.
TEST_F(SceneRaycastTerrainInclusionTests, RaycastSceneAllHonoursIncludeTerrainFalse)
{
    PickOptions options;
    options.IncludeTerrain = false;

    std::vector<PickHit> hits;
    RaycastSceneAll(DownAtCentre(), m_World, hits, options);
    EXPECT_TRUE(hits.empty());
}

// A terrain-only query is a legitimate query: turning the mesh categories off must not
// short-circuit the cast before terrain is considered.
TEST_F(SceneRaycastTerrainInclusionTests, RaycastSceneAllServesATerrainOnlyQuery)
{
    PickOptions options;
    options.IncludeMeshes = false;
    options.IncludePrimitives = false;

    std::vector<PickHit> hits;
    RaycastSceneAll(DownAtCentre(), m_World, hits, options);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0].Kind, PickableKind::Terrain);
}

// The distance limit holds the ground that stands exactly on it, in both entry points: a ground check of the ray's
// own height finds the ground.
TEST_F(SceneRaycastTerrainInclusionTests, ADownwardRayHitsTheGroundAtExactlyItsMaximumDistance)
{
    PickOptions options;
    options.MaxDistance = 100.0f; // DownAtCentre starts 100 m above the ground
    std::vector<PickHit> hits;
    ASSERT_TRUE(RaycastScene(DownAtCentre(), m_World, options).Hit);
    RaycastSceneAll(DownAtCentre(), m_World, hits, options);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0].Entity, m_Terrain);

    options.MaxDistance = 99.9f;
    EXPECT_FALSE(RaycastScene(DownAtCentre(), m_World, options).Hit);
    RaycastSceneAll(DownAtCentre(), m_World, hits, options);
    EXPECT_TRUE(hits.empty());
}

// The two entry points answer the same question the same way — the nearest hit of the full
// stack is the single best hit.
TEST_F(SceneRaycastTerrainInclusionTests, BothEntryPointsAgreeOnTheNearestHit)
{
    const auto best = RaycastScene(DownAtCentre(), m_World, PickOptions{});
    std::vector<PickHit> hits;
    RaycastSceneAll(DownAtCentre(), m_World, hits, PickOptions{});

    ASSERT_TRUE(best.Hit);
    ASSERT_FALSE(hits.empty());
    EXPECT_EQ(hits.front().Entity, best.Best.Entity);
    EXPECT_EQ(hits.front().Kind, best.Best.Kind);
    EXPECT_NEAR(hits.front().Distance, best.Best.Distance, 1e-3f);
}

// A ray that leaves the footprint reports nothing, so the terrain branch is not a blanket
// "always one hit".
TEST_F(SceneRaycastTerrainInclusionTests, RaycastSceneAllMissesOutsideTheFootprint)
{
    const WorldRay outside{WorldPosition{kTerrainSize * 4.0, 100.0, 0.0}, kDown};

    std::vector<PickHit> hits;
    RaycastSceneAll(outside, m_World, hits, PickOptions{});
    EXPECT_TRUE(hits.empty());
}

// A tiled terrain whose heights have no page source yet (a height store still cooking) is not
// picked: it answers unsampled, never with the height of a tile that happens to be resident.
TEST_F(SceneRaycastTerrainInclusionTests, RaycastSceneMissesATiledTerrainWhoseHeightsHaveNoSourceYet)
{
    GameEngine::TerrainECS::TiledTerrainConfig config{};
    config.WorldSizeX = 2048.0f;
    config.WorldSizeZ = 1024.0f;
    config.HeightScale = kHeightScale;
    config.SamplesPerMeter = 1.0f;
    const auto handle = TerrainService::Get().CreateTiledTerrain(config);
    const auto* tiled = TerrainService::Get().GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    ASSERT_EQ(tiled->Config.TilesPerAxisX, 2u);
    auto* tile = TerrainService::Get().LoadTile(handle, {0, 0});
    ASSERT_NE(tile, nullptr);
    tile->LodState = GameEngine::TerrainECS::TileLodState::Full;
    // The tile's cached range, as the streaming integration sets it with the heights.
    tile->Heightfield().GetMinMax(0, 0, static_cast<GameEngine::int32>(tile->Heightfield().GetWidth()),
                                static_cast<GameEngine::int32>(tile->Heightfield().GetHeight()), tile->CachedMinH,
                                tile->CachedMaxH);

    // The tiled terrain covers [0, 2048] x [0, 1024]: its corner is the tiles' world origin.
    Components::Terrain terrain{};
    terrain.SizeX = config.WorldSizeX;
    terrain.SizeZ = config.WorldSizeZ;
    terrain.HeightScale = kHeightScale;
    terrain.Domain = Components::TerrainDomain::Planar;
    terrain.TiledTerrainHandle = handle.Index;
    terrain.TiledTerrainGeneration = handle.Generation;
    Components::WorldTransform transform{};
    transform.Position.X = config.WorldSizeX * 0.5f;
    transform.Position.Z = config.WorldSizeZ * 0.5f;
    const auto entity = m_World.CreateEntity();
    m_World.AddComponentImmediate(entity, terrain);
    m_World.AddComponentImmediate(entity, transform);

    constexpr float kProbeX = 700.0f;
    constexpr float kProbeZ = 300.0f;
    ASSERT_TRUE(TerrainService::Get().SurfaceQuery(terrain, transform).ContainsXZ({kProbeX, 0.0, kProbeZ}))
        << "the probe is on the footprint, over the resident tile";

    const auto result = RaycastScene(WorldRay{WorldPosition{kProbeX, 1000.0, kProbeZ}, kDown}, m_World, PickOptions{});
    EXPECT_FALSE(result.Hit) << "the pick read the resident tile of a terrain with no page source";
}

namespace
{

// The terrain's transform: centered on its footprint.
Components::WorldTransform TerrainTransform(const Components::Terrain& terrain)
{
    Components::WorldTransform transform{};
    transform.Position.X = terrain.SizeX * 0.5f;
    transform.Position.Z = terrain.SizeZ * 0.5f;
    return transform;
}

// The terrain's entity, centered on its footprint.
GameEngine::ECS::EntityHandle AddTerrainEntity(World& world, const Components::Terrain& terrain)
{
    const auto entity = world.CreateEntity();
    world.AddComponentImmediate(entity, terrain);
    world.AddComponentImmediate(entity, TerrainTransform(terrain));
    return entity;
}

// The height tile `tileX` of `paged` holds at world (x, z): the tile is loaded at full detail.
float SampleLoadedTile(TerrainService& service, const PagedTiledTerrain& paged, GameEngine::int32 tileX, float x, float z)
{
    using namespace GameEngine::TerrainECS;
    TerrainTileData* tile = service.LoadTile(paged.Tiled, {tileX, 0});
    EXPECT_NE(tile, nullptr);
    tile->LodState = TileLodState::Full;
    const TiledTerrainData& tiled = *service.GetTiledTerrainData(paged.Tiled);
    const float tileSize = tiled.Config.TileWorldSize;
    const float tileOriginX = tiled.Corner().Float32X() + static_cast<float>(tileX) * tileSize;
    return tile->Heightfield().SampleBilinear((x - tileOriginX) / tileSize, (z - tiled.Corner().Float32Z()) / tileSize) *
           kHeightScale;
}

// A ray straight down at (x, z).
WorldRay DownAt(float x, float z)
{
    return WorldRay{WorldPosition{x, 1000.0, z}, kDown};
}

} // namespace

// A paged tiled terrain is picked on its CPU height pages, also where its tile is not resident:
// the pick lands on the height the tile would hold (the generated pages' level 0 is the tile fill).
TEST_F(SceneRaycastTerrainInclusionTests, RaycastSceneHitsAPagedTiledTerrainWhereItsTileIsNotResident)
{
    using namespace GameEngine::TerrainECS;
    TerrainService& service = TerrainService::Get();
    const PagedTiledTerrain paged = CreatePagedTiledTerrain(service, 2048.0f, 1024.0f, kHeightScale);
    constexpr float kProbeX = 1500.0f;
    constexpr float kProbeZ = 300.0f;
    const float expected = SampleLoadedTile(service, paged, 1, kProbeX, kProbeZ);
    service.UnloadTile(paged.Tiled, {1, 0});
    ASSERT_TRUE(StreamPagesUntilTheCameraPageLands(service, paged, Vector3(kProbeX, 50.0f, kProbeZ)));

    const auto entity = AddTerrainEntity(m_World, paged.Component);
    const auto result = RaycastScene(DownAt(kProbeX, kProbeZ), m_World, PickOptions{});
    ASSERT_TRUE(result.Hit) << "the pick misses a paged terrain whose tile is not resident";
    EXPECT_EQ(result.Best.Entity, entity);
    EXPECT_NEAR(result.Best.Point.Y, expected, 0.1f);
}

// Past the CPU window, a paged terrain is picked at its finest height, not on the coarser pinned
// page: a hit on a coarse page fetches the finest page under it and marches again. 400 m from the
// camera the pinned level is off by more than the tile's own height error.
TEST_F(SceneRaycastTerrainInclusionTests, RaycastSceneHitsAPagedTiledTerrainAtItsFinestHeightOutsideTheCpuWindow)
{
    using namespace GameEngine::TerrainECS;
    TerrainService& service = TerrainService::Get();
    PagedTiledTerrain paged = CreatePagedTiledTerrain(service, 2048.0f, 1024.0f, kHeightScale);
    paged.Request.GpuPages = false; // only the CPU windows want level 0: the GPU fetches none there
    // Between the level-0 samples: on a coarse lattice point a coarser level holds the same sample.
    constexpr float kProbeX = 1501.5f;
    constexpr float kProbeZ = 301.5f;
    const float expected = SampleLoadedTile(service, paged, 1, kProbeX, kProbeZ);
    const Vector3 camera(kProbeX - 400.0f, 50.0f, kProbeZ);
    ASSERT_TRUE(StreamPagesUntilTheCameraPageLands(service, paged, camera));
    SurfaceHeightSample coarse;
    ASSERT_TRUE(service.SurfaceQuery(paged.Component, TerrainTransform(paged.Component))
                    .SampleHeight(WorldPosition{kProbeX, 0.0, kProbeZ}, SurfaceHeightPolicy::AcceptCoarse, coarse));
    ASSERT_EQ(coarse.Detail, SurfaceHeightDetail::Coarse) << "the probe is outside every CPU window";
    ASSERT_GT(std::abs(coarse.Height - expected), 0.1f) << "the coarse page must miss by more than the tolerance";

    const auto entity = AddTerrainEntity(m_World, paged.Component);
    const auto result = RaycastScene(DownAt(kProbeX, kProbeZ), m_World, PickOptions{});
    ASSERT_TRUE(result.Hit);
    EXPECT_EQ(result.Best.Entity, entity);
    EXPECT_NEAR(result.Best.Point.Y, expected, 0.1f) << "the coarse page answered: " << coarse.Height;
    EXPECT_FALSE(result.Best.CoarseHeight) << "the hit read the finest page and still reports a coarse height";
    SurfaceHeightSample finest;
    EXPECT_TRUE(service.SurfaceQuery(paged.Component, TerrainTransform(paged.Component))
                    .SampleHeight(WorldPosition{kProbeX, 0.0, kProbeZ}, SurfaceHeightPolicy::RequireFinest, finest))
        << "the pick fetched the finest page under its hit";
}

// A pick that asks for the loaded heights lands on the coarser page past the CPU window, says
// that its height is coarse, and fetches no page: a display casts many rays and must load nothing.
TEST_F(SceneRaycastTerrainInclusionTests, APickOfTheLoadedHeightsLoadsNoPageOutsideTheCpuWindow)
{
    using namespace GameEngine::TerrainECS;
    TerrainService& service = TerrainService::Get();
    PagedTiledTerrain paged = CreatePagedTiledTerrain(service, 2048.0f, 1024.0f, kHeightScale);
    paged.Request.GpuPages = false; // only the CPU windows want level 0: the GPU fetches none there
    constexpr float kProbeX = 1501.5f;
    constexpr float kProbeZ = 301.5f;
    ASSERT_TRUE(StreamPagesUntilTheCameraPageLands(service, paged, Vector3(kProbeX - 400.0f, 50.0f, kProbeZ)));
    const SurfaceHeightQuery query = service.SurfaceQuery(paged.Component, TerrainTransform(paged.Component));
    SurfaceHeightSample coarse;
    ASSERT_TRUE(query.SampleHeight(WorldPosition{kProbeX, 0.0, kProbeZ}, SurfaceHeightPolicy::AcceptCoarse, coarse));
    ASSERT_EQ(coarse.Detail, SurfaceHeightDetail::Coarse) << "the probe is outside every CPU window";

    const auto entity = AddTerrainEntity(m_World, paged.Component);
    PickOptions options;
    options.TerrainHeights = GameEngine::Scene::TerrainPickHeights::Loaded;
    const auto result = RaycastScene(DownAt(kProbeX, kProbeZ), m_World, options);
    ASSERT_TRUE(result.Hit);
    EXPECT_EQ(result.Best.Entity, entity);
    EXPECT_TRUE(result.Best.CoarseHeight) << "the hit does not say that its height is coarse";
    EXPECT_NEAR(result.Best.Point.Y, coarse.Height, 0.1f);
    SurfaceHeightSample finest;
    EXPECT_FALSE(query.SampleHeight(WorldPosition{kProbeX, 0.0, kProbeZ}, SurfaceHeightPolicy::RequireFinest, finest))
        << "the pick fetched the finest page under its hit";
}

// The normal of a hit beside a page's edge reads the next page too. A pick loads that page, so its normal is the one
// that stands; a pick of the loaded heights says that it read a coarse page, though the page under the hit is finest.
TEST_F(SceneRaycastTerrainInclusionTests, APickBesideAPageEdgeReadsItsNormalFromTheFinestPagesOnBothSides)
{
    using namespace GameEngine::TerrainECS;
    TerrainService& service = TerrainService::Get();
    PagedTiledTerrain paged = CreatePagedTiledTerrain(service, 2048.0f, 1024.0f, kHeightScale);
    paged.Request.GpuPages = false; // only the CPU windows want level 0: the GPU fetches none there
    paged.Component.SamplesPerMeter = 1.0f; // the lattice's own: the normal reads 1 m from the hit
    constexpr float kEdgeX = 12.0f * static_cast<float>(GameEngine::PageStreaming::kPageOwnedSamples);
    constexpr float kProbeZ = 301.5f;
    const WorldPosition probe{kEdgeX + 0.5f, 0.0, kProbeZ};
    const WorldPosition across{kEdgeX - 0.5f, 0.0, kProbeZ};
    ASSERT_TRUE(StreamPagesUntilTheCameraPageLands(service, paged, Vector3(kEdgeX - 400.0f, 50.0f, kProbeZ)));
    AddTerrainEntity(m_World, paged.Component);
    ASSERT_TRUE(FetchFinestSurfaceHeightPage(m_World, probe));
    SurfaceHeightSample sample;
    ASSERT_TRUE(ResolveSurfaceHeightQuery(m_World, probe).SampleHeight(probe, SurfaceHeightPolicy::RequireFinest, sample));
    ASSERT_FALSE(ResolveSurfaceHeightQuery(m_World, across).SampleHeight(across, SurfaceHeightPolicy::RequireFinest, sample))
        << "the page across the edge is loaded: the case is void";

    PickOptions loadedHeights;
    loadedHeights.TerrainHeights = GameEngine::Scene::TerrainPickHeights::Loaded;
    const auto loaded = RaycastScene(DownAt(kEdgeX + 0.5f, kProbeZ), m_World, loadedHeights);
    ASSERT_TRUE(loaded.Hit);
    EXPECT_TRUE(loaded.Best.CoarseHeight) << "the hit does not say that its normal read a coarse page";

    const auto first = RaycastScene(DownAt(kEdgeX + 0.5f, kProbeZ), m_World, PickOptions{});
    ASSERT_TRUE(first.Hit);
    EXPECT_FALSE(first.Best.CoarseHeight);
    ASSERT_TRUE(FetchFinestSurfaceHeightPage(m_World, across));
    const auto settled = RaycastScene(DownAt(kEdgeX + 0.5f, kProbeZ), m_World, PickOptions{});
    ASSERT_TRUE(settled.Hit);
    ASSERT_GT((settled.Best.WorldNormal - loaded.Best.WorldNormal).Length(), 0.01f)
        << "the coarse page gives the same normal: the case is void";
    EXPECT_NEAR((settled.Best.WorldNormal - first.Best.WorldNormal).Length(), 0.0f, 1.0e-5f)
        << "the first pick kept a normal that the page across the edge changes";
}

// A placement outside the CPU window reads the finest height: the fetch of the level-0 page under a
// coarse answer makes the answer there Finest before the next Update.
TEST_F(SceneRaycastTerrainInclusionTests, AFetchUnderACoarseAnswerMakesTheHeightQueryAnswerFinestThere)
{
    using namespace GameEngine::TerrainECS;
    TerrainService& service = TerrainService::Get();
    PagedTiledTerrain paged = CreatePagedTiledTerrain(service, 2048.0f, 1024.0f, kHeightScale);
    paged.Request.GpuPages = false; // only the CPU windows want level 0: the GPU fetches none there
    const Vector3 probe(1501.5f, 0.0f, 301.5f);
    const WorldPosition probeAt = WorldPosition::FromVector3(probe);
    const float expected = SampleLoadedTile(service, paged, 1, probe.x, probe.z);
    ASSERT_TRUE(StreamPagesUntilTheCameraPageLands(service, paged, Vector3(probe.x - 400.0f, 50.0f, probe.z)));
    AddTerrainEntity(m_World, paged.Component);
    SurfaceHeightSample coarse;
    ASSERT_TRUE(ResolveSurfaceHeightQuery(m_World, probeAt).SampleHeight(probeAt, SurfaceHeightPolicy::AcceptCoarse, coarse));
    ASSERT_EQ(coarse.Detail, SurfaceHeightDetail::Coarse) << "the probe is outside every CPU window";
    ASSERT_GT(coarse.Level, 0u);

    ASSERT_TRUE(FetchFinestSurfaceHeightPage(m_World, probeAt));
    SurfaceHeightSample finest;
    ASSERT_TRUE(ResolveSurfaceHeightQuery(m_World, probeAt).SampleHeight(probeAt, SurfaceHeightPolicy::AcceptCoarse, finest));
    EXPECT_EQ(finest.Detail, SurfaceHeightDetail::Finest);
    EXPECT_EQ(finest.Level, 0u);
    EXPECT_NEAR(finest.Height, expected, 0.1f) << "the coarse page answered: " << coarse.Height;
}

// The finest read under a coarse answer fetches the level-0 page once and answers Finest. A second
// read there answers Finest without a fetch.
TEST_F(SceneRaycastTerrainInclusionTests, TheFinestHeightReadFetchesOnceUnderACoarseAnswer)
{
    using namespace GameEngine::TerrainECS;
    TerrainService& service = TerrainService::Get();
    PagedTiledTerrain paged = CreatePagedTiledTerrain(service, 2048.0f, 1024.0f, kHeightScale);
    paged.Request.GpuPages = false; // only the CPU windows want level 0: the GPU fetches none there
    const Vector3 probe(1501.5f, 0.0f, 301.5f);
    const WorldPosition probeAt = WorldPosition::FromVector3(probe);
    const float expected = SampleLoadedTile(service, paged, 1, probe.x, probe.z);
    ASSERT_TRUE(StreamPagesUntilTheCameraPageLands(service, paged, Vector3(probe.x - 400.0f, 50.0f, probe.z)));
    AddTerrainEntity(m_World, paged.Component);
    SurfaceHeightQuery query = ResolveSurfaceHeightQuery(m_World, probeAt);
    SurfaceHeightSample coarse;
    ASSERT_TRUE(query.SampleHeight(probeAt, SurfaceHeightPolicy::AcceptCoarse, coarse));
    ASSERT_EQ(coarse.Detail, SurfaceHeightDetail::Coarse) << "the probe is outside every CPU window";

    SurfaceHeightSample finest;
    const FinestSurfaceHeightRead first = SampleFinestSurfaceHeight(m_World, probeAt, query, finest);
    EXPECT_TRUE(first.Sampled);
    EXPECT_TRUE(first.Fetched);
    EXPECT_EQ(finest.Detail, SurfaceHeightDetail::Finest);
    EXPECT_EQ(finest.Level, 0u);
    EXPECT_NEAR(finest.Height, expected, 0.1f) << "the coarse page answered: " << coarse.Height;

    const FinestSurfaceHeightRead second = SampleFinestSurfaceHeight(m_World, probeAt, query, finest);
    EXPECT_TRUE(second.Sampled);
    EXPECT_FALSE(second.Fetched) << "a Finest answer fetched again";
}

// Where the store has no level-0 page under a coarse answer, the finest read counts its fetch and
// keeps the coarse answer: a caller with a fetch budget spends one fetch there.
TEST_F(SceneRaycastTerrainInclusionTests, TheFinestHeightReadCountsAFetchThatFindsNoPage)
{
    using namespace GameEngine::TerrainECS;
    TerrainService& service = TerrainService::Get();
    PagedTiledTerrain paged = CreatePagedTiledTerrain(service, 2048.0f, 1024.0f, kHeightScale);
    paged.Request.GpuPages = false; // only the CPU windows want level 0: the GPU fetches none there
    PageStreaming::GeneratedHeightLattice lattice = paged.Request.Source.Generated->Lattice();
    lattice.Source = PageStreaming::GeneratedHeightSource::Function;
    lattice.FunctionRow = FlatHeightsWithNoFinestPageInTheEast;
    lattice.FunctionIdentity = 1;
    paged.Request.Source.Generated = std::make_shared<const PageStreaming::GeneratedHeightPageProvider>(lattice);
    const Vector3 probe(1501.5f, 0.0f, 301.5f);
    const WorldPosition probeAt = WorldPosition::FromVector3(probe);
    ASSERT_TRUE(StreamPagesUntilTheCameraPageLands(service, paged, Vector3(probe.x - 400.0f, 50.0f, probe.z)));
    AddTerrainEntity(m_World, paged.Component);
    const SurfaceHeightQuery query = ResolveSurfaceHeightQuery(m_World, probeAt);
    SurfaceHeightSample coarse;
    ASSERT_TRUE(query.SampleHeight(probeAt, SurfaceHeightPolicy::AcceptCoarse, coarse));
    ASSERT_EQ(coarse.Detail, SurfaceHeightDetail::Coarse) << "the probe is outside every CPU window";

    SurfaceHeightSample sample;
    const FinestSurfaceHeightRead read = SampleFinestSurfaceHeight(m_World, probeAt, query, sample);
    EXPECT_TRUE(read.Sampled);
    EXPECT_TRUE(read.Fetched) << "a fetch that found no page is not counted";
    EXPECT_EQ(sample.Detail, SurfaceHeightDetail::Coarse);
    EXPECT_FALSE(FetchFinestSurfaceHeightPage(m_World, probeAt)) << "the store gives a level-0 page under the probe";
}

// Where no terrain lies under the point, the finest read answers unsampled and fetches nothing.
TEST_F(SceneRaycastTerrainInclusionTests, TheFinestHeightReadWithNoTerrainUnderThePointIsUnsampled)
{
    using namespace GameEngine::TerrainECS;
    const WorldPosition away{5000.0, 0.0, 5000.0};
    SurfaceHeightQuery query = ResolveSurfaceHeightQuery(m_World, away);
    ASSERT_FALSE(query.IsValid());

    SurfaceHeightSample sample;
    const FinestSurfaceHeightRead read = SampleFinestSurfaceHeight(m_World, away, query, sample);
    EXPECT_FALSE(read.Sampled);
    EXPECT_FALSE(read.Fetched);
}

// A cube whose top lies flush with the terrain at y = 0: both entry points answer with the cube,
// RaycastSceneAll with the terrain right behind it.
TEST_F(SceneRaycastTerrainInclusionTests, AMeshFlushWithTheTerrainAnswersBeforeItInBothEntryPoints)
{
    const GameEngine::ECS::EntityHandle cube = CreateCube(Vector3(0.0f, -1.0f, 0.0f), Vector3(2.0f, 2.0f, 2.0f));

    const auto best = RaycastScene(DownAtCentre(), m_World, PickOptions{});
    ASSERT_TRUE(best.Hit);
    EXPECT_EQ(best.Best.Kind, PickableKind::Primitive);
    EXPECT_EQ(best.Best.Entity, cube);

    std::vector<PickHit> hits;
    RaycastSceneAll(DownAtCentre(), m_World, hits, PickOptions{});
    ASSERT_GE(hits.size(), 2u);
    EXPECT_EQ(hits[0].Kind, PickableKind::Primitive);
    EXPECT_EQ(hits[0].Entity, cube);
    EXPECT_EQ(hits[1].Kind, PickableKind::Terrain);
}

// A ray that leaves generated entities out passes through a cube that no scene file holds, to the ground under it, in
// both entry points. By default the ray hits that cube, and it always hits a cube of the scene.
TEST_F(SceneRaycastTerrainInclusionTests, ARayThatLeavesGeneratedEntitiesOutHitsTheGroundUnderThem)
{
    const GameEngine::ECS::EntityHandle piece = CreateCube(Vector3(0.0f, 10.0f, 0.0f), Vector3(2.0f, 2.0f, 2.0f));
    m_World.AddComponentImmediate(piece, Components::RuntimeOnlyEntity{});
    const GameEngine::ECS::EntityHandle prop = CreateCube(Vector3(10.0f, 10.0f, 0.0f), Vector3(2.0f, 2.0f, 2.0f));
    ASSERT_EQ(RaycastScene(DownAtCentre(), m_World, PickOptions{}).Best.Entity, piece);

    PickOptions options;
    options.IncludeGenerated = false;
    EXPECT_EQ(RaycastScene(DownAtCentre(), m_World, options).Best.Entity, m_Terrain);
    std::vector<PickHit> hits;
    RaycastSceneAll(DownAtCentre(), m_World, hits, options);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0].Entity, m_Terrain);
    EXPECT_EQ(RaycastScene(WorldRay{WorldPosition{10.0, 100.0, 0.0}, kDown}, m_World, options).Best.Entity, prop);
    options.RestrictToEntity = piece;
    EXPECT_FALSE(RaycastScene(DownAtCentre(), m_World, options).Hit) << "the restricted ray hit a generated entity";
}

// The distance limit holds a mesh that stands exactly on it, as it holds the ground: a plate laid flush on the ground
// answers before the ground there too.
TEST_F(SceneRaycastTerrainInclusionTests, AMeshFlushWithTheTerrainAnswersBeforeItAtExactlyTheMaximumDistance)
{
    const GameEngine::ECS::EntityHandle plate = CreateCube(Vector3(0.0f, -1.0f, 0.0f), Vector3(2.0f, 2.0f, 2.0f));
    PickOptions options;
    options.MaxDistance = 100.0f; // DownAtCentre starts 100 m above the plate and the ground
    EXPECT_EQ(RaycastScene(DownAtCentre(), m_World, options).Best.Entity, plate);
    std::vector<PickHit> hits;
    RaycastSceneAll(DownAtCentre(), m_World, hits, options);
    ASSERT_EQ(hits.size(), 2u);
    EXPECT_EQ(hits[0].Entity, plate);
    EXPECT_EQ(hits[1].Entity, m_Terrain);

    options.MaxDistance = 99.9f;
    EXPECT_FALSE(RaycastScene(DownAtCentre(), m_World, options).Hit);
}

// The normal of a face under non-uniform scale stays perpendicular to the face. The cube is turned
// 45 degrees about +y and then stretched four times along world x, which shears it into a rhombus
// in the xz plane: the stretched image of a face normal is not perpendicular to the face.
TEST_F(SceneRaycastTerrainInclusionTests, AFaceNormalUnderNonUniformScaleIsPerpendicularToTheFace)
{
    // World = S * R, column-major: the columns are the world images of the local axes.
    const float c = std::sqrt(0.5f);
    const Vector3 axisX(4.0f * c, 0.0f, -c);
    const Vector3 axisY(0.0f, 1.0f, 0.0f);
    const Vector3 axisZ(4.0f * c, 0.0f, c);
    const GameEngine::ECS::EntityHandle cube = m_World.CreateEntity();
    Components::MeshRenderer renderer{};
    renderer.modelAssetGuid.Set(GameEngine::Engine::Renderer::PrimitiveGenerator::CubeGuid());
    m_World.AddComponentImmediate(cube, renderer);
    Components::WorldTransform transform{};
    transform.Basis[0].x = axisX.x;
    transform.Basis[0].z = axisX.z;
    transform.Basis[1].y = axisY.y;
    transform.Basis[2].x = axisZ.x;
    transform.Basis[2].z = axisZ.z;
    transform.Position.Y = 10.0; // above the terrain
    m_World.AddComponentImmediate(cube, transform);
    Components::LocalBounds bounds{};
    bounds.Box.halfExtents = Vector3(0.5f, 0.5f, 0.5f);
    m_World.AddComponentImmediate(cube, bounds);

    // Along -x at z = 0.2: onto the face of local +z, which the local x and y axes span.
    PickOptions options;
    options.IncludeTerrain = false;
    const WorldRay alongMinusX{WorldPosition{20.0, 10.0, 0.2}, Vector3(-1.0f, 0.0f, 0.0f)};
    const auto result = RaycastScene(alongMinusX, m_World, options);
    ASSERT_TRUE(result.Hit);
    ASSERT_EQ(result.Best.Entity, cube);

    const Vector3 n = result.Best.WorldNormal;
    EXPECT_NEAR(n.Length(), 1.0f, 1e-4f);
    EXPECT_NEAR(Vector3::Dot(n, axisX * (1.0f / axisX.Length())), 0.0f, 1e-4f)
        << "the normal (" << n.x << ", " << n.y << ", " << n.z << ") leans along the face";
    EXPECT_NEAR(Vector3::Dot(n, axisY), 0.0f, 1e-4f);
    EXPECT_GT(n.z, 0.0f) << "the normal points into the cube";
}
