// SceneLoader on a headless engine: the read runs before the clear, Revealed waits for the tracker,
// a newer load cancels an older one, Shutdown waits for every read, user systems start once across
// loads, OnInstantiated sees the lines that did not apply, a material that the scene embeds loads, and a
// load sets the resolve slice. An additive load keeps the world and its tick, waits for the tracker, and
// waits for the loads that were requested before it. A scene that cannot be placed leaves the running world.
// A load with PauseWorldDrawing pauses the world, leaves the pauses of the cameras, and counts ready frames.
// The reveal starts the Animators that the load brought, and leaves one that has taken a command to it. The cancel of
// a load whose scene is placed does the same.
//
// Frames run through Application::Tick. While a test holds every job worker, so that a read
// stays queued, it ticks SceneLoader alone: the frame's systems may wait for workers.
#include "../Source/Engine/Loading/SceneLoadState.h"
#include "../Source/Scene/SceneDoc.h"
#include "AssetCore/GUID.h"
#include "Assets/AnimationClip.h"
#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "Assets/AssetManager.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/AssetRef.h"
#include "Components/Hierarchy.h"
#include "Components/Measure/MeasureComponent.h"
#include "Components/Name.h"
#include "Components/PrefabInstance.h"
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplineExtrude.h"
#include "Components/TemplateGroundPlaceholder.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "DeathTestChild.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/Reflection.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "ECS/WorldTestAccess.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/StagedAssetCook.h"
#include "Engine/Hosting/RuntimeHost.h"
#include "Engine/Loading/SceneLoadInstantiated.h"
#include "Engine/Loading/SceneLoader.h"
#include "EngineLogCapture.h"
#include "FileSystem/Content/ContentSources.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "NativeScripting/UserSystemRegistry.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/PrefabSpawn.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Scene/WorldSnapshot.h"
#include "SceneLoadTracker/SceneLoadTracker.h"
#include "SceneLoadTrackerTestAccess.h"
#include "SceneProbeRegistration.h"
#include "Scripting/ScriptsConfig.h"
#include "SplineECS/SplineService.h"
#include "TerrainECS/Planet/PlanetSculptDab.h"
#include "TerrainECS/TerrainService.h"
#include "TestUserSystem.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "SaveFilesPage.gen.h" // last: the code of a page has `using namespace GameEngine`

using namespace GameEngine;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using Tracker = SceneLoadTracker;

// A component with a PrefabRef field, as a game's spawner has one: a game can spawn only a prefab that its scene names.
struct CrateSpawnerProbe
{
    GameEngine::Components::PrefabRef Crate;
};
GE_REFLECT(CrateSpawnerProbe, Crate);

namespace GameEngine
{
// Test-only seam onto the loader's host calls, its current load and the resolve slice that a load
// sets. In the engine only EngineCore calls Tick and Shutdown. Friended by SceneLoader and RenderingLoop.
struct SceneLoaderTestAccess
{
    static constexpr std::chrono::microseconds kFrameBound = SceneLoader::kFrameBound;

    static void Tick(SceneLoader& loader, std::chrono::steady_clock::time_point now,
                     std::chrono::microseconds gpuWait = std::chrono::microseconds{0})
    {
        loader.Tick(now, gpuWait);
    }
    static void Shutdown(SceneLoader& loader) { loader.Shutdown(); }
    static SceneLoadState* Current(SceneLoader& loader) { return loader.m_Current.get(); }
    static bool PausesWorld(const SceneLoader& loader) { return loader.m_HeldWorld && !HidesWorld(loader); }
    // From the resume on, the load holds the world hidden.
    static bool HidesWorld(const SceneLoader& loader)
    {
        return loader.m_HeldWorld && loader.m_Current->Current >= SceneLoadState::Step::WaitingForReadyFramesAfterResume;
    }
    static std::chrono::microseconds ResolveSlice(const Engine::Renderer::RenderingLoop& loop)
    {
        return loop.m_ResolveSlice;
    }
};
} // namespace GameEngine

namespace
{
constexpr int kFrameCap = 600;
constexpr uint64_t kSavedTick = 1'000'000;

class LoaderTestApplication final : public Application
{
  public:
    using Application::Application;
};

// Holds every job worker until Release, so that a job submitted meanwhile stays queued.
class WorkerHold
{
  public:
    explicit WorkerHold(JobSystem::WorkStealingThreadPool& pool)
    {
        const std::size_t workers = pool.GetWorkerCount();
        for (std::size_t i = 0; i < workers; ++i)
            m_Tasks.push_back(pool.Submit([this] { Hold(); }));
        for (int i = 0; i < 2000 && m_Held.load() < workers; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        m_AllHeld = m_Held.load() == workers;
    }
    WorkerHold(const WorkerHold&) = delete;
    WorkerHold& operator=(const WorkerHold&) = delete;
    ~WorkerHold()
    {
        Release();
        for (JobSystem::TaskHandle& task : m_Tasks)
            task.Wait();
    }

    bool AllHeld() const { return m_AllHeld; }
    void Release()
    {
        {
            std::lock_guard lock(m_Mutex);
            m_Released = true;
        }
        m_Wake.notify_all();
    }

  private:
    void Hold()
    {
        m_Held.fetch_add(1);
        std::unique_lock lock(m_Mutex);
        m_Wake.wait(lock, [this] { return m_Released; });
    }

    std::vector<JobSystem::TaskHandle> m_Tasks;
    std::atomic<std::size_t> m_Held{0};
    std::mutex m_Mutex;
    std::condition_variable m_Wake;
    bool m_Released = false;
    bool m_AllHeld = false;
};

// Counts its destruction and notes one off the main thread. A request's OnInstantiated
// holds it, so it is destroyed with the load's state.
struct ReleaseProbe
{
    ReleaseProbe(std::atomic<int>& released, std::atomic<bool>& offMainThread)
        : Released(released), OffMainThread(offMainThread)
    {
    }
    ReleaseProbe(const ReleaseProbe&) = delete;
    ReleaseProbe& operator=(const ReleaseProbe&) = delete;

    std::atomic<int>& Released;
    std::atomic<bool>& OffMainThread;
    std::thread::id MainThread = std::this_thread::get_id();

    ~ReleaseProbe()
    {
        if (std::this_thread::get_id() != MainThread)
            OffMainThread.store(true);
        Released.fetch_add(1);
    }
};

// Appends the end of one load to `ends`: "<name> revealed", "<name> failed" or "<name> cancelled".
class LoadEnds
{
  public:
    LoadEnds(std::vector<std::string>& ends, const std::string& name, SceneLoadOperation load)
        : m_Load(std::move(load)),
          m_Revealed(m_Load.Revealed() += [&ends, name] { ends.push_back(name + " revealed"); }),
          m_Failed(m_Load.Failed() += [&ends, name](std::string_view) { ends.push_back(name + " failed"); }),
          m_Cancelled(m_Load.Cancelled() += [&ends, name] { ends.push_back(name + " cancelled"); })
    {
    }

  private:
    SceneLoadOperation m_Load;
    EventSubscription m_Revealed;
    EventSubscription m_Failed;
    EventSubscription m_Cancelled;
};

// Counts the OnStart calls the registry makes.
class CountingUserSystem final : public NativeScripting::IUserSystem
{
  public:
    void OnStart(ECS::World&) override { ++Starts; }
    void OnUpdate(ECS::World&, float) override {}
    void OnDestroy(ECS::World&) override {}

    int Starts = 0;
};

// Creates a camera in OnStart, as a game's native system can.
class CameraCreatingUserSystem final : public NativeScripting::IUserSystem
{
  public:
    void OnStart(ECS::World& world) override
    {
        world.Create(Components::Camera{}, Components::Transform{}, Components::MakeName("Started camera"));
        Started = true;
    }
    void OnUpdate(ECS::World&, float) override {}
    void OnDestroy(ECS::World&) override {}

    bool Started = false;
};

// Its add hook cancels the loads in RunAnAddThatCancels. An add runs its hooks under the world's lock.
struct CancelOnAdd
{
    int Unused = 0;
};

// Who adds the CancelOnAdd.
enum class CancellingAdd
{
    ByOnInstantiated,
    ByOnStart,
    ByACommandThatOnInstantiatedQueued,
    ByTheGameWhileTheLoadWaits
};

class AddingUserSystem final : public NativeScripting::IUserSystem
{
  public:
    void OnStart(ECS::World& world) override { world.AddComponentImmediate(world.CreateEntity(), CancelOnAdd{}); }
    void OnUpdate(ECS::World&, float) override {}
    void OnDestroy(ECS::World&) override {}
};

// Cancels every load in OnStart, as a game's native system can when it refuses the scene it starts in.
class CancellingUserSystem final : public NativeScripting::IUserSystem
{
  public:
    void OnStart(ECS::World&) override { EngineCore::GetInstance().GetSceneLoader().CancelAll(); }
    void OnUpdate(ECS::World&, float) override {}
    void OnDestroy(ECS::World&) override {}
};

// Reads a scene into a scratch world when the primary world destroys its entities during
// EngineCore::Shutdown(), observing whether editor-only reading stays off until EngineCore::Shutdown returns.
struct ShutdownSceneReadProbe
{
    const fs::path* Scene = nullptr;
    bool* Ran = nullptr;
    bool* EngineStillInitialized = nullptr;
    bool* ReadSucceeded = nullptr;
    bool* HadMeasure = nullptr;
};

void ReadSceneDuringShutdownRemove(ShutdownSceneReadProbe& probe)
{
    *probe.Ran = true;
    *probe.EngineStillInitialized = EngineCore::GetInstance().IsInitialized();
    ECS::World scratch;
    const Scene::SceneInstantiateResult read = Scene::ReadSceneInto(scratch, *probe.Scene);
    *probe.ReadSucceeded = static_cast<bool>(read);
    if (!read)
        return;
    ECS::EntityHandle measured{};
    scratch.Query<ECS::Read<Components::Name>>().Each(
        [&](ECS::EntityHandle entity, const Components::Name& entityName)
        {
            if (entityName.View() == "Measured")
                measured = entity;
        });
    *probe.HadMeasure = measured.IsValid() && scratch.HasComponent<Components::MeasureComponent>(measured);
}

SceneLoadRequest ProbedRequest(const char* scene, std::atomic<int>& released, std::atomic<bool>& offMainThread)
{
    auto probe = std::make_shared<ReleaseProbe>(released, offMainThread);
    return {.Scene = scene, .OnInstantiated = [probe](SceneLoadInstantiated&) {}};
}

void WriteFile(const fs::path& path, const char* text)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}

// Writes a scene that a load reads and then refuses before the clear, also an additive one: `world` has less room than
// the scene has objects, until the end of this object.
class RefusedScene
{
  public:
    static constexpr std::string_view kReason = "257 entities";

    RefusedScene(ECS::World& world, const fs::path& scene) : m_World(world)
    {
        constexpr std::size_t kRoom = 256;
        std::string text = "[scene name=\"Broken\" version=1]\n";
        for (std::size_t object = 0; object <= kRoom; ++object)
            text += "[entity id=\"e" + std::to_string(object) + "\"]\nName.value = \"Broken\"\n";
        WriteFile(scene, text.c_str());
        ECS::WorldTestAccess::SetEntityLimit(world, kRoom);
    }
    ~RefusedScene() { ECS::WorldTestAccess::SetEntityLimit(m_World, ECS::kMaxEntities); }
    RefusedScene(const RefusedScene&) = delete;
    RefusedScene& operator=(const RefusedScene&) = delete;

  private:
    ECS::World& m_World;
};

std::string ReadText(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

constexpr const char* kCratePrefab = "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\n"
                                     "[entity id=\"lid\" parent=\"root\"]\nName.value = \"Lid\"\n";

// The registries are of the process, so one registration is for every test.
void EnsureCrateSpawnerRegistered()
{
    static const bool registered = []
    {
        RegisterProbe<CrateSpawnerProbe>("CrateSpawnerProbe");
        // A first add registers the handler through which a scene load writes the component.
        ECS::World registration;
        registration.AddComponentImmediate(registration.CreateEntity(), CrateSpawnerProbe{});
        return true;
    }();
    ASSERT_TRUE(registered);
}

// A scene whose spawner names the prefab `crate`.
std::string CampWithSpawnerOf(const GUID& crate)
{
    return "[scene name=\"Camp\" version=1]\n[entity id=\"spawner\"]\nName.value = \"Spawner\"\n"
           "CrateSpawnerProbe.Crate = [guid=\"" +
           crate.ToString() + "\"]\n";
}

class SceneLoaderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_PreviousCwd = fs::current_path();
        m_Root = fs::temp_directory_path() / ("scene-loader-" + GUID::Generate().ToString());
        for (const char* name : {"A", "B", "C"})
        {
            const std::string text = std::string("[scene name=\"") + name + "\" version=1]\n[entity id=\"e\"]\nName.value = \"" +
                                     name + "\"\n";
            WriteFile(m_Root / "Assets/Scenes" / (std::string(name) + ".scene"), text.c_str());
        }
        // Name has no field "nickname": the load applies the entity and records one skip.
        WriteFile(m_Root / "Assets/Scenes/D.scene",
                  "[scene name=\"D\" version=1]\n[entity id=\"e\"]\nName.value = \"D\"\nName.nickname = \"x\"\n");
        // Two entities for the additive loads, saved at a tick that no test's frames reach.
        const std::string town = "[scene name=\"Town\" version=1 simulation_tick=" + std::to_string(kSavedTick) +
                                 "]\n[entity id=\"gate\"]\nName.value = \"Town gate\"\n"
                                 "[entity id=\"well\"]\nName.value = \"Town well\"\n";
        WriteFile(m_Root / "Assets/Scenes/Town.scene", town.c_str());
        // Cameras for the loads with PauseWorldDrawing. The scene saves "B map" paused.
        WriteFile(m_Root / "Assets/Scenes/CamA.scene", "[scene name=\"CamA\" version=1]\n[entity id=\"cam\"]\n"
                                                       "Name.value = \"A camera\"\nCamera.worldDrawingPaused = false\n");
        WriteFile(m_Root / "Assets/Scenes/CamB.scene",
                  "[scene name=\"CamB\" version=1]\n[entity id=\"cam\"]\nName.value = \"B camera\"\n"
                  "Camera.worldDrawingPaused = false\n[entity id=\"map\"]\nName.value = \"B map\"\n"
                  "Camera.worldDrawingPaused = true\n");
        WriteFile(m_Root / "Assets/Scenes/CamC.scene", "[scene name=\"CamC\" version=1]\n[entity id=\"cam\"]\n"
                                                       "Name.value = \"C camera\"\nCamera.worldDrawingPaused = false\n");
        WriteFile(m_Root / "Assets/Scenes/Outpost.scene",
                  "[scene name=\"Outpost\" version=1]\n[entity id=\"cam\"]\nName.value = \"Outpost camera\"\n"
                  "Camera.worldDrawingPaused = false\n");

        WriteFile(m_Root / "Assets/Scenes/Dancers.scene",
                  "[scene name=\"Dancers\" version=1]\n[entity id=\"dancer\"]\nName.value = \"Dancer\"\n"
                  "Animator.autoPlayOnEnterPlayMode = true\n[entity id=\"waiter\"]\nName.value = \"Waiter\"\n"
                  "Animator.autoPlayOnEnterPlayMode = false\n");
        WriteFile(m_Root / "Assets/Scenes/Ballroom.scene",
                  "[scene name=\"Ballroom\" version=1]\n[resource id=\"d\" path=\"Scenes/Dancers.scene\"]\n"
                  "[entity id=\"door\"]\nName.value = \"Door\"\n[subscene id=\"zone\" source=\"d\"]\n"
                  "enabled = false\n");
        WriteFile(m_Root / "Assets/Scenes/Newcomer.scene",
                  "[scene name=\"Newcomer\" version=1]\n[entity id=\"newcomer\"]\nName.value = \"Newcomer\"\n"
                  "Animator.autoPlayOnEnterPlayMode = true\n");
        // Saved after a preview in the Editor, which leaves the part paused.
        WriteFile(m_Root / "Assets/Scenes/Previewed.scene",
                  "[scene name=\"Previewed\" version=1]\n[entity id=\"dancer\"]\nName.value = \"Dancer\"\n"
                  "Animator.autoPlayOnEnterPlayMode = true\nAnimatorRef.Flags = 2\n");

        ScriptsConfig scripts{};
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        EngineCore::GetInstance().SetScriptsConfig(scripts);
        ApplicationConfig config{};
        config.Name = "SceneLoaderTest";
        config.WorkspaceDirectory = m_Root.string();
        config.AssetDirectory = "Assets";
        config.Headless = true;
        config.EnableEditor = m_EnableEditor;
        StageProject(config);
        ASSERT_FALSE(HasFatalFailure());
        m_Application = std::make_unique<LoaderTestApplication>(config);
        ASSERT_TRUE(m_Application->Initialize());
        EnsureCrateSpawnerRegistered();
        // A read that a test holds must be submitted at its first loader tick.
        EngineCore::GetInstance().GetAssetManager().WaitForStartupScan(kAssetSourceAliasProject);
        m_Host = std::make_unique<RuntimeHost>(*m_Application, RuntimeHostDesc{}, RuntimeHostHooks{});
        ASSERT_TRUE(m_Host->InitWindow());
        ASSERT_TRUE(m_Host->InitRendering());
    }

    void TearDown() override
    {
        StopApplication();
        std::error_code ec;
        fs::current_path(m_PreviousCwd, ec);
        fs::remove_all(m_Root, ec);
    }

    // Changes the files under m_Root/Assets, and `config`, before the application starts.
    virtual void StageProject(ApplicationConfig& /*config*/) {}

    // Writes `text` at `path` in the asset root and lists it in the asset database.
    static GUID AddAsset(const char* path, const char* text)
    {
        const fs::path file = EngineCore::GetInstance().GetResolvedAssetRoot() / path;
        WriteFile(file, text);
        const auto registered = EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetByPath(file);
        EXPECT_TRUE(registered.IsOk()) << path;
        return registered.IsOk() ? registered.Value() : GUID::Null();
    }

    // Adds the crate prefab and shows a scene that names it.
    GUID ShowACampWithACrate()
    {
        const GUID crate = AddAsset("Prefabs/Crate.prefab", kCratePrefab);
        WriteFile(m_Root / "Assets/Scenes/Camp.scene", CampWithSpawnerOf(crate).c_str());
        EXPECT_TRUE(Show("Scenes/Camp.scene"));
        return crate;
    }

    // Spawns the prefab `crate`, then saves, shows another scene and loads, with the code of
    // docs/scripting/save-files.mdx (SaveFilesPage.gen.h). The crate comes back as an instance of its prefab, at its
    // place and with its part.
    void SpawnSaveAndLoadACrate(const GUID& crate)
    {
        ECS::World& world = *EngineCore::GetInstance().GetPrimaryWorld();
        const Mathematics::WorldPosition place{3.0, 0.0, 5.0};
        const auto spawned = Components::Transform::FromTRS(place, Mathematics::Quaternion{}, {1.0f, 1.0f, 1.0f});
        ASSERT_TRUE(Scene::SpawnPrefab(world, crate, spawned, {}).IsValid());

        const fs::path file = m_Root / "Saves/Slot1.scene";
        ASSERT_TRUE(SaveGame(world, file));
        ASSERT_TRUE(Show("Scenes/B.scene"));
        ASSERT_FALSE(Holds("Crate"));
        LoadGame(file);
        ASSERT_TRUE(TickUntil([] { return Holds("Crate"); }));

        std::vector<GUID> sources;
        world.Query<ECS::Read<Components::PrefabInstance>, ECS::Read<Components::Transform>>().Each(
            [&](const Components::PrefabInstance& instance, const Components::Transform& transform)
            {
                sources.push_back(instance.Source);
                EXPECT_EQ(transform.Position, place);
            });
        EXPECT_EQ(sources, std::vector<GUID>{crate});
        EXPECT_TRUE(Holds("Lid"));
    }

    // Stops the user systems, the host and the application. A second call does nothing.
    void StopApplication()
    {
        if (!m_Application)
            return;
        if (ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld())
            NativeScripting::StopUserSystems(*world);
        NativeScripting::ClearUserSystems();
        if (m_Host)
            m_Host->Shutdown();
        m_Host.reset();
        m_Application->Shutdown();
        m_Application.reset();
    }

    static SceneLoader& Loader() { return EngineCore::GetInstance().GetSceneLoader(); }
    static Tracker& LoadTracker() { return EngineCore::GetInstance().GetSceneLoadTracker(); }

    // Runs frames until `done`, at most kFrameCap of them. False at the cap.
    bool TickUntil(const std::function<bool()>& done)
    {
        for (int frame = 0; frame < kFrameCap && !done(); ++frame)
            m_Application->Tick();
        return done();
    }

    // The child process of the tests of a hook that cancels and throws. Returns the child's exit code.
    int RunAHookThatCancelsAndThrows(bool cancelAllAfterTheThrow);
    // The child process of the test of an add hook that cancels under the world's lock. Returns the child's exit code.
    int RunAnAddThatCancels(CancellingAdd add);

    // Loads `scene` and runs frames until it is revealed.
    bool Show(const char* scene)
    {
        bool revealed = false;
        SceneLoadOperation load = Loader().Load({.Scene = scene});
        const EventSubscription sub = load.Revealed() += [&] { revealed = true; };
        return TickUntil([&] { return revealed; });
    }

    static bool Holds(std::string_view name)
    {
        ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld();
        bool found = false;
        if (world)
            world->Query<ECS::Read<Components::Name>>().Each(
                [&](const Components::Name& entityName) { found = found || entityName.View() == name; });
        return found;
    }

    // True when the view of the camera named `name` draws no world: the camera is paused, or a load pauses the world.
    // nullopt when the world has no such camera.
    static std::optional<bool> CameraPaused(std::string_view name)
    {
        std::optional<bool> paused;
        if (ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld())
            world->Query<ECS::Read<Components::Name>, ECS::Read<Components::Camera>>().Each(
                [&](const Components::Name& entityName, const Components::Camera& camera)
                {
                    if (entityName.View() == name)
                        paused = camera.WorldDrawingPaused || WorldPaused();
                });
        return paused;
    }

    // True while the loader pauses the primary world in the views that follow its active camera.
    static bool WorldPaused() { return SceneLoaderTestAccess::PausesWorld(Loader()); }

    // True while the loader hides the primary world in the views that follow its active camera.
    static bool WorldHidden() { return SceneLoaderTestAccess::HidesWorld(Loader()); }

    // True when the camera named `name` exists and its view presents the world it draws.
    static bool WorldShown(std::string_view name)
    {
        return CameraPaused(name) == false && !WorldHidden();
    }

    // Counts this frame in `shownFrames` when the camera named `name` shows the world before Revealed.
    static void CountFrameShownBeforeRevealed(int& shownFrames, bool revealed, std::string_view name)
    {
        shownFrames += !revealed && WorldShown(name) ? 1 : 0;
    }

    static std::size_t LinesWith(const std::vector<std::string>& lines, std::string_view text)
    {
        return static_cast<std::size_t>(std::ranges::count_if(
            lines, [text](const std::string& line) { return line.find(text) != std::string::npos; }));
    }

