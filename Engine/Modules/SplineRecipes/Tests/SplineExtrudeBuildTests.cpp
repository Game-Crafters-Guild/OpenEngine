// The builds of a SplineExtrude on the world's workers: the old pieces stand until the new ones land, an edit during a
// build is not lost, and the meshes are those that a build in the frame makes.

#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Spline/SplineExtrude.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "Extrude/ExtrudeBuild.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Types/Fnv1a.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "SplineRecipeTestWorld.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "TerrainColumns.h"
#include "WorkerBlocker.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace GameEngine::SplineRecipes
{
namespace
{

class SplineExtrudeBuildTests : public StreamedGroundFixture
{
protected:
    void SetUp() override
    {
        StreamedGroundFixture::SetUp();
        m_World.SetJobSystem(&m_Pool);
    }

    void TearDown() override
    {
        SetExtrudeStepHookForTests(nullptr);
        StreamedGroundFixture::TearDown();
        m_World.SetJobSystem(nullptr);
    }

    // A road of 12 m along X that reads no ground.
    ECS::EntityHandle CreateRoad()
    {
        const ECS::EntityHandle road = CreateExtrude(2);
        Edit(road).ConformMode = Components::SplinePlacementConform::None;
        Edit(road).WidthScale = Components::SplineExtrudeWidthScale::None; // the strip is as wide as Width
        return road;
    }

    Components::SplineExtrude& Edit(ECS::EntityHandle road)
    {
        return *m_World.GetComponentForWrite<Components::SplineExtrude>(road);
    }

    // The one chunk of `road`.
    ECS::EntityHandle ChunkOf(ECS::EntityHandle road)
    {
        ECS::EntityHandle chunk{};
        m_World.Query<ECS::Read<Components::Parent>, ECS::Read<Components::MeshRenderer>>().Each(
            [&](ECS::EntityHandle entity, const Components::Parent& parent, const Components::MeshRenderer&)
            { chunk = parent.Entity == road ? entity : chunk; });
        return chunk;
    }

    // Half the width of the strip of `road`, which runs along X.
    float32 HalfWidthOf(ECS::EntityHandle road)
    {
        return m_World.GetComponent<Components::LocalBounds>(ChunkOf(road))->Box.halfExtents.z;
    }

    uint64 MeshDigestOf(ECS::EntityHandle road)
    {
        const auto* renderer = m_World.GetComponent<Components::MeshRenderer>(ChunkOf(road));
        const auto* entry =
            m_RenderServices.GetMeshGPURegistry().Find(Rendering::MeshGPUHandle(renderer->meshGpuHandleId));
        const uint64 digest = Hashing::Fnv1a64(entry->cpuMesh->Vertices.data(),
                                               entry->cpuMesh->Vertices.size() * sizeof(Vertex));
        return Hashing::Fnv1a64(entry->cpuMesh->Indices.data(), entry->cpuMesh->Indices.size() * sizeof(uint32), digest);
    }

    // One update after the jobs of the update before, in which no job runs.
    void UpdateWithTheWorkerHeld()
    {
        DrainPool();
        const TestUtils::WorkerBlocker blocker(m_Pool);
        Update();
    }

    void DrainPool() { m_Pool.Submit([] {}, JobSystem::JobPriority::Background).Wait(); }

    [[nodiscard]] bool UpdateUntilLanded(ECS::EntityHandle road)
    {
        constexpr uint32 kMostUpdates = 12;
        for (uint32 update = 0; update < kMostUpdates && StateOf(road) != BuildState::Built; ++update)
            UpdateWithTheWorkerHeld();
        return StateOf(road) == BuildState::Built;
    }

    JobSystem::WorkStealingThreadPool m_Pool{1};
};

TEST_F(SplineExtrudeBuildTests, TheOldPiecesStandWhileTheWorkerSamplesAndSweeps)
{
    const ECS::EntityHandle road = CreateRoad();
    ASSERT_TRUE(UpdateUntilLanded(road));
    const uint64 before = MeshDigestOf(road);
    Edit(road).Width *= 2.0f;
    for (const char* step : {"sampled the centerline", "swept the strip"})
    {
        DrainPool();
        const TestUtils::WorkerBlocker blocker(m_Pool);
        for (uint32 update = 0; update < 3u; ++update)
            Update();
        EXPECT_EQ(StateOf(road), BuildState::Pending) << "the frame " << step;
        EXPECT_EQ(MeshDigestOf(road), before) << "the frame " << step;
    }
    ASSERT_TRUE(UpdateUntilLanded(road));
    EXPECT_NE(MeshDigestOf(road), before);
}

TEST_F(SplineExtrudeBuildTests, AWorkerMakesTheMeshesThatTheFrameMakes)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kRunX));
    const ECS::EntityHandle road = CreateGroundedRecipe(GroundedRecipe::Extrude);
    ASSERT_TRUE(UpdateUntilLanded(road));
    const uint64 fromTheWorker = MeshDigestOf(road);

    m_World.SetJobSystem(nullptr);
    float64& x = m_World.GetComponentForWrite<Components::WorldTransform>(road)->Position.X;
    x += 1.0;
    Update();
    ASSERT_NE(StateOf(road), BuildState::Built) << "the move is not seen: the case is void";
    UpdateUntilBuilt(road, 4);
    ASSERT_NE(MeshDigestOf(road), fromTheWorker) << "the move changed no height: the case is void";
    x -= 1.0;
    Update();
    UpdateUntilBuilt(road, 4);
    EXPECT_EQ(StateOf(road), BuildState::Built);
    EXPECT_EQ(MeshDigestOf(road), fromTheWorker);
    m_World.SetJobSystem(&m_Pool);
}

