// The project material warm-up's lifetime and project-switch contract, driven
// through the service's own pump with an injected pool and clock. The material
// system is never initialized, so a warm-up batch compiles nothing; the
// world-pass keyword resolver, which the pump calls once per submitted batch,
// counts the batches.

#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ImportedMaterialCache.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialPrewarmVariants.h"
#include "Engine/Rendering/ModelMaterialBridge.h"
#include "Engine/Rendering/ProjectMaterialPrewarmService.h"
#include "FileSystem/FileReadQueue.h"
#include "ImportGate.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Jobs/JoinOnScopeExit.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "TestTempDir.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace GameEngine::Engine::Renderer
{
// Test-only seam onto the listing hook of ProjectMaterialPrewarmService.
struct ProjectMaterialPrewarmServiceTestAccess
{
    static void SetListingHook(ProjectMaterialPrewarmService& service, std::function<void()> hook)
    {
        service.SetListingHookForTests(std::move(hook));
    }
};
} // namespace GameEngine::Engine::Renderer

namespace
{
using Clock = std::chrono::steady_clock;

// Opens the gate and drains the pool on scope exit so an early assertion cannot
// leave the service waiting on a closed gate or a listing reading a shut-down registry.
struct ListingGateCleanup
{
    std::shared_ptr<Testing::ImportGate> Gate;
    std::function<void()> DrainPool;

    ~ListingGateCleanup()
    {
        Gate->Release();
        if (DrainPool)
            DrainPool();
    }
};

// Records when a concurrent destructor call begins, finishes and whether the gate had opened.
class DestructorSignal
{
  public:
    void MarkStarted()
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_Started = true;
        m_Changed.notify_all();
    }

    void MarkFinished(bool listingReleased)
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_ListingReleased = listingReleased;
        m_Finished = true;
        m_Changed.notify_all();
    }

    bool WaitUntilStarted(std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(m_Mutex);
        return m_Changed.wait_for(lock, timeout, [this] { return m_Started; });
    }

    bool WaitUntilFinished(std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(m_Mutex);
        return m_Changed.wait_for(lock, timeout, [this] { return m_Finished; });
    }

    bool SawListingReleased() const
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        return m_ListingReleased;
    }

  private:
    mutable std::mutex m_Mutex;
    std::condition_variable m_Changed;
    bool m_Started = false;
    bool m_Finished = false;
    bool m_ListingReleased = false;
};

void DestroyServiceAndRecord(std::unique_ptr<ProjectMaterialPrewarmService>& service,
                             const Testing::ImportGate& gate, DestructorSignal& signal)
{
    signal.MarkStarted();
    service.reset();
    signal.MarkFinished(gate.IsReleased());
}

struct TestProject
{
    fs::path Root;
    std::unique_ptr<AssetManager> Assets;
};

class ProjectMaterialPrewarmServiceTest : public ::testing::Test
{
protected:
    void TearDown() override
    {
        for (TestProject* project : {&m_ProjectA, &m_ProjectB})
        {
            if (project->Assets)
                project->Assets->Shutdown();
            project->Assets.reset();
            std::error_code ec;
            if (!project->Root.empty())
                fs::remove_all(project->Root, ec);
        }
    }

    // A project whose one model carries a derived-cache record of `recordedMaterials` materials.
    void MakeProject(TestProject& project, const char* name, int recordedMaterials)
    {
        project.Root = TestUtils::MakeUniqueTempDirectory(name);
        std::error_code error;
        fs::create_directories(project.Root / "Assets" / "Models", error);
        const fs::path modelPath = project.Root / "Assets" / "Models" / "recorded.glb";
        std::ofstream(modelPath, std::ios::binary) << "model bytes";

        project.Assets = std::make_unique<AssetManager>();
        ASSERT_TRUE(project.Assets->Initialize(project.Root / "Assets", &m_ReadQueue,
                                               project.Root / "AssetDatabase.assetdb",
                                               project.Root / ".Cache" / "AssetDatabase"));
        project.Assets->WaitForStartupScan();
        AssetRegistry& registry = project.Assets->GetRegistry();
        AssetMetadata model;
        ASSERT_TRUE(registry.TryGetAssetMetadata(modelPath, model));
        ASSERT_EQ(model.Type, AssetType::Model);

        Vector<ImportedMaterialData> materials(static_cast<size_t>(recordedMaterials));
        for (int index = 0; index < recordedMaterials; ++index)
        {
            materials[index].Name = std::string(name) + "_material" + std::to_string(index);
            materials[index].DiffuseColor[3] = 1.0f;
        }
        const auto record = ImportedMaterialCacheFile(registry, modelPath, model.Guid);
        ASSERT_TRUE(record.has_value());
        ASSERT_EQ(WriteImportedMaterialCache(*record, materials), ImportedMaterialCacheWrite::Written);
    }

