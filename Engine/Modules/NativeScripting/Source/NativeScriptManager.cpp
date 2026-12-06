#include "NativeScripting/NativeScriptManager.h"

#include "FileWatcher/FileWatcher.h"          // FileChangeEvent
#include "Assets/FileWatchingService.h"  // FileWatchingService, FilePattern, FileWatchSubscription
#include "ECS/ModuleRegistration.h"      // per-load registration stamp (C12)
#include "JobSystem/JobChannel.h" // async build dispatch
#include "Logger/Logger.h"
#include "Memory/FrameJoinedScope.h"
#include "NativeScripting/BuildCacheRecord.h"
#include "NativeScripting/CMakeInvoker.h"
#include "FileSystem/ScopedFileLock.h"
#include "NativeScripting/EngineBuildIdentity.h"
#include "NativeScripting/NativeScriptingABI.h"
#include "NativeScripting/NativeSourceTree.h"
#include "NativeSourceTree.h" // NativeSourceTree, the extension lists
#include "IdeWorkspaceFiles.h" // private: the IDE presets
#include "NativeScripting/PrebuiltModuleBinaries.h"
#include "NativeScripting/ToolchainFingerprint.h"
#include "NativeScripting/UserModuleHandle.h"
#include "NativeScripting/UserProjectGenerator.h"
#include "NativeScripting/UserSystemRegistry.h" // ClearUserSystems on reload
#include "PluginAPI/EnginePlugin.h"             // registration hold + abort purge (C12)
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <iterator>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <sstream>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_set>

