#include "SceneLoadTracker/SceneLoadTracker.h"
#include "SceneLoadTracker/SceneLoadProgress.h"

#include "LogCapture.h"
#include "Memory/AllocationCountScope.h"
#include "SceneLoadTrackerTestAccess.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <optional>
#include <string>
#include <vector>

using namespace GameEngine;
using Clock = std::chrono::steady_clock;

namespace
{
const SceneLoadTracker::CategoryStatus* FindRow(const SceneLoadTracker& tracker, const std::string& id)
{
    for (const SceneLoadTracker::CategoryStatus& row : tracker.GetStatus().Categories)
        if (row.Id == id)
            return &row;
    return nullptr;
}

SceneLoadTracker::GateReport WaitingFor(std::size_t pending)
{
    if (pending == 0)
        return {};
    return {.State = SceneLoadTracker::GateState::Waiting, .Reason = "models still loading", .Pending = pending};
}

// Ticks `tracker` at each of `seconds` after `start` and returns the stall lines it logs.
std::vector<Logger::LogMessage> StallLinesAt(SceneLoadTracker& tracker, Clock::time_point start,
                                             std::initializer_list<int> seconds)
{
    std::vector<Logger::LogMessage> lines;
    {
        TestLog::ScopedLogCapture capture(&lines);
        for (const int second : seconds)
            SceneLoadTrackerTestAccess::Tick(tracker, start + std::chrono::seconds(second));
    }
    std::erase_if(lines, [](const Logger::LogMessage& line)
                  { return line.Message.find("SceneLoadTracker: no progress for") == std::string::npos; });
    return lines;
}

// Ticks `tracker` from 0 s to 13 s, past the stall window, and returns the stall lines it logs.
std::vector<Logger::LogMessage> StallLinesPastTheWindow(SceneLoadTracker& tracker)
{
    return StallLinesAt(tracker, Clock::now(), {0, 11, 12, 13});
}
} // namespace

// The running work of a warned stall can end while its item still waits. The step after it gets
// one more stall window; when nothing runs for that window, the same stall logs one error.
TEST(SceneLoadTracker, AStallWhoseRunningWorkEndsLogsTheErrorOneWindowLater)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category textures = tracker.RegisterCategory({.Id = "render.texture-upload"});
    std::size_t running = 1;
    SceneLoadTracker::Gate gate = textures.RegisterGate(
        [&running]
        {
            return SceneLoadTracker::GateReport{.State = SceneLoadTracker::GateState::Waiting,
                                                .Reason = "material texture binds pending",
                                                .Pending = 1,
                                                .Running = running};
        });
    const Clock::time_point start = Clock::now();
    const std::vector<Logger::LogMessage> warned = StallLinesAt(tracker, start, {0, 11});
    ASSERT_EQ(warned.size(), 1u);
    EXPECT_EQ(warned[0].Level, Logger::LogLevel::Warning) << warned[0].Message;
    SCOPED_TRACE(warned[0].Message);
    running = 0;
    EXPECT_TRUE(StallLinesAt(tracker, start, {12, 21}).empty());
    const std::vector<Logger::LogMessage> lost = StallLinesAt(tracker, start, {22, 30});
    EXPECT_TRUE(tracker.GetStatus().Stalled);
    ASSERT_EQ(lost.size(), 1u);
    EXPECT_EQ(lost[0].Level, Logger::LogLevel::Error) << lost[0].Message;
}

TEST(SceneLoadTracker, ATrackerWithNoWorkIsReadyToShow)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category category = tracker.RegisterCategory({.Id = "test.work", .Label = "Working"});
    SceneLoadTrackerTestAccess::Tick(tracker,Clock::now());
    EXPECT_TRUE(tracker.IsReadyToShow());
    ASSERT_NE(FindRow(tracker, "test.work"), nullptr);
    EXPECT_EQ(FindRow(tracker, "test.work")->Label, "Working");
}

// Each category holds the query on its own; the query is true only when all of them settle.
TEST(SceneLoadTracker, TheQueryIsFalseWhileAnyCategoryHasPendingWork)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category tickets = tracker.RegisterCategory({.Id = "test.tickets"});
    SceneLoadTracker::Category gated = tracker.RegisterCategory({.Id = "test.gated"});
    std::size_t gatePending = 0;
    SceneLoadTracker::Gate gate = gated.RegisterGate([&gatePending] { return WaitingFor(gatePending); });

    SceneLoadTracker::WorkTicket ticket = tickets.BeginWork(tracker.Intern("Materials/Water.material"), 4.0);
    SceneLoadTrackerTestAccess::Tick(tracker,Clock::now());
    EXPECT_FALSE(tracker.IsReadyToShow()) << "a queued ticket holds";
    EXPECT_EQ(FindRow(tracker, "test.tickets")->Queued, 1u);
    EXPECT_DOUBLE_EQ(FindRow(tracker, "test.tickets")->RemainingUnits, 4.0);

    ticket.Start();
    SceneLoadTrackerTestAccess::Tick(tracker,Clock::now());
    EXPECT_FALSE(tracker.IsReadyToShow()) << "a running ticket holds";
    EXPECT_EQ(FindRow(tracker, "test.tickets")->Running, 1u);

    ticket.Complete();
    gatePending = 3;
    SceneLoadTrackerTestAccess::Tick(tracker,Clock::now());
    EXPECT_FALSE(tracker.IsReadyToShow()) << "a waiting gate holds";
    const SceneLoadTracker::CategoryStatus* gatedRow = FindRow(tracker, "test.gated");
    ASSERT_NE(gatedRow, nullptr);
    EXPECT_EQ(gatedRow->WaitingGates, 1u);
    EXPECT_EQ(gatedRow->GatePending, 3u);
    EXPECT_EQ(gatedRow->Reason, "models still loading");
    EXPECT_FALSE(FindRow(tracker, "test.tickets")->HoldsReady());
    EXPECT_EQ(FindRow(tracker, "test.tickets")->Done, 1u);

    gatePending = 0;
    SceneLoadTrackerTestAccess::Tick(tracker,Clock::now());
    EXPECT_TRUE(tracker.IsReadyToShow()) << "every category settled";
}