    // A registered default .material named `stem` in the project's asset root.
    GUID WriteMaterial(const TestProject& project, const std::string& stem)
    {
        MaterialDocument doc;
        doc.materialName = stem;
        const fs::path path = project.Root / "Assets" / (stem + ".material");
        std::ofstream(path, std::ios::binary) << SerializeMaterialDocument(doc).dump(2);
        AssetRegistry& registry = project.Assets->GetRegistry();
        EXPECT_TRUE(registry.RegisterAsset(path));
        return registry.GetAssetGUID(path);
    }

    void Update(ProjectMaterialPrewarmService& service, const TestProject& project)
    {
        service.Update(*project.Assets, m_Materials, m_Pool, project.Root, m_Now, m_Resolver);
    }

    // Pumps frames until `done` holds. Each frame starts with no pool task or project load in
    // flight, so it reads the listing or load that the frame before it started, and the injected
    // clock moves a second per frame: the frames that `done` takes do not depend on machine speed.
    bool PumpUntil(ProjectMaterialPrewarmService& service, const TestProject& project,
                   const std::function<bool()>& done)
    {
        for (int frame = 0; frame < kPumpFrameLimit; ++frame)
        {
            if (!WaitForIdle())
            {
                ADD_FAILURE() << "work in flight never finished, so frame " << frame << " cannot start";
                return false;
            }
            Update(service, project);
            if (done())
                return true;
            m_Now += 1s;
        }
        return false;
    }

    void PumpFrames(ProjectMaterialPrewarmService& service, const TestProject& project, int frames)
    {
        for (int frame = 0; frame < frames; ++frame)
        {
            if (!WaitForIdle())
            {
                ADD_FAILURE() << "work in flight never finished, so frame " << frame << " cannot start";
                return;
            }
            Update(service, project);
            m_Now += 1s;
        }
    }

    // True when either test project has an async asset load in flight.
    bool HasInFlightLoads() const
    {
        for (const TestProject* project : {&m_ProjectA, &m_ProjectB})
        {
            if (project->Assets && project->Assets->GetInFlightLoadCount() != 0)
                return true;
        }
        return false;
    }

    // True when no project load is in flight and the pool holds no queued or running task,
    // Background tasks included, within the deadline. Checks loads and BackgroundQueued before
    // PendingTasks because both drop before the worker finishes the task.
    bool WaitForIdle()
    {
        const Clock::time_point deadline = Clock::now() + kIdleDeadline;
        while (HasInFlightLoads() || m_Pool.GetBackgroundQueuedForTests() != 0 ||
               m_Pool.GetPendingTasksApprox() != 0 || m_Pool.GetApproximateQueueSize() != 0)
        {
            if (Clock::now() >= deadline)
                return false;
            std::this_thread::sleep_for(1ms);
        }
        return true;
    }

    // Lets the project listing start, run and be read, then steps the injected clock past the
    // quiet period after it. A frame lasts a second: the listing starts 2 s after the first
    // frame, and the frame after it reads it, because each frame waits for work in flight to finish.
    bool SettleTheListing(ProjectMaterialPrewarmService& service, const TestProject& project)
    {
        for (int frame = 0; frame < kFramesToReadTheListing; ++frame)
        {
            if (!WaitForIdle())
                return false;
            Update(service, project);
            m_Now += 1s;
        }
        m_Now += kPastAnyQuietPeriod;
        return WaitForIdle();
    }

    static constexpr int kPumpFrameLimit = 2000;
    static constexpr std::chrono::seconds kIdleDeadline{10};
    static constexpr int kFramesToReadTheListing = 5;
    static constexpr std::chrono::minutes kPastAnyQuietPeriod{10};
    static constexpr std::chrono::seconds kListingGateTimeout{10};
    // Long enough for an unjoined destructor to return; a joined destructor stays
    // blocked until the gate opens, so machine load cannot trigger a false failure.
    static constexpr std::chrono::milliseconds kDestructorBlockedProbe{50};

    JobSystem::WorkStealingThreadPool m_Pool{2};
    FileSystem::FileReadQueue m_ReadQueue{m_Pool};
    MaterialSystem m_Materials;
    int m_WarmedBatches = 0;
    std::function<Rendering::MaterialKeyword()> m_Resolver = [this] {
        ++m_WarmedBatches;
        return Rendering::MaterialKeyword::None;
    };
    Clock::time_point m_Now = Clock::now();
    TestProject m_ProjectA;
    TestProject m_ProjectB;
};
} // namespace