namespace GameEngine
{
namespace NativeScripting
{

namespace
{
// User-edit debounce. Distinct from FileWatcher's 100ms Modified debounce: this
// waits for a burst of saves to quiesce before treating the sources as settled.
constexpr std::chrono::milliseconds kSourceDebounce{300};

// How often a WaitForModuleBuilds waiter re-checks its cancel predicate. The
// caller's cancel flag cannot notify the manager's condition variable, so the
// wait wakes on this period to look; a Tick that settles the builds wakes it
// at once.
constexpr std::chrono::milliseconds kSettleCancelCheckPeriod{100};

// Deletes one build of the active folder: a folder's module image first, then the rest. On Windows an image
// that a process still maps cannot be deleted, and then the whole folder stays with its debug data. An entry
// that is not a folder by its own status (a file, a link) is removed as one entry: no link is followed.
bool RemoveModuleBuild(const std::filesystem::path& entry, const std::string& moduleId)
{
    std::error_code ec;
    std::error_code removeEc;
    if (std::filesystem::symlink_status(entry, ec).type() != std::filesystem::file_type::directory)
        return std::filesystem::remove(entry, removeEc) && !removeEc;
    const std::filesystem::path imageExtension = std::filesystem::path(PrebuiltModuleFileName(moduleId)).extension();
    for (std::filesystem::directory_iterator it(entry, ec), end; !ec && it != end; it.increment(ec))
    {
        std::error_code imageEc;
        if (it->path().extension() == imageExtension && !std::filesystem::remove(it->path(), imageEc))
            return false;
    }
    return std::filesystem::remove_all(entry, removeEc) > 0 && !removeEc;
}

// Surfaces silent scan misses of a build that ran the component scan: an empty result, a
// conservatively-skipped struct, or a macro-free component stranded in a .cpp all build green but
// register nothing. A build that did not scan (no source changed) has no counts and logs nothing.
void LogScanMisses(const ComponentScanStats& stats, const NativeBuildConfig& config)
{
    if (stats.Reflected == 0)
        Logger::Log::Warning("[NativeScripting] component scan of {} found 0 components — "
                             "check that components inherit {} and are declared in a header",
                             PathToUtf8(config.SourceDir), config.DetectBase);
    if (stats.Skipped > 0)
        Logger::Log::Warning("[NativeScripting] component scan skipped {} struct(s) with "
                             "non-POD/virtual/macro-hidden fields (see scan output)", stats.Skipped);
    if (stats.SourceFileWarnings > 0)
        Logger::Log::Warning("[NativeScripting] {} component(s) inheriting {} are in .cpp files and "
                             "will NOT be registered — move them to a header", stats.SourceFileWarnings, config.DetectBase);
    if (stats.Elements > 0)
        Logger::Log::Info("[NativeScripting] {} component(s) are held in a field of another component, so Add "
                          "Component does not offer them; to add one on its own as well, register it with "
                          "GE_REGISTER_COMPONENT instead of inheriting {}",
                          stats.Elements, config.DetectBase);
}

// Set the result's one-line failure summary and log it. Returns false so callers can
// `return LogFail(...)` from bool paths.
bool LogFail(NativeBuildResult& result, std::string msg)
{
    result.Error = std::move(msg);
    Logger::Log::Error("[NativeScripting] {}", result.Error);
    return false;
}

// True for a compiler or linker error line of a build's output: MSVC ("file(line,col): error C…" /
// "error LNK"), clang/gcc ("file:line:col: error:"), and "fatal error".
bool IsCompilerErrorLine(std::string_view line)
{
    return line.find(": error") != std::string_view::npos || line.find("error C") != std::string_view::npos ||
           line.find("fatal error") != std::string_view::npos;
}

// Log each compiler or linker error line of the captured build output, so the build console shows
// why the build failed (not just "exit 1"). Capped so a large build cannot flood the log.
void LogCompilerErrors(const std::string& buildOutput, const std::filesystem::path& buildDir)
{
    constexpr int kMaxErrorLines = 40;
    std::istringstream stream(buildOutput);
    std::string line;
    int logged = 0;
    while (std::getline(stream, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (!IsCompilerErrorLine(line))
            continue;
        if (logged >= kMaxErrorLines)
        {
            Logger::Log::Error("[NativeScripting]   … more errors truncated; see the build output in {}",
                               PathToUtf8(buildDir));
            break;
        }
        Logger::Log::Error("[NativeScripting]   {}", line);
        ++logged;
    }
}

// The size of a failed build over its whole output ("2 units failed, with 3 errors"), or empty when the
// output holds no error line. A unit is a Ninja "FAILED:" line. When a unit stopped at the compiler's
// error limit (clang's "too many errors emitted", MSVC's C1003), the error count is a floor and the text says so.
std::string DescribeBuildBreak(const std::string& buildOutput)
{
    std::size_t units = 0;
    std::size_t errors = 0;
    bool stoppedAtLimit = false;
    for (const std::string_view line : Split(buildOutput, '\n'))
    {
        if (line.starts_with("FAILED: "))
            ++units;
        else if (line.find("too many errors emitted") != std::string_view::npos ||
                 line.find("error C1003") != std::string_view::npos)
            stoppedAtLimit = true;
        else if (IsCompilerErrorLine(line))
            ++errors;
    }
    if (errors == 0)
        return {};
    std::string text;
    if (units > 0)
        text = FormatCount(units, "unit", "units") + " failed, with ";
    text += (stoppedAtLimit ? "at least " : "") + FormatCount(errors, "error", "errors");
    if (stoppedAtLimit)
        text += " (a unit stopped at the compiler's error limit)";
    return text;
}

// The first line of a build's output that reports a compiler or linker error ("file.cpp(296):
// error C2059: ..." from MSVC, "file.cpp:296:5: error: ..." from clang and gcc), else the
// result's one-line failure summary.
std::string FirstErrorLine(const NativeBuildResult& result)
{
    std::size_t start = 0;
    while (start < result.Output.size())
    {
        std::size_t end = result.Output.find('\n', start);
        if (end == std::string::npos)
            end = result.Output.size();
        const std::string_view line(result.Output.data() + start, end - start);
        if (line.find(": error") != std::string_view::npos || line.find(": fatal error") != std::string_view::npos)
        {
            const std::size_t first = line.find_first_not_of(" \t");
            const std::size_t last = line.find_last_not_of(" \t\r");
            return std::string(line.substr(first, last - first + 1));
        }
        start = end + 1;
    }
    return result.Error;
}

// The header path of a compiler error that reports an #include it cannot open (MSVC C1083,
// clang "file not found", gcc "No such file or directory"), or empty for any other line.
std::string_view MissingIncludeOf(std::string_view line)
{
    constexpr std::string_view kMsvc = "Cannot open include file: '";
    constexpr std::string_view kClang = "' file not found";
    constexpr std::string_view kGcc = ": No such file or directory";
    constexpr std::string_view kFatal = "fatal error: ";
    if (const std::size_t at = line.find(kMsvc); at != std::string_view::npos)
    {
        const std::size_t start = at + kMsvc.size();
        const std::size_t end = line.find('\'', start);
        return end == std::string_view::npos ? std::string_view{} : line.substr(start, end - start);
    }
    if (const std::size_t end = line.find(kClang); end != std::string_view::npos)
    {
        const std::size_t open = line.rfind('\'', end - 1);
        return open == std::string_view::npos ? std::string_view{} : line.substr(open + 1, end - open - 1);
    }
    const std::size_t fatal = line.find(kFatal);
    const std::size_t end = line.find(kGcc);
    if (fatal == std::string_view::npos || end == std::string_view::npos || end < fatal + kFatal.size())
        return {};
    return line.substr(fatal + kFatal.size(), end - fatal - kFatal.size());
}

// The public folders of `dependency` relative to its package root, joined, or "none".
std::string DescribePublicFolders(const NativeModuleDependency& dependency)
{
    std::vector<std::string> folders;
    for (const std::filesystem::path& dir : dependency.IncludeDirs)
        folders.push_back(PathToUtf8(dir.lexically_relative(dependency.PackageRootDir)));
    return folders.empty() ? std::string("none") : Join(folders, ", ");
}

bool IsInAPublicFolder(const std::filesystem::path& header, const NativeModuleDependency& dependency)
{
    return std::any_of(dependency.IncludeDirs.begin(), dependency.IncludeDirs.end(),
                       [&header](const std::filesystem::path& dir) { return !RelativePathUnderRoot(header, dir).empty(); });
}

// One line for each include that the build could not open whose header a module that `config`
// includes holds outside its public folders: it names the package, its public folders and the fix.
std::vector<std::string> DescribeNotPublicIncludes(const std::string& buildOutput, const NativeBuildConfig& config)
{
    std::vector<std::string> lines;
    std::vector<std::string> seen;
    for (const std::string_view line : Split(buildOutput, '\n'))
    {
        const std::string include(MissingIncludeOf(line));
        if (include.empty() || std::find(seen.begin(), seen.end(), include) != seen.end())
            continue;
        seen.push_back(include);
        for (const NativeModuleDependency& dependency : config.Dependencies)
        {
            const std::vector<std::filesystem::path> headers =
                FindHeadersUnder(dependency.SourceDir, dependency.PackageRootDir, PathFromUtf8(include));
            if (headers.empty())
                continue;
            // A public header included by a path its folder does not hold: the compiler's line says it.
            if (std::any_of(headers.begin(), headers.end(), [&dependency](const std::filesystem::path& header) {
                    return IsInAPublicFolder(header, dependency);
                }))
                break;
            lines.push_back("'" + include + "' is in package '" + dependency.PackageName +
                            "' but not in a public include folder. Public folders of '" + dependency.PackageName +
                            "': " + DescribePublicFolders(dependency) +
                            ". Move the header there, or add its folder to \"publicInclude\" in " +
                            PathToUtf8(dependency.PackageRootDir / "package.json") + ".");
            break;
        }
    }
    return lines;
}

// The outcome of one module of a build batch, until the completion task applies it.
struct ModuleOutcome
{
    std::filesystem::path Dll; // empty on build failure, and for a module the batch holds back
    std::string ModuleId;
    std::filesystem::path BuildDir;
    std::filesystem::path ActiveDir;
    NativeBuildResult Result;
    std::string FullDigest;
    std::string AbiDigest;
    bool IsPackageModule = false;
    std::size_t LoadOrder = 0;
    // The modules whose public headers this module can include (NativeBuildConfig::Dependencies).
    std::vector<NativeModuleDependency> IncludedModules;
};

// A module of a build batch whose new build did not load, and the reason.
struct NotLoadedModule
{
    std::string ModuleId;
    bool BuildFailed = false; // false: the load refused the build, or the batch held it back
};

// The dependencies of `config` whose headers the module includes: those with include folders.
std::vector<NativeModuleDependency> IncludedDependencies(const NativeBuildConfig& config)
{
    std::vector<NativeModuleDependency> included;
    for (const NativeModuleDependency& dependency : config.Dependencies)
    {
        if (!dependency.IncludeDirs.empty())
            included.push_back(dependency);
    }
    return included;
}

bool ContainsModule(const std::vector<std::string>& moduleIds, const std::string& moduleId)
{
    return std::find(moduleIds.begin(), moduleIds.end(), moduleId) != moduleIds.end();
}

// Why `moduleId` must not load its new build, or empty. A module built against new headers of a module
// it includes must not run beside the old image of that module: it waits while that module has no new
// build loaded in this batch (`batch`, `notLoaded`), or, outside this batch, is in `failedModules`.
std::string HoldReason(const std::string& moduleId, const std::vector<NativeModuleDependency>& includedModules,
                       const std::vector<std::string>& batch, const std::vector<NotLoadedModule>& notLoaded,
                       const std::vector<std::string>& failedModules)
{
    for (const NativeModuleDependency& included : includedModules)
    {
        std::string what;
        if (ContainsModule(batch, included.ModuleName))
        {
            const auto it = std::find_if(notLoaded.begin(), notLoaded.end(), [&included](const NotLoadedModule& module) {
                return module.ModuleId == included.ModuleName;
            });
            if (it == notLoaded.end())
                continue;
            what = it->BuildFailed ? "failed to build" : "did not load its new build";
        }
        else if (ContainsModule(failedModules, included.ModuleName))
            what = "did not load its last build";
        else
            continue;
        return "Native module '" + moduleId + "' did not load its new build: module '" + included.ModuleName +
               "' of package '" + included.PackageName + "', which it includes, " + what + ". Fix the errors of '" +
               included.ModuleName + "' in the Log; both modules load together.";
    }
    return {};
}

// The warning for `moduleId`, which keeps its earlier build while the modules `newer` that it includes
// mapped a newer build: the two builds use different headers.
std::string DescribeOlderHeaders(const std::string& moduleId, const std::vector<NativeModuleDependency>& newer)
{
    std::vector<std::string> modules;
    for (const NativeModuleDependency& included : newer)
        modules.push_back("'" + included.ModuleName + "' (package '" + included.PackageName + "')");
    return "Native module '" + moduleId + "' keeps its earlier build, which uses older headers of " +
           Join(modules, ", ") + ". Code of the earlier build can read the types that the modules share with the "
           "old layout. Fix the errors of '" + moduleId + "' before you enter Play mode.";
}

} // namespace

NativeScriptManager::NativeScriptManager() = default;

NativeScriptManager::~NativeScriptManager()
{
    Shutdown();
}

bool NativeScriptManager::Initialize(JobSystem::WorkStealingThreadPool* jobSystem)
{
    if (m_Initialized)
        return true;
    if (jobSystem)
    {
        m_BuildChannel = std::make_unique<JobSystem::JobChannel>(
            *jobSystem, JobSystem::JobChannelDesc{.Name = "Native module builds", .MaxRunning = 1});
    }
    {
        std::lock_guard<std::mutex> lock(m_SettleMutex);
        m_Initialized = true;
        m_ShutDown = false;
    }
    // Warm the fast-build toolchain (Ninja + cached MSVC env) so it is ready before the first
    // user build: a job with a JobSystem; without one, POSIX detects here and Windows does not.
    m_Toolchain.WarmAsync(jobSystem);
    Logger::Log::Info("[NativeScripting] NativeScriptManager initialized");
    return true;
}

void NativeScriptManager::Shutdown()
{
    if (!m_Initialized)
        return;
    // Cancel + join any dispatched build before tearing down: the JobSystem is reset only
    // AFTER this manager is destroyed, so a running build still holds `this`. Tick starts a
    // build only while none is in flight, so m_BuildTask is the only job of the channel.
    m_CancelBuild.store(true, std::memory_order_relaxed);
    // Same lifetime rule for the toolchain warm job: Detect() uses m_Toolchain. JoinWarm cancels
    // the probes, so it runs before the build wait: a build waits in WaitUntilReady until the
    // detection completes.
    m_Toolchain.JoinWarm();
    m_BuildTask.Wait();
    m_BuildTask = JobSystem::TaskHandle{};
    m_BuildChannel.reset();

    m_WatchSubscriptions.clear(); // RAII unsubscribe; waits out a running callback
    m_WatchedTrees.clear();
    m_PendingChange.store(false, std::memory_order_relaxed);
    m_RebuildRequested.store(false, std::memory_order_relaxed);
    m_DeferredEditorModules.clear();

    // The completion task of a build still in flight will never run, so a thread in
    // WaitForModuleBuilds is woken to return ShutDown, and the manager stays alive
    // until the last one has left.
    {
        std::unique_lock<std::mutex> lock(m_SettleMutex);
        m_Initialized = false;
        m_ShutDown = true;
        m_SettleCondition.notify_all();
        m_SettleCondition.wait(lock, [this] { return m_SettleWaiters == 0; });
    }
    Logger::Log::Info("[NativeScripting] NativeScriptManager shutdown");
}

void NativeScriptManager::WatchSources()
{
    // Unsubscribe before the trees change: a watcher thread may be reading them.
    m_WatchSubscriptions.clear();
    m_WatchedTrees.clear();

    std::vector<std::filesystem::path> roots;
    for (const NativeBuildConfig& config : ModuleConfigs())
    {
        const std::vector<std::filesystem::path> treeRoots = m_WatchedTrees.emplace_back(config).Roots();
        for (const std::filesystem::path& root : treeRoots)
            roots.push_back(root.lexically_normal());
    }
    std::sort(roots.begin(), roots.end());
    roots.erase(std::unique(roots.begin(), roots.end()), roots.end());

    // FilePattern takes std::unordered_set<std::string> at the FileWatchingService API boundary.
    std::unordered_set<std::string> extensions;
    extensions.insert(kNativeTranslationUnitExtensions.begin(), kNativeTranslationUnitExtensions.end());
    extensions.insert(kNativeHeaderExtensions.begin(), kNativeHeaderExtensions.end());

    auto& service = FileWatchingService::GetInstance();
    for (const std::filesystem::path& root : roots)
    {
        std::error_code ec;
        if (!std::filesystem::is_directory(root, ec))
        {
            Logger::Log::Warning(
                "[NativeScripting] native source folder does not exist, so no edit in it starts a rebuild: {}",
                PathToUtf8(root));
            continue;
        }
        const FilePattern pattern(root, ".*", extensions, /*recursive*/ true);
        m_WatchSubscriptions.push_back(MakeUnique<FileWatchSubscription>(
            service.Subscribe(pattern, [this](const FileChangeEvent& e) { OnFileChanged(e); })));
        Logger::Log::Info("[NativeScripting] watching native sources under {}", PathToUtf8(root));
    }
    if (!m_WatchSubscriptions.empty())
        service.StartWatching();
}

void NativeScriptManager::OnFileChanged(const FileChangeEvent& event)
{
    const bool isModuleSource = std::any_of(m_WatchedTrees.begin(), m_WatchedTrees.end(),
                                            [&event](const NativeSourceTree& tree) { return tree.Contains(event.Path); });
    if (!isModuleSource)
        return;
    {
        std::lock_guard<std::mutex> lock(m_DirtyMutex);
        m_PendingChange.store(true, std::memory_order_relaxed);
        m_LastChangeTime = std::chrono::steady_clock::now();
    }
    Logger::Log::Debug("[NativeScripting] native source changed: {}", PathToUtf8(event.Path));
}

void NativeScriptManager::Tick()
{
    if (!m_Initialized)
        return;

    // Held for the whole body: WaitForModuleBuilds observes the build state only
    // between Ticks (see m_SettleMutex). Uncontended on every frame in which no export waits.
    std::lock_guard<std::mutex> settleLock(m_SettleMutex);
    m_TickThread = std::this_thread::get_id();
    if (m_SettleWaiters > 0)
        m_SettleCondition.notify_all(); // waiters re-check after this Tick releases the lock

    // Drain completed-build results (load/register + the editor callback run here, on
    // the main thread). Cheap when empty.
    ProcessMainThreadTasks();

    if (m_IdeWorkspacePending && m_Toolchain.DetectionFinished())
        WriteIdeWorkspaceFiles();

    // The editor-only modules a pass held back build as soon as its shipped modules are applied,
    // unless a rebuild is requested or a source change settles: that pass goes first (KickBuild
    // collects the held modules again), or play would wait out every editor-only compile.
    if (!m_DeferredEditorModules.empty() && !m_BuildInFlight.load(std::memory_order_relaxed) &&
        !m_RebuildRequested.load(std::memory_order_relaxed) && !m_PendingChange.load(std::memory_order_relaxed))
    {
        std::vector<StaleModule> editorModules = std::move(m_DeferredEditorModules);
        m_DeferredEditorModules.clear();
        const bool initialPass = m_DeferredEditorModulesInitialPass;
        m_DeferredEditorModulesInitialPass = false;
        DispatchBuildBatch(std::move(editorModules), initialPass);
    }

    // Settle debounce: coalesce a burst of saves into one rebuild request.
    if (m_PendingChange.load(std::memory_order_relaxed))
    {
        bool settled = false;
        {
            std::lock_guard<std::mutex> lock(m_DirtyMutex);
            if (m_PendingChange.load(std::memory_order_relaxed) &&
                (std::chrono::steady_clock::now() - m_LastChangeTime) >= kSourceDebounce)
            {
                m_PendingChange.store(false, std::memory_order_relaxed);
                settled = true;
            }
        }
        if (settled)
            ProcessSettledChange();
    }

    // Kick a requested rebuild once the previous build is free and the throttle window
    // since its COMPLETION has elapsed (m_LastBuildCompleteTime starts at the epoch, so
    // the first kick is immediate).
    if (m_RebuildRequested.load(std::memory_order_relaxed) && !m_BuildInFlight.load(std::memory_order_relaxed) &&
        (std::chrono::steady_clock::now() - m_LastBuildCompleteTime) >= kBuildThrottle)
    {
        m_RebuildRequested.store(false, std::memory_order_relaxed);
        KickBuild();
    }
}

bool NativeScriptManager::IsModuleBuildPendingLocked() const
{
    // A requested build's stale set is unknown until its kick, so a request counts;
    // a dispatched build counts only while it holds a shipped module (KickBuild never
    // batches editor-only modules with shipped ones: they wait in m_DeferredEditorModules).
    return m_PendingChange.load(std::memory_order_relaxed) ||
           m_RebuildRequested.load(std::memory_order_relaxed) ||
           (m_BuildInFlight.load(std::memory_order_relaxed) && !m_ShippedModulesBuilding.empty());
}

bool NativeScriptManager::IsShippedBuildDeferredLocked() const
{
    return m_DeferredReloadPending.load(std::memory_order_relaxed) ||
           std::any_of(m_DeferredBuildLoads.begin(), m_DeferredBuildLoads.end(),
                       [](const DeferredBuildLoad& deferred) { return deferred.Shipped; });
}

void NativeScriptManager::RecordModuleOutcomeLocked(const std::string& moduleId, bool succeeded)
{
    const auto it = std::find(m_FailedShippedModules.begin(), m_FailedShippedModules.end(), moduleId);
    if (succeeded)
    {
        if (it != m_FailedShippedModules.end())
            m_FailedShippedModules.erase(it);
        m_FirstBuildErrors.Erase(moduleId);
        return;
    }
    if (it == m_FailedShippedModules.end() && !m_EditorModuleIds.Contains(moduleId))
        m_FailedShippedModules.push_back(moduleId);
}

std::uint64_t NativeScriptManager::MappedGeneration(const std::string& moduleId) const
{
    std::uint64_t generation = 0;
    for (const LoadedModule& module : m_LoadedModules)
    {
        if (module.ModuleId == moduleId)
            generation = std::max(generation, module.Generation);
    }
    return generation;
}

std::vector<NativeModuleDependency> NativeScriptManager::IncludedModulesOf(const std::string& moduleId) const
{
    for (const NativeBuildConfig& config : m_PackageConfigs)
    {
        if (config.ModuleName == moduleId)
            return IncludedDependencies(config);
    }
    if (m_HaveConfig && m_BuildConfig.ModuleName == moduleId)
        return IncludedDependencies(m_BuildConfig);
    return {};
}

void NativeScriptManager::WarnOfModulesLeftOnOlderHeaders(const std::vector<std::string>& flushed,
                                                         const std::vector<std::string>& loadedInFlush) const
{
    // A requested build has an unknown stale set: every module waits for its outcome.
    if (m_PendingChange.load(std::memory_order_relaxed) || m_RebuildRequested.load(std::memory_order_relaxed))
        return;
    std::vector<std::string> checked = m_ModulesBuilding;
    for (const StaleModule& waiting : m_DeferredEditorModules)
        checked.push_back(waiting.Config.ModuleName);
    for (const LoadedModule& module : m_LoadedModules)
    {
        if (ContainsModule(flushed, module.ModuleId) || ContainsModule(checked, module.ModuleId))
            continue;
        checked.push_back(module.ModuleId);
        const std::vector<NativeModuleDependency> included = IncludedModulesOf(module.ModuleId);
        if (std::any_of(included.begin(), included.end(), [&loadedInFlush](const NativeModuleDependency& dependency) {
                return ContainsModule(loadedInFlush, dependency.ModuleName);
            }))
            WarnOfOlderHeaders(module.ModuleId, nullptr);
    }
}

void NativeScriptManager::RecordNotLoadedLocked(const std::string& moduleId, NativeBuildResult& result)
{
    if (!m_EditorModuleIds.Contains(moduleId))
        m_FirstBuildErrors.InsertOrAssign(moduleId, FirstErrorLine(result));
    WarnOfOlderHeaders(moduleId, &result.Output);
}

void NativeScriptManager::WarnOfOlderHeaders(const std::string& moduleId, std::string* output) const
{
    const FlatMap<std::string, std::uint64_t>* atLoad = m_IncludedGenerations.Find(moduleId);
    if (!atLoad || MappedGeneration(moduleId) == 0)
        return;
    std::vector<NativeModuleDependency> newer;
    for (const NativeModuleDependency& included : IncludedModulesOf(moduleId))
    {
        // No entry: the module did not include that module when it loaded, so it uses none of its headers.
        const std::uint64_t* generation = atLoad->Find(included.ModuleName);
        if (generation && MappedGeneration(included.ModuleName) > *generation)
            newer.push_back(included);
    }
    if (newer.empty())
        return;
    const std::string warning = DescribeOlderHeaders(moduleId, newer);
    Logger::Log::Warning("[NativeScripting] {}", warning);
    if (output)
        *output += warning + "\n";
}

NativeScriptManager::ModuleBuildWaitResult NativeScriptManager::WaitForModuleBuilds(
    const std::function<bool()>& isCancelled, const ModuleBuildWaitReport& report)
{
    ModuleBuildWaitResult result;
    std::unique_lock<std::mutex> lock(m_SettleMutex);
    if (m_TickThread == std::this_thread::get_id())
    {
        Logger::Log::Error("[NativeScripting] WaitForModuleBuilds ran on the thread that runs Tick, where "
                           "the builds it waits for can never finish; call it from a worker thread");
        result.Outcome = ModuleBuildWaitOutcome::CalledFromTickThread;
        return result;
    }
    ++m_SettleWaiters;
    std::optional<std::vector<std::string>> reportedModules;
    for (;;)
    {
        if (m_ShutDown)
        {
            result.Outcome = ModuleBuildWaitOutcome::ShutDown;
            break;
        }
        if (!IsModuleBuildPendingLocked())
        {
            if (IsShippedBuildDeferredLocked())
            {
                result.Outcome = ModuleBuildWaitOutcome::DeferredByPlayMode;
                for (const DeferredBuildLoad& deferred : m_DeferredBuildLoads)
                {
                    if (deferred.Shipped)
                        result.DeferredModules.push_back(deferred.ModuleId);
                }
                break;
            }
            result.Outcome = ModuleBuildWaitOutcome::Settled;
            result.FailedModules = m_FailedShippedModules;
            break;
        }
        const bool reportDue = !reportedModules || *reportedModules != m_ShippedModulesBuilding;
        if (reportDue)
            reportedModules = m_ShippedModulesBuilding;
        lock.unlock();
        const bool cancelled = isCancelled();
        if (!cancelled && reportDue)
            report(*reportedModules);
        lock.lock();
        if (cancelled)
        {
            result.Outcome = ModuleBuildWaitOutcome::Cancelled;
            break;
        }
        if (!reportDue)
            m_SettleCondition.wait_for(lock, kSettleCancelCheckPeriod);
    }
    --m_SettleWaiters;
    m_SettleCondition.notify_all(); // Shutdown waits for the last waiter to leave
    return result;
}

void NativeScriptManager::ProcessSettledChange()
{
    if (m_HotReloadDeferred.load(std::memory_order_relaxed))
    {
        m_DeferredReloadPending.store(true, std::memory_order_relaxed);
        Logger::Log::Info("[NativeScripting] source change deferred until play-mode exits");
        return;
    }
    RequestRebuild();
}

void NativeScriptManager::SetHotReloadDeferred(bool deferred)
{
    m_HotReloadDeferred.store(deferred, std::memory_order_relaxed);
}

bool NativeScriptManager::TriggerDeferredHotReloadIfPending()
{
    // Held for the whole flush, as Tick holds it: the record writes below must not
    // race an export that reads the records (WaitForModuleBuilds).
    std::lock_guard<std::mutex> settleLock(m_SettleMutex);
    const bool sourcePending = m_DeferredReloadPending.exchange(false, std::memory_order_relaxed);
    const bool buildPending = !m_DeferredBuildLoads.empty();

    // Apply builds that completed during play first: their DLLs are newer than the
    // last-good caches, and a source edit made during play rebuilds on top of them
    // below. This is the completion task's load path (in the same module order),
    // replayed now that play has exited.
    if (buildPending)
    {
        std::vector<DeferredBuildLoad> deferredLoads = std::move(m_DeferredBuildLoads);
        m_DeferredBuildLoads.clear();
        std::vector<std::string> flushed;
        for (const DeferredBuildLoad& deferred : deferredLoads)
            flushed.push_back(deferred.ModuleId);
        std::vector<NotLoadedModule> notLoaded;
        std::vector<std::string> loadedInFlush;
        for (DeferredBuildLoad& deferred : deferredLoads)
        {
            // The batch held its modules before it stashed them. A load that this flush refuses or holds
            // holds back each later stashed module that includes that module.
            const std::string holdReason = HoldReason(deferred.ModuleId, IncludedModulesOf(deferred.ModuleId), flushed,
                                                      notLoaded, m_FailedShippedModules);
            if (!holdReason.empty())
            {
                LogFail(deferred.Result, holdReason);
                notLoaded.push_back(NotLoadedModule{deferred.ModuleId, false});
                RecordNotLoadedLocked(deferred.ModuleId, deferred.Result);
                RecordModuleOutcomeLocked(deferred.ModuleId, false);
                if (m_OnBuildComplete)
                    m_OnBuildComplete(deferred.Result);
                continue;
            }
            Logger::Log::Info("[NativeScripting] applying module build deferred during play-mode: {}",
                              PathToUtf8(deferred.Dll));
            if (m_OnBeforeReload)
                m_OnBeforeReload();
            LoadModule(deferred.Dll, deferred.ModuleId, deferred.Result);
            if (deferred.Result.Registered)
            {
                RecordLoadedBuild(deferred.BuildDir, deferred.ActiveDir, deferred.ModuleId, deferred.FullDigest,
                                  deferred.AbiDigest, deferred.Dll);
                if (m_OnAfterReload)
                    m_OnAfterReload();
            }
            if (deferred.Result.Registered)
                loadedInFlush.push_back(deferred.ModuleId);
            else
            {
                notLoaded.push_back(NotLoadedModule{deferred.ModuleId, false});
                RecordNotLoadedLocked(deferred.ModuleId, deferred.Result);
            }
            RecordModuleOutcomeLocked(deferred.ModuleId, deferred.Result.Registered);
            if (m_OnBuildComplete)
                m_OnBuildComplete(deferred.Result);
        }
        // A source edit made during play rebuilds every stale module next; its outcome decides then.
        if (!sourcePending)
            WarnOfModulesLeftOnOlderHeaders(flushed, loadedInFlush);
    }

    if (sourcePending)
    {
        Logger::Log::Info("[NativeScripting] flushing deferred native source rebuild");
        RequestRebuild();
    }
    return sourcePending || buildPending;
}

NativeBuildResult NativeScriptManager::BuildAndLoad(const NativeBuildConfig& config)
{
    NativeBuildResult result;
    if (!config.PrebuiltDir.empty() && TryLoadPrebuiltPackageModule(config, result))
        return result;
    result = NativeBuildResult{};
    const std::filesystem::path dll = BuildOnly(config, result);
    if (!dll.empty())
        LoadModule(dll, config.ModuleName, result);
    return result;
}

bool NativeScriptManager::LoadPrebuiltUserModule(const std::filesystem::path& projectRoot,
                                                 const std::string& moduleId,
                                                 const std::filesystem::path& prebuiltDir)
{
    // Shipped package binaries beat cached builds, mirroring BuildAndLoad. A
    // prebuilt-only package (P3) has no editor build-cache record at all in a
    // dev-layout run, so without this probe it loaded in the editor and in
    // packaged games but never in a dev Player.
    if (!prebuiltDir.empty())
    {
        NativeBuildConfig prebuiltConfig;
        prebuiltConfig.ModuleName = moduleId;
        prebuiltConfig.PrebuiltDir = prebuiltDir;
        NativeBuildResult prebuiltResult;
        if (TryLoadPrebuiltPackageModule(prebuiltConfig, prebuiltResult))
            return true;
    }

    if (projectRoot.empty())
        return false;
    const bool projectModule = prebuiltDir.empty() && moduleId == NativeBuildConfig{}.ModuleName;
    if (projectModule)
        m_ProjectHasUnbuiltScripts = false;

    // `projectRoot` is a project root or a package module's writable cache dir. The editor's record
    // (WriteBuildCache) is in the cache of the running configuration. No source digest is checked
    // here; the engine identity check below covers a machine-global package cache.
    std::filesystem::path buildDir;
    std::optional<BuildCacheRecord> cache = FindNativeModuleBuildRecord(projectRoot, EngineBuildConfiguration(), buildDir);
    if (!cache)
    {
        // Packaged game: BuildPipeline stages the record into a flat NativeScripts/ directory
        // in the game's content root (= the project root): beside the executable on
        // Windows/Linux, with the DLL; Contents/Resources in a macOS bundle, whose dylib is in
        // Contents/Frameworks and recorded relative to it.
        buildDir = projectRoot / "NativeScripts";
        cache = ReadBuildCacheRecord(buildDir);
    }
    if (!cache)
    {
        // The module exists when another configuration built it: name the build to make.
        if (const std::vector<std::string> built = FindNativeModuleBuildConfigurations(projectRoot); !built.empty())
        {
            Logger::Log::Warning("[NativeScripting] no {} build of native module '{}' in {}; its cache holds a build "
                                 "of {} only. Open the project in a {} editor to build it.",
                                 EngineBuildConfiguration(), moduleId, PathToUtf8(projectRoot),
                                 Join(built, ", ", " and "), EngineBuildConfiguration());
            m_ProjectHasUnbuiltScripts = projectModule;
            return false;
        }
        // The folder the editor builds the project's module from.
        if (projectModule && HasWatchedNativeSource(ProjectNativeSourceRoot(projectRoot)))
        {
            Logger::Log::Error("[NativeScripting] project {} has native script sources and no built module: the "
                               "components, systems and render passes its scripts register are missing. Open the "
                               "project in a {} editor, which builds the scripts and lists their errors, or export "
                               "the game, which builds them first.",
                               PathToUtf8(projectRoot), EngineBuildConfiguration());
            m_ProjectHasUnbuiltScripts = true;
            return false;
        }
        Logger::Log::Info("[NativeScripting] no prebuilt user module for project {} (no native scripts)",
                          PathToUtf8(projectRoot));
        return false;
    }

    // Engine-identity validation, BEFORE the DLL is mapped. It has to happen here: a module
    // built against a different engine typically faults inside DLL_PROCESS_ATTACH, so the
    // exported AbiVersion/toolchain handshakes in LoadModule — which only run once the image
    // is mapped — never get the chance to refuse it.
    //
    // Two disjoint cases, distinguished by whether an engine_abi marker was staged:
    //  - Packaged game (marker present): the record's build-time abiDigest must equal the
    //    marker the packager wrote for the engine it ships.
    //  - Dev cache (no marker): nothing built the marker, and the runtime cannot recompute an
    //    abiDigest (no import lib, no toolchain). Compare the engine that BUILT the DLL
    //    against the engine about to load it, both read off the running image.
    const std::string expectedEngineAbi = ReadEngineAbiMarker(buildDir);
    if (!expectedEngineAbi.empty())
    {
        if (cache->AbiDigest.empty())
        {
            Logger::Log::Error("[NativeScripting] REFUSING prebuilt user module {}: its record carries no "
                               "engine-ABI digest, so compatibility with this game's engine (abi={}) cannot be "
                               "verified. Rebuild the scripts and repackage the game.",
                               cache->DllPath, expectedEngineAbi);
            return false;
        }
        if (cache->AbiDigest != expectedEngineAbi)
        {
            Logger::Log::Error("[NativeScripting] REFUSING prebuilt user module {}: it was built against a "
                               "different engine (module abi={}, shipped engine abi={}). Rebuild the scripts "
                               "and repackage the game.",
                               cache->DllPath, cache->AbiDigest, expectedEngineAbi);
            return false;
        }
    }
    else if (const std::string& hostEngineBuild = EngineBuildIdentity(); hostEngineBuild.empty())
    {
        // The platform has no linker stamp to read (see EngineBuildIdentity). Unknown is not
        // mismatch: refusing every module here would break native scripting outright, so keep
        // the pre-guard behaviour and say why the guard is inactive.
        Logger::Log::Warning("[NativeScripting] loading prebuilt user module {} UNVERIFIED: this engine build "
                             "cannot identify itself on this platform, so the engine it was built against "
                             "cannot be checked.",
                             cache->DllPath);
    }
    else if (cache->EngineBuildId.empty())
    {
        // Written before this record line existed, or by a writer that does not stamp it.
        // The cache slot is machine-global and shared by every worktree, so "unknown" is far
        // more likely to be another engine's build than this one's — refuse and rebuild.
        Logger::Log::Warning("[NativeScripting] skipping prebuilt user module {}: its build record predates "
                             "engine-identity stamping, so the engine it was built against (this one is {}) "
                             "is unknown. It will be rebuilt.",
                             cache->DllPath, hostEngineBuild);
        return false;
    }
    else if (cache->EngineBuildId != hostEngineBuild)
    {
        Logger::Log::Warning("[NativeScripting] skipping prebuilt user module {}: it was built against engine "
                             "build {}, this engine is build {}. Loading it would run its static initializers "
                             "against a different Engine binary. It will be rebuilt.",
                             cache->DllPath, cache->EngineBuildId, hostEngineBuild);
        return false;
    }

    // Resolve a relative DLL path against the project root. A game packaged by the
    // Build pipeline writes a relocatable RELATIVE path (e.g.
    // "NativeScripts/UserScripts.dll") so the package keeps working after it is
    // moved or copied to another machine; the editor's own live cache records an
    // absolute path, which passes through here unchanged.
    std::filesystem::path dllPath = cache->DllPath;
    if (dllPath.is_relative())
        dllPath = projectRoot / dllPath;

    std::error_code ec;
    if (!std::filesystem::exists(dllPath, ec))
    {
        Logger::Log::Warning("[NativeScripting] prebuilt user module missing on disk: {}", PathToUtf8(dllPath));
        return false;
    }

    NativeBuildResult result;
    LoadModule(dllPath, moduleId, result);
    if (result.Registered)
        Logger::Log::Info("[NativeScripting] loaded prebuilt user module: {}", PathToUtf8(dllPath));
    else
        Logger::Log::Warning("[NativeScripting] failed to load prebuilt user module {}: {}", PathToUtf8(dllPath), result.Error);
    return result.Registered;
}

std::filesystem::path NativeScriptManager::BuildOnly(const NativeBuildConfig& config, NativeBuildResult& result)
{
    // Local copy: the toolchain step below fills NinjaExe/MsvcEnvBatch.
    NativeBuildConfig cfg = config;

    // Use the fast-build toolchain (Ninja + cached MSVC env) when it's warmed up; otherwise
    // leave these empty so CMakeInvoker falls back to the default generator. The accessors
    // are thread-safe, so this is fine on the build worker. We're already off the UI thread
    // here, so wait out the one-time async detection rather than letting the FIRST build race
    // it onto the slow VS/MSBuild generator (the warm only takes a couple seconds for vcvars).
    if (m_Toolchain.WaitUntilReady(std::chrono::seconds(20)))
    {
        cfg.NinjaExe = m_Toolchain.NinjaExe();
        cfg.MsvcEnvBatch = m_Toolchain.EnvBatch();
    }

    // The component scan is a step of the generated build. A scanner that the SDK manifest names but the
    // disk lacks is named here with the fix, before the shell answers with its own "not recognized" line.
    if (std::error_code scannerEc;
        !cfg.ComponentScannerExe.empty() && !std::filesystem::is_regular_file(cfg.ComponentScannerExe, scannerEc))
    {
        LogFail(result, "the component scanner is missing at '" + PathToUtf8(cfg.ComponentScannerExe) +
                            "'; build the Editor again, which stages it into the SDK");
        return {};
    }

    // 1. Generate the standalone user-project CMakeLists (content-compared).
    SetBuildStage("generating the build project");
    bool changed = false;
    std::string genError;
    const std::filesystem::path cmakeLists = UserProjectGenerator::Generate(cfg, changed, genError);
    if (cmakeLists.empty())
    {
        LogFail(result, "project generation failed: " + genError);
        return {};
    }

    // 2. Configure (once) + build. Re-configure when the project file changed. The
    //    cancel hook lets Shutdown abort a long build instead of blocking on it. Ninja is only
    //    selected when MsvcToolchain validated a COMPLETE env (UCRT include + LIB), so a build
    //    failure here is a real user-code/compile error — reported directly (no slow VS retry
    //    that would double every iteration's compile-error turnaround).
    SetBuildStage("compiling");
    std::string buildError;
    // The result is the copy that the newest link stamped: a folder of its own under the active
    // folder, with its debug data, that no later link writes.
    const std::filesystem::path dll = CMakeInvoker::ConfigureAndBuild(
        cfg, /*forceConfigure=*/changed, result.Output, buildError,
        [this] { return m_CancelBuild.load(std::memory_order_relaxed); });
    result.Configured = true;
    if (dll.empty())
    {
        LogCompilerErrors(result.Output, cfg.BuildDir); // surface the actual compiler/linker errors
        if (const std::string size = DescribeBuildBreak(result.Output); !size.empty())
            buildError += ": " + size;
        for (const std::string& line : DescribeNotPublicIncludes(result.Output, cfg))
        {
            Logger::Log::Error("[NativeScripting]   {}", line);
            result.Output += line + "\n";
        }
        if (std::error_code stampEc; !std::filesystem::is_regular_file(cfg.StampScript, stampEc))
            buildError += "; the stamp script of native modules is missing at '" + PathToUtf8(cfg.StampScript) +
                          "', so no build can name its copy. Build the Editor again, which stages it into the SDK";
        if (std::error_code toolEc;
            !cfg.NinjaExe.empty() && !std::filesystem::is_regular_file(cfg.BuildLockTool, toolEc))
            buildError += "; the build lock tool of native modules is missing at '" + PathToUtf8(cfg.BuildLockTool) +
                          "', so the Ninja build cannot start. Build the Editor again, which stages it into the SDK";
        LogFail(result, buildError.empty() ? "compile failed" : buildError);
        return {};
    }
    result.Compiled = true;
    if (!cfg.ComponentScannerExe.empty())
        LogScanMisses(CMakeInvoker::ScanSummaryOf(result.Output), cfg);
    result.LoadedModulePath = dll;
    return dll;
}

void NativeScriptManager::LoadModule(const std::filesystem::path& dll, const std::string& moduleId,
                                     NativeBuildResult& result)
{
    result.LoadedModulePath = dll;
    result.ModuleId = moduleId;

    // Already mapped this process (e.g. a repeated cached load with no source change):
    // the registrars ran on the first map, so don't open a duplicate handle or re-register.
    if (std::any_of(m_LoadedModules.begin(), m_LoadedModules.end(),
                    [&dll](const LoadedModule& m) { return m.Path == dll; }))
    {
        result.Loaded = true;
        result.Registered = true;
        return;
    }

    // We are committed to running this module's registrars below (static init + Register_v1), so
    // drop THIS module's previously-registered user systems HERE — pairing the clear with the
    // actual re-register rather than the caller, scoped to the owning module so a package module
    // reload never wipes the project module's systems (or vice versa). An edit-then-revert that
    // resolves to an already-mapped DLL hits the early-return above (systems kept, not wiped).
    // Components self-clear (keyed registry); the user-system registry is append-only, so it
    // needs the explicit per-module drop.
    ClearUserSystems(moduleId);

    // Everything the module registers while it loads (static init at LoadLibrary + Register_v1)
    // is stamped with its module id + this load's generation (C12): the user-system registry
    // reads the id, and every other registry reads the ECS-side stamp. Reset on every exit path.
    const std::uint64_t generation = ++m_ModuleGenerations.GetOrInsert(moduleId);
    SetActiveRegistrationModule(moduleId);
    const ECS::ActiveRegistrationModuleScope ecsModuleScope(moduleId, generation);
    struct ActiveModuleScope
    {
        ~ActiveModuleScope() { SetActiveRegistrationModule({}); }
    } activeModuleScope;

    // Loader-lock contract: engine-plugin registrations made during static init
    // mutate the registry immediately, but their late-registration replays
    // (component/schema/system hooks + schedule re-solve) queue behind this
    // hold and fire only after the handshake below passed — outside the loader
    // lock, and never for a DLL that is about to be refused and unmapped.
    Plugins::EnginePluginRegistry::Get().BeginRegistrationHold();
    struct RegistrationHoldScope
    {
        ~RegistrationHoldScope() { Plugins::EnginePluginRegistry::Get().EndRegistrationHold(); }
    } registrationHoldScope;

    // A handshake abort below unmaps a DLL whose registrars already ran: every
    // registration stamped with this load's generation must be dropped first,
    // or the registries dangle into the dead image (plugins, component
    // handlers, reflected field tables, schemas, schedule registrations).
    // Filled in once the image below is mapped and passed to PurgeAbortedRegistrations
    // on any handshake refusal.
    std::uint64_t mappedImageBase = 0;
    std::uint64_t mappedImageSize = 0;

    // Load + pre-flight checks — plain-integer exports, safe to call across a
    // mismatched toolchain — before Register_v1 runs any of the module's real C++.
    // (C10 caveat: component static initializers already ran at LoadLibrary; the
    // checks still gate registration/system wiring, and PurgeAbortedRegistrations
    // drops what static init registered when a check refuses the module.)
    // Bracket the raw map: the image's static initializers run inside this
    // constructor, before its base is knowable, so anything they hand to an
    // engine-owned object can only be attributed once the range below exists.
    // The close is a scope guard, not a plain call: a window left open would make
    // every LATER registration in the process look provisionally module-owned,
    // and nothing would ever resolve it. Closing with {0,0} on an exception is
    // the same "the map produced no image" answer a failed LoadLibrary gives.
    struct ImageMapWindow
    {
        const ModuleImageObserver& Observer;
        const std::uint64_t& Base;
        const std::uint64_t& Size;
        bool Closed = false;
        void Close()
        {
            if (Closed)
                return;
            Closed = true;
            if (Observer.ImageMapEnd)
                Observer.ImageMapEnd(Base, Size);
        }
        ~ImageMapWindow()
        {
            if (!Closed && Observer.ImageMapEnd)
                Observer.ImageMapEnd(0, 0);
        }
    } imageMapWindow{m_ImageObserver, mappedImageBase, mappedImageSize};
    if (m_ImageObserver.ImageMapBegin)
        m_ImageObserver.ImageMapBegin();
    auto handle = MakeUnique<UserModuleHandle>(dll);
    if (handle->IsValid())
    {
        mappedImageBase = handle->ImageBase();
        mappedImageSize = handle->ImageSize();
    }
    imageMapWindow.Close();
    if (!handle->IsValid())
        return (void)LogFail(result, "LoadLibrary failed: " + handle->LastError());

    const auto rejectModule = [&](std::string reason) {
        // Cleanup can invoke module code. Record the reason and enqueue its
        // diagnostic before any of those callbacks run.
        LogFail(result, std::move(reason));
        PurgeAbortedRegistrations(moduleId, generation, mappedImageBase, mappedImageSize);
        handle.reset();
        // Match the successful-unload path: this notification means the handle
        // has been released, including the module's detach/static destructors.
        if (mappedImageBase && m_ImageObserver.ImageUnmapped)
            m_ImageObserver.ImageUnmapped(mappedImageBase);
    };

    auto abiFn = handle->GetFunction<std::uint32_t (*)()>("GE_UserModule_AbiVersion_v1");
    if (!abiFn)
    {
        return rejectModule("user module missing GE_UserModule_AbiVersion_v1 export");
    }
    const std::uint32_t moduleAbi = abiFn();
    if (moduleAbi != GE_USERMODULE_ABI_VERSION)
    {
        return rejectModule("ABI version mismatch: module=" + std::to_string(moduleAbi) + " host=" +
                            std::to_string(GE_USERMODULE_ABI_VERSION) + " — rebuild user scripts against this engine");
    }

    // Toolchain handshake: same engine ABI version does not imply a compatible
    // build — a different MSVC update, CRT flavor, or _ITERATOR_DEBUG_LEVEL changes
    // STL layouts and corrupts memory far from the cause. Compare field-by-field
    // and refuse with the specific difference. A module exporting all zeroes was
    // built by a pre-fingerprint SDK and is refused the same way (rebuild fixes it).
    auto fingerprintFn =
        handle->GetFunction<void (*)(GE_ToolchainFingerprint*)>("GE_UserModule_ToolchainFingerprint_v1");
    if (!fingerprintFn)
    {
        return rejectModule("user module missing GE_UserModule_ToolchainFingerprint_v1 export");
    }
    GE_ToolchainFingerprint moduleFingerprint{};
    fingerprintFn(&moduleFingerprint);
    const std::string fingerprintMismatch =
        DescribeToolchainFingerprintMismatch(HostToolchainFingerprint(), moduleFingerprint);
    if (!fingerprintMismatch.empty())
    {
        return rejectModule("toolchain fingerprint mismatch — rebuild user scripts against this engine: " +
                            fingerprintMismatch);
    }
    result.Loaded = true;

    // Register. The host API carries the version + (empty for now) service registry.
    // Components already self-registered via static init at load.
    GE_UserModuleHostApi hostApi{};
    hostApi.StructSize = static_cast<std::uint32_t>(sizeof(GE_UserModuleHostApi));
    hostApi.AbiVersion = GE_USERMODULE_ABI_VERSION;
    hostApi.Services = nullptr;
    auto regFn = handle->GetFunction<int (*)(const GE_UserModuleHostApi*)>("GE_UserModule_Register_v1");
    if (regFn)
    {
        const int rc = regFn(&hostApi);
        if (rc != 0)
        {
            return rejectModule("GE_UserModule_Register_v1 returned " + std::to_string(rc));
        }
    }

    // Handshake passed: release the held late-registration replays now, inside
    // the module-stamp bracket (the replay's schedule contributions must carry
    // this load's stamp) and outside the loader lock.
    Plugins::EnginePluginRegistry::Get().EndRegistrationHold();
    result.Registered = true;
    result.RegistrationsChanged = true;

    // Reload reconcile fan-out: the replay above re-owned re-declared
    // registrations in place; this drops what the replay STOPPED declaring
    // (and rebuilds anything instantiated from the old image's factories)
    // while both images are still mapped — before the unload decision below.
    if (m_ModuleReconcile)
        m_ModuleReconcile(moduleId, generation);

    // Keep the module mapped (no FreeLibrary here): the engine holds registrations
    // into it. When this load REPLACED an older mapped version of the same module,
    // the replay above re-owned those registrations — UnloadSupersededModuleVersions
    // decides, per the quiesce ledger, whether the old image can actually be unmapped.
    m_LoadedModules.push_back(LoadedModule{handle.release(), dll, moduleId, generation});
    FlatMap<std::string, std::uint64_t> includedGenerations;
    for (const NativeModuleDependency& included : IncludedModulesOf(moduleId))
        includedGenerations.InsertOrAssign(included.ModuleName, MappedGeneration(included.ModuleName));
    m_IncludedGenerations.InsertOrAssign(moduleId, std::move(includedGenerations));
    Logger::Log::Info("[NativeScripting] loaded user module: {} (module '{}' generation {})",
                      PathToUtf8(dll), moduleId, generation);
    UnloadSupersededModuleVersions(moduleId, generation);
}

void NativeScriptManager::UnloadSupersededModuleVersions(const std::string& moduleId,
                                                         std::uint64_t currentGeneration)
{
    const bool anySuperseded =
        std::any_of(m_LoadedModules.begin(), m_LoadedModules.end(), [&](const LoadedModule& m) {
            return m.ModuleId == moduleId && m.Generation < currentGeneration;
        });
    if (!anySuperseded)
        return;

    if (m_EditorModuleIds.Contains(moduleId))
    {
        // First-class refusal, not a whisper: name the module, what pins it,
        // and the remedy. The NEW image already serves all dispatch (the
        // replay swapped registrations in place) — the superseded image is
        // only unreclaimed address space until the editor restarts.
        const std::size_t supersededImages = static_cast<std::size_t>(
            std::count_if(m_LoadedModules.begin(), m_LoadedModules.end(), [&](const LoadedModule& m) {
                return m.ModuleId == moduleId && m.Generation < currentGeneration;
            }));
        std::string pins = m_EditorModulePinReport ? m_EditorModulePinReport(moduleId) : std::string{};
        if (pins.empty())
            pins = "editor registries/UI hold module code (no pin report installed in this host)";
        Logger::Log::Warning(
            "[NativeScripting] module '{}' is editor-kind: REFUSING to unmap {} superseded image(s). "
            "New code is live (registrations replaced in place); the old image(s) stay mapped because "
            "editor-held references cannot be quiesced: {}. Plus any live panel UI, inspector rows and "
            "undo entries built by the old code. Restart the editor to unmap superseded images.",
            moduleId, supersededImages, pins);
        return;
    }

    // Safety valve for the wild: force the pre-C12 keep-everything-mapped behavior.
    static const bool unloadDisabled = std::getenv("GE_NATIVE_MODULE_NO_UNLOAD") != nullptr;
    if (unloadDisabled)
    {
        Logger::Log::Info("[NativeScripting] module '{}': superseded image(s) stay mapped "
                          "(GE_NATIVE_MODULE_NO_UNLOAD)",
                          moduleId);
        return;
    }

    // Release safely revocable callables (such as retired UI handlers) BEFORE
    // reading the ledger, while their image is still mapped. Other callables,
    // such as ECS resource-removal hooks, must survive until their owner tears
    // down and unregisters them; DescribeImagePins keeps those images mapped.
    // The observer decides what can be revoked. A nonzero residual count is a
    // refusal to unload, not permission to discard live resource ownership.
    for (const auto& m : m_LoadedModules)
    {
        if (m.ModuleId != moduleId || m.Generation >= currentGeneration || !m.Handle)
            continue;
        const std::uint64_t base = m.Handle->ImageBase();
        const std::uint64_t size = m.Handle->ImageSize();
        if (base && size && m_ImageObserver.ImageUnmapping)
            m_ImageObserver.ImageUnmapping(base, size);
    }

    std::string blockers =
        m_QuiesceCheck ? m_QuiesceCheck(moduleId, currentGeneration)
                       : std::string("no quiesce ledger installed");

    // Remaining callable owners, including deliberately retained hooks, per image.
    if (m_ImageObserver.DescribeImagePins)
    {
        for (const auto& m : m_LoadedModules)
        {
            if (m.ModuleId != moduleId || m.Generation >= currentGeneration || !m.Handle)
                continue;
            const std::uint64_t base = m.Handle->ImageBase();
            const std::uint64_t size = m.Handle->ImageSize();
            if (!base || !size)
                continue;
            const std::string pins = m_ImageObserver.DescribeImagePins(base, size);
            if (pins.empty())
                continue;
            if (!blockers.empty())
                blockers += ", ";
            blockers += pins;
        }
    }

    if (!blockers.empty())
    {
        Logger::Log::Warning("[NativeScripting] module '{}': superseded image(s) stay MAPPED — quiesce "
                             "ledger reports registrations still owned by older generations: {}",
                             moduleId, blockers);
        return;
    }

    for (auto it = m_LoadedModules.begin(); it != m_LoadedModules.end();)
    {
        if (it->ModuleId != moduleId || it->Generation >= currentGeneration)
        {
            ++it;
            continue;
        }
        Logger::Log::Info("[NativeScripting] unloading superseded module image: {} ('{}' generation {} -> "
                          "{}); its static destructors run now and its copy becomes deletable",
                          PathToUtf8(it->Path), moduleId, it->Generation, currentGeneration);
        const std::uint64_t base = it->Handle->ImageBase();
        it->Handle->Reset(); // FreeLibrary / dlclose — DLL_PROCESS_DETACH runs the image's static dtors
        // Only now: while the image was mapped its range still had to attribute
        // addresses (a callable released above is destroyed inside it).
        if (base && m_ImageObserver.ImageUnmapped)
            m_ImageObserver.ImageUnmapped(base);
        delete it->Handle;
        it = m_LoadedModules.erase(it);
    }
}

void NativeScriptManager::PurgeAbortedRegistrations(std::string_view moduleId, std::uint64_t generation,
                                                    std::uint64_t imageBase, std::uint64_t imageSize)
{
    const std::size_t purgedPlugins =
        Plugins::EnginePluginRegistry::Get().PurgeModulePlugins(moduleId, generation);
    m_ModuleRegistrationPurge.Invoke(moduleId, generation);
    ClearUserSystems(moduleId);
    if (imageBase && imageSize && m_ImageObserver.ImageUnmapping)
        m_ImageObserver.ImageUnmapping(imageBase, imageSize);
    Logger::Log::Warning("[NativeScripting] module '{}' load aborted: purged its generation-{} "
                         "registrations ({} engine plugin(s)) before unmapping",
                         moduleId, generation, purgedPlugins);
}

EventSubscription NativeScriptManager::AddModuleRegistrationPurgeHandler(ModuleRegistrationPurgeHandler handler)
{
    return m_ModuleRegistrationPurge.Subscribe(std::move(handler));
}

std::uint64_t NativeScriptManager::ModuleLoadGeneration(std::string_view moduleId) const
{
    const std::uint64_t* generation = m_ModuleGenerations.Find(std::string(moduleId));
    return generation ? *generation : 0;
}

void NativeScriptManager::SetBuildConfig(const NativeBuildConfig& config)
{
    m_BuildConfig = config;
    m_HaveConfig = true;
    m_IdeWorkspacePending = true;
    PruneStaleModuleCopies(EffectiveActiveDir(m_BuildConfig), m_BuildConfig.BuildDir, m_BuildConfig.ModuleName);
}

void NativeScriptManager::WriteIdeWorkspaceFiles()
{
    m_IdeWorkspacePending = false;
    if (!m_Toolchain.NinjaReady())
    {
#if defined(_WIN32)
        Logger::Log::Info("[NativeScripting] Install Ninja (it comes with the CMake tools of Visual Studio) to build "
                          "this project from an IDE.");
#else
        Logger::Log::Info("[NativeScripting] Install Ninja to build this project from an IDE.");
#endif
        return;
    }
    NativeBuildConfig config = m_BuildConfig;
    config.NinjaExe = m_Toolchain.NinjaExe();
    config.MsvcEnvBatch = m_Toolchain.EnvBatch();
    std::string error;
    if (!IdeWorkspaceFiles::WritePresets(config, error))
        Logger::Log::Warning("[NativeScripting] the IDE presets of the project were not written: {}", error);
}

void NativeScriptManager::SetPackageModuleConfigs(std::vector<NativeBuildConfig> configs)
{
    m_PackageConfigs = std::move(configs);
    m_DeferredEditorModules.clear();
    m_DeferredEditorModulesInitialPass = false;
    // Editor-kind modules (they link the EditorSDK) are excluded from the
    // superseded-image unload: their live editor UI/factories are not covered
    // by the quiesce ledger. Accumulated, not reset — a module once loaded as
    // editor-kind stays excluded even across a project switch that drops it
    // from the config set (its old image may still be mapped).
    for (const NativeBuildConfig& config : m_PackageConfigs)
    {
        if (!config.EditorImportLib.empty())
            m_EditorModuleIds.Insert(config.ModuleName);
    }
    // Arm the initial-pass signal for the new set: complete only after the
    // first KickBuild pass gives every package module a terminal outcome.
    m_InitialPackageOutcomesPending = (m_PackageConfigs.empty() || !m_ModuleLoadingSupported) ? 0 : kInitialPassNotRun;
    if (!m_PackageConfigs.empty())
        Logger::Log::Info("[NativeScripting] {} package native module(s) registered", m_PackageConfigs.size());
}

std::vector<NativeBuildConfig> NativeScriptManager::ModuleConfigs() const
{
    std::vector<NativeBuildConfig> configs = m_PackageConfigs;
    if (m_HaveConfig)
        configs.push_back(m_BuildConfig);
    return configs;
}

void NativeScriptManager::PruneStaleModuleCopies(const std::filesystem::path& activeDir,
                                                 const std::filesystem::path& buildDir, const std::string& moduleId)
{
    std::error_code ec;
    if (!std::filesystem::is_directory(activeDir, ec))
        return;
    // A build that holds the lock (an IDE's) can be copying its build in: the next prune runs after it.
    const std::filesystem::path lockFile = activeDir / kNativeBuildLockFileName;
    const FileSystem::ScopedFileLock lock(lockFile, FileSystem::ScopedFileLock::Mode::Exclusive, /*wait=*/false);
    if (!lock.IsLocked())
        return;

    // The copies that stay: the one the build record names (what a cached or optimistic load maps
    // next), the one the stamp names (the newest link, also one that another process built), and
    // each copy still mapped in this session. A kept copy keeps its whole folder.
    std::vector<std::filesystem::path> kept;
    if (const std::optional<BuildCacheRecord> cache = ReadBuildCacheRecord(buildDir))
        kept.push_back(PathFromUtf8(cache->DllPath));
    if (std::filesystem::path stamped = ReadModuleStamp(activeDir, moduleId); !stamped.empty())
        kept.push_back(std::move(stamped));
    for (const LoadedModule& loaded : m_LoadedModules)
        kept.push_back(loaded.Path);
    const std::filesystem::path stampFile = activeDir / PathFromUtf8(moduleId + kModuleStampExtension);

    int pruned = 0;
    for (std::filesystem::directory_iterator it(activeDir, ec), end; !ec && it != end; it.increment(ec))
    {
        const std::filesystem::path& entry = it->path();
        // equivalent() is stat-based, so separators and case cannot defeat the match.
        const auto holdsKeptCopy = [&entry](const std::filesystem::path& copy) {
            std::error_code eqEc;
            return std::filesystem::equivalent(entry, copy, eqEc) ||
                   std::filesystem::equivalent(entry, copy.parent_path(), eqEc);
        };
        std::error_code entryEc;
        if (std::filesystem::equivalent(entry, stampFile, entryEc) || std::filesystem::equivalent(entry, lockFile, entryEc) ||
            std::any_of(kept.begin(), kept.end(), holdsKeptCopy))
            continue;
        if (RemoveModuleBuild(entry, moduleId))
            ++pruned;
    }
    if (pruned > 0)
        Logger::Log::Info("[NativeScripting] pruned {} stale module build(s) from {}", pruned, PathToUtf8(activeDir));
}

void NativeScriptManager::RecordLoadedBuild(const std::filesystem::path& buildDir,
                                            const std::filesystem::path& activeDir, const std::string& moduleId,
                                            const std::string& digest, const std::string& abiDigest,
                                            const std::filesystem::path& dll)
{
    WriteBuildCacheRecord(buildDir, BuildCacheRecord{digest, dll.generic_string(), abiDigest, EngineBuildIdentity()});
    PruneStaleModuleCopies(activeDir, buildDir, moduleId);
}

bool NativeScriptManager::AreModulesPending() const
{
    if (!m_ModuleLoadingSupported)
        return false;
    return m_PendingChange.load(std::memory_order_relaxed) || m_RebuildRequested.load(std::memory_order_relaxed) ||
           m_BuildInFlight.load(std::memory_order_relaxed) || !m_DeferredEditorModules.empty() ||
           m_InitialPackageOutcomesPending != 0 || HasDeferredHotReloadPending();
}

bool NativeScriptManager::AreShippedModuleBuildsPending() const
{
    // Atomics, and a module list only the main thread writes, so the main thread reads them
    // without the settle lock.
    return m_ModuleLoadingSupported && IsModuleBuildPendingLocked();
}

std::string NativeScriptManager::FirstBuildErrorLine(const std::string& moduleId) const
{
    const std::string* line = m_FirstBuildErrors.Find(moduleId);
    return line ? *line : std::string{};
}

NativeScriptManager::BuildProgress NativeScriptManager::CurrentBuildProgress() const
{
    std::lock_guard<std::mutex> lock(m_ProgressMutex);
    return m_Progress;
}

void NativeScriptManager::SetBuildStage(const char* stage)
{
    std::lock_guard<std::mutex> lock(m_ProgressMutex);
    m_Progress.Stage = stage;
}

void NativeScriptManager::SetModuleLoadingSupported(bool supported)
{
    m_ModuleLoadingSupported = supported;
    if (!supported)
        m_InitialPackageOutcomesPending = 0;
}

bool NativeScriptManager::AnyShippedModuleBuildFailed() const
{
    // The main thread is the list's only writer (RecordModuleOutcomeLocked), so its own read needs
    // no lock; the lock is for WaitForModuleBuilds' readers on other threads.
    return !m_FailedShippedModules.empty();
}

bool NativeScriptManager::ProjectHasUnbuiltScripts() const
{
    return m_ProjectHasUnbuiltScripts;
}

void NativeScriptManager::RequestRebuild()
{
    if (!m_HaveConfig && m_PackageConfigs.empty())
        return;
    m_RebuildRequested.store(true, std::memory_order_relaxed);
}

void NativeScriptManager::KickBuild()
{
    // All modules in load order: package modules (topo) then the project module.
    const std::vector<NativeBuildConfig> configs = ModuleConfigs();
    if (configs.empty())
        return;

    // Per-module staleness: compute both digests (full = sources+ABI, abi = ABI only) and read
    // the cached build once. The cached/no-op paths below DON'T stamp the throttle, so a genuine
    // edit right after a cached open kicks immediately. Up-to-date modules load directly (main
    // thread, no cmake); stale ones are batched onto one worker.
    std::vector<StaleModule> staleModules;

    // Whether THIS pass is the first for the current package config set — it
    // owns the InitialPackageModulePassComplete transition (later passes are
    // edit-driven rebuilds and must not touch the signal). A pass that replaces
    // the first pass's held editor-only batch takes that ownership over.
    const bool initialPackagePass =
        m_InitialPackageOutcomesPending == kInitialPassNotRun || m_DeferredEditorModulesInitialPass;
    m_DeferredEditorModules.clear();
    m_DeferredEditorModulesInitialPass = false;
    std::size_t configIndex = 0;

    for (const NativeBuildConfig& config : configs)
    {
        const bool isPackageModule = configIndex < m_PackageConfigs.size();
        ++configIndex;
        // Package-only / script-less projects: with ZERO native sources under
        // the project's Assets tree there is nothing to compile — generating
        // and building an empty UserScripts DLL on every project open is pure
        // waste (cmake + MSVC for a module that registers nothing). Skip
        // loudly; the source watcher's rebuild request re-enters here the
        // moment the first source file appears. Headers count as sources: a
        // header-only component project builds through the scanner.
        if (!isPackageModule && !HasWatchedNativeSource(config.SourceDir))
        {
            if (!m_EmptyProjectSkipLogged)
            {
                Logger::Log::Info(
                    "[NativeScripting] project has no native C++ sources under '{}' — skipping the "
                    "user-script module build (adding a .cpp/.h under Assets enables it)",
                    PathToUtf8(config.SourceDir));
                m_EmptyProjectSkipLogged = true;
            }
            // A build record without sources would read as "stale native
            // module" at package time — no sources means no module, so drop it.
            std::error_code recordEc;
            if (std::filesystem::remove(config.BuildDir / "last_build.txt", recordEc))
                Logger::Log::Info(
                    "[NativeScripting] removed stale native build record for the now-empty project");
            continue;
        }
        if (!isPackageModule)
            m_EmptyProjectSkipLogged = false;
        // P3 prebuilt packages: a usable shipped binary replaces the whole
        // digest/build path for this module (nothing to be stale against —
        // the package payload is immutable).
        if (!config.PrebuiltDir.empty())
        {
            NativeBuildResult prebuilt;
            if (TryLoadPrebuiltPackageModule(config, prebuilt))
            {
                RecordModuleOutcomeLocked(config.ModuleName, true);
                if (m_OnAfterReload)
                    m_OnAfterReload();
                if (m_OnBuildComplete)
                    m_OnBuildComplete(prebuilt);
                continue;
            }
        }

        std::string fullDigest;
        std::string abiDigest;
        ComputeDigests(config, fullDigest, abiDigest);
        const std::optional<BuildCacheRecord> cache = ReadBuildCacheRecord(config.BuildDir);

        // Fully up to date: source set + engine ABI unchanged and the previously-built DLL is
        // present -> load it directly, skip cmake entirely.
        NativeBuildResult cached;
        if (cache && !fullDigest.empty() && cache->Digest == fullDigest &&
            LoadCachedDll(cache->DllPath, config.ModuleName, cached))
        {
            Logger::Log::Info("[NativeScripting] module '{}' up to date — loaded cached DLL (no rebuild)",
                              config.ModuleName);
            // The cached path skips BuildOnly, and with it the project regeneration — but the
            // persisted CMakeLists doubles as the IDE entry point and carries a baked
            // last-known-good SDK path. Refresh it on every engine touch of the project
            // (content-compared no-op when nothing moved; Generate reports a dead baked SDK
            // dir as an ERROR naming it before rewriting).
            bool projectChanged = false;
            std::string projectError;
            if (UserProjectGenerator::Generate(config, projectChanged, projectError).empty())
                Logger::Log::Warning("[NativeScripting] could not refresh user CMakeLists: {}", projectError);
            // The cached path registers the module just like a fresh build, so fire the after-reload
            // hook here too — otherwise a scene that loaded before the cached DLL mapped (the common
            // project-open race) never gets its preserved unknown components re-applied. There are no
            // pre-existing placed instances to migrate on a cold cached open, so the before-hook
            // (layout snapshot) is intentionally not fired.
            RecordModuleOutcomeLocked(config.ModuleName, true);
            if (m_OnAfterReload)
                m_OnAfterReload();
            if (m_OnBuildComplete)
                m_OnBuildComplete(cached);
            continue;
        }

        // The full digest is stale, so a rebuild is needed. If only the SOURCES changed (the cached
        // build's ABI digest still matches — same engine), optimistically load the last-good DLL
        // right now so the module, and any scene components depending on it, is available
        // immediately instead of waiting out the cold cmake+compile; the background build below
        // hot-swaps it when ready. On an in-session edit the last-good DLL is already mapped, so
        // LoadModule no-ops. Skipped when the engine ABI changed (loading a DLL built against a
        // different engine could crash) or there is no usable cached DLL — the preserve/re-apply
        // path covers data safety in those cases.
        NativeBuildResult optimistic;
        if (cache && !cache->AbiDigest.empty() && cache->AbiDigest == abiDigest &&
            LoadCachedDll(cache->DllPath, config.ModuleName, optimistic))
        {
            Logger::Log::Info("[NativeScripting] loaded last-good module '{}' optimistically; "
                              "rebuilding in background",
                              config.ModuleName);
            if (m_OnAfterReload)
                m_OnAfterReload();
        }
        staleModules.push_back(StaleModule{config, fullDigest, abiDigest, isPackageModule, configIndex - 1});
    }

    // The initial pass owes the signal a count: package modules that loaded
    // synchronously above (prebuilt/cached) are already terminal; the rest
    // complete when the worker batch's completion task processes them.
    const int stalePackageModules = static_cast<int>(
        std::count_if(staleModules.begin(), staleModules.end(),
                      [](const StaleModule& m) { return m.IsPackageModule; }));
    if (initialPackagePass)
        m_InitialPackageOutcomesPending = stalePackageModules;

    if (staleModules.empty())
        return;

    if (!m_BuildChannel)
    {
        Logger::Log::Warning("[NativeScripting] no JobSystem — cannot build user scripts asynchronously");
        if (initialPackagePass)
            m_InitialPackageOutcomesPending = 0; // no worker will ever report; don't wedge the signal
        return;
    }

    // Build order: the project's own module first, then runtime package modules, then editor-only
    // package modules; stable, so package modules keep their dependency order within a group.
    // Play mode loads the project module and the runtime packages, never an editor-only module,
    // so while both kinds are stale the editor-only ones wait for a second batch and the play
    // gate (AreShippedModuleBuildsPending) waits for the first alone.
    auto buildPriority = [this](const StaleModule& module) {
        if (!module.IsPackageModule)
            return 0;
        return !m_EditorModuleIds.Contains(module.Config.ModuleName) ? 1 : 2;
    };
    std::stable_sort(staleModules.begin(), staleModules.end(),
                     [&buildPriority](const StaleModule& a, const StaleModule& b)
                     { return buildPriority(a) < buildPriority(b); });
    const auto firstEditorModule =
        std::find_if(staleModules.begin(), staleModules.end(),
                     [&buildPriority](const StaleModule& module) { return buildPriority(module) == 2; });
    if (firstEditorModule != staleModules.begin() && firstEditorModule != staleModules.end())
    {
        m_DeferredEditorModules.assign(std::make_move_iterator(firstEditorModule),
                                       std::make_move_iterator(staleModules.end()));
        m_DeferredEditorModulesInitialPass = initialPackagePass;
        staleModules.erase(firstEditorModule, staleModules.end());
    }
    DispatchBuildBatch(std::move(staleModules), initialPackagePass);
}

void NativeScriptManager::DispatchBuildBatch(std::vector<StaleModule> staleModules, bool initialPackagePass)
{
    // Dispatch the batch as one build job; loads + registration land back on the main thread
    // (registries are main-thread-only) in load order. Shutdown waits on m_BuildTask.
    m_BuildInFlight.store(true, std::memory_order_relaxed);
    m_ShippedModulesBuilding.clear();
    m_ModulesBuilding.clear();
    for (const StaleModule& stale : staleModules)
    {
        m_ModulesBuilding.push_back(stale.Config.ModuleName);
        if (!m_EditorModuleIds.Contains(stale.Config.ModuleName))
            m_ShippedModulesBuilding.push_back(stale.Config.ModuleName);
    }

    // Signal the editor (we're already on the main thread — KickBuild runs from Tick).
    if (m_OnBuildStarted)
        m_OnBuildStarted();

    m_BuildTask = m_BuildChannel->Submit([this, staleModules, initialPackagePass]() {
        std::vector<ModuleOutcome> outcomes;
        outcomes.reserve(staleModules.size());
        for (std::size_t moduleIndex = 0; moduleIndex < staleModules.size(); ++moduleIndex)
        {
            const StaleModule& stale = staleModules[moduleIndex];
            {
                std::lock_guard<std::mutex> progressLock(m_ProgressMutex);
                m_Progress = BuildProgress{stale.Config.ModuleName, {}, moduleIndex + 1, staleModules.size()};
            }
            ModuleOutcome outcome;
            outcome.ModuleId = stale.Config.ModuleName;
            outcome.BuildDir = stale.Config.BuildDir;
            outcome.ActiveDir = EffectiveActiveDir(stale.Config);
            outcome.FullDigest = stale.FullDigest;
            outcome.AbiDigest = stale.AbiDigest;
            outcome.IsPackageModule = stale.IsPackageModule;
            outcome.LoadOrder = stale.LoadOrder;
            outcome.IncludedModules = IncludedDependencies(stale.Config);
            try
            {
                outcome.Dll = BuildOnly(stale.Config, outcome.Result);
            }
            catch (const std::exception& e)
            {
                LogFail(outcome.Result, std::string("native build threw: ") + e.what());
            }
            catch (...)
            {
                LogFail(outcome.Result, "native build threw a non-standard exception");
            }
            outcomes.push_back(std::move(outcome));
            if (m_CancelBuild.load(std::memory_order_relaxed))
                break; // shutdown: skip the remaining modules
        }
        {
            std::lock_guard<std::mutex> progressLock(m_ProgressMutex);
            m_Progress = {};
        }

        // Always queue the completion (clears m_BuildInFlight + fires the callback), even
        // on failure, so the build pipeline never wedges.
        QueueMainThreadTask([this, outcomes, initialPackagePass]() mutable {
            // Throttle runs from completion; failures stamp too, so a broken build
            // can't retry in a tight loop.
            m_LastBuildCompleteTime = std::chrono::steady_clock::now();
            m_BuildInFlight.store(false, std::memory_order_relaxed);
            m_ShippedModulesBuilding.clear();
            m_ModulesBuilding.clear();
            std::stable_sort(outcomes.begin(), outcomes.end(),
                             [](const ModuleOutcome& a, const ModuleOutcome& b) { return a.LoadOrder < b.LoadOrder; });
            std::vector<std::string> batch;
            for (const ModuleOutcome& outcome : outcomes)
                batch.push_back(outcome.ModuleId);
            std::vector<NotLoadedModule> notLoaded;

            for (ModuleOutcome& outcome : outcomes)
            {
                outcome.Result.ModuleId = outcome.ModuleId;
                const bool built = !outcome.Dll.empty();
                if (built)
                {
                    const std::string holdReason = HoldReason(outcome.ModuleId, outcome.IncludedModules, batch,
                                                              notLoaded, m_FailedShippedModules);
                    if (!holdReason.empty())
                    {
                        LogFail(outcome.Result, holdReason);
                        outcome.Dll.clear(); // held: no load and no build record
                    }
                }
                // Every processed package outcome of the initial pass is terminal
                // for InitialPackageModulePassComplete — loaded, failed, or
                // stashed for play-exit (play can't be active during the project
                // open the signal gates, and a wedged signal would hold VCS
                // detection forever).
                if (initialPackagePass && outcome.IsPackageModule && m_InitialPackageOutcomesPending > 0)
                    --m_InitialPackageOutcomesPending;
                // A build dispatched before play-mode began completes on the worker
                // regardless of play state; loading it mid-play would clear +
                // re-register live systems without OnDestroy/OnStart. Stash the built
                // DLL (and everything the load needs) for the play-exit flush instead.
                // Failures carry no DLL and touch no engine state, so they report
                // immediately.
                if (!outcome.Dll.empty() && m_HotReloadDeferred.load(std::memory_order_relaxed))
                {
                    Logger::Log::Info(
                        "[NativeScripting] build finished during play-mode; module swap deferred until exit");
                    m_DeferredBuildLoads.push_back(DeferredBuildLoad{outcome.Dll, outcome.ModuleId,
                                                                     outcome.BuildDir, outcome.ActiveDir,
                                                                     std::move(outcome.Result),
                                                                     outcome.FullDigest, outcome.AbiDigest,
                                                                     !m_EditorModuleIds.Contains(outcome.ModuleId)});
                    continue;
                }

                if (!outcome.Dll.empty())
                {
                    // This block is the whole main-thread hitch of a native module swap:
                    // layout snapshot (before-hook), LoadLibrary + registrars, then placed-
                    // instance migration (after-hook). One log line per swap event.
                    const auto swapStart = std::chrono::steady_clock::now();
                    // Snapshot component layouts before LoadLibrary overwrites the reflection
                    // registries, so the editor can migrate placed instances whose layout changed.
                    if (m_OnBeforeReload)
                        m_OnBeforeReload();
                    const auto beforeHookEnd = std::chrono::steady_clock::now();
                    LoadModule(outcome.Dll, outcome.ModuleId, outcome.Result); // per-module clear + re-register
                    const auto loadEnd = std::chrono::steady_clock::now();
                    if (outcome.Result.Registered)
                    {
                        RecordLoadedBuild(outcome.BuildDir, outcome.ActiveDir, outcome.ModuleId, outcome.FullDigest,
                                          outcome.AbiDigest, outcome.Dll);
                        if (m_OnAfterReload)
                            m_OnAfterReload();
                    }
                    const auto swapEnd = std::chrono::steady_clock::now();
                    using SwapMs = std::chrono::duration<double, std::milli>;
                    Logger::Log::Info("[NativeScripting] module swap '{}' main-thread hitch: {:.2f} ms "
                                      "(layout snapshot {:.2f}, load+register {:.2f}, cache+migrate {:.2f})",
                                      outcome.ModuleId, SwapMs(swapEnd - swapStart).count(),
                                      SwapMs(beforeHookEnd - swapStart).count(),
                                      SwapMs(loadEnd - beforeHookEnd).count(), SwapMs(swapEnd - loadEnd).count());
                }
                const bool succeeded = !outcome.Dll.empty() && outcome.Result.Registered;
                if (!succeeded)
                {
                    notLoaded.push_back(NotLoadedModule{outcome.ModuleId, !built});
                    RecordNotLoadedLocked(outcome.ModuleId, outcome.Result);
                }
                RecordModuleOutcomeLocked(outcome.ModuleId, succeeded);
                if (m_OnBuildComplete)
                    m_OnBuildComplete(outcome.Result);
            }
        });
    });
}

void NativeScriptManager::QueueMainThreadTask(std::function<void()> task)
{
    std::lock_guard<std::mutex> lock(m_MainThreadMutex);
    m_MainThreadTasks.push(std::move(task));
}

void NativeScriptManager::ProcessMainThreadTasks()
{
#if GE_DEBUG_INSTRUMENTATION
    // Build workers post these tasks from work that can outlive the frame, so they never get frame memory.
    const Memory::Detail::FrameJoinedScope notFrameJoined(false);
#endif
    for (;;)
    {
        std::function<void()> task;
        {
            std::lock_guard<std::mutex> lock(m_MainThreadMutex);
            if (m_MainThreadTasks.empty())
                return;
            task = std::move(m_MainThreadTasks.front());
            m_MainThreadTasks.pop();
        }
        task(); // run outside the lock — the task may load/register and re-enter
    }
}

void NativeScriptManager::ComputeDigests(const NativeBuildConfig& config, std::string& outFull,
                                         std::string& outAbi) const
{
    // ABI inputs first — config + the engine binary's link stamp (which every relink changes) +
    // compile-definitions. The hash after just these IS the ABI digest: a cached DLL whose ABI
    // digest still matches was built against the same engine, so it is safe to optimistic-load.
    // An engine that cannot be identified leaves both digests empty, which matches no record.
    const std::optional<std::uint64_t> hash = HashEngineAbiInputs(config);
    if (!hash)
    {
        outAbi.clear();
        outFull.clear();
        return;
    }
    outAbi = ToHexDigest(*hash);

    // Continue the SAME running hash over the watched sources -> the full digest, which
    // additionally differs on any source edit/add/remove. Keeping the ABI inputs as the
    // prefix is what makes the ABI digest a snapshot of the full digest mid-stream.
    outFull = ToHexDigest(NativeSourceTree(config).Hash(*hash));
}

bool NativeScriptManager::TryLoadPrebuiltPackageModule(const NativeBuildConfig& config,
                                                       NativeBuildResult& outResult)
{
    if (config.PrebuiltDir.empty())
        return false;

    const PrebuiltModuleLookup lookup =
        FindPrebuiltModule(config.PrebuiltDir, HostToolchainFingerprint(), config.ModuleName,
                           ComputeEngineAbiDigest(config));
    if (lookup.Dll.empty())
    {
        Logger::Log::Info("[NativeScripting] module '{}': prebuilt binaries unusable — {}; "
                          "building from source",
                          config.ModuleName, lookup.Reason);
        return false;
    }
    if (!LoadCachedDll(lookup.Dll, config.ModuleName, outResult))
    {
        // The DLL's own exported fingerprint handshake (LoadModule) is the
        // final gate; a refusal there means the shipped marker lied.
        Logger::Log::Warning("[NativeScripting] module '{}': prebuilt '{}' failed to load ({}); "
                             "building from source",
                             config.ModuleName, PathToUtf8(lookup.Dll), outResult.Error);
        outResult = NativeBuildResult{};
        return false;
    }
    Logger::Log::Info("[NativeScripting] module '{}': loaded prebuilt binary '{}' (no build)",
                      config.ModuleName, PathToUtf8(lookup.Dll));
    return true;
}

bool NativeScriptManager::LoadCachedDll(const std::filesystem::path& dll, const std::string& moduleId,
                                        NativeBuildResult& result)
{
    std::error_code ec;
    if (!std::filesystem::exists(dll, ec))
        return false;
    LoadModule(dll, moduleId, result);
    return result.Registered; // a stale/invalid cached DLL falls through to a fresh build
}

} // namespace NativeScripting
} // namespace GameEngine
