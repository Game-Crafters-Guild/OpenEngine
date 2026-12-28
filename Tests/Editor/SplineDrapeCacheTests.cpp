#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <numeric>
#include <span>
#include <thread>
#include <vector>

#include "Core/Application.h"
#include "Core/Engine.h"

#include "Components/RuntimeOnlyEntity.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "ECS/ECS.h"
#include "ECS/ECSTemplates.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "PagedTiledTerrain.h"
#include "Scene/SceneTlas.h"
#include "SceneView/SplineTool/SplineDrapeCache.h"
#include "SceneView/SplineTool/SplineDrapePolylines.h"
#include "Scripting/ScriptsConfig.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"
#include "Terrain/TerrainTypes.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainService.h"
#include "WorkerBlocker.h"

using GameEngine::ApplicationConfig;
using GameEngine::EngineCore;
using GameEngine::Editor::SceneTools::kDrapeMaxSamples;
using GameEngine::Editor::SceneTools::kDrapeEditBudget;
using GameEngine::Editor::SceneTools::kDrapePassBudget;
using GameEngine::Editor::SceneTools::kDrapeRaysPerGroup;
using GameEngine::Editor::SceneTools::kDrapeSurfaceLiftMetres;
using GameEngine::Editor::SceneTools::SplineDrapeCache;
using GameEngine::Editor::SceneTools::SplineDrapeSampleCount;
using GameEngine::Mathematics::Matrix4x4;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::WorldPosition;
using GameEngine::SplineECS::SplineService;
using GameEngine::TerrainECS::SurfaceHeightPolicy;
using GameEngine::TerrainECS::SurfaceHeightSample;
using GameEngine::TerrainECS::TerrainService;

namespace Components = GameEngine::Components;

namespace
{

constexpr float kHeightScale = 16.0f;
// Above every height of the test terrains; the conform ray starts above the knot.
constexpr float kKnotY = 200.0f;

// One spline as the cache reads it: its data in the spline service, its component and an entity id.
struct DrapedSpline
{
    GameEngine::SplineECS::SplineHandle Handle{};
    Components::SplineComponent Component{};
    GameEngine::ECS::EntityHandle Entity{};
};

// The clock of the cache under test. It stands still, so a pass stops on its number of rays, unless a test lets each
// look at it take time. Then each piece of work that the cache measures takes one look: the order of the requests, a
// group of rays, the write of a line.
std::chrono::steady_clock::time_point s_Now;
std::chrono::nanoseconds s_TimeOfOneLook{0};
std::chrono::steady_clock::time_point TestClock()
{
    return s_Now += s_TimeOfOneLook;
}

// A drape cache over a world of its own with a terrain service of its own: each test builds its ground.
class SplineDrapeCacheTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            GameEngine::ScriptsConfig scriptsConfig{};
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
        if (!SplineService::IsInitialized())
            SplineService::Initialize();
    }

    void SetUp() override
    {
        s_TimeOfOneLook = std::chrono::nanoseconds{0};
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();
    }

    void TearDown() override
    {
        GameEngine::Scene::ReleaseSceneTlas(m_World);
        TerrainService::Shutdown();
    }

    // A flat terrain at y = 0, `size` meters on a side, centered on `center`, all on the CPU.
    void AddFlatTerrain(float size, const WorldPosition& center = WorldPosition{})
    {
        const auto config = GameEngine::Terrain::TerrainConfig::FromSamplesPerMeter(size, size, kHeightScale, 1.0f);
        const GameEngine::TerrainECS::TerrainHandle handle = TerrainService::Get().CreateTerrain(config);
        Components::Terrain terrain{};
        terrain.SizeX = size;
        terrain.SizeZ = size;
        terrain.HeightScale = kHeightScale;
        terrain.Domain = Components::TerrainDomain::Planar;
        terrain.TerrainDataHandle = handle.Index;
        terrain.TerrainDataGeneration = handle.Generation;
        const auto entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(entity, terrain);
        Components::WorldTransform placed{};
        placed.Position = center;
        m_World.AddComponentImmediate(entity, placed);
        m_LastTerrain = entity;
    }

    // A terrain of 2048 m by 1024 m with noise relief, from x = 0 and z = 0, whose height pages
    // stream: the finest pages are on the CPU around `camera` only.
    void AddPagedTerrain(const Vector3& camera)
    {
        TerrainService& service = TerrainService::Get();
        m_Paged = GameEngine::TerrainECS::Test::CreatePagedTiledTerrain(service, 2048.0f, 1024.0f, kHeightScale);
        m_Paged.Request.GpuPages = false; // only the CPU windows want level 0: the GPU fetches none there
        ASSERT_NO_FATAL_FAILURE(StreamPagesAround(camera));
        Components::WorldTransform transform{};
        transform.Position.X = m_Paged.Component.SizeX * 0.5f;
        transform.Position.Z = m_Paged.Component.SizeZ * 0.5f;
        const auto entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(entity, m_Paged.Component);
        m_World.AddComponentImmediate(entity, transform);
    }

    // Moves the CPU window of the paged terrain to `camera`. No window page stays in flight, so a fetch past the
    // window loads its page now.
    void StreamPagesAround(const Vector3& camera)
    {
        ASSERT_TRUE(
            GameEngine::TerrainECS::Test::StreamPagesUntilTheWindowLands(TerrainService::Get(), m_Paged, camera));
    }

    // East of `from`, the first meter whose finest page is not on the CPU.
    float FirstCoarseXEastOf(const Vector3& from)
    {
        constexpr float kEastEnd = 2000.0f;
        float x = from.x;
        while (x < kEastEnd && ReadsFinestAt(x, from.z))
            x += 1.0f;
        EXPECT_LT(x, kEastEnd) << "every page east of the camera is finest: the case is void";
        return x;
    }

    // Whether the height at (x, z) comes from the terrain's finest page there.
    bool ReadsFinestAt(float x, float z)
    {
        const WorldPosition point = WorldPosition::FromVector3(Vector3(x, 0.0f, z));
        SurfaceHeightSample sample;
        return GameEngine::TerrainECS::ResolveSurfaceHeightQuery(m_World, point)
            .SampleHeight(point, SurfaceHeightPolicy::RequireFinest, sample);
    }

    // The height at (x, z) from the loaded pages.
    float LoadedHeightAt(float x, float z)
    {
        const WorldPosition point = WorldPosition::FromVector3(Vector3(x, 0.0f, z));
        SurfaceHeightSample sample;
        EXPECT_TRUE(GameEngine::TerrainECS::ResolveSurfaceHeightQuery(m_World, point)
                        .SampleHeight(point, SurfaceHeightPolicy::AcceptCoarse, sample));
        return sample.Height;
    }

    // A straight spline of two knots from `from` to `to`.
    DrapedSpline AddSpline(const Vector3& from, const Vector3& to)
    {
        const Vector3 knots[] = {from, to};
        return AddSplineThrough(knots);
    }

    // A linear spline through `knots`.
    DrapedSpline AddSplineThrough(std::span<const Vector3> knots)
    {
        SplineService& splines = *SplineService::TryGet();
        DrapedSpline spline;
        spline.Handle = splines.CreateSpline(GameEngine::Spline::SplineType::Linear, false);
        GameEngine::Spline::SplineData* data = splines.GetSplineData(spline.Handle);
        for (const Vector3& knot : knots)
            data->AddPoint(knot, 1.0f);
        splines.RebuildCache(spline.Handle);
        spline.Component.SplineDataIndex = spline.Handle.Index();
        spline.Component.SplineDataGeneration = spline.Handle.Generation();
        spline.Entity = m_World.CreateEntity();
        return spline;
    }

    // Splines along X from `from`, 1 m apart along Z, whose builds with the width band take the rays of a pass but
    // the last kFirstRays: the next spline, farther from the camera, begins its build with those.
    static constexpr uint32_t kFirstRays = 3u + kDrapePassBudget.Rays % 3u;
    std::vector<DrapedSpline> AddSplinesThatLeaveTheFirstRays(const Vector3& from)
    {
        constexpr uint32_t kMostSamples = 48;
        std::vector<DrapedSpline> splines;
        for (uint32_t samples = (kDrapePassBudget.Rays - kFirstRays) / 3u; samples > 0u;)
        {
            const uint32_t taken = std::min(samples, kMostSamples);
            const Vector3 start = from + Vector3(0.0f, 0.0f, static_cast<float>(splines.size()));
            splines.push_back(AddSpline(start, start + Vector3(static_cast<float>(taken) - 0.5f, 0.0f, 0.0f)));
            EXPECT_EQ(RaysOf(splines.back()), taken);
            samples -= taken;
        }
        return splines;
    }

    // The rays one build of `spline`'s centerline casts. The knots cast none.
    static uint32_t RaysOf(const DrapedSpline& spline)
    {
        const GameEngine::Spline::SplineData& data = *SplineService::TryGet()->GetSplineData(spline.Handle);
        return SplineDrapeSampleCount(data, Matrix4x4::Identity());
    }

    // One pass that draws every spline of `splines` in order, each moved by `offset` from `anchor`; the
    // splines at `selected` are selected and `camera` is in meters from `anchor`. Returns the rays the pass
    // cast and keeps each spline's draped centerline in m_Centers, its knots' stem heights in m_KnotHeights and the
    // points of an edge of its width band in m_BandPoints.
    uint64_t RunPass(std::span<const DrapedSpline> splines, const Vector3& camera,
                     std::span<const size_t> selected = {}, const Vector3& offset = Vector3(0.0f, 0.0f, 0.0f),
                     const WorldPosition& anchor = WorldPosition{}, bool wantEdges = false)
    {
        SplineService& service = *SplineService::TryGet();
        const Matrix4x4 frameM = Matrix4x4::Translation(offset);
        const WorldPosition cameraPosition = anchor + camera;
        const uint64_t before = m_Cache.GetRayCountForTesting();
        m_Centers.clear();
        m_KnotHeights.clear();
        m_BandPoints.clear();
        m_Cache.BeginPass(&cameraPosition);
        for (size_t index = 0; index < splines.size(); ++index)
        {
            const DrapedSpline& spline = splines[index];
            const bool isSelected = std::find(selected.begin(), selected.end(), index) != selected.end();
            m_Cache.Request(m_World, service, spline.Entity, spline.Component, *service.GetSplineData(spline.Handle),
                            anchor, frameM, wantEdges && (isSelected || !m_OnlySelectedShowTheirBand), isSelected);
        }
        m_Cache.CastRays(m_World);
        for (const DrapedSpline& spline : splines)
        {
            const SplineDrapeCache::Drape& drape = m_Cache.DrapeOf(spline.Entity);
            m_Centers.push_back(drape.Polylines.Center);
            m_KnotHeights.push_back(drape.KnotDrapedY);
            m_BandPoints.push_back(drape.Polylines.Left.size());
        }
        return m_Cache.GetRayCountForTesting() - before;
    }

    // Passes with nothing selected until one casts no ray. Returns the rays they cast; each stays within the rays
    // of a pass and of its edits.
    uint64_t RunPassesUntilAtRest(std::span<const DrapedSpline> splines, const Vector3& camera,
                                  const Vector3& offset = Vector3(0.0f, 0.0f, 0.0f), bool wantEdges = false)
    {
        constexpr int kMaxPasses = 1000;
        uint64_t total = 0;
        for (int pass = 0; pass < kMaxPasses; ++pass)
        {
            const uint64_t rays = RunPass(splines, camera, {}, offset, WorldPosition{}, wantEdges);
            EXPECT_LE(rays, kDrapePassBudget.Rays + kDrapeEditBudget.Rays) << "pass " << pass << " went over its rays";
            if (rays == 0u)
                return total;
            total += rays;
        }
        ADD_FAILURE() << "the drapes never came to rest";
        return total;
    }

    // Passes from `anchor`, with the width band on, until `count` of the splines have a drape. The band makes one
    // build of a long spline take more than the rays of a pass.
    void RunPassesUntilDraped(std::span<const DrapedSpline> splines, const Vector3& camera, size_t count,
                              const WorldPosition& anchor = WorldPosition{})
    {
        constexpr int kMaxPasses = 1000;
        for (int pass = 0; pass < kMaxPasses && DrapedCount() < count; ++pass)
            RunPass(splines, camera, {}, Vector3(0.0f, 0.0f, 0.0f), anchor, /*wantEdges=*/true);
        ASSERT_EQ(DrapedCount(), count);
    }

    // A box around `position`, one renderable of the scene TLAS.
    GameEngine::ECS::EntityHandle AddProp(const Vector3& position,
                                          const Vector3& halfExtents = Vector3(1.0f, 1.0f, 1.0f))
    {
        const GameEngine::ECS::EntityHandle prop = m_World.CreateEntity();
        Components::MeshRenderer renderer{};
        renderer.modelAssetGuid.Set(GameEngine::Engine::Renderer::PrimitiveGenerator::CubeGuid());
        m_World.AddComponentImmediate(prop, renderer);
        Components::LocalBounds bounds{};
        bounds.Box.halfExtents = halfExtents;
        m_World.AddComponentImmediate(prop, bounds);
        Components::WorldTransform transform{};
        transform.Position = WorldPosition::FromVector3(position);
        transform.Version = 1u;
        m_World.AddComponentImmediate(prop, transform);
        return prop;
    }

    void MoveProp(GameEngine::ECS::EntityHandle prop, double metersUp)
    {
        auto* transform = m_World.GetComponentForWrite<Components::WorldTransform>(prop);
        transform->Position.Y += metersUp;
        ++transform->Version;
    }

    // Moves the first knot of `spline` to `x`, at its own height and depth.
    static void MoveFirstKnot(const DrapedSpline& spline, float x)
    {
        SplineService& service = *SplineService::TryGet();
        GameEngine::Spline::SplineData& data = *service.GetSplineData(spline.Handle);
        const Vector3 knot = data.Points.front().Position;
        data.SetPointPosition(0u, Vector3(x, knot.y, knot.z));
        service.RebuildCache(spline.Handle);
    }

    // How many of the splines of the last pass have a draped centerline.
    size_t DrapedCount() const
    {
        size_t draped = 0;
        for (const std::vector<Vector3>& center : m_Centers)
            draped += center.empty() ? 0u : 1u;
        return draped;
    }

    // Lays a second flat terrain over the one of AddTwelveLongSplines: every line has new ground.
    static constexpr float kNewGroundY = 5.0f;
    void AddNewGround() { AddFlatTerrain(512.0f, WorldPosition{0.0, kNewGroundY, 0.0}); }

    // Whether both ends of a spline's line lie on the new ground.
    bool LiesOnTheNewGround(size_t index) const
    {
        const std::vector<Vector3>& center = m_Centers[index];
        constexpr float kLineY = kNewGroundY + kDrapeSurfaceLiftMetres;
        return !center.empty() && std::abs(center.front().y - kLineY) < 0.01f &&
               std::abs(center.back().y - kLineY) < 0.01f;
    }

    // Twelve parallel splines of 300 m along X, 10 m apart from z = 0 to z = 110 in meters from `anchor`,
    // over a flat terrain: each build casts the sample cap's rays, and with the band three times as many, which take
    // several passes.
    std::vector<DrapedSpline> AddTwelveLongSplines(const WorldPosition& anchor = WorldPosition{})
    {
        AddFlatTerrain(512.0f, anchor);
        std::vector<DrapedSpline> splines;
        for (int lane = 0; lane < 12; ++lane)
        {
            const float z = static_cast<float>(lane) * 10.0f;
            splines.push_back(AddSpline(Vector3(-150.0f, kKnotY, z), Vector3(150.0f, kKnotY, z)));
        }
        return splines;
    }

    GameEngine::ECS::World m_World;
    GameEngine::ECS::EntityHandle m_LastTerrain{};
    GameEngine::TerrainECS::Test::PagedTiledTerrain m_Paged;
    SplineDrapeCache m_Cache{&TestClock};
    std::vector<std::vector<Vector3>> m_Centers;
    std::vector<std::vector<float>> m_KnotHeights;
    std::vector<size_t> m_BandPoints;
    // The band as the Scene View asks for it: for the selected splines alone.
    bool m_OnlySelectedShowTheirBand = false;
};