TEST(SceneLoadTracker, BackgroundWorkIsCountedAndNeverHolds)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category category = tracker.RegisterCategory({.Id = "test.warm-up"});
    SceneLoadTracker::WorkTicket ticket =
        category.BeginWork(tracker.Intern("warm-up"), 1.0, SceneLoadTracker::Need::Background);
    SceneLoadTrackerTestAccess::Tick(tracker,Clock::now());
    EXPECT_TRUE(tracker.IsReadyToShow());
    EXPECT_EQ(FindRow(tracker, "test.warm-up")->Background, 1u);
    ticket.Complete();
    SceneLoadTrackerTestAccess::Tick(tracker,Clock::now());
    EXPECT_EQ(FindRow(tracker, "test.warm-up")->Background, 0u);
    EXPECT_EQ(FindRow(tracker, "test.warm-up")->Done, 1u);
}

TEST(SceneLoadTracker, ATicketDroppedBeforeItCompletesStopsHoldingAndCountsAsFailed)
{
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines);
    SceneLoadTracker tracker;
    SceneLoadTracker::Category category = tracker.RegisterCategory({.Id = "test.work"});
    {
        SceneLoadTracker::WorkTicket ticket = category.BeginWork(tracker.Intern("dropped"), 1.0);
        ticket.Start();
    }
    SceneLoadTrackerTestAccess::Tick(tracker,Clock::now());
    EXPECT_TRUE(tracker.IsReadyToShow());
    EXPECT_EQ(FindRow(tracker, "test.work")->Failed, 1u);
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "'test.work' work 'dropped' was dropped before it completed"), 1u);
}

// An owner that cancels its work on purpose revokes the category first: a ticket that ends
// after that is not logged as dropped.
TEST(SceneLoadTracker, ATicketThatEndsAfterItsCategoryIsRevokedIsNotLogged)
{
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines);
    Logger::Log::Info("SceneLoadTrackerTests: the capture is live");
    SceneLoadTracker tracker;
    std::optional<SceneLoadTracker::Category> category = tracker.RegisterCategory({.Id = "test.canceled"});
    std::optional<SceneLoadTracker::WorkTicket> ticket = category->BeginWork(tracker.Intern("canceled"), 1.0);

    category.reset();
    ticket.reset();
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "the capture is live"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "was dropped before it completed"), 0u);
}

// Destroying the owning handles revokes the category and its gate, and a ticket that
// outlives its category is safe to complete.
TEST(SceneLoadTracker, RevokingACategoryReleasesItsWorkAndItsGates)
{
    SceneLoadTracker tracker;
    std::optional<SceneLoadTracker::Category> category = tracker.RegisterCategory({.Id = "test.module"});
    SceneLoadTracker::Gate gate = category->RegisterGate([] { return WaitingFor(1); });
    SceneLoadTracker::WorkTicket ticket = category->BeginWork(tracker.Intern("module work"), 1.0);
    SceneLoadTrackerTestAccess::Tick(tracker,Clock::now());
    EXPECT_FALSE(tracker.IsReadyToShow());

    category.reset();
    SceneLoadTrackerTestAccess::Tick(tracker,Clock::now());
    EXPECT_TRUE(tracker.IsReadyToShow());
    EXPECT_EQ(FindRow(tracker, "test.module"), nullptr);
    ticket.Complete();
}

TEST(SceneLoadTracker, RegistrationsThatShareAnIdAddIntoOneRow)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category first = tracker.RegisterCategory({.Id = "scene.resolve"});
    SceneLoadTracker::Category second = tracker.RegisterCategory({.Id = "scene.resolve"});
    SceneLoadTracker::Gate firstGate = first.RegisterGate([] { return WaitingFor(2); });
    SceneLoadTracker::Gate secondGate = second.RegisterGate([] { return WaitingFor(5); });
    SceneLoadTrackerTestAccess::Tick(tracker,Clock::now());
    ASSERT_EQ(tracker.GetStatus().Categories.size(), 1u);
    EXPECT_EQ(FindRow(tracker, "scene.resolve")->WaitingGates, 2u);
    EXPECT_EQ(FindRow(tracker, "scene.resolve")->GatePending, 7u);
}

TEST(SceneLoadTracker, ReadyIsRaisedOnceWhenThePendingWorkSettles)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category category = tracker.RegisterCategory({.Id = "test.work"});
    int raised = 0;
    EventSubscription subscription = tracker.Ready.Subscribe([&raised] { ++raised; });

    SceneLoadTracker::WorkTicket ticket = category.BeginWork(tracker.Intern("work"), 1.0);
    SceneLoadTrackerTestAccess::Tick(tracker,Clock::now());
    EXPECT_EQ(raised, 0);
    ticket.Complete();
    SceneLoadTrackerTestAccess::Tick(tracker,Clock::now());
    SceneLoadTrackerTestAccess::Tick(tracker,Clock::now());
    EXPECT_EQ(raised, 1);
}

