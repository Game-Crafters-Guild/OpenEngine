// SceneResolveService: the engine's persistent, non-waiting resolve. These pin
// its contract with its callers: the engine instance never turns on the editor's
// scene-build flag, a spawn made while the service is busy with a scene reaches
// its queue, and the Player's startup scene resolves through it without the
// first frame waiting, its skinned entities bound by the time the batch is done.
// And its contract as an object that outlives scenes, models and entities: a
// destroyed entity leaves the queue, a cleared world drops it, and a kept model
// registration is evicted when its model is reloaded or unloaded.

#include "EngineLogCapture.h"
#include "HeldAssetImportFixture.h"

#include "Assets/AnimationClip.h"
#include "Assets/ModelAsset.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Hierarchy.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/SkinnedMeshRenderer.h"
#include "ECS/ChangeFilter.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "Engine/Rendering/AnimatorScenePlayback.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSystemTesting.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/SceneBuildPump.h"
#include "Engine/Rendering/SceneResolveService.h"
#include "Engine/Rendering/TextureService.h"
#include "Image/Encode.h"
#include "JobSystem/TaskHandle.h"
#include "Jobs/HeldWorkers.h"
#include "Logger/Logger.h"
#include "Memory/AllocationCountScope.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/Shader/ShaderComposer.h"
#include "SceneLoadTracker/SceneLoadTracker.h"
#include "SceneLoadTrackerTestAccess.h"
#include "Source/Materials/Shader/ShaderSourceCache.h"
#include "StagedTestPaths.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <thread>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;

namespace
{

class SceneResolveServiceTest : public Testing::HeldAssetImportFixture
{
  protected:
    void TearDown() override
    {
        // A throw that no job took must not reach the next test, and no job may stay held.
        SetNextSurfaceParseJobThrowsForTesting(false);
        SetSurfaceParseJobsHeldForTesting(false);
        ClipStore::Instance().ClearForTest();
        HeldAssetImportFixture::TearDown();
    }

    ECS::EntityHandle Spawn(ECS::World& world, const GUID& modelGuid, const GUID& materialGuid = GUID::Null())
    {
        Components::MeshRenderer meshRenderer{};
        meshRenderer.modelAssetGuid.Set(modelGuid);
        if (!materialGuid.IsNull())
            meshRenderer.materialAssetGuid.Set(materialGuid);
        return world.Create<Components::MeshRenderer>(meshRenderer).GetHandle();
    }

    static uint64 MeshHandle(ECS::World& world, ECS::EntityHandle entity)
    {
        const auto* meshRenderer = world.GetComponent<Components::MeshRenderer>(entity);
        return meshRenderer ? meshRenderer->meshGpuHandleId : 0;
    }

    static SceneResolveService& EngineResolves()
    {
        return EngineCore::GetInstance().GetRenderingLoop()->GetSceneResolveService();
    }

    // Ticks the engine's tracker at `now` and gives the seconds that its scene.resolve row still needs.
    static double ResolveSecondsAt(std::chrono::steady_clock::time_point now)
    {
        SceneLoadTracker& tracker = EngineCore::GetInstance().GetSceneLoadTracker();
        SceneLoadTrackerTestAccess::Tick(tracker, now);
        for (const SceneLoadTracker::CategoryStatus& row : tracker.GetStatus().Categories)
            if (row.Id == "scene.resolve")
                return row.SecondsRemaining;
        ADD_FAILURE() << "the engine's resolve service reports no scene.resolve row";
        return 0.0;
    }

    void SpawnHeld(ECS::World& world, const GUID& modelGuid, std::size_t count)
    {
        for (std::size_t i = 0; i < count; ++i)
            Spawn(world, modelGuid);
        EngineResolves().EnqueueWorld(world, &*m_Services);
    }

    // Spawns an entity of `modelGuid`, resolves it as a scene batch and checks it was bound.
    void SpawnAndResolve(ECS::World& world, const GUID& modelGuid)
    {
        const ECS::EntityHandle prop = Spawn(world, modelGuid);
        const SceneResolveBatch batch = EngineResolves().EnqueueWorld(world, &*m_Services);
        m_Gate.Release();
        EXPECT_TRUE(StepFramesUntil([&] { return EngineResolves().IsBatchComplete(batch); }));
        EXPECT_NE(MeshHandle(world, prop), 0u) << "the model was not bound";
    }

    // The texture slot names of the registered material derived from the model's first material.
    std::vector<std::string> DerivedMaterialSlotNames(const GUID& modelGuid)
    {
        const GUID materialGuid = ModelMaterialBridge::DeriveMaterialGuid(modelGuid, 0);
        const Material* material = m_Services->Materials().Registry().Find(materialGuid);
        std::vector<std::string> names;
        if (material)
            for (std::string_view name : material->GetTextureSlotNames())
                names.emplace_back(name);
        return names;
    }

    // Gives the material system a build context whose project shader root is `projectRoot`.
    void UseProjectShaders(const std::filesystem::path& projectRoot)
    {
        Rendering::MaterialBuildContext context{};
        context.AdapterShaderDir = TestPaths::StagedRenderingShadersDir();
        context.CacheRoot = m_Root / "ShaderCache";
        context.IncludeDirs = {context.AdapterShaderDir};
        context.ProjectRoots = {projectRoot};
        m_Services->Materials().SetMaterialBuildContext(context);
    }
};

constexpr std::size_t kBusyBatchEntities = 5000;

// The held triangle with one material, which the model bridge gives the standard surface.
constexpr const char* kHeldMaterialTriangleGltf =
    R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0,"name":"Tri"}],)"
    R"("materials":[{"name":"Plain"}],)"
    R"("meshes":[{"name":"Tri","primitives":[{"attributes":{"POSITION":0},"indices":1,"material":0}]}],)"
    R"("accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]},)"
    R"({"bufferView":1,"componentType":5123,"count":3,"type":"SCALAR"}],)"
    R"("bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36},{"buffer":0,"byteOffset":36,"byteLength":6}],)"
    R"("buffers":[{"byteLength":44,"uri":"data:application/octet-stream;base64,)"
    R"(AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAABAAIAAAA="}]})";

// Writes the project surface that stands in for the standard one and announces the edit.
void WriteStandardSurface(const std::filesystem::path& projectRoot, const char* declarations)
{
    std::filesystem::create_directories(projectRoot / "Surfaces");
    std::ofstream(projectRoot / "Surfaces" / "standard_pbr.glsl", std::ios::binary | std::ios::trunc)
        << declarations << "SurfaceOutput EvaluateSurface(SurfaceInput sIn) { return DefaultSurfaceOutput(); }\n";
    Rendering::NotifyShaderSourcesChanged();
}

} // namespace

// The engine's service holding a scene of thousands of entities whose model is
// still loading never sets the editor's flag, so a spawn made meanwhile reaches
// its queue; once the model lands the scene and the spawn bind over later frames
// and no frame waits.
TEST_F(SceneResolveServiceTest, ASpawnWhileTheServiceIsBusyReachesItsQueue)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/false);
    ASSERT_FALSE(modelGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    StepFrame();
    std::vector<ECS::EntityHandle> scene;
    for (std::size_t i = 0; i < kBusyBatchEntities; ++i)
        scene.push_back(Spawn(*world, modelGuid));
    const SceneResolveBatch batch = EngineResolves().EnqueueWorld(*world, &*m_Services);
    EXPECT_TRUE(FrameReturnsWhileImportsAreHeld());
    ASSERT_FALSE(EngineResolves().IsBatchComplete(batch)) << "the scene's model is still held at its import";
    EXPECT_FALSE(IsSceneBuildPumpActive()) << "the engine's service set the editor's scene-build flag";

    const ECS::EntityHandle spawn = Spawn(*world, modelGuid);
    EXPECT_TRUE(FrameReturnsWhileImportsAreHeld());
    EXPECT_TRUE(EngineResolves().IsResolving(*world, spawn)) << "the spawn made while the service was busy was dropped";
    EXPECT_EQ(EngineResolves().Counts().HeldEntities, kBusyBatchEntities + 1);

    m_Gate.Release();
    int frames = 0;
    EXPECT_TRUE(StepFramesUntil([&] {
        if (MeshHandle(*world, spawn) != 0 && EngineResolves().IsBatchComplete(batch))
            return true;
        ++frames;
        return false;
    }));
    const SceneResolveBatchProgress progress = EngineResolves().BatchProgress(batch);
    EXPECT_NE(MeshHandle(*world, spawn), 0u) << "the spawn made while the service was busy never bound";
    EXPECT_TRUE(progress.Complete) << progress.Done << " of " << progress.Total << " done";
    EXPECT_NE(MeshHandle(*world, scene.back()), 0u);
    EXPECT_EQ(EngineResolves().Counts().ResolvedEntities, kBusyBatchEntities + 1);
    Logger::Log::Info("[SceneResolveService] {} entities of one landed model bound over {} frame(s) of {} us each",
                      kBusyBatchEntities + 1, frames, RenderingLoop::kResolveFrameSlice.count());
}

// Only the editor's scene-open build sets IsSceneBuildPumpActive: the engine's
// service holding entities whose model is still loading leaves it clear.
TEST_F(SceneResolveServiceTest, TheEngineServiceNeverSetsTheSceneBuildFlag)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/false);
    ASSERT_FALSE(modelGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    const ECS::EntityHandle held = Spawn(*world, modelGuid);
    StepFrame();
    ASSERT_TRUE(EngineResolves().IsResolving(*world, held)) << "the service holds the entity while its model loads";
    EXPECT_FALSE(IsSceneBuildPumpActive());

    ECS::World opened;
    Spawn(opened, modelGuid);
    SceneBuildPump build;
    build.Begin(opened, *m_Services);
    EXPECT_TRUE(IsSceneBuildPumpActive()) << "the editor's build is the flag's setter";
    build.Reset();
    EXPECT_FALSE(IsSceneBuildPumpActive());
    EXPECT_TRUE(EngineResolves().IsResolving(*world, held)) << "the build's reset touched the engine's service";
}