// A camera over the last of the twelve long splines.
const Vector3 kCameraOverTheLastSpline(0.0f, 50.0f, 110.0f);

// With nothing changed, a second pass casts no ray. An edit of one spline builds that spline only.
TEST_F(SplineDrapeCacheTests, ASteadyPassCastsNoRayAndAnEditBuildsOnlyItsSpline)
{
    AddFlatTerrain(128.0f);
    const std::vector<DrapedSpline> splines = {AddSpline(Vector3(-20.0f, kKnotY, 0.0f), Vector3(20.0f, kKnotY, 0.0f)),
                                               AddSpline(Vector3(-20.0f, kKnotY, 5.0f), Vector3(10.0f, kKnotY, 5.0f)),
                                               AddSpline(Vector3(-20.0f, kKnotY, 9.0f), Vector3(0.0f, kKnotY, 9.0f))};
    const Vector3 camera(0.0f, 30.0f, -40.0f);

    EXPECT_EQ(RunPassesUntilAtRest(splines, camera), RaysOf(splines[0]) + RaysOf(splines[1]) + RaysOf(splines[2]));
    ASSERT_EQ(DrapedCount(), splines.size()) << "positive control: every spline has a drape";
    EXPECT_NEAR(m_Centers[0].front().y, kDrapeSurfaceLiftMetres, 0.01f) << "the drape does not lie on the ground";
    EXPECT_EQ(RunPass(splines, camera), 0u) << "a pass with nothing changed cast rays";
    EXPECT_EQ(RunPass(splines, camera), 0u);

    SplineService& service = *SplineService::TryGet();
    service.GetSplineData(splines[1].Handle)->SetPointPosition(1u, Vector3(12.0f, kKnotY, 5.0f));
    service.RebuildCache(splines[1].Handle);
    EXPECT_EQ(RunPass(splines, camera), RaysOf(splines[1])) << "the edit of one spline built other splines";
    EXPECT_NEAR(m_Centers[1].back().x, 12.0f, 0.01f) << "the edited spline's drape is not at its new end";
    EXPECT_EQ(RunPass(splines, camera), 0u);
}

// Splines that need more rays than a pass has go on in the next passes: no pass goes over its rays, also when
// the builds do not end with a pass.
TEST_F(SplineDrapeCacheTests, NoPassCastsMoreThanItsRays)
{
    AddFlatTerrain(512.0f);
    std::vector<DrapedSpline> splines;
    uint64_t expected = 0;
    for (const float z : {0.0f, 10.0f, 20.0f})
    {
        splines.push_back(AddSpline(Vector3(-100.0f, kKnotY, z), Vector3(100.0f, kKnotY, z)));
        expected += RaysOf(splines.back());
    }
    ASSERT_NE(expected % kDrapePassBudget.Rays, 0u) << "the builds end with a pass: the case is void";

    uint64_t total = 0;
    for (uint64_t pass = 0; pass < expected / kDrapePassBudget.Rays; ++pass)
    {
        const uint64_t rays = RunPass(splines, Vector3(0.0f, 50.0f, -40.0f));
        ASSERT_LE(rays, kDrapePassBudget.Rays) << "pass " << pass;
        total += rays;
    }
    EXPECT_LT(DrapedCount(), splines.size()) << "positive control: the last build is not complete";
    total += RunPassesUntilAtRest(splines, Vector3(0.0f, 50.0f, -40.0f));
    EXPECT_EQ(total, expected) << "a build cast a ray twice or dropped one";
    EXPECT_EQ(DrapedCount(), splines.size());
}

