#pragma once

// MsvcToolchain — detects a fast build toolchain for user-DLL builds and caches the
// captured MSVC environment so warm rebuilds avoid re-running vcvars.
//
// Windows: locates a Ninja executable (PATH → Visual Studio bundled → none) and captures
// the MSVC environment from vcvars64.bat once into a cached .bat, whose variables the build
// and the NativeAOT publish read as environment edits (cl.exe needs INCLUDE/LIB/PATH).
// Other platforms: Ninja-on-PATH only (the compiler environment is ambient), no env batch.
//
// Warmed ASYNCHRONOUSLY at manager init. vcvars is a chain of about 40 process starts: seconds on an idle PC, more
// than a minute on a busy one. A build waits for a search that still runs. When the search ends without a Ninja or an
// MSVC env, builds use the platform default generator (Visual Studio on Windows).

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "JobSystem/TaskHandle.h"
#include "Platform/Process.h" // EnvironmentEdit

namespace JobSystem
{
class JobChannel;
class WorkStealingThreadPool;
}

namespace GameEngine
{
namespace NativeScripting
{

// What a search for the fast-build toolchain found.
struct ToolchainSearchResult
{
    std::filesystem::path NinjaExe;
    std::filesystem::path EnvBatch; // the captured MSVC environment; empty on non-Windows
    std::string Failure;            // why the search has no whole result, without the last period; empty: it has one
};

class MsvcToolchain
{
public:
    // The time that one probe (vswhere, vcvars) gets. Far above the longest run on a busy PC, about 100 s.
    static constexpr std::chrono::minutes kProbeLimit{5};

    MsvcToolchain();
    ~MsvcToolchain();

    // Start detection as a job of the "MSVC detection" channel, which holds no compute worker. Without a
    // job system, POSIX detects on this thread and Windows does not detect. cacheDir holds the env batch
    // (empty: the OS temp dir). Call once at init, and again only after JoinWarm (asserted).
    void WarmAsync(JobSystem::WorkStealingThreadPool* jobSystem, std::filesystem::path cacheDir = {},
                   std::chrono::milliseconds probeLimit = kProbeLimit);

    // True once detection completed AND a usable Ninja (+ MSVC env on Windows) was found.
    bool NinjaReady() const { return m_NinjaReady.load(std::memory_order_acquire); }

    // True when no detection runs: it completed (found or not), or none started. Does not wait.
    bool DetectionFinished() const
    {
        return !m_WarmStarted.load(std::memory_order_acquire) || m_DetectionComplete.load(std::memory_order_acquire);
    }

    // Blocks a build or export thread, never the UI thread, until the detection ends or `isCanceled` returns true.
    // Returns NinjaReady(), and at once when no detection runs. The probe limit ends a detection that hangs.
    bool WaitForDetection(const std::function<bool()>& isCanceled) const;

    // Why a completed detection is not ready, and what the user does about it.
    std::string DescribeWhatIsMissing() const;

    // True when a completed detection has no whole result: a probe reached its limit, or the search threw or could not
    // write. False when it looked everywhere and found nothing.
    bool DetectionFailed() const;

    // Cancel the running detection (the shell of its probe is ended), join it and release the channel;
    // a canceled detection reports NinjaReady() false. Call before this object or its job system is
    // destroyed: Detect() uses `this`, and a channel must not outlive its job system.
    void JoinWarm();

    std::filesystem::path NinjaExe() const;
    std::filesystem::path EnvBatch() const; // empty on non-Windows

    // The edits that give a child process the captured MSVC environment, read from EnvBatch() as the native script
    // build reads them (ReadEnvBatchEdits). Empty on non-Windows and before a capture.
    std::vector<Platform::EnvironmentEdit> CompilerEnvironment() const;

    // Test seam: `search` stands in for the search of each later WarmAsync with a job system, on the detection's
    // thread; its argument is true once JoinWarm cancels. An empty function restores the real search.
    using Search = std::function<ToolchainSearchResult(const std::function<bool()>& isCanceled)>;
    static void SetSearchForTests(Search search);

private:
    // The "MSVC detection" job; on POSIX without a job system, on the caller's thread.
    void Detect(const Search& search);

    mutable std::mutex m_Mutex;
    std::atomic<bool> m_WarmStarted{false};      // a detection job was submitted
    std::atomic<bool> m_DetectionComplete{false}; // Detect() ran to completion (found, not found or canceled)
    std::atomic<bool> m_CancelRequested{false};   // set by JoinWarm; terminates the running probe
    std::atomic<bool> m_NinjaReady{false};
    ToolchainSearchResult m_Found; // guarded by m_Mutex
    std::unique_ptr<JobSystem::JobChannel> m_DetectionChannel; // from WarmAsync until JoinWarm
    JobSystem::TaskHandle m_WarmTask;  // valid while a detection job may be in flight
};

} // namespace NativeScripting
} // namespace GameEngine
