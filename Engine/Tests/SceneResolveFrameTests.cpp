// The frame path never waits for an asset load. Each SceneResolveFrameTest drives the
// engine's own per-frame work (EngineCore::StepRenderingLoop, what the Player runs every
// frame) or the editor's scene-open build, with model and material imports held
// at a gate the test releases. A frame that waits for an import returns only after the
// gate's watchdog opened it, so a gate still closed after a frame shows that it did not wait.

#include "HeldAssetImportFixture.h"

#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Name.h"
#include "Components/Rendering/LensFlareSource.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/Ocean.h"
#include "Components/Rendering/SkinnedMeshRenderer.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Rendering/Skybox.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplineExtrude.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Transform.h"
#include "Core/CpuProfiler.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/RenderExtractionStats.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/SceneBuildPump.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Mathematics/Vector3.h"
#include "NativeScripting/UserSystemRegistry.h"
#include "Ocean/OceanRenderFeature.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/SceneIO.h"
#include "SceneLoadTracker/SceneLoadTracker.h"
#include "SceneLoadTrackerTestAccess.h"
#include "SplineECS/SplineService.h"
#include "SplineRecipes/RecipeBuildStates.h"
#include "SplineRecipes/RecipeControllers.h"
#include "SplineRecipes/SplineRecipeSystem.h"
#include "SplineRecipes/SplineRecipesScriptApi.h"
#include "StagedTestPaths.h"
#include "TemporaryWorkspaceEngineFixture.h"
#include "TerrainECS/Scene/TerrainSceneSchemas.h"
#include "TerrainGrass/Scene/TerrainGrassSceneSchemas.h"
#include "TestUserSystem.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;

namespace
{

class SceneResolveFrameTest : public Testing::HeldAssetImportFixture
{
  protected:
    ECS::EntityHandle Spawn(ECS::World& world, const GUID& modelGuid)
    {
        Components::MeshRenderer meshRenderer{};
        meshRenderer.modelAssetGuid.Set(modelGuid);
        return world.Create<Components::MeshRenderer>(meshRenderer).GetHandle();
    }

    static uint64 MeshHandle(ECS::World& world, ECS::EntityHandle entity)
    {
        const auto* meshRenderer = world.GetComponent<Components::MeshRenderer>(entity);
        return meshRenderer ? meshRenderer->meshGpuHandleId : 0;
    }

    bool MaterialRegistered(const GUID& materialGuid) { return m_Services->Materials().Registry().Find(materialGuid) != nullptr; }

    // Ticks `tracker`; true while its scene.resolve row holds the ready query.
    static bool ResolveRowHolds(SceneLoadTracker& tracker)
    {
        SceneLoadTrackerTestAccess::Tick(tracker,std::chrono::steady_clock::now());
        for (const SceneLoadTracker::CategoryStatus& row : tracker.GetStatus().Categories)
            if (row.Id == "scene.resolve")
                return row.HoldsReady();
        ADD_FAILURE() << "the engine's resolve service reports no scene.resolve row";
        return false;
    }
};

// A RenderServices that has no device: Initialize was not called.
class RenderServicesWithoutDeviceTest : public Testing::TemporaryWorkspaceEngineFixture
{
  protected:
    // Enables the engine's rendering loop over m_NoDevice; returns its primary world, or null.
    ECS::World* EnableRenderingLoop()
    {
        EngineCore& engine = EngineCore::GetInstance();
        return engine.EnableRenderingLoop(&m_NoDevice) ? engine.GetPrimaryWorld() : nullptr;
    }

    // The system of type T that the engine's rendering loop runs, or null.
    template <typename T>
    static T* FindLoopSystem()
    {
        return EngineCore::GetInstance().GetRenderingLoop()->GetSystemManager()->GetSystem<T>();
    }

    // True when a frame composed the entity's WorldTransform: the frame ran the transform hierarchy system.
    static bool WasComposed(ECS::World& world, ECS::EntityHandle entity)
    {
        const auto* composed = world.GetComponent<Components::WorldTransform>(entity);
        return composed && composed->Version != 0u;
    }

