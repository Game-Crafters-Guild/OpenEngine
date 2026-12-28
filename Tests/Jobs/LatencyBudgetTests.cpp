// The load verdict of the latency budget tests, from given loads and CPU times: no real load is needed. Seven tests read
// the CPU times of the machine itself; the four sampler tests run the sampler's thread in real time.

#include "../HangGuard.h"
#include "LatencyBudget.h"

#include "Memory/AllocationCountScope.h"

#include <chrono>
#include <cstdio>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace GameEngine::Tests {

TEST(LatencyBudgetTest, AQuietMachineKeepsTheStrictBudget)
{
    EXPECT_EQ(DecideLatencyBudget(0.0, false).Verdict, LatencyBudgetVerdict::Strict);
    const LatencyBudget atLine = DecideLatencyBudget(kWidenAboveLoad, false);
    EXPECT_EQ(atLine.Verdict, LatencyBudgetVerdict::Strict);
    EXPECT_DOUBLE_EQ(atLine.Scale(30.0), 30.0);
}

TEST(LatencyBudgetTest, ABusyMachineWidensTheBudget)
{
    const LatencyBudget budget = DecideLatencyBudget(0.7, false);
    EXPECT_EQ(budget.Verdict, LatencyBudgetVerdict::Widen);
    EXPECT_DOUBLE_EQ(budget.Scale(30.0), 30.0 * kWidenedBudgetFactor);
    EXPECT_EQ(DecideLatencyBudget(kSkipAboveLoad, false).Verdict, LatencyBudgetVerdict::Widen);
}

TEST(LatencyBudgetTest, ASaturatedMachineSkipsTheBudget)
{
    EXPECT_EQ(DecideLatencyBudget(0.95, false).Verdict, LatencyBudgetVerdict::Skip);
    EXPECT_EQ(DecideLatencyBudget(1.5, false).Verdict, LatencyBudgetVerdict::Skip);
}

TEST(LatencyBudgetTest, TheMessageNamesTheLoadAndTheThresholds)
{
    const std::string text = DecideLatencyBudget(1.25, false).Describe();
    EXPECT_NE(text.find("1.25"), std::string::npos) << text;
    EXPECT_NE(text.find("0.50"), std::string::npos) << text;
    EXPECT_NE(text.find("0.90"), std::string::npos) << text;
    EXPECT_NE(text.find("not asserted"), std::string::npos) << text;
}

TEST(LatencyBudgetTest, AnInstrumentedBuildAssertsNoBudgetAtAnyLoad)
{
    for (const double load : {0.0, 0.7, 1.5})
    {
        const LatencyBudget budget = DecideLatencyBudget(load, true);
        EXPECT_EQ(budget.Verdict, LatencyBudgetVerdict::Skip) << "load " << load;
        EXPECT_TRUE(budget.IsInstrumented) << "load " << load;
        EXPECT_NE(budget.Describe().find("instrumented build: budget not asserted"), std::string::npos)
            << budget.Describe();
    }
    // A value far over the budget only records: the run of an instrumented build stays green.
    ExpectWithinBudget(30000.0, 30.0, DecideLatencyBudget(0.0, true), "instrumented build sample");
}

namespace {

constexpr uint32_t kTableThreads = 16;

std::chrono::steady_clock::duration SteadyDuration(double seconds)
{
    return std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(seconds));
}

// A budget read before a run at the given load, with the CPU times that start the run.
LatencyBudget BudgetBeforeTheRun(double load, bool instrumented)
{
    LatencyBudget budget = DecideLatencyBudget(load, instrumented);
    budget.Start = {.MachineBusySeconds = 1000.0,
                    .ProcessSeconds = 10.0,
                    .WallTime = std::chrono::steady_clock::time_point(SteadyDuration(500.0))};
    return budget;
}

