// Which recipes an update observes. In an update in which nothing changed, no recipe is observed and one is audited.
// Each input of a build wakes the recipe that reads it, in the update that follows the change, and no other recipe.
// An audited recipe whose inputs changed with no signal is reported and builds again.

#include "Components/RuntimeOnlyEntity.h"
#include "Components/Spline/SplineNetworkMember.h"
#include "Components/Spline/SplineNetworkOverrides.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "ECS/Systems.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "SplineECS/Systems/SplineExtractionSystem.h"
#include "SplineRecipeTestWorld.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "TerrainECS/TerrainModifierSystem.h"

#include <algorithm>
#include <array>
#include <span>
#include <string>
#include <tuple>
#include <vector>

namespace GameEngine::SplineRecipes
{
namespace
{

class RecipeWakeTests : public StreamedGroundFixture
{
protected:
    // Updates until every recipe is at rest. The heights that they ask for stream between the updates.
    void SettleEveryRecipe()
    {
        constexpr uint32 kMostUpdates = 2000;
        for (uint32 i = 0; i < kMostUpdates; ++i)
        {
            const uint64 before = Counts().Observed;
            Update();
            if (Counts().Observed == before && m_Controllers.BuildStates().IsSceneSettled(m_World))
                return;
            StreamOneFrame();
        }
        FAIL() << "the recipes never came to rest";
    }

    const RecipeWakeCounts& Counts() const { return m_Controllers.WakeCounts(); }

    std::vector<ECS::EntityHandle> PiecesOf(ECS::EntityHandle recipe)
    {
        std::vector<ECS::EntityHandle> pieces;
        m_World.Query<ECS::Read<Components::Parent>>().Each(
            [recipe, &pieces](ECS::EntityHandle piece, const Components::Parent& parent)
            {
                if (parent.Entity == recipe)
                    pieces.push_back(piece);
            });
        std::ranges::sort(pieces, {}, &ECS::EntityHandle::Bits);
        return pieces;
    }

    Spline::SplineData& DataOf(ECS::EntityHandle recipe)
    {
        const auto* spline = m_World.GetComponent<Components::SplineComponent>(recipe);
        return *SplineECS::SplineService::Get().GetSplineData(
            SplineECS::SplineHandle(spline->SplineDataIndex, spline->SplineDataGeneration));
    }

    // The splines' part of a frame, which runs before the recipes.
    void RunSplineExtraction() { SplineECS::SplineExtractionSystem{}.Update(m_World, kFrameSeconds); }

    // A cube of 4 m at `position` with its model loaded, in the scene TLAS.
    ECS::EntityHandle CreateProp(const Mathematics::WorldPosition& position)
    {
        const ECS::EntityHandle prop = m_World.CreateEntity();
        Components::MeshRenderer renderer{};
        renderer.modelAssetGuid.Set(RegisterCubeModel(2.0f));
        m_World.AddComponentImmediate(prop, renderer);
        Components::LocalBounds bounds{};
        bounds.Box.halfExtents = Vector3(2.0f, 2.0f, 2.0f);
        m_World.AddComponentImmediate(prop, bounds);
        Components::WorldTransform transform{};
        transform.Position = position;
        transform.Version = 1u;
        m_World.AddComponentImmediate(prop, transform);
        return prop;
    }

    // A placement of tiles with `mesh`, on two points, that does not conform: it needs no ground.
    ECS::EntityHandle CreatePlacement(const GUID& mesh)
    {
        const ECS::EntityHandle entity = CreateSplineEntity(2);
        Components::SplinePlacement placement{};
        placement.StraightPool[0].Set(mesh);
        placement.ConformMode = Components::SplinePlacementConform::None;
        m_World.AddComponentImmediate(entity, placement);
        return entity;
    }

    // What the asset manager tells when the file of `asset` changes or comes back.
    static void ReportChangedFile(const GUID& asset)
    {
        EngineCore::GetInstance().GetAssetManager().FilesChanged.Invoke(std::span(&asset, 1));
    }

    static void ReturnModel(const GUID& model)
    {
        RegisterCubeModel(0.5f, model);
        ReportChangedFile(model);
    }

    // The audit looks at one recipe in each update too, but it does not count as an observation.
    void ExpectTheReturnWakesOneRecipe(const GUID& model)
    {
        const uint64 observed = Counts().Observed;
        ReturnModel(model);
        Update();
        EXPECT_EQ(Counts().Observed - observed, 1u) << "the update after the return";
    }

