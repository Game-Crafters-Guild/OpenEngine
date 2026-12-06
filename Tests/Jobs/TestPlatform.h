#pragma once

// Cross-platform shims for the pure JobSystem suite. The suite was born on
// Windows; its latency diagnostics (timer-resolution logging, ambient-CPU
// sampling) and spin hint are WinAPI. Windows keeps the original behavior;
// other hosts get honest fallbacks so the assertions — which are all
// platform-neutral — run everywhere.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#define GE_TEST_HAS_WIN_TIMERS 1
#else
#define GE_TEST_HAS_WIN_TIMERS 0
#include <sys/resource.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif
// WinAPI spin hint; a scheduler yield is the closest portable equivalent for
// the test-side busy waits (the pool under test has its own CpuRelax).
#define YieldProcessor() std::this_thread::yield()
#endif

namespace GameEngine::Tests
{
// Death tests: keep an expected abort from raising the Windows error-report
// UI. POSIX aborts are already silent.
inline void DisableAbortDialogs()
{
#if defined(_WIN32)
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
}

// Process-environment write, usable inside death-test bodies (preprocessor
// directives cannot appear inside macro arguments).
inline void SetEnvVar(const char* name, const char* value)
{
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

#if GE_TEST_HAS_WIN_TIMERS
// FILETIME counts 100 ns ticks.
constexpr double kFileTimeTicksPerSecond = 1e7;

inline uint64_t FileTimeTicks(const FILETIME& fileTime)
{
    return (static_cast<uint64_t>(fileTime.dwHighDateTime) << 32) | fileTime.dwLowDateTime;
}
#else
inline double TimeValueSeconds(const timeval& timeValue)
{
    return std::chrono::duration<double>(std::chrono::seconds(timeValue.tv_sec) +
                                         std::chrono::microseconds(timeValue.tv_usec))
        .count();
}
#endif

// Whole-machine CPU times. Windows: GetSystemTimes, whose kernel time
// includes idle time. A failed read and other hosts read zero, which means
// "unmeasured" (ReadMachineBusyCpuSeconds reads them there).
struct AmbientCpuSample
{
    uint64_t Idle = 0;
    uint64_t Kernel = 0;
    uint64_t User = 0;
};

inline AmbientCpuSample SampleSystemCpu()
{
    AmbientCpuSample s;
#if GE_TEST_HAS_WIN_TIMERS
    FILETIME idle{}, kernel{}, user{};
    if (!GetSystemTimes(&idle, &kernel, &user))
    {
        return s;
    }
    s.Idle = FileTimeTicks(idle);
    s.Kernel = FileTimeTicks(kernel);
    s.User = FileTimeTicks(user);
#endif
    return s;
}

// Busy percent of the whole machine between two samples:
// (kernel - idle + user) / (kernel + user). Zero when nothing was measured.
inline double AmbientBusyPercent(const AmbientCpuSample& a, const AmbientCpuSample& b)
{
    const double idle = static_cast<double>(b.Idle - a.Idle);
    const double kernel = static_cast<double>(b.Kernel - a.Kernel);
    const double user = static_cast<double>(b.User - a.User);
    const double total = kernel + user;
    return total > 0.0 ? 100.0 * (total - idle) / total : 0.0;
}

// The window of the Windows machine-load sample.
constexpr auto kMachineLoadWindow = std::chrono::milliseconds(100);

// The machine's hardware threads, at least 1 (not the affinity count: the machine counter sums every processor).
inline uint32_t HardwareThreads()
{
    return std::max(1u, std::thread::hardware_concurrency());
}

// Machine load as a share of the hardware threads: 1 means one busy thread per
// hardware thread. macOS and Linux: the 1-minute load average, which can pass 1
// and lags by up to a minute. Windows: the busy share over kMachineLoadWindow.
// A failed read gives 0.
inline double ReadMachineLoad()
{
#if GE_TEST_HAS_WIN_TIMERS
    const AmbientCpuSample before = SampleSystemCpu();
    std::this_thread::sleep_for(kMachineLoadWindow);
    return AmbientBusyPercent(before, SampleSystemCpu()) / 100.0;
#else
    double average = 0.0;
    if (getloadavg(&average, 1) != 1)
    {
        return 0.0;
    }
    return average / static_cast<double>(HardwareThreads());
#endif
}

// This process's CPU time, user and system, in seconds; empty when it cannot be read.
inline std::optional<double> ReadProcessCpuSeconds()
{
#if GE_TEST_HAS_WIN_TIMERS
    FILETIME creation{}, exitTime{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &creation, &exitTime, &kernel, &user))
    {
        return std::nullopt;
    }
    return static_cast<double>(FileTimeTicks(kernel) + FileTimeTicks(user)) / kFileTimeTicksPerSecond;
#else
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) != 0)
    {
        return std::nullopt;
    }
    return TimeValueSeconds(usage.ru_utime) + TimeValueSeconds(usage.ru_stime);