// The CPU times at the end of a run of runSeconds on kTableThreads hardware threads, in which this process used
// ownShare of them and the other processes othersShare.
CpuTimeSample AfterTheRun(const LatencyBudget& budget, double runSeconds, double ownShare, double othersShare)
{
    const double capacity = runSeconds * kTableThreads;
    return {.MachineBusySeconds = *budget.Start.MachineBusySeconds + capacity * (ownShare + othersShare),
            .ProcessSeconds = budget.Start.ProcessSeconds + capacity * ownShare,
            .WallTime = budget.Start.WallTime + SteadyDuration(runSeconds)};
}

LatencyBudget JudgeAfterTheRun(const LatencyBudget& budget, double runSeconds, double ownShare, double othersShare)
{
    return JudgeLatencyBudget(budget, {.OpenStart = budget.Start},
                              AfterTheRun(budget, runSeconds, ownShare, othersShare), kTableThreads);
}

// A run of RunSeconds on kTableThreads hardware threads: this process keeps OwnShare of the threads busy, the other
// processes CalmShare before BusyFromSecond and BusyShare from it.
struct FedRun
{
    double RunSeconds;
    double OwnShare;
    double CalmShare;
    double BusyFromSecond;
    double BusyShare;
};

// The windows that the sampler's fold closed over a run, and the CPU times at its end, where the judge closes the last.
struct FedRunEnd
{
    LoadWindows Windows;
    CpuTimeSample End;
};

// Feeds the run to the sampler's fold, one sample a second.
FedRunEnd FeedTheRun(const LatencyBudget& budget, const FedRun& run)
{
    FedRunEnd fed{.Windows = {.OpenStart = budget.Start}, .End = budget.Start};
    double second = 0.0;
    while (second < run.RunSeconds)
    {
        const double step = std::min(1.0, run.RunSeconds - second);
        const double othersShare = second >= run.BusyFromSecond ? run.BusyShare : run.CalmShare;
        fed.End.MachineBusySeconds = *fed.End.MachineBusySeconds + step * kTableThreads * (run.OwnShare + othersShare);
        fed.End.ProcessSeconds += step * kTableThreads * run.OwnShare;
        fed.End.WallTime += SteadyDuration(step);
        second += step;
        if (second < run.RunSeconds)
        {
            FoldLoadSample(fed.Windows, fed.End, kLoadWindow, kTableThreads);
        }
    }
    return fed;
}

LatencyBudget JudgeTheFedRun(const LatencyBudget& budget, const FedRun& run)
{
    const FedRunEnd fed = FeedTheRun(budget, run);
    return JudgeLatencyBudget(budget, fed.Windows, fed.End, kTableThreads);
}

} // namespace

TEST(LatencyBudgetTest, OtherProcessesBusyDuringTheRunWidenOrSkipTheBudget)
{
    const LatencyBudget quiet = BudgetBeforeTheRun(0.1, false);
    const LatencyBudget widened = JudgeAfterTheRun(quiet, 60.0, 0.06, 0.7);
    EXPECT_TRUE(widened.IsOtherProcessesLoadMeasured);
    EXPECT_NEAR(widened.OtherProcessesLoad, 0.7, 1e-9);
    EXPECT_EQ(widened.Verdict, LatencyBudgetVerdict::Widen);
    EXPECT_DOUBLE_EQ(widened.Scale(900.0), 900.0 * kWidenedBudgetFactor);
    EXPECT_EQ(JudgeAfterTheRun(quiet, 60.0, 0.06, 0.95).Verdict, LatencyBudgetVerdict::Skip);
}

TEST(LatencyBudgetTest, ThisProcessAloneKeepsTheStrictBudget)
{
    // The test's own pool used every hardware thread; the other processes used almost nothing.
    const LatencyBudget judged = JudgeAfterTheRun(BudgetBeforeTheRun(0.1, false), 60.0, 0.97, 0.02);
    EXPECT_TRUE(judged.IsOtherProcessesLoadMeasured);
    EXPECT_NEAR(judged.OtherProcessesLoad, 0.02, 1e-9);
    EXPECT_EQ(judged.Verdict, LatencyBudgetVerdict::Strict) << judged.Describe();
}

