#pragma once

// NativeScriptManager: the native module hot-reload lifecycle. It watches the sources of each module,
// debounces edits, builds (generate, compile with the scan step, stamp a copy), then loads and registers
// the stamped copy on the main thread. Its shape mirrors the C# ScriptManager.

#include "Events/Event.h"
#include "NativeScripting/MsvcToolchain.h"
#include "NativeScripting/NativeBuildConfig.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/Types.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace JobSystem
{
class JobChannel;
class WorkStealingThreadPool;
}

namespace GameEngine
{
// From Assets/FileWatchingService.h / FileWatcher/FileWatcher.h — forward-declared to
// keep those (and <regex>) out of this header.
class FileWatchSubscription;
struct FileChangeEvent;
struct FilePattern;

namespace NativeScripting
{

class UserModuleHandle; // NativeScripting/UserModuleHandle.h (full include in the cpp)
class NativeSourceTree; // Source/NativeSourceTree.h (private to the module)

class NativeScriptManager
{
public:
    NativeScriptManager();
    ~NativeScriptManager();

    NativeScriptManager(const NativeScriptManager&) = delete;
    NativeScriptManager& operator=(const NativeScriptManager&) = delete;

    // jobSystem may be null (unit tests / headless): builds then never start. With one,
    // module builds are jobs of the manager's "Native module builds" channel (cap 1) and
    // toolchain detection a job of its "MSVC detection" channel; Shutdown releases both,
    // so the job system must outlive Shutdown.
    bool Initialize(JobSystem::WorkStealingThreadPool* jobSystem = nullptr);
    void Shutdown();
    bool IsInitialized() const { return m_Initialized; }

    /// (Re)watches the sources (NativeSourceTree) of the modules that SetBuildConfig and SetPackageModuleConfigs
    /// configured: their folders, and the folders of the files outside them that their last builds read. Call it
    /// again after the configs change; a build that changes those files watches again by itself.
    void WatchSources();

    /// The folder that holds the project module's generated workspace (CMakeLists.txt and the IDE
    /// presets): the project root in the editor. An IDE opens this folder. Empty before SetBuildConfig.
    std::filesystem::path ProjectWorkspaceDir() const
    {
        return m_HaveConfig ? EffectiveProjectDir(m_BuildConfig) : std::filesystem::path{};
    }

    // Store the engine build interface + project paths used by the async build path
    // (loaded from the staged SDK manifest by the editor). Until this is set, file
    // edits + RequestRebuild() are no-ops. A project switch calls it again, after
    // SetPackageModuleConfigs and with the scenes of the project before closed: each module that is
    // no build of the new configs leaves the engine, so none of its types answers for this project.
    // Not from a hook of a user system: the systems of a module that leaves are destroyed here.
    void SetBuildConfig(const NativeBuildConfig& config);
    bool HasBuildConfig() const { return m_HaveConfig; }

    /// The number of the editor that runs: the GE_EDITOR_INTERFACE that it was compiled with. Without it, as in a
    /// Player, no module that was built for an editor loads. Set it before the first module loads.
    void SetEditorInterface(std::uint64_t editorInterface) { m_EditorInterface = editorInterface; }

    // P1 packages: one NativeBuildConfig per package Cpp module, in resolver
    // topo order (dependencies first). Each carries its own SourceDir (module
    // root), BuildDir/ActiveDir (under the module's NativeModuleCacheDir) and
    // ModuleName (package assembly name), so build-cache records and registry
    // module ids stay per-module. Built + loaded BEFORE the project module on
    // every kick. Replaces the previous set; call alongside SetBuildConfig.
    void SetPackageModuleConfigs(std::vector<NativeBuildConfig> configs);

    // True once every package module of the CURRENT config set has reached a
    // terminal first outcome — prebuilt/cached load, or a finished (successful
    // OR failed) source build. Trivially true with no package modules
    // configured. The editor gates the FIRST VCS workspace detection on this,
    // so package-provided providers (git/svn/…) all register before the first
    // claim and a mixed workspace never sees a transient wrong-provider claim.
    // Main thread only (every transition happens there).
    bool InitialPackageModulePassComplete() const { return m_InitialPackageOutcomesPending == 0; }

    // True while a native module of the current configuration, the project module or a package
    // module, may still load and register types: a requested or debounced build has not started,
    // a build is running, the first pass over the package modules has not finished, or a finished
    // build waits for play mode to end. The render pipeline waits on it before it refuses a pass
    // type no loaded module registers. Main thread only.
    bool AreModulesPending() const;

    // True while a build compiles, also one of a project that closed. The next build starts after it.
    bool IsBuildRunning() const { return m_BuildInFlight.load(std::memory_order_relaxed); }

    // Whether this platform loads native modules at all (Platform::SupportsDynamicNativeModules).
    // Where it does not, no module is waited for: AreModulesPending is false and the first package
    // pass counts as complete. True until set; EngineCore sets it at initialization.
    void SetModuleLoadingSupported(bool supported);