    // One recipe of each grounded kind, 60 m apart along Z, on the streamed terrain.
    std::array<ECS::EntityHandle, 4> CreateOneOfEachGroundedKind()
    {
        std::array<ECS::EntityHandle, 4> recipes{};
        uint32 index = 0;
        for (const GroundedRecipe kind :
             {GroundedRecipe::Extrude, GroundedRecipe::Fence, GroundedRecipe::Placement, GroundedRecipe::Wall})
        {
            recipes[index] = CreateGroundedRecipe(kind, Mathematics::WorldPosition{kRunX, 0.0, kRunZ + 60.0 * index});
            ++index;
        }
        return recipes;
    }
};

// A scene at rest: each update audits one recipe and observes none, and the round of the audit reaches every recipe.
TEST_F(RecipeWakeTests, AnUpdateInWhichNothingChangedObservesNoRecipeAndAllocatesNothing)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    const auto recipes = CreateOneOfEachGroundedKind();
    SettleEveryRecipe();
    // One round of the audit warms its path: the recipes, and the ground under the extrude.
    const size_t round = m_Controllers.AuditRound();
    EXPECT_EQ(round, recipes.size() + 1u);
    for (size_t i = 0; i < round; ++i)
        Update();

    const RecipeWakeCounts before = Counts();
    uint64 allocations = 0;
    for (size_t i = 0; i < round; ++i)
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        Update();
        allocations += scope.Count();
    }
    EXPECT_EQ(Counts().Observed - before.Observed, 0u);
    EXPECT_EQ(Counts().Audited - before.Audited, round) << "a round of the audit misses a recipe";
    EXPECT_EQ(Counts().Missed, 0u);
    if (Memory::Testing::kEngineAllocationsCounted)
        EXPECT_EQ(allocations, 0u);
}

// The camera lands height pages under recipes that were built on the finest ground: the update observes none of them.
TEST_F(RecipeWakeTests, WhilePagesStreamNoRecipeOnTheFinestGroundIsObserved)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    CreateOneOfEachGroundedKind();
    SettleEveryRecipe();

    const RecipeWakeCounts before = Counts();
    uint64 allocations = 0;
    uint32 landed = 0;
    for (float32 cameraX = kFarCameraX + 128.0f; cameraX <= kRunX + 128.0f; cameraX += 128.0f)
    {
        const uint64 stamp = ConformSurfaceRevision(m_World, nullptr, UnboundedConformRun());
        ASSERT_TRUE(StreamWithCameraAt(cameraX));
        landed += ConformSurfaceRevision(m_World, nullptr, UnboundedConformRun()) != stamp ? 1u : 0u;
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        Update();
        allocations += scope.Count();
    }
    ASSERT_GT(landed, 4u) << "the camera landed no page: the case is void";
    EXPECT_EQ(Counts().Observed - before.Observed, 0u);
    EXPECT_EQ(Counts().Missed, 0u);
    EXPECT_TRUE(m_Controllers.BuildStates().IsSceneSettled(m_World));
    if (Memory::Testing::kEngineAllocationsCounted)
        EXPECT_EQ(allocations, 0u);
}

class EveryGroundedKindTests : public RecipeWakeTests, public ::testing::WithParamInterface<GroundedRecipe>
{
};

// A world snapshot restore (a play Stop, an undo) does not bring the pieces back, and it can restart what the columns
// say: each kind drops its handles and builds again.
TEST_P(EveryGroundedKindTests, AWorldRestoreBuildsTheRecipeAgain)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    const ECS::EntityHandle recipe = CreateGroundedRecipe(GetParam());
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    const size_t pieces = PiecesOf(recipe).size();
    ASSERT_GT(pieces, 0u);
    const std::size_t entities = m_World.GetEntityCount();
    const auto snapshot = m_World.SerializeWorld();

    m_World.DeserializeWorld(snapshot);
    m_World.ProcessCommands();
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    EXPECT_EQ(PiecesOf(recipe).size(), pieces);
    EXPECT_EQ(m_World.GetEntityCount(), entities) << "a piece of the world before the restore still stands";
}

// The first build waits while a terrain under the run is not loaded, and runs when it lands.
TEST_P(EveryGroundedKindTests, AFirstBuildWaitsForTheTerrainUnderTheRun)
{
    CreateUnloadedTerrain(Vector3(kRunX, 0.0f, kRunZ));
    const ECS::EntityHandle recipe = CreateGroundedRecipe(GetParam());
    for (uint32 i = 0; i < 4u; ++i)
        Update();
    EXPECT_EQ(StateOf(recipe), BuildState::Held);
    EXPECT_TRUE(PiecesOf(recipe).empty());

    m_World.Query<ECS::Read<Components::Terrain>>().Each(
        [this](ECS::EntityHandle terrain, const Components::Terrain&) { m_World.DestroyEntity(terrain); });
    m_World.ProcessCommands();
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    EXPECT_EQ(StateOf(recipe), BuildState::Built);
}

