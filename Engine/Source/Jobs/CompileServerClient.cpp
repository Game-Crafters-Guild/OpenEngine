#include "Jobs/CompileServerClient.h"
#include "Engine/Build/DotnetHost.h"
#include "Jobs/HotReloadTestHooks.h"
#include "Jobs/PipeTransport.h"
#include "Logger/Logger.h"
#include "Core/ApplicationPaths.h"
#include "Platform/Process.h"
#include "Platform/Shell.h"
#include "Platform/WideText.h"
#include "Scripting/ScriptTargetFramework.h"
#include "Types/FlatMap.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include <atomic>
#include <filesystem>
#include <nlohmann/json.hpp>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <chrono>
#include <csignal>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#else
#include "Platform/ProgramStart.h"
#endif
#endif

#include "Jobs/CompileServerVersion.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>
namespace GameEngine
{
static std::atomic<int> g_SuccessCount{0};
static std::atomic<int> g_FallbackCount{0};

namespace {

struct ObserverStore {
    template<typename T>
    struct Entry { uint64_t Id; T Callback; };

    std::mutex Mutex;
    std::vector<Entry<CompileServerClient::DiagnosticsObserver>> DiagnosticsObservers;
    std::vector<Entry<CompileServerClient::DiagnosticsBatchObserver>> DiagnosticsBatchObservers;
    std::vector<Entry<CompileServerClient::CompileStartedObserver>> CompileStartedObservers;
    uint64_t NextId = 1;
};

ObserverStore& GetObserverStore()
{
    static ObserverStore store;
    return store;
}

// The project-scripts request the hot-reload pipeline builds names no assembly;
// CompileScripts names the same assembly explicitly.
constexpr const char* kUnnamedRequestAssemblyName = "GameEngine.Scripts";

std::string RequestAssemblyName(const std::string& requestJson)
{
    const nlohmann::json request = nlohmann::json::parse(requestJson, nullptr, /*allow_exceptions=*/false);
    if (request.is_object())
    {
        const auto it = request.find("AssemblyName");
        if (it != request.end() && it->is_string() && !it->get_ref<const std::string&>().empty())
            return it->get<std::string>();
    }
    return kUnnamedRequestAssemblyName;
}

} // namespace

uint64_t CompileServerClient::RegisterDiagnosticsObserver(DiagnosticsObserver callback)
{
    auto& store = GetObserverStore();
    std::lock_guard<std::mutex> lock(store.Mutex);
    const uint64_t id = store.NextId++;
    store.DiagnosticsObservers.push_back({id, std::move(callback)});
    return id;
}

void CompileServerClient::UnregisterDiagnosticsObserver(uint64_t id)
{
    auto& store = GetObserverStore();
    std::lock_guard<std::mutex> lock(store.Mutex);
    auto& v = store.DiagnosticsObservers;
    v.erase(std::remove_if(v.begin(), v.end(), [id](const auto& e) { return e.Id == id; }), v.end());
}

uint64_t CompileServerClient::RegisterDiagnosticsBatchObserver(DiagnosticsBatchObserver callback)
{
    auto& store = GetObserverStore();
    std::lock_guard<std::mutex> lock(store.Mutex);
    const uint64_t id = store.NextId++;
    store.DiagnosticsBatchObservers.push_back({id, std::move(callback)});
    return id;
}

void CompileServerClient::UnregisterDiagnosticsBatchObserver(uint64_t id)
{
    auto& store = GetObserverStore();
    std::lock_guard<std::mutex> lock(store.Mutex);
    auto& v = store.DiagnosticsBatchObservers;
    v.erase(std::remove_if(v.begin(), v.end(), [id](const auto& e) { return e.Id == id; }), v.end());
}

uint64_t CompileServerClient::RegisterCompileStartedObserver(CompileStartedObserver callback)
{
    auto& store = GetObserverStore();
    std::lock_guard<std::mutex> lock(store.Mutex);
    const uint64_t id = store.NextId++;
    store.CompileStartedObservers.push_back({id, std::move(callback)});
    return id;
}

void CompileServerClient::UnregisterCompileStartedObserver(uint64_t id)
{
    auto& store = GetObserverStore();
    std::lock_guard<std::mutex> lock(store.Mutex);
    auto& v = store.CompileStartedObservers;
    v.erase(std::remove_if(v.begin(), v.end(), [id](const auto& e) { return e.Id == id; }), v.end());
}

void CompileServerClient::NotifyCompileStarted(const std::string& assemblyName)
{
    auto& store = GetObserverStore();
    std::lock_guard<std::mutex> lock(store.Mutex);
    for (const auto& entry : store.CompileStartedObservers)
    {
        entry.Callback(assemblyName);
    }
}

void CompileServerClient::NotifyDiagnostics(const std::string& assemblyName, const CompileServerResponse& response)
{
    auto& store = GetObserverStore();
    std::lock_guard<std::mutex> lock(store.Mutex);
    if ((response.Warnings.empty() && response.Errors.empty()) ||
        (store.DiagnosticsObservers.empty() && store.DiagnosticsBatchObservers.empty()))
    {
        return;
    }

    if (!store.DiagnosticsBatchObservers.empty())
    {
        std::vector<CompileServerDiagnostic> diagnostics;
        diagnostics.reserve(response.Warnings.size() + response.Errors.size());
        diagnostics.insert(diagnostics.end(), response.Warnings.begin(), response.Warnings.end());
        diagnostics.insert(diagnostics.end(), response.Errors.begin(), response.Errors.end());

        for (const auto& entry : store.DiagnosticsBatchObservers)
        {
            entry.Callback(assemblyName, diagnostics);
        }
    }

    if (store.DiagnosticsObservers.empty())
    {
        return;
    }

    for (const auto& w : response.Warnings)
    {
        for (const auto& entry : store.DiagnosticsObservers)
        {
            entry.Callback(w);
        }
    }
    for (const auto& e : response.Errors)
    {
        for (const auto& entry : store.DiagnosticsObservers)
        {
            entry.Callback(e);
        }
    }
}

static constexpr int kFastPipeWaitMs = 50;
// Prevent duplicate server launches. The dotnet cold-start can take 5-7 seconds,
// so the throttle window must be longer than the startup time.
static constexpr auto kServerLaunchThrottleWindow = std::chrono::milliseconds(8000);

// Outcome-aware launch gate. Prevents accidental duplicate host launches for the same
// pipe (startup races where the pipe exists but the version handshake isn't ready yet),
// and remembers whether the most recent launch attempt actually produced a server so
// callers never sit in the full readiness timeout waiting for a server that provably
// failed to start (e.g. dotnet missing from PATH, broken host DLL).
enum class ServerLaunchGate
{
    Launch,   // no recent attempt for this pipe: launch now, then record the outcome
    Wait,     // a recent launch is in flight (or succeeded): wait for readiness
    FailFast, // the recent launch attempt failed: there is no server to wait for
};

// One launch attempt for a pipe. LaunchId tells this attempt from a later one for the
// same pipe, so a late outcome or a stop changes only the record of its own attempt.
struct ServerLaunchRecord
{
    std::chrono::steady_clock::time_point Time;
    bool Failed = false;
    uint64_t LaunchId = 0;
};

struct ServerLaunchDecision
{
    ServerLaunchGate Gate = ServerLaunchGate::Launch;
    // The attempt that the caller launches, waits for or fails on.
    uint64_t LaunchId = 0;
};

static std::mutex& ServerLaunchRegistryMutex()
{
    static std::mutex mutex;
    return mutex;
}

static FlatMap<std::string, ServerLaunchRecord>& ServerLaunchRegistry()
{
    static FlatMap<std::string, ServerLaunchRecord> registry;
    return registry;
}

static ServerLaunchDecision GateServerLaunchForPipe(const std::string& pipeNameUtf8)
{
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(ServerLaunchRegistryMutex());

    auto& registry = ServerLaunchRegistry();
    const ServerLaunchRecord* record = registry.Find(pipeNameUtf8);
    if (record && (now - record->Time) < kServerLaunchThrottleWindow)
    {
        return {record->Failed ? ServerLaunchGate::FailFast : ServerLaunchGate::Wait, record->LaunchId};
    }

    // Claim the launch slot optimistically so concurrent callers wait instead of
    // double-launching; the caller records a failure if the launch doesn't pan out.
    static uint64_t sLastLaunchId = 0;
    const uint64_t launchId = ++sLastLaunchId;
    registry.InsertOrAssign(pipeNameUtf8, {now, false, launchId});
    return {ServerLaunchGate::Launch, launchId};
}

// Records that attempt launchId failed. An attempt that a stop forgot, or that a later
// attempt replaced, keeps no record: its failure says nothing about the next launch.
static void RecordServerLaunchFailure(const std::string& pipeNameUtf8, uint64_t launchId)
{
    std::lock_guard<std::mutex> lock(ServerLaunchRegistryMutex());
    ServerLaunchRecord* record = ServerLaunchRegistry().Find(pipeNameUtf8);
    if (record && record->LaunchId == launchId)
        *record = {std::chrono::steady_clock::now(), true, launchId};
}

// Removes the record of attempt launchId, so that the next caller for the pipe launches a
// host and does not wait for the one that is stopped. A record of a later attempt stays.
static void ForgetServerLaunch(const std::string& pipeNameUtf8, uint64_t launchId)
{
    std::lock_guard<std::mutex> lock(ServerLaunchRegistryMutex());
    const ServerLaunchRecord* record = ServerLaunchRegistry().Find(pipeNameUtf8);
    if (record && record->LaunchId == launchId)
        ServerLaunchRegistry().Erase(pipeNameUtf8);
}

// A launch for this pipe happened recently and has not been recorded as
// failed: the host process is (very likely) alive but still cold-starting
// (dotnet JIT, Roslyn warmup) — the window where the pipe may accept a
// connection while the version handshake still stalls. Compile() extends its
// retry budget in exactly that window instead of failing after ~450 ms and
// pushing callers onto stale output.
static constexpr auto kFreshLaunchObservationWindow = std::chrono::milliseconds(15000);

static bool ServerLaunchInFlightForPipe(const std::string& pipeNameUtf8)
{
    std::lock_guard<std::mutex> lock(ServerLaunchRegistryMutex());
    const ServerLaunchRecord* record = ServerLaunchRegistry().Find(pipeNameUtf8);
    return record && !record->Failed &&
           (std::chrono::steady_clock::now() - record->Time) < kFreshLaunchObservationWindow;
}

// Fast connect probe for the common PipeTransport case. For other transports,
// fall back to their Connect() implementation.
static bool ConnectFast(IHotReloadTransport& transport)
{
    if (auto* pipe = dynamic_cast<PipeTransport*>(&transport))
    {
        return pipe->TryConnectOnce(/*waitMs=*/kFastPipeWaitMs);
    }
    return transport.Connect();
}

// Cross-platform sleep helper
// The process id of the host that held the transport's last request past CompileReplyLimit(), or 0.
static int StuckHostOf(const IHotReloadTransport& transport)
{
    const auto* pipe = dynamic_cast<const PipeTransport*>(&transport);
    return pipe ? pipe->HostPastReplyLimit() : 0;
}

static void SleepMs(int ms)
{
#ifdef _WIN32
    Sleep(ms);
#else
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
#endif
}

static int GetEnvIntCompileClient(const char* key, int defv)
{
    const char* v = std::getenv(key);
    if (!v || v[0] == '\0')
        return defv;
    try
    {
        return std::max(1, std::stoi(v));
    }
    catch (...)
    {
        return defv;
    }
}

static std::mutex& HostFakeMutex()
{
    static std::mutex mutex;
    return mutex;
}

static CompileServerHostFakeForTests& HostFake()
{
    static CompileServerHostFakeForTests fake;
    return fake;
}

void SetCompileServerHostFakeForTests(CompileServerHostFakeForTests fake)
{
    std::lock_guard<std::mutex> lock(HostFakeMutex());
    HostFake() = std::move(fake);
}

static CompileServerHostFakeForTests CurrentHostFake()
{
    std::lock_guard<std::mutex> lock(HostFakeMutex());
    return HostFake();
}

// True when a host accepts connections on the pipe. A single fast attempt:
// PipeTransport::Connect() retries and can block for seconds.
static bool HostIsListening(const std::string& pipeNameUtf8)
{
    if (const CompileServerHostFakeForTests fake = CurrentHostFake(); fake.IsListening)
        return fake.IsListening(pipeNameUtf8);
    PipeTransport probe(pipeNameUtf8);
    if (!probe.TryConnectOnce(/*waitMs=*/kFastPipeWaitMs))
        return false;
    probe.Close();
    return true;
}

// Wait for the managed CompileServerHost to start listening on the pipe/unix socket.
static bool WaitForServerReady(const std::string& pipeNameUtf8)
{
    // The managed host may take a while to cold-start (JIT, AV scanning, first-run caching).
    // Keep this reasonably bounded, but long enough to avoid "start -> timeout -> start again"
    // loops that stall Editor startup even more.
    const int timeoutMs = GetEnvIntCompileClient("GE_COMPILE_SERVER_READY_TIMEOUT_MS", 30000);
    constexpr int pollMs = 100;
    const int attempts = std::max(1, timeoutMs / pollMs);

    for (int i = 0; i < attempts; ++i)
    {
        if (HostIsListening(pipeNameUtf8))
            return true;
        SleepMs(pollMs);
    }
    return false;
}

static bool IsStaleCompileServerPidFile(const std::filesystem::path& pidPath);

// The pid file of a pipe's host, <Temp>/GE_CompileServer/<pipe>.pid. Empty when there is no temp folder.
static std::filesystem::path HostPidFilePath(const std::string& pipeNameUtf8)
{
    std::error_code ec;
    const std::filesystem::path tempDir = std::filesystem::temp_directory_path(ec);
    if (ec)
        return {};
    return tempDir / "GE_CompileServer" / (pipeNameUtf8 + ".pid");
}

// A CompileServerHost this process launched. A host belongs to the process
// that launched it: it dies with it (the Windows kill-on-close job, the Linux
// parent-death signal, and on every platform the host's own watch on the
// --parent-pid it is given), so a stopped or crashed Editor never leaves a host
// holding its install folder open.
struct LaunchedHost
{
    uint32_t ProcessId = 0;
    std::string PipeNameUtf8;
#ifdef _WIN32
    // Waited on instead of the process id, which the OS may reuse.
    HANDLE Process = nullptr;
#endif
    // The launch attempt in the gate's registry that started this host.
    uint64_t LaunchId = 0;
};

#ifdef _WIN32
// Job object every launched host is assigned to. KILL_ON_JOB_CLOSE means the
// OS terminates every host in the job when the last handle closes, which
// happens when this process exits for any reason, including crashes and
// TerminateProcess. The handle is intentionally kept open for the lifetime of
// the process.
static HANDLE HostJobObject()
{
    static HANDLE job = []() -> HANDLE
    {
        HANDLE h = CreateJobObjectW(nullptr, nullptr);
        if (!h)
        {
            Logger::Log::Warning("[CompileServerClient] CreateJobObject failed (err={}); hosts will rely on their parent watch only", (unsigned)GetLastError());
            return nullptr;
        }
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(h, JobObjectExtendedLimitInformation, &info, sizeof(info)))
        {
            Logger::Log::Warning("[CompileServerClient] SetInformationJobObject failed (err={}); hosts will rely on their parent watch only", (unsigned)GetLastError());
            CloseHandle(h);
            return nullptr;
        }
        return h;
    }();
    return job;
}
#endif