// The Player's startup: the freshly loaded scene goes to the engine's service as
// one batch; the first frame returns with the models still loading; the batch
// completes on a later frame with every entity bound and its standalone material
// registered, and by then each skinned entity carries the SkeletonRef and
// AnimatorRef an autoplay animator start needs.
TEST_F(SceneResolveServiceTest, ThePlayersStartupSceneResolvesWithoutBlockingTheFirstFrame)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/false, /*skinned=*/true);
    const GUID materialGuid = RegisterHeldMaterial(/*fails=*/false);
    ASSERT_FALSE(modelGuid.IsNull() || materialGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    const ECS::EntityHandle prop = Spawn(*world, modelGuid, materialGuid);
    const ECS::EntityHandle character = Spawn(*world, modelGuid);
    world->AddComponentImmediate(character, Components::SkinnedMeshRenderer{});
    const SceneResolveBatch startup = EngineResolves().EnqueueWorld(*world, &*m_Services);

    EXPECT_TRUE(FrameReturnsWhileImportsAreHeld()) << "the first frame waited for the startup scene";
    EXPECT_FALSE(EngineResolves().IsBatchComplete(startup));
    EXPECT_EQ(world->GetComponent<Components::SkeletonRef>(character), nullptr)
        << "the binder bound a skinned entity still waiting for its model";

    m_Gate.Release();
    ASSERT_TRUE(StepFramesUntil([&] { return EngineResolves().IsBatchComplete(startup); }))
        << "the startup batch never completed";
    EXPECT_NE(MeshHandle(*world, prop), 0u);
    EXPECT_NE(MeshHandle(*world, character), 0u);
    EXPECT_NE(m_Services->Materials().Registry().Find(materialGuid), nullptr)
        << "the startup scene's standalone material was not registered";
    const auto* skeleton = world->GetComponent<Components::SkeletonRef>(character);
    ASSERT_NE(skeleton, nullptr) << "the skinned entity was not bound when the batch completed";
    EXPECT_NE(skeleton->runtimeId, 0u);
    EXPECT_NE(world->GetComponent<Components::AnimatorRef>(character), nullptr);
    const SceneResolveCounts counts = EngineResolves().Counts();
    EXPECT_EQ(counts.ResolvedEntities, 2u);
    EXPECT_EQ(counts.MissedEntities, 0u);
    EXPECT_EQ(counts.RegisteredMaterials, 1u);
    EXPECT_EQ(counts.HeldEntities, 0u);
}

// A loaded model can still be waiting for its turn in the scene batch. No second Play is sent after binding.
TEST_F(SceneResolveServiceTest, ACharacterKeepsItsPlayCommandUntilTheSceneBindsIt)
{
    const GUID model = RegisterHeldModel(/*fails=*/false, /*skinned=*/true);
    ASSERT_FALSE(model.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    SpawnAndResolve(*world, model);
    auto& assets = EngineCore::GetInstance().GetAssetManager();
    ASSERT_TRUE(assets.IsAssetLoaded(model));

    const GUID motion = GUID::Generate();
    auto clip = MakeShared<AnimationClip>(motion, m_Root / "motion.anim");
    clip->SetChannelsAndDurationForTest({}, 2.0f);
    const uint32 index = ClipStore::Instance().RegisterRuntimeClip(motion, clip);
    ASSERT_NE(index, 0u);

    const auto character = Spawn(*world, model);
    world->AddComponentImmediate(character, Components::SkinnedMeshRenderer{});
    Components::Animator play{};
    play.autoPlayOnEnterPlayMode = false;
    play.PlayState(motion);
    world->AddComponentImmediate(character, play);
    auto& resolves = EngineResolves();
    const auto batch = resolves.EnqueueWorld(*world, &*m_Services);
    ASSERT_TRUE(resolves.IsResolving(*world, character));
    SkeletonResolveState binder;
    BindChangedSkinnedMeshAnimation(*world, binder, resolves, assets);
    ASSERT_EQ(world->GetComponent<Components::AnimatorRef>(character), nullptr);
    ProcessClipAnimatorCommands(*world, assets);
    EXPECT_EQ(world->GetComponent<Components::Animator>(character)->pendingCommand,
              Components::AnimatorPlaybackCommand::Play);

    resolves.Step(*world, &*m_Services, std::chrono::milliseconds(1));
    ASSERT_TRUE(resolves.IsBatchComplete(batch));
    BindChangedSkinnedMeshAnimation(*world, binder, resolves, assets);
    ProcessClipAnimatorCommands(*world, assets);
    const auto* receiver = world->GetComponent<Components::AnimatorRef>(character);
    ASSERT_NE(receiver, nullptr);
    EXPECT_EQ(receiver->ClipIndex, index);
    EXPECT_EQ(world->GetComponent<Components::Animator>(character)->pendingCommand,
              Components::AnimatorPlaybackCommand::None);
}

// The body is bound, and its armor waits for a later slice of the batch: they begin together, also when the armor has
// an Animator of its own with nothing to play.
TEST_F(SceneResolveServiceTest, AStartWaitsUntilEveryModelOfTheCharacterIsBound)
{
    const GUID model = RegisterHeldModel(/*fails=*/false, /*skinned=*/true);
    ASSERT_FALSE(model.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    SpawnAndResolve(*world, model);
    auto& assets = EngineCore::GetInstance().GetAssetManager();
    auto& resolves = EngineResolves();
    const GUID motion = GUID::Generate();
    auto clip = MakeShared<AnimationClip>(motion, m_Root / "motion.anim");
    clip->SetChannelsAndDurationForTest({}, 2.0f);
    const uint32 index = ClipStore::Instance().RegisterRuntimeClip(motion, clip);
    SkeletonResolveState binder;
    const auto spawnSkinned = [&]
    {
        const auto part = Spawn(*world, model);
        world->AddComponentImmediate(part, Components::SkinnedMeshRenderer{});
        return part;
    };
    const auto bind = [&](SceneResolveBatch batch)
    {
        resolves.Step(*world, &*m_Services, std::chrono::milliseconds(1));
        EXPECT_TRUE(resolves.IsBatchComplete(batch));
        BindChangedSkinnedMeshAnimation(*world, binder, resolves, assets);
    };

    for (const bool armorHasAnAnimator : {false, true})
    {
        SCOPED_TRACE(armorHasAnAnimator ? "the armor has an Animator" : "the armor has no Animator");
        const auto body = spawnSkinned();
        bind(resolves.EnqueueWorld(*world, &*m_Services));
        ASSERT_NE(world->GetComponent<Components::SkeletonRef>(body), nullptr);
        Components::Animator animator{};
        animator.SelectClip(motion);
        world->AddComponentImmediate(body, animator);
        const auto armor = spawnSkinned();
        world->AddComponentImmediate(armor, Components::Parent{body});
        if (armorHasAnAnimator)
            world->AddComponentImmediate(armor, Components::Animator{});
        const auto batch = resolves.EnqueueWorld(*world, &*m_Services);
        ASSERT_TRUE(resolves.IsResolving(*world, armor));

        BootstrapSceneAnimators(*world, assets);
        EXPECT_EQ(world->GetComponent<Components::AnimatorRef>(body)->ClipIndex, 0u) << "the start";
        ProcessClipAnimatorCommands(*world, assets);
        EXPECT_EQ(world->GetComponent<Components::AnimatorRef>(body)->ClipIndex, 0u) << "the next try";

        bind(batch);
        ProcessClipAnimatorCommands(*world, assets);
        EXPECT_EQ(world->GetComponent<Components::AnimatorRef>(body)->ClipIndex, index);
        ASSERT_NE(world->GetComponent<Components::AnimatorRef>(armor), nullptr);
        EXPECT_EQ(world->GetComponent<Components::AnimatorRef>(armor)->ClipIndex, index);
    }
}

// The model's load hashes its meshes on its worker, so the resolve registers them on the main thread
// without a hash of its own, and each registered submesh keeps the hash of its mesh.
TEST_F(SceneResolveServiceTest, TheResolveRegistersAModelWithTheMeshHashesItsLoadMade)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/false);
    ASSERT_FALSE(modelGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    const ECS::EntityHandle prop = Spawn(*world, modelGuid);
    const SceneResolveBatch startup = EngineResolves().EnqueueWorld(*world, &*m_Services);
    const Rendering::MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const uint64 hashesBefore = meshes.GetComputedContentHashCountForTest();

    m_Gate.Release();
    ASSERT_TRUE(StepFramesUntil([&] { return EngineResolves().IsBatchComplete(startup); }))
        << "the startup batch never completed";
    ASSERT_NE(MeshHandle(*world, prop), 0u);
    EXPECT_EQ(meshes.GetComputedContentHashCountForTest(), hashesBefore)
        << "the main thread hashed a mesh that its load hashed";

    const SharedPtr<Asset> asset = EngineCore::GetInstance().GetAssetManager().GetAsset(modelGuid);
    const auto* model = dynamic_cast<const ModelAsset*>(asset.get());
    ASSERT_NE(model, nullptr);
    ASSERT_GT(model->GetMeshCount(), 0u);
    for (uint32 i = 0; i < model->GetMeshCount(); ++i)
    {
        const Rendering::MeshGPUEntry* entry = meshes.FindByKey(Rendering::MeshGPUKey{modelGuid, i});
        ASSERT_NE(entry, nullptr) << "submesh " << i;
        EXPECT_EQ(entry->contentHash, ComputeMeshContentHash(model->GetMesh(i))) << "submesh " << i;
    }
}

// A standalone material that fails to load is a miss the batch counts as done:
// the batch completes, the miss is counted, and nothing waits for it.
TEST_F(SceneResolveServiceTest, AMissingMaterialCompletesTheBatchAsAMiss)
{
    const GUID materialGuid = RegisterHeldMaterial(/*fails=*/true);
    ASSERT_FALSE(materialGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    Components::MeshRenderer meshRenderer{};
    meshRenderer.materialAssetGuid.Set(materialGuid);
    world->Create<Components::MeshRenderer>(meshRenderer);
    const SceneResolveBatch batch = EngineResolves().EnqueueWorld(*world, &*m_Services);
    EXPECT_TRUE(FrameReturnsWhileImportsAreHeld());
    m_Gate.Release();
    ASSERT_TRUE(StepFramesUntil([&] { return EngineResolves().IsBatchComplete(batch); }));
    EXPECT_EQ(EngineResolves().Counts().MissedMaterials, 1u);
    EXPECT_EQ(EngineResolves().Counts().PendingMaterials, 0u);
}

// A held entity destroyed while its model is still loading is dropped from the
// queue by the next step, not when the model lands, and its batch counts it
// done; the entity held beside it still binds.
TEST_F(SceneResolveServiceTest, AnEntityDestroyedWhileQueuedIsDropped)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/false);
    ASSERT_FALSE(modelGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    const ECS::EntityHandle destroyed = Spawn(*world, modelGuid);
    const ECS::EntityHandle kept = Spawn(*world, modelGuid);
    const SceneResolveBatch batch = EngineResolves().EnqueueWorld(*world, &*m_Services);
    EXPECT_TRUE(FrameReturnsWhileImportsAreHeld());
    ASSERT_EQ(EngineResolves().Counts().HeldEntities, 2u);

    world->DestroyEntityImmediate(destroyed);
    EXPECT_TRUE(FrameReturnsWhileImportsAreHeld());
    EXPECT_FALSE(EngineResolves().IsResolving(*world, destroyed));
    EXPECT_EQ(EngineResolves().Counts().HeldEntities, 1u) << "the destroyed entity stayed queued";
    const SceneResolveBatchProgress progress = EngineResolves().BatchProgress(batch);
    EXPECT_EQ(progress.Done, 1u) << "the batch did not count the destroyed entity done";
    EXPECT_FALSE(progress.Complete);

    m_Gate.Release();
    ASSERT_TRUE(StepFramesUntil([&] { return EngineResolves().IsBatchComplete(batch); }));
    EXPECT_NE(MeshHandle(*world, kept), 0u);
    EXPECT_EQ(EngineResolves().Counts().ResolvedEntities, 1u);
    EXPECT_EQ(EngineResolves().Counts().MissedEntities, 0u);
}

// The world cleared under the service (a synchronous scene switch) drops its
// queue and batches: no handle from the old world binds, or aliases an entity
// created after the clear, when the model lands.
TEST_F(SceneResolveServiceTest, TheQueueIsDroppedWhenTheWorldIsCleared)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/false);
    ASSERT_FALSE(modelGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    const ECS::EntityHandle old = Spawn(*world, modelGuid);
    const SceneResolveBatch batch = EngineResolves().EnqueueWorld(*world, &*m_Services);
    EXPECT_TRUE(FrameReturnsWhileImportsAreHeld());
    ASSERT_TRUE(EngineResolves().IsResolving(*world, old));

    world->Clear();
    // Created after the clear: it may take the old entity's slot and version.
    const ECS::EntityHandle created = world->Create<Components::MeshRenderer>(Components::MeshRenderer{}).GetHandle();
    EXPECT_TRUE(FrameReturnsWhileImportsAreHeld());
    EXPECT_EQ(EngineResolves().Counts().HeldEntities, 0u) << "the queue outlived the world's clear";
    EXPECT_FALSE(EngineResolves().IsResolving(*world, created));
    EXPECT_TRUE(EngineResolves().IsBatchComplete(batch)) << "a batch of the cleared world never completes";

    m_Gate.Release();
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ASSERT_TRUE(StepFramesUntil([&] { return assets.GetAsset(modelGuid) != nullptr; })) << "the model never landed";
    for (int frame = 0; frame < 3; ++frame)
        StepFrame();
    const auto* meshRenderer = world->GetComponent<Components::MeshRenderer>(created);
    ASSERT_NE(meshRenderer, nullptr);
    EXPECT_TRUE(meshRenderer->modelAssetGuid.IsNull()) << "an old world's work was applied to a new entity";
    EXPECT_EQ(meshRenderer->meshGpuHandleId, 0u);
    EXPECT_EQ(EngineResolves().Counts().ResolvedEntities, 0u);
}