// Many splines that change in one frame (a scene that opens, a world that comes back from Play) do not build in
// one frame: the nearest to the camera builds first, then the next one.
TEST_F(SplineDrapeCacheTests, ManyChangedSplinesBuildOverSeveralPassesNearestFirst)
{
    const std::vector<DrapedSpline> splines = AddTwelveLongSplines();

    EXPECT_EQ(RunPass(splines, kCameraOverTheLastSpline, {}, Vector3(0.0f, 0.0f, 0.0f), WorldPosition{},
                      /*wantEdges=*/true),
              kDrapePassBudget.Rays);
    ASSERT_EQ(DrapedCount(), 0u) << "one pass has the rays of a whole build: the case is void";

    ASSERT_NO_FATAL_FAILURE(RunPassesUntilDraped(splines, kCameraOverTheLastSpline, 1u));
    EXPECT_FALSE(m_Centers.back().empty()) << "the spline under the camera was not the first";
    ASSERT_NO_FATAL_FAILURE(RunPassesUntilDraped(splines, kCameraOverTheLastSpline, 2u));
    EXPECT_FALSE(m_Centers[splines.size() - 2u].empty()) << "the spline beside it was not the second";

    RunPassesUntilAtRest(splines, kCameraOverTheLastSpline, Vector3(0.0f, 0.0f, 0.0f), /*wantEdges=*/true);
    EXPECT_EQ(DrapedCount(), splines.size()) << "a spline never got its build";
}

// New ground under a drape (a height page lands while the camera moves) is no edit: also the selected spline
// follows it within the rays of a pass, and every line stays on screen until its new one is complete.
TEST_F(SplineDrapeCacheTests, DrapesKeepTheirLineWhileTheyFollowNewGround)
{
    const std::vector<DrapedSpline> splines = AddTwelveLongSplines();
    const size_t selected[] = {0u};
    RunPassesUntilAtRest(splines, kCameraOverTheLastSpline);
    ASSERT_EQ(DrapedCount(), splines.size());

    AddNewGround();
    const uint64_t passes = splines.size() * kDrapeMaxSamples / kDrapePassBudget.Rays;
    for (uint64_t pass = 0; pass < passes; ++pass)
    {
        ASSERT_LE(RunPass(splines, kCameraOverTheLastSpline, selected), kDrapePassBudget.Rays) << "pass " << pass;
        ASSERT_EQ(DrapedCount(), splines.size()) << "a line vanished while it waited, pass " << pass;
        for (const std::vector<Vector3>& center : m_Centers)
        {
            const float y = center.front().y - kDrapeSurfaceLiftMetres;
            ASSERT_TRUE(std::abs(y) < 0.01f || std::abs(y - kNewGroundY) < 0.01f) << "a line lies on no ground: " << y;
        }
    }
    EXPECT_EQ(RunPass(splines, kCameraOverTheLastSpline, selected), 0u);
    for (const std::vector<Vector3>& center : m_Centers)
        EXPECT_NEAR(center.back().y, kNewGroundY + kDrapeSurfaceLiftMetres, 0.01f);
}

// The width band adds two edges to the drape. A spline that stops showing it keeps its centerline and casts
// no ray.
TEST_F(SplineDrapeCacheTests, HidingTheWidthBandCastsNoRay)
{
    AddFlatTerrain(512.0f);
    const std::vector<DrapedSpline> splines = {
        AddSpline(Vector3(-50.0f, kKnotY, 0.0f), Vector3(50.0f, kKnotY, 0.0f))};
    const Vector3 camera(0.0f, 50.0f, -40.0f);
    const Vector3 noOffset(0.0f, 0.0f, 0.0f);
    EXPECT_EQ(RunPassesUntilAtRest(splines, camera), RaysOf(splines[0]));
    EXPECT_EQ(RunPassesUntilAtRest(splines, camera, noOffset, /*wantEdges=*/true), 3u * RaysOf(splines[0]));
    EXPECT_EQ(RunPass(splines, camera), 0u);
    EXPECT_EQ(DrapedCount(), 1u);
}

// Warm passes allocate nothing: at rest, in an edit of splines that share its rays, and while they build over several
// passes, also in a world with a generated piece.
TEST_F(SplineDrapeCacheTests, WarmPassesAllocateNothing)
{
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    const std::vector<DrapedSpline> splines = AddTwelveLongSplines();
    m_World.AddComponentImmediate(m_World.CreateEntity(), Components::RuntimeOnlyEntity{});
    RunPassesUntilAtRest(splines, kCameraOverTheLastSpline);
    for (const float x : {-140.0f, -145.0f})
    {
        for (const DrapedSpline& spline : splines)
            MoveFirstKnot(spline, x);
        RunPassesUntilAtRest(splines, kCameraOverTheLastSpline);
    }
    for (const DrapedSpline& spline : splines)
        MoveFirstKnot(spline, -150.0f);

    const uint64_t rays = m_Cache.GetRayCountForTesting();
    SplineService& service = *SplineService::TryGet();
    const WorldPosition cameraPosition = WorldPosition{} + kCameraOverTheLastSpline;
    // The cache runs on this thread alone; the engine's own workers can allocate at any time.
    GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
    for (uint32_t pass = 0; pass <= 1u + splines.size() * kDrapeMaxSamples / kDrapePassBudget.Rays; ++pass)
    {
        m_Cache.BeginPass(&cameraPosition);
        for (const DrapedSpline& spline : splines)
            m_Cache.Request(m_World, service, spline.Entity, spline.Component, *service.GetSplineData(spline.Handle),
                            WorldPosition{}, Matrix4x4::Identity(), /*wantEdges=*/false, /*selected=*/false);
        m_Cache.CastRays(m_World);
    }
    EXPECT_EQ(scope.Count(), 0u);
    EXPECT_GE(m_Cache.GetRayCountForTesting() - rays, splines.size() * RaysOf(splines[0]))
        << "positive control: the edits built";
}

// 300 km out a 32-bit world value steps by 31.25 mm: the splines' anchor and the camera stand there.
const WorldPosition kFarAnchor{300032.0, 0.0, 300032.0};

// Far from the world origin the splines that wait also build nearest to the camera first: the order reads
// the camera in meters from each spline's anchor. A camera over a middle spline tells it from the order
// that the camera's world position gives, which puts the last spline first.
TEST_F(SplineDrapeCacheTests, SplinesThatWaitFarFromTheOriginBuildNearestFirst)
{
    const std::vector<DrapedSpline> splines = AddTwelveLongSplines(kFarAnchor);
    constexpr size_t kUnderTheCamera = 6u;
    const Vector3 camera(0.0f, 50.0f, static_cast<float>(kUnderTheCamera) * 10.0f);

    ASSERT_NO_FATAL_FAILURE(RunPassesUntilDraped(splines, camera, 1u, kFarAnchor));
    EXPECT_FALSE(m_Centers[kUnderTheCamera].empty()) << "the spline under the camera was not the first";
}

// A spline of many knots casts no ray for its knots: their stems end on the drawn centerline. So one
// build casts the rays of its centerline.
TEST_F(SplineDrapeCacheTests, ASplineOfManyKnotsCastsTheRaysOfItsCenterline)
{
    AddFlatTerrain(512.0f);
    constexpr size_t kKnotCount = 2000;
    std::vector<Vector3> knots;
    for (size_t knot = 0; knot < kKnotCount; ++knot)
        knots.emplace_back(-150.0f + 300.0f * static_cast<float>(knot) / static_cast<float>(kKnotCount - 1u), kKnotY,
                           0.0f);
    const std::vector<DrapedSpline> splines = {AddSplineThrough(knots)};

    EXPECT_LE(RunPassesUntilAtRest(splines, Vector3(0.0f, 50.0f, -40.0f)), kDrapeMaxSamples)
        << "one build cast more rays than its centerline";
    ASSERT_EQ(DrapedCount(), 1u);
    ASSERT_EQ(m_KnotHeights[0].size(), kKnotCount) << "the build gave no stem height for each knot";
    for (const float height : m_KnotHeights[0])
        EXPECT_NEAR(height, kDrapeSurfaceLiftMetres, 0.01f) << "a stem does not end on the drawn line";
}

// A knot's stem ends on the drawn centerline at the knot's arc distance. With no ground the line keeps
// its authored altitudes, so on a straight slope with spans of two lengths each stem ends at its knot.
TEST_F(SplineDrapeCacheTests, AKnotStemEndsOnTheDrawnLineAtTheKnotsArcDistance)
{
    const Vector3 knots[] = {Vector3(-100.0f, 0.0f, 0.0f), Vector3(-30.0f, 7.0f, 0.0f), Vector3(100.0f, 20.0f, 0.0f)};
    const std::vector<DrapedSpline> splines = {AddSplineThrough(knots)};
    RunPassesUntilAtRest(splines, Vector3(0.0f, 50.0f, -40.0f));
    ASSERT_EQ(m_KnotHeights[0].size(), std::size(knots));
    for (size_t knot = 0; knot < std::size(knots); ++knot)
        EXPECT_NEAR(m_KnotHeights[0][knot], knots[knot].y, 0.01f) << "the stem of knot " << knot << " leaves the line";
}