// A step can run out of memory. The build ends there, and an update with the same inputs does not start it again.
TEST_F(SplineExtrudeBuildTests, ABuildWhoseStepThrowsWaitsForAnEdit)
{
    static std::atomic<uint32> s_Steps;
    static std::atomic<uint32> s_Failing;
    for (const uint32 failing : {1u, 2u}) // the centerline, the sweep
    {
        const ECS::EntityHandle road = CreateRoad();
        ASSERT_TRUE(UpdateUntilLanded(road));
        const uint64 before = MeshDigestOf(road);
        s_Steps = 0;
        s_Failing = failing;
        SetExtrudeStepHookForTests(
            []
            {
                if (++s_Steps == s_Failing)
                    throw std::runtime_error("no memory");
            });

        Edit(road).Width *= 2.0f;
        constexpr uint32 kPastTheBuild = 12;
        for (uint32 update = 0; update < kPastTheBuild; ++update)
            UpdateWithTheWorkerHeld();
        EXPECT_EQ(s_Steps, failing) << "a step runs again with the same inputs";
        EXPECT_EQ(StateOf(road), BuildState::Failed);
        EXPECT_EQ(MeshDigestOf(road), before) << "the old pieces are gone";

        SetExtrudeStepHookForTests(nullptr);
        Edit(road).Width *= 2.0f;
        EXPECT_TRUE(UpdateUntilLanded(road)) << "an edit does not start a new build";
        EXPECT_NE(MeshDigestOf(road), before);
    }
}

// The error belongs to inputs that the edit replaced, and a scene with a failed recipe counts as settled.
TEST_F(SplineExtrudeBuildTests, ABuildThatThrowsWhileAnEditWaitsReadsAsPending)
{
    const ECS::EntityHandle road = CreateRoad();
    ASSERT_TRUE(UpdateUntilLanded(road));
    static std::atomic<uint32> s_Steps;
    s_Steps = 0;
    SetExtrudeStepHookForTests(
        []
        {
            ++s_Steps;
            throw std::runtime_error("no memory");
        });
    Edit(road).Width *= 2.0f;
    constexpr uint32 kMostUpdates = 12;
    for (uint32 update = 0; update < kMostUpdates && s_Steps == 0u; ++update)
    {
        Update();
        DrainPool();
    }
    ASSERT_EQ(s_Steps, 1u) << "no step threw: the case is void";
    SetExtrudeStepHookForTests(nullptr);

    Edit(road).Width *= 2.0f;
    Update(); // ends the build that threw
    EXPECT_EQ(StateOf(road), BuildState::Pending);
    EXPECT_TRUE(UpdateUntilLanded(road));
}