void* GetCompileServerHostJobHandleForTests()
{
#ifdef _WIN32
    return HostJobObject();
#else
    return nullptr;
#endif
}

// Launch the managed CompileServerHost process for the given pipe name.
static std::optional<LaunchedHost> LaunchCompileServerProcess(const std::filesystem::path& hostDll, const std::string& pipeNameUtf8)
{
    const std::string parentPid = std::to_string(Platform::GetCurrentProcessId());
#ifdef _WIN32
    // Only an absolute dotnet path starts: CreateProcess resolves a bare name or a relative path against the
    // working directory.
    const std::string& dotnetCmd = DotnetHostCommand();
    const std::filesystem::path dotnetPath = PathFromUtf8(dotnetCmd);
    if (!dotnetPath.is_absolute())
    {
        if (!dotnetPath.has_parent_path())
            Logger::Log::Error("[CompileServerClient] The compile server is not started: no .NET was found. Install the "
                               ".NET SDK, or set DOTNET_ROOT to the absolute folder that holds dotnet.exe.");
        else
            Logger::Log::Error("[CompileServerClient] The compile server is not started: the .NET lookup gave the "
                               "relative path '{}'. Set DOTNET_ROOT to the absolute folder that holds dotnet.exe, or "
                               "remove the relative entry from PATH.",
                               dotnetCmd);
        return std::nullopt;
    }
    const std::wstring dotnetPathW = dotnetPath.wstring();
    const wchar_t* app = dotnetPathW.c_str();
    std::wstring cmd = L"\"" + dotnetPathW + L"\" \"" + hostDll.wstring() + L"\" " +
                       Platform::Utf8ToWide(pipeNameUtf8) + L" --parent-pid " + Platform::Utf8ToWide(parentPid);
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring wd = hostDll.parent_path().wstring();
    Logger::Log::Debug("[CompileServerClient] Launching server: dotnet={} host={} pipe={}",
                       PathToUtf8(dotnetPath), PathToUtf8(hostDll), pipeNameUtf8);

    // Hosts start suspended so they are inside the kill-on-close job before
    // their first instruction; a host that raced ahead of the assignment could
    // outlive a crashing launcher.
    HANDLE job = HostJobObject();
    DWORD creationFlags = CREATE_NO_WINDOW | (job ? CREATE_SUSPENDED : 0);

    if (!CreateProcessW(app, cmdBuf.data(), nullptr, nullptr, FALSE, creationFlags, nullptr, wd.c_str(), &si, &pi))
    {
        DWORD err = GetLastError();
        Logger::Log::Error("[CompileServerClient] Failed to start CompileServerHost process (err={})", (unsigned)err);
        return std::nullopt;
    }
    if (job)
    {
        if (!AssignProcessToJobObject(job, pi.hProcess))
        {
            Logger::Log::Warning("[CompileServerClient] AssignProcessToJobObject failed (err={}); host pid={} will rely on its parent watch only",
                                 (unsigned)GetLastError(), (unsigned)pi.dwProcessId);
        }
        ResumeThread(pi.hThread);
    }
    CloseHandle(pi.hThread);
    return LaunchedHost{static_cast<uint32_t>(pi.dwProcessId), pipeNameUtf8, pi.hProcess};
#else
    const std::string& dotnetCmd = DotnetHostCommand();
    const bool dotnetIsAbsolute = PathFromUtf8(dotnetCmd).is_absolute();
    const std::string hostDir = hostDll.parent_path().string();
    const std::string apphost = std::filesystem::path(hostDll).replace_extension().string();
    std::error_code ec;
    if (!dotnetIsAbsolute && !(std::filesystem::is_regular_file(apphost, ec) && ::access(apphost.c_str(), X_OK) == 0))
    {
        Logger::Log::Error("[CompileServerClient] The compile server is not started: '{}' is not an executable file, "
                           "and the .NET lookup gave '{}', which is not an absolute path. Build the Editor target "
                           "again, or set DOTNET_ROOT to the absolute folder that holds dotnet.",
                           apphost, dotnetCmd);
        return std::nullopt;
    }
#ifdef __linux__
    // Linux keeps a fork() of its own: the parent-death signal is set by the child before its exec. Everything else that
    // the child needs is built above, because it may only make async-signal-safe calls.
    pid_t pid = fork();
    if (pid < 0)
    {
        Logger::Log::Error("[CompileServerClient] fork() failed while starting CompileServerHost (errno={})", errno);
        return std::nullopt;
    }
    if (pid == 0)
    {
        // Linux analogue of the Windows kill-on-close job: die with the parent.
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (::getppid() == 1)
            _exit(127); // parent already gone between fork and prctl
        if (::chdir(hostDir.c_str()) != 0)
            _exit(127);

        // Start the staged apphost, else the host DLL through the resolved dotnet. Only absolute
        // paths start, through execv, so neither the working directory nor PATH is searched.
        const char* argvApphost[] = {apphost.c_str(), pipeNameUtf8.c_str(), "--parent-pid", parentPid.c_str(), nullptr};
        ::execv(apphost.c_str(), const_cast<char* const*>(argvApphost));
        if (dotnetIsAbsolute)
        {
            const char* argvDotnet[] = {dotnetCmd.c_str(), hostDll.c_str(), pipeNameUtf8.c_str(), "--parent-pid", parentPid.c_str(), nullptr};
            ::execv(dotnetCmd.c_str(), const_cast<char* const*>(argvDotnet));
        }
        _exit(127);
    }
    return LaunchedHost{static_cast<uint32_t>(pid), pipeNameUtf8};
#else
    // No parent-death signal here: the host's --parent-pid watch ends it when this process exits.
    // Start the staged apphost, else the host DLL through the resolved dotnet. Only absolute paths start.
    Platform::ProgramStart start{.Program = apphost,
                                 .Arguments = {apphost, pipeNameUtf8, "--parent-pid", parentPid},
                                 .Environment = Platform::BuildChildEnvironment({}).value(),
                                 .WorkingDirectory = hostDir};
    Platform::StartedProgram host = Platform::StartProgram(start);
    if (host.Error != 0 && dotnetIsAbsolute)
    {
        start.Program = dotnetCmd;
        start.Arguments = {dotnetCmd, hostDll.string(), pipeNameUtf8, "--parent-pid", parentPid};
        host = Platform::StartProgram(start);
    }
    if (host.Error != 0)
    {
        Logger::Log::Error("[CompileServerClient] could not start {} (errno={}). Build the Editor target again; it "
                           "stages the compile server.",
                           start.Program, host.Error);
        return std::nullopt;
    }
    return LaunchedHost{static_cast<uint32_t>(host.Id), pipeNameUtf8};
#endif
#endif
}

