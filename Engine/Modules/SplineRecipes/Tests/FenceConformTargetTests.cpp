// A fence conformed to the whole scene stands on a prop above it, and the climb lengthens the run and moves every
// station. These tests assert both halves of each Scene and TerrainOnly comparison, through a drape loop that matches
// SplineFenceController::Rebuild for an identity placer transform, because the controller needs render services.

#include <cmath>
#include <gtest/gtest.h>
#include <utility>
#include <vector>

#include "Core/Application.h"
#include "Core/Engine.h"

#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Components/Spline/SplineFence.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECSModules/Rendering/Systems/RenderExtractionSystem.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "PagedTiledTerrain.h"
#include "SplineLayout/CenterlineSampling.h"
#include "SplineLayout/FenceLayout.h"
#include "SettledConformRay.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "Scene/SceneTlas.h"
#include "Scripting/ScriptsConfig.h"
#include "Spline/SplineData.h"
#include "Spline/SplineEvaluator.h"
#include "Terrain/TerrainTypes.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainService.h"

using GameEngine::ApplicationConfig;
using GameEngine::EngineCore;

using GameEngine::Components::SplineConformTarget;
using GameEngine::Components::SplineFence;
using GameEngine::Components::Terrain;
using GameEngine::Components::WorldTransform;
using GameEngine::ECS::Entity;
using GameEngine::ECS::World;
using GameEngine::Mathematics::Vector3;

using GameEngine::SplineLayout::BuildFenceLayout;
using GameEngine::SplineLayout::CenterlineSampleCount;
using GameEngine::SplineLayout::CenterSample;
using GameEngine::SplineLayout::FenceLayoutParams;
using GameEngine::SplineLayout::FenceLayoutResult;
using GameEngine::SplineLayout::FencePieceBounds;
using GameEngine::SplineRecipes::Test::SettledConformRayDown;
using GameEngine::TerrainECS::Test::CreatePagedTiledTerrain;
using GameEngine::TerrainECS::Test::PagedTiledTerrain;
using GameEngine::TerrainECS::Test::StreamPagesUntilTheCameraPageLands;

namespace
{

// Terrain sits at y = 0 and the fence is authored on it, so a station's
// altitude IS its height above ground.
constexpr float kGroundY = 0.0f;
// The canopy's underside clears the fence; only its TOP is what a down-ray
// starting above the sample can reach first.
constexpr float kCanopyTopY = 8.0f;
// One span piece, 2 m along the path. Two of the measured fence kits' panels
// differ by 2 mm, which is why the layout solves a fill rather than dividing;
// a single length keeps the arithmetic here readable without changing the path
// under test.
constexpr float kPieceHalfLength = 1.0f;

} // namespace

