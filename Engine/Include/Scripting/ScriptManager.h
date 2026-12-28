#pragma once

#include "Scripting/CoreCLRHost.h"
#include "Scripting/PackageScriptCompile.h"
#include "Scripting/ScriptAssemblyStatus.h"
#include "Scripting/ScriptsConfig.h"
#include "Types/Types.h"

#include "FileWatcher/FileWatcher.h"
#include "Assets/Packages/PackageCodeModules.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Jobs/HotReloadTasks.h"
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <atomic>
#include <mutex>
#include <queue>
#include <thread>
#include <unordered_set>

namespace JobSystem
{
class JobChannel;
}

namespace GameEngine
{

class FileWatchSubscription; // Assets/FileWatchingService.h (full include in the cpp)
struct ScriptBuildInputs;    // Source/Scripting/ScriptBuildInputs.h (full include in the cpp)

// Use fully qualified JobSystem types to avoid conflicts

/**
 * @brief Script compilation result
 */
struct ScriptCompilationResult
{
    bool success;
    String outputPath;
    String errorMessage;
    Vector<String> warnings;
};

// ScriptsConfig is now in Scripting/ScriptsConfig.h (lightweight, no heavy deps).

/**
 * @brief Manages C# scripts and their compilation
 */
class ScriptManager
{
  public:
    ScriptManager();
    ~ScriptManager();

    /**
     * @brief Initialize script manager. Call on the owning thread.
     */
    bool Initialize(const ScriptsConfig& config, JobSystem::WorkStealingThreadPool& jobSystem);

    /**
     * @brief Shutdown script manager
     */
    void Shutdown();

    /**
     * @brief Check if initialized
     */
    bool IsInitialized() const { return m_Initialized; }

    /**
     * @brief Rebind project-specific script paths and watchers.
     *
     * Editor scripts, CLR host, and managed state are preserved.
     * Stops the project file watcher, updates paths, restarts watcher on new directory.
     * Then loads the new project's scripts the way Initialize does: its last build,
     * ScriptAssemblies/GameEngine.Scripts.dll, when that is neither a reference stub nor older
     * than the scripting ABI. A compile follows when no build loaded and, in a host that defers
     * its first load or reloads in the background, also when the script files changed since the
     * last build. The loaded assembly replaces the previous project's.
     * Reads only the path fields of newConfig; the hot-reload and project-generation policy
     * stays as Initialize set it.
     * Call on the owning thread.
     */
    bool RebindProjectScripts(const ScriptsConfig& newConfig);

    /**
     * @brief Compile all scripts in the scripts directory
     * @param cancelRequested Per-run supersede token (may be null); threaded
     * into each CompileProject so a superseded compile never writes its DLL
     * (see Jobs::ICompiler::compile).
     */
    ScriptCompilationResult CompileScripts(const std::atomic<bool>* cancelRequested);

    /**
     * @brief Compile a specific script project
     * @param cancelRequested Per-run supersede token (may be null). Consulted
     * before the compile starts and — under Jobs::AssemblyOutputWriteMutex —
     * between the server round-trip and the output-DLL write, so a compile
     * superseded mid-flight never clobbers the newer compile's output.
     */
    ScriptCompilationResult CompileProject(const std::filesystem::path& projectPath, const std::atomic<bool>* cancelRequested);

    /**
     * @brief Load compiled script assembly
     */
    bool LoadScriptAssembly(const std::filesystem::path& assemblyPath);

    /**
     * @brief Load compiled script assembly from path (preload + swap)
     */
    bool LoadScriptAssemblyFromPath(const std::filesystem::path& assemblyPath);

    /**
     * @brief Compile and reload all script assemblies. With async reload on, it returns at once and replaces a
     * reload that runs.
     */
    bool ReloadScriptAssemblies();

    /**
     * @brief Recompile and reload script assemblies, blocking the calling thread until done
     */
    bool RecompileAndReload();

    /**
     * @brief Asynchronously recompile and reload script assemblies
     * @param assemblyPath Path to the assembly to reload
     * @return Future that resolves when hot-reload completes
     */
    std::future<HotReloadPipeline::PipelineStats> RecompileAndReloadAsync(const std::filesystem::path& assemblyPath);

    /**
     * @brief Cancel any in-progress async hot-reload operation
     */
    void CancelAsyncHotReload();