// Opening another project mid-warm-up drops what is left of the first project's
// queue: afterwards only the new project's materials are warmed.
TEST_F(ProjectMaterialPrewarmServiceTest, ProjectSwitchWarmsOnlyTheNewProject)
{
    MakeProject(m_ProjectA, "ge_prewarm_switch_a", 3);
    MakeProject(m_ProjectB, "ge_prewarm_switch_b", 2);

    ProjectMaterialPrewarmService service;
    ASSERT_TRUE(PumpUntil(service, m_ProjectA, [this] { return m_WarmedBatches == 1; }));
    ASSERT_TRUE(PumpUntil(service, m_ProjectB, [this] { return m_WarmedBatches == 3; }));
    PumpFrames(service, m_ProjectB, 200);
    EXPECT_EQ(m_WarmedBatches, 3) << "the first project's remaining materials were warmed after the switch";
}

// A listing taken for the project that was open when it started is discarded when
// the project changes before its result is read, so the closed project's
// materials never reach the queue.
TEST_F(ProjectMaterialPrewarmServiceTest, ListingOfAClosedProjectIsDiscarded)
{
    MakeProject(m_ProjectA, "ge_prewarm_epoch_a", 3);
    MakeProject(m_ProjectB, "ge_prewarm_epoch_b", 0);
    const auto startListing = [this](ProjectMaterialPrewarmService& service) {
        Update(service, m_ProjectA);  // the project opens: an idle delay starts
        m_Now += 3s;
        Update(service, m_ProjectA);  // the delay has passed: the listing is submitted
    };

    // Control: with no switch, the same steps list and warm the project.
    {
        ProjectMaterialPrewarmService control;
        startListing(control);
        ASSERT_TRUE(PumpUntil(control, m_ProjectA, [this] { return m_WarmedBatches == 3; }));
    }

    m_WarmedBatches = 0;
    ProjectMaterialPrewarmService service;
    startListing(service);
    PumpFrames(service, m_ProjectB, 200);
    EXPECT_EQ(m_WarmedBatches, 0) << "the closed project's listing reached the queue";
}

// Destroying the service waits for a listing in flight: the listing reads the
// asset registry, which the engine destroys right after the renderer.
TEST_F(ProjectMaterialPrewarmServiceTest, DestructionWaitsForTheListingInFlight)
{
    MakeProject(m_ProjectA, "ge_prewarm_join", 0);

    auto gate = std::make_shared<Testing::ImportGate>();
    auto service = std::make_unique<ProjectMaterialPrewarmService>();
    ListingGateCleanup cleanup{gate, [this] { (void)WaitForIdle(); }};
    ProjectMaterialPrewarmServiceTestAccess::SetListingHook(*service, [gate] { gate->Hold(); });

    Update(*service, m_ProjectA);
    m_Now += 3s;
    Update(*service, m_ProjectA); // submits the listing
    ASSERT_TRUE(gate->WaitForEntered(1))
        << "the background listing never reached its hook";

    DestructorSignal destructorSignal;
    std::thread destructorThread(DestroyServiceAndRecord, std::ref(service), std::cref(*gate),
                                 std::ref(destructorSignal));
    Tests::JoinOnScopeExit joinDestructor({&destructorThread, 1}, [gate] { gate->Release(); });

    ASSERT_TRUE(destructorSignal.WaitUntilStarted(kListingGateTimeout))
        << "the destructor thread never started";
    EXPECT_FALSE(destructorSignal.WaitUntilFinished(kDestructorBlockedProbe))
        << "the destructor returned while the listing was still blocked at the gate";

    gate->Release();
    ASSERT_TRUE(destructorSignal.WaitUntilFinished(kListingGateTimeout))
        << "the destructor did not return after the listing gate opened";
    destructorThread.join();

    EXPECT_TRUE(destructorSignal.SawListingReleased())
        << "the destructor returned before the listing gate opened";
    EXPECT_TRUE(WaitForIdle()) << "the listing task never drained from the pool";
}

