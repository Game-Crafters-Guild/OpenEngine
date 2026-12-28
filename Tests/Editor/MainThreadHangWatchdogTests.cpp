// The hang watchdog's reports: the teardown clock, main.cpp keeping the watchdog alive across
// Application::Shutdown, the job system's occupancy in a frame stall's report, and the stack
// capture, which must not wait on a lock that the watched thread holds.

#include <gtest/gtest.h>

#include "Diagnostics/MainThreadHangWatchdog.h"
#include "Engine/Build/CancellableShellProcess.h"
#include "JobSystem/JobChannel.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Backtrace.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Platform/Shell.h"
#include "Types/PathUtils.h"

#include "../HangGuard.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace
{

using GameEngine::Editor::MainThreadHangWatchdog;

void SetEnvVar(const char* name, const char* value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

// Stop() has to run even when an assertion returns early. A live watchdog
// thread outlives its test, and Start() is a no-op while one is already
// running — so the next test silently inherits this one's thresholds and
// receives its stall reports, failing for a reason that is not its own.
struct ScopedWatchdog
{
    explicit ScopedWatchdog(const JobSystem::WorkStealingThreadPool* jobSystem = nullptr)
    {
        MainThreadHangWatchdog::Start(jobSystem);
    }
    ~ScopedWatchdog() { MainThreadHangWatchdog::Stop(); }
    ScopedWatchdog(const ScopedWatchdog&) = delete;
    ScopedWatchdog& operator=(const ScopedWatchdog&) = delete;
};

// Collects every line the watchdog logs. The sink outlives the test (the
// logger owns it); the callback is unregistered so nothing dangles.
class WatchdogLogCapture
{
  public:
    WatchdogLogCapture()
    {
        // Without this the logger's effective level is Off and nothing the
        // watchdog reports would reach any sink.
        Logger::Log::Initialize({Logger::LogLevel::Debug, false});
        auto sink = std::make_unique<Logger::CallbackSink>();
        m_Sink = sink.get();
        Logger::Log::AddSink(std::move(sink));
        m_CallbackId = m_Sink->RegisterCallback(
            [this](const Logger::LogMessage& message)
            {
                if (message.Message.find("[HangWatchdog]") == std::string::npos)
                    return;
                std::lock_guard<std::mutex> lock(m_Mutex);
                m_Lines.push_back(message.Message);
                m_Arrived.notify_all();
            });
    }

    ~WatchdogLogCapture() { m_Sink->UnregisterCallback(m_CallbackId); }

    std::vector<std::string> Lines() const
    {
        Logger::Log::Flush();
        std::lock_guard<std::mutex> lock(m_Mutex);
        return m_Lines;
    }

    // Waits until a collected line holds `text`, at most `bound`. It does not flush the logger, so a
    // thread that holds a lock the logger's thread can need may call it.
    bool WaitForLine(std::string_view text, std::chrono::milliseconds bound) const
    {
        std::unique_lock<std::mutex> lock(m_Mutex);
        return m_Arrived.wait_for(lock, bound, [this, text] { return HasLine(text); });
    }

  private:
    bool HasLine(std::string_view text) const
    {
        return std::any_of(m_Lines.begin(), m_Lines.end(),
                           [text](const std::string& line) { return line.find(text) != std::string::npos; });
    }

    Logger::CallbackSink* m_Sink = nullptr;
    std::uint64_t m_CallbackId = 0;
    mutable std::mutex m_Mutex;
    mutable std::condition_variable m_Arrived;
    std::vector<std::string> m_Lines;
};

// Starts a watchdog, crosses its shutdown threshold of 20 ms and stops it. False when this thread was late and the
// first poll at 200 ms could come before Stop(): the watchdog then rightly reports a stall.
bool StopBeforeTheFirstPoll()
{
    const auto start = std::chrono::steady_clock::now();
    ScopedWatchdog watchdog;
    MainThreadHangWatchdog::NotifyAlive();
    MainThreadHangWatchdog::BeginShutdownWatch();
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    MainThreadHangWatchdog::Stop();
    return std::chrono::steady_clock::now() - start < std::chrono::milliseconds(200);
}

std::string ReadEditorMainCpp()
{
    const std::filesystem::path path =
        std::filesystem::path(GE_EDITOR_SOURCE_DIR) / "Source" / "main.cpp";
    std::ifstream file(path);
    EXPECT_TRUE(file.is_open()) << "cannot read " << path.string();
    std::ostringstream buffer;
    buffer << file.rdbuf();
    return buffer.str();
}

// A latch the test opens; jobs park on it until then. Declare it before the
// pool: a job can still be inside Wait() after the gate opens, and only the
// pool's destructor joins that job's thread.
class Gate
{
  public:
    void Open()
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_Open = true;
        m_Changed.notify_all();
    }
    void Wait()
    {
        std::unique_lock<std::mutex> lock(m_Mutex);
        m_Changed.wait(lock, [this] { return m_Open; });
    }

  private:
    std::mutex m_Mutex;
    std::condition_variable m_Changed;
    bool m_Open = false;
};

// Opens the gate on every exit path, so a failed assertion never leaves a
// parked job holding a thread the pool's destructor joins.
struct GateOpener
{
    Gate& Target;
    ~GateOpener() { Target.Open(); }
};

// The first line that holds `text`, or an empty string.
std::string FindLine(const std::vector<std::string>& lines, std::string_view text)
{
    for (const std::string& line : lines)
        if (line.find(text) != std::string::npos)
            return line;
    return {};
}

// The text that only the stall line of a report holds. The stack line holds "unresponsive" too.
constexpr std::string_view kStallLineText = "main thread unresponsive for";

// The stall report, wherever it sits among banner lines.
std::string FindStallLine(const std::vector<std::string>& lines)
{
    return FindLine(lines, kStallLineText);
}

#ifdef _WIN32

// The line that holds the stack of the first stall report.
std::string FindStackLine(const std::vector<std::string>& lines)
{
    return FindLine(lines, "main-thread stack");
}

// A stall of this length holds its lock for several polls of the watchdog past the report threshold.
constexpr std::chrono::milliseconds kLockedStall{2000};
// A watchdog that does not report, or does not resume the watched thread, in this time is stuck.
constexpr std::chrono::seconds kStuckBound{20};
// The watchdog's thread needs the heap and the loader to start. A test that takes one of them waits
// this long first, so the thread is in its loop when the stall starts.
constexpr std::chrono::milliseconds kWatchdogStartSettle{500};
// More stack than the watchdog copies: kStackCopyBytes in MainThreadHangWatchdog.cpp.
constexpr size_t kDeeperThanTheStackCopy = 512 * 1024;
// More frames than a report keeps: kMaxStackFrames in MainThreadHangWatchdog.cpp.
constexpr int kMoreFramesThanAReportKeeps = 60;
// The line a report ends with when it has more frames than it keeps, and when the stack is deeper
// than the copy. Each bound has its own line.
constexpr std::string_view kFrameBoundLine = "a report keeps the innermost 48 frames";
constexpr std::string_view kCopyBoundLine = "KiB that a capture copies";
// The loader test's body runs in a child process. The body ends its own process when it is not over
// after kLoaderBodyBound, and the test stops a child that is still alive after kLoaderChildWait.
constexpr std::chrono::seconds kLoaderBodyBound{45};
constexpr std::chrono::seconds kLoaderChildWait{60};
constexpr UINT kLoaderBodyBoundExitCode = 86;

void SetCaptureTestThresholds()
{
    SetEnvVar("GE_HANG_WATCHDOG", "1");
    SetEnvVar("GE_HANG_WATCHDOG_MS", "300");
    SetEnvVar("GE_HANG_WATCHDOG_SHUTDOWN_MS", "");
}

// A capture that does not resume the watched thread would hang the test. This resumes the thread
// after kStuckBound, so the test fails instead. Its thread makes system calls only: the watched
// thread can own the heap lock, and an allocation would wait on that lock.
class SuspendedThreadRescue
{
  public:
    // Call on the watched thread, before it takes the lock it stalls under.
    SuspendedThreadRescue()
    {
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &m_Watched, 0, FALSE,
                        DUPLICATE_SAME_ACCESS);
        m_Started = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        m_StallEnded = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        m_Thread = std::thread(&SuspendedThreadRescue::Run, this);
        WaitForSingleObject(m_Started, INFINITE);
    }

    ~SuspendedThreadRescue()
    {
        EndStall();
        CloseHandle(m_StallEnded);
        CloseHandle(m_Started);
        CloseHandle(m_Watched);
    }

    SuspendedThreadRescue(const SuspendedThreadRescue&) = delete;
    SuspendedThreadRescue& operator=(const SuspendedThreadRescue&) = delete;

    // The watched thread calls this when its stall is over. Returns true when the bound passed first.
    bool EndStall()
    {
        SetEvent(m_StallEnded);
        if (m_Thread.joinable())
            m_Thread.join();
        return m_BoundPassed;
    }

    // The suspend count the watched thread had when the bound passed: 1 when a capture left it suspended.
    DWORD SuspendCountAtBound() const { return m_SuspendCountAtBound; }

  private:
    void Run()
    {
        SetEvent(m_Started);
        const auto boundMs = static_cast<DWORD>(std::chrono::milliseconds(kStuckBound).count());
        if (WaitForSingleObject(m_StallEnded, boundMs) != WAIT_TIMEOUT)
            return;
        m_BoundPassed = true;
        m_SuspendCountAtBound = ResumeThread(m_Watched);
    }

    HANDLE m_Watched = nullptr;
    HANDLE m_Started = nullptr;
    HANDLE m_StallEnded = nullptr;
    // Written by the rescue thread, read after the join.
    bool m_BoundPassed = false;
    DWORD m_SuspendCountAtBound = 0;
    std::thread m_Thread;
};