INSTANTIATE_TEST_SUITE_P(EveryKind, EveryGroundedKindTests,
                         ::testing::Values(GroundedRecipe::Extrude, GroundedRecipe::Fence, GroundedRecipe::Placement,
                                           GroundedRecipe::Wall),
                         [](const auto& info) { return GroundedRecipeNameOf(info.param); });

// One input of a build that a recipe of any grounded kind reads.
enum class WakeInput
{
    RecipeField,
    SplinePoint,
    SplineBelowTwoPoints,
    SplineHandle,
    Transform,
    GroundEditUnderTheRun,
    Removed,
    Disabled,
    PieceDestroyed,
};

struct WakeCase
{
    const char* Name;
    WakeInput Input;
};

class RecipeWakeInputTests : public RecipeWakeTests,
                             public ::testing::WithParamInterface<std::tuple<GroundedRecipe, WakeCase>>
{
protected:
    static constexpr double kApart = 200.0; // the bystander's distance from the run, along Z

    // Writes one field that every grounded kind has.
    void SetSlopeConform(ECS::EntityHandle recipe)
    {
        const auto set = [this, recipe]<typename RecipeT>(const RecipeT*)
        {
            if (auto* component = m_World.GetComponentForWrite<RecipeT>(recipe))
                component->ConformMode = Components::SplinePlacementConform::HeightAndSlope;
        };
        set(static_cast<const Components::SplineExtrude*>(nullptr));
        set(static_cast<const Components::SplineFence*>(nullptr));
        set(static_cast<const Components::SplinePlacement*>(nullptr));
        set(static_cast<const Components::SplineWall*>(nullptr));
    }

    void RemoveRecipe(ECS::EntityHandle recipe)
    {
        const auto remove = [this, recipe]<typename RecipeT>(const RecipeT*)
        {
            if (m_World.HasComponent<RecipeT>(recipe))
                m_World.RemoveComponentImmediate<RecipeT>(recipe);
        };
        remove(static_cast<const Components::SplineExtrude*>(nullptr));
        remove(static_cast<const Components::SplineFence*>(nullptr));
        remove(static_cast<const Components::SplinePlacement*>(nullptr));
        remove(static_cast<const Components::SplineWall*>(nullptr));
    }

    void Change(WakeInput input, ECS::EntityHandle recipe)
    {
        switch (input)
        {
        case WakeInput::RecipeField:
            SetSlopeConform(recipe);
            return;
        case WakeInput::SplinePoint:
            DataOf(recipe).SetPointPosition(1u, DataOf(recipe).Points[1].Position + Vector3(1.0f, 0.0f, 0.0f));
            RunSplineExtraction();
            return;
        case WakeInput::SplineBelowTwoPoints:
            DataOf(recipe).Points.pop_back();
            DataOf(recipe).MarkDirty();
            RunSplineExtraction();
            return;
        case WakeInput::SplineHandle:
        {
            const ECS::EntityHandle donor = CreateSplineEntity(3);
            const auto other = *m_World.GetComponent<Components::SplineComponent>(donor);
            *m_World.GetComponentForWrite<Components::SplineComponent>(recipe) = other;
            return;
        }
        case WakeInput::Transform:
            m_World.GetComponentForWrite<Components::WorldTransform>(recipe)->Position.X += 0.01;
            return;
        case WakeInput::GroundEditUnderTheRun:
            ASSERT_TRUE(RaiseGround(PageStreaming::PageSampleRect{1480u, 280u, 1520u, 320u}));
            return;
        case WakeInput::Removed:
            RemoveRecipe(recipe);
            return;
        case WakeInput::Disabled:
            m_World.SetEntityEnabledImmediate(recipe, false);
            return;
        case WakeInput::PieceDestroyed:
            m_World.DestroyEntity(PiecesOf(recipe).front());
            m_World.ProcessCommands();
            return;
        }
    }
};

