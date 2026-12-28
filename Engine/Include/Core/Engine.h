#pragma once

#include "Assets/AssetManager.h"
#include "Core/Application.h"
#include "Events/Event.h"
#include "JobSystem/TaskHandle.h"
#include "Scripting/ScriptManager.h"
#include "Types/Types.h"
#include <atomic>
#include <cassert>
#include <cstdint>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <thread>
// Forward declare JobSystem to avoid heavy headers in Engine public API
namespace JobSystem
{
class JobChannel;
class WorkStealingThreadPool;
}

// Forward declare ECS World to avoid heavy includes in header
namespace GameEngine
{
class SceneLoader;
class SceneLoadTracker;
struct EngineCoreScheduleTestAccess;
namespace FileSystem
{
class FileReadQueue;
}
namespace Settings
{
class PlayerSettings;
}

namespace Input
{
class InputSystem;
}
namespace ECS
{
class World;
class SystemScheduleBuilder;
}
namespace AIECS
{
class AiProgramLoader;
}
namespace Ocean
{
class OceanRenderFeature;
}
namespace Scene
{
class PrefabLibrary;
}
namespace NativeScripting
{
// Forward-declared: NativeScriptManager.h is a module-local header, not on the
// include path of every module that pulls in Core/Engine.h. The full include lives
// in Engine.cpp, where EngineCore's out-of-line destructor needs the complete type.
class NativeScriptManager;
}
} // namespace GameEngine
// Forward declare Rendering device to avoid heavy includes
namespace GameEngine
{
namespace Rendering
{
class IDevice;
class MeshGPURegistry;
}
} // namespace GameEngine
// Forward declare RenderingLoop to avoid heavy includes
namespace GameEngine
{
namespace Engine
{
namespace Renderer
{
class RenderingLoop;
}
} // namespace Engine
} // namespace GameEngine
// Forward declare RenderServices to avoid heavy includes
namespace GameEngine
{
namespace Engine
{
namespace Renderer
{
class RenderServices;
}
} // namespace Engine
} // namespace GameEngine
// Forward declare AudioSystem to avoid heavy includes
namespace GameEngine
{
namespace Audio
{
class AudioSystem;
}
} // namespace GameEngine

namespace GameEngine
{

/**
 * @brief Lifecycle of the EngineCore singleton.
 *
 * Initialize() moves Uninitialized -> Initializing -> Initialized; Shutdown() returns
 * to Uninitialized. The distinct Initializing state is what lets a re-entrant or
 * concurrent Initialize be refused instead of building every subsystem twice.
 */
enum class EngineLifecycleState : uint8_t
{
    Uninitialized,
    Initializing,
    Initialized,
};

/**
 * @brief Main engine class that manages all subsystems
 */
class EngineCore
{
  public:
    EngineCore();
    ~EngineCore();

    /**
     * @brief Initialize the engine with given configuration
     */
    bool Initialize(const ApplicationConfig& config);

    // Optional: override default scripting configuration before Initialize().
    // Tests and tools (e.g. Editor) can call this to control workspace/scripts roots.
    void SetScriptsConfig(const ScriptsConfig& config);

    /**
     * @brief Set the work the next Initialize runs once, on its own thread, after the job
     * system and the startup channel exist and before the asset manager and the script
     * manager start. Initialize clears the hook, also when it fails.
     */
    void SetStartupJobsHook(std::function<void(JobSystem::JobChannel&)> hook);

    /**
     * @brief Shutdown the engine
     */
    void Shutdown();

    /**
     * @brief Update all engine subsystems
     */
    void Update(float64 deltaTime);

    /**
     * @brief Check if engine is initialized
     */
    bool IsInitialized() const
    {
        return m_Lifecycle.load(std::memory_order_acquire) == EngineLifecycleState::Initialized;
    }

    /**
     * @brief True while Initialize() is running on some thread.
     */
    bool IsInitializing() const
    {
        return m_Lifecycle.load(std::memory_order_acquire) == EngineLifecycleState::Initializing;
    }