    /**
     * @brief Check if async hot-reload is currently in progress
     */
    bool IsAsyncHotReloadInProgress() const;

    /**
     * @brief Get progress of current async hot-reload operation (0.0 to 1.0)
     */
    float GetAsyncHotReloadProgress() const;

    /**
     * @brief Get status message for current async hot-reload operation
     */
    String GetAsyncHotReloadStatus() const;

    /**
     * @brief Why the last finished async hot reload of the bound project failed; empty when it
     * succeeded or none has finished. A C# error of the compile server starts with its source file,
     * relative to the project when the file is in it. A reload superseded by a newer edit leaves it
     * unchanged. The outcome is recorded when IsAsyncHotReloadInProgress sees the reload finish.
     */
    String GetLastAsyncHotReloadError() const;

    /**
     * @brief Where the bound project's C# scripts assembly stands: not loaded, building, loaded
     * with how many C# components and systems it defines, or failed; disabled in a build without
     * C# scripting. Any thread.
     */
    ScriptAssemblyStatus GetScriptAssemblyStatus() const;

    /**
     * @brief Get CoreCLR host
     */
    CoreCLRHost& GetCLRHost() { return m_ClrHost; }

    // Explicitly set the native engine library managed code binds to, avoiding CWD heuristics. Call before InitializeCoreBridge.
    void SetNativeLibraryPath(const std::filesystem::path& nativeLibraryPath);

    /**
     * @brief Enable/disable auto-generation of a C# project when none is found
     */
    void SetAutoProjectGenerationEnabled(bool enabled);

    /**
     * @brief Enable/disable hot reloading of scripts
     */
    void SetHotReloadEnabled(bool enabled);

    /**
     * @brief Check if hot reload is enabled
     */
    bool IsHotReloadEnabled() const { return m_HotReloadEnabled; }

    /**
     * @brief Enable/disable async hot reloading
     */
    void SetAsyncHotReloadEnabled(bool enabled);

    /**
     * @brief Check if async hot reload is enabled
     */
    bool IsAsyncHotReloadEnabled() const { return m_AsyncHotReloadEnabled; }

    /**
     * @brief Process pending main thread tasks (call from main thread)
     * @return Number of tasks processed; 0 immediately if another thread is
     *         already pumping (the owner drains the queue)
     */
    size_t ProcessMainThreadTasks();

    /**
     * @brief Have the next ProcessMainThreadTasks call run the managed
     *        MainThread.Post queue, once, before its task loop and outside its
     *        per-call task cap. Reached through EngineCore's post gate
     *        (EngineCore::RequestManagedPostDrain).
     */
    void RequestManagedPostDrain();

    /// The managed MainThread.Post drain: runs the queued batch in order when
    /// `run` is nonzero, discards it otherwise.
    using ManagedPostDrain = void (*)(int32_t run);

    /**
     * @brief Install the managed drain, process-wide and first-wins (a later
     *        installation is refused: replacing a live pointer would free it
     *        under a pump that is calling it).
     * @return false when a drain was already installed.
     */
    static bool InstallManagedPostDrain(ManagedPostDrain drain);

    /**
     * @brief Queue a task for execution on the main thread
     * @param task Function to execute on main thread
     */
    void QueueMainThreadTask(std::function<void()> task);

    /**
     * @brief Get the number of pending main thread tasks
     * @return Number of tasks in the main thread queue
     */
    size_t GetMainThreadTaskCount() const;

    /**
     * @brief RACE CONDITION FIX: Check if hot-reload is in critical section
     */
    bool IsHotReloadCriticalSection() const { return m_HotReloadCriticalSection.load(); }

    /**
     * @brief RACE CONDITION FIX: Enter hot-reload critical section
     */
    void EnterHotReloadCriticalSection();

    /**
     * @brief RACE CONDITION FIX: Exit hot-reload critical section
     */
    void ExitHotReloadCriticalSection();

    /**
     * @brief Get scripts directory. Safe to call from any thread; returns a copy.
     */
    std::filesystem::path GetScriptsDirectory() const;

    /**
     * @brief Get compiled assemblies directory. Safe to call from any thread; returns a copy.
     */
    std::filesystem::path GetAssembliesDirectory() const;

