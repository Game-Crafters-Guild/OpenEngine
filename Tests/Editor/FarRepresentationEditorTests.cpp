// The editor's impostor tracker, the model's Impostor switch, the far mark's editor traits, the model's list of
// impostors, and the bake service's files and previews. The tracker asks for the far forms that the placement results
// admit (their own cases: Engine/Tests/FarPlacementResultsTests.cpp). Device-gated where it needs the render services.

#include "AssetCore/AssetEvents.h"
#include "AssetCore/GUID.h"
#include "AssetDatabase/AssetRecord.h"
#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/LodAssetSettings.h"
#include "Assets/ModelAsset.h"
#include "Assets/TextureCook.h"
#include "Components/Hierarchy.h"
#include "Components/Rendering/FarRepresentation.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Editor/Entities/EditorComponentTraits.h"
#include "Editor/RenderGraphTickRegistry.h"
#include "Engine/Rendering/FarRepresentation/FarFormRenderFeature.h"
#include "Engine/Rendering/FarRepresentation/FarPlacementResults.h"
#include "Engine/Rendering/FarRepresentation/FarRepresentationPlacement.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelEntityFactory.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "Engine/Rendering/TextureService.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "Scene/PrefabAuthoring.h"
#include "Scene/SceneIO.h"
#include "FarRepresentation/FarBuild/FarBuildBake.h"
#include "FarRepresentation/FarBuild/FarBuildSceneRead.h"
#include "FarRepresentation/FarNeedSweep.h"
#include "FarRepresentation/FarPlacementTracker.h"
#include "FarRepresentation/FarRepresentationBakeService.h"
#include "FarRepresentation/FarRepresentationEditorService.h"
#include "FileSystem/FileSystem.h"
#include "Inspectors/FarRepresentation/FarForm/FarFormRow.h"
#include "Inspectors/FarRepresentation/FarForm/FarFormStatusView.h"
#include "Inspectors/FarRepresentation/FarRepresentationInspectors.h"
#include "Inspectors/FarRepresentation/ModelImpostor/ModelImpostorList.h"
#include "InspectorLayoutFixture.h"
#include "InspectorRegistry.h"
#include "JobSystem/TaskHandle.h"
#include "LogCapture.h"
#include "Mathematics/MatrixOps.h"
#include "Memory/AllocationCountScope.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "SharedEditorEngineTest.h"
#include "SharedHeadlessDevice.h"
#include "SplineECS/SplineService.h"
#include "StagedTestPaths.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "UI/Controls/Button.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/UIPrimitive.h"
#include "../HangGuard.h"
#include "../Jobs/HeldWorkers.h"
#include "../TestTempDir.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <new>
#include <numbers>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace GameEngine::Editor
{
struct FarPlacementTrackerTestAccess
{
    static JobSystem::TaskHandle SceneReadTask(const FarPlacementTracker& tracker)
    {
        return tracker.m_SceneRead ? tracker.m_SceneReadTask : JobSystem::TaskHandle{};
    }

    static bool HasSceneRead(const FarPlacementTracker& tracker) { return tracker.m_SceneRead != nullptr; }
};
} // namespace GameEngine::Editor

namespace
{

using namespace GameEngine;
using Engine::Renderer::FarPlacementResult;
using Engine::Renderer::FarBakeState;
using Engine::Renderer::FarPlacementState;

void InitializeEngine()
{
    auto& engine = EngineCore::GetInstance();
    if (engine.IsInitialized())
        return;
    ApplicationConfig config{};
    config.AssetDirectory = ".";
    config.WorkspaceDirectory = ".";
    config.EnableEditor = true;
    ASSERT_TRUE(engine.Initialize(config));
}

// The lines of `list` that hold `text`.
std::size_t LinesWith(const Editor::ModelImpostorList& list, const std::string& text)
{
    return static_cast<std::size_t>(std::count_if(list.Content.Notices.begin(), list.Content.Notices.end(),
                                                   [&text](const Editor::FarFormList::Notice& notice)
                                                   { return notice.Text.find(text) != std::string::npos; }));
}

// A gather that follows every model.
bool EveryModel(const GUID&)
{
    return true;
}

// True when `read` read the Always prefab `prefab`.
bool ReadsAlwaysPrefab(const Editor::FarBuildSceneRead& read, const GUID& prefab)
{
    return std::any_of(read.AlwaysPrefabs.begin(), read.AlwaysPrefabs.end(),
                       [&prefab](const Editor::FarBuildSceneRead::AlwaysPrefab& entry) { return entry.Prefab == prefab; });
}

// The Log lines of `lines` that say a placement makes no impostor; flushes the Log first.
std::ptrdiff_t RefusalLines(const std::vector<std::string>& lines)
{
    Logger::Log::Flush();
    return std::count_if(lines.begin(), lines.end(), [](const std::string& line)
                         { return line.find("cannot make an impostor") != std::string::npos; });
}

// A size of a match record whose worst outline overlap is `outline` and whose worst direction is ring direction 64,
// which looks at the model from the side.
FarMatchSizeRecord SizeSeenFromTheSide(float sizePx, float outline)
{
    constexpr uint32 kRingDirection = 64u;
    return FarMatchSizeRecord{sizePx, outline, kRingDirection, outline, kRingDirection, 0.01f, kRingDirection, 0u};
}

// A failed impostor with no file and a baked one of one model, as the list's unit tests read them; no placement uses
// either. The baked one matches at every size of a ladder around the bench tree's 97.7 px switch size.
std::vector<Editor::FarFormSummary> BakedAndFailedFarForms(const GUID& model)
{
    Editor::FarFormSummary baked;
    baked.Model = model;
    baked.Combination.Materials = {GUID::Derive(GUID{}, "model-impostor-list-test/leaves")};
    baked.State = FarBakeState::Baked;
    baked.Switch = {1874u, 97.7f, 128u};
    baked.Match.SwitchSizePx = 97.7f;
    baked.Match.Sizes = {SizeSeenFromTheSide(138.2f, 0.95f), SizeSeenFromTheSide(116.2f, 0.95f),
                         SizeSeenFromTheSide(97.7f, 0.95f), SizeSeenFromTheSide(82.2f, 0.95f),
                         SizeSeenFromTheSide(69.1f, 0.95f)};
    baked.FileBytes = 11'200'000u;
    Editor::FarFormSummary failed = baked;
    failed.Combination.Materials = {GUID::Derive(GUID{}, "model-impostor-list-test/sparse")};
    failed.State = FarBakeState::Failed;
    failed.Match = {};
    failed.FileBytes = 0u;
    return {baked, failed};
}

Editor::ModelImpostorList ListOfOne(const GUID& model, const Editor::FarFormSummary& farForm)
{
    return Editor::BuildModelImpostorList(model, true, std::vector<Editor::FarFormSummary>{farForm}, nullptr,
                                          std::nullopt);
}

// The caption that the list of `model` gives the atlas of its selected impostor, the first of `farForms`.
std::string SelectedCaptionOf(const GUID& model, const std::vector<Editor::FarFormSummary>& farForms)
{
    return Editor::BuildModelImpostorList(model, true, farForms, nullptr, std::nullopt).SelectedCaption;
}

} // namespace

// The far mark is written by the model placement path: Add Component does not list it.
TEST(FarRepresentationMark, AddComponentDoesNotListTheFarMark)
{
    const std::vector<ECS::ComponentTypeId> addable = ECS::ComponentFactory::RegisteredTypes();
    EXPECT_EQ(std::count(addable.begin(), addable.end(), ECS::GetComponentTypeId<Components::FarRepresentation>()), 0);
}

// The far mark has no Inspector section, as the prefab instance's mark has none.
TEST(FarRepresentationMark, TheInspectorShowsNoSectionForTheFarMark)
{
    Editor::RegisterFarRepresentationMark();
    Editor::EditorComponentTraits traits;
    ASSERT_TRUE(Editor::EditorComponentTraitsRegistry::Get().TryGet(
        ECS::GetComponentTypeId<Components::FarRepresentation>(), traits));
    EXPECT_TRUE(traits.HideInInspector);
}

class FarPlacementTrackerTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        InitializeEngine();
        if (HasFatalFailure())
            return;
        m_Device = SharedHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        auto& engine = EngineCore::GetInstance();
        ASSERT_TRUE(m_Services.Initialize(m_Device));
        m_Bake = std::make_unique<Editor::FarRepresentationBakeService>(m_Services, engine.GetAssetManager());
        m_Tracker = std::make_unique<Editor::FarPlacementTracker>(*m_Bake, m_Services, engine.GetAssetManager());
        m_Results = std::make_unique<Engine::Renderer::FarPlacementResults>(m_Services.GetMeshGPURegistry(),
                                                                            engine.GetAssetManager());
        Engine::Renderer::EnableFarPlacementLifecycleEvents(m_World);
    }

    void TearDown() override
    {
        m_Tracker.reset();
        m_Results.reset();
        m_Bake.reset();
        if (!m_Device)
            return;
        m_Services.Shutdown();
    }

    // One editor frame: the commands land, the lifecycle window turns, the world's results update, and then the
    // tracker, as the world's schedule and the render graph tick run them.
    void Frame()
    {
        ++m_Frames;
        m_World.ProcessCommands();
        m_World.SwapLifecycleEvents();
        m_Results->Update(m_World);
        m_Tracker->Update(m_World, *m_Results);
    }

    // Waits until `task` reaches a terminal state (Completed, Failed, or Cancelled) or `deadline` passes.
    // Shared state keeps the completion callbacks safe if the wait times out before the task finishes.
    static bool WaitForTaskUntil(JobSystem::TaskHandle task, std::chrono::steady_clock::time_point deadline)
    {
        if (!task.IsValid() || task.IsDone())
            return true;
        struct Signal
        {
            std::mutex Mutex;
            std::condition_variable Ready;
            bool Done = false;

            void Notify()
            {
                {
                    std::lock_guard<std::mutex> lock(Mutex);
                    Done = true;
                }
                Ready.notify_all();
            }
        };
        auto signal = std::make_shared<Signal>();
        task.OnComplete([signal] { signal->Notify(); });
        if (task.IsDone())
            return true;
        task.OnFailure([signal](const JobSystem::String&) { signal->Notify(); });
        if (task.IsDone())
            return true;
        std::unique_lock<std::mutex> lock(signal->Mutex);
        return signal->Ready.wait_until(lock, deadline, [&signal, &task] { return signal->Done || task.IsDone(); });
    }

    // Waits for the tracker's scene-read job to finish, then frames until the counted build ranks apply.
    // `timeout` bounds the wait only as a guard against a hang.
    bool SettleBuildCount(const GUID& model, std::chrono::milliseconds timeout = Tests::kHangGuard)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        bool applyPending = true;
        for (;;)
        {
            const JobSystem::TaskHandle task = Editor::FarPlacementTrackerTestAccess::SceneReadTask(*m_Tracker);
            if (task.IsValid() && !task.IsDone())
            {
                if (!WaitForTaskUntil(task, deadline))
                    return false;
            }
            const bool hadSceneRead = Editor::FarPlacementTrackerTestAccess::HasSceneRead(*m_Tracker);
            Frame();
            const Engine::Renderer::FarModelPlacements* placements = m_Results->PlacementsOf(model);
            if (placements && !placements->RankProvisional)
                return true;
            if (Editor::FarPlacementTrackerTestAccess::HasSceneRead(*m_Tracker))
            {
                if (std::chrono::steady_clock::now() >= deadline)
                    return false;
                applyPending = true;
                continue;
            }
            if (hadSceneRead)
            {
                applyPending = true;
                continue;
            }
            if (!applyPending)
                return false;
            applyPending = false;
        }
    }

    // First member: retires the shared device's releases after every other member has released its buffers.
    SharedDeviceReleaseRetirement m_ReleaseRetirement;
    Rendering::IDevice* m_Device = nullptr;
    Engine::Renderer::RenderServices m_Services;
    ECS::World m_World;
    std::unique_ptr<Editor::FarRepresentationBakeService> m_Bake;
    std::unique_ptr<Engine::Renderer::FarPlacementResults> m_Results;
    std::unique_ptr<Editor::FarPlacementTracker> m_Tracker;
    uint64 m_Frames = 0;
};

// The model's list and the service's tick read the results that the primary world's schedule shares.
TEST_F(FarPlacementTrackerTest, TheServiceReadsTheResultsOfThePrimaryWorld)
{
    // The editor's rendering loop makes the primary world; this suite runs no loop, so the test makes it.
    ECS::World* primary = EngineCore::GetInstance().EnsurePrimaryWorld();
    ASSERT_NE(primary, nullptr);
    Editor::RenderGraphTickRegistry ticks;
    Editor::FarRepresentationEditorService service(m_Services, ticks, EngineCore::GetInstance().GetAssetManager());
    primary->SetSingleton(Engine::Renderer::FarPlacementResultsState{});
    EXPECT_EQ(service.Results(), nullptr) << "no schedule shared results yet";

    primary->SetSingleton(Engine::Renderer::FarPlacementResultsState{m_Results.get()});
    EXPECT_EQ(service.Results(), m_Results.get());
    primary->SetSingleton(Engine::Renderer::FarPlacementResultsState{});
}

// On an unwind path where RenderServices dies before the editor service registry stops and
// Release never ran, neither the service nor its baker may read freed RenderServices storage.
namespace
{
struct alignas(Engine::Renderer::RenderServices) PoisonedRenderServicesStorage
{
    std::byte Bytes[sizeof(Engine::Renderer::RenderServices)];
};

// Starts a FarRepresentationEditorService against heap storage holding a live RenderServices,
// then shuts down, destroys and 0xDD-poisons that RenderServices without running ReleaseAll.
std::unique_ptr<Editor::FarRepresentationEditorService> StartServiceThenPoisonRenderServices(
    Rendering::IDevice* device, Editor::RenderGraphTickRegistry& ticks,
    std::unique_ptr<PoisonedRenderServicesStorage>& storage)
{
    storage = std::make_unique<PoisonedRenderServicesStorage>();
    auto* services = new (storage->Bytes) Engine::Renderer::RenderServices();
    if (!services->Initialize(device))
    {
        services->~RenderServices();
        return nullptr;
    }
    auto service = std::make_unique<Editor::FarRepresentationEditorService>(
        *services, ticks, EngineCore::GetInstance().GetAssetManager());
    services->Shutdown();
    services->~RenderServices();
    std::memset(storage->Bytes, 0xDD, sizeof(storage->Bytes));
    return service;
}
} // namespace

TEST_F(FarPlacementTrackerTest, TheServiceDestroysCleanlyAfterRenderServicesEndsWithoutRelease)
{
    Editor::RenderGraphTickRegistry ticks;
    std::unique_ptr<PoisonedRenderServicesStorage> storage;
    auto service = StartServiceThenPoisonRenderServices(m_Device, ticks, storage);
    ASSERT_NE(service, nullptr);
    ASSERT_EQ(Editor::FarRepresentationEditorService::Find(), service.get());

    service.reset();
    EXPECT_EQ(Editor::FarRepresentationEditorService::Find(), nullptr);
    // The destructor unregistered its tick, so draining ReleaseAll does not call the destroyed service.
    ticks.ReleaseAll();
}

// If the tick registry runs ReleaseAll after RenderServices has already been destroyed, Release
// skips the feature map and tears down the baker without reading freed RenderServices storage.
TEST_F(FarPlacementTrackerTest, TheServiceReleaseSkipsRenderServicesAfterRenderServicesEnds)
{
    Editor::RenderGraphTickRegistry ticks;
    std::unique_ptr<PoisonedRenderServicesStorage> storage;
    auto service = StartServiceThenPoisonRenderServices(m_Device, ticks, storage);
    ASSERT_NE(service, nullptr);

    ticks.ReleaseAll();
    EXPECT_EQ(service->Bake().Baker(), nullptr);
    service.reset();
    EXPECT_EQ(Editor::FarRepresentationEditorService::Find(), nullptr);
}

// Once RenderServices publishes death through its lifetime token, destroying the service skips
// unregistering the baker's card submesh without blocking on a poisoned registry lock.
TEST_F(FarPlacementTrackerTest, TheBakerSkipsUnregisterWhenLifetimeTokenTurnsFalse)
{
    Engine::Renderer::RenderServices services;
    ASSERT_TRUE(services.Initialize(m_Device));
    const size_t entriesBefore = services.GetMeshGPURegistry().GetEntryCount();
    Editor::RenderGraphTickRegistry ticks;
    auto service = std::make_unique<Editor::FarRepresentationEditorService>(
        services, ticks, EngineCore::GetInstance().GetAssetManager());
    ASSERT_EQ(services.GetMeshGPURegistry().GetEntryCount(), entriesBefore + 1u);

    const std::shared_ptr<std::atomic<bool>> alive = services.LifetimeToken().lock();
    ASSERT_NE(alive, nullptr);
    alive->store(false, std::memory_order_release);
    service.reset();
    EXPECT_EQ(services.GetMeshGPURegistry().GetEntryCount(), entriesBefore + 1u);

    alive->store(true, std::memory_order_release);
    services.Shutdown();
}

// While RenderServices is still alive, destroying the service still clears FarFormRenderFeature's
// file locator and unregisters the baker's card submesh.
TEST_F(FarPlacementTrackerTest, TheServiceClearsItsLocatorAndBakerCardWhileRenderServicesLives)
{
    const size_t entriesBefore = m_Services.GetMeshGPURegistry().GetEntryCount();
    Editor::RenderGraphTickRegistry ticks;
    struct alignas(Editor::FarRepresentationEditorService) AlignedService
    {
        std::byte Bytes[sizeof(Editor::FarRepresentationEditorService)];
    };
    auto serviceStorage = std::make_unique<AlignedService>();
    auto* service = new (serviceStorage->Bytes) Editor::FarRepresentationEditorService(
        m_Services, ticks, EngineCore::GetInstance().GetAssetManager());
    EXPECT_EQ(m_Services.GetMeshGPURegistry().GetEntryCount(), entriesBefore + 1u);

    auto* farForms = m_Services.GetFeature<Engine::Renderer::FarFormRenderFeature>();
    ASSERT_NE(farForms, nullptr);

    service->~FarRepresentationEditorService();
    std::memset(serviceStorage->Bytes, 0xDD, sizeof(serviceStorage->Bytes));
    EXPECT_EQ(m_Services.GetMeshGPURegistry().GetEntryCount(), entriesBefore);

    FarPlacementResult admitted{};
    admitted.Model = GUID::Derive(GUID{}, "far-service-locator-clear/model");
    admitted.Identity = 1u;
    admitted.Admitted = true;
    const std::pair<ECS::EntityHandle, FarPlacementResult> named[] = {{ECS::EntityHandle{}, admitted}};
    constexpr uint64 kTestWorldId = 0x9327u;
    farForms->SetNamedFarForms(kTestWorldId, named);
    farForms->Update(m_Services);
    farForms->ForgetWorld(kTestWorldId);
    farForms->Update(m_Services);
}