    // Steps one frame of `deltaSeconds` of the engine's rendering loop with the CPU profiler recording, and gives
    // the frame's call tree. This thread is the profiler's main thread, as the application loop's thread is.
    static std::vector<Profiling::CpuProfiler::TreeRow> ProfiledFrameTree(float32 deltaSeconds)
    {
        Profiling::CpuProfiler& profiler = Profiling::CpuProfiler::Get();
        profiler.SetEnabled(true);
        profiler.BeginFrame();
        EXPECT_TRUE(profiler.IsMainThread()) << "the profiler's main thread is another thread";
        EngineCore::GetInstance().StepRenderingLoop(deltaSeconds);
        profiler.BeginFrame();
        std::vector<Profiling::CpuProfiler::TreeRow> tree;
        profiler.CopyFrameTree(tree);
        profiler.SetEnabled(false);
        profiler.ClearFrameHistory();
        return tree;
    }

    RenderServices m_NoDevice;
};

// A native user system with a hook after the simulation, as a game module registers one.
class PostSimulationCounter final : public NativeScripting::IUserSystem
{
  public:
    void OnStart(ECS::World&) override {}
    void OnUpdate(ECS::World&, float) override {}
    void OnDestroy(ECS::World&) override {}
    void OnPostSimulation(ECS::World&, float) override { ++Calls; }

    uint32 Calls = 0;
};

constexpr float32 kFrameSeconds = 1.0f / 60.0f;

} // namespace

// A model spawned during play that is not loaded yet: the frame returns before
// the model resolves, and the entity binds on a later frame once it has landed.
TEST_F(SceneResolveFrameTest, ASpawnOfAnUncachedModelDoesNotBlockTheFrame)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/false);
    ASSERT_FALSE(modelGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    StepFrame(); // the loop's first frame, before anything spawns
    const ECS::EntityHandle entity = Spawn(*world, modelGuid);

    EXPECT_TRUE(FrameReturnsWhileImportsAreHeld()) << "the spawn's frame waited for the model to load";
    EXPECT_EQ(MeshHandle(*world, entity), 0u) << "the model cannot have resolved: its import is still held";
    ASSERT_TRUE(m_Gate.WaitForEntered(1)) << "the spawn did not start the model's load";

    m_Gate.Release();
    EXPECT_TRUE(StepFramesUntil([&] { return MeshHandle(*world, entity) != 0; }))
        << "the entity was never bound once its model landed";
}

// The engine's resolve service (the Player's path) reports to the engine's tracker: a
// spawn whose model is still importing holds the scene.resolve row until the model lands.
TEST_F(SceneResolveFrameTest, ASpawnWhoseModelIsStillImportingHoldsTheReadyQuery)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/false);
    ASSERT_FALSE(modelGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    SceneLoadTracker& tracker = EngineCore::GetInstance().GetSceneLoadTracker();
    StepFrame();
    Spawn(*world, modelGuid);
    StepFrame();
    ASSERT_TRUE(m_Gate.WaitForEntered(1)) << "the spawn did not start the model's load";
    EXPECT_TRUE(ResolveRowHolds(tracker)) << "the held entity does not hold the query";
    EXPECT_FALSE(tracker.IsReadyToShow());

    m_Gate.Release();
    EXPECT_TRUE(StepFramesUntil([&] { return !ResolveRowHolds(tracker); }))
        << "the row still holds after the model landed";
}

// EnableRenderingLoop registers the engine's five load categories with the engine's tracker.
TEST_F(SceneResolveFrameTest, EnablingTheRenderingLoopRegistersTheEnginesLoadCategories)
{
    ASSERT_NE(EnableRenderingLoop(), nullptr);
    SceneLoadTracker& tracker = EngineCore::GetInstance().GetSceneLoadTracker();
    SceneLoadTrackerTestAccess::Tick(tracker,std::chrono::steady_clock::now());
    std::vector<std::string> ids;
    for (const SceneLoadTracker::CategoryStatus& row : tracker.GetStatus().Categories)
        ids.push_back(row.Id);
    for (const char* id :
         {"scene.resolve", "shader.base-compile", "shader.variant", "gpu.pipeline", "render.texture-upload"})
        EXPECT_NE(std::find(ids.begin(), ids.end(), id), ids.end()) << id << " is not registered";
}