    // The entity of `world` whose Name is `name`, or an invalid handle.
    static ECS::EntityHandle FindNamed(ECS::World& world, std::string_view name, bool includeDisabled = false)
    {
        ECS::EntityHandle found{};
        auto query = world.Query<ECS::Read<Components::Name>>();
        if (includeDisabled)
            query.IncludeDisabled();
        query.Each(
            [&](ECS::EntityHandle entity, const Components::Name& entityName)
            {
                if (entityName.View() == name)
                    found = entity;
            });
        return found;
    }

    // Registers a clip of two seconds and returns its GUID.
    GUID PublishClip() const
    {
        const GUID guid = GUID::Generate();
        auto clip = MakeShared<AnimationClip>(guid, m_Root / "Dance.anim");
        clip->SetChannelsAndDurationForTest({}, 2.0f);
        Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(guid, clip);
        return guid;
    }

    // Gives the entity's Animator the clip, and the entity the skeleton that a loaded model would bind.
    static void BindToClip(ECS::World& world, ECS::EntityHandle entity, const GUID& clip)
    {
        world.GetComponentForWrite<Components::Animator>(entity)->SelectClip(clip);
        world.AddComponentImmediate(entity, Components::AnimatorRef{});
        world.AddComponentImmediate(entity, Components::SkeletonRef{});
    }

    // Creates an entity with an Animator that plays the clip on enter, and the parts that take the playback.
    static Components::Animator& AddDancer(ECS::World& world, const char* name, const GUID& clip)
    {
        const ECS::EntityHandle entity = world.Create(Components::Animator{}, Components::MakeName(name)).GetHandle();
        BindToClip(world, entity, clip);
        return *world.GetComponentForWrite<Components::Animator>(entity);
    }

    // Creates an entity whose Animator waits in the world's command queue. Every other part is there at once.
    static void QueueDancer(ECS::World& world, const char* name, const GUID& clip)
    {
        const ECS::EntityHandle entity =
            world.Create(Components::AnimatorRef{}, Components::SkeletonRef{}, Components::MakeName(name)).GetHandle();
        Components::Animator animator{};
        animator.SelectClip(clip);
        world.AddComponent(entity, animator);
    }

    static const Components::Animator* AnimatorOf(std::string_view name)
    {
        ECS::World& world = *EngineCore::GetInstance().GetPrimaryWorld();
        return world.GetComponent<Components::Animator>(FindNamed(world, name));
    }

    // The playback of the entity named `name`. ClipIndex 0: no clip has started on it.
    static Components::AnimatorRef PlaybackOf(std::string_view name)
    {
        ECS::World& world = *EngineCore::GetInstance().GetPrimaryWorld();
        const auto* playback = world.GetComponent<Components::AnimatorRef>(FindNamed(world, name));
        EXPECT_NE(playback, nullptr) << "no enabled entity with a playback has the name " << name;
        return playback ? *playback : Components::AnimatorRef{};
    }

    // Loads Dancers.scene, gives its Dancer the clip, and runs frames until the load waits for Reveal().
    void HoldDancersBeforeTheReveal(const GUID& clip)
    {
        const SceneLoadOperation load =
            Loader().Load({.Scene = "Scenes/Dancers.scene",
                           .OnInstantiated = [&](SceneLoadInstantiated& loaded)
                           { BindToClip(loaded.World(), FindNamed(loaded.World(), "Dancer"), clip); },
                           .Reveal = SceneRevealPolicy::WhenGameReleases});
        ASSERT_TRUE(TickUntil([&] { return load.IsReadyToShow(); }));
    }

    static void SetCameraPaused(std::string_view name, bool paused)
    {
        EngineCore::GetInstance().GetPrimaryWorld()->Query<ECS::Read<Components::Name>, ECS::Write<Components::Camera>>().Each(
            [&](const Components::Name& entityName, Components::Camera& camera)
            {
                if (entityName.View() == name)
                    camera.WorldDrawingPaused = paused;
            });
    }

    // The category's failed count in the session, at the last tracker Tick.
    static uint64_t FailedIn(std::string_view id)
    {
        for (const Tracker::CategoryStatus& row : LoadTracker().GetStatus().Categories)
            if (row.Id == id)
                return row.Failed;
        return 0;
    }

    // ApplicationConfig::EnableEditor of the application that SetUp starts.
    bool m_EnableEditor = false;
    fs::path m_PreviousCwd;
    fs::path m_Root;
    std::unique_ptr<LoaderTestApplication> m_Application;
    std::unique_ptr<RuntimeHost> m_Host;
};

// SceneLoaderTest on an application that hosts the editor.
class SceneLoaderEditorTest : public SceneLoaderTest
{
  protected:
    SceneLoaderEditorTest() { m_EnableEditor = true; }
};

// SceneLoaderTest on the files of an exported game, in a folder of their own. The packed file holds the scenes and the
// prefab with no loose copy, and Assets/.assetmanifest lists them. The workspace is another folder, as in the Player.
class SceneLoaderExportedGameTest : public SceneLoaderTest
{
  protected:
    void StageProject(ApplicationConfig& config) override
    {
        const fs::path install = m_Root / "Install";
        m_Crate = GUID::Generate();
        WriteFile(m_Root / "Assets/Prefabs/Crate.prefab", kCratePrefab);
        WriteFile(m_Root / "Assets/Scenes/Camp.scene", CampWithSpawnerOf(m_Crate).c_str());
        fs::create_directories(install);
        fs::rename(m_Root / "Assets", install / "Assets");
        WriteFile(install / "game.config", "{}");

        AssetManifest staged;
        AssetDatabase::AssetStore_TextJsonl shipped(nullptr);
        for (const fs::directory_entry& file : fs::recursive_directory_iterator(install / "Assets"))
        {
            if (!file.is_regular_file())
                continue;
            AssetDatabase::AssetRecord row;
            row.path = PathToUtf8(file.path().lexically_relative(install / "Assets"));
            row.type = file.path().extension() == ".prefab" ? AssetType::Prefab : AssetType::Scene;
            row.guid = row.type == AssetType::Prefab ? m_Crate : GUID::Generate();
            ASSERT_TRUE(shipped.UpsertAsset(row, nullptr));
            AssetManifestEntry entry;
            entry.guid = row.guid;
            entry.type = row.type;
            entry.sourcePath = file.path();
            entry.outputPath = file.path().lexically_relative(install);
            staged.entries.push_back(std::move(entry));
        }
        std::string error;
        ASSERT_TRUE(PackStagedContent(install, staged, {}, {}, error)) << error;
        fs::create_directories(install / "Assets");
        ASSERT_TRUE(shipped.SaveToFile(install / "Assets/.assetmanifest", &error)) << error;

        config.ContentDirectory = install;
        config.AssetDirectory = PathToUtf8(install / "Assets");
    }

    // The mount goes before the folder: Windows deletes no file that is open.
    void TearDown() override
    {
        StopApplication();
        FileSystem::MountContent({});
        SceneLoaderTest::TearDown();
    }

    GUID m_Crate;
};
} // namespace

TEST_F(SceneLoaderTest, AReadThatFailsLeavesTheShownSceneAndFailsItsTicket)
{
    ASSERT_TRUE(Show("Scenes/A.scene"));
    const uint64_t failedReads = FailedIn("scene.read");
    std::optional<std::string> failure;
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/Missing.scene"});
    const EventSubscription sub = load.Failed() += [&](std::string_view reason) { failure = std::string(reason); };
    ASSERT_TRUE(TickUntil([&] { return failure.has_value(); }));
    EXPECT_FALSE(failure->empty());
    EXPECT_TRUE(Holds("A")) << "the read runs before the clear, so the shown scene stays";
    EXPECT_FALSE(Loader().IsLoading());
    m_Application->Tick();
    EXPECT_EQ(FailedIn("scene.read"), failedReads + 1) << "the failed read's ticket counts as failed";
}

// A scene for which the world has no room is refused before the clear: the running world keeps its entities, and its
// camera, which the load paused, draws again when the game gets the reason.
TEST_F(SceneLoaderTest, ASceneThatTheWorldHasNoRoomForLeavesTheRunningWorld)
{
    ASSERT_TRUE(Show("Scenes/CamA.scene"));
    ECS::World& world = *EngineCore::GetInstance().GetPrimaryWorld();
    const ECS::EntityHandle camera = FindNamed(world, "A camera");
    ASSERT_TRUE(world.IsValid(camera));
    const std::size_t entities = world.GetEntityCount();
    const RefusedScene broken(world, m_Root / "Assets/Scenes/Broken.scene");

    std::optional<std::string> failure;
    std::optional<bool> pausedAtFailed;
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/Broken.scene", .PauseWorldDrawing = true});
    const EventSubscription sub = load.Failed() += [&](std::string_view reason)
    {
        failure = std::string(reason);
        pausedAtFailed = CameraPaused("A camera");
    };
    ASSERT_TRUE(TickUntil([&] { return failure.has_value(); }));

    EXPECT_NE(failure->find(RefusedScene::kReason), std::string::npos) << *failure;
    EXPECT_TRUE(world.IsValid(camera)) << "the refused scene did not clear the world";
    EXPECT_EQ(world.GetEntityCount(), entities);
    EXPECT_FALSE(Holds("Broken"));
    EXPECT_EQ(pausedAtFailed, false);
    EXPECT_FALSE(Loader().IsLoading());
}

// The loader releases what the spline recipes generated only before a clear, so a refused scene leaves it in the world.
TEST_F(SceneLoaderTest, ARefusedSceneLeavesWhatTheRecipesGenerated)
{
    ASSERT_TRUE(Show("Scenes/A.scene"));
    ECS::World& world = *EngineCore::GetInstance().GetPrimaryWorld();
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
    world.Create(spline, Components::WorldTransform{}, Components::SplineExtrude{});

    ECS::EntityHandle generated{};
    ASSERT_TRUE(TickUntil(
        [&]
        {
            world.Query<ECS::Read<Components::RuntimeOnlyEntity>, ECS::Read<Components::MeshRenderer>>().Each(
                [&generated](ECS::EntityHandle entity, const Components::RuntimeOnlyEntity&, const Components::MeshRenderer&)
                { generated = entity; });
            return generated.IsValid();
        }))
        << "the road generates a mesh";

    const RefusedScene broken(world, m_Root / "Assets/Scenes/Broken.scene");
    std::optional<bool> keptAtFailed;
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/Broken.scene"});
    const EventSubscription sub = load.Failed() += [&](std::string_view) { keptAtFailed = world.IsValid(generated); };
    ASSERT_TRUE(TickUntil([&] { return keptAtFailed.has_value(); }));
    EXPECT_EQ(keptAtFailed, true);
}

// The engine's own world: the points of a scene go when the scene closes.
TEST_F(SceneLoaderTest, ASceneThatClosesTakesThePointsOfItsSplines)
{
    WriteFile(m_Root / "Assets/Scenes/Path.scene", "[scene name=\"Path\" version=1]\n[entity id=\"path\"]\n"
                                                   "Spline.pointCount = 2\nSpline.point1.position = (4, 0, 0)\n");
    ASSERT_TRUE(Show("Scenes/B.scene"));
    const uint32 before = SplineECS::SplineService::Get().GetActiveSplineCount();
    ASSERT_TRUE(Show("Scenes/Path.scene"));
    ASSERT_EQ(SplineECS::SplineService::Get().GetActiveSplineCount(), before + 1);
    ASSERT_TRUE(Show("Scenes/B.scene"));
    EXPECT_EQ(SplineECS::SplineService::Get().GetActiveSplineCount(), before);
}

// A scene whose file name holds a Greek and a Hebrew letter loads and is revealed.
TEST_F(SceneLoaderTest, ASceneNamedWithLettersOutsideTheCodePageLoads)
{
    WriteFile(m_Root / "Assets" / "Scenes" / PathFromUtf8("\xCE\xA9\xD7\x90.scene"),
              "[scene name=\"Two scripts\" version=1]\n[entity id=\"e\"]\nName.value = \"Two scripts\"\n");
    bool revealed = false;
    SceneLoadOperation load = Loader().Load({.Scene = PathFromUtf8("Scenes/\xCE\xA9\xD7\x90.scene")});
    const EventSubscription sub = load.Revealed() += [&] { revealed = true; };
    EXPECT_NO_THROW(EXPECT_TRUE(TickUntil([&] { return revealed; })));
    EXPECT_TRUE(Holds("Two scripts"));
}

TEST_F(SceneLoaderTest, TheInstantiatedHandlerCanFailTheLoadAndItsTicket)
{
    CountingUserSystem counter;
    const NativeScripting::ScopedUserSystem registration(counter, {.Name = "CountingUserSystem"});
    m_Application->Tick();
    const uint64_t failedInstantiates = FailedIn("scene.instantiate");
    std::optional<std::string> failure;
    bool revealed = false;
    SceneLoadOperation load = Loader().Load(
        {.Scene = "Scenes/A.scene", .OnInstantiated = [](SceneLoadInstantiated& loaded) { loaded.Fail("refused"); }});
    const EventSubscription failedSub = load.Failed() += [&](std::string_view reason) { failure = std::string(reason); };
    const EventSubscription revealedSub = load.Revealed() += [&] { revealed = true; };
    const bool failed = TickUntil([&] { return failure.has_value(); });
    m_Application->Tick();
    ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld();
    const bool started = world && NativeScripting::AreUserSystemsStarted(*world);
    ASSERT_TRUE(failed);
    EXPECT_EQ(*failure, "refused");
    EXPECT_EQ(counter.Starts, 0) << "a refused scene starts no user system";
    EXPECT_FALSE(started);
    EXPECT_TRUE(Holds("A")) << "the refused scene stays in the primary world";
    EXPECT_FALSE(revealed);
    EXPECT_FALSE(Loader().IsLoading());
    EXPECT_EQ(FailedIn("scene.instantiate"), failedInstantiates + 1) << "the refused load's ticket counts as failed";
}

TEST_F(SceneLoaderTest, TheInstantiatedHandlerSeesTheLinesThatDidNotApply)
{
    std::vector<Scene::SceneDegradation::Skip> skips;
    bool revealed = false;
    SceneLoadOperation load =
        Loader().Load({.Scene = "Scenes/D.scene",
                       .OnInstantiated = [&](SceneLoadInstantiated& loaded) { skips = loaded.Degradation().skips; }});
    const EventSubscription sub = load.Revealed() += [&] { revealed = true; };
    ASSERT_TRUE(TickUntil([&] { return revealed; }));
    ASSERT_EQ(skips.size(), 1u) << "Degradation() lists the line that did not apply";
    EXPECT_EQ(skips[0].component, "Name");
    EXPECT_EQ(skips[0].field, "nickname");
    EXPECT_TRUE(Holds("D")) << "a line that does not apply leaves the rest of the scene";
}

// An entity with the template ground's marker, in the bare form a save writes, a measure, and a component that no
// type registers.
constexpr const char* kGroundSceneWithEditorOnlyComponents =
    "[scene name=\"Ground\" version=1]\n[entity id=\"plane\"]\nName.value = \"Ground\"\n"
    "TemplateGroundPlaceholder\nMeasure.start = (0, 0, 0)\nMeasure.end = (1, 0, 0)\n"
    "NotARegisteredComponent.value = 1\n";

// A game loads a scene that the editor saved. The lines of its editor-only components (the template ground's
// marker, in the bare form a save writes, and a measure) add nothing and log nothing; the entity loads with its
// other components. A component that no type registers is still logged and kept.
TEST_F(SceneLoaderTest, AGameSkipsTheEditorOnlyComponentsOfASceneWithNoMessage)
{
    WriteFile(m_Root / "Assets/Scenes/Ground.scene", kGroundSceneWithEditorOnlyComponents);
    std::vector<std::string> lines;
    const TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    std::vector<Scene::SceneDegradation::Skip> skips;
    bool revealed = false;
    SceneLoadOperation load =
        Loader().Load({.Scene = "Scenes/Ground.scene",
                       .OnInstantiated = [&](SceneLoadInstantiated& loaded) { skips = loaded.Degradation().skips; }});
    const EventSubscription sub = load.Revealed() += [&] { revealed = true; };
    ASSERT_TRUE(TickUntil([&] { return revealed; }));
    Logger::Log::Flush();

    for (const Scene::SceneDegradation::Skip& skip : skips)
        ADD_FAILURE() << skip.component << '.' << skip.field << ": " << skip.message;
    EXPECT_EQ(LinesWith(lines, "did not apply"), 0u);
    EXPECT_EQ(LinesWith(lines, "TemplateGroundPlaceholder"), 0u);
    EXPECT_EQ(LinesWith(lines, "no registered type is named 'NotARegisteredComponent'"), 1u);

    ECS::World& world = *EngineCore::GetInstance().GetPrimaryWorld();
    const ECS::EntityHandle ground = FindNamed(world, "Ground");
    ASSERT_TRUE(ground.IsValid()) << "the entity of the editor-only lines loads";
    for (const std::string_view token : {"TemplateGroundPlaceholder", "Measure"})
    {
        const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find(token);
        ASSERT_NE(schema, nullptr) << token;
        const ECS::ComponentTypeId type = schema->GetOwnedComponentType();
        EXPECT_TRUE(ECS::ComponentFieldRegistry::IsComponentEditorOnly(type)) << token;
        EXPECT_FALSE(world.HasComponent(ground, type)) << token;
    }
    EXPECT_EQ(world.GetUnresolvedComponents().Map().count(ground), 1u) << "the unregistered component is kept";
}

// A process that ends a game and then reads a scene, as an editor or a tool does, reads its editor-only
// components: Application::Shutdown turns that reading back on.
TEST_F(SceneLoaderTest, AReadAfterAGameShutsDownKeepsTheEditorOnlyComponents)
{
    const fs::path scene = m_Root / "Assets/Scenes/Measured.scene";
    WriteFile(scene, "[scene name=\"Measured\" version=1]\n[entity id=\"e\"]\nName.value = \"Measured\"\n"
                     "Measure.start = (0, 0, 0)\nMeasure.end = (1, 0, 0)\n");
    StopApplication();

    ECS::World world;
    const Scene::SceneInstantiateResult read = Scene::ReadSceneInto(world, scene);
    ASSERT_TRUE(read) << read.Error->message;
    const ECS::EntityHandle measured = FindNamed(world, "Measured");
    ASSERT_TRUE(measured.IsValid());
    EXPECT_TRUE(world.HasComponent<Components::MeasureComponent>(measured));
}

// A game Application::Initialize that fails before the engine starts leaves no initialized application for
// Shutdown to run, so it restores editor-only reading before returning false.
TEST_F(SceneLoaderTest, AFailedGameInitializeKeepsTheEditorOnlyComponents)
{
    const fs::path scene = m_Root / "Assets/Scenes/Measured.scene";
    WriteFile(scene, "[scene name=\"Measured\" version=1]\n[entity id=\"e\"]\nName.value = \"Measured\"\n"
                     "Measure.start = (0, 0, 0)\nMeasure.end = (1, 0, 0)\n");
    StopApplication();

    struct RestoreEditorOnlyReads
    {
        ~RestoreEditorOnlyReads() { Scene::SetReadsEditorOnlyComponents(true); }
    };
    const RestoreEditorOnlyReads restore;

    ApplicationConfig config{};
    config.Name = "FailedGameInit";
    config.WorkspaceDirectory = m_Root;
    config.AssetDirectory = "Assets";
    config.Headless = true;
    config.EnableEditor = false;
    // Mismatched instrumentation makes EngineCore::Initialize refuse immediately with no side effects.
    config.HostDebugInstrumentation = GE_DEBUG_INSTRUMENTATION ? 0u : 1u;

    LoaderTestApplication failedApp(config);
    ASSERT_FALSE(failedApp.Initialize());

    ECS::World world;
    const Scene::SceneInstantiateResult read = Scene::ReadSceneInto(world, scene);
    ASSERT_TRUE(read) << read.Error->message;
    const ECS::EntityHandle measured = FindNamed(world, "Measured");
    ASSERT_TRUE(measured.IsValid());
    EXPECT_TRUE(world.HasComponent<Components::MeasureComponent>(measured));
}

// A scene read while EngineCore::Shutdown is still tearing down a game skips editor-only components;
// Application::Shutdown turns editor-only reading back on only after EngineCore::Shutdown returns.
TEST_F(SceneLoaderTest, AReadWhileAGameShutsDownStillSkipsTheEditorOnlyComponents)
{
    const fs::path scene = m_Root / "Assets/Scenes/Measured.scene";
    WriteFile(scene, "[scene name=\"Measured\" version=1]\n[entity id=\"e\"]\nName.value = \"Measured\"\n"
                     "Measure.start = (0, 0, 0)\nMeasure.end = (1, 0, 0)\n");

    bool ranDuringShutdown = false;
    bool engineStillInitialized = false;
    bool readSucceededDuringShutdown = false;
    bool hadMeasureDuringShutdown = true;
    ECS::World& primary = *EngineCore::GetInstance().EnsurePrimaryWorld();
    primary.Create(ShutdownSceneReadProbe{&scene, &ranDuringShutdown, &engineStillInitialized,
                                          &readSucceededDuringShutdown, &hadMeasureDuringShutdown});
    const ScopedSubscription hook =
        primary.SubscribeOnRemove<ShutdownSceneReadProbe>(&ReadSceneDuringShutdownRemove);

    StopApplication();

    ASSERT_TRUE(ranDuringShutdown) << "EngineCore::Shutdown tears down the primary world";
    EXPECT_TRUE(engineStillInitialized) << "the remove hook runs inside EngineCore::Shutdown";
    ASSERT_TRUE(readSucceededDuringShutdown);
    EXPECT_FALSE(hadMeasureDuringShutdown)
        << "a scene read inside EngineCore::Shutdown still skips editor-only components";

    ECS::World afterShutdown;
    const Scene::SceneInstantiateResult read = Scene::ReadSceneInto(afterShutdown, scene);
    ASSERT_TRUE(read) << read.Error->message;
    const ECS::EntityHandle measured = FindNamed(afterShutdown, "Measured");
    ASSERT_TRUE(measured.IsValid());
    EXPECT_TRUE(afterShutdown.HasComponent<Components::MeasureComponent>(measured));
}

// The editor loads a scene with its editor-only components. A read that dropped them would delete the template
// ground's marker and the measure at the next save.
TEST_F(SceneLoaderEditorTest, TheEditorLoadsTheEditorOnlyComponentsOfAScene)
{
    WriteFile(m_Root / "Assets/Scenes/Ground.scene", kGroundSceneWithEditorOnlyComponents);
    ASSERT_TRUE(Show("Scenes/Ground.scene"));

    ECS::World& world = *EngineCore::GetInstance().GetPrimaryWorld();
    const ECS::EntityHandle ground = FindNamed(world, "Ground");
    ASSERT_TRUE(ground.IsValid());
    EXPECT_TRUE(world.HasComponent<Components::TemplateGroundPlaceholder>(ground));
    EXPECT_TRUE(world.HasComponent<Components::MeasureComponent>(ground));
}