// The Always ship rule of one folder of a source, set in the source's asset database and cleared at the end of the
// scope: a rule whose folder is gone stops the next build's rule read.
class ScopedAlwaysFolderRule
{
public:
    ScopedAlwaysFolderRule(std::string sourceAlias, std::string folder)
        : m_SourceAlias(std::move(sourceAlias)), m_Folder(std::move(folder))
    {
        m_Set = Registry().SetSourceFolderShipRule(m_SourceAlias, m_Folder, "always");
    }
    ~ScopedAlwaysFolderRule()
    {
        if (m_Set)
            Registry().ClearSourceFolderShipRule(m_SourceAlias, m_Folder);
    }
    ScopedAlwaysFolderRule(const ScopedAlwaysFolderRule&) = delete;
    ScopedAlwaysFolderRule& operator=(const ScopedAlwaysFolderRule&) = delete;

    bool IsSet() const { return m_Set; }

private:
    static AssetRegistry& Registry() { return EngineCore::GetInstance().GetAssetManager().GetRegistry(); }

    std::string m_SourceAlias;
    std::string m_Folder;
    bool m_Set = false;
};

// A resident tree of two submeshes, Bark and Leaves, placed through the model placement path. The model is a file
// of a source with a store of its own, so the test can set its Impostor switch; the switch starts On.
class FarTreeTrackerTest : public FarPlacementTrackerTest
{
  protected:
    static constexpr uint32 kBark = 0;
    static constexpr uint32 kLeaves = 1;

    static void SetUpTestSuite()
    {
        InitializeEngine();
        s_Root = TestUtils::MakeUniqueTempDirectory("far-tree-tracker-test");
        std::filesystem::create_directories(s_Root);
        AssetSourceDesc source{};
        source.Alias = "fartreetracker";
        source.Root = s_Root;
        source.AuthoritativeDbFile = s_Root / "AssetDatabase.assetdb";
        ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().RegisterSource(source));
    }

    static void TearDownTestSuite()
    {
        EditorTesting::UnmountAssetSource("fartreetracker");
        std::error_code error;
        std::filesystem::remove_all(s_Root, error);
    }

    void SetUp() override
    {
        FarPlacementTrackerTest::SetUp();
        if (IsSkipped() || HasFatalFailure())
            return;
        const std::string name = ::testing::UnitTest::GetInstance()->current_test_info()->name();
        m_ModelPath = s_Root / (name + ".obj");
        std::ofstream(m_ModelPath) << "o tree\n";
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        m_ModelGuid = assets.ResolveAssetGuid(m_ModelPath);
        ASSERT_FALSE(m_ModelGuid.IsNull());
        m_Model = MakeShared<ModelAsset>(m_ModelGuid, m_ModelPath.string());
        Vector<Mesh> meshes;
        meshes.push_back(Triangle("Bark"));
        meshes.push_back(Triangle("Leaves"));
        m_Model->SetMeshesForTest(std::move(meshes));
        assets.RegisterLoadedAsset(m_ModelGuid, m_Model);
        SetImpostor(true);
    }

    void TearDown() override
    {
        m_Frame.reset();
        FarPlacementTrackerTest::TearDown();
    }

    void SetImpostor(bool on)
    {
        AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
        LodAssetSettings settings = LodAssetSettings::Load(registry, m_ModelPath);
        settings.Impostor = on;
        ASSERT_TRUE(settings.Save(registry, m_ModelPath));
    }

    static Mesh Triangle(const char* name)
    {
        Mesh mesh;
        mesh.Name = name;
        mesh.Vertices.resize(3);
        mesh.Vertices[1].Position[0] = 1.0f;
        mesh.Vertices[2].Position[1] = 1.0f;
        mesh.Indices = {0u, 1u, 2u};
        return mesh;
    }

    static GUID Material(const std::string& name) { return GUID::Derive(GUID{}, "far-tree-tracker-test/" + name); }

    // Places the tree with the bark and leaves materials given; the placement path marks its root.
    ECS::EntityHandle PlaceTree(const GUID& bark, const GUID& leaves)
    {
        const auto placed =
            Engine::Renderer::ModelEntityFactory::CreateFromModel(m_Services, m_World, *m_Model, m_ModelGuid, "Tree");
        EXPECT_TRUE(placed.rootEntity.IsValid());
        for (ECS::EntityHandle part : placed.submeshEntities)
            Renderer(part).materialAssetGuid.Set(SubmeshOf(part) == kBark ? bark : leaves);
        m_World.ProcessCommands();
        return placed.rootEntity;
    }

    // A second part under `root` that draws the leaves of `root`'s placement with `material`.
    ECS::EntityHandle AddLeavesPart(ECS::EntityHandle root, const GUID& material,
                                    Components::ShadowCasting shadow = Components::ShadowCasting::On)
    {
        Components::MeshRenderer renderer = *m_World.GetComponent<Components::MeshRenderer>(PartOf(root, kLeaves));
        renderer.materialAssetGuid.Set(material);
        renderer.shadowCasting = shadow;
        ECS::Entity part = m_World.Create();
        part.Set(Components::Transform{});
        part.Set(Components::Parent{root});
        part.Set(renderer);
        m_World.ProcessCommands();
        return part.GetHandle();
    }

    // The part of the placement at `root` that draws `submesh`.
    ECS::EntityHandle PartOf(ECS::EntityHandle root, uint32 submesh)
    {
        for (const Engine::Renderer::FarPlacementParts& placement :
             Engine::Renderer::GatherFarPlacements(m_World, EveryModel).Placements)
            if (placement.Root == root)
                for (ECS::EntityHandle part : placement.Parts)
                    if (SubmeshOf(part) == submesh)
                        return part;
        ADD_FAILURE() << "no part draws submesh " << submesh;
        return {};
    }

    uint32 SubmeshOf(ECS::EntityHandle part)
    {
        const uint64 handle = m_World.GetComponent<Components::MeshRenderer>(part)->meshGpuHandleId;
        return handle == static_cast<uint64>(m_Services.GetMeshGPURegistry().FindHandle({m_ModelGuid, kBark})) ? kBark
                                                                                                                : kLeaves;
    }

    Components::MeshRenderer& Renderer(ECS::EntityHandle part)
    {
        return *m_World.GetComponentForWrite<Components::MeshRenderer>(part);
    }

    Editor::ModelImpostorList List()
    {
        return Editor::BuildModelImpostorList(m_ModelGuid, true, m_Bake->SummariesOf(m_ModelGuid), m_Results.get(),
                                              std::nullopt);
    }

    // A registered material of the standard surface, built from the staged shaders, for the bark; null on a failure.
    GUID RegisterBark(const std::string& name = "registered-bark")
    {
        const std::filesystem::path shaders = TestPaths::StagedRenderingShadersDir();
        EXPECT_TRUE(std::filesystem::exists(shaders)) << shaders.string();
        Rendering::MaterialBuildContext context{};
        context.AdapterShaderDir = shaders;
        context.CacheRoot = s_Root / "ShaderCache";
        context.IncludeDirs = {shaders};
        m_Services.Materials().SetMaterialBuildContext(context);
        MaterialDocument document{};
        document.materialName = "FarBark";
        document.lightingModel = "StandardPBR";
        document.surfaceShader = "Surfaces/standard_pbr.glsl";
        const GUID bark = Material(name);
        return m_Services.Materials().RegisterMaterialFromDocument(bark, document) ? bark : GUID::Null();
    }

    // The editor's far form folder of the tree; empty when the tree's source has no cache.
    std::filesystem::path FarFolder() const
    {
        const std::optional<std::filesystem::path> file =
            EditorFarFormFile(EngineCore::GetInstance().GetAssetManager(), m_ModelGuid, FarFormKey{});
        return file ? file->parent_path() : std::filesystem::path{};
    }

    // The files of the tree's far forms in `folder`, whatever their extension; the trees of other tests have other GUIDs.
    Vector<std::filesystem::path> FilesOfTheTree(const std::filesystem::path& folder) const
    {
        Vector<std::filesystem::path> files;
        std::error_code error;
        for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(folder, error))
            if (entry.path().filename().string().starts_with(m_ModelGuid.ToString()))
                files.push_back(entry.path());
        return files;
    }

    // The far form folder of the tree with no file of the tree in it, when the folder is temporary: a run of the suite
    // before this one leaves files of the same tree, whose GUID follows the test's name.
    std::filesystem::path EmptiedFarFolder() const
    {
        const std::filesystem::path folder = FarFolder();
        std::error_code error;
        if (IsTemporary(folder))
            for (const std::filesystem::path& file : FilesOfTheTree(folder))
                std::filesystem::remove(file, error);
        return folder;
    }

    // Asks for the tree's far form drawn with `combination`, bakes it now, and runs frames until it is baked; false when
    // it is not.
    bool BakeTree(const FarCombination& combination)
    {
        m_Bake->Ask(m_ModelGuid, combination);
        m_Bake->BakeNow(ComputeFarIdentityHash(m_ModelGuid, combination));
        RunUntilSettled(combination);
        const Editor::FarFormSummary summary = m_Bake->Summary(m_ModelGuid, combination);
        EXPECT_EQ(summary.State, FarBakeState::Baked) << summary.Failure;
        return summary.State == FarBakeState::Baked;
    }

    // An edit of the tree's source: every far form of the tree is asked for again under a new Source row.
    void EditTheTree()
    {
        m_Model->SetSourceContentHashForTest(m_Model->GetSourceContentHash() + 1u);
        EngineCore::GetInstance().GetAssetManager().GetEventDispatcher().DispatchEvent(
            AssetEvents::AssetReloaded(m_ModelGuid, AssetType::Model, ""));
    }

    // The undo of EditTheTree: every far form of the tree is asked for again under its earlier Source row.
    void UndoTheEdit()
    {
        m_Model->SetSourceContentHashForTest(m_Model->GetSourceContentHash() - 1u);
        EngineCore::GetInstance().GetAssetManager().GetEventDispatcher().DispatchEvent(
            AssetEvents::AssetReloaded(m_ModelGuid, AssetType::Model, ""));
    }

    // One Update of the bake service while its baker has nothing to bake, so the frame records nothing and the call
    // waits on no job: it runs while every worker of the job system is held.
    void UpdateWithAnIdleBaker() { m_Bake->DeclareFrame(Frames().Frame); }

    FarBakeState StateOf(const FarCombination& combination) const
    {
        return m_Bake->Summary(m_ModelGuid, combination).State;
    }

    // Puts the placement at `root` at `position` with no turn and no scale, as the transform hierarchy resolves it.
    void PlaceRootAt(ECS::EntityHandle root, const Mathematics::Vector3& position)
    {
        Components::WorldTransform* pose = m_World.GetComponentForWrite<Components::WorldTransform>(root);
        ASSERT_NE(pose, nullptr);
        pose->Position = Mathematics::WorldPosition::FromVector3(position);
        pose->Basis = Mathematics::Matrix3x3::FromRows({1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f});
        pose->Version = 1u;
    }

    // A Scene view whose eye is at `eye`, 60 degrees of vertical field; its height falls back to 1080 rows.
    Rendering::ViewId AddSceneView(const Mathematics::Vector3& eye)
    {
        m_Camera = m_Services.Views().AllocateCamera("FarNeedTest.Camera");
        const Rendering::ViewId view =
            m_Services.Views().AllocateView("FarNeedTest.View", m_Camera, Rendering::ViewPurpose::EditorScene);
        MoveEye(eye);
        return view;
    }

    void MoveEye(const Mathematics::Vector3& eye)
    {
        constexpr float kNear = 0.1f;
        constexpr float kFar = 10000.0f;
        Rendering::CameraData camera{};
        camera.view = Mathematics::Matrix4x4::Identity();
        camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(std::numbers::pi_v<float> / 3.0f, 16.0f / 9.0f, kNear,
                                                                 kFar);
        camera.viewProj = camera.proj;
        Engine::Renderer::SetCameraEye(camera, Mathematics::WorldPosition::FromVector3(eye));
        m_Services.Views().SetCameraData(m_Camera, camera, {kNear, kFar});
    }

    void RemoveSceneView(Rendering::ViewId view)
    {
        m_Services.Views().ReleaseView(view);
        m_Services.Views().ReleaseCamera(m_Camera);
    }

    // Editor frames, the world's and the bake service's, while `pending` holds.
    void RunEditorFramesWhile(const std::function<bool()>& pending)
    {
        RunBakeFramesWhile(
            [this, &pending]
            {
                Frame();
                return pending();
            });
    }

    Rendering::CameraId m_Camera = 0;

    // The one far form of a build of `scene`, once the build's preparation is done; empty when it is not.
    FarFormBuildInput PrepareTheBuildOf(const std::filesystem::path& scene)
    {
        Editor::FarBuildBake preparation(*m_Bake, m_Services, EngineCore::GetInstance().GetAssetManager(),
                                         {scene.generic_string()}, "fartreetracker", s_Root);
        RunBakeFramesWhile(
            [&preparation]
            {
                preparation.Update();
                return !preparation.IsDone();
            });
        EXPECT_TRUE(preparation.IsDone()) << preparation.Progress();
        EXPECT_EQ(preparation.FarForms().size(), 1u);
        return preparation.IsDone() && preparation.FarForms().size() == 1u ? preparation.FarForms()[0]
                                                                           : FarFormBuildInput{};
    }

    // A frame predicate: true while the preview of `combination` is `shown`, with `version` the service's version at
    // that frame. On the frame that changes the preview, `moved` says whether that frame moved the version.
    bool PreviewStays(const FarCombination& combination, const std::string& shown, uint64& version, bool& moved) const
    {
        if (m_Bake->Summary(m_ModelGuid, combination).Preview.Name == shown)
        {
            version = m_Bake->GetVersion();
            return true;
        }
        moved = m_Bake->GetVersion() != version;
        return false;
    }

    // Destroys the bake service, which waits for every job it sent, so each removal sent so far has run.
    void EndTheServiceAndItsJobs()
    {
        m_Tracker.reset();
        m_Bake.reset();
    }

    static std::filesystem::path ResolvedForCompare(const std::filesystem::path& path)
    {
        return path.empty()
                   ? std::filesystem::path{}
                   : FoldPathCase(NormalizeDirectory(FileSystem::PathAsOnDisk(path)), kResolvedPathLetterCase);
    }

    // True for a folder under the suite's source root or the process's temporary folder, where the test source's
    // cache lives; never a user's data folder.
    static bool IsTemporary(const std::filesystem::path& folder)
    {
        if (folder.empty())
            return false;
        const std::filesystem::path resolved = ResolvedForCompare(folder);
        if (!RelativePathUnderRoot(resolved, ResolvedForCompare(s_Root)).empty())
            return true;
        std::error_code error;
        const std::filesystem::path temporaryRoot = std::filesystem::temp_directory_path(error);
        return !error && !RelativePathUnderRoot(resolved, ResolvedForCompare(temporaryRoot)).empty();
    }

    static std::string Names(const Vector<std::filesystem::path>& files)
    {
        std::string names;
        for (const std::filesystem::path& file : files)
            names += file.filename().string() + "\n";
        return names;
    }

    // The test's one render graph frame and the index of its next frame, as one editor window has them; a bake that
    // spans several calls of RunBakeFramesWhile reads back the strips of one frame.
    struct BakeFrames
    {
        explicit BakeFrames(Rendering::IDevice* device)
            : Persistent(device), Transient(device), Ring(device, 2, 1u << 20),
              Frame(device, &Persistent, &Transient, &Ring)
        {
        }
        Rendering::RenderGraph::RGResourcePool Persistent;
        Rendering::RenderGraph::RGTransientPool Transient;
        Rendering::RenderGraph::RGUploadRing Ring;
        Rendering::RenderGraph::RGFrame Frame;
        uint64_t Next = 0;
    };

    BakeFrames& Frames()
    {
        if (!m_Frame)
            m_Frame = std::make_unique<BakeFrames>(m_Device);
        return *m_Frame;
    }

    // One editor frame that drives the bake service as the far form service's tick does.
    void RunBakeFrame()
    {
        BakeFrames& frames = Frames();
        EngineCore::GetInstance().GetAssetManager().Update();
        m_Services.Textures().FlushPendingUploads();
        frames.Frame.BeginFrame(frames.Next);
        m_Services.BeginWorldDrawFrame();
        m_Services.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(frames.Next));
        m_Services.Materials().FinalizeFrameBuffers();
        m_Bake->DeclareFrame(frames.Frame);
        frames.Frame.Execute();
        Rendering::OnFrameSubmittedReadbacksRG(frames.Frame, frames.Frame.SubmissionToken());
        m_Device->WaitForIdle();
        ++frames.Next;
    }

    // Bake frames while `pending` holds. A state that does not end fails the test at the hang guard.
    void RunBakeFramesWhile(const std::function<bool()>& pending)
    {
        EXPECT_TRUE(Tests::HoldsBeforeHangGuard(
            [this, &pending]
            {
                if (!pending())
                    return true;
                RunBakeFrame();
                return false;
            }));
    }

    // Bake frames for `duration`, in which something that must not happen would happen.
    void RunBakeFramesFor(std::chrono::seconds duration)
    {
        const auto end = std::chrono::steady_clock::now() + duration;
        while (std::chrono::steady_clock::now() < end)
            RunBakeFrame();
    }

    // Frames until the far form of `combination` is baked or failed.
    void RunUntilSettled(const FarCombination& combination)
    {
        RunBakeFramesWhile(
            [this, &combination]
            {
                const FarBakeState state = m_Bake->Summary(m_ModelGuid, combination).State;
                return state != FarBakeState::Baked && state != FarBakeState::Failed;
            });
    }

    static std::filesystem::path s_Root;
    std::unique_ptr<BakeFrames> m_Frame;
    std::filesystem::path m_ModelPath;
    GUID m_ModelGuid;
    SharedPtr<ModelAsset> m_Model;
};

std::filesystem::path FarTreeTrackerTest::s_Root;

// A placement of a model whose Impostor switch is off has its mark, and asks for nothing.
TEST_F(FarTreeTrackerTest, AMarkedPlacementOfAModelWithImpostorOffAsksForNothing)
{
    SetImpostor(false);
    const ECS::EntityHandle root = PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    Frame();
    ASSERT_TRUE(m_World.HasComponent<Components::FarRepresentation>(root));
    EXPECT_EQ(m_Results->Find(root), nullptr);
    EXPECT_EQ(m_Results->PlacementsOf(m_ModelGuid), nullptr);
    EXPECT_TRUE(m_Bake->SummariesOf(m_ModelGuid).empty());
}