// The rendering loop gives the statistics of its own extraction system: each frame of the loop
// adds one tick to them.
TEST_F(SceneResolveFrameTest, TheRenderingLoopGivesTheStatisticsOfItsOwnExtraction)
{
    ASSERT_NE(EnableRenderingLoop(), nullptr);
    RenderingLoop* loop = EngineCore::GetInstance().GetRenderingLoop();
    ASSERT_NE(loop, nullptr);
    const RenderExtractionStats* stats = loop->GetExtractionStats();
    ASSERT_NE(stats, nullptr) << "the built schedule holds an extraction system";
    EXPECT_EQ(stats->WindowTicks, 0u) << "no frame ran yet";

    StepFrame();
    StepFrame();
    EXPECT_EQ(loop->GetExtractionStats(), stats) << "the same system answers on every frame";
    EXPECT_EQ(stats->WindowTicks, 2u) << "the statistics do not describe the loop's own ticks";
}

// A RenderServices with no device enables the loop: the engine logs one error and continues.
TEST_F(RenderServicesWithoutDeviceTest, EnablingTheRenderingLoopLogsTheMissingDeviceAndContinues)
{
    std::vector<std::string> errors;
    TestLog::ScopedEngineLogCapture capture(&errors, Logger::LogLevel::Error);
    EngineCore& engine = EngineCore::GetInstance();
    ASSERT_TRUE(engine.EnableRenderingLoop(&m_NoDevice));
    Logger::Log::Flush();
    EXPECT_EQ(engine.GetRenderServices(), &m_NoDevice);
    EXPECT_NE(engine.GetPrimaryWorld(), nullptr);
    EXPECT_EQ(errors.size(), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "RenderServices is not initialized"), 1u);
}

// A frame of the rendering loop over a RenderServices with no device runs every system and returns,
// as a frame with no render services does.
TEST_F(RenderServicesWithoutDeviceTest, AFrameOfTheRenderingLoopRunsItsSystems)
{
    EngineCore& engine = EngineCore::GetInstance();
    ASSERT_TRUE(engine.EnableRenderingLoop(&m_NoDevice));
    ECS::World* world = engine.GetPrimaryWorld();
    ASSERT_NE(world, nullptr);
    Components::Transform placed{};
    placed.Position = Mathematics::WorldPosition{1.0, 2.0, 3.0};
    const ECS::EntityHandle entity = world->Create<Components::Transform>(placed).GetHandle();

    engine.StepRenderingLoop(kFrameSeconds);

    const auto* composed = world->GetComponent<Components::WorldTransform>(entity);
    ASSERT_NE(composed, nullptr);
    EXPECT_NE(composed->Version, 0u) << "the frame did not run the transform hierarchy system";
    EXPECT_EQ(composed->Position, placed.Position);
}

// Each system of the engine's rendering loop has a CPU profiler row named after it: RenderingLoop::Initialize gives
// its scheduler the update runner that opens the system's scope.
TEST_F(RenderServicesWithoutDeviceTest, AFrameOfTheRenderingLoopGivesEachSystemACpuProfilerRow)
{
    ASSERT_NE(EnableRenderingLoop(), nullptr);
    const std::vector<Profiling::CpuProfiler::TreeRow> tree = ProfiledFrameTree(kFrameSeconds);

    EXPECT_TRUE(std::any_of(tree.begin(), tree.end(), [](const auto& row) { return row.name == "TransformHierarchy"; }))
        << "the transform hierarchy system ran and has no CPU profiler row";
}