TEST(LatencyBudgetTest, TheHigherOfTheTwoLoadsDecides)
{
    EXPECT_EQ(JudgeAfterTheRun(BudgetBeforeTheRun(0.7, false), 60.0, 0.5, 0.1).Verdict, LatencyBudgetVerdict::Widen);
    EXPECT_EQ(JudgeAfterTheRun(BudgetBeforeTheRun(0.95, false), 60.0, 0.5, 0.0).Verdict, LatencyBudgetVerdict::Skip);
}

TEST(LatencyBudgetTest, ARunTooShortToMeasureKeepsTheLoadBeforeItAndSaysSo)
{
    // 20 ms of every hardware thread busy with other processes: two ticks, too few to measure a load.
    const LatencyBudget quiet = JudgeAfterTheRun(BudgetBeforeTheRun(0.1, false), 0.02, 0.0, 1.0);
    EXPECT_FALSE(quiet.IsOtherProcessesLoadMeasured);
    EXPECT_EQ(quiet.Verdict, LatencyBudgetVerdict::Strict);
    EXPECT_NE(quiet.Describe().find("other processes' mean over the run not measured (run 0.020 s, under 0.25 s)"),
              std::string::npos)
        << quiet.Describe();
    EXPECT_EQ(JudgeAfterTheRun(BudgetBeforeTheRun(0.7, false), 0.02, 0.0, 1.0).Verdict, LatencyBudgetVerdict::Widen);
}

// A counter not read, one that went back and one that did not move over a minute (a cached value) measure nothing.
TEST(LatencyBudgetTest, AMachineCounterNotReadOrNotMovingForwardKeepsTheLoadBeforeTheRun)
{
    const LatencyBudget atStart = BudgetBeforeTheRun(0.1, false);
    const CpuTimeSample& start = atStart.Start;
    const auto minuteLater = start.WallTime + std::chrono::seconds(60);
    LatencyBudget unread = BudgetBeforeTheRun(0.1, false);
    unread.Start.MachineBusySeconds = std::nullopt;
    const CpuTimeSample read = {.MachineBusySeconds = *start.MachineBusySeconds + 600.0,
                                .ProcessSeconds = start.ProcessSeconds + 1.0,
                                .WallTime = minuteLater};
    const CpuTimeSample wentBack = {.MachineBusySeconds = *start.MachineBusySeconds - 1.0,
                                    .ProcessSeconds = start.ProcessSeconds,
                                    .WallTime = minuteLater};
    const CpuTimeSample stoodStill = {.MachineBusySeconds = start.MachineBusySeconds,
                                      .ProcessSeconds = start.ProcessSeconds + 1.0,
                                      .WallTime = minuteLater};
    for (const LatencyBudget& judged : {JudgeLatencyBudget(unread, {.OpenStart = unread.Start}, read, kTableThreads),
                                        JudgeLatencyBudget(atStart, {.OpenStart = start}, wentBack, kTableThreads),
                                        JudgeLatencyBudget(atStart, {.OpenStart = start}, stoodStill, kTableThreads)})
    {
        EXPECT_FALSE(judged.IsOtherProcessesLoadMeasured) << judged.Describe();
        EXPECT_EQ(judged.Verdict, LatencyBudgetVerdict::Strict) << judged.Describe();
        EXPECT_NE(judged.Describe().find("not measured (machine counter not read, gone back or not moved)"),
                  std::string::npos)
            << judged.Describe();
    }
}

TEST(LatencyBudgetTest, TheRecordNamesBothLoadsAndTheOneThatDecided)
{
    const std::string text = JudgeAfterTheRun(BudgetBeforeTheRun(0.21, false), 61.0, 0.06, 0.7).Describe();
    EXPECT_NE(text.find("before the run 0.21"), std::string::npos) << text;
    EXPECT_NE(text.find("other processes' mean over the run 0.70 (61.0 s)"), std::string::npos) << text;
    EXPECT_NE(text.find("budget widened at the other processes' mean 0.70"), std::string::npos) << text;
    const std::string beforeDecides = JudgeAfterTheRun(BudgetBeforeTheRun(0.7, false), 61.0, 0.06, 0.1).Describe();
    EXPECT_NE(beforeDecides.find("budget widened at the load before the run 0.70"), std::string::npos)
        << beforeDecides;
}