// The estimate of the scene.resolve gate counts what is still to do: 256 entities cost as much as one model.
TEST_F(SceneResolveServiceTest, TheLoadEstimateCountsTheModelsAndTheEntitiesThatWait)
{
    const GUID first = RegisterHeldModel(/*fails=*/false);
    const GUID second = RegisterHeldModel(/*fails=*/false, /*skinned=*/false, "hold_second.gltf");
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();

    SpawnHeld(*world, first, 256);
    const double twoUnits = ResolveSecondsAt(start);
    EXPECT_GT(twoUnits, 0.0);
    EXPECT_LT(twoUnits, 0.1) << "one model and 256 entities, not the 1 s of a gate that gives no units";
    SpawnHeld(*world, second, 256);
    EXPECT_NEAR(ResolveSecondsAt(start) / twoUnits, 2.0, 1e-9) << "2 models and 512 entities";
    SpawnHeld(*world, second, 256);
    EXPECT_NEAR(ResolveSecondsAt(start) / twoUnits, 2.5, 1e-9) << "2 models and 768 entities";
}

TEST_F(SceneResolveServiceTest, TheWorkThatAClearedWorldDropsIsNotTakenAsDone)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/false);
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    SpawnHeld(*world, modelGuid, 20 * 256);
    const double before = ResolveSecondsAt(start);

    world->Clear();
    SpawnHeld(*world, modelGuid, 256);
    ASSERT_EQ(EngineResolves().Counts().HeldEntities, 256u);
    EXPECT_NEAR(ResolveSecondsAt(start + std::chrono::seconds(1)) / before, 2.0 / 21.0, 1e-9)
        << "nothing was done, so the time that a unit takes is the one from before";
}

// The registration the service keeps for spawns of a model follows its asset: a
// reload drops it and the next spawn registers the model again (in its spawn
// frame, the model still resident); an unload makes it stale and the next spawn
// loads the model again and binds to live mesh handles, never the old ones.
TEST_F(SceneResolveServiceTest, AKeptModelIsEvictedWhenItIsReloadedOrUnloaded)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/false);
    ASSERT_FALSE(modelGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    m_Gate.Release();
    const ECS::EntityHandle first = Spawn(*world, modelGuid);
    ASSERT_TRUE(StepFramesUntil([&] { return MeshHandle(*world, first) != 0; })) << "the model never landed";
    ASSERT_EQ(EngineResolves().Counts().RegisteredModels, 1u);
    ASSERT_EQ(EngineResolves().Counts().KeptModels, 1u);

    const ECS::EntityHandle cached = Spawn(*world, modelGuid);
    StepFrame();
    EXPECT_NE(MeshHandle(*world, cached), 0u) << "a spawn of a kept model did not bind in its spawn frame";
    EXPECT_EQ(EngineResolves().Counts().RegisteredModels, 1u) << "a kept model was registered again";

    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    AssetMetadata metadata{};
    ASSERT_TRUE(Registry().TryGetAssetMetadata(modelGuid, metadata));
    assets.GetEventDispatcher().DispatchEvent(
        AssetEvents::AssetReloaded(modelGuid, AssetType::Model, metadata.Path));
    StepFrame();
    EXPECT_EQ(EngineResolves().Counts().KeptModels, 0u) << "the reload did not evict the kept registration";
    const ECS::EntityHandle afterReload = Spawn(*world, modelGuid);
    StepFrame();
    EXPECT_NE(MeshHandle(*world, afterReload), 0u) << "a spawn of the reloaded, resident model waited a frame";
    EXPECT_EQ(EngineResolves().Counts().RegisteredModels, 2u) << "the reloaded model was not registered again";

    // The unload raises AssetUnloaded on this thread, so the next frame evicts the kept registration
    // before the spawn resolves. Another owner still holds the old asset: the spawn loads the model
    // again and binds a new registration, not the released mesh handles.
    SharedPtr<Asset> heldByAnotherOwner = assets.GetAsset(modelGuid);
    ASSERT_NE(heldByAnotherOwner, nullptr);
    assets.UnloadAsset(modelGuid);
    ASSERT_EQ(assets.GetAsset(modelGuid), nullptr) << "the model was not unloaded";
    const ECS::EntityHandle afterUnload = Spawn(*world, modelGuid);
    EXPECT_TRUE(StepFramesUntil([&] { return MeshHandle(*world, afterUnload) != 0; }));
    heldByAnotherOwner.reset();
    for (int frame = 0; frame < 3; ++frame)
        StepFrame();
    const uint64 handle = MeshHandle(*world, afterUnload);
    ASSERT_NE(handle, 0u) << "the spawn after the unload never bound";
    EXPECT_EQ(EngineResolves().Counts().RegisteredModels, 3u)
        << "the spawn after the unload was bound from the registration made before it";
    EXPECT_NE(m_Services->GetMeshGPURegistry().Find(static_cast<Rendering::MeshGPUHandle>(handle)), nullptr)
        << "the spawn after the unload was bound to a released mesh handle";
}

