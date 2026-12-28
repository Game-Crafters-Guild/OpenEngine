#include "Scripting/ScriptManager.h"
#include "Core/Engine.h"
#include "JobSystem/JobChannel.h"
#include "Scripting/ScriptGeneratorFailures.h"
#include "Scripting/ScriptTargetFramework.h"
#include "Assets/Packages/PackageNativeCache.h"
#include "FileSystem/SharedFileRead.h"
#include "Assets/FileWatchingService.h"
#include "Core/ApplicationPaths.h"
#include "Engine/Build/CancellableShellProcess.h"
#include "Engine/Build/DotnetHost.h"
#include "Editor/EditorIPCClient.h"
#include "Jobs/CompileServerClient.h"
#include "Jobs/CompileServerUtil.h"
#include "Jobs/HotReloadTestHooks.h"
#include "Jobs/IncrementalCompileHints.h"
#include "Jobs/WorkspaceId.h"
#include "Logger/Logger.h"
#include "Platform/Environment.h"
#include "Scripting/PathResolver.h"
#include "Scripting/ScriptPackageRestore.h"
#include "Scripting/ScriptsProjectFile.h"
#include "ScriptBuildInputs.h"
#include "ScriptPackageRestoreInternal.h"
#include "ScriptsProjectFileInternal.h"
#include "Scene/KeptComponentResolver.h"
#include "Types/PathUtils.h"
#include <algorithm>
#include <cassert>
#include <cctype>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <span>
#include <unordered_set>
#include <utility>

#include "Scripting/ScriptingABI.h"

#ifdef _WIN32
#include <libloaderapi.h>
#include <windows.h>
#else
#include <limits.h>
#include <unistd.h>
#endif

#include <chrono>
#include <thread>