// The rows of the loop's systems are child rows of the loop's ECS.Systems row, on the main thread or a worker.
TEST_F(RenderServicesWithoutDeviceTest, AFrameOfTheRenderingLoopHoldsItsSystemRowsUnderTheEcsSystemsRow)
{
    ASSERT_NE(EnableRenderingLoop(), nullptr);
    const std::vector<Profiling::CpuProfiler::TreeRow> tree = ProfiledFrameTree(kFrameSeconds);

    const auto systems = std::find_if(tree.begin(), tree.end(),
                                      [](const auto& row) { return row.name == Profiling::kEcsSystemsScopeName; });
    ASSERT_NE(systems, tree.end()) << "the frame has no ECS.Systems row";
    bool holdsTransformHierarchy = false;
    for (auto row = systems + 1; row != tree.end() && row->depth > systems->depth; ++row)
        holdsTransformHierarchy |= row->depth == systems->depth + 1 && row->name == "TransformHierarchy";
    EXPECT_TRUE(holdsTransformHierarchy) << "the transform hierarchy system is not a child row of ECS.Systems";
}

// The same frame over a copy of the tiled-stream fixture: a tiled terrain with its modifier volumes,
// a sky that drives its sun light, and a camera on a timeline.
TEST_F(RenderServicesWithoutDeviceTest, AFrameOverATerrainSceneRunsItsSystems)
{
    const std::filesystem::path assets = m_Root / "Assets";
    std::filesystem::copy(TestPaths::StagedRoot() / "Engine/Tests/Fixtures/TerrainTiledStream/Assets", assets,
                          std::filesystem::copy_options::recursive);
    EngineCore& engine = EngineCore::GetInstance();
    ASSERT_TRUE(engine.EnableRenderingLoop(&m_NoDevice));
    ECS::World* world = engine.GetPrimaryWorld();
    ASSERT_NE(world, nullptr);
    Scene::EnsureTerrainSceneSchemasRegistered();
    Scene::EnsureTerrainGrassSceneSchemasRegistered();
    Scene::AssetManagerSceneResolver resolver(engine.GetAssetManager(), assets,
                                              Scene::AssetManagerSceneResolver::UnknownFile::Register);
    const Scene::SceneReadOptions options{.AssetResolver = &resolver, .AssetRootOverride = assets};
    const Scene::SceneInstantiateResult read =
        Scene::ReadSceneInto(*world, assets / "Scenes" / "TiledStream.scene", options);
    ASSERT_TRUE(read) << read.Error->message;

    engine.StepRenderingLoop(kFrameSeconds);

    uint32 volumes = 0;
    uint32 unresolved = 0;
    world->Query<ECS::Read<Components::TerrainModifierVolume>, ECS::Read<Components::WorldTransform>>().Each(
        [&volumes, &unresolved](const Components::TerrainModifierVolume&, const Components::WorldTransform& placed)
        {
            ++volumes;
            if (placed.Version == 0u)
                ++unresolved;
        });
    EXPECT_GT(volumes, 0u) << "the scene read placed no modifier volume";
    EXPECT_EQ(unresolved, 0u) << "the frame did not run the transform hierarchy system";
}

// The same frame after a native tick: the hook after the simulation runs once.
TEST_F(RenderServicesWithoutDeviceTest, AFrameAfterANativeTickRunsThePostSimulationHook)
{
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    PostSimulationCounter counter;
    const NativeScripting::ScopedUserSystem registration(
        counter, {.Name = "PostSimulationCounter", .HasPostSimulation = true}, "RenderServicesWithoutDeviceTest");
    NativeScripting::StartUserSystems(*world);
    NativeScripting::TickUserSystems(*world, kFrameSeconds);

    EngineCore::GetInstance().StepRenderingLoop(kFrameSeconds);

    EXPECT_EQ(counter.Calls, 1u) << "the frame did not run the hook after the simulation";
    NativeScripting::StopUserSystems(*world);
}

// The same frame over a sky box with an HDRI.
TEST_F(RenderServicesWithoutDeviceTest, AFrameOverASkyboxRunsItsSystems)
{
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    Components::Skybox skybox{};
    std::snprintf(skybox.HDRIAssetGuid, sizeof(skybox.HDRIAssetGuid), "%s", GUID::Generate().ToString().c_str());
    const ECS::EntityHandle entity =
        world->Create<Components::Transform, Components::Skybox>(Components::Transform{}, skybox).GetHandle();

    EngineCore::GetInstance().StepRenderingLoop(kFrameSeconds);

    EXPECT_TRUE(WasComposed(*world, entity)) << "the frame did not run the transform hierarchy system";
    EXPECT_NE(m_NoDevice.GetFeature<SkyRenderFeature>(), nullptr) << "the frame did not run the sky system";
}