// A build that has started lands. The edit that came while it ran is built after it.
TEST_F(SplineExtrudeBuildTests, AnEditDuringABuildIsBuiltAfterThatBuildLands)
{
    const ECS::EntityHandle road = CreateRoad();
    Edit(road).Width = 4.0f;
    ASSERT_TRUE(UpdateUntilLanded(road));
    std::vector<float32> widths{HalfWidthOf(road)};

    Edit(road).Width = 6.0f;
    {
        const TestUtils::WorkerBlocker blocker(m_Pool);
        for (uint32 update = 0; update < 3u; ++update)
            Update();
        Edit(road).Width = 8.0f;
        Update();
    }
    for (uint32 update = 0; update < 12u && widths.size() < 3u; ++update)
    {
        UpdateWithTheWorkerHeld();
        const float32 width = HalfWidthOf(road);
        if (width == widths.back())
            continue;
        widths.push_back(width);
        EXPECT_EQ(StateOf(road), widths.size() < 3u ? BuildState::Pending : BuildState::Built)
            << "the pieces are " << 2.0f * width << " m wide";
    }
    ASSERT_EQ(widths.size(), 3u) << "an edit did not land";
    EXPECT_NEAR(widths[1] - widths[0], 1.0f, 1.0e-4f);
    EXPECT_NEAR(widths[2] - widths[1], 1.0f, 1.0e-4f);
}

// The look is no input of the build: the pieces take it at once, and so do those that land after it changed.
TEST_F(SplineExtrudeBuildTests, ALookEditDuringABuildIsOnThePiecesThatLand)
{
    const ECS::EntityHandle road = CreateRoad();
    ASSERT_TRUE(UpdateUntilLanded(road));
    const uint64 before = MeshDigestOf(road);
    Edit(road).Width *= 2.0f;
    {
        const TestUtils::WorkerBlocker blocker(m_Pool);
        for (uint32 update = 0; update < 3u; ++update)
            Update();
        Edit(road).CastShadows = false;
        Update();
        EXPECT_FALSE(m_World.GetComponent<Components::LocalBounds>(ChunkOf(road))->CastShadows);
        ASSERT_EQ(MeshDigestOf(road), before) << "the build landed before the edit: the case is void";
    }
    for (uint32 update = 0; update < 12u && MeshDigestOf(road) == before; ++update)
        UpdateWithTheWorkerHeld();
    ASSERT_NE(MeshDigestOf(road), before);
    EXPECT_FALSE(m_World.GetComponent<Components::LocalBounds>(ChunkOf(road))->CastShadows);
    EXPECT_EQ(m_World.GetComponent<Components::MeshRenderer>(ChunkOf(road))->shadowCasting,
              Components::ShadowCasting::Off);
}

// The box of a run that turns holds a page that no part of the run reads. A camera can land it at any time.
TEST_F(SplineExtrudeBuildTests, APageThatLandsWhileTheMeshesAreMadeDoesNotBuildTheRoadAgain)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    constexpr float32 kCornerX = 12.0f * static_cast<float32>(PageStreaming::kPageOwnedSamples);
    constexpr float32 kCornerZ = 2.0f * static_cast<float32>(PageStreaming::kPageOwnedSamples);
    for (const float32 side : {-6.0f, 6.0f})
        ASSERT_TRUE(LandFinestPageAt(kCornerX + side, kCornerZ + 6.0f));
    ASSERT_TRUE(LandFinestPageAt(kCornerX + 6.0f, kCornerZ - 6.0f));
    const ECS::EntityHandle road =
        CreateTurningGroundedRecipe(GroundedRecipe::Extrude, Mathematics::WorldPosition{kCornerX, 0.0, kCornerZ});

    constexpr uint32 kUpdatesToTheGround = 3; // the ground is at rest, the centerline starts, the heights are read
    for (uint32 update = 0; update < kUpdatesToTheGround; ++update)
        UpdateWithTheWorkerHeld();
    ASSERT_EQ(StateOf(road), BuildState::Pending);
    ASSERT_TRUE(LandFinestPageAt(kCornerX - 6.0f, kCornerZ - 6.0f)) << "no page landed: the case is void";
    UpdateWithTheWorkerHeld();
    ASSERT_EQ(StateOf(road), BuildState::Built) << "the heights were not read in the update before: the case is void";
    for (uint32 update = 0; update < 4u; ++update)
    {
        UpdateWithTheWorkerHeld();
        ASSERT_EQ(StateOf(road), BuildState::Built) << "the road is built again, update " << update;
    }
}