namespace GameEngine
{

namespace
{
// The managed MainThread.Post drain, installed once by Scripting.ABI (which lives in the
// default context and never unloads) and shared by every ScriptManager of the process.
std::atomic<ScriptManager::ManagedPostDrain> s_ManagedPostDrain{nullptr};

// A compile that lost to a newer file change reports failure with a message that
// starts with "Compilation superseded" (CompileProject, CompileCsUnit); it is the
// debounce working as designed and must not log as an error. The text of a compile
// error can hold the word too, so only the start counts.
bool IsSupersededCompileResult(const ScriptCompilationResult& result)
{
    return result.errorMessage.starts_with("Compilation superseded");
}

// A reload that was refused before it started.
std::future<HotReloadPipeline::PipelineStats> MakeFinishedReload(HotReloadResult result, const char* message)
{
    std::promise<HotReloadPipeline::PipelineStats> promise;
    HotReloadPipeline::PipelineStats stats;
    stats.success = false;
    stats.result = result;
    stats.errorMessage = message;
    promise.set_value(stats);
    return promise.get_future();
}

uint32 ReadLittleEndian(std::span<const uint8> bytes, size_t offset, size_t width)
{
    uint32 value = 0;
    for (size_t i = 0; i < width; ++i)
        value |= static_cast<uint32>(bytes[offset + i]) << (8 * i);
    return value;
}

// True when bytes are a PE image whose CLI header data directory is present:
// a .NET assembly, as opposed to a native DLL or any other file.
bool IsDotNetAssemblyImage(std::span<const uint8> bytes)
{
    constexpr size_t kPeOffsetField = 0x3C;
    constexpr size_t kCoffHeaderSize = 20;
    constexpr uint32 kPe32Magic = 0x10B;
    constexpr uint32 kPe32PlusMagic = 0x20B;
    constexpr size_t kCliHeaderDirectory = 14;
    constexpr size_t kDataDirectorySize = 8;

    if (bytes.size() < kPeOffsetField + 4 || bytes[0] != 'M' || bytes[1] != 'Z')
        return false;
    const size_t peOffset = ReadLittleEndian(bytes, kPeOffsetField, 4);
    const size_t optionalHeader = peOffset + 4 + kCoffHeaderSize;
    if (optionalHeader + 2 > bytes.size() || bytes[peOffset] != 'P' || bytes[peOffset + 1] != 'E' ||
        bytes[peOffset + 2] != 0 || bytes[peOffset + 3] != 0)
        return false;
    const uint32 magic = ReadLittleEndian(bytes, optionalHeader, 2);
    if (magic != kPe32Magic && magic != kPe32PlusMagic)
        return false;
    // NumberOfRvaAndSizes, then the data directories, follow the fixed part of
    // the optional header (96 bytes for PE32, 112 for PE32+).
    const size_t directories = optionalHeader + (magic == kPe32Magic ? 96 : 112);
    if (directories > bytes.size() ||
        ReadLittleEndian(bytes, directories - 4, 4) <= kCliHeaderDirectory)
        return false;
    const size_t cliEntry = directories + kCliHeaderDirectory * kDataDirectorySize;
    if (cliEntry + kDataDirectorySize > bytes.size())
        return false;
    return ReadLittleEndian(bytes, cliEntry, 4) != 0 && ReadLittleEndian(bytes, cliEntry + 4, 4) != 0;
}

// Writes sourceBytes to destination unless it already holds the same bytes, so
// an unchanged prebuilt assembly is not rewritten on every mount.
bool WriteIfContentDiffers(std::span<const uint8> sourceBytes, const std::filesystem::path& destination,
                           std::string& outError)
{
    ByteBuffer destinationBytes;
    if (ReadFileBytesShared(destination, destinationBytes) && std::ranges::equal(destinationBytes, sourceBytes))
        return true;
    std::error_code ec;
    std::filesystem::create_directories(destination.parent_path(), ec);
    std::ofstream out(destination, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(sourceBytes.data()), static_cast<std::streamsize>(sourceBytes.size()));
    if (!out)
    {
        outError = "cannot write '" + PathToNativeUtf8(destination) + "'";
        return false;
    }
    return true;
}

// Writes `content` unless the file already holds exactly that; false when the write fails.
bool WriteTextIfChanged(const std::filesystem::path& path, const std::string& content)
{
    String existing;
    if (std::filesystem::exists(path) && ReadFileTextShared(path, existing) && existing == content)
        return true;
    std::ofstream of(path, std::ios::binary | std::ios::trunc);
    if (!of)
    {
        Logger::Log::Error("Failed to write the scripts project file '{}'", PathToNativeUtf8(path));
        return false;
    }
    of << content;
    return static_cast<bool>(of);
}

std::filesystem::path PackageAssembliesDirectoryFor(const std::filesystem::path& assembliesDirectory, bool editorKind)
{
    std::filesystem::path directory = assembliesDirectory / "Packages";
    if (editorKind)
        directory /= "Editor";
    return directory;
}
} // namespace

ScriptManager::ScriptManager()
    : m_Initialized(false), m_HotReloadEnabled(false), m_AsyncHotReloadEnabled(false)
{
}

void ScriptManager::SetAutoProjectGenerationEnabled(bool enabled)
{
    m_AutoProjectGenerationEnabled = enabled;
}

ScriptManager::~ScriptManager()
{
    if (m_Initialized)
    {
        Shutdown();
    }
}

bool ScriptManager::Initialize(const ScriptsConfig& config, JobSystem::WorkStealingThreadPool& jobSystem)
{
    if (m_Initialized)
    {
        Logger::Log::Warning("ScriptManager already initialized");
        return true;
    }

    m_ShuttingDown.store(false, std::memory_order_relaxed);

    Logger::Log::Info("Initializing Script Manager");
    Logger::Log::Info("Workspace root: {}", PathToNativeUtf8(config.workspaceRoot));
    Logger::Log::Info("Scripts directory: {}", PathToNativeUtf8(config.scriptsRoot));
    Logger::Log::Info("Assemblies directory: {}", PathToNativeUtf8(config.assembliesRoot));

    {
        std::lock_guard<std::mutex> lock(m_ProjectPathsMutex);
        m_WorkspaceRoot = config.workspaceRoot;
        m_ScriptsDirectory = config.scriptsRoot;
        m_AssembliesDirectory = config.assembliesRoot;
        m_GeneratedProjectRoot = config.generatedProjectRoot;
    }
    Logger::Log::Info("Generated scripts project: {}", PathToNativeUtf8(GeneratedProjectPath()));
    m_AutoProjectGenerationEnabled = config.enableAutoProjectGeneration;
    m_DeferInitialLoad = config.deferInitialLoad;
    m_PrebuiltAssemblyPath = config.prebuiltAssemblyPath;
    m_PackagedGame = config.packagedMode;
    m_PrebuiltScriptsOnly = m_PackagedGame || !m_PrebuiltAssemblyPath.empty();
    // A development run's host names its prebuilt assembly itself (the Player's line).
    if (!m_PrebuiltAssemblyPath.empty() && m_PackagedGame)
        Logger::Log::Info("Packaged mode: prebuilt script assembly '{}' (runtime compilation disabled)",
                          PathToNativeUtf8(m_PrebuiltAssemblyPath));

    // Prebuilt scripts only is a hard override, not a preference: whatever the rest of
    // the config says, a run on a prebuilt assembly never generates projects,
    // never watches sources, never compiles.
    if (m_PrebuiltScriptsOnly)
    {
        if (m_AutoProjectGenerationEnabled)
        {
            Logger::Log::Error(
                "ScriptManager: auto project generation requested with prebuilt scripts — forcing OFF "
                "(a run on a prebuilt script assembly never writes csproj files)");
            m_AutoProjectGenerationEnabled = false;
        }
        m_DeferInitialLoad = false;
    }

    // Route managed main-thread work ([InitializeOnLoad], B5) through this
    // manager's task queue, drained per frame by EngineCore::Update via
    // ProcessMainThreadTasks. Must be wired before CoreBridge initialization so
    // InstallMainThreadPump sees the dispatcher.
    m_ClrHost.SetMainThreadDispatcher([this](std::function<void()> task)
                                      { QueueMainThreadTask(std::move(task)); });

    // Editor scripts live under the install assets root; editor-generated outputs
    // (GameEngine.Editor.csproj + GameEngine.Editor.dll) beside the engine's managed
    // assemblies — except inside a macOS app bundle, which is never written to (a write
    // invalidates its code signature), so they go to the user-writable scripts assemblies
    // directory instead.
    const std::filesystem::path exeDir = ApplicationPaths::GetExecutableDirectory();
    m_EditorScriptsDirectory = ApplicationPaths::GetInstallAssetsRoot();
    m_EditorAssembliesDirectory = exeDir;
    if (!ApplicationPaths::GetBundleResourcesDirectory(exeDir).empty() && !m_AssembliesDirectory.empty())
    {
        m_EditorAssembliesDirectory = m_AssembliesDirectory;
    }

    // Create primary directories if they do not exist yet
    std::error_code ec;
    if (!m_ScriptsDirectory.empty())
    {
        std::filesystem::create_directories(m_ScriptsDirectory, ec);
        if (ec)
        {
            Logger::Log::Warning("Failed to create scripts directory: {} - {}", PathToNativeUtf8(m_ScriptsDirectory), ec.message());
        }
        ec.clear();
    }
    if (!m_AssembliesDirectory.empty())
    {
        std::filesystem::create_directories(m_AssembliesDirectory, ec);
        if (ec)
        {
            Logger::Log::Warning("Failed to create scripts assembly directory: {} - {}", PathToNativeUtf8(m_AssembliesDirectory), ec.message());
        }
        ec.clear();
    }
    if (!m_GeneratedProjectRoot.empty())
    {
        std::filesystem::create_directories(m_GeneratedProjectRoot, ec);
        if (ec)
        {
            Logger::Log::Warning("Failed to create generated project directory: {} - {}", PathToNativeUtf8(m_GeneratedProjectRoot), ec.message());
        }
    }

    // Best-effort: ensure the editor scripts root exists so file watching can be enabled even in dev builds.
    if (!m_EditorScriptsDirectory.empty())
    {
        std::filesystem::create_directories(m_EditorScriptsDirectory, ec);
    }

    // Detect overlapping script directories (F.20): when --project resolves to the
    // editor's own Assets folder, both compilations would include the same .cs files.
    m_ProjectScriptsOverlap.store(AreScriptDirectoriesOverlapping(), std::memory_order_relaxed);
    if (m_ProjectScriptsOverlap.load(std::memory_order_relaxed))
    {
        Logger::Log::Warning(
            "Project scripts directory '{}' overlaps editor scripts directory '{}'. "
            "Project script compilation will be skipped to avoid duplicate hooks. "
            "Use --project to point to a separate project directory.",
            PathToNativeUtf8(m_ScriptsDirectory), PathToNativeUtf8(m_EditorScriptsDirectory));
    }

    // Startup info: auto-generated project toggle
    Logger::Log::Info("Auto project generation is: {}", m_AutoProjectGenerationEnabled ? "ENABLED" : "DISABLED");

    if (!m_PrebuiltScriptsOnly)
        RemoveStaleGeneratedProject();

    // Log resolved critical paths (exe-relative)
    Logger::Log::Info("Executable dir: {}", PathToNativeUtf8(ApplicationPaths::GetExecutableDirectory()));
    Logger::Log::Info("Assemblies dir: {}", PathToNativeUtf8(GetAssembliesDirectory()));
    Logger::Log::Info("Scripts root: {}", PathToNativeUtf8(m_ScriptsDirectory));

    // Ensure ephemeral auto-generated project exists (idempotent)
    if (m_AutoProjectGenerationEnabled)
    {
        std::filesystem::path autoProjPath;
        if (EnsureAutoProject(autoProjPath))
        {
            Logger::Log::Info("Startup: ensured auto-generated scripts project at {}", PathToNativeUtf8(autoProjPath));
        }
    }

    // No .NET SDK probe here (`dotnet --version` is a child process, about 100 ms): each compile
    // calls IsDotnetSdkAvailable() first, and that first call reports a missing SDK with its fix.
    if (!config.disableClr)
    {
        // Initialize CoreCLR host
        std::filesystem::path runtimeConfig = ScriptingPaths::ResolveScriptsRuntimeConfig();
        if (!m_ClrHost.Initialize(runtimeConfig))
        {
            Logger::Log::Warning("Failed to initialize CoreCLR host - C# scripts will not be available");
        }
    }
    else
    {
        Logger::Log::Info("ScriptManager: CLR disabled by config; skipping CoreCLR initialization");
    }

    // Initialize async hot-reload infrastructure
    m_CompileChannel = std::make_unique<JobSystem::JobChannel>(
        jobSystem, JobSystem::JobChannelDesc{.Name = "Script compiles", .MaxRunning = 1});
    m_HotReloadPipeline = std::make_unique<HotReloadPipeline>(jobSystem, *m_CompileChannel);

    // Wire up the compiler so the async pipeline actually recompiles (not just reloads).
    // `mgr` stays valid for every compile: Shutdown destroys the pipeline, which joins
    // each stage it started, before tearing down anything CompileScripts uses. The
    // shutdown flag only skips the Roslyn round-trip for a compile that starts after
    // Shutdown began.
    m_HotReloadPipeline->SetCompilerFactory([this]() -> std::unique_ptr<Jobs::ICompiler>
    {
        struct ScriptManagerCompiler : Jobs::ICompiler
        {
            ScriptManager* mgr;
            std::atomic<bool>* shuttingDown;
            ScriptManagerCompiler(ScriptManager* m, std::atomic<bool>* sd) : mgr(m), shuttingDown(sd) {}
            CompilationResult compile(const String& /*assemblyPath*/, const std::atomic<bool>* cancelRequested) override
            {
                if (shuttingDown->load(std::memory_order_relaxed))
                    return {false, "ScriptManager is shutting down", {}, {"Compilation aborted: shutdown in progress"}};
                // Superseded before the compile started — skip the Roslyn
                // round-trip entirely. The token is also threaded through
                // CompileScripts/CompileProject: once running, the compile
                // finishes (F12), and CompileProject's pre-write check is what
                // keeps its stale DLL off the disk.
                if (cancelRequested && cancelRequested->load(std::memory_order_relaxed))
                    return {false, "Compilation superseded before start", {}, {"Compilation aborted: superseded by newer change"}};
                mgr->m_StartedCompiles.fetch_add(1);
                mgr->m_ScriptAssemblyState.store(ScriptAssemblyState::Building);
                auto r = mgr->CompileScripts(cancelRequested);
                CompilationResult cr;
                cr.success = r.success;
                cr.output = r.errorMessage;
                cr.warnings = r.warnings;
                if (!r.success && !r.errorMessage.empty())
                    cr.errors.push_back(r.errorMessage);
                return cr;
            }
        };
        return std::make_unique<ScriptManagerCompiler>(this, &m_ShuttingDown);
    });

    m_HotReloadPipeline->SetRunCompletedCallback([this](const HotReloadPipeline::PipelineStats& stats)
                                                 { OnHotReloadRunCompleted(stats); });

    Logger::Log::Info("Async hot-reload infrastructure initialized");

    // Apply initial hot-reload configuration (never with prebuilt scripts only: nothing
    // to watch, nothing to recompile).
    SetHotReloadEnabled(!m_PrebuiltScriptsOnly && config.enableHotReload);
    SetAsyncHotReloadEnabled(!m_PrebuiltScriptsOnly && config.enableAsyncHotReload);

    // The managed hot-reload domain loads every DLL under
    // <assemblies>/Packages[/Editor] wholesale as part of the initial script
    // assembly load below, but package code modules are registered only later
    // (the app mounts packages after engine init). Prune against a fresh
    // resolution NOW — otherwise a removed package's stale assembly loads for
    // one more session before the SetPackageCodeModules prune takes effect.
    if (!m_PrebuiltScriptsOnly && !m_WorkspaceRoot.empty())
    {
        const PackageResolution resolution = PackageResolver::Resolve(m_WorkspaceRoot);
        // The build at open can compile before the packages mount. Their C# modules come with the mount, which reloads.
        StorePackageModules({}, CollectAllPackageDefines(resolution));
        std::error_code packagesEc;
        if (std::filesystem::is_directory(PackageAssembliesDirectory(/*editorKind=*/false), packagesEc))
        {
            // editorContext=true yields the superset (runtime + ".Editor"
            // assemblies): dev editor and dev player share ScriptAssemblies/,
            // so the prune must never treat editor-kind outputs as stale.
            std::unordered_set<std::string> expectedPackageAssemblies;
            for (const PackageCodeModule& module :
                 CollectPackageCodeModules(resolution, /*editorContext=*/true))
            {
                if (module.Lang == PackageModuleRecord::ModuleLang::CSharp)
                    expectedPackageAssemblies.insert(module.AssemblyName);
            }
            PrunePackageAssemblies(expectedPackageAssemblies);
        }
    }

    m_ClrDisabled = config.disableClr;
    // Before the load: the build at open compiles on a worker, and a compile refuses to run before this.
    m_Initialized = true;
    const bool lastBuildLoaded = LoadInitialScriptAssembly(m_DeferInitialLoad);

    // Drain managed main-thread work queued by the initial load NOW, while we
    // are still on the main thread. The per-frame pump (EngineCore::Update)
    // does not run until the whole app finishes initializing, so without this
    // the managed watchdog fires after 3s and steals the first
    // [InitializeOnLoad] batch onto a thread-pool thread (logged as a pump
    // fallback that reads like an error).
    (void)ProcessMainThreadTasks();

    // After the drain: a pump runs one task at a time while a reload is in progress.
    if (m_DeferInitialLoad)
        StartOpenBuild(lastBuildLoaded);

    Logger::Log::Info("Script Manager initialized successfully");
    return true;
}

namespace
{
// A development Player run never compiles scripts, so the fix is a build in the editor.
void LogDevelopmentScriptsNotLoaded(const std::filesystem::path& assembly, std::string_view reason)
{
    Logger::Log::Error("C# scripts in '{}' did not load: {}. Open the project in the editor so that it builds "
                       "the scripts again, then start the Player again",
                       PathToNativeUtf8(assembly), reason);
}

// False for a file that is missing, holds no code, or was built by an older engine: it can name types that the script API
// no longer has, and then fails when its types are read, and it has the code of the older generator.
bool IsLoadableScriptsAssembly(const std::filesystem::path& assembly, const std::filesystem::path& engineManagedDirectory)
{
    ByteBuffer data;
    if (!ReadFileBytesShared(assembly, data))
        return false;
    const std::string_view view(reinterpret_cast<const char*>(data.Data()), data.Size());
    if (view.find("ReferenceAssembly") != std::string_view::npos)
    {
        Logger::Log::Warning("Found existing Scripts assembly marked as ReferenceAssembly ({} bytes). Will rebuild.", data.Size());
        return false;
    }
    if (ScriptingPaths::IsBuiltByOlderEngine(assembly, engineManagedDirectory))
    {
        Logger::Log::Warning("An older engine built the scripts assembly. It is built again.");
        return false;
    }
    return true;
}
} // namespace

bool ScriptManager::LoadInitialScriptAssembly(bool buildInBackground)
{
    const std::filesystem::path engineManagedDir = ScriptingPaths::ResolveEngineManagedDirectory();
    if (!m_ClrDisabled && m_PrebuiltScriptsOnly && m_PrebuiltAssemblyPath.empty())
    {
        // Positive packaged signal but nothing staged to load: an incomplete
        // package. Never fall through to the dev compile pipeline.
        Logger::Log::Error(
            "Packaged mode with no staged script assembly configured — the game's C# scripts "
            "will not run (repackage the game or fix game.config scriptAssemblyPath)");
        m_ScriptAssemblyState.store(ScriptAssemblyState::Failed);
    }
    else if (!m_ClrDisabled && !m_PrebuiltAssemblyPath.empty())
    {
        // The prebuilt assembly is the only script source: a packaged game's staged assembly, or
        // the editor-built assembly of a development Player run. No project generation and no
        // build: load it or fail with a line that states the fix.
        std::error_code prebuiltEc;
        if (!std::filesystem::exists(m_PrebuiltAssemblyPath, prebuiltEc))
        {
            if (m_PackagedGame)
                Logger::Log::Error(
                    "Packaged script assembly missing: '{}' — the game's C# scripts will not run "
                    "(the package is incomplete; repackage the game)",
                    PathToNativeUtf8(m_PrebuiltAssemblyPath));
            else
                LogDevelopmentScriptsNotLoaded(m_PrebuiltAssemblyPath, "the file is missing");
            m_ScriptAssemblyState.store(ScriptAssemblyState::Failed);
        }
        else
        {
            // The editor rebuilds a stale assembly; a development Player run can only say so.
            if (!m_PackagedGame && ScriptingPaths::IsBuiltByOlderEngine(m_PrebuiltAssemblyPath, engineManagedDir))
                Logger::Log::Warning(
                    "C# scripts in '{}' were built against an older engine and can fail to load. Open the "
                    "project in the editor so that it builds the scripts again, then start the Player again",
                    PathToNativeUtf8(m_PrebuiltAssemblyPath));
            if (!LoadScriptAssembly(m_PrebuiltAssemblyPath))
            {
                if (m_PackagedGame)
                    Logger::Log::Error("Failed to load packaged script assembly '{}' (repackage the game)",
                                       PathToNativeUtf8(m_PrebuiltAssemblyPath));
                else
                    LogDevelopmentScriptsNotLoaded(m_PrebuiltAssemblyPath, "the load failed");
                m_ScriptAssemblyState.store(ScriptAssemblyState::Failed);
            }
        }
    }
    else if (!m_ClrDisabled)
    {
        // Without a last build the reload pipeline loads the first scripts, and it does not start the bridge.
        // [InitializeOnLoad] methods would then run on a thread-pool thread beside the renderer.
        const std::filesystem::path coreBridge = ScriptingPaths::ResolveCoreBridgeDll();
        if (m_ClrHost.IsInitialized() && !coreBridge.empty())
            (void)m_ClrHost.InitializeCoreBridge(coreBridge);

        // The build in the background compiles the editor scripts too; each start writes their project again for an IDE.
        std::filesystem::path editorProject;
        if (buildInBackground)
            (void)EnsureEditorAutoProject(editorProject);
        else
            BuildMissingOrOldEditorScripts();

        const std::filesystem::path assemblyPath = GetScriptsAssemblyPath();
        if (IsLoadableScriptsAssembly(assemblyPath, engineManagedDir))
        {
            if (LoadScriptAssembly(assemblyPath))
                return true;
            Logger::Log::Warning("Failed to load initial Scripts assembly - will attempt a rebuild.");
        }
        if (buildInBackground)
            return false;
        // A project folder that overlaps the editor's is not walked: TriggerInitialBuild skips its build.
        if (!m_ProjectScriptsOverlap.load(std::memory_order_relaxed) &&
            !NeedsOpenBuild(assemblyPath, /*lastBuildLoaded=*/false, m_HasLoadedScripts.load()))
        {
            m_ScriptAssemblyState.store(ScriptAssemblyState::Loaded);
            return true;
        }
        if (!TriggerInitialBuild())
        {
            Logger::Log::Debug("Initial build failed or skipped - assembly will be built on first hot-reload");
            m_ScriptAssemblyState.store(ScriptAssemblyState::Failed);
            return false;
        }
        if (!std::filesystem::exists(assemblyPath) || !LoadScriptAssembly(assemblyPath))
        {
            Logger::Log::Warning("Failed to load Scripts assembly after initial build");
            m_ScriptAssemblyState.store(ScriptAssemblyState::Failed);
            return false;
        }
        return true;
    }
    else
    {
        Logger::Log::Info("ScriptManager: CLR disabled by config; skipping initial scripts load/build");
    }
    return false;
}

void ScriptManager::StartOpenBuild(bool lastBuildLoaded)
{
    // A project folder that overlaps the editor's scripts has no assembly of its own: a run would end as failed.
    if (m_ClrDisabled || m_ProjectScriptsOverlap.load(std::memory_order_relaxed))
        return;
    const std::filesystem::path assembly = GetScriptsAssemblyPath();
    // The scripts of the project that was open before stay loaded until the assembly of this one replaces them.
    const bool otherScriptsLoaded = !lastBuildLoaded && m_HasLoadedScripts.load();
    const auto isNeeded = [this, assembly, lastBuildLoaded, otherScriptsLoaded]
    { return NeedsOpenBuild(assembly, lastBuildLoaded, otherScriptsLoaded); };
    std::lock_guard<std::mutex> lock(m_HotReloadStartMutex);
    SetCurrentAsyncFuture(m_HotReloadPipeline->ExecuteAsync(assembly, isNeeded));
}

bool ScriptManager::NeedsOpenBuild(const std::filesystem::path& assembly, bool lastBuildLoaded, bool otherScriptsLoaded) const
{
    const ScriptBuildInputs inputs = ReadBuildInputs();
    if (lastBuildLoaded)
        return !IsBuiltFrom(assembly, inputs);
    // A project without C# scripts has no assembly, and needs no .NET SDK to play.
    std::error_code ec;
    return inputs.SourceCount > 0 || otherScriptsLoaded || std::filesystem::exists(assembly, ec);
}

ScriptBuildInputs ScriptManager::ReadBuildInputs() const
{
    std::vector<std::filesystem::path> files = ScriptRestoreInputFiles(GeneratedProjectPath());
    // The engine writes these two again when the packages of the project mount, so their write times say nothing.
    std::erase_if(files, [](const std::filesystem::path& file)
                  { return file.filename() == ScriptsProjectFile::kEnginePropsFileName ||
                           file.filename() == ScriptsProjectFile::kEngineTargetsFileName; });
    files.push_back(ScriptingPaths::ResolveEngineManagedDirectory() / ScriptingPaths::kScriptingAbiAssemblyFileName);
    std::vector<std::string> defines;
    {
        std::lock_guard<std::mutex> lock(m_PackageModulesMutex);
        defines = m_ProjectPackageDefines;
    }
    return ReadScriptBuildInputs(GetScriptsDirectory(), files, defines);
}

ScriptAssemblyStatus ScriptManager::GetScriptAssemblyStatus() const
{
#if GE_ENABLE_SCRIPTING
    return {m_ScriptAssemblyState.load(), m_ScriptTypeCount.load()};
#else
    return {ScriptAssemblyState::Disabled, 0};
#endif
}

void ScriptManager::NotifyScriptAssemblyArrived()
{
    m_HasLoadedScripts.store(true);
    QueueMainThreadTask([this, startedCompiles = m_StartedCompiles.load()]() { ApplyArrivedScriptAssembly(startedCompiles); });
}

void ScriptManager::ApplyArrivedScriptAssembly(uint32 startedCompiles)
{
    m_ScriptTypeCount.store(m_ClrHost.GetCurrentScriptTypeCount());
    // An open keeps the main thread busy, so the build at open can run or have failed before the last build is applied
    // here. The status belongs to the newer compile.
    if (m_StartedCompiles.load() == startedCompiles)
        m_ScriptAssemblyState.store(ScriptAssemblyState::Loaded);
    // A scene that loaded before these types registered kept their components aside.
    if (ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld())
        (void)Scene::ResolveKeptComponents(*world);
}

void ScriptManager::OnHotReloadRunCompleted(const HotReloadPipeline::PipelineStats& stats)
{
    if (stats.result == HotReloadResult::AlreadyCurrent)
        m_ScriptAssemblyState.store(ScriptAssemblyState::Loaded);
    else if (stats.success)
        NotifyScriptAssemblyArrived();
    else if (!IsCancellation(stats.result))
        m_ScriptAssemblyState.store(ScriptAssemblyState::Failed);
}

void ScriptManager::SetNativeLibraryPath(const std::filesystem::path& nativeLibraryPath)
{
    m_ClrHost.SetNativeLibraryOverride(PathToNativeUtf8(nativeLibraryPath));
}

bool ScriptManager::RebindProjectScripts(const ScriptsConfig& newConfig)
{
    if (!m_Initialized)
    {
        Logger::Log::Warning("ScriptManager::RebindProjectScripts called while not initialized");
        return false;
    }

    Logger::Log::Info("ScriptManager: rebinding project scripts to '{}'", PathToNativeUtf8(newConfig.scriptsRoot));

    // 1. Stop watching the old project scripts directory and project file.
    m_ScriptsWatchSubscription.reset();
    m_ScriptsProjectWatchSubscriptions.clear();

    // 2. Cancel any in-progress async hot reload.
    if (IsAsyncHotReloadInProgress())
    {
        CancelAsyncHotReload();
    }
    ForgetHotReloadOutcome();

    // 3. Update project-specific paths. No assembly of the new project is loaded yet.
    m_ScriptAssemblyState.store(ScriptAssemblyState::NotLoaded);
    m_ScriptTypeCount.store(0);
    {
        std::lock_guard<std::mutex> lock(m_ProjectPathsMutex);
        m_WorkspaceRoot = newConfig.workspaceRoot;
        m_ScriptsDirectory = newConfig.scriptsRoot;
        m_AssembliesDirectory = newConfig.assembliesRoot;
        m_GeneratedProjectRoot = newConfig.generatedProjectRoot;
    }

    // 4. Create directories if missing.
    std::error_code ec;
    if (!m_ScriptsDirectory.empty())
        std::filesystem::create_directories(m_ScriptsDirectory, ec);
    if (!m_AssembliesDirectory.empty())
        std::filesystem::create_directories(m_AssembliesDirectory, ec);
    if (!m_GeneratedProjectRoot.empty())
        std::filesystem::create_directories(m_GeneratedProjectRoot, ec);

    // 5. Re-check overlap after rebinding paths.
    m_ProjectScriptsOverlap.store(AreScriptDirectoriesOverlapping(), std::memory_order_relaxed);
    if (m_ProjectScriptsOverlap.load(std::memory_order_relaxed))
    {
        Logger::Log::Warning(
            "Project scripts directory '{}' overlaps editor scripts directory '{}'. "
            "Project script compilation will be skipped.",
            PathToNativeUtf8(m_ScriptsDirectory), PathToNativeUtf8(m_EditorScriptsDirectory));
    }

    // 6. Re-generate .csproj for new location if auto-generation is enabled. The project before leaves no package in it.
    if (!m_PrebuiltScriptsOnly)
    {
        StorePackageModules({}, CollectAllPackageDefines(PackageResolver::Resolve(newConfig.workspaceRoot)));
        RemoveStaleGeneratedProject();
    }
    if (m_AutoProjectGenerationEnabled)
    {
        std::filesystem::path autoProjectPath;
        (void)EnsureAutoProject(autoProjectPath);
    }

    // 7. Watch the new project scripts directory.
    if (m_HotReloadEnabled && !m_ScriptsDirectory.empty())
    {
        m_ScriptsWatchSubscription = WatchScriptDirectory(m_ScriptsDirectory);
        m_ScriptsProjectWatchSubscriptions = WatchScriptsProjectFiles();
        Logger::Log::Info("ScriptManager: project script watcher restarted for '{}'", PathToNativeUtf8(m_ScriptsDirectory));
    }

    // 8. Load and build the new project's scripts the way Initialize does for the startup project's. A host that reloads
    // in the background does not wait here either.
    const bool buildInBackground = m_DeferInitialLoad || m_AsyncHotReloadEnabled.load();
    const bool lastBuildLoaded = LoadInitialScriptAssembly(buildInBackground);
    if (buildInBackground)
        StartOpenBuild(lastBuildLoaded);

    Logger::Log::Info("ScriptManager: project scripts rebound successfully");
    return true;
}

void ScriptManager::Shutdown()
{
    // Posts queued at quit are discarded, not run. EngineCore has already closed its post
    // gate, so no post lands after this.
    {
        std::lock_guard<std::mutex> lock(m_MainThreadTasksMutex);
        m_ManagedPostDrainRequested = false;
    }
    if (const ManagedPostDrain drain = s_ManagedPostDrain.load(std::memory_order_acquire))
    {
        drain(0);
    }

    if (!m_Initialized)
    {
        return;
    }

    Logger::Log::Info("Shutting down Script Manager");

    // Prevent any new background work from being queued during teardown.
    m_ShuttingDown.store(true, std::memory_order_relaxed);

    // Unsubscribe from file watching first so no new change starts a reload.
    m_ScriptsWatchSubscription.reset();
    m_ScriptsProjectWatchSubscriptions.clear();
    m_EditorScriptsWatchSubscription.reset();
    m_PackageModuleWatchSubscriptions.clear();

    // The unsubscribes above waited for running OnFileChanged calls, but other threads can
    // still start a reload. Under this lock, each reload start has published its task
    // handle (joined below) or sees m_ShuttingDown and refuses.
    std::vector<JobSystem::TaskHandle> trackedCompileTasks;
    {
        std::lock_guard<std::mutex> lock(m_HotReloadStartMutex);
        trackedCompileTasks = std::exchange(m_TrackedCompileTasks, {});
    }

    // CRITICAL: Cancel and wait for async operations to complete
    Logger::Log::Info("Cancelling async hot-reload operations...");
    CancelAsyncHotReload();

    // Wait for the in-progress hot reload's result. A cancelled pipeline run resolves as
    // soon as it sees the token, and destroying the pipeline below joins its stage tasks;
    // the task of a synchronous reload is joined below.
    std::future<HotReloadPipeline::PipelineStats> currentAsyncFuture;
    {
        std::lock_guard<std::mutex> lock(m_CurrentAsyncFutureMutex);
        currentAsyncFuture = std::move(m_CurrentAsyncFuture);
    }
    if (currentAsyncFuture.valid())
    {
        Logger::Log::Info("Waiting for async hot-reload to complete...");
        try
        {
            auto stats = currentAsyncFuture.get();
            Logger::Log::Info("Async hot-reload completed during shutdown: {}", stats.success ? "SUCCESS" : "FAILED");
            if (!stats.success && !stats.errorMessage.empty())
            {
                Logger::Log::Warning("Async hot-reload shutdown status: {}", stats.errorMessage);
            }
        }
        catch (const std::exception& e)
        {
            Logger::Log::Warning("Exception while waiting for async hot-reload completion: {}", e.what());
        }
        catch (...)
        {
            Logger::Log::Warning("Unknown exception while waiting for async hot-reload completion");
        }
    }

    // Wait for every synchronous reload submitted by SubmitSyncHotReload and every compile
    // queued by RunCompile: a running build pipeline compile calls back into this manager.
    for (JobSystem::TaskHandle& trackedCompileTask : trackedCompileTasks)
        trackedCompileTask.Wait();

    // Same for a scheduled package-module compile retry.
    if (m_PackageModuleRetryTask.IsValid() && !m_PackageModuleRetryTask.IsDone())
        m_PackageModuleRetryTask.Wait();
    m_PackageModuleRetryTask = JobSystem::TaskHandle{};

    // CRITICAL: Shutdown async infrastructure in correct order
    Logger::Log::Info("Shutting down async infrastructure...");
    // Blocks until every stage the pipeline started has finished: a compile stage that
    // was already running holds `this` and must end before CoreCLR and the loaded
    // assemblies go away.
    if (m_HotReloadPipeline)
    {
        m_HotReloadPipeline.reset();
    }
    // Every job of the channel (the tracked reloads and RunCompile jobs, the package-module retry, the pipeline's
    // stages) has been waited on above; the channel goes before the pool it is registered with.
    m_CompileChannel.reset();

    // No compile can start any more: stop the compile servers this process launched.
    CompileServerClient::StopStartedServers();

    // Shutdown CoreCLR
    m_ClrHost.Shutdown();

    m_LoadedAssemblies.clear();

    m_Initialized = false;
    Logger::Log::Info("Script Manager shutdown complete");
}

bool ScriptManager::RefuseCompileWithPrebuiltScripts(const char* operation) const
{
    if (!m_PrebuiltScriptsOnly)
        return false;
    // A run on a prebuilt assembly never compiles: a packaged game has no sources and no toolchain,
    // and a development Player run uses what the editor built. A compile or project-generation
    // path that gets here is an engine bug, not a recoverable state.
    Logger::Log::Critical(
        "ScriptManager: {} attempted with prebuilt scripts — a run on a prebuilt script assembly "
        "never compiles or generates projects (engine bug; the prebuilt assembly is authoritative)",
        operation);
    assert(false && "ScriptManager compile/generation path reached with prebuilt scripts");
    return true;
}

ScriptCompilationResult ScriptManager::CompileScripts(const std::atomic<bool>* cancelRequested)
{
    if (!m_Initialized)
    {
        return {false, "", "Script manager not initialized", {}};
    }

    // A run on a prebuilt assembly never compiles: the assembly loaded at Initialize is the only
    // script source. This is a benign skip, not the assert-level refusal: a stray reload request
    // from the pipeline must not stop the run.
    if (m_PrebuiltScriptsOnly)
    {
        return {true, "", "Prebuilt scripts only, compilation disabled", {}};
    }

    Logger::Log::Info("Compiling all scripts");

    // P1 packages: compile package C# modules (dependency-topo order) FIRST —
    // they feed the PROJECT assembly, not the editor one, so they must not be
    // gated on the editor-scripts result (a transient editor compile failure,
    // e.g. a compile-server connect race on first open, used to leave every
    // package uncompiled until the next pipeline run). A failed package logs
    // loudly and is skipped (with its dependents); it never blocks anything else.
    CompilePackageModules(cancelRequested);

    // Editor scripts assembly (EditorRoot/Assets -> GameEngine.Editor.dll).
    // A failed editor compile must NOT derail the rest of the chain: the
    // hot-reload swap consumes the PROJECT assembly, and an editor failure
    // just leaves the previously loaded editor scripts in place. Report it
    // loudly, carry its diagnostics on the result, and keep going. Supersede
    // stays an early-out — a newer pipeline run is already queued behind
    // this one, so finishing the stale run is pure waste.
    ScriptCompilationResult editorRes{true, "", "", {}};
    std::filesystem::path editorAutoProject;
    if (EnsureEditorAutoProject(editorAutoProject))
    {
        editorRes = CompileProject(editorAutoProject, cancelRequested);
        if (!editorRes.success)
        {
            // Supersede is the debounce working as designed (a newer change arrived
            // before this compile started), not a failure worth an ERROR.
            if (IsSupersededCompileResult(editorRes))
            {
                Logger::Log::Info("Editor scripts compilation superseded by a newer change: {}", editorRes.errorMessage);
                return editorRes;
            }
            Logger::Log::Error("Editor scripts compilation failed (package/project compiles continue): {}",
                               editorRes.errorMessage);
        }
    }

    // Skip project scripts when directories overlap (F.20) — editor compilation already covers them.
    if (m_ProjectScriptsOverlap.load(std::memory_order_relaxed))
    {
        // Overlap means the editor compile IS the project compile, so its
        // failure is the chain's failure.
        if (!editorRes.success)
            return editorRes;
        Logger::Log::Info("Skipping project script compilation (directory overlaps editor scripts)");
        return {true, "", "Project scripts skipped (overlapping editor directory)", {}};
    }

    // Editor diagnostics ride along as warnings: overall success tracks the
    // project chain (the assembly the reload swap consumes), while the editor
    // failure stays visible to result consumers and the log.
    ScriptCompilationResult overallResult{true, "", "", {}};
    overallResult.warnings.insert(overallResult.warnings.end(),
                                  editorRes.warnings.begin(),
                                  editorRes.warnings.end());
    if (!editorRes.success)
    {
        overallResult.warnings.push_back(
            "Editor scripts compilation failed: " + editorRes.errorMessage);
    }

    Vector<std::filesystem::path> projectFiles = FindProjectFiles();
    std::filesystem::path autoProject;
    if (projectFiles.empty())
    {
        if (!m_AutoProjectGenerationEnabled)
        {
            Logger::Log::Info("No C# project files found and auto-generation is disabled; skipping compilation");
            overallResult.errorMessage = "No projects to compile (auto-generation disabled)";
            return overallResult;
        }
        if (EnsureAutoProject(autoProject))
        {
            projectFiles.push_back(autoProject);
        }
        else
        {
            overallResult.errorMessage = "No projects to compile (failed to auto-generate project)";
            return overallResult;
        }
    }

    ScriptCompilationResult projectResult = CompileProjectScripts(projectFiles, cancelRequested);
    projectResult.warnings.insert(projectResult.warnings.begin(), overallResult.warnings.begin(),
                                  overallResult.warnings.end());
    return projectResult;
}

// Default to CompileServer; allow opt-out via GE_DISABLE_COMPILE_SERVER.
static bool DisableCompileServer()
{
    return Platform::EnvironmentSwitchEnabled("GE_DISABLE_COMPILE_SERVER", false);
}

ScriptCompilationResult ScriptManager::CompileProjectScripts(const Vector<std::filesystem::path>& projectFiles,
                                                             const std::atomic<bool>* cancelRequested)
{
    // Read before the compile: when a script changes while the compile runs, the next open compiles again.
    const ScriptBuildInputs inputs = ReadBuildInputs();
    const std::filesystem::path assembly = GetScriptsAssemblyPath();
    ScriptCompilationResult overallResult{true, "", "", {}};
    for (const std::filesystem::path& projectPath : projectFiles)
    {
        const ScriptCompilationResult result = CompileProject(projectPath, cancelRequested);
        if (!result.success)
        {
            overallResult.success = false;
            overallResult.errorMessage += result.errorMessage + "\n";
        }
        overallResult.warnings.insert(overallResult.warnings.end(), result.warnings.begin(), result.warnings.end());
    }
    // The bound project can change while the compile runs. The inputs then belong to the old one.
    if (overallResult.success && GetScriptsAssemblyPath() == assembly)
        RecordBuildInputs(assembly, inputs);
    return overallResult;
}

ScriptCompilationResult ScriptManager::CompileProject(const std::filesystem::path& projectPath, const std::atomic<bool>* cancelRequested)
{
    if (RefuseCompileWithPrebuiltScripts("CompileProject"))
    {
        return {false, "", "Prebuilt scripts only: compilation disabled", {}};
    }

    if (!IsDotnetSdkAvailable())
    {
        return {false, "", "the .NET SDK was not found. Install it or set DOTNET_ROOT, then start the editor again", {}};
    }

    // Superseded before this project's compile started — skip the server
    // round-trip (and, on the CLI path, the dotnet-driven DLL write) entirely.
    if (cancelRequested && cancelRequested->load(std::memory_order_relaxed))
    {
        return {false, "", "Compilation superseded before start", {}};
    }

    Logger::Log::Info("Compiling project: {}", PathToNativeUtf8(projectPath));

    const bool isEditorProject = (projectPath.filename() == "GameEngine.Editor.csproj");
    const ProjectPaths paths = SnapshotProjectPaths();
    const std::filesystem::path outDir = isEditorProject ? m_EditorAssembliesDirectory : paths.AssembliesDirectory;

    if (DisableCompileServer())
    {
        Logger::Log::Info("CompileServer disabled via GE_DISABLE_COMPILE_SERVER; using dotnet CLI");
        return ExecuteDotNetBuild(projectPath, outDir);
    }

    CompileServerRequestDesc desc;
    desc.ProjectRoot = projectPath.parent_path();
    // Assembly identity for the generated project names; a user-authored csproj
    // keeps the server default (its output still lands as GameEngine.Scripts.dll).
    {
        const std::string file = PathToUtf8(projectPath.filename());
        if (file == "GameEngine.Scripts.csproj")
            desc.AssemblyName = "GameEngine.Scripts";
        else if (file == "GameEngine.Editor.csproj")
            desc.AssemblyName = "GameEngine.Editor";
    }
#ifdef NDEBUG
    desc.Config = "Release";
#endif
    desc.EngineBinDir = ScriptingPaths::ResolveEngineManagedDirectory();
    // Only user-authored sources from the relevant scripts root (never the
    // csproj dir — obj/bin churn).
    desc.SourceRoots = {isEditorProject ? m_EditorScriptsDirectory : paths.ScriptsDirectory};

    // P1 packages: the PROJECT scripts compile references every package runtime
    // assembly that exists (compiled just before in CompileScripts) and inherits
    // the union of enabled-package defines, so game code can consume package
    // types and `#if GE_PACKAGE_OCEAN_PACK`. Editor-kind package assemblies are deliberately
    // NOT referenced — GameEngine.Scripts.dll must load in the Player, where they
    // never exist. The editor scripts assembly predates packages and stays clean.
    if (!isEditorProject)
    {
        std::lock_guard<std::mutex> lock(m_PackageModulesMutex);
        desc.Defines = m_ProjectPackageDefines;
        const std::filesystem::path runtimeDir =
            PackageAssembliesDirectoryFor(paths.AssembliesDirectory, /*editorKind=*/false);
        for (const PackageCodeModule& module : m_PackageCSharpModules)
        {
            if (module.Kind != PackageModuleRecord::ModuleKind::Runtime)
                continue;
            std::error_code ec;
            const std::filesystem::path dll = runtimeDir / (module.AssemblyName + ".dll");
            if (std::filesystem::exists(dll, ec))
                desc.References.push_back(dll);
        }
    }
    // The project's NuGet packages: restored from the user's csproj and referenced from the
    // Dependencies folder the scripts' dependency context loads.
    if (projectPath.filename() == GeneratedProjectPathFor({}).filename())
    {
        std::string engineBinDir = PathToUtf8(desc.EngineBinDir);
        if (!engineBinDir.empty() && engineBinDir.back() != '/')
            engineBinDir += '/';
        const ScriptPackageRestoreResult packages = RestoreScriptPackages(
            projectPath, outDir / ScriptingPaths::kScriptDependenciesFolderName, engineBinDir, cancelRequested);
        for (const std::string& warning : packages.Warnings)
            Logger::Log::Warning("{}", warning);
        if (!packages.Success)
        {
            if (packages.Stopped)
                Logger::Log::Info("{}", packages.Error);
            else
                Logger::Log::Error("{}", packages.Error);
            return {false, "", packages.Error, {}};
        }
        desc.References.insert(desc.References.end(), packages.StagedAssemblies.begin(),
                               packages.StagedAssemblies.end());
    }

    const std::string outDllName =
        isEditorProject ? "GameEngine.Editor.dll" : std::string(ScriptingPaths::kScriptsAssemblyFileName);
    return CompileCsUnit(projectPath, desc, outDir, outDllName, paths.WorkspaceRoot, cancelRequested);
}

ScriptCompilationResult ScriptManager::CompileCsUnit(const std::filesystem::path& projectPath,
                                                     const CompileServerRequestDesc& desc,
                                                     const std::filesystem::path& outDir,
                                                     const std::string& outDllName,
                                                     const std::filesystem::path& workspaceRoot,
                                                     const std::atomic<bool>* cancelRequested)
{
    // IMPORTANT: The pipe name must be stable per *workspace*, not per-project directory.
    // Otherwise we accidentally spawn multiple compile servers for nested projects
    // (e.g., <exe>/GameEngine.Editor.csproj vs <Workspace>/GameEngine.Scripts.csproj),
    // which causes long connection timeouts and stalls during Editor startup.
    const std::filesystem::path pipeRoot = workspaceRoot.empty() ? desc.ProjectRoot : workspaceRoot;
    const std::string pipeName = ComputeCompileServerPipeName(pipeRoot);
    const std::string json = BuildCompileServerRequestJson(desc);

    // Test seam: same transport injection point as CompileServerCompiler.
    std::unique_ptr<IHotReloadTransport> transport;
    if (auto transportFactory = GetCompileServerTransportFactoryForTests())
    {
        transport = transportFactory(pipeName);
    }
    CompileServerClient client(std::move(transport), pipeName);
    CompileServerResponse resp;
    if (client.Compile(json, resp) && resp.Success)
    {
        if (!resp.AssemblyBytes.empty())
        {
            // Superseded while the server round-trip was in flight: the
            // newer compile owns the output path now. Same gate as
            // CompileServerCompiler::compile — the check and the write
            // share one critical section so a check that narrowly passed
            // cannot land its write after (or torn-interleaved with) the
            // newer DLL. The shared mutex also orders this write with a
            // synchronous compile on another thread.
            std::lock_guard<std::mutex> writeLock(Jobs::AssemblyOutputWriteMutex());

            if (cancelRequested && cancelRequested->load(std::memory_order_relaxed))
            {
                return {false, PathToNativeUtf8(outDir), "Compilation superseded; output write skipped", {}};
            }

            std::filesystem::create_directories(outDir);
            std::ofstream of(outDir / outDllName, std::ios::binary);
            of.write(reinterpret_cast<const char*>(resp.AssemblyBytes.data()), (std::streamsize)resp.AssemblyBytes.size());
            of.close();
            if (!of)
                return {false, PathToNativeUtf8(outDir),
                        "cannot write '" + PathToNativeUtf8(outDir / outDllName) +
                            "'. Close the program that uses it, then save a script again", {}};
            // Emit PDB if present
            if (!resp.PdbBytes.empty())
            {
                std::filesystem::path pdbPath = outDir / outDllName;
                pdbPath.replace_extension(".pdb");
                std::ofstream pf(pdbPath, std::ios::binary);
                pf.write(reinterpret_cast<const char*>(resp.PdbBytes.data()), (std::streamsize)resp.PdbBytes.size());
            }
            return {true, PathToNativeUtf8(outDir), "", {}};
        }
        Logger::Log::Error("CompileServer returned success but no AssemblyBytes; treating as failure.");
        return {false, PathToNativeUtf8(outDir), "CompileServer returned empty assembly bytes", {}};
    }

    // The server answered, so nothing falls back. The client has logged each error, so the message holds the first one.
    if (!resp.Errors.empty())
        return {false, PathToNativeUtf8(outDir), DescribeCompileError(resp.Errors.front(), workspaceRoot), {}};

    CompileServerClient::NoteFallback();
    if (EditorIPC::IsEnabled())
    {
        EditorIPC::NotifyCompileServerFallbackOnce();
    }
    if (Platform::EnvironmentSwitchEnabled("GE_ALLOW_CLI_FALLBACK", false))
    {
        // dotnet writes the output DLL itself and cannot be gated
        // mid-build, so a supersede that landed during the failed server
        // attempt must skip the fallback before it starts.
        if (cancelRequested && cancelRequested->load(std::memory_order_relaxed))
        {
            return {false, "", "Compilation superseded; CLI fallback skipped", {}};
        }
        Logger::Log::Warning("CompileServer attempt failed; falling back to CLI (GE_ALLOW_CLI_FALLBACK is enabled)");
        return ExecuteDotNetBuild(projectPath, outDir);
    }

    Logger::Log::Error("CompileServer attempt failed; CLI fallback disabled. Set GE_ALLOW_CLI_FALLBACK=1 to build with the dotnet CLI instead.");
    ScriptCompilationResult res;
    res.success = false;
    res.outputPath = PathToNativeUtf8(outDir);
    res.errorMessage = "CompileServer failed and CLI fallback disabled";
    return res;
}

void ScriptManager::SetPackageCodeModules(std::vector<PackageCodeModule> modules,
                                          std::vector<std::string> projectDefines)
{
    std::vector<PackageCodeModule> csharpModules;
    for (PackageCodeModule& module : modules)
    {
        if (module.Lang == PackageModuleRecord::ModuleLang::CSharp && ResolvePrebuiltPackageAssembly(module))
            csharpModules.push_back(std::move(module));
    }
    Logger::Log::Info("ScriptManager: {} package C# module(s) registered for compilation", csharpModules.size());
    StorePackageModules(std::move(csharpModules), std::move(projectDefines));
    // Prune stale assemblies first so the regenerated project never references
    // outputs the current package resolution no longer produces.
    PrunePackageAssemblies();
    // Keep the generated csproj's baked package references current for MSBuild
    // consumers (live compiles pass references per compile-server request).
    // Outside the mutex: EnsureAutoProject re-locks it to read the module set.
    (void)RefreshGeneratedProject();
}

void ScriptManager::StorePackageModules(std::vector<PackageCodeModule> csharpModules,
                                        std::vector<std::string> projectDefines)
{
    {
        std::lock_guard<std::mutex> lock(m_PackageModulesMutex);
        m_PackageCSharpModules = std::move(csharpModules);
        m_ProjectPackageDefines = std::move(projectDefines);
    }
    m_PackageCodeModulesRevision.fetch_add(1, std::memory_order_release);
    RewatchPackageModuleRoots();
}

bool ScriptManager::ResolvePrebuiltPackageAssembly(const PackageCodeModule& module) const
{
    if (module.PrebuiltDir.empty())
        return true;

    const std::string dllName = module.AssemblyName + ".dll";
    const std::filesystem::path declaredDll = module.PrebuiltDir / dllName;
    std::error_code ec;
    const bool shipsDll = std::filesystem::is_regular_file(declaredDll, ec);
    if (!module.RootDir.empty())
    {
        if (shipsDll)
            Logger::Log::Info("[Packages] C# module '{}' has sources, so it compiles; the declared prebuilt "
                              "assembly '{}' is not used",
                              module.AssemblyName, PathToNativeUtf8(declaredDll));
        return true;
    }

    const bool editorKind = module.Kind == PackageModuleRecord::ModuleKind::Editor;
    if (!shipsDll)
    {
        Logger::Log::Error(
            "[Packages] package '{}' declares prebuilt assembly '{}' for its C# module and the file is missing: "
            "put {} in that directory, add the module's .cs sources, or remove the package.json modules[] entry "
            "with \"lang\": \"CSharp\", \"kind\": \"{}\", \"prebuilt\": \"{}\"",
            module.PackageName, PathToNativeUtf8(declaredDll), dllName, editorKind ? "Editor" : "Runtime",
            PathToUtf8(module.PrebuiltDir.lexically_relative(module.PackageRootDir)));
        return false;
    }

    // A run on prebuilt scripts never stages: its assemblies were built before the run.
    if (m_PrebuiltScriptsOnly || GetAssembliesDirectory().empty())
        return true;

    const std::filesystem::path outDir = PackageAssembliesDirectory(editorKind);
    std::string error;
    ByteBuffer dllBytes;
    if (!ReadFileBytesShared(declaredDll, dllBytes))
    {
        Logger::Log::Error("[Packages] cannot read prebuilt assembly '{}' of package '{}'; check that the file is "
                           "readable",
                           PathToNativeUtf8(declaredDll), module.PackageName);
        return false;
    }
    // Refused here rather than by the script domain's load, which cannot name
    // the package or the manifest entry.
    if (!IsDotNetAssemblyImage(dllBytes))
    {
        Logger::Log::Error(
            "[Packages] package '{}' declares prebuilt assembly '{}' and it is not a .NET assembly: rebuild it as "
            "a {} class library named {}, or remove the package.json modules[] entry with \"lang\": \"CSharp\", "
            "\"kind\": \"{}\", \"prebuilt\": \"{}\"",
            module.PackageName, PathToNativeUtf8(declaredDll), kScriptTargetFramework, module.AssemblyName,
            editorKind ? "Editor" : "Runtime",
            PathToUtf8(module.PrebuiltDir.lexically_relative(module.PackageRootDir)));
        return false;
    }

    const std::filesystem::path declaredPdb = std::filesystem::path(declaredDll).replace_extension(".pdb");
    const std::filesystem::path stagedPdb = outDir / declaredPdb.filename();
    ByteBuffer pdbBytes;
    const bool shipsPdb = std::filesystem::is_regular_file(declaredPdb, ec);
    if (shipsPdb && !ReadFileBytesShared(declaredPdb, pdbBytes))
        error = "cannot read '" + PathToNativeUtf8(declaredPdb) + "'";
    {
        // The same output gate a compile writes under: the copy never
        // interleaves with a compile landing the same file.
        std::lock_guard<std::mutex> writeLock(Jobs::AssemblyOutputWriteMutex());
        bool copied = error.empty() && WriteIfContentDiffers(dllBytes, outDir / dllName, error);
        if (copied && shipsPdb)
            copied = WriteIfContentDiffers(pdbBytes, stagedPdb, error);
        else if (copied)
            std::filesystem::remove(stagedPdb, ec); // a compiled module's symbols would not match
        if (!copied)
        {
            Logger::Log::Error("[Packages] cannot use prebuilt assembly '{}' of package '{}': {}; check that the "
                               "file is readable and that '{}' is writable",
                               PathToNativeUtf8(declaredDll), module.PackageName, error, PathToNativeUtf8(outDir));
            return false;
        }
    }
    Logger::Log::Info("[Packages] using prebuilt assembly {} from {}", dllName, PathToNativeUtf8(module.PrebuiltDir));
    return true;
}

uint64 ScriptManager::GetPackageCodeModulesRevision() const
{
    return m_PackageCodeModulesRevision.load(std::memory_order_acquire);
}

std::vector<std::string> ScriptManager::GetCompiledAssemblyNames() const
{
    std::vector<std::string> names;
    {
        std::lock_guard<std::mutex> lock(m_PackageModulesMutex);
        names.reserve(m_PackageCSharpModules.size() + 2);
        for (const PackageCodeModule& module : m_PackageCSharpModules)
        {
            if (!module.RootDir.empty()) // a module without sources uses its prebuilt assembly
                names.push_back(module.AssemblyName);
        }
    }
    names.emplace_back("GameEngine.Editor");
    names.emplace_back("GameEngine.Scripts");
    return names;
}

bool ScriptManager::RunCompile(const std::function<void()>& compile)
{
    std::unique_lock<std::mutex> lock(m_HotReloadStartMutex);
    if (!m_Initialized)
    {
        // No live manager: nothing else compiles.
        lock.unlock();
        compile();
        return true;
    }
    if (m_ShuttingDown.load(std::memory_order_relaxed))
        return false;
    // Invalid once the job system's shutdown has started.
    JobSystem::TaskHandle job = m_CompileChannel->Submit(compile);
    if (!job.IsValid())
        return false;
    std::erase_if(m_TrackedCompileTasks, [](const JobSystem::TaskHandle& task) { return task.IsDone(); });
    m_TrackedCompileTasks.push_back(job);
    lock.unlock();

    job.Wait();
    return job.IsCompleted();
}

bool ScriptManager::RefreshGeneratedProject()
{
    if (m_PrebuiltScriptsOnly || !m_AutoProjectGenerationEnabled || !m_Initialized)
        return false;
    std::filesystem::path projectPath;
    return EnsureAutoProject(projectPath);
}

void ScriptManager::PrunePackageAssemblies()
{
    std::unordered_set<std::string> expected;
    {
        std::lock_guard<std::mutex> lock(m_PackageModulesMutex);
        for (const PackageCodeModule& module : m_PackageCSharpModules)
            expected.insert(module.AssemblyName);
    }
    PrunePackageAssemblies(expected);
}

void ScriptManager::PrunePackageAssemblies(const std::unordered_set<std::string>& expectedAssemblyNames)
{
    // The hot-reload domain loads EVERY dll under <assemblies>/Packages[/Editor]
    // unconditionally, so an assembly left behind by a removed (or renamed)
    // package keeps loading each session and its module initializer keeps
    // re-registering components for a package that no longer resolves. Delete
    // anything the current resolution does not account for. Files only — the
    // next successful compile recreates a legitimately-missing output.
    if (m_PrebuiltScriptsOnly)
        return; // a run on prebuilt scripts never prunes: its assemblies are authoritative
    const std::filesystem::path assembliesDir = GetAssembliesDirectory();
    if (assembliesDir.empty())
        return;

    for (const bool editorKind : {false, true})
    {
        const std::filesystem::path dir = PackageAssembliesDirectory(editorKind);
        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec))
            continue;
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
        {
            if (!entry.is_regular_file(ec))
                continue;
            const std::filesystem::path& p = entry.path();
            std::string ext = PathToUtf8(p.extension());
            for (char& c : ext)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (ext != ".dll" && ext != ".pdb")
                continue;
            if (expectedAssemblyNames.count(PathToUtf8(p.stem())) != 0)
                continue;
            std::error_code rmEc;
            std::filesystem::remove(p, rmEc);
            if (rmEc)
                Logger::Log::Warning("[Packages] failed to prune stale package assembly '{}': {}",
                                     PathToNativeUtf8(p), rmEc.message());
            else
                Logger::Log::Info("[Packages] pruned stale package assembly '{}' — no resolved "
                                  "package produces it",
                                  PathToNativeUtf8(p));
        }
    }
}