// A spawn enqueued in the frame of an unload, before the next frame evicts the kept registration (a
// scene loaded after the unload), finds that registration stale: it loads the model again and never
// binds the mesh handles that the next frame releases.
TEST_F(SceneResolveServiceTest, ASpawnEnqueuedInTheFrameOfAnUnloadLoadsTheModelAgain)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/false);
    ASSERT_FALSE(modelGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    m_Gate.Release();
    const ECS::EntityHandle first = Spawn(*world, modelGuid);
    ASSERT_TRUE(StepFramesUntil([&] { return MeshHandle(*world, first) != 0; })) << "the model never landed";
    StepFrame(); // No spawn checks the kept registration in this step: the next enqueue checks it again.
    ASSERT_EQ(EngineResolves().Counts().KeptModels, 1u);

    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    SharedPtr<Asset> heldByAnotherOwner = assets.GetAsset(modelGuid);
    ASSERT_NE(heldByAnotherOwner, nullptr);
    assets.UnloadAsset(modelGuid);
    const ECS::EntityHandle afterUnload = Spawn(*world, modelGuid);
    const uint64 boundAtEnqueue = EngineResolves().Counts().BoundAtEnqueue;
    EngineResolves().Enqueue(*world, &*m_Services, afterUnload);
    EXPECT_EQ(EngineResolves().Counts().BoundAtEnqueue, boundAtEnqueue) << "the spawn bound the stale registration";
    EXPECT_EQ(MeshHandle(*world, afterUnload), 0u);
    EXPECT_EQ(EngineResolves().Counts().KeptModels, 0u) << "the stale registration was kept";

    heldByAnotherOwner.reset();
    EXPECT_TRUE(StepFramesUntil([&] { return MeshHandle(*world, afterUnload) != 0; }))
        << "the spawn after the unload never bound";
    EXPECT_EQ(EngineResolves().Counts().RegisteredModels, 2u) << "the model was not registered again";
}

// An unloaded model's meshes and an unloaded texture leave the graphics card at the next frame.
TEST_F(SceneResolveServiceTest, AnUnloadedModelAndTextureLeaveTheGraphicsCard)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/false);
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    m_Gate.Release();
    const ECS::EntityHandle prop = Spawn(*world, modelGuid);
    ASSERT_TRUE(StepFramesUntil([&] { return MeshHandle(*world, prop) != 0; })) << "the model never landed";
    const auto meshHandle = static_cast<Rendering::MeshGPUHandle>(MeshHandle(*world, prop));
    ASSERT_NE(m_Services->GetMeshGPURegistry().Find(meshHandle), nullptr);

    const std::filesystem::path texturePath = m_Root / "Assets" / "unload_probe.png";
    const std::vector<uint8_t> rgba(4 * 4 * 4, 200);
    ASSERT_TRUE(Image::WritePngFile(texturePath, rgba, 4, 4));
    ASSERT_TRUE(Registry().RegisterAsset(texturePath));
    const GUID textureGuid = Registry().GetAssetGUID(texturePath);
    // A texture on the card gives a valid handle at once. An evicted one gives an invalid handle and is scheduled again.
    auto& textures = m_Services->Textures();
    ASSERT_TRUE(StepFramesUntil([&] { return textures.GetOrUpload(textureGuid).IsValid(); }))
        << "the texture never reached the card";

    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ASSERT_TRUE(assets.IsAssetLoaded(textureGuid));
    assets.UnloadAsset(modelGuid);
    assets.UnloadAsset(textureGuid);
    StepFrame();

    EXPECT_TRUE(m_Services->GetMeshGPURegistry().GetModelHandles(modelGuid).empty())
        << "the unloaded model's meshes stayed on the card";
    EXPECT_EQ(m_Services->GetMeshGPURegistry().Find(meshHandle), nullptr);
    EXPECT_FALSE(textures.GetOrUpload(textureGuid).IsValid()) << "the unloaded texture stayed on the card";
}

// A material asset that leaves memory is unregistered at the next frame, and the resolve registers it
// again for the entity that still draws it. Converted materials of a model that left go with the model.
TEST_F(SceneResolveServiceTest, AMaterialThatLeftMemoryIsUnregisteredAndComesBackForItsEntity)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/false);
    const GUID materialGuid = RegisterFile("leaves.material", R"({"schemaVersion": 3, "materialName": "Leaves", )"
                                                              R"("lightingModel": "StandardPBR"})");
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    m_Gate.Release();
    const ECS::EntityHandle prop = Spawn(*world, modelGuid);
    Components::MeshRenderer drawsMaterial{};
    drawsMaterial.materialAssetGuid.Set(materialGuid);
    world->Create<Components::MeshRenderer>(drawsMaterial);
    MaterialRegistry& materials = m_Services->Materials().Registry();
    const GUID convertedGuid = ModelMaterialBridge::DeriveMaterialGuid(modelGuid, 0);
    ASSERT_TRUE(StepFramesUntil([&] { return MeshHandle(*world, prop) != 0 && materials.Find(materialGuid); }));
    ASSERT_NE(materials.Find(convertedGuid), nullptr) << "the model registered no converted material";
    // Only this material leaves while the count is read; the model's materials stay registered.
    const uint64 registeredBefore = EngineResolves().Counts().RegisteredMaterials;
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    assets.UnloadAsset(materialGuid);
    StepFrame();
    EXPECT_TRUE(StepFramesUntil([&] { return materials.Find(materialGuid) != nullptr; }))
        << "the material that an entity draws did not come back";
    EXPECT_EQ(EngineResolves().Counts().RegisteredMaterials, registeredBefore + 1)
        << "the material did not come back through the resolve, which the scene.resolve gate waits for";
    EXPECT_TRUE(assets.IsAssetLoaded(materialGuid)) << "the material was registered again without its asset";

    assets.UnloadAsset(modelGuid);
    StepFrame();
    EXPECT_EQ(materials.Find(convertedGuid), nullptr) << "the converted material stayed after its model left";
}

// A material that left memory and loaded again before the frame's drain keeps its registration.
TEST_F(SceneResolveServiceTest, AMaterialLoadedAgainBeforeTheDrainStaysRegistered)
{
    const GUID materialGuid = RegisterFile("returns.material", R"({"schemaVersion": 3, "materialName": "Returns", )"
                                                               R"("lightingModel": "StandardPBR"})");
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    m_Gate.Release();
    Components::MeshRenderer drawsMaterial{};
    drawsMaterial.materialAssetGuid.Set(materialGuid);
    world->Create<Components::MeshRenderer>(drawsMaterial);
    MaterialRegistry& materials = m_Services->Materials().Registry();
    ASSERT_TRUE(StepFramesUntil([&] { return materials.Find(materialGuid) != nullptr; }));
    const uint64_t generation = materials.GetRegistrationGeneration(materialGuid);

    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    assets.UnloadAsset(materialGuid);
    ASSERT_NE(assets.LoadAssetAsync(materialGuid).get(), nullptr);
    StepFrame();
    EXPECT_EQ(materials.GetRegistrationGeneration(materialGuid), generation)
        << "the drain unregistered a material whose asset was loaded again";
}

// A material that left memory and that no entity draws stays out of memory.
TEST_F(SceneResolveServiceTest, AMaterialThatNobodyDrawsIsNotLoadedAgain)
{
    const GUID materialGuid = RegisterFile("unused.material", R"({"schemaVersion": 3, "materialName": "Unused", )"
                                                              R"("lightingModel": "StandardPBR"})");
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    m_Gate.Release();
    Components::MeshRenderer drawsMaterial{};
    drawsMaterial.materialAssetGuid.Set(materialGuid);
    const ECS::EntityHandle entity = world->Create<Components::MeshRenderer>(drawsMaterial).GetHandle();
    MaterialRegistry& materials = m_Services->Materials().Registry();
    ASSERT_TRUE(StepFramesUntil([&] { return materials.Find(materialGuid) != nullptr; }));

    world->DestroyEntityImmediate(entity);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    assets.UnloadAsset(materialGuid);
    for (int frame = 0; frame < 8; ++frame)
        StepFrame();
    EXPECT_EQ(materials.Find(materialGuid), nullptr) << "a material that nobody draws was registered again";
    EXPECT_FALSE(assets.IsAssetLoaded(materialGuid)) << "a material that nobody draws was loaded again";
}