// Ends this process when the object is still alive `bound` after its construction. The loader test's
// body holds one, so its child process ends within that bound even when the parent died. Its thread
// makes system calls only.
class ProcessEndBound
{
  public:
    explicit ProcessEndBound(std::chrono::milliseconds bound)
        : m_BoundMs(static_cast<DWORD>(bound.count()))
    {
        m_Released = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        m_Thread = std::thread(&ProcessEndBound::Run, this);
    }

    ~ProcessEndBound()
    {
        SetEvent(m_Released);
        m_Thread.join();
        CloseHandle(m_Released);
    }

    ProcessEndBound(const ProcessEndBound&) = delete;
    ProcessEndBound& operator=(const ProcessEndBound&) = delete;

  private:
    void Run()
    {
        if (WaitForSingleObject(m_Released, m_BoundMs) == WAIT_TIMEOUT)
            TerminateProcess(GetCurrentProcess(), kLoaderBodyBoundExitCode);
    }

    DWORD m_BoundMs = 0;
    HANDLE m_Released = nullptr;
    std::thread m_Thread;
};

std::string DescribeStuckStall(const SuspendedThreadRescue& rescue)
{
    return "the watched thread did not end its stall in " + std::to_string(kStuckBound.count()) +
           " s and was resumed by the test; its suspend count was " + std::to_string(rescue.SuspendCountAtBound()) +
           " (1: a capture left it suspended)";
}