// The same frame over a sky that animates its hour and drives a linked sun light: the sky advances the hour
// and turns the light to shine down from the morning sun.
TEST_F(RenderServicesWithoutDeviceTest, AFrameOverAnAnimatedSkyAdvancesItsHourAndDrivesItsSunLight)
{
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    Components::Light directional{};
    directional.Type = Components::LightType::Directional;
    const ECS::EntityHandle light =
        world->Create<Components::Transform, Components::Light>(Components::Transform{}, directional).GetHandle();
    Components::SkyEnvironment animated{};
    animated.AnimateTimeOfDay = true;
    animated.SunLight = light;
    const float32 hour = animated.TimeOfDayHours;
    const ECS::EntityHandle sky = world->Create<Components::SkyEnvironment>(animated).GetHandle();

    EngineCore::GetInstance().StepRenderingLoop(kFrameSeconds);

    const auto* skyNow = world->GetComponent<Components::SkyEnvironment>(sky);
    const auto* lightNow = world->GetComponent<Components::Transform>(light);
    ASSERT_TRUE(skyNow && lightNow);
    EXPECT_GT(skyNow->TimeOfDayHours, hour) << "the sky did not advance its hour";
    EXPECT_LT(lightNow->GetRotation().Rotate(Mathematics::Vector3(0.0f, 0.0f, 1.0f)).y, 0.0f)
        << "the sky did not turn its light to shine down from the sun";
}

// The same frame over ocean water with a detail normal map: the ocean publishes its water, which the queries
// and buoyancy read.
TEST_F(RenderServicesWithoutDeviceTest, AFrameOverOceanWaterWithANormalMapRunsItsSystems)
{
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    Components::OceanSurface water{};
    water.NormalTexture.Set(GUID::Generate());
    const ECS::EntityHandle entity =
        world->Create<Components::Transform, Components::OceanSurface>(Components::Transform{}, water).GetHandle();

    EngineCore::GetInstance().StepRenderingLoop(kFrameSeconds);

    EXPECT_TRUE(WasComposed(*world, entity)) << "the frame did not run the transform hierarchy system";
    const auto* ocean = m_NoDevice.GetFeature<Ocean::OceanRenderFeature>();
    ASSERT_NE(ocean, nullptr) << "the frame did not run the ocean extraction";
    EXPECT_TRUE(ocean->HasOcean()) << "the ocean extraction did not publish its water";
}

// The same frame over a lens flare source with no flare asset.
TEST_F(RenderServicesWithoutDeviceTest, AFrameOverALensFlareRunsItsSystems)
{
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    const ECS::EntityHandle entity =
        world->Create<Components::Transform, Components::LensFlareSource>(Components::Transform{},
                                                                            Components::LensFlareSource{})
            .GetHandle();

    EngineCore::GetInstance().StepRenderingLoop(kFrameSeconds);

    EXPECT_TRUE(WasComposed(*world, entity)) << "the frame did not run the transform hierarchy system";
}

// The same frame over an extrude recipe on a spline of two points: a RenderServices without a GPU
// device fails the recipe with kNoRenderDeviceReason.
TEST_F(RenderServicesWithoutDeviceTest, AFrameOverASplineRecipeFailsItForTheMissingDevice)
{
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    auto& splines = SplineECS::SplineService::Get();
    const auto handle = splines.CreateSpline(Spline::SplineType::Linear, false);
    Spline::SplineData* data = splines.GetSplineData(handle);
    ASSERT_NE(data, nullptr);
    data->AddPoint(Mathematics::Vector3(-6.0f, 0.0f, 0.5f), 1.0f);
    data->AddPoint(Mathematics::Vector3(6.0f, 0.0f, 0.5f), 1.0f);
    splines.RebuildCache(handle);
    Components::SplineComponent spline{};
    spline.SplineDataIndex = handle.Index();
    spline.SplineDataGeneration = handle.Generation();
    const ECS::EntityHandle road =
        world->Create<Components::SplineComponent, Components::WorldTransform, Components::SplineExtrude>(
                 spline, Components::WorldTransform{}, Components::SplineExtrude{})
            .GetHandle();
    const SplineRecipes::SplineRecipeSystem* recipes = FindLoopSystem<SplineRecipes::SplineRecipeSystem>();
    ASSERT_NE(recipes, nullptr);

    EngineCore::GetInstance().StepRenderingLoop(kFrameSeconds);

    const SplineRecipes::RecipeBuildStates& states = recipes->GetControllers().BuildStates();
    EXPECT_EQ(states.StateOf(*world, road).State, SplineRecipes::BuildState::Failed);
    EXPECT_EQ(states.ReasonOf(*world, road), SplineRecipes::kNoRenderDeviceReason);
}