#endif
}

// The busy CPU time of the whole machine, summed over its hardware threads, in seconds; empty when it cannot be
// read. The counters move in scheduler ticks: 10 ms on macOS and Linux, about 15.6 ms on Windows.
inline std::optional<double> ReadMachineBusyCpuSeconds()
{
#if GE_TEST_HAS_WIN_TIMERS
    const AmbientCpuSample sample = SampleSystemCpu();
    if (sample.Kernel == 0 && sample.User == 0)
    {
        return std::nullopt;
    }
    // Kernel time includes idle time.
    return static_cast<double>(sample.Kernel - sample.Idle + sample.User) / kFileTimeTicksPerSecond;
#elif defined(__APPLE__)
    // host_processor_info, not host_statistics: host_statistics gives a cached value when it is called often.
    natural_t processors = 0;
    processor_info_array_t info = nullptr;
    mach_msg_type_number_t infoCount = 0;
    const mach_port_t host = mach_host_self();
    const kern_return_t result = host_processor_info(host, PROCESSOR_CPU_LOAD_INFO, &processors, &info, &infoCount);
    mach_port_deallocate(mach_task_self(), host);
    if (result != KERN_SUCCESS)
    {
        return std::nullopt;
    }
    const auto* load = reinterpret_cast<const processor_cpu_load_info_data_t*>(info);
    double ticks = 0.0;
    for (natural_t processor = 0; processor < processors; ++processor)
    {
        ticks += static_cast<double>(load[processor].cpu_ticks[CPU_STATE_USER]) +
                 static_cast<double>(load[processor].cpu_ticks[CPU_STATE_SYSTEM]) +
                 static_cast<double>(load[processor].cpu_ticks[CPU_STATE_NICE]);
    }
    vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(info), infoCount * sizeof(integer_t));
    return ticks / static_cast<double>(sysconf(_SC_CLK_TCK));
#elif defined(__linux__)
    // The first line of /proc/stat: user nice system idle iowait irq softirq steal, in USER_HZ ticks; guest time is
    // inside user.
    std::FILE* stat = std::fopen("/proc/stat", "r");
    if (stat == nullptr)
    {
        return std::nullopt;
    }
    unsigned long long user = 0, nice = 0, system = 0, idle = 0, iowait = 0, irq = 0, softirq = 0, steal = 0;
    const int fields = std::fscanf(stat, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &user, &nice, &system, &idle,
                                   &iowait, &irq, &softirq, &steal);
    std::fclose(stat);
    if (fields != 8)
    {
        return std::nullopt;
    }
    return static_cast<double>(user + nice + system + irq + softirq + steal) /
           static_cast<double>(sysconf(_SC_CLK_TCK));
#else
    return std::nullopt;
#endif
}

// The two cumulative CPU times that a run's load is read from, in seconds, and the steady clock's time.
struct CpuTimeSample
{
    // Empty when the machine counter or this process's CPU time cannot be read: no load is measured from the sample.
    std::optional<double> MachineBusySeconds;
    double ProcessSeconds = 0.0;
    // The midpoint of the clock reads before and after the two CPU times.
    std::chrono::steady_clock::time_point WallTime;
    // The time between those two clock reads: the CPU times were read within half of it of WallTime.
    std::chrono::steady_clock::duration ReadGap{};
};

// A sample whose clock reads are further apart than this is taken again: its thread waited for a core between them.
// One sample's gap of 1 ms moves a window of 1 s by at most 0.001 of the load.
constexpr auto kLongestCpuTimeReadGap = std::chrono::milliseconds(1);
// The samples taken at most; the last one is kept, whatever its gap.
constexpr int kCpuTimeSampleAttempts = 4;

inline CpuTimeSample SampleCpuTimes()
{
    CpuTimeSample sample;
    for (int attempt = 0; attempt < kCpuTimeSampleAttempts; ++attempt)
    {
        const std::chrono::steady_clock::time_point before = std::chrono::steady_clock::now();
        const std::optional<double> machineBusySeconds = ReadMachineBusyCpuSeconds();
        const std::optional<double> processSeconds = ReadProcessCpuSeconds();
        const std::chrono::steady_clock::time_point after = std::chrono::steady_clock::now();
        sample = {.MachineBusySeconds = processSeconds.has_value() ? machineBusySeconds : std::nullopt,
                  .ProcessSeconds = processSeconds.value_or(0.0),
                  .WallTime = before + (after - before) / 2,
                  .ReadGap = after - before};
        if (sample.ReadGap <= kLongestCpuTimeReadGap)
        {
            break;
        }
    }
    return sample;
}
} // namespace GameEngine::Tests