    // True when the latest build of a module that ships with the game failed, so a type it would
    // register is missing for that reason. Main thread only.
    bool AnyShippedModuleBuildFailed() const;

    // True when the latest LoadPrebuiltUserModule of the project's module found no build of it while
    // the project has native scripts, so no type they register exists. Main thread only.
    bool ProjectHasUnbuiltScripts() const;

    // The shipped modules (the project module and runtime package modules; editor-only modules
    // never ship) whose latest build failed. Main thread only.
    const std::vector<std::string>& FailedShippedModules() const { return m_FailedShippedModules; }

    // The first compiler error line of a shipped module's latest failed build, or the build's
    // failure summary when the output names none; empty when its latest build did not fail.
    // Main thread only.
    std::string FirstBuildErrorLine(const std::string& moduleId) const;

    // True while a build that holds a shipped module is requested, waits out its debounce or runs:
    // entering play mode waits on it, because the build replaces the module the game runs. A batch
    // of editor-only modules does not count. Main thread only.
    bool AreShippedModuleBuildsPending() const;

    // What the dispatched build is doing, for a progress display: the module it is on, that
    // module's place in the batch (1-based) and the stage the log names for it. Module is empty
    // while no build runs. Any thread.
    struct BuildProgress
    {
        std::string Module;
        std::string Stage;
        std::size_t Index = 0;
        std::size_t Count = 0;
    };
    BuildProgress CurrentBuildProgress() const;

    // Invoked on the MAIN thread after every async build completes (success or failure)
    // so the editor can surface a toast / route errors to the log. Optional.
    using BuildCompletedCallback = std::function<void(const NativeBuildResult&)>;
    void SetBuildCompletedCallback(BuildCompletedCallback callback) { m_OnBuildComplete = std::move(callback); }

    // Invoked on the MAIN thread when an async build is actually dispatched to a worker
    // (NOT on a cached no-op load, which fires only the completed callback) so the editor
    // can show a "building…" indicator. Optional.
    using BuildStartedCallback = std::function<void()>;
    void SetBuildStartedCallback(BuildStartedCallback callback) { m_OnBuildStarted = std::move(callback); }

    // Bracket a real module (re)load with two MAIN-THREAD callbacks. `beforeLoad` fires right
    // before LoadLibrary overwrites the reflection registries (so the editor can snapshot
    // component layouts), and once before modules leave at a project switch, with no `afterLoad`
    // after it; `afterLoad` fires right after a successful load+register (so the
    // editor can migrate placed instances whose component layout changed). The manager stays
    // engine-agnostic — all ECS work lives in the editor's hooks. Both optional.
    // `afterLoad` MUST be idempotent: an optimistic load fires it for the last-good DLL and then
    // again when the background rebuild swaps in the fresh DLL, so it can run twice per build.
    using ReloadHook = std::function<void()>;
    void SetReloadHooks(ReloadHook beforeLoad, ReloadHook afterLoad)
    {
        m_OnBeforeReload = std::move(beforeLoad);
        m_OnAfterReload = std::move(afterLoad);
    }

    /// Called for a refused module while its image is mapped, and for each load of a module that leaves at a project
    /// switch, the last load first. Every registration with the stamp {moduleId, generation} must be dropped.
    using ModuleRegistrationPurgeHandler =
        std::function<void(std::string_view moduleId, std::uint64_t generation)>;

    /// Adds a purge handler that runs in registration order while the returned subscription lives.
    /// Main thread only.
    [[nodiscard]] EventSubscription AddModuleRegistrationPurgeHandler(ModuleRegistrationPurgeHandler handler);

    // Load generation of `moduleId` (bumped once per real (re)load attempt);
    // 0 = never loaded. Registrations are stamped with it (ECS/ModuleRegistration.h).
    std::uint64_t ModuleLoadGeneration(std::string_view moduleId) const;

    // C12 unload quiesce ledger: asked after a successful reload whether any
    // registry still holds an entry attributed to an OLDER generation of
    // `moduleId`. Returns an empty string when fully re-owned (the superseded
    // image may be unmapped) or a human-readable list of blockers (it stays
    // mapped, loudly). EngineCore installs the handler with visibility into
    // the plugin registry, component/field/schema registries and the live
    // schedule model.
    using ModuleQuiesceCheck =
        std::function<std::string(std::string_view moduleId, std::uint64_t currentGeneration)>;
    void SetModuleQuiesceCheck(ModuleQuiesceCheck check) { m_QuiesceCheck = std::move(check); }