// The functions below stay in the stack of the thread that a capture test watches. Each has its own
// code, so the linker keeps each at its own address.
__declspec(noinline) void StallWhileThisThreadOwnsTheHeapLock()
{
    const HANDLE heap = GetProcessHeap();
    HeapLock(heap);
    std::this_thread::sleep_for(kLockedStall);
    HeapUnlock(heap);
}

__declspec(noinline) int WalkProbeInner(const WatchdogLogCapture& capture)
{
    return capture.WaitForLine(kStallLineText, kStuckBound) ? 1 : 0;
}

__declspec(noinline) int WalkProbeMiddle(const WatchdogLogCapture& capture)
{
    return 2 + WalkProbeInner(capture);
}

__declspec(noinline) int WalkProbeOuter(const WatchdogLogCapture& capture)
{
    return 4 + WalkProbeMiddle(capture);
}

__declspec(noinline) int WalkProbeDeepOuter(const WatchdogLogCapture& capture)
{
    volatile char deepFrame[kDeeperThanTheStackCopy];
    deepFrame[0] = 8;
    deepFrame[kDeeperThanTheStackCopy - 1] = 8;
    return deepFrame[0] + WalkProbeMiddle(capture);
}

// One frame for each level. Each level reads its own local after the call returns, so the compiler
// cannot turn the recursion into a loop.
__declspec(noinline) int WalkProbeRecursion(const WatchdogLogCapture& capture, int depth)
{
    volatile int reported = depth == 0 ? WalkProbeInner(capture) : WalkProbeRecursion(capture, depth - 1);
    return reported;
}

__declspec(noinline) int WalkProbeDeepRecursion(const WatchdogLogCapture& capture)
{
    volatile char deepFrame[kDeeperThanTheStackCopy];
    deepFrame[0] = 8;
    deepFrame[kDeeperThanTheStackCopy - 1] = 8;
    return deepFrame[0] + WalkProbeRecursion(capture, kMoreFramesThanAReportKeeps);
}