    /**
     * @brief Get path of the compiled project-script assembly inside GetAssembliesDirectory().
     *        Safe to call from any thread; returns a copy.
     */
    std::filesystem::path GetScriptsAssemblyPath() const;

    // P1 packages: the resolved package code modules (dependency-topo order,
    // from CollectPackageCodeModules) whose CSharp entries this manager
    // compiles, plus the union of enabled-package defines the PROJECT scripts
    // compile receives. Called by the application layer whenever the project's
    // package set (re)mounts; the next compile pass picks it up (whole-graph
    // swap — no per-package reload in P1). Thread-safe against in-flight
    // background compiles. While hot reload is enabled, a .cs/.csproj change
    // under the C# module root of an Embedded or File package starts the same
    // whole-graph reload a project script edit does. A module with no sources
    // and a declared `prebuilt` directory uses <PrebuiltDir>/<AssemblyName>.dll
    // (and its .pdb) instead of compiling: it is copied into the package
    // assemblies directory here, and refused with an error when it is missing
    // or not a .NET assembly.
    // Call on the owning thread.
    void SetPackageCodeModules(std::vector<PackageCodeModule> modules,
                               std::vector<std::string> projectDefines);

    // Changes with each module set: at SetPackageCodeModules and when a project binds. So a
    // consumer of GetCompiledAssemblyNames can poll it cheaply.
    uint64 GetPackageCodeModulesRevision() const;

    // Every assembly a reload compiles: each package C# module's that has
    // sources, then GameEngine.Editor and GameEngine.Scripts.
    std::vector<std::string> GetCompiledAssemblyNames() const;

    // Output directory for compiled package assemblies:
    // <assemblies>/Packages (runtime kind) or <assemblies>/Packages/Editor
    // (editor kind — loaded only when the editor scripts assembly is present).
    std::filesystem::path PackageAssembliesDirectory(bool editorKind) const;

    // Where the project's scripts csproj lives (EnsureAutoProject creates it here and
    // rewrites the engine props and targets beside it; the csproj itself belongs to the
    // user, see ScriptsProjectFile.h): the generated-project root when configured, otherwise the
    // workspace (project) root, so an IDE opening it defaults new files to the
    // project rather than into Assets/. The build pipeline resolves the project's
    // csproj through this SAME accessor so editor and packager can never disagree
    // about the location. Safe to call from any thread.
    std::filesystem::path GeneratedProjectPath() const;

    // The generated scripts csproj inside a project root; GeneratedProjectPath()
    // and the build pipeline's no-live-session fallback both resolve through it.
    static std::filesystem::path GeneratedProjectPathFor(const std::filesystem::path& projectRoot);

    // Rewrite the scripts project's engine props and targets (content-compared writes) so
    // their baked package references and paths match the CURRENT session state.
    // The packaged build calls this before `dotnet build` — the project is the
    // only reference carrier on that path (live editor compiles pass
    // references per compile-server request). No-op (false) with prebuilt scripts only,
    // when auto-generation is off, or before Initialize.
    bool RefreshGeneratedProject();

    // Runs `compile` as a job of the "Script compiles" channel, the one serial queue of every
    // C# compile in the process, and waits for it: a compile outside this manager that reads
    // what its compiles write (the build pipeline's csproj refresh and managed build) never
    // runs beside a live compile. Shutdown waits for a compile this queued before Shutdown
    // began. Before Initialize and after Shutdown, where nothing else compiles, `compile`
    // runs on the calling thread. Once Shutdown has started the call is refused, and a job
    // the job system's shutdown cancels never starts; `compile` then never runs. Returns true
    // when `compile` ran. Callable from any thread except a job of the "Script compiles"
    // channel (cap 1: the job would wait for itself), never concurrently with Initialize.
    bool RunCompile(const std::function<void()>& compile);

  private:
    // The bound project's initial scripts load, shared by Initialize and RebindProjectScripts:
    // the packaged game's staged assembly, or in a dev session the editor scripts assembly
    // (built when missing or stale) and then the project's assembly, the last good build. An assembly
    // that cannot load is compiled here, or left to StartOpenBuild. Main thread.
    // Returns true when the project's own assembly is loaded, or when it has no C# script and nothing was compiled.
    bool LoadInitialScriptAssembly(bool buildInBackground);