// True once the host has exited (POSIX: and been reaped), waiting up to `timeout`.
static bool WaitForHostExit(const LaunchedHost& host, std::chrono::milliseconds timeout)
{
#ifdef _WIN32
    return WaitForSingleObject(host.Process, static_cast<DWORD>(timeout.count())) == WAIT_OBJECT_0;
#else
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;)
    {
        // Nonzero: reaped now, or reaped earlier and no longer our child.
        if (::waitpid(static_cast<pid_t>(host.ProcessId), nullptr, WNOHANG) != 0)
            return true;
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        SleepMs(50);
    }
#endif
}

static void TerminateHost(const LaunchedHost& host)
{
#ifdef _WIN32
    TerminateProcess(host.Process, 1);
#else
    ::kill(static_cast<pid_t>(host.ProcessId), SIGKILL);
#endif
}

static void ReleaseHost(LaunchedHost& host)
{
#ifdef _WIN32
    if (host.Process)
        CloseHandle(host.Process);
    host.Process = nullptr;
#else
    (void)host;
#endif
}

// The host's pid file, <Temp>/GE_CompileServer/<pipe>.pid, once its process has
// exited: a terminated host cannot delete it, and a file another live instance
// of the pipe has written since is kept.
static void RemoveStalePidFile(const std::string& pipeNameUtf8)
{
    const std::filesystem::path pidPath = HostPidFilePath(pipeNameUtf8);
    std::error_code ec;
    if (!pidPath.empty() && std::filesystem::exists(pidPath, ec) && IsStaleCompileServerPidFile(pidPath))
        std::filesystem::remove(pidPath, ec);
}