// A run that hangs over the terrain's edge missed ground, so it follows the pages in its box. The build before the edit
// missed none.
TEST_F(SplineExtrudeBuildTests, APageThatLandsDuringABuildThatMissedGroundBuildsTheRoadAgain)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    constexpr float32 kPageEdgeZ = 2.0f * static_cast<float32>(PageStreaming::kPageOwnedSamples);
    const ECS::EntityHandle road = CreateTurningGroundedRecipe(
        GroundedRecipe::Extrude, Mathematics::WorldPosition{kTerrainEdgeX - 40.0f, 0.0, kPageEdgeZ + 60.0f});
    ASSERT_TRUE(LandFinestPageAt(kTerrainEdgeX - 6.0f, kPageEdgeZ + 6.0f));
    // The last column of samples has pages of its own, which the build reads too.
    ASSERT_TRUE(LandFinestPageAt(kTerrainEdgeX, kPageEdgeZ + 6.0f));
    ASSERT_TRUE(LandFinestPageAt(kTerrainEdgeX, kPageEdgeZ - 6.0f));
    ASSERT_TRUE(UpdateUntilLanded(road));

    static std::atomic<uint32> s_Steps;
    s_Steps = 0;
    SetExtrudeStepHookForTests([] { ++s_Steps; });
    m_World.GetComponentForWrite<Components::WorldTransform>(road)->Position =
        Mathematics::WorldPosition{kTerrainEdgeX, 0.0, kPageEdgeZ};
    constexpr uint32 kMostUpdates = 12;
    for (uint32 update = 0; update < kMostUpdates && s_Steps == 0u; ++update)
    {
        Update();
        DrainPool();
    }
    ASSERT_EQ(s_Steps, 1u) << "no worker sampled the centerline: the case is void";
    {
        const TestUtils::WorkerBlocker blocker(m_Pool);
        Update(); // reads the heights
        ASSERT_TRUE(LandFinestPageAt(kTerrainEdgeX - 6.0f, kPageEdgeZ - 6.0f)) << "no page landed: the case is void";
    }
    UpdateWithTheWorkerHeld();
    ASSERT_EQ(s_Steps, 2u) << "the heights were not read before the page landed: the case is void";
    EXPECT_EQ(StateOf(road), BuildState::Pending) << "the page that landed is lost";
    EXPECT_TRUE(UpdateUntilLanded(road));
}

// The build before the ground edit holds older heights. The parameter: the updates between the start of the build and the
// edit, so that the edit comes before, at and after the read of the heights.
class GroundEditDuringABuildTests : public SplineExtrudeBuildTests, public ::testing::WithParamInterface<uint32>
{
};

TEST_P(GroundEditDuringABuildTests, ThePiecesStandOnTheGroundAfterTheEdit)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kRunX));
    const ECS::EntityHandle road = CreateGroundedRecipe(GroundedRecipe::Extrude);
    ASSERT_TRUE(UpdateUntilLanded(road));
    const float64 before = MeanPieceHeight(road);

    Edit(road).Width *= 1.5f;
    for (uint32 update = 0; update < GetParam(); ++update)
        UpdateWithTheWorkerHeld();
    ASSERT_TRUE(RaiseGround({static_cast<uint32>(kRunX) - 50u, static_cast<uint32>(kRunZ) - 50u,
                             static_cast<uint32>(kRunX) + 50u, static_cast<uint32>(kRunZ) + 50u}));
    // The edit moved the camera away, so the heights under the road load again.
    constexpr uint32 kMostFrames = 2000;
    const auto standsOnTheEdit = [&]
    {
        return StateOf(road) == BuildState::Built &&
               std::abs(MeanPieceHeight(road) - (before + kRaiseMeters)) < 0.01;
    };
    for (uint32 frame = 0; frame < kMostFrames && !standsOnTheEdit(); ++frame)
    {
        Update();
        StreamOneFrame();
    }
    EXPECT_EQ(StateOf(road), BuildState::Built);
    EXPECT_NEAR(MeanPieceHeight(road), before + kRaiseMeters, 0.01);
}

INSTANTIATE_TEST_SUITE_P(EachUpdateOfABuild, GroundEditDuringABuildTests, ::testing::Range(0u, 5u));

// What ends a recipe or its world while its build runs.
enum class EndOfARecipe
{
    ComponentRemoved,
    EntityDestroyed,
    WorldCleared,
    ControllersReleased
};

std::string EndName(const ::testing::TestParamInfo<EndOfARecipe>& info)
{
    constexpr const char* kNames[] = {"ComponentRemoved", "EntityDestroyed", "WorldCleared", "ControllersReleased"};
    return kNames[static_cast<size_t>(info.param)];
}