// The change of one input alone wakes the recipe that reads it in the next update, and the recipe beside it stays at
// rest. No audit finds the change first.
TEST_P(RecipeWakeInputTests, AChangeOfOneInputWakesTheRecipeThatReadsIt)
{
    const auto [kind, wake] = GetParam();
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    const ECS::EntityHandle recipe = CreateGroundedRecipe(kind);
    const ECS::EntityHandle bystander =
        CreateGroundedRecipe(kind, Mathematics::WorldPosition{kRunX, 0.0, kRunZ + kApart});
    // A written column names a chunk, and an update observes each recipe of it. This one is in another chunk.
    m_World.AddComponentImmediate(bystander, Components::RuntimeOnlyEntity{});
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    const std::vector<ECS::EntityHandle> pieces = PiecesOf(recipe);
    const std::vector<ECS::EntityHandle> bystanderPieces = PiecesOf(bystander);
    ASSERT_FALSE(pieces.empty());

    ASSERT_NO_FATAL_FAILURE(Change(wake.Input, recipe));
    const uint64 observed = Counts().Observed;
    Update();

    const bool left = wake.Input == WakeInput::Removed || wake.Input == WakeInput::Disabled;
    EXPECT_EQ(Counts().Observed - observed, left ? 0u : 1u) << "one change, one wake";
    switch (wake.Input)
    {
    case WakeInput::Removed:
    case WakeInput::Disabled:
        EXPECT_TRUE(PiecesOf(recipe).empty()) << "the pieces of a recipe that left still stand";
        break;
    case WakeInput::SplineBelowTwoPoints:
        EXPECT_EQ(StateOf(recipe), BuildState::Failed);
        EXPECT_TRUE(PiecesOf(recipe).empty()) << "the pieces of a spline that is no line any more still stand";
        break;
    case WakeInput::PieceDestroyed:
        EXPECT_EQ(PiecesOf(recipe).size(), pieces.size()) << "the lost piece did not come back";
        break;
    default:
        EXPECT_EQ(StateOf(recipe), BuildState::Pending) << "the change scheduled no rebuild";
        break;
    }
    EXPECT_EQ(StateOf(bystander), BuildState::Built);
    EXPECT_EQ(PiecesOf(bystander), bystanderPieces) << "the recipe beside it built again";
    EXPECT_EQ(Counts().Missed, 0u) << "an audit found the change, not its signal";
}

INSTANTIATE_TEST_SUITE_P(
    EveryInput, RecipeWakeInputTests,
    ::testing::Combine(::testing::Values(GroundedRecipe::Extrude, GroundedRecipe::Fence, GroundedRecipe::Placement,
                                         GroundedRecipe::Wall),
                       ::testing::Values(WakeCase{"RecipeField", WakeInput::RecipeField},
                                         WakeCase{"SplinePoint", WakeInput::SplinePoint},
                                         WakeCase{"SplineBelowTwoPoints", WakeInput::SplineBelowTwoPoints},
                                         WakeCase{"SplineHandle", WakeInput::SplineHandle},
                                         WakeCase{"Transform", WakeInput::Transform},
                                         WakeCase{"GroundEditUnderTheRun", WakeInput::GroundEditUnderTheRun},
                                         WakeCase{"Removed", WakeInput::Removed},
                                         WakeCase{"Disabled", WakeInput::Disabled},
                                         WakeCase{"PieceDestroyed", WakeInput::PieceDestroyed})),
    [](const auto& info)
    { return GroundedRecipeNameOf(std::get<0>(info.param)) + std::string(std::get<1>(info.param).Name); });

// The inputs that every recipe on a terrain shares: the terrain's place and height scale, and the layers of the planets.
TEST_F(RecipeWakeTests, AChangeOfTheTerrainAndAPlanetLayerWakeEveryRecipeOnTheGround)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    const auto recipes = CreateOneOfEachGroundedKind();
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());

    ECS::EntityHandle terrain{};
    m_World.Query<ECS::Read<Components::Terrain>>().Each(
        [&terrain](ECS::EntityHandle entity, const Components::Terrain&) { terrain = entity; });
    m_World.GetComponentForWrite<Components::WorldTransform>(terrain)->Position.Y += 0.5;
    Update();
    for (const ECS::EntityHandle recipe : recipes)
        EXPECT_EQ(StateOf(recipe), BuildState::Pending) << "the terrain moved under " << recipe.ToString();
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());

    m_World.GetComponentForWrite<Components::Terrain>(terrain)->HeightScale *= 2.0f;
    Update();
    for (const ECS::EntityHandle recipe : recipes)
        EXPECT_EQ(StateOf(recipe), BuildState::Pending) << "the terrain grew under " << recipe.ToString();
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());

    const std::vector<float32> deltas(4u, 1.0f);
    TerrainECS::TerrainService::Get().WritePlanetPageLayer(
        ECS::EntityHandle(7, 1), PageStreaming::BuildPageStoreLevels(1025u, 1025u), 0u,
        PageStreaming::PageSampleRect{10u, 10u, 11u, 11u}, deltas);
    Update();
    for (const ECS::EntityHandle recipe : recipes)
        EXPECT_EQ(StateOf(recipe), BuildState::Pending) << "a planet layer moved under " << recipe.ToString();
    EXPECT_EQ(Counts().Missed, 0u);
}

