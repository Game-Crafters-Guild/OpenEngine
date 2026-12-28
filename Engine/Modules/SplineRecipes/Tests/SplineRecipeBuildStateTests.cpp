// What the recipe controllers keep for each recipe: the build state, the scene's settled summary and
// the bounds of a fence's parts.

#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplineExtrude.h"
#include "Components/Spline/SplineFence.h"
#include "Components/Spline/SplinePaving.h"
#include "Components/Spline/SplinePlacement.h"
#include "Components/Spline/SplineWall.h"
#include "Components/Hierarchy.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/RenderServices.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Mathematics/Ray.h"
#include "Mathematics/Vector3.h"
#include "MarkupECS/MarkupService.h"
#include "PageStreaming/Height/HeightPageLayer.h"
#include "PageStreaming/PageSampleRect.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "PagedTiledTerrain.h"
#include "PathfindingECS/NavigationService.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Scene/MeshBvhCache.h"
#include "Scene/SceneRaycast.h"
#include "Scene/SceneTlas.h"
#include "Scripting/ScriptsConfig.h"
#include "SharedHeadlessDevice.h"
#include "SplineECS/SplineNetwork.h"
#include "SplineECS/SplineService.h"
#include "SplineRecipes/RecipeBuildStates.h"
#include "SplineRecipes/FenceRecipeLayout.h"
#include "SplineRecipes/RecipeControllers.h"
#include "SplineRecipes/SplineRecipesScriptApi.h"
#include "SplineRecipes/SplineRebuildGate.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "SplineRecipeTestWorld.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainService.h"
#include "WorkerBlocker.h"

#include <gtest/gtest.h>

#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace GameEngine::SplineRecipes
{
namespace
{

TEST_F(SplineRecipeBuildStateTests, ARecipeIsPendingUntilItsFirstBuildAndBuiltAfter)
{
    const ECS::EntityHandle road = CreateExtrude(2);
    EXPECT_EQ(StateOf(road), BuildState::Pending);
    EXPECT_FALSE(m_Controllers.BuildStates().IsSceneSettled(m_World))
        << "a recipe that no update has seen settled the scene";
    EXPECT_FALSE(m_Controllers.BuildStates().IsSceneSettledAtLastUpdate(m_World));

    Update();

    EXPECT_EQ(StateOf(road), BuildState::Built);
    EXPECT_TRUE(m_Controllers.BuildStates().IsSceneSettled(m_World));
    EXPECT_TRUE(m_Controllers.BuildStates().IsSceneSettledAtLastUpdate(m_World));

    // A reset drops what the last update found: a recipe of the next scene keeps it unsettled.
    m_Controllers.ReleaseSceneScoped(m_World, &m_RenderServices);
    m_World.Clear();
    CreateExtrude(2);
    EXPECT_FALSE(m_Controllers.BuildStates().IsSceneSettledAtLastUpdate(m_World))
        << "the update before the reset settled the scene";
}

// A host can update its own world beside the world of the rendering loop. The states of the loop's
// recipe system then answer for that world from its recipes: settled with none, so a navigation
// bake there does not wait for an update that never comes.
TEST_F(SplineRecipeBuildStateTests, AWorldTheControllersDoNotUpdateIsSettledOnlyWithNoRecipe)
{
    CreateExtrude(2);
    Update();
    const RecipeBuildStates& states = m_Controllers.BuildStates();
    ASSERT_TRUE(states.IsSceneSettledAtLastUpdate(m_World));

    ECS::World other;
    EXPECT_TRUE(states.IsSceneSettledAtLastUpdate(other))
        << "a world with no recipe waits for an update of the controllers";

    const ECS::EntityHandle road = other.CreateEntity();
    other.AddComponentImmediate(road, Components::SplineComponent{});
    other.AddComponentImmediate(road, Components::SplineExtrude{});
    other.AddComponentImmediate(road, Components::WorldTransform{});
    EXPECT_FALSE(states.IsSceneSettledAtLastUpdate(other)) << "a recipe that no update has seen settled the scene";
}

// The script API answers on the main thread only: a call from another thread is refused and
// returns the default, not the state.
TEST_F(SplineRecipeBuildStateTests, AQueryFromAnotherThreadIsRefused)
{
    const ECS::EntityHandle prop = m_World.CreateEntity();
    m_World.AddComponentImmediate(prop, Components::WorldTransform{});
    ASSERT_TRUE(SplineRecipes::IsSceneSettled(m_World)) << "a world with no recipe is not settled on the main thread";
    ASSERT_EQ(SplineRecipes::StateOf(m_World, prop).State, BuildState::Built);

    bool settled = true;
    BuildState state = BuildState::Built;
    std::thread caller([&] {
        settled = SplineRecipes::IsSceneSettled(m_World);
        state = SplineRecipes::StateOf(m_World, prop).State;
    });
    caller.join();

    EXPECT_FALSE(settled) << "IsSceneSettled answered off the main thread";
    EXPECT_EQ(state, BuildState::Pending) << "StateOf answered off the main thread";
}

TEST_F(SplineRecipeBuildStateTests, ARecipeOverATerrainThatIsNotLoadedIsHeldAndBuildsWhenItLands)
{
    const ECS::EntityHandle terrainEntity = CreateUnloadedTerrain(Vector3(0.0f, 0.0f, 0.0f));
    CreateUnloadedTerrain(Vector3(5000.0f, 0.0f, 5000.0f));
    const ECS::EntityHandle road = CreateExtrude(2);

    Update();
    EXPECT_EQ(StateOf(road), BuildState::Held);
    EXPECT_EQ(m_Controllers.BuildStates().ReasonOf(m_World, road), kHeldForTerrainReason);
    EXPECT_FALSE(m_Controllers.BuildStates().IsSceneSettled(m_World));

    Terrain::TerrainConfig config{};
    config.HeightmapWidth = config.HeightmapHeight = 17;
    config.WorldSizeX = config.WorldSizeZ = 32.0f;
    config.LODLevels = 2;
    const auto handle = TerrainECS::TerrainService::Get().CreateTerrain(config);
    auto* terrain = m_World.GetComponentForWrite<Components::Terrain>(terrainEntity);
    ASSERT_NE(terrain, nullptr);
    terrain->TerrainDataHandle = handle.Index;
    terrain->TerrainDataGeneration = handle.Generation;

    for (int frame = 0; frame < 4 && StateOf(road) != BuildState::Built; ++frame)
        Update();
    EXPECT_EQ(StateOf(road), BuildState::Built)
        << "the held recipe never built once the terrain under it landed, with a far terrain still not loaded";
    EXPECT_TRUE(m_Controllers.BuildStates().ReasonOf(m_World, road).empty());
    EXPECT_TRUE(m_Controllers.BuildStates().IsSceneSettled(m_World));
}

TEST_F(SplineRecipeBuildStateTests, AFarTerrainThatIsNotLoadedDoesNotHoldTheRecipe)
{
    CreateUnloadedTerrain(Vector3(5000.0f, 0.0f, 5000.0f));
    const ECS::EntityHandle road = CreateExtrude(2);

    Update();

    EXPECT_EQ(StateOf(road), BuildState::Built) << "a terrain far from the run held its first build";
    EXPECT_TRUE(m_Controllers.BuildStates().IsSceneSettled(m_World));
}

TEST_F(SplineRecipeBuildStateTests, ARecipeOnASplineOfOnePointFailsWithTheReason)
{
    const ECS::EntityHandle road = CreateExtrude(1);

    Update();

    EXPECT_EQ(StateOf(road), BuildState::Failed);
    EXPECT_EQ(m_Controllers.BuildStates().ReasonOf(m_World, road), kSplineTooShortReason);
    const auto failures = m_Controllers.BuildStates().Failures(m_World);
    ASSERT_EQ(failures.size(), 1u);
    EXPECT_EQ(failures[0].Recipe, road);
    EXPECT_TRUE(m_Controllers.BuildStates().IsSceneSettled(m_World)) << "a Failed recipe kept the scene unsettled";
}

TEST_F(SplineRecipeBuildStateTests, ARecipeThatMakesNoChunkIsBuiltWithTheReason)
{
    const ECS::EntityHandle river = CreateExtrude(2);
    m_World.GetComponentForWrite<Components::SplineExtrude>(river)->WidthMode =
        Components::SplineExtrudeWidthMode::FitToBanks;

    Update();
    EXPECT_EQ(StateOf(river), BuildState::Built);
    EXPECT_EQ(m_Controllers.BuildStates().ReasonOf(m_World, river), kNoTerrainToFillReason);

    Update();
    EXPECT_EQ(m_Controllers.BuildStates().ReasonOf(m_World, river), kNoTerrainToFillReason)
        << "the reason went away on an update that did not build again";
    EXPECT_TRUE(m_Controllers.BuildStates().IsSceneSettled(m_World));
}

std::string GroundedRecipeName(const ::testing::TestParamInfo<GroundedRecipe>& info)
{
    return GroundedRecipeNameOf(info.param);
}

class SplineRecipeStreamedGroundTests : public StreamedGroundFixture,
                                        public ::testing::WithParamInterface<GroundedRecipe>
{
};

// A read of a height page can take tens of milliseconds, so no build makes one on the frame thread.
TEST_P(SplineRecipeStreamedGroundTests, ARecipeOverGroundThatIsNotLoadedKeepsItsPiecesUntilTheHeightsLand)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    const ECS::EntityHandle recipe = CreateGroundedRecipe(GetParam());
    ASSERT_FALSE(IsFinestPageLoadedAt(kRunX, kRunZ)) << "the case is void";

    for (uint32 update = 0; update < 4; ++update)
    {
        Update();
        EXPECT_FALSE(IsFinestPageLoadedAt(kRunX, kRunZ)) << "the build read a page on the frame thread";
        EXPECT_EQ(StateOf(recipe), BuildState::Held);
    }
    EXPECT_EQ(m_Controllers.BuildStates().ReasonOf(m_World, recipe), kHeldForGroundHeightsReason);
    StreamUntilBuilt(recipe);
    EXPECT_TRUE(IsFinestPageLoadedAt(kRunX, kRunZ));
    const float64 height = MeanPieceHeight(recipe);

    // The same recipe at another place that is not loaded: its pieces stand until the heights there land.
    constexpr float32 kNextRunZ = kRunZ + 500.0f;
    m_World.GetComponentForWrite<Components::WorldTransform>(recipe)->Position.Z = kNextRunZ;
    ASSERT_FALSE(IsFinestPageLoadedAt(kRunX, kNextRunZ)) << "the case is void";
    for (uint32 update = 0; update < 4; ++update)
        Update();
    EXPECT_EQ(StateOf(recipe), BuildState::Held);
    EXPECT_FALSE(IsFinestPageLoadedAt(kRunX, kNextRunZ)) << "the build read a page on the frame thread";
    EXPECT_EQ(MeanPieceHeight(recipe), height) << "the pieces changed before the heights landed";
    StreamUntilBuilt(recipe);
    EXPECT_NE(MeanPieceHeight(recipe), height) << "the pieces are not on the ground of the new place";
}

// The height store of a terrain can fail, and the terrain then never has a height.
TEST_P(SplineRecipeStreamedGroundTests, ARecipeOverATerrainThatNeverGetsHeightsBuildsWhenTheWaitForItEnds)
{
    CreateStreamedTerrain(); // no frame of its height pages runs
    const ECS::EntityHandle recipe = CreateGroundedRecipe(GetParam());
    Update();
    ASSERT_EQ(StateOf(recipe), BuildState::Held);
    ASSERT_EQ(m_Controllers.BuildStates().ReasonOf(m_World, recipe), kHeldForTerrainReason);

    Update(kFirstBuildDeferBudgetSeconds);
    for (uint32 update = 0; update < 4; ++update)
        Update();
    EXPECT_EQ(StateOf(recipe), BuildState::Built) << m_Controllers.BuildStates().ReasonOf(m_World, recipe);
}

// An edit settles for a time before it is built. The heights under the new place load in that time.
TEST_P(SplineRecipeStreamedGroundTests, TheHeightsUnderAnEditedRunLoadWhileTheEditSettles)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    const ECS::EntityHandle recipe = CreateGroundedRecipe(GetParam());
    StreamUntilBuilt(recipe);
    constexpr float32 kNextRunZ = kRunZ + 500.0f;
    m_World.GetComponentForWrite<Components::WorldTransform>(recipe)->Position.Z = kNextRunZ;
    ASSERT_FALSE(IsFinestPageLoadedAt(kRunX, kNextRunZ)) << "the case is void";

    Update();
    EXPECT_EQ(StateOf(recipe), BuildState::Pending);
    constexpr uint32 kMostFrames = 500;
    for (uint32 frame = 0; frame < kMostFrames && !IsFinestPageLoadedAt(kRunX, kNextRunZ); ++frame)
        StreamOneFrame();
    EXPECT_TRUE(IsFinestPageLoadedAt(kRunX, kNextRunZ)) << "no height loads before the edit has settled";
    StreamUntilBuilt(recipe);
}