std::filesystem::path ScriptManager::PackageAssembliesDirectory(bool editorKind) const
{
    return PackageAssembliesDirectoryFor(GetAssembliesDirectory(), editorKind);
}

std::vector<std::filesystem::path> ScriptManager::PackageDependencyAssemblyPaths(
    const std::vector<std::string>& dependencyAssemblies) const
{
    std::vector<std::filesystem::path> paths;
    paths.reserve(dependencyAssemblies.size());
    for (const std::string& name : dependencyAssemblies)
    {
        const bool editorKind = name.size() > 7 && name.compare(name.size() - 7, 7, ".Editor") == 0;
        paths.push_back(PackageAssembliesDirectory(editorKind) / (name + ".dll"));
    }
    return paths;
}

bool ScriptManager::EnsurePackageModuleProject(const PackageCodeModule& module,
                                               std::filesystem::path& outProjectPath) const
{
    try
    {
        // The compile channel: Initialize can reach this line before EngineCore creates the startup
        // channel. The job never delays the compile that queues it.
        if (module.UsesManagedNativeCache && !RetainPackageNativeCache(module.CacheDir, *m_CompileChannel))
        {
            Logger::Log::Error("[Packages] cannot lease managed native cache '{}' for C# module '{}'",
                               PathToNativeUtf8(module.CacheDir), module.AssemblyName);
            return false;
        }
        // CacheDir routes derived data away from immutable git package cache
        // entries (managed .native cache, under TEMP on Windows); embedded/file packages keep
        // <PackageRootDir>/.Cache.
        const std::filesystem::path projectDir =
            (module.CacheDir.empty() ? module.PackageRootDir / ".Cache" : module.CacheDir) /
            "ScriptProjects";
        std::error_code ec;
        std::filesystem::create_directories(projectDir, ec);
        if (ec)
        {
            Logger::Log::Error("[Packages] cannot create script project dir '{}': {}",
                               PathToNativeUtf8(projectDir), ec.message());
            return false;
        }
        outProjectPath = projectDir / (module.AssemblyName + ".csproj");

        const bool editorKind = module.Kind == PackageModuleRecord::ModuleKind::Editor;
        const std::string newContent = GeneratePackageModuleCsprojXml(
            module, projectDir, PackageAssembliesDirectory(editorKind),
            ScriptingPaths::ResolveEngineManagedDirectory(),
            PackageDependencyAssemblyPaths(module.DependencyAssemblies));

        return WriteTextIfChanged(outProjectPath, newContent);
    }
    catch (const std::exception& e)
    {
        Logger::Log::Error("[Packages] exception generating project for module '{}': {}",
                           module.AssemblyName, e.what());
        return false;
    }
}