TEST_F(SceneLoaderTest, AMaterialEmbeddedInTheSceneLoadsIntoTheAssetManager)
{
    WriteFile(m_Root / "Assets/Scenes/Embed.scene",
              "[scene name=\"Embed\" version=1]\n[embed id=\"mat\" type=\"Material\"]\nroughness = 0.25\n"
              "[entity id=\"e\"]\nName.value = \"Embed user\"\nMeshRenderer.material = #mat\n");
    ASSERT_TRUE(Show("Scenes/Embed.scene"));

    const auto materialOfTheScene = []
    {
        GUID material = GUID::Null();
        EngineCore::GetInstance().GetPrimaryWorld()->Query<ECS::Read<Components::MeshRenderer>>().Each(
            [&](const Components::MeshRenderer& renderer) { material = renderer.materialAssetGuid.ToGuid(); });
        return material;
    };
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ASSERT_FALSE(materialOfTheScene().IsNull()) << "the entity refers to the embed";
    ASSERT_TRUE(assets.IsAssetLoaded(materialOfTheScene())) << "the load makes the embed a loaded material";

    // A save with the Editor's resolver, then a load without the material of the first load, as after a restart.
    Scene::AssetManagerSceneResolver resolver(assets, EngineCore::GetInstance().GetResolvedAssetRoot(),
                                              Scene::AssetManagerSceneResolver::UnknownFile::Register);
    Scene::SceneWriteOptions options;
    options.assetResolver = &resolver;
    ASSERT_TRUE(Scene::WriteSceneFile(*EngineCore::GetInstance().GetPrimaryWorld(),
                                      m_Root / "Assets/Scenes/Embed.scene", options));
    assets.UnloadAsset(materialOfTheScene());
    ASSERT_TRUE(Show("Scenes/Embed.scene"));
    EXPECT_TRUE(assets.IsAssetLoaded(materialOfTheScene())) << "the saved scene still builds its material";
}

TEST_F(SceneLoaderTest, UserSystemsStartAtTheFirstInstantiateAndALaterLoadKeepsThem)
{
    CountingUserSystem counter;
    const NativeScripting::ScopedUserSystem registration(counter, {.Name = "CountingUserSystem"});
    const bool shownA = Show("Scenes/A.scene");
    const int startsAfterA = counter.Starts;
    const bool shownB = Show("Scenes/B.scene");
    ASSERT_TRUE(shownA);
    ASSERT_TRUE(shownB);
    EXPECT_EQ(startsAfterA, 1) << "the first instantiate starts the user systems";
    EXPECT_EQ(counter.Starts, 1) << "a later load keeps the user systems that run";
}

TEST_F(SceneLoaderTest, RevealedComesOnALaterFrameOnceTheTrackerIsReady)
{
    Tracker::Category generation = LoadTracker().RegisterCategory({.Id = "test.generation", .Label = "Generating"});
    Tracker::WorkTicket step;
    std::optional<uint64_t> instantiatedFrame;
    std::optional<uint64_t> revealedFrame;
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/A.scene",
                                             .OnInstantiated = [&](SceneLoadInstantiated&)
                                             {
                                                 instantiatedFrame = m_Application->GetFrameCount();
                                                 step = generation.BeginWork(LoadTracker().Intern("generate"), 1.0);
                                             }});
    const EventSubscription sub = load.Revealed() += [&] { revealedFrame = m_Application->GetFrameCount(); };
    ASSERT_TRUE(TickUntil([&] { return instantiatedFrame.has_value(); }));
    for (int frame = 0; frame < 5; ++frame)
        m_Application->Tick();
    EXPECT_FALSE(revealedFrame.has_value()) << "a ticket begun in OnInstantiated holds the reveal";
    EXPECT_TRUE(Loader().IsLoading());

    step.Complete();
    ASSERT_TRUE(TickUntil([&] { return revealedFrame.has_value(); }));
    EXPECT_FALSE(Loader().IsLoading());

    // With nothing held, the reveal still waits for the snapshot of the frame after the instantiate.
    std::optional<uint64_t> nextInstantiated;
    std::optional<uint64_t> nextRevealed;
    SceneLoadOperation next = Loader().Load(
        {.Scene = "Scenes/B.scene",
         .OnInstantiated = [&](SceneLoadInstantiated&) { nextInstantiated = m_Application->GetFrameCount(); }});
    const EventSubscription nextSub = next.Revealed() += [&] { nextRevealed = m_Application->GetFrameCount(); };
    ASSERT_TRUE(TickUntil([&] { return nextRevealed.has_value(); }));
    ASSERT_TRUE(nextInstantiated.has_value());
    EXPECT_GT(*nextRevealed, *nextInstantiated) << "Revealed comes on a frame after the instantiate";
}

// The frame that places a character asks for the ground under it, so this ground is never there in that frame.
TEST_F(SceneLoaderTest, ASceneIsReadyOnceTheGroundUnderItsCharacterIsBuilt)
{
    const Mathematics::WorldPosition kStart{0.0, 0.02, 0.0};
    ECS::EntityHandle character;
    bool ready = false;
    SceneLoadOperation load = Loader().Load(
        {.Scene = "Scenes/A.scene",
         .OnInstantiated = [&](SceneLoadInstantiated& loaded)
         {
             Components::Terrain terrain;
             terrain.SizeX = terrain.SizeZ = 64.0f;
             terrain.SamplesPerMeter = 1.0f;
             loaded.World().Create(terrain, Components::Transform{}, Components::WorldTransform{});
             Components::Transform place;
             place.Position = kStart;
             Components::WorldTransform worldPlace;
             worldPlace.Position = kStart;
             character = loaded.World().Create(Components::CharacterController{}, place, worldPlace).GetHandle();
         }});
    const EventSubscription readySub = load.Ready() += [&] { ready = true; };
    int framesHeld = 0;
    ASSERT_TRUE(TickUntil(
        [&]
        {
            const auto& rows = LoadTracker().GetStatus().Categories;
            const auto ground = std::ranges::find(rows, std::string("terrain.ground"), &Tracker::CategoryStatus::Id);
            framesHeld += ground != rows.end() && ground->HoldsReady() ? 1 : 0;
            return ready;
        }));
    EXPECT_GT(framesHeld, 0);
    const auto* at = EngineCore::GetInstance().GetPrimaryWorld()->GetComponent<Components::Transform>(character);
    ASSERT_NE(at, nullptr);
    EXPECT_NEAR(at->Position.Y, kStart.Y, 0.1);
}

TEST_F(SceneLoaderTest, AShortLoadShowsNoBarAndIsRevealedInTheFrameItIsReady)
{
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/A.scene"});
    bool revealed = false;
    std::optional<bool> shownAtReveal;
    const EventSubscription sub = load.Revealed() += [&]
    {
        revealed = true;
        shownAtReveal = load.IsProgressShown();
    };
    bool readyBeforeReveal = false;
    ASSERT_TRUE(TickUntil(
        [&]
        {
            readyBeforeReveal = readyBeforeReveal || (load.IsReadyToShow() && !revealed);
            return revealed;
        }));
    EXPECT_FALSE(*shownAtReveal) << "a load this short shows no bar";
    EXPECT_FALSE(readyBeforeReveal) << "with no bar, the reveal does not wait after ready";
}

TEST_F(SceneLoaderTest, AGameReadsTheProgressEachFrameAndTheLoadIsRevealedInTheFrameItIsReady)
{
    // A 4 s estimate held past 1 s of load: the bar shows, and it is low when the load is ready.
    Tracker::Category generation = LoadTracker().RegisterCategory(
        {.Id = "test.generation", .Label = "Generating", .DefaultSecondsPerUnit = 4.0});
    Tracker::WorkTicket step;
    bool begun = false;
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/A.scene",
                                             .OnInstantiated = [&](SceneLoadInstantiated&)
                                             {
                                                 step = generation.BeginWork(LoadTracker().Intern("generate"), 1.0);
                                                 begun = true;
                                             }});
    int readyCount = 0;
    std::optional<float> progressAtReady;
    std::optional<uint64_t> readyFrame;
    std::optional<uint64_t> revealedFrame;
    std::optional<bool> shownAtReveal;
    int readyCountAtReveal = 0;
    const EventSubscription readySub = load.Ready() += [&]
    {
        ++readyCount;
        progressAtReady = load.Progress();
        readyFrame = m_Application->GetFrameCount();
    };
    const EventSubscription revealedSub = load.Revealed() += [&]
    {
        readyCountAtReveal = readyCount;
        shownAtReveal = load.IsProgressShown();
        revealedFrame = m_Application->GetFrameCount();
    };
    const Clock::time_point start = Clock::now();
    ASSERT_TRUE(TickUntil([&] { return begun; }));
    float last = 0.0f;
    while (Clock::now() - start < std::chrono::milliseconds(1200))
    {
        m_Application->Tick();
        ASSERT_GE(load.Progress(), last);
        last = load.Progress();
    }
    EXPECT_FALSE(load.IsReadyToShow());
    EXPECT_TRUE(load.IsProgressShown()) << "run 1.2 s with an estimated total over 2.5 s";
    EXPECT_GT(load.EstimatedSecondsRemaining(), 2.0) << "the held 4 s ticket";
    EXPECT_GT(last, 0.0f);
    EXPECT_LT(last, 0.99f);

    step.Complete();
    ASSERT_TRUE(TickUntil([&] { return revealedFrame.has_value(); }));
    ASSERT_TRUE(readyFrame.has_value());
    EXPECT_EQ(readyCount, 1);
    EXPECT_EQ(readyCountAtReveal, 1) << "Ready comes before Revealed";
    EXPECT_EQ(*progressAtReady, 1.0f) << "the speed limit does not hold the last step";
    EXPECT_EQ(*revealedFrame, *readyFrame) << "SceneRevealPolicy::AtReady reveals in the frame of Ready";
    EXPECT_TRUE(*shownAtReveal) << "the bar stays shown";
    EXPECT_EQ(load.EstimatedSecondsRemaining(), 0.0);
}

// The tracker does not know the work of a scene that is not in the world yet, so the bar keeps its length for it.
TEST_F(SceneLoaderTest, TheBarStopsAtATenthUntilTheTrackerKnowsTheScenesWork)
{
    Tracker::Category generation = LoadTracker().RegisterCategory(
        {.Id = "test.generation", .Label = "Generating", .DefaultSecondsPerUnit = 4.0});
    Tracker::WorkTicket step;
    bool begun = false;
    WorkerHold hold(EngineCore::GetInstance().GetJobSystem());
    ASSERT_TRUE(hold.AllHeld());
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/A.scene",
                                             .OnInstantiated = [&](SceneLoadInstantiated&)
                                             {
                                                 step = generation.BeginWork(LoadTracker().Intern("generate"), 1.0);
                                                 begun = true;
                                             }});
    const Clock::time_point start = Clock::now();
    for (int frame = 1; frame <= 30; ++frame)
        SceneLoaderTestAccess::Tick(Loader(), start + std::chrono::milliseconds(100 * frame));
    EXPECT_FLOAT_EQ(load.Progress(), 0.1f) << "3 s of the held read";

    hold.Release();
    const Clock::time_point instantiated = start + std::chrono::milliseconds(3500);
    while (!begun && Clock::now() - start < std::chrono::seconds(20))
        SceneLoaderTestAccess::Tick(Loader(), instantiated);
    ASSERT_TRUE(begun);
    EXPECT_FLOAT_EQ(load.Progress(), 0.1f) << "the snapshot of this frame is older than the scene";

    for (int frame = 1; frame <= 5; ++frame)
    {
        const Clock::time_point now = instantiated + std::chrono::milliseconds(100 * frame);
        SceneLoadTrackerTestAccess::Tick(LoadTracker(), now);
        SceneLoaderTestAccess::Tick(Loader(), now);
    }
    EXPECT_GT(load.Progress(), 0.12f) << "0.4 s of the 4 s of work";
    EXPECT_LT(load.Progress(), 0.3f);
    step.Complete();
}

TEST_F(SceneLoaderTest, ALoadThatTheGameReleasesStaysReadyUntilReveal)
{
    SceneLoadOperation load =
        Loader().Load({.Scene = "Scenes/A.scene", .Reveal = SceneRevealPolicy::WhenGameReleases});
    int readyCount = 0;
    int revealedCount = 0;
    const EventSubscription readySub = load.Ready() += [&] { ++readyCount; };
    const EventSubscription revealedSub = load.Revealed() += [&] { ++revealedCount; };
    ASSERT_TRUE(TickUntil([&] { return readyCount == 1; }));
    for (int frame = 0; frame < 10; ++frame)
        m_Application->Tick();
    EXPECT_EQ(revealedCount, 0) << "the load waits for the game";
    EXPECT_TRUE(load.IsReadyToShow());
    EXPECT_EQ(load.Progress(), 1.0f);
    EXPECT_TRUE(Loader().IsLoading());

    load.Reveal();
    m_Application->Tick();
    EXPECT_EQ(revealedCount, 1) << "Revealed comes at the next frame boundary";
    EXPECT_FALSE(Loader().IsLoading());
    load.Reveal();
    for (int frame = 0; frame < 3; ++frame)
        m_Application->Tick();
    EXPECT_EQ(revealedCount, 1);
    EXPECT_EQ(readyCount, 1);
}

TEST_F(SceneLoaderTest, ARevealBeforeReadyOrFromReadyRevealsTheLoadInTheFrameOfReady)
{
    // {scene, Reveal() before ready}: a call right after Load, and a call from the Ready handler.
    for (const auto& [scene, early] : {std::pair{"Scenes/A.scene", true}, std::pair{"Scenes/B.scene", false}})
    {
        SceneLoadOperation load = Loader().Load({.Scene = scene, .Reveal = SceneRevealPolicy::WhenGameReleases});
        if (early)
            load.Reveal();
        std::optional<uint64_t> readyFrame;
        std::optional<uint64_t> revealedFrame;
        const EventSubscription readySub = load.Ready() += [&, revealInReady = !early]
        {
            readyFrame = m_Application->GetFrameCount();
            if (revealInReady)
                load.Reveal();
        };
        const EventSubscription revealedSub = load.Revealed() += [&] { revealedFrame = m_Application->GetFrameCount(); };
        ASSERT_TRUE(TickUntil([&] { return revealedFrame.has_value(); })) << scene;
        ASSERT_TRUE(readyFrame.has_value()) << scene;
        EXPECT_EQ(*revealedFrame, *readyFrame) << scene;
    }
}

TEST_F(SceneLoaderTest, ARevealOnACancelledLoadDoesNothing)
{
    SceneLoadOperation older =
        Loader().Load({.Scene = "Scenes/A.scene", .Reveal = SceneRevealPolicy::WhenGameReleases});
    bool olderReady = false;
    bool olderCancelled = false;
    bool olderRevealed = false;
    const EventSubscription olderReadySub = older.Ready() += [&] { olderReady = true; };
    const EventSubscription olderCancelledSub = older.Cancelled() += [&] { olderCancelled = true; };
    const EventSubscription olderRevealedSub = older.Revealed() += [&] { olderRevealed = true; };
    ASSERT_TRUE(TickUntil([&] { return olderReady; }));

    SceneLoadOperation newer =
        Loader().Load({.Scene = "Scenes/B.scene", .Reveal = SceneRevealPolicy::WhenGameReleases});
    bool newerReady = false;
    bool newerRevealed = false;
    const EventSubscription newerReadySub = newer.Ready() += [&] { newerReady = true; };
    const EventSubscription newerRevealedSub = newer.Revealed() += [&] { newerRevealed = true; };
    m_Application->Tick();
    ASSERT_TRUE(olderCancelled);
    older.Reveal();
    ASSERT_TRUE(TickUntil([&] { return newerReady; }));
    for (int frame = 0; frame < 3; ++frame)
        m_Application->Tick();
    EXPECT_FALSE(olderRevealed) << "a cancelled load never reveals";
    EXPECT_FALSE(newerRevealed) << "the older load's Reveal() does not release the newer load";
    EXPECT_TRUE(Holds("B"));
}

TEST_F(SceneLoaderTest, ALoadRequestedDuringAReadCancelsItBeforeTheClear)
{
    ASSERT_TRUE(Show("Scenes/A.scene"));
    bool cancelled = false;
    bool loadingInCancelled = false;
    bool olderRevealed = false;
    bool newerRevealed = false;
    WorkerHold hold(EngineCore::GetInstance().GetJobSystem());
    ASSERT_TRUE(hold.AllHeld());

    SceneLoadOperation older = Loader().Load({.Scene = "Scenes/B.scene"});
    const EventSubscription cancelledSub = older.Cancelled() += [&]
    {
        cancelled = true;
        loadingInCancelled = Loader().IsLoading();
    };
    const EventSubscription olderSub = older.Revealed() += [&] { olderRevealed = true; };
    SceneLoaderTestAccess::Tick(Loader(), Clock::now()); // the older read is queued behind the held workers
    SceneLoadOperation newer = Loader().Load({.Scene = "Scenes/C.scene"});
    const EventSubscription newerSub = newer.Revealed() += [&] { newerRevealed = true; };
    SceneLoaderTestAccess::Tick(Loader(), Clock::now());

    EXPECT_TRUE(cancelled);
    EXPECT_TRUE(loadingInCancelled) << "the newer load is current when the older one raises Cancelled";
    EXPECT_TRUE(Holds("A")) << "a load cancelled before its clear leaves the shown scene";
    hold.Release();
    ASSERT_TRUE(TickUntil([&] { return newerRevealed; }));
    EXPECT_FALSE(olderRevealed);
    EXPECT_TRUE(Holds("C"));
    EXPECT_FALSE(Holds("B"));
    EXPECT_FALSE(Holds("A"));
}

TEST_F(SceneLoaderTest, ALoadRequestedAfterTheClearCancelsTheLoadThatWaitsToReveal)
{
    Tracker::Category generation = LoadTracker().RegisterCategory({.Id = "test.generation", .Label = "Generating"});
    Tracker::WorkTicket step;
    bool instantiated = false;
    bool cancelled = false;
    bool loadingInCancelled = false;
    bool newerRevealed = false;
    SceneLoadOperation older = Loader().Load({.Scene = "Scenes/A.scene",
                                              .OnInstantiated = [&](SceneLoadInstantiated&)
                                              {
                                                  instantiated = true;
                                                  step = generation.BeginWork(LoadTracker().Intern("generate"), 1.0);
                                              }});
    // The game drops its pending work when its load is cancelled.
    const EventSubscription cancelledSub = older.Cancelled() += [&]
    {
        cancelled = true;
        loadingInCancelled = Loader().IsLoading();
        step = {};
    };
    ASSERT_TRUE(TickUntil([&] { return instantiated; }));
    m_Application->Tick();
    ASSERT_TRUE(Holds("A"));

    SceneLoadOperation newer = Loader().Load({.Scene = "Scenes/B.scene"});
    const EventSubscription newerSub = newer.Revealed() += [&] { newerRevealed = true; };
    ASSERT_TRUE(TickUntil([&] { return newerRevealed; }));
    EXPECT_TRUE(cancelled);
    EXPECT_TRUE(loadingInCancelled) << "the newer load is current when the older one raises Cancelled";
    EXPECT_TRUE(Holds("B"));
    EXPECT_FALSE(Holds("A"));
}

TEST_F(SceneLoaderTest, ACancelledLoadIsReleasedOnTheMainThreadWhenItsReadEnds)
{
    std::atomic<int> released{0};
    std::atomic<bool> offMainThread{false};
    {
        WorkerHold hold(EngineCore::GetInstance().GetJobSystem());
        ASSERT_TRUE(hold.AllHeld());
        SceneLoadOperation older = Loader().Load(ProbedRequest("Scenes/B.scene", released, offMainThread));
        SceneLoaderTestAccess::Tick(Loader(), Clock::now()); // the older read is queued behind the held workers
        SceneLoadOperation newer = Loader().Load({.Scene = "Scenes/C.scene"});
        SceneLoaderTestAccess::Tick(Loader(), Clock::now()); // the older load is cancelled with its read in flight
    }
    ASSERT_TRUE(TickUntil([&] { return released.load() == 1 && !Loader().IsLoading(); }));
    EXPECT_FALSE(offMainThread.load()) << "the loader keeps a cancelled load until its read ends, then releases it";
    EXPECT_TRUE(Holds("C"));
}

TEST_F(SceneLoaderTest, AHeldOperationKeepsNoSceneDocumentOnceTheSceneIsInstantiated)
{
    bool revealed = false;
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/A.scene"});
    const EventSubscription sub = load.Revealed() += [&] { revealed = true; };
    SceneLoaderTestAccess::Tick(Loader(), Clock::now()); // submits the read
    SceneLoadState* state = SceneLoaderTestAccess::Current(Loader());
    ASSERT_NE(state, nullptr);
    state->ReadTask.Wait();
    const std::weak_ptr<const Scene::SceneDocumentFiles> document = state->Read.Document.Files;
    ASSERT_FALSE(document.expired()) << "the read gives the loader a document";

    ASSERT_TRUE(TickUntil([&] { return revealed; }));
    EXPECT_TRUE(Holds("A"));
    EXPECT_TRUE(document.expired()) << "the operation still holds the scene document after the instantiate";
}

TEST_F(SceneLoaderTest, AHeldOperationKeepsNoSceneDocumentOnceItsLoadIsCancelledAfterItsRead)
{
    bool cancelled = false;
    SceneLoadOperation older = Loader().Load({.Scene = "Scenes/A.scene"});
    const EventSubscription cancelledSub = older.Cancelled() += [&] { cancelled = true; };
    SceneLoaderTestAccess::Tick(Loader(), Clock::now()); // submits the read
    SceneLoadState* state = SceneLoaderTestAccess::Current(Loader());
    ASSERT_NE(state, nullptr);
    state->ReadTask.Wait();
    const std::weak_ptr<const Scene::SceneDocumentFiles> document = state->Read.Document.Files;
    ASSERT_FALSE(document.expired()) << "the read gives the loader a document";

    SceneLoadOperation newer = Loader().Load({.Scene = "Scenes/B.scene"});
    SceneLoaderTestAccess::Tick(Loader(), Clock::now()); // the older load is cancelled before its instantiate
    ASSERT_TRUE(cancelled);
    EXPECT_TRUE(document.expired()) << "the cancelled operation still holds the scene document";
}

TEST_F(SceneLoaderTest, AHeldOperationKeepsNoSceneDocumentOnceItsCancelledReadEnds)
{
    bool cancelled = false;
    WorkerHold hold(EngineCore::GetInstance().GetJobSystem());
    ASSERT_TRUE(hold.AllHeld());
    SceneLoadOperation older = Loader().Load({.Scene = "Scenes/A.scene"});
    const EventSubscription cancelledSub = older.Cancelled() += [&] { cancelled = true; };
    SceneLoaderTestAccess::Tick(Loader(), Clock::now()); // the older read is queued behind the held workers
    SceneLoadState* state = SceneLoaderTestAccess::Current(Loader());
    ASSERT_NE(state, nullptr);
    SceneLoadOperation newer = Loader().Load({.Scene = "Scenes/B.scene"});
    SceneLoaderTestAccess::Tick(Loader(), Clock::now()); // the older load is cancelled with its read in flight
    ASSERT_TRUE(cancelled);
    hold.Release();
    state->ReadTask.Wait();
    const std::weak_ptr<const Scene::SceneDocumentFiles> document = state->Read.Document.Files;
    ASSERT_FALSE(document.expired()) << "the cancelled read runs to its end and gives the load a document";

    SceneLoaderTestAccess::Tick(Loader(), Clock::now()); // the loader sees that the read ended
    EXPECT_TRUE(document.expired()) << "the cancelled operation still holds the scene document after its read";
}