// Each other field that says where the ground of a terrain is, and the pages that it reads, changed alone.
TEST_F(RecipeWakeTests, EachChangeOfTheTerrainsShapeWakesARecipeOnIt)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    const ECS::EntityHandle recipe = CreateGroundedRecipe(GroundedRecipe::Placement);
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    ECS::EntityHandle terrain{};
    m_World.Query<ECS::Read<Components::Terrain>>().Each(
        [&terrain](ECS::EntityHandle entity, const Components::Terrain&) { terrain = entity; });

    const auto expectAWake = [this, recipe](const char* input)
    {
        SCOPED_TRACE(input);
        const uint64 observed = Counts().Observed;
        Update();
        EXPECT_EQ(Counts().Observed - observed, 1u) << "one change, one wake";
        EXPECT_EQ(StateOf(recipe), BuildState::Pending);
        ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    };
    m_World.GetComponentForWrite<Components::Terrain>(terrain)->SizeX += 1.0f;
    expectAWake("the size along X");
    m_World.GetComponentForWrite<Components::Terrain>(terrain)->SizeZ += 1.0f;
    expectAWake("the size along Z");
    ++m_Paged.Request.SourceIdentity;
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    expectAWake("the source of the pages");
    m_Paged = TerrainECS::Test::CreatePagedTiledTerrain(TerrainECS::TerrainService::Get(), 2048.0f, 1024.0f,
                                                        kHeightScale);
    m_Paged.Request.GpuPages = false;
    *m_World.GetComponentForWrite<Components::Terrain>(terrain) = m_Paged.Component;
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    expectAWake("a terrain made again");
    m_World.GetComponentForWrite<Components::Terrain>(terrain)->Domain = Components::TerrainDomain::Spherical;
    expectAWake("the domain");
}

// A modifier bakes under every run. The strip and the wall read the ground that the modifiers make, so they build
// again. A fence and a placement read the height pages alone.
TEST_F(RecipeWakeTests, ABakeUnderTheRunsWakesTheRecipesThatReadTheModifiedGround)
{
    EngineCore& engine = EngineCore::GetInstance();
    Engine::Renderer::RenderServices noDevice; // outlives the loop
    ASSERT_TRUE(engine.EnableRenderingLoop(&noDevice));
    const struct LoopOff
    {
        EngineCore& Engine;
        ~LoopOff() { Engine.DisableRenderingLoop(); }
    } loopOff{engine};
    auto* modifiers = engine.GetRenderingLoop()->GetSystemManager()->GetSystem<TerrainECS::TerrainModifierSystem>();
    ASSERT_NE(modifiers, nullptr);
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    const auto recipes = CreateOneOfEachGroundedKind();
    const ECS::EntityHandle modifier = m_World.CreateEntity();
    Components::TerrainModifierVolume everywhere{};
    everywhere.Shape = Components::TerrainVolumeShape::Global;
    m_World.AddComponentImmediate(modifier, everywhere);
    Components::TerrainFlattenEffect flatten{};
    flatten.UseVolumeHeight = false;
    m_World.AddComponentImmediate(modifier, flatten);
    m_World.AddComponentImmediate(modifier, Components::WorldTransform{});
    modifiers->Update(m_World, kFrameSeconds);
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());

    m_World.GetComponentForWrite<Components::TerrainFlattenEffect>(modifier)->TargetHeight = 1.0f;
    const uint64 bakes = modifiers->GetAppliedGroundRevision();
    modifiers->Update(m_World, kFrameSeconds);
    ASSERT_GT(modifiers->GetAppliedGroundRevision(), bakes) << "the edit did not bake: the case is void";
    Update();
    EXPECT_EQ(StateOf(recipes[0]), BuildState::Pending) << "the strip";
    EXPECT_EQ(StateOf(recipes[1]), BuildState::Built) << "the fence";
    EXPECT_EQ(StateOf(recipes[2]), BuildState::Built) << "the placement";
    EXPECT_EQ(StateOf(recipes[3]), BuildState::Pending) << "the wall";
    EXPECT_EQ(Counts().Missed, 0u);
}