// ExpectWithinBudget judges at its call: a run that started calm, in which the other processes kept 70 % of every
// hardware thread busy for 1 s, widens the budget. The machine counter counts the other processes: since boot it holds
// more than this process's CPU time.
TEST(LatencyBudgetTest, ExpectWithinBudgetJudgesTheOtherProcessesLoadOverTheRun)
{
    const CpuTimeSample now = SampleCpuTimes();
    if (!now.MachineBusySeconds.has_value())
    {
        GTEST_SKIP() << "no machine counter";
    }
    EXPECT_GT(*now.MachineBusySeconds, now.ProcessSeconds);
    const double othersSeconds = 0.7 * static_cast<double>(HardwareThreads());
    LatencyBudget budget = DecideLatencyBudget(0.0, false);
    budget.Start = {.MachineBusySeconds = *now.MachineBusySeconds - othersSeconds,
                    .ProcessSeconds = now.ProcessSeconds,
                    .WallTime = now.WallTime - std::chrono::seconds(1)};
    // Over the strict budget, under the widened one.
    ExpectWithinBudget(150.0, 100.0, budget, "ExpectWithinBudget judged at the assert");
}

TEST(LatencyBudgetTest, AnInstrumentedBuildAssertsNoBudgetAfterAnyRun)
{
    for (const double othersShare : {0.0, 0.7, 1.0})
    {
        const LatencyBudget judged = JudgeAfterTheRun(BudgetBeforeTheRun(0.0, true), 60.0, 0.0, othersShare);
        EXPECT_EQ(judged.Verdict, LatencyBudgetVerdict::Skip) << "others " << othersShare;
        EXPECT_TRUE(judged.IsInstrumented) << "others " << othersShare;
    }
}

// A full-machine build in the last tenth of a 100 s run: the whole-run mean stays under the widen line, and the
// windows of the build read over the skip line.
TEST(LatencyBudgetWindowsTest, ABuildInTheLastTenthOfALongRunSkipsTheBudget)
{
    const LatencyBudget judged = JudgeTheFedRun(
        BudgetBeforeTheRun(0.18, false),
        {.RunSeconds = 100.0, .OwnShare = 0.06, .CalmShare = 0.1, .BusyFromSecond = 90.0, .BusyShare = 0.94});
    EXPECT_LT(judged.OtherProcessesLoad, kWidenAboveLoad) << judged.Describe();
    ASSERT_TRUE(judged.HighestWindowLoad.has_value());
    EXPECT_NEAR(*judged.HighestWindowLoad, 0.94, 1e-9);
    EXPECT_EQ(judged.Verdict, LatencyBudgetVerdict::Skip) << judged.Describe();
    // The ten windows of the build read the same load to the last bits; any of them is the highest.
    EXPECT_GE(judged.HighestWindowAtSecond, 90.0 - 1e-6);
    EXPECT_LT(judged.HighestWindowAtSecond, 100.0);
    EXPECT_EQ(judged.MeasuredWindowCount, 100u);
}