    // After LoadInitialScriptAssembly: compiles the project's scripts in the background when they are not the ones that
    // the last build read, or when that build did not load. It is a tracked reload, so Play waits for it, and its error
    // refuses Play. Main thread.
    void StartOpenBuild(bool lastBuildLoaded);

    // Walks the scripts root, so the build in the background asks on its worker. `otherScriptsLoaded`: the scripts of the
    // project that was open before are still loaded.
    bool NeedsOpenBuild(const std::filesystem::path& assembly, bool lastBuildLoaded, bool otherScriptsLoaded) const;

    // The script files and the package defines of the bound project as they are now. Walks the scripts root.
    ScriptBuildInputs ReadBuildInputs() const;

    // Compiles the bound project's own scripts projects. After a success of all it records their inputs beside the
    // assembly, which the next open compares.
    ScriptCompilationResult CompileProjectScripts(const Vector<std::filesystem::path>& projectFiles,
                                                  const std::atomic<bool>* cancelRequested);

    // A scripts assembly finished loading (any thread): queues ApplyArrivedScriptAssembly.
    void NotifyScriptAssemblyArrived();

    // Main thread, after every assembly load or swap: records the loaded status and applies the
    // primary world's kept components whose types the assembly registered.
    void ApplyArrivedScriptAssembly(uint32 startedCompiles);

    // The async pipeline's end of a run (pipeline worker thread).
    void OnHotReloadRunCompleted(const HotReloadPipeline::PipelineStats& stats);

    // Delete <assemblies>/Packages[/Editor] dll/pdb files no resolved package
    // module produces. The hot-reload domain loads that directory wholesale, so
    // a removed package's assembly would otherwise keep loading (and keep
    // registering its components) every session. Runs during Initialize (from
    // a fresh resolution, BEFORE the initial domain load) and on each
    // package-set (re)mount; no-op with prebuilt scripts only.
    void PrunePackageAssemblies();
    void PrunePackageAssemblies(const std::unordered_set<std::string>& expectedAssemblyNames);

    // The prebuilt rule for one C# module: with sources it compiles (a declared
    // DLL is ignored, and the log says so); without sources its declared
    // <PrebuiltDir>/<AssemblyName>.dll and .pdb are copied, content-compared,
    // into PackageAssembliesDirectory. Returns false, with an error that states
    // the fix, when the declared DLL is missing, is not a .NET assembly or
    // cannot be copied: the module is then not registered.
    bool ResolvePrebuiltPackageAssembly(const PackageCodeModule& module) const;

    // Replaces the C# modules and the defines that the next compile reads, and watches the modules. Owning thread.
    void StorePackageModules(std::vector<PackageCodeModule> csharpModules, std::vector<std::string> projectDefines);

    /**
     * @brief Handle file change events for hot reloading
     */
    void OnFileChanged(const FileChangeEvent& event);

    /**
     * @brief Subscribe OnFileChanged to .cs/.csproj changes under a directory
     * @return The subscription, or null when the directory is empty
     */
    UniquePtr<FileWatchSubscription> WatchScriptDirectory(const std::filesystem::path& directory);
    // One subscription per folder that holds a file whose change changes the scripts' package
    // restore (ScriptRestoreInputFiles): the csproj's folder and each folder above it that holds one.
    Vector<FileWatchSubscription> WatchScriptsProjectFiles();
    void OnScriptsProjectFileChanged(const FileChangeEvent& event);

    /**
     * @brief Replace the package module subscriptions with one per C# module
     *        root of an Embedded or File package, or none while hot reload is
     *        disabled. Call on the owning thread, never from a watch callback.
     */
    void RewatchPackageModuleRoots();

    /**
     * @brief Start a reload and make it the current one, which Shutdown joins
     */
    void StartTrackedHotReload(const std::filesystem::path& assemblyPath);

    /**
     * @brief Start a reload on the async pipeline or the job system; the caller holds m_HotReloadStartMutex
     * @return Future of the reload; already Cancelled once Shutdown has started
     */
    std::future<HotReloadPipeline::PipelineStats> StartHotReload(const std::filesystem::path& assemblyPath);