// The selected spline builds in the pass that finds it changed, also while other splines wait and
// after the pass spent its rays: an edit shows in its frame.
TEST_F(SplineDrapeCacheTests, TheSelectedSplineBuildsInThePassOfItsEditWhileOthersWait)
{
    const std::vector<DrapedSpline> splines = AddTwelveLongSplines();
    const DrapedSpline& selected = splines.back();
    const size_t selectedIndex[] = {splines.size() - 1u};
    ASSERT_LE(RaysOf(selected), kDrapeEditBudget.Rays);

    const uint64_t first = RunPass(splines, kCameraOverTheLastSpline, selectedIndex);
    EXPECT_FALSE(m_Centers.back().empty()) << "the selected spline waited behind the splines before it";
    EXPECT_LE(first, kDrapePassBudget.Rays + RaysOf(selected));
    ASSERT_LT(DrapedCount(), splines.size()) << "positive control: other splines wait";

    SplineService& service = *SplineService::TryGet();
    service.GetSplineData(selected.Handle)->SetPointPosition(0u, Vector3(-140.0f, kKnotY, 110.0f));
    service.RebuildCache(selected.Handle);
    RunPass(splines, kCameraOverTheLastSpline, selectedIndex);
    ASSERT_FALSE(m_Centers.back().empty()) << "the edited selected spline lost its drape for a frame";
    EXPECT_NEAR(m_Centers.back().front().x, -140.0f, 0.01f) << "the drape does not show the edit in its pass";
}

// Two selected splines that a drag moves in each pass lie on the ground in each of them, also in its first pass and
// with the width band on, and the splines that wait for new ground get it. At rest the two take the rest of their rays.
TEST_F(SplineDrapeCacheTests, TwoSplinesDraggedTogetherStayOnTheGroundAndTheOthersGetTheirRays)
{
    const std::vector<DrapedSpline> splines = AddTwelveLongSplines();
    const Vector3 noOffset(0.0f, 0.0f, 0.0f);
    const uint32_t wholeBuild = 3u * RaysOf(splines[0]);
    ASSERT_GT(2u * wholeBuild, kDrapeEditBudget.Rays) << "the two edits do not have to share: the case is void";
    RunPassesUntilAtRest(splines, kCameraOverTheLastSpline, noOffset, /*wantEdges=*/true);
    const size_t dragged[] = {0u, 1u};
    ASSERT_EQ(RunPass(splines, kCameraOverTheLastSpline, dragged, noOffset, WorldPosition{}, /*wantEdges=*/true), 0u);
    AddNewGround();

    const auto passes = static_cast<uint32_t>(splines.size()) * wholeBuild / kDrapePassBudget.Rays;
    for (uint32_t pass = 0; pass < passes; ++pass)
    {
        const float x = -150.0f + 0.1f * static_cast<float>(pass + 1u);
        for (const size_t index : dragged)
            MoveFirstKnot(splines[index], x);
        const uint64_t rays =
            RunPass(splines, kCameraOverTheLastSpline, dragged, noOffset, WorldPosition{}, /*wantEdges=*/true);
        ASSERT_LE(rays, kDrapePassBudget.Rays + kDrapeEditBudget.Rays) << "pass " << pass;
        for (const size_t index : dragged)
        {
            ASSERT_TRUE(LiesOnTheNewGround(index)) << "dragged spline " << index << " hangs in the air, pass " << pass;
            ASSERT_NEAR(m_Centers[index].front().x, x, 0.001f) << "it shows no edit of pass " << pass;
        }
    }
    for (size_t index = 2u; index < splines.size(); ++index)
        EXPECT_TRUE(LiesOnTheNewGround(index)) << "spline " << index << " waits as long as the drag goes on";
    EXPECT_EQ(RunPassesUntilAtRest(splines, kCameraOverTheLastSpline, noOffset, /*wantEdges=*/true),
              2u * wholeBuild - kDrapeEditBudget.Rays)
        << "the dragged lines do not take the rest of their rays, or cast some twice";
}

// More dragged splines than the time of a pass has turns for: each line has its turn, the one that waited longest
// first, and stays where it is until then. A spline that waits for its first line still gets it.
TEST_F(SplineDrapeCacheTests, InADragOfVeryManySplinesEachLineGetsItsTurn)
{
    AddFlatTerrain(512.0f);
    constexpr uint32_t kDragged = 60;
    constexpr uint32_t kTurnsPerPass = 10; // each takes a group of rays and the write of the line
    constexpr uint32_t kPassesPerRound = kDragged / kTurnsPerPass;
    std::vector<DrapedSpline> splines;
    std::vector<size_t> dragged;
    for (uint32_t lane = 0; lane < kDragged; ++lane)
    {
        const float z = -200.0f + static_cast<float>(lane);
        dragged.push_back(splines.size());
        splines.push_back(AddSpline(Vector3(-150.0f, kKnotY, z), Vector3(150.0f, kKnotY, z)));
    }
    const Vector3 noOffset(0.0f, 0.0f, 0.0f);
    RunPassesUntilAtRest(splines, kCameraOverTheLastSpline, noOffset, /*wantEdges=*/true);
    splines.push_back(AddSpline(Vector3(-20.0f, kKnotY, 150.0f), Vector3(20.0f, kKnotY, 150.0f)));

    s_TimeOfOneLook = kDrapeEditBudget.Time / (2u * kTurnsPerPass + 1u);
    const auto placeInPass = [](uint32_t pass) { return -149.0f + 0.1f * static_cast<float>(pass); };
    for (uint32_t pass = 0; pass < 8u * kPassesPerRound; ++pass)
    {
        for (const size_t index : dragged)
            MoveFirstKnot(splines[index], placeInPass(pass));
        const uint64_t rays =
            RunPass(splines, kCameraOverTheLastSpline, dragged, noOffset, WorldPosition{}, /*wantEdges=*/true);
        // The first pass does not know yet what the write of a line takes. The splines that wait have half as much time.
        if (pass > 0u)
            ASSERT_LE(rays, 2u * kTurnsPerPass * kDrapeRaysPerGroup) << "pass " << pass;
        if (pass < 4u * kPassesPerRound)
            continue;
        for (const size_t index : dragged)
        {
            ASSERT_FALSE(m_Centers[index].empty());
            ASSERT_GE(m_Centers[index].front().x, placeInPass(pass - 2u * kPassesPerRound) - 0.001f)
                << "spline " << index << " waits longer than two rounds, pass " << pass;
        }
    }
    EXPECT_FALSE(m_Centers.back().empty()) << "the spline that waits is behind splines that move";
}

// A drag of a few long splines and many short ones: the few rays that every line needs count first, so that the last
// ones of the pass keep theirs, also in the pass in which the long ones grow.
TEST_F(SplineDrapeCacheTests, ADragOfLongAndShortSplinesKeepsEachOnTheGround)
{
    AddFlatTerrain(512.0f);
    constexpr uint32_t kLong = 5;
    constexpr uint32_t kShort = 55;
    std::vector<DrapedSpline> splines;
    std::vector<size_t> dragged;
    for (uint32_t lane = 0; lane < kLong + kShort; ++lane)
    {
        const float z = -200.0f + static_cast<float>(lane);
        dragged.push_back(splines.size());
        splines.push_back(AddSpline(Vector3(144.5f, kKnotY, z), Vector3(150.0f, kKnotY, z)));
    }
    const Vector3 noOffset(0.0f, 0.0f, 0.0f);
    RunPassesUntilAtRest(splines, kCameraOverTheLastSpline, noOffset, /*wantEdges=*/true);
    for (uint32_t pass = 0; pass < 4u; ++pass)
    {
        constexpr uint32_t kPassOfTheGrowth = 2;
        for (const size_t index : dragged)
        {
            const float x = index < kLong && pass >= kPassOfTheGrowth ? -150.0f : 144.5f;
            MoveFirstKnot(splines[index], x + 0.1f * static_cast<float>(pass));
        }
        const uint64_t rays =
            RunPass(splines, kCameraOverTheLastSpline, dragged, noOffset, WorldPosition{}, /*wantEdges=*/true);
        EXPECT_LE(rays, kDrapeEditBudget.Rays) << "pass " << pass;
        EXPECT_EQ(DrapedCount(), splines.size()) << "a dragged spline draws its authored curve, pass " << pass;
    }
}

// An edit of one spline of a large selection takes the rays that it needs: the ones that stand still do not share.
TEST_F(SplineDrapeCacheTests, AnEditOfOneSplineOfALargeSelectionTakesAllItsRays)
{
    const std::vector<DrapedSpline> splines = AddTwelveLongSplines();
    const Vector3 noOffset(0.0f, 0.0f, 0.0f);
    RunPassesUntilAtRest(splines, kCameraOverTheLastSpline, noOffset, /*wantEdges=*/true);
    std::vector<size_t> selected(splines.size());
    std::iota(selected.begin(), selected.end(), size_t{0});
    for (const uint32_t passesBetweenMoves : {0u, 1u, 3u})
        for (uint32_t move = 0; move < 3u; ++move)
        {
            MoveFirstKnot(splines[4], -149.0f + 0.1f * static_cast<float>(move + passesBetweenMoves));
            const uint64_t rays =
                RunPass(splines, kCameraOverTheLastSpline, selected, noOffset, WorldPosition{}, /*wantEdges=*/true);
            EXPECT_EQ(rays, 3u * RaysOf(splines[4])) << "move " << move << ", " << passesBetweenMoves << " between";
            for (uint32_t pass = 0; pass < passesBetweenMoves; ++pass)
                EXPECT_EQ(RunPass(splines, kCameraOverTheLastSpline, selected, noOffset, WorldPosition{},
                                  /*wantEdges=*/true),
                          0u);
        }
}

