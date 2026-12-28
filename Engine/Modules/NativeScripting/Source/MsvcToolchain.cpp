#include "NativeScripting/MsvcToolchain.h"

#include "Engine/Build/CancellableShellProcess.h"
#include "JobSystem/JobChannel.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "IdeWorkspaceFiles.h" // CompilerEnvironmentBatch, ReadEnvBatchEdits
#include "Platform/Process.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <exception>
#include <fstream>
#include <sstream>
#include <thread>
#include <utility>

namespace GameEngine
{
namespace NativeScripting
{

namespace
{
std::mutex& SearchMutex()
{
    static std::mutex mutex;
    return mutex;
}

// The stand-in for the search, guarded by SearchMutex. Empty outside tests.
MsvcToolchain::Search& SearchForTests()
{
    static MsvcToolchain::Search search;
    return search;
}

#if defined(_WIN32)
// The end of a probe that does not end by itself.
struct ProbeStop
{
    const std::function<bool()>& IsCanceled;
    std::chrono::milliseconds Limit;
    bool TimedOut = false; // a probe reached the limit
};

// Run a shell command in `folder`, the folder of the Visual Studio program or script that it calls, and return its
// captured stdout: the shell searches that folder for a bare name, not the open project's root. A cancel or the limit
// ends the shell, not a program that it started. No shell starts after one of them; the output is then empty.
std::string RunCapture(const std::string& command, const std::filesystem::path& folder, ProbeStop& stop)
{
    if (stop.TimedOut || stop.IsCanceled())
        return {};
    const auto deadline = std::chrono::steady_clock::now() + stop.Limit;
    CancellableShellProcess proc;
    const ShellProcessResult result = proc.Run(
        command, folder,
        [&stop, deadline] { return stop.IsCanceled() || std::chrono::steady_clock::now() >= deadline; }, {});
    stop.TimedOut = result.cancelled && !stop.IsCanceled();
    return result.exitCode == 0 && !result.cancelled ? result.output : std::string{};
}

// The Visual Studio install path via vswhere (-latest), or empty.
std::filesystem::path FindVisualStudio(ProbeStop& stop)
{
    const std::filesystem::path vswhere =
        "C:/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe";
    std::error_code ec;
    if (!std::filesystem::exists(vswhere, ec))
        return {};
    // With -utf8 vswhere prints the path in UTF-8, not in the console's code page, so a folder outside ASCII is found.
    const std::string out =
        RunCapture("\"" + vswhere.generic_string() + "\" -latest -utf8 -property installationPath",
                   vswhere.parent_path(), stop);
    std::istringstream in(out);
    std::string line;
    if (std::getline(in, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        std::error_code ec2;
        const std::optional<std::filesystem::path> install = PathFromUtf8IfValid(line);
        if (!line.empty() && install && std::filesystem::exists(*install, ec2))
            return *install;
    }
    return {};
}

// Runs vcvars64.bat, then writes the environment it set to `batchPath` in UTF-8 (CompilerEnvironmentBatch). Shells
// without start-up commands (/D) print the start line and `set` in UTF-16LE (/U). The telemetry of Visual Studio, which
// starts a PowerShell, is off for vcvars alone. False when no file was written; `outFailure` names a file that failed.
bool CaptureMsvcEnvToBatch(const std::filesystem::path& vcvars, const std::filesystem::path& batchPath, ProbeStop& stop,
                           std::string& outFailure)
{
    const std::string out = RunCapture("set \"VSCMD_SKIP_SENDTELEMETRY=1\" && \"" + PathToUtf8(vcvars) +
                                           "\" >nul 2>&1 && (set \"VSCMD_SKIP_SENDTELEMETRY=\" & \"%ComSpec%\" /D /U /C echo " +
                                           std::string(kProbeStartWord) + " && \"%ComSpec%\" /D /U /C set)",
                                       vcvars.parent_path(), stop);
    if (out.empty())
        return false;
    std::string error;
    const std::optional<std::string> batch = CompilerEnvironmentBatch(out, error);
    if (!batch)
    {
        Logger::Log::Warning("[NativeScripting] the compiler environment of {} was not captured: {}",
                             PathToUtf8(vcvars), error);
        return false;
    }
    std::ofstream file(batchPath, std::ios::binary | std::ios::trunc);
    file << *batch;
    file.close();
    if (!file.fail())
        return true;
    outFailure = "cannot write " + PathToUtf8(batchPath) +
                 ". Make room on its drive, or give the editor access to its folder";
    return false;
}
#endif // _WIN32

// Finds Ninja and, on Windows, captures the MSVC environment into `cacheDir`. Each probe gets `probeLimit`.
ToolchainSearchResult SearchToolchain([[maybe_unused]] const std::filesystem::path& cacheDir,
                                      [[maybe_unused]] std::chrono::milliseconds probeLimit,
                                      [[maybe_unused]] const std::function<bool()>& isCanceled)
{
    ToolchainSearchResult found;
    // Without ninja, cmake's default generator builds; on macOS that is make 3.81, which compares whole seconds and
    // can miss a same-second edit.
    found.NinjaExe = Platform::FindNativeProgramOnPath("ninja");
#if defined(_WIN32)
    std::error_code ec;
    std::filesystem::create_directories(cacheDir, ec);

    // 1. Ninja: PATH, then the Visual Studio bundled copy.
    ProbeStop stop{isCanceled, probeLimit};
    const std::filesystem::path vs = FindVisualStudio(stop);
    if (found.NinjaExe.empty() && !vs.empty())
    {
        const std::filesystem::path bundled =
            vs / "Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja/ninja.exe";
        if (std::filesystem::exists(bundled, ec))
            found.NinjaExe = bundled;
    }

    // 2. MSVC environment from vcvars64.bat → cached batch.
    if (!vs.empty())
    {
        const std::filesystem::path vcvars = vs / "VC/Auxiliary/Build/vcvars64.bat";
        if (std::filesystem::exists(vcvars, ec))
        {
            const std::filesystem::path batch = cacheDir / "msvc_env.bat";
            if (CaptureMsvcEnvToBatch(vcvars, batch, stop, found.Failure))
                found.EnvBatch = batch;
        }
    }
    if (stop.TimedOut)
        found.Failure = "a program of Visual Studio did not end in " + std::to_string(MsvcToolchain::kProbeLimit.count()) +
                        " minutes. When the PC is busy, wait until it is free";
#endif
    return found;
}
} // namespace

MsvcToolchain::MsvcToolchain() = default;

MsvcToolchain::~MsvcToolchain() = default;

void MsvcToolchain::WarmAsync(JobSystem::WorkStealingThreadPool* jobSystem, std::filesystem::path cacheDir,
                              std::chrono::milliseconds probeLimit)
{
    assert(!m_WarmTask.IsValid() && "WarmAsync while a detection is in flight: call JoinWarm first");
    // A warm after JoinWarm starts a new detection: clear the flags of the previous one.
    m_CancelRequested.store(false, std::memory_order_release);
    m_WarmStarted.store(false, std::memory_order_release);
    m_DetectionComplete.store(false, std::memory_order_release);
    m_NinjaReady.store(false, std::memory_order_release);
    if (!jobSystem)
    {
#if defined(_WIN32)
        // Windows detection waits seconds on vswhere and vcvars, so it never runs on the caller's
        // thread. Without a job system (e.g. unit tests), builds use the default generator.
        return;
#else
        // POSIX detection is a PATH scan with no child process, so it runs on the caller's thread.
        // A host without a job system then builds with Ninja, as the editor does.
        Detect([](const std::function<bool()>& isCanceled) { return SearchToolchain({}, {}, isCanceled); });
        return;
#endif
    }
    if (cacheDir.empty())
    {
        std::error_code ec;
        // One folder per process: each Editor writes msvc_env.bat at its start, and the readers read the file as
        // environment edits (ReadEnvBatchEdits). A shared path lets one Editor truncate the file while another reads
        // it, and cl then fails with "cannot open crtdbg.h".
        cacheDir = std::filesystem::temp_directory_path(ec) / "GameEngineNativeScripting" /
                   std::to_string(Platform::GetCurrentProcessId());
    }
    Search search;
    {
        std::lock_guard<std::mutex> lock(SearchMutex());
        search = SearchForTests();
    }
    if (!search)
        search = [cacheDir, probeLimit](const std::function<bool()>& isCanceled) {
            return SearchToolchain(cacheDir, probeLimit, isCanceled);
        };
    m_WarmStarted.store(true, std::memory_order_release);
    m_DetectionChannel = std::make_unique<JobSystem::JobChannel>(
        *jobSystem, JobSystem::JobChannelDesc{.Name = "MSVC detection", .MaxRunning = 1});
    m_WarmTask = m_DetectionChannel->Submit([this, search] { Detect(search); });
}

void MsvcToolchain::JoinWarm()
{
    m_CancelRequested.store(true, std::memory_order_release);
    if (m_WarmTask.IsValid() && !m_WarmTask.IsDone())
    {
        m_WarmTask.Wait();
    }
    m_WarmTask = JobSystem::TaskHandle{};
    m_DetectionChannel.reset();
}

bool MsvcToolchain::WaitForDetection(const std::function<bool()>& isCanceled) const
{
    // Coarse poll: a detection takes seconds, so 100 ms adds no latency that a user sees.
    constexpr std::chrono::milliseconds kPollPeriod{100};
    while (!DetectionFinished() && !isCanceled())
        std::this_thread::sleep_for(kPollPeriod);
    return NinjaReady();
}

void MsvcToolchain::Detect(const Search& search)
{
    const auto isCanceled = [this] { return m_CancelRequested.load(std::memory_order_acquire); };
    // A wait for the detection has no limit, so a search that throws completes it too.
    ToolchainSearchResult found;
    try
    {
        found = search(isCanceled);
    }
    catch (const std::exception& exception)
    {
        found.Failure = exception.what();
    }
    catch (...)
    {
        found.Failure = "unknown error";
    }
    // Read once, when the last probe is done: a cancel set later stopped no probe.
    const bool canceled = isCanceled();
#if defined(_WIN32)
    const bool ready = !found.NinjaExe.empty() && !found.EnvBatch.empty();
#else
    // POSIX: the compiler environment is ambient, so ninja alone makes the fast build.
    const bool ready = !found.NinjaExe.empty();
#endif
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_Found = std::move(found);
    }
    m_NinjaReady.store(ready, std::memory_order_release);
    m_DetectionComplete.store(true, std::memory_order_release); // unblocks WaitForDetection