    /**
     * @brief Run RecompileAndReload on the job system (async hot reload disabled);
     *        the caller holds m_HotReloadStartMutex
     * @return Future fulfilled with the reload outcome, or the exception it threw
     */
    std::future<HotReloadPipeline::PipelineStats> SubmitSyncHotReload();
    void RunSyncHotReload(std::promise<HotReloadPipeline::PipelineStats>& promise);
    void SetCurrentAsyncFuture(std::future<HotReloadPipeline::PipelineStats> future);

    /**
     * @brief Drop the last reload error and the outcome of a reload that runs or that nobody has read,
     *        for a project change
     */
    void ForgetHotReloadOutcome();

    /**
     * @brief Find all C# project files in scripts directory
     */
    Vector<std::filesystem::path> FindProjectFiles() const;

    /**
     * @brief Execute dotnet build command (CLI fallback), writing to outputDir.
     */
    ScriptCompilationResult ExecuteDotNetBuild(const std::filesystem::path& projectPath,
                                               const std::filesystem::path& outputDir);

    // Shared C# compile unit: compile-server round-trip for `desc` on the pipe
    // for `workspaceRoot` (or `desc.ProjectRoot` when empty), DLL/PDB write to
    // outDir/outDllName (supersede-gated), CLI fallback on projectPath when the
    // server path fails and GE_ALLOW_CLI_FALLBACK is on.
    ScriptCompilationResult CompileCsUnit(const std::filesystem::path& projectPath,
                                          const CompileServerRequestDesc& desc,
                                          const std::filesystem::path& outDir,
                                          const std::string& outDllName,
                                          const std::filesystem::path& workspaceRoot,
                                          const std::atomic<bool>* cancelRequested);

    // Compile every package C# module (topo order); a failed package logs
    // loudly and its dependents are skipped, but project scripts still
    // compile. Failures never flip the overall compile result.
    void CompilePackageModules(const std::atomic<bool>* cancelRequested);

    // Assert-level refusal for compile/generation entry points with prebuilt
    // scripts only (such a run never spawns dotnet or writes csproj files).
    // Returns true when the call must not proceed.
    bool RefuseCompileWithPrebuiltScripts(const char* operation) const;

    // Delete a generated scripts project (+ its .lscache) left inside the scripts
    // root, unless the scripts root is the configured generated-project root;
    // FindProjectFiles would otherwise compile it as a user project. Logs once
    // per removal.
    void RemoveStaleGeneratedProject() const;

    // Content-compared write of the generated csproj for one package module at
    // <packageRoot>/.Cache/ScriptProjects/<AssemblyName>.csproj.
    bool EnsurePackageModuleProject(const PackageCodeModule& module,
                                    std::filesystem::path& outProjectPath) const;

    // Absolute paths of a module's dependency package assemblies (Runtime dir,
    // .Editor-suffixed names in the Editor dir).
    std::vector<std::filesystem::path> PackageDependencyAssemblyPaths(
        const std::vector<std::string>& dependencyAssemblies) const;

    /**
     * @brief Parse MSBuild output for errors and warnings
     */
    void ParseBuildOutput(const String& output, ScriptCompilationResult& result);

    /**
     * @brief Compile the project's scripts on the calling thread, for a host that does not build in the background
     */
    bool TriggerInitialBuild();
    /**
     * @brief Rewrite the engine props and targets of the scripts project (the scripts root's
     *        sources, the engine references) and create the user's csproj when absent, or put
     *        back a missing engine import. Returns the csproj path via outProjectPath.
     */
    bool EnsureAutoProject(std::filesystem::path& outProjectPath) const;

    /**
     * @brief Ensure an auto-generated C# project exists for editor scripts (sources under EditorRoot/Assets).
     *        Returns its path via outProjectPath.
     */
    bool EnsureEditorAutoProject(std::filesystem::path& outProjectPath) const;

    // Compiles the editor scripts when their assembly is missing or of an older script API. Project scripts can
    // reference it, so this goes before their build.
    void BuildMissingOrOldEditorScripts();

    /**
     * @brief Check whether the project scripts directory overlaps the editor scripts directory.
     *
     * Returns true when m_ScriptsDirectory is equal to or a subdirectory of m_EditorScriptsDirectory.
     * When true, project script compilation should be skipped to avoid compiling the same .cs files
     * into both GameEngine.Editor.dll and GameEngine.Scripts.dll.
     */
    bool AreScriptDirectoriesOverlapping() const;

