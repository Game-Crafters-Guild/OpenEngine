#include "Diagnostics/MainThreadHangWatchdog.h"

#include "JobSystem/JobSystemStatistics.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Backtrace.h"
#include "Logger/Logger.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <DbgHelp.h>
#pragma comment(lib, "dbghelp.lib")
#endif

namespace GameEngine::Editor
{
namespace
{

using Clock = std::chrono::steady_clock;

constexpr int kPollIntervalMs = 200;
constexpr int kRestallLogIntervalMs = 5000;
constexpr int kDefaultThresholdMs = 2000;
// Teardown has no heartbeat to pace it, so the whole shutdown is one stall as
// far as the watchdog is concerned: the threshold has to clear a healthy
// shutdown end to end, not a frame.
constexpr int kDefaultShutdownThresholdMs = 10000;

std::atomic<long long> g_LastBeatNs{0}; // 0 = not armed yet
std::atomic<const char*> g_Phase{nullptr};
std::atomic<bool> g_Running{false};
// Read by the loop every poll so BeginShutdownWatch can widen it in flight.
std::atomic<int> g_ThresholdMs{kDefaultThresholdMs};
std::atomic<int> g_ShutdownThresholdMs{kDefaultShutdownThresholdMs};
// Guards g_Running transitions and wakes WatchdogLoop on Stop(). Never held
// while logging, capturing a stack, or holding g_JobSystemMutex.
std::mutex g_StopMutex;
std::condition_variable g_StopCv;
std::thread g_Thread;

const char* const kShutdownPhase = "shutdown";

// The job system whose occupancy a stall report carries, and the snapshot
// buffer sized for it at Start, so a report never allocates to read the pool.
// The loop holds the mutex across the read; BeginShutdownWatch and Stop take
// it to detach, so the pool is never read after either returns.
std::mutex g_JobSystemMutex;
const JobSystem::WorkStealingThreadPool* g_JobSystem = nullptr; // guarded by g_JobSystemMutex
// Sized by Start under g_JobSystemMutex before the loop thread exists, and
// afterwards filled and read only by the loop thread, which formats the
// entries after releasing the mutex.
std::vector<JobSystem::JobSystemStatistics::Occupancy> g_Occupancy;

void DetachJobSystem()
{
    std::lock_guard<std::mutex> lock(g_JobSystemMutex);
    g_JobSystem = nullptr;
}

// One line per pool thread, named as the thread is ("Job Worker #3"), with
// what it runs and, for Background and channel jobs, for how long. Empty when
// no job system is attached. A job that started after nowNs was read reports
// 0.0s, never a negative time.
std::string DescribeJobSystem(long long nowNs)
{
    size_t count = 0;
    {
        std::lock_guard<std::mutex> lock(g_JobSystemMutex);
        if (g_JobSystem == nullptr)
            return {};
        count = g_JobSystem->SnapshotOccupancy(g_Occupancy);
    }
    // The entries are plain values once read; formatting them allocates,
    // which is fine here because the main thread is not suspended.
    std::string out = "\n  job system threads:";
    for (size_t i = 0; i < count; ++i)
    {
        const JobSystem::JobSystemStatistics::Occupancy& thread = g_Occupancy[i];
        const bool worker = thread.Kind == JobSystem::JobSystemStatistics::ThreadKind::Worker;
        out += "\n    ";
        out += worker ? "Job Worker #" : "Job Blocking #";
        out += std::to_string(thread.Index);
        out += ": ";
        if (thread.Running == nullptr)
        {
            out += "idle";
            continue;
        }
        out += thread.Running;
        if (thread.SinceNs != 0)
        {
            char seconds[48];
            const long long elapsedNs = std::max(0LL, nowNs - static_cast<long long>(thread.SinceNs));
            std::snprintf(seconds, sizeof(seconds), " for %.1fs", static_cast<double>(elapsedNs) / 1e9);
            out += seconds;
        }
    }
    return out;
}

// Env overrides share one shape: a positive integer, anything else ignored.
int ThresholdFromEnv(const char* name, int fallback)
{
    if (const char* env = std::getenv(name); env && env[0] != '\0')
    {
        const int v = std::atoi(env);
        if (v > 0)
            return v;
    }
    return fallback;
}

#ifdef _WIN32
// A report keeps at most this many frames, innermost first. A stack with more frames loses its outer
// frames from the report.
constexpr int kMaxStackFrames = 48;
// A capture copies at most this much of the main thread's stack, from the stack pointer up. A deeper
// stack loses its outer frames from the report.
constexpr size_t kStackCopyBytes = 256 * 1024;

HANDLE g_MainThread = nullptr; // duplicated handle, closed on Stop()

// The main thread's stack is [g_MainStackLow, g_MainStackHigh). Start() reads the bounds on the main thread.
ULONG_PTR g_MainStackLow = 0;
ULONG_PTR g_MainStackHigh = 0;

// The copy that one capture makes: g_StackCopySize bytes of the main thread's stack, which were at
// g_StackCopyAddress. Start() sizes the buffer; after that only the loop thread uses the three.
std::vector<std::byte> g_StackCopy;
DWORD64 g_StackCopyAddress = 0;
SIZE_T g_StackCopySize = 0;

#if defined(_M_X64)
constexpr DWORD kMachine = IMAGE_FILE_MACHINE_AMD64;
DWORD64 ProgramCounterOf(const CONTEXT& context) { return context.Rip; }
DWORD64 FramePointerOf(const CONTEXT& context) { return context.Rbp; }
DWORD64 StackPointerOf(const CONTEXT& context) { return context.Rsp; }
void StripReturnAddressSignature(STACKFRAME64&, CONTEXT&) {}
#elif defined(_M_ARM64)
constexpr DWORD kMachine = IMAGE_FILE_MACHINE_ARM64;
DWORD64 ProgramCounterOf(const CONTEXT& context) { return context.Pc; }
DWORD64 FramePointerOf(const CONTEXT& context) { return context.Fp; }
DWORD64 StackPointerOf(const CONTEXT& context) { return context.Sp; }

// A user-mode address on Windows arm64 has 47 bits. System libraries sign their return addresses:
// the pointer authentication code is in the bits above, and StackWalk64 does not remove it.
constexpr DWORD64 kUserAddressMask = (DWORD64{1} << 47) - 1;
void StripReturnAddressSignature(STACKFRAME64& frame, CONTEXT& context)
{
    frame.AddrPC.Offset &= kUserAddressMask;
    context.Pc &= kUserAddressMask;
    context.Lr &= kUserAddressMask;
}
#else
#error Unsupported architecture for MainThreadHangWatchdog stack capture
#endif

// Suspends the main thread, reads its registers, copies its stack from the stack pointer up into
// g_StackCopy and resumes it. The suspended thread can hold any lock, so between SuspendThread and
// ResumeThread only system calls run: no DbgHelp, no allocation, no loader call, no log line.
bool SnapshotMainThread(CONTEXT& context)
{
    std::byte* const copy = g_StackCopy.data();
    const SIZE_T copyCapacity = g_StackCopy.size();
    const HANDLE process = GetCurrentProcess();
    g_StackCopySize = 0;

    if (SuspendThread(g_MainThread) == static_cast<DWORD>(-1))
        return false;

    context.ContextFlags = CONTEXT_FULL;
    if (GetThreadContext(g_MainThread, &context))
    {
        const DWORD64 stackPointer = StackPointerOf(context);
        if (stackPointer >= g_MainStackLow && stackPointer < g_MainStackHigh)
        {
            const SIZE_T inUse = static_cast<SIZE_T>(g_MainStackHigh - stackPointer);
            ReadProcessMemory(process, reinterpret_cast<LPCVOID>(stackPointer), copy, std::min(inUse, copyCapacity),
                              &g_StackCopySize);
            g_StackCopyAddress = stackPointer;
        }
    }

    ResumeThread(g_MainThread);
    return g_StackCopySize > 0;
}

// StackWalk64's memory reader for the walk of the copy. It serves the main thread's stack from the
// copy and refuses the rest of that stack, which the running thread changes. All other memory (code,
// unwind data) it reads as it is.
BOOL CALLBACK ReadFromStackCopy(HANDLE process, DWORD64 address, PVOID buffer, DWORD size, LPDWORD bytesRead)
{
    *bytesRead = 0;
    if (address >= g_StackCopyAddress && address - g_StackCopyAddress <= g_StackCopySize &&
        size <= g_StackCopySize - (address - g_StackCopyAddress))
    {
        std::memcpy(buffer, g_StackCopy.data() + (address - g_StackCopyAddress), size);
        *bytesRead = size;
        return TRUE;
    }
    if (address < g_MainStackHigh && address + size > g_MainStackLow)
        return FALSE;

    SIZE_T read = 0;
    const BOOL ok = ReadProcessMemory(process, reinterpret_cast<LPCVOID>(address), buffer, size, &read);
    *bytesRead = static_cast<DWORD>(read);
    return ok;
}

// Walks the copied stack from the copied registers: return addresses, innermost first. The caller
// holds Logger::DbgHelpMutex().
int WalkStackCopy(CONTEXT& context, void** frames, int maxFrames)
{
    STACKFRAME64 frame{};
    frame.AddrPC.Mode = AddrModeFlat;
    frame.AddrFrame.Mode = AddrModeFlat;
    frame.AddrStack.Mode = AddrModeFlat;
    frame.AddrPC.Offset = ProgramCounterOf(context);
    frame.AddrFrame.Offset = FramePointerOf(context);
    frame.AddrStack.Offset = StackPointerOf(context);

    const HANDLE process = GetCurrentProcess();
    int count = 0;
    while (count < maxFrames)
    {
        if (!StackWalk64(kMachine, process, g_MainThread, &frame, &context, ReadFromStackCopy,
                         SymFunctionTableAccess64, SymGetModuleBase64, nullptr))
            break;
        StripReturnAddressSignature(frame, context);
        if (frame.AddrPC.Offset == 0)
            break;
        frames[count++] = reinterpret_cast<void*>(frame.AddrPC.Offset);
    }
    return count;
}

std::string SymbolizeFrames(void** frames, int count)
{
    const HANDLE process = GetCurrentProcess();
    std::string out;
    alignas(SYMBOL_INFO) char symBuf[sizeof(SYMBOL_INFO) + 512];
    for (int i = 0; i < count; ++i)
    {
        auto* sym = reinterpret_cast<SYMBOL_INFO*>(symBuf);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 511;

        out += "\n    ";
        const DWORD64 addr = reinterpret_cast<DWORD64>(frames[i]);
        DWORD64 disp = 0;
        if (SymFromAddr(process, addr, &disp, sym))
        {
            out += sym->Name;
            IMAGEHLP_LINE64 line{};
            line.SizeOfStruct = sizeof(line);
            DWORD lineDisp = 0;
            if (SymGetLineFromAddr64(process, addr, &lineDisp, &line) && line.FileName)
            {
                out += "  [";
                out += line.FileName;
                out += ":";
                out += std::to_string(line.LineNumber);
                out += "]";
            }
        }
        else
        {
            char hex[24];
            std::snprintf(hex, sizeof(hex), "0x%016llx",
                          static_cast<unsigned long long>(addr));
            out += hex;
        }
    }
    return out;
}

// The stack of the snapshot as text, one line per frame; empty when the walk finds no frame. It runs
// after the main thread is resumed: DbgHelp allocates, loads libraries and is behind
// Logger::DbgHelpMutex(), and the main thread can hold the lock of each.
std::string DescribeStackCopy(CONTEXT& context)
{
    // The walk asks for one frame more than a report keeps, so it shows when the stack has more.
    void* frames[kMaxStackFrames + 1];
    std::lock_guard<std::mutex> dbghelpLock(Logger::DbgHelpMutex());
    Logger::LoadDbgHelpModules();
    const int walked = WalkStackCopy(context, frames, kMaxStackFrames + 1);
    if (walked == 0)
        return {};

    std::string stack = SymbolizeFrames(frames, std::min(walked, kMaxStackFrames));
    if (walked > kMaxStackFrames)
    {
        stack += "\n    <outer frames cut: a report keeps the innermost ";
        stack += std::to_string(kMaxStackFrames);
        stack += " frames>";
    }
    if (g_StackCopyAddress + g_StackCopySize < g_MainStackHigh)
    {
        stack += "\n    <outer frames cut: the stack is deeper than the ";
        stack += std::to_string(kStackCopyBytes / 1024);
        stack += " KiB that a capture copies>";
    }
    return stack;
}
#endif // _WIN32

long long NowNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               Clock::now().time_since_epoch())
        .count();
}