// A reporter that never completes stalls the query, and the stall detail names it.
TEST(SceneLoadTracker, AReporterThatNeverCompletesIsNamedInTheStallDetail)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category compiles = tracker.RegisterCategory({.Id = "shader.base-compile"});
    SceneLoadTracker::Category textures = tracker.RegisterCategory({.Id = "render.texture-upload"});
    SceneLoadTracker::Gate gate = textures.RegisterGate([] { return WaitingFor(1); });
    SceneLoadTracker::WorkTicket stuck = compiles.BeginWork(tracker.Intern("Materials/Water.material"), 1.0);
    stuck.Start();

    const Clock::time_point start = Clock::now();
    SceneLoadTrackerTestAccess::Tick(tracker,start);
    EXPECT_FALSE(tracker.GetStatus().Stalled);
    SceneLoadTrackerTestAccess::Tick(tracker,start + std::chrono::seconds(5));
    EXPECT_FALSE(tracker.GetStatus().Stalled) << "a stall needs kStallSeconds without progress";
    SceneLoadTrackerTestAccess::Tick(tracker,start + std::chrono::seconds(11));
    ASSERT_TRUE(tracker.GetStatus().Stalled);

    const std::string detail = tracker.Describe();
    EXPECT_NE(detail.find("shader.base-compile: 0 queued, 1 running"), std::string::npos) << detail;
    EXPECT_NE(detail.find("'Materials/Water.material'"), std::string::npos) << detail;
    EXPECT_NE(detail.find("render.texture-upload"), std::string::npos) << detail;
    EXPECT_NE(detail.find("waiting: 1 models still loading"), std::string::npos) << detail;
}

// Work that runs past the stall window is slow, not lost: the load stalls, and its line is one
// warning. A gate's running item and a started ticket both count as running.
TEST(SceneLoadTracker, WorkThatRunsPastTheStallWindowLogsAWarningAndNoError)
{
    SceneLoadTracker gated;
    SceneLoadTracker::Category textures = gated.RegisterCategory({.Id = "render.texture-upload"});
    SceneLoadTracker::Gate gate = textures.RegisterGate(
        []
        {
            return SceneLoadTracker::GateReport{.State = SceneLoadTracker::GateState::Waiting,
                                                .Reason = "material texture binds pending",
                                                .Pending = 1,
                                                .Running = 1};
        });
    const std::vector<Logger::LogMessage> gateLines = StallLinesPastTheWindow(gated);
    EXPECT_TRUE(gated.GetStatus().Stalled);
    ASSERT_EQ(gateLines.size(), 1u);
    EXPECT_EQ(gateLines[0].Level, Logger::LogLevel::Warning) << gateLines[0].Message;

    SceneLoadTracker ticketed;
    SceneLoadTracker::Category compiles = ticketed.RegisterCategory({.Id = "shader.base-compile"});
    SceneLoadTracker::WorkTicket compile = compiles.BeginWork(ticketed.Intern("Materials/Water.material"), 1.0);
    compile.Start();
    const std::vector<Logger::LogMessage> ticketLines = StallLinesPastTheWindow(ticketed);
    EXPECT_TRUE(ticketed.GetStatus().Stalled);
    ASSERT_EQ(ticketLines.size(), 1u);
    EXPECT_EQ(ticketLines[0].Level, Logger::LogLevel::Warning) << ticketLines[0].Message;
}

// Work that waits while nothing runs is lost: the load stalls, and its line is one error.
TEST(SceneLoadTracker, WorkThatWaitsWhileNothingRunsLogsTheErrorOnce)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category textures = tracker.RegisterCategory({.Id = "render.texture-upload"});
    SceneLoadTracker::Gate gate = textures.RegisterGate([] { return WaitingFor(1); });
    const std::vector<Logger::LogMessage> lines = StallLinesPastTheWindow(tracker);
    EXPECT_TRUE(tracker.GetStatus().Stalled);
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0].Level, Logger::LogLevel::Error) << lines[0].Message;
}

// A tracked task holds under its name until it returns. A task dropped unrun fails and stops holding.
TEST(SceneLoadTracker, ATrackedTaskHoldsUntilItReturns)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category compiles = tracker.RegisterCategory({.Id = "shader.variant"});
    std::function<void()> task = compiles.Track("Materials/Water.material", SceneLoadTracker::Need::Frame, [] {});
    SceneLoadTrackerTestAccess::Tick(tracker,Clock::now());
    const SceneLoadTracker::CategoryStatus* row = FindRow(tracker, "shader.variant");
    ASSERT_NE(row, nullptr);
    EXPECT_EQ(row->Queued, 1u);
    EXPECT_EQ(tracker.NameOf(row->OldestPending), "Materials/Water.material");
    task();
    SceneLoadTrackerTestAccess::Tick(tracker,Clock::now());
    EXPECT_TRUE(tracker.IsReadyToShow());
    EXPECT_EQ(FindRow(tracker, "shader.variant")->Done, 1u);

    std::optional<std::function<void()>> dropped =
        compiles.Track("Materials/Rock.material", SceneLoadTracker::Need::Frame, [] {});
    SceneLoadTrackerTestAccess::Tick(tracker,Clock::now());
    EXPECT_FALSE(tracker.IsReadyToShow());
    dropped.reset();
    SceneLoadTrackerTestAccess::Tick(tracker,Clock::now());
    EXPECT_TRUE(tracker.IsReadyToShow());
    EXPECT_EQ(FindRow(tracker, "shader.variant")->Failed, 1u);
}