// A spline that is not selected and moves in each pass (a parent that is dragged, an animated entity) keeps its line
// on the ground, and the splines that wait for new ground get it.
TEST_F(SplineDrapeCacheTests, ASplineThatMovesInEachPassKeepsItsLineAndTheOthersGetTheirRays)
{
    const std::vector<DrapedSpline> splines = AddTwelveLongSplines();
    RunPassesUntilAtRest(splines, kCameraOverTheLastSpline);
    AddNewGround();

    const auto passes = static_cast<uint32_t>(splines.size()) * kDrapeMaxSamples / kDrapePassBudget.Rays;
    for (uint32_t pass = 0; pass < passes; ++pass)
    {
        MoveFirstKnot(splines[0], -140.0f + 0.1f * static_cast<float>(pass));
        RunPass(splines, kCameraOverTheLastSpline);
        ASSERT_TRUE(LiesOnTheNewGround(0u)) << "the moving spline lost its line in pass " << pass;
    }
    for (size_t index = 1u; index < splines.size(); ++index)
        EXPECT_TRUE(LiesOnTheNewGround(index)) << "spline " << index << " waits as long as the other one moves";
}

// After a drag its splines have half of the rays for the rest of their lines, also while others waited longer for new
// ground: splines that are not selected, or the rest of a large selection.
TEST_F(SplineDrapeCacheTests, DraggedSplinesCompleteTheirLinesWhileTheOthersWait)
{
    const std::vector<DrapedSpline> splines = AddTwelveLongSplines();
    const Vector3 noOffset(0.0f, 0.0f, 0.0f);
    const uint32_t wholeBuild = 3u * RaysOf(splines[0]);
    std::vector<size_t> all(splines.size());
    std::iota(all.begin(), all.end(), size_t{0});
    const std::span<const size_t> dragged = std::span<const size_t>(all).first(2u);
    float groundY = 0.0f;
    for (const std::span<const size_t> selected : {dragged, std::span<const size_t>(all)})
    {
        const auto run = [&](std::span<const DrapedSpline> drawn)
        { return RunPass(drawn, kCameraOverTheLastSpline, selected, noOffset, WorldPosition{}, /*wantEdges=*/true); };
        RunPassesUntilAtRest(splines, kCameraOverTheLastSpline, noOffset, /*wantEdges=*/true);
        groundY += 1.0f;
        AddFlatTerrain(512.0f, WorldPosition{0.0, groundY, 0.0});
        run(splines);
        for (const size_t index : dragged)
            MoveFirstKnot(splines[index], -140.0f - groundY);
        run(splines);
        for (uint32_t pass = 0; pass < 2u * wholeBuild / (kDrapePassBudget.Rays / 2u); ++pass)
            run(splines);
        const auto followed = std::count_if(m_Centers.begin() + 2, m_Centers.end(), [&](const std::vector<Vector3>& center)
                                            { return std::abs(center.front().y - groundY - kDrapeSurfaceLiftMetres) < 0.01f; });
        EXPECT_GT(followed, 0) << "the other lines wait for the end of the drag, " << selected.size() << " selected";
        ASSERT_LT(followed, 10) << "no other line waits: the case is void";
        EXPECT_EQ(run(std::span(splines).first(2u)), 0u)
            << "the dragged lines are not complete, " << selected.size() << " selected";
    }
}

// A line that stops waiting without a build (it is deselected before its band is there) keeps no place in the queue: at
// the next new ground the line nearest to the camera is the first.
TEST_F(SplineDrapeCacheTests, ALineThatNoLongerWaitsKeepsNoPlaceInTheQueue)
{
    const std::vector<DrapedSpline> splines = AddTwelveLongSplines();
    RunPassesUntilAtRest(splines, kCameraOverTheLastSpline);
    const size_t farthest[] = {0u};
    m_OnlySelectedShowTheirBand = true;
    RunPass(splines, kCameraOverTheLastSpline, farthest, Vector3(0.0f, 0.0f, 0.0f), WorldPosition{},
            /*wantEdges=*/true);
    ASSERT_EQ(RunPass(splines, kCameraOverTheLastSpline), 0u) << "a line still waits: the case is void";

    AddNewGround();
    const size_t nearest = splines.size() - 1u;
    while (!LiesOnTheNewGround(0u) && !LiesOnTheNewGround(nearest))
        ASSERT_GT(RunPass(splines, kCameraOverTheLastSpline), 0u) << "neither line follows the new ground";
    EXPECT_FALSE(LiesOnTheNewGround(0u)) << "the farthest line, which waited for its band before, is the first";
}

// Splines that move at different rates (Play, or a slow drag beside an animated spline): twelve that move in every
// second or third pass, and one that moves in each. Every line shows its last move in every pass.
TEST_F(SplineDrapeCacheTests, SplinesThatMoveAtDifferentRatesKeepTheirLines)
{
    std::vector<DrapedSpline> splines = AddTwelveLongSplines();
    splines.push_back(AddSpline(Vector3(-150.0f, kKnotY, 120.0f), Vector3(150.0f, kKnotY, 120.0f)));
    std::vector<size_t> twelve(splines.size() - 1u);
    std::iota(twelve.begin(), twelve.end(), size_t{0});
    m_OnlySelectedShowTheirBand = true;
    const Vector3 noOffset(0.0f, 0.0f, 0.0f);
    float x = -150.0f;
    float xOfTheTwelve = x;
    for (const uint32_t period : {2u, 3u})
        for (const std::span<const size_t> selected : {std::span<const size_t>(), std::span<const size_t>(twelve)})
        {
            RunPassesUntilAtRest(splines, kCameraOverTheLastSpline);
            for (uint32_t pass = 0; pass < 5u * period; ++pass)
            {
                x += 0.1f;
                MoveFirstKnot(splines.back(), x);
                if (pass % period == 0u)
                {
                    xOfTheTwelve = x;
                    for (const size_t index : twelve)
                        MoveFirstKnot(splines[index], x);
                }
                const uint64_t rays = RunPass(splines, kCameraOverTheLastSpline, selected, noOffset, WorldPosition{},
                                              /*wantEdges=*/true);
                EXPECT_LE(rays, kDrapePassBudget.Rays + kDrapeEditBudget.Rays);
                for (size_t index = 0; index < splines.size(); ++index)
                    EXPECT_NEAR(m_Centers[index].front().x, index < twelve.size() ? xOfTheTwelve : x, 0.001f)
                        << "spline " << index << ", pass " << pass << ", one move in " << period << " passes, "
                        << selected.size() << " selected";
            }
        }
}

// Two pairs of selected splines that move in turns: the pair that rests completes its lines, and the splines that wait
// for new ground get theirs.
TEST_F(SplineDrapeCacheTests, SelectedSplinesThatMoveInTurnsDoNotHoldTheOthers)
{
    const std::vector<DrapedSpline> splines = AddTwelveLongSplines();
    const Vector3 noOffset(0.0f, 0.0f, 0.0f);
    const size_t selected[] = {0u, 1u, 2u, 3u};
    RunPassesUntilAtRest(splines, kCameraOverTheLastSpline, noOffset, /*wantEdges=*/true);
    AddNewGround();
    const auto passes = static_cast<uint32_t>(splines.size()) * 2u * 3u * kDrapeMaxSamples / kDrapePassBudget.Rays;
    for (uint32_t pass = 0; pass < passes; ++pass)
    {
        for (const size_t index : {2u * (pass % 2u), 2u * (pass % 2u) + 1u})
            MoveFirstKnot(splines[index], -149.0f + 0.01f * static_cast<float>(pass));
        RunPass(splines, kCameraOverTheLastSpline, selected, noOffset, WorldPosition{}, /*wantEdges=*/true);
    }
    for (size_t index = std::size(selected); index < splines.size(); ++index)
        EXPECT_TRUE(LiesOnTheNewGround(index)) << "spline " << index << " waits as long as the others move in turns";
}

// A spline that the user selects shows its width band soon: with all rays of a pass when no other spline waits, and with
// half of them while every line waits for new ground.
TEST_F(SplineDrapeCacheTests, TheBandOfASelectedSplineDoesNotWaitForTheOtherLines)
{
    const std::vector<DrapedSpline> splines = AddTwelveLongSplines();
    m_OnlySelectedShowTheirBand = true;
    RunPassesUntilAtRest(splines, kCameraOverTheLastSpline);
    constexpr size_t kSelected = 1; // far from the camera
    const auto runSelected = [&](size_t index, uint32_t passes)
    {
        const size_t selected[] = {index};
        for (uint32_t pass = 0; pass < passes; ++pass)
            RunPass(splines, kCameraOverTheLastSpline, selected, Vector3(0.0f, 0.0f, 0.0f), WorldPosition{},
                    /*wantEdges=*/true);
    };
    const uint32_t raysOfTheBand = 3u * RaysOf(splines[kSelected]);
    runSelected(kSelected + 1u, raysOfTheBand / kDrapePassBudget.Rays);
    EXPECT_GT(m_BandPoints[kSelected + 1u], 0u) << "the band did not get the rays that no other spline takes";

    AddNewGround();
    RunPass(splines, kCameraOverTheLastSpline);
    runSelected(kSelected, 2u * raysOfTheBand / kDrapePassBudget.Rays);
    EXPECT_GT(m_BandPoints[kSelected], 0u) << "the band waits for the lines of the other splines";
    EXPECT_TRUE(LiesOnTheNewGround(kSelected));
    EXPECT_TRUE(LiesOnTheNewGround(splines.size() - 1u)) << "the others wait for the band";
}