    /**
     * @brief True while Initialize() is running on the calling thread.
     *
     * ABI entry points reached from inside that call (ScriptManager -> CoreCLR ->
     * GE_*) use this to avoid initializing the engine a second time. A caller on
     * another thread does not qualify: for it the engine is half-built.
     */
    bool IsInitializingOnCurrentThread() const
    {
        return IsInitializing() &&
               m_InitializingThread.load(std::memory_order_acquire) == std::this_thread::get_id();
    }

    /**
     * @brief True once Initialize() has been called in this process, whatever it returned.
     *
     * Never cleared: not by a failed run, not by Shutdown(). It records that some
     * caller drives this engine's lifecycle, which is how the scripting ABI tells an
     * engine nobody has started (standalone hosting initializes it) from one it must
     * leave alone.
     */
    bool HasEverInitialized() const { return m_EverInitialized.load(std::memory_order_acquire); }

    /**
     * @brief True on the thread that ran the most recent Initialize(), the thread that runs
     * the engine's frames. Recorded on every configuration, scripting on or off; false on
     * every thread before the first Initialize().
     */
    bool IsMainThread() const { return m_MainThreadId.load(std::memory_order_acquire) == std::this_thread::get_id(); }

    /**
     * @brief True when the scripting ABI's bootstrap initialized this engine for a host with
     * no frame loop (ApplicationConfig::StandaloneHosted): the caller is the only thread.
     */
    bool IsStandaloneHosted() const { return m_StandaloneHosted.load(std::memory_order_acquire); }
    /// True when the engine was initialized with ApplicationConfig::Headless = true.
    bool IsHeadless() const { return m_Headless.load(std::memory_order_acquire); }

    /// What a request to reach the main thread got.
    enum class MainThreadPost : uint8
    {
        Queued,    ///< The main-thread pump runs it at the end of a frame.
        RunInline, ///< No main-thread queue to wait for: no engine was initialized, a standalone-hosted one, or
                   ///< one initialized with scripting off. The caller runs it.
        Dropped,   ///< The engine shut down, or its Initialize failed; nothing pumps.
    };

    /**
     * @brief Queue a task for the main-thread pump, through the post gate (see m_PostGate).
     *
     * Runs the task on the calling thread, after the gate is released, when the answer is
     * RunInline, and drops it when the answer is Dropped. Never constructs a ScriptManager.
     */
    MainThreadPost PostMainThreadTask(std::function<void()> task);

    /**
     * @brief Ask the main-thread pump to run the managed MainThread.Post queue at its next
     * call, through the post gate. Never constructs a ScriptManager.
     */
    MainThreadPost RequestManagedPostDrain();

    /**
     * @brief Get asset manager.
     *
     * Precondition: Initialize() has constructed the manager. A host that drives
     * engine code without a full Initialize — a bare test harness, a headless or
     * embedding host — has none, and the assert names that misuse at the accessor
     * instead of letting it surface as a null-page fault at a small offset inside
     * whichever subsystem touches the manager first. Code that legitimately runs
     * in such a host calls TryGetAssetManager() and handles the null.
     */
    AssetManager& GetAssetManager()
    {
        assert(m_AssetManager != nullptr
               && "EngineCore has no AssetManager: initialize the engine (EngineCore::Initialize) "
                  "before using assets, or call TryGetAssetManager() and handle the null");
        return *m_AssetManager;
    }

    // The asset manager, or null until Initialize() constructs it. Lets code that may
    // run before/without a full engine init (e.g. loading a model from a bare test
    // harness) fall back to defaults instead of asserting on a manager it never had.
    AssetManager* TryGetAssetManager() noexcept { return m_AssetManager.get(); }

    /// The prefab library (one per engine, beside the AssetManager), or null before Initialize.
    /// Engine-internal: its header is private to the scene sources. Main thread only.
    Scene::PrefabLibrary* TryGetPrefabLibrary() noexcept { return m_PrefabLibrary.get(); }

    /// Test seam: whether a ScriptManager exists, read without constructing one.
    bool HasScriptManagerForTests() const { return m_ScriptManager != nullptr; }

    /**
     * @brief Get script manager (lazily constructs if missing to support C-ABI test scenarios)
     */
    ScriptManager& GetScriptManager()
    {
        if (!m_ScriptManager)
        {
            m_ScriptManager = MakeUnique<ScriptManager>();
        }
        return *m_ScriptManager;
    }