    // Reload reconcile: retires the leftovers the manager cannot retire (AI registry entries, terrain height
    // functions, render pipeline node factories and their live pipelines). LoadModule calls it after a replay and
    // before the unload decision, so no retired entry blocks or outlives the old image. A module that leaves gets the
    // call with a generation above its last load, so everything of it is a leftover. EngineCore installs it.
    using ModuleReloadReconcileHandler =
        std::function<void(std::string_view moduleId, std::uint64_t generation)>;
    void SetModuleReloadReconcileHandler(ModuleReloadReconcileHandler handler)
    {
        m_ModuleReconcile = std::move(handler);
    }

    // C12 module-image observer: the lifecycle of a mapped user image, expressed
    // as address ranges rather than module ids. Some things that point into a
    // superseded image are not registry entries keyed by (moduleId, generation)
    // but raw callables an engine-owned object happens to store — a UI event
    // handler built by the module is the live example. Those can only be found
    // by asking which image an address belongs to, so this seam speaks in
    // [base, base + size) and the manager stays ignorant of who is listening.
    // EngineCore installs it; hosts that never load a user module never call it.
    struct ModuleImageObserver
    {
        // Bracket the raw map. A module's static initializers run INSIDE
        // LoadLibrary, before its base exists, so ImageMapBegin lets a listener
        // attribute what they register once ImageMapEnd supplies the range.
        // ImageMapEnd ALWAYS follows a Begin, with {0, 0} when the map failed.
        std::function<void()> ImageMapBegin;
        std::function<void(std::uint64_t base, std::uint64_t size)> ImageMapEnd;

        // Anything still pointing into [base, base + size), as a human-readable
        // list, or empty when the image is clean. Asked AFTER ImageUnmapping ran,
        // so a non-empty answer means a callable owner remains (possibly one
        // deliberately retained for resource teardown). Keep the image mapped.
        std::function<std::string(std::uint64_t base, std::uint64_t size)> DescribeImagePins;

        // Release safely revocable callables while the image is STILL MAPPED.
        // Resource-owning hooks may need to stay registered; include those in
        // DescribeImagePins rather than silently discarding their teardown.
        std::function<void(std::uint64_t base, std::uint64_t size)> ImageUnmapping;

        // The handle of the image is released; drop its range. macOS can keep the image in the process.
        std::function<void(std::uint64_t base)> ImageUnmapped;
    };
    void SetModuleImageObserver(ModuleImageObserver observer)
    {
        m_ImageObserver = std::move(observer);
    }

    // Editor-kind unload refusal diagnostics: returns a human-readable list of
    // the editor-side registrations pinning `moduleId`'s code (panels, traits,
    // inspectors, pick/VCS providers, plugins). The editor host installs it;
    // UnloadSupersededModuleVersions folds the answer into the loud refusal so
    // the developer sees exactly WHY the superseded image stays mapped.
    using EditorModulePinReport = std::function<std::string(std::string_view moduleId)>;
    void SetEditorModulePinReport(EditorModulePinReport report)
    {
        m_EditorModulePinReport = std::move(report);
    }

    // Mapped module images (all generations still in memory). Superseded
    // generations linger only when the quiesce ledger refused their unload, and
    // the images of a module that left at a project switch stay to the end.
    std::size_t LoadedModuleImageCount() const { return m_LoadedModules.size(); }

    // Request an (async) rebuild-and-load of the configured project. Coalesced: a
    // request during an in-flight build, or within the throttle window, is deferred and
    // serviced by Tick(). No-op without a build config / JobSystem. The editor calls
    // this on project-open; the file watcher calls it after edits settle.
    void RequestRebuild();

    // Per-frame (main thread): drains completed-build results, fires the debounced
    // "source settled" rebuild request, and kicks a deferred rebuild once the build is
    // free and past the throttle window.
    void Tick();

    // Called with the module names of the build being waited on (empty while a
    // requested build has not started yet).
    using ModuleBuildWaitReport = std::function<void(const std::vector<std::string>& moduleNames)>;

    // How WaitForModuleBuilds ended.
    enum class ModuleBuildWaitOutcome
    {
        // Nothing pending. Every build record is the latest build's, except for the
        // modules FailedModules names: their latest build failed, so their record
        // is an older build.
        Settled,
        // A build finished, or sources changed, during play mode. The load, the
        // record write and the rebuild wait for play exit (HasDeferredHotReloadPending).
        DeferredByPlayMode,
        Cancelled,
        // Shutdown() ran: the builds will never finish.
        ShutDown,
        // Called from the thread that runs Tick(), where the wait could never end.
        CalledFromTickThread,
    };
    struct ModuleBuildWaitResult
    {
        ModuleBuildWaitOutcome Outcome = ModuleBuildWaitOutcome::Settled;
        // Settled: modules whose latest build failed. Editor-only modules (they
        // never ship in a packaged game) are not listed.
        std::vector<std::string> FailedModules;
        // DeferredByPlayMode: modules whose finished build waits for play exit.
        // Empty when only source changes wait for it.
        std::vector<std::string> DeferredModules;
    };