// A line that gets its width band in the middle of a build starts that build again with the band: the centerline is not
// measured twice.
TEST_F(SplineDrapeCacheTests, ALineThatGetsItsBandInTheMiddleOfABuildMeasuresItsCenterlineOnce)
{
    AddFlatTerrain(512.0f);
    const std::vector<DrapedSpline> line = {AddSpline(Vector3(-150.0f, kKnotY, 0.0f), Vector3(150.0f, kKnotY, 0.0f))};
    RunPassesUntilAtRest(line, kCameraOverTheLastSpline);
    AddNewGround();
    s_TimeOfOneLook = kDrapePassBudget.Time * 2 / 5; // a part of the line fits
    ASSERT_LT(RunPass(line, kCameraOverTheLastSpline), RaysOf(line[0]));
    s_TimeOfOneLook = std::chrono::nanoseconds{0};
    EXPECT_EQ(RunPassesUntilAtRest(line, kCameraOverTheLastSpline, Vector3(0.0f, 0.0f, 0.0f), /*wantEdges=*/true),
              3u * RaysOf(line[0]));
}

// Splines over ground that changes in every pass do not hold the others, selected or not, and also when they are the
// nearest to the camera.
TEST_F(SplineDrapeCacheTests, SplinesOverChangingGroundDoNotHoldTheOthers)
{
    AddFlatTerrain(512.0f);
    std::vector<DrapedSpline> splines;
    for (const float z : {-200.0f, -190.0f, 100.0f, 110.0f, 120.0f, 130.0f})
        splines.push_back(AddSpline(Vector3(-150.0f, kKnotY, z), Vector3(150.0f, kKnotY, z)));
    const size_t overChangingGround[] = {0u, 1u};
    const Vector3 camera(0.0f, 50.0f, -195.0f);
    const Vector3 noOffset(0.0f, 0.0f, 0.0f);
    RunPassesUntilAtRest(splines, camera, noOffset, /*wantEdges=*/true);
    // A terrain of its own under the first two splines moves in each pass.
    AddFlatTerrain(100.0f, WorldPosition{0.0, 0.0, -195.0});
    const GameEngine::ECS::EntityHandle ground = m_LastTerrain;

    const auto passes = static_cast<uint32_t>(splines.size()) * 2u * 3u * kDrapeMaxSamples / kDrapePassBudget.Rays;
    float groundY = 0.0f;
    for (const std::span<const size_t> selected : {std::span<const size_t>(), std::span<const size_t>(overChangingGround)})
    {
        groundY += 1.0f;
        AddFlatTerrain(512.0f, WorldPosition{0.0, groundY, 0.0});
        for (uint32_t pass = 0; pass < passes; ++pass)
        {
            m_World.GetComponentForWrite<Components::WorldTransform>(ground)->Position.Y += 0.01;
            RunPass(splines, camera, selected, noOffset, WorldPosition{}, /*wantEdges=*/true);
        }
        for (size_t index = 2u; index < splines.size(); ++index)
            EXPECT_NEAR(m_Centers[index].back().y, groundY + kDrapeSurfaceLiftMetres, 0.01f)
                << "spline " << index << " waits as long as the ground changes elsewhere, " << selected.size()
                << " selected";
    }
}

// An edit in the middle of a build drops it: the line at rest is the line of the edited spline. The edit keeps the
// bounds of the run, so the ground and the meshes under it do not tell that the build is out of date.
TEST_F(SplineDrapeCacheTests, AnEditInTheMiddleOfABuildDropsIt)
{
    AddFlatTerrain(512.0f);
    constexpr float kTipZ = 40.0f;
    const Vector3 knots[] = {Vector3(-150.0f, kKnotY, 0.0f), Vector3(0.0f, kKnotY, kTipZ), Vector3(150.0f, kKnotY, 0.0f)};
    const std::vector<DrapedSpline> splines = {AddSplineThrough(knots)};
    const Vector3 noOffset(0.0f, 0.0f, 0.0f);
    ASSERT_EQ(RunPass(splines, kCameraOverTheLastSpline, {}, noOffset, WorldPosition{}, /*wantEdges=*/true),
              kDrapePassBudget.Rays);
    ASSERT_EQ(DrapedCount(), 0u) << "one pass ended the build: the case is void";

    constexpr float kEditedX = 60.0f;
    SplineService& service = *SplineService::TryGet();
    service.GetSplineData(splines[0].Handle)->SetPointPosition(1u, Vector3(kEditedX, kKnotY, kTipZ));
    service.RebuildCache(splines[0].Handle);
    RunPassesUntilAtRest(splines, kCameraOverTheLastSpline, noOffset, /*wantEdges=*/true);
    ASSERT_EQ(DrapedCount(), 1u);
    const auto tip = std::max_element(m_Centers[0].begin(), m_Centers[0].end(),
                                      [](const Vector3& a, const Vector3& b) { return a.z < b.z; });
    EXPECT_NEAR(tip->x, kEditedX, 2.0f) << "the line at rest is the one before the edit";
}

// More splines that move in one pass than it has rays for: the one that got none keeps its line, and follows in the next
// pass. A line is in meters from its anchor, so it goes away with that anchor.
TEST_F(SplineDrapeCacheTests, SplinesThatMoveTogetherKeepTheirLinesUntilTheirTurn)
{
    AddFlatTerrain(512.0f);
    std::vector<DrapedSpline> splines;
    for (uint32_t lane = 0; lane <= kDrapeEditBudget.Rays / kDrapeRaysPerGroup; ++lane)
    {
        const float z = -200.0f + static_cast<float>(lane);
        splines.push_back(AddSpline(Vector3(0.0f, kKnotY, z), Vector3(5.0f, kKnotY, z)));
    }
    RunPassesUntilAtRest(splines, kCameraOverTheLastSpline, Vector3(0.0f, 0.0f, 0.0f), /*wantEdges=*/true);

    const Vector3 offset(0.0f, 0.0f, 0.25f);
    const auto countAtTheirNewPlace = [&]
    {
        size_t atNewPlace = 0;
        for (size_t index = 0; index < splines.size(); ++index)
            atNewPlace +=
                std::abs(m_Centers[index].front().z - (-200.0f + static_cast<float>(index) + offset.z)) < 0.01f ? 1u : 0u;
        return atNewPlace;
    };
    RunPass(splines, kCameraOverTheLastSpline, {}, offset, WorldPosition{}, /*wantEdges=*/true);
    ASSERT_EQ(DrapedCount(), splines.size()) << "a line went away";
    EXPECT_EQ(countAtTheirNewPlace(), splines.size() - 1u) << "one spline too many for the rays of the pass";
    RunPass(splines, kCameraOverTheLastSpline, {}, offset, WorldPosition{}, /*wantEdges=*/true);
    EXPECT_EQ(countAtTheirNewPlace(), splines.size()) << "a spline still draws the line of the place it left";

    const WorldPosition otherAnchor{16.0, 0.0, 0.0};
    RunPass(splines, kCameraOverTheLastSpline, {}, offset, otherAnchor, /*wantEdges=*/true);
    EXPECT_EQ(DrapedCount(), splines.size() - 1u) << "a line is drawn from an anchor that it was not measured from";
}

// A pass stops when its time is over, whatever it has left to cast: the splines that wait cast the groups that fit,
// and the final lines are those of passes with no time limit.
TEST_F(SplineDrapeCacheTests, APassStopsWhenItsTimeIsOverAndTheLinesAtRestAreTheSame)
{
    const Vector3 noOffset(0.0f, 0.0f, 0.0f);
    const std::vector<DrapedSpline> splines = AddTwelveLongSplines();
    const uint64_t whole = RunPassesUntilAtRest(splines, kCameraOverTheLastSpline);
    const std::vector<std::vector<Vector3>> expected = m_Centers;
    for (uint64_t pass = 0; pass <= GameEngine::Editor::SceneTools::kSplineCacheEvictAfterPasses; ++pass)
        RunPass({}, kCameraOverTheLastSpline); // the cache drops every line

    constexpr uint32_t kGroups = 3;
    s_TimeOfOneLook = kDrapePassBudget.Time / (kGroups + 1u); // the order of the lines takes the rest
    uint64_t total = 0;
    uint32_t passes = 0;
    for (uint64_t rays = 1; rays > 0u && passes < 2000u; ++passes)
    {
        rays = RunPass(splines, kCameraOverTheLastSpline, {}, noOffset);
        ASSERT_LE(rays, kGroups * kDrapeRaysPerGroup) << "pass " << passes << " went on after its time";
        total += rays;
    }
    EXPECT_EQ(total, whole) << "a pass that stops on time casts a ray twice, or drops one";
    ASSERT_EQ(m_Centers.size(), expected.size());
    for (size_t index = 0; index < expected.size(); ++index)
    {
        ASSERT_EQ(m_Centers[index].size(), expected[index].size());
        for (size_t point = 0; point < expected[index].size(); ++point)
            ASSERT_EQ((m_Centers[index][point] - expected[index][point]).LengthSquared(), 0.0f)
                << "line " << index << " point " << point;
    }
}