TEST_F(SceneLoaderTest, AHeldOperationKeepsNoSceneDocumentOnceShutdownWaitsForItsCancelledRead)
{
    WorkerHold hold(EngineCore::GetInstance().GetJobSystem());
    ASSERT_TRUE(hold.AllHeld());
    SceneLoadOperation older = Loader().Load({.Scene = "Scenes/A.scene"});
    SceneLoaderTestAccess::Tick(Loader(), Clock::now()); // the older read is queued behind the held workers
    SceneLoadState* state = SceneLoaderTestAccess::Current(Loader());
    ASSERT_NE(state, nullptr);
    SceneLoadOperation newer = Loader().Load({.Scene = "Scenes/B.scene"});
    SceneLoaderTestAccess::Tick(Loader(), Clock::now()); // the older load is cancelled with its read in flight
    ASSERT_EQ(state->Current, SceneLoadState::Step::Cancelled);
    hold.Release();
    SceneLoaderTestAccess::Shutdown(Loader()); // waits for both reads; no Tick sees the older read end
    ASSERT_TRUE(state->Read) << "the cancelled read succeeds, so it made a document";
    EXPECT_EQ(state->Read.Document.Files, nullptr) << "the cancelled operation still holds the scene document";
}

TEST_F(SceneLoaderTest, ShutdownWaitsForEveryReadInFlight)
{
    std::atomic<int> released{0};
    std::atomic<bool> offMainThread{false};
    WorkerHold hold(EngineCore::GetInstance().GetJobSystem());
    ASSERT_TRUE(hold.AllHeld());
    {
        SceneLoadOperation older = Loader().Load(ProbedRequest("Scenes/B.scene", released, offMainThread));
        SceneLoaderTestAccess::Tick(Loader(), Clock::now());
        SceneLoadOperation newer = Loader().Load(ProbedRequest("Scenes/C.scene", released, offMainThread));
        SceneLoaderTestAccess::Tick(Loader(), Clock::now()); // both reads are queued; the older load is cancelled
    }
    std::thread releaser(
        [&]
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            hold.Release();
        });
    SceneLoaderTestAccess::Shutdown(Loader());
    const int releasedAtShutdown = released.load();
    releaser.join();
    EXPECT_EQ(releasedAtShutdown, 2) << "Shutdown waits for the cancelled read and the current one";
    EXPECT_FALSE(offMainThread.load());
    EXPECT_FALSE(Loader().IsLoading());
}

TEST_F(SceneLoaderTest, ALoadSetsTheResolveSliceUntilItIsRevealed)
{
    using Engine::Renderer::RenderingLoop;
    constexpr std::chrono::milliseconds kInstantiatedWork{20};
    RenderingLoop* loop = EngineCore::GetInstance().GetRenderingLoop();
    ASSERT_NE(loop, nullptr);
    Tracker::Category generation = LoadTracker().RegisterCategory({.Id = "test.generation", .Label = "Generating"});
    Tracker::WorkTicket step;
    bool instantiated = false;
    bool revealed = false;
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/A.scene",
                                             .OnInstantiated = [&](SceneLoadInstantiated&)
                                             {
                                                 instantiated = true;
                                                 step = generation.BeginWork(LoadTracker().Intern("generate"), 1.0);
                                                 std::this_thread::sleep_for(kInstantiatedWork);
                                             }});
    const EventSubscription sub = load.Revealed() += [&] { revealed = true; };
    ASSERT_TRUE(TickUntil([&] { return instantiated; }));
    EXPECT_LE(SceneLoaderTestAccess::ResolveSlice(*loop), SceneLoaderTestAccess::kFrameBound - kInstantiatedWork)
        << "the instantiate frame's slice leaves out the load work that frame did";
    m_Application->Tick();
    m_Application->Tick();
    EXPECT_GT(SceneLoaderTestAccess::ResolveSlice(*loop), RenderingLoop::kResolveFrameSlice)
        << "the frame bound leaves the resolve slice more than its default while a load runs";
    EXPECT_LE(SceneLoaderTestAccess::ResolveSlice(*loop), SceneLoaderTestAccess::kFrameBound);

    step.Complete();
    ASSERT_TRUE(TickUntil([&] { return revealed; }));
    EXPECT_EQ(SceneLoaderTestAccess::ResolveSlice(*loop), RenderingLoop::kResolveFrameSlice);
}

TEST_F(SceneLoaderTest, AGpuBoundFrameGivesItsWaitToTheResolveSlice)
{
    using Engine::Renderer::RenderingLoop;
    constexpr std::chrono::milliseconds kFrame{100};
    constexpr std::chrono::milliseconds kGpuWait{97};
    RenderingLoop* loop = EngineCore::GetInstance().GetRenderingLoop();
    ASSERT_NE(loop, nullptr);
    Tracker::Category generation = LoadTracker().RegisterCategory({.Id = "test.generation", .Label = "Generating"});
    Tracker::WorkTicket step;
    bool instantiated = false;
    SceneLoadOperation load = Loader().Load(
        {.Scene = "Scenes/A.scene",
         .OnInstantiated = [&](SceneLoadInstantiated&)
         {
             instantiated = true;
             step = generation.BeginWork(LoadTracker().Intern("generate"), 1.0);
         }});
    ASSERT_TRUE(TickUntil([&] { return instantiated; }));
    m_Application->Tick(); // the tracker's snapshot now holds the generation work, so the load stays open

    // Frames of 100 ms, longer than the frame bound. Of each, the GPU wait takes 97 ms.
    const Clock::time_point start = Clock::now();
    SceneLoaderTestAccess::Tick(Loader(), start, kGpuWait);
    SceneLoaderTestAccess::Tick(Loader(), start + kFrame, kGpuWait);
    EXPECT_GE(SceneLoaderTestAccess::ResolveSlice(*loop), SceneLoaderTestAccess::kFrameBound / 2)
        << "the main thread waits for the GPU for most of the frame: the slice uses that time";

    // The same frame without a GPU wait is bound by its main-thread work: the slice stays at its minimum.
    SceneLoaderTestAccess::Tick(Loader(), start + 2 * kFrame);
    EXPECT_EQ(SceneLoaderTestAccess::ResolveSlice(*loop), RenderingLoop::kResolveFrameSlice);

    step.Complete();
}

// A load that pauses the world logs what it waits for once a second, and at the resume one line with the
// time and frames paused, the longest frame and its step, and the longest wait of each gate. A gate that
// releases and holds again starts a new wait.
TEST_F(SceneLoaderTest, APausedLoadLogsWhatItWaitsForEachSecondAndSumsUpAtTheResume)
{
    Tracker::Category generation = LoadTracker().RegisterCategory({.Id = "test.generation", .Label = "Generating"});
    Tracker::Category toggle = LoadTracker().RegisterCategory({.Id = "test.toggle", .Label = "Toggling"});
    Tracker::WorkTicket toggleRun;
    Tracker::WorkTicket step;
    bool instantiated = false;
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/CamA.scene",
                                             .OnInstantiated =
                                                 [&](SceneLoadInstantiated&)
                                             {
                                                 instantiated = true;
                                                 step = generation.BeginWork(LoadTracker().Intern("generate"), 1.0);
                                             },
                                             .PauseWorldDrawing = true});
    ASSERT_TRUE(TickUntil([&] { return instantiated; }));
    toggleRun = toggle.BeginWork(LoadTracker().Intern("toggle"), 1.0);
    m_Application->Tick(); // the tracker's snapshot now holds the generation and the toggle work

    std::vector<std::string> lines;
    bool resumed = false;
    {
        const TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        // Loader ticks a quarter second apart, then one frame of 2.5 s. The first tick comes one line
        // interval after every earlier tick, so a line is due at it.
        constexpr std::array kTickMilliseconds{0, 250, 500, 750, 1000, 1250, 1500, 1750, 4250};
        const Clock::time_point start = Clock::now() + SceneLoadPauseReport::kLineInterval;
        for (std::size_t tick = 0; tick < kTickMilliseconds.size(); ++tick)
        {
            // The toggle gate holds at ticks 0 and 1, releases at tick 2 and holds again from tick 3: 3.5 s.
            if (tick == 2)
                toggleRun.Complete();
            if (tick == 3)
                toggleRun = toggle.BeginWork(LoadTracker().Intern("toggle"), 1.0);
            if (tick == 2 || tick == 3)
                SceneLoadTrackerTestAccess::Tick(LoadTracker(), Clock::now());
            SceneLoaderTestAccess::Tick(Loader(), start + std::chrono::milliseconds(kTickMilliseconds[tick]));
        }
        toggleRun.Complete();
        step.Complete();
        resumed = TickUntil(
            [] {
                const SceneLoadState* current = SceneLoaderTestAccess::Current(Loader());
                return !current || current->Current != SceneLoadState::Step::WaitingForReady;
            });
        Logger::Log::Flush();
    }
    ASSERT_TRUE(resumed);
    const auto count = [&lines](std::string_view text)
    {
        return std::ranges::count_if(lines,
                                     [text](const std::string& line) { return line.find(text) != std::string::npos; });
    };
    EXPECT_EQ(count("waiting for the content"), 3) << "one line at the first tick, then one each second";
    EXPECT_EQ(count("test.generation: 1 queued, 0 running"), 3) << "the line names the gate that holds the load";
    EXPECT_EQ(count("texture uploads 0 queued, 0 running"), 3) << "the line counts the loads of each kind";
    EXPECT_EQ(count("paused the world for"), 1);
    EXPECT_EQ(count("the longest frame took 2.50 s, while the load waited for the content"), 1);
    EXPECT_EQ(count("the longest wait of one gate: test.generation"), 1);
    EXPECT_EQ(count("test.toggle 3.5 s"), 1) << "the second hold of the toggle gate starts a new wait";
}

// A paused frame between two status lines allocates nothing: the report only follows the gates' waits.
TEST_F(SceneLoaderTest, APausedFrameBetweenTwoStatusLinesAllocatesNothing)
{
    Tracker::Category generation = LoadTracker().RegisterCategory({.Id = "test.generation", .Label = "Generating"});
    Tracker::WorkTicket step = generation.BeginWork(LoadTracker().Intern("generate"), 1.0);
    m_Application->Tick(); // the tracker's snapshot now holds the generation work
    const std::filesystem::path scene = "Scenes/A.scene";
    SceneLoadPauseReport report;
    const Clock::time_point start = Clock::now();
    // The first tick starts the pause and keeps the id of the gate that holds it.
    report.Tick(start, scene, "the content", LoadTracker());
    constexpr int kFramesBeforeTheFirstLine = 30;
    std::size_t requests = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (int frame = 1; frame <= kFramesBeforeTheFirstLine; ++frame)
            report.Tick(start + frame * std::chrono::milliseconds(30), scene, "the content", LoadTracker());
        requests = scope.Count();
    }
    step.Complete();
    if (Memory::Testing::kEngineAllocationsCounted)
    {
        RecordProperty("PausedFrameRequests", static_cast<int>(requests));
        EXPECT_EQ(requests, 0u);
    }
}

TEST_F(SceneLoaderTest, AnAdditiveLoadAddsItsEntitiesAndKeepsTheWorldAndItsTick)
{
    ASSERT_TRUE(Show("Scenes/A.scene"));
    ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld();
    ASSERT_NE(world, nullptr);
    const std::size_t entitiesBefore = world->GetEntityCount();
    const uint64_t tickBefore = world->GetSimulationClock().GetTick();
    bool revealed = false;
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/Town.scene", .Mode = SceneLoadMode::Additive});
    const EventSubscription sub = load.Revealed() += [&] { revealed = true; };
    ASSERT_TRUE(TickUntil([&] { return revealed; }));
    EXPECT_TRUE(Holds("A")) << "an additive load keeps the entities that the world holds";
    EXPECT_TRUE(Holds("Town gate"));
    EXPECT_TRUE(Holds("Town well"));
    EXPECT_EQ(world->GetEntityCount(), entitiesBefore + 2);
    const uint64_t tick = world->GetSimulationClock().GetTick();
    EXPECT_GE(tick, tickBefore) << "the world's clock runs on through an additive load";
    EXPECT_LT(tick, kSavedTick) << "an additive load keeps the world's tick, not the tick the scene was saved at";
}

TEST_F(SceneLoaderTest, TheAutoplayAnimatorsOfALoadedSceneStartAtTheReveal)
{
    ASSERT_TRUE(Show("Scenes/A.scene"));
    const GUID clip = PublishClip();
    bool revealed = false;
    uint32_t clipInTheHandler = 0;
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/Dancers.scene",
                                             .OnInstantiated =
                                                 [&](SceneLoadInstantiated& instantiated)
                                             {
                                                 ECS::World& world = instantiated.World();
                                                 BindToClip(world, FindNamed(world, "Dancer"), clip);
                                                 BindToClip(world, FindNamed(world, "Waiter"), clip);
                                             },
                                             .Reveal = SceneRevealPolicy::WhenGameReleases});
    const EventSubscription sub = load.Revealed() += [&]
    {
        revealed = true;
        clipInTheHandler = PlaybackOf("Dancer").ClipIndex;
    };
    ASSERT_TRUE(TickUntil([&] { return load.IsReadyToShow(); }));
    EXPECT_EQ(PlaybackOf("Dancer").ClipIndex, 0u) << "a load that waits for its reveal plays nothing yet";
    load.Reveal();
    ASSERT_TRUE(TickUntil([&] { return revealed; }));
    EXPECT_NE(clipInTheHandler, 0u) << "the Revealed handlers see the Animator started";
    EXPECT_EQ(PlaybackOf("Waiter").ClipIndex, 0u) << "an Animator that does not play on enter stays at rest";
}

TEST_F(SceneLoaderTest, AnAdditiveLoadStartsItsOwnAnimatorsAndLeavesTheOthers)
{
    const GUID clip = PublishClip();
    const auto bind = [&](const char* name)
    {
        return [&clip, name](SceneLoadInstantiated& instantiated)
        { BindToClip(instantiated.World(), FindNamed(instantiated.World(), name), clip); };
    };
    bool revealed = false;
    SceneLoadOperation shown = Loader().Load({.Scene = "Scenes/Dancers.scene", .OnInstantiated = bind("Dancer")});
    const EventSubscription shownSub = shown.Revealed() += [&] { revealed = true; };
    ASSERT_TRUE(TickUntil([&] { return revealed; }));
    ECS::World& world = *EngineCore::GetInstance().GetPrimaryWorld();
    AddDancer(world, "Stopped by the game", clip);

    revealed = false;
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/Newcomer.scene",
                                             .Mode = SceneLoadMode::Additive,
                                             .OnInstantiated =
                                                 [&](SceneLoadInstantiated& instantiated)
                                             {
                                                 bind("Newcomer")(instantiated);
                                                 for (const char* name : {"Destroyed", "Disabled"})
                                                     AddDancer(instantiated.World(), name, clip);
                                             },
                                             .Reveal = SceneRevealPolicy::WhenGameReleases});
    const EventSubscription sub = load.Revealed() += [&] { revealed = true; };
    ASSERT_TRUE(TickUntil([&] { return load.IsReadyToShow(); }));
    AddDancer(world, "Spawned by the game", clip);
    world.DestroyEntityImmediate(FindNamed(world, "Destroyed"));
    const ECS::EntityHandle disabled = FindNamed(world, "Disabled");
    world.AddComponentImmediate(disabled, ECS::Disabled{});
    const Components::AnimatorRef before = PlaybackOf("Dancer");
    ASSERT_NE(before.ClipIndex, 0u);
    load.Reveal();
    ASSERT_TRUE(TickUntil([&] { return revealed; }));
    EXPECT_NE(PlaybackOf("Newcomer").ClipIndex, 0u);
    EXPECT_EQ(PlaybackOf("Dancer").PlaybackSerial, before.PlaybackSerial) << "the clip that plays does not start again";
    EXPECT_EQ(PlaybackOf("Stopped by the game").ClipIndex, 0u);
    EXPECT_EQ(PlaybackOf("Spawned by the game").ClipIndex, 0u);
    const auto* disabledPlayback = world.GetComponent<Components::AnimatorRef>(disabled);
    ASSERT_NE(disabledPlayback, nullptr);
    EXPECT_EQ(disabledPlayback->ClipIndex, 0u) << "a disabled Animator does not start";
}

// The zone is a subscene that is switched off. A query of the game finds none of its objects while the scene loads. The
// game switches the zone on after the reveal, and its Animator starts.
TEST_F(SceneLoaderTest, ASubsceneThatTheGameSwitchesOnStartsItsAnimators)
{
    const GUID clip = PublishClip();
    bool revealed = false;
    bool foundWhileLoading = true;
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/Ballroom.scene",
                                             .OnInstantiated =
                                                 [&](SceneLoadInstantiated& instantiated)
                                             {
                                                 ECS::World& world = instantiated.World();
                                                 foundWhileLoading = FindNamed(world, "Dancer").IsValid();
                                                 BindToClip(world, FindNamed(world, "Dancer", true), clip);
                                             }});
    const EventSubscription sub = load.Revealed() += [&] { revealed = true; };
    ASSERT_TRUE(TickUntil([&] { return revealed; }));
    EXPECT_FALSE(foundWhileLoading);
    m_Application->Tick();
    ECS::World& world = *EngineCore::GetInstance().GetPrimaryWorld();
    EXPECT_TRUE(FindNamed(world, "Door").IsValid());
    EXPECT_FALSE(FindNamed(world, "Dancer").IsValid());
    const ECS::EntityHandle dancer = FindNamed(world, "Dancer", true);
    ASSERT_TRUE(dancer.IsValid());
    EXPECT_EQ(world.GetComponent<Components::AnimatorRef>(dancer)->ClipIndex, 0u);

    ECS::Entity(&world, world.GetComponent<Components::Parent>(dancer)->Entity).SetEnabled(true);
    EXPECT_TRUE(TickUntil([&] { return world.GetComponent<Components::AnimatorRef>(dancer)->ClipIndex != 0; }));
    EXPECT_TRUE(FindNamed(world, "Dancer").IsValid());
}

// Only the single round can show a start on the way of a refused load: an additive load notes its Animators after the
// scene is placed, so a refused one has none to start.
TEST_F(SceneLoaderTest, ARefusedSceneStartsNoAnimatorAndLeavesTheOneThatPlays)
{
    const GUID clip = PublishClip();
    bool revealed = false;
    SceneLoadOperation shown = Loader().Load(
        {.Scene = "Scenes/Dancers.scene",
         .OnInstantiated = [&](SceneLoadInstantiated& instantiated)
         { BindToClip(instantiated.World(), FindNamed(instantiated.World(), "Dancer"), clip); }});
    const EventSubscription shownSub = shown.Revealed() += [&] { revealed = true; };
    ASSERT_TRUE(TickUntil([&] { return revealed; }));
    AddDancer(*EngineCore::GetInstance().GetPrimaryWorld(), "At rest", clip);
    const Components::AnimatorRef before = PlaybackOf("Dancer");
    ASSERT_NE(before.ClipIndex, 0u);
    const RefusedScene broken(*EngineCore::GetInstance().GetPrimaryWorld(), m_Root / "Assets/Scenes/Broken.scene");

    for (const SceneLoadMode mode : {SceneLoadMode::Single, SceneLoadMode::Additive})
    {
        SCOPED_TRACE(mode == SceneLoadMode::Single ? "a single load" : "an additive load");
        std::optional<std::string> failure;
        SceneLoadOperation load = Loader().Load({.Scene = "Scenes/Broken.scene", .Mode = mode});
        const EventSubscription sub = load.Failed() += [&](std::string_view reason) { failure = std::string(reason); };
        ASSERT_TRUE(TickUntil([&] { return failure.has_value(); }));
        EXPECT_NE(failure->find(RefusedScene::kReason), std::string::npos) << *failure;
        m_Application->Tick();
        const Components::AnimatorRef after = PlaybackOf("Dancer");
        EXPECT_EQ(after.ClipIndex, before.ClipIndex);
        EXPECT_EQ(after.PlaybackSerial, before.PlaybackSerial) << "the clip that plays does not start again";
        EXPECT_FALSE(after.IsPaused());
        EXPECT_EQ(PlaybackOf("At rest").ClipIndex, 0u) << "a refused load starts nothing";
    }
}

// The scene of a cancelled load stays when the newer load fails at its read or is refused before its clear, and
// after CancelAll().
TEST_F(SceneLoaderTest, TheAnimatorsOfACancelledSceneThatStaysStart)
{
    const GUID clip = PublishClip();
    const RefusedScene broken(*EngineCore::GetInstance().GetPrimaryWorld(), m_Root / "Assets/Scenes/Broken.scene");
    for (const std::string_view end : {"Scenes/Missing.scene", "Scenes/Broken.scene", "CancelAll()"})
    {
        SCOPED_TRACE(end);
        int cancelled = 0;
        bool revealed = false;
        SceneLoadOperation older = Loader().Load({.Scene = "Scenes/Dancers.scene",
                                                  .OnInstantiated =
                                                      [&](SceneLoadInstantiated& instantiated)
                                                  {
                                                      ECS::World& world = instantiated.World();
                                                      BindToClip(world, FindNamed(world, "Dancer"), clip);
                                                      BindToClip(world, FindNamed(world, "Waiter"), clip);
                                                      AddDancer(world, "Stopped", clip).Stop();
                                                  },
                                                  .Reveal = SceneRevealPolicy::WhenGameReleases});
        const EventSubscription cancelledSub = older.Cancelled() += [&] { ++cancelled; };
        const EventSubscription revealedSub = older.Revealed() += [&] { revealed = true; };
        ASSERT_TRUE(TickUntil([&] { return older.IsReadyToShow(); }));
        ASSERT_EQ(PlaybackOf("Dancer").ClipIndex, 0u);

        if (end == "CancelAll()")
        {
            Loader().CancelAll();
        }
        else
        {
            bool failed = false;
            SceneLoadOperation newer = Loader().Load({.Scene = end});
            const EventSubscription failedSub = newer.Failed() += [&](std::string_view) { failed = true; };
            ASSERT_TRUE(TickUntil([&] { return failed; }));
        }
        EXPECT_TRUE(TickUntil([] { return PlaybackOf("Dancer").ClipIndex != 0u; }));
        EXPECT_EQ(PlaybackOf("Waiter").ClipIndex, 0u);
        EXPECT_EQ(PlaybackOf("Stopped").ClipIndex, 0u) << "a command holds as it does at a reveal";
        EXPECT_EQ(cancelled, 1);
        EXPECT_FALSE(revealed);
    }
}

// The scene stands still while the newer load can still clear it.
TEST_F(SceneLoaderTest, TheAnimatorsOfACancelledSceneWaitUntilANewerSingleLoadFails)
{
    HoldDancersBeforeTheReveal(PublishClip());
    ASSERT_FALSE(HasFatalFailure());
    std::optional<bool> waitedInFailed;
    SceneLoadOperation newer = Loader().Load({.Scene = "Scenes/Missing.scene"});
    const EventSubscription failedSub = newer.Failed() += [&](std::string_view)
    {
        waitedInFailed = AnimatorOf("Dancer")->pendingCommand == Components::AnimatorPlaybackCommand::None &&
                         PlaybackOf("Dancer").ClipIndex == 0u;
    };
    ASSERT_TRUE(TickUntil([&] { return waitedInFailed.has_value(); }));
    EXPECT_TRUE(*waitedInFailed) << "a start came while the newer load read its scene";
    EXPECT_TRUE(TickUntil([] { return PlaybackOf("Dancer").ClipIndex != 0u; }));
}