void WatchdogLoop()
{
    bool inStall = false;
    long long stallStartNs = 0;
    long long lastReportNs = 0;
    const char* stallPhase = nullptr;

    while (g_Running.load(std::memory_order_acquire))
    {
        {
            std::unique_lock<std::mutex> lock(g_StopMutex);
            if (g_StopCv.wait_for(lock, std::chrono::milliseconds(kPollIntervalMs),
                                  [] { return !g_Running.load(std::memory_order_acquire); }))
                break;
        }

        const long long beat = g_LastBeatNs.load(std::memory_order_relaxed);
        if (beat == 0)
            continue; // not armed until the first main-loop heartbeat

        const long long now = NowNs();
        const long long silentMs = (now - beat) / 1'000'000;

        if (silentMs < g_ThresholdMs.load(std::memory_order_relaxed))
        {
            if (inStall)
            {
                const double totalS =
                    static_cast<double>(now - stallStartNs) / 1e9;
                Logger::Log::Warning(
                    "[HangWatchdog] main thread recovered after {:.1f}s "
                    "(phase at stall: {})",
                    totalS, stallPhase ? stallPhase : "unknown");
                inStall = false;
            }
            continue;
        }

        if (!inStall)
        {
            inStall = true;
            stallStartNs = beat;
            lastReportNs = 0;
            stallPhase = g_Phase.load(std::memory_order_relaxed);
        }

        if (lastReportNs != 0 &&
            (now - lastReportNs) / 1'000'000 < kRestallLogIntervalMs)
            continue;
        lastReportNs = now;

        const char* phase = g_Phase.load(std::memory_order_relaxed);
        const double stalledS = static_cast<double>(silentMs) / 1000.0;
        if (!g_Running.load(std::memory_order_acquire))
            break;
#ifdef _WIN32
        CONTEXT context{};
        const bool haveSnapshot = SnapshotMainThread(context);
        if (!g_Running.load(std::memory_order_acquire))
            break;
#endif
        // The stall line goes out before DbgHelp runs. DbgHelp can wait on the loader or on its mutex
        // while the main thread holds them, and the log must have the stall by then.
        Logger::Log::Warning(
            "[HangWatchdog] main thread unresponsive for {:.1f}s (phase: {}){}",
            stalledS, phase ? phase : "unknown", DescribeJobSystem(now));
#ifdef _WIN32
        const std::string stack = haveSnapshot ? DescribeStackCopy(context) : std::string();
        Logger::Log::Warning(
            "[HangWatchdog] main-thread stack after {:.1f}s unresponsive:{}",
            stalledS, stack.empty() ? "\n    <no frames captured>" : stack.c_str());
#endif
    }

    // No SymCleanup: the DbgHelp session is shared with the logger's backtrace
    // path (Backtrace.cpp LoadDbgHelpModules), which must stay live after the
    // watchdog stops.
}

} // namespace