// Rays that take long (a ray over many meshes) also end the edits of a pass on time: two splines that are dragged
// together both show their place in each pass, on fewer rays, and the splines that wait go on.
TEST_F(SplineDrapeCacheTests, SlowRaysEndTheEditsOfAPassOnTime)
{
    const std::vector<DrapedSpline> splines = AddTwelveLongSplines();
    const Vector3 noOffset(0.0f, 0.0f, 0.0f);
    RunPassesUntilAtRest(splines, kCameraOverTheLastSpline, noOffset, /*wantEdges=*/true);
    const size_t dragged[] = {0u, 1u};
    RunPass(splines, kCameraOverTheLastSpline, dragged, noOffset, WorldPosition{}, /*wantEdges=*/true);
    AddNewGround();

    s_TimeOfOneLook = kDrapeEditBudget.Time / 10; // the order, the write of two lines and seven groups fit
    const uint64_t most = 15u * kDrapeRaysPerGroup;
    for (uint32_t pass = 0; pass < 50u; ++pass)
    {
        const float x = -150.0f + 0.1f * static_cast<float>(pass + 1u);
        for (const size_t index : dragged)
            MoveFirstKnot(splines[index], x);
        const uint64_t rays =
            RunPass(splines, kCameraOverTheLastSpline, dragged, noOffset, WorldPosition{}, /*wantEdges=*/true);
        ASSERT_LE(rays, most) << "pass " << pass;
        for (const size_t index : dragged)
        {
            ASSERT_TRUE(LiesOnTheNewGround(index)) << "dragged spline " << index << ", pass " << pass;
            ASSERT_NEAR(m_Centers[index].front().x, x, 0.001f) << "dragged spline " << index << ", pass " << pass;
        }
    }
    size_t followed = 0;
    for (size_t index = 2u; index < splines.size(); ++index)
        followed += LiesOnTheNewGround(index) ? 1u : 0u;
    EXPECT_GT(followed, 0u) << "no spline that waits got its rays";
}

// The write of a line takes from the time of the pass, also of a short line that each group of rays ends.
TEST_F(SplineDrapeCacheTests, APassThatWritesManyShortLinesStopsOnTime)
{
    AddFlatTerrain(512.0f);
    std::vector<DrapedSpline> splines;
    for (uint32_t lane = 0; lane < 40u; ++lane)
    {
        const float z = -20.0f + static_cast<float>(lane);
        splines.push_back(AddSpline(Vector3(-2.0f, kKnotY, z), Vector3(2.0f, kKnotY, z)));
        ASSERT_LE(RaysOf(splines.back()), kDrapeRaysPerGroup);
    }
    constexpr uint32_t kLines = 5;
    s_TimeOfOneLook = kDrapePassBudget.Time / (2u * kLines + 1u);
    RunPass(splines, kCameraOverTheLastSpline);
    EXPECT_GT(DrapedCount(), 0u);
    EXPECT_LE(DrapedCount(), kLines);
}

// A group of rays that takes longer than all the time of the splines that wait: in one pass the selected spline that
// completes its line and the other ones have a group each.
TEST_F(SplineDrapeCacheTests, ASlowGroupOfOneKindLeavesOneForTheOther)
{
    std::vector<DrapedSpline> splines = AddTwelveLongSplines();
    splines.resize(1);
    const size_t selected[] = {0u};
    s_TimeOfOneLook = 2 * kDrapePassBudget.Time;
    for (int pass = 0; pass < 2; ++pass)
        RunPass(splines, kCameraOverTheLastSpline, selected);
    splines.push_back(AddSpline(Vector3(-2.0f, kKnotY, 5.0f), Vector3(2.0f, kKnotY, 5.0f)));
    const uint32_t raysOfTheOther = RaysOf(splines[1]);
    ASSERT_LE(raysOfTheOther, kDrapeRaysPerGroup);

    EXPECT_EQ(RunPass(splines, kCameraOverTheLastSpline, selected), kDrapeRaysPerGroup + raysOfTheOther);
    EXPECT_FALSE(m_Centers[1].empty()) << "the selected spline keeps the other one from its line";
}

// A mesh that moves in every pass costs the lines that are not over it nothing, and its own line one read a pass.
TEST_F(SplineDrapeCacheTests, AMeshThatMovesIsReadOnlyForTheLineOverIt)
{
    const std::vector<DrapedSpline> splines = AddTwelveLongSplines();
    const GameEngine::ECS::EntityHandle beside = AddProp(Vector3(-400.0f, 0.0f, 0.0f));
    const GameEngine::ECS::EntityHandle under = AddProp(Vector3(0.0f, -50.0f, 110.0f));
    RunPassesUntilAtRest(splines, kCameraOverTheLastSpline);
    const auto readsWhileMoving = [&](GameEngine::ECS::EntityHandle prop)
    {
        constexpr uint32_t kPasses = 10;
        const uint64_t before = m_Cache.GetSceneDigestRefreshCountForTesting();
        for (uint32_t pass = 0; pass < kPasses; ++pass)
        {
            MoveProp(prop, 0.1);
            const uint64_t version = GameEngine::Scene::GetSceneTlas(m_World).Version();
            RunPass(splines, kCameraOverTheLastSpline);
            EXPECT_NE(GameEngine::Scene::GetSceneTlas(m_World).Version(), version) << "no pass saw the move";
        }
        return static_cast<double>(m_Cache.GetSceneDigestRefreshCountForTesting() - before) / kPasses;
    };
    EXPECT_EQ(readsWhileMoving(beside), 0.0);
    const double readsOfItsLine = readsWhileMoving(under);
    EXPECT_GT(readsOfItsLine, 0.0);
    EXPECT_LE(readsOfItsLine, 2.0) << "one for the move, and one when its line builds again";
}

// When the scene TLAS changes, a pass reads the meshes under the lines at rest only as long as it has time for it, and
// each line has its turn: the last line follows a mesh that rises under it after some passes, also while a generated
// piece under every line moves in each pass. The digest of the meshes leaves such a piece out.
TEST_F(SplineDrapeCacheTests, APassReadsTheMeshesUnderItsLinesInTurns)
{
    const std::vector<DrapedSpline> splines = AddTwelveLongSplines();
    const GameEngine::ECS::EntityHandle piece = AddProp(Vector3(0.0f, -60.0f, 55.0f), Vector3(1.0f, 1.0f, 60.0f));
    m_World.AddComponentImmediate(piece, Components::RuntimeOnlyEntity{});
    const GameEngine::ECS::EntityHandle risen = AddProp(Vector3(0.0f, -50.0f, 110.0f));
    RunPassesUntilAtRest(splines, kCameraOverTheLastSpline);

    MoveProp(risen, 50.0);
    s_TimeOfOneLook = GameEngine::Editor::SceneTools::kDrapeMeshReadTime / 2; // one read fits
    uint32_t passes = 0;
    uint64_t rays = 0;
    for (; passes < 4u * splines.size() && rays == 0u; ++passes)
    {
        MoveProp(piece, 0.01);
        const uint64_t reads = m_Cache.GetSceneDigestRefreshCountForTesting();
        rays = RunPass(splines, kCameraOverTheLastSpline);
        EXPECT_LE(m_Cache.GetSceneDigestRefreshCountForTesting() - reads, 1u) << "pass " << passes;
    }
    EXPECT_GT(rays, 0u) << "the line under which the mesh rose never had its turn";
    EXPECT_GT(passes, 2u) << "one pass read the meshes under every line: the case is void";
}

// While the work of the scene TLAS runs, a pass casts no ray and does not take that work over. Every line stays, also
// the one that is dragged, and in the pass after the work each goes on.
TEST_F(SplineDrapeCacheTests, APassDoesNotWaitForTheSceneTree)
{
    JobSystem::WorkStealingThreadPool pool(1);
    m_World.SetJobSystem(&pool);
    const std::vector<DrapedSpline> splines = AddTwelveLongSplines();
    const GameEngine::ECS::EntityHandle prop = AddProp(Vector3(-400.0f, 0.0f, 0.0f));
    const size_t dragged[] = {0u};
    const auto& tlas = GameEngine::Scene::GetSceneTlas(m_World);
    const auto finishWork = [&tlas] { while (tlas.IsWorkInFlightForTesting()) std::this_thread::yield(); };
    for (int pass = 0; pass < 100; ++pass)
    {
        RunPass(splines, kCameraOverTheLastSpline, dragged);
        finishWork();
    }
    ASSERT_EQ(DrapedCount(), splines.size());
    ASSERT_EQ(RunPass(splines, kCameraOverTheLastSpline, dragged), 0u);

    {
        GameEngine::TestUtils::WorkerBlocker blocker(pool);
        MoveProp(prop, 1.0);
        for (int pass = 0; pass < 2; ++pass) // the reader asks for a tree in one of two passes
            RunPass(splines, kCameraOverTheLastSpline, dragged);
        ASSERT_TRUE(tlas.IsWorkInFlightForTesting()) << "nobody asked for a tree of the moved mesh: the case is void";
        AddNewGround();
        MoveFirstKnot(splines[0], -140.0f);
        for (int pass = 0; pass < 3; ++pass)
        {
            EXPECT_EQ(RunPass(splines, kCameraOverTheLastSpline, dragged), 0u) << "a pass cast rays into a tree at work";
            EXPECT_TRUE(tlas.IsWorkInFlightForTesting()) << "the pass waited for the tree";
            EXPECT_EQ(DrapedCount(), splines.size()) << "a line went away";
        }
    }
    finishWork();
    EXPECT_GT(RunPass(splines, kCameraOverTheLastSpline, dragged), 0u);
    EXPECT_NEAR(m_Centers[0].front().x, -140.0f, 0.01f) << "the dragged line did not follow in the pass after the work";
    EXPECT_TRUE(LiesOnTheNewGround(0u));
    m_World.SetJobSystem(nullptr);
}