// A model that a fence cuts its pieces from is imported again: its fence builds again, and not one of another model.
TEST_F(RecipeWakeTests, AReloadedModelWakesTheFenceThatIsMadeOfIt)
{
    const GUID model = RegisterCubeModel(0.5f);
    const ECS::EntityHandle fence = CreateFence(model);
    const ECS::EntityHandle other = CreateFence(RegisterCubeModel(0.5f));
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());

    ModelAsset again(model, "cube.fbx");
    Vector<Mesh> meshes;
    meshes.push_back(Engine::Renderer::PrimitiveGenerator::GenerateCube(0.75f));
    again.SetMeshesForTest(std::move(meshes));
    m_RenderServices.GetMeshGPURegistry().ReloadModelMeshes(model, again);
    const uint64 observed = Counts().Observed;
    Update();
    EXPECT_EQ(StateOf(fence), BuildState::Pending);
    EXPECT_EQ(StateOf(other), BuildState::Built);
    // A reload names no fence, so every fence compares its own pool.
    EXPECT_EQ(Counts().Observed - observed, 2u);
}

// A mesh that moves under a run that stands on the scene wakes that recipe, and not one away from it.
TEST_F(RecipeWakeTests, AMeshThatMovesUnderASceneRunWakesOnlyThatRecipe)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    const auto recipes = CreateOneOfEachGroundedKind();
    m_World.GetComponentForWrite<Components::SplineExtrude>(recipes[0])->ConformTarget = Components::SplineConformTarget::Scene;
    m_World.GetComponentForWrite<Components::SplineFence>(recipes[1])->ConformTarget = Components::SplineConformTarget::Scene;
    m_World.GetComponentForWrite<Components::SplinePlacement>(recipes[2])->ConformTarget = Components::SplineConformTarget::Scene;
    for (uint32 under = 0; under < 3u; ++under)
    {
        const ECS::EntityHandle prop = CreateProp(Mathematics::WorldPosition{kRunX, 2.0, kRunZ + 60.0 * under});
        ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());

        auto* transform = m_World.GetComponentForWrite<Components::WorldTransform>(prop);
        transform->Position.Y += 1.0;
        ++transform->Version;
        Update();
        for (uint32 i = 0; i < recipes.size(); ++i)
            EXPECT_EQ(StateOf(recipes[i]), i == under ? BuildState::Pending : BuildState::Built) << "recipe " << i;
    }
    EXPECT_EQ(Counts().Missed, 0u);
}

// A strip that becomes a road in place rises onto the ground: the kind of the network member is its input.
TEST_F(RecipeWakeTests, AMemberThatBecomesARoadWakesItsStrip)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    const ECS::EntityHandle strip = CreateGroundedRecipe(GroundedRecipe::Extrude);
    m_World.AddComponentImmediate(strip, Components::SplineNetworkMember{Components::SplineNetworkMemberKind::Area});
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());

    m_World.GetComponentForWrite<Components::SplineNetworkMember>(strip)->Kind = Components::SplineNetworkMemberKind::Road;
    Update();
    EXPECT_EQ(StateOf(strip), BuildState::Pending);
    EXPECT_EQ(Counts().Missed, 0u);
}

// A recipe that comes back, disabled and enabled again, builds its pieces again.
TEST_F(RecipeWakeTests, ARecipeThatIsEnabledAgainBuildsItsPieces)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    const ECS::EntityHandle wall = CreateGroundedRecipe(GroundedRecipe::Wall);
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    const size_t pieces = PiecesOf(wall).size();
    m_World.SetEntityEnabledImmediate(wall, false);
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    ASSERT_TRUE(PiecesOf(wall).empty());

    m_World.SetEntityEnabledImmediate(wall, true);
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    EXPECT_EQ(PiecesOf(wall).size(), pieces);
}

// A recipe names a model whose file is missing. When the file is back, the recipe builds with no edit.
TEST_F(RecipeWakeTests, AFenceIsBuiltWhenItsMissingModelComesBack)
{
    const GUID missing = GUID::Generate();
    const ECS::EntityHandle fence = CreateFence(missing);
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    ASSERT_TRUE(PiecesOf(fence).empty()) << "the model is missing";

    ExpectTheReturnWakesOneRecipe(missing);
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    EXPECT_FALSE(PiecesOf(fence).empty()) << "the fence stays empty after its model came back";
}

TEST_F(RecipeWakeTests, APlacementIsBuiltWhenItsMissingModelComesBack)
{
    const GUID missing = GUID::Generate();
    const ECS::EntityHandle placement = CreatePlacement(missing);
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    ASSERT_TRUE(PiecesOf(placement).empty()) << "the model is missing";

    ExpectTheReturnWakesOneRecipe(missing);
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    EXPECT_FALSE(PiecesOf(placement).empty()) << "the placement stays empty after its model came back";
}