class RecipeEndsDuringABuildTests : public SplineExtrudeBuildTests, public ::testing::WithParamInterface<EndOfARecipe>
{
protected:
    void EndTheRecipe(ECS::EntityHandle road)
    {
        switch (GetParam())
        {
        case EndOfARecipe::ComponentRemoved:
            m_World.RemoveComponentImmediate<Components::SplineExtrude>(road);
            break;
        case EndOfARecipe::EntityDestroyed:
            m_World.DestroyEntityImmediate(road);
            break;
        case EndOfARecipe::WorldCleared:
            m_World.Clear();
            break;
        case EndOfARecipe::ControllersReleased:
            m_World.RemoveComponentImmediate<Components::SplineExtrude>(road);
            m_Controllers.ReleaseSceneScoped(m_World, &m_RenderServices);
            break;
        }
    }
};

TEST_P(RecipeEndsDuringABuildTests, NoPieceAndNoMeshIsLeft)
{
    const size_t meshes = m_RenderServices.GetMeshGPURegistry().GetEntryCount();
    const ECS::EntityHandle road = CreateRoad();
    ASSERT_TRUE(UpdateUntilLanded(road));
    Edit(road).Width *= 2.0f;
    {
        const TestUtils::WorkerBlocker blocker(m_Pool);
        for (uint32 update = 0; update < 3u; ++update)
            Update();
        ASSERT_EQ(StateOf(road), BuildState::Pending) << "no build runs: the case is void";
        EndTheRecipe(road);
        Update();
    }
    for (uint32 update = 0; update < 4u; ++update)
        UpdateWithTheWorkerHeld();
    EXPECT_EQ(ChunkCount(), 0u);
    EXPECT_EQ(m_RenderServices.GetMeshGPURegistry().GetEntryCount(), meshes);
}

INSTANTIATE_TEST_SUITE_P(EachEnd, RecipeEndsDuringABuildTests,
                         ::testing::Values(EndOfARecipe::ComponentRemoved, EndOfARecipe::EntityDestroyed,
                                           EndOfARecipe::WorldCleared, EndOfARecipe::ControllersReleased),
                         EndName);

// The heights under a run are those of the exact height query, and a sample whose ray meets no ground is a miss.
TEST_F(SplineExtrudeBuildTests, AColumnGivesTheExactHeightOfTheHighestGroundInReachOfTheRay)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kRunX));
    const Mathematics::WorldPosition point{kRunX + 0.3, 0.0, kRunZ + 0.7};
    TerrainECS::SurfaceHeightSample exact;
    ASSERT_TRUE(TerrainECS::ResolveSurfaceHeightQuery(m_World, point)
                    .SampleHeight(point, TerrainECS::SurfaceHeightPolicy::AcceptCoarse, exact));
    TerrainColumns columns;
    ASSERT_TRUE(columns.Collect(m_World));
    const auto heightUnder = [&](float32 x, float32 y, ConformMissTally& tally)
    { return columns.HeightUnder({}, Vector3(x, y, kRunZ + 0.7f), tally); };

    ConformMissTally hit;
    const std::optional<float32> height = heightUnder(kRunX + 0.3f, exact.Height, hit);
    ASSERT_TRUE(height.has_value());
    EXPECT_NEAR(*height, exact.Height, 1.0e-3f);
    EXPECT_EQ(hit.Misses, 0u);

    ConformMissTally missed;
    EXPECT_FALSE(heightUnder(kRunX, exact.Height - 101.0f, missed)) << "ground above the start of the ray";
    EXPECT_FALSE(heightUnder(kRunX, exact.Height + 901.0f, missed)) << "ground below the end of the ray";
    EXPECT_FALSE(heightUnder(kTerrainEdgeX + 10.0f, exact.Height, missed)) << "no terrain in the column";
    EXPECT_EQ(missed.Misses, 3u);

    Components::Terrain planet{};
    planet.Domain = Components::TerrainDomain::Spherical;
    const ECS::EntityHandle entity = m_World.CreateEntity();
    m_World.AddComponentImmediate(entity, planet);
    m_World.AddComponentImmediate(entity, Components::WorldTransform{});
    EXPECT_FALSE(columns.Collect(m_World)) << "the ground of a planet is not in the column of a sample";
    m_World.DestroyEntityImmediate(entity);
}

} // namespace
} // namespace GameEngine::SplineRecipes