// The loader's notice of a library load, from ntdll's LdrRegisterDllNotification. It comes on the
// loading thread before the loader links the library: that thread is the loader's load owner, and a
// load on another thread waits for it.
constexpr ULONG kLoaderNoticeLoaded = 1;
using LoaderNotice = void(CALLBACK*)(ULONG reason, const void* data, void* context);
using RegisterLoaderNotice = LONG(NTAPI*)(ULONG flags, LoaderNotice notice, void* context, void** cookie);
using UnregisterLoaderNotice = LONG(NTAPI*)(void* cookie);

struct LoaderStall
{
    const WatchdogLogCapture* Capture = nullptr;
    DWORD WatchedThreadId = 0;
    // The watched thread got the notice.
    bool Entered = false;
    // The stall report came while the watched thread was inside the loader.
    bool ReportedInside = false;
};

void CALLBACK StallInsideTheLoader(ULONG reason, const void*, void* context)
{
    LoaderStall& stall = *static_cast<LoaderStall*>(context);
    if (reason != kLoaderNoticeLoaded || GetCurrentThreadId() != stall.WatchedThreadId || stall.Entered)
        return;
    stall.Entered = true;
    stall.ReportedInside = stall.Capture->WaitForLine(kStallLineText, kStuckBound);
}

// A library with no work of its own, staged beside this executable.
std::filesystem::path LoaderProbePath()
{
    return GameEngine::Platform::GetExecutablePath().parent_path() / "HangWatchdogLoaderProbe.dll";
}

#endif // _WIN32

} // namespace

// The teardown clock: no heartbeat arrives after BeginShutdownWatch, so the
// whole shutdown is one stall and only the shutdown threshold decides when it
// is reported. Before it is called, the frame threshold governs — a long
// pre-shutdown stall under that threshold must stay silent.
TEST(MainThreadHangWatchdogTest, ShutdownWatchReportsAStalledTeardown)
{
    SetEnvVar("GE_HANG_WATCHDOG", "1");
    SetEnvVar("GE_HANG_WATCHDOG_MS", "100000");
    SetEnvVar("GE_HANG_WATCHDOG_SHUTDOWN_MS", "400");

    WatchdogLogCapture capture;
    ScopedWatchdog watchdog;
    MainThreadHangWatchdog::NotifyAlive();

    std::this_thread::sleep_for(std::chrono::milliseconds(900));
    const std::vector<std::string> beforeShutdown = capture.Lines();
    EXPECT_TRUE(beforeShutdown.empty())
        << "reported below the frame threshold: " << beforeShutdown.front();

    MainThreadHangWatchdog::BeginShutdownWatch();
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    MainThreadHangWatchdog::Stop();

    const std::vector<std::string> lines = capture.Lines();
    ASSERT_FALSE(lines.empty()) << "teardown stall went unreported";
    EXPECT_NE(lines.front().find(kStallLineText), std::string::npos) << lines.front();
    EXPECT_NE(lines.front().find("phase: shutdown"), std::string::npos) << lines.front();
}

// The other side of the shutdown clock: a healthy shutdown is silent. Teardown is
// seconds of heartbeat-free work, so the frame threshold would report every
// quit as a hang — BeginShutdownWatch has to move off it, not just relabel the
// phase.
TEST(MainThreadHangWatchdogTest, HealthyTeardownIsSilentUnderTheDefaultThreshold)
{
    SetEnvVar("GE_HANG_WATCHDOG", "1");
    SetEnvVar("GE_HANG_WATCHDOG_MS", "300");
    SetEnvVar("GE_HANG_WATCHDOG_SHUTDOWN_MS", "");

    WatchdogLogCapture capture;
    ScopedWatchdog watchdog;
    MainThreadHangWatchdog::NotifyAlive();
    MainThreadHangWatchdog::BeginShutdownWatch();

    std::this_thread::sleep_for(std::chrono::milliseconds(900));
    MainThreadHangWatchdog::Stop();

    const std::vector<std::string> lines = capture.Lines();
    EXPECT_TRUE(lines.empty()) << "healthy teardown reported as a hang: " << lines.front();
}