// A deleted model's record is deleted with it, so records do not outlive the
// models they describe.
TEST_F(ProjectMaterialPrewarmServiceTest, DeletedModelTakesItsRecordWithIt)
{
    MakeProject(m_ProjectA, "ge_prewarm_delete", 1);
    AssetRegistry& registry = m_ProjectA.Assets->GetRegistry();
    const fs::path modelPath = m_ProjectA.Root / "Assets" / "Models" / "recorded.glb";
    const GUID modelGuid = registry.GetAssetGUID(modelPath);
    const auto record = ImportedMaterialCacheFile(registry, modelPath, modelGuid);
    ASSERT_TRUE(record.has_value());
    ASSERT_TRUE(fs::exists(*record));

    ProjectMaterialPrewarmService service;
    Update(service, m_ProjectA);
    m_ProjectA.Assets->GetEventDispatcher().DispatchEvent(
        AssetEvent(AssetEventType::AssetDestroyed, modelGuid, AssetType::Model, modelPath.string()));
    EXPECT_FALSE(fs::exists(*record));
}

// A material removed while it waits in the queue is never warmed: an Undo of a
// create removes the material, and the shader graph it names, before its turn.
TEST_F(ProjectMaterialPrewarmServiceTest, RemovedMaterialLeavesTheQueue)
{
    MakeProject(m_ProjectA, "ge_prewarm_removed", 0);
    ProjectMaterialPrewarmService service;
    PumpFrames(service, m_ProjectA, 20);
    ASSERT_EQ(m_WarmedBatches, 0) << "the empty project's listing warmed a material";

    const GUID removed = WriteMaterial(m_ProjectA, "Removed");
    const GUID kept = WriteMaterial(m_ProjectA, "Kept");
    // The editor keeps a created material loaded, so a load after its removal still succeeds.
    const SharedPtr<Asset> resident = m_ProjectA.Assets->LoadAssetAsync(removed).get();
    ASSERT_NE(dynamic_cast<MaterialAsset*>(resident.get()), nullptr);

    AssetEventDispatcher& events = m_ProjectA.Assets->GetEventDispatcher();
    events.DispatchEvent(AssetEvent(AssetEventType::AssetCreated, removed, AssetType::Material, "Removed.material"));
    events.DispatchEvent(AssetEvent(AssetEventType::AssetCreated, kept, AssetType::Material, "Kept.material"));
    Update(service, m_ProjectA);
    events.DispatchEvent(AssetEvent(AssetEventType::AssetDestroyed, removed, AssetType::Material, "Removed.material"));

    ASSERT_TRUE(PumpUntil(service, m_ProjectA, [this] { return m_WarmedBatches == 1; }))
        << "the material that stays was not warmed";
    PumpFrames(service, m_ProjectA, 200);
    EXPECT_EQ(m_WarmedBatches, 1) << "the removed material was warmed";
}

// A material removed while its load is in flight is not warmed: the load's result
// is dropped.
TEST_F(ProjectMaterialPrewarmServiceTest, MaterialRemovedWhileLoadingIsNotWarmed)
{
    MakeProject(m_ProjectA, "ge_prewarm_removed_loading", 0);
    ProjectMaterialPrewarmService service;
    ASSERT_TRUE(SettleTheListing(service, m_ProjectA)) << "work in flight never finished";
    ASSERT_EQ(m_WarmedBatches, 0) << "the empty project's listing warmed a material";

    const GUID kept = WriteMaterial(m_ProjectA, "Kept");
    const GUID removed = WriteMaterial(m_ProjectA, "Removed");
    for (const GUID& guid : {kept, removed})
        ASSERT_NE(dynamic_cast<MaterialAsset*>(m_ProjectA.Assets->LoadAssetAsync(guid).get().get()), nullptr);
    AssetEventDispatcher& events = m_ProjectA.Assets->GetEventDispatcher();

    // Control: a frame takes a resident material and starts its load; the next frame warms it.
    events.DispatchEvent(AssetEvent(AssetEventType::AssetCreated, kept, AssetType::Material, "Kept.material"));
    ASSERT_TRUE(WaitForIdle()) << "work in flight never finished, so no frame can start the load";
    Update(service, m_ProjectA);
    ASSERT_TRUE(WaitForIdle()) << "the load of the kept material never finished";
    m_Now += 1s;
    Update(service, m_ProjectA);
    ASSERT_EQ(m_WarmedBatches, 1) << "the load did not start and finish in two frames";
    PumpFrames(service, m_ProjectA, 60);

    events.DispatchEvent(AssetEvent(AssetEventType::AssetCreated, removed, AssetType::Material, "Removed.material"));
    ASSERT_TRUE(WaitForIdle()) << "work in flight never finished, so no frame can start the load";
    Update(service, m_ProjectA);
    events.DispatchEvent(AssetEvent(AssetEventType::AssetDestroyed, removed, AssetType::Material, "Removed.material"));
    PumpFrames(service, m_ProjectA, 200);
    EXPECT_EQ(m_WarmedBatches, 1) << "the material removed while it loaded was warmed";
}