// A spawned model whose load fails is reported, named by GUID and path, and no
// frame waits for it.
TEST_F(SceneResolveFrameTest, AMissingModelIsReportedAndDoesNotHang)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    const GUID modelGuid = RegisterHeldModel(/*fails=*/true);
    ASSERT_FALSE(modelGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    StepFrame();
    const ECS::EntityHandle entity = Spawn(*world, modelGuid);

    EXPECT_TRUE(FrameReturnsWhileImportsAreHeld()) << "the spawn's frame waited for the failing load";
    ASSERT_TRUE(m_Gate.WaitForEntered(1));
    m_Gate.Release();
    const std::string miss = "failed to load asset " + modelGuid.ToString();
    EXPECT_TRUE(StepFramesUntil([&] {
        Logger::Log::Flush();
        return TestLog::CountLinesContaining(lines, miss) != 0;
    })) << "the failed load was never reported";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, miss), 1u) << "the miss is reported once";
    EXPECT_NE(TestLog::FirstLineContaining(lines, miss).find("hold_triangle.gltf"), std::string::npos)
        << "the report names the asset's path: " << TestLog::FirstLineContaining(lines, miss);
    for (int frame = 0; frame < 3; ++frame)
        StepFrame();
    EXPECT_EQ(MeshHandle(*world, entity), 0u);
    EXPECT_EQ(m_Gate.Entered(), 1) << "the failed load was started again";
}

// A skinned model spawned during play whose model lands frames later: no frame
// waits, the skeleton binder leaves the entity alone while its model is still
// loading, and the entity ends with its SkeletonRef and AnimatorRef bound once.
TEST_F(SceneResolveFrameTest, ASkinnedSpawnBindsOnceWhenItsModelLands)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/false, /*skinned=*/true);
    ASSERT_FALSE(modelGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    StepFrame();
    const ECS::EntityHandle entity = Spawn(*world, modelGuid);
    world->AddComponentImmediate(entity, Components::SkinnedMeshRenderer{});
    const uint64 runtimesBefore = SkeletonStore::Instance().GetRuntimeCreateEpoch();

    for (int frame = 0; frame < 3; ++frame)
        EXPECT_TRUE(FrameReturnsWhileImportsAreHeld()) << "a frame waited for the skinned model";
    EXPECT_EQ(world->GetComponent<Components::SkeletonRef>(entity), nullptr)
        << "the binder bound the entity before its model resolved";
    ASSERT_TRUE(m_Gate.WaitForEntered(1));

    m_Gate.Release();
    EXPECT_TRUE(StepFramesUntil([&] {
        const auto* skeleton = world->GetComponent<Components::SkeletonRef>(entity);
        return skeleton && skeleton->runtimeId != 0;
    })) << "the skinned entity never bound its skeleton";
    EXPECT_NE(world->GetComponent<Components::AnimatorRef>(entity), nullptr);
    for (int frame = 0; frame < 3; ++frame)
        StepFrame();
    EXPECT_EQ(SkeletonStore::Instance().GetRuntimeCreateEpoch() - runtimesBefore, 1u)
        << "the skeleton runtime was created more than once";
}