TEST_F(SceneLoaderTest, TheStartsThatWaitedForANewerLoadDoNotReachTheSceneThatItPlaces)
{
    const GUID clip = PublishClip();
    HoldDancersBeforeTheReveal(clip);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(Show("Scenes/B.scene"));
    AddDancer(*EngineCore::GetInstance().GetPrimaryWorld(), "Spawned after the reveal", clip);
    for (int frame = 0; frame < 5; ++frame)
        m_Application->Tick();
    EXPECT_EQ(PlaybackOf("Spawned after the reveal").ClipIndex, 0u);
}

// CancelAll() after the scene is in the world and before the loader's last step for it.
TEST_F(SceneLoaderTest, TheAnimatorsOfASceneCancelledInTheFrameThatPlacesItStart)
{
    enum class From
    {
        AHookOfTheInstantiate,
        OnInstantiated,
        AHookOfACommandThatOnInstantiatedQueued
    };
    const GUID clip = PublishClip();
    for (const From from :
         {From::AHookOfTheInstantiate, From::OnInstantiated, From::AHookOfACommandThatOnInstantiatedQueued})
    {
        SCOPED_TRACE(static_cast<int>(from));
        ASSERT_TRUE(Show("Scenes/A.scene"));
        ECS::World& world = *EngineCore::GetInstance().GetPrimaryWorld();
        AddDancer(world, "At rest", clip);
        std::optional<ScopedSubscription> hook;
        const auto cancelInTheNextHook = [&]
        {
            hook.emplace(world.SubscribeOnAdd<Components::Animator>(
                +[](Components::Animator&) { EngineCore::GetInstance().GetSceneLoader().CancelAll(); }));
        };
        SceneLoadOperation load = Loader().Load({.Scene = "Scenes/Newcomer.scene",
                                                 .Mode = SceneLoadMode::Additive,
                                                 .OnInstantiated = [&](SceneLoadInstantiated& loaded)
                                                 {
                                                     if (from == From::OnInstantiated)
                                                         Loader().CancelAll();
                                                     AddDancer(loaded.World(), "Added", clip);
                                                     if (from == From::AHookOfACommandThatOnInstantiatedQueued)
                                                         cancelInTheNextHook();
                                                     QueueDancer(loaded.World(), "Queued", clip);
                                                 }});
        bool cancelled = false;
        const EventSubscription cancelledSub = load.Cancelled() += [&] { cancelled = true; };
        if (from == From::AHookOfTheInstantiate)
            cancelInTheNextHook();
        // The loader alone: no system runs before the scene's own Animator has its clip.
        for (int tick = 0; tick < kFrameCap && !cancelled; ++tick)
        {
            SceneLoaderTestAccess::Tick(Loader(), Clock::now());
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ASSERT_TRUE(cancelled);
        hook.reset();
        AddDancer(world, "Spawned after the load", clip);
        BindToClip(world, FindNamed(world, "Newcomer"), clip);

        EXPECT_TRUE(TickUntil([] { return PlaybackOf("Newcomer").ClipIndex != 0u; }));
        if (from != From::AHookOfTheInstantiate)
        {
            EXPECT_NE(PlaybackOf("Added").ClipIndex, 0u);
            EXPECT_NE(PlaybackOf("Queued").ClipIndex, 0u);
        }
        EXPECT_EQ(PlaybackOf("At rest").ClipIndex, 0u) << "the running world's Animator is not the load's";
        EXPECT_EQ(PlaybackOf("Spawned after the load").ClipIndex, 0u);
    }
}

TEST_F(SceneLoaderTest, TheAnimatorsOfASceneCancelledInAUserSystemsOnStartStart)
{
    CancellingUserSystem cancellingSystem;
    const NativeScripting::ScopedUserSystem registration(cancellingSystem, {.Name = "CancellingUserSystem"});
    const GUID clip = PublishClip();
    SceneLoadOperation load =
        Loader().Load({.Scene = "Scenes/A.scene",
                       .OnInstantiated = [&](SceneLoadInstantiated& loaded) { AddDancer(loaded.World(), "Added", clip); }});
    bool cancelled = false;
    const EventSubscription cancelledSub = load.Cancelled() += [&] { cancelled = true; };
    ASSERT_TRUE(TickUntil([&] { return cancelled; }));
    EXPECT_TRUE(TickUntil([] { return PlaybackOf("Added").ClipIndex != 0u; }));
}

TEST_F(SceneLoaderTest, ASceneThatItsHandlerRefusesStartsNoAnimator)
{
    const GUID clip = PublishClip();
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/A.scene",
                                             .OnInstantiated = [&](SceneLoadInstantiated& loaded)
                                             {
                                                 AddDancer(loaded.World(), "Added", clip);
                                                 loaded.Fail("not the scene of this match");
                                             }});
    bool failed = false;
    const EventSubscription failedSub = load.Failed() += [&](std::string_view) { failed = true; };
    ASSERT_TRUE(TickUntil([&] { return failed; }));
    for (int frame = 0; frame < 5; ++frame)
        m_Application->Tick();
    EXPECT_EQ(PlaybackOf("Added").ClipIndex, 0u);
}

TEST_F(SceneLoaderTest, ACancelledAdditiveLoadStartsTheAnimatorsThatItAddedAndNotTheGames)
{
    const GUID clip = PublishClip();
    ASSERT_TRUE(Show("Scenes/A.scene"));
    AddDancer(*EngineCore::GetInstance().GetPrimaryWorld(), "At rest", clip);
    SceneLoadOperation load =
        Loader().Load({.Scene = "Scenes/Newcomer.scene",
                       .Mode = SceneLoadMode::Additive,
                       .OnInstantiated = [&](SceneLoadInstantiated& loaded) { AddDancer(loaded.World(), "Added", clip); },
                       .Reveal = SceneRevealPolicy::WhenGameReleases});
    ASSERT_TRUE(TickUntil([&] { return load.IsReadyToShow(); }));

    Loader().CancelAll();
    EXPECT_TRUE(TickUntil([] { return PlaybackOf("Added").ClipIndex != 0u; }));
    EXPECT_EQ(PlaybackOf("At rest").ClipIndex, 0u);
}

// The world of a load that has not placed its scene is the one that the game shows.
TEST_F(SceneLoaderTest, ALoadCancelledBeforeItsSceneIsPlacedStartsNoAnimator)
{
    const GUID clip = PublishClip();
    ASSERT_TRUE(Show("Scenes/A.scene"));
    AddDancer(*EngineCore::GetInstance().GetPrimaryWorld(), "At rest", clip);
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/B.scene"});
    SceneLoaderTestAccess::Tick(Loader(), Clock::now());
    ASSERT_TRUE(Loader().IsLoading());
    ASSERT_TRUE(Holds("At rest"));

    Loader().CancelAll();
    for (int frame = 0; frame < 5; ++frame)
        m_Application->Tick();
    EXPECT_EQ(PlaybackOf("At rest").ClipIndex, 0u);
}

// The Editor's Stop cancels the loads and restores the edited scene before the next frame.
TEST_F(SceneLoaderTest, ACancelledSceneThatARestoreTookOutOfTheWorldStartsNoAnimator)
{
    const GUID clip = PublishClip();
    ASSERT_TRUE(Show("Scenes/A.scene"));
    ECS::World& world = *EngineCore::GetInstance().GetPrimaryWorld();
    AddDancer(world, "Edited", clip);
    const Scene::WorldSnapshot edited = Scene::CaptureWorldSnapshot(world);
    SceneLoadOperation load =
        Loader().Load({.Scene = "Scenes/Dancers.scene", .Reveal = SceneRevealPolicy::WhenGameReleases});
    ASSERT_TRUE(TickUntil([&] { return load.IsReadyToShow(); }));

    Loader().CancelAll();
    Scene::RestoreWorldSnapshot(world, edited);
    for (int frame = 0; frame < 5; ++frame)
        m_Application->Tick();
    EXPECT_EQ(PlaybackOf("Edited").ClipIndex, 0u);
}

// The module of the game's handler can be unloaded after the cancel.
TEST_F(SceneLoaderTest, ACancelledLoadOfAPlacedSceneKeepsNoneOfTheGamesCode)
{
    std::atomic<int> released{0};
    std::atomic<bool> offMainThread{false};
    {
        SceneLoadRequest request = ProbedRequest("Scenes/A.scene", released, offMainThread);
        request.Reveal = SceneRevealPolicy::WhenGameReleases;
        SceneLoadOperation load = Loader().Load(std::move(request));
        ASSERT_TRUE(TickUntil([&] { return load.IsReadyToShow(); }));
    }
    ASSERT_EQ(released.load(), 0);

    Loader().CancelAll();
    EXPECT_EQ(released.load(), 1);
}

TEST_F(SceneLoaderTest, TheAnimatorsOfACancelledSceneStartInPlayAlone)
{
    const GUID clip = PublishClip();
    SceneLoadOperation load =
        Loader().Load({.Scene = "Scenes/A.scene",
                       .OnInstantiated = [&](SceneLoadInstantiated& loaded) { AddDancer(loaded.World(), "Added", clip); },
                       .Reveal = SceneRevealPolicy::WhenGameReleases});
    ASSERT_TRUE(TickUntil([&] { return load.IsReadyToShow(); }));
    ECS::SystemManager* systems = EngineCore::GetInstance().GetRenderingLoop()->GetSystemManager();
    ASSERT_NE(systems, nullptr);

    Loader().CancelAll();
    systems->SetRunPlayOnlySystems(false);
    for (int frame = 0; frame < 5; ++frame)
        m_Application->Tick();
    EXPECT_EQ(PlaybackOf("Added").ClipIndex, 0u);
}

TEST_F(SceneLoaderTest, AnAdditiveLoadStartsTheAnimatorsThatItsHandlerQueuedAndNotTheGames)
{
    ASSERT_TRUE(Show("Scenes/A.scene"));
    const GUID clip = PublishClip();
    ECS::World& world = *EngineCore::GetInstance().GetPrimaryWorld();
    bool instantiated = false;
    bool revealed = false;
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/Town.scene",
                                             .Mode = SceneLoadMode::Additive,
                                             .OnInstantiated =
                                                 [&](SceneLoadInstantiated& loaded)
                                             {
                                                 instantiated = true;
                                                 QueueDancer(loaded.World(), "Queued by the handler", clip);
                                                 EXPECT_EQ(AnimatorOf("Queued by the handler"), nullptr);
                                             }});
    const EventSubscription sub = load.Revealed() += [&] { revealed = true; };
    // The game queues one before each frame, so one waits in the queue when the load instantiates.
    uint32_t queued = 0;
    ASSERT_TRUE(TickUntil(
        [&]
        {
            if (!instantiated)
                QueueDancer(world, ("Queued by the game " + std::to_string(queued++)).c_str(), clip);
            return revealed;
        }));
    ASSERT_GT(queued, 0u);
    EXPECT_NE(PlaybackOf("Queued by the handler").ClipIndex, 0u);
    for (uint32_t i = 0; i < queued; ++i)
    {
        const std::string name = "Queued by the game " + std::to_string(i);
        ASSERT_NE(AnimatorOf(name), nullptr);
        EXPECT_EQ(PlaybackOf(name).ClipIndex, 0u) << name;
    }
}

TEST_F(SceneLoaderTest, ACloneOfAPartThatWasSavedPausedStartsAsItsOriginalDoes)
{
    ASSERT_TRUE(Show("Scenes/A.scene"));
    const GUID clip = PublishClip();
    ECS::EntityHandle dancer;
    ECS::EntityHandle clone;
    bool revealed = false;
    SceneLoadOperation load =
        Loader().Load({.Scene = "Scenes/Previewed.scene",
                       .OnInstantiated =
                           [&](SceneLoadInstantiated& instantiated)
                       {
                           ECS::World& world = instantiated.World();
                           dancer = FindNamed(world, "Dancer");
                           world.GetComponentForWrite<Components::Animator>(dancer)->SelectClip(clip);
                           world.AddComponentImmediate(dancer, Components::SkeletonRef{});
                           ASSERT_TRUE(world.GetComponent<Components::AnimatorRef>(dancer)->IsPaused());
                           clone = world.CloneEntityBytes(dancer);
                       }});
    const EventSubscription sub = load.Revealed() += [&] { revealed = true; };
    ASSERT_TRUE(TickUntil([&] { return revealed; }));
    ECS::World& world = *EngineCore::GetInstance().GetPrimaryWorld();
    for (const auto& [entity, name] : {std::pair{dancer, "the original"}, std::pair{clone, "the clone"}})
    {
        const auto* playback = world.GetComponent<Components::AnimatorRef>(entity);
        ASSERT_NE(playback, nullptr) << name;
        EXPECT_NE(playback->ClipIndex, 0u) << name;
        EXPECT_FALSE(playback->IsPaused()) << name;
    }
}

// CancelAll() from an add hook of a command that OnInstantiated queued: the load raises Cancelled, once, and is not
// revealed.
TEST_F(SceneLoaderTest, CancelAllFromAHookOfAQueuedCommandEndsTheAdditiveLoad)
{
    ASSERT_TRUE(Show("Scenes/A.scene"));
    const GUID clip = PublishClip();
    const ScopedSubscription hook = EngineCore::GetInstance().GetPrimaryWorld()->SubscribeOnAdd<Components::Animator>(
        +[](Components::Animator&) { EngineCore::GetInstance().GetSceneLoader().CancelAll(); });
    int cancelled = 0;
    bool revealed = false;
    SceneLoadOperation load =
        Loader().Load({.Scene = "Scenes/Town.scene",
                       .Mode = SceneLoadMode::Additive,
                       .OnInstantiated = [&](SceneLoadInstantiated& instantiated)
                       { QueueDancer(instantiated.World(), "Queued by the handler", clip); }});
    const EventSubscription cancelledSub = load.Cancelled() += [&] { ++cancelled; };
    const EventSubscription revealedSub = load.Revealed() += [&] { revealed = true; };
    ASSERT_TRUE(TickUntil([&] { return revealed || cancelled > 0; }));
    m_Application->Tick();
    EXPECT_EQ(cancelled, 1);
    EXPECT_FALSE(revealed);
    EXPECT_FALSE(Loader().IsLoading());
}

TEST_F(SceneLoaderTest, ACommandThatAnAnimatorTookBeforeTheRevealHolds)
{
    ASSERT_TRUE(Show("Scenes/A.scene"));
    const GUID clip = PublishClip();
    constexpr float kSoughtSeconds = 0.5f;
    SceneLoadOperation load = Loader().Load(
        {.Scene = "Scenes/B.scene",
         .OnInstantiated =
             [&](SceneLoadInstantiated& instantiated)
         {
             ECS::World& world = instantiated.World();
             AddDancer(world, "Stopped", clip).Stop();
             AddDancer(world, "Paused", clip).Pause();
             AddDancer(world, "Played", clip).PlayState(clip);
             AddDancer(world, "Sought", clip).Seek(kSoughtSeconds);
             // A scene saved while its parts were at rest holds them paused. No command did that.
             AddDancer(world, "Saved at rest", clip);
             world.GetComponentForWrite<Components::AnimatorRef>(FindNamed(world, "Saved at rest"))->Flags =
                 Components::AnimatorRef::kFlag_Paused;
         },
         .Reveal = SceneRevealPolicy::WhenGameReleases});
    bool revealed = false;
    Components::AnimatorRef sought;
    const EventSubscription sub = load.Revealed() += [&]
    {
        revealed = true;
        sought = PlaybackOf("Sought");
    };
    ASSERT_TRUE(TickUntil([&] { return load.IsReadyToShow(); }));
    ASSERT_TRUE(TickUntil(
        []
        {
            return std::ranges::all_of(std::array{"Stopped", "Paused", "Played", "Sought"}, [](const char* name)
                                       { return AnimatorOf(name)->pendingCommand == Components::AnimatorPlaybackCommand::None; });
        }))
        << "the frames before the reveal take the commands";
    const Components::AnimatorRef played = PlaybackOf("Played");
    ASSERT_NE(played.ClipIndex, 0u);
    ECS::World& world = *EngineCore::GetInstance().GetPrimaryWorld();
    const ECS::EntityHandle cloneOfTheStopped = world.CloneEntityBytes(FindNamed(world, "Stopped"));
    load.Reveal();
    ASSERT_TRUE(TickUntil([&] { return revealed; }));
    EXPECT_EQ(PlaybackOf("Stopped").ClipIndex, 0u);
    ASSERT_NE(world.GetComponent<Components::AnimatorRef>(cloneOfTheStopped), nullptr);
    EXPECT_EQ(world.GetComponent<Components::AnimatorRef>(cloneOfTheStopped)->ClipIndex, 0u);
    EXPECT_EQ(PlaybackOf("Paused").ClipIndex, 0u);
    EXPECT_EQ(PlaybackOf("Played").PlaybackSerial, played.PlaybackSerial) << "the clip that plays does not start again";
    EXPECT_NE(sought.ClipIndex, 0u);
    EXPECT_FLOAT_EQ(sought.AnchorTime, kSoughtSeconds) << "the start begins where the Seek says";
    EXPECT_NE(PlaybackOf("Saved at rest").ClipIndex, 0u);
}

TEST_F(SceneLoaderTest, ACommandThatIsPendingAtTheRevealOrComesAfterItHolds)
{
    ASSERT_TRUE(Show("Scenes/A.scene"));
    const GUID clip = PublishClip();
    constexpr float kSoughtSeconds = 0.5f;
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/B.scene",
                                             .OnInstantiated =
                                                 [&](SceneLoadInstantiated& instantiated)
                                             {
                                                 for (const char* name : {"Stopped", "Sought", "Stopped after"})
                                                     AddDancer(instantiated.World(), name, clip);
                                             }});
    const auto animator = [](std::string_view name) -> Components::Animator&
    {
        ECS::World& world = *EngineCore::GetInstance().GetPrimaryWorld();
        return *world.GetComponentForWrite<Components::Animator>(FindNamed(world, name));
    };
    // Ready and Revealed come in one frame, so no system takes these commands before the reveal.
    const EventSubscription readySub = load.Ready() += [&]
    {
        animator("Stopped").Stop();
        animator("Sought").Seek(kSoughtSeconds);
    };
    bool revealed = false;
    const EventSubscription sub = load.Revealed() += [&]
    {
        revealed = true;
        EXPECT_EQ(PlaybackOf("Stopped").ClipIndex, 0u);
        EXPECT_NE(PlaybackOf("Sought").ClipIndex, 0u);
        EXPECT_FLOAT_EQ(PlaybackOf("Sought").AnchorTime, kSoughtSeconds);
        EXPECT_NE(PlaybackOf("Stopped after").ClipIndex, 0u);
        animator("Stopped after").Stop();
    };
    ASSERT_TRUE(TickUntil([&] { return revealed; }));
    ASSERT_TRUE(TickUntil(
        [&]
        {
            return animator("Stopped").pendingCommand == Components::AnimatorPlaybackCommand::None &&
                   animator("Stopped after").pendingCommand == Components::AnimatorPlaybackCommand::None;
        }));
    EXPECT_EQ(PlaybackOf("Stopped").ClipIndex, 0u);
    EXPECT_EQ(PlaybackOf("Stopped after").ClipIndex, 0u);
    EXPECT_NE(PlaybackOf("Sought").ClipIndex, 0u) << "the start took the place of the Seek";
}

TEST_F(SceneLoaderTest, AnAdditiveLoadIsReadyToShowOnlyOnceTheTrackerIsReady)
{
    ASSERT_TRUE(Show("Scenes/A.scene"));
    Tracker::Category generation = LoadTracker().RegisterCategory({.Id = "test.generation", .Label = "Generating"});
    Tracker::WorkTicket step;
    std::optional<uint64_t> instantiatedFrame;
    std::optional<uint64_t> readyFrame;
    std::optional<uint64_t> revealedFrame;
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/Town.scene",
                                             .Mode = SceneLoadMode::Additive,
                                             .OnInstantiated = [&](SceneLoadInstantiated&)
                                             {
                                                 instantiatedFrame = m_Application->GetFrameCount();
                                                 step = generation.BeginWork(LoadTracker().Intern("generate"), 1.0);
                                             }});
    const EventSubscription readySub = load.Ready() += [&] { readyFrame = m_Application->GetFrameCount(); };
    const EventSubscription revealedSub = load.Revealed() += [&] { revealedFrame = m_Application->GetFrameCount(); };
    ASSERT_TRUE(TickUntil([&] { return instantiatedFrame.has_value(); }));
    for (int frame = 0; frame < 5; ++frame)
        m_Application->Tick();
    EXPECT_TRUE(Holds("Town gate")) << "the entities are in the world before the load is ready";
    EXPECT_FALSE(load.IsReadyToShow()) << "a ticket begun in OnInstantiated holds an additive load too";
    EXPECT_FALSE(readyFrame.has_value());
    EXPECT_FALSE(revealedFrame.has_value());

    step.Complete();
    ASSERT_TRUE(TickUntil([&] { return revealedFrame.has_value(); }));
    EXPECT_TRUE(load.IsReadyToShow());
    ASSERT_TRUE(readyFrame.has_value());
    EXPECT_EQ(*readyFrame, *revealedFrame) << "an AtReady load is revealed in the frame it is ready";
    EXPECT_GT(*readyFrame, *instantiatedFrame);
}

TEST_F(SceneLoaderTest, AdditiveLoadsWaitForTheLoadInProgressAndLoadInTheOrderOfTheCalls)
{
    ASSERT_TRUE(Show("Scenes/A.scene"));
    Tracker::Category generation = LoadTracker().RegisterCategory({.Id = "test.generation", .Label = "Generating"});
    Tracker::WorkTicket step;
    std::vector<std::string> ends;
    const LoadEnds single(ends, "B", Loader().Load({.Scene = "Scenes/B.scene",
                                                    .OnInstantiated = [&](SceneLoadInstantiated&)
                                                    { step = generation.BeginWork(LoadTracker().Intern("generate"), 1.0); }}));
    ASSERT_TRUE(TickUntil([] { return Holds("B"); }));
    const LoadEnds town(ends, "Town", Loader().Load({.Scene = "Scenes/Town.scene", .Mode = SceneLoadMode::Additive}));
    const LoadEnds other(ends, "C", Loader().Load({.Scene = "Scenes/C.scene", .Mode = SceneLoadMode::Additive}));
    for (int frame = 0; frame < 5; ++frame)
        m_Application->Tick();
    EXPECT_FALSE(Holds("Town gate")) << "one load runs at a time";
    EXPECT_EQ(ends, std::vector<std::string>{});

    step.Complete();
    ASSERT_TRUE(TickUntil([&] { return ends.size() == 3; }));
    EXPECT_EQ(ends, (std::vector<std::string>{"B revealed", "Town revealed", "C revealed"}));
    EXPECT_TRUE(Holds("B"));
    EXPECT_TRUE(Holds("Town gate"));
    EXPECT_TRUE(Holds("C"));
    EXPECT_FALSE(Loader().IsLoading());
}