// Once Stop() begins, teardown has finished and the main thread is only joining
// the watchdog. A threshold crossed inside the current poll window must not
// fire a stall report after Stop() is called.
TEST(MainThreadHangWatchdogTest, StopDuringOverdueShutdownDoesNotReportAStall)
{
    SetEnvVar("GE_HANG_WATCHDOG", "1");
    SetEnvVar("GE_HANG_WATCHDOG_MS", "100000");
    SetEnvVar("GE_HANG_WATCHDOG_SHUTDOWN_MS", "20");

    WatchdogLogCapture capture;
    size_t linesBefore = 0;
    ASSERT_TRUE(GameEngine::Tests::HoldsBeforeHangGuard(
        [&capture, &linesBefore]
        {
            linesBefore = capture.Lines().size();
            return StopBeforeTheFirstPoll();
        }))
        << "no round ended before the first poll; the watchdog logged " << capture.Lines().size() << " lines";

    const std::vector<std::string> lines = capture.Lines();
    EXPECT_EQ(lines.size(), linesBefore) << "watchdog reported a stall after Stop(): " << lines[linesBefore];
}

// Stop() wakes the poll wait at once: the fastest of 8 Start/Stop cycles
// finishes well inside one 200 ms poll interval, and a second Stop() returns.
TEST(MainThreadHangWatchdogTest, RepeatedStartStopCyclesWakePromptly)
{
    SetEnvVar("GE_HANG_WATCHDOG", "1");
    SetEnvVar("GE_HANG_WATCHDOG_MS", "100000");
    SetEnvVar("GE_HANG_WATCHDOG_SHUTDOWN_MS", "100000");

    constexpr int kCycles = 8;
    std::chrono::milliseconds fastestCycle = std::chrono::milliseconds::max();
    for (int cycle = 0; cycle < kCycles; ++cycle)
    {
        const auto cycleStart = std::chrono::steady_clock::now();
        ScopedWatchdog watchdog;
        MainThreadHangWatchdog::NotifyAlive();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        MainThreadHangWatchdog::Stop();
        const auto cycleElapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - cycleStart);
        fastestCycle = std::min(fastestCycle, cycleElapsed);
    }
    MainThreadHangWatchdog::Stop();
    const int minCycleMs = static_cast<int>(fastestCycle.count());
    RecordProperty("fastest_cycle_ms", minCycleMs);

    EXPECT_LT(minCycleMs, 150)
        << "Stop() waited on the poll interval across all " << kCycles
        << " cycles (fastest " << minCycleMs << " ms)";
}

// The watchdog only covers teardown if main tears down before stopping it.
// Leaving Shutdown to ~EditorApplication (which runs after EditorMainImpl
// returns) puts the entire shutdown outside the window, which is how a
// shutdown wedge came to be reported by nothing at all — just a log that
// stops mid-line.
TEST(MainThreadHangWatchdogTest, EditorMainShutsDownBeforeStoppingTheWatchdog)
{
    const std::string source = ReadEditorMainCpp();

    const size_t shutdown = source.find("app.Shutdown()");
    const size_t stop = source.find("MainThreadHangWatchdog::Stop()");
    ASSERT_NE(shutdown, std::string::npos)
        << "main.cpp no longer shuts the application down explicitly";
    ASSERT_NE(stop, std::string::npos) << "main.cpp no longer stops the watchdog";
    EXPECT_LT(shutdown, stop) << "teardown runs outside the watchdog window";

    EXPECT_NE(source.find("MainThreadHangWatchdog::BeginShutdownWatch()"), std::string::npos)
        << "teardown is watched on the frame threshold, not the shutdown one";
}