// A camera that moves loads and drops height pages all the time. A recipe whose rays read the finest ground has
// nothing to gain from them, under its run or away from it, so it keeps its pieces.
TEST_P(SplineRecipeStreamedGroundTests, APageThatLandsAfterABuildOnTheFinestGroundSchedulesNoRebuild)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    const ECS::EntityHandle recipe = CreateGroundedRecipe(GetParam());
    StreamUntilBuilt(recipe);
    ASSERT_EQ(StateOf(recipe), BuildState::Built);
    Update();
    ASSERT_EQ(StateOf(recipe), BuildState::Built) << "the pages that the build waited for scheduled its next rebuild";
    const uint64 stamp = ConformSurfaceRevision(m_World, nullptr, UnboundedConformRun());

    ASSERT_TRUE(StreamWithCameraAt(kRunX));
    ASSERT_NE(ConformSurfaceRevision(m_World, nullptr, UnboundedConformRun()), stamp)
        << "no page landed: the case is void";
    Update();
    EXPECT_EQ(StateOf(recipe), BuildState::Built) << "a page that landed scheduled a rebuild";
}

TEST_P(SplineRecipeStreamedGroundTests, AGroundEditSchedulesARebuildOnlyOfTheRecipeItReaches)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    const ECS::EntityHandle recipe = CreateGroundedRecipe(GetParam());
    StreamUntilBuilt(recipe);
    ASSERT_EQ(StateOf(recipe), BuildState::Built);
    const float64 height = MeanPieceHeight(recipe);

    ASSERT_TRUE(RaiseGround(PageStreaming::PageSampleRect{700u, 280u, 740u, 320u}));
    Update();
    EXPECT_EQ(StateOf(recipe), BuildState::Built) << "an edit 750 m from the run scheduled a rebuild";

    ASSERT_TRUE(RaiseGround(PageStreaming::PageSampleRect{1480u, 280u, 1520u, 320u}));
    Update();
    EXPECT_EQ(StateOf(recipe), BuildState::Pending) << "an edit under the run scheduled no rebuild";
    StreamUntilBuilt(recipe);
    EXPECT_EQ(StateOf(recipe), BuildState::Built);
    EXPECT_NEAR(MeanPieceHeight(recipe) - height, kRaiseMeters, 0.05) << "the pieces are not on the raised ground";
}

// A run that hangs over the terrain's edge missed ground, so a page that lands in its box can still move it. The pages
// that its own build waited for cannot. The page that lands is inside the turn of each run, where no recipe asks for it.
TEST_P(SplineRecipeStreamedGroundTests, APageThatLandsRebuildsOnlyARecipeWhoseBuildMissedGround)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    constexpr float32 kPageEdgeZ = 2.0f * static_cast<float32>(PageStreaming::kPageOwnedSamples);
    constexpr float32 kPageEdgeX = 12.0f * static_cast<float32>(PageStreaming::kPageOwnedSamples);
    const ECS::EntityHandle hanging =
        CreateTurningGroundedRecipe(GetParam(), Mathematics::WorldPosition{kTerrainEdgeX, 0.0, kPageEdgeZ});
    const ECS::EntityHandle grounded =
        CreateTurningGroundedRecipe(GetParam(), Mathematics::WorldPosition{kPageEdgeX, 0.0, kPageEdgeZ});
    StreamUntilBuilt(hanging);
    StreamUntilBuilt(grounded);
    Update();
    ASSERT_EQ(StateOf(hanging), BuildState::Built) << "the pages that the build loaded scheduled its next rebuild";
    ASSERT_EQ(StateOf(grounded), BuildState::Built);

    ASSERT_TRUE(LandFinestPageAt(kTerrainEdgeX - 6.0f, kPageEdgeZ - 6.0f)) << "no page landed: the case is void";
    ASSERT_TRUE(LandFinestPageAt(kPageEdgeX - 6.0f, kPageEdgeZ - 6.0f)) << "no page landed: the case is void";
    Update();
    EXPECT_EQ(StateOf(hanging), BuildState::Pending) << "a recipe that missed ground does not follow the pages";
    EXPECT_EQ(StateOf(grounded), BuildState::Built) << "a recipe on the finest ground follows the pages";
}

// 300 km from the origin the run's box is in the frame of its placer's anchor, and the terrain is in the world's.
TEST_P(SplineRecipeStreamedGroundTests, AnEditUnderARecipeFarFromTheOriginSchedulesARebuild)
{
    const Mathematics::WorldPosition far{300000.0, 0.0, 300000.0};
    Terrain::TerrainConfig config{};
    config.HeightmapWidth = config.HeightmapHeight = 33;
    config.WorldSizeX = config.WorldSizeZ = 64.0f;
    config.LODLevels = 2;
    auto& service = TerrainECS::TerrainService::Get();
    const auto handle = service.CreateTerrain(config);
    Components::Terrain terrain{};
    terrain.SizeX = terrain.SizeZ = config.WorldSizeX;
    terrain.TerrainDataHandle = handle.Index;
    terrain.TerrainDataGeneration = handle.Generation;
    const ECS::EntityHandle terrainEntity = m_World.CreateEntity();
    m_World.AddComponentImmediate(terrainEntity, terrain);
    Components::WorldTransform transform{};
    transform.Position = far;
    m_World.AddComponentImmediate(terrainEntity, transform);
    const ECS::EntityHandle recipe = CreateGroundedRecipe(GetParam(), far);
    UpdateUntilBuilt(recipe, 4);
    ASSERT_EQ(StateOf(recipe), BuildState::Built);

    service.GetTerrainData(handle)->MarkFullDirty();
    Update();
    EXPECT_EQ(StateOf(recipe), BuildState::Pending) << "the edit under the run scheduled no rebuild";
}