// Create, Undo and Redo of a material warm it once. A create raises Created and then
// Modified, and the Redo raises both again.
TEST_F(ProjectMaterialPrewarmServiceTest, CreateUndoRedoWarmsTheMaterialOnce)
{
    MakeProject(m_ProjectA, "ge_prewarm_redo", 0);
    ProjectMaterialPrewarmService service;
    PumpFrames(service, m_ProjectA, 20);
    ASSERT_EQ(m_WarmedBatches, 0) << "the empty project's listing warmed a material";

    const GUID material = WriteMaterial(m_ProjectA, "Redone");
    AssetEventDispatcher& events = m_ProjectA.Assets->GetEventDispatcher();
    for (const AssetEventType type : {AssetEventType::AssetCreated, AssetEventType::AssetModified,
                                      AssetEventType::AssetDestroyed, AssetEventType::AssetCreated,
                                      AssetEventType::AssetModified})
        events.DispatchEvent(AssetEvent(type, material, AssetType::Material, "Redone.material"));

    ASSERT_TRUE(PumpUntil(service, m_ProjectA, [this] { return m_WarmedBatches == 1; }))
        << "the restored material was not warmed";
    PumpFrames(service, m_ProjectA, 200);
    EXPECT_EQ(m_WarmedBatches, 1) << "the restored material was warmed more than once";
}

// The pump runs in every frame. Once the listing is read and nothing is left to warm, a frame with no
// material event asks for no memory: it reads no path.
TEST_F(ProjectMaterialPrewarmServiceTest, ASteadyFrameWithNothingToWarmAsksForNoMemory)
{
    MakeProject(m_ProjectA, "ge_prewarm_steady", 0);
    ProjectMaterialPrewarmService service;
    ASSERT_TRUE(SettleTheListing(service, m_ProjectA));
    PumpFrames(service, m_ProjectA, 2);
    ASSERT_TRUE(WaitForIdle());
    uint64_t requests = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        Update(service, m_ProjectA);
        requests = scope.Count();
    }
    RecordProperty("SteadyFrameRequests", static_cast<int>(requests));
    EXPECT_EQ(m_WarmedBatches, 0) << "the empty project's listing warmed a material";
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 0u);
}

// Recorded FBX materials pass through the same bridge and variant enumerator as
// the project's warm-up. A cache round trip must not restore vertex-color depth
// variants that the live import deliberately excludes.
TEST(ProjectMaterialPrewarm, CachedVertexColorPolicyMatchesLiveImportVariants)
{
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_prewarm_cached_vertex_color");
    const fs::path file = root / "model.json";
    Vector<ImportedMaterialData> imported(2);
    imported[0].IgnoresVertexColor = true;
    imported[1].IgnoresVertexColor = false;
    for (auto& material : imported)
    {
        material.AlphaMode = AlphaMode::Mask;
        material.DiffuseTexture = "__embedded:0";
    }
    ASSERT_EQ(WriteImportedMaterialCache(file, imported), ImportedMaterialCacheWrite::Written);
    const auto cached = ReadImportedMaterialCache(file);
    ASSERT_TRUE(cached.has_value());
    ASSERT_EQ(cached->size(), imported.size());
    const GUID model = GUID::Generate();
    for (uint32 index = 0; index < imported.size(); ++index)
    {
        SCOPED_TRACE(index);
        const auto live = ModelMaterialBridge::Convert(model, index, imported[index]).document;
        const auto reopened = ModelMaterialBridge::Convert(model, index, (*cached)[index]).document;
        EXPECT_EQ(reopened.ignoreVertexColor, live.ignoreVertexColor);
        const auto liveKeys = MaterialPrewarmVariantKeys(DeriveBaseVariantKey(live),
            Rendering::MaterialKeyword::ForwardPlus, false, live.alphaMode, live.ignoreVertexColor);
        const auto cachedKeys = MaterialPrewarmVariantKeys(DeriveBaseVariantKey(reopened),
            Rendering::MaterialKeyword::ForwardPlus, false, reopened.alphaMode, reopened.ignoreVertexColor);
        EXPECT_EQ(cachedKeys, liveKeys);
        const auto withColor = std::count_if(cachedKeys.begin(), cachedKeys.end(), [](const auto& key) {
            return Rendering::HasFlag(key.vertexFlags, Rendering::VertexAttributeFlags::HasColor);
        });
        if (imported[index].IgnoresVertexColor)
            EXPECT_EQ(withColor, 0);
        else
            EXPECT_GT(withColor, 0) << "the control must exercise vertex-color depth variants";
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}