    struct ProjectPaths
    {
        std::filesystem::path WorkspaceRoot;
        std::filesystem::path ScriptsDirectory;
        std::filesystem::path AssembliesDirectory;
        std::filesystem::path GeneratedProjectRoot;
    };

    // Copies all four rebound project paths under m_ProjectPathsMutex.
    ProjectPaths SnapshotProjectPaths() const;

  private:
    // Controls whether an ephemeral .csproj is auto-generated if none are found under the scripts root
    bool m_AutoProjectGenerationEnabled = true;

    // Written by Initialize and Shutdown on the owning thread. Atomic because the
    // watch subscriptions exist before Initialize sets it, so a reload start on
    // a watcher thread reads it concurrently.
    std::atomic<bool> m_Initialized;
    // Rebound together by Initialize and RebindProjectScripts on the owning thread.
    // Every write and every off-thread read holds m_ProjectPathsMutex (a leaf lock).
    mutable std::mutex m_ProjectPathsMutex;
    std::filesystem::path m_WorkspaceRoot;
    std::filesystem::path m_ScriptsDirectory;
    std::filesystem::path m_AssembliesDirectory;
    std::filesystem::path m_GeneratedProjectRoot;
    // ScriptsConfig::prebuiltAssemblyPath: a packaged game's staged assembly or the editor-built
    // assembly of a development Player run. Load exactly this; every compile path is off while set.
    std::filesystem::path m_PrebuiltAssemblyPath;
    // ScriptsConfig::packagedMode: the run is a packaged game. Selects the fix that failure lines state.
    bool m_PackagedGame = false;
    // A packaged game or a prebuilt assembly: compile and generation entry points refuse at
    // assert level while set, so the run never spawns dotnet or writes csproj files.
    bool m_PrebuiltScriptsOnly = false;
    std::filesystem::path m_EditorScriptsDirectory;      // EditorRoot/Assets
    std::filesystem::path m_EditorAssembliesDirectory;   // EditorRoot (next to Editor.exe)
    std::atomic<bool> m_ProjectScriptsOverlap{false};     // True when project dir overlaps editor dir
    CoreCLRHost m_ClrHost;
    // FileWatchingService subscriptions for .cs/.csproj changes; held only while hot reload is enabled.
    UniquePtr<FileWatchSubscription> m_ScriptsWatchSubscription;
    // The scripts csproj and the other restore inputs: a package added in the IDE, on the settings
    // page or in a Directory.Packages.props recompiles.
    Vector<FileWatchSubscription> m_ScriptsProjectWatchSubscriptions;
    UniquePtr<FileWatchSubscription> m_EditorScriptsWatchSubscription;
    // One per watched package C# module root, rebuilt from the module set by
    // StorePackageModules; same lifetime rule as the two handles above.
    std::vector<UniquePtr<FileWatchSubscription>> m_PackageModuleWatchSubscriptions;

    // Written by the setters on the owning thread. Atomic because the watch
    // subscriptions can already exist when they are written (Initialize sets the
    // async flag after SetHotReloadEnabled subscribes, and EngineCore calls the
    // setters again after Initialize), so a change event on a watcher thread
    // reads them concurrently.
    std::atomic<bool> m_HotReloadEnabled;
    std::atomic<bool> m_AsyncHotReloadEnabled;
    bool m_DeferInitialLoad = false;
    Vector<std::filesystem::path> m_LoadedAssemblies;