INSTANTIATE_TEST_SUITE_P(EveryGroundedRecipe, SplineRecipeStreamedGroundTests,
                         ::testing::Values(GroundedRecipe::Extrude, GroundedRecipe::Fence, GroundedRecipe::Placement,
                                           GroundedRecipe::Wall),
                         GroundedRecipeName);

// The recipes that stand on the meshes of the scene, over a world whose scene TLAS works on one worker.
class SceneTreeRecipeTests : public StreamedGroundFixture, public ::testing::WithParamInterface<GroundedRecipe>
{
protected:
    ECS::EntityHandle CreateRecipeOnTheScene()
    {
        const ECS::EntityHandle recipe = CreateGroundedRecipe(GetParam());
        const auto conform = [this, recipe]<typename RecipeT>(const RecipeT*)
        {
            if (auto* component = m_World.GetComponentForWrite<RecipeT>(recipe))
                component->ConformTarget = Components::SplineConformTarget::Scene;
        };
        conform(static_cast<const Components::SplineExtrude*>(nullptr));
        conform(static_cast<const Components::SplineFence*>(nullptr));
        conform(static_cast<const Components::SplinePlacement*>(nullptr));
        conform(static_cast<const Components::SplineWall*>(nullptr));
        return recipe;
    }

    // Waits for the tree and for the builds on the worker.
    void FinishJobs()
    {
        while (Scene::GetSceneTlas(m_World).IsWorkInFlightForTesting())
            std::this_thread::yield();
        m_World.GetJobSystem()->Submit([] {}, JobSystem::JobPriority::Background).Wait();
    }
};

// A rebuild that meets the scene TLAS at work holds, casts no ray and does not take the work over. It lands in an
// update after the work. Each rebuild waits for one update, so only a longer wait shows a reason.
TEST_P(SceneTreeRecipeTests, ARebuildDoesNotWaitForTheSceneTree)
{
    JobSystem::WorkStealingThreadPool pool(1);
    m_World.SetJobSystem(&pool);
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kRunX));
    const ECS::EntityHandle recipe = CreateRecipeOnTheScene();
    {
        TestUtils::WorkerBlocker blocker(pool);
        // A first build waits for its terrain before it asks for the meshes.
        uint32 terrainWaits = 0;
        do
            Update();
        while (m_Controllers.BuildStates().ReasonOf(m_World, recipe) == kHeldForTerrainReason && ++terrainWaits < 8u);
        EXPECT_EQ(StateOf(recipe), BuildState::Pending) << m_Controllers.BuildStates().ReasonOf(m_World, recipe);
        for (uint32 update = 0; update < 3u; ++update)
            Update();
        EXPECT_TRUE(Scene::GetSceneTlas(m_World).IsWorkInFlightForTesting()) << "an update waited for the tree";
        EXPECT_EQ(StateOf(recipe), BuildState::Held);
        EXPECT_EQ(m_Controllers.BuildStates().ReasonOf(m_World, recipe), kHeldForSceneMeshesReason);
        EXPECT_EQ(ChunkCount(), 0u) << "a build landed without the meshes of the scene";
    }
    for (uint32 update = 0; update < 6u && StateOf(recipe) != BuildState::Built; ++update)
    {
        FinishJobs();
        Update();
    }
    EXPECT_EQ(StateOf(recipe), BuildState::Built);
    EXPECT_GT(ChunkCount(), 0u);
    m_World.SetJobSystem(nullptr);
}

// A mesh that moves in every update gives the tree new work in every update. A rebuild lands all the same.
TEST_P(SceneTreeRecipeTests, ARebuildLandsWhileAMeshMovesInEveryUpdate)
{
    JobSystem::WorkStealingThreadPool pool(1);
    m_World.SetJobSystem(&pool);
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kRunX));
    const ECS::EntityHandle prop = CreateUnloadedModel(Vector3(kRunX + 400.0f, 0.0f, kRunZ), RegisterCubeModel(1.0f));
    const ECS::EntityHandle recipe = CreateRecipeOnTheScene();
    for (uint32 update = 0; update < 10u && StateOf(recipe) != BuildState::Built; ++update)
    {
        auto* transform = m_World.GetComponentForWrite<Components::WorldTransform>(prop);
        transform->Position.Y += 1.0;
        ++transform->Version;
        FinishJobs();
        TestUtils::WorkerBlocker blocker(pool); // work that starts in the update does not end in it
        Update();
    }
    EXPECT_EQ(StateOf(recipe), BuildState::Built) << "the moving mesh keeps the recipe from its build";
    EXPECT_GT(ChunkCount(), 0u);
    m_World.SetJobSystem(nullptr);
}

// A wall reads the meshes of the scene only when it builds: at rest it asks for no tree, and an edit builds it again. The
// others follow the meshes under them, so they ask for one in each update.
TEST_P(SceneTreeRecipeTests, OnlyARecipeThatFollowsTheMeshesAsksForATreeAtRest)
{
    JobSystem::WorkStealingThreadPool pool(1);
    m_World.SetJobSystem(&pool);
    const ECS::EntityHandle prop = CreateUnloadedModel(Vector3(kRunX + 400.0f, 0.0f, kRunZ), RegisterCubeModel(1.0f));
    const ECS::EntityHandle recipe = CreateRecipeOnTheScene();
    const auto updateWhileThePropMoves = [&]
    {
        auto* transform = m_World.GetComponentForWrite<Components::WorldTransform>(prop);
        transform->Position.Y += 1.0;
        ++transform->Version;
        Update();
        FinishJobs();
    };
    for (uint32 update = 0; update < 8u; ++update)
        updateWhileThePropMoves();
    ASSERT_EQ(StateOf(recipe), BuildState::Built);

    const Scene::SceneTlas& tlas = Scene::GetSceneTlas(m_World);
    const uint64 requests = tlas.GetRequestCountForTesting();
    constexpr uint32 kUpdates = 4;
    for (uint32 update = 0; update < kUpdates; ++update)
        updateWhileThePropMoves();
    if (GetParam() == GroundedRecipe::Wall)
        EXPECT_EQ(tlas.GetRequestCountForTesting(), requests);
    else
        EXPECT_GE(tlas.GetRequestCountForTesting(), requests + kUpdates);

    m_World.GetComponentForWrite<Components::WorldTransform>(recipe)->Position.X += 1.0;
    Update();
    EXPECT_NE(StateOf(recipe), BuildState::Built) << "the edit scheduled no rebuild: the case is void";
    for (uint32 update = 0; update < 8u; ++update)
        updateWhileThePropMoves();
    EXPECT_EQ(StateOf(recipe), BuildState::Built);
    m_World.SetJobSystem(nullptr);
}

// A recipe and a mesh under it that come in one update, while a tree of the update before is ready: the build stands on
// the mesh. A wall does not follow the meshes under it, so a first build on the older tree would stay wrong. With no
// terrain in the world the first build comes due in the first update.
TEST_P(SceneTreeRecipeTests, AFirstBuildStandsOnAMeshThatCameWithIt)
{
    JobSystem::WorkStealingThreadPool pool(1);
    m_World.SetJobSystem(&pool);
    // Another recipe on the scene keeps a tree at hand.
    CreateGroundedRecipe(GroundedRecipe::Fence, Mathematics::WorldPosition{kRunX, 0.0, kRunZ + 100.0});
    m_World.Query<ECS::Write<Components::SplineFence>>().Each(
        [](ECS::EntityHandle, Components::SplineFence& fence)
        { fence.ConformTarget = Components::SplineConformTarget::Scene; });
    for (uint32 update = 0; update < 8u; ++update)
    {
        Update();
        FinishJobs();
    }

    // A cube of 40 m under the whole run, its picking data ready.
    constexpr float32 kHalf = 20.0f;
    const GUID model = RegisterCubeModel(kHalf);
    ASSERT_NE(Scene::MeshBvhCache::Instance().GetOrBuild(
                  model, 0, Engine::Renderer::PrimitiveGenerator::GenerateCube(kHalf)),
              nullptr);
    const ECS::EntityHandle prop = m_World.CreateEntity();
    Components::MeshRenderer renderer{};
    renderer.modelAssetGuid.Set(model);
    m_World.AddComponentImmediate(prop, renderer);
    Components::LocalBounds bounds{};
    bounds.Box.halfExtents = Vector3(kHalf, kHalf, kHalf);
    m_World.AddComponentImmediate(prop, bounds);
    Components::WorldTransform transform{};
    transform.Position = Mathematics::WorldPosition{kRunX, 0.0, kRunZ};
    transform.Version = 1u;
    m_World.AddComponentImmediate(prop, transform);
    const ECS::EntityHandle recipe = CreateRecipeOnTheScene();
    for (uint32 update = 0; update < 6u && StateOf(recipe) != BuildState::Built; ++update)
    {
        Update();
        FinishJobs();
    }
    ASSERT_EQ(StateOf(recipe), BuildState::Built);
    EXPECT_GT(MeanPieceHeight(recipe), 0.75 * kHalf) << "the build did not see the mesh";
    m_World.SetJobSystem(nullptr);
}