    // Blocks the CALLING thread until no module build is pending: no source edit in
    // its debounce, no requested build waiting for its kick, and no dispatched build
    // of a shipped module (the project module or a runtime package module; editor-only
    // modules never ship) whose load and build record the main thread has not applied
    // yet. A packaged
    // export calls it before it reads any build record, so it never reads a record
    // that a running build is about to write. `isCancelled` and `report` run on the
    // calling thread without the manager's lock; `report` runs each time the
    // waited-on module set changes and never when nothing is pending. Returns at
    // once with DeferredByPlayMode when play mode holds a finished build or a
    // source change, because only play exit releases them. Must run on a thread
    // other than the one that runs Tick(): the builds it waits for finish there.
    ModuleBuildWaitResult WaitForModuleBuilds(const std::function<bool()>& isCancelled,
                                              const ModuleBuildWaitReport& report);

    // Counts up when the main thread starts to load a module, built or cached, and when it applies the result of a
    // build. Any thread.
    std::uint64_t AppliedBuildCount() const { return m_AppliedBuilds.load(); }

    // Runs `task` at the end of the next Tick(), on its thread, and blocks the CALLING thread until it has run: an
    // export reads there what the loaded modules registered. False when `isCancelled`, which must not call the
    // manager, gave true or Shutdown() ran first; `task` does not run after that. One caller at a time, on a thread
    // other than the one that runs Tick().
    bool RunInTick(std::function<void()> task, const std::function<bool()>& isCancelled);

    // Synchronous generate, compile, load of the stamped copy and register, for tests and the async path:
    // the user's components are visible when it returns. The module stays loaded for the process lifetime.
    NativeBuildResult BuildAndLoad(const NativeBuildConfig& config);

    // Player/runtime entry: load the EDITOR-built user module for `projectRoot` WITHOUT building
    // (a shipped runtime has no compile toolchain). Reads last_build.txt in the build folder of the
    // running configuration's cache, NativeModuleCacheDir(<projectRoot>/.Cache, EngineBuildConfiguration())
    // (written by the editor's build of that configuration), and loads the recorded DLL — so the user's
    // components register before scene load and their systems are available to tick. Returns false
    // when no prebuilt module of the running configuration is present: when another configuration has
    // a build, a warning names the configuration to build; else the project has no native scripts.
    // A false return also follows a refused or failed load. Call once at startup.
    // Also serves package Cpp modules: the Player calls this once per package with the module's
    // writable cache dir (PackageCodeModule::CacheDir), whose editor-built record lives in
    // NativeModuleCacheDir(<cacheDir>, ...)/build — one of the probed layouts. `prebuiltDir` is the package's
    // shipped-binaries root (PackageCodeModule::PrebuiltDir, P3): when set it is probed FIRST via
    // the same fingerprint-keyed lookup BuildAndLoad uses, so a prebuilt-only package loads in a
    // dev-layout Player even though no editor build cache exists for it.
    bool LoadPrebuiltUserModule(const std::filesystem::path& projectRoot,
                                const std::string& moduleId = "UserScripts",
                                const std::filesystem::path& prebuiltDir = {});

    // Play-mode deferral: hold reloads while the game is running, then flush.
    void SetHotReloadDeferred(bool deferred);
    bool IsHotReloadDeferred() const { return m_HotReloadDeferred.load(std::memory_order_relaxed); }

    // True when play-exit has native-script work to flush: a source change that settled
    // during play, or a finished build whose load was stashed (main thread only).
    bool HasDeferredHotReloadPending() const
    {
        return m_DeferredReloadPending.load(std::memory_order_relaxed) || !m_DeferredBuildLoads.empty();
    }

    // Play-exit flush: load a build that completed (and was stashed) during play, then
    // resume any rebuild for source changes that settled during play. Returns whether
    // either was pending.
    bool TriggerDeferredHotReloadIfPending();

    // Captured build toolchain (Ninja + MSVC env batch). The BuildPipeline reuses the
    // cached environment for spawned tool processes that need the platform linker
    // (NativeAOT dotnet publish).
    const MsvcToolchain& Toolchain() const { return m_Toolchain; }

private:
    void OnFileChanged(const FileChangeEvent& event); // watcher callback (any thread)
    // Adds a subscription of OnFileChanged to the file watcher for `pattern`. Main thread.
    void SubscribeToChanges(const FilePattern& pattern);
    void ProcessSettledChange();                      // post-debounce: requests a rebuild
    // After builds that may have changed the included files of a module (NativeSourceTree): watches the
    // sources again when the lists differ from the watched ones. Nothing while WatchSources never ran.
    // Main thread.
    void RewatchWhenIncludedFilesChanged();

    // BuildOnly runs on a worker (generate and cmake, which scans and stamps the copy; no engine state).
    // LoadModule runs on the main thread, because the module's registrars change the shared registries.
    // KickBuild (main thread, from Tick) loads a cached copy or dispatches BuildOnly to the job system.