    // Async hot-reload infrastructure
    // "Script compiles" (cap 1): every C# compile this manager starts off the
    // calling thread is a job of it: the pipeline's compile stage, the
    // package-module retry and the synchronous reload. The
    // compile server serves one connection per workspace at a time, so a
    // second concurrent compile would only wait at its pipe (on Windows, fail
    // there or launch a second host); here it waits in the FIFO instead, and
    // no compile holds a compute worker. Created by Initialize, destroyed by
    // Shutdown after everything that submits to it.
    std::unique_ptr<JobSystem::JobChannel> m_CompileChannel;
    // Created by Initialize before the watch subscriptions, destroyed by Shutdown.
    // A reload start can run on a watcher thread, so StartHotReload reads it only
    // under m_HotReloadStartMutex and after checking m_ShuttingDown, and calls
    // CancelAsyncHotReload from there. Every other reader (CancelAsyncHotReload,
    // IsAsyncHotReloadInProgress, the progress and status getters) takes no
    // lock: it runs on the thread that calls Initialize and Shutdown.
    std::unique_ptr<HotReloadPipeline> m_HotReloadPipeline;
    // Newest reload's future. Written from watcher threads and the main thread and
    // consumed by IsAsyncHotReloadInProgress and Shutdown, so every access holds m_CurrentAsyncFutureMutex.
    mutable std::future<HotReloadPipeline::PipelineStats> m_CurrentAsyncFuture;
    mutable std::mutex m_CurrentAsyncFutureMutex;
    // The last finished reload's failure (GetLastAsyncHotReloadError); guarded by
    // m_CurrentAsyncFutureMutex.
    mutable String m_LastAsyncHotReloadError;

    // Shutdown/lifetime: prevents work from being queued during teardown and allows
    // us to join fire-and-forget tasks that capture `this`.
    std::atomic<bool> m_ShuttingDown{false};

    // Compile-channel jobs of SubmitSyncHotReload and RunCompile not yet
    // terminal; Shutdown waits on each one (a queued one can be cancelled while
    // an older one still runs, so the newest alone does not join them all).
    // Guarded by m_HotReloadStartMutex.
    std::vector<JobSystem::TaskHandle> m_TrackedCompileTasks;
    // Held by every reload start and every RunCompile from its m_ShuttingDown
    // check until its job is submitted and tracked and, for a tracked reload,
    // its future published. Shutdown sets m_ShuttingDown and then takes this
    // mutex, so every start either finished publishing before Shutdown collects
    // what it joins, or refuses.
    std::mutex m_HotReloadStartMutex;

    // Main thread execution queue
    std::queue<std::function<void()>> m_MainThreadTasks;
    std::mutex m_MainThreadTasksMutex;
    // Serialize consumers while allowing a callback to pump this queue again on
    // the same thread; consumers try-lock and bail if another thread is pumping
    // (rationale in ProcessMainThreadTasks). Producers use the queue mutex above.
    std::recursive_mutex m_MainThreadTaskProcessingMutex;
    std::atomic<bool> m_WarnedOffMainThreadPump{false};
    // A MainThread.Post landed since the last pump's drain step. Guarded by
    // m_MainThreadTasksMutex, so it lives and dies with this queue.
    bool m_ManagedPostDrainRequested = false;

    // Compiles that the pipeline started. An arrival from before the newest one leaves the status to it.
    std::atomic<uint32> m_StartedCompiles{0};
    // A scripts assembly is loaded. It stays loaded across RebindProjectScripts until another one replaces it.
    std::atomic<bool> m_HasLoadedScripts{false};

    // ScriptsConfig::disableClr as Initialize received it; the rebind honours it too.
    bool m_ClrDisabled = false;
    // GetScriptAssemblyStatus: the state and the type count of the last arrived assembly.
    std::atomic<ScriptAssemblyState> m_ScriptAssemblyState{ScriptAssemblyState::NotLoaded};
    std::atomic<uint32> m_ScriptTypeCount{0};

    // One-shot package-module compile retry (compile-server cold-start race):
    // queued through the main thread onto the compile channel (the next pipeline tick)
    // instead of silently keeping the previous session's stale package DLLs.
    // Re-armed by a fully successful package compile pass.
    std::atomic<bool> m_PackageModuleRetryScheduled{false};
    JobSystem::TaskHandle m_PackageModuleRetryTask{};

    // RACE CONDITION FIX: Hot-reload state protection
    std::atomic<bool> m_HotReloadCriticalSection{false};
    mutable std::mutex m_HotReloadStateMutex;

    // P1 packages: C# code modules to compile (topo order) + the defines the
    // project scripts compile inherits. Guarded — set from the main thread,
    // read from background compile workers.
    mutable std::mutex m_PackageModulesMutex;
    std::vector<PackageCodeModule> m_PackageCSharpModules;
    std::vector<std::string> m_ProjectPackageDefines;
    std::atomic<uint64> m_PackageCodeModulesRevision{0};

    DISALLOW_COPY_AND_ASSIGN(ScriptManager);
};

} // namespace GameEngine