// A model that the registry learns of after its placement was made, from a mounted store that turns its switch
// on: the placement is followed on the next frame, with no kv write.
TEST_F(FarTreeTrackerTest, AModelRegisteredAfterItsPlacementIsFollowedOnceItsStoreTurnsImpostorOn)
{
    constexpr std::string_view kAlias = "fartreelate";
    constexpr std::string_view kFile = "late.obj";
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("far-tree-tracker-late")};
    std::ofstream(folder.Path() / kFile) << "o tree\n";
    const GUID late = AssetRegistry::DeriveGuidForSourcePath(kAlias, kFile);
    ASSERT_FALSE(late.IsNull());
    AssetDatabase::AssetStore_TextJsonl store(nullptr);
    AssetDatabase::AssetRecord record;
    record.path = std::string(kFile);
    record.guid = late;
    record.type = AssetType::Model;
    record.typeId = "Model";
    record.kv[kLodImpostorMetaKey] = "1";
    store.UpsertAsset(record, nullptr);
    const std::filesystem::path database = folder.Path() / "AssetDatabase.assetdb";
    ASSERT_TRUE(store.SaveToFile(database, nullptr));

    auto model = MakeShared<ModelAsset>(late, (folder.Path() / kFile).string());
    Vector<Mesh> meshes;
    meshes.push_back(Triangle("Bark"));
    meshes.push_back(Triangle("Leaves"));
    model->SetMeshesForTest(std::move(meshes));
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    assets.RegisterLoadedAsset(late, model);
    const auto placed = Engine::Renderer::ModelEntityFactory::CreateFromModel(m_Services, m_World, *model, late, "Late");
    ASSERT_TRUE(placed.rootEntity.IsValid());
    Frame();
    Frame();
    ASSERT_EQ(m_Results->Find(placed.rootEntity), nullptr) << "the registry does not hold the model yet";

    AssetSourceDesc source{};
    source.Alias = std::string(kAlias);
    source.Root = folder.Path();
    source.AuthoritativeDbFile = database;
    ASSERT_TRUE(assets.RegisterSource(source));
    Frame();
    EXPECT_NE(m_Results->Find(placed.rootEntity), nullptr);
    EditorTesting::UnmountAssetSource(kAlias);
}

// The switch set after a placement was made reaches it on the next frame, with no new mark.
TEST_F(FarTreeTrackerTest, TurningImpostorOnReachesAPlacementMadeBeforeIt)
{
    SetImpostor(false);
    const ECS::EntityHandle root = PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    Frame();
    ASSERT_EQ(m_Results->Find(root), nullptr);

    SetImpostor(true);
    Frame();
    const FarPlacementResult* status = m_Results->Find(root);
    ASSERT_NE(status, nullptr);
    EXPECT_EQ(status->Placement.State, FarPlacementState::Formed);
    EXPECT_EQ(m_Bake->SummariesOf(m_ModelGuid).size(), 1u);
}

// The switch turned off: the model's impostors leave the index on the next frame.
TEST_F(FarTreeTrackerTest, TurningImpostorOffDropsTheModelsImpostorsFromTheIndex)
{
    const ECS::EntityHandle root = PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    Frame();
    ASSERT_EQ(m_Bake->SummariesOf(m_ModelGuid).size(), 1u);

    SetImpostor(false);
    Frame();
    EXPECT_TRUE(m_Bake->SummariesOf(m_ModelGuid).empty());
    EXPECT_EQ(m_Results->Find(root), nullptr);
}

// A part's new material forms the new combination; the bake service asks for it and forgets the old one.
TEST_F(FarTreeTrackerTest, APartsNewMaterialAsksForTheNewCombinationAndForgetsTheOld)
{
    const ECS::EntityHandle root = PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    Frame();
    ASSERT_EQ(m_Bake->SummariesOf(m_ModelGuid).size(), 1u);

    Renderer(PartOf(root, kBark)).materialAssetGuid.Set(Material("stone"));
    Frame();
    const FarPlacementResult* status = m_Results->Find(root);
    ASSERT_NE(status, nullptr);
    ASSERT_EQ(status->Placement.State, FarPlacementState::Formed);
    EXPECT_EQ(status->Placement.Combination, (FarCombination{{Material("stone"), Material("leaves")}}));
    const Vector<Editor::FarFormSummary> summaries = m_Bake->SummariesOf(m_ModelGuid);
    ASSERT_EQ(summaries.size(), 1u);
    EXPECT_EQ(summaries[0].Combination, status->Placement.Combination);
}

// A material and a model reload reach the impostors that read them: each is asked for again.
TEST_F(FarTreeTrackerTest, AReloadAsksAgainForTheFarFormsItReaches)
{
    const ECS::EntityHandle root = PlaceTree(Material("bark"), Material("leaves"));
    PlaceTree(Material("stone"), Material("leaves"));
    Frame();
    Frame();
    const FarCombination barked{{Material("bark"), Material("leaves")}};
    const FarCombination stoned{{Material("stone"), Material("leaves")}};
    ASSERT_NE(m_Results->Find(root), nullptr);
    // Neither material exists, so each request fails and stays failed until an asset changes.
    ASSERT_EQ(m_Bake->Summary(m_ModelGuid, barked).State, FarBakeState::Failed);
    ASSERT_EQ(m_Bake->Summary(m_ModelGuid, stoned).State, FarBakeState::Failed);

    AssetEventDispatcher& events = EngineCore::GetInstance().GetAssetManager().GetEventDispatcher();
    events.DispatchEvent(AssetEvents::AssetReloaded(Material("stone"), AssetType::Material, ""));
    EXPECT_EQ(m_Bake->Summary(m_ModelGuid, barked).State, FarBakeState::Failed) << "the bark impostor reads no stone";
    EXPECT_EQ(m_Bake->Summary(m_ModelGuid, stoned).State, FarBakeState::Queued) << "a material reload";

    events.DispatchEvent(AssetEvents::AssetReloaded(m_ModelGuid, AssetType::Model, ""));
    EXPECT_EQ(m_Bake->Summary(m_ModelGuid, barked).State, FarBakeState::Queued) << "a model reload";
}

// The far forms are baked for the project's LOD settings. A change of them that holds for the service's settle
// interval asks again for every held far form; a change that is undone within it, as a slider dragged and let back,
// asks for nothing.
TEST_F(FarTreeTrackerTest, AChangeOfTheLodSettingsAsksAgainForEveryHeldFarFormOnceItHolds)
{
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    ASSERT_TRUE(IsTemporary(EmptiedFarFolder()));
    const FarCombination combination{{bark, bark}};
    PlaceRootAt(PlaceTree(bark, bark), {0.0f, 0.0f, 0.0f});
    RunEditorFramesWhile([this, &combination] { return StateOf(combination) == FarBakeState::Queued; });
    ASSERT_EQ(StateOf(combination), FarBakeState::WaitingToBeSeenFar);
    const auto holds = Editor::FarRepresentationBakeService::kSettingsSettleInterval + std::chrono::milliseconds(100);
    Engine::Renderer::ViewLodPolicy& policy = m_Services.GetViewLodPolicy();
    const float limit = policy.GetDensityBudget();
    const float budgetPx = m_Services.GetLODErrorBudgetPx();

    policy.SetDensityBudget(0.5f * limit);
    UpdateWithAnIdleBaker();
    policy.SetDensityBudget(limit);
    UpdateWithAnIdleBaker();
    std::this_thread::sleep_for(holds);
    UpdateWithAnIdleBaker();
    EXPECT_EQ(StateOf(combination), FarBakeState::WaitingToBeSeenFar) << "a change undone within the interval asked";

    policy.SetDensityBudget(0.5f * limit);
    m_Services.SetLODErrorBudgetPx(2.0f * budgetPx);
    UpdateWithAnIdleBaker();
    EXPECT_EQ(StateOf(combination), FarBakeState::WaitingToBeSeenFar) << "the change asked before it held";
    std::this_thread::sleep_for(holds);
    UpdateWithAnIdleBaker();
    EXPECT_EQ(StateOf(combination), FarBakeState::Queued) << "the held far form was not asked for again";
    RunEditorFramesWhile([this, &combination] { return StateOf(combination) == FarBakeState::Queued; });
    EXPECT_EQ(StateOf(combination), FarBakeState::WaitingToBeSeenFar);
    policy.SetDensityBudget(limit);
    m_Services.SetLODErrorBudgetPx(budgetPx);
}

// A second change starts the wait again, so a slider dragged for longer than the interval asks once, at its end.
TEST_F(FarTreeTrackerTest, ASecondChangeOfTheLodSettingsStartsTheWaitAgain)
{
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    ASSERT_TRUE(IsTemporary(EmptiedFarFolder()));
    const FarCombination combination{{bark, bark}};
    PlaceRootAt(PlaceTree(bark, bark), {0.0f, 0.0f, 0.0f});
    RunEditorFramesWhile([this, &combination] { return StateOf(combination) == FarBakeState::Queued; });
    ASSERT_EQ(StateOf(combination), FarBakeState::WaitingToBeSeenFar);
    const auto holds = Editor::FarRepresentationBakeService::kSettingsSettleInterval + std::chrono::milliseconds(100);
    Engine::Renderer::ViewLodPolicy& policy = m_Services.GetViewLodPolicy();
    const float limit = policy.GetDensityBudget();

    policy.SetDensityBudget(0.5f * limit);
    UpdateWithAnIdleBaker();
    std::this_thread::sleep_for(holds);
    policy.SetDensityBudget(0.25f * limit);
    UpdateWithAnIdleBaker();
    EXPECT_EQ(StateOf(combination), FarBakeState::WaitingToBeSeenFar) << "a second change did not start the wait again";
    std::this_thread::sleep_for(holds);
    UpdateWithAnIdleBaker();
    EXPECT_EQ(StateOf(combination), FarBakeState::Queued) << "the second change was not asked for once it held";
    RunEditorFramesWhile([this, &combination] { return StateOf(combination) == FarBakeState::Queued; });
    policy.SetDensityBudget(limit);
}

// A far form asked for while a change waits is sent under the waiting value. When the change is undone and the old
// value holds, that far form is asked for again, and a far form sent under the old value is not.
TEST_F(FarTreeTrackerTest, AFarFormAskedForWhileAChangeWaitsIsAskedAgainWhenTheChangeIsUndone)
{
    const GUID bark = RegisterBark();
    const GUID other = RegisterBark("registered-other-bark");
    ASSERT_FALSE(bark.IsNull() || other.IsNull());
    ASSERT_TRUE(IsTemporary(EmptiedFarFolder()));
    const FarCombination first{{bark, bark}};
    const FarCombination second{{other, other}};
    PlaceRootAt(PlaceTree(bark, bark), {0.0f, 0.0f, 0.0f});
    RunEditorFramesWhile([this, &first] { return StateOf(first) == FarBakeState::Queued; });
    ASSERT_EQ(StateOf(first), FarBakeState::WaitingToBeSeenFar);
    const auto holds = Editor::FarRepresentationBakeService::kSettingsSettleInterval + std::chrono::milliseconds(100);
    Engine::Renderer::ViewLodPolicy& policy = m_Services.GetViewLodPolicy();
    const float limit = policy.GetDensityBudget();

    policy.SetDensityBudget(0.5f * limit);
    const auto changed = std::chrono::steady_clock::now();
    UpdateWithAnIdleBaker();
    PlaceRootAt(PlaceTree(other, other), {20.0f, 0.0f, 0.0f});
    RunEditorFramesWhile([this, &second] { return StateOf(second) != FarBakeState::WaitingToBeSeenFar; });
    ASSERT_EQ(StateOf(second), FarBakeState::WaitingToBeSeenFar) << "the second far form was not asked for";
    ASSERT_LT(std::chrono::steady_clock::now() - changed, Editor::FarRepresentationBakeService::kSettingsSettleInterval)
        << "the second far form was keyed after the change held, so this case cannot show the undo";
    policy.SetDensityBudget(limit);
    UpdateWithAnIdleBaker();
    std::this_thread::sleep_for(holds);
    UpdateWithAnIdleBaker();
    EXPECT_EQ(StateOf(second), FarBakeState::Queued) << "the far form sent under the undone value was not asked again";
    EXPECT_EQ(StateOf(first), FarBakeState::WaitingToBeSeenFar) << "the far form sent under the old value was asked";
    RunEditorFramesWhile([this, &second] { return StateOf(second) == FarBakeState::Queued; });
}

// Nine combinations pass the limit of 8. The rank is provisional until the build's count is read on a job,
// final once it settles, and provisional again after the tracker forgets the project.
TEST_F(FarTreeTrackerTest, TheLimitRanksProvisionallyUntilTheBuildCountSettles)
{
    Vector<ECS::EntityHandle> roots;
    for (int index = 0; index < 9; ++index)
        roots.push_back(PlaceTree(Material("bark" + std::to_string(index)), Material("leaves")));
    Frame();
    const Engine::Renderer::FarModelPlacements* placements = m_Results->PlacementsOf(m_ModelGuid);
    ASSERT_NE(placements, nullptr);
    EXPECT_TRUE(placements->RankProvisional) << "the count is not read on the first frame";
    EXPECT_EQ(placements->Refused.size(), 1u);
    EXPECT_TRUE(m_Results->Find(roots[0])->RankProvisional);

    const uint64 provisional = m_Results->GetVersion();
    ASSERT_TRUE(SettleBuildCount(m_ModelGuid)) << "the count's job never settled";
    EXPECT_GT(m_Results->GetVersion(), provisional);
    EXPECT_FALSE(m_Results->Find(roots[0])->RankProvisional);
    EXPECT_EQ(m_Results->PlacementsOf(m_ModelGuid)->Refused.size(), 1u);

    // The tracker drops the ranks at its next update, after the results updated; they rank again on the frame after.
    m_Tracker->Forget();
    Frame();
    Frame();
    EXPECT_TRUE(m_Results->PlacementsOf(m_ModelGuid)->RankProvisional) << "a forgotten project counts again";
}

// While every worker of the job system is held, settling the build count waits for the scene-read job itself without
// spinning frames, times out if the job stays held past its guard, and settles once the workers resume.
TEST_F(FarTreeTrackerTest, SettlingTheBuildCountWaitsForAHeldSceneReadJob)
{
    JobSystem::WorkStealingThreadPool& pool = EngineCore::GetInstance().GetJobSystem();
    if (pool.GetWorkerCount() == 0)
        GTEST_SKIP() << "the job system has no worker thread to hold";

    for (int index = 0; index < 9; ++index)
        PlaceTree(Material("bark" + std::to_string(index)), Material("leaves"));

    Tests::HeldWorkers held(pool);
    Frame();
    const Engine::Renderer::FarModelPlacements* placements = m_Results->PlacementsOf(m_ModelGuid);
    ASSERT_NE(placements, nullptr);
    ASSERT_TRUE(placements->RankProvisional);
    ASSERT_TRUE(Editor::FarPlacementTrackerTestAccess::HasSceneRead(*m_Tracker));
    ASSERT_FALSE(Editor::FarPlacementTrackerTestAccess::SceneReadTask(*m_Tracker).IsDone());

    const uint64 framesBeforeTimeout = m_Frames;
    EXPECT_FALSE(SettleBuildCount(m_ModelGuid, std::chrono::milliseconds(50)))
        << "a held scene-read job cannot settle before its timeout";
    EXPECT_EQ(m_Frames, framesBeforeTimeout) << "waiting for a held scene-read job must not spin frames";
    ASSERT_NE(m_Results->PlacementsOf(m_ModelGuid), nullptr);
    EXPECT_TRUE(m_Results->PlacementsOf(m_ModelGuid)->RankProvisional);

    std::thread release(
        [&held]
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            held.Release();
        });
    const bool settled = SettleBuildCount(m_ModelGuid);
    release.join();

    ASSERT_TRUE(settled) << "the count's job never settled after workers resumed";
    ASSERT_NE(m_Results->PlacementsOf(m_ModelGuid), nullptr);
    EXPECT_FALSE(m_Results->PlacementsOf(m_ModelGuid)->RankProvisional);
}

// The build's count of a written scene: each complete placement once, by its combination.
TEST_F(FarTreeTrackerTest, AWrittenSceneCountsItsPlacementsByCombination)
{
    PlaceTree(Material("bark"), Material("leaves"));
    PlaceTree(Material("bark"), Material("leaves"));
    PlaceTree(Material("stone"), Material("leaves"));
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("far-tree-tracker-test-scene")};
    const std::filesystem::path scene = folder.Path() / "count.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(m_World, scene));
    const Scene::SceneReadResult read = Scene::ReadSceneDocument(scene);
    ASSERT_TRUE(read);

    Vector<Engine::Renderer::FarCombinationCount> counts;
    Engine::Renderer::CountFarCombinations(read.Document, m_Services.GetMeshGPURegistry(),
                                           EngineCore::GetInstance().GetAssetManager(), counts);
    ASSERT_EQ(counts.size(), 2u);
    for (const Engine::Renderer::FarCombinationCount& count : counts)
    {
        EXPECT_EQ(count.Model, m_ModelGuid);
        EXPECT_EQ(count.Placements, count.Combination.Materials[kBark] == Material("bark") ? 2u : 1u);
    }
}

// The count of a written scene gives each combination its reach: the distance from its placement to the farthest corner
// of the box of the scene's entity positions, in the model's units.
TEST_F(FarTreeTrackerTest, AWrittenSceneGivesACombinationTheReachOfItsPlacement)
{
    PlaceTree(Material("bark"), Material("leaves"));
    for (const float z : {100.0f, -20.0f})
    {
        Components::Transform marker{};
        marker.Position = Mathematics::WorldPosition::FromVector3({0.0f, 0.0f, z});
        m_World.Create().Set(marker);
    }
    m_World.ProcessCommands();
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("far-tree-tracker-test-reach")};
    const std::filesystem::path scene = folder.Path() / "reach.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(m_World, scene));
    const Scene::SceneReadResult read = Scene::ReadSceneDocument(scene);
    ASSERT_TRUE(read);

    Vector<Engine::Renderer::FarCombinationCount> counts;
    Engine::Renderer::CountFarCombinations(read.Document, m_Services.GetMeshGPURegistry(),
                                           EngineCore::GetInstance().GetAssetManager(), counts);
    ASSERT_EQ(counts.size(), 1u);
    EXPECT_FLOAT_EQ(counts[0].Reach, 100.0f);
}