// Two missing models come back one after the other: the recipe of the second one waits for its own file, and the
// recipe that was built after the first return is not observed again.
TEST_F(RecipeWakeTests, AMissingModelThatComesBackWakesOnlyTheRecipesThatStillMissOne)
{
    const GUID first = GUID::Generate();
    const GUID second = GUID::Generate();
    const ECS::EntityHandle fence = CreateFence(first);
    const ECS::EntityHandle otherFence = CreateFence(second);
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    ReturnModel(first);
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    ASSERT_FALSE(PiecesOf(fence).empty());
    ASSERT_TRUE(PiecesOf(otherFence).empty()) << "its model is still missing";

    ExpectTheReturnWakesOneRecipe(second);
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    EXPECT_FALSE(PiecesOf(otherFence).empty());
}

TEST_F(RecipeWakeTests, AChangedFileThatNoRecipeMissedWakesNoRecipe)
{
    CreateFence(GUID::Generate());
    CreatePlacement(GUID::Generate());
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());

    const uint64 observed = Counts().Observed;
    ReportChangedFile(GUID::Generate());
    Update();
    EXPECT_EQ(Counts().Observed, observed);
}

// The controllers go to another world, whose rows are older than the last update of the first: its recipe is observed.
TEST_F(RecipeWakeTests, ARecipeOfAnotherWorldIsObservedInTheFirstUpdateOfThatWorld)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    const ECS::EntityHandle wall = CreateGroundedRecipe(GroundedRecipe::Wall);
    ECS::World other;
    const ECS::EntityHandle otherWall = other.CreateEntity();
    other.AddComponentImmediate(otherWall, *m_World.GetComponent<Components::SplineComponent>(wall));
    other.AddComponentImmediate(otherWall, *m_World.GetComponent<Components::SplineWall>(wall));
    other.AddComponentImmediate(otherWall, *m_World.GetComponent<Components::WorldTransform>(wall));
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    while (m_World.GetGlobalSystemVersion() <= other.GetGlobalSystemVersion())
        m_World.NextGlobalSystemVersion();
    Update();

    const uint64 before = Counts().Observed;
    m_Controllers.Update(other, &m_RenderServices, nullptr, kFrameSeconds);
    EXPECT_EQ(Counts().Observed - before, 1u);
    m_Controllers.ReleaseSceneScoped(other, &m_RenderServices);
}

// A writer that changes a recipe and grants no write leaves no signal. The audit finds the recipe within one round,
// reports it once and builds it again.
TEST_F(RecipeWakeTests, AnAuditFindsAChangeThatNoSignalReportedAndHealsIt)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    const auto recipes = CreateOneOfEachGroundedKind();
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());

    const_cast<Components::SplineWall*>(m_World.GetComponent<Components::SplineWall>(recipes[3]))->Height += 1.0f;
    for (size_t i = m_Controllers.AuditRound(); i > 0u && Counts().Missed == 0u; --i)
        Update();
    EXPECT_EQ(Counts().Missed, 1u) << "one round of the audit did not find the wall";
    EXPECT_EQ(StateOf(recipes[3]), BuildState::Pending);
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    for (size_t i = 2u * m_Controllers.AuditRound(); i > 0u; --i)
        Update();
    EXPECT_EQ(Counts().Missed, 1u) << "the healed wall is reported again";
    m_ExpectsMissedWakes = true;
}

// The ground under a run is audited too: a change of its authority that no signal reported is applied.
TEST_F(RecipeWakeTests, AnAuditFindsAGroundAuthorityThatChangedWithNoSignal)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    const auto recipes = CreateOneOfEachGroundedKind();
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    ASSERT_NE(m_World.GetComponent<Components::TerrainFlattenEffect>(recipes[0]), nullptr);

    const auto* run = m_World.GetComponent<Components::SplineExtrude>(recipes[0]);
    const_cast<Components::SplineExtrude*>(run)->GroundAuthority = Components::SplineGroundAuthority::None;
    for (size_t i = m_Controllers.AuditRound(); i > 0u && Counts().Missed == 0u; --i)
        Update();
    EXPECT_EQ(Counts().Missed, 1u) << "one round of the audit did not find the ground";
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    EXPECT_EQ(m_World.GetComponent<Components::TerrainFlattenEffect>(recipes[0]), nullptr);
    m_ExpectsMissedWakes = true;
}

// A device that comes back after an update without one: each recipe takes its state again in the next update.
TEST_F(RecipeWakeTests, ADeviceThatComesBackSetsTheStateOfEachRecipeAgain)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    const auto recipes = CreateOneOfEachGroundedKind();
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    Engine::Renderer::RenderServices noDevice;
    m_Controllers.Update(m_World, &noDevice, nullptr, kFrameSeconds);
    m_World.ProcessCommands();
    for (const ECS::EntityHandle recipe : recipes)
        EXPECT_EQ(StateOf(recipe), BuildState::Failed);

    for (uint32 i = 0; i < 3u; ++i)
        Update();
    for (const ECS::EntityHandle recipe : recipes)
        EXPECT_EQ(StateOf(recipe), BuildState::Built);
}