// A level's material, its texture and a model leave in one frame: the material leaves first, so the eviction of
// its texture loads nothing again, and nothing warns.
TEST_F(SceneResolveServiceTest, AMaterialItsTextureAndAModelThatLeaveInOneFrameLoadNothingAgain)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/false);
    const std::filesystem::path texturePath = m_Root / "Assets" / "level_albedo.png";
    const std::vector<uint8_t> rgba(4 * 4 * 4, 120);
    ASSERT_TRUE(Image::WritePngFile(texturePath, rgba, 4, 4));
    ASSERT_TRUE(Registry().RegisterAsset(texturePath));
    const GUID textureGuid = Registry().GetAssetGUID(texturePath);
    const std::string document = R"({"schemaVersion": 3, "materialName": "Level", "lightingModel": "StandardPBR", )"
                                 R"("textures": {"albedoMap": ")" +
                                 textureGuid.ToString() + R"("}})";
    const GUID materialGuid = RegisterFile("level.material", document.c_str());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    m_Gate.Release();
    const ECS::EntityHandle prop = Spawn(*world, modelGuid);
    Components::MeshRenderer drawsMaterial{};
    drawsMaterial.materialAssetGuid.Set(materialGuid);
    const ECS::EntityHandle drawer = world->Create<Components::MeshRenderer>(drawsMaterial).GetHandle();
    MaterialRegistry& materials = m_Services->Materials().Registry();
    auto& textures = m_Services->Textures();
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ASSERT_TRUE(StepFramesUntil(
        [&]
        {
            return MeshHandle(*world, prop) != 0 && materials.Find(materialGuid) != nullptr &&
                   assets.IsAssetLoaded(textureGuid) && textures.PendingMaterialTextureBindCount() == 0 &&
                   assets.GetInFlightLoadCount() == 0;
        }))
        << "the level never settled";
    ASSERT_EQ(textures.CountMaterialsReferencingTextureForTesting(textureGuid), 1u) << "the material binds no texture";
    const GUID convertedGuid = ModelMaterialBridge::DeriveMaterialGuid(modelGuid, 0);
    ASSERT_NE(materials.Find(convertedGuid), nullptr) << "the model registered no converted material";

    world->DestroyEntityImmediate(prop);
    world->DestroyEntityImmediate(drawer);
    std::vector<std::string> log;
    TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);
    assets.UnloadAsset(textureGuid);
    assets.UnloadAsset(modelGuid);
    assets.UnloadAsset(materialGuid);
    StepFrame();
    EXPECT_EQ(assets.GetInFlightLoadCount(), 0u) << "the frame that the level left started a load again";
    for (int frame = 0; frame < 8; ++frame)
        StepFrame();
    EXPECT_FALSE(assets.IsAssetLoaded(textureGuid)) << "the evicted texture was loaded again";
    EXPECT_EQ(materials.Find(materialGuid), nullptr);
    EXPECT_EQ(materials.Find(convertedGuid), nullptr);
    EXPECT_TRUE(m_Services->GetMeshGPURegistry().GetModelHandles(modelGuid).empty());
    EXPECT_EQ(textures.CountMaterialsReferencingTextureForTesting(textureGuid), 0u);
    EXPECT_EQ(textures.PendingMaterialTextureBindCount(), 0u);
    Logger::Log::Flush();
    // This workspace holds no shader folder, which each frame reports.
    std::erase_if(log, [](const std::string& line)
                  { return line.starts_with("MaterialBuildContext: adapter shaders not found"); });
    EXPECT_TRUE(log.empty()) << log.front();
}

// A job parses a landed model's surfaces, so the resolve registers its materials on the main thread
// without reading a shader file; after an announced edit the next model's job parses the new slots.
TEST_F(SceneResolveServiceTest, TheResolveRegistersAModelsMaterialsWithSurfacesAJobParsed)
{
    const std::filesystem::path projectRoot = m_Root / "ProjectShaders";
    WriteStandardSurface(projectRoot, "// @texture flowMask linear\n");
    UseProjectShaders(projectRoot);
    ASSERT_FALSE(RegisterHeldModel(/*fails=*/false).IsNull());
    const GUID first = RegisterFile("first_material.gltf", kHeldMaterialTriangleGltf);
    const GUID second = RegisterFile("second_material.gltf", kHeldMaterialTriangleGltf);
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);

    const uint64_t readsBefore = Rendering::ShaderSourceCache::FileReadsOnThisThreadForTest();
    SpawnAndResolve(*world, first);
    EXPECT_EQ(Rendering::ShaderSourceCache::FileReadsOnThisThreadForTest(), readsBefore)
        << "the main thread read a surface to register the model's material";
    EXPECT_EQ(DerivedMaterialSlotNames(first), std::vector<std::string>{"flowMask"});

    // The publish of a compiled pipeline resolves the surface's property table on the main thread. After the
    // edit below that is a read, so the first model's compile ends first.
    const GUID firstMaterial = ModelMaterialBridge::DeriveMaterialGuid(first, 0);
    ASSERT_TRUE(StepFramesUntil([&] {
        const Material* material = m_Services->Materials().Registry().Find(firstMaterial);
        return material && material->GetGraphicsPipelineId().IsValid();
    })) << "the first model's pipeline was not published";

    WriteStandardSurface(projectRoot, "// @texture auxMask linear\n");
    SpawnAndResolve(*world, second);
    EXPECT_EQ(Rendering::ShaderSourceCache::FileReadsOnThisThreadForTest(), readsBefore)
        << "the main thread read the edited surface to register the next model's material";
    EXPECT_EQ(DerivedMaterialSlotNames(second), std::vector<std::string>{"auxMask"}) << "the announced edit was not resolved";
}

// A surface job that throws gives its model to the main thread: the model binds, its registration
// parses the surface itself, and a drain returns.
TEST_F(SceneResolveServiceTest, AModelWhoseSurfaceJobThrowsStillBindsAndTheDrainReturns)
{
    const std::filesystem::path projectRoot = m_Root / "ProjectShaders";
    WriteStandardSurface(projectRoot, "// @texture flowMask linear\n");
    UseProjectShaders(projectRoot);
    ASSERT_FALSE(RegisterHeldModel(/*fails=*/false).IsNull());
    const GUID first = RegisterFile("first_material.gltf", kHeldMaterialTriangleGltf);
    const GUID second = RegisterFile("second_material.gltf", kHeldMaterialTriangleGltf);
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);

    SetNextSurfaceParseJobThrowsForTesting(true);
    SpawnAndResolve(*world, first);
    ASSERT_EQ(DerivedMaterialSlotNames(first), std::vector<std::string>{"flowMask"})
        << "the model whose surface job threw was not registered";

    WriteStandardSurface(projectRoot, "// @texture auxMask linear\n");
    SetNextSurfaceParseJobThrowsForTesting(true);
    const ECS::EntityHandle prop = Spawn(*world, second);
    (void)EngineResolves().EnqueueWorld(*world, &*m_Services);
    (void)EngineResolves().DrainNow(*world, &*m_Services);
    EXPECT_NE(MeshHandle(*world, prop), 0u) << "the drain returned before the model whose surface job threw was bound";
    EXPECT_EQ(DerivedMaterialSlotNames(second), std::vector<std::string>{"auxMask"});
}

// The surface job holds the texture slots it parsed for the main thread, and a surface it cannot read
// does not stop it: the job completes and parses the next surface.
TEST_F(SceneResolveServiceTest, TheSurfaceJobHoldsTheSlotsItParsedAndCompletesPastAFileItCannotRead)
{
    const std::filesystem::path projectRoot = m_Root / "ProjectShaders";
    WriteStandardSurface(projectRoot, "// @texture flowMask linear\n");
    // A directory where the surface file should be: the root chain finds it, and no read of it succeeds.
    std::filesystem::create_directories(projectRoot / "Surfaces" / "standard_pbr_extended.glsl");
    UseProjectShaders(projectRoot);

    std::vector<MaterialDocument> surfaces(2);
    surfaces[0].surfaceShader = "Surfaces/standard_pbr_extended.glsl";
    surfaces[1].surfaceShader = "Surfaces/standard_pbr.glsl";
    JobSystem::TaskHandle job = m_Services->Materials().ParseSurfacesOffThread(surfaces, {});
    ASSERT_TRUE(job.IsValid());
    job.Wait();
    EXPECT_TRUE(job.IsCompleted()) << "a surface the job cannot read failed the job";
    EXPECT_TRUE(Rendering::ShaderComposer::HoldsTextureSlotsOfFile(projectRoot / "Surfaces" / "standard_pbr.glsl"))
        << "the job did not hold the surface's texture slots, so the main thread parses them";
}

// A job parses a standalone material's surface, so the resolve registers the material on the main thread
// without reading a shader file.
TEST_F(SceneResolveServiceTest, TheResolveRegistersAStandaloneMaterialWithSurfacesAJobParsed)
{
    UseProjectShaders(m_Root / "ProjectShaders");
    std::ofstream(m_Root / "Assets" / "flow_surface.glsl", std::ios::binary)
        << "// @texture flowMask linear\nSurfaceOutput EvaluateSurface(SurfaceInput sIn) { return DefaultSurfaceOutput(); }\n";
    Rendering::NotifyShaderSourcesChanged();
    const GUID materialGuid = RegisterFile("flow.material", R"({"schemaVersion": 3, "materialName": "Flow", )"
                                                            R"("lightingModel": "StandardPBR", "surfaceShader": "flow_surface.glsl"})");
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    Components::MeshRenderer meshRenderer{};
    meshRenderer.materialAssetGuid.Set(materialGuid);
    world->Create<Components::MeshRenderer>(meshRenderer);

    const uint64_t readsBefore = Rendering::ShaderSourceCache::FileReadsOnThisThreadForTest();
    const SceneResolveBatch batch = EngineResolves().EnqueueWorld(*world, &*m_Services);
    ASSERT_TRUE(StepFramesUntil([&] { return EngineResolves().IsBatchComplete(batch); }));
    EXPECT_EQ(Rendering::ShaderSourceCache::FileReadsOnThisThreadForTest(), readsBefore)
        << "the main thread read a surface to register the standalone material";
    const Material* material = m_Services->Materials().Registry().Find(materialGuid);
    ASSERT_NE(material, nullptr) << "the standalone material was not registered";
    std::vector<std::string> names;
    for (std::string_view name : material->GetTextureSlotNames())
        names.emplace_back(name);
    EXPECT_EQ(names, std::vector<std::string>{"flowMask"});
}