    /**
     * @brief Get engine-owned AudioSystem (may be null if audio init failed or disabled).
     * Resolves async init on first call if still pending.
     */
    Audio::AudioSystem* GetAudioSystem();

    /**
     * @brief Get primary ECS world (opaque to external systems for now)
     */
    ECS::World* GetPrimaryWorld() const { return m_PrimaryWorld.get(); }

    /**
     * @brief Ensure a primary ECS world exists and return it (creates lazily if needed)
     */
    ECS::World* EnsurePrimaryWorld();

    /**
     * @brief Get job system.
     *
     * Precondition: the pool exists only between Initialize and Shutdown.
     * Callers that can run without an initialized engine (standalone test
     * hosts) use FindJobSystem() instead — dereferencing the returned
     * reference from an uninitialized engine is undefined behavior.
     */
    JobSystem::WorkStealingThreadPool& GetJobSystem() { return *m_JobSystem; }

    /**
     * @brief The job system while the engine is initialized, else null.
     *
     * For code that also runs without an initialized engine (standalone test
     * hosts); it runs its work on the calling thread when this is null.
     */
    JobSystem::WorkStealingThreadPool* FindJobSystem() { return IsInitialized() ? m_JobSystem.get() : nullptr; }

    /**
     * @brief The "Engine startup" channel (cap 2) on the job system's blocking
     * threads: one-time startup loads that wait on the disk or a device (the
     * audio device open, an application's shader package preload) run as its
     * jobs, beside each other and never on a compute worker.
     *
     * Precondition: exists between Initialize and Shutdown, like the job system.
     * A job still running when Shutdown starts must be waited for by its owner
     * before the systems it reads are torn down.
     */
    JobSystem::JobChannel& GetStartupChannel() { return *m_StartupChannel; }

    /**
     * @brief The file read queue on the job system's blocking threads, for
     * reads that wait on the disk (the terrain page stores' pages). Null
     * outside Initialize and Shutdown.
     */
    FileSystem::FileReadQueue* GetFileReadQueue() { return m_FileReadQueue.get(); }
    /// The blocking channel "Video encode" (cap 1) that movie recorders write on. It lives from the job system's
    /// start to its shutdown: finish or destroy every recorder before the engine shuts down.
    JobSystem::JobChannel& GetVideoEncodeChannel() { return *m_VideoEncodeChannel; }

    // Native C++ user-script hot-reload manager. Null until EngineCore::Initialize runs.
    // The editor uses it to point the watcher at a project and surface build results.
    NativeScripting::NativeScriptManager* GetNativeScriptManager() { return m_NativeScriptManager.get(); }

    // True while a native module (the project's or a package's) may still load and register types
    // (NativeScriptManager::AreModulesPending); false before Initialize. Main thread only.
    bool AreNativeModulesPending() const;

    // True when the latest build of a native module that ships with the game failed
    // (NativeScriptManager::AnyShippedModuleBuildFailed); false before Initialize. Main thread only.
    bool HasFailedNativeModuleBuild() const;

    // True when the project has native scripts and no built module of them was found to load
    // (NativeScriptManager::ProjectHasUnbuiltScripts); false before Initialize. Main thread only.
    bool ProjectHasUnbuiltScripts() const;

    /**
     * @brief Get the resolved workspace root (absolute, normalized).
     *
     * This is the canonical project/workspace directory the engine uses as the
     * base for workspace-relative paths and as the process working directory.
     */
    const std::filesystem::path& GetWorkspaceRoot() const { return m_WorkspaceRoot; }

    /**
     * @brief True while the workspace root is the startup staging fallback
     * (ApplicationConfig::WorkspaceDirectoryIsFallback) rather than a project
     * the user opened. SetWorkspaceRoot clears it.
     */
    bool IsWorkspaceRootFallback() const { return m_WorkspaceRootIsFallback; }

    // ---------------------------------------------------------------------
    // Application-owned input (non-owning)
    //
    // The base Application owns the concrete InputSystem instance; Engine keeps
    // a non-owning pointer so subsystems and the scripting ABI can query input
    // without needing a handle to the host Application type.
    // ---------------------------------------------------------------------
    void SetInputSystem(Input::InputSystem* input) { m_InputSystem = input; }
    Input::InputSystem* GetInputSystem() const { return m_InputSystem; }