// A run saved with the retired Rectangle profile waits for its author. The Inspector's "Discard preserved value" writes
// the component: then the run is built and its ground is graded.
TEST_F(RecipeWakeTests, ARunWhoseRetiredProfileIsDiscardedIsBuiltAndItsGroundIsGraded)
{
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    const ECS::EntityHandle run = CreateGroundedRecipe(GroundedRecipe::Extrude);
    const ECS::ComponentTypeId extrudeType = ECS::GetComponentTypeId<Components::SplineExtrude>();
    ECS::PreservedField kept;
    kept.Component = "SplineExtrude";
    kept.Field = "Profile";
    kept.RawText = "Rectangle";
    kept.TypeId = extrudeType;
    m_World.GetUnresolvedComponents().AddField(run, kept);
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    ASSERT_EQ(StateOf(run), BuildState::Failed);
    ASSERT_EQ(m_World.GetComponent<Components::TerrainFlattenEffect>(run), nullptr);

    ASSERT_TRUE(m_World.GetUnresolvedComponents().DiscardField(run, extrudeType, "Profile"));
    m_World.StampComponentWriteBatch(&run, 1, extrudeType);
    Update();
    EXPECT_NE(StateOf(run), BuildState::Failed);
    EXPECT_NE(m_World.GetComponent<Components::TerrainFlattenEffect>(run), nullptr);
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    EXPECT_EQ(StateOf(run), BuildState::Built);
}

// `edge` leaves the terrain, so its build follows the pages in its box. The first build of a neighbor waits for the page
// inside the turn of `edge`, which lands before the update that audits `edge` or before another one: the signal names
// `edge` in that update, and no audit does.
class AuditOrderTests : public RecipeWakeTests,
                        public ::testing::WithParamInterface<std::tuple<GroundedRecipe, uint32, bool>>
{
};

TEST_P(AuditOrderTests, APageThatLandsForAnotherRecipeMakesNoMissedSignalOfTheAuditedRecipe)
{
    const auto [kind, updatesBefore, pageLoadedBefore] = GetParam();
    CreateStreamedTerrain();
    ASSERT_TRUE(StreamWithCameraAt(kFarCameraX));
    constexpr float32 kPageEdgeZ = 3.0f * static_cast<float32>(PageStreaming::kPageOwnedSamples);
    constexpr float32 kNeighborX = kTerrainEdgeX - 58.0f;
    constexpr float32 kNeighborZ = kPageEdgeZ - 44.0f;
    const ECS::EntityHandle edge =
        CreateTurningGroundedRecipe(kind, Mathematics::WorldPosition{kTerrainEdgeX, 0.0, kPageEdgeZ});
    m_World.AddComponentImmediate(edge, Components::RuntimeOnlyEntity{}); // a chunk of its own
    ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    ASSERT_FALSE(PiecesOf(edge).empty());
    ASSERT_FALSE(IsFinestPageLoadedAt(kNeighborX, kNeighborZ)) << "void: the page landed for the edge run";
    if (pageLoadedBefore)
    {
        ASSERT_TRUE(LandFinestPageAt(kNeighborX, kNeighborZ));
        ASSERT_NO_FATAL_FAILURE(SettleEveryRecipe());
    }
    for (uint32 i = 0; i < updatesBefore; ++i)
        Update();

    StreamUntilBuilt(CreateGroundedRecipe(kind, Mathematics::WorldPosition{kNeighborX, 0.0, kNeighborZ}));
    for (uint32 i = 0; i < 6u; ++i)
        Update();
    ASSERT_TRUE(IsFinestPageLoadedAt(kNeighborX, kNeighborZ)) << "void: no page landed for the neighbor";
    EXPECT_EQ(Counts().Missed, 0u);
}

INSTANTIATE_TEST_SUITE_P(EachKind, AuditOrderTests,
                         ::testing::Combine(::testing::Values(GroundedRecipe::Extrude, GroundedRecipe::Fence,
                                                              GroundedRecipe::Placement, GroundedRecipe::Wall),
                                            ::testing::Values(0u, 1u), ::testing::Bool()),
                         [](const auto& info)
                         {
                             return GroundedRecipeNameOf(std::get<0>(info.param)) +
                                    (std::get<2>(info.param) ? "LoadedBefore" : "LoadedForTheNeighbor") +
                                    std::to_string(std::get<1>(info.param));
                         });

} // namespace
} // namespace GameEngine::SplineRecipes