INSTANTIATE_TEST_SUITE_P(EveryKind, SceneTreeRecipeTests,
                         ::testing::Values(GroundedRecipe::Extrude, GroundedRecipe::Fence, GroundedRecipe::Placement,
                                           GroundedRecipe::Wall),
                         GroundedRecipeName);

// The tiles of a placement with a lateral offset stand beside its run, and read the ground there.
TEST_F(StreamedGroundFixture, AnEditUnderTheTilesOfAnOffsetPlacementRebuildsIt)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    const ECS::EntityHandle path = CreateGroundedRecipe(GroundedRecipe::Placement);
    // The run goes along +X, so its right, where a positive offset goes, is -Z.
    m_World.GetComponentForWrite<Components::SplinePlacement>(path)->LateralOffset = 20.0f;
    StreamUntilBuilt(path);
    ASSERT_EQ(StateOf(path), BuildState::Built);
    const float64 height = MeanPieceHeight(path);

    ASSERT_TRUE(RaiseGround(PageStreaming::PageSampleRect{1480u, 272u, 1520u, 290u}));
    Update();
    EXPECT_EQ(StateOf(path), BuildState::Pending) << "an edit under the tiles scheduled no rebuild";
    StreamUntilBuilt(path);
    EXPECT_NEAR(MeanPieceHeight(path) - height, kRaiseMeters, 0.05) << "the tiles are not on the raised ground";
}

// A 120 m road makes 3 chunks; a model 44 m before its start is within the margin of chunk 0 only.
constexpr uint32 kLongRoadPoints = 11;
const Vector3 kModelNearFirstChunk(-50.0f, 0.0f, 0.5f);

TEST_F(SplineRecipeBuildStateTests, AChunkNearAModelThatIsNotLoadedWaitsAndTheOthersBuild)
{
    const ECS::EntityHandle model = CreateUnloadedModel(kModelNearFirstChunk, GUID::Generate());
    const ECS::EntityHandle road = CreateExtrude(kLongRoadPoints);

    Update();
    EXPECT_EQ(StateOf(road), BuildState::Held);
    EXPECT_EQ(m_Controllers.BuildStates().ReasonOf(m_World, road), "1 model near it is still loading. It builds when the model loads.");
    EXPECT_EQ(ChunkCount(), 2u) << "the chunks far from the model did not build, or the near one did";
    EXPECT_FALSE(m_Controllers.BuildStates().IsSceneSettled(m_World));

    m_World.GetComponentForWrite<Components::MeshRenderer>(model)->modelAssetGuid.Set(
        Engine::Renderer::PrimitiveGenerator::CubeGuid());
    Update();

    EXPECT_EQ(StateOf(road), BuildState::Built) << "the waiting chunk did not build once its model was resident";
    EXPECT_EQ(ChunkCount(), 3u);
    EXPECT_TRUE(m_Controllers.BuildStates().IsSceneSettled(m_World));
}

TEST_F(SplineRecipeBuildStateTests, AModelWhoseLoadFailedEndsTheWaitWithTheReason)
{
    const GUID missing = GUID::Generate();
    CreateUnloadedModel(kModelNearFirstChunk, missing);
    const ECS::EntityHandle road = CreateExtrude(kLongRoadPoints);
    Update();
    ASSERT_EQ(StateOf(road), BuildState::Held);

    EngineCore::GetInstance().GetAssetManager().SuppressLoadRetries(missing, AssetMetadata{}, "test failure");
    Update();

    EXPECT_EQ(StateOf(road), BuildState::Failed);
    EXPECT_NE(m_Controllers.BuildStates().ReasonOf(m_World, road).find(missing.ToString()), std::string_view::npos)
        << "the reason does not name the model";
    EXPECT_EQ(ChunkCount(), 3u) << "the chunk did not build without the model";
    EngineCore::GetInstance().GetAssetManager().ClearLoadSuppressed(missing);
}

TEST_F(SplineRecipeBuildStateTests, AWaitPastTheBudgetBuildsWithoutTheModelAndFails)
{
    const GUID slow = GUID::Generate();
    CreateUnloadedModel(kModelNearFirstChunk, slow);
    const ECS::EntityHandle road = CreateExtrude(kLongRoadPoints);
    Update();
    ASSERT_EQ(StateOf(road), BuildState::Held);

    // A frame of a third of the budget: the wait ends on the third frame.
    const float32 longFrame = kConformHoldBudgetSeconds / 3.0f;
    for (int frame = 0; frame < 2; ++frame)
    {
        m_Controllers.Update(m_World, &m_RenderServices, nullptr, longFrame);
        m_World.ProcessCommands();
        ASSERT_EQ(StateOf(road), BuildState::Held) << "the wait ended before the budget, frame " << frame;
    }
    m_Controllers.Update(m_World, &m_RenderServices, nullptr, longFrame);
    m_World.ProcessCommands();

    EXPECT_EQ(StateOf(road), BuildState::Failed);
    EXPECT_NE(m_Controllers.BuildStates().ReasonOf(m_World, road).find(slow.ToString()), std::string_view::npos);
    EXPECT_EQ(ChunkCount(), 3u);
    EXPECT_TRUE(m_Controllers.BuildStates().IsSceneSettled(m_World));
}

// A model whose origin is past the margin that holds a chunk does not hold the road. Its recorded box reaches over the
// road, but it is not ground: it has no triangles. Its bind brings them, so the road builds again, once.
TEST_F(SplineRecipeBuildStateTests, ARoadBuildsAgainWhenAModelOverItBindsAndNotWhenItsRecordedBoxArrives)
{
    constexpr float32 kHalfExtent = 150.0f;
    constexpr int kFrames = 12;
    const Vector3 origin(-120.0f, -kHalfExtent, 0.5f); // the top of the box is at the road's height
    const GUID guid = RegisterCubeModel(kHalfExtent);
    const ECS::EntityHandle model = CreateUnloadedModel(origin, guid);
    const ECS::EntityHandle road = CreateExtrude(2);
    UpdateUntilBuilt(road, 4);
    ASSERT_EQ(StateOf(road), BuildState::Built);
    const auto updatesNotBuilt = [&] {
        int updates = 0;
        for (int frame = 0; frame < kFrames; ++frame)
        {
            Update();
            updates += StateOf(road) != BuildState::Built;
        }
        return updates;
    };

    Mathematics::BoundingBox box{{0.0f, 0.0f, 0.0f}, {kHalfExtent, kHalfExtent, kHalfExtent}};
    Scene::SceneTlas& tlas = Scene::GetSceneTlas(m_World);
    const uint64 beforeTheBox = tlas.Version();
    tlas.SetRecordedBounds(m_World, model, box);
    EXPECT_EQ(updatesNotBuilt(), 0) << "a box with no triangles scheduled a rebuild";
    ASSERT_NE(tlas.Version(), beforeTheBox) << "the box is not in the tree, so the check proves nothing";

    Components::LocalBounds bounds{};
    bounds.Box = box;
    m_World.AddComponentImmediate(model, bounds);
    m_World.GetComponentForWrite<Components::MeshRenderer>(model)->meshGpuHandleId = 1u;
    tlas.DropRecordedBounds(model);
    Update();
    EXPECT_EQ(StateOf(road), BuildState::Pending) << "the bind scheduled no rebuild";
    UpdateUntilBuilt(road, 8);
    EXPECT_EQ(StateOf(road), BuildState::Built);
    EXPECT_EQ(updatesNotBuilt(), 0) << "the road builds more than once for one bind";
}

// The part bounds follow a part's mesh: the rebuild after a mesh change lists the new mesh's box
// and does not list the old one.
TEST_F(SplineRecipeBuildStateTests, AFencesPartBoundsFollowAPartsMeshChange)
{
    constexpr uint32 kMaxUpdates = 8;
    constexpr float32 kSmallHalfExtent = 0.5f;
    constexpr float32 kLargeHalfExtent = 1.25f;
    const GUID small = RegisterCubeModel(kSmallHalfExtent);
    const GUID large = RegisterCubeModel(kLargeHalfExtent);
    const ECS::EntityHandle fence = CreateFence(small);
    EXPECT_TRUE(m_Controllers.FencePartBounds(fence).empty()) << "a fence that has not built lists no bounds";

    UpdateUntilBuilt(fence, kMaxUpdates);
    ASSERT_EQ(StateOf(fence), BuildState::Built);
    std::span<const FenceMeshBounds> bounds = m_Controllers.FencePartBounds(fence);
    ASSERT_EQ(bounds.size(), 1u);
    EXPECT_EQ(bounds[0].Mesh.ToGuid(), small);
    EXPECT_NEAR(bounds[0].Bounds.HalfExtents.y, kSmallHalfExtent, 1e-4f);

    m_World.GetComponentForWrite<Components::SplineFence>(fence)->Parts[0].Mesh.Set(large);
    Update();
    UpdateUntilBuilt(fence, kMaxUpdates);
    ASSERT_EQ(StateOf(fence), BuildState::Built);
    bounds = m_Controllers.FencePartBounds(fence);
    ASSERT_EQ(bounds.size(), 1u) << "the old mesh is still listed after the part changed its mesh";
    EXPECT_EQ(bounds[0].Mesh.ToGuid(), large);
    EXPECT_NEAR(bounds[0].Bounds.HalfExtents.y, kLargeHalfExtent, 1e-4f);
}