// Every test executable carries the allocation counter's hook. This check keeps the zero
// of the next test from being vacuous.
TEST(SceneLoadTracker, TheAllocationCounterSeesAnAllocationOnThisThread)
{
    Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
    void* const memory = ::operator new(64);
    const std::uint64_t observed = allocations.Count();
    ::operator delete(memory);
    EXPECT_GE(observed, 1u);
}

// A Tick with an unchanged set of categories allocates nothing, with queued, running and
// Background tickets and a waiting gate. The texts are longer than any small-string buffer.
TEST(SceneLoadTracker, ASteadyTickAllocatesNothing)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category compiles =
        tracker.RegisterCategory({.Id = "shader.base-compile-of-the-test", .Label = "Compiling the test's shaders"});
    SceneLoadTracker::Category models =
        tracker.RegisterCategory({.Id = "scene.resolve-of-the-test", .Label = "Preparing the test's entities"});
    SceneLoadTracker::Gate gate = models.RegisterGate([] {
        return SceneLoadTracker::GateReport{.State = SceneLoadTracker::GateState::Waiting,
                                            .Reason = "entities wait for their model to load",
                                            .Pending = 3};
    });
    SceneLoadTracker::WorkTicket queued = compiles.BeginWork(tracker.Intern("Materials/AQueuedMaterial.material"), 1.0);
    SceneLoadTracker::WorkTicket running = compiles.BeginWork(tracker.Intern("Materials/ARunningMaterial.material"), 1.0);
    running.Start();
    SceneLoadTracker::WorkTicket background = compiles.BeginWork(
        tracker.Intern("Materials/ABackgroundMaterial.material"), 1.0, SceneLoadTracker::Need::Background);

    const Clock::time_point start = Clock::now();
    SceneLoadTrackerTestAccess::Tick(tracker,start);
    constexpr int kTicks = 32;
    Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
    for (int tick = 1; tick <= kTicks; ++tick)
        SceneLoadTrackerTestAccess::Tick(tracker,start + std::chrono::milliseconds(16 * tick));
    const std::uint64_t count = allocations.Count();
    EXPECT_EQ(count, 0u) << count << " allocations in " << kTicks << " Ticks";
    EXPECT_FALSE(tracker.IsReadyToShow());
}

namespace
{
Clock::time_point At(Clock::time_point start, double seconds)
{
    return start + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(seconds));
}

// The report of a gate that gives its units: the number of its items says nothing of the time.
SceneLoadTracker::GateReport WaitingForUnits(double units)
{
    SceneLoadTracker::GateReport report = WaitingFor(units > 0.0 ? 100'000 : 0);
    report.Units = units;
    return report;
}
} // namespace

TEST(SceneLoadTracker, TheEstimateIsTheSlowestCategoryAndUnreportedWorkStopsAtNinetyPercent)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category reads =
        tracker.RegisterCategory({.Id = "test.read", .Label = "Reading", .DefaultSecondsPerUnit = 0.5});
    SceneLoadTracker::Category bake =
        tracker.RegisterCategory({.Id = "test.bake", .Label = "Baking", .DefaultSecondsPerUnit = 3.0});
    SceneLoadTracker::Category models = tracker.RegisterCategory({.Id = "test.models", .Label = "Loading models"});
    SceneLoadTracker::WorkTicket read = reads.BeginWork(tracker.Intern("Scenes/A.scene"), 4.0);
    SceneLoadTracker::WorkTicket band = bake.BeginWork(tracker.Intern("Terrain"), 1.0);
    band.Start();
    std::size_t modelsPending = 3;
    SceneLoadTracker::Gate gate = models.RegisterGate([&modelsPending] { return WaitingFor(modelsPending); });

    const Clock::time_point start = Clock::now();
    SceneLoadTrackerTestAccess::Tick(tracker, start);
    EXPECT_DOUBLE_EQ(tracker.GetStatus().SecondsRemaining, 3.0) << "the started band at its seed";
    EXPECT_DOUBLE_EQ(FindRow(tracker, "test.read")->SecondsRemaining, 2.0) << "4 queued units at 0.5 s";

    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 1.0));
    EXPECT_DOUBLE_EQ(FindRow(tracker, "test.bake")->SecondsRemaining, 2.0) << "the band advanced by elapsed";
    EXPECT_DOUBLE_EQ(tracker.GetStatus().SecondsRemaining, 2.0);

    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 10.0));
    EXPECT_NEAR(FindRow(tracker, "test.bake")->SecondsRemaining, 0.3, 1e-9) << "an unreported band stops at 90 %";
    EXPECT_NEAR(FindRow(tracker, "test.models")->SecondsRemaining, 0.1, 1e-9) << "a waiting gate stops at 90 %";
    EXPECT_DOUBLE_EQ(FindRow(tracker, "test.read")->SecondsRemaining, 2.0) << "queued work advances only on Complete";

    modelsPending = 0;
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 11.0));
    modelsPending = 3;
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 12.0));
    EXPECT_DOUBLE_EQ(FindRow(tracker, "test.models")->SecondsRemaining, 1.0) << "a new wait starts its estimate again";
}