void ScriptManager::CompilePackageModules(const std::atomic<bool>* cancelRequested)
{
    if (RefuseCompileWithPrebuiltScripts("CompilePackageModules"))
        return;

    std::vector<PackageCodeModule> modules;
    {
        std::lock_guard<std::mutex> lock(m_PackageModulesMutex);
        modules = m_PackageCSharpModules;
    }
    if (modules.empty())
        return;

    std::string cfg = "Debug";
#ifdef NDEBUG
    cfg = "Release";
#endif

    // Topo order (CollectPackageCodeModules preserves the resolver's mount
    // order), so a module's dependency assemblies exist before it compiles.
    std::set<std::string> failedPackages;
    for (const PackageCodeModule& module : modules)
    {
        if (cancelRequested && cancelRequested->load(std::memory_order_relaxed))
        {
            Logger::Log::Info("[Packages] package module compilation superseded by a newer change");
            return;
        }

        // No sources: SetPackageCodeModules registered the module only after
        // staging its declared prebuilt assembly, so there is nothing to compile.
        if (module.RootDir.empty())
            continue;

        const auto failedDep = std::find_if(module.DependencyPackages.begin(), module.DependencyPackages.end(),
                                            [&](const std::string& dep) { return failedPackages.count(dep) != 0; });
        if (failedDep != module.DependencyPackages.end())
        {
            Logger::Log::Error("[Packages] skipping C# module '{}' of package '{}': dependency package '{}' "
                               "failed to compile",
                               module.AssemblyName, module.PackageName, *failedDep);
            failedPackages.insert(module.PackageName);
            continue;
        }

        std::filesystem::path projectPath;
        if (!EnsurePackageModuleProject(module, projectPath))
        {
            failedPackages.insert(module.PackageName);
            continue;
        }

        const bool editorKind = module.Kind == PackageModuleRecord::ModuleKind::Editor;
        CompileServerRequestDesc desc;
        desc.ProjectRoot = projectPath.parent_path();
        desc.AssemblyName = module.AssemblyName;
        desc.Config = cfg;
        desc.EngineBinDir = ScriptingPaths::ResolveEngineManagedDirectory();
        desc.SourceRoots = {module.RootDir};
        desc.Defines = module.Defines;
        desc.References = PackageDependencyAssemblyPaths(module.DependencyAssemblies);

        const auto compileStart = std::chrono::steady_clock::now();
        const ScriptCompilationResult result = CompileCsUnit(
            projectPath, desc, PackageAssembliesDirectory(editorKind), module.AssemblyName + ".dll",
            SnapshotProjectPaths().WorkspaceRoot, cancelRequested);
        const auto roundTrip =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - compileStart);
        if (!result.success)
        {
            if (IsSupersededCompileResult(result))
            {
                Logger::Log::Info("[Packages] package module compilation superseded: {}", result.errorMessage);
                return;
            }
            // Loud, but never blocks project scripts: the package (and its
            // dependents, via failedPackages) is skipped for this pass.
            Logger::Log::Error("[Packages] package '{}' C# module '{}' failed to compile: {}",
                               module.PackageName, module.AssemblyName, result.errorMessage);
            // A DLL from a previous session keeps loading into the script
            // domain until a recompile succeeds — say so, loudly, instead of
            // letting stale package code masquerade as current.
            std::error_code staleEc;
            const std::filesystem::path staleDll =
                PackageAssembliesDirectory(editorKind) / (module.AssemblyName + ".dll");
            if (std::filesystem::exists(staleDll, staleEc))
            {
                Logger::Log::Error(
                    "[Packages] STALE package assembly in use: '{}' is the previous session's "
                    "build and will keep loading until '{}' recompiles successfully",
                    PathToNativeUtf8(staleDll), module.AssemblyName);
            }
            failedPackages.insert(module.PackageName);
            continue;
        }
        // The compile-server round trip, output write included.
        Logger::Log::Info("[Packages] compiled package assembly {}.dll ({} ms)", module.AssemblyName,
                          roundTrip.count());
    }

    if (failedPackages.empty())
    {
        // Re-arm the one-shot retry for a future failure episode.
        m_PackageModuleRetryScheduled.store(false, std::memory_order_relaxed);
        return;
    }

    // Compile-server cold-start race (first editor open): the failure above may
    // just mean the server wasn't up yet. Schedule ONE retry on the next
    // pipeline tick (main-thread hop, then a compile-channel job) instead of
    // silently keeping stale output until the user edits a file.
    if (m_ShuttingDown.load(std::memory_order_relaxed) || !m_CompileChannel)
        return;
    if (m_PackageModuleRetryScheduled.exchange(true, std::memory_order_relaxed))
        return;
    Logger::Log::Warning(
        "[Packages] {} package module(s) failed to compile — scheduling one retry on the next "
        "pipeline tick",
        failedPackages.size());
    QueueMainThreadTask([this]() {
        if (m_ShuttingDown.load(std::memory_order_relaxed) || !m_CompileChannel)
            return;
        m_PackageModuleRetryTask = m_CompileChannel->Submit([this]() {
            if (m_ShuttingDown.load(std::memory_order_relaxed))
                return;
            Logger::Log::Info("[Packages] retrying failed package module compile");
            CompilePackageModules(nullptr);
            // Project scripts compiled in the same failed episode saw the
            // missing package assemblies (CS0103 against package types) — a
            // packages-only retry left them broken until the next user edit.
            // Re-run the whole graph and swap the assembly in. Skipped when a
            // reload is already in flight: that pass compiles packages-first
            // itself.
            QueueMainThreadTask([this]() {
                if (m_ShuttingDown.load(std::memory_order_relaxed))
                    return;
                if (IsAsyncHotReloadInProgress())
                    return;
                Logger::Log::Info(
                    "[Packages] package retry finished — recompiling project scripts against the "
                    "fresh package assemblies");
                (void)ReloadScriptAssemblies();
            });
        });
    });
}