// The judge closes the open window at the assert: a build in it is seen. A tail too short to measure joins the last
// closed window.
TEST(LatencyBudgetWindowsTest, ABuildInTheOpenWindowAtTheAssertIsSeen)
{
    const LatencyBudget judged = JudgeTheFedRun(
        BudgetBeforeTheRun(0.18, false),
        {.RunSeconds = 10.5, .OwnShare = 0.06, .CalmShare = 0.1, .BusyFromSecond = 10.0, .BusyShare = 0.94});
    EXPECT_LT(judged.OtherProcessesLoad, kWidenAboveLoad) << judged.Describe();
    EXPECT_EQ(judged.Verdict, LatencyBudgetVerdict::Skip) << judged.Describe();
    EXPECT_NEAR(judged.HighestWindowAtSecond, 10.0, 1e-6);
    EXPECT_EQ(judged.MeasuredWindowCount, 11u);
    const LatencyBudget joined = JudgeTheFedRun(
        BudgetBeforeTheRun(0.18, false),
        {.RunSeconds = 10.125, .OwnShare = 0.06, .CalmShare = 0.1, .BusyFromSecond = 10.0, .BusyShare = 0.94});
    ASSERT_TRUE(joined.HighestWindowLoad.has_value());
    EXPECT_NEAR(*joined.HighestWindowLoad, (0.1 * 1.0 + 0.94 * 0.125) / 1.125, 1e-9);
    EXPECT_NEAR(joined.HighestWindowAtSecond, 9.0, 1e-6);
    EXPECT_EQ(joined.MeasuredWindowCount, 10u);
}

TEST(LatencyBudgetWindowsTest, ThisProcessAloneKeepsTheStrictBudgetInEveryWindowUnlessTheBuildIsInstrumented)
{
    const FedRun aloneRun{
        .RunSeconds = 100.0, .OwnShare = 0.97, .CalmShare = 0.02, .BusyFromSecond = 90.0, .BusyShare = 0.03};
    const LatencyBudget judged = JudgeTheFedRun(BudgetBeforeTheRun(0.1, false), aloneRun);
    ASSERT_TRUE(judged.HighestWindowLoad.has_value());
    EXPECT_NEAR(*judged.HighestWindowLoad, 0.03, 1e-9);
    EXPECT_EQ(judged.Verdict, LatencyBudgetVerdict::Strict) << judged.Describe();
    const LatencyBudget instrumented = JudgeTheFedRun(BudgetBeforeTheRun(0.0, true), aloneRun);
    EXPECT_EQ(instrumented.Verdict, LatencyBudgetVerdict::Skip);
    EXPECT_TRUE(instrumented.IsInstrumented);
}

// A run shorter than one window is one window: the whole run, judged as its mean.
TEST(LatencyBudgetWindowsTest, ARunOfOneWindowIsJudgedByItsMeanAndSaysSo)
{
    const LatencyBudget judged = JudgeTheFedRun(
        BudgetBeforeTheRun(0.1, false),
        {.RunSeconds = 0.75, .OwnShare = 0.06, .CalmShare = 0.7, .BusyFromSecond = 0.0, .BusyShare = 0.7});
    EXPECT_EQ(judged.MeasuredWindowCount, 1u);
    ASSERT_TRUE(judged.HighestWindowLoad.has_value());
    EXPECT_NEAR(*judged.HighestWindowLoad, judged.OtherProcessesLoad, 1e-12);
    EXPECT_EQ(judged.Verdict, LatencyBudgetVerdict::Widen);
    const std::string text = judged.Describe();
    EXPECT_NE(text.find(", the run is one window, the widest read gap "), std::string::npos) << text;
    EXPECT_NE(text.find("budget widened at the other processes' mean 0.70"), std::string::npos) << text;
}

TEST(LatencyBudgetWindowsTest, TheRecordNamesTheHighestWindowAndTheSecondItStarts)
{
    const std::string text =
        JudgeTheFedRun(
            BudgetBeforeTheRun(0.18, false),
            {.RunSeconds = 1000.0, .OwnShare = 0.06, .CalmShare = 0.1, .BusyFromSecond = 990.0, .BusyShare = 0.94})
            .Describe();
    EXPECT_NE(text.find("other processes' mean over the run 0.11 (1000.0 s), 1000 windows of 1 s, the highest 0.94 "
                        "from 99"),
              std::string::npos)
        << text;
    const std::string end = "budget not asserted at the other processes' highest window 0.94";
    ASSERT_GE(text.size(), end.size()) << text;
    EXPECT_EQ(text.substr(text.size() - end.size()), end) << text;
}