// An animated helper node names a model that is not resident: the skeleton
// binder never waits for it, and the helper binds once the model has landed.
TEST_F(SceneResolveFrameTest, TheSkeletonBinderNeverWaitsForAModel)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/false, /*skinned=*/true);
    ASSERT_FALSE(modelGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    StepFrame();
    // The owner's Animator drives the model, so the helper of a model that draws no skinned mesh needs a runtime.
    const ECS::EntityHandle owner =
        world->Create<Components::Transform, Components::Animator>(Components::Transform{}, Components::Animator{})
            .GetHandle();
    Components::SkeletonRef helperRef{};
    helperRef.sourceModelGuid.Set(modelGuid);
    helperRef.ownerMode = Components::SkeletonInstanceOwner::Entity;
    helperRef.instanceOwner = owner;
    const ECS::EntityHandle helper = world->Create<Components::SkeletonRef>(helperRef).GetHandle();

    for (int frame = 0; frame < 3; ++frame)
        EXPECT_TRUE(FrameReturnsWhileImportsAreHeld()) << "the skeleton binder waited for the helper's model";
    EXPECT_EQ(world->GetComponent<Components::SkeletonRef>(helper)->runtimeId, 0u);

    m_Gate.Release();
    EXPECT_TRUE(StepFramesUntil([&] { return world->GetComponent<Components::SkeletonRef>(helper)->runtimeId != 0; }))
        << "the helper never bound once its model landed";
}

// A skinned spawn whose model fails to load: the binder skipped it while its
// model was loading, and the miss hands it back, so the binder still visits it
// and records the source as unavailable rather than leaving it unseen.
TEST_F(SceneResolveFrameTest, ASkinnedSpawnWhoseModelMissesIsHandedBackToTheBinder)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/true, /*skinned=*/true);
    ASSERT_FALSE(modelGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    StepFrame();
    const ECS::EntityHandle entity = Spawn(*world, modelGuid);
    world->AddComponentImmediate(entity, Components::SkinnedMeshRenderer{});
    for (int frame = 0; frame < 2; ++frame)
        EXPECT_TRUE(FrameReturnsWhileImportsAreHeld());
    EXPECT_EQ(world->GetComponent<Components::SkeletonRef>(entity), nullptr);

    m_Gate.Release();
    ASSERT_TRUE(StepFramesUntil([&] { return world->GetComponent<Components::SkeletonRef>(entity) != nullptr; }))
        << "the binder never visited the skinned entity after its model missed";
    EXPECT_EQ(world->GetComponent<Components::SkeletonRef>(entity)->runtimeId, 0u);
    EXPECT_EQ(MeshHandle(*world, entity), 0u);
}

// While the editor's scene-open build runs, a spawn made meanwhile is not
// dropped: it binds once the build has finished. A spawn with no build running
// binds as well. The spawn made during the build lives in an archetype of its
// own, so no write to the opened entity's chunk can bring it back to the bind's
// change filter: only a gate that did not move past it while the build ran does.
TEST_F(SceneResolveFrameTest, ASpawnResolvesWhetherOrNotAnEditorSceneBuildIsRunning)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/false);
    ASSERT_FALSE(modelGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    StepFrame();

    const ECS::EntityHandle opened = Spawn(*world, modelGuid);
    SceneBuildPump build;
    build.Begin(*world, *m_Services);
    ASSERT_TRUE(IsSceneBuildPumpActive()) << "the build holds the opened entity until its model lands";
    Components::MeshRenderer spawnedMesh{};
    spawnedMesh.modelAssetGuid.Set(modelGuid);
    const ECS::EntityHandle spawnedDuringBuild =
        world->Create<Components::MeshRenderer, Components::Name>(spawnedMesh, Components::Name{"spawned"}).GetHandle();
    for (int frame = 0; frame < 3; ++frame)
        EXPECT_TRUE(FrameReturnsWhileImportsAreHeld());

    m_Gate.Release();
    EXPECT_TRUE(StepFramesUntil([&] {
        EngineCore::GetInstance().GetAssetManager().Update();
        build.StepBudgeted(*world, *m_Services, std::chrono::milliseconds(5));
        return !build.IsActive();
    }));
    ASSERT_FALSE(IsSceneBuildPumpActive());
    EXPECT_NE(MeshHandle(*world, opened), 0u);
    EXPECT_TRUE(StepFramesUntil([&] { return MeshHandle(*world, spawnedDuringBuild) != 0; }))
        << "the spawn made during the editor's build was dropped";

    const ECS::EntityHandle spawnedAfter = Spawn(*world, modelGuid);
    EXPECT_TRUE(StepFramesUntil([&] { return MeshHandle(*world, spawnedAfter) != 0; }))
        << "a spawn with no build running did not bind";
}