    // Runtime input for gameplay code, which reads it with Input::Script
    // (Input/InputScriptApi.h). In the editor, a separate InputSystem
    // that only receives events when the game view is focused. Falls back to
    // the main InputSystem when no runtime input is set (Player builds).
    // Thread safety: set it on the main thread while no system runs. Read it
    // there or in a system's update.
    void SetRuntimeInput(Input::InputSystem* input) { m_RuntimeInput = input; }
    Input::InputSystem* GetRuntimeInput() const { return m_RuntimeInput ? m_RuntimeInput : m_InputSystem; }

    /**
     * @brief Update the workspace root when switching projects.
     *
     * This updates all internal paths that depend on the workspace root.
     * Called by the Editor when the user opens a different project folder.
     */
    void SetWorkspaceRoot(const std::filesystem::path& newRoot);

    /**
     * @brief Get the resolved asset root (absolute, normalized).
     *
     * Typically <WorkspaceRoot>/<assetDirectory> (default: Assets).
     */
    const std::filesystem::path& GetResolvedAssetRoot() const { return m_ResolvedAssetRoot; }

    /**
     * @brief Get the authoritative AssetDatabase file location (absolute, normalized).
     */
    const std::filesystem::path& GetAuthoritativeAssetDbFile() const { return m_AuthoritativeAssetDbFile; }

    /**
     * @brief Get the derived AssetDatabase cache root (absolute, normalized).
     */
    const std::filesystem::path& GetAssetDbCacheRoot() const { return m_AssetDbCacheRoot; }

    /**
     * @brief Get singleton instance
     */
    static EngineCore& GetInstance();

    /// Enable the engine-owned rendering loop and its shared system schedule. A null `renderServices`
    /// runs the schedule headlessly: CPU terrain pages, deterministic ocean, CPU animation, and CPU
    /// spline recipes run against a device-free mesh registry without GPU passes.
    bool EnableRenderingLoop(Engine::Renderer::RenderServices* renderServices);
    void DisableRenderingLoop();
    // Non-owning access to the RenderServices instance currently driving the engine-managed rendering loop (if enabled).
    Engine::Renderer::RenderServices* GetRenderServices() const { return m_RenderServices; }
    // Active mesh registry: RenderServices' registry when a renderer is attached, or the
    // engine-owned CPU-only registry when the rendering loop runs headlessly (nullptr if disabled).
    Rendering::MeshGPURegistry* GetMeshRegistry() const;
    /// Drains model GUIDs invalidated since the last frame while the headless mesh registry is active.
    std::vector<GUID> TakeHeadlessModelsInvalidated();
    /// The owners of loading work report it here; a game asks it if the scene is ready to
    /// show (docs/scripting/scene-ready-to-show.mdx). Lives as long as the engine instance.
    SceneLoadTracker& GetSceneLoadTracker() { return *m_SceneLoadTracker; }
    /// The one way to replace the scene a game shows (docs/scripting/scene-loader.mdx).
    /// Lives as long as the engine instance.
    SceneLoader& GetSceneLoader() { return *m_SceneLoader; }
    /// The player's quality and display settings a game's settings screen changes
    /// (docs/scripting/player-settings.mdx). Lives as long as the engine instance.
    Settings::PlayerSettings& GetPlayerSettings() { return *m_PlayerSettings; }
    // Control whether Engine::Update automatically steps the rendering loop.
    // Default is true; tools like the Editor can disable this and drive the
    // rendering loop explicitly at a more appropriate point in their frame.
    void SetRenderingLoopAutoDrive(bool enabled);
    // Explicitly step the engine-owned rendering loop for the primary world
    // (no-op if the loop is not enabled or no world exists).
    void StepRenderingLoop(float32 deltaTime);
    // Convenience: set per-system frequency by system name (Every N frames).
    //
    // CADENCE-GAP WARNING: throttling a system that consumes the per-frame
    // change-signaling buffers (ECS lifecycle events GetAdded/GetRemoved, or
    // the ComponentDirtyFeed) makes it skip swap windows — the engine tick
    // keeps swapping every frame, so skipped windows are discarded unseen.
    // Such consumers must implement the swap-generation gap recovery
    // (ECS/SwapGenerationGuard.h over World::GetLifecycleSwapGeneration or
    // ComponentDirtyFeed::SwapGeneration; AudioEmitterSystem is the
    // reference consumer) or they will silently miss events (frozen state,
    // orphaned resources).
    bool ConfigureRenderingSystemEveryNFrames(const std::string& systemName, uint32 n);
    // Enable/disable a rendering-loop ECS system by name. Returns true if found.
    //
    // CADENCE-GAP WARNING: same hazard as ConfigureRenderingSystemEveryNFrames
    // above, and this is the one the editor's play-mode pause gating actually
    // exercises on gameplay systems — a disabled lifecycle-event consumer
    // misses every window swapped during the disable. Consumers must carry
    // the swap-generation gap recovery before this is safe to call on them.
    bool SetRenderingSystemEnabled(const std::string& systemName, bool enabled);
    // Access to the engine-managed rendering loop (nullptr if not enabled).
    Engine::Renderer::RenderingLoop* GetRenderingLoop() const;