// An additive load is for the scene that is in the world at the call. The start of a single load cancels those before
// it, and its clear those that were requested while it was read. The new scene gets those that were requested from its
// OnInstantiated on.
TEST_F(SceneLoaderTest, ASingleLoadCancelsEachAdditiveLoadThatWasRequestedBeforeItsClear)
{
    ASSERT_TRUE(Show("Scenes/A.scene"));
    std::vector<std::string> ends;
    std::vector<std::string> lines;
    std::optional<LoadEnds> partOfB;
    std::optional<LoadEnds> partAtReady;
    const LoadEnds town(ends, "Town", Loader().Load({.Scene = "Scenes/Town.scene", .Mode = SceneLoadMode::Additive}));
    m_Application->Tick();
    const LoadEnds waiting(ends, "C", Loader().Load({.Scene = "Scenes/C.scene", .Mode = SceneLoadMode::Additive}));
    m_Application->Tick();
    const SceneLoadRequest outpost{.Scene = "Scenes/Outpost.scene", .Mode = SceneLoadMode::Additive};
    const SceneLoadRequest cameras{.Scene = "Scenes/CamC.scene", .Mode = SceneLoadMode::Additive};
    SceneLoadOperation single = Loader().Load({.Scene = "Scenes/B.scene",
                                               .OnInstantiated = [&](SceneLoadInstantiated&)
                                               { partOfB.emplace(ends, "Outpost", Loader().Load(outpost)); },
                                               .Reveal = SceneRevealPolicy::WhenGameReleases});
    const LoadEnds singleEnds(ends, "B", single);
    const EventSubscription ready = single.Ready() += [&]
    {
        partAtReady.emplace(ends, "CamC", Loader().Load(cameras));
        single.Reveal();
    };
    const LoadEnds tooLate(ends, "D", Loader().Load({.Scene = "Scenes/D.scene", .Mode = SceneLoadMode::Additive}));
    {
        const TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        ASSERT_TRUE(TickUntil([&] { return !Loader().IsLoading(); }));
        Logger::Log::Flush();
    }
    EXPECT_EQ(ends, (std::vector<std::string>{"Town cancelled", "C cancelled", "D cancelled", "B revealed",
                                              "Outpost revealed", "CamC revealed"}));
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "'Scenes/D.scene' does not go into 'Scenes/B.scene'"), 1u);
    EXPECT_TRUE(Holds("B"));
    EXPECT_TRUE(Holds("Outpost camera"));
    EXPECT_TRUE(Holds("C camera"));
    EXPECT_FALSE(Holds("Town gate"));
    EXPECT_FALSE(Holds("C"));
    EXPECT_FALSE(Holds("D"));
}

TEST_F(SceneLoaderTest, AnAdditiveLoadRequestedBeforeTheFirstSceneIsNotAddedToIt)
{
    std::vector<std::string> ends;
    const LoadEnds single(ends, "B", Loader().Load({.Scene = "Scenes/B.scene"}));
    const LoadEnds town(ends, "Town", Loader().Load({.Scene = "Scenes/Town.scene", .Mode = SceneLoadMode::Additive}));
    ASSERT_TRUE(TickUntil([&] { return ends.size() == 2; }));
    EXPECT_EQ(ends, (std::vector<std::string>{"Town cancelled", "B revealed"}));
    EXPECT_FALSE(Holds("Town gate"));
}

// The scene that the additive load is for stays when a single load fails before its clear, and is gone when it fails
// after it.
TEST_F(SceneLoaderTest, AnAdditiveLoadStartsWhenTheSingleLoadBeforeItFailsWithoutAClear)
{
    ASSERT_TRUE(Show("Scenes/A.scene"));
    const auto refuse = [](SceneLoadInstantiated& loaded) { loaded.Fail("not this scene"); };
    const auto loadWithTown = [&](const char* scene)
    {
        std::vector<std::string> ends;
        const LoadEnds single(ends, "Single", Loader().Load({.Scene = scene, .OnInstantiated = refuse}));
        const LoadEnds town(ends, "Town",
                            Loader().Load({.Scene = "Scenes/Town.scene", .Mode = SceneLoadMode::Additive}));
        EXPECT_TRUE(TickUntil([&] { return !Loader().IsLoading(); }));
        return ends;
    };
    EXPECT_EQ(loadWithTown("Scenes/Missing.scene"), (std::vector<std::string>{"Single failed", "Town revealed"}));
    EXPECT_TRUE(Holds("A"));
    EXPECT_TRUE(Holds("Town gate"));
    EXPECT_EQ(loadWithTown("Scenes/B.scene"), (std::vector<std::string>{"Town cancelled", "Single failed"}));
    EXPECT_FALSE(Holds("Town gate"));
}

TEST_F(SceneLoaderTest, AFailedAdditiveLoadLetsTheNextOneStartAndItsBarCountsFromThere)
{
    ASSERT_TRUE(Show("Scenes/A.scene"));
    std::vector<std::string> ends;
    const LoadEnds missing(ends, "Missing",
                           Loader().Load({.Scene = "Scenes/Missing.scene", .Mode = SceneLoadMode::Additive}));
    SceneLoadOperation town = Loader().Load({.Scene = "Scenes/Town.scene", .Mode = SceneLoadMode::Additive});
    Tracker::Category generation = LoadTracker().RegisterCategory(
        {.Id = "test.generation", .Label = "Generating", .DefaultSecondsPerUnit = 4.0});
    const Tracker::WorkTicket longWork = generation.BeginWork(LoadTracker().Intern("generate"), 1.0);
    const Clock::time_point start = Clock::now();
    SceneLoaderTestAccess::Tick(Loader(), start); // submits the read
    SceneLoaderTestAccess::Current(Loader())->ReadTask.Wait();
    const Clock::time_point later = start + std::chrono::seconds(5);
    SceneLoaderTestAccess::Tick(Loader(), later);
    ASSERT_EQ(ends, std::vector<std::string>{"Missing failed"});
    SceneLoadTrackerTestAccess::Tick(LoadTracker(), later);
    SceneLoaderTestAccess::Tick(Loader(), later); // the town starts
    ASSERT_NE(SceneLoaderTestAccess::Current(Loader()), nullptr);
    ASSERT_GT(town.EstimatedSecondsRemaining(), 2.5);
    EXPECT_FALSE(town.IsProgressShown()) << "it waited for 5 s and has run for 0 s";
}

TEST_F(SceneLoaderTest, ASingleLoadCancelsAnAdditiveLoadAndClearsItsEntities)
{
    ASSERT_TRUE(Show("Scenes/A.scene"));
    Tracker::Category generation = LoadTracker().RegisterCategory({.Id = "test.generation", .Label = "Generating"});
    Tracker::WorkTicket step;
    bool instantiated = false;
    bool cancelled = false;
    bool loadingInCancelled = false;
    bool singleRevealed = false;
    SceneLoadOperation additive = Loader().Load({.Scene = "Scenes/Town.scene",
                                                 .Mode = SceneLoadMode::Additive,
                                                 .OnInstantiated = [&](SceneLoadInstantiated&)
                                                 {
                                                     instantiated = true;
                                                     step = generation.BeginWork(LoadTracker().Intern("generate"), 1.0);
                                                 }});
    const EventSubscription cancelledSub = additive.Cancelled() += [&]
    {
        cancelled = true;
        loadingInCancelled = Loader().IsLoading();
        step = {};
    };
    ASSERT_TRUE(TickUntil([&] { return instantiated; }));
    ASSERT_TRUE(Holds("A"));
    ASSERT_TRUE(Holds("Town gate"));

    SceneLoadOperation single = Loader().Load({.Scene = "Scenes/B.scene"});
    const EventSubscription singleSub = single.Revealed() += [&] { singleRevealed = true; };
    ASSERT_TRUE(TickUntil([&] { return singleRevealed; }));
    EXPECT_TRUE(cancelled);
    EXPECT_TRUE(loadingInCancelled) << "the single load is current when the additive one raises Cancelled";
    EXPECT_TRUE(Holds("B"));
    EXPECT_FALSE(Holds("A"));
    EXPECT_FALSE(Holds("Town gate")) << "the single load clears the entities that the additive load added";
}

// An entity of the next scene can have the handle of a planet of the last one. The planet's sculpt goes with its scene.
TEST_F(SceneLoaderTest, ASingleLoadDropsThePlanetSculptsAndAnAdditiveLoadKeepsThem)
{
    ASSERT_TRUE(Show("Scenes/A.scene"));
    TerrainECS::TerrainService* terrain = TerrainECS::TerrainService::TryGet();
    ASSERT_NE(terrain, nullptr);
    ECS::World& world = *EngineCore::GetInstance().GetPrimaryWorld();
    const ECS::EntityHandle planet = FindNamed(world, "A");
    terrain->ApplyPlanetSculptDab(planet, 1025u, TerrainECS::PlanetSculptDab({0.0f, 1.0f, 0.0f}, 0.05f, 2.0f));
    ASSERT_NE(terrain->FindPlanetPageOverlay(planet), nullptr);

    bool added = false;
    SceneLoadOperation additive = Loader().Load({.Scene = "Scenes/Town.scene", .Mode = SceneLoadMode::Additive});
    const EventSubscription addedSub = additive.Revealed() += [&] { added = true; };
    ASSERT_TRUE(TickUntil([&] { return added; }));
    EXPECT_NE(terrain->FindPlanetPageOverlay(planet), nullptr) << "the planet is still in the world";

    ASSERT_TRUE(Show("Scenes/B.scene"));
    EXPECT_EQ(FindNamed(world, "B"), planet) << "the clear gives the same handle again";
    EXPECT_EQ(terrain->FindPlanetPageOverlay(planet), nullptr) << "B shows the sculpt of the last scene";
}

TEST_F(SceneLoaderTest, AnAdditiveLoadLeavesTheResolveSliceAtItsDefault)
{
    using Engine::Renderer::RenderingLoop;
    RenderingLoop* loop = EngineCore::GetInstance().GetRenderingLoop();
    ASSERT_NE(loop, nullptr);
    ASSERT_TRUE(Show("Scenes/A.scene"));
    ASSERT_EQ(SceneLoaderTestAccess::ResolveSlice(*loop), RenderingLoop::kResolveFrameSlice);
    Tracker::Category generation = LoadTracker().RegisterCategory({.Id = "test.generation", .Label = "Generating"});
    Tracker::WorkTicket step;
    bool instantiated = false;
    bool revealed = false;
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/Town.scene",
                                             .Mode = SceneLoadMode::Additive,
                                             .OnInstantiated = [&](SceneLoadInstantiated&)
                                             {
                                                 instantiated = true;
                                                 step = generation.BeginWork(LoadTracker().Intern("generate"), 1.0);
                                             }});
    const EventSubscription sub = load.Revealed() += [&] { revealed = true; };
    ASSERT_TRUE(TickUntil([&] { return instantiated; }));
    m_Application->Tick();
    m_Application->Tick();
    EXPECT_TRUE(Loader().IsLoading());
    EXPECT_EQ(SceneLoaderTestAccess::ResolveSlice(*loop), RenderingLoop::kResolveFrameSlice)
        << "an additive load runs during play, so the frame keeps its default resolve slice";
    step.Complete();
    ASSERT_TRUE(TickUntil([&] { return revealed; }));
}

TEST_F(SceneLoaderTest, OnlyASingleLoadIsReplacingTheShownScene)
{
    ASSERT_TRUE(Show("Scenes/A.scene"));
    Tracker::Category generation = LoadTracker().RegisterCategory({.Id = "test.generation", .Label = "Generating"});
    for (const auto& [scene, mode] :
         {std::pair{"Scenes/Town.scene", SceneLoadMode::Additive}, std::pair{"Scenes/B.scene", SceneLoadMode::Single}})
    {
        const bool replaces = mode == SceneLoadMode::Single;
        Tracker::WorkTicket step;
        bool instantiated = false;
        bool revealed = false;
        SceneLoadOperation load = Loader().Load({.Scene = scene,
                                                 .Mode = mode,
                                                 .OnInstantiated = [&](SceneLoadInstantiated&)
                                                 {
                                                     instantiated = true;
                                                     step = generation.BeginWork(LoadTracker().Intern("generate"), 1.0);
                                                 }});
        const EventSubscription sub = load.Revealed() += [&] { revealed = true; };
        EXPECT_TRUE(Loader().IsLoading()) << scene << " is queued";
        EXPECT_EQ(Loader().IsReplacingScene(), replaces) << scene << " is queued: only a single load replaces the scene";
        ASSERT_TRUE(TickUntil([&] { return instantiated; }));
        EXPECT_TRUE(Loader().IsLoading()) << scene << " waits for its ticket";
        EXPECT_EQ(Loader().IsReplacingScene(), replaces)
            << scene << " waits for its ticket: only a single load replaces the scene";
        step.Complete();
        ASSERT_TRUE(TickUntil([&] { return revealed; }));
        EXPECT_FALSE(Loader().IsLoading());
        EXPECT_FALSE(Loader().IsReplacingScene());
    }
}

TEST_F(SceneLoaderTest, ADefaultConstructedOperationRaisesNothing)
{
    SceneLoadOperation none;
    int raised = 0;
    const EventSubscription revealedSub = none.Revealed() += [&] { ++raised; };
    const EventSubscription cancelledSub = none.Cancelled() += [&] { ++raised; };
    const EventSubscription failedSub = none.Failed() += [&](std::string_view) { ++raised; };
    ASSERT_TRUE(Show("Scenes/A.scene"));
    EXPECT_EQ(raised, 0);
}

TEST_F(SceneLoaderTest, APausingLoadPausesTheShownAndTheNewCamerasAndResumesThemBeforeReady)
{
    ASSERT_TRUE(Show("Scenes/CamA.scene"));
    ASSERT_EQ(CameraPaused("A camera"), false);
    std::optional<bool> newPausedAtInstantiated;
    std::optional<bool> newPausedAtReady;
    SceneLoadOperation load = Loader().Load(
        {.Scene = "Scenes/CamB.scene",
         .OnInstantiated = [&](SceneLoadInstantiated&) { newPausedAtInstantiated = CameraPaused("B camera"); },
         .PauseWorldDrawing = true});
    const EventSubscription readySub = load.Ready() += [&] { newPausedAtReady = CameraPaused("B camera"); };
    m_Application->Tick();
    EXPECT_EQ(CameraPaused("A camera"), true) << "the load pauses the shown world in its first frame";
    ASSERT_TRUE(TickUntil([&] { return newPausedAtReady.has_value(); }));
    EXPECT_EQ(newPausedAtInstantiated, true) << "OnInstantiated sees the new scene's cameras paused";
    EXPECT_EQ(newPausedAtReady, false) << "the world draws again before Ready";
}

TEST_F(SceneLoaderTest, TheEndOfAPausingLoadLeavesThePausedCamerasPaused)
{
    // A camera that the game paused and a camera that the scene saves paused stay paused.
    ASSERT_TRUE(Show("Scenes/CamA.scene"));
    bool shown = false;
    SceneLoadOperation added = Loader().Load({.Scene = "Scenes/CamB.scene", .Mode = SceneLoadMode::Additive});
    const EventSubscription addedSub = added.Revealed() += [&] { shown = true; };
    ASSERT_TRUE(TickUntil([&] { return shown; }));
    SetCameraPaused("A camera", true);

    bool ready = false;
    std::optional<bool> outpostPausedAtInstantiated;
    SceneLoadOperation load = Loader().Load(
        {.Scene = "Scenes/Outpost.scene",
         .Mode = SceneLoadMode::Additive,
         .OnInstantiated = [&](SceneLoadInstantiated&) { outpostPausedAtInstantiated = CameraPaused("Outpost camera"); },
         .PauseWorldDrawing = true});
    const EventSubscription readySub = load.Ready() += [&] { ready = true; };
    m_Application->Tick();
    EXPECT_EQ(CameraPaused("B camera"), true);
    ASSERT_TRUE(TickUntil([&] { return ready; }));
    EXPECT_EQ(outpostPausedAtInstantiated, true);
    EXPECT_EQ(CameraPaused("B camera"), false);
    EXPECT_EQ(CameraPaused("Outpost camera"), false);
    EXPECT_EQ(CameraPaused("A camera"), true) << "the game paused it before the load";
    EXPECT_EQ(CameraPaused("B map"), true) << "the scene saves it paused";
}

TEST_F(SceneLoaderTest, APausingLoadPausesACameraThatOnInstantiatedAddsAndResumesItBeforeReady)
{
    // Scenes/A.scene has no camera: the handler adds one, as the Player does for its startup scene.
    const auto addedCameraPaused = []
    {
        std::optional<bool> paused;
        EngineCore::GetInstance().GetPrimaryWorld()->Query<ECS::Read<Components::Camera>>().Each(
            [&paused](const Components::Camera& camera) { paused = camera.WorldDrawingPaused || WorldPaused(); });
        return paused;
    };
    bool instantiated = false;
    std::optional<bool> pausedAtReady;
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/A.scene",
                                             .OnInstantiated =
                                                 [this, &instantiated](SceneLoadInstantiated& loaded)
                                             {
                                                 m_Host->EnsureCamera(loaded.World());
                                                 instantiated = true;
                                             },
                                             .PauseWorldDrawing = true});
    const EventSubscription readySub =
        load.Ready() += [&pausedAtReady, &addedCameraPaused] { pausedAtReady = addedCameraPaused(); };
    ASSERT_TRUE(TickUntil([&instantiated] { return instantiated; }));
    EXPECT_EQ(addedCameraPaused(), true) << "the frame after the instantiate draws no world";
    ASSERT_TRUE(TickUntil([&pausedAtReady] { return pausedAtReady.has_value(); }));
    EXPECT_EQ(pausedAtReady, false) << "the world draws again before Ready";
}

TEST_F(SceneLoaderTest, APausingLoadPausesACameraThatAUserSystemCreatesInOnStartAndResumesItWithTheSceneCameras)
{
    // The first load of the session starts the user systems, after OnInstantiated.
    CameraCreatingUserSystem cameraSystem;
    const NativeScripting::ScopedUserSystem registration(cameraSystem, {.Name = "CameraCreatingUserSystem"});
    std::optional<bool> startedPausedAtReady;
    std::optional<bool> scenePausedAtReady;
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/CamA.scene", .PauseWorldDrawing = true});
    const EventSubscription readySub = load.Ready() += [&startedPausedAtReady, &scenePausedAtReady]
    {
        startedPausedAtReady = CameraPaused("Started camera");
        scenePausedAtReady = CameraPaused("A camera");
    };
    const bool started = TickUntil([&cameraSystem] { return cameraSystem.Started; });
    const std::optional<bool> startedPausedAfterStart = CameraPaused("Started camera");
    const bool ready = TickUntil([&startedPausedAtReady] { return startedPausedAtReady.has_value(); });
    ASSERT_TRUE(started);
    EXPECT_EQ(startedPausedAfterStart, true) << "the frame after the instantiate draws no world";
    ASSERT_TRUE(ready);
    EXPECT_EQ(startedPausedAtReady, false) << "the world draws again before Ready";
    EXPECT_EQ(scenePausedAtReady, false);
}

// An autosave of a scene that just came runs while the load still pauses the world. The pause belongs to the load, so the
// world draws when a later load opens the save.
TEST_F(SceneLoaderTest, ASaveDuringAPausingLoadDoesNotKeepThePauseOfTheLoad)
{
    bool saved = false;
    bool revealed = false;
    SceneLoadOperation load = Loader().Load(
        {.Scene = "Scenes/CamB.scene",
         .OnInstantiated =
             [&](SceneLoadInstantiated& loaded)
         {
             saved = static_cast<bool>(Scene::WriteSceneFile(loaded.World(), m_Root / "Assets/Scenes/Autosave.scene",
                                                             {.writeSimulationTick = true}));
         },
         .PauseWorldDrawing = true});
    const EventSubscription sub = load.Revealed() += [&] { revealed = true; };
    ASSERT_TRUE(TickUntil([&] { return revealed; }));
    ASSERT_TRUE(saved);

    ASSERT_TRUE(Show("Scenes/Autosave.scene"));
    EXPECT_EQ(CameraPaused("B camera"), false) << "the save kept the pause of the load";
    EXPECT_EQ(CameraPaused("B map"), true) << "the scene saves it paused";
}

// No AI tick ran yet in OnInstantiated, so a state-tree agent holds the path of the loaded save only.
TEST_F(SceneLoaderTest, ASaveInOnInstantiatedKeepsTheStateTreePathOfALoadedAgent)
{
    constexpr std::string_view kRunState = "AiStateTree.path = [(1, 7, 3, 0, 0, 0)]\n"
                                           "AiStateTree.result = \"running\"\n"
                                           "AiStateTree.lastStepTick = 4\n";
    WriteFile(m_Root / "Assets/Scenes/Guard.scene",
              ("[scene name=\"Guard\" version=1 simulation_tick=8]\n[entity id=\"guard\"]\n" +
               std::string(kRunState))
                  .c_str());
    const fs::path saved = m_Root / "Assets/Scenes/Autosave.scene";
    bool revealed = false;
    SceneLoadOperation load = Loader().Load(
        {.Scene = "Scenes/Guard.scene",
         .OnInstantiated = [&](SceneLoadInstantiated& loaded)
         { EXPECT_TRUE(Scene::WriteSceneFile(loaded.World(), saved, {.writeSimulationTick = true})); }});
    const EventSubscription sub = load.Revealed() += [&] { revealed = true; };
    ASSERT_TRUE(TickUntil([&] { return revealed; }));

    std::ifstream file(saved, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    EXPECT_NE(text.find(kRunState), std::string::npos) << text;
}

TEST_F(SceneLoaderTest, ThePageOfTheSaveFilesKeepsAPrefabThatTheGameSpawned)
{
    SpawnSaveAndLoadACrate(ShowACampWithACrate());
    EXPECT_TRUE(Holds("Spawner"));
}

// A player saves in an exported game: the prefab is in the packed file, and the shipped asset manifest names it.
TEST_F(SceneLoaderExportedGameTest, ThePageOfTheSaveFilesKeepsAPrefabThatTheGameSpawned)
{
    ASSERT_FALSE(fs::exists(EngineCore::GetInstance().GetResolvedAssetRoot() / "Prefabs/Crate.prefab"));
    ASSERT_TRUE(Show("Scenes/Camp.scene"));
    SpawnSaveAndLoadACrate(m_Crate);
    EXPECT_TRUE(Holds("Spawner"));
}

// The file is gone, first with the asset database still listing it, then without. Both saves name the prefab and the
// repair, and leave the file of the last good save as it is. On Windows and macOS the asset database keeps the name of a
// file in lower case.
TEST_F(SceneLoaderTest, ASaveWithAnInstanceOfADeletedPrefabNamesThePrefabAndKeepsTheLastSave)
{
    const GUID crate = ShowACampWithACrate();
    ECS::World& world = *EngineCore::GetInstance().GetPrimaryWorld();
    ASSERT_TRUE(Scene::SpawnPrefab(world, crate, Components::Transform{}, {}).IsValid());
    const fs::path file = m_Root / "Saves/Slot1.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(world, file, {.writeSimulationTick = true}));
    const std::string lastSave = ReadText(file);

    const fs::path prefab = EngineCore::GetInstance().GetResolvedAssetRoot() / "Prefabs/Crate.prefab";
    fs::remove(prefab);
    for (const bool listed : {true, false})
    {
        SCOPED_TRACE(listed ? "the asset database lists the prefab" : "the asset database does not list the prefab");
        if (!listed)
            ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().GetRegistry().TryUnregisterAssetByPath(prefab));
        const Scene::SceneIOResult saved = Scene::WriteSceneFile(world, file, {.writeSimulationTick = true});
        ASSERT_FALSE(saved);
        EXPECT_TRUE(ToLowerAscii(saved.Error->message)
                        .ends_with("': the project has no prefab 'prefabs/crate.prefab'. put the prefab back, or delete "
                                   "the instance, then save again."))
            << saved.Error->message;
        EXPECT_EQ(ReadText(file), lastSave);
    }
}