    // A module a build pass found out of date, with the digests of the pass. Its build record carries
    // FoldersHash continued over the files that the build read.
    struct StaleModule
    {
        NativeBuildConfig Config;
        std::string FullDigest;
        // ComputeDigests' outFoldersHash, taken before the build.
        std::uint64_t FoldersHash = 0;
        bool IsPackageModule = false;
        // Position in ModuleConfigs(): built modules load in this order (package modules in
        // dependency order, then the project module), whatever order they were built in.
        std::size_t LoadOrder = 0;
    };

    void KickBuild();
    // Builds `staleModules` in the given order as one job and loads them, in LoadOrder, in one
    // completion task on the main thread. `initialPackagePass`: the batch counts toward
    // InitialPackageModulePassComplete.
    void DispatchBuildBatch(std::vector<StaleModule> staleModules, bool initialPackagePass);
    void SetBuildStage(const char* stage);
    std::filesystem::path BuildOnly(const NativeBuildConfig& config, NativeBuildResult& result);
    void RecordCanceledBuild(const std::string& moduleName, NativeBuildResult& result);
    // After a build that linked, on the build worker: writes the files outside the module's folders that its
    // compiler read (kIncludedFilesFileName in BuildDir), or logs a warning that states why it cannot. A build
    // without Ninja leaves no list.
    void RecordIncludedFiles(const NativeBuildConfig& config);
    // moduleId = the owning module (NativeBuildConfig::ModuleName); stamps every registration the
    // module makes while loading and scopes the pre-register ClearUserSystems to that module.
    // A `dll` that is the module's latest load stays as it is, and the result reports success.
    void LoadModule(const std::filesystem::path& dll, const std::string& moduleId, NativeBuildResult& result);
    // Drops every registration stamped with `{moduleId, generation}` and revokes callables inside
    // `[imageBase, imageBase + imageSize)` before a refused module image is unmapped.
    void PurgeAbortedRegistrations(std::string_view moduleId, std::uint64_t generation,
                                   std::uint64_t imageBase, std::uint64_t imageSize);
    // The same for any image that is mapped, without the user systems: the caller ends them first (ClearUserSystems).
    // Returns the number of engine plugins that it dropped.
    std::size_t PurgeRegistrations(std::string_view moduleId, std::uint64_t generation, std::uint64_t imageBase,
                                   std::uint64_t imageSize);
    // Retires each module that is no build of a current config. An editor module stays: live editor UI holds its code.
    void RetireModulesOfOtherProjects();
    // Ends the user systems of the module in every world, shuts down its engine plugins and takes away the registrations
    // of each of its loads. Its images stay mapped until the process ends, because no ledger counts all that can point
    // into them, such as a compiled particle stack. The next load of the same build maps a copy (LoadModule).
    void RetireModule(const std::string& moduleId);
    // Keeps a finished build out of the open project when it is of no current config, because the project changed while
    // it ran. `linked`: the build has a DLL. It gets no build record, because no load checked it: the next pass of its
    // own project compiles nothing, finds the DLL by its stamp (ReadModuleStamp) and loads it. Returns whether it did so.
    bool TryLeaveToItsProject(const std::string& moduleId, const std::filesystem::path& activeDir, bool linked) const;

    // Main-thread result marshalling (workers push, Tick drains).
    void QueueMainThreadTask(std::function<void()> task);
    void ProcessMainThreadTasks();

    // P3 prebuilt packages: when config.PrebuiltDir names a DLL whose mark fits this engine
    // and `packageDefinitions` (nullptr: not known here), load it and skip the source build entirely.
    // Returns whether the module was loaded+registered; false with the reason in `outResult.Error`.
    bool TryLoadPrebuiltPackageModule(const NativeBuildConfig& config, const std::vector<std::string>* packageDefinitions,
                                      NativeBuildResult& outResult);
    // After TryLoadPrebuiltPackageModule failed with `result`: true when the module builds from its sources, with the
    // reason in the log. False when it has none: `result` then says what the user does.
    bool BuildsInPlaceOfPrebuilt(const NativeBuildConfig& config, NativeBuildResult& result) const;

    // Whether the mark of `dll` fits the engine that runs and the definitions of `config`: the module of an older
    // source version that does may load while the module builds again.
    bool IsBuiltFor(const NativeBuildConfig& config, const std::filesystem::path& dll) const;
    // Why the SDK of `config` cannot build a module for the engine that runs, and what the user does; empty when it can.
    std::string DescribeSdkMismatch(const NativeBuildConfig& config) const;
    // What the user does about a module that LoadModule refused for its mark.
    std::string DescribeRepairOfMark(const std::string& moduleId) const;
    // What the user does about a module of `config` whose start code failed: `config` is null in a game. Empty for a
    // package without sources, whose step BuildsInPlaceOfPrebuilt names.
    static std::string DescribeRepairOfStart(const NativeBuildConfig* config);