// How long stopping one host waits for it to exit after it is terminated.
static constexpr auto kHostExitWait = std::chrono::milliseconds(2000);

// Terminates the host rather than asking it over the pipe: the pipe has no
// buffering, so a request to a host that stopped reading blocks the writer,
// and the Editor's exit with it. Termination needs nothing from the host, so
// the stop is bounded by kHostExitWait.
static void StopLaunchedHost(LaunchedHost& host)
{
    if (WaitForHostExit(host, std::chrono::milliseconds(0)))
    {
        Logger::Log::Info("[CompileServerClient] CompileServerHost pid={} had already exited", host.ProcessId);
    }
    else
    {
        TerminateHost(host);
        if (WaitForHostExit(host, kHostExitWait))
            Logger::Log::Info("[CompileServerClient] Stopped CompileServerHost pid={} (pipe '{}')", host.ProcessId, host.PipeNameUtf8);
        else
            Logger::Log::Warning("[CompileServerClient] CompileServerHost pid={} still running {} ms after it was terminated",
                                 host.ProcessId, kHostExitWait.count());
    }
    RemoveStalePidFile(host.PipeNameUtf8);
    ReleaseHost(host);
}

static std::mutex& StartedHostsMutex()
{
    static std::mutex mutex;
    return mutex;
}

// Hosts StartServerIfNeeded launched; StopStartedServers stops them.
static std::vector<LaunchedHost>& StartedHosts()
{
    static std::vector<LaunchedHost> hosts;
    return hosts;
}

static bool ReleaseIfExited(LaunchedHost& host)
{
    if (!WaitForHostExit(host, std::chrono::milliseconds(0)))
        return false;
    ReleaseHost(host);
    return true;
}

static void RecordStartedHost(LaunchedHost host)
{
    std::lock_guard<std::mutex> lock(StartedHostsMutex());
    std::vector<LaunchedHost>& hosts = StartedHosts();
    // A host that ended on its idle timeout is dropped when its successor starts.
    std::erase_if(hosts, ReleaseIfExited);
    hosts.push_back(std::move(host));
}