// The count places the scene in a world of its own, which ends with it.
TEST_F(FarTreeTrackerTest, TheCountOfASceneKeepsNoPointsOfItsSplines)
{
    const bool ownsSplines = !SplineECS::SplineService::IsInitialized();
    if (ownsSplines)
        SplineECS::SplineService::Initialize();
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("far-tree-tracker-test-spline")};
    const std::filesystem::path scene = folder.Path() / "path.scene";
    std::ofstream(scene) << "[scene name=\"Path\" version=1]\n[entity id=\"path\"]\n"
                            "Spline.pointCount = 2\nSpline.point1.position = (4, 0, 0)\n";
    const Scene::SceneReadResult read = Scene::ReadSceneDocument(scene);
    EXPECT_TRUE(read);

    const uint32 before = SplineECS::SplineService::Get().GetActiveSplineCount();
    Vector<Engine::Renderer::FarCombinationCount> counts;
    Engine::Renderer::CountFarCombinations(read.Document, m_Services.GetMeshGPURegistry(),
                                           EngineCore::GetInstance().GetAssetManager(), counts);
    EXPECT_EQ(SplineECS::SplineService::Get().GetActiveSplineCount(), before);
    if (ownsSplines)
        SplineECS::SplineService::Shutdown();
}

// Before a build, the impostors of the built platform's scenes bake: each far form once, with its placements in those
// scenes only, and with the current file that the cook step packs.
TEST_F(FarTreeTrackerTest, ABuildBakesTheImpostorsOfTheBuiltScenesWithTheirPlacementsThere)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no block encoder compiled in";
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("far-tree-tracker-test-build")};
    PlaceTree(bark, bark);
    PlaceTree(bark, bark);
    // An entity 1 km away: a camera there sees the trees below their switch size, so they can get far.
    constexpr float kFarEntityMeters = 1000.0f;
    Components::Transform farAway{};
    farAway.Position = Mathematics::WorldPosition::FromVector3({0.0f, 0.0f, kFarEntityMeters});
    m_World.Create().Set(farAway);
    m_World.ProcessCommands();
    const std::filesystem::path built = folder.Path() / "built.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(m_World, built));
    PlaceTree(bark, bark);
    const std::filesystem::path other = folder.Path() / "other.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(m_World, other));

    Editor::FarBuildBake preparation(*m_Bake, m_Services, EngineCore::GetInstance().GetAssetManager(),
                                     {built.generic_string()}, "fartreetracker", s_Root);
    RunBakeFramesWhile(
        [&preparation]
        {
            preparation.Update();
            return !preparation.IsDone();
        });
    ASSERT_TRUE(preparation.IsDone()) << preparation.Progress();
    ASSERT_EQ(preparation.FarForms().size(), 1u);
    const FarFormBuildInput& farForm = preparation.FarForms()[0];
    EXPECT_TRUE(farForm.Failure.empty()) << farForm.Failure;
    EXPECT_EQ(farForm.Combination, (FarCombination{{bark, bark}}));
    EXPECT_EQ(farForm.Placements, 2u) << "the placements of the scene that the build does not ship are not counted";
    FarMatchRecord match;
    EXPECT_EQ(ReadFarFormHeader(farForm.File, m_ModelGuid, farForm.Combination, nullptr, match), FarFormStatus::Hit);
}

// A built scene places a model whose Impostor switch is on and whose file does not load: the build gets a failed far
// form that names the model, so the build fails.
TEST_F(FarTreeTrackerTest, ABuildFailsAModelWithImpostorOnThatDoesNotLoad)
{
    const std::filesystem::path brokenPath = s_Root / "broken-model.obj";
    std::ofstream(brokenPath) << "o broken\n";
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const GUID broken = assets.ResolveAssetGuid(brokenPath);
    ASSERT_FALSE(broken.IsNull());
    LodAssetSettings settings = LodAssetSettings::Load(assets.GetRegistry(), brokenPath);
    settings.Impostor = true;
    ASSERT_TRUE(settings.Save(assets.GetRegistry(), brokenPath));
    std::filesystem::remove(brokenPath);

    ECS::Entity root = m_World.Create();
    root.Set(Components::Transform{});
    Components::FarRepresentation mark;
    mark.Model.Set(broken);
    root.Set(mark);
    ECS::Entity part = m_World.Create();
    part.Set(Components::Transform{});
    part.Set(Components::Parent{root.GetHandle()});
    Components::MeshRenderer renderer;
    renderer.modelAssetGuid.Set(broken);
    part.Set(renderer);
    m_World.ProcessCommands();
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("far-tree-tracker-test-broken")};
    const std::filesystem::path built = folder.Path() / "built.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(m_World, built));

    Editor::FarBuildBake preparation(*m_Bake, m_Services, assets, {built.generic_string()}, "fartreetracker", s_Root);
    RunBakeFramesWhile(
        [&preparation]
        {
            preparation.Update();
            return !preparation.IsDone();
        });
    ASSERT_TRUE(preparation.IsDone()) << preparation.Progress();
    ASSERT_EQ(preparation.FarForms().size(), 1u);
    EXPECT_EQ(preparation.FarForms()[0].Model, broken);
    EXPECT_EQ(preparation.FarForms()[0].Name, "broken-model.obj");
    EXPECT_EQ(preparation.FarForms()[0].Failure, "the model does not load. Fix its source file");
}

// The build asks for its bakes through the bake service's keyed requests: a far form that no placement asks for stays
// in the service through a placement update while the build holds it, and goes when the build ends.
TEST_F(FarTreeTrackerTest, ABuildHoldsItsBakeRequestWhileNoPlacementAsksForIt)
{
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    PlaceTree(bark, bark);
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("far-tree-tracker-test-hold")};
    const std::filesystem::path built = folder.Path() / "built.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(m_World, built));

    auto preparation = std::make_unique<Editor::FarBuildBake>(*m_Bake, m_Services,
                                                              EngineCore::GetInstance().GetAssetManager(),
                                                              Vector<std::string>{built.generic_string()},
                                                              "fartreetracker", s_Root);
    RunBakeFramesWhile(
        [this, &preparation]
        {
            preparation->Update();
            return m_Bake->SummariesOf(m_ModelGuid).empty() && !preparation->IsDone();
        });
    ASSERT_EQ(m_Bake->SummariesOf(m_ModelGuid).size(), 1u) << preparation->Progress();

    m_Bake->KeepOnly({});
    EXPECT_EQ(m_Bake->SummariesOf(m_ModelGuid).size(), 1u) << "no placement asks, but the build holds the far form";

    preparation.reset();
    EXPECT_TRUE(m_Bake->SummariesOf(m_ModelGuid).empty()) << "the build ended, and no placement asks";
}

// Cancel waits for no job: it returns while the build's read waits for a held worker, and the service waits for the
// read only when it ends.
TEST_F(FarTreeTrackerTest, CancelReturnsWhileTheBuildsReadIsHeld)
{
    Editor::RenderGraphTickRegistry ticks;
    auto service = std::make_unique<Editor::FarRepresentationEditorService>(
        m_Services, ticks, EngineCore::GetInstance().GetAssetManager());
    Tests::HeldWorkers held(EngineCore::GetInstance().GetJobSystem());
    service->PrepareBuild({"cancelled.scene"}, nullptr, nullptr);
    // A Cancel that waits for the read returns only after the hang guard let the workers go.
    std::promise<void> returned;
    std::atomic<bool> letGo{false};
    std::thread hangGuard(
        [&held, &letGo, cancelled = returned.get_future()]
        {
            if (Tests::IsReadyBeforeHangGuard(cancelled))
                return;
            letGo.store(true);
            held.Release();
        });

    service->CancelBuildPreparation();
    returned.set_value();
    hangGuard.join();
    EXPECT_FALSE(letGo.load()) << "Cancel waited for the read job";
    held.Release();
    service.reset();
}

// The instances of a prefab that does not load have no parts to count, and one warning says so with the fix.
TEST_F(FarTreeTrackerTest, ABuiltSceneThatLostAPrefabWarnsOfThePlacementsThatAreNotCounted)
{
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("far-tree-tracker-test-lost-prefab")};
    const std::filesystem::path built = folder.Path() / "built.scene";
    std::ofstream(built) << "[scene name=\"Built\" version=1]\n[resource id=\"t\" path=\"Gone.prefab\"]\n"
                            "[prefab id=\"oak\" source=\"t\"]\n[prefab id=\"elm\" source=\"t\"]\n";
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
    Editor::FarBuildBake preparation(*m_Bake, m_Services, EngineCore::GetInstance().GetAssetManager(),
                                     {built.generic_string()}, "fartreetracker", s_Root);
    RunBakeFramesWhile(
        [&preparation]
        {
            preparation.Update();
            return !preparation.IsDone();
        });
    ASSERT_TRUE(preparation.IsDone()) << preparation.Progress();
    Logger::Log::Flush();
    EXPECT_EQ(std::count_if(lines.begin(), lines.end(),
                            [](const std::string& line)
                            {
                                return line.find("built.scene' has 2 prefab instances or subscenes that did not load; "
                                                 "their placements are not counted. Repair the files, then build "
                                                 "again. The first is 'oak'") !=
                                       std::string::npos;
                            }),
              1);
}

// A prefab that ships by an Always rule and that no built scene places counts as one placement: the build bakes the far
// form of its placement.
TEST_F(FarTreeTrackerTest, ABuildBakesTheImpostorOfAnAlwaysShippedPrefabThatNoBuiltScenePlaces)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no block encoder compiled in";
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    // A folder of its own, removed at the end: a later build test of the suite must not count this prefab.
    const TestUtils::ScopedTempDir always{s_Root / "always-shipped-prefab"};
    const ScopedAlwaysFolderRule rule{"fartreetracker", "always-shipped-prefab"};
    ASSERT_TRUE(rule.IsSet());
    std::string error;
    const Scene::CreatedPrefab prefab =
        Scene::CreatePrefab(m_World, PlaceTree(bark, bark), always.Path() / "tree.prefab", error);
    ASSERT_FALSE(prefab.Prefab.IsNull()) << error;
    ASSERT_EQ(EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(always.Path() / "tree.prefab"),
              prefab.Prefab);
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("far-tree-tracker-test-always")};
    const std::filesystem::path built = folder.Path() / "built.scene";
    ECS::World emptyScene;
    ASSERT_TRUE(Scene::WriteSceneFile(emptyScene, built));
    const std::shared_ptr<Editor::FarBuildSceneRead> read =
        Editor::StartFarBuildSceneRead(EngineCore::GetInstance().GetAssetManager(), "fartreetracker", s_Root);
    Editor::ReadFarBuildScenes(*read, std::vector<std::string>{built.generic_string()});
    Editor::ReadFarAlwaysPrefabs(*read);
    ASSERT_EQ(read->AlwaysPrefabs.size(), 1u) << "the prefab in the Always folder";

    Editor::FarBuildBake preparation(*m_Bake, m_Services, EngineCore::GetInstance().GetAssetManager(),
                                     {built.generic_string()}, "fartreetracker", s_Root);
    RunBakeFramesWhile(
        [&preparation]
        {
            preparation.Update();
            return !preparation.IsDone();
        });
    ASSERT_TRUE(preparation.IsDone()) << preparation.Progress();
    ASSERT_EQ(preparation.FarForms().size(), 1u);
    EXPECT_TRUE(preparation.FarForms()[0].Failure.empty()) << preparation.FarForms()[0].Failure;
    EXPECT_EQ(preparation.FarForms()[0].Combination, (FarCombination{{bark, bark}}));
    EXPECT_EQ(preparation.FarForms()[0].Placements, 1u);
}

// The bake reads the Always prefabs that the build ships: a prefab in an Editor/ folder under an Always folder is not
// shippable content, so the build leaves it out, and the bake does not count it.
TEST_F(FarTreeTrackerTest, TheBakeReadsOnlyTheAlwaysPrefabsThatTheBuildShips)
{
    const TestUtils::ScopedTempDir always{s_Root / "always-with-editor-folder"};
    std::filesystem::create_directories(always.Path() / "Editor");
    const ScopedAlwaysFolderRule rule{"fartreetracker", "always-with-editor-folder"};
    ASSERT_TRUE(rule.IsSet());
    std::string error;
    const Scene::CreatedPrefab shipped = Scene::CreatePrefab(m_World, PlaceTree(Material("bark"), Material("leaves")),
                                                             always.Path() / "tree.prefab", error);
    ASSERT_FALSE(shipped.Prefab.IsNull()) << error;
    const Scene::CreatedPrefab editorOnly = Scene::CreatePrefab(
        m_World, PlaceTree(Material("bark"), Material("leaves")), always.Path() / "Editor" / "tree.prefab", error);
    ASSERT_FALSE(editorOnly.Prefab.IsNull()) << error;

    const std::shared_ptr<Editor::FarBuildSceneRead> read =
        Editor::StartFarBuildSceneRead(EngineCore::GetInstance().GetAssetManager(), "fartreetracker", s_Root);
    Editor::ReadFarBuildScenes(*read, std::vector<std::string>{});
    Editor::ReadFarAlwaysPrefabs(*read);
    EXPECT_TRUE(ReadsAlwaysPrefab(*read, shipped.Prefab));
    EXPECT_FALSE(ReadsAlwaysPrefab(*read, editorOnly.Prefab)) << "the build does not ship a prefab in an Editor/ folder";
}

// An Always prefab whose file does not read is not counted, and its one warning names the file and the fix.
TEST_F(FarTreeTrackerTest, AnAlwaysPrefabThatDoesNotReadWarnsWithItsFix)
{
    const TestUtils::ScopedTempDir always{s_Root / "always-with-damaged-prefab"};
    const ScopedAlwaysFolderRule rule{"fartreetracker", "always-with-damaged-prefab"};
    ASSERT_TRUE(rule.IsSet());
    const std::filesystem::path damaged = always.Path() / "damaged.prefab";
    std::ofstream(damaged) << "not a prefab";
    const GUID prefab = EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(damaged);
    ASSERT_FALSE(prefab.IsNull());

    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
    const std::shared_ptr<Editor::FarBuildSceneRead> read =
        Editor::StartFarBuildSceneRead(EngineCore::GetInstance().GetAssetManager(), "fartreetracker", s_Root);
    Editor::ReadFarBuildScenes(*read, std::vector<std::string>{});
    Editor::ReadFarAlwaysPrefabs(*read);
    Logger::Log::Flush();
    EXPECT_FALSE(ReadsAlwaysPrefab(*read, prefab));
    EXPECT_EQ(std::count_if(lines.begin(), lines.end(),
                            [](const std::string& line)
                            {
                                return line.find("damaged.prefab' ships by an Always rule but does not read; its "
                                                 "placements are not counted. Fix or remove the prefab file, then "
                                                 "build again.") != std::string::npos;
                            }),
              1);
}

// A part of the model that no marked root holds draws its mesh levels; the list counts it on one line, and a
// part spawned outside a placement updates the count on the next frame.
TEST_F(FarTreeTrackerTest, TheListCountsPartsOutsideAPlacedModel)
{
    PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    Frame();
    EXPECT_EQ(LinesWith(List(), "outside a placed model"), 0u);

    ECS::Entity handBuilt = m_World.Create();
    handBuilt.Set(Components::Transform{});
    Components::MeshRenderer renderer;
    renderer.modelAssetGuid.Set(m_ModelGuid);
    handBuilt.Set(renderer);
    Frame();
    const Editor::ModelImpostorList list = List();
    EXPECT_EQ(LinesWith(list, "1 part draws this model outside a placed model, so it draws its mesh levels. To "
                              "use an impostor, drag the model into the scene again."),
              1u);
    ASSERT_NE(m_Results->PlacementsOf(m_ModelGuid), nullptr);
    EXPECT_EQ(m_Results->PlacementsOf(m_ModelGuid)->PartsOutside, 1u);
}

// Two placements whose leaves draw two materials: one line counts both, keeps the count on one line with its noun,
// names the reason, and selects the first.
TEST_F(FarTreeTrackerTest, TheListCountsPlacementsByReason)
{
    const ECS::EntityHandle first = PlaceTree(Material("bark"), Material("leaves"));
    const ECS::EntityHandle second = PlaceTree(Material("bark"), Material("leaves"));
    AddLeavesPart(first, Material("autumn"));
    AddLeavesPart(second, Material("autumn"));
    Frame();
    Frame();
    ASSERT_EQ(m_Results->Find(first)->Placement.State, FarPlacementState::TwoMaterials);

    const Editor::ModelImpostorList list = List();
    ASSERT_EQ(LinesWith(list, std::string("2") + kNoBreakSpace +
                                  "placements cannot make an impostor: the Leaves submesh draws two materials. Give "
                                  "its parts the same material."),
              1u);
    EXPECT_EQ(list.Content.Notices.size(), 1u);
    EXPECT_EQ(list.Content.Notices[0].Action, "Select the first of 2");
    EXPECT_EQ(list.NoticeTargets[0], std::min(first, second));
}

// A reason names the counted parts of the submesh it names: a Shadows Only part that draws the leaves is not one.
TEST_F(FarTreeTrackerTest, AReasonNamesOnlyCountedParts)
{
    const ECS::EntityHandle root = PlaceTree(Material("bark"), Material("leaves"));
    const ECS::EntityHandle leaves = PartOf(root, kLeaves);
    const ECS::EntityHandle autumn = AddLeavesPart(root, Material("autumn"));
    const ECS::EntityHandle shadow = AddLeavesPart(root, Material("shadow"), Components::ShadowCasting::ShadowsOnly);
    Frame();
    Frame();
    const FarPlacementResult* status = m_Results->Find(root);
    ASSERT_NE(status, nullptr);
    ASSERT_EQ(status->Placement.State, FarPlacementState::TwoMaterials);
    Vector<ECS::EntityHandle> named = status->ReasonParts;
    std::sort(named.begin(), named.end());
    Vector<ECS::EntityHandle> expected{leaves, autumn};
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(named, expected);
    EXPECT_EQ(std::count(named.begin(), named.end(), shadow), 0);
}

// The Log gets one line when a placement enters a state that makes no impostor, none while the state holds, and
// one again when it enters the state again.
TEST_F(FarTreeTrackerTest, AReasonWritesOneLogLinePerChangeOfState)
{
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
    const ECS::EntityHandle root = PlaceTree(Material("bark"), Material("leaves"));
    const ECS::EntityHandle autumn = AddLeavesPart(root, Material("autumn"));
    Frame();
    Frame();
    ASSERT_EQ(m_Results->Find(root)->Placement.State, FarPlacementState::TwoMaterials);
    EXPECT_EQ(RefusalLines(lines), 1);

    PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    EXPECT_EQ(RefusalLines(lines), 1) << "the state holds through another rebuild";

    Renderer(autumn).materialAssetGuid.Set(Material("leaves"));
    Frame();
    ASSERT_EQ(m_Results->Find(root)->Placement.State, FarPlacementState::Formed);
    Renderer(autumn).materialAssetGuid.Set(Material("autumn"));
    Frame();
    EXPECT_EQ(RefusalLines(lines), 2) << "it entered the state again";
}