    // outFoldersHash hashes the engine's interface, the definitions and the sources of the module's folders,
    // outFull continues it over the included files; an equal outFull skips the build. A build's record continues
    // outFoldersHash.
    void ComputeDigests(const NativeBuildConfig& config, std::string& outFull, std::uint64_t& outFoldersHash) const;
    // exists() + before-hook + LoadModule the cached DLL; returns whether it registered. The caller decides whether
    // the DLL is current (its digest) or only fits (IsBuiltFor), and runs the after-hook.
    bool LoadCachedDll(const std::filesystem::path& dll, const std::string& moduleId, NativeBuildResult& result);
    // After a refused load: loads the module's last build again, so that its components keep their types and a scene
    // save keeps their values. Does nothing when the open project has no such build or it is live. Main thread.
    void LoadLastBuildAgain(const std::string& moduleId);
    // After a build loaded: writes the build record of `dll`, then prunes the module's active folder.
    void RecordLoadedBuild(const std::filesystem::path& buildDir, const std::filesystem::path& activeDir,
                           const std::string& moduleId, const std::string& digest, const std::filesystem::path& dll);

    // All build configs in load order: package modules (topo) then the project
    // module when configured.
    std::vector<NativeBuildConfig> ModuleConfigs() const;

    // Deletes each build in `activeDir` that the build record, the stamp and this session's mapped images
    // do not name, and in the other builds the image copies of ended processes. It runs for the project module
    // at project open, and for each module after a build of it loads. It deletes nothing while another build
    // holds the build lock. On Windows, a build whose image a process still maps stays whole.
    void PruneStaleModuleCopies(const std::filesystem::path& activeDir, const std::filesystem::path& buildDir,
                                const std::string& moduleId);

    // Writes the IDE presets of the project module (IdeWorkspaceFiles) once the toolchain detection
    // finished: they name the editor's Ninja tree and the editor's compiler. Without Ninja the editor
    // builds with the default generator, writes no presets, and the Log says what is missing and the fix.
    void WriteIdeWorkspaceFiles();

    // WaitForModuleBuilds' predicates. Caller holds m_SettleMutex. Only modules a
    // packaged game ships count: an editor-only module's build never blocks an export.
    bool IsModuleBuildPendingLocked() const;
    bool IsShippedBuildDeferredLocked() const;
    // Keeps m_FailedShippedModules current with a module's latest load outcome.
    // Main thread, caller holds m_SettleMutex.
    void RecordModuleOutcomeLocked(const std::string& moduleId, bool succeeded);
    // The state of a module whose new build did not load, in a batch or in the play-exit flush: the
    // first error line of a shipped module (FirstBuildErrorLine) and the older-headers warning.
    // Main thread, caller holds m_SettleMutex.
    void RecordNotLoadedLocked(const std::string& moduleId, NativeBuildResult& result);
    // After the play-exit flush: the older-headers warning for each mapped module outside the flush
    // (`flushed`) whose build neither waits nor runs and that includes a module of `loadedInFlush`.
    // No warning while a rebuild is requested or a source change waits. Main thread.
    void WarnOfModulesLeftOnOlderHeaders(const std::vector<std::string>& flushed,
                                         const std::vector<std::string>& loadedInFlush) const;
    // The dependencies of the module named `moduleId` whose headers it includes (its config's
    // Dependencies with include folders). Main thread.
    std::vector<NativeModuleDependency> IncludedModulesOf(const std::string& moduleId) const;
    // The config of the module `moduleId` in the open project, or null.
    const NativeBuildConfig* ConfigOf(const std::string& moduleId) const;
    // Writes one warning, and appends it to `output` when given, when `moduleId` keeps a mapped
    // image while a module it includes mapped another build after that image's load. Main thread.
    void WarnOfOlderHeaders(const std::string& moduleId, std::string* output) const;

    // Written under m_SettleMutex (WaitForModuleBuilds reads it from other threads).
    bool m_Initialized = false;

    // Fast-build toolchain (Ninja + cached MSVC env), warmed async at Initialize so the
    // first build can use it. BuildOnly applies it to the build config when ready.
    MsvcToolchain m_Toolchain;

    // The sources of each configured module, as WatchSources built them. The watcher threads read
    // them in OnFileChanged, so they change only while no subscription exists.
    std::vector<NativeSourceTree> m_WatchedTrees;

    // Engine build interface + project paths for the async build (set by the editor).
    NativeBuildConfig m_BuildConfig;
    bool m_HaveConfig = false;
    std::uint64_t m_EditorInterface = 0u;
    // The IDE presets of the project module wait for the toolchain detection: SetBuildConfig sets
    // it, and the first Tick after the detection writes them (WriteIdeWorkspaceFiles). Main thread.
    bool m_IdeWorkspacePending = false;
    // A pass that ran during the toolchain detection took a module without a list of included files as up to
    // date. The first Tick after a detection that found Ninja, outside play mode, requests a pass. Main thread.
    bool m_IncludedFilesUnknown = false;