// Same engine/terrain bring-up as SplineDrapeTests, which is where the shared
// conform ray is exercised; this suite adds the fence layout on top of it.
class FenceConformTargetTests : public ::testing::Test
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
        if (!GameEngine::TerrainECS::TerrainService::IsInitialized())
            GameEngine::TerrainECS::TerrainService::Initialize();
    }

    void SetUp() override
    {
        World* world = GetWorld();
        ASSERT_NE(world, nullptr);
        world->Clear();
    }

    World* GetWorld() const { return EngineCore::GetInstance().EnsurePrimaryWorld(); }

    // Flat terrain at y = 0, 20 m square about the origin.
    static void CreateFlatTerrain(World& world)
    {
        auto* terrainService = GameEngine::TerrainECS::TerrainService::TryGet();
        ASSERT_NE(terrainService, nullptr);

        GameEngine::Terrain::TerrainConfig config{};
        config.HeightmapWidth = 9;
        config.HeightmapHeight = 9;
        config.WorldSizeX = 20.0f;
        config.WorldSizeZ = 20.0f;
        config.HeightScale = 1.0f;
        config.LODLevels = 1;
        config.PatchGridSize = 8;

        const auto terrainHandle = terrainService->CreateTerrain(config);
        ASSERT_NE(terrainHandle.Generation, 0u);

        Entity terrainEntity = world.Create();
        Terrain terrain{};
        terrain.SizeX = config.WorldSizeX;
        terrain.SizeZ = config.WorldSizeZ;
        terrain.HeightScale = config.HeightScale;
        terrain.TerrainDataHandle = terrainHandle.Index;
        terrain.TerrainDataGeneration = terrainHandle.Generation;
        terrainEntity.Set(terrain);
        terrainEntity.Set(WorldTransform{});
        world.ProcessCommands();
    }

    // A canopy overhanging the second half of the run: the Party Tree's shape in
    // miniature. It stands clear of the fence line and is reachable only from
    // above, so nothing but a down-ray that accepts scenery can land on it. It is the
    // built-in unit cube scaled to the canopy's box: a renderer with a CPU mesh, the
    // only kind of renderer a conform ray lands on.
    static GameEngine::ECS::EntityHandle CreateCanopyOver(World& world, float centerX, float halfX)
    {
        const float halfY = 2.0f;
        return CreateBox(world, GameEngine::Mathematics::WorldPosition{centerX, kCanopyTopY - halfY, 0.0},
                  Vector3(halfX, halfY, 4.0f));
    }

    // The built-in cube scaled to a box, registered for the conform ray.
    static GameEngine::ECS::EntityHandle CreateBox(World& world, const GameEngine::Mathematics::WorldPosition& center,
                                                   const Vector3& halfExtents)
    {
        Entity canopy = world.Create();
        GameEngine::Components::MeshRenderer renderer{};
        renderer.modelAssetGuid.Set(GameEngine::Engine::Renderer::PrimitiveGenerator::CubeGuid());
        canopy.Set(renderer);

        GameEngine::Components::LocalBounds bounds{};
        bounds.Box.center = {0.0f, 0.0f, 0.0f};
        bounds.Box.halfExtents = {0.5f, 0.5f, 0.5f};
        canopy.Set(bounds);

        WorldTransform xf{};
        xf.Basis[0].x = 2.0f * halfExtents.x;
        xf.Basis[1].y = 2.0f * halfExtents.y;
        xf.Basis[2].z = 2.0f * halfExtents.z;
        xf.Position = center;
        canopy.Set(xf);
        world.ProcessCommands();

        using GameEngine::Engine::Renderer::RenderExtractionSystem;
        RenderExtractionSystem::WorldRenderableRecord rec{};
        rec.entity = canopy.GetHandle();
        rec.worldTransform.Position = xf.Position;
        rec.worldTransform.Version = 1u;
        rec.hasBounds = true;
        rec.bounds.Box.center = {0.0f, 0.0f, 0.0f};
        rec.bounds.Box.halfExtents = {halfExtents.x, halfExtents.y, halfExtents.z};

        std::vector<RenderExtractionSystem::WorldRenderableRecord> records{rec};
        GameEngine::Scene::GetSceneTlas(world).SyncFromRecords(records);
        return canopy.GetHandle();
    }

    // A straight two-point fence line on the ground: one run, no corners, so
    // anything that moves the stations is the surface and not the layout.
    static GameEngine::Spline::SplineData MakeFenceLine(float x0, float x1)
    {
        GameEngine::Spline::SplineData data;
        data.Type = GameEngine::Spline::SplineType::Linear;
        data.AddPoint(Vector3(x0, kGroundY, 0.0f), 1.0f);
        data.AddPoint(Vector3(x1, kGroundY, 0.0f), 1.0f);
        GameEngine::Spline::RebuildSplineCache(data);
        return data;
    }

    struct BuiltFence
    {
        FenceLayoutResult Layout;
        float MaxStationHeightAboveGround = 0.0f;
        std::size_t SpanCount = 0;
    };

    // Mirrors SplineFenceController::Rebuild's drape + layout for an identity
    // placer transform: dense arc-length samples, one conform ray each at the
    // recipe's target, run boundaries at the authored points, then the same
    // per-station probe the controller installs.
    static BuiltFence BuildFence(World& world, const GameEngine::Spline::SplineData& data,
                                 const SplineFence& recipe)
    {
        const uint32_t denseCount = CenterlineSampleCount(data.TotalArcLength);
        std::vector<GameEngine::Spline::SplineFrame> frames;
        GameEngine::Spline::SampleUniform(data, denseCount, frames);
        EXPECT_GE(frames.size(), 2u);

        const Vector3 worldUp(0.0f, 1.0f, 0.0f);
        std::vector<CenterSample> center;
        center.reserve(frames.size());
        for (const GameEngine::Spline::SplineFrame& frame : frames)
        {
            CenterSample sample;
            sample.Pos = frame.Position;
            sample.Normal = worldUp;
            Vector3 hit;
            Vector3 hitNormal;
            if (SettledConformRayDown(world, GameEngine::Mathematics::WorldPosition{}, sample.Pos, hit, &hitNormal, nullptr,
                                      recipe.ConformTarget))
                sample.Pos.y = hit.y;
            else
                sample.SurfaceValid = false;
            center.push_back(sample);
        }

        const float lastIndex = static_cast<float>(frames.size() - 1u);
        const uint32_t segmentCount = data.GetSegmentCount();
        std::vector<float> runBoundaries;
        for (uint32_t i = 0; i <= segmentCount; ++i)
        {
            const float t = static_cast<float>(i) / static_cast<float>(segmentCount);
            const float distance = GameEngine::Spline::ParametricToDistance(data, t);
            runBoundaries.push_back(
                std::min(std::max(distance * (lastIndex / data.TotalArcLength), 0.0f), lastIndex));
        }

        const FencePieceBounds span{{0.0f, 0.0f, 0.0f}, {kPieceHalfLength, 0.8f, 0.1f}};
        const std::vector<FencePieceBounds> spanPieces{span};

        FenceLayoutParams layout;
        layout.RunBoundaries = std::span<const float>(runBoundaries);
        layout.PostPitch = recipe.PostPitch;
        layout.SpanMaxStretch = recipe.SpanMaxStretch;
        layout.SpanGrade = recipe.SpanGrade;
        layout.PlantMode = recipe.PlantMode;
        layout.SpanPieces = std::span<const FencePieceBounds>(spanPieces);

        const SplineConformTarget target = recipe.ConformTarget;
        layout.Probe = [&world, target](const Vector3& at, float& outAltitude, Vector3& outNormal)
        {
            Vector3 hit;
            Vector3 hitNormal;
            if (!SettledConformRayDown(world, GameEngine::Mathematics::WorldPosition{}, at, hit, &hitNormal, nullptr, target))
                return false;
            outAltitude = hit.y;
            outNormal = hitNormal;
            return true;
        };

        BuiltFence built;
        built.Layout = BuildFenceLayout(center, layout);
        built.SpanCount = built.Layout.Spans.size();
        for (const GameEngine::SplineLayout::FenceStation& station : built.Layout.Stations)
        {
            built.MaxStationHeightAboveGround =
                std::max(built.MaxStationHeightAboveGround, station.Pose.Base.y - kGroundY);
        }
        return built;
    }
};