// Placements of one model that enter one reason in one update share one Log line: it counts them, names the first,
// and names that placement's parts.
TEST_F(FarTreeTrackerTest, PlacementsThatEnterOneReasonTogetherShareOneLogLine)
{
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
    const ECS::EntityHandle first = PlaceTree(Material("bark"), Material("leaves"));
    const ECS::EntityHandle second = PlaceTree(Material("bark"), Material("leaves"));
    AddLeavesPart(first, Material("autumn"));
    AddLeavesPart(second, Material("autumn"));
    Frame();
    Frame();
    ASSERT_EQ(m_Results->Find(second)->Placement.State, FarPlacementState::TwoMaterials);
    ASSERT_EQ(RefusalLines(lines), 1);
    const auto line = std::find_if(lines.begin(), lines.end(), [](const std::string& text)
                                   { return text.find("cannot make an impostor") != std::string::npos; });
    ASSERT_NE(line, lines.end());
    EXPECT_NE(line->find("Impostor: 2 placements of "), std::string::npos) << *line;
    EXPECT_NE(line->find("the Leaves submesh draws two materials."), std::string::npos) << *line;
    EXPECT_NE(line->find("The first is Tree. Its parts that draw Leaves: "), std::string::npos) << *line;
}

// A placement that no view sees near its switch size keys its impostor and holds the bake: the impostor waits to be seen
// far, and the baker holds no request of it.
TEST_F(FarTreeTrackerTest, AnImpostorThatNoViewSeesNearItsSwitchWaitsToBeSeenFar)
{
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    ASSERT_TRUE(IsTemporary(EmptiedFarFolder()));
    const FarCombination combination{{bark, bark}};
    const ECS::EntityHandle root = PlaceTree(bark, bark);
    PlaceRootAt(root, {0.0f, 0.0f, 0.0f});
    const Rendering::ViewId view = AddSceneView({0.0f, 0.0f, -10.0f});

    RunEditorFramesWhile([this, &combination] { return StateOf(combination) == FarBakeState::Queued; });
    EXPECT_EQ(StateOf(combination), FarBakeState::WaitingToBeSeenFar);
    EXPECT_EQ(m_Bake->Baker()->GetState(m_ModelGuid, combination), FarBakeState::None);
    RemoveSceneView(view);
}

// The impostor bakes once a placement comes near its switch size in a view, and stays asked for when the view moves
// near the placement again.
TEST_F(FarTreeTrackerTest, AnImpostorBakesWhenAPlacementComesNearItsSwitchAndStaysAsked)
{
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    ASSERT_TRUE(IsTemporary(EmptiedFarFolder()));
    const FarCombination combination{{bark, bark}};
    const ECS::EntityHandle root = PlaceTree(bark, bark);
    PlaceRootAt(root, {0.0f, 0.0f, 0.0f});
    const Rendering::ViewId view = AddSceneView({0.0f, 0.0f, -10.0f});
    RunEditorFramesWhile([this, &combination] { return StateOf(combination) == FarBakeState::Queued; });
    ASSERT_EQ(StateOf(combination), FarBakeState::WaitingToBeSeenFar);

    // From 400 m the tree's sphere is a few pixels across, near its switch size of a few pixels.
    MoveEye({0.0f, 0.0f, -400.0f});
    RunEditorFramesWhile([this, &combination] { return StateOf(combination) == FarBakeState::WaitingToBeSeenFar; });
    EXPECT_NE(m_Bake->Baker()->GetState(m_ModelGuid, combination), FarBakeState::None) << "the bake went to the baker";
    EXPECT_NE(StateOf(combination), FarBakeState::WaitingToBeSeenFar);

    MoveEye({0.0f, 0.0f, -10.0f});
    Frame();
    EXPECT_NE(m_Bake->Baker()->GetState(m_ModelGuid, combination), FarBakeState::None) << "the request stays";
    RemoveSceneView(view);
}

// The sweep walks the placements at most once per period, and a sweep in which nothing moved allocates nothing.
TEST_F(FarTreeTrackerTest, TheNeedSweepWalksOncePerPeriodAndAllocatesNothingWhenNothingMoved)
{
    using Editor::FarNeedSweep;
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    ASSERT_TRUE(IsTemporary(EmptiedFarFolder()));
    const FarCombination combination{{bark, bark}};
    PlaceRootAt(PlaceTree(bark, bark), {0.0f, 0.0f, 0.0f});
    const Rendering::ViewId view = AddSceneView({0.0f, 0.0f, -10.0f});
    RunEditorFramesWhile([this, &combination] { return StateOf(combination) == FarBakeState::Queued; });
    ASSERT_EQ(StateOf(combination), FarBakeState::WaitingToBeSeenFar);
    {
        Memory::AllocationCountScope hook(Memory::CountWindow::ThisThread);
        void* const memory = ::operator new(64);
        const std::uint64_t counted = hook.Count();
        ::operator delete(memory);
        ASSERT_GE(counted, 1u) << "the allocation hook does not count on this thread";
    }

    FarNeedSweep sweep;
    const FarNeedSweep::Clock::time_point start = FarNeedSweep::Clock::now();
    sweep.Update(m_World, *m_Results, m_Services.Views(), *m_Bake, start);
    {
        Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
        sweep.Update(m_World, *m_Results, m_Services.Views(), *m_Bake, start + FarNeedSweep::kPeriod / 2);
        sweep.Update(m_World, *m_Results, m_Services.Views(), *m_Bake, start + FarNeedSweep::kPeriod);
        EXPECT_EQ(allocations.Count(), 0u) << "a sweep in which nothing moved allocates";
    }

    // From 400 m the tree is near its switch size; the period's walk takes the move, no earlier one.
    MoveEye({0.0f, 0.0f, -400.0f});
    sweep.Update(m_World, *m_Results, m_Services.Views(), *m_Bake, start + FarNeedSweep::kPeriod * 3 / 2);
    EXPECT_EQ(StateOf(combination), FarBakeState::WaitingToBeSeenFar) << "the sweep walked inside its period";
    sweep.Update(m_World, *m_Results, m_Services.Views(), *m_Bake, start + FarNeedSweep::kPeriod * 2);
    EXPECT_NE(m_Bake->Baker()->GetState(m_ModelGuid, combination), FarBakeState::None) << "the period's walk sent it";
    RemoveSceneView(view);
}

// The notice of a selected impostor that waits to be seen far has Bake now, and a click sends its bake at once.
TEST_F(FarTreeTrackerTest, BakeNowUnderTheListSendsTheBakeOfAWaitingImpostor)
{
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    ASSERT_TRUE(IsTemporary(EmptiedFarFolder()));
    const FarCombination combination{{bark, bark}};
    Editor::RenderGraphTickRegistry ticks;
    Editor::FarRepresentationEditorService service(m_Services, ticks, EngineCore::GetInstance().GetAssetManager());
    Editor::FarRepresentationBakeService& bake = service.Bake();
    bake.Ask(m_ModelGuid, combination);
    ASSERT_TRUE(Tests::HoldsBeforeHangGuard(
        [this, &bake, &combination]
        {
            if (bake.Summary(m_ModelGuid, combination).State != FarBakeState::Queued)
                return true;
            bake.DeclareFrame(Frames().Frame);
            return false;
        }));
    ASSERT_EQ(bake.Summary(m_ModelGuid, combination).State, FarBakeState::WaitingToBeSeenFar);

    UIElement root;
    Editor::AddModelFarFormsSection(&root, m_ModelGuid, InspectorContext{});
    auto* action = dynamic_cast<Button*>(InspectorLayoutTesting::FindByClass(&root, "inspector-notice-action"));
    ASSERT_NE(action, nullptr) << "the waiting impostor's notice has no action";
    EXPECT_EQ(action->GetText(), "Bake now");
    UIEvent click{};
    click.Id = kEventButtonClick;
    click.Target = action;
    click.CurrentTarget = action;
    action->DispatchEvent(click);
    EXPECT_NE(bake.Baker()->GetState(m_ModelGuid, combination), FarBakeState::None) << "the click sent no bake";
    EXPECT_NE(bake.Summary(m_ModelGuid, combination).State, FarBakeState::WaitingToBeSeenFar);
}

// The need of a placement: 1 at the switch size, less on either side, and 0 from twice the switch size up.
TEST(FarNeedSweep, TheNeedIsLargestAtTheSwitchAndZeroFromTwiceItsSize)
{
    EXPECT_FLOAT_EQ(Editor::FarNeedSweep::NeedAt(100.0f, 100.0f), 1.0f);
    EXPECT_FLOAT_EQ(Editor::FarNeedSweep::NeedAt(50.0f, 100.0f), 0.5f);
    EXPECT_FLOAT_EQ(Editor::FarNeedSweep::NeedAt(150.0f, 100.0f), 100.0f / 150.0f);
    EXPECT_FLOAT_EQ(Editor::FarNeedSweep::NeedAt(200.0f, 100.0f), 0.0f);
    EXPECT_FLOAT_EQ(Editor::FarNeedSweep::NeedAt(100.0f, 0.0f), 0.0f);
}

// The queue starts the impostor with the largest need first, also when it was asked for after another.
TEST_F(FarTreeTrackerTest, TheQueueStartsTheImpostorWithTheLargestNeedFirst)
{
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    ASSERT_TRUE(IsTemporary(EmptiedFarFolder()));
    const FarCombination first{{bark, GUID::Null()}};
    const FarCombination second{{bark, bark}};
    m_Bake->Ask(m_ModelGuid, first);
    m_Bake->Ask(m_ModelGuid, second);
    RunBakeFramesWhile([this, &first, &second]
                       { return StateOf(first) == FarBakeState::Queued || StateOf(second) == FarBakeState::Queued; });
    ASSERT_EQ(StateOf(first), FarBakeState::WaitingToBeSeenFar);
    ASSERT_EQ(StateOf(second), FarBakeState::WaitingToBeSeenFar);

    constexpr float kLowNeed = 0.2f;
    constexpr float kHighNeed = 0.9f;
    m_Bake->SetNeed(ComputeFarIdentityHash(m_ModelGuid, first), kLowNeed);
    m_Bake->SetNeed(ComputeFarIdentityHash(m_ModelGuid, second), kHighNeed);
    int frames = 0;
    RunBakeFramesWhile([&frames] { return frames++ == 0; });
    const Engine::Renderer::FarRepresentationBaker& baker = *m_Bake->Baker();
    EXPECT_EQ(baker.GetState(m_ModelGuid, first), FarBakeState::Queued);
    EXPECT_NE(baker.GetState(m_ModelGuid, second), FarBakeState::Queued) << "the larger need starts first";
}

// A need follows the views down as well as up: a far form that every view left ranks behind one that a view sees now.
// Its bake stays queued.
TEST_F(FarTreeTrackerTest, AFarFormThatEveryViewLeftRanksBehindOneThatAViewSeesNow)
{
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    ASSERT_TRUE(IsTemporary(EmptiedFarFolder()));
    const FarCombination left{{bark, GUID::Null()}};
    const FarCombination seen{{bark, bark}};
    m_Bake->Ask(m_ModelGuid, left);
    m_Bake->Ask(m_ModelGuid, seen);
    RunBakeFramesWhile([this, &left, &seen]
                       { return StateOf(left) == FarBakeState::Queued || StateOf(seen) == FarBakeState::Queued; });
    ASSERT_EQ(StateOf(left), FarBakeState::WaitingToBeSeenFar);
    ASSERT_EQ(StateOf(seen), FarBakeState::WaitingToBeSeenFar);

    constexpr float kNearNeed = 0.9f;
    constexpr float kSeenNeed = 0.5f;
    m_Bake->SetNeed(ComputeFarIdentityHash(m_ModelGuid, left), kNearNeed);
    m_Bake->SetNeed(ComputeFarIdentityHash(m_ModelGuid, seen), kSeenNeed);
    m_Bake->SetNeed(ComputeFarIdentityHash(m_ModelGuid, left), 0.0f);
    int frames = 0;
    RunBakeFramesWhile([&frames] { return frames++ == 0; });
    const Engine::Renderer::FarRepresentationBaker& baker = *m_Bake->Baker();
    EXPECT_EQ(baker.GetState(m_ModelGuid, left), FarBakeState::Queued) << "a sent bake stays queued";
    EXPECT_NE(baker.GetState(m_ModelGuid, seen), FarBakeState::Queued) << "the far form that a view sees starts first";
}

// A view's need does not move a bake that the build waits for behind the editor's bakes.
TEST_F(FarTreeTrackerTest, AViewNeedDoesNotRankTheBuildsBakeBehindTheEditorsBakes)
{
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    ASSERT_TRUE(IsTemporary(EmptiedFarFolder()));
    const FarCombination built{{bark, GUID::Null()}};
    const FarCombination viewed{{bark, bark}};
    m_Bake->AskForBuild(m_ModelGuid, built);
    m_Bake->Ask(m_ModelGuid, viewed);
    RunBakeFramesWhile([this, &built, &viewed]
                       { return StateOf(built) == FarBakeState::Queued || StateOf(viewed) == FarBakeState::Queued; });
    ASSERT_EQ(StateOf(built), FarBakeState::WaitingToBeSeenFar);
    ASSERT_EQ(StateOf(viewed), FarBakeState::WaitingToBeSeenFar);

    constexpr float kViewedNeed = 0.9f;
    constexpr float kSweptNeed = 0.2f;
    m_Bake->BakeNow(ComputeFarIdentityHash(m_ModelGuid, built));
    m_Bake->SetNeed(ComputeFarIdentityHash(m_ModelGuid, viewed), kViewedNeed);
    m_Bake->SetNeed(ComputeFarIdentityHash(m_ModelGuid, built), kSweptNeed);
    int frames = 0;
    RunBakeFramesWhile([&frames] { return frames++ == 0; });
    const Engine::Renderer::FarRepresentationBaker& baker = *m_Bake->Baker();
    EXPECT_NE(baker.GetState(m_ModelGuid, built), FarBakeState::Queued) << "the build's bake starts first";
    EXPECT_EQ(baker.GetState(m_ModelGuid, viewed), FarBakeState::Queued);
}

// A build bakes only what can get far: two placements at one point in a scene with nothing else are never seen below
// their switch size, so the build lists their impostor as never seen far, with no file and no failure.
TEST_F(FarTreeTrackerTest, ABuildDoesNotBakeAnImpostorThatNoPlacementCanSeeFar)
{
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("far-tree-tracker-test-not-far")};
    PlaceTree(bark, bark);
    PlaceTree(bark, bark);
    const std::filesystem::path built = folder.Path() / "built.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(m_World, built));

    Editor::FarBuildBake preparation(*m_Bake, m_Services, EngineCore::GetInstance().GetAssetManager(),
                                     {built.generic_string()}, "fartreetracker", s_Root);
    RunBakeFramesWhile(
        [&preparation]
        {
            preparation.Update();
            return !preparation.IsDone();
        });
    ASSERT_TRUE(preparation.IsDone()) << preparation.Progress();
    ASSERT_EQ(preparation.FarForms().size(), 1u);
    const FarFormBuildInput& farForm = preparation.FarForms()[0];
    EXPECT_TRUE(farForm.NotFar);
    EXPECT_TRUE(farForm.Failure.empty()) << farForm.Failure;
    EXPECT_TRUE(farForm.File.empty());
    EXPECT_EQ(m_Bake->Baker()->GetState(m_ModelGuid, farForm.Combination), FarBakeState::None);
}

// The build measures a placement in the LOD reference view of 60 degrees over 1080 rows: an entity just nearer than the
// distance at which the tree is its switch size leaves its impostor unbaked, and one just farther bakes it.
TEST_F(FarTreeTrackerTest, ABuildMeasuresTheReachInAViewOf60DegreesOver1080Rows)
{
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    ASSERT_TRUE(IsTemporary(EmptiedFarFolder()));
    const FarCombination combination{{bark, bark}};
    m_Bake->Ask(m_ModelGuid, combination);
    RunBakeFramesWhile([this, &combination] { return StateOf(combination) == FarBakeState::Queued; });
    ASSERT_EQ(StateOf(combination), FarBakeState::WaitingToBeSeenFar);
    const Editor::FarFormSummary keyed = m_Bake->Summary(m_ModelGuid, combination);
    ASSERT_GT(keyed.Switch.SizePx, 0.0f);
    // 1 / tan(30 degrees) and 1080 rows: the sphere is its switch size across at this distance from the root.
    constexpr float kReferenceProjScaleY = 1.7320508f;
    constexpr float kReferenceRows = 1080.0f;
    const float switchDistance =
        keyed.SphereRadius * kReferenceProjScaleY * kReferenceRows / keyed.Switch.SizePx - keyed.SphereCenter.Length();
    ASSERT_GT(switchDistance, 0.0f);

    PlaceTree(bark, bark);
    ECS::Entity marker = m_World.Create();
    marker.Set(Components::Transform{});
    m_World.ProcessCommands();
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("far-tree-tracker-test-reference")};
    constexpr float kInside = 0.98f;
    constexpr float kOutside = 1.02f;
    Vector<FarFormBuildInput> prepared;
    for (const float factor : {kInside, kOutside})
    {
        m_World.GetComponentForWrite<Components::Transform>(marker.GetHandle())->Position =
            Mathematics::WorldPosition::FromVector3({0.0f, 0.0f, factor * switchDistance});
        m_World.ProcessCommands();
        const std::filesystem::path scene = folder.Path() / std::format("reference-{}.scene", factor);
        ASSERT_TRUE(Scene::WriteSceneFile(m_World, scene));
        prepared.push_back(PrepareTheBuildOf(scene));
    }
    EXPECT_TRUE(prepared[0].NotFar) << "nearer than the switch distance, no camera sees it below its switch size";
    EXPECT_FALSE(prepared[1].NotFar) << "farther than the switch distance, a camera sees it below its switch size";
    EXPECT_TRUE(prepared[1].Failure.empty()) << prepared[1].Failure;
    EXPECT_FALSE(prepared[1].File.empty());
}