void CompileServerClient::StopStartedServers()
{
    std::vector<LaunchedHost> hosts;
    {
        std::lock_guard<std::mutex> lock(StartedHostsMutex());
        hosts.swap(StartedHosts());
    }
    // All records go before the first host: a compile that starts during the stop
    // launches a new host instead of waiting for one that is about to stop.
    for (const LaunchedHost& host : hosts)
        ForgetServerLaunch(host.PipeNameUtf8, host.LaunchId);
    for (LaunchedHost& host : hosts)
        StopLaunchedHost(host);
}

#ifdef _WIN32
// True when process pid started after the pid file was last written, so it is not the host
// that wrote it but a process that reused a dead host's id.
static bool ProcessStartedAfter(int pid, std::filesystem::file_time_type writeTime)
{
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!process)
        return false;
    FILETIME creation{}, exitTime{}, kernel{}, user{};
    const bool known = GetProcessTimes(process, &creation, &exitTime, &kernel, &user) != 0;
    CloseHandle(process);
    if (!known)
        return false;
    // file_time_type on MSVC counts FILETIME's 100 ns ticks since 1601, the same epoch.
    const auto creationTicks = (static_cast<int64_t>(creation.dwHighDateTime) << 32) | creation.dwLowDateTime;
    return creationTicks > writeTime.time_since_epoch().count();
}
#endif

// The host that a pid file names: line 1 the process id, line 2 the host's assembly path.
struct HostPidFile
{
    int ProcessId = 0;
    std::string HostPathUtf8;
};

// The host that a pid file names, while it runs. ProcessId is 0 when there is no such file, when the file is
// not in the current format, when its process has exited, or (Windows) when its pid now belongs to a process
// that started after the file was written.
static HostPidFile ReadRunningHostPidFile(const std::filesystem::path& pidPath)
{
    HostPidFile file;
    {
        std::ifstream in(pidPath);
        if (!(in >> file.ProcessId) || file.ProcessId <= 0)
            return {};
        in >> std::ws;
        std::getline(in, file.HostPathUtf8);
    }
    if (file.HostPathUtf8.empty() || !Platform::IsProcessRunning(file.ProcessId))
        return {};
#ifdef _WIN32
    std::error_code ec;
    const auto writeTime = std::filesystem::last_write_time(pidPath, ec);
    if (!ec && ProcessStartedAfter(file.ProcessId, writeTime))
        return {};
#endif
    return file;
}

static bool IsStaleCompileServerPidFile(const std::filesystem::path& pidPath)
{
    return ReadRunningHostPidFile(pidPath).ProcessId == 0;
}

void PruneStaleCompileServerPidFiles(const std::filesystem::path& pidDir)
{
    std::error_code ec;
    for (std::filesystem::directory_iterator it(pidDir, ec), end; !ec && it != end; it.increment(ec))
    {
        const std::filesystem::path& pidPath = it->path();
        if (pidPath.extension() != ".pid" || !IsStaleCompileServerPidFile(pidPath))
            continue;
        std::error_code removeEc;
        std::filesystem::remove(pidPath, removeEc);
    }
}

static void PruneStaleCompileServerPidFilesOnce()
{
    static std::once_flag sPruned;
    std::call_once(sPruned, [] {
        std::error_code ec;
        const std::filesystem::path tempDir = std::filesystem::temp_directory_path(ec);
        if (!ec)
            PruneStaleCompileServerPidFiles(tempDir / "GE_CompileServer");
    });
}

// The launch attempt that the gate holds for the pipe, or 0 when it holds none.
static uint64_t ServerLaunchIdForPipe(const std::string& pipeNameUtf8)
{
    std::lock_guard<std::mutex> lock(ServerLaunchRegistryMutex());
    const ServerLaunchRecord* record = ServerLaunchRegistry().Find(pipeNameUtf8);
    return record ? record->LaunchId : 0;
}

// True once the host process pid that served the pipe has gone. A host that this process launched is
// reaped here: until then the OS reports it as running.
static bool SentAwayHostHasGone(const std::string& pipeNameUtf8, int pid)
{
    if (pid <= 0)
        return true;
    {
        std::lock_guard<std::mutex> lock(StartedHostsMutex());
        std::vector<LaunchedHost>& hosts = StartedHosts();
        const auto own = std::find_if(hosts.begin(), hosts.end(),
                                      [pid](const LaunchedHost& host) { return host.ProcessId == static_cast<uint32_t>(pid); });
        if (own != hosts.end())
        {
            if (!ReleaseIfExited(*own))
                return false;
            hosts.erase(own);
            return true;
        }
    }
#ifdef _WIN32
    (void)pipeNameUtf8;
    return !Platform::IsProcessRunning(pid);
#else
    // A host that its own parent has not reaped still counts as running. The host deletes its socket file
    // after it closes the socket, so a missing file also tells that it has gone.
    std::error_code ec;
    return !Platform::IsProcessRunning(pid) || !std::filesystem::exists(PipeSocketPath(pipeNameUtf8), ec);
#endif
}

// Waits until a host that was sent __shutdown__ has closed its pipe and its process has
// exited, at most kHostExitWait. False when the host is still there.
static bool WaitForSentAwayHostToGo(const std::string& pipeNameUtf8, int hostPid)
{
    const auto deadline = std::chrono::steady_clock::now() + kHostExitWait;
    for (;;)
    {
        if (SentAwayHostHasGone(pipeNameUtf8, hostPid) && !HostIsListening(pipeNameUtf8))
            return true;
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        SleepMs(50);
    }
}

static std::mutex& StuckHostsMutex()
{
    static std::mutex mutex;
    return mutex;
}

// Hosts of other processes that held a request past CompileReplyLimit(), by pipe: the process id of each.
static FlatMap<std::string, int>& StuckForeignHosts()
{
    static FlatMap<std::string, int> hosts;
    return hosts;
}

// True while a host of another process that held a request past CompileReplyLimit() still runs on the pipe.
static bool PipeHasStuckForeignHost(const std::string& pipeNameUtf8)
{
    std::lock_guard<std::mutex> lock(StuckHostsMutex());
    const int* hostPid = StuckForeignHosts().Find(pipeNameUtf8);
    if (!hostPid)
        return false;
    if (Platform::IsProcessRunning(*hostPid))
        return true;
    StuckForeignHosts().Erase(pipeNameUtf8);
    return false;
}