bool ScriptManager::LoadScriptAssembly(const std::filesystem::path& assemblyPath)
{
    if (!m_ClrHost.IsInitialized())
    {
        Logger::Log::Error("CoreCLR host not initialized");
        return false;
    }

    Logger::Log::Info("Loading script assembly: {}", PathToNativeUtf8(assemblyPath));

    // Unified path: Preload + Swap via CoreBridge UCOs to avoid GE_* ABI re-entrancy
    if (!m_ClrHost.PreloadAndSwapFromPath(assemblyPath))
    {
        Logger::Log::Error("Failed to preload/swap script assembly via CoreBridge: {}", PathToNativeUtf8(assemblyPath));
        return false;
    }

    m_LoadedAssemblies.push_back(assemblyPath);
    Logger::Log::Info("Successfully loaded script assembly: {}", PathToUtf8(assemblyPath.filename()));
    NotifyScriptAssemblyArrived();
    return true;
}

bool ScriptManager::ReloadScriptAssemblies()
{
    Logger::Log::Info("Reloading all script assemblies");

    // PERFORMANCE OPTIMIZATION: Use async hot-reload for <50ms main thread blocking
    if (m_AsyncHotReloadEnabled)
    {
        // A reload that runs already is superseded: it can have read the packages before the change that this request is for.
        Logger::Log::Debug("Using ASYNC hot-reload for <50ms main thread blocking target");

        // Get assembly path
        std::filesystem::path assemblyPath = GetScriptsAssemblyPath();

        // Start async hot-reload (non-blocking)
        StartTrackedHotReload(assemblyPath);

        // PERFORMANCE: Don't wait for compilation - return immediately
        // The async pipeline will handle compilation in background
        Logger::Log::Debug("Async hot-reload started - compilation running in background");

        return true; // Return immediately for async operation
    }

    // Fallback to synchronous hot-reload
    if (RecompileAndReload())
    {
        Logger::Log::Info("Script assemblies reloaded successfully");
        return true;
    }
    else
    {
        Logger::Log::Error("Failed to reload script assemblies");
        return false;
    }
}

bool ScriptManager::RecompileAndReload()
{
    if (!m_Initialized)
    {
        Logger::Log::Error("Script manager not initialized");
        return false;
    }

    // PERFORMANCE OPTIMIZATION: Measure main thread blocking time for <50ms target
    auto mainThreadBlockStart = std::chrono::high_resolution_clock::now();
    Logger::Log::Info("Starting hot-reload process");

    // Step 1: Build first, then swap domain; do NOT unload first
    auto unloadStart = std::chrono::high_resolution_clock::now();
    bool hadLoadedAssembly = m_ClrHost.IsAssemblyLoaded();
    if (hadLoadedAssembly)
    {
        Logger::Log::Info("Existing assembly is loaded; will swap after successful build/load of new domain");
    }
    else
    {
        Logger::Log::Info("No assembly currently loaded - proceeding with initial load");
    }
    auto unloadEnd = std::chrono::high_resolution_clock::now();
    auto unloadTime = std::chrono::duration_cast<std::chrono::milliseconds>(unloadEnd - unloadStart);

    // Step 2: Get assembly path
    std::filesystem::path assemblyPath = GetScriptsAssemblyPath();
    Logger::Log::Info("Target assembly: {}", PathToNativeUtf8(assemblyPath));

    // Step 3: Compile on the calling thread; RecompileAndReloadAsync is the non-blocking entry point.
    Logger::Log::Info("Starting compilation...");
    auto compilationStart = std::chrono::high_resolution_clock::now();
    const ScriptCompilationResult compilationResult = CompileScripts(nullptr);
    auto compilationEnd = std::chrono::high_resolution_clock::now();
    auto compilationTime = std::chrono::duration_cast<std::chrono::milliseconds>(compilationEnd - compilationStart);

    if (!compilationResult.success)
    {
        if (IsSupersededCompileResult(compilationResult))
            Logger::Log::Info("Script compilation superseded by a newer change: {}", compilationResult.errorMessage);
        else
        {
            Logger::Log::Error("Script compilation failed: {}", compilationResult.errorMessage);
            m_ScriptAssemblyState.store(ScriptAssemblyState::Failed);
        }
        return false;
    }
    Logger::Log::Info("Compilation completed in {}ms", compilationTime.count());

    // Step 4: Verify the compiled assembly exists
    if (!std::filesystem::exists(assemblyPath))
    {
        Logger::Log::Error("Compiled assembly not found: {}", PathToNativeUtf8(assemblyPath));
        m_ScriptAssemblyState.store(ScriptAssemblyState::Failed);
        return false;
    }

    // Step 5: Assembly loading (direct path)
    Logger::Log::Debug("Starting assembly loading...");
    auto loadStart = std::chrono::high_resolution_clock::now();

    // Use simplified loading approach to bypass CoreCLR issues
    bool loadSuccess = LoadScriptAssemblyFromPath(assemblyPath);

    auto loadEnd = std::chrono::high_resolution_clock::now();
    auto loadTime = std::chrono::duration_cast<std::chrono::milliseconds>(loadEnd - loadStart);

    auto totalMainThreadTime = std::chrono::duration_cast<std::chrono::milliseconds>(loadEnd - mainThreadBlockStart);

    // PERFORMANCE VALIDATION: Check <1ms target
    if (totalMainThreadTime.count() < 1)
    {
        Logger::Log::Debug("PERFORMANCE TARGET MET: Main thread blocked for {}ms (<1ms)", totalMainThreadTime.count());
    }
    else
    {
        Logger::Log::Warning("PERFORMANCE TARGET MISSED: Main thread blocked for {}ms (target: <1ms)", totalMainThreadTime.count());
    }

    Logger::Log::Debug("Performance breakdown: Unload={}ms, Compilation={}ms, Loading={}ms, Total={}ms",
                       unloadTime.count(), compilationTime.count(), loadTime.count(), totalMainThreadTime.count());

    if (!loadSuccess)
    {
        Logger::Log::Error("Failed to load recompiled assembly");
        m_ScriptAssemblyState.store(ScriptAssemblyState::Failed);
        return false;
    }

    // Step 6: No explicit unload is needed; the old context is scheduled for cleanup by managed code.

    Logger::Log::Info("Hot-reload process completed successfully!");
    return true;
}

bool ScriptManager::LoadScriptAssemblyFromPath(const std::filesystem::path& assemblyPath)
{
    // PERFORMANCE OPTIMIZATION: Simplified assembly loading for <50ms target
    // This bypasses the CoreCLR ComponentEntryPoint issues while maintaining functionality

    auto loadStart = std::chrono::high_resolution_clock::now();
    Logger::Log::Debug("Starting assembly loading: {}", PathToUtf8(assemblyPath.filename()));

    // Use CoreBridge UCOs: Preload + Swap (no GE_* ABI, no re-entrancy)
    bool success = m_ClrHost.PreloadAndSwapFromPath(assemblyPath);

    auto loadEnd = std::chrono::high_resolution_clock::now();
    auto loadTime = std::chrono::duration_cast<std::chrono::milliseconds>(loadEnd - loadStart);

    if (success)
    {
        Logger::Log::Debug("Assembly loading completed in {}ms", loadTime.count());

        // Track the loaded assembly
        m_LoadedAssemblies.push_back(assemblyPath);
        NotifyScriptAssemblyArrived();

        // PERFORMANCE: Check if loading time meets target
        if (loadTime.count() < 25)
        { // Reserve 25ms for loading, 25ms for other operations
            Logger::Log::Debug("Assembly loading PERFORMANCE TARGET MET: {}ms (<25ms)", loadTime.count());
        }
        else
        {
            Logger::Log::Warning("Assembly loading performance target missed: {}ms (target: <25ms)", loadTime.count());
        }
    }
    else
    {
        Logger::Log::Error("Assembly loading failed in {}ms", loadTime.count());
    }

    return success;
}

bool ScriptManager::TriggerInitialBuild()
{
    if (RefuseCompileWithPrebuiltScripts("TriggerInitialBuild"))
        return false;

    Logger::Log::Info("Triggering initial build of Scripts assembly...");

    // Skip when project scripts overlap editor scripts (F.20).
    if (m_ProjectScriptsOverlap.load(std::memory_order_relaxed))
    {
        Logger::Log::Info("Skipping initial build (project scripts overlap editor scripts)");
        return true;
    }

    // Check if .NET CLI is available
    if (!IsDotnetSdkAvailable())
    {
        Logger::Log::Warning("dotnet CLI not available - skipping initial build");
        return false;
    }

    // Package modules feed the project compile (compile-server References +
    // baked csproj references) — build them FIRST, exactly like the hot-reload
    // pass (CompileScripts). On a fresh cache the initial build used to compile
    // project scripts against package assemblies that did not exist yet. No-op
    // when no package set is registered; MountProjectPackages kicks a full
    // reload when it registers one later.
    CompilePackageModules(nullptr);

    // Find project files (under user scripts root)
    Vector<std::filesystem::path> projectFiles = FindProjectFiles();
    std::filesystem::path projectPath;
    if (projectFiles.empty())
    {
        if (!m_AutoProjectGenerationEnabled)
        {
            Logger::Log::Info("No C# project files found and auto-generation is DISABLED; skipping initial build");
            return false;
        }
        if (!EnsureAutoProject(projectPath))
        {
            Logger::Log::Warning("Failed to auto-generate scripts project - skipping initial build");
            return false;
        }
        Logger::Log::Info("Startup: Using auto-generated scripts project: {}", PathToNativeUtf8(projectPath));
    }
    else
    {
        // A user-authored project under the scripts root replaces the generated one.
        projectPath = projectFiles[0];
        Logger::Log::Info("Startup: Using user-defined scripts project: {}", PathToNativeUtf8(projectPath));
    }
    Logger::Log::Info("Building project: {}", PathToNativeUtf8(projectPath));

    try
    {
        const ScriptCompilationResult result = CompileProjectScripts({projectPath}, nullptr);
        if (result.success)
        {
            Logger::Log::Info("Initial build completed successfully");
            return true;
        }
        else
        {
            Logger::Log::Warning("Initial build failed: {}", result.errorMessage);
            return false;
        }
    }
    catch (const std::exception& e)
    {
        Logger::Log::Warning("Exception during initial build: {}", e.what());
        return false;
    }
}

std::future<HotReloadPipeline::PipelineStats> ScriptManager::RecompileAndReloadAsync(const std::filesystem::path& assemblyPath)
{
    std::lock_guard<std::mutex> lock(m_HotReloadStartMutex);
    return StartHotReload(assemblyPath);
}

void ScriptManager::StartTrackedHotReload(const std::filesystem::path& assemblyPath)
{
    // Published under the start mutex, so Shutdown collects this future after it.
    std::lock_guard<std::mutex> lock(m_HotReloadStartMutex);
    SetCurrentAsyncFuture(StartHotReload(assemblyPath));
}

std::future<HotReloadPipeline::PipelineStats> ScriptManager::StartHotReload(const std::filesystem::path& assemblyPath)
{
    if (!m_Initialized)
    {
        Logger::Log::Error("Script manager not initialized");
        return MakeFinishedReload(HotReloadResult::UnknownError, "Script manager not initialized");
    }

    // A late change event is refused here instead of starting a reload that
    // nothing joins, on a pipeline Shutdown is about to destroy.
    if (m_ShuttingDown.load(std::memory_order_relaxed))
        return MakeFinishedReload(HotReloadResult::Cancelled, "ScriptManager is shutting down");

    m_ScriptAssemblyState.store(ScriptAssemblyState::Building);
    if (!m_AsyncHotReloadEnabled)
    {
        Logger::Log::Info("Async hot-reload disabled, running synchronous hot-reload on the job system");
        return SubmitSyncHotReload();
    }

    // Cancel any existing operation
    if (m_HotReloadPipeline->IsExecuting())
    {
        Logger::Log::Info("Cancelling existing async hot-reload operation");
        CancelAsyncHotReload();
    }

    // Execute async pipeline
    return m_HotReloadPipeline->ExecuteAsync(assemblyPath);
}

std::future<HotReloadPipeline::PipelineStats> ScriptManager::SubmitSyncHotReload()
{
    auto promise = std::make_shared<std::promise<HotReloadPipeline::PipelineStats>>();
    std::future<HotReloadPipeline::PipelineStats> future = promise->get_future();

    // The compile channel runs reloads one at a time, behind any other compile.
    std::erase_if(m_TrackedCompileTasks, [](const JobSystem::TaskHandle& task) { return task.IsDone(); });
    m_TrackedCompileTasks.push_back(m_CompileChannel->Submit([this, promise]() { RunSyncHotReload(*promise); }));
    return future;
}

void ScriptManager::RunSyncHotReload(std::promise<HotReloadPipeline::PipelineStats>& promise)
{
    try
    {
        const bool success = RecompileAndReload();
        HotReloadPipeline::PipelineStats stats;
        stats.success = success;
        stats.result = success ? HotReloadResult::Success : HotReloadResult::UnknownError;
        stats.errorMessage = success ? "" : "Synchronous hot-reload failed";
        promise.set_value(stats);
    }
    catch (...)
    {
        promise.set_exception(std::current_exception());
    }
}

void ScriptManager::CancelAsyncHotReload()
{
    if (m_HotReloadPipeline)
    {
        m_HotReloadPipeline->Cancel();
        Logger::Log::Info("Async hot-reload operation cancelled");
    }
}