// A frame stall's report names what every thread of the job system runs: a
// Background job parked on one worker and a channel job parked on a blocking
// thread show with how long they have run, the other worker as idle. Read
// lock-free from the pool while the main thread is stalled.
TEST(MainThreadHangWatchdogTest, StallReportNamesWhatEachJobSystemThreadRuns)
{
    SetEnvVar("GE_HANG_WATCHDOG", "1");
    SetEnvVar("GE_HANG_WATCHDOG_MS", "300");
    SetEnvVar("GE_HANG_WATCHDOG_SHUTDOWN_MS", "");

    Gate gate;
    JobSystem::WorkStealingThreadPool pool(2);
    JobSystem::JobChannel channel(pool, {.Name = "Watchdog test builds", .MaxRunning = 1});
    GateOpener opener{gate};
    std::atomic<int> parked{0};
    pool.EnqueueWork(
        [&]
        {
            parked.fetch_add(1);
            gate.Wait();
        },
        JobSystem::JobPriority::Background);
    channel.Enqueue(
        [&]
        {
            parked.fetch_add(1);
            gate.Wait();
        });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (parked.load() < 2 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    ASSERT_EQ(parked.load(), 2);

    WatchdogLogCapture capture;
    {
        ScopedWatchdog watchdog(&pool);
        MainThreadHangWatchdog::NotifyAlive();
        std::this_thread::sleep_for(std::chrono::milliseconds(900));
    }

    const std::string stall = FindStallLine(capture.Lines());
    ASSERT_FALSE(stall.empty()) << "the stall went unreported";
    EXPECT_NE(stall.find("job system threads:"), std::string::npos) << stall;
    EXPECT_NE(stall.find(": Background for "), std::string::npos) << stall;
    EXPECT_NE(stall.find("Job Blocking #0: Watchdog test builds for "), std::string::npos) << stall;
    EXPECT_NE(stall.find(": idle"), std::string::npos) << stall;
    gate.Open();
}

// Teardown destroys the job system, so a teardown report must not read it:
// BeginShutdownWatch detaches the pool and the report carries no occupancy.
TEST(MainThreadHangWatchdogTest, TeardownReportLeavesTheJobSystemOut)
{
    SetEnvVar("GE_HANG_WATCHDOG", "1");
    SetEnvVar("GE_HANG_WATCHDOG_MS", "100000");
    SetEnvVar("GE_HANG_WATCHDOG_SHUTDOWN_MS", "400");

    JobSystem::WorkStealingThreadPool pool(1);
    WatchdogLogCapture capture;
    {
        ScopedWatchdog watchdog(&pool);
        MainThreadHangWatchdog::NotifyAlive();
        MainThreadHangWatchdog::BeginShutdownWatch();
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    }

    const std::string stall = FindStallLine(capture.Lines());
    ASSERT_FALSE(stall.empty()) << "teardown stall went unreported";
    EXPECT_EQ(stall.find("job system threads:"), std::string::npos)
        << "a teardown report read the job system: " << stall;
}

// The stack capture exists on Windows only: MainThreadHangWatchdog.cpp.
#ifdef _WIN32

// A teardown stall is reported with the main thread's stack, as a frame stall is.
TEST(MainThreadHangWatchdogTest, TeardownStallReportCarriesTheStack)
{
    SetEnvVar("GE_HANG_WATCHDOG", "1");
    SetEnvVar("GE_HANG_WATCHDOG_MS", "100000");
    SetEnvVar("GE_HANG_WATCHDOG_SHUTDOWN_MS", "400");

    WatchdogLogCapture capture;
    {
        ScopedWatchdog watchdog;
        MainThreadHangWatchdog::NotifyAlive();
        MainThreadHangWatchdog::BeginShutdownWatch();
        EXPECT_TRUE(capture.WaitForLine("phase: shutdown", kStuckBound)) << "teardown stall went unreported";
    }

    const std::string stack = FindStackLine(capture.Lines());
    EXPECT_NE(stack.find("TestBody"), std::string::npos) << "the teardown report has no stack: " << stack;
}

// The capture walks a copy of the stack after the thread runs again. The copy must give the frames
// that the thread had: the innermost first, out to the test body.
TEST(MainThreadHangWatchdogTest, CaptureNamesTheCallChainOfTheStalledThread)
{
    SetCaptureTestThresholds();

    WatchdogLogCapture capture;
    {
        ScopedWatchdog watchdog;
        MainThreadHangWatchdog::NotifyAlive();
        EXPECT_EQ(WalkProbeOuter(capture), 7) << "the stall went unreported";
    }

    const std::string stack = FindStackLine(capture.Lines());
    const size_t inner = stack.find("WalkProbeInner");
    const size_t middle = stack.find("WalkProbeMiddle");
    const size_t outer = stack.find("WalkProbeOuter");
    const size_t body = stack.find("TestBody");
    ASSERT_NE(inner, std::string::npos) << stack;
    ASSERT_NE(middle, std::string::npos) << stack;
    ASSERT_NE(outer, std::string::npos) << stack;
    ASSERT_NE(body, std::string::npos) << stack;
    EXPECT_LT(inner, middle) << stack;
    EXPECT_LT(middle, outer) << stack;
    EXPECT_LT(outer, body) << stack;
    EXPECT_EQ(stack.find("outer frames cut"), std::string::npos) << stack;
}

// The copy has a size bound. A stack deeper than the bound keeps its inner frames, loses the outer
// ones, and the report says so.
TEST(MainThreadHangWatchdogTest, CaptureOfAStackDeeperThanTheCopyKeepsTheInnerFrames)
{
    SetCaptureTestThresholds();

    WatchdogLogCapture capture;
    {
        ScopedWatchdog watchdog;
        MainThreadHangWatchdog::NotifyAlive();
        EXPECT_EQ(WalkProbeDeepOuter(capture), 11) << "the stall went unreported";
    }

    const std::string stack = FindStackLine(capture.Lines());
    const size_t inner = stack.find("WalkProbeInner");
    const size_t middle = stack.find("WalkProbeMiddle");
    ASSERT_NE(inner, std::string::npos) << stack;
    ASSERT_NE(middle, std::string::npos) << stack;
    EXPECT_LT(inner, middle) << stack;
    EXPECT_EQ(stack.find("TestBody"), std::string::npos) << "a frame from above the copy: " << stack;
    EXPECT_NE(stack.find(kCopyBoundLine), std::string::npos) << "the report does not say that the copy cut it: " << stack;
    EXPECT_EQ(stack.find(kFrameBoundLine), std::string::npos) << stack;
}

// A report keeps a bounded count of frames. A stack with more frames keeps its inner frames, and the
// report says that the frame bound cut it. The copy holds the whole stack, so its line is absent.
TEST(MainThreadHangWatchdogTest, CaptureOfMoreFramesThanAReportKeepsSaysSo)
{
    SetCaptureTestThresholds();

    WatchdogLogCapture capture;
    {
        ScopedWatchdog watchdog;
        MainThreadHangWatchdog::NotifyAlive();
        EXPECT_EQ(WalkProbeRecursion(capture, kMoreFramesThanAReportKeeps), 1) << "the stall went unreported";
    }

    const std::string stack = FindStackLine(capture.Lines());
    EXPECT_NE(stack.find("WalkProbeInner"), std::string::npos) << stack;
    EXPECT_NE(stack.find("WalkProbeRecursion"), std::string::npos) << stack;
    EXPECT_EQ(stack.find("TestBody"), std::string::npos) << "a frame from beyond the frame bound: " << stack;
    EXPECT_NE(stack.find(kFrameBoundLine), std::string::npos) << "the report does not say that the frame bound cut it: " << stack;
    EXPECT_EQ(stack.find(kCopyBoundLine), std::string::npos) << stack;
}

// A stack that has more frames than a report keeps and is deeper than the copy gets both lines.
TEST(MainThreadHangWatchdogTest, CaptureCutByBothBoundsSaysBoth)
{
    SetCaptureTestThresholds();

    WatchdogLogCapture capture;
    {
        ScopedWatchdog watchdog;
        MainThreadHangWatchdog::NotifyAlive();
        EXPECT_EQ(WalkProbeDeepRecursion(capture), 9) << "the stall went unreported";
    }

    const std::string stack = FindStackLine(capture.Lines());
    EXPECT_NE(stack.find("WalkProbeInner"), std::string::npos) << stack;
    EXPECT_NE(stack.find(kFrameBoundLine), std::string::npos) << "the report does not say that the frame bound cut it: " << stack;
    EXPECT_NE(stack.find(kCopyBoundLine), std::string::npos) << "the report does not say that the copy cut it: " << stack;
}

// The watched thread owns the process heap's lock for its whole stall, and every allocation of the
// watchdog waits for that lock. The capture must show the thread where it holds the lock, and must
// not leave it suspended.
TEST(MainThreadHangWatchdogTest, CaptureShowsAThreadThatOwnsTheHeapLock)
{
    SetCaptureTestThresholds();

    WatchdogLogCapture capture;
    SuspendedThreadRescue rescue;
    bool stuck = false;
    {
        ScopedWatchdog watchdog;
        std::this_thread::sleep_for(kWatchdogStartSettle);
        MainThreadHangWatchdog::NotifyAlive();
        StallWhileThisThreadOwnsTheHeapLock();
        stuck = rescue.EndStall();
    }

    EXPECT_FALSE(stuck) << DescribeStuckStall(rescue);
    const std::string stack = FindStackLine(capture.Lines());
    EXPECT_NE(stack.find("StallWhileThisThreadOwnsTheHeapLock"), std::string::npos)
        << "the capture does not show the thread while it owned the heap lock: " << stack;
}

// The body of StallInsideTheLoaderIsReportedWhileItLasts, which runs it in a child process. The stall
// must be reported while it lasts, with the stack after it, and the capture must not leave the
// thread suspended.
TEST(MainThreadHangWatchdogTest, DISABLED_StallInsideTheLoaderInANewProcess)
{
    ProcessEndBound processEndBound(kLoaderBodyBound);
    SetCaptureTestThresholds();

    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto registerNotice =
        reinterpret_cast<RegisterLoaderNotice>(reinterpret_cast<void*>(GetProcAddress(ntdll, "LdrRegisterDllNotification")));
    const auto unregisterNotice =
        reinterpret_cast<UnregisterLoaderNotice>(reinterpret_cast<void*>(GetProcAddress(ntdll, "LdrUnregisterDllNotification")));
    ASSERT_NE(registerNotice, nullptr);
    ASSERT_NE(unregisterNotice, nullptr);

    WatchdogLogCapture capture;
    LoaderStall stall{.Capture = &capture, .WatchedThreadId = GetCurrentThreadId()};
    void* cookie = nullptr;
    ASSERT_EQ(registerNotice(0, StallInsideTheLoader, &stall, &cookie), 0);

    const std::filesystem::path probePath = LoaderProbePath();
    SuspendedThreadRescue rescue;
    HMODULE probe = nullptr;
    bool stuck = false;
    {
        ScopedWatchdog watchdog;
        std::this_thread::sleep_for(kWatchdogStartSettle);
        MainThreadHangWatchdog::NotifyAlive();
        probe = LoadLibraryW(probePath.c_str());
        stuck = rescue.EndStall();
    }
    unregisterNotice(cookie);
    ASSERT_NE(probe, nullptr) << "cannot load " << probePath.string();
    FreeLibrary(probe);

    ASSERT_TRUE(stall.Entered) << "the loader gave no notice of the load on the watched thread";
    EXPECT_FALSE(stuck) << DescribeStuckStall(rescue);
    EXPECT_TRUE(stall.ReportedInside) << "no stall report while the watched thread was inside the loader";
    const std::string stack = FindStackLine(capture.Lines());
    EXPECT_NE(stack.find("StallInsideTheLoader"), std::string::npos)
        << "the capture does not show the thread inside the loader: " << stack;
}

// The watched thread stalls inside LoadLibraryW as the loader's load owner, the state in which a
// library load on another thread waits for it. DbgHelp loads a library only at its first walk through
// a module, so the body runs in a new process, where no capture ran before it.
TEST(MainThreadHangWatchdogTest, StallInsideTheLoaderIsReportedWhileItLasts)
{
    const GameEngine::ShellProcessResult child = GameEngine::RunProcessCaptured(
        GameEngine::PathToUtf8(GameEngine::Platform::GetExecutablePath()),
        {"--gtest_filter=MainThreadHangWatchdogTest.DISABLED_StallInsideTheLoaderInANewProcess",
         "--gtest_also_run_disabled_tests"},
        kLoaderChildWait);

    const bool passed = !child.cancelled && child.exitCode == 0 &&
                        child.output.find("[  PASSED  ] 1 test") != std::string::npos;
    EXPECT_TRUE(passed) << "the body failed in its child process (exit code " << child.exitCode
                        << (child.cancelled ? ", stopped at the bound of the wait" : "") << "); its output:\n"
                        << child.output;
}

// An Error log's backtrace holds Logger::DbgHelpMutex() on the thread that logs. A thread that
// stalls while it holds that mutex must be reported while the stall lasts, with the stack after it.
TEST(MainThreadHangWatchdogTest, StallUnderTheDbgHelpMutexIsReportedWhileItLasts)
{
    SetCaptureTestThresholds();

    WatchdogLogCapture capture;
    SuspendedThreadRescue rescue;
    bool reportedWhileHeld = false;
    bool stuck = false;
    {
        ScopedWatchdog watchdog;
        MainThreadHangWatchdog::NotifyAlive();
        {
            std::lock_guard<std::mutex> dbghelpLock(Logger::DbgHelpMutex());
            reportedWhileHeld = capture.WaitForLine(kStallLineText, kStuckBound);
        }
        stuck = rescue.EndStall();
    }

    EXPECT_FALSE(stuck) << DescribeStuckStall(rescue);
    EXPECT_TRUE(reportedWhileHeld) << "no stall report while the watched thread held the DbgHelp mutex";
    const std::string stack = FindStackLine(capture.Lines());
    EXPECT_NE(stack.find("TestBody"), std::string::npos) << "the report has no stack: " << stack;
}

#endif // _WIN32