// The host sent no reply in CompileReplyLimit(). A host that this process launched is stopped;
// a host of another process is left alone and gets no more requests from this process while it runs.
static void GiveUpOnStuckHost(const std::string& pipeNameUtf8, int hostPid)
{
    std::optional<LaunchedHost> own;
    {
        std::lock_guard<std::mutex> lock(StartedHostsMutex());
        std::vector<LaunchedHost>& hosts = StartedHosts();
        const auto found = std::find_if(hosts.begin(), hosts.end(),
                                        [hostPid](const LaunchedHost& host) { return host.ProcessId == static_cast<uint32_t>(hostPid); });
        if (found != hosts.end())
        {
            own = std::move(*found);
            hosts.erase(found);
        }
    }
    const HostPidFile pidFile = ReadRunningHostPidFile(HostPidFilePath(pipeNameUtf8));
    const std::string hostPath = pidFile.ProcessId == hostPid ? pidFile.HostPathUtf8 : std::string("(no pid file)");
    Logger::Log::Error("[CompileServerClient] The CompileServerHost '{}' (process {}) sent no reply in {} ms. {} "
                       "This compile does not use the server (pipe='{}')",
                       hostPath, hostPid, CompileReplyLimit().count(),
                       own ? "This process stops it; the next compile starts a new one."
                           : "Another process started it: this process sends it nothing more while it runs. Stop that host, or the "
                             "process that started it, to use the server again.",
                       pipeNameUtf8);
    if (own)
    {
        ForgetServerLaunch(pipeNameUtf8, own->LaunchId);
        StopLaunchedHost(*own);
        return;
    }
    std::lock_guard<std::mutex> lock(StuckHostsMutex());
    StuckForeignHosts().InsertOrAssign(pipeNameUtf8, hostPid);
}

CompileServerClient::CompileServerClient(std::unique_ptr<IHotReloadTransport> transport, std::string pipeNameUtf8)
    : m_Transport(std::move(transport)), m_PipeNameUtf8(std::move(pipeNameUtf8)),
      m_ExternalTransport(m_Transport != nullptr) {}

static constexpr std::string_view kCompileServerHostFileName = "GameEngine.CompileServerHost.dll";

// The configuration folders a staged host may be in, the native build's own first. DebugFast is the
// one configuration that defines neither _DEBUG nor NDEBUG.
#if defined(_DEBUG)
static constexpr const char* kNativeHostConfiguration = "Debug";
#elif defined(NDEBUG)
static constexpr const char* kNativeHostConfiguration = "Release";
#else
static constexpr const char* kNativeHostConfiguration = "DebugFast";
#endif
static constexpr std::array<const char*, 6> kHostConfigurations = {
    kNativeHostConfiguration, "DebugFast", "RelWithDebInfo", "Debug", "Release", "MinSizeRel"};

// The folder that holds the staged host's configuration folders. A macOS app bundle stages the host
// under Contents/Resources (Contents/MacOS stays code-only for codesign).
static std::filesystem::path StagedCompileServerHostBinDirectory(const std::filesystem::path& executableDirectory)
{
    const std::filesystem::path bundleResources = ApplicationPaths::GetBundleResourcesDirectory(executableDirectory);
    const std::filesystem::path& root = bundleResources.empty() ? executableDirectory : bundleResources;
    return root / "Managed" / "CompileServerHost" / "bin";
}

std::filesystem::path FindStagedCompileServerHost(const std::filesystem::path& executableDirectory)
{
    // A relative or empty folder resolves against the working directory, so it is refused.
    if (!executableDirectory.is_absolute())
    {
        Logger::Log::Error("[CompileServerClient] The compile server host is searched only under the executable's folder, "
                           "and '{}' is not an absolute folder. Pass ApplicationPaths::GetExecutableDirectory(). The "
                           "working directory is not searched.",
                           PathToUtf8(executableDirectory));
        return {};
    }
    const std::filesystem::path binDirectory = StagedCompileServerHostBinDirectory(executableDirectory);
    for (const char* configuration : kHostConfigurations)
    {
        std::filesystem::path candidate = binDirectory / configuration / kScriptTargetFramework / kCompileServerHostFileName;
        std::error_code ec;
        if (std::filesystem::is_regular_file(candidate, ec))
            return candidate;
    }
    Logger::Log::Error("[CompileServerClient] {} is not in '{}' or in another configuration folder of '{}'. Build the "
                       "Editor target again; it stages the compile server there. The working directory is not searched.",
                       kCompileServerHostFileName,
                       PathToUtf8(binDirectory / kNativeHostConfiguration / kScriptTargetFramework),
                       PathToUtf8(binDirectory));
    return {};
}

bool CompileServerClient::StartServerIfNeeded()
{
    if (HostIsListening(m_PipeNameUtf8))
        return true;

    // Otherwise, start the server for this pipe name
    const CompileServerHostFakeForTests fake = CurrentHostFake();
    std::filesystem::path hostDll;
    if (!fake.Launch)
    {
        hostDll = FindStagedCompileServerHost(ApplicationPaths::GetExecutableDirectory());
        if (hostDll.empty())
            return false;
    }

    const ServerLaunchDecision decision = GateServerLaunchForPipe(m_PipeNameUtf8);
    switch (decision.Gate)
    {
    case ServerLaunchGate::FailFast:
        // The last launch attempt for this pipe failed moments ago. Waiting on
        // readiness would burn the full timeout on a server that is not coming;
        // fail immediately so callers can fall back (retry happens naturally once
        // the throttle window expires).
        return false;
    case ServerLaunchGate::Launch:
    {
        if (fake.Launch)
        {
            if (!fake.Launch(m_PipeNameUtf8))
            {
                RecordServerLaunchFailure(m_PipeNameUtf8, decision.LaunchId);
                return false;
            }
            break;
        }
        PruneStaleCompileServerPidFilesOnce();
        std::optional<LaunchedHost> host = LaunchCompileServerProcess(hostDll, m_PipeNameUtf8);
        if (!host)
        {
            RecordServerLaunchFailure(m_PipeNameUtf8, decision.LaunchId);
            return false;
        }
        host->LaunchId = decision.LaunchId;
        RecordStartedHost(std::move(*host));
        break;
    }
    case ServerLaunchGate::Wait:
        break;
    }

    if (!WaitForServerReady(m_PipeNameUtf8))
    {
        // The process launched but never started accepting connections (e.g. the
        // managed host crashed on startup). Record it so back-to-back attempts
        // fail fast instead of stacking additional full readiness timeouts.
        RecordServerLaunchFailure(m_PipeNameUtf8, decision.LaunchId);
        Logger::Log::Warning("[CompileServerClient] Timeout waiting for CompileServerHost to accept connections (pipe='{}')", m_PipeNameUtf8);
        return false;
    }

    return true;
}