// The editor draws its scene after a drain. So a drain waits for the surface job of a standalone material,
// and the material is registered when the drain returns.
TEST_F(SceneResolveServiceTest, ADrainReturnsAfterItRegistersAStandaloneMaterialWhoseSurfaceAJobParses)
{
    UseProjectShaders(m_Root / "ProjectShaders");
    std::ofstream(m_Root / "Assets" / "drain_surface.glsl", std::ios::binary)
        << "// @texture flowMask linear\nSurfaceOutput EvaluateSurface(SurfaceInput sIn) { return DefaultSurfaceOutput(); }\n";
    Rendering::NotifyShaderSourcesChanged();
    const GUID materialGuid = RegisterFile("drain.material", R"({"schemaVersion": 3, "materialName": "Drain", )"
                                                             R"("lightingModel": "StandardPBR", "surfaceShader": "drain_surface.glsl"})");
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    Components::MeshRenderer meshRenderer{};
    meshRenderer.materialAssetGuid.Set(materialGuid);
    world->Create<Components::MeshRenderer>(meshRenderer);

    const SceneResolveBatch batch = EngineResolves().EnqueueWorld(*world, &*m_Services);
    (void)EngineResolves().DrainNow(*world, &*m_Services);
    EXPECT_TRUE(EngineResolves().IsBatchComplete(batch)) << "the drain returned before its batch completed";
    EXPECT_NE(m_Services->Materials().Registry().Find(materialGuid), nullptr)
        << "the drain returned before it registered the standalone material";
}

// While the surface job of a standalone material is held, the resolve steps and does not register the material
// or read a shader file on the main thread. When the job ends, the material registers with no main-thread read.
TEST_F(SceneResolveServiceTest, TheResolveRegistersAStandaloneMaterialOnlyAfterItsSurfaceJobEnds)
{
    UseProjectShaders(m_Root / "ProjectShaders");
    std::ofstream(m_Root / "Assets" / "held_surface.glsl", std::ios::binary)
        << "// @texture flowMask linear\nSurfaceOutput EvaluateSurface(SurfaceInput sIn) { return DefaultSurfaceOutput(); }\n";
    Rendering::NotifyShaderSourcesChanged();
    const GUID materialGuid = RegisterFile("held.material", R"({"schemaVersion": 3, "materialName": "Held", )"
                                                            R"("lightingModel": "StandardPBR", "surfaceShader": "held_surface.glsl"})");
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    // Resident, so the resolve starts the material's job when the batch requests it.
    const SharedPtr<Asset> loaded = EngineCore::GetInstance().GetAssetManager().LoadAssetAsync(materialGuid).get();
    ASSERT_NE(loaded, nullptr);
    Components::MeshRenderer meshRenderer{};
    meshRenderer.materialAssetGuid.Set(materialGuid);
    world->Create<Components::MeshRenderer>(meshRenderer);

    const uint64_t readsBefore = Rendering::ShaderSourceCache::FileReadsOnThisThreadForTest();
    SetSurfaceParseJobsHeldForTesting(true);
    const SceneResolveBatch batch = EngineResolves().EnqueueWorld(*world, &*m_Services);
    for (int frame = 0; frame < 3; ++frame)
        StepFrame();
    EXPECT_EQ(m_Services->Materials().Registry().Find(materialGuid), nullptr)
        << "the resolve registered the material while its surface job was held";
    EXPECT_FALSE(EngineResolves().IsBatchComplete(batch)) << "the batch completed while the surface job was held";
    EXPECT_EQ(Rendering::ShaderSourceCache::FileReadsOnThisThreadForTest(), readsBefore)
        << "the main thread read a surface while the material's surface job was held";

    SetSurfaceParseJobsHeldForTesting(false);
    EXPECT_TRUE(StepFramesUntil([&] { return EngineResolves().IsBatchComplete(batch); }));
    EXPECT_NE(m_Services->Materials().Registry().Find(materialGuid), nullptr)
        << "the material was not registered after its surface job ended";
    EXPECT_EQ(Rendering::ShaderSourceCache::FileReadsOnThisThreadForTest(), readsBefore)
        << "the main thread read a surface to register the material after its surface job ended";
}

// A model that is resident when its entity is held gets the same job, so the resolve registers its
// materials without reading a shader file on the main thread.
TEST_F(SceneResolveServiceTest, TheResolveRegistersAResidentModelsMaterialsWithSurfacesAJobParsed)
{
    ASSERT_FALSE(RegisterHeldModel(/*fails=*/false).IsNull());
    const GUID resident = RegisterFile("resident_material.gltf", kHeldMaterialTriangleGltf);
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    m_Gate.Release();
    const SharedPtr<Asset> loaded = EngineCore::GetInstance().GetAssetManager().LoadAssetAsync(resident).get();
    ASSERT_NE(loaded, nullptr);
    const std::filesystem::path projectRoot = m_Root / "ProjectShaders";
    WriteStandardSurface(projectRoot, "// @texture flowMask linear\n");
    UseProjectShaders(projectRoot);

    const uint64_t readsBefore = Rendering::ShaderSourceCache::FileReadsOnThisThreadForTest();
    SpawnAndResolve(*world, resident);
    EXPECT_EQ(Rendering::ShaderSourceCache::FileReadsOnThisThreadForTest(), readsBefore)
        << "the main thread read a surface to register the resident model's material";
    EXPECT_EQ(DerivedMaterialSlotNames(resident), std::vector<std::string>{"flowMask"});
}

// The editor's additive open and a generated spline piece's model wait for registration before returning. With every
// worker busy, the calling thread decodes what it waits for.
TEST_F(SceneResolveServiceTest, BlockingRegistrationDecodesOnItsOwnThreadWhenNoWorkerIsFree)
{
    const GUID model = RegisterHeldModel(/*fails=*/false);
    const GUID piece = RegisterHeldMaterial(/*fails=*/false);
    const GUID scene = RegisterHeldMaterial(/*fails=*/false, "scene.material");
    ASSERT_FALSE(model.IsNull());
    ASSERT_FALSE(piece.IsNull());
    ASSERT_FALSE(scene.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    Spawn(*world, GUID::Null(), scene);
    m_Gate.Release();
    EXPECT_TRUE(Tests::EndsWithEveryWorkerHeld(EngineCore::GetInstance().GetJobSystem(), [&] {
        EXPECT_TRUE(RegisterModelRenderResources(*m_Services, model));
        RegisterOneStandaloneMaterial(*m_Services, piece);
        ResolveStandaloneMaterials(*world, *m_Services);
    }));

    EXPECT_NE(m_Services->Materials().Registry().Find(piece), nullptr);
    EXPECT_NE(m_Services->Materials().Registry().Find(scene), nullptr);
    EXPECT_EQ(m_Gate.DecodeLanes(AssetType::Model), std::vector<std::string>{"no job"});
    EXPECT_EQ(m_Gate.DecodeLanes(AssetType::Material), (std::vector<std::string>{"no job", "no job"}));
}

// The ready gate waits on every load the resolve asks for, so the model of a held entity and a drawn material decode
// in the job system's Awaited lane. The scene asks for both before the first frame: a frame can start the warm-up of
// the project's materials, which loads each material in the Background lane.
TEST_F(SceneResolveServiceTest, TheModelAndMaterialAnEntityWaitsOnDecodeInTheAwaitedLane)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/false);
    const GUID materialGuid = RegisterHeldMaterial(/*fails=*/false);
    ASSERT_FALSE(modelGuid.IsNull());
    ASSERT_FALSE(materialGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    Spawn(*world, modelGuid);
    Spawn(*world, GUID::Null(), materialGuid);
    const SceneResolveBatch batch = EngineResolves().EnqueueWorld(*world, &*m_Services);
    m_Gate.Release();
    ASSERT_TRUE(StepFramesUntil([&] { return EngineResolves().IsBatchComplete(batch); }));
    EXPECT_EQ(m_Gate.DecodeLanes(AssetType::Model), std::vector<std::string>{"Awaited"}) << "the model's decode";
    EXPECT_EQ(m_Gate.DecodeLanes(AssetType::Material), std::vector<std::string>{"Awaited"}) << "the material's decode";
}