void MainThreadHangWatchdog::Start(const JobSystem::WorkStealingThreadPool* jobSystem)
{
    if (g_Running.load(std::memory_order_acquire))
        return;

    if (const char* env = std::getenv("GE_HANG_WATCHDOG");
        env && env[0] == '0' && env[1] == '\0')
        return;

    const int thresholdMs = ThresholdFromEnv("GE_HANG_WATCHDOG_MS", kDefaultThresholdMs);
    g_ShutdownThresholdMs.store(
        ThresholdFromEnv("GE_HANG_WATCHDOG_SHUTDOWN_MS", kDefaultShutdownThresholdMs),
        std::memory_order_relaxed);

#ifdef _WIN32
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
                         GetCurrentProcess(), &g_MainThread, 0, FALSE,
                         DUPLICATE_SAME_ACCESS))
    {
        Logger::Log::Warning(
            "[HangWatchdog] DuplicateHandle failed ({}); watchdog disabled",
            GetLastError());
        return;
    }
    GetCurrentThreadStackLimits(&g_MainStackLow, &g_MainStackHigh);
    g_StackCopy.resize(kStackCopyBytes);
#endif

    {
        std::lock_guard<std::mutex> lock(g_JobSystemMutex);
        g_JobSystem = jobSystem;
        // Every compute worker plus the most blocking threads any pool has.
        g_Occupancy.resize(jobSystem ? jobSystem->GetWorkerCount() + JobSystem::kMaxBlockingThreadBudget : 0);
    }

    g_LastBeatNs.store(0, std::memory_order_relaxed);
    g_Phase.store(nullptr, std::memory_order_relaxed);
    g_ThresholdMs.store(thresholdMs, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_StopMutex);
        g_Running.store(true, std::memory_order_release);
    }
    // A thread of its own, not a job: the watchdog reports what the job system's threads run, so it
    // must not depend on that pool. As a job, it could not run while the pool stalls.
    g_Thread = std::thread(WatchdogLoop);
}