TEST(SceneLoadTracker, AGateIsReckonedAtTheRateAtWhichItsPendingFell)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category binds = tracker.RegisterCategory({.Id = "test.binds", .Label = "Loading textures"});
    std::size_t pending = 200;
    SceneLoadTracker::Gate gate = binds.RegisterGate([&pending] { return WaitingFor(pending); });
    const Clock::time_point start = Clock::now();
    SceneLoadTrackerTestAccess::Tick(tracker, start);
    EXPECT_DOUBLE_EQ(tracker.GetStatus().SecondsRemaining, 1.0) << "nothing has gone yet";

    // One item goes in every fifth frame of 0.05 s: 0.25 s an item, not 0.05 s.
    for (int frame = 1; frame <= 100; ++frame)
    {
        pending -= frame % 5 == 0 ? 1 : 0;
        SceneLoadTrackerTestAccess::Tick(tracker, At(start, 0.05 * frame));
    }
    EXPECT_NEAR(tracker.GetStatus().SecondsRemaining, 45.0, 1e-6) << "180 items at 0.25 s";

    // The disk gives nothing for 30 s. The pause counts for one second: 21 items in 6 s.
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 35.0));
    EXPECT_NEAR(tracker.GetStatus().SecondsRemaining, 45.0, 1e-6) << "a pause alone changes no rate";
    pending -= 1;
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 35.05));
    EXPECT_NEAR(tracker.GetStatus().SecondsRemaining, 179.0 * 6.0 / 21.0, 1e-6);
}

TEST(SceneLoadTracker, AGateThatGivesItsUnitsStartsAtTheSeedAndFollowsTheMeasuredRate)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category resolve = tracker.RegisterCategory(
        {.Id = "test.resolve", .Label = "Preparing the scene", .DefaultSecondsPerUnit = 0.01});
    double units = 1000.0;
    SceneLoadTracker::Gate gate = resolve.RegisterGate([&units] { return WaitingForUnits(units); });
    const Clock::time_point start = Clock::now();
    SceneLoadTrackerTestAccess::Tick(tracker, start);
    EXPECT_NEAR(tracker.GetStatus().SecondsRemaining, 10.0, 1e-9) << "1,000 units at the seed";

    // This machine takes 0.02 s a unit. The seed fades as more is measured.
    for (int step = 1; step <= 160; ++step)
    {
        units -= 5.0;
        SceneLoadTrackerTestAccess::Tick(tracker, At(start, 0.1 * step));
    }
    EXPECT_GT(tracker.GetStatus().SecondsRemaining, 3.5);
    EXPECT_LE(tracker.GetStatus().SecondsRemaining, 4.0) << "200 units at 0.02 s";
}

TEST(SceneLoadTracker, AGateWhoseUnitsAreNotFiniteIsReckonedByItsPending)
{
    for (const double given : {std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()})
    {
        SCOPED_TRACE(given);
        SceneLoadTracker tracker;
        SceneLoadTracker::Category resolve = tracker.RegisterCategory(
            {.Id = "test.resolve", .Label = "Preparing the scene", .DefaultSecondsPerUnit = 0.01});
        SceneLoadTracker::GateReport report = WaitingFor(3);
        report.Units = given;
        SceneLoadTracker::Gate gate = resolve.RegisterGate([&report] { return report; });
        const Clock::time_point start = Clock::now();
        SceneLoadTrackerTestAccess::Tick(tracker, start);
        EXPECT_DOUBLE_EQ(tracker.GetStatus().SecondsRemaining, 1.0) << "a gate that gives no units";

        report.Units = 1000.0;
        SceneLoadTrackerTestAccess::Tick(tracker, At(start, 0.1));
        EXPECT_NEAR(tracker.GetStatus().SecondsRemaining, 10.0, 1e-9) << "1,000 units at the seed";
    }
}

TEST(SceneLoadTracker, AGateThatIsRegisteredAgainDoesNotCountTheDroppedWorkAsDone)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category resolve = tracker.RegisterCategory(
        {.Id = "test.resolve", .Label = "Preparing the scene", .DefaultSecondsPerUnit = 0.01});
    double units = 1000.0;
    const auto evaluate = [&units] { return WaitingForUnits(units); };
    SceneLoadTracker::Gate gate = resolve.RegisterGate(evaluate);
    const Clock::time_point start = Clock::now();
    SceneLoadTrackerTestAccess::Tick(tracker, start);
    ASSERT_NEAR(tracker.GetStatus().SecondsRemaining, 10.0, 1e-9);

    units = 100.0;
    gate = resolve.RegisterGate(evaluate);
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 0.1));
    EXPECT_NEAR(tracker.GetStatus().SecondsRemaining, 1.0, 1e-9) << "the 100 units that are left, at the seed";
    EXPECT_EQ(FindRow(tracker, "test.resolve")->WaitingGates, 1u) << "the first gate is released";
}

TEST(SceneLoadTracker, TheBarOfALongResolveFollowsItsWorkAlsoAfterALongRead)
{
    using Stage = SceneLoadProgress::Stage;
    SceneLoadTracker tracker;
    SceneLoadTracker::Category reads = tracker.RegisterCategory({.Id = "test.read", .Label = "Reading the scene"});
    SceneLoadTracker::Category resolve = tracker.RegisterCategory(
        {.Id = "test.resolve", .Label = "Preparing the scene", .DefaultSecondsPerUnit = 0.01});
    double units = 0.0;
    SceneLoadTracker::Gate gate = resolve.RegisterGate([&units] { return WaitingForUnits(units); });
    SceneLoadTracker::WorkTicket read = reads.BeginWork(tracker.Intern("Scenes/A.scene"), 1.0);
    read.Start();
    const Clock::time_point start = Clock::now();
    SceneLoadProgress bar(start);
    const auto frame = [&](double seconds, Stage stage)
    {
        SceneLoadTrackerTestAccess::Tick(tracker, At(start, seconds));
        bar.Update(At(start, seconds), tracker.GetStatus().SecondsRemaining, stage);
    };
    for (int step = 1; step <= 30; ++step)
        frame(0.1 * step, Stage::Reading);
    EXPECT_LE(bar.Progress(), SceneLoadProgress::kMostWhileReading) << "3 s of the read, and nothing of the work after it";

    read.Complete();
    units = 3000.0;
    for (int step = 0; step < 300; ++step)
    {
        frame(3.1 + 0.1 * step, Stage::Resolving);
        if (step % 60 == 0)
            EXPECT_NEAR(bar.Progress(), 0.1 + 0.9 * step / 300.0, 0.05) << "after " << step / 10 << " of the 30 s";
        units -= 9.99;
    }
}