bool ScriptManager::IsAsyncHotReloadInProgress() const
{
    if (!m_HotReloadPipeline)
    {
        return false;
    }

    // Check if pipeline is executing
    if (m_HotReloadPipeline->IsExecuting())
    {
        return true;
    }

    // Also check if we have a stored future that hasn't completed yet. A ready
    // one is taken out under the lock and reported outside it.
    std::future<HotReloadPipeline::PipelineStats> completedFuture;
    {
        std::lock_guard<std::mutex> lock(m_CurrentAsyncFutureMutex);
        if (!m_CurrentAsyncFuture.valid())
        {
            return false;
        }
        if (m_CurrentAsyncFuture.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
        {
            return true;
        }
        completedFuture = std::move(m_CurrentAsyncFuture);
    }

    try
    {
        auto stats = completedFuture.get();
        const bool cancelled = IsCancellation(stats.result);
        if (!cancelled)
        {
            std::lock_guard<std::mutex> lock(m_CurrentAsyncFutureMutex);
            m_LastAsyncHotReloadError =
                stats.success ? String{} : (stats.errorMessage.empty() ? String("the C# compile failed") : stats.errorMessage);
        }
        Logger::Log::Info("Async hot-reload completed: {}",
                          stats.success ? "SUCCESS" : (cancelled ? "CANCELLED" : "FAILED"));
        if (!stats.success)
        {
            // A run superseded by a newer edit reports failure by design; during a
            // rapid-edit storm every keystroke would otherwise log an error.
            if (cancelled)
            {
                Logger::Log::Debug("Async hot-reload cancelled: {}", stats.errorMessage);
            }
            else
            {
                Logger::Log::Error("Hot-reload error: {}", stats.errorMessage);
            }
        }
    }
    catch (const std::exception& e)
    {
        Logger::Log::Error("Exception getting async hot-reload result: {}", e.what());
    }
    // Future is consumed, no longer in progress
    return false;
}

void ScriptManager::SetCurrentAsyncFuture(std::future<HotReloadPipeline::PipelineStats> future)
{
    // The replaced future is destroyed after the lock is released.
    std::lock_guard<std::mutex> lock(m_CurrentAsyncFutureMutex);
    std::swap(m_CurrentAsyncFuture, future);
}

void ScriptManager::ForgetHotReloadOutcome()
{
    SetCurrentAsyncFuture({});
    std::lock_guard<std::mutex> lock(m_CurrentAsyncFutureMutex);
    m_LastAsyncHotReloadError.clear();
}

String ScriptManager::GetLastAsyncHotReloadError() const
{
    std::lock_guard<std::mutex> lock(m_CurrentAsyncFutureMutex);
    return m_LastAsyncHotReloadError;
}

float ScriptManager::GetAsyncHotReloadProgress() const
{
    if (m_HotReloadPipeline)
    {
        return m_HotReloadPipeline->GetProgress();
    }
    return 0.0f;
}

String ScriptManager::GetAsyncHotReloadStatus() const
{
    if (!m_HotReloadPipeline)
    {
        return "Hot-reload pipeline not initialized";
    }

    if (!IsAsyncHotReloadInProgress())
    {
        return "No hot-reload operation in progress";
    }

    float progress = m_HotReloadPipeline->GetProgress();
    if (progress < 0.25f && m_ScriptAssemblyState.load() != ScriptAssemblyState::Building)
    {
        return "Checking for changed scripts...";
    }
    if (progress < 0.25f)
    {
        return "Compiling scripts... (" + std::to_string(int(progress * 100)) + "%)";
    }
    else if (progress < 0.50f)
    {
        return "Loading assembly files... (" + std::to_string(int(progress * 100)) + "%)";
    }
    else if (progress < 0.75f)
    {
        return "Preparing assembly context... (" + std::to_string(int(progress * 100)) + "%)";
    }
    else if (progress < 1.0f)
    {
        return "Swapping assemblies... (" + std::to_string(int(progress * 100)) + "%)";
    }
    else
    {
        return "Hot-reload completed successfully";
    }
}

void ScriptManager::SetHotReloadEnabled(bool enabled)
{
    m_HotReloadEnabled = enabled;

    if (enabled && !m_ScriptsWatchSubscription)
    {
        m_ScriptsWatchSubscription = WatchScriptDirectory(m_ScriptsDirectory);
        m_ScriptsProjectWatchSubscriptions = WatchScriptsProjectFiles();
        Logger::Log::Info("Script hot reloading enabled");
    }
    else if (!enabled && m_ScriptsWatchSubscription)
    {
        m_ScriptsWatchSubscription.reset();
        m_ScriptsProjectWatchSubscriptions.clear();
        Logger::Log::Info("Script hot reloading disabled");
    }

    if (enabled && !m_EditorScriptsWatchSubscription)
    {
        m_EditorScriptsWatchSubscription = WatchScriptDirectory(m_EditorScriptsDirectory);
        Logger::Log::Info("Editor script hot reloading enabled");
    }
    else if (!enabled && m_EditorScriptsWatchSubscription)
    {
        m_EditorScriptsWatchSubscription.reset();
        Logger::Log::Info("Editor script hot reloading disabled");
    }

    if (!enabled)
        m_PackageModuleWatchSubscriptions.clear();
    else if (m_PackageModuleWatchSubscriptions.empty())
        RewatchPackageModuleRoots();
}

void ScriptManager::RewatchPackageModuleRoots()
{
    m_PackageModuleWatchSubscriptions.clear();
    // Shutdown dropped every subscription; a module set handed over after it
    // must not resubscribe.
    if (!m_HotReloadEnabled || m_ShuttingDown.load(std::memory_order_relaxed))
        return;

    std::vector<std::filesystem::path> roots;
    {
        std::lock_guard<std::mutex> lock(m_PackageModulesMutex);
        for (const PackageCodeModule& module : m_PackageCSharpModules)
        {
            // Git cache entries and staged Engine packages never change in
            // place: a new pin is a new directory, picked up by the remount.
            const bool editable = module.SourceKind == PackageSourceKind::Embedded ||
                                  module.SourceKind == PackageSourceKind::File;
            if (editable && !module.RootDir.empty())
                roots.push_back(module.RootDir);
        }
    }

    for (const std::filesystem::path& root : roots)
    {
        if (UniquePtr<FileWatchSubscription> subscription = WatchScriptDirectory(root))
            m_PackageModuleWatchSubscriptions.push_back(std::move(subscription));
    }
    if (!roots.empty())
        Logger::Log::Info("ScriptManager: watching {} package C# module root(s) for hot reload", roots.size());
}

UniquePtr<FileWatchSubscription> ScriptManager::WatchScriptDirectory(const std::filesystem::path& directory)
{
    if (directory.empty())
        return nullptr;

    // OnFileChanged runs on a watcher thread; the host app arms and stops the service.
    // The main thread releases the returned handle, which waits for this subscription's
    // running OnFileChanged, so OnFileChanged must never wait for the main thread.
    FilePattern pattern(directory, ".*", {".cs", ".csproj"}, /*recursive*/ true);
    return MakeUnique<FileWatchSubscription>(FileWatchingService::GetInstance().Subscribe(
        pattern, [this](const FileChangeEvent& event) { OnFileChanged(event); }));
}

Vector<FileWatchSubscription> ScriptManager::WatchScriptsProjectFiles()
{
    Vector<FileWatchSubscription> subscriptions;
    if (m_PrebuiltScriptsOnly || !m_AutoProjectGenerationEnabled)
        return subscriptions;
    const std::filesystem::path projectPath = GeneratedProjectPath();
    if (projectPath.parent_path().empty())
        return subscriptions;
    // The folders of the inputs that exist now; a new file in a folder above the csproj's is
    // seen at the next compile, whose restore key covers it.
    std::set<std::filesystem::path> folders{projectPath.parent_path()};
    for (const std::filesystem::path& input : ScriptRestoreInputFiles(projectPath))
        folders.insert(input.parent_path());
    // The watcher folds file names to lower case on Windows, so OnScriptsProjectFileChanged
    // matches the names rather than a pattern here.
    for (const std::filesystem::path& folder : folders)
    {
        FilePattern pattern(folder, ".*", {".csproj", ".props", ".targets", ".config"}, /*recursive*/ false);
        subscriptions.push_back(FileWatchingService::GetInstance().Subscribe(
            pattern, [this](const FileChangeEvent& event) { OnScriptsProjectFileChanged(event); }));
    }
    return subscriptions;
}

void ScriptManager::OnScriptsProjectFileChanged(const FileChangeEvent& event)
{
    if (IsScriptRestoreInput(event.Path, GeneratedProjectPath()))
        OnFileChanged(event);
}

size_t ScriptManager::ProcessMainThreadTasks()
{
    // Only one thread may execute main-thread callbacks at a time; the recursive
    // try-lock keeps same-thread re-entrant pumping working (managed initialization
    // pumps the queue from inside a task). If another thread is already pumping,
    // return instead of blocking: the owner will drain the queue, and waiting here
    // would stall this caller behind arbitrary task execution and then execute
    // "main thread" tasks on the wrong thread while the real pump is alive.
    std::unique_lock<std::recursive_mutex> processingLock(m_MainThreadTaskProcessingMutex, std::try_to_lock);
    if (!processingLock.owns_lock())
    {
        return 0;
    }

    // The MainThread.Post drain step: once per call, before the task loop and outside its cap,
    // so a flood of posts is one batch and an action that posts itself runs once per pump.
    // Inside the processing lock, so posted actions never run on two threads at once.
    bool drainPosts = false;
    {
        std::lock_guard<std::mutex> lock(m_MainThreadTasksMutex);
        drainPosts = std::exchange(m_ManagedPostDrainRequested, false);
    }
    if (drainPosts)
    {
        if (const ManagedPostDrain drain = s_ManagedPostDrain.load(std::memory_order_acquire))
        {
            drain(1);
        }
    }

    // No thread waits for a hot-reload run, so the main thread's pump ends a run
    // that passed its time bound.
    if (m_HotReloadPipeline && EngineCore::GetInstance().IsMainThread())
    {
        m_HotReloadPipeline->CancelOverdueRun(std::chrono::steady_clock::now());
    }

    // RACE CONDITION FIX: Check if hot-reload is in progress and prioritize those tasks
    bool hotReloadInProgress = IsAsyncHotReloadInProgress();

    size_t tasksProcessed = 0;
    size_t maxTasksPerFrame = hotReloadInProgress ? 1 : 10; // Limit tasks during hot-reload

    while (tasksProcessed < maxTasksPerFrame)
    {
        std::function<void()> task;
        {
            std::lock_guard<std::mutex> lock(m_MainThreadTasksMutex);
            if (m_MainThreadTasks.empty())
                break;
            task = std::move(m_MainThreadTasks.front());
            m_MainThreadTasks.pop();
        }

        if (tasksProcessed == 0)
        {
            // Legitimate only where no main pump exists (standalone test hosts);
            // in the editor/runtime it means thread-affine work may misbehave.
            // Deliberately checked before the first task runs so the warning is
            // in the log even if that task then deadlocks or crashes.
            const EngineCore& engine = EngineCore::GetInstance();
            if (engine.HasEverInitialized() && !engine.IsMainThread() &&
                !m_WarnedOffMainThreadPump.exchange(true))
            {
                Logger::Log::Warning("ScriptManager: executing main-thread tasks on a non-main thread (fallback pump)");
            }
        }

        // Execute outside the queue lock. Managed initialization can pump the
        // main thread and enqueue follow-up work while this task is running.
        try
        {
            // RACE CONDITION FIX: Add timing monitoring for hot-reload tasks
            auto taskStart = std::chrono::high_resolution_clock::now();

            task();

            auto taskEnd = std::chrono::high_resolution_clock::now();
            auto taskDuration = std::chrono::duration_cast<std::chrono::milliseconds>(taskEnd - taskStart);

            if (hotReloadInProgress && taskDuration.count() > 1)
            {
                Logger::Log::Warning("Main thread task took {}ms during hot-reload (target: <1ms)", taskDuration.count());
            }

            tasksProcessed++;
        }
        catch (const std::exception& e)
        {
            Logger::Log::Error("Main thread task execution failed: {}", e.what());
        }
    }

    return tasksProcessed;
}

void ScriptManager::RequestManagedPostDrain()
{
    std::lock_guard<std::mutex> lock(m_MainThreadTasksMutex);
    m_ManagedPostDrainRequested = true;
}

bool ScriptManager::InstallManagedPostDrain(ManagedPostDrain drain)
{
    ManagedPostDrain expected = nullptr;
    return s_ManagedPostDrain.compare_exchange_strong(expected, drain, std::memory_order_acq_rel);
}

void ScriptManager::QueueMainThreadTask(std::function<void()> task)
{
    std::lock_guard<std::mutex> lock(m_MainThreadTasksMutex);
    m_MainThreadTasks.push(std::move(task));
    Logger::Log::Debug("Queued task for main thread execution (queue size: {})", m_MainThreadTasks.size());
}

size_t ScriptManager::GetMainThreadTaskCount() const
{
    std::lock_guard<std::mutex> lock(const_cast<std::mutex&>(m_MainThreadTasksMutex));
    return m_MainThreadTasks.size();
}

void ScriptManager::EnterHotReloadCriticalSection()
{
    std::lock_guard<std::mutex> lock(m_HotReloadStateMutex);
    m_HotReloadCriticalSection.store(true);
    Logger::Log::Debug("Entered hot-reload critical section - user interactions may be limited");
}

void ScriptManager::ExitHotReloadCriticalSection()
{
    std::lock_guard<std::mutex> lock(m_HotReloadStateMutex);
    m_HotReloadCriticalSection.store(false);
    Logger::Log::Debug("Exited hot-reload critical section - normal operations resumed");
}

void ScriptManager::SetAsyncHotReloadEnabled(bool enabled)
{
    m_AsyncHotReloadEnabled = enabled;

    if (enabled)
    {
        Logger::Log::Info("Async hot-reload enabled - hot-reload operations will be non-blocking");
    }
    else
    {
        Logger::Log::Info("Async hot-reload disabled - falling back to synchronous hot-reload");

        // Cancel any in-progress async operation
        if (IsAsyncHotReloadInProgress())
        {
            CancelAsyncHotReload();
        }
    }
}

ScriptManager::ProjectPaths ScriptManager::SnapshotProjectPaths() const
{
    std::lock_guard<std::mutex> lock(m_ProjectPathsMutex);
    return {m_WorkspaceRoot, m_ScriptsDirectory, m_AssembliesDirectory, m_GeneratedProjectRoot};
}

std::filesystem::path ScriptManager::GetScriptsDirectory() const
{
    std::lock_guard<std::mutex> lock(m_ProjectPathsMutex);
    return m_ScriptsDirectory;
}

std::filesystem::path ScriptManager::GetAssembliesDirectory() const
{
    std::lock_guard<std::mutex> lock(m_ProjectPathsMutex);
    return m_AssembliesDirectory;
}

std::filesystem::path ScriptManager::GetScriptsAssemblyPath() const
{
    return GetAssembliesDirectory() / ScriptingPaths::kScriptsAssemblyFileName;
}

namespace
{
// Inner text of the first <tag ...>value</tag> element, or empty when absent.
std::string ExtractXmlTagValue(const std::string& content, const std::string& tag)
{
    const auto open = content.find("<" + tag);
    if (open == std::string::npos)
        return {};
    const auto valueStart = content.find('>', open);
    if (valueStart == std::string::npos)
        return {};
    const auto close = content.find("</" + tag + ">", valueStart + 1);
    if (close == std::string::npos)
        return {};
    return content.substr(valueStart + 1, close - valueStart - 1);
}

bool IsPathUnder(const std::filesystem::path& p, const std::filesystem::path& base)
{
    if (p.empty() || base.empty())
        return false;
    std::error_code ec;
    auto canonicalPath = std::filesystem::weakly_canonical(p, ec);
    if (ec)
        canonicalPath = p.lexically_normal();
    ec.clear();
    auto canonicalBase = std::filesystem::weakly_canonical(base, ec);
    if (ec)
        canonicalBase = base.lexically_normal();
    const auto rel = canonicalPath.lexically_relative(canonicalBase);
    return !rel.empty() && *rel.begin() != "..";
}

// Path written into a generated csproj for `target`, anchored to the csproj's own
// directory when the layout survives relocation: relative when target sits inside
// projectDir, or when both stay inside anchorRoot (moving the whole root keeps the
// pair intact). Anything else gets the absolute target — a baked "..\..\.." chain
// that escapes the anchor re-targets to whatever happens to sit N levels above the
// file after a copy or move (issue #333: a stale instance climbed to the repo
// root's Assets).
std::string AnchorGeneratedPath(const std::filesystem::path& target,
                                const std::filesystem::path& projectDir,
                                const std::filesystem::path& anchorRoot,
                                bool& outIsRelative)
{
    std::error_code ec;
    const std::filesystem::path rel = std::filesystem::relative(target, projectDir, ec);
    bool useRelative = !ec && !rel.empty();
    if (useRelative && *rel.begin() == "..")
    {
        useRelative = IsPathUnder(target, anchorRoot) && IsPathUnder(projectDir, anchorRoot);
    }
    outIsRelative = useRelative;
    std::string out = PathToUtf8(useRelative ? rel : target);
    if (!out.empty() && out.back() != '/')
        out += '/';
    return out;
}

// Loud replacement for the silent Exists()-drop failure mode (issue #333): when the
// EngineBinDir baked into an existing generated project no longer matches the live
// engine location, say so — and say it as an error when the old location is gone
// (Editor moved/uninstalled), because until regeneration every engine reference in
// that file silently resolved to nothing ("type or namespace not found" with no cause).
void ReportStaleEngineBinDir(const std::string& existingContent,
                             const std::filesystem::path& projectPath,
                             const std::string& liveEngineBinDir)
{
    if (existingContent.empty())
        return;
    const std::string previous = ExtractXmlTagValue(existingContent, "EngineBinDir");
    if (previous.empty() || previous == liveEngineBinDir)
        return;
    std::error_code ec;
    // The props hold UTF-8 text; text that is not UTF-8 names no folder.
    const std::optional<std::filesystem::path> previousPath = PathFromUtf8IfValid(previous);
    if (!previous.empty() && previous.front() != '$' &&
        (!previousPath || !std::filesystem::exists(*previousPath, ec)))
    {
        Logger::Log::Error(
            "Generated project '{}' pointed at missing EngineBinDir '{}' (the Editor moved since it was "
            "generated); regenerating with '{}'. IDE builds against the stale file dropped all engine "
            "references.",
            PathToNativeUtf8(projectPath), previous, liveEngineBinDir);
    }
    else
    {
        Logger::Log::Info("Generated project '{}' EngineBinDir updated: '{}' -> '{}'",
                          PathToNativeUtf8(projectPath), previous, liveEngineBinDir);
    }
}

// MSBuild-side validation baked into both generated projects. Runs for IDE and CLI
// builds, where no engine process is alive to notice a relocated Editor. An absent
// EngineBinDir is always fatal (nothing can resolve); a present-but-unstaged one
// warns with the exact path instead of silently dropping Exists()-guarded references.
void EmitEngineBinDirValidationTarget(std::ostringstream& xml, std::string_view requiredDllName)
{
    xml << "  <Target Name=\"ValidateEngineBinDir\" BeforeTargets=\"ResolveAssemblyReferences\">\n";
    xml << "    <Error Condition=\"!Exists('$(EngineBinDir)')\" Text=\"GameEngine: EngineBinDir "
           "'$(EngineBinDir)' does not exist. The Open Engine Editor moved since this project was generated. "
           "Re-open the project in the Editor to regenerate this file, or build with "
           "-p:EngineBinDir=&lt;Editor directory&gt;.\" />\n";
    xml << "    <Warning Condition=\"Exists('$(EngineBinDir)') And !Exists('$(EngineBinDir)" << requiredDllName
        << "')\" Text=\"GameEngine: '$(EngineBinDir)' is missing " << requiredDllName
        << "; engine references will not resolve (stale or partially staged Editor directory).\" />\n";
    xml << "  </Target>\n";
}

// The engine targets file carries this diagnostics target. A csproj under the scripts root
// that carries it too is a generated copy and safe to delete; the user's csproj imports the
// targets file and never carries it, so the stale-project cleanup never deletes the user's file.
constexpr std::string_view kGeneratedScriptsProjectSignature = "<Target Name=\"DumpCompileItems\"";

// The user's csproj: created when absent, else only a missing engine import is put back.
// `engineFilesExisted` means the editor wrote this project before, so an absent csproj was
// deleted and its packages are gone with it.
bool EnsureUserScriptsProject(const std::filesystem::path& projectPath, bool engineFilesExisted)
{
    if (!std::filesystem::exists(projectPath))
    {
        if (!WriteTextIfChanged(projectPath, ScriptsProjectFile::NewProjectText()))
            return false;
        if (engineFilesExisted)
            Logger::Log::Warning("The scripts project '{}' was missing and is created again; add the project's NuGet "
                                 "packages to it again (in the IDE or on the Script Packages settings page)",
                                 PathToNativeUtf8(projectPath));
        else
            Logger::Log::Info("Created the scripts project '{}'", PathToNativeUtf8(projectPath));
        return true;
    }
    String text;
    if (!ReadFileTextShared(projectPath, text))
    {
        Logger::Log::Error("Could not read the scripts project '{}'", PathToNativeUtf8(projectPath));
        return false;
    }
    std::string edited(text);
    const ScriptsProjectFile::ReconcileResult result = ScriptsProjectFile::ReconcileEngineImports(edited);
    if (result.SdkMissing)
        Logger::Log::Error("The scripts project '{}' has no Sdk=\"Microsoft.NET.Sdk\" on its Project element; IDE and "
                           "command-line builds of it fail until it is put back",
                           PathToNativeUtf8(projectPath));
    if (!result.PropsImportAdded && !result.TargetsImportAdded)
        return true;
    if (!WriteTextIfChanged(projectPath, edited))
        return false;
    Logger::Log::Warning("Put back the import of {} in the scripts project '{}'; the rest of the file is unchanged",
                         result.PropsImportAdded && result.TargetsImportAdded
                             ? std::string(ScriptsProjectFile::kEnginePropsFileName) + " and " +
                                   std::string(ScriptsProjectFile::kEngineTargetsFileName)
                             : std::string(result.PropsImportAdded ? ScriptsProjectFile::kEnginePropsFileName
                                                                   : ScriptsProjectFile::kEngineTargetsFileName),
                         PathToNativeUtf8(projectPath));
    return true;
}
} // namespace

std::filesystem::path ScriptManager::GeneratedProjectPathFor(const std::filesystem::path& projectRoot)
{
    return projectRoot / "GameEngine.Scripts.csproj";
}

std::filesystem::path ScriptManager::GeneratedProjectPath() const
{
    std::filesystem::path projectRoot;
    {
        std::lock_guard<std::mutex> lock(m_ProjectPathsMutex);
        projectRoot = m_GeneratedProjectRoot.empty() ? m_WorkspaceRoot : m_GeneratedProjectRoot;
    }
    return GeneratedProjectPathFor(projectRoot);
}

void ScriptManager::RemoveStaleGeneratedProject() const
{
    // A generated project inside the scripts root (and the IDE's .lscache
    // beside it) is safe to delete, and must go: FindProjectFiles would
    // compile it as a user project. A hand-written one is the user's and stays.
    const std::filesystem::path staleProject = GeneratedProjectPathFor(m_ScriptsDirectory);
    const std::filesystem::path currentProject = GeneratedProjectPath();
    std::error_code ec;
    if (!std::filesystem::is_regular_file(staleProject, ec))
        return;
    if (std::filesystem::equivalent(staleProject, currentProject, ec))
        return; // a configured generated-project root at this location: current, not stale
    String content;
    if (!ReadFileTextShared(staleProject, content) ||
        content.find(kGeneratedScriptsProjectSignature) == String::npos)
        return;
    if (!std::filesystem::remove(staleProject, ec))
    {
        Logger::Log::Warning(
            "Could not remove stale auto-generated scripts project '{}' ({}); until it is gone it compiles as a "
            "user project instead of '{}'. Close the program holding it (usually the IDE), then delete it.",
            PathToNativeUtf8(staleProject), ec.message(), PathToNativeUtf8(currentProject));
        return;
    }
    std::filesystem::path staleCache = staleProject;
    staleCache += ".lscache";
    std::filesystem::remove(staleCache, ec);
    Logger::Log::Info("Removed stale auto-generated scripts project '{}' (the project is generated at '{}')",
                      PathToNativeUtf8(staleProject), PathToNativeUtf8(currentProject));
}

bool ScriptManager::EnsureAutoProject(std::filesystem::path& outProjectPath) const
{
    if (RefuseCompileWithPrebuiltScripts("EnsureAutoProject"))
        return false;

    try
    {
        const ProjectPaths paths = SnapshotProjectPaths();
        const std::filesystem::path projectPath = GeneratedProjectPathFor(
            paths.GeneratedProjectRoot.empty() ? paths.WorkspaceRoot : paths.GeneratedProjectRoot);
        std::filesystem::path projectDir = projectPath.parent_path();
        std::error_code ec;
        std::filesystem::create_directories(projectDir, ec);
        if (ec)
        {
            Logger::Log::Warning("Failed to ensure generated project directory exists: {}", ec.message());
        }

        outProjectPath = projectPath;

        // The engine's half of the project: rewritten whenever its content changes. The csproj
        // itself belongs to the user (EnsureUserScriptsProject).
        const std::filesystem::path propsPath = projectDir / ScriptsProjectFile::kEnginePropsFileName;
        const std::filesystem::path targetsPath = projectDir / ScriptsProjectFile::kEngineTargetsFileName;
        const bool engineFilesExisted = std::filesystem::exists(propsPath);
        String existingContent;
        if (engineFilesExisted)
        {
            // Read errors leave existingContent empty; we'll rewrite below.
            (void)ReadFileTextShared(propsPath, existingContent);
        }

        // The live engine location. Baked below only as a last-known-good fallback for
        // IDE loads; engine-driven builds pass it per invocation (compile server request
        // field / -p:EngineBinDir), so a relocated Editor cannot poison them.
        const std::filesystem::path engineBinDir = ScriptingPaths::ResolveEngineManagedDirectory();
        std::string engineBinDirAbs = PathToUtf8(engineBinDir);
        if (!engineBinDirAbs.empty() && engineBinDirAbs.back() != '/' && engineBinDirAbs.back() != '\\')
        {
            engineBinDirAbs.push_back('/');
        }

        ReportStaleEngineBinDir(existingContent, propsPath, engineBinDirAbs);

        // Source glob anchored to the project directory: project-relative when the layout stays
        // inside the workspace, absolute otherwise (never a climb into unrelated trees).
        const std::filesystem::path& scriptsRoot = paths.ScriptsDirectory;
        bool includeIsRelative = false;
        std::string includeRoot = AnchorGeneratedPath(scriptsRoot, projectDir, paths.WorkspaceRoot, includeIsRelative);
        if (!includeIsRelative)
        {
            Logger::Log::Warning(
                "Scripts project dir '{}' and scripts root '{}' do not share workspace root '{}'; generating an "
                "absolute source path (check --project / ScriptsConfig roots)",
                PathToNativeUtf8(projectDir), PathToNativeUtf8(scriptsRoot), PathToNativeUtf8(paths.WorkspaceRoot));
        }
        // Normalize to Windows separators for MSBuild globs
        std::string includeRootWin = includeRoot;
        for (auto& ch : includeRootWin)
        {
            if (ch == '/')
                ch = '\\';
        }

        // The engine props: compile the scripts root and output to assembliesRoot.
        std::ostringstream xml;
        xml << "<Project>\n";
        xml << "  <!-- Written by the editor on every load: edit GameEngine.Scripts.csproj instead. -->\n";
        xml << "  <PropertyGroup>\n";
        xml << "    <TargetFramework>" << kScriptTargetFramework << "</TargetFramework>\n";
        xml << "    <OutputType>Library</OutputType>\n";
        xml << "    <AssemblyName>GameEngine.Scripts</AssemblyName>\n";
        xml << "    <RootNamespace>GameEngine.Scripts</RootNamespace>\n";
        // The language settings CompileServerRequestDesc sends on the live path.
        xml << "    <AllowUnsafeBlocks>true</AllowUnsafeBlocks>\n";
        xml << "    <ImplicitUsings>enable</ImplicitUsings>\n";
        xml << "    <Nullable>enable</Nullable>\n";
        xml << "    <EnableDefaultItems>false</EnableDefaultItems>\n"; // we explicitly include from scripts root
        xml << "    <AppendTargetFrameworkToOutputPath>false</AppendTargetFrameworkToOutputPath>\n";
        xml << "    <AppendRuntimeIdentifierToOutputPath>false</AppendRuntimeIdentifierToOutputPath>\n";
        // Output always goes to assembliesRoot regardless of where this .csproj lives
        // (the project root). Project-relative when the layout allows, so the pair survives
        // whole-project relocation; MSBuild resolves a relative OutputPath against the
        // project directory.
        bool outputIsRelative = false;
        const std::string assembliesDirStr =
            AnchorGeneratedPath(paths.AssembliesDirectory, projectDir, paths.WorkspaceRoot, outputIsRelative);
        xml << "    <OutputPath>" << assembliesDirStr << "</OutputPath>\n";
        // Engine managed DLLs live in the engine managed directory (beside the executable;
        // Contents/Resources/Managed inside a macOS bundle). The baked value is a
        // last-known-good for IDE loads only (refreshed every time the project is opened
        // in the Editor); live builds override it per invocation via -p:EngineBinDir or
        // the compile-server request, so it is emitted as a default, not a constant.
        xml << "    <EngineBinDir Condition=\"'$(EngineBinDir)' == ''\">" << engineBinDirAbs << "</EngineBinDir>\n";
        // Ensure we always produce an implementation assembly in OutputPath and expose compiler args for diagnostics
        xml << "    <ProduceReferenceAssembly>false</ProduceReferenceAssembly>\n";
        xml << "    <ProvideCommandLineArgs>true</ProvideCommandLineArgs>\n";
        // Package `defines` propagation for MSBuild-driven builds (the packaged
        // BuildPipeline passes -p:GamePackageDefines=A%3BB). Appended — never a
        // global DefineConstants override, which would drop DEBUG/TRACE. The
        // editor's compile-server path passes the same set per request instead.
        xml << "    <DefineConstants Condition=\"'$(GamePackageDefines)' != ''\">$(DefineConstants);$(GamePackageDefines)</DefineConstants>\n";
        xml << "  </PropertyGroup>\n";
        xml << "  <ItemGroup>\n";
        // obj/bin hold MSBuild outputs — including generated AssemblyInfo/
        // attribute .cs files from any csproj that ever built under this root
        // (e.g. the pre-migration Assets/Scripts project). Sweeping them into
        // the compile duplicates assembly attributes (CS0579).
        xml << "    <Compile Include=\"" << includeRootWin << "**\\*.cs\" Exclude=\""
            << includeRootWin << "**\\obj\\**;" << includeRootWin << "**\\bin\\**\" />\n";
        xml << "  </ItemGroup>\n";
        // Reference engine-provided ABI modules (do not expose CoreBridge to user scripts).
        // We enumerate the actual DLLs at project-generation time for reliable MSBuild resolution,
        // rather than relying on item metadata transforms which can fail in SDK-style projects.
        xml << "  <ItemGroup>\n";
        {
            int abiCount = 0;
            for (auto& entry : std::filesystem::directory_iterator(engineBinDir, ec))
            {
                if (ec)
                    break;
                if (!entry.is_regular_file())
                    continue;
                auto fn = PathToUtf8(entry.path().filename());
                if (ScriptingPaths::IsScriptSurfaceAssembly(fn))
                {
                    auto stem = fn.substr(0, fn.size() - 4); // remove .dll
                    xml << "    <Reference Include=\"" << stem << "\">\n";
                    xml << "      <HintPath>$(EngineBinDir)" << fn << "</HintPath>\n";
                    xml << "      <Private>false</Private>\n";
                    xml << "    </Reference>\n";
                    ++abiCount;
                }
            }
            ec.clear();
            if (abiCount == 0)
            {
                // Enumeration happens at generation time; an empty list means IDE builds of
                // this project can never see the engine ABI until the next regeneration.
                Logger::Log::Error(
                    "No engine script assembly (GameEngine.Scripting.Bindings.dll, GameEngine.*.ABI.dll) found in '{}' while generating '{}'; scripts will not resolve engine "
                    "APIs (broken or partially staged Editor directory)",
                    engineBinDirAbs, PathToNativeUtf8(projectPath));
            }
        }
        xml << "  </ItemGroup>\n";
        // Optional reference: Editor scripts implementation assembly (if present).
        xml << "  <ItemGroup Condition=\"Exists('$(EngineBinDir)GameEngine.Editor.dll')\">\n";
        xml << "    <Reference Include=\"GameEngine.Editor\">\n";
        xml << "      <HintPath>$(EngineBinDir)GameEngine.Editor.dll</HintPath>\n";
        xml << "      <Private>false</Private>\n";
        xml << "    </Reference>\n";
        xml << "  </ItemGroup>\n";
        // Reference Scripting.Runtime (needed for GameSystemRunner in source-generated code)
        xml << "  <ItemGroup Condition=\"Exists('$(EngineBinDir)GameEngine.Scripting.Runtime.dll')\">\n";
        xml << "    <Reference Include=\"GameEngine.Scripting.Runtime\">\n";
        xml << "      <HintPath>$(EngineBinDir)GameEngine.Scripting.Runtime.dll</HintPath>\n";
        xml << "      <Private>false</Private>\n";
        xml << "    </Reference>\n";
        xml << "  </ItemGroup>\n";
        // Package runtime assemblies (P1): baked so MSBuild consumers — IDE loads,
        // the dotnet CLI fallback, and the packaged Debug build's `dotnet build` —
        // resolve the same package types the editor's compile-server requests
        // reference live (CompileProject's desc.References). Editor-kind package
        // assemblies stay out for the same reason GameEngine.Editor.dll is
        // Private=false: GameEngine.Scripts.dll must load in the Player.
        // Regenerated by SetPackageCodeModules whenever the package set changes.
        {
            std::vector<std::string> packageAssemblies;
            {
                std::lock_guard<std::mutex> lock(m_PackageModulesMutex);
                for (const PackageCodeModule& module : m_PackageCSharpModules)
                {
                    if (module.Kind == PackageModuleRecord::ModuleKind::Runtime)
                        packageAssemblies.push_back(module.AssemblyName);
                }
            }
            if (!packageAssemblies.empty())
            {
                // Same anchoring as OutputPath: compiled package assemblies live
                // in Packages/ under the assemblies root.
                std::string packagesDir = assembliesDirStr;
                if (!packagesDir.empty() && packagesDir.back() != '/' && packagesDir.back() != '\\')
                    packagesDir += '/';
                packagesDir += "Packages/";
                xml << "  <PropertyGroup>\n";
                xml << "    <GamePackagesDir Condition=\"'$(GamePackagesDir)' == ''\">" << packagesDir
                    << "</GamePackagesDir>\n";
                xml << "  </PropertyGroup>\n";
                xml << "  <ItemGroup>\n";
                for (const std::string& name : packageAssemblies)
                {
                    xml << "    <Reference Include=\"" << name << "\" Condition=\"Exists('$(GamePackagesDir)"
                        << name << ".dll')\">\n";
                    xml << "      <HintPath>$(GamePackagesDir)" << name << ".dll</HintPath>\n";
                    xml << "      <Private>false</Private>\n";
                    xml << "    </Reference>\n";
                }
                xml << "  </ItemGroup>\n";
            }
        }
        // Source generator for IEntitySystem / GameSystem (EntitySystemGenerator)
        xml << "  <ItemGroup Condition=\"Exists('$(EngineBinDir)SourceGenerators/EntitySystemGenerator.dll')\">\n";
        xml << "    <Analyzer Include=\"$(EngineBinDir)SourceGenerators/EntitySystemGenerator.dll\" />\n";
        xml << "  </ItemGroup>\n";
        xml << "</Project>\n";

        // The engine targets: validation, diagnostics, and the package and reference assemblies an MSBuild
        // build (the IDE, the CLI fallback, the export) stages beside the scripts assembly.
        std::ostringstream targets;
        targets << "<Project>\n";
        targets << "  <!-- Written by the editor on every load: edit GameEngine.Scripts.csproj instead. -->\n";
        // Here and not in the props: the user's csproj comes after the props, so its own WarningsAsErrors would
        // replace this one.
        targets << "  <PropertyGroup>\n";
        targets << "    " << kGeneratorFailuresAreErrorsProperty << "\n";
        targets << "  </PropertyGroup>\n";
        EmitEngineBinDirValidationTarget(targets, "GameEngine.Scripting.Runtime.dll");
        // Diagnostics: dump which files are compiled and the C# compiler command line
        targets << "  " << kGeneratedScriptsProjectSignature << " BeforeTargets=\"CoreCompile\">\n";
        targets << "    <Message Importance=\"High\" Text=\"[Scripts.csproj] Compile items: @(Compile)\" />\n";
        targets << "    <Message Importance=\"High\" Text=\"[Scripts.csproj] Csc args: @(CscCommandLineArgs)\" />\n";
        targets << "  </Target>\n";
        // The package assemblies and the csproj's own Reference files.
        targets << "  <Target Name=\"StageScriptDependencies\" AfterTargets=\"Build\">\n";
        targets << "    <ItemGroup>\n";
        targets << "      <_ScriptDependency Include=\"@(RuntimeCopyLocalItems);@(ReferenceCopyLocalPaths)\" "
                   "Condition=\"'%(Extension)' == '.dll'\" KeepDuplicates=\"false\" />\n";
        targets << "    </ItemGroup>\n";
        targets << "    <Copy SourceFiles=\"@(_ScriptDependency)\" DestinationFolder=\"$(OutDir)"
                << ScriptingPaths::kScriptDependenciesFolderName << "\" SkipUnchangedFiles=\"true\" />\n";
        targets << "  </Target>\n";
        targets << "</Project>\n";

        if (!WriteTextIfChanged(propsPath, xml.str()) || !WriteTextIfChanged(targetsPath, targets.str()))
            return false;
        Logger::Log::Info("Scripts project engine files in {} are current (sources: {})", PathToNativeUtf8(projectDir),
                          includeRoot);
        return EnsureUserScriptsProject(projectPath, engineFilesExisted);
    }
    catch (const std::exception& e)
    {
        Logger::Log::Error("Exception while generating scripts project: {}", e.what());
        return false;
    }
}

void ScriptManager::BuildMissingOrOldEditorScripts()
{
    std::filesystem::path project;
    if (!EnsureEditorAutoProject(project))
        return;
    const std::filesystem::path assembly = m_EditorAssembliesDirectory / "GameEngine.Editor.dll";
    std::error_code ec;
    const bool isOld = ScriptingPaths::IsOfOlderScriptApi(assembly, ScriptingPaths::ResolveEngineManagedDirectory());
    if (isOld)
        Logger::Log::Warning("An older engine built the editor scripts assembly. It is built again.");
    if (!isOld && std::filesystem::exists(assembly, ec))
        return;
    try
    {
        if (const ScriptCompilationResult result = CompileProject(project, nullptr); !result.success)
            Logger::Log::Warning("Initial build of the editor scripts failed: {}", result.errorMessage);
    }
    catch (const std::exception& e)
    {
        Logger::Log::Warning("Exception during the initial build of the editor scripts: {}", e.what());
    }
}

bool ScriptManager::EnsureEditorAutoProject(std::filesystem::path& outProjectPath) const
{
    if (RefuseCompileWithPrebuiltScripts("EnsureEditorAutoProject"))
        return false;

    try
    {
        // Place the auto-generated project next to the executable so its output lands in the engine bin directory.
        std::filesystem::path assemblyDir = m_EditorAssembliesDirectory;
        std::error_code ec;
        std::filesystem::create_directories(assemblyDir, ec);

        std::filesystem::path projectPath = assemblyDir / "GameEngine.Editor.csproj";
        outProjectPath = projectPath;

        // Read errors leave existingContent empty: then no stale engine folder is reported.
        String existingContent;
        if (std::filesystem::exists(projectPath))
            (void)ReadFileTextShared(projectPath, existingContent);

        const std::filesystem::path exeDir = ApplicationPaths::GetExecutableDirectory();
        const std::filesystem::path engineBinDir = ScriptingPaths::ResolveEngineManagedDirectory();
        std::string engineBinDirAbs = PathToUtf8(engineBinDir);
        if (!engineBinDirAbs.empty() && engineBinDirAbs.back() != '/' && engineBinDirAbs.back() != '\\')
        {
            engineBinDirAbs.push_back('/');
        }

        // The Editor project normally lives in the engine bin directory itself, so the
        // baked default can be fully relocation-proof: $(MSBuildThisFileDirectory). Only
        // when the two diverge (macOS bundle redirect) does an absolute last-known-good
        // get baked — that layout regenerates on every Editor launch anyway.
        const bool projectLivesInEngineBin =
            IsPathUnder(assemblyDir, engineBinDir) && IsPathUnder(engineBinDir, assemblyDir);
        const std::string engineBinDirDefault =
            projectLivesInEngineBin ? std::string("$(MSBuildThisFileDirectory)") : engineBinDirAbs;

        ReportStaleEngineBinDir(existingContent, projectPath, engineBinDirDefault);

        // Source glob anchored to the csproj (exe-relative in the normal layout).
        const auto& scriptsRoot = m_EditorScriptsDirectory;
        bool includeIsRelative = false;
        std::string includeRoot = AnchorGeneratedPath(scriptsRoot, assemblyDir, exeDir, includeIsRelative);
        // Normalize to Windows separators for MSBuild globs
        std::string includeRootWin = includeRoot;
        for (auto& ch : includeRootWin)
        {
            if (ch == '/')
                ch = '\\';
        }

        std::ostringstream xml;
        xml << "<Project Sdk=\"Microsoft.NET.Sdk\">\n";
        xml << "  <PropertyGroup>\n";
        xml << "    <TargetFramework>" << kScriptTargetFramework << "</TargetFramework>\n";
        xml << "    <OutputType>Library</OutputType>\n";
        xml << "    <AssemblyName>GameEngine.Editor</AssemblyName>\n";
        xml << "    <RootNamespace>GameEngine.Editor</RootNamespace>\n";
        // The language settings CompileServerRequestDesc sends on the live path.
        xml << "    <AllowUnsafeBlocks>true</AllowUnsafeBlocks>\n";
        xml << "    <ImplicitUsings>enable</ImplicitUsings>\n";
        xml << "    <Nullable>enable</Nullable>\n";
        xml << "    <EnableDefaultItems>false</EnableDefaultItems>\n";
        xml << "    <AppendTargetFrameworkToOutputPath>false</AppendTargetFrameworkToOutputPath>\n";
        xml << "    <AppendRuntimeIdentifierToOutputPath>false</AppendRuntimeIdentifierToOutputPath>\n";
        xml << "    <OutputPath>$(MSBuildThisFileDirectory)</OutputPath>\n";
        // Default only: live builds pass -p:EngineBinDir (or the compile-server request
        // field), so a relocated Editor cannot poison them; the baked value serves IDE
        // loads and refreshes on every Editor launch.
        xml << "    <EngineBinDir Condition=\"'$(EngineBinDir)' == ''\">" << engineBinDirDefault << "</EngineBinDir>\n";
        xml << "    <ProduceReferenceAssembly>false</ProduceReferenceAssembly>\n";
        xml << "    <ProvideCommandLineArgs>true</ProvideCommandLineArgs>\n";
        xml << "  </PropertyGroup>\n";
        xml << "  <ItemGroup>\n";
        // obj/bin hold MSBuild outputs — including generated AssemblyInfo/
        // attribute .cs files from any csproj that ever built under this root
        // (e.g. the pre-migration Assets/Scripts project). Sweeping them into
        // the compile duplicates assembly attributes (CS0579).
        xml << "    <Compile Include=\"" << includeRootWin << "**\\*.cs\" Exclude=\""
            << includeRootWin << "**\\obj\\**;" << includeRootWin << "**\\bin\\**\" />\n";
        xml << "  </ItemGroup>\n";
        xml << "  <ItemGroup Condition=\"Exists('$(EngineBinDir)')\">\n";
        for (std::string_view assembly : ScriptingPaths::kScriptSurfaceAssemblyFileNames)
            xml << "    <GameEngineAbi Include=\"$(EngineBinDir)" << assembly << "\" Condition=\"Exists('$(EngineBinDir)" << assembly
                << "')\" />\n";
        xml << "  </ItemGroup>\n";
        xml << "  <ItemGroup>\n";
        xml << "    <Reference Include=\"%(GameEngineAbi.Filename)\">\n";
        xml << "      <HintPath>%(GameEngineAbi.FullPath)</HintPath>\n";
        xml << "      <Private>false</Private>\n";
        xml << "    </Reference>\n";
        xml << "  </ItemGroup>\n";
        EmitEngineBinDirValidationTarget(xml, ScriptingPaths::kScriptingAbiAssemblyFileName);
        xml << "  <Target Name=\"DumpCompileItems\" BeforeTargets=\"CoreCompile\">\n";
        xml << "    <Message Importance=\"High\" Text=\"[Editor.csproj] Compile items: @(Compile)\" />\n";
        xml << "    <Message Importance=\"High\" Text=\"[Editor.csproj] Csc args: @(CscCommandLineArgs)\" />\n";
        xml << "  </Target>\n";
        xml << "</Project>\n";

        // A project folder that contains this file watches it, so a write of the same text starts a reload.
        if (!WriteTextIfChanged(projectPath, xml.str()))
            return false;
        Logger::Log::Info("Auto-generated Editor project at {} is current (sources: {})", PathToNativeUtf8(projectPath), includeRoot);
        return true;
    }
    catch (const std::exception& e)
    {
        Logger::Log::Error("Exception while generating editor scripts project: {}", e.what());
        return false;
    }
}

void ScriptManager::OnFileChanged(const FileChangeEvent& event)
{
    // Shutdown sets m_ShuttingDown and then unsubscribes, which waits for a call
    // already running here. This is an early out; StartHotReload re-checks the
    // flag under the start mutex.
    if (!m_HotReloadEnabled || m_ShuttingDown.load(std::memory_order_relaxed))
    {
        return;
    }

    const auto ext = event.Path.extension();
    if (ext != ".cs" && ext != ".csproj" && !IsScriptRestoreInput(event.Path, GeneratedProjectPath()))
    {
        return;
    }

    Logger::Log::Debug("Script file changed: {} ({})", PathToNativeUtf8(event.Path), static_cast<int>(event.Type));

    // Trigger recompile and reload for any C# file, project file or restore input change
    {
        // RACE CONDITION FIX: Improved multiple hot-reload prevention with timeout
        static std::atomic<bool> hotReloadInProgress{false};
        static std::atomic<std::chrono::steady_clock::time_point> lastHotReloadStart{std::chrono::steady_clock::time_point{}};

        auto now = std::chrono::steady_clock::now();
        auto lastStart = lastHotReloadStart.load();

        // RACE CONDITION FIX: Reset flag if previous operation took too long (likely crashed)
        if (hotReloadInProgress.load() && (now - lastStart) > std::chrono::seconds(30))
        {
            Logger::Log::Warning("Hot-reload operation appears stuck, resetting flag after 30 seconds");
            hotReloadInProgress.store(false);
        }

        if (hotReloadInProgress.exchange(true))
        {
            Logger::Log::Debug("Hot-reload already in progress, ignoring file change: {}", PathToNativeUtf8(event.Path));
            return;
        }

        // Update start time
        lastHotReloadStart.store(now);

        // RACE CONDITION FIX: Ensure we reset the flag when done using RAII with timeout protection
        struct FlagGuard
        {
            std::atomic<bool>& flag;
            std::atomic<std::chrono::steady_clock::time_point>& startTime;
            FlagGuard(std::atomic<bool>& f, std::atomic<std::chrono::steady_clock::time_point>& st) : flag(f), startTime(st) {}
            ~FlagGuard()
            {
                flag.store(false);
                startTime.store(std::chrono::steady_clock::time_point{});
            }
        };
        FlagGuard flagGuard(hotReloadInProgress, lastHotReloadStart);

        // Propagate ChangedFiles to CompileServer for incremental strategy
        {
            std::vector<std::string> changed;
            changed.push_back(PathToUtf8(event.Path));
            SetChangedFilesForNextCompile(changed);
        }

        Logger::Log::Debug("File watcher triggered hot-reload for: {}", PathToNativeUtf8(event.Path));

        // Do not unload the current assembly immediately; keep it until the new one is ready.
        // The collectible assemblies approach handles file locking via stream-based loading,
        // and we unload the old assembly only after the new one has been loaded successfully.
        if (m_ClrHost.IsAssemblyLoaded())
        {
            Logger::Log::Debug("File watcher: Current assembly will be replaced after new one loads successfully");
            Logger::Log::Debug("Using collectible AssemblyLoadContext - no premature unloading needed");
        }

        // Never compile on this thread: the service dispatches every subscriber's
        // events for the directory from it, asset hot reload included.
        // StartTrackedHotReload hands the compile to the async pipeline, or to a
        // job-system reload when async hot reload is disabled.
        Logger::Log::Info("File watcher: Starting hot-reload for: {}", PathToNativeUtf8(event.Path));
        StartTrackedHotReload(GetScriptsAssemblyPath());
        Logger::Log::Debug("File watcher: Hot-reload started for: {}", PathToNativeUtf8(event.Path));
    }
}

Vector<std::filesystem::path> ScriptManager::FindProjectFiles() const
{
    Vector<std::filesystem::path> projectFiles;

    try
    {
        const std::filesystem::path scriptsDirectory = GetScriptsDirectory();
        for (const auto& entry : std::filesystem::recursive_directory_iterator(scriptsDirectory))
        {
            if (entry.is_regular_file() && entry.path().extension() == ".csproj")
            {
                projectFiles.push_back(entry.path());
            }
        }
    }
    catch (const std::filesystem::filesystem_error& e)
    {
        Logger::Log::Error("Error scanning for project files: {}", e.what());
    }

    return projectFiles;
}

bool ScriptManager::AreScriptDirectoriesOverlapping() const
{
    if (m_ScriptsDirectory.empty() || m_EditorScriptsDirectory.empty())
        return false;

    std::error_code ec;
    auto projectCanonical = std::filesystem::weakly_canonical(m_ScriptsDirectory, ec);
    if (ec) projectCanonical = m_ScriptsDirectory.lexically_normal();
    ec.clear();
    auto editorCanonical = std::filesystem::weakly_canonical(m_EditorScriptsDirectory, ec);
    if (ec) editorCanonical = m_EditorScriptsDirectory.lexically_normal();

    // Exact match: project Assets == editor Assets.
    if (projectCanonical == editorCanonical)
        return true;

    // Project is inside editor (e.g. <exe>/Assets/SubDir as project pointed at <exe>).
    auto rel = projectCanonical.lexically_relative(editorCanonical);
    if (!rel.empty() && *rel.begin() != "..")
        return true;

    // Editor is inside project (e.g. --project points to a parent of the exe dir).
    rel = editorCanonical.lexically_relative(projectCanonical);
    if (!rel.empty() && *rel.begin() != "..")
        return true;

    return false;
}

ScriptCompilationResult ScriptManager::ExecuteDotNetBuild(const std::filesystem::path& projectPath,
                                                          const std::filesystem::path& outputDir)
{
    ScriptCompilationResult result;
    result.success = false;
    result.outputPath = PathToNativeUtf8(outputDir);
    if (RefuseCompileWithPrebuiltScripts("ExecuteDotNetBuild"))
    {
        result.errorMessage = "Prebuilt scripts only: dotnet is never invoked";
        return result;
    }
    // The csproj's baked EngineBinDir is only a last-known-good for IDE loads; this
    // process knows where the engine actually lives, so pass it per invocation (same
    // contract as the compile-server request, issue #333). Trailing separator required:
    // HintPaths concatenate as $(EngineBinDir)GameEngine.*.dll.
    std::string engineBinDir = PathToUtf8(ScriptingPaths::ResolveEngineManagedDirectory());
    if (!engineBinDir.empty() && engineBinDir.back() != '/')
        engineBinDir += '/';
    // The launch reads its arguments as UTF-8.
    const std::vector<std::string> args = {
        "build",
        PathToNativeUtf8(projectPath),
        "--configuration",
        "Debug",
        "--verbosity",
        "minimal",
        "--output",
        PathToNativeUtf8(outputDir),
        "-p:ProduceReferenceAssembly=false",
        "-p:ProduceOnlyReferenceAssembly=false",
        "-p:EngineBinDir=" + engineBinDir,
    };

    Logger::Log::Info("Executing: dotnet build {}", PathToNativeUtf8(projectPath));
    Logger::Log::Info("Output directory: {}", PathToNativeUtf8(outputDir));

    const ShellProcessResult buildResult = RunProcessCaptured(DotnetHostCommand(), args);
    const std::string& output = buildResult.output;
    const int exitCode = buildResult.exitCode;

    if (exitCode == 0)
    {
        result.success = true;
        Logger::Log::Info("Script compilation successful!");
        if (!output.empty())
        {
            Logger::Log::Debug("Build output: {}", output);
        }
    }
    else
    {
        result.success = false;
        result.errorMessage = "dotnet build failed with exit code " + std::to_string(exitCode);
        if (!output.empty())
        {
            result.errorMessage += "\nOutput: " + output;
        }
        Logger::Log::Error("Script compilation failed: {}", result.errorMessage);
    }

    // Parse output for warnings (even on success).
    ParseBuildOutput(output, result);

    return result;
}

void ScriptManager::ParseBuildOutput(const String& output, ScriptCompilationResult& result)
{
    if (output.empty())
    {
        return;
    }

    // Parse MSBuild output for warnings and errors
    std::istringstream stream(output);
    std::string line;

    while (std::getline(stream, line))
    {
        // Look for warning patterns: "warning CS####:"
        if (line.find("warning CS") != std::string::npos)
        {
            result.warnings.push_back(line);
            Logger::Log::Debug("Build warning: {}", line);
        }
        // Look for error patterns: "error CS####:"
        else if (line.find("error CS") != std::string::npos)
        {
            if (!result.errorMessage.empty())
            {
                result.errorMessage += "\n";
            }
            result.errorMessage += line;
            Logger::Log::Debug("Build error: {}", line);
        }
        // Look for general build failed messages
        else if (line.find("Build FAILED") != std::string::npos)
        {
            if (!result.errorMessage.empty())
            {
                result.errorMessage += "\n";
            }
            result.errorMessage += line;
        }
    }
}

} // namespace GameEngine