// A world snapshot restore (a play Stop, an undo) does not bring the generated pieces back: the
// controllers build them again, so the world holds one entity per piece after each restore.
TEST_F(SplineRecipeBuildStateTests, ASnapshotRestoreLeavesOneEntityPerGeneratedPiece)
{
    constexpr uint32 kMaxUpdates = 8;
    constexpr uint32 kRestores = 2;
    const ECS::EntityHandle road = CreateExtrude(4);
    const ECS::EntityHandle fence = CreateFence(RegisterCubeModel(0.5f));
    UpdateUntilBuilt(road, kMaxUpdates);
    UpdateUntilBuilt(fence, kMaxUpdates);
    ASSERT_EQ(StateOf(road), BuildState::Built);
    ASSERT_EQ(StateOf(fence), BuildState::Built);
    const uint32 pieces = ChunkCount();
    ASSERT_GT(pieces, 0u);
    const std::size_t built = m_World.GetEntityCount();
    const auto snapshot = m_World.SerializeWorld();

    for (uint32 restore = 1; restore <= kRestores; ++restore)
    {
        m_World.DeserializeWorld(snapshot);
        m_World.ProcessCommands();
        Update();
        UpdateUntilBuilt(road, kMaxUpdates);
        UpdateUntilBuilt(fence, kMaxUpdates);
        ASSERT_EQ(StateOf(road), BuildState::Built);
        ASSERT_EQ(StateOf(fence), BuildState::Built);
        EXPECT_EQ(ChunkCount(), pieces) << "after restore " << restore;
        EXPECT_EQ(m_World.GetEntityCount(), built) << "after restore " << restore;
    }
}

// A world snapshot restore does not bring the placement tiles back: the placement controller builds
// them again, so the world holds one entity per tile after each restore.
TEST_F(SplineRecipeBuildStateTests, ASnapshotRestoreLeavesOneEntityPerPlacementTile)
{
    constexpr uint32 kMaxUpdates = 8;
    constexpr uint32 kRestores = 2;
    const ECS::EntityHandle path = CreateSplineEntity(2);
    Components::SplinePlacement placement{};
    placement.StraightPool[0].Set(RegisterCubeModel(0.5f));
    placement.ConformMode = Components::SplinePlacementConform::None;
    m_World.AddComponentImmediate(path, placement);
    UpdateUntilBuilt(path, kMaxUpdates);
    ASSERT_EQ(StateOf(path), BuildState::Built);
    const uint32 tiles = ChunkCount();
    ASSERT_GT(tiles, 0u);
    const std::size_t built = m_World.GetEntityCount();
    const auto snapshot = m_World.SerializeWorld();

    for (uint32 restore = 1; restore <= kRestores; ++restore)
    {
        m_World.DeserializeWorld(snapshot);
        m_World.ProcessCommands();
        Update();
        UpdateUntilBuilt(path, kMaxUpdates);
        ASSERT_EQ(StateOf(path), BuildState::Built);
        EXPECT_EQ(ChunkCount(), tiles) << "after restore " << restore;
        EXPECT_EQ(m_World.GetEntityCount(), built) << "after restore " << restore;
    }
}

// The spline's points move without a version bump, so only a rebuild can move the chunk.
TEST(SplineConformHoldBudget, IsTwiceTheSlowestMeasuredColdSceneLoad)
{
    // The slowest of three cold-cache Release Player loads of a scene with 20,804 meshes and a
    // Scene-conform road: seconds from the start to the startup scene's ready line.
    constexpr float32 kSlowestMeasuredLoadSeconds = 32.42f;
    EXPECT_GE(kConformHoldBudgetSeconds, 2.0f * kSlowestMeasuredLoadSeconds);
}

TEST_F(SplineRecipeBuildStateTests, AMaterialSwapRebindsTheChunkAndRunsNoRebuild)
{
    const ECS::EntityHandle road = CreateExtrude(2);
    m_World.GetComponentForWrite<Components::SplineExtrude>(road)->ConformMode =
        Components::SplinePlacementConform::None;
    Update();
    ECS::EntityHandle chunk{};
    m_World.Query<ECS::Read<Components::RuntimeOnlyEntity>>().Each(
        [&](ECS::EntityHandle e, const Components::RuntimeOnlyEntity&) { chunk = e; });
    ASSERT_TRUE(m_World.IsValid(chunk));
    const float32 builtTop = ChunkTop(chunk);

    const auto& spline = *m_World.GetComponent<Components::SplineComponent>(road);
    auto* data = SplineECS::SplineService::Get().GetSplineData(
        SplineECS::SplineHandle(spline.SplineDataIndex, spline.SplineDataGeneration));
    for (auto& point : data->Points)
        point.Position.y += 10.0f;

    const GUID material = GUID::Generate();
    m_RenderServices.RegisterAndPrewarmMaterial(material, MaterialDocument::CreateDefaultPBR("Swap"));
    auto* recipe = m_World.GetComponentForWrite<Components::SplineExtrude>(road);
    recipe->Material.Set(material);
    recipe->CastShadows = false;
    for (int frame = 0; frame < 3; ++frame)
        Update();

    const auto* renderer = m_World.GetComponent<Components::MeshRenderer>(chunk);
    ASSERT_NE(renderer, nullptr) << "the swap replaced the chunk entity";
    EXPECT_EQ(renderer->materialAssetGuid.ToGuid(), material);
    EXPECT_EQ(renderer->shadowCasting, Components::ShadowCasting::Off);
    EXPECT_FALSE(m_World.GetComponent<Components::LocalBounds>(chunk)->CastShadows);
    EXPECT_FLOAT_EQ(ChunkTop(chunk), builtTop)
        << "the material swap rebuilt the geometry";

    m_World.GetComponentForWrite<Components::SplineExtrude>(road)->VerticalOffset = 1.0f;
    for (int frame = 0; frame < 3; ++frame)
        Update();
    EXPECT_GT(ChunkTop(chunk), builtTop + 10.0f)
        << "a geometry edit did not rebuild, so the check above proves nothing";
    EXPECT_EQ(m_World.GetComponent<Components::MeshRenderer>(chunk)->materialAssetGuid.ToGuid(), material);
}

// The documented reading of the query in a process whose recipe system never ran
// (docs/scripting/spline-recipes.mdx): a recipe is Pending, so only a world with no
// recipe is settled, and an entity with no recipe is Built.
TEST(SplineRecipesQuery, WithNoRecipeSystemOnlyAWorldWithNoRecipeIsSettled)
{
    ECS::World world;
    const ECS::EntityHandle prop = world.CreateEntity();
    world.AddComponentImmediate(prop, Components::WorldTransform{});
    EXPECT_TRUE(IsSceneSettled(world));
    EXPECT_EQ(StateOf(world, prop).State, BuildState::Built);

    const ECS::EntityHandle road = world.CreateEntity();
    world.AddComponentImmediate(road, Components::SplineComponent{});
    world.AddComponentImmediate(road, Components::SplineExtrude{});
    world.AddComponentImmediate(road, Components::WorldTransform{});
    EXPECT_EQ(StateOf(world, road).State, BuildState::Pending);
    EXPECT_FALSE(IsSceneSettled(world));
    EXPECT_TRUE(ReasonOf(world, road).empty());
    EXPECT_EQ(Failures(world, {}), 0);
}