// The fold of the sampler keeps the highest window and the second it starts; a wake before a window has passed
// closes nothing.
TEST(LatencyBudgetWindowsTest, TheFoldKeepsTheHighestWindowAndTheSecondItStarts)
{
    const LatencyBudget budget = BudgetBeforeTheRun(0.0, false);
    LoadWindows windows{.OpenStart = budget.Start};
    CpuTimeSample sample = budget.Start;
    for (const double othersShare : {0.1, 0.5, 0.3, 0.8, 0.2})
    {
        CpuTimeSample early = sample;
        early.MachineBusySeconds = *early.MachineBusySeconds + 0.4 * kTableThreads * othersShare;
        early.WallTime += SteadyDuration(0.4);
        FoldLoadSample(windows, early, kLoadWindow, kTableThreads);
        sample.MachineBusySeconds = *sample.MachineBusySeconds + kTableThreads * othersShare;
        sample.WallTime += SteadyDuration(1.0);
        FoldLoadSample(windows, sample, kLoadWindow, kTableThreads);
    }
    EXPECT_EQ(windows.MeasuredWindowCount, 5u);
    ASSERT_TRUE(windows.HighestLoad.has_value());
    EXPECT_NEAR(*windows.HighestLoad, 0.8, 1e-9);
    EXPECT_EQ(windows.HighestWindowStart, budget.Start.WallTime + std::chrono::seconds(3));
}

// A calm tail too short to measure joins a busy last window: the joined window reads lower and the busy one stays.
TEST(LatencyBudgetWindowsTest, AShortTailThatReadsLowerKeepsTheHighestWindow)
{
    const LatencyBudget budget = BudgetBeforeTheRun(0.0, false);
    LoadWindows windows{.OpenStart = budget.Start};
    CpuTimeSample sample = budget.Start;
    sample.MachineBusySeconds = *sample.MachineBusySeconds + kTableThreads * 0.94;
    sample.WallTime += SteadyDuration(1.0);
    FoldLoadSample(windows, sample, kLoadWindow, kTableThreads);
    sample.MachineBusySeconds = *sample.MachineBusySeconds + 0.125 * kTableThreads * 0.1;
    sample.WallTime += SteadyDuration(0.125);
    CloseLastLoadWindow(windows, sample, kTableThreads);
    EXPECT_EQ(windows.MeasuredWindowCount, 1u);
    ASSERT_TRUE(windows.HighestLoad.has_value());
    EXPECT_NEAR(*windows.HighestLoad, 0.94, 1e-9);
    EXPECT_EQ(windows.HighestWindowStart, budget.Start.WallTime);
}

// The record names the widest ReadGap of the samples that the loads are read from: here the one that closed a window.
TEST(LatencyBudgetWindowsTest, TheRecordNamesTheWidestReadGapOfTheRun)
{
    LatencyBudget budget = BudgetBeforeTheRun(0.0, false);
    budget.Start.ReadGap = std::chrono::microseconds(20);
    LoadWindows windows{.OpenStart = budget.Start};
    CpuTimeSample sample = budget.Start;
    sample.MachineBusySeconds = *sample.MachineBusySeconds + kTableThreads * 0.3;
    sample.WallTime += SteadyDuration(1.0);
    sample.ReadGap = std::chrono::microseconds(400);
    FoldLoadSample(windows, sample, kLoadWindow, kTableThreads);
    sample.MachineBusySeconds = *sample.MachineBusySeconds + kTableThreads * 0.1;
    sample.WallTime += SteadyDuration(1.0);
    sample.ReadGap = std::chrono::microseconds(50);
    const LatencyBudget judged = JudgeLatencyBudget(budget, windows, sample, kTableThreads);
    EXPECT_EQ(judged.WidestReadGap, std::chrono::microseconds(400));
    const std::string text = judged.Describe();
    EXPECT_NE(text.find("2 windows of 1 s, the highest 0.30 from 0.0 s, the widest read gap 0.400 ms"),
              std::string::npos)
        << text;
}