// A far form whose parts draw no triangle at their last level has no switch size: the build fails it at once with
// that cause, not when the wait for its bake ends.
TEST_F(FarTreeTrackerTest, ABuildFailsAFarFormWithNoSwitchSizeWithItsCause)
{
    Vector<Mesh> lines;
    for (const char* name : {"Bark", "Leaves"})
    {
        Mesh line = Triangle(name);
        line.Indices = {0u, 1u};
        lines.push_back(std::move(line));
    }
    m_Model->SetMeshesForTest(std::move(lines));
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    PlaceTree(bark, bark);
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("far-tree-tracker-test-no-switch")};
    const std::filesystem::path scene = folder.Path() / "no-switch.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(m_World, scene));

    const FarFormBuildInput farForm = PrepareTheBuildOf(scene);
    EXPECT_NE(farForm.Failure.find("its parts draw no triangle at their last mesh level, so it has no switch size"),
              std::string::npos)
        << farForm.Failure;
}

// A placement asks for its impostor with no frame size, so the bake takes the frame size of the switch: the file is the
// file of a request at that size, not the file of 128 px views. The tree's last LOD is one triangle, so it bakes 32 px.
TEST_F(FarTreeTrackerTest, ABakeWithNoFrameSizeTakesTheFrameSizeOfItsSwitch)
{
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    const std::vector<GUID> materials{bark, GUID::Null()};

    const auto fromSwitch = m_Bake->RequestBake(m_ModelGuid, materials, std::nullopt);
    ASSERT_TRUE(fromSwitch.Accepted) << fromSwitch.Error;
    ASSERT_EQ(fromSwitch.Switch.FrameSize, 32u);
    const auto atSwitch = m_Bake->RequestBake(m_ModelGuid, materials, fromSwitch.Switch.FrameSize);
    const auto at128 = m_Bake->RequestBake(m_ModelGuid, materials, 128u);
    ASSERT_TRUE(atSwitch.Accepted && at128.Accepted) << atSwitch.Error << at128.Error;
    EXPECT_EQ(fromSwitch.File, atSwitch.File);
    EXPECT_NE(fromSwitch.File, at128.File);
}

// Two bakes with an edit of the model between leave one file of the impostor in the cache, the second bake's, and no
// preview on disk.
TEST_F(FarTreeTrackerTest, TwoBakesWithAnEditBetweenLeaveOneFileAndNoPreviewOnDisk)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no block encoder compiled in";
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    const FarCombination combination{{bark, GUID::Null()}};
    const std::filesystem::path folder = EmptiedFarFolder();
    ASSERT_TRUE(IsTemporary(folder)) << folder.string();

    ASSERT_TRUE(BakeTree(combination));
    const Vector<std::filesystem::path> first = FilesOfTheTree(folder);
    ASSERT_FALSE(first.empty());

    EditTheTree();
    ASSERT_EQ(m_Bake->Summary(m_ModelGuid, combination).State, FarBakeState::Queued);
    ASSERT_TRUE(BakeTree(combination));
    RunBakeFramesWhile([this, &folder] { return FilesOfTheTree(folder).size() > 1; });

    const Vector<std::filesystem::path> files = FilesOfTheTree(folder);
    ASSERT_EQ(files.size(), 1u) << Names(files);
    EXPECT_EQ(files[0].extension(), ".gefar");
    EXPECT_EQ(std::find(first.begin(), first.end(), files[0]), first.end()) << "the second bake's file stays";
}

// A second request that fails at its key after an edit removes nothing: the first bake's file stays. The failure comes
// before the request names a file. The rule that a file not on disk removes nothing is pinned by
// FarFormCache.ANewFileRemovesOnlyTheFilesOfItsFarFormThatItSupersedes.
TEST_F(FarTreeTrackerTest, ASecondRequestThatFailsAtItsKeyKeepsTheFirstFile)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no block encoder compiled in";
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    const FarCombination combination{{bark, GUID::Null()}};
    const std::filesystem::path folder = EmptiedFarFolder();
    ASSERT_TRUE(IsTemporary(folder)) << folder.string();
    ASSERT_TRUE(BakeTree(combination));
    RunBakeFramesFor(std::chrono::seconds(1));
    const Vector<std::filesystem::path> first = FilesOfTheTree(folder);
    ASSERT_EQ(first.size(), 1u) << Names(first);

    // Every vertex at one point: the far form draws no vertex, so the second request fails.
    Vector<Mesh> points;
    points.push_back(Triangle("Bark"));
    points.push_back(Triangle("Leaves"));
    for (Mesh& mesh : points)
        for (Vertex& vertex : mesh.Vertices)
            vertex.Position[0] = vertex.Position[1] = 0.0f;
    m_Model->SetMeshesForTest(std::move(points));
    EditTheTree();
    RunUntilSettled(combination);
    ASSERT_EQ(m_Bake->Summary(m_ModelGuid, combination).State, FarBakeState::Failed);
    RunBakeFramesFor(std::chrono::seconds(1));
    EXPECT_EQ(FilesOfTheTree(folder), first);
}

// An edit undone before its bake ends leaves one file of the impostor, the first bake's: the edit's bake, which the
// undo makes superseded, leaves no file.
TEST_F(FarTreeTrackerTest, AnEditUndoneBeforeItsBakeEndsLeavesOnlyTheCurrentFile)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no block encoder compiled in";
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    const FarCombination combination{{bark, GUID::Null()}};
    const std::filesystem::path folder = EmptiedFarFolder();
    ASSERT_TRUE(IsTemporary(folder)) << folder.string();
    ASSERT_TRUE(BakeTree(combination));
    const Vector<std::filesystem::path> first = FilesOfTheTree(folder);
    ASSERT_EQ(first.size(), 1u) << Names(first);

    const Engine::Renderer::FarRepresentationBaker& baker = *m_Bake->Baker();
    EditTheTree();
    RunBakeFramesWhile([this, &baker, &combination]
                       { return baker.GetState(m_ModelGuid, combination) == FarBakeState::Baked; });
    ASSERT_NE(baker.GetState(m_ModelGuid, combination), FarBakeState::Baked) << "the baker took the edit's request";
    UndoTheEdit();
    RunUntilSettled(combination);
    EXPECT_EQ(StateOf(combination), FarBakeState::Baked);
    RunBakeFramesWhile(
        [this, &baker, &combination]
        {
            const FarBakeState state = baker.GetState(m_ModelGuid, combination);
            return state != FarBakeState::None && state != FarBakeState::Baked && state != FarBakeState::Failed;
        });
    RunBakeFramesWhile([this, &folder] { return FilesOfTheTree(folder).size() > 1; });
    EXPECT_EQ(FilesOfTheTree(folder), first) << Names(FilesOfTheTree(folder));
}

// A removal that waits for a worker while a request for an older file of the impostor is sent removes nothing that the
// request reads: the request is a hit, and its file stays.
TEST_F(FarTreeTrackerTest, ARemovalThatWaitsWhileARequestIsSentKeepsTheFileThatTheRequestReads)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no block encoder compiled in";
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    const FarCombination combination{{bark, GUID::Null()}};
    const std::filesystem::path folder = EmptiedFarFolder();
    ASSERT_TRUE(IsTemporary(folder)) << folder.string();
    ASSERT_TRUE(BakeTree(combination));
    const Vector<std::filesystem::path> first = FilesOfTheTree(folder);
    ASSERT_EQ(first.size(), 1u) << Names(first);
    EditTheTree();
    ASSERT_TRUE(BakeTree(combination));

    // One worker takes the jobs in the order they are sent: the removal of the edit's file first, then the key job.
    JobSystem::WorkStealingThreadPool& pool = EngineCore::GetInstance().GetJobSystem();
    Tests::HeldWorkers others(pool, pool.GetWorkerCount() - 1u);
    Tests::HeldWorkers last(pool, 1u);
    UpdateWithAnIdleBaker();
    UndoTheEdit();
    UpdateWithAnIdleBaker();
    last.Release();
    others.Release();
    RunBakeFramesWhile([this, &combination] { return StateOf(combination) == FarBakeState::Queued; });

    EXPECT_EQ(StateOf(combination), FarBakeState::Baked) << "the request for the first file is a hit";
    EndTheServiceAndItsJobs();
    EXPECT_TRUE(std::filesystem::exists(first[0])) << "the removal took the file of a later request";
}

// A removal that waits for a worker while its impostor is forgotten and asked for again removes nothing that the new
// request reads.
TEST_F(FarTreeTrackerTest, ARemovalThatWaitsWhileItsImpostorIsForgottenKeepsTheFileThatTheNextRequestReads)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no block encoder compiled in";
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    const FarCombination combination{{bark, GUID::Null()}};
    const std::filesystem::path folder = EmptiedFarFolder();
    ASSERT_TRUE(IsTemporary(folder)) << folder.string();
    ASSERT_TRUE(BakeTree(combination));
    const Vector<std::filesystem::path> first = FilesOfTheTree(folder);
    ASSERT_EQ(first.size(), 1u) << Names(first);
    EditTheTree();
    ASSERT_TRUE(BakeTree(combination));

    JobSystem::WorkStealingThreadPool& pool = EngineCore::GetInstance().GetJobSystem();
    Tests::HeldWorkers others(pool, pool.GetWorkerCount() - 1u);
    Tests::HeldWorkers last(pool, 1u);
    UpdateWithAnIdleBaker();
    m_Bake->KeepOnly({});
    UndoTheEdit();
    m_Bake->Ask(m_ModelGuid, combination);
    last.Release();
    others.Release();
    RunBakeFramesWhile([this, &combination] { return StateOf(combination) == FarBakeState::Queued; });

    EXPECT_EQ(StateOf(combination), FarBakeState::Baked) << "the request for the first file is a hit";
    EndTheServiceAndItsJobs();
    EXPECT_TRUE(std::filesystem::exists(first[0])) << "the removal took the file of a later request";
}

// The inspector asks for the preview of the impostor that it shows: the preview is made in memory from the baked file,
// and made again from the file of the next bake; the last preview shows until then.
TEST_F(FarTreeTrackerTest, AnAskedPreviewIsMadeInMemoryFromEachBakedFile)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no block encoder compiled in";
    const GUID bark = RegisterBark();
    ASSERT_FALSE(bark.IsNull());
    const FarCombination combination{{bark, GUID::Null()}};
    const std::filesystem::path folder = EmptiedFarFolder();
    ASSERT_TRUE(IsTemporary(folder)) << folder.string();
    ASSERT_TRUE(BakeTree(combination));
    EXPECT_TRUE(m_Bake->Summary(m_ModelGuid, combination).Preview.Name.empty())
        << "no preview before the inspector asks";

    m_Bake->AskPreview(m_ModelGuid, combination);
    RunBakeFramesWhile([this, &combination] { return m_Bake->Summary(m_ModelGuid, combination).Preview.Name.empty(); });
    const std::string first = m_Bake->Summary(m_ModelGuid, combination).Preview.Name;
    ASSERT_FALSE(first.empty());

    // The first frame whose preview is not the last one shows the preview of the new file: no frame between shows none.
    // That frame moves the service's version, so the inspector rebuilds with the new name.
    EditTheTree();
    uint64 version = m_Bake->GetVersion();
    bool versionMoved = false;
    RunBakeFramesWhile([this, &combination, &first, &version, &versionMoved]
                       { return PreviewStays(combination, first, version, versionMoved); });
    const std::string second = m_Bake->Summary(m_ModelGuid, combination).Preview.Name;
    EXPECT_FALSE(second.empty()) << "a frame between the edit and the new preview showed no preview";
    EXPECT_NE(second, first);
    EXPECT_TRUE(versionMoved) << "a new preview that replaces the last one left the inspector on an unbound name";
    EXPECT_EQ(StateOf(combination), FarBakeState::Baked);
    for (const std::filesystem::path& file : FilesOfTheTree(folder))
        EXPECT_EQ(file.extension(), ".gefar") << file.filename().string();
}

// The guard accepts folders under the suite's source root or the resolved temporary folder, including folders not yet
// on disk, and rejects empty paths, the temporary root itself, siblings sharing its name prefix, and parent paths.
TEST_F(FarTreeTrackerTest, TemporaryFolderGuardAcceptsDescendantsThroughLinksAndRejectsOutsidePaths)
{
    std::error_code error;
    const std::filesystem::path temporaryRoot = std::filesystem::temp_directory_path(error);
    ASSERT_FALSE(error);
    const std::filesystem::path canonicalTemporary = NormalizeDirectory(FileSystem::PathAsOnDisk(temporaryRoot));
    ASSERT_FALSE(canonicalTemporary.empty());

    EXPECT_TRUE(IsTemporary(canonicalTemporary / "missing-far-cache" / "Far"));
    EXPECT_TRUE(IsTemporary(temporaryRoot / "missing-far-cache" / "Far"));
    EXPECT_TRUE(IsTemporary(s_Root / "missing-far-cache" / "Far"));

    EXPECT_FALSE(IsTemporary({}));
    EXPECT_FALSE(IsTemporary(temporaryRoot));
    EXPECT_FALSE(IsTemporary(canonicalTemporary));
    EXPECT_FALSE(IsTemporary(canonicalTemporary.parent_path()));
    EXPECT_FALSE(IsTemporary(PathFromUtf8(PathToUtf8(canonicalTemporary) + "-sibling") / "Far"));
    EXPECT_FALSE(IsTemporary(temporaryRoot / ".." / "outside"));
}

// An open project (not a staging root) reads build.globalScenes when a model passes the limit of 8: the tracker
// settles a non-provisional rank ordered by the shipped scene's placement counts rather than by identity.
TEST_F(FarTreeTrackerTest, TheLimitRanksByTheShippedSceneCountsOfAnOpenProject)
{
    constexpr std::size_t kCombinations = Engine::Renderer::kMaxFarFormsPerModel + 1u;
    const GUID leaves = Material("leaves");
    Vector<GUID> barks;
    Vector<uint64> identities;
    barks.reserve(kCombinations);
    identities.reserve(kCombinations);
    for (std::size_t index = 0; index < kCombinations; ++index)
    {
        const GUID bark = Material("bark" + std::to_string(index));
        barks.push_back(bark);
        identities.push_back(ComputeFarIdentityHash(m_ModelGuid, FarCombination{{bark, leaves}}));
    }
    const std::size_t lowest =
        static_cast<std::size_t>(std::min_element(identities.begin(), identities.end()) - identities.begin());
    const std::size_t highest =
        static_cast<std::size_t>(std::max_element(identities.begin(), identities.end()) - identities.begin());
    ASSERT_NE(identities[lowest], identities[highest]);

    // Every combination appears once, and every combination except the lowest-identity one appears a second time.
    // By identity alone (provisionally, or when ProjectRootIsStaging skips build.globalScenes) lowest admits and
    // highest is refused; by the shipped scene's counts (2 vs 1), highest admits and lowest is the sole refusal.
    Vector<ECS::EntityHandle> firstRoots;
    firstRoots.reserve(kCombinations);
    for (std::size_t index = 0; index < kCombinations; ++index)
    {
        firstRoots.push_back(PlaceTree(barks[index], leaves));
        if (index != lowest)
            PlaceTree(barks[index], leaves);
    }

    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("far-tree-tracker-test-shipped-rank")};
    const std::filesystem::path projectRoot = folder.Path() / "project";
    const std::filesystem::path settingsPath = projectRoot / ".Editor" / "ProjectSettings.json";
    const std::filesystem::path scenePath = projectRoot / "Assets" / "Scenes" / "Shipped.scene";
    std::filesystem::create_directories(settingsPath.parent_path());
    std::filesystem::create_directories(scenePath.parent_path());
    ASSERT_TRUE(Scene::WriteSceneFile(m_World, scenePath));
    {
        std::ofstream settings(settingsPath, std::ios::binary);
        settings << R"({ "build.globalScenes": "Scenes/Shipped.scene" })";
        ASSERT_TRUE(settings.good());
    }

    EngineCore& engine = EngineCore::GetInstance();
    const std::filesystem::path previousWorkspace = engine.GetWorkspaceRoot();
    struct WorkspaceRestorer
    {
        std::unique_ptr<Editor::FarPlacementTracker>& Tracker;
        std::filesystem::path Previous;
        ~WorkspaceRestorer()
        {
            Tracker.reset();
            if (!Previous.empty())
                EngineCore::GetInstance().SetWorkspaceRoot(Previous);
        }
    } restore{m_Tracker, previousWorkspace};
    engine.SetWorkspaceRoot(projectRoot);
    ASSERT_FALSE(engine.IsWorkspaceRootFallback());

    Frame();
    const Engine::Renderer::FarModelPlacements* provisional = m_Results->PlacementsOf(m_ModelGuid);
    ASSERT_NE(provisional, nullptr);
    ASSERT_TRUE(provisional->RankProvisional) << "the count is not read on the first frame";
    const FarPlacementResult* provisionalLowest = m_Results->Find(firstRoots[lowest]);
    const FarPlacementResult* provisionalHighest = m_Results->Find(firstRoots[highest]);
    ASSERT_NE(provisionalLowest, nullptr);
    ASSERT_NE(provisionalHighest, nullptr);
    ASSERT_TRUE(provisionalLowest->Admitted);
    ASSERT_FALSE(provisionalHighest->Admitted);
    ASSERT_EQ(provisional->Refused.size(), 2u);

    ASSERT_TRUE(SettleBuildCount(m_ModelGuid)) << "the count's job never settled";
    const Engine::Renderer::FarModelPlacements* settled = m_Results->PlacementsOf(m_ModelGuid);
    ASSERT_NE(settled, nullptr);
    EXPECT_FALSE(settled->RankProvisional);
    const FarPlacementResult* settledLowest = m_Results->Find(firstRoots[lowest]);
    const FarPlacementResult* settledHighest = m_Results->Find(firstRoots[highest]);
    ASSERT_NE(settledLowest, nullptr);
    ASSERT_NE(settledHighest, nullptr);
    EXPECT_FALSE(settledLowest->RankProvisional);
    EXPECT_FALSE(settledLowest->Admitted) << "the combination with 1 shipped placement loses to the 8 with 2";
    EXPECT_TRUE(settledHighest->Admitted)
        << "the highest-identity combination admits when the shipped scene places it twice";
    ASSERT_EQ(settled->Refused.size(), 1u);
    EXPECT_EQ(settled->Refused[0], firstRoots[lowest]);
    EXPECT_EQ(settled->PlacementsPerFarForm.size(), Engine::Renderer::kMaxFarFormsPerModel);
    for (const Engine::Renderer::FarFormPlacements& admitted : settled->PlacementsPerFarForm)
    {
        EXPECT_NE(admitted.Identity, identities[lowest]);
        EXPECT_EQ(admitted.Count, 2u);
    }
}