// The defect and its cure in one assertion set. Scene mode really does stand the
// run on the canopy, and TerrainOnly really does reach the ground under it —
// either half alone would pass on a target that did nothing.
TEST_F(FenceConformTargetTests, AFenceUnderACanopyStandsOnItUntilTheAuthorSaysTerrainOnly)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);
    CreateFlatTerrain(*world);
    CreateCanopyOver(*world, 4.0f, 3.0f); // covers x 1..7 of the run

    const GameEngine::Spline::SplineData line = MakeFenceLine(-8.0f, 8.0f);

    SplineFence scene{};
    scene.ConformTarget = SplineConformTarget::Scene;
    const BuiltFence rode = BuildFence(*world, line, scene);

    SplineFence terrainOnly{};
    terrainOnly.ConformTarget = SplineConformTarget::TerrainOnly;
    const BuiltFence hugged = BuildFence(*world, line, terrainOnly);

    ASSERT_GT(rode.SpanCount, 0u) << "the whole-scene fence built nothing at all";
    ASSERT_GT(hugged.SpanCount, 0u) << "the terrain-only fence built nothing at all";

    EXPECT_GT(rode.MaxStationHeightAboveGround, 5.0f)
        << "Scene mode must still stand the run on the canopy — that IS the reported behaviour, "
           "and if it no longer does, the terrain-only assertion below stops proving anything";

    EXPECT_LT(hugged.MaxStationHeightAboveGround, 0.05f)
        << "a terrain-only fence put a station " << hugged.MaxStationHeightAboveGround
        << " m above the ground: the conform target is not reaching the stations";
}