bool CompileServerClient::StartServerForPipe(const std::string& pipeNameUtf8)
{
    const std::filesystem::path hostDll = FindStagedCompileServerHost(ApplicationPaths::GetExecutableDirectory());
    if (hostDll.empty())
        return false;
    std::optional<LaunchedHost> host = LaunchCompileServerProcess(hostDll, pipeNameUtf8);
    if (!host)
        return false;
    // The caller owns this host's orderly stop; it still dies with this process.
    ReleaseHost(*host);
    return true;
}

bool CompileServerClient::CompileJson(const std::string& requestJson, bool /*incremental*/)
{
    CompileServerResponse parsed;
    return Compile(requestJson, parsed) && parsed.Success;
}

bool CompileServerClient::Compile(const std::string& requestJson, CompileServerResponse& outResponse)
{
    if (!m_Transport)
        m_Transport = std::make_unique<PipeTransport>(m_PipeNameUtf8);

    const std::string assemblyName = RequestAssemblyName(requestJson);
    NotifyCompileStarted(assemblyName);

    if (PipeHasStuckForeignHost(m_PipeNameUtf8))
    {
        Logger::Log::Debug("[CompileServerClient] Pipe '{}' has a host that held a compile past the limit: no request sent", m_PipeNameUtf8);
        return false;
    }

    // Retry connect with server auto-start/backoff. The fixed 3-attempt budget
    // (~450 ms) applies when no server is coming; while a server we JUST
    // spawned is still booting (pipe up, handshake stalling on JIT/Roslyn
    // warmup), retries extend — bounded — until the fresh-launch budget runs
    // out, so a first editor open doesn't fall back to stale output 1.6 s
    // into a 6 s cold start.
    constexpr int kMaxAttempts = 3;
    constexpr int kBackoffMs[kMaxAttempts] = {0, 150, 300};
    constexpr int kFreshLaunchBackoffMs = 500;
    constexpr auto kFreshLaunchRetryBudget = std::chrono::milliseconds(10000);
    const auto retryStart = std::chrono::steady_clock::now();

    auto shouldRetry = [&](int attemptIndex) {
        if (attemptIndex < kMaxAttempts)
            return true;
        if (!ServerLaunchInFlightForPipe(m_PipeNameUtf8))
            return false;
        return (std::chrono::steady_clock::now() - retryStart) < kFreshLaunchRetryBudget;
    };
    auto backoffFor = [&](int attempt) {
        return attempt < kMaxAttempts ? kBackoffMs[attempt] : kFreshLaunchBackoffMs;
    };

    // An injected transport owns its server end: hosts are launched and waited for only with the host fake.
    const bool managesHost = !m_ExternalTransport || static_cast<bool>(CurrentHostFake().Launch);
    bool sentHostAway = false;
    for (int attempt = 0;; ++attempt)
    {
        const int attemptIndex = attempt + 1;

        if (!ConnectFast(*m_Transport))
        {
            if (!managesHost || !StartServerIfNeeded())
            {
                if (shouldRetry(attemptIndex))
                {
                    SleepMs(backoffFor(attempt));
                    continue;
                }
                Logger::Log::Warning("[CompileServerClient] Failed to start CompileServerHost or connect (attempt={} pipe='{}')",
                                     attemptIndex, m_PipeNameUtf8);
                return false;
            }
            if (!ConnectFast(*m_Transport))
            {
                if (shouldRetry(attemptIndex))
                {
                    SleepMs(backoffFor(attempt));
                    continue;
                }
                Logger::Log::Warning("[CompileServerClient] Could not connect to CompileServerHost after start (attempt={} pipe='{}')",
                                     attemptIndex, m_PipeNameUtf8);
                return false;
            }
        }

        // Ensure server version compatibility (query and potentially recycle stale server)
        {
            std::string verResp;
            const bool okVer = m_Transport->SendRequest("__version__", verResp);
            if (!okVer || verResp.empty())
            {
                const int stuckHostPid = StuckHostOf(*m_Transport);
                m_Transport->Close();
                if (stuckHostPid != 0)
                {
                    GiveUpOnStuckHost(m_PipeNameUtf8, stuckHostPid);
                    return false;
                }
                if (shouldRetry(attemptIndex))
                {
                    SleepMs(backoffFor(attempt));
                    continue;
                }
                Logger::Log::Warning("[CompileServerClient] Version handshake failed (ok={} len={} attempt={} pipe='{}')",
                                     okVer, verResp.size(), attemptIndex, m_PipeNameUtf8);
                return false;
            }
            try
            {
                auto jv = nlohmann::json::parse(verResp);
                std::string serverVer = jv.value("Version", std::string());
                if (serverVer != kExpectedCompileServerVersion)
                {
                    const HostPidFile host = ReadRunningHostPidFile(HostPidFilePath(m_PipeNameUtf8));
                    if (sentHostAway)
                    {
                        // The host started for this compile is old too: its staged file is older than this engine.
                        Logger::Log::Warning("[CompileServerClient] The CompileServerHost '{}' answers version '{}', this engine needs '{}'. "
                                             "Scripts compile without the server. Build the CompileServerHost target to restage it (pipe='{}')",
                                             host.HostPathUtf8, serverVer, kExpectedCompileServerVersion, m_PipeNameUtf8);
                        m_Transport->Close();
                        return false;
                    }
                    Logger::Log::Info("[CompileServerClient] Version mismatch: server='{}' expected='{}': stopping that host (pipe='{}')",
                                      serverVer, kExpectedCompileServerVersion, m_PipeNameUtf8);
                    const uint64_t sentAwayLaunchId = ServerLaunchIdForPipe(m_PipeNameUtf8);
                    std::string shutResp;
                    (void)m_Transport->SendRequest("__shutdown__", shutResp);
                    m_Transport->Close();
                    sentHostAway = true;
                    // A host that was sent away is no launch to wait for: once it has gone, the gate lets the next one start at once.
                    if (managesHost)
                    {
                        if (WaitForSentAwayHostToGo(m_PipeNameUtf8, host.ProcessId))
                            ForgetServerLaunch(m_PipeNameUtf8, sentAwayLaunchId);
                        else
                            Logger::Log::Warning("[CompileServerClient] CompileServerHost pid={} still serves pipe '{}' {} ms after __shutdown__",
                                                 host.ProcessId, m_PipeNameUtf8, kHostExitWait.count());
                    }
                    if (managesHost && !StartServerIfNeeded())
                    {
                        if (shouldRetry(attemptIndex))
                        {
                            SleepMs(backoffFor(attempt));
                            continue;
                        }
                        Logger::Log::Warning("[CompileServerClient] Failed to restart CompileServerHost after version mismatch (pipe='{}')",
                                             m_PipeNameUtf8);
                        return false;
                    }
                    // next attempt will reconnect and retry
                    if (shouldRetry(attemptIndex))
                    {
                        SleepMs(backoffFor(attempt));
                        continue;
                    }
                    Logger::Log::Warning("[CompileServerClient] Exhausted attempts while recycling server for version mismatch (pipe='{}')",
                                         m_PipeNameUtf8);
                    return false;
                }
            }
            catch (...)
            {
                Logger::Log::Warning("[CompileServerClient] Exception parsing version response: '{}'", verResp);
                m_Transport->Close();
                if (shouldRetry(attemptIndex))
                {
                    SleepMs(backoffFor(attempt));
                    continue;
                }
                return false;
            }
        }

        // Multi-message protocol: send the compile request on the same connection as
        // the version handshake (server supports multiple messages per connection).
        // If the send fails (old server that disconnects after __version__), fall back
        // to reconnecting with polling.
        std::string response;
        bool ok = m_Transport->SendRequest(requestJson, response);
        // A host that held the request past the limit gets it no second time.
        int stuckHostPid = StuckHostOf(*m_Transport);
        if (stuckHostPid == 0 && (!ok || response.empty()))
        {
            // Fallback: old server may have disconnected after version handshake.
            // Close and reconnect with retry polling.
            m_Transport->Close();
            bool reconnected = false;
            constexpr int kReconnectAttempts = 10;
            constexpr int kReconnectPollMs = 100;
            for (int r = 0; r < kReconnectAttempts; ++r)
            {
                if (ConnectFast(*m_Transport))
                {
                    if (r > 0)
                        Logger::Log::Debug("[CompileServerClient] Reconnected for compile request after {} polls (legacy server)", r + 1);
                    reconnected = true;
                    break;
                }
                SleepMs(kReconnectPollMs);
            }
            if (reconnected)
            {
                ok = m_Transport->SendRequest(requestJson, response);
                stuckHostPid = StuckHostOf(*m_Transport);
            }
        }
        m_Transport->Close();
        if (stuckHostPid != 0)
        {
            GiveUpOnStuckHost(m_PipeNameUtf8, stuckHostPid);
            return false;
        }
        if (!ok || response.empty())
        {
            if (shouldRetry(attemptIndex))
            {
                SleepMs(backoffFor(attempt));
                continue;
            }
            Logger::Log::Warning("[CompileServerClient] Compile request failed: ok={} len={} attempt={} pipe='{}'",
                                 ok, response.size(), attemptIndex, m_PipeNameUtf8);
            return false;
        }
        const bool parsed = ParseResponse(response, outResponse);
        if (!parsed)
        {
            if (shouldRetry(attemptIndex))
            {
                SleepMs(backoffFor(attempt));
                continue;
            }
            Logger::Log::Warning("[CompileServerClient] Failed to parse server response");
            return false;
        }
        NotifyDiagnostics(assemblyName, outResponse);
        if (!outResponse.Success)
        {
            // Summarize diagnostics; treat as failure for caller
            std::ostringstream oss;
            oss << "Managed compile reported errors (" << outResponse.Errors.size() << ")";
            for (const auto& e : outResponse.Errors)
            {
                oss << "\n  " << e.FileUtf8 << ":" << e.Line << "," << e.Column << " " << e.Code << ": " << e.MessageUtf8;
            }
            Logger::Log::Warning("[CompileServerClient] {}", oss.str());
            return false;
        }
        // Success
        g_SuccessCount.fetch_add(1);
        return true;
    }
    // Unreachable: every failure path above returns once shouldRetry() says stop.
}