// Each impostor's row states the size below which it is used on a line of its own, with each figure kept
// on one line with its unit, and its tooltip says what the size means. A failed impostor is never used, so its row
// states no size.
TEST(ModelImpostorList, ARowShowsTheSizeBelowWhichItsImpostorIsUsedOnALineOfItsOwn)
{
    InitializeEngine();
    const GUID model = GUID::Derive(GUID{}, "model-impostor-list-test/model");
    const std::vector<Editor::FarFormSummary> farForms = BakedAndFailedFarForms(model);

    const Editor::ModelImpostorList list = Editor::BuildModelImpostorList(model, true, farForms, nullptr, std::nullopt);
    ASSERT_EQ(list.Content.Rows.size(), 2u);
    EXPECT_EQ(list.Content.Rows[0].Detail, std::string("0") + kNoBreakSpace + "placements, 10.7 MB");
    EXPECT_EQ(list.Content.Rows[0].Switch, std::string("Used below 98") + kNoBreakSpace + "px");
    const std::string& tooltip = list.Content.Rows[0].Tooltip;
    EXPECT_NE(tooltip.find(std::string("The impostor replaces the LODs while the model's bounding sphere is less than "
                                       "98") +
                           kNoBreakSpace +
                           "px across on screen. That size comes from the triangle count of the last LOD (1,874 now): "
                           "fewer triangles lower it. The Triangle Density Limit can lower it further."),
              std::string::npos)
        << tooltip;
    EXPECT_EQ(list.Content.Rows[1].Switch, "");
}

// The row states the match of its impostor in each state of the check: matched at its switch size, limited to a
// smaller size with the reason under the list, no match with the fix under the list and the attention pill, and
// while it is checked, no size and no byte count.
TEST(ModelImpostorList, TheRowStatesTheMatchInEachState)
{
    InitializeEngine();
    const GUID model = GUID::Derive(GUID{}, "model-impostor-list-test/model");
    Editor::FarFormSummary farForm = BakedAndFailedFarForms(model)[0];

    const Editor::ModelImpostorList matched = ListOfOne(model, farForm);
    EXPECT_EQ(matched.Content.Rows[0].Switch, std::string("Used below 98") + kNoBreakSpace + "px");
    EXPECT_EQ(matched.Content.Rows[0].State, "Baked");
    EXPECT_EQ(matched.Content.Rows[0].StateVariant, "state-done");
    EXPECT_EQ(matched.SelectedNotice, "") << "a match at the switch size needs no notice";

    farForm.Match.Sizes[2].TolerantOverlap = 0.85f;
    const Editor::ModelImpostorList limited = ListOfOne(model, farForm);
    EXPECT_EQ(limited.Content.Rows[0].Switch, std::string("Used below 82") + kNoBreakSpace +
                                                  "px (98" + kNoBreakSpace +
                                                  "px when it matches the LODs it replaces)");
    EXPECT_NE(limited.SelectedNotice.find(std::string("Seen from the side, the outline of the impostor matches the LODs "
                                                      "it replaces only up to 82") +
                                          kNoBreakSpace + "px, so the impostor is used below 82" + kNoBreakSpace +
                                          "px, not below 98" + kNoBreakSpace +
                                          "px. To raise that size: give thin parts, such as twigs or wires, more width "
                                          "in the LODs that the impostor replaces"),
              std::string::npos)
        << limited.SelectedNotice;
    EXPECT_EQ(limited.SelectedNotice.find("switch size"), std::string::npos) << limited.SelectedNotice;
    EXPECT_EQ(limited.SelectedNoticeKind, EditorUI::InspectorNotice::Kind::Information);
    const std::string& limitedTooltip = limited.Content.Rows[0].Tooltip;
    EXPECT_NE(limitedTooltip.find(std::string("By the triangle count of its last LOD (1,874 now), the impostor would "
                                              "replace the LODs while the model's bounding sphere is less than 98") +
                                  kNoBreakSpace + "px across on screen; fewer triangles lower that size."),
              std::string::npos)
        << limitedTooltip;
    EXPECT_NE(limitedTooltip.find(std::string("used below 82") + kNoBreakSpace + "px, not below 98"), std::string::npos)
        << limitedTooltip;

    farForm.Match.Sizes[4].TolerantOverlap = 0.81f;
    const Editor::ModelImpostorList noMatch = ListOfOne(model, farForm);
    EXPECT_EQ(noMatch.Content.Rows[0].Switch, "Not used: no close match to the LODs it replaces at any size");
    EXPECT_EQ(noMatch.Content.Rows[0].State, "No match");
    EXPECT_EQ(noMatch.Content.Rows[0].StateVariant, "state-attention");
    EXPECT_NE(noMatch.SelectedNotice.find(std::string("At 69") + kNoBreakSpace +
                                          "px, the smallest size that the match check draws, the outlines of the "
                                          "impostor and the LODs it replaces overlap 81%, seen from the side, and Impostor "
                                          "Match: Default needs at least 90%. The model draws its LODs."),
              std::string::npos)
        << noMatch.SelectedNotice;
    EXPECT_EQ(noMatch.SelectedNotice.find("not used"), std::string::npos)
        << "the row line already says that the impostor is not used: " << noMatch.SelectedNotice;
    EXPECT_NE(noMatch.SelectedNotice.find("To fix: give thin parts, such as twigs or wires, more width in the LODs "
                                          "that the impostor replaces, or turn Impostor off for this model."),
              std::string::npos)
        << noMatch.SelectedNotice;
    EXPECT_EQ(noMatch.SelectedNoticeKind, EditorUI::InspectorNotice::Kind::Warning);
    EXPECT_EQ(noMatch.Content.Rows[0].Tooltip.find("the LODs while"), std::string::npos)
        << "the tooltip of an impostor that is not used names no switch: " << noMatch.Content.Rows[0].Tooltip;

    // The first bake of the far form: no file is on disk yet.
    farForm.State = FarBakeState::Checking;
    farForm.Match = {};
    farForm.FileBytes = 0u;
    const Editor::ModelImpostorList checking = ListOfOne(model, farForm);
    EXPECT_EQ(checking.Content.Rows[0].State, "Checking");
    EXPECT_EQ(checking.Content.Rows[0].Switch, "") << "the row states a size before the check has a result";
    EXPECT_NE(checking.Content.Rows[0].Tooltip.find("The size below which the impostor is used is known when the match "
                                                    "check ends."),
              std::string::npos)
        << checking.Content.Rows[0].Tooltip;
    EXPECT_EQ(checking.SelectedNotice, "");
    EXPECT_EQ(checking.Content.Count, std::format("1{}impostor ({} at most)", kNoBreakSpace,
                                                  Engine::Renderer::kMaxFarFormsPerModel))
        << "the first line states a size before an impostor has a file";
}

// A size that keeps too little of the thin parts limits the impostor, and the notice names the thin parts, the side
// they were seen from, the fix in the LODs and the looser preset.
TEST(ModelImpostorList, TheNoticeNamesTheThinParts)
{
    InitializeEngine();
    constexpr uint32 kRingDirection = 64u;
    const GUID model = GUID::Derive(GUID{}, "model-impostor-list-test/model");
    Editor::FarFormSummary thin = BakedAndFailedFarForms(model)[0];
    thin.Match.Sizes[3].ThinPartsKept = 0.70f;
    thin.Match.Sizes[3].ThinPartsKeptDirection = kRingDirection;
    const std::string limited = ListOfOne(model, thin).SelectedNotice;
    EXPECT_NE(limited.find(std::string("Seen from the side, the thin parts of the impostor match the LODs it replaces "
                                       "only up to 69") +
                           kNoBreakSpace + "px, so the impostor is used below 69" + kNoBreakSpace + "px, not below 98" +
                           kNoBreakSpace +
                           "px. To raise that size: give thin parts, such as twigs or wires, more width in the LODs "
                           "that the impostor replaces, or set Impostor Match to Loose in Project Settings > Level of "
                           "Detail."),
              std::string::npos)
        << limited;
}

// An impostor whose outline, brightness and thin parts pass at every size and whose lighting (M4) at its switch size
// is 0.12 of full light apart from its LODs: under Default it is used below the next size, and the notice names the
// lighting, the direction it was seen from and its fix, never the brightness.
TEST(ModelImpostorList, ARowLimitedByItsLightingNamesTheLighting)
{
    InitializeEngine();
    const GUID model = GUID::Derive(GUID{}, "model-impostor-list-test/model");
    Editor::FarFormSummary farForm = BakedAndFailedFarForms(model)[0];
    farForm.Match.NormalResponse = -0.12f;
    farForm.Match.NormalResponseDirection = farForm.Match.Sizes[2].TolerantOverlapDirection;

    const Editor::ModelImpostorList limited = ListOfOne(model, farForm);
    EXPECT_EQ(limited.Content.Rows[0].Switch, std::string("Used below 82") + kNoBreakSpace +
                                                  "px (98" + kNoBreakSpace +
                                                  "px when it matches the LODs it replaces)");
    EXPECT_NE(limited.SelectedNotice.find(std::string("Seen from the side, the lighting of the impostor matches the LODs "
                                                      "it replaces only up to 82") +
                                          kNoBreakSpace + "px"),
              std::string::npos)
        << limited.SelectedNotice;
    EXPECT_NE(limited.SelectedNotice.find("To raise that size: set Impostor Match to Loose in Project Settings > "
                                          "Level of Detail."),
              std::string::npos)
        << limited.SelectedNotice;
    EXPECT_EQ(limited.SelectedNotice.find("brightness"), std::string::npos) << limited.SelectedNotice;
}

// A renderer that the engine draws with, so the list reads the impostor match that the renderer applies.
class ModelImpostorListPresetTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        InitializeEngine();
        if (HasFatalFailure())
            return;
        m_Device = SharedHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(m_Services.Initialize(m_Device));
        ASSERT_TRUE(EngineCore::GetInstance().EnableRenderingLoop(&m_Services));
        m_Drawing = true;
    }

    void TearDown() override
    {
        if (m_Drawing)
            EngineCore::GetInstance().DisableRenderingLoop();
        if (m_Device)
            m_Services.Shutdown();
    }

    // First member: retires the shared device's releases after every other member has released its buffers.
    SharedDeviceReleaseRetirement m_ReleaseRetirement;
    Rendering::IDevice* m_Device = nullptr;
    Engine::Renderer::RenderServices m_Services;
    bool m_Drawing = false;
};

// Default limits the impostor to 82 px, because its outline overlap at 98 px is 87%; Loose takes it up to its switch
// size, and the notice of the limit goes.
TEST_F(ModelImpostorListPresetTest, TheRowStatesTheMatchUnderTheProjectsImpostorMatch)
{
    const GUID model = GUID::Derive(GUID{}, "model-impostor-list-test/model");
    Editor::FarFormSummary farForm = BakedAndFailedFarForms(model)[0];
    farForm.Match.Sizes[2].TolerantOverlap = 0.87f;

    m_Services.GetViewLodPolicy().SetFarMatchPreset(Engine::Renderer::FarMatchPreset::Default);
    const Editor::ModelImpostorList standard = ListOfOne(model, farForm);
    EXPECT_EQ(standard.Content.Rows[0].Switch, std::string("Used below 82") + kNoBreakSpace +
                                                   "px (98" + kNoBreakSpace +
                                                   "px when it matches the LODs it replaces)");
    EXPECT_NE(standard.SelectedNotice.find(", or set Impostor Match to Loose in Project Settings > Level of Detail."),
              std::string::npos)
        << "the notice names the preset that raises the size: " << standard.SelectedNotice;

    m_Services.GetViewLodPolicy().SetFarMatchPreset(Engine::Renderer::FarMatchPreset::Loose);
    const Editor::ModelImpostorList loose = ListOfOne(model, farForm);
    EXPECT_EQ(loose.Content.Rows[0].Switch, std::string("Used below 98") + kNoBreakSpace + "px");
    EXPECT_EQ(loose.SelectedNotice, "") << "a match at the switch size needs no notice";

    // At 80% Loose also limits the impostor to 82 px, so the notice does not name Loose.
    farForm.Match.Sizes[2].TolerantOverlap = 0.80f;
    m_Services.GetViewLodPolicy().SetFarMatchPreset(Engine::Renderer::FarMatchPreset::Default);
    const std::string sameUnderLoose = ListOfOne(model, farForm).SelectedNotice;
    EXPECT_NE(sameUnderLoose.find(std::string("used below 82") + kNoBreakSpace + "px, not below 98"), std::string::npos)
        << sameUnderLoose;
    EXPECT_EQ(sameUnderLoose.find("Impostor Match to Loose"), std::string::npos) << sameUnderLoose;
}

// Under Strict an impostor whose outline overlap is 91% at every size matches at no size: the row says in words that
// it is not used, never that it is used below 0 px, and the notice names Strict as the source of the limit and Default
// as a fix.
TEST_F(ModelImpostorListPresetTest, UnderStrictARowThatMatchesAtNoSizeSaysThatItIsNotUsed)
{
    const GUID model = GUID::Derive(GUID{}, "model-impostor-list-test/model");
    Editor::FarFormSummary farForm = BakedAndFailedFarForms(model)[0];
    for (FarMatchSizeRecord& size : farForm.Match.Sizes)
        size.TolerantOverlap = 0.91f;

    m_Services.GetViewLodPolicy().SetFarMatchPreset(Engine::Renderer::FarMatchPreset::Strict);
    const Editor::ModelImpostorList strict = ListOfOne(model, farForm);
    EXPECT_EQ(strict.Content.Rows[0].Switch, "Not used: no close match to the LODs it replaces at any size");
    EXPECT_EQ(strict.Content.Rows[0].State, "No match");
    EXPECT_EQ(strict.SelectedNoticeKind, EditorUI::InspectorNotice::Kind::Warning);
    // The notice names the setting that sets the limit, and Default, the nearest preset that gives a match.
    EXPECT_NE(strict.SelectedNotice.find("overlap 91%, seen from the side, and Impostor Match: Strict needs at least 93%."),
              std::string::npos)
        << strict.SelectedNotice;
    EXPECT_NE(strict.SelectedNotice.find(", set Impostor Match to Default in Project Settings > Level of Detail, or "
                                         "turn Impostor off for this model."),
              std::string::npos)
        << strict.SelectedNotice;
    EXPECT_EQ(strict.SelectedNotice.find("not used"), std::string::npos) << strict.SelectedNotice;

    m_Services.GetViewLodPolicy().SetFarMatchPreset(Engine::Renderer::FarMatchPreset::Default);
    EXPECT_EQ(ListOfOne(model, farForm).Content.Rows[0].Switch,
              std::string("Used below 98") + kNoBreakSpace + "px");
}

// Under Strict an impostor that fails Default too, but matches under Loose, names Loose as the fix.
TEST_F(ModelImpostorListPresetTest, TheNoMatchFixNamesTheNearestLooserPresetThatMatches)
{
    const GUID model = GUID::Derive(GUID{}, "model-impostor-list-test/model");
    Editor::FarFormSummary farForm = BakedAndFailedFarForms(model)[0];
    for (FarMatchSizeRecord& size : farForm.Match.Sizes)
        size.TolerantOverlap = 0.87f;
    m_Services.GetViewLodPolicy().SetFarMatchPreset(Engine::Renderer::FarMatchPreset::Strict);
    const std::string strict = ListOfOne(model, farForm).SelectedNotice;
    EXPECT_NE(strict.find(", set Impostor Match to Loose in Project Settings > Level of Detail, or "), std::string::npos)
        << strict;
}

// Under Strict an impostor limited to 82 px by an outline overlap of 91% at 98 px matches at its switch size under
// Default, so the notice of the limit names Default, the nearest looser preset that raises the size, not Loose.
TEST_F(ModelImpostorListPresetTest, TheLimitNoticeNamesTheNearestLooserPresetThatRaisesTheSize)
{
    const GUID model = GUID::Derive(GUID{}, "model-impostor-list-test/model");
    Editor::FarFormSummary farForm = BakedAndFailedFarForms(model)[0];
    farForm.Match.Sizes[2].TolerantOverlap = 0.91f;
    m_Services.GetViewLodPolicy().SetFarMatchPreset(Engine::Renderer::FarMatchPreset::Strict);
    const Editor::ModelImpostorList strict = ListOfOne(model, farForm);
    ASSERT_EQ(strict.Content.Rows[0].Switch, std::string("Used below 82") + kNoBreakSpace + "px (98" + kNoBreakSpace +
                                                 "px when it matches the LODs it replaces)");
    EXPECT_NE(strict.SelectedNotice.find(", or set Impostor Match to Default in Project Settings > Level of Detail."),
              std::string::npos)
        << strict.SelectedNotice;
    EXPECT_EQ(strict.SelectedNotice.find("Loose"), std::string::npos) << strict.SelectedNotice;
}

// An open list rebuilds when the project's impostor match changes, so its rows state the match of the new preset.
TEST_F(ModelImpostorListPresetTest, AnOpenListRebuildsWhenTheImpostorMatchChanges)
{
    Editor::RenderGraphTickRegistry ticks;
    Editor::FarRepresentationEditorService service(m_Services, ticks, EngineCore::GetInstance().GetAssetManager());
    std::vector<std::function<void()>> frameChecks;
    int refreshes = 0;
    InspectorContext context{};
    context.FrameRefreshCallbacks = &frameChecks;
    context.RequestInspectorRefresh = [&refreshes] { ++refreshes; };
    UIElement root;
    Editor::AddModelFarFormsSection(&root, GUID::Derive(GUID{}, "model-impostor-list-test/model"), context);
    ASSERT_EQ(frameChecks.size(), 1u);

    frameChecks[0]();
    EXPECT_EQ(refreshes, 0) << "the list rebuilt with nothing changed";
    m_Services.GetViewLodPolicy().SetFarMatchPreset(Engine::Renderer::FarMatchPreset::Loose);
    frameChecks[0]();
    EXPECT_EQ(refreshes, 1) << "the list keeps the text of the earlier impostor match";
}