// The editor's scene-open build requests every standalone material at once and
// registers each as it lands: a step never waits for one. Only DrainNow waits.
TEST_F(SceneResolveFrameTest, OnlyDrainNowWaitsForStandaloneMaterials)
{
    const GUID first = RegisterHeldMaterial(/*fails=*/false, "hold_a.material");
    const GUID second = RegisterHeldMaterial(/*fails=*/false, "hold_b.material");
    const GUID third = RegisterHeldMaterial(/*fails=*/false, "hold_c.material");
    ASSERT_FALSE(first.IsNull() || second.IsNull() || third.IsNull());
    ECS::World world;
    for (const GUID& material : {first, second, third})
    {
        Components::MeshRenderer meshRenderer{};
        meshRenderer.materialAssetGuid.Set(material);
        world.Create<Components::MeshRenderer>(meshRenderer);
    }

    SceneBuildPump build;
    build.Begin(world, *m_Services);
    build.StepBudgeted(world, *m_Services, std::chrono::milliseconds(0));
    EXPECT_FALSE(m_Gate.IsReleased()) << "the step waited for a material";
    EXPECT_TRUE(build.IsActive());
    EXPECT_TRUE(m_Gate.WaitForEntered(3)) << "the materials were not all requested at once: "
                                          << m_Gate.Entered() << " of 3 loads started";

    // DrainNow, with the loads still held, waits until they land.
    constexpr auto kHeldFor = std::chrono::milliseconds(200);
    std::thread releaser([this, kHeldFor] {
        std::this_thread::sleep_for(kHeldFor);
        m_Gate.Release();
    });
    build.DrainNow(world, *m_Services);
    const bool released = m_Gate.IsReleased();
    releaser.join();
    EXPECT_TRUE(released) << "DrainNow returned while the loads were held";
    EXPECT_TRUE(build.IsComplete());
    EXPECT_TRUE(MaterialRegistered(first) && MaterialRegistered(second) && MaterialRegistered(third))
        << "DrainNow returned with a material unregistered";
}

// A model that is resident and registered binds its spawns in their spawn frame
// however many arrive at once (projectiles, debris, a wave of units): the first
// pass for a registered model runs when the spawn is handed over, outside the
// resolve service's frame slice, which bounds only models that had to land.
TEST_F(SceneResolveFrameTest, AResidentSpawnBindsInItsSpawnFrameUnderABurst)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/false);
    ASSERT_FALSE(modelGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    m_Gate.Release();
    const ECS::EntityHandle first = Spawn(*world, modelGuid);
    ASSERT_TRUE(StepFramesUntil([&] { return MeshHandle(*world, first) != 0; })) << "the model never landed";

    // Enough entities that binding them takes far longer than one frame slice.
    constexpr std::size_t kBurst = 10000;
    std::vector<ECS::EntityHandle> burst;
    burst.reserve(kBurst);
    for (std::size_t i = 0; i < kBurst; ++i)
        burst.push_back(Spawn(*world, modelGuid));
    StepFrame();

    std::size_t bound = 0;
    for (ECS::EntityHandle entity : burst)
        bound += MeshHandle(*world, entity) != 0 ? 1 : 0;
    EXPECT_EQ(bound, kBurst) << "spawns of a registered model were left for later frames";
    const auto* meshRenderer = world->GetComponent<Components::MeshRenderer>(burst.back());
    ASSERT_NE(meshRenderer, nullptr);
    const GUID materialGuid = meshRenderer->materialAssetGuid.ToGuid();
    EXPECT_TRUE(materialGuid.IsNull() || MaterialRegistered(materialGuid))
        << "the spawn frame bound a mesh whose material is not registered";
}