  private:
    // The schedule tests add the module systems through EngineCoreScheduleTestAccess.
    friend struct ::GameEngine::EngineCoreScheduleTestAccess;

    // Adds the systems of the engine's modules to the rendering loop's schedule, after the rendering module's
    // own: audio when `audioSystem` is not null, physics, terrain, ocean, lens flares, video textures, splines,
    // navigation, the spatial grid, wind and AI. EnableRenderingLoop adds the plugins after them.
    static void AddModuleSystemsToSchedule(ECS::SystemScheduleBuilder& schedule,
                                           Engine::Renderer::RenderServices* renderServices,
                                           Audio::AudioSystem* audioSystem,
                                           Rendering::MeshGPURegistry* headlessMeshRegistry,
                                           Ocean::OceanRenderFeature* headlessOceanFeature);
    void ResetHeadlessRuntimeState();

    // Points the terrain service's height page stores at this run's location (the
    // build's terrain containers, the project workspace's .Cache, or none). Called when
    // the world services start and whenever the workspace root changes.
    void ApplyTerrainPageStoreLocation();

    // Scopes one Initialize(): Commit() publishes Initialized; destruction without a
    // commit rolls the engine back to Uninitialized with nothing outstanding.
    class InitializeTransaction;
    struct ShaderHookState;
    // Captured before this engine installs process-wide shader services; restored after its jobs stop.
    UniquePtr<ShaderHookState> m_ShaderHookState;

    // Rollback half of a failed Initialize(): joins an AudioSystem init that this
    // Initialize launched and discards that AudioSystem, so the next Initialize()
    // starts clean instead of being refused.
    void DiscardAudioInitAfterFailedInitialize() noexcept;
    // Caller holds m_AudioInitMutex. Runs or joins this lifetime's audio init if one is
    // outstanding; false when it ran and failed.
    bool JoinAudioInitLocked();

    std::atomic<EngineLifecycleState> m_Lifecycle{EngineLifecycleState::Uninitialized};
    // Thread running Initialize(); default id whenever no Initialize is in flight.
    std::atomic<std::thread::id> m_InitializingThread{};
    // Set on entry to Initialize(), before the lifecycle is claimed, so a reader that
    // sees Initializing or Initialized also sees this. Never cleared.
    std::atomic<bool> m_EverInitialized{false};
    // The thread of the most recent Initialize(); default id before the first one.
    std::atomic<std::thread::id> m_MainThreadId{};
    std::atomic<bool> m_StandaloneHosted{false};
    std::atomic<bool> m_Headless{false};

    // The post gate: whether a request from any thread may reach m_ScriptManager's
    // main-thread queue. Every Initialize() sets it under the mutex: Live once it constructed
    // the manager, NoQueue when scripting is off. Shutdown() and the Initialize rollback set
    // ShutDown under it before the manager shuts down and is reset, so no request holds a
    // manager the reset frees or queues into one nothing pumps. Lock order: MainThread.Post's
    // managed queue lock, then m_PostGateMutex, then ScriptManager's task-queue mutex.
    enum class PostGate : uint8
    {
        NoQueue,  ///< No main-thread queue: before the first Initialize, or scripting off. Runs inline.
        Live,     ///< The manager's queue, pumped by the frames. Runs inline when standalone-hosted.
        ShutDown, ///< Shut down, or Initialize failed: nothing pumps until the next Initialize. Drops.
    };
    std::mutex m_PostGateMutex;
    PostGate m_PostGate = PostGate::NoQueue;
    void SetPostGate(PostGate state);
    ApplicationConfig m_Config;
    std::optional<ScriptsConfig> m_ScriptsConfig;