    // Package Cpp module configs (topo order), built + loaded before the project module.
    std::vector<NativeBuildConfig> m_PackageConfigs;

    // InitialPackageModulePassComplete state (main thread only): -1 = configs
    // set but the first KickBuild pass hasn't run; >0 = package modules still
    // building on the worker (the completion task decrements); 0 = complete.
    static constexpr int kInitialPassNotRun = -1;
    int m_InitialPackageOutcomesPending = 0;

    // Async build state. m_BuildInFlight serializes builds (one at a time);
    // m_RebuildRequested coalesces edits/opens; Tick kicks once free + past the throttle.
    // The throttle window runs from the last build's COMPLETION (stamped by its
    // main-thread completion task), not its kick — an edit made while a build runs
    // waits only the residual window, never <build duration> + window.
    std::atomic<bool> m_BuildInFlight{false};
    std::atomic<bool> m_RebuildRequested{false};
    std::chrono::steady_clock::time_point m_LastBuildCompleteTime{};
    static constexpr std::chrono::milliseconds kBuildThrottle{2000};
    // One Info per empty state: the project-module skip (zero native sources)
    // logs on the first pass that skips, then stays quiet until sources appear.
    bool m_EmptyProjectSkipLogged = false;

    // "Native module builds" (cap 1): a build runs cmake and the compiler, so its thread
    // waits on other processes for the whole build; as a channel job it holds no compute
    // worker. Created by Initialize (with a job system), released by Shutdown.
    std::unique_ptr<JobSystem::JobChannel> m_BuildChannel;
    // The dispatched build. The JobSystem outlives this manager at shutdown (EngineCore
    // destroys the manager before resetting the pool) and the build captures `this`, so
    // Shutdown sets m_CancelBuild and waits on this handle before tearing anything down.
    // m_CancelBuild is polled by the in-flight cmake build to bail out fast. Main thread.
    JobSystem::TaskHandle m_BuildTask;
    std::atomic<bool> m_CancelBuild{false};

    // Module-build settle state for WaitForModuleBuilds. Tick() and
    // TriggerDeferredHotReloadIfPending() hold m_SettleMutex for their whole body,
    // so a waiter reads the build state only between them: never in the gap
    // between a settled edit and its rebuild request, between a request and its
    // kick, or between a build's completion and its record write. Guarded by it:
    // m_ShippedModulesBuilding names the dispatched build's modules a packaged game
    // ships (the project module and runtime package modules; editor-only modules,
    // m_EditorModuleIds, never ship), empty when none;
    // m_FailedShippedModules the non-editor modules whose latest build failed;
    // m_TickThread the thread that last ran Tick(); m_SettleWaiters the threads
    // inside WaitForModuleBuilds, which Shutdown waits out before the manager can
    // be destroyed; m_ShutDown whether Shutdown ran since the last Initialize.
    // m_DeferredBuildLoads is written under it too.
    // Editor-only modules of the last pass, held while the pass's shipped modules build so play
    // mode, which loads only shipped modules, waits for those alone; Tick dispatches them when
    // that batch completes. Main thread only.
    std::vector<StaleModule> m_DeferredEditorModules;
    bool m_DeferredEditorModulesInitialPass = false;

    // The worker writes it as a build moves through modules and stages; CurrentBuildProgress reads it.
    mutable std::mutex m_ProgressMutex;
    BuildProgress m_Progress;
    std::mutex m_SettleMutex;
    std::condition_variable m_SettleCondition;
    std::vector<std::string> m_ShippedModulesBuilding;
    // Every module of the dispatched build, editor-only ones too. Main thread only.
    std::vector<std::string> m_ModulesBuilding;
    std::vector<std::string> m_FailedShippedModules;
    // ProjectHasUnbuiltScripts' value; written by LoadPrebuiltUserModule on the main thread.
    bool m_ProjectHasUnbuiltScripts = false;
    // FirstBuildErrorLine's records, by module; written on the main thread beside
    // m_FailedShippedModules.
    FlatMap<std::string, std::string> m_FirstBuildErrors;
    bool m_ModuleLoadingSupported = true;
    std::thread::id m_TickThread;
    int m_SettleWaiters = 0;
    std::function<void()> m_TickTask; // RunInTick's task until it has run, under m_SettleMutex
    std::atomic<std::uint64_t> m_AppliedBuilds{0};
    bool m_ShutDown = false;