namespace {

// A sampler that waits out its window to stop passes the hang guard.
constexpr auto kStopTestWindow = 2 * kHangGuard;
// Long enough for a new thread to reach its first wait on a loaded machine.
constexpr auto kStopTestThreadWaits = std::chrono::milliseconds(200);
// The sampler's window in the real-time tests.
constexpr auto kRealTimeWindow = std::chrono::milliseconds(300);
// The longest wait of the real-time tests for their windows to close: far over a window on a loaded machine.
constexpr auto kRealTimeDeadline = std::chrono::seconds(10);
// The real-time tests read the sampler once a poll step until their windows closed or the deadline passed.
constexpr auto kPollStep = std::chrono::milliseconds(50);

} // namespace

// Destroying a sampler wakes its thread and joins it at once: before the thread first waits, and while it waits.
TEST(LatencyBudgetSamplerTest, ASamplerStopsAtOnceWhenItIsDestroyed)
{
    const auto start = std::chrono::steady_clock::now();
    {
        const LoadWindowSampler sampler(SampleCpuTimes(), kStopTestWindow);
    }
    EXPECT_LT(std::chrono::steady_clock::now() - start, kHangGuard);
    std::chrono::steady_clock::time_point stop;
    {
        const LoadWindowSampler sampler(SampleCpuTimes(), kStopTestWindow);
        std::this_thread::sleep_for(kStopTestThreadWaits);
        stop = std::chrono::steady_clock::now();
    }
    EXPECT_LT(std::chrono::steady_clock::now() - stop, kHangGuard);
}

TEST(LatencyBudgetSamplerTest, ASamplerClosesItsWindowsInRealTime)
{
    const CpuTimeSample start = SampleCpuTimes();
    const LoadWindowSampler sampler(start, kRealTimeWindow);
    const auto deadline = std::chrono::steady_clock::now() + kRealTimeDeadline;
    LoadWindows windows;
    do
    {
        std::this_thread::sleep_for(kPollStep);
        windows = sampler.Read();
    } while (windows.OpenStart.WallTime <= start.WallTime && std::chrono::steady_clock::now() < deadline);
    EXPECT_TRUE(windows.LastClosedStart.has_value());
    EXPECT_GT(windows.OpenStart.WallTime, start.WallTime);
}

// After its start the sampler calls no operator new: a whole-process count open over its windows counts 0.
TEST(LatencyBudgetSamplerTest, ASamplerCallsNoOperatorNewAfterItStarts)
{
    const LoadWindowSampler sampler(SampleCpuTimes(), kRealTimeWindow);
    uint64_t allocations = 0;
    LoadWindows windows;
    const auto scopeStart = std::chrono::steady_clock::now();
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::Process);
        const auto deadline = scopeStart + kRealTimeDeadline;
        do
        {
            std::this_thread::sleep_for(kPollStep);
            windows = sampler.Read();
        } while (windows.OpenStart.WallTime <= scopeStart && std::chrono::steady_clock::now() < deadline);
        allocations = scope.Count();
    }
    // A window closed inside the count.
    ASSERT_TRUE(windows.LastClosedStart.has_value());
    EXPECT_GT(windows.OpenStart.WallTime, scopeStart);
    EXPECT_EQ(allocations, 0u);
}

// A sample's CPU times are read between its two clock reads, and its wall time is their midpoint.
TEST(LatencyBudgetSamplerTest, ASampleKeepsTheMidpointOfTheClockReadsAroundItsCpuTimes)
{
    const std::chrono::steady_clock::time_point before = std::chrono::steady_clock::now();
    const CpuTimeSample sample = SampleCpuTimes();
    const std::chrono::steady_clock::time_point after = std::chrono::steady_clock::now();
    EXPECT_LE(sample.ReadGap, after - before);
    EXPECT_LE(before, sample.WallTime - sample.ReadGap / 2);
    EXPECT_LE(sample.WallTime + sample.ReadGap / 2, after);
}