    // Resolved key roots (computed during Initialize()).
    std::filesystem::path m_WorkspaceRoot;
    bool m_WorkspaceRootIsFallback = false;
    std::filesystem::path m_BundledShaderCacheRoot; // Empty when the runtime ships no shader cache.

    // Non-owning pointer to the current Application's InputSystem.
    Input::InputSystem* m_InputSystem = nullptr;
    Input::InputSystem* m_RuntimeInput = nullptr;
    std::filesystem::path m_ResolvedAssetRoot;
    std::filesystem::path m_AuthoritativeAssetDbFile;
    std::filesystem::path m_AssetDbCacheRoot;

    // Subsystems
    UniquePtr<JobSystem::WorkStealingThreadPool> m_JobSystem;
    UniquePtr<AssetManager> m_AssetManager;
    // Built after the AssetManager and destroyed before it: it listens for changed files.
    UniquePtr<Scene::PrefabLibrary> m_PrefabLibrary;
    // Built after the AssetManager and destroyed before it: it holds asset loads.
    UniquePtr<AIECS::AiProgramLoader> m_AiProgramLoader;
    UniquePtr<SceneLoadTracker> m_SceneLoadTracker;
    UniquePtr<SceneLoader> m_SceneLoader; // reports to m_SceneLoadTracker
    UniquePtr<Settings::PlayerSettings> m_PlayerSettings;
    struct HeadlessRuntimeState;
    // Declared before m_RenderingLoop so rendering systems detach before headless registries destroy.
    UniquePtr<HeadlessRuntimeState> m_HeadlessState;
    UniquePtr<Engine::Renderer::RenderingLoop> m_RenderingLoop;
    bool m_RenderingLoopEnabled = false;
    // Non-owning pointer to RenderServices used by the rendering loop.
    Engine::Renderer::RenderServices* m_RenderServices = nullptr;
    // When true (default), Engine::Update drives the rendering loop. Tools
    // like the Editor can disable this and call StepRenderingLoop() manually
    // after their own per-frame updates to avoid 1-frame latency between
    // editor-driven Transform changes and world rendering.
    bool m_RenderingLoopAutoDrive = true;

    UniquePtr<ScriptManager> m_ScriptManager;

    // Native C++ user-script hot-reload manager (watches .cpp/.h/.hpp; builds land in C10+).
    UniquePtr<NativeScripting::NativeScriptManager> m_NativeScriptManager;
    EventSubscription m_ModulePurgeSubscription;

    // The "Engine startup" channel (GetStartupChannel); created by Initialize after the
    // job system, destroyed by Shutdown (and a failed Initialize) before it.
    UniquePtr<JobSystem::JobChannel> m_StartupChannel;
    UniquePtr<FileSystem::FileReadQueue> m_FileReadQueue; // after m_JobSystem, reset before it
    UniquePtr<JobSystem::JobChannel> m_VideoEncodeChannel; // after m_JobSystem, reset before it
    // SetStartupJobsHook's hook: called once by the next Initialize, then cleared.
    std::function<void(JobSystem::JobChannel&)> m_StartupJobsHook;

    // Engine-owned AudioSystem/backend (may remain null if init fails).
    UniquePtr<Audio::AudioSystem> m_AudioSystem;
    // This lifetime's audio init, joined once (JoinAudioInitLocked): a job of the startup
    // channel where the joining thread may block, else deferred to run inline at the join.
    JobSystem::TaskHandle m_AudioInit;
    bool m_AudioInitDeferred = false;
    // Serializes the one-time join of the audio init.
    std::mutex m_AudioInitMutex;

    // ECS primary world (Phase 1 façade target)
    UniquePtr<ECS::World> m_PrimaryWorld;

    // Singleton instance
    static EngineCore* s_Instance;

    DISALLOW_COPY_AND_ASSIGN(EngineCore);
};

} // namespace GameEngine