// A miss on brightness at every size states the smallest miss, never printed as the limit (3.04% is not "3.0%"), and
// the limit of the preset in effect. The brightness is the impostor's own draw, so the notice names that draw and only
// the looser preset that matches as the fix: no material can change it.
TEST(ModelImpostorList, ABrightnessMissNamesTheImpostorsOwnDrawAndThePresetToFix)
{
    InitializeEngine();
    const GUID model = GUID::Derive(GUID{}, "model-impostor-list-test/model");
    Editor::FarFormSummary brighter = BakedAndFailedFarForms(model)[0];
    const float misses[] = {0.06f, 0.05f, 0.0304f, 0.04f, 0.05f};
    for (std::size_t index = 0; index < brighter.Match.Sizes.size(); ++index)
        brighter.Match.Sizes[index].Luminance = misses[index];
    const Editor::ModelImpostorList authored = ListOfOne(model, brighter);
    EXPECT_NE(authored.SelectedNotice.find("At every size that the match check draws, the impostor's own draw is at "
                                           "least 3.04% brighter than the LODs it replaces, and Impostor Match: Default "
                                           "allows 3%."),
              std::string::npos)
        << authored.SelectedNotice;
    // Loose allows 5%, so at every size but the largest the impostor matches under Loose.
    EXPECT_NE(authored.SelectedNotice.find("To fix: set Impostor Match to Loose in Project Settings > Level of Detail, "
                                           "or turn Impostor off for this model."),
              std::string::npos)
        << authored.SelectedNotice;
    EXPECT_EQ(authored.SelectedNotice.find("materials"), std::string::npos) << authored.SelectedNotice;

    // A miss at the smallest size alone names that size as the smallest that the check draws.
    Editor::FarFormSummary darker = BakedAndFailedFarForms(model)[0];
    darker.Match.Sizes.back().Luminance = -0.04f;
    const std::string darkerNotice = ListOfOne(model, darker).SelectedNotice;
    EXPECT_NE(darkerNotice.find(std::string("At 69") + kNoBreakSpace +
                                "px, the smallest size that the match check draws, the impostor's own draw is 4% darker "
                                "than the LODs it replaces, and Impostor Match: Default allows 3%."),
              std::string::npos)
        << darkerNotice;

    // A brightness limit that no looser preset raises gives no fix sentence.
    Editor::FarFormSummary limited = BakedAndFailedFarForms(model)[0];
    limited.Match.Sizes[2].Luminance = 0.06f;
    const std::string limitedNotice = ListOfOne(model, limited).SelectedNotice;
    EXPECT_NE(limitedNotice.find("the brightness of the impostor's own draw matches the LODs it replaces only up to 82"),
              std::string::npos)
        << limitedNotice;
    EXPECT_EQ(limitedNotice.find("To raise that size"), std::string::npos) << limitedNotice;
}

// The notice of a limited impostor and the notice of an impostor with no match name one fix in the same words.
TEST(ModelImpostorList, TheLimitAndTheNoMatchNoticesNameOneFixInTheSameWords)
{
    InitializeEngine();
    const GUID model = GUID::Derive(GUID{}, "model-impostor-list-test/model");
    Editor::FarFormSummary farForm = BakedAndFailedFarForms(model)[0];
    const std::string fix = "give thin parts, such as twigs or wires, more width in the LODs that the impostor replaces";

    farForm.Match.Sizes[2].TolerantOverlap = 0.80f;
    const std::string limited = ListOfOne(model, farForm).SelectedNotice;
    EXPECT_NE(limited.find("To raise that size: " + fix + "."), std::string::npos) << limited;

    for (FarMatchSizeRecord& size : farForm.Match.Sizes)
        size.TolerantOverlap = 0.80f;
    const std::string noMatch = ListOfOne(model, farForm).SelectedNotice;
    EXPECT_NE(noMatch.find("To fix: " + fix + ", or turn Impostor off for this model."), std::string::npos) << noMatch;
}

// A switch size above the checked ladder: the row states the largest checked size and the switch size, and the
// notice says why and how to fix it.
TEST(ModelImpostorList, ASwitchSizeAboveTheCheckedSizesStatesTheLargestCheckedSize)
{
    InitializeEngine();
    const GUID model = GUID::Derive(GUID{}, "model-impostor-list-test/model");
    Editor::FarFormSummary farForm = BakedAndFailedFarForms(model)[0];
    farForm.Switch = {85'000u, 900.0f, 256u};
    farForm.Match.SwitchSizePx = 900.0f;
    farForm.Match.Sizes = {SizeSeenFromTheSide(636.4f, 0.95f), SizeSeenFromTheSide(535.1f, 0.95f)};
    const Editor::ModelImpostorList list = ListOfOne(model, farForm);
    EXPECT_EQ(list.Content.Rows[0].Switch, std::string("Used below 636") + kNoBreakSpace +
                                               "px (the largest size that the match check draws)");
    EXPECT_NE(list.SelectedNotice.find(std::string("The match check draws no size above 636") + kNoBreakSpace +
                                       "px, so the impostor is used below 636" + kNoBreakSpace + "px, not below the 900" +
                                       kNoBreakSpace +
                                       "px that the triangle count of its last LOD gives. To fix: give the last LOD "
                                       "fewer triangles."),
              std::string::npos)
        << list.SelectedNotice;
    EXPECT_EQ(list.SelectedNoticeKind, EditorUI::InspectorNotice::Kind::Information);
}

// The longest line that a row states, laid out over the editor's sheets at the width that a row of the list has in an
// Inspector whose content is 365 px wide: the line wraps onto a second line, and every glyph of it is inside the row.
TEST(ModelImpostorList, TheLongestRowLineWrapsInsideItsRowAtTheUsualInspectorWidth)
{
    // The row's plate in an Inspector whose content is 365 px wide.
    constexpr uint32_t kRowWidthPx = 317u;
    // Glyph quads are snapped to device pixels, so an edge can move by up to half a pixel.
    constexpr float kEdgeTolerancePx = 0.5f;
    InitializeEngine();
    const GUID model = GUID::Derive(GUID{}, "model-impostor-list-test/model");
    Editor::FarFormSummary farForm = BakedAndFailedFarForms(model)[0];
    farForm.Switch = {85'000u, 900.0f, 256u};
    farForm.Match.SwitchSizePx = 900.0f;
    farForm.Match.Sizes = {SizeSeenFromTheSide(636.4f, 0.95f), SizeSeenFromTheSide(535.1f, 0.95f)};
    const std::string longest = std::string("Used below 636") + kNoBreakSpace +
                                "px (the largest size that the match check draws)";
    const Editor::FarFormRow::Content content = ListOfOne(model, farForm).Content.Rows[0];
    ASSERT_EQ(content.Switch, longest);

    auto root = std::make_unique<UIElement>();
    root->AddChild(std::make_unique<Editor::FarFormRow>(content, true, [] {}));
    InspectorLayoutTesting::InspectorLayoutFixture fixture;
    fixture.ViewportW = kRowWidthPx;
    fixture.ExtraSheets = {"Assets/UI/inspectors/FarFormList/FarFormList.css"};
    if (!fixture.Build(std::move(root)))
        GTEST_SKIP() << fixture.Diagnostic;
    UiRgHarness harness(fixture.Device);
    DriveUiRender(*fixture.Ui, harness);

    UIElement* top = fixture.Ui->GetRootElement();
    const UIElement* row = InspectorLayoutTesting::FindByClass(top, "far-form-row");
    const UIElement* line = top->FindById(HashStringId("far-form-row-switch"));
    ASSERT_NE(row, nullptr);
    ASSERT_NE(line, nullptr);
    EXPECT_NEAR(row->GetLayoutWidth(), static_cast<float>(kRowWidthPx), kEdgeTolerancePx);

    std::vector<UI::UIPrimitive> glyphs;
    for (uint16_t index = 0; const UI::UIPrimitive* primitive = fixture.Ui->PeekPrimitiveForTesting(*line, index); ++index)
        if (UI::GetMode(primitive->ModeAndFlags) == UI::PrimitiveMode::Slug)
            glyphs.push_back(*primitive);
    // Every character but a space draws one glyph; the text is ASCII but for its no-break space.
    std::string inked = longest;
    std::erase_if(inked, [](char character) { return character == ' ' || static_cast<unsigned char>(character) >= 0x80u; });
    ASSERT_EQ(glyphs.size(), inked.size()) << "the line draws fewer glyphs than its text holds: it is cut";

    const float left = row->GetLayoutX();
    const float right = left + row->GetLayoutWidth();
    const float bottom = row->GetLayoutY() + row->GetLayoutHeight();
    // The first glyph is a capital: a glyph that starts below its foot is on a later line.
    const float firstLineFoot = glyphs.front().Y + glyphs.front().H;
    bool wraps = false;
    for (const UI::UIPrimitive& glyph : glyphs)
    {
        EXPECT_GE(glyph.X, left - kEdgeTolerancePx);
        EXPECT_LE(glyph.X + glyph.W, right + kEdgeTolerancePx)
            << "a glyph ends at x " << glyph.X + glyph.W << ", right of the row's edge at " << right;
        EXPECT_LE(glyph.Y + glyph.H, bottom + kEdgeTolerancePx);
        wraps = wraps || glyph.Y > firstLineFoot;
    }
    EXPECT_TRUE(wraps) << "the line fits on one line at this width, so the test shows no wrap";
}

// A row's tooltip offers a selection only where it shows something new: never on the selected row, never on a row
// that has no atlas yet, and on a failed row only while no line of the list states its cause.
TEST(ModelImpostorList, ARowOffersASelectionOnlyWhereItShowsSomethingNew)
{
    InitializeEngine();
    const GUID model = GUID::Derive(GUID{}, "model-impostor-list-test/model");
    std::vector<Editor::FarFormSummary> farForms = BakedAndFailedFarForms(model);
    Editor::FarFormSummary queued = farForms[0];
    queued.Combination.Materials = {GUID::Derive(GUID{}, "model-impostor-list-test/autumn")};
    queued.State = FarBakeState::Queued;
    farForms.push_back(queued);
    const uint64 failed = ComputeFarIdentityHash(model, farForms[1].Combination);

    const Editor::ModelImpostorList first = Editor::BuildModelImpostorList(model, true, farForms, nullptr, std::nullopt);
    EXPECT_EQ(first.Content.Selected, 0u);
    EXPECT_EQ(first.Content.Rows[0].Tooltip.find("Select"), std::string::npos) << first.Content.Rows[0].Tooltip;
    EXPECT_NE(first.Content.Rows[1].Tooltip.find("Select to see the cause."), std::string::npos)
        << "no line of the list states the cause: " << first.Content.Rows[1].Tooltip;
    EXPECT_EQ(first.Content.Rows[2].Tooltip.find("Select"), std::string::npos)
        << "a queued impostor has no atlas to show: " << first.Content.Rows[2].Tooltip;

    const Editor::ModelImpostorList second = Editor::BuildModelImpostorList(model, true, farForms, nullptr, failed);
    EXPECT_EQ(second.Content.Selected, 1u);
    EXPECT_NE(second.Content.Rows[0].Tooltip.find("Select to see its atlas below."), std::string::npos)
        << second.Content.Rows[0].Tooltip;
    EXPECT_EQ(second.Content.Rows[1].Tooltip.find("Select"), std::string::npos) << second.Content.Rows[1].Tooltip;
}

// A placement whose impostor failed has a line with the cause, so the failed row's tooltip offers no selection, and
// the selected failed row shows no second notice under the list.
TEST_F(FarTreeTrackerTest, AFailedRowWhoseCauseTheListStatesOffersNoSelection)
{
    PlaceTree(Material("bark"), Material("leaves"));
    PlaceTree(Material("stone"), Material("leaves"));
    Frame();
    Frame();
    const Editor::ModelImpostorList list = List();
    ASSERT_EQ(LinesWith(list, std::string("1") + kNoBreakSpace + "placement cannot make an impostor: "), 2u);
    ASSERT_EQ(list.Content.Rows.size(), 2u);
    for (const Editor::FarFormRow::Content& row : list.Content.Rows)
    {
        ASSERT_EQ(row.State, "Failed");
        EXPECT_EQ(row.Tooltip.find("Select"), std::string::npos) << row.Tooltip;
    }
    EXPECT_EQ(list.SelectedNotice, "");
}

// The selected failed row shows its cause under the list when no line of the list states it; a baked row shows none.
TEST(ModelImpostorList, TheSelectedFailedRowStatesItsCauseWhereNoLineDoes)
{
    InitializeEngine();
    const GUID model = GUID::Derive(GUID{}, "model-impostor-list-test/model");
    std::vector<Editor::FarFormSummary> farForms = BakedAndFailedFarForms(model);
    farForms[1].Failure = "A part's material is missing.";
    const uint64 failed = ComputeFarIdentityHash(model, farForms[1].Combination);

    const Editor::ModelImpostorList baked = Editor::BuildModelImpostorList(model, true, farForms, nullptr, std::nullopt);
    EXPECT_EQ(baked.SelectedNotice, "");
    const Editor::ModelImpostorList list = Editor::BuildModelImpostorList(model, true, farForms, nullptr, failed);
    EXPECT_EQ(list.SelectedNotice, Editor::FarFormStatusView::FailedNotice(farForms[1].Failure));
}

// The first line counts the impostors, says that the limit is the most a model has, and how many baked files its size
// counts; the failed notice says that a failed impostor counts toward that limit.
TEST(ModelImpostorList, TheFirstLineSaysHowManyImpostorsAModelHasAtMost)
{
    InitializeEngine();
    const GUID model = GUID::Derive(GUID{}, "model-impostor-list-test/model");
    const std::vector<Editor::FarFormSummary> farForms = BakedAndFailedFarForms(model);

    const Editor::ModelImpostorList list = Editor::BuildModelImpostorList(model, true, farForms, nullptr, std::nullopt);
    EXPECT_EQ(list.Content.Count, std::format("2{}impostors ({} at most), 1 baked, 10.7 MB", kNoBreakSpace,
                                              Engine::Renderer::kMaxFarFormsPerModel));
    EXPECT_EQ(Editor::FarFormStatusView::FailedNotice("A part's material is missing."),
              std::format("A part's material is missing. The failed impostor counts toward the model's {} until its "
                          "cause is fixed.",
                          Engine::Renderer::kMaxFarFormsPerModel));
}

// While an impostor bakes again, and after its next bake failed, the file of its last bake stays on disk: its row and
// the first line count that file's size.
TEST(ModelImpostorList, TheListCountsTheFileOfTheLastBakeWhileTheImpostorBakesAgainAndAfterItFailed)
{
    InitializeEngine();
    const GUID model = GUID::Derive(GUID{}, "model-impostor-list-test/model");
    std::vector<Editor::FarFormSummary> farForms = BakedAndFailedFarForms(model);
    farForms[0].State = FarBakeState::Baking;
    farForms[1].FileBytes = farForms[0].FileBytes;

    const Editor::ModelImpostorList list = Editor::BuildModelImpostorList(model, true, farForms, nullptr, std::nullopt);
    ASSERT_EQ(list.Content.Rows.size(), 2u);
    const std::string detail = std::string("0") + kNoBreakSpace + "placements, 10.7 MB";
    EXPECT_EQ(list.Content.Rows[0].Detail, detail);
    EXPECT_EQ(list.Content.Rows[1].Detail, detail);
    EXPECT_EQ(list.Content.Count, std::format("2{}impostors ({} at most), 21.4 MB", kNoBreakSpace,
                                              Engine::Renderer::kMaxFarFormsPerModel));
}

// The caption under the atlas describes the file that the atlas shows: the current file of a baked impostor, with how
// its view size follows the switch; while the impostor bakes again, after its bake failed and until the new file's
// preview is made, the file of the last good bake, with that file's views and size, not those of the new request.
TEST(ModelImpostorList, TheCaptionDescribesTheFileThatTheAtlasShows)
{
    InitializeEngine();
    const GUID model = GUID::Derive(GUID{}, "model-impostor-list-test/model");
    std::vector<Editor::FarFormSummary> farForms = BakedAndFailedFarForms(model);
    const std::string materials = Editor::ImpostorMaterialNames(farForms[0].Combination);
    farForms[0].Preview = {"far-form-preview/last", "last.gefar", 16u, 128u, 11'200'000u};

    EXPECT_EQ(SelectedCaptionOf(model, farForms),
              materials + ": " + Editor::FarFormStatusView::PreviewCaption(farForms[0].Switch, 11'200'000u));

    const std::string lastBake =
        std::format("Last good bake of {}: 16 x 16 views of 128{}px, 10.7 MB.", materials, kNoBreakSpace);
    farForms[0].Switch = {500u, 50.46f, 64u};
    farForms[0].PreviewIsEarlier = true;
    for (const FarBakeState state : {FarBakeState::Baking, FarBakeState::Failed, FarBakeState::Baked})
    {
        farForms[0].State = state;
        EXPECT_EQ(SelectedCaptionOf(model, farForms), lastBake) << static_cast<int>(state);
    }

    farForms[0].State = FarBakeState::Baking;
    farForms[0].Preview = {};
    farForms[0].PreviewIsEarlier = false;
    EXPECT_EQ(SelectedCaptionOf(model, farForms), "") << "an impostor that bakes with no earlier atlas shows none";
}

// The caption says how the view size follows the switch size; above the largest view size, it says instead that the
// impostor is drawn larger than its views.
TEST(ModelImpostorList, TheCaptionSaysWhenTheImpostorIsDrawnLargerThanItsViews)
{
    const std::string caption = Editor::FarFormStatusView::PreviewCaption({500u, 50.46f, 64u}, 0u);
    EXPECT_NE(caption.find(std::string("views of 64") + kNoBreakSpace + "px"), std::string::npos) << caption;
    EXPECT_NE(caption.find(std::string("the 50") + kNoBreakSpace +
                           "px that its triangle count asks for, rounded up to a power of two from 32 to 256"),
              std::string::npos)
        << caption;

    const float aboveLargest = static_cast<float>(kFarFormLargestFrameSize) * 1.25f;
    const std::string largest =
        Editor::FarFormStatusView::PreviewCaption({20'000u, aboveLargest, kFarFormLargestFrameSize}, 0u);
    EXPECT_EQ(largest.find("rounded up"), std::string::npos) << largest;
    EXPECT_NE(largest.find(std::format("The view size is the largest, {}{}px, so between that and the {:.0f}{}px switch "
                                       "size the impostor is drawn larger than its views.",
                                       kFarFormLargestFrameSize, kNoBreakSpace, aboveLargest, kNoBreakSpace)),
              std::string::npos)
        << largest;
}

// At the largest view size the views still follow the switch size; only above it is the impostor drawn larger.
TEST(ModelImpostorList, TheCaptionSaysDrawnLargerOnlyAboveTheLargestViewSize)
{
    const auto largest = static_cast<float>(kFarFormLargestFrameSize);
    const std::string at = Editor::FarFormStatusView::PreviewCaption({20'000u, largest, kFarFormLargestFrameSize}, 0u);
    EXPECT_NE(at.find("rounded up"), std::string::npos) << at;
    const std::string above =
        Editor::FarFormStatusView::PreviewCaption({20'000u, largest + 1.0f, kFarFormLargestFrameSize}, 0u);
    EXPECT_NE(above.find("drawn larger than its views"), std::string::npos) << above;
}