TEST(SceneLoadTracker, AnItemThatTakesLongIsNotReckonedAsAlmostDone)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category resolve = tracker.RegisterCategory(
        {.Id = "test.resolve", .Label = "Preparing the scene", .DefaultSecondsPerUnit = 0.01});
    SceneLoadTracker::Gate gate = resolve.RegisterGate([] { return WaitingForUnits(1.0); });
    const Clock::time_point start = Clock::now();
    SceneLoadProgress bar(start);
    for (int step = 0; step <= 100; ++step)
    {
        SceneLoadTrackerTestAccess::Tick(tracker, At(start, 0.1 * step));
        bar.Update(At(start, 0.1 * step), tracker.GetStatus().SecondsRemaining, SceneLoadProgress::Stage::Resolving);
        if (step == 0)
            EXPECT_NEAR(tracker.GetStatus().SecondsRemaining, 0.01, 1e-9) << "one unit at the seed";
    }
    EXPECT_NEAR(tracker.GetStatus().SecondsRemaining, 10.0, 1e-6) << "as long again as the 10 s that it took so far";
    EXPECT_LT(bar.Progress(), 0.6);
}

TEST(SceneLoadTracker, ACachedLoadAfterASlowOneIsReckonedAtItsOwnRate)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category resolve = tracker.RegisterCategory(
        {.Id = "test.resolve", .Label = "Preparing the scene", .DefaultSecondsPerUnit = 0.01});
    double units = 2000.0;
    SceneLoadTracker::Gate gate = resolve.RegisterGate([&units] { return WaitingForUnits(units); });
    const Clock::time_point start = Clock::now();
    for (int step = 0; step <= 400; ++step, units -= 5.0)
        SceneLoadTrackerTestAccess::Tick(tracker, At(start, 0.1 * step));
    ASSERT_TRUE(tracker.IsReadyToShow()) << "the slow load took 40 s";

    // The same units again, all in the cache: 27 of them in each frame of 0.016 s, so 1.2 s in all.
    units = 2000.0;
    const Clock::time_point second = At(start, 60.0);
    SceneLoadProgress bar(second);
    for (int step = 0; units > 0.0; ++step, units -= 27.0)
    {
        SceneLoadTrackerTestAccess::Tick(tracker, At(second, 0.016 * step));
        bar.Update(At(second, 0.016 * step), tracker.GetStatus().SecondsRemaining, SceneLoadProgress::Stage::Resolving);
    }
    EXPECT_FALSE(bar.IsProgressShown()) << "a load of 1.2 s shows no bar";
}

TEST(SceneLoadTracker, CacheHitsDoNotStandForTheCompilesAfterThem)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category compiles =
        tracker.RegisterCategory({.Id = "test.compile", .Label = "Compiling shaders", .DefaultSecondsPerUnit = 0.1});
    const StringId name = tracker.Intern("Rock.material");
    const Clock::time_point start = Clock::now();
    double seconds = 0.0;
    SceneLoadTrackerTestAccess::Tick(tracker, start);
    const auto complete = [&](int count, double secondsEach)
    {
        for (int ticket = 0; ticket < count; ++ticket)
        {
            SceneLoadTracker::WorkTicket work = compiles.BeginWork(name, 1.0);
            work.Start();
            work.Complete();
            seconds += secondsEach;
            SceneLoadTrackerTestAccess::Tick(tracker, At(start, seconds));
        }
    };
    complete(2000, 0.001);
    complete(128, 0.5);
    SceneLoadTracker::WorkTicket next = compiles.BeginWork(name, 1.0);
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, seconds));
    EXPECT_GT(tracker.GetStatus().SecondsRemaining, 0.4) << "2,000 hits of 1 ms, then 128 compiles of 0.5 s";
    EXPECT_LE(tracker.GetStatus().SecondsRemaining, 0.5);
}

// A category that counts megabytes: 64 tickets of 0.01 units and 2 ms are 0.64 units and 0.13 s.
TEST(SceneLoadTracker, TheRateOfManySmallTicketsReplacesTheSeed)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category copies =
        tracker.RegisterCategory({.Id = "test.copy", .Label = "Copying", .DefaultSecondsPerUnit = 1.0});
    const StringId name = tracker.Intern("Textures/Grass.png");
    const Clock::time_point start = Clock::now();
    SceneLoadTracker::WorkTicket next = copies.BeginWork(name, 10.0);
    SceneLoadTrackerTestAccess::Tick(tracker, start);
    const auto complete = [&](int ticket)
    {
        SceneLoadTracker::WorkTicket work = copies.BeginWork(name, 0.01);
        work.Start();
        work.Complete();
        SceneLoadTrackerTestAccess::Tick(tracker, At(start, 0.002 * ticket));
    };
    for (int ticket = 1; ticket < 64; ++ticket)
        complete(ticket);
    EXPECT_NEAR(tracker.GetStatus().SecondsRemaining, 10.0, 1e-9) << "10 units at the seed";
    complete(64);
    EXPECT_NEAR(tracker.GetStatus().SecondsRemaining, 2.0, 1e-6) << "10 units at 0.2 s";
}