// The path is for the reader of the file and for an asset that gets another GUID. A read takes the GUID, also one
// without an asset database.
TEST_F(SceneLoaderTest, ASaveWritesThePathOfAnAssetBesideItsGuid)
{
    ASSERT_TRUE(Show("Scenes/A.scene"));
    const GUID oak = AddAsset("Materials/Oak.mat", R"({"schemaVersion":2,"surfaceShader":"Surfaces/standard_pbr.glsl"})");
    ECS::World& world = *EngineCore::GetInstance().GetPrimaryWorld();
    Components::MeshRenderer renderer{};
    renderer.materialAssetGuid.Set(oak);
    world.AddComponentImmediate(FindNamed(world, "A"), renderer);
    const fs::path file = m_Root / "Saves/Slot1.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(world, file, {.writeSimulationTick = true}));
    const std::string saved = ReadText(file);
    EXPECT_NE(saved.find("MeshRenderer.material = [path=\"Materials/Oak.mat\" guid=\"" + oak.ToString() + "\"]\n"),
              std::string::npos)
        << saved;

    ECS::World loaded;
    ASSERT_TRUE(Scene::ReadSceneInto(loaded, file));
    const auto* read = loaded.GetComponent<Components::MeshRenderer>(FindNamed(loaded, "A"));
    ASSERT_NE(read, nullptr);
    EXPECT_EQ(read->materialAssetGuid.ToGuid(), oak);
}

TEST_F(SceneLoaderTest, ACameraThatOnInstantiatedCopiesDrawsAfterAPausingLoad)
{
    bool revealed = false;
    SceneLoadOperation load = Loader().Load(
        {.Scene = "Scenes/CamB.scene",
         .OnInstantiated =
             [](SceneLoadInstantiated& loaded)
         {
             ECS::World& world = loaded.World();
             const Components::Camera copy = *world.GetComponent<Components::Camera>(FindNamed(world, "B camera"));
             world.Create(copy, Components::Transform{}, Components::MakeName("Copied camera"));
         },
         .PauseWorldDrawing = true});
    const EventSubscription sub = load.Revealed() += [&] { revealed = true; };
    ASSERT_TRUE(TickUntil([&] { return revealed; }));
    EXPECT_EQ(CameraPaused("Copied camera"), false) << "the copy kept the pause of the load";
}

TEST_F(SceneLoaderTest, ACameraThatTheGamePausesDuringAPausingLoadStaysPaused)
{
    bool revealed = false;
    SceneLoadOperation load =
        Loader().Load({.Scene = "Scenes/CamB.scene",
                       .OnInstantiated = [](SceneLoadInstantiated&) { SetCameraPaused("B camera", true); },
                       .PauseWorldDrawing = true});
    const EventSubscription sub = load.Revealed() += [&] { revealed = true; };
    ASSERT_TRUE(TickUntil([&] { return revealed; }));
    EXPECT_EQ(CameraPaused("B camera"), true) << "the load resumed a pause that the game set";
}

TEST_F(SceneLoaderTest, AfterTheResumeAChainThatAsksTwoFramesLateHoldsReadyAndTheReveal)
{
    Tracker::Category builds = LoadTracker().RegisterCategory({.Id = "test.builds", .Label = "Building"});
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/CamB.scene", .PauseWorldDrawing = true});
    std::optional<uint64_t> readyFrame;
    std::optional<uint64_t> revealedFrame;
    const EventSubscription readySub = load.Ready() += [&] { readyFrame = m_Application->GetFrameCount(); };
    const EventSubscription revealedSub = load.Revealed() += [&] { revealedFrame = m_Application->GetFrameCount(); };
    ASSERT_TRUE(TickUntil([&] { return CameraPaused("B camera") == false; }));
    ASSERT_FALSE(readyFrame.has_value()) << "the frame of the resume is not ready";

    // From the resume to Ready: the bar does not go down and stays under 1, the estimate does not
    // go up, and the operation is ready only once Ready is raised.
    float lastProgress = load.Progress();
    double lastEstimate = load.EstimatedSecondsRemaining();
    const auto frame = [&]
    {
        m_Application->Tick();
        EXPECT_GE(load.Progress(), lastProgress);
        EXPECT_LE(load.EstimatedSecondsRemaining(), lastEstimate);
        EXPECT_EQ(load.IsReadyToShow(), readyFrame.has_value());
        EXPECT_EQ(load.Progress() == 1.0f, readyFrame.has_value());
        lastProgress = load.Progress();
        lastEstimate = load.EstimatedSecondsRemaining();
    };
    // The first live frame asks for a pipeline, and the chain asks for the next one two frames after
    // the first is built.
    Tracker::WorkTicket first = builds.BeginWork(LoadTracker().Intern("first"), 1.0);
    frame();
    first.Complete();
    frame();
    frame();
    Tracker::WorkTicket second = builds.BeginWork(LoadTracker().Intern("second"), 1.0);
    frame();
    EXPECT_FALSE(readyFrame.has_value()) << "two ready frames between the builds do not make the load ready";
    EXPECT_FALSE(revealedFrame.has_value());

    second.Complete();
    int framesAfterBuild = 0;
    for (; framesAfterBuild < SceneLoader::kReadyFramesAfterResume + 2 && !readyFrame; ++framesAfterBuild)
        frame();
    ASSERT_TRUE(readyFrame.has_value());
    EXPECT_EQ(framesAfterBuild, SceneLoader::kReadyFramesAfterResume) << "Ready comes with the last of the ready frames";
    EXPECT_EQ(revealedFrame, readyFrame) << "SceneRevealPolicy::AtReady reveals in the frame of Ready";
}

TEST_F(SceneLoaderTest, ANewerPausingLoadTakesOverThePauseFromALoadThatResumed)
{
    bool olderReady = false;
    bool olderCancelled = false;
    SceneLoadOperation older = Loader().Load({.Scene = "Scenes/CamB.scene", .PauseWorldDrawing = true});
    const EventSubscription olderReadySub = older.Ready() += [&] { olderReady = true; };
    const EventSubscription olderCancelledSub = older.Cancelled() += [&] { olderCancelled = true; };
    ASSERT_TRUE(TickUntil([&] { return CameraPaused("B camera") == false; }));

    std::optional<bool> newPausedAtReady;
    SceneLoadOperation newer = Loader().Load({.Scene = "Scenes/CamC.scene", .PauseWorldDrawing = true});
    const EventSubscription newerReadySub = newer.Ready() += [&] { newPausedAtReady = CameraPaused("C camera"); };
    ASSERT_TRUE(WorldHidden()) << "the older load resumed the world hidden";
    m_Application->Tick();
    EXPECT_TRUE(olderCancelled);
    EXPECT_EQ(CameraPaused("B camera"), true) << "the newer load pauses the world that the older load resumed";
    EXPECT_FALSE(WorldHidden()) << "in the same tick, so no frame shows the world between the loads";
    ASSERT_TRUE(TickUntil([&] { return newPausedAtReady.has_value(); }));
    EXPECT_FALSE(olderReady);
    EXPECT_EQ(newPausedAtReady, false) << "the newer load resumes the world";
}

TEST_F(SceneLoaderTest, AFailedPausingLoadResumesTheCamerasThatItPausedBeforeItRaisesFailed)
{
    // The Failed handler sees the world draw, so a game can pause it again behind its error screen.
    ASSERT_TRUE(Show("Scenes/CamA.scene"));
    std::optional<bool> pausedAtReadFailed;
    SceneLoadOperation missing = Loader().Load({.Scene = "Scenes/Missing.scene", .PauseWorldDrawing = true});
    const EventSubscription missingSub =
        missing.Failed() += [&](std::string_view) { pausedAtReadFailed = CameraPaused("A camera"); };
    m_Application->Tick();
    ASSERT_EQ(CameraPaused("A camera"), true);
    ASSERT_TRUE(TickUntil([&] { return pausedAtReadFailed.has_value(); }));
    EXPECT_EQ(pausedAtReadFailed, false) << "a read that fails resumes the shown scene";

    std::optional<bool> pausedAtRefused;
    SceneLoadOperation load = Loader().Load(
        {.Scene = "Scenes/CamB.scene",
         .OnInstantiated = [](SceneLoadInstantiated& instantiated) { instantiated.Fail("the game refuses it"); },
         .PauseWorldDrawing = true});
    const EventSubscription refusedSub =
        load.Failed() += [&](std::string_view) { pausedAtRefused = CameraPaused("B camera"); };
    ASSERT_TRUE(TickUntil([&] { return pausedAtRefused.has_value(); }));
    EXPECT_EQ(pausedAtRefused, false) << "a refused scene draws again";
    EXPECT_EQ(CameraPaused("B map"), true) << "the scene saves it paused";
}

TEST_F(SceneLoaderTest, ANewerPausingLoadTakesOverThePausesOfTheLoadThatItReplaces)
{
    ASSERT_TRUE(Show("Scenes/CamA.scene"));
    bool olderCancelled = false;
    SceneLoadOperation older = Loader().Load({.Scene = "Scenes/CamB.scene", .PauseWorldDrawing = true});
    const EventSubscription olderSub = older.Cancelled() += [&] { olderCancelled = true; };
    m_Application->Tick();
    ASSERT_EQ(CameraPaused("A camera"), true);

    bool drew = false;
    std::optional<bool> pausedAtFailed;
    SceneLoadOperation newer = Loader().Load({.Scene = "Scenes/Missing.scene", .PauseWorldDrawing = true});
    const EventSubscription newerSub =
        newer.Failed() += [&](std::string_view) { pausedAtFailed = CameraPaused("A camera"); };
    ASSERT_TRUE(TickUntil(
        [&]
        {
            drew = drew || (!pausedAtFailed && CameraPaused("A camera") == false);
            return pausedAtFailed.has_value();
        }));
    EXPECT_TRUE(olderCancelled);
    EXPECT_FALSE(drew) << "no frame draws the world between the two loads";
    EXPECT_EQ(pausedAtFailed, false) << "the newer load resumes the world when it fails";
}

TEST_F(SceneLoaderTest, ANewerLoadWithoutTheSwitchResumesThePausesOfTheLoadThatItReplaces)
{
    ASSERT_TRUE(Show("Scenes/CamA.scene"));
    bool olderCancelled = false;
    SceneLoadOperation older = Loader().Load({.Scene = "Scenes/CamB.scene", .PauseWorldDrawing = true});
    const EventSubscription olderSub = older.Cancelled() += [&] { olderCancelled = true; };
    m_Application->Tick();
    ASSERT_EQ(CameraPaused("A camera"), true);

    bool newerFailed = false;
    SceneLoadOperation newer = Loader().Load({.Scene = "Scenes/Missing.scene"});
    const EventSubscription newerSub = newer.Failed() += [&](std::string_view) { newerFailed = true; };
    m_Application->Tick();
    EXPECT_TRUE(olderCancelled);
    EXPECT_EQ(CameraPaused("A camera"), false) << "the newer load resumes the world in the frame that it starts";
    ASSERT_TRUE(TickUntil([&] { return newerFailed; }));
    EXPECT_EQ(CameraPaused("A camera"), false);
}

TEST_F(SceneLoaderTest, WithoutPauseWorldDrawingALoadLeavesTheCamerasAndIsReadyAtTheFirstReadyFrame)
{
    ASSERT_TRUE(Show("Scenes/CamA.scene"));
    std::optional<uint64_t> instantiatedFrame;
    std::optional<uint64_t> readyFrame;
    SceneLoadOperation load = Loader().Load(
        {.Scene = "Scenes/CamC.scene",
         .OnInstantiated = [&](SceneLoadInstantiated&) { instantiatedFrame = m_Application->GetFrameCount(); }});
    const EventSubscription readySub = load.Ready() += [&] { readyFrame = m_Application->GetFrameCount(); };
    bool paused = false;
    ASSERT_TRUE(TickUntil(
        [&]
        {
            paused = paused || CameraPaused("A camera") == true || CameraPaused("C camera") == true;
            return readyFrame.has_value();
        }));
    EXPECT_FALSE(paused);
    ASSERT_TRUE(instantiatedFrame.has_value());
    EXPECT_EQ(*readyFrame, *instantiatedFrame + 1) << "Ready comes with the first snapshot after the instantiate";
}

// From Load to Revealed no frame shows the world, also while late work of a live frame holds the load
// after the resume: the live frames draw the world hidden. The Revealed handlers see it shown.
TEST_F(SceneLoaderTest, APausingLoadShowsNoFrameOfTheWorldUntilItIsRevealed)
{
    Tracker::Category builds = LoadTracker().RegisterCategory({.Id = "test.builds", .Label = "Building"});
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/CamB.scene", .PauseWorldDrawing = true});
    bool revealed = false;
    std::optional<bool> shownAtRevealed;
    const EventSubscription revealedSub = load.Revealed() += [&]
    {
        revealed = true;
        shownAtRevealed = WorldShown("B camera");
    };
    int shownFrames = 0;
    ASSERT_TRUE(TickUntil(
        [&]
        {
            CountFrameShownBeforeRevealed(shownFrames, revealed, "B camera");
            return CameraPaused("B camera") == false;
        }));
    Tracker::WorkTicket late = builds.BeginWork(LoadTracker().Intern("late"), 1.0);
    for (int frame = 0; frame < SceneLoader::kReadyFramesAfterResume + 1; ++frame)
    {
        m_Application->Tick();
        CountFrameShownBeforeRevealed(shownFrames, revealed, "B camera");
    }
    ASSERT_FALSE(revealed) << "the late work holds the load";
    late.Complete();
    ASSERT_TRUE(TickUntil(
        [&]
        {
            CountFrameShownBeforeRevealed(shownFrames, revealed, "B camera");
            return revealed;
        }));
    EXPECT_EQ(shownFrames, 0) << "frames from Load that showed the world before Revealed";
    EXPECT_EQ(shownAtRevealed, true) << "Reveal shows the world before the Revealed handlers run";
}

// A load with no late work is revealed kReadyFramesAfterResume frames after the resume, as a load
// whose world is not hidden, and the fail-safe stays silent.
TEST_F(SceneLoaderTest, APausingLoadWithNoLateWorkIsRevealedAfterTheReadyFramesAndLogsNoError)
{
    std::vector<std::string> errors;
    const TestLog::ScopedEngineLogCapture capture(&errors, Logger::LogLevel::Error);
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/CamB.scene", .PauseWorldDrawing = true});
    bool revealed = false;
    const EventSubscription revealedSub = load.Revealed() += [&] { revealed = true; };
    ASSERT_TRUE(TickUntil([&] { return CameraPaused("B camera") == false; }));
    EXPECT_TRUE(WorldHidden()) << "the live frames draw the world hidden";
    int framesAfterResume = 0;
    for (; framesAfterResume < SceneLoader::kReadyFramesAfterResume + 2 && !revealed; ++framesAfterResume)
        m_Application->Tick();
    EXPECT_TRUE(revealed);
    EXPECT_EQ(framesAfterResume, SceneLoader::kReadyFramesAfterResume);
    EXPECT_FALSE(WorldHidden());
    Logger::Log::Flush();
    EXPECT_EQ(LinesWith(errors, "shows the world"), 0u);
}

TEST_F(SceneLoaderTest, ANewerLoadWithoutTheSwitchShowsTheWorldThatALoadHid)
{
    SceneLoadOperation older = Loader().Load({.Scene = "Scenes/CamB.scene", .PauseWorldDrawing = true});
    ASSERT_TRUE(TickUntil([&] { return CameraPaused("B camera") == false; }));
    ASSERT_TRUE(WorldHidden());

    SceneLoadOperation newer = Loader().Load({.Scene = "Scenes/Missing.scene"});
    m_Application->Tick();
    EXPECT_TRUE(WorldShown("B camera")) << "the newer load shows the world in the frame that it starts";
}

TEST_F(SceneLoaderTest, ShutdownShowsTheWorldThatALoadHid)
{
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/CamB.scene", .PauseWorldDrawing = true});
    ASSERT_TRUE(TickUntil([&] { return CameraPaused("B camera") == false; }));
    ASSERT_TRUE(WorldHidden());
    SceneLoaderTestAccess::Shutdown(Loader());
    EXPECT_TRUE(WorldShown("B camera"));
}

// CancelAll() before the resume, while the load pauses the world's drawing: the Cancelled handlers
// see the world draw again.
TEST_F(SceneLoaderTest, CancelAllBeforeTheResumeResumesTheWorldThatTheLoadPaused)
{
    ASSERT_TRUE(Show("Scenes/CamA.scene"));
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/CamB.scene", .PauseWorldDrawing = true});
    std::optional<bool> pausedAtCancelled;
    const EventSubscription cancelledSub = load.Cancelled() += [&] { pausedAtCancelled = CameraPaused("A camera"); };
    m_Application->Tick();
    ASSERT_EQ(CameraPaused("A camera"), true) << "the load pauses the shown world";
    ASSERT_FALSE(WorldHidden());
    ASSERT_TRUE(Loader().IsLoading());

    Loader().CancelAll();
    EXPECT_EQ(pausedAtCancelled, false) << "the cancel resumes the world before Cancelled";
    EXPECT_EQ(CameraPaused("A camera"), false);
    EXPECT_FALSE(Loader().IsLoading());
}

// Block case of the fail-safe: a gate that starts to wait after the resume and reports the same wait
// each frame. After kMaxSecondsWithoutProgressAfterResume the load shows the world, and one Error names the
// gate's reason and tells the fix.
TEST_F(SceneLoaderTest, AGateThatNeverClearsAfterTheResumeShowsTheWorldAtTheCapWithOneError)
{
    bool waiting = false;
    Tracker::Category builds = LoadTracker().RegisterCategory({.Id = "test.builds", .Label = "Building"});
    const Tracker::Gate gate = builds.RegisterGate(
        [&waiting]
        {
            if (!waiting)
                return Tracker::GateReport{};
            return Tracker::GateReport{
                .State = Tracker::GateState::Waiting, .Reason = "the test pipeline never builds", .Pending = 1};
        });
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/CamB.scene", .PauseWorldDrawing = true});
    bool revealed = false;
    const EventSubscription revealedSub = load.Revealed() += [&] { revealed = true; };
    ASSERT_TRUE(TickUntil([&] { return CameraPaused("B camera") == false; }));
    waiting = true;
    m_Application->Tick();
    m_Application->Tick();
    ASSERT_FALSE(revealed);
    ASSERT_TRUE(WorldHidden());

    std::vector<std::string> errors;
    {
        const TestLog::ScopedEngineLogCapture capture(&errors, Logger::LogLevel::Error);
        const auto afterCap = std::chrono::duration_cast<Clock::duration>(
            std::chrono::duration<double>(SceneLoader::kMaxSecondsWithoutProgressAfterResume + 1.0));
        SceneLoaderTestAccess::Tick(Loader(), Clock::now() + afterCap);
    }
    EXPECT_TRUE(revealed);
    EXPECT_TRUE(WorldShown("B camera"));
    ASSERT_EQ(LinesWith(errors, "shows the world"), 1u);
    EXPECT_EQ(LinesWith(errors, "the test pipeline never builds"), 1u) << "the Error names what holds the load";
    EXPECT_EQ(LinesWith(errors, "must complete or fail its tickets"), 1u) << "the Error tells the fix";
}

// A gate that clears for one frame and waits again is no progress: the tracker is ready only every other
// frame, so the load never counts its ready frames, and it shows the world at the limit with one Error.
TEST_F(SceneLoaderTest, AGateThatWaitsAgainEachOtherFrameShowsTheWorldAtTheLimit)
{
    bool waiting = false;
    Tracker::Category builds = LoadTracker().RegisterCategory({.Id = "test.builds", .Label = "Building"});
    const Tracker::Gate gate = builds.RegisterGate(
        [&waiting]
        {
            if (!waiting)
                return Tracker::GateReport{};
            return Tracker::GateReport{
                .State = Tracker::GateState::Waiting, .Reason = "the test feature asks again", .Pending = 1};
        });
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/CamB.scene", .PauseWorldDrawing = true});
    bool revealed = false;
    const EventSubscription revealedSub = load.Revealed() += [&] { revealed = true; };
    ASSERT_TRUE(TickUntil([&] { return CameraPaused("B camera") == false; }));

    std::vector<std::string> errors;
    const TestLog::ScopedEngineLogCapture capture(&errors, Logger::LogLevel::Error);
    const auto second = std::chrono::duration_cast<Clock::duration>(std::chrono::seconds(1));
    const int limitSeconds = static_cast<int>(SceneLoader::kMaxSecondsWithoutProgressAfterResume);
    Clock::time_point now = Clock::now();
    for (int tick = 0; tick <= limitSeconds + 1 && !revealed; ++tick)
    {
        now += second;
        waiting = tick % 2 == 0;
        SceneLoadTrackerTestAccess::Tick(LoadTracker(), now);
        SceneLoaderTestAccess::Tick(Loader(), now);
        if (tick < limitSeconds - 1)
            ASSERT_FALSE(revealed) << "the world showed " << tick + 1 << " s after the resume";
    }
    EXPECT_TRUE(revealed);
    Logger::Log::Flush();
    ASSERT_EQ(LinesWith(errors, "shows the world"), 1u);
    EXPECT_EQ(LinesWith(errors, "the test feature asks again"), 1u) << "the Error names what holds the load";
}