    if (ready)
        Logger::Log::Info("[NativeScripting] fast build toolchain ready: ninja={}", PathToUtf8(NinjaExe()));
    else if (canceled)
        Logger::Log::Debug("[NativeScripting] fast build toolchain detection canceled at shutdown");
    else if (DetectionFailed())
        Logger::Log::Warning("[NativeScripting] user builds use the default generator, which is slower: {}",
                             DescribeWhatIsMissing());
    else
        Logger::Log::Info("[NativeScripting] no Ninja/MSVC env detected — user builds use the default generator");
}

std::string MsvcToolchain::DescribeWhatIsMissing() const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (!m_Found.Failure.empty())
        return "the search for the compiler failed: " + m_Found.Failure + ". Restart the editor to search again.";
#if defined(_WIN32)
    if (m_Found.NinjaExe.empty())
        return "Ninja is missing. Install the C++ CMake tools for Windows in Visual Studio, which bring Ninja, then "
               "restart the editor.";
    return "Visual Studio gave no compiler environment. Install its workload \"Desktop development with C++\", then "
           "restart the editor.";
#else
    return "Ninja is missing. Install Ninja on PATH, then restart the editor.";
#endif
}

bool MsvcToolchain::DetectionFailed() const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    return !m_Found.Failure.empty();
}

void MsvcToolchain::SetSearchForTests(Search search)
{
    std::lock_guard<std::mutex> lock(SearchMutex());
    SearchForTests() = std::move(search);
}

std::filesystem::path MsvcToolchain::NinjaExe() const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    return m_Found.NinjaExe;
}

std::filesystem::path MsvcToolchain::EnvBatch() const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    return m_Found.EnvBatch;
}

std::vector<Platform::EnvironmentEdit> MsvcToolchain::CompilerEnvironment() const
{
    return ReadEnvBatchEdits(EnvBatch());
}

} // namespace NativeScripting
} // namespace GameEngine