TEST(SceneLoadTracker, ATicketWhoseUnitsAreNotFiniteHoldsAndLeavesTheEstimateOfTheOthers)
{
    for (const double given : {std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()})
    {
        SCOPED_TRACE(given);
        SceneLoadTracker tracker;
        SceneLoadTracker::Category reads =
            tracker.RegisterCategory({.Id = "test.read", .Label = "Reading", .DefaultSecondsPerUnit = 0.5});
        const StringId name = tracker.Intern("Scenes/A.scene");
        SceneLoadTracker::WorkTicket work = reads.BeginWork(name, given);
        const Clock::time_point start = Clock::now();
        SceneLoadTrackerTestAccess::Tick(tracker, start);
        EXPECT_FALSE(tracker.IsReadyToShow());
        EXPECT_EQ(tracker.GetStatus().SecondsRemaining, 0.0);

        work.Complete();
        SceneLoadTracker::WorkTicket next = reads.BeginWork(name, 4.0);
        SceneLoadTrackerTestAccess::Tick(tracker, At(start, 0.1));
        EXPECT_DOUBLE_EQ(FindRow(tracker, "test.read")->RemainingUnits, 4.0);
        EXPECT_DOUBLE_EQ(tracker.GetStatus().SecondsRemaining, 2.0) << "4 units at the seed";
    }
}

TEST(SceneLoadTracker, ACategoryWhoseDefaultIsNotFiniteTakesTheTrackersOwn)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category reads = tracker.RegisterCategory(
        {.Id = "test.read", .Label = "Reading", .DefaultSecondsPerUnit = std::numeric_limits<double>::infinity()});
    SceneLoadTracker::WorkTicket work = reads.BeginWork(tracker.Intern("Scenes/A.scene"), 4.0);
    SceneLoadTrackerTestAccess::Tick(tracker, Clock::now());
    EXPECT_DOUBLE_EQ(tracker.GetStatus().SecondsRemaining, 0.4) << "4 units at 0.1 s";
}

TEST(SceneLoadTracker, ATicketWithNoUnitsAddsNoTimeToTheMeasuredRate)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category reads =
        tracker.RegisterCategory({.Id = "test.read", .Label = "Reading", .DefaultSecondsPerUnit = 0.2});
    const StringId name = tracker.Intern("Scenes/A.scene");
    const Clock::time_point start = Clock::now();
    SceneLoadTracker::WorkTicket empty = reads.BeginWork(name, 0.0);
    empty.Start();
    SceneLoadTrackerTestAccess::Tick(tracker, start);
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 10.0));
    empty.Complete();

    SceneLoadTracker::WorkTicket read = reads.BeginWork(name, 1.0);
    read.Start();
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 10.3));
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 10.6));
    read.Complete();
    SceneLoadTracker::WorkTicket next = reads.BeginWork(name, 1.0);
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 10.9));
    EXPECT_NEAR(tracker.GetStatus().SecondsRemaining, 0.6, 1e-6) << "the 0.6 s that the read ran, without the 10 s";
}

TEST(SceneLoadTracker, AWarmLoadAfterAColdOneCountsOnlyItsOwnWork)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category decodes =
        tracker.RegisterCategory({.Id = "test.decode", .Label = "Decoding", .DefaultSecondsPerUnit = 1.0});
    const StringId name = tracker.Intern("Textures/Grass.png");

    // The cold load: 16 units and one that is dropped. They take 0.8 s of frames, so the
    // measured rate, 0.05 s per unit, replaces the seed.
    std::vector<SceneLoadTracker::WorkTicket> cold;
    for (int unit = 0; unit < 16; ++unit)
        cold.push_back(decodes.BeginWork(name, 1.0));
    std::optional<SceneLoadTracker::WorkTicket> dropped = decodes.BeginWork(name, 1.0);
    const Clock::time_point start = Clock::now();
    SceneLoadTrackerTestAccess::Tick(tracker, start);
    EXPECT_DOUBLE_EQ(tracker.GetStatus().SecondsRemaining, 17.0);
    {
        std::vector<std::string> lines;
        TestLog::ScopedLogCapture capture(&lines);
        dropped.reset();
    }
    for (int unit = 0; unit < 16; ++unit)
    {
        cold[unit].Complete();
        SceneLoadTrackerTestAccess::Tick(tracker, At(start, 0.05 * (unit + 1)));
    }
    ASSERT_TRUE(tracker.IsReadyToShow());
    EXPECT_EQ(tracker.GetStatus().SecondsRemaining, 0.0);

    // The menu runs 10 s with no work; then the warm load opens 2 units.
    for (int second = 1; second <= 10; ++second)
        SceneLoadTrackerTestAccess::Tick(tracker, At(start, 0.8 + second));
    SceneLoadTracker::WorkTicket first = decodes.BeginWork(name, 1.0);
    SceneLoadTracker::WorkTicket second = decodes.BeginWork(name, 1.0);
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 11.0));
    EXPECT_NEAR(tracker.GetStatus().SecondsRemaining, 0.1, 1e-9)
        << "only the warm load's 2 units, at the rate the cold load measured";
}