// Past the CPU window the drape stands on the coarser page that is there: it loads no height page,
// and with nothing changed the next pass casts no ray.
TEST_F(SplineDrapeCacheTests, ADrapePastTheCpuWindowLoadsNoHeightPage)
{
    constexpr float kLineZ = 301.5f;
    const Vector3 camera(1101.5f, 50.0f, kLineZ);
    ASSERT_NO_FATAL_FAILURE(AddPagedTerrain(camera));
    ASSERT_FALSE(ReadsFinestAt(1501.5f, kLineZ)) << "the probe is in a CPU window: the case is void";
    const std::vector<DrapedSpline> splines = {
        AddSpline(Vector3(1481.5f, kKnotY, kLineZ), Vector3(1521.5f, kKnotY, kLineZ))};

    EXPECT_EQ(RunPass(splines, camera), RaysOf(splines[0]));
    ASSERT_GE(m_Centers[0].size(), 2u);
    EXPECT_FALSE(ReadsFinestAt(1501.5f, kLineZ)) << "the drape loaded the finest page under its sample";
    const Vector3 middle = m_Centers[0][m_Centers[0].size() / 2u];
    EXPECT_NEAR(middle.y, LoadedHeightAt(middle.x, middle.z) + kDrapeSurfaceLiftMetres, 0.1f)
        << "the drape is not on the height the CPU pages hold";
    EXPECT_EQ(RunPass(splines, camera), 0u) << "the drape built again with nothing changed";
}

// A drape on coarse heights follows the pages: when a finer page lands under it, it builds again
// and stands on the finer height.
TEST_F(SplineDrapeCacheTests, ADrapeOnCoarseHeightsBuildsAgainWhenAFinerPageLandsUnderIt)
{
    constexpr float kLineZ = 301.5f;
    const Vector3 camera(1101.5f, 50.0f, kLineZ);
    ASSERT_NO_FATAL_FAILURE(AddPagedTerrain(camera));
    const std::vector<DrapedSpline> splines = {
        AddSpline(Vector3(1481.5f, kKnotY, kLineZ), Vector3(1521.5f, kKnotY, kLineZ))};
    RunPass(splines, camera);
    ASSERT_GE(m_Centers[0].size(), 2u);
    const Vector3 onCoarse = m_Centers[0][m_Centers[0].size() / 2u];
    ASSERT_EQ(RunPass(splines, camera), 0u);

    ASSERT_TRUE(GameEngine::TerrainECS::FetchFinestSurfaceHeightPage(m_World, WorldPosition::FromVector3(onCoarse)));
    ASSERT_TRUE(ReadsFinestAt(onCoarse.x, onCoarse.z));
    const float finest = LoadedHeightAt(onCoarse.x, onCoarse.z);
    ASSERT_GT(std::abs(finest + kDrapeSurfaceLiftMetres - onCoarse.y), 0.1f)
        << "the coarse page holds the finest height there: the case is void";
    EXPECT_EQ(RunPass(splines, camera), RaysOf(splines[0])) << "the drape did not follow the page that landed";
    EXPECT_NEAR(m_Centers[0][m_Centers[0].size() / 2u].y, finest + kDrapeSurfaceLiftMetres, 0.1f);
}

// A build that takes several passes follows a page that lands between two of them under a sample that it already
// read: the drape builds again and stands on the finer height. The line before it stood on the finest ground, and such
// a drape follows no page.
TEST_F(SplineDrapeCacheTests, APageThatLandsInTheMiddleOfABuildIsNotLost)
{
    constexpr float kLineZ = 301.5f;
    // The first splines lie under the camera and build before the road, which is beside them.
    const Vector3 camera(1501.5f, 50.0f, kLineZ + 2.0f);
    const Vector3 noOffset(0.0f, 0.0f, 0.0f);
    ASSERT_NO_FATAL_FAILURE(AddPagedTerrain(camera));
    std::vector<DrapedSpline> splines = AddSplinesThatLeaveTheFirstRays(Vector3(camera.x - 20.0f, kKnotY, kLineZ + 2.0f));
    const size_t road = splines.size();
    splines.push_back(AddSpline(Vector3(camera.x - 20.0f, kKnotY, kLineZ), Vector3(camera.x + 20.0f, kKnotY, kLineZ)));
    ASSERT_TRUE(ReadsFinestAt(camera.x - 20.0f, kLineZ) && ReadsFinestAt(camera.x + 20.0f, kLineZ));
    RunPassesUntilAtRest(splines, camera);

    // The finest pages under the lines leave with the camera. The band then builds each line on coarse ones.
    ASSERT_NO_FATAL_FAILURE(StreamPagesAround(Vector3(301.5f, 50.0f, kLineZ)));
    const float firstX = camera.x - 20.0f;
    ASSERT_FALSE(ReadsFinestAt(firstX, kLineZ)) << "the finest page stays under the line: the case is void";
    const float coarse = LoadedHeightAt(firstX, kLineZ);
    ASSERT_EQ(RunPass(splines, camera, {}, noOffset, WorldPosition{}, /*wantEdges=*/true), kDrapePassBudget.Rays);
    ASSERT_GT(3u * RaysOf(splines[road]), kFirstRays) << "the first pass ended the build: the case is void";

    ASSERT_TRUE(GameEngine::TerrainECS::FetchFinestSurfaceHeightPage(
        m_World, WorldPosition::FromVector3(Vector3(firstX, 0.0f, kLineZ))));
    const float finest = LoadedHeightAt(firstX, kLineZ);
    ASSERT_GT(std::abs(finest - coarse), 0.02f) << "the coarse page holds the finest height there: the case is void";
    RunPassesUntilAtRest(splines, camera, noOffset, /*wantEdges=*/true);
    EXPECT_NEAR(m_Centers[road].front().y, finest + kDrapeSurfaceLiftMetres, 0.01f);
}

// A build of the width band that began on the finest ground and is dropped (the spline is no longer selected) says
// nothing about the line that stands: a line with a coarse page under its middle still follows the pages.
TEST_F(SplineDrapeCacheTests, ADroppedBuildDoesNotStopALineFromFollowingThePages)
{
    constexpr float kLineZ = 301.5f;
    const Vector3 camera(1101.5f, 50.0f, kLineZ);
    const Vector3 noOffset(0.0f, 0.0f, 0.0f);
    ASSERT_NO_FATAL_FAILURE(AddPagedTerrain(camera));
    // The first rays of a build go to its ends: the finest page is under both, and a coarse one between them.
    const float firstCoarseX = FirstCoarseXEastOf(camera);
    const Vector3 eastEnd(firstCoarseX + 200.0f, kKnotY, kLineZ);
    ASSERT_TRUE(GameEngine::TerrainECS::FetchFinestSurfaceHeightPage(m_World, WorldPosition::FromVector3(eastEnd)));
    ASSERT_TRUE(ReadsFinestAt(eastEnd.x, kLineZ));
    const Vector3 middle(firstCoarseX + 20.0f, 0.0f, kLineZ);
    ASSERT_FALSE(ReadsFinestAt(middle.x, kLineZ)) << "no coarse page between the ends: the case is void";

    std::vector<DrapedSpline> splines = AddSplinesThatLeaveTheFirstRays(Vector3(camera.x, kKnotY, kLineZ + 2.0f));
    const size_t road = splines.size();
    splines.push_back(AddSpline(Vector3(firstCoarseX - 20.0f, kKnotY, kLineZ), eastEnd));
    RunPassesUntilAtRest(splines, camera);
    ASSERT_EQ(RunPass(splines, camera, {}, noOffset, WorldPosition{}, /*wantEdges=*/true), kDrapePassBudget.Rays);
    ASSERT_EQ(RunPass(splines, camera), 0u) << "the band is off, and no line is out of date";

    const auto heightAtMiddle = [this, road, &middle]
    {
        const auto nearest =
            std::min_element(m_Centers[road].begin(), m_Centers[road].end(),
                             [&middle](const Vector3& a, const Vector3& b)
                             { return std::abs(a.x - middle.x) < std::abs(b.x - middle.x); });
        return nearest->y - LoadedHeightAt(nearest->x, nearest->z) - kDrapeSurfaceLiftMetres;
    };
    ASSERT_TRUE(GameEngine::TerrainECS::FetchFinestSurfaceHeightPage(m_World, WorldPosition::FromVector3(middle)));
    ASSERT_GT(std::abs(heightAtMiddle()), 0.02f) << "the coarse page holds the finest height there: the case is void";
    EXPECT_EQ(RunPassesUntilAtRest(splines, camera), RaysOf(splines[road])) << "the line did not follow the page";
    EXPECT_NEAR(heightAtMiddle(), 0.0f, 0.01f);
}

// A drape whose every ray read a finest page does not follow the pages: a page that lands beside
// it, inside the box it watches, builds nothing.
TEST_F(SplineDrapeCacheTests, ADrapeOnFinestHeightsDoesNotBuildAgainWhenAPageLandsBesideIt)
{
    constexpr float kLineZ = 301.5f;
    const Vector3 camera(1101.5f, 50.0f, kLineZ);
    ASSERT_NO_FATAL_FAILURE(AddPagedTerrain(camera));
    const float firstCoarseX = FirstCoarseXEastOf(camera);
    // The spline ends 2.5 m before that meter, so the ground it watches (its box and the read slack)
    // reaches into the page that is not there.
    const std::vector<DrapedSpline> splines = {
        AddSpline(Vector3(firstCoarseX - 10.5f, kKnotY, kLineZ), Vector3(firstCoarseX - 2.5f, kKnotY, kLineZ))};
    ASSERT_TRUE(ReadsFinestAt(firstCoarseX - 10.5f, kLineZ));
    ASSERT_TRUE(ReadsFinestAt(firstCoarseX - 2.5f, kLineZ));
    EXPECT_EQ(RunPass(splines, camera), RaysOf(splines[0]));

    ASSERT_TRUE(GameEngine::TerrainECS::FetchFinestSurfaceHeightPage(
        m_World, WorldPosition::FromVector3(Vector3(firstCoarseX + 20.0f, 0.0f, kLineZ))))
        << "no page landed beside the spline: the case is void";
    EXPECT_EQ(RunPass(splines, camera), 0u) << "a drape on finest heights built again for a page beside it";
}

} // namespace
