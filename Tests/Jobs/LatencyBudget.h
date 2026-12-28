#pragma once

#include "LoadWindowSampler.h"
#include "TestPlatform.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <thread>

namespace GameEngine::Tests
{
// An instrumented build runs the same work several times slower, so it asserts no latency budget.
// A sanitizer build defines GE_ENABLE_ASAN or GE_ENABLE_TSAN (the ENABLE_ASAN and ENABLE_TSAN options).
#if (defined(GE_ENABLE_ASAN) && GE_ENABLE_ASAN) || (defined(GE_ENABLE_TSAN) && GE_ENABLE_TSAN)
constexpr bool kInstrumentedBuild = true;
#else
constexpr bool kInstrumentedBuild = false;
#endif

// The loads that change a latency budget (ReadMachineLoad, JudgeLatencyBudget). Above kWidenAboveLoad under half
// the hardware threads are free, so a woken worker can wait for a core. Above kSkipAboveLoad a latency measures the
// scheduler, not the pool; the Windows busy share stops at 1, so the line is under 1.
constexpr double kWidenAboveLoad = 0.5;
constexpr double kSkipAboveLoad = 0.9;
// A widened budget allows two runnable threads on each hardware thread.
constexpr double kWidenedBudgetFactor = 2.0;

// A stress sample above this line fails on a quiet machine; the load verdict scales it.
constexpr double kStressLatencyLineUs = 100000.0;

enum class LatencyBudgetVerdict
{
    Strict,
    Widen,
    Skip,
};

// What a latency budget test does with its budget at the highest of its loads. Move-only: the budget owns the sampler
// thread of its run, so a test passes it by reference.
struct LatencyBudget
{
    LatencyBudgetVerdict Verdict = LatencyBudgetVerdict::Strict;
    // The machine load read before the run.
    double LoadBeforeRun = 0.0;
    // True in an instrumented build: the verdict is Skip at any load.
    bool IsInstrumented = false;
    // The CPU times at the start of the run, read just after LoadBeforeRun.
    CpuTimeSample Start;
    // Set by JudgeLatencyBudget: the other processes' load over the run, in the unit of LoadBeforeRun.
    double OtherProcessesLoad = 0.0;
    bool IsOtherProcessesLoadMeasured = false;
    // Set by JudgeLatencyBudget: the wall time from Start to the judge, with the wait after a short run.
    double RunSeconds = 0.0;
    // Set by JudgeLatencyBudget: the other processes' highest load over one window of the run, the second of the run
    // where that window starts, and the windows measured.
    std::optional<double> HighestWindowLoad;
    double HighestWindowAtSecond = 0.0;
    uint32_t MeasuredWindowCount = 0;
    // Set by JudgeLatencyBudget: the widest ReadGap of the samples that the loads over the run are read from.
    std::chrono::steady_clock::duration WidestReadGap{};
    // Set by ReadLatencyBudget: reads the windows of the run until the budget is destroyed.
    std::unique_ptr<LoadWindowSampler> Sampler;

    // The budget to assert: the quiet budget, times kWidenedBudgetFactor unless the verdict is Strict.
    double Scale(double quietBudget) const
    {
        return Verdict == LatencyBudgetVerdict::Strict ? quietBudget : quietBudget * kWidenedBudgetFactor;
    }