// The warm-up of the project's materials loads each material at Low. A scene that needs a material while that load
// waits for a worker joins it, and the decode moves to the Awaited lane.
TEST_F(SceneResolveServiceTest, AMaterialThatLoadsAtLowDecodesInTheAwaitedLaneOnceASceneNeedsIt)
{
    const GUID materialGuid = RegisterHeldMaterial(/*fails=*/false);
    ASSERT_FALSE(materialGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    Spawn(*world, GUID::Null(), materialGuid);
    SceneResolveBatch batch{};
    {
        const Tests::HeldWorkers workers(EngineCore::GetInstance().GetJobSystem());
        (void)EngineCore::GetInstance().GetAssetManager().LoadAssetAsync(materialGuid, AssetLoadPriority::Low);
        batch = EngineResolves().EnqueueWorld(*world, &*m_Services);
    }
    m_Gate.Release();
    ASSERT_TRUE(StepFramesUntil([&] { return EngineResolves().IsBatchComplete(batch); }));
    EXPECT_EQ(m_Gate.DecodeLanes(AssetType::Material), std::vector<std::string>{"Awaited"});
}

// A model that leaves memory while entities still wait on it is loaded again, and the
// reload decodes in the Awaited lane too. No frame steps between the enqueue of the
// waiting batch and the unload, so its entity waits whatever the bind speed.
TEST_F(SceneResolveServiceTest, AModelLoadedAgainForEntitiesStillWaitingDecodesInTheAwaitedLane)
{
    const GUID modelGuid = RegisterHeldModel(/*fails=*/false);
    ASSERT_FALSE(modelGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    const ECS::EntityHandle landed = Spawn(*world, modelGuid);
    const SceneResolveBatch firstLoad = EngineResolves().EnqueueWorld(*world, &*m_Services);
    m_Gate.Release();
    ASSERT_TRUE(StepFramesUntil([&] { return EngineResolves().IsBatchComplete(firstLoad); }))
        << "the model never landed";

    Spawn(*world, modelGuid);
    const SceneResolveBatch batch = EngineResolves().EnqueueWorld(*world, &*m_Services);
    ASSERT_FALSE(EngineResolves().IsBatchComplete(batch)) << "the batch bound at its enqueue, so no entity waits";

    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    AssetMetadata metadata{};
    ASSERT_TRUE(Registry().TryGetAssetMetadata(modelGuid, metadata));
    assets.UnloadAsset(modelGuid);
    ASSERT_EQ(assets.GetAsset(modelGuid), nullptr) << "the model was not unloaded";
    assets.GetEventDispatcher().DispatchEvent(
        AssetEvents::AssetReloaded(modelGuid, AssetType::Model, metadata.Path));
    ASSERT_TRUE(StepFramesUntil([&] { return EngineResolves().IsBatchComplete(batch); }));
    EXPECT_EQ(m_Gate.DecodeLanes(AssetType::Model), (std::vector<std::string>{"Awaited", "Awaited"}))
        << "the first load's decode, then the reload's";
}

namespace
{
// A model that loads with no mesh, as an animation-only file does: the file's triangle loads, then it is dropped.
// GiveTheMeshesBack puts the triangle in the resident model, as a reimport of a fixed file does.
class MeshlessModelAsset final : public ModelAsset
{
  public:
    using ModelAsset::ModelAsset;

    bool Load() override { return DropMeshes(ModelAsset::Load()); }
    bool LoadFromData(std::span<const uint8> data) override { return DropMeshes(ModelAsset::LoadFromData(data)); }
    void GiveTheMeshesBack() { SetMeshesForTest(m_Dropped); }

  private:
    bool DropMeshes(bool loaded)
    {
        m_Dropped = GetMeshes();
        SetMeshesForTest({});
        return loaded;
    }
    Vector<Mesh> m_Dropped;
};
} // namespace

// A spawn whose model gives it no mesh reaches a finished state: once its bind settles, later frames hand it to the
// service no more and mark its MeshRenderer no more, and the log names it once with the fix.
TEST_F(SceneResolveServiceTest, ASpawnWhoseModelHasNoMeshIsNotHandedOverAgain)
{
    Types().UnregisterAssetType(AssetType::Model);
    m_ModelOverridden = true;
    AssetTypeRegistration meshless = m_ModelRegistration;
    meshless.factory = [](const AssetMetadata& metadata) -> SharedPtr<Asset>
    { return std::make_shared<MeshlessModelAsset>(metadata.Guid, metadata.Path); };
    ASSERT_TRUE(Types().RegisterAssetType(meshless));
    const GUID modelGuid = RegisterFile("clip_only.gltf", Testing::kHeldTriangleGltf);
    ASSERT_FALSE(modelGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    std::vector<std::string> log;
    TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);
    const ECS::EntityHandle prop = Spawn(*world, modelGuid);
    EXPECT_TRUE(StepFramesUntil([&] { return EngineResolves().Counts().ResolvedEntities != 0; }));
    ASSERT_EQ(EngineResolves().Counts().ResolvedEntities, 1u) << "the model never landed";
    EXPECT_EQ(MeshHandle(*world, prop), 0u);
    // The bind adds the components the model implies; the next frame sees that structural move once.
    StepFrame();

    const SceneResolveCounts settled = EngineResolves().Counts();
    const ECS::ChangeGate gate{world->GetGlobalSystemVersion()};
    constexpr int kFrames = 8;
    for (int frame = 0; frame < kFrames; ++frame)
        StepFrame();
    const SceneResolveCounts later = EngineResolves().Counts();
    EXPECT_EQ(later.ResolvedEntities, settled.ResolvedEntities) << "the entity was bound again in a later frame";
    EXPECT_EQ(later.BoundAtEnqueue, settled.BoundAtEnqueue) << "the entity was handed over again in a later frame";
    EXPECT_EQ(later.HeldEntities, 0u);
    EXPECT_FALSE(world->Query<ECS::Read<Components::MeshRenderer>>().ColumnChangedSince<Components::MeshRenderer>(gate))
        << "a later frame marked the MeshRenderer changed";

    Logger::Log::Flush();
    const auto named = std::count_if(log.begin(), log.end(), [](const std::string& line)
                                     { return line.find("no mesh to draw") != std::string::npos; });
    EXPECT_EQ(named, 1) << "the entity whose model has no mesh is named once";

    // A frame in which no model reloads asks for no memory for the entity bound with nothing to draw.
    const std::vector<GUID> noReload;
    Memory::AllocationCountScope heap(Memory::CountWindow::ThisThread);
    EngineResolves().EvictModels(&*m_Services, noReload);
    EngineResolves().Step(*world, &*m_Services, std::chrono::milliseconds(1));
    EXPECT_EQ(heap.Count(), 0u) << "a frame with no reload asked for memory";
}

// A model that gave its entity no mesh to draw gains one when it is imported again in place. The reload hands the
// entity to the service again, and the entity binds the new mesh.
TEST_F(SceneResolveServiceTest, AMeshlessModelThatGainsAMeshOnReloadBindsItsEntity)
{
    Types().UnregisterAssetType(AssetType::Model);
    m_ModelOverridden = true;
    AssetTypeRegistration meshless = m_ModelRegistration;
    meshless.factory = [](const AssetMetadata& metadata) -> SharedPtr<Asset>
    { return std::make_shared<MeshlessModelAsset>(metadata.Guid, metadata.Path); };
    ASSERT_TRUE(Types().RegisterAssetType(meshless));
    const GUID modelGuid = RegisterFile("clip_then_mesh.gltf", Testing::kHeldTriangleGltf);
    ASSERT_FALSE(modelGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    const ECS::EntityHandle prop = Spawn(*world, modelGuid);
    EXPECT_TRUE(StepFramesUntil([&] { return EngineResolves().Counts().ResolvedEntities != 0; }));
    ASSERT_EQ(EngineResolves().Counts().ResolvedEntities, 1u) << "the model never landed";
    ASSERT_EQ(MeshHandle(*world, prop), 0u);
    StepFrame();

    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    SharedPtr<Asset> resident = assets.GetAsset(modelGuid);
    ASSERT_NE(resident, nullptr);
    auto* model = static_cast<MeshlessModelAsset*>(resident.get());
    model->GiveTheMeshesBack();
    ASSERT_GT(model->GetMeshCount(), 0u);
    AssetMetadata metadata{};
    ASSERT_TRUE(Registry().TryGetAssetMetadata(modelGuid, metadata));
    assets.GetEventDispatcher().DispatchEvent(AssetEvents::AssetReloaded(modelGuid, AssetType::Model, metadata.Path));
    EXPECT_TRUE(StepFramesUntil([&] { return MeshHandle(*world, prop) != 0; }));
    const SceneResolveCounts counts = EngineResolves().Counts();
    EXPECT_NE(MeshHandle(*world, prop), 0u)
        << "the entity stays unbound after its model gained a mesh; resolved " << counts.ResolvedEntities
        << ", bound at enqueue " << counts.BoundAtEnqueue << ", held " << counts.HeldEntities;
}

// The service records each entity it binds with nothing to draw. Destroyed entities leave that record before it
// grows past its first 64 entries, so a reload of the model holds only the entities that still exist.
TEST_F(SceneResolveServiceTest, AReloadHoldsNoDestroyedEntityThatBoundWithNothingToDraw)
{
    Types().UnregisterAssetType(AssetType::Model);
    m_ModelOverridden = true;
    AssetTypeRegistration meshless = m_ModelRegistration;
    meshless.factory = [](const AssetMetadata& metadata) -> SharedPtr<Asset>
    { return std::make_shared<MeshlessModelAsset>(metadata.Guid, metadata.Path); };
    ASSERT_TRUE(Types().RegisterAssetType(meshless));
    const GUID modelGuid = RegisterFile("clip_many.gltf", Testing::kHeldTriangleGltf);
    ASSERT_FALSE(modelGuid.IsNull());
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    constexpr std::size_t kDestroyed = 64;
    std::vector<ECS::EntityHandle> destroyed;
    for (std::size_t i = 0; i < kDestroyed; ++i)
        destroyed.push_back(Spawn(*world, modelGuid));
    ASSERT_TRUE(StepFramesUntil([&] {
        const SceneResolveCounts counts = EngineResolves().Counts();
        return counts.ResolvedEntities >= kDestroyed && counts.HeldEntities == 0;
    })) << "the model never landed";
    // The binds add the components the model implies; the next frame sees that structural move once.
    StepFrame();
    for (ECS::EntityHandle entity : destroyed)
        world->DestroyEntityImmediate(entity);
    const std::size_t settled = EngineResolves().Counts().ResolvedEntities;
    const ECS::EntityHandle prop = Spawn(*world, modelGuid);
    ASSERT_TRUE(StepFramesUntil([&] { return EngineResolves().Counts().ResolvedEntities > settled; }))
        << "the last spawn was not bound";
    ASSERT_EQ(MeshHandle(*world, prop), 0u);

    EngineResolves().EvictModels(&*m_Services, std::vector<GUID>{modelGuid});
    EXPECT_EQ(EngineResolves().Counts().HeldEntities, 1u) << "the reload held entities that were destroyed";
}

namespace
{
// Minimal valid skinned triangle glTF (1 joint + POSITION/JOINTS_0/WEIGHTS_0 + indices).
constexpr const char* kHeadlessSkinnedTriangleGltf =
    R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0,1]}],)"
    R"("nodes":[{"mesh":0,"skin":0,"name":"SkinnedTri"},{"name":"RootJoint"}],)"
    R"("skins":[{"joints":[1]}],)"
    R"("meshes":[{"name":"SkinnedTri","primitives":[{"attributes":{"POSITION":0,"JOINTS_0":1,"WEIGHTS_0":2},"indices":3}]}],)"
    R"("accessors":[)"
    R"({"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]},)"
    R"({"bufferView":1,"componentType":5121,"count":3,"type":"VEC4"},)"
    R"({"bufferView":2,"componentType":5126,"count":3,"type":"VEC4"},)"
    R"({"bufferView":3,"componentType":5123,"count":3,"type":"SCALAR"}],)"
    R"("bufferViews":[)"
    R"({"buffer":0,"byteOffset":0,"byteLength":36},)"
    R"({"buffer":0,"byteOffset":36,"byteLength":12},)"
    R"({"buffer":0,"byteOffset":48,"byteLength":48},)"
    R"({"buffer":0,"byteOffset":96,"byteLength":6}],)"
    R"("buffers":[{"byteLength":104,"uri":"data:application/octet-stream;base64,)"
    R"(AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAAAAAAAAAAAAAAABAAIAAAA="}]})";