// Builds that keep finishing after the resume keep the world hidden past
// kMaxSecondsWithoutProgressAfterResume: the limit counts only the time in which no held work moves. When
// the last build stops moving, the load shows the world one limit later, with one Error that names it.
TEST_F(SceneLoaderTest, BuildsThatKeepFinishingAfterTheResumeKeepTheWorldHiddenPastTheLimit)
{
    Tracker::Category builds = LoadTracker().RegisterCategory(
        {.Id = "test.builds", .Label = "Building", .Unit = Tracker::CostUnit::Pipelines});
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/CamB.scene", .PauseWorldDrawing = true});
    bool revealed = false;
    const EventSubscription revealedSub = load.Revealed() += [&] { revealed = true; };
    ASSERT_TRUE(TickUntil([&] { return CameraPaused("B camera") == false; }));
    constexpr int kFinishingBuilds = 3;
    const StringId name = LoadTracker().Intern("test pipeline build");
    std::vector<Tracker::WorkTicket> tickets;
    for (int index = 0; index <= kFinishingBuilds; ++index)
        tickets.push_back(builds.BeginWork(name, 1.0));
    m_Application->Tick();
    ASSERT_FALSE(revealed);
    EXPECT_EQ(LoadTracker().GetStatus().PipelinesToBuild, static_cast<uint32_t>(kFinishingBuilds + 1));

    // A build ends each 0.6 limits: the last of them ends 1.8 limits after the resume.
    const auto step = std::chrono::duration_cast<Clock::duration>(
        std::chrono::duration<double>(0.6 * SceneLoader::kMaxSecondsWithoutProgressAfterResume));
    std::vector<std::string> errors;
    const TestLog::ScopedEngineLogCapture capture(&errors, Logger::LogLevel::Error);
    Clock::time_point now = Clock::now();
    const auto tickAt = [&now](Clock::time_point at)
    {
        now = at;
        SceneLoadTrackerTestAccess::Tick(LoadTracker(), now);
        SceneLoaderTestAccess::Tick(Loader(), now);
    };
    for (int index = 0; index < kFinishingBuilds; ++index)
    {
        tickets[index].Complete();
        tickAt(now + step);
        ASSERT_FALSE(revealed) << "the world showed while build " << index << " finished";
    }
    EXPECT_TRUE(WorldHidden());
    Logger::Log::Flush();
    EXPECT_EQ(LinesWith(errors, "shows the world"), 0u);
    EXPECT_EQ(LoadTracker().GetStatus().PipelinesToBuild, 1u);

    tickAt(now + step);
    EXPECT_FALSE(revealed) << "the last build is still in its limit";
    tickAt(now + step);
    EXPECT_TRUE(revealed);
    Logger::Log::Flush();
    const auto shows = std::ranges::find_if(
        errors, [](const std::string& line) { return line.find("shows the world") != std::string::npos; });
    ASSERT_NE(shows, errors.end());
    EXPECT_EQ(LinesWith(errors, "shows the world"), 1u);
    EXPECT_NE(shows->find("test.builds: 1 queued"), std::string::npos)
        << "the Error names the work that did not move: " << *shows;
}

// A chain of held work that moves and never ends: a Frame ticket is always open, and every half limit one
// ends and the next begins. The moves keep the no-progress limit from passing, so the load shows the world at
// kMaxSecondsHiddenAfterResume, with one Error that names that limit and the work that holds the load.
TEST_F(SceneLoaderTest, AChainOfWorkThatNeverEndsShowsTheWorldAtTheOuterBoundWithOneError)
{
    Tracker::Category builds = LoadTracker().RegisterCategory({.Id = "test.builds", .Label = "Building"});
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/CamB.scene", .PauseWorldDrawing = true});
    bool revealed = false;
    const EventSubscription revealedSub = load.Revealed() += [&] { revealed = true; };
    ASSERT_TRUE(TickUntil([&] { return CameraPaused("B camera") == false; }));
    const StringId name = LoadTracker().Intern("test rolling build");
    Tracker::WorkTicket open = builds.BeginWork(name, 1.0);
    m_Application->Tick();
    ASSERT_FALSE(revealed);

    const double stepSeconds = 0.5 * SceneLoader::kMaxSecondsWithoutProgressAfterResume;
    const auto step = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(stepSeconds));
    const int stepsToBound = static_cast<int>(SceneLoader::kMaxSecondsHiddenAfterResume / stepSeconds);
    std::vector<std::string> errors;
    const TestLog::ScopedEngineLogCapture capture(&errors, Logger::LogLevel::Error);
    Clock::time_point now = Clock::now();
    for (int index = 1; index < stepsToBound; ++index)
    {
        open.Complete();
        open = builds.BeginWork(name, 1.0);
        now += step;
        SceneLoadTrackerTestAccess::Tick(LoadTracker(), now);
        SceneLoaderTestAccess::Tick(Loader(), now);
        ASSERT_FALSE(revealed) << "the world showed " << index * stepSeconds << " s after the resume";
    }
    EXPECT_TRUE(WorldHidden());

    open.Complete();
    open = builds.BeginWork(name, 1.0);
    now += step;
    SceneLoadTrackerTestAccess::Tick(LoadTracker(), now);
    SceneLoaderTestAccess::Tick(Loader(), now);
    EXPECT_TRUE(revealed) << "the world stayed hidden past the outer bound";
    EXPECT_TRUE(WorldShown("B camera"));
    Logger::Log::Flush();
    ASSERT_EQ(LinesWith(errors, "shows the world"), 1u);
    EXPECT_EQ(LinesWith(errors, "the longest a load hides it"), 1u) << "the Error names the limit that passed";
    EXPECT_EQ(LinesWith(errors, "test.builds"), 1u) << "the Error names what holds the load";
}

#if GTEST_HAS_DEATH_TEST
// CancelAll() from the Ready handler of a load that reveals at ready: the load raises Cancelled and
// never Revealed. A child process runs it, so a crash in the loader fails this test and the suite
// goes on. The child's exit code: 1 no Cancelled, 2 Revealed, 3 still loading.
TEST_F(SceneLoaderTest, CancelAllFromTheReadyHandlerEndsTheLoadBeforeItsReveal)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            TestUtils::SuppressCrtDialogsInDeathTestChild();
            bool cancelled = false;
            bool revealed = false;
            SceneLoadOperation load = Loader().Load({.Scene = "Scenes/A.scene"});
            const EventSubscription readySub = load.Ready() += [] { Loader().CancelAll(); };
            const EventSubscription cancelledSub = load.Cancelled() += [&cancelled] { cancelled = true; };
            const EventSubscription revealedSub = load.Revealed() += [&revealed] { revealed = true; };
            const bool ended = TickUntil([&cancelled] { return cancelled; });
            m_Application->Tick();
            // The engine is still up: _Exit runs no static destructor.
            std::_Exit(!ended ? 1 : revealed ? 2 : Loader().IsLoading() ? 3 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}
#endif

// CancelAll() from OnInstantiated of a load that pauses the world's drawing: the loader takes none of
// the load's later steps, so the new scene's cameras draw, no user system starts and no load is left.
TEST_F(SceneLoaderTest, CancelAllFromOnInstantiatedLeavesTheNewSceneCamerasDrawing)
{
    CountingUserSystem counter;
    const NativeScripting::ScopedUserSystem registration(counter, {.Name = "CountingUserSystem"});
    bool cancelled = false;
    bool ready = false;
    SceneLoadOperation load =
        Loader().Load({.Scene = "Scenes/CamB.scene",
                       .OnInstantiated = [](SceneLoadInstantiated&) { Loader().CancelAll(); },
                       .PauseWorldDrawing = true});
    const EventSubscription cancelledSub = load.Cancelled() += [&cancelled] { cancelled = true; };
    const EventSubscription readySub = load.Ready() += [&ready] { ready = true; };
    const bool ended = TickUntil([&cancelled] { return cancelled; });
    for (int frame = 0; frame < 10; ++frame)
        m_Application->Tick();
    ASSERT_TRUE(ended);
    EXPECT_EQ(CameraPaused("B camera"), false) << "no load is left to end the pause";
    EXPECT_FALSE(Loader().IsLoading());
    EXPECT_FALSE(ready);
    EXPECT_EQ(counter.Starts, 0) << "a cancelled load starts no user system";
}

// CancelAll() from a user system's OnStart, which the first load of the session calls after
// OnInstantiated: the loader takes none of the load's later steps, so the cameras draw.
TEST_F(SceneLoaderTest, CancelAllFromAUserSystemsOnStartLeavesTheNewSceneCamerasDrawing)
{
    CancellingUserSystem cancellingSystem;
    const NativeScripting::ScopedUserSystem registration(cancellingSystem, {.Name = "CancellingUserSystem"});
    bool cancelled = false;
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/CamB.scene", .PauseWorldDrawing = true});
    const EventSubscription cancelledSub = load.Cancelled() += [&cancelled] { cancelled = true; };
    const bool ended = TickUntil([&cancelled] { return cancelled; });
    for (int frame = 0; frame < 10; ++frame)
        m_Application->Tick();
    const std::optional<bool> pausedAfter = CameraPaused("B camera");
    const bool loading = Loader().IsLoading();
    ASSERT_TRUE(ended);
    EXPECT_EQ(pausedAfter, false) << "no load is left to end the pause";
    EXPECT_FALSE(loading);
}

#if GTEST_HAS_DEATH_TEST
namespace
{
// A component of the shown scene whose remove hook cancels the loads, as a game's hook can.
struct CancelOnRemove
{
    int Unused = 0;
};

// What the hooks below saw. Each death test's child process starts with them clear.
int g_HookCalls = 0;
bool g_LoadingInEveryHook = true;

void CancelAllFromAHook()
{
    ++g_HookCalls;
    g_LoadingInEveryHook = g_LoadingInEveryHook && EngineCore::GetInstance().GetSceneLoader().IsLoading();
    EngineCore::GetInstance().GetSceneLoader().CancelAll();
}

void CancelAllOnRemove(CancelOnRemove&)
{
    CancelAllFromAHook();
}

void CancelAllOnAdd(Components::Name&)
{
    CancelAllFromAHook();
}

// The loads that the hooks below ask for, and the events that they raise.
SceneLoadOperation g_BeforeCall;
SceneLoadOperation g_AfterCall;
EventSubscription g_BeforeCallCancelledSub;
EventSubscription g_AfterCallCancelledSub;
EventSubscription g_AfterCallRevealedSub;
int g_BeforeCallCancelled = 0;
int g_AfterCallCancelled = 0;
bool g_AfterCallRevealed = false;

void QueueCountedLoad(SceneLoadOperation& load, EventSubscription& cancelledSub, int& cancelled)
{
    load = EngineCore::GetInstance().GetSceneLoader().Load({.Scene = "Scenes/D.scene"});
    cancelledSub = load.Cancelled() += [&cancelled] { ++cancelled; };
}

// The first call queues a load and then cancels. The second call cancels and then asks for a load. Later
// calls only count.
void CancelAllBetweenTwoLoadsOnAdd(Components::Name&)
{
    ++g_HookCalls;
    SceneLoader& loader = EngineCore::GetInstance().GetSceneLoader();
    if (g_HookCalls == 1)
    {
        QueueCountedLoad(g_BeforeCall, g_BeforeCallCancelledSub, g_BeforeCallCancelled);
        loader.CancelAll();
    }
    else if (g_HookCalls == 2)
    {
        loader.CancelAll();
        QueueCountedLoad(g_AfterCall, g_AfterCallCancelledSub, g_AfterCallCancelled);
        g_AfterCallRevealedSub = g_AfterCall.Revealed() += [] { g_AfterCallRevealed = true; };
    }
}

std::optional<SceneLoadOperation> g_RequestedByHook;

void RequestTheTownOnAdd(Components::Name&)
{
    if (!g_RequestedByHook)
        g_RequestedByHook = EngineCore::GetInstance().GetSceneLoader().Load(
            {.Scene = "Scenes/Town.scene", .Mode = SceneLoadMode::Additive});
}

struct HookThrew
{
};

// The first call queues a load, cancels and throws. Later calls only count.
void CancelAllAndThrowOnAdd(Components::Name&)
{
    if (++g_HookCalls > 1)
        return;
    QueueCountedLoad(g_BeforeCall, g_BeforeCallCancelledSub, g_BeforeCallCancelled);
    EngineCore::GetInstance().GetSceneLoader().CancelAll();
    throw HookThrew{};
}
} // namespace

// An add hook of the instantiate cancels and throws, and the throw leaves a direct loader tick. Then a
// CancelAll() if asked, and a newer load. The loads that the hook's call took each raise one Cancelled, and
// the newer load is revealed. Exit code: 1 no throw left the tick, 2 the load did not raise Cancelled once,
// 3 the load queued before the call did not raise Cancelled once, 4 the newer load was cancelled, 5 it was
// not revealed, 6 still loading.
int SceneLoaderTest::RunAHookThatCancelsAndThrows(bool cancelAllAfterTheThrow)
{
    TestUtils::SuppressCrtDialogsInDeathTestChild();
    ECS::World& world = *EngineCore::GetInstance().EnsurePrimaryWorld();
    const ScopedSubscription hook = world.SubscribeOnAdd<Components::Name>(&CancelAllAndThrowOnAdd);
    int cancelled = 0;
    SceneLoadOperation load = Loader().Load({.Scene = "Scenes/D.scene"});
    const EventSubscription cancelledSub = load.Cancelled() += [&cancelled] { ++cancelled; };
    bool threw = false;
    for (int frame = 0; frame < kFrameCap && !threw; ++frame)
    {
        try
        {
            SceneLoaderTestAccess::Tick(Loader(), Clock::now());
        }
        catch (const HookThrew&)
        {
            threw = true;
        }
        if (!threw)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (cancelAllAfterTheThrow)
        Loader().CancelAll();
    bool newerCancelled = false;
    bool newerRevealed = false;
    SceneLoadOperation newer = Loader().Load({.Scene = "Scenes/D.scene"});
    const EventSubscription newerCancelledSub = newer.Cancelled() += [&newerCancelled] { newerCancelled = true; };
    const EventSubscription newerRevealedSub = newer.Revealed() += [&newerRevealed] { newerRevealed = true; };
    TickUntil([&] { return newerCancelled || newerRevealed; });
    m_Application->Tick();
    return !threw                       ? 1
           : cancelled != 1             ? 2
           : g_BeforeCallCancelled != 1 ? 3
           : newerCancelled             ? 4
           : !newerRevealed             ? 5
           : Loader().IsLoading()       ? 6
                                        : 0;
}

TEST_F(SceneLoaderTest, CancelAllFromAnAddHookThatThrowsEndsTheLoadsItTookAtTheNextTick)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    // The engine is still up: _Exit runs no static destructor.
    EXPECT_EXIT(std::_Exit(RunAHookThatCancelsAndThrows(false)), ::testing::ExitedWithCode(0), "");
}

TEST_F(SceneLoaderTest, CancelAllAfterAnAddHookThatCancelledAndThrewEndsTheLoadsTheHookTook)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(std::_Exit(RunAHookThatCancelsAndThrows(true)), ::testing::ExitedWithCode(0), "");
}

// Exit code: 1 the load is not ready, 2 no Cancelled, 3 the scene's Animator does not start, 9 no end within a minute.
int SceneLoaderTest::RunAnAddThatCancels(CancellingAdd add)
{
    TestUtils::SuppressCrtDialogsInDeathTestChild();
    std::thread(
        []
        {
            std::this_thread::sleep_for(std::chrono::minutes(1));
            std::_Exit(9);
        })
        .detach();
    const GUID clip = PublishClip();
    ECS::World& world = *EngineCore::GetInstance().EnsurePrimaryWorld();
    const ScopedSubscription hook = world.SubscribeOnAdd<CancelOnAdd>(
        +[](CancelOnAdd&) { EngineCore::GetInstance().GetSceneLoader().CancelAll(); });
    AddingUserSystem system;
    std::optional<NativeScripting::ScopedUserSystem> registration;
    if (add == CancellingAdd::ByOnStart)
        registration.emplace(system, NativeScripting::UserSystemType{.Name = "AddingUserSystem"});
    SceneLoadOperation load =
        Loader().Load({.Scene = "Scenes/A.scene",
                       .OnInstantiated =
                           [&](SceneLoadInstantiated& loaded)
                       {
                           const ECS::EntityHandle entity = loaded.World().CreateEntity();
                           if (add == CancellingAdd::ByOnInstantiated)
                               loaded.World().AddComponentImmediate(entity, CancelOnAdd{});
                           else if (add == CancellingAdd::ByACommandThatOnInstantiatedQueued)
                               loaded.World().AddComponent(entity, CancelOnAdd{});
                           AddDancer(loaded.World(), "Added", clip);
                       },
                       .Reveal = SceneRevealPolicy::WhenGameReleases});
    bool cancelled = false;
    const EventSubscription cancelledSub = load.Cancelled() += [&cancelled] { cancelled = true; };
    if (add == CancellingAdd::ByTheGameWhileTheLoadWaits)
    {
        if (!TickUntil([&load] { return load.IsReadyToShow(); }))
            return 1;
        world.AddComponentImmediate(world.CreateEntity(), CancelOnAdd{});
    }
    if (!TickUntil([&cancelled] { return cancelled; }))
        return 2;
    return TickUntil([] { return PlaybackOf("Added").ClipIndex != 0u; }) ? 0 : 3;
}

TEST_F(SceneLoaderTest, CancelAllFromAHookUnderTheWorldsLockEndsTheLoadAndStartsItsAnimators)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    for (const CancellingAdd add :
         {CancellingAdd::ByOnInstantiated, CancellingAdd::ByOnStart, CancellingAdd::ByACommandThatOnInstantiatedQueued,
          CancellingAdd::ByTheGameWhileTheLoadWaits})
    {
        SCOPED_TRACE(static_cast<int>(add));
        // The engine is still up: _Exit runs no static destructor.
        EXPECT_EXIT(std::_Exit(RunAnAddThatCancels(add)), ::testing::ExitedWithCode(0), "");
    }
}

// Two add hooks of one instantiate call CancelAll(). A load queued before the first call raises Cancelled
// once, with the load. A load asked for after the second call is still queued then, starts at the next tick
// and is revealed. Exit code: 1 the hook did not run twice before Cancelled, 2 the load did not raise
// Cancelled once, 3 the load queued before did not raise Cancelled once, 4 the later load was not queued at
// Cancelled, 5 the later load was cancelled, 6 it was not revealed.
TEST_F(SceneLoaderTest, CancelAllFromTwoAddHooksCancelsALoadQueuedBeforeAndKeepsALoadAskedForAfter)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            TestUtils::SuppressCrtDialogsInDeathTestChild();
            ECS::World& world = *EngineCore::GetInstance().EnsurePrimaryWorld();
            const ScopedSubscription hook = world.SubscribeOnAdd<Components::Name>(&CancelAllBetweenTwoLoadsOnAdd);
            int cancelled = 0;
            int hookCallsAtCancelled = 0;
            bool laterQueuedAtCancelled = false;
            SceneLoadOperation load = Loader().Load({.Scene = "Scenes/CamB.scene"});
            const EventSubscription cancelledSub = load.Cancelled() += [&] {
                ++cancelled;
                hookCallsAtCancelled = g_HookCalls;
                laterQueuedAtCancelled = Loader().IsLoading() && !SceneLoaderTestAccess::Current(Loader());
            };
            TickUntil([] { return g_AfterCallRevealed || g_AfterCallCancelled > 0; });
            m_Application->Tick();
            std::_Exit(hookCallsAtCancelled != 2     ? 1
                       : cancelled != 1              ? 2
                       : g_BeforeCallCancelled != 1  ? 3
                       : !laterQueuedAtCancelled     ? 4
                       : g_AfterCallCancelled != 0   ? 5
                       : !g_AfterCallRevealed        ? 6
                                                     : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

// A hook of a component of the new scene runs after the clear, so its additive load is for the new scene.
TEST_F(SceneLoaderTest, AnAdditiveLoadRequestedByAComponentHookOfTheNewSceneIsForIt)
{
    ASSERT_TRUE(Show("Scenes/A.scene"));
    ECS::World& world = *EngineCore::GetInstance().GetPrimaryWorld();
    const ScopedSubscription hook = world.SubscribeOnAdd<Components::Name>(&RequestTheTownOnAdd);
    const SceneLoadOperation single = Loader().Load({.Scene = "Scenes/B.scene"});
    ASSERT_TRUE(TickUntil([] { return g_RequestedByHook && !Loader().IsLoading(); }));
    EXPECT_EQ(g_RequestedByHook->GetState(), SceneLoadOperation::State::Revealed);
    EXPECT_TRUE(Holds("B"));
    EXPECT_TRUE(Holds("Town gate"));
    g_RequestedByHook.reset();
}

// CancelAll() from a remove hook that the clear of a single load runs: the load stays current until the
// instantiate returns, then raises Cancelled and takes none of its later steps. The new scene is whole.
// The child's exit code: 1 no hook ran, 2 not loading in a hook, 3 no Cancelled, 4 OnInstantiated ran,
// 5 still loading, 6 the new scene is missing.
TEST_F(SceneLoaderTest, CancelAllFromARemoveHookInTheClearEndsTheLoadWhenTheInstantiateReturns)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            TestUtils::SuppressCrtDialogsInDeathTestChild();
            ECS::World& world = *EngineCore::GetInstance().EnsurePrimaryWorld();
            world.Create(CancelOnRemove{});
            const ScopedSubscription hook = world.SubscribeOnRemove<CancelOnRemove>(&CancelAllOnRemove);
            bool cancelled = false;
            bool instantiated = false;
            SceneLoadOperation load = Loader().Load(
                {.Scene = "Scenes/A.scene", .OnInstantiated = [&instantiated](SceneLoadInstantiated&) { instantiated = true; }});
            const EventSubscription cancelledSub = load.Cancelled() += [&cancelled] { cancelled = true; };
            const bool ended = TickUntil([&cancelled] { return cancelled; });
            m_Application->Tick();
            // The engine is still up: _Exit runs no static destructor.
            std::_Exit(g_HookCalls == 0      ? 1
                       : !g_LoadingInEveryHook ? 2
                       : !ended               ? 3
                       : instantiated         ? 4
                       : Loader().IsLoading() ? 5
                       : !Holds("A")          ? 6
                                              : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

// CancelAll() from an add hook that the instantiate of a pausing load runs: the load stays current until
// the instantiate returns, then raises Cancelled and takes none of its later steps, so the new scene's
// cameras draw. The scene's two named entities run the hook twice, and the load raises one Cancelled.
// The child's exit code: 1 no hook ran, 2 not loading in a hook, 3 no Cancelled, 4 OnInstantiated ran,
// 5 still loading, 6 the camera is paused or missing, 7 Ready, 8 not two hook calls, 9 not one Cancelled.
TEST_F(SceneLoaderTest, CancelAllFromAnAddHookInTheInstantiateLeavesTheNewSceneCamerasDrawing)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            TestUtils::SuppressCrtDialogsInDeathTestChild();
            ECS::World& world = *EngineCore::GetInstance().EnsurePrimaryWorld();
            const ScopedSubscription hook = world.SubscribeOnAdd<Components::Name>(&CancelAllOnAdd);
            int cancelled = 0;
            bool instantiated = false;
            bool ready = false;
            SceneLoadOperation load =
                Loader().Load({.Scene = "Scenes/CamB.scene",
                               .OnInstantiated = [&instantiated](SceneLoadInstantiated&) { instantiated = true; },
                               .PauseWorldDrawing = true});
            const EventSubscription cancelledSub = load.Cancelled() += [&cancelled] { ++cancelled; };
            const EventSubscription readySub = load.Ready() += [&ready] { ready = true; };
            const bool ended = TickUntil([&cancelled] { return cancelled > 0; });
            for (int frame = 0; frame < 10; ++frame)
                m_Application->Tick();
            std::_Exit(g_HookCalls == 0                  ? 1
                       : !g_LoadingInEveryHook             ? 2
                       : !ended                           ? 3
                       : instantiated                     ? 4
                       : Loader().IsLoading()             ? 5
                       : CameraPaused("B camera") != false ? 6
                       : ready                            ? 7
                       : g_HookCalls != 2                 ? 8
                       : cancelled != 1                   ? 9
                                                          : 0);
        },
        ::testing::ExitedWithCode(0), "");
}
#endif