TEST(SceneLoadTracker, TheMeasuredRateCountsTheTimeATicketRunsNotTheTimeItWaitsQueued)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category reads =
        tracker.RegisterCategory({.Id = "test.read", .Label = "Reading", .DefaultSecondsPerUnit = 0.2});
    const StringId name = tracker.Intern("Scenes/A.scene");

    // The first read waits 5 s in the queue, as behind the project's startup scan, then runs 0.6 s.
    SceneLoadTracker::WorkTicket first = reads.BeginWork(name, 1.0);
    const Clock::time_point start = Clock::now();
    for (int second = 0; second < 5; ++second)
        SceneLoadTrackerTestAccess::Tick(tracker, At(start, second));
    first.Start();
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 5.0));
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 5.3));
    first.Complete();
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 5.6));
    ASSERT_TRUE(tracker.IsReadyToShow());

    SceneLoadTracker::WorkTicket next = reads.BeginWork(name, 1.0);
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 6.0));
    EXPECT_NEAR(tracker.GetStatus().SecondsRemaining, 0.6, 1e-6)
        << "the next read at the 0.6 s the first one ran, not the 5.6 s since it was queued";
}

TEST(SceneLoadTracker, ATicketDroppedAfterItRanAddsNoTimeToTheMeasuredRate)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category reads =
        tracker.RegisterCategory({.Id = "test.read", .Label = "Reading", .DefaultSecondsPerUnit = 0.2});
    const StringId name = tracker.Intern("Scenes/A.scene");

    // A read runs 5 s and fails: the loader drops its ticket. The next read runs 0.6 s and completes.
    std::optional<SceneLoadTracker::WorkTicket> failed = reads.BeginWork(name, 1.0);
    failed->Start();
    const Clock::time_point start = Clock::now();
    for (int second = 0; second <= 5; ++second)
        SceneLoadTrackerTestAccess::Tick(tracker, At(start, second));
    {
        std::vector<std::string> lines;
        TestLog::ScopedLogCapture capture(&lines);
        failed.reset();
    }
    SceneLoadTracker::WorkTicket read = reads.BeginWork(name, 1.0);
    read.Start();
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 5.5));
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 5.8));
    read.Complete();
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 6.1));
    ASSERT_TRUE(tracker.IsReadyToShow());

    SceneLoadTracker::WorkTicket next = reads.BeginWork(name, 1.0);
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 6.5));
    EXPECT_NEAR(tracker.GetStatus().SecondsRemaining, 0.6, 1e-6)
        << "the next read at the 0.6 s the completed read ran, not with the 5.5 s of the failed one";
}

TEST(SceneLoadTracker, TicketsThatRunTogetherCountTheirTimeOnce)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category decodes =
        tracker.RegisterCategory({.Id = "test.decode", .Label = "Decoding", .DefaultSecondsPerUnit = 0.1});
    const StringId name = tracker.Intern("Textures/Grass.png");

    // Two decodes run together for 2 s: the category does 2 units in 2 s of frames.
    SceneLoadTracker::WorkTicket first = decodes.BeginWork(name, 1.0);
    SceneLoadTracker::WorkTicket second = decodes.BeginWork(name, 1.0);
    first.Start();
    second.Start();
    const Clock::time_point start = Clock::now();
    SceneLoadTrackerTestAccess::Tick(tracker, start);
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 1.0));
    first.Complete();
    second.Complete();
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 2.0));
    ASSERT_TRUE(tracker.IsReadyToShow());

    SceneLoadTracker::WorkTicket next = decodes.BeginWork(name, 1.0);
    SceneLoadTrackerTestAccess::Tick(tracker, At(start, 2.5));
    EXPECT_NEAR(tracker.GetStatus().SecondsRemaining, 1.0, 1e-6)
        << "1 s per unit: the 2 s of frames over the 2 units, not 2 s for each ticket";
}

// WorkMoves counts the Ticks at which held work moved: a settled Frame ticket and a fall of the gates'
// pending work add one each. A Background ticket adds none, and so do a rise of pending work and a gate that
// clears for one Tick and then waits again. PipelinesToBuild counts only the open Frame tickets of a Pipelines
// category.
TEST(SceneLoadTracker, WorkMovesCountHeldWorkThatMovedAndNoGateThatWaitsAgain)
{
    SceneLoadTracker tracker;
    SceneLoadTracker::Category builds =
        tracker.RegisterCategory({.Id = "gpu.pipeline", .Unit = SceneLoadTracker::CostUnit::Pipelines});
    std::size_t pending = 2;
    SceneLoadTracker::Gate gate = builds.RegisterGate([&pending] { return WaitingFor(pending); });
    SceneLoadTracker::WorkTicket frame = builds.BeginWork(tracker.Intern("frame build"), 1.0);
    SceneLoadTracker::WorkTicket background =
        builds.BeginWork(tracker.Intern("background build"), 1.0, SceneLoadTracker::Need::Background);
    const Clock::time_point start = Clock::now();
    int second = 0;
    const auto tick = [&]
    {
        SceneLoadTrackerTestAccess::Tick(tracker, start + std::chrono::seconds(second++));
        return tracker.GetStatus().WorkMoves;
    };

    const uint64_t first = tick();
    EXPECT_EQ(tracker.GetStatus().PipelinesToBuild, 1u) << "a Background ticket is no pipeline to build";
    background.Complete();
    EXPECT_EQ(tick(), first) << "a Background ticket holds no work";
    pending = 3;
    EXPECT_EQ(tick(), first) << "a rise of pending work is no move";
    pending = 1;
    EXPECT_EQ(tick(), first + 1) << "the gate's pending work fell";
    frame.Complete();
    EXPECT_EQ(tick(), first + 2) << "a Frame ticket completed";
    EXPECT_EQ(tracker.GetStatus().PipelinesToBuild, 0u);
    for (int again = 0; again < 3; ++again)
    {
        pending = 0;
        tick();
        ASSERT_TRUE(tracker.IsReadyToShow());
        pending = 1;
        tick();
    }
    EXPECT_EQ(tracker.GetStatus().WorkMoves, first + 2) << "a gate that waits again moved no work";
}