class HeadlessSceneResolveServiceTest : public Testing::TemporaryWorkspaceEngineFixture
{
  protected:
    void TearDown() override
    {
        if (m_Initialized)
            EngineCore::GetInstance().DisableRenderingLoop();
        TemporaryWorkspaceEngineFixture::TearDown();
    }
};
} // namespace

// On a headless host (EnableRenderingLoop(nullptr), zero Vulkan device / RenderServices),
// a scene-authored entity carrying only MeshRenderer resolves its skinned ModelAsset on CPU,
// gains SkinnedMeshRenderer / LocalBounds / WorldTransform / SkeletonRef / AnimatorRef,
// leaves meshGpuHandleId == 0, and is NOT re-enqueued on subsequent frames.
TEST_F(HeadlessSceneResolveServiceTest, HeadlessResolveBindsSkinnedModelWithoutGpuOrReEnqueue)
{
    ASSERT_TRUE(m_Initialized);
    EngineCore& engine = EngineCore::GetInstance();
    ASSERT_TRUE(engine.EnableRenderingLoop(nullptr));
    ECS::World* world = engine.GetPrimaryWorld();
    ASSERT_NE(world, nullptr);
    world->SetHeadless(true);

    const std::filesystem::path modelPath = m_Root / "Assets" / "headless_skinned.gltf";
    {
        std::ofstream out(modelPath, std::ios::binary);
        out << kHeadlessSkinnedTriangleGltf;
    }
    AssetRegistry& registry = engine.GetAssetManager().GetRegistry();
    ASSERT_TRUE(registry.RegisterAsset(modelPath));
    const GUID modelGuid = registry.GetAssetGUID(modelPath);
    ASSERT_FALSE(modelGuid.IsNull());

    Components::MeshRenderer meshRenderer{};
    meshRenderer.modelAssetGuid.Set(modelGuid);
    const ECS::EntityHandle entity = world->Create<Components::MeshRenderer>(meshRenderer).GetHandle();

    SceneResolveService& resolves = engine.GetRenderingLoop()->GetSceneResolveService();
    const SceneResolveBatch batch = resolves.EnqueueWorld(*world, nullptr);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!resolves.IsBatchComplete(batch) && std::chrono::steady_clock::now() < deadline)
    {
        engine.GetAssetManager().Update();
        engine.StepRenderingLoop(1.0f / 60.0f);
        if (!resolves.IsBatchComplete(batch))
            std::this_thread::yield();
    }
    ASSERT_TRUE(resolves.IsBatchComplete(batch)) << "headless scene resolve batch never completed";

    // One more step ensures BindChangedSkinnedMeshAnimation runs after the batch resolves.
    engine.GetAssetManager().Update();
    engine.StepRenderingLoop(1.0f / 60.0f);

    const auto* resolvedMr = world->GetComponent<Components::MeshRenderer>(entity);
    ASSERT_NE(resolvedMr, nullptr);
    EXPECT_EQ(resolvedMr->meshGpuHandleId, 0u) << "headless resolve must not allocate GPU mesh handles";
    EXPECT_NE(world->GetComponent<Components::LocalBounds>(entity), nullptr);
    EXPECT_NE(world->GetComponent<Components::WorldTransform>(entity), nullptr);

    const auto* smr = world->GetComponent<Components::SkinnedMeshRenderer>(entity);
    ASSERT_NE(smr, nullptr) << "headless resolve must attach SkinnedMeshRenderer for a skinned glTF";
    EXPECT_NE(smr->skeletonId, 0u);

    const auto* skelRef = world->GetComponent<Components::SkeletonRef>(entity);
    ASSERT_NE(skelRef, nullptr) << "BindChangedSkinnedMeshAnimation must run without RenderServices";
    EXPECT_NE(skelRef->skeletonId, 0u);
    EXPECT_NE(skelRef->runtimeId, 0u);
    EXPECT_NE(SkeletonStore::Instance().GetRuntime(skelRef->runtimeId), nullptr);
    EXPECT_NE(world->GetComponent<Components::AnimatorRef>(entity), nullptr);

    const uint64 resolvedAfterFirst = resolves.Counts().ResolvedEntities;
    EXPECT_EQ(resolvedAfterFirst, 1u);
    for (int i = 0; i < 5; ++i)
    {
        engine.GetAssetManager().Update();
        engine.StepRenderingLoop(1.0f / 60.0f);
    }
    EXPECT_EQ(resolves.Counts().ResolvedEntities, resolvedAfterFirst)
        << "headless resolved entity must not be re-enqueued every frame while meshGpuHandleId == 0";
    EXPECT_EQ(resolves.Counts().HeldEntities, 0u);

    // Second spawn for the already-kept model binds immediately via BindAtEnqueue on headless.
    const ECS::EntityHandle second = world->Create<Components::MeshRenderer>(meshRenderer).GetHandle();
    engine.GetAssetManager().Update();
    engine.StepRenderingLoop(1.0f / 60.0f);
    EXPECT_GE(resolves.Counts().BoundAtEnqueue, 1u);
    ASSERT_NE(world->GetComponent<Components::SkinnedMeshRenderer>(second), nullptr);
    ASSERT_NE(world->GetComponent<Components::SkeletonRef>(second), nullptr);
    EXPECT_NE(world->GetComponent<Components::SkeletonRef>(second)->runtimeId, 0u);

    // Clearing modelAssetGuid while keeping LocalBounds intact must still clear the headless
    // resolved entry so restoring the same GUID re-attaches SkinnedMeshRenderer.
    world->GetComponentForWrite<Components::MeshRenderer>(second)->modelAssetGuid = {};
    world->RemoveComponentImmediate<Components::SkinnedMeshRenderer>(second);
    engine.StepRenderingLoop(1.0f / 60.0f);
    world->GetComponentForWrite<Components::MeshRenderer>(second)->modelAssetGuid.Set(modelGuid);
    engine.StepRenderingLoop(1.0f / 60.0f);
    EXPECT_NE(world->GetComponent<Components::SkinnedMeshRenderer>(second), nullptr)
        << "clearing and restoring modelAssetGuid with intact LocalBounds must re-resolve on headless";
    // Consume the MeshRenderer write from the bind above so the change gate is idle before eviction.
    engine.StepRenderingLoop(1.0f / 60.0f);

    // Off-thread model invalidation must queue without mutating MeshGPURegistry off-thread, then
    // unregister the CPU mesh and evict SceneResolveService's kept model on the next main-thread step.
    Rendering::MeshGPURegistry* headlessRegistry = engine.GetMeshRegistry();
    ASSERT_NE(headlessRegistry, nullptr);
    const auto registered = RegisterModelMeshesWithoutDevice(*headlessRegistry, modelGuid);
    ASSERT_TRUE(registered.has_value());
    ASSERT_FALSE(registered->meshHandles.empty());
    const Rendering::MeshGPUHandle registeredHandle = registered->meshHandles[0];
    ASSERT_NE(headlessRegistry->Find(registeredHandle), nullptr);
    ASSERT_GE(resolves.Counts().KeptModels, 1u);

    std::thread invalidationThread(
        [&engine, modelGuid, &modelPath]()
        {
            engine.GetAssetManager().GetEventDispatcher().DispatchEvent(
                AssetEvents::AssetUnloaded(modelGuid, AssetType::Model, modelPath));
        });
    invalidationThread.join();

    // Still present until the main-thread RenderingLoop step drains the pending invalidations.
    EXPECT_NE(headlessRegistry->Find(registeredHandle), nullptr)
        << "worker-thread AssetUnloaded must defer MeshGPURegistry::UnregisterModel to the main thread";

    engine.StepRenderingLoop(1.0f / 60.0f);
    EXPECT_EQ(headlessRegistry->Find(registeredHandle), nullptr)
        << "main-thread StepRenderingLoop must drain queued headless model invalidations";
    EXPECT_EQ(resolves.Counts().KeptModels, 0u)
        << "main-thread StepRenderingLoop must evict invalidated models from SceneResolveService on headless";
}