// Pure-headless recipes test (no SharedHeadlessDevice / no Vulkan): verifies all kit and swept
// generators build CPU geometry with null RenderServices, preserve override material GUIDs, recover
// when a missing model becomes resident (no permanent negative cache), and release ALL generated
// chunks and headless model entries on ReleaseSceneScoped.
TEST(SplineRecipesHeadless, WithNoRenderDeviceRecipesBuildCpuGeometryAndReleaseAllEntries)
{
    EngineCore& engine = EngineCore::GetInstance();
    const bool ownsEngine = !engine.IsInitialized();
    if (ownsEngine)
    {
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
    const bool ownsSplines = !SplineECS::SplineService::IsInitialized();
    if (ownsSplines)
        SplineECS::SplineService::Initialize();
    const bool ownsTerrain = !TerrainECS::TerrainService::IsInitialized();
    if (ownsTerrain)
        TerrainECS::TerrainService::Initialize();

    std::vector<SplineECS::SplineHandle> createdSplines;
    struct TeardownGuard
    {
        EngineCore& Engine;
        bool OwnsEngine = false;
        bool OwnsTerrain = false;
        bool OwnsSplines = false;
        std::vector<SplineECS::SplineHandle>& Splines;
        ~TeardownGuard()
        {
            if (SplineECS::SplineService::IsInitialized())
            {
                auto& svc = SplineECS::SplineService::Get();
                for (SplineECS::SplineHandle h : Splines)
                    svc.DestroySpline(h);
            }
            if (OwnsTerrain && TerrainECS::TerrainService::IsInitialized())
                TerrainECS::TerrainService::Shutdown();
            if (OwnsSplines && SplineECS::SplineService::IsInitialized())
                SplineECS::SplineService::Shutdown();
            if (OwnsEngine && Engine.IsInitialized())
                Engine.Shutdown();
        }
    } guard{engine, ownsEngine, ownsTerrain, ownsSplines, createdSplines};

    ECS::World world;
    auto createSpline = [&world, &createdSplines](uint32 pointCount) -> ECS::EntityHandle {
        auto& splines = SplineECS::SplineService::Get();
        const auto handle = splines.CreateSpline(Spline::SplineType::Linear, false);
        createdSplines.push_back(handle);
        auto* data = splines.GetSplineData(handle);
        for (uint32 i = 0; i < pointCount; ++i)
            data->AddPoint(Vector3(-6.0f + 12.0f * static_cast<float32>(i), 0.0f, 0.5f), 1.0f);
        splines.RebuildCache(handle);

        const ECS::EntityHandle entity = world.CreateEntity();
        Components::SplineComponent spline{};
        spline.SplineDataIndex = handle.Index();
        spline.SplineDataGeneration = handle.Generation();
        world.AddComponentImmediate(entity, spline);
        world.AddComponentImmediate(entity, Components::WorldTransform{});
        return entity;
    };

    auto countChunks = [&world]() -> uint32 {
        uint32 count = 0u;
        world.Query<ECS::Read<Components::RuntimeOnlyEntity>>().Each(
            [&count](ECS::EntityHandle, const Components::RuntimeOnlyEntity&) { ++count; });
        return count;
    };

    const GUID cubeGuid = GUID::Generate();
    auto registerCube = [&engine](const GUID& guid, float32 halfExtent) {
        auto model = std::make_shared<ModelAsset>(guid, "headless-cube.fbx");
        Vector<Mesh> meshes;
        meshes.push_back(Engine::Renderer::PrimitiveGenerator::GenerateCube(halfExtent));
        model->SetMeshesForTest(std::move(meshes));
        engine.GetAssetManager().RegisterLoadedAsset(guid, model);
    };
    registerCube(cubeGuid, 0.5f);

    const ECS::EntityHandle road = createSpline(2);
    Components::SplineExtrude roadRecipe{};
    roadRecipe.ConformMode = Components::SplinePlacementConform::None;
    world.AddComponentImmediate(road, roadRecipe);

    const ECS::EntityHandle wall = createSpline(2);
    Components::SplineWall wallRecipe{};
    wallRecipe.ConformMode = Components::SplinePlacementConform::None;
    world.AddComponentImmediate(wall, wallRecipe);

    const GUID overrideMatGuid = GUID::Generate();
    const ECS::EntityHandle fence = createSpline(2);
    Components::SplineFence fenceRecipe{};
    fenceRecipe.Parts[0].Mesh.Set(cubeGuid);
    fenceRecipe.ConformMode = Components::SplinePlacementConform::None;
    fenceRecipe.OverrideMaterial.Set(overrideMatGuid);
    world.AddComponentImmediate(fence, fenceRecipe);

    const GUID lateCubeGuid = GUID::Generate();
    const ECS::EntityHandle path = createSpline(2);
    Components::SplinePlacement placementRecipe{};
    placementRecipe.StraightPool[0].Set(lateCubeGuid);
    placementRecipe.ConformMode = Components::SplinePlacementConform::None;
    placementRecipe.OverrideMaterial.Set(overrideMatGuid);
    world.AddComponentImmediate(path, placementRecipe);

    const ECS::EntityHandle invalidFence = world.CreateEntity();
    world.AddComponentImmediate(invalidFence, Components::SplineComponent{});
    world.AddComponentImmediate(invalidFence, Components::SplineFence{});
    world.AddComponentImmediate(invalidFence, Components::WorldTransform{});

    Rendering::MeshGPURegistry headlessRegistry;
    RecipeControllers controllers(headlessRegistry);
    controllers.Update(world, nullptr, nullptr, kFrameSeconds);
    world.ProcessCommands();

    // First pass: lateCubeGuid is not loaded yet, so placement idles without permanently caching failure.
    const RecipeBuildStates& states = controllers.BuildStates();
    EXPECT_EQ(states.StateOf(world, road).State, BuildState::Built);
    EXPECT_EQ(states.StateOf(world, wall).State, BuildState::Built);
    EXPECT_EQ(states.StateOf(world, fence).State, BuildState::Built);
    EXPECT_EQ(states.StateOf(world, invalidFence).State, BuildState::Failed);
    EXPECT_EQ(states.ReasonOf(world, invalidFence), kSplineTooShortReason);
    EXPECT_EQ(states.Failures(world).size(), 1u);
    EXPECT_TRUE(states.IsSceneSettled(world));
    EXPECT_TRUE(states.IsSceneSettledAtLastUpdate(world));
    EXPECT_GT(countChunks(), 0u);

    // Register lateCubeGuid and nudge spacing to trigger a rebuild — placement must recover cleanly.
    registerCube(lateCubeGuid, 0.5f);
    world.GetComponentForWrite<Components::SplinePlacement>(path)->Spacing = 2.5f;
    for (int i = 0; i < 4; ++i)
    {
        controllers.Update(world, nullptr, nullptr, kFrameSeconds);
        world.ProcessCommands();
    }
    EXPECT_EQ(states.StateOf(world, path).State, BuildState::Built);

    uint32 generatedWithCpuMesh = 0u;
    uint32 piecesPreservingOverride = 0u;
    world.Query<ECS::Read<Components::RuntimeOnlyEntity>, ECS::Read<Components::MeshRenderer>>().Each(
        [overrideMatGuid, &piecesPreservingOverride, &headlessRegistry, &generatedWithCpuMesh](
            ECS::EntityHandle, const Components::RuntimeOnlyEntity&, const Components::MeshRenderer& mr) {
            if (mr.materialAssetGuid.ToGuid() == overrideMatGuid)
                ++piecesPreservingOverride;
            if (!mr.modelAssetGuid.IsNull() || mr.meshGpuHandleId == 0u)
                return;
            const Rendering::MeshGPUEntry* entry =
                headlessRegistry.Find(Rendering::MeshGPUHandle(mr.meshGpuHandleId));
            ASSERT_NE(entry, nullptr);
            EXPECT_EQ(entry->uploadSeq, 0u);
            EXPECT_NE(entry->contentHash, 0u);
            ASSERT_NE(entry->cpuMesh, nullptr);
            EXPECT_FALSE(entry->cpuMesh->Vertices.empty());
            EXPECT_FALSE(entry->cpuMesh->Indices.empty());
            ++generatedWithCpuMesh;
        });
    EXPECT_GE(generatedWithCpuMesh, 2u) << "extrude and wall must register retained CPU meshes";
    EXPECT_GT(piecesPreservingOverride, 0u) << "headless kit pieces must preserve authored OverrideMaterial";

    const std::span<const FenceMeshBounds> fenceBounds = controllers.FencePartBounds(fence);
    ASSERT_EQ(fenceBounds.size(), 1u);
    EXPECT_NEAR(fenceBounds[0].Bounds.HalfExtents.y, 0.5f, 1e-4f);

    controllers.ReleaseSceneScoped(world, nullptr);
    world.ProcessCommands();
    EXPECT_EQ(countChunks(), 0u);
    EXPECT_EQ(headlessRegistry.GetEntryCount(), 0u)
        << "ReleaseSceneScoped must unregister both generated spline chunks and headless model entries";
}

// End-to-end headless loop (no Vulkan device, no RenderServices): EnableRenderingLoop(nullptr)
// runs SplineRecipeSystem into EngineCore's CPU-only mesh registry, settling the scene and making
// generated spline meshes immediately hittable by Scene::RaycastScene.
TEST(SplineRecipesHeadless, HeadlessRenderingLoopBuildsRoadMeshForSceneRaycast)
{
    EngineCore& engine = EngineCore::GetInstance();
    const bool ownsEngine = !engine.IsInitialized();
    if (ownsEngine)
    {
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

    const bool hadTerrain = TerrainECS::TerrainService::IsInitialized();
    const bool hadSplines = SplineECS::SplineService::IsInitialized();
    const bool hadNetwork = SplineECS::SplineNetwork::IsInitialized();
    const bool hadMarkup = MarkupECS::MarkupService::IsInitialized();
    const bool hadNav = PathfindingECS::NavigationService::IsInitialized();

    ASSERT_EQ(engine.GetRenderServices(), nullptr);
    ASSERT_TRUE(engine.EnableRenderingLoop(nullptr));

    SplineECS::SplineHandle splineHandle{};
    struct LoopGuard
    {
        EngineCore& Engine;
        bool OwnsEngine = false;
        bool HadTerrain = false;
        bool HadSplines = false;
        bool HadNetwork = false;
        bool HadMarkup = false;
        bool HadNav = false;
        SplineECS::SplineHandle& Spline;
        ~LoopGuard()
        {
            if (ECS::World* w = Engine.GetPrimaryWorld())
            {
                Scene::ReleaseSceneTlas(*w);
                w->Clear();
                w->ProcessCommands();
            }
            if (Spline.IsValid() && SplineECS::SplineService::IsInitialized())
                SplineECS::SplineService::Get().DestroySpline(Spline);
            Engine.DisableRenderingLoop();
            if (!HadNav && PathfindingECS::NavigationService::IsInitialized())
                PathfindingECS::NavigationService::Shutdown();
            if (!HadMarkup && MarkupECS::MarkupService::IsInitialized())
                MarkupECS::MarkupService::Shutdown();
            if (!HadNetwork && SplineECS::SplineNetwork::IsInitialized())
                SplineECS::SplineNetwork::Shutdown();
            if (!HadSplines && SplineECS::SplineService::IsInitialized())
                SplineECS::SplineService::Shutdown();
            if (!HadTerrain && TerrainECS::TerrainService::IsInitialized())
                TerrainECS::TerrainService::Shutdown();
            if (OwnsEngine && Engine.IsInitialized())
                Engine.Shutdown();
        }
    } guard{engine, ownsEngine, hadTerrain, hadSplines, hadNetwork, hadMarkup, hadNav, splineHandle};

    ASSERT_NE(engine.GetMeshRegistry(), nullptr);
    ECS::World* world = engine.GetPrimaryWorld();
    ASSERT_NE(world, nullptr);
    world->Clear();
    world->ProcessCommands();

    auto& splines = SplineECS::SplineService::Get();
    splineHandle = splines.CreateSpline(Spline::SplineType::Linear, false);
    auto* data = splines.GetSplineData(splineHandle);
    data->AddPoint(Vector3(-8.0f, 0.0f, 0.0f), 1.0f);
    data->AddPoint(Vector3(8.0f, 0.0f, 0.0f), 1.0f);
    splines.RebuildCache(splineHandle);

    const ECS::EntityHandle road = world->CreateEntity();
    Components::SplineComponent spline{};
    spline.SplineDataIndex = splineHandle.Index();
    spline.SplineDataGeneration = splineHandle.Generation();
    Components::SplineExtrude extrude{};
    extrude.ConformMode = Components::SplinePlacementConform::None;
    extrude.Width = 4.0f;
    world->AddComponentImmediate(road, spline);
    world->AddComponentImmediate(road, extrude);
    world->AddComponentImmediate(road, Components::Transform{});
    world->AddComponentImmediate(road, Components::WorldTransform{});

    constexpr uint32 kMostFrames = 2000;
    for (uint32 frame = 0; frame < kMostFrames && StateOf(*world, road).State != BuildState::Built; ++frame)
    {
        engine.StepRenderingLoop(kFrameSeconds);
        world->ProcessCommands();
        std::this_thread::sleep_for(std::chrono::milliseconds(1)); // a worker makes the mesh
    }

    EXPECT_EQ(StateOf(*world, road).State, BuildState::Built);
    EXPECT_TRUE(IsSceneSettled(*world));
    EXPECT_GT(engine.GetMeshRegistry()->GetEntryCount(), 0u);

    // A downward ray onto the road centerline must hit the generated spline mesh headlessly.
    const Mathematics::WorldRay ray{Mathematics::WorldPosition{0.0, 5.0, 0.0}, Vector3(0.0f, -1.0f, 0.0f)};
    Scene::PickOptions options{};
    options.IncludeTerrain = false;
    options.IncludePrimitives = false;
    options.IncludeBoundsFallback = false;
    const Scene::PickResult pick = Scene::RaycastScene(ray, *world, options);
    EXPECT_TRUE(pick.Hit) << "Scene::RaycastScene failed to hit headless spline chunk mesh";
    EXPECT_EQ(pick.Best.Kind, Scene::PickableKind::Mesh);
    EXPECT_NEAR(pick.Best.Point.Y, 0.0, 0.25);
}

// Regression: a RenderServices instance with no graphics device fails every recipe with
// kNoRenderDeviceReason rather than silently falling back to headless mode.
TEST_F(SplineRecipeBuildStateTests, RenderServicesWithoutDeviceFailsEveryRecipeWithNoRenderDeviceReason)
{
    const ECS::EntityHandle road = CreateSplineEntity(2);
    Components::SplineExtrude extrude{};
    extrude.ConformMode = Components::SplinePlacementConform::None;
    m_World.AddComponentImmediate(road, extrude);

    Engine::Renderer::RenderServices devicelessServices;
    ASSERT_EQ(devicelessServices.GetDevice(), nullptr);

    RecipeControllers controllers(devicelessServices.GetMeshGPURegistry());
    controllers.Update(m_World, &devicelessServices, nullptr, kFrameSeconds);
    m_World.ProcessCommands();

    EXPECT_EQ(controllers.BuildStates().StateOf(m_World, road).State, BuildState::Failed);
    EXPECT_EQ(controllers.BuildStates().ReasonOf(m_World, road), kNoRenderDeviceReason);
    EXPECT_TRUE(controllers.BuildStates().IsSceneSettled(m_World));
}

// Regression: calling ReleaseSceneScoped(world, nullptr) after the GPU RenderServices that drove
// Update has already been destroyed must not dereference the stale cached registry pointer.
TEST_F(SplineRecipeBuildStateTests, ReleaseSceneScopedWithNullAfterGpuRenderServicesDestroyedDoesNotDereferenceRegistry)
{
    Rendering::IDevice* device = m_RenderServices.GetDevice();
    if (!device)
        GTEST_SKIP() << "no graphics device available";

    const ECS::EntityHandle road = CreateSplineEntity(2);
    Components::SplineExtrude extrude{};
    extrude.ConformMode = Components::SplinePlacementConform::None;
    m_World.AddComponentImmediate(road, extrude);

    auto ephemeralServices = std::make_unique<Engine::Renderer::RenderServices>();
    ASSERT_TRUE(ephemeralServices->Initialize(device));

    Rendering::MeshGPURegistry fallbackRegistry;
    RecipeControllers controllers(fallbackRegistry);
    controllers.Update(m_World, ephemeralServices.get(), nullptr, kFrameSeconds);
    m_World.ProcessCommands();
    ASSERT_EQ(controllers.BuildStates().StateOf(m_World, road).State, BuildState::Built);
    ASSERT_GT(ChunkCount(), 0u);

    // Destroy the GPU RenderServices before releasing scene-scoped controller state.
    ephemeralServices.reset();
    controllers.ReleaseSceneScoped(m_World, nullptr);
    m_World.ProcessCommands();
    EXPECT_EQ(ChunkCount(), 0u);
}

// Regression: when a headless scene shares one kit model between SplinePlacement and SplineFence
// and then resets via World::Clear into a scene with a placement using that model, the fence
// controller must not unregister the model out from under the placement's freshly spawned tiles.
TEST(SplineRecipesHeadless, HeadlessWorldResetWithModelSharedByPlacementAndFencePreservesPlacementHandle)
{
    EngineCore& engine = EngineCore::GetInstance();
    const bool ownsEngine = !engine.IsInitialized();
    if (ownsEngine)
    {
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
    const bool ownsSplines = !SplineECS::SplineService::IsInitialized();
    if (ownsSplines)
        SplineECS::SplineService::Initialize();
    const bool ownsTerrain = !TerrainECS::TerrainService::IsInitialized();
    if (ownsTerrain)
        TerrainECS::TerrainService::Initialize();

    std::vector<SplineECS::SplineHandle> createdSplines;
    struct ScopedCleanup
    {
        EngineCore& Engine;
        bool OwnsEngine;
        bool OwnsTerrain;
        bool OwnsSplines;
        std::vector<SplineECS::SplineHandle>& Splines;
        ~ScopedCleanup()
        {
            if (SplineECS::SplineService::IsInitialized())
            {
                auto& service = SplineECS::SplineService::Get();
                for (SplineECS::SplineHandle handle : Splines)
                    service.DestroySpline(handle);
            }
            if (OwnsTerrain && TerrainECS::TerrainService::IsInitialized())
                TerrainECS::TerrainService::Shutdown();
            if (OwnsSplines && SplineECS::SplineService::IsInitialized())
                SplineECS::SplineService::Shutdown();
            if (OwnsEngine && Engine.IsInitialized())
                Engine.Shutdown();
        }
    } cleanup{engine, ownsEngine, ownsTerrain, ownsSplines, createdSplines};

    const GUID sharedModelGuid = GUID::Generate();
    {
        auto model = std::make_shared<ModelAsset>(sharedModelGuid, "shared-kit-piece.fbx");
        Vector<Mesh> meshes;
        meshes.push_back(Engine::Renderer::PrimitiveGenerator::GenerateCube(0.5f));
        model->SetMeshesForTest(std::move(meshes));
        engine.GetAssetManager().RegisterLoadedAsset(sharedModelGuid, model);
    }

    auto makeSplineEntity = [&createdSplines](ECS::World& targetWorld) -> ECS::EntityHandle {
        auto& splines = SplineECS::SplineService::Get();
        const auto handle = splines.CreateSpline(Spline::SplineType::Linear, false);
        createdSplines.push_back(handle);
        auto* data = splines.GetSplineData(handle);
        data->AddPoint(Vector3(-6.0f, 0.0f, 0.0f), 1.0f);
        data->AddPoint(Vector3(6.0f, 0.0f, 0.0f), 1.0f);
        splines.RebuildCache(handle);

        const ECS::EntityHandle entity = targetWorld.CreateEntity();
        Components::SplineComponent spline{};
        spline.SplineDataIndex = handle.Index();
        spline.SplineDataGeneration = handle.Generation();
        targetWorld.AddComponentImmediate(entity, spline);
        targetWorld.AddComponentImmediate(entity, Components::WorldTransform{});
        return entity;
    };

    ECS::World world;
    const ECS::EntityHandle placementBefore = makeSplineEntity(world);
    Components::SplinePlacement placementRecipe{};
    placementRecipe.StraightPool[0].Set(sharedModelGuid);
    placementRecipe.ConformMode = Components::SplinePlacementConform::None;
    world.AddComponentImmediate(placementBefore, placementRecipe);

    const ECS::EntityHandle fenceBefore = makeSplineEntity(world);
    Components::SplineFence fenceRecipe{};
    fenceRecipe.Parts[0].Mesh.Set(sharedModelGuid);
    fenceRecipe.ConformMode = Components::SplinePlacementConform::None;
    world.AddComponentImmediate(fenceBefore, fenceRecipe);

    Rendering::MeshGPURegistry headlessRegistry;
    RecipeControllers controllers(headlessRegistry);
    controllers.Update(world, nullptr, nullptr, kFrameSeconds);
    world.ProcessCommands();
    ASSERT_EQ(controllers.BuildStates().StateOf(world, placementBefore).State, BuildState::Built);
    ASSERT_EQ(controllers.BuildStates().StateOf(world, fenceBefore).State, BuildState::Built);

    // Reset the world and spawn ONLY a placement referencing the shared model.
    world.Clear();
    world.ProcessCommands();

    const ECS::EntityHandle placementAfter = makeSplineEntity(world);
    world.AddComponentImmediate(placementAfter, placementRecipe);

    controllers.Update(world, nullptr, nullptr, kFrameSeconds);
    world.ProcessCommands();
    ASSERT_EQ(controllers.BuildStates().StateOf(world, placementAfter).State, BuildState::Built);

    uint32 tileCount = 0u;
    world.Query<ECS::Read<Components::RuntimeOnlyEntity>, ECS::Read<Components::MeshRenderer>>().Each(
        [&tileCount, &headlessRegistry](ECS::EntityHandle, const Components::RuntimeOnlyEntity&,
                                        const Components::MeshRenderer& renderer) {
            ++tileCount;
            EXPECT_NE(renderer.meshGpuHandleId, 0u);
            EXPECT_NE(headlessRegistry.Find(Rendering::MeshGPUHandle(renderer.meshGpuHandleId)), nullptr)
                << "fence reset must not unregister shared headless model out from under placement tiles";
        });
    EXPECT_GT(tileCount, 0u);

    controllers.ReleaseSceneScoped(world, nullptr);
    world.ProcessCommands();
    EXPECT_EQ(headlessRegistry.GetEntryCount(), 0u);
}

// Editing an already-Built headless SplineExtrude (with null RenderServices) rebuilds the CPU mesh
// in place on its MeshGPURegistry handle, updates chunk LocalBounds elevation, and leaks no entry.
TEST(SplineRecipesHeadless, HeadlessExtrudeRebuildsCpuMeshAndReleasesOldEntryWithoutRenderer)
{
    EngineCore& engine = EngineCore::GetInstance();
    const bool ownsEngine = !engine.IsInitialized();
    if (ownsEngine)
    {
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
    const bool hadSplines = SplineECS::SplineService::IsInitialized();
    if (!hadSplines)
        SplineECS::SplineService::Initialize();
    const bool hadTerrain = TerrainECS::TerrainService::IsInitialized();
    if (!hadTerrain)
        TerrainECS::TerrainService::Initialize();

    SplineECS::SplineHandle splineHandle{};
    struct Guard
    {
        EngineCore& Engine;
        bool OwnsEngine;
        bool HadTerrain;
        bool HadSplines;
        SplineECS::SplineHandle& Spline;
        ~Guard()
        {
            if (Spline.IsValid() && SplineECS::SplineService::IsInitialized())
                SplineECS::SplineService::Get().DestroySpline(Spline);
            if (!HadTerrain && TerrainECS::TerrainService::IsInitialized())
                TerrainECS::TerrainService::Shutdown();
            if (!HadSplines && SplineECS::SplineService::IsInitialized())
                SplineECS::SplineService::Shutdown();
            if (OwnsEngine && Engine.IsInitialized())
                Engine.Shutdown();
        }
    } guard{engine, ownsEngine, hadTerrain, hadSplines, splineHandle};

    auto& splines = SplineECS::SplineService::Get();
    splineHandle = splines.CreateSpline(Spline::SplineType::Linear, false);
    auto* data = splines.GetSplineData(splineHandle);
    data->AddPoint(Vector3(-8.0f, 0.0f, 0.0f), 1.0f);
    data->AddPoint(Vector3(8.0f, 0.0f, 0.0f), 1.0f);
    splines.RebuildCache(splineHandle);

    ECS::World world;
    const ECS::EntityHandle road = world.CreateEntity();
    Components::SplineComponent spline{};
    spline.SplineDataIndex = splineHandle.Index();
    spline.SplineDataGeneration = splineHandle.Generation();
    Components::SplineExtrude extrude{};
    extrude.ConformMode = Components::SplinePlacementConform::None;
    extrude.Width = 4.0f;
    extrude.VerticalOffset = 0.0f;
    world.AddComponentImmediate(road, spline);
    world.AddComponentImmediate(road, extrude);
    world.AddComponentImmediate(road, Components::Transform{});
    world.AddComponentImmediate(road, Components::WorldTransform{});

    Rendering::MeshGPURegistry headlessRegistry;
    RecipeControllers controllers(headlessRegistry);
    controllers.Update(world, nullptr, nullptr, kFrameSeconds);
    world.ProcessCommands();
    ASSERT_EQ(controllers.BuildStates().StateOf(world, road).State, BuildState::Built);

    const std::size_t initialEntries = headlessRegistry.GetEntryCount();
    ASSERT_GT(initialEntries, 0u);
    uint64 initialHandleId = 0u;
    world.Query<ECS::Read<Components::RuntimeOnlyEntity>, ECS::Read<Components::MeshRenderer>>().Each(
        [&initialHandleId](ECS::EntityHandle, const Components::RuntimeOnlyEntity&, const Components::MeshRenderer& mr) {
            if (initialHandleId == 0u)
                initialHandleId = mr.meshGpuHandleId;
        });
    ASSERT_NE(initialHandleId, 0u);

    // Edit VerticalOffset on the already-built recipe and advance past the rebuild settle window.
    world.GetComponentForWrite<Components::SplineExtrude>(road)->VerticalOffset = 3.0f;
    for (int i = 0; i < 4; ++i)
    {
        controllers.Update(world, nullptr, nullptr, kSplineRebuildSettleSeconds);
        world.ProcessCommands();
    }
    ASSERT_EQ(controllers.BuildStates().StateOf(world, road).State, BuildState::Built);

    EXPECT_EQ(headlessRegistry.GetEntryCount(), initialEntries)
        << "headless spline rebuild leaked old CPU mesh registry entries";
    uint64 rebuiltHandleId = 0u;
    float32 rebuiltTop = 0.0f;
    world.Query<ECS::Read<Components::RuntimeOnlyEntity>, ECS::Read<Components::MeshRenderer>,
                ECS::Read<Components::LocalBounds>>().Each(
        [&](ECS::EntityHandle, const Components::RuntimeOnlyEntity&, const Components::MeshRenderer& mr,
            const Components::LocalBounds& bounds) {
            rebuiltHandleId = mr.meshGpuHandleId;
            rebuiltTop = bounds.Box.center.y + bounds.Box.halfExtents.y;
        });
    EXPECT_EQ(rebuiltHandleId, initialHandleId);
    EXPECT_NE(headlessRegistry.Find(Rendering::MeshGPUHandle(rebuiltHandleId)), nullptr);
    EXPECT_GT(rebuiltTop, 2.5f) << "headless spline rebuild did not move chunk elevation to VerticalOffset=3";

    controllers.ReleaseSceneScoped(world, nullptr);
    world.ProcessCommands();
    EXPECT_EQ(headlessRegistry.GetEntryCount(), 0u);
}

} // namespace
} // namespace GameEngine::SplineRecipes