// The fence-specific blast radius: the prop does not merely lift the stations
// under it, it re-counts the run. This is what makes a wrong conform hit on a
// fence a whole-run defect rather than a local one.
TEST_F(FenceConformTargetTests, ACanopyOverheadChangesHowManySpansTheRunBuilds)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);
    CreateFlatTerrain(*world);
    CreateCanopyOver(*world, 4.0f, 3.0f);

    const GameEngine::Spline::SplineData line = MakeFenceLine(-8.0f, 8.0f);

    SplineFence scene{};
    scene.ConformTarget = SplineConformTarget::Scene;
    SplineFence terrainOnly{};
    terrainOnly.ConformTarget = SplineConformTarget::TerrainOnly;

    const BuiltFence rode = BuildFence(*world, line, scene);
    const BuiltFence hugged = BuildFence(*world, line, terrainOnly);

    // 16 m of ground over 2 m pieces.
    EXPECT_EQ(hugged.SpanCount, 8u)
        << "the terrain-only run no longer fills its 16 m with 2 m pieces, so the count below "
           "is being compared against the wrong baseline";
    EXPECT_GT(rode.SpanCount, hugged.SpanCount)
        << "the climb up and down the canopy did not lengthen the run, so this test is no longer "
           "measuring the amplification it exists to pin";
}

// The control: with nothing overhanging, the two targets must agree exactly.
// Without this, a TerrainOnly that simply ignored the scene would pass the
// tests above while being wrong everywhere else.
TEST_F(FenceConformTargetTests, WithNothingOverheadBothTargetsBuildTheSameFence)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);
    CreateFlatTerrain(*world);

    const GameEngine::Spline::SplineData line = MakeFenceLine(-8.0f, 8.0f);

    SplineFence scene{};
    scene.ConformTarget = SplineConformTarget::Scene;
    SplineFence terrainOnly{};
    terrainOnly.ConformTarget = SplineConformTarget::TerrainOnly;

    const BuiltFence a = BuildFence(*world, line, scene);
    const BuiltFence b = BuildFence(*world, line, terrainOnly);

    ASSERT_GT(a.SpanCount, 0u);
    EXPECT_EQ(a.SpanCount, b.SpanCount);
    ASSERT_EQ(a.Layout.Stations.size(), b.Layout.Stations.size());
    for (std::size_t i = 0; i < a.Layout.Stations.size(); ++i)
    {
        EXPECT_NEAR(a.Layout.Stations[i].Pose.Base.y, b.Layout.Stations[i].Pose.Base.y, 1.0e-4f)
            << "station " << i << " disagrees between the two targets over bare terrain";
    }
}