    // Names the loads, the highest window and its second, the thresholds, the verdict and the load that decided it,
    // for a record or a failure message.
    std::string Describe() const
    {
        const char* verdict = IsInstrumented                              ? "instrumented build: budget not asserted"
                              : Verdict == LatencyBudgetVerdict::Strict ? "strict budget"
                              : Verdict == LatencyBudgetVerdict::Widen  ? "budget widened"
                                                                        : "budget not asserted";
        const double runLoad = IsOtherProcessesLoadMeasured ? OtherProcessesLoad : 0.0;
        const double windowLoad = HighestWindowLoad.value_or(0.0);
        const char* decider = "load before the run";
        double decidingValue = LoadBeforeRun;
        if (std::max(runLoad, windowLoad) > LoadBeforeRun)
        {
            const bool windowDecides = windowLoad > runLoad;
            decider = windowDecides ? "other processes' highest window" : "other processes' mean";
            decidingValue = windowDecides ? windowLoad : runLoad;
        }
        char decidingLoadText[96] = "";
        if (!IsInstrumented)
        {
            std::snprintf(decidingLoadText, sizeof(decidingLoadText), " at the %s %.2f", decider, decidingValue);
        }
        char windowsText[96] = "";
        if (HighestWindowLoad.has_value())
        {
            if (MeasuredWindowCount > 1)
            {
                std::snprintf(windowsText, sizeof(windowsText), ", %u windows of %g s, the highest %.2f from %.1f s",
                              static_cast<unsigned>(MeasuredWindowCount),
                              std::chrono::duration<double>(kLoadWindow).count(), *HighestWindowLoad,
                              HighestWindowAtSecond);
            }
            else
            {
                std::snprintf(windowsText, sizeof(windowsText), ", the run is one window");
            }
        }
        char others[224];
        if (IsOtherProcessesLoadMeasured)
        {
            std::snprintf(others, sizeof(others),
                          "other processes' mean over the run %.2f (%.1f s)%s, the widest read gap %.3f ms",
                          OtherProcessesLoad, RunSeconds, windowsText,
                          std::chrono::duration<double, std::milli>(WidestReadGap).count());
        }
        else if (RunSeconds < kShortestMeasuredSeconds)
        {
            std::snprintf(others, sizeof(others),
                          "other processes' mean over the run not measured (run %.3f s, under %.2f s)", RunSeconds,
                          kShortestMeasuredSeconds);
        }
        else
        {
            std::snprintf(others, sizeof(others),
                          "other processes' mean over the run not measured (machine counter not read, gone back or "
                          "not moved)");
        }
        char text[512];
        std::snprintf(text, sizeof(text),
                      "machine load per hardware thread before the run %.2f, %s (widen x%.0f above %.2f, skip above "
                      "%.2f): %s%s",
                      LoadBeforeRun, others, kWidenedBudgetFactor, kWidenAboveLoad, kSkipAboveLoad, verdict,
                      decidingLoadText);
        return text;
    }
};

// Skip in an instrumented build. Else Strict up to kWidenAboveLoad, Widen up to kSkipAboveLoad, Skip above it.
inline LatencyBudget DecideLatencyBudget(double load, bool instrumented)
{
    if (instrumented)
    {
        return {LatencyBudgetVerdict::Skip, load, true};
    }
    if (load > kSkipAboveLoad)
    {
        return {LatencyBudgetVerdict::Skip, load};
    }
    if (load > kWidenAboveLoad)
    {
        return {LatencyBudgetVerdict::Widen, load};
    }
    return {LatencyBudgetVerdict::Strict, load};
}

// Reads the machine load and decides, then reads the CPU times that start the run and starts the sampler of its
// windows. Call it before the test submits work to its pool.
inline LatencyBudget ReadLatencyBudget()
{
    LatencyBudget budget = DecideLatencyBudget(ReadMachineLoad(), kInstrumentedBuild);
    budget.Start = SampleCpuTimes();
    budget.Sampler = std::make_unique<LoadWindowSampler>(budget.Start, kLoadWindow);
    return budget;
}

// The verdict at the highest of the load before the run, the other processes' load over the whole run and their
// highest window. The judge closes the last window at atAssert. A run under kShortestMeasuredSeconds, or a machine
// counter not read, gone back or not moved, keeps the load before the run.
inline LatencyBudget JudgeLatencyBudget(const LatencyBudget& atStart, LoadWindows windows,
                                        const CpuTimeSample& atAssert, uint32_t hardwareThreads)
{
    const CpuTimeSample& start = atStart.Start;
    const std::optional<double> runLoad = OtherProcessesLoadBetween(start, atAssert, hardwareThreads);
    CloseLastLoadWindow(windows, atAssert, hardwareThreads);
    const double decidingLoad =
        std::max({atStart.LoadBeforeRun, runLoad.value_or(0.0), windows.HighestLoad.value_or(0.0)});
    LatencyBudget judged = DecideLatencyBudget(decidingLoad, atStart.IsInstrumented);
    judged.LoadBeforeRun = atStart.LoadBeforeRun;
    judged.Start = start;
    judged.OtherProcessesLoad = runLoad.value_or(0.0);
    judged.IsOtherProcessesLoadMeasured = runLoad.has_value();
    judged.RunSeconds = std::chrono::duration<double>(atAssert.WallTime - start.WallTime).count();
    judged.HighestWindowLoad = windows.HighestLoad;
    if (windows.HighestLoad.has_value())
    {
        judged.HighestWindowAtSecond =
            std::chrono::duration<double>(windows.HighestWindowStart - start.WallTime).count();
    }
    judged.MeasuredWindowCount = windows.MeasuredWindowCount;
    judged.WidestReadGap = std::max({start.ReadGap, windows.WidestReadGap, atAssert.ReadGap});
    return judged;
}

// JudgeLatencyBudget at this moment: call it where the run ends. A budget without a sampler judges one window. After a
// run under kShortestMeasuredSeconds it waits until that time, so the load during the run also decides.
inline LatencyBudget JudgeLatencyBudgetNow(const LatencyBudget& atStart)
{
    constexpr std::chrono::duration<double> kShortestMeasured(kShortestMeasuredSeconds);
    std::this_thread::sleep_until(atStart.Start.WallTime +
                                  std::chrono::duration_cast<std::chrono::steady_clock::duration>(kShortestMeasured));
    // The windows are read before the sample that closes the last one.
    const LoadWindows windows = atStart.Sampler ? atStart.Sampler->Read() : LoadWindows{.OpenStart = atStart.Start};
    return JudgeLatencyBudget(atStart, windows, SampleCpuTimes(), HardwareThreads());
}

// The latency half of a test that also checks correctness: value <= the scaled budget, judged at this call
// (JudgeLatencyBudgetNow). It prints the value with the verdict and records them as a test property; a Skip
// verdict asserts nothing.
inline void ExpectWithinBudget(double value, double quietBudget, const LatencyBudget& atStart, const char* what)
{
    const LatencyBudget judged = JudgeLatencyBudgetNow(atStart);
    const bool asserted = judged.Verdict != LatencyBudgetVerdict::Skip;
    char valueText[96];
    if (asserted)
    {
        std::snprintf(valueText, sizeof(valueText), "%.1f against %.1f: ", value, judged.Scale(quietBudget));
    }
    else
    {
        std::snprintf(valueText, sizeof(valueText), "%.1f not asserted: ", value);
    }
    const std::string record = valueText + judged.Describe();
    std::printf("[%s] %s\n", what, record.c_str());
    ::testing::Test::RecordProperty(what, record);
    if (asserted)
    {
        EXPECT_LE(value, judged.Scale(quietBudget)) << what << ": " << record;
    }
}
} // namespace GameEngine::Tests