void MainThreadHangWatchdog::BeginShutdownWatch()
{
    if (!g_Running.load(std::memory_order_acquire))
        return;

    // Teardown destroys the job system; detach before it can.
    DetachJobSystem();

    // Restart the clock: the stall being timed is the shutdown, not whatever
    // held the last frame (a modal dialog, say) before the loop exited.
    NotifyAlive();
    g_Phase.store(kShutdownPhase, std::memory_order_relaxed);
    g_ThresholdMs.store(g_ShutdownThresholdMs.load(std::memory_order_relaxed),
                        std::memory_order_relaxed);
}

void MainThreadHangWatchdog::Stop()
{
    {
        std::lock_guard<std::mutex> lock(g_StopMutex);
        if (!g_Running.exchange(false, std::memory_order_acq_rel))
            return;
    }
    g_StopCv.notify_all();
    if (g_Thread.joinable())
        g_Thread.join();
    DetachJobSystem();
#ifdef _WIN32
    if (g_MainThread)
    {
        CloseHandle(g_MainThread);
        g_MainThread = nullptr;
    }
#endif
}

void MainThreadHangWatchdog::NotifyAlive()
{
    g_LastBeatNs.store(NowNs(), std::memory_order_relaxed);
}

HangWatchdogPhase::HangWatchdogPhase(const char* phase)
    : m_Previous(g_Phase.exchange(phase, std::memory_order_relaxed))
{
}

HangWatchdogPhase::~HangWatchdogPhase()
{
    g_Phase.store(m_Previous, std::memory_order_relaxed);
}

} // namespace GameEngine::Editor