// A slab stands on coarse terrain far from the camera, and the finest terrain there is above the slab's top. A ray
// reads no page: it stops on the slab and counts as coarse, so its recipe builds again when the page lands. Then
// it stops on the terrain.
TEST_F(FenceConformTargetTests, ASceneRayOnAMeshOverCoarseTerrainCountsAsCoarseUntilTheFinestPageLands)
{
    using namespace GameEngine::TerrainECS;
    using GameEngine::Mathematics::WorldPosition;
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);
    TerrainService& service = TerrainService::Get();
    constexpr float kLineZ = 301.5f;
    const Vector3 camera(500.0f, 50.0f, kLineZ);
    const auto heightAt = [&service](const PagedTiledTerrain& paged, const WorldTransform& transform, float x)
    {
        SurfaceHeightSample sample;
        EXPECT_TRUE(service.SurfaceQuery(paged.Component, transform)
                        .SampleHeight(WorldPosition{x, 0.0, kLineZ}, SurfaceHeightPolicy::AcceptCoarse, sample));
        return sample;
    };
    const auto addTerrain = [world](const PagedTiledTerrain& paged)
    {
        WorldTransform transform{};
        transform.Position = WorldPosition{paged.Component.SizeX * 0.5, 0.0, paged.Component.SizeZ * 0.5};
        Entity entity = world->Create();
        entity.Set(paged.Component);
        entity.Set(transform);
        world->ProcessCommands();
        return transform;
    };

    // One terrain gives the finest heights along a line; a second one, the same bytes with its finest pages not
    // loaded, is the case. Coarse pages land on workers, so two terrains can hold different ones: the case takes its
    // coarse heights from the terrain that it casts at.
    PagedTiledTerrain survey = CreatePagedTiledTerrain(service, 2048.0f, 1024.0f, 16.0f);
    survey.Request.GpuPages = false;
    ASSERT_TRUE(StreamPagesUntilTheCameraPageLands(service, survey, camera));
    const WorldTransform surveyTransform = addTerrain(survey);
    std::vector<std::pair<float, float>> finestHeights;
    for (float x = 1400.5f; x < 1900.0f; x += 7.0f)
    {
        ASSERT_TRUE(FetchFinestSurfaceHeightPage(*world, WorldPosition{x, 0.0, kLineZ}));
        finestHeights.emplace_back(x, heightAt(survey, surveyTransform, x).Height);
    }
    world->Clear();

    PagedTiledTerrain paged = CreatePagedTiledTerrain(service, 2048.0f, 1024.0f, 16.0f);
    paged.Request.GpuPages = false;
    ASSERT_TRUE(StreamPagesUntilTheCameraPageLands(service, paged, camera));
    const WorldTransform transform = addTerrain(paged);
    float probeX = 0.0f;
    float coarseY = 0.0f;
    float finestY = 0.0f;
    for (const auto& [x, finest] : finestHeights)
    {
        const SurfaceHeightSample coarse = heightAt(paged, transform, x);
        ASSERT_EQ(coarse.Detail, SurfaceHeightDetail::Coarse) << "the finest page at " << x << " is loaded";
        if (finest - coarse.Height > finestY - coarseY)
        {
            probeX = x;
            coarseY = coarse.Height;
            finestY = finest;
        }
    }
    ASSERT_GT(finestY - coarseY, 0.4f) << "no surveyed point has its finest height above its coarse one";
    const float slabTopY = 0.5f * (coarseY + finestY);
    CreateBox(*world, WorldPosition{probeX, slabTopY - 1.0f, kLineZ}, Vector3(2.0f, 1.0f, 2.0f));

    Vector3 hit;
    GameEngine::SplineRecipes::ConformMissTally tally;
    ASSERT_TRUE(SettledConformRayDown(*world, WorldPosition{}, Vector3(probeX, 0.0f, kLineZ), hit, nullptr, &tally,
                                      SplineConformTarget::Scene));
    EXPECT_NEAR(hit.y, slabTopY, 0.01f);
    EXPECT_EQ(tally.CoarseHeights, 1u) << "the recipe does not follow the page under the slab";
    EXPECT_EQ(heightAt(paged, transform, probeX).Detail, SurfaceHeightDetail::Coarse) << "the ray read a page";

    ASSERT_TRUE(FetchFinestSurfaceHeightPage(*world, WorldPosition{probeX, 0.0, kLineZ}));
    tally = {};
    ASSERT_TRUE(SettledConformRayDown(*world, WorldPosition{}, Vector3(probeX, 0.0f, kLineZ), hit, nullptr, &tally,
                                      SplineConformTarget::Scene));
    EXPECT_NEAR(hit.y, finestY, 0.05f) << "the ray stopped on the slab at " << slabTopY;
    EXPECT_EQ(tally.CoarseHeights, 0u);
}

// A recipe's pieces are never the ground of a recipe: the ray passes through a generated box to the terrain, and stops
// on the same box when a scene holds it.
TEST_F(FenceConformTargetTests, AConformRayPassesThroughGeneratedPieces)
{
    World* world = GetWorld();
    CreateFlatTerrain(*world);
    const GameEngine::ECS::EntityHandle canopy = CreateCanopyOver(*world, 0.0f, 4.0f);
    const Vector3 sample(1.0f, kGroundY, 1.0f);
    Vector3 hit;
    ASSERT_TRUE(SettledConformRayDown(*world, GameEngine::Mathematics::WorldPosition{}, sample, hit));
    ASSERT_NEAR(hit.y, kCanopyTopY, 1.0e-3f);

    world->AddComponentImmediate(canopy, GameEngine::Components::RuntimeOnlyEntity{});
    ASSERT_TRUE(SettledConformRayDown(*world, GameEngine::Mathematics::WorldPosition{}, sample, hit));
    EXPECT_NEAR(hit.y, kGroundY, 1.0e-3f) << "the ray stopped on a generated piece";
}

// The default is unchanged in every direction: a fence recipe that says nothing
// conforms to the whole scene, exactly as every fence authored before the field
// existed did. Changing this would silently re-place authored content on load.
TEST_F(FenceConformTargetTests, TheDefaultTargetIsStillTheWholeScene)
{
    const SplineFence fresh{};
    EXPECT_EQ(fresh.ConformTarget, SplineConformTarget::Scene);
}
