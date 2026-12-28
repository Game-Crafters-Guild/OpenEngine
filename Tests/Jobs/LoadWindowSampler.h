#pragma once

#include "TestPlatform.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>

namespace GameEngine::Tests
{
// An interval shorter than this is not measured: the judge waits for this time after a short run, a tail joins the
// window before it. The machine counters move in ticks of 10 to 15.6 ms on each hardware thread.
constexpr double kShortestMeasuredSeconds = 0.25;
// The length of a window of the other processes' load; one compile step of a build keeps a core busy for longer. A
// window is off by under one counter tick on each hardware thread plus its two samples' ReadGap, over its length, so on
// a full machine it can read a little over 1. On Windows a window can read further over 1, for a cause not known.
constexpr auto kLoadWindow = std::chrono::seconds(1);

// The other processes' load from one sample to a later one, in the unit of ReadMachineLoad:
// (machine busy CPU time - this process's CPU time) / (wall time x hardware threads). Empty for an interval under
// kShortestMeasuredSeconds, or for a machine counter not read, gone back or not moved.
inline std::optional<double> OtherProcessesLoadBetween(const CpuTimeSample& from, const CpuTimeSample& to,
                                                       uint32_t hardwareThreads)
{
    const double seconds = std::chrono::duration<double>(to.WallTime - from.WallTime).count();
    if (!from.MachineBusySeconds.has_value() || !to.MachineBusySeconds.has_value() ||
        seconds < kShortestMeasuredSeconds)
    {
        return std::nullopt;
    }
    const double machineBusySeconds = *to.MachineBusySeconds - *from.MachineBusySeconds;
    // No machine is idle on every hardware thread for kShortestMeasuredSeconds.
    if (machineBusySeconds <= 0.0)
    {
        return std::nullopt;
    }
    const double ownSeconds = to.ProcessSeconds - from.ProcessSeconds;
    return std::max(0.0, (machineBusySeconds - ownSeconds) /
                             (seconds * static_cast<double>(std::max(1u, hardwareThreads))));
}

// The other processes' load over the windows of a run: the highest window, where it starts and how many were measured.
struct LoadWindows
{
    // The CPU times where the open window starts.
    CpuTimeSample OpenStart;
    // The CPU times where the last closed window starts; empty before the first window closes.
    std::optional<CpuTimeSample> LastClosedStart;
    // The highest load over one measured window; empty before one window is measured.
    std::optional<double> HighestLoad;
    // The wall time where the highest window starts.
    std::chrono::steady_clock::time_point HighestWindowStart;
    uint32_t MeasuredWindowCount = 0;
    // The widest ReadGap of the samples that closed a window.
    std::chrono::steady_clock::duration WidestReadGap{};
};

// Closes the open window at end, keeps its load when it is the highest so far, and opens the next window at end.
inline void CloseLoadWindow(LoadWindows& windows, const CpuTimeSample& end, uint32_t hardwareThreads)
{
    const std::optional<double> load = OtherProcessesLoadBetween(windows.OpenStart, end, hardwareThreads);
    if (load.has_value())
    {
        ++windows.MeasuredWindowCount;
        if (!windows.HighestLoad.has_value() || *load > *windows.HighestLoad)
        {
            windows.HighestLoad = load;
            windows.HighestWindowStart = windows.OpenStart.WallTime;
        }
    }
    windows.WidestReadGap = std::max(windows.WidestReadGap, end.ReadGap);
    windows.LastClosedStart = windows.OpenStart;
    windows.OpenStart = end;
}

// Adds one sample of the sampler. It closes the open window only when it is open for windowLength or longer, so an
// early wake changes nothing.
inline void FoldLoadSample(LoadWindows& windows, const CpuTimeSample& sample,
                           std::chrono::steady_clock::duration windowLength, uint32_t hardwareThreads)
{
    if (sample.WallTime - windows.OpenStart.WallTime >= windowLength)
    {
        CloseLoadWindow(windows, sample, hardwareThreads);
    }
}

// Closes the last window of a run at end. A tail shorter than kShortestMeasuredSeconds joins the last closed window:
// the window from that window's start to end is measured and kept only when it reads higher than the highest so far
// (a longer window that reads lower must not lower the highest), and the count stays.
inline void CloseLastLoadWindow(LoadWindows& windows, const CpuTimeSample& end, uint32_t hardwareThreads)
{
    const double tailSeconds = std::chrono::duration<double>(end.WallTime - windows.OpenStart.WallTime).count();
    if (tailSeconds < kShortestMeasuredSeconds && windows.LastClosedStart.has_value())
    {
        const uint32_t measuredWindowCount = windows.MeasuredWindowCount;
        windows.OpenStart = *windows.LastClosedStart;
        CloseLoadWindow(windows, end, hardwareThreads);
        windows.MeasuredWindowCount = measuredWindowCount;
        return;
    }
    CloseLoadWindow(windows, end, hardwareThreads);
}

// Reads the CPU times once a window on a thread of its own and folds them into LoadWindows, from its construction to
// its destruction. A thread, not a job: a job takes a worker of the pool that the test measures. After the thread
// starts, nothing calls operator new, so a sampler can run inside an AllocationCountScope.
class LoadWindowSampler
{
  public:
    LoadWindowSampler(const CpuTimeSample& runStart, std::chrono::steady_clock::duration windowLength)
        : m_WindowLength(windowLength), m_Windows{.OpenStart = runStart}, m_Thread(&LoadWindowSampler::Run, this)
    {
    }

    ~LoadWindowSampler()
    {
        {
            const std::lock_guard lock(m_Mutex);
            m_IsStopRequested = true;
        }
        m_Wake.notify_one();
        m_Thread.join();
    }

    LoadWindowSampler(const LoadWindowSampler&) = delete;
    LoadWindowSampler& operator=(const LoadWindowSampler&) = delete;

    // The windows closed so far.
    LoadWindows Read() const
    {
        const std::lock_guard lock(m_Mutex);
        return m_Windows;
    }

  private:
    void Run()
    {
        const uint32_t hardwareThreads = HardwareThreads();
        std::unique_lock lock(m_Mutex);
        // The predicate also sees a stop set before the first wait.
        while (!m_Wake.wait_for(lock, m_WindowLength, [this] { return m_IsStopRequested; }))
        {
            lock.unlock();
            const CpuTimeSample sample = SampleCpuTimes();
            lock.lock();
            FoldLoadSample(m_Windows, sample, m_WindowLength, hardwareThreads);
        }
    }

    std::chrono::steady_clock::duration m_WindowLength;
    mutable std::mutex m_Mutex;
    std::condition_variable m_Wake;
    bool m_IsStopRequested = false;
    LoadWindows m_Windows;
    // Last: the thread starts after the members it reads.
    std::thread m_Thread;
};
} // namespace GameEngine::Tests