// ReadLatencyBudget starts the sampler of the budget, and the judge at the assert reads the windows it closed.
TEST(LatencyBudgetSamplerTest, TheJudgeAtTheAssertReadsTheWindowsOfTheBudgetsSampler)
{
    if (!SampleCpuTimes().MachineBusySeconds.has_value())
    {
        GTEST_SKIP() << "no machine counter";
    }
    const LatencyBudget budget = ReadLatencyBudget();
    ASSERT_NE(budget.Sampler, nullptr);
    const auto deadline = std::chrono::steady_clock::now() + kRealTimeDeadline;
    while (budget.Sampler->Read().MeasuredWindowCount < 2 && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(kPollStep);
    }
    const LatencyBudget judged = JudgeLatencyBudgetNow(budget);
    EXPECT_GE(judged.MeasuredWindowCount, 2u) << judged.Describe();
}

namespace {

// The machine counter moves in ticks of one scheduler period on each hardware thread.
#if defined(_WIN32)
constexpr double kMachineCounterTickSeconds = 0.0156;
#else
constexpr double kMachineCounterTickSeconds = 0.01;
#endif
constexpr auto kSpinTime = std::chrono::milliseconds(300);

void SpinForWallTime()
{
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < kSpinTime)
    {
    }
}

} // namespace

// The run ends at once, and the judge waits until its load can be measured.
TEST(LatencyBudgetMeasureTest, TheJudgeAtTheAssertMeasuresTheLoadOfAShortRun)
{
    LatencyBudget budget = DecideLatencyBudget(0.0, false);
    budget.Start = SampleCpuTimes();
    const LatencyBudget judged = JudgeLatencyBudgetNow(budget);
    EXPECT_GE(judged.RunSeconds, kShortestMeasuredSeconds) << judged.Describe();
}

// Every hardware thread spins for kSpinTime of wall time. The machine counter holds this process's work, and the other
// processes' load leaves it out: with it, the machine's load over the run cannot pass every hardware thread.
TEST(LatencyBudgetMeasureTest, TheOtherProcessesLoadLeavesThisProcessOut)
{
    const uint32_t threads = HardwareThreads();
    LatencyBudget budget = DecideLatencyBudget(0.0, false);
    budget.Start = SampleCpuTimes();
    ASSERT_TRUE(budget.Start.MachineBusySeconds.has_value());
    {
        std::vector<std::thread> spinners;
        for (uint32_t i = 0; i < threads; ++i)
        {
            spinners.emplace_back(SpinForWallTime);
        }
        for (std::thread& spinner : spinners)
        {
            spinner.join();
        }
    }
    const CpuTimeSample end = SampleCpuTimes();
    ASSERT_TRUE(end.MachineBusySeconds.has_value());
    const LatencyBudget judged = JudgeLatencyBudget(budget, {.OpenStart = budget.Start}, end, threads);
    const double ownSeconds = end.ProcessSeconds - budget.Start.ProcessSeconds;
    const double machineSeconds = *end.MachineBusySeconds - *budget.Start.MachineBusySeconds;
    // Each of the two reads of the machine counter is short by under one tick on each hardware thread.
    const double counterErrorSeconds = 2.0 * kMachineCounterTickSeconds * threads;
    std::printf("[measure] own %.2f s, machine %.2f s, %s\n", ownSeconds, machineSeconds, judged.Describe().c_str());
    ASSERT_TRUE(judged.IsOtherProcessesLoadMeasured) << judged.Describe();
    EXPECT_GE(machineSeconds, ownSeconds - counterErrorSeconds);
    const double capacitySeconds = judged.RunSeconds * threads;
    EXPECT_LE(judged.OtherProcessesLoad, 1.0 - (ownSeconds - counterErrorSeconds) / capacitySeconds)
        << judged.Describe();
}

} // namespace GameEngine::Tests