    std::mutex m_MainThreadMutex;
    std::queue<std::function<void()>> m_MainThreadTasks;
    BuildCompletedCallback m_OnBuildComplete;
    BuildStartedCallback m_OnBuildStarted;
    ReloadHook m_OnBeforeReload;
    ReloadHook m_OnAfterReload;
    Event<std::string_view, std::uint64_t> m_ModuleRegistrationPurge;
    ModuleReloadReconcileHandler m_ModuleReconcile;
    EditorModulePinReport m_EditorModulePinReport;
    ModuleImageObserver m_ImageObserver;

    // Per-module load generation (main thread): bumped at the top of every real
    // LoadModule attempt, stamped onto everything the module registers.
    FlatMap<std::string, std::uint64_t> m_ModuleGenerations;

    // Trailing-edge debounce: coalesce a burst of saves into one settled event.
    // m_PendingChange is atomic so the per-frame Tick() can early-out on the common
    // (no edits) path without taking m_DirtyMutex; the mutex still guards the
    // (m_PendingChange, m_LastChangeTime) pair when an edit is actually pending.
    std::mutex m_DirtyMutex;
    std::atomic<bool> m_PendingChange{false};
    std::chrono::steady_clock::time_point m_LastChangeTime;

    std::atomic<bool> m_HotReloadDeferred{false};
    std::atomic<bool> m_DeferredReloadPending{false};

    // A build dispatched before play-mode began can complete mid-play; loading it then
    // would clear + re-register live systems without OnDestroy/OnStart. The completion
    // task stashes the built DLLs here instead (one entry per module, load order), and
    // TriggerDeferredHotReloadIfPending applies them on play exit. Written on the main
    // thread only (completion task + play-exit flush), under m_SettleMutex, because
    // WaitForModuleBuilds reads it from the export thread.
    struct DeferredBuildLoad
    {
        std::filesystem::path Dll;
        std::string ModuleId;
        std::filesystem::path BuildDir;
        std::filesystem::path ActiveDir;
        NativeBuildResult Result;
        std::string FullDigest;
        bool Shipped = true; // false for an editor-only module (m_EditorModuleIds)
    };
    std::vector<DeferredBuildLoad> m_DeferredBuildLoads;

    // One mapped module image. The newest generation of each module serves all
    // dispatch; superseded generations are unmapped by
    // UnloadSupersededModuleVersions once the quiesce ledger proves no registry
    // still points into them — otherwise they stay mapped for the process
    // lifetime (loud no-unload, the pre-C12 behavior). Handles are raw because
    // a kept image is intentionally leaked.
    struct LoadedModule
    {
        UserModuleHandle* Handle = nullptr;
        std::filesystem::path Path; // the build's file; the mapped image can be a copy of it
        std::string ModuleId;
        std::uint64_t Generation = 0;
        // The mapped build of each module that this build includes, at the first load of this build. Another build of
        // such a module later means that this one uses older headers.
        FlatMap<std::string, std::filesystem::path> IncludedBuilds;
        bool HasLeft = false; // RetireModule took its registrations away; the image stays mapped

        // True for an image that a newer load replaced, which can be unmapped when no registry points into it.
        bool IsSuperseded(const std::string& moduleId, std::uint64_t currentGeneration) const
        {
            return ModuleId == moduleId && Generation < currentGeneration && !HasLeft;
        }
    };

    // After a successful (re)load of `moduleId`, unmap every older-generation
    // image of it whose registrations were fully re-owned (quiesce ledger
    // empty). Editor-kind modules are excluded: live editor UI/factories
    // (panels, VCS integrations) are not covered by the ledger. Set
    // GE_NATIVE_MODULE_NO_UNLOAD=1 to keep every image mapped (safety valve).
    void UnloadSupersededModuleVersions(const std::string& moduleId, std::uint64_t currentGeneration);

    // The mapped image of `moduleId` that loaded last, or null, valid until the next load or unload; and the build
    // that it came from, or an empty path. Main thread.
    const LoadedModule* MappedModule(const std::string& moduleId) const;
    std::filesystem::path MappedBuild(const std::string& moduleId) const;
    // True when the module's registrations are those of a build of `config`: no later load was refused, and the build
    // is not one of another project, whose module has the same name. Main thread.
    bool IsLive(const NativeBuildConfig& config) const;

    std::vector<LoadedModule> m_LoadedModules;
    ModuleQuiesceCheck m_QuiesceCheck;
    // Module ids whose config carries the EditorSDK interface (editor-kind
    // package modules) — excluded from unload.
    FlatSet<std::string> m_EditorModuleIds;
    // The modules whose build without Ninja logged its warning in this session. Only a build reads and writes
    // it, and builds run one at a time.
    FlatSet<std::string> m_ModulesWarnedOfNoNinja;

    // One subscription per distinct watched folder. Declared last, so it ends first: its
    // callback reads the members above, and the destructor waits for a running callback.
    std::vector<UniquePtr<FileWatchSubscription>> m_WatchSubscriptions;
};

} // namespace NativeScripting
} // namespace GameEngine