// The base64 string at `key` of `response`, when there is one, decoded into `bytes`. False when
// the string is not base64.
static bool DecodePayload(const nlohmann::json& response, const char* key, std::vector<uint8_t>& bytes)
{
    const auto field = response.find(key);
    if (field == response.end() || !field->is_string())
        return true;
    std::optional<std::vector<uint8_t>> decoded = Base64Decode(field->get_ref<const std::string&>());
    if (!decoded)
    {
        Logger::Log::Warning("[CompileServerClient] The server response's {} is not base64", key);
        return false;
    }
    bytes = std::move(*decoded);
    return true;
}

bool CompileServerClient::ParseResponse(const std::string& jsonText, CompileServerResponse& outResponse)
{
    outResponse = CompileServerResponse{};
    try
    {
        auto j = nlohmann::json::parse(jsonText);
        outResponse.Success = j.value("Success", false);
        if (j.contains("Warnings"))
        {
            for (auto& w : j["Warnings"])
            {
                CompileServerDiagnostic d;
                d.Severity = "Warning";
                d.Code = w.value("Code", "");
                d.FileUtf8 = w.value("FileUtf8", "");
                d.Line = w.value("Line", 0);
                d.Column = w.value("Column", 0);
                d.MessageUtf8 = w.value("MessageUtf8", "");
                outResponse.Warnings.push_back(std::move(d));
            }
        }
        if (j.contains("Errors"))
        {
            for (auto& e : j["Errors"])
            {
                CompileServerDiagnostic d;
                d.Severity = "Error";
                d.Code = e.value("Code", "");
                d.FileUtf8 = e.value("FileUtf8", "");
                d.Line = e.value("Line", 0);
                d.Column = e.value("Column", 0);
                d.MessageUtf8 = e.value("MessageUtf8", "");
                outResponse.Errors.push_back(std::move(d));
            }
        }
        if (!DecodePayload(j, "AssemblyBytes", outResponse.AssemblyBytes) || !DecodePayload(j, "PdbBytes", outResponse.PdbBytes))
            return false;
        if (j.contains("OutputPath") && j["OutputPath"].is_string())
        {
            outResponse.OutputPathUtf8 = j["OutputPath"].get<std::string>();
        }
        return true;
    }
    catch (...)
    {
        return false;
    }
}

int CompileServerClient::GetCompileServerSuccessCount()
{
    return g_SuccessCount.load();
}
int CompileServerClient::GetCompileServerFallbackCount()
{
    return g_FallbackCount.load();
}
void CompileServerClient::NoteFallback()
{
    g_FallbackCount.fetch_add(1);
}
void CompileServerClient::ResetCounters()
{
    g_SuccessCount.store(0);
    g_FallbackCount.store(0);
}

} // namespace GameEngine
