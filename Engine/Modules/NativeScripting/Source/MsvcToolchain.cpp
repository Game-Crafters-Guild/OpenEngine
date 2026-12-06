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
#if defined(_WIN32)
// Run a shell command in `folder`, the folder of the Visual Studio program or script that it calls, and return its
// captured stdout: the shell searches that folder for a bare name, not the open project's root. Once `cancel` is set,
// no child starts and a running one is terminated; the output is then empty.
std::string RunCapture(const std::string& command, const std::filesystem::path& folder, const std::atomic<bool>& cancel)
{
    if (cancel.load(std::memory_order_acquire))
        return {};
    CancellableShellProcess proc;
    ShellProcessResult result =
        proc.Run(command, folder, [&cancel] { return cancel.load(std::memory_order_acquire); }, {});
    return result.exitCode == 0 && !result.cancelled ? result.output : std::string{};
}

// The Visual Studio install path via vswhere (-latest), or empty.
std::filesystem::path FindVisualStudio(const std::atomic<bool>& cancel)
{
    const std::filesystem::path vswhere =
        "C:/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe";
    std::error_code ec;
    if (!std::filesystem::exists(vswhere, ec))
        return {};
    // With -utf8 vswhere prints the path in UTF-8, not in the console's code page, so a folder outside ASCII is found.
    const std::string out =
        RunCapture("\"" + vswhere.generic_string() + "\" -latest -utf8 -property installationPath",
                   vswhere.parent_path(), cancel);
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

// Run vcvars64.bat, then write the environment it set to `batchPath` in UTF-8 (CompilerEnvironmentBatch). vcvars prints
// into nul. Two shells without start-up commands (/D) then print in UTF-16LE (/U) the start line and `set`, so text that
// the outer shell printed in front is dropped. A failed or partial capture keeps the file; the build then uses the
// default generator.
bool CaptureMsvcEnvToBatch(const std::filesystem::path& vcvars, const std::filesystem::path& batchPath,
                           const std::atomic<bool>& cancel)
{
    const std::string out = RunCapture("\"" + PathToUtf8(vcvars) + "\" >nul 2>&1 && \"%ComSpec%\" /D /U /C echo " +
                                           std::string(kProbeStartWord) + " && \"%ComSpec%\" /D /U /C set",
                                       vcvars.parent_path(), cancel);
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
    return static_cast<bool>(file << *batch);
}
#endif // _WIN32
} // namespace

MsvcToolchain::MsvcToolchain() = default;

MsvcToolchain::~MsvcToolchain() = default;

void MsvcToolchain::WarmAsync(JobSystem::WorkStealingThreadPool* jobSystem, std::filesystem::path cacheDir)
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
        Detect(std::move(cacheDir));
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
    m_WarmStarted.store(true, std::memory_order_release);
    m_DetectionChannel = std::make_unique<JobSystem::JobChannel>(
        *jobSystem, JobSystem::JobChannelDesc{.Name = "MSVC detection", .MaxRunning = 1});
    m_WarmTask = m_DetectionChannel->Submit([this, cacheDir]() mutable { Detect(std::move(cacheDir)); });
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

bool MsvcToolchain::WaitUntilReady(std::chrono::milliseconds timeout) const
{
    // No warm in flight (e.g. no job system): nothing to wait for.
    if (!m_WarmStarted.load(std::memory_order_acquire))
        return NinjaReady();

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!m_DetectionComplete.load(std::memory_order_acquire))
    {
        if (std::chrono::steady_clock::now() >= deadline)
        {
            // Detection unusually slow/hung (vswhere/vcvars stuck?) — surface it, then fall back
            // to the default generator so the build still proceeds (slower, but it builds).
            Logger::Log::Warning("[NativeScripting] fast-build toolchain detection timed out after {}s; "
                                 "this build uses the default generator (slower)",
                                 std::chrono::duration_cast<std::chrono::seconds>(timeout).count());
            break;
        }
        // Coarse poll: detection is a one-time cold-start step (vswhere + vcvars ~seconds), so a
        // ~100ms granularity adds negligible latency while avoiding hundreds of needless wakeups.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return NinjaReady();
}

void MsvcToolchain::Detect([[maybe_unused]] std::filesystem::path cacheDir) // the env batch cache is Windows-only
{
    // Without ninja, cmake's default generator builds; on macOS that is make 3.81, which compares whole seconds and
    // can miss a same-second edit.
    std::filesystem::path ninja = Platform::FindNativeProgramOnPath("ninja");
    std::filesystem::path envBatch;

#if defined(_WIN32)
    std::error_code ec;
    std::filesystem::create_directories(cacheDir, ec);

    // 1. Ninja: PATH, then the Visual Studio bundled copy.
    const std::filesystem::path vs = FindVisualStudio(m_CancelRequested);
    if (ninja.empty() && !vs.empty())
    {
        const std::filesystem::path bundled =
            vs / "Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja/ninja.exe";
        if (std::filesystem::exists(bundled, ec))
            ninja = bundled;
    }

    // 2. MSVC environment from vcvars64.bat → cached batch.
    if (!vs.empty())
    {
        const std::filesystem::path vcvars = vs / "VC/Auxiliary/Build/vcvars64.bat";
        if (std::filesystem::exists(vcvars, ec))
        {
            const std::filesystem::path batch = cacheDir / "msvc_env.bat";
            if (CaptureMsvcEnvToBatch(vcvars, batch, m_CancelRequested))
                envBatch = batch;
        }
    }

    const bool ready = !ninja.empty() && !envBatch.empty();
#else
    // POSIX: the compiler environment is ambient, so ninja alone makes the fast build.
    const bool ready = !ninja.empty();
#endif

    // Read once, when the last probe is done: a cancel set later stopped no probe.
    const bool canceled = m_CancelRequested.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_NinjaExe = ninja;
        m_EnvBatch = envBatch;
    }
    m_NinjaReady.store(ready, std::memory_order_release);
    m_DetectionComplete.store(true, std::memory_order_release); // unblocks WaitUntilReady

    if (ready)
        Logger::Log::Info("[NativeScripting] fast build toolchain ready: ninja={}", ninja.string());
    else if (canceled)
        Logger::Log::Debug("[NativeScripting] fast build toolchain detection canceled at shutdown");
    else
        Logger::Log::Info("[NativeScripting] no Ninja/MSVC env detected — user builds use the default generator");
}

std::filesystem::path MsvcToolchain::NinjaExe() const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    return m_NinjaExe;
}

std::filesystem::path MsvcToolchain::EnvBatch() const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    return m_EnvBatch;
}

std::vector<Platform::EnvironmentEdit> MsvcToolchain::CompilerEnvironment() const
{
    return ReadEnvBatchEdits(EnvBatch());
}

} // namespace NativeScripting
} // namespace GameEngine
